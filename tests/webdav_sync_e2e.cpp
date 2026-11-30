// SPDX-License-Identifier: GPL-3.0-or-later
//
// End-to-end proof of the desktop WebDAV transport: two isolated profiles, a real HTTPS WebDAV
// server on the loopback interface, real TLS with a test certificate, and the same C ABI the
// Windows TSF and Fcitx 5 adapters call.
//
// Every scenario in the MYS-3164 card is a numbered block below. The fixtures are synthetic
// throughout: two temporary profile directories, a generated certificate and a throwaway
// account. Nothing here reads an installed input method, a personal profile or a real
// credential, and nothing is written outside the directory the test creates.
//
// Run it with `tests/webdav_sync_e2e.sh`, which builds the two devices, starts the server and
// passes this binary the pieces.
#include "chengyin_ime.h"
#include "webdav_sync.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
using namespace chengyin::webdav;

namespace {

int failures = 0;
int checks = 0;
std::string currentCase;
// The last round's diagnostic, printed beside a failed assertion so a regression is readable
// without a debugger. It holds the module's own content-free summary.
std::string lastDetail;

void check(bool ok, const char *what) {
    ++checks;
    if (!ok) {
        ++failures;
        std::printf("  FAIL [%s] %s%s%s\n", currentCase.c_str(), what,
                    lastDetail.empty() ? "" : "  <- ", lastDetail.c_str());
    }
    lastDetail.clear();
}

#define CHECK(condition) check((condition), #condition)

void begin(const char *name) {
    currentCase = name;
    std::printf("== %s\n", name);
}

// ---------------------------------------------------------------- fixtures

// A profile with synthetic learning. `key`/`text` are fixed ASCII so a failure can never
// depend on or reveal a real word; the counts are the only variable.
void record(ChengyinProfile *profile, const char *key, const char *text, int times) {
    for (int i = 0; i < times; ++i) {
        const int32_t rc = chengyin_profile_record_selection(
            profile, reinterpret_cast<const uint8_t *>(key), std::strlen(key),
            reinterpret_cast<const uint8_t *>(text), std::strlen(text), 0);
        if (rc != 0) { std::printf("  record failed rc=%d\n", rc); }
    }
}

std::vector<uint8_t> profileBytes(const ChengyinProfile *profile) {
    const int32_t size = chengyin_profile_binary(profile, nullptr, 0);
    std::vector<uint8_t> bytes(static_cast<size_t>(size < 0 ? 0 : size));
    if (!bytes.empty()) { chengyin_profile_binary(profile, bytes.data(), bytes.size()); }
    return bytes;
}

// What a device's profile actually says about one row: the count the user would see as "how
// often I chose this". Read back through the exported envelope, which is the cross-device
// contract, so the test never depends on core internals.
struct RowView {
    bool present = false;
    uint32_t total = 0;
};

RowView rowOf(const std::vector<uint8_t> &envelope, const char *key, const char *text) {
    // The envelope is a documented format (docs/PROFILE_SYNC.md): a 56-byte header, then the
    // cleared records, then rows of (key_len, text_len, hits, trials, contributors,
    // generation, key, text, contributors...). This walk mirrors the decoder exactly for the
    // fields the test reads, and refuses rather than guesses on anything unexpected.
    RowView view;
    if (envelope.size() < 56) { return view; }
    const auto word = [&](size_t at) {
        return static_cast<uint32_t>(envelope[at]) |
               (static_cast<uint32_t>(envelope[at + 1]) << 8) |
               (static_cast<uint32_t>(envelope[at + 2]) << 16) |
               (static_cast<uint32_t>(envelope[at + 3]) << 24);
    };
    if (std::memcmp(envelope.data(), "MSWYSYN1", 8) != 0) { return view; }
    const uint32_t rows = word(36);
    const uint32_t cleared = word(44);
    size_t at = 56;
    for (uint32_t i = 0; i < cleared; ++i) {
        if (at + 8 > envelope.size()) { return view; }
        const size_t keyLength = static_cast<size_t>(envelope[at]) | (static_cast<size_t>(envelope[at + 1]) << 8);
        const size_t textLength = static_cast<size_t>(envelope[at + 2]) | (static_cast<size_t>(envelope[at + 3]) << 8);
        const size_t devices = static_cast<size_t>(envelope[at + 4]) | (static_cast<size_t>(envelope[at + 5]) << 8);
        at += 8 + keyLength + textLength + devices * 20;
        if (at > envelope.size()) { return view; }
    }
    for (uint32_t i = 0; i < rows; ++i) {
        if (at + 12 > envelope.size()) { return view; }
        const size_t keyLength = static_cast<size_t>(envelope[at]) | (static_cast<size_t>(envelope[at + 1]) << 8);
        const size_t textLength = static_cast<size_t>(envelope[at + 2]) | (static_cast<size_t>(envelope[at + 3]) << 8);
        const size_t contributors = static_cast<size_t>(envelope[at + 8]) | (static_cast<size_t>(envelope[at + 9]) << 8);
        at += 12;
        if (at + keyLength + textLength > envelope.size()) { return view; }
        const std::string rowKey(reinterpret_cast<const char *>(envelope.data() + at), keyLength);
        const std::string rowText(reinterpret_cast<const char *>(envelope.data() + at + keyLength), textLength);
        at += keyLength + textLength;
        uint32_t base = 0;
        uint32_t own = 0;
        std::vector<uint32_t> peerTotals;
        for (size_t c = 0; c < contributors && at + 24 <= envelope.size(); ++c) {
            // Each contributor reports `base + its own lifetime`, so the row's count is that
            // shared base plus what every device adds above it.
            const uint32_t contributorBase = word(at + 16);
            const uint32_t contributorTotal = word(at + 20);
            base = std::max(base, contributorBase);
            peerTotals.push_back(contributorTotal);
            at += 24;
        }
        for (const uint32_t total : peerTotals) { own += total > base ? total - base : 0; }
        if (rowKey == key && rowText == text) {
            view.present = true;
            view.total = base + own;
            return view;
        }
    }
    return view;
}

// One device: its profile directory, identity and the service that talks to the server.
class Device {
  public:
    Device(std::string name, fs::path directory, std::array<uint8_t, kDeviceBytes> identity,
           std::string serverUrl, Credentials credentials, uint64_t timeoutMs = 4000)
        : name_(std::move(name)), directory_(std::move(directory)), identity_(identity) {
        fs::create_directories(directory_);
        store_ = std::make_shared<FileStore>((directory_ / "profile.bin").string());
        SyncConfig config;
        config.serverUrl = serverUrl;
        config.directory = "chengyin/v1";
        config.device = identity_;
        config.attempts = 2;
        config.windowMs = 4000;
        config.backoffMs = 20;
        config.timeoutMs = timeoutMs;
        caPath_ = std::string(std::getenv("CHENGYIN_TEST_CA") ? std::getenv("CHENGYIN_TEST_CA") : "");
        config.caBundlePath = caPath_;
        service_ = std::make_unique<SyncService>(config, store_, transport(caPath_));
        service_->setCredentials(std::move(credentials));
    }

    // A transport per device, so one test can fault one side without touching the other. The
    // public factory is used; the service owns its own instance when none is passed, and this
    // is the same object either way.
    static std::shared_ptr<HttpTransport> transport(const std::string &ca) {
        return std::shared_ptr<HttpTransport>(makePlatformTransport(ca).release());
    }

    // The local profile as the host's writer holds it: read, learn, and persist. This is the
    // shape a desktop adapter has, with the platform writer replaced by a direct save so the
    // test does not depend on a particular host's queue timing.
    void learn(const char *key, const char *text, int times) {
        LocalState state;
        std::string error;
        if (!store_->load(state, error)) { ++failures; return; }
        ChengyinProfile *profile = chengyin_profile_new(
            state.profile.empty() ? nullptr : state.profile.data(), state.profile.size());
        if (!profile) { ++failures; return; }
        record(profile, key, text, times);
        state.profile = profileBytes(profile);
        chengyin_profile_free(profile);
        state.device = identity_;
        state.hasDevice = true;
        state.pending.needsUpload = true;
        if (!store_->commit(state, error)) { ++failures; }
    }

    RowView row(const char *key, const char *text) {
        std::vector<uint8_t> bytes;
        readFile(profilePath(), bytes);
        ChengyinProfile *profile =
            chengyin_profile_new(bytes.empty() ? nullptr : bytes.data(), bytes.size());
        if (profile == nullptr) { return RowView{}; }
        ChengyinSync *sync = nullptr;
        std::vector<uint8_t> metadata;
        readFile(store_->syncPath(), metadata);
        if (!metadata.empty()) { sync = chengyin_sync_new_binary(metadata.data(), metadata.size()); }
        if (sync == nullptr) { sync = chengyin_sync_new(identity_.data()); }
        const int32_t size = chengyin_profile_export_sync(profile, sync, nullptr, 0);
        std::vector<uint8_t> envelope(static_cast<size_t>(size < 0 ? 0 : size));
        if (!envelope.empty()) {
            chengyin_profile_export_sync(profile, sync, envelope.data(), envelope.size());
        }
        chengyin_sync_free(sync);
        chengyin_profile_free(profile);
        return rowOf(envelope, key, text);
    }

    size_t rows() {
        std::vector<uint8_t> bytes;
        readFile(profilePath(), bytes);
        ChengyinProfile *profile =
            chengyin_profile_new(bytes.empty() ? nullptr : bytes.data(), bytes.size());
        if (profile == nullptr) { return 0; }
        const int32_t count = chengyin_profile_count(profile);
        chengyin_profile_free(profile);
        return static_cast<size_t>(count < 0 ? 0 : count);
    }

    Status round() {
        const Status status = service_->round();
        std::string detail = status.summary;
        detail += " [" + std::to_string(static_cast<int>(status.error));
        detail += " http=" + std::to_string(status.httpStatus);
        detail += " peers=" + std::to_string(status.peersListed);
        detail += " merged=" + std::to_string(status.peersMerged);
        detail += " rejected=" + std::to_string(status.peersRejected) + "]";
        lastDetail = detail;
        return status;
    }
    ClearOutcome clear() { return service_->clearLocalLearning(); }
    void setPassword(const std::string &password) {
        service_->setCredentials(Credentials{"tester", password});
    }
    void forget() { service_->clearCredentials(); }
    void disable() { service_->setEnabled(false); }
    void enable() { service_->setEnabled(true); }

    const std::string &name() const { return name_; }
    const fs::path &directory() const { return directory_; }
    FileStore &store() { return *store_; }
    SyncService &service() { return *service_; }
    std::string profilePath() const { return (directory_ / "profile.bin").string(); }
    std::vector<uint8_t> pendingBytes() {
        std::vector<uint8_t> bytes;
        readFile(store_->pendingPath(), bytes);
        return bytes;
    }

  private:
    static bool readFile(const std::string &path, std::vector<uint8_t> &out) {
        std::ifstream in(path, std::ios::binary);
        if (!in) { return false; }
        in.seekg(0, std::ios::end);
        const std::streamoff size = in.tellg();
        if (size < 0) { return false; }
        in.seekg(0, std::ios::beg);
        out.resize(static_cast<size_t>(size));
        if (size != 0) { in.read(reinterpret_cast<char *>(out.data()), size); }
        return true;
    }
    std::string name_;
    fs::path directory_;
    std::array<uint8_t, kDeviceBytes> identity_{};
    std::string caPath_;
    std::shared_ptr<FileStore> store_;
    std::unique_ptr<SyncService> service_;
};

// ---------------------------------------------------------------- harness

struct Context {
    std::string serverUrl;
    fs::path root;
    fs::path control;
    // The fixture server's document root, so an assertion can read what a peer would actually
    // receive rather than what a device says about itself. `CHENGYIN_TEST_SERVER_ROOT`; a run
    // without it simply skips the remote half of those assertions.
    fs::path serverRoot;
    Credentials credentials;
};

void setControl(const fs::path &control, const std::string &text) {
    std::ofstream out(control, std::ios::trunc);
    out << text;
    if (text.find("user=") == std::string::npos) {
        out << "user=tester\npass=correct horse battery staple\n";
    }
}

std::array<uint8_t, kDeviceBytes> identity(char fill) {
    std::array<uint8_t, kDeviceBytes> id{};
    for (size_t i = 0; i < id.size(); ++i) {
        id[i] = static_cast<uint8_t>(static_cast<unsigned char>(fill) + i);
    }
    return id;
}

// Every case runs under its own path prefix on the shared fixture server, so one case's device
// files can never appear in another's listing. Isolation is part of what makes these scenarios
// meaningful: a leaked peer would be a peer the card never asked for.
std::string caseUrl(const std::string &serverUrl, const std::string &name) {
    return serverUrl + "/" + name;
}

fs::path makeDir(const fs::path &root, const std::string &name) {
    const fs::path path = root / name;
    fs::remove_all(path);
    fs::create_directories(path);
    return path;
}

// A counter the fixture server increments for one kind of event.
long controlCounter(const fs::path &control, const std::string &name) {
    std::ifstream in(control.string() + "." + name);
    long value = 0;
    in >> value;
    return in ? value : 0;
}

// Every envelope the remote currently holds for one case, decoded far enough to answer the two
// questions a clear assertion has to ask: does the row still exist there, and on which replicated
// clear generation. Read from the fixture server's own directory, which is the only place that
// knows what a peer will receive -- a status a device reports about itself cannot prove it.
struct RemoteView {
    bool listed = false;
    RowView row;
    // The `generation` each device's file carries, in file-name order.
    std::vector<uint32_t> generations;
};

RemoteView remoteView(const fs::path &serverRoot, const std::string &caseName, const char *key,
                      const char *text) {
    RemoteView view;
    std::error_code code;
    const fs::path devices = serverRoot / caseName / "chengyin" / "v1" / "devices";
    if (!fs::is_directory(devices, code)) { return view; }
    std::vector<fs::path> files;
    for (const auto &entry : fs::directory_iterator(devices, code)) {
        if (entry.is_regular_file() && entry.path().extension() == ".sync") {
            files.push_back(entry.path());
        }
    }
    if (code) { return view; }
    std::sort(files.begin(), files.end());
    for (const auto &file : files) {
        std::vector<uint8_t> bytes;
        std::ifstream in(file, std::ios::binary);
        if (!in) { return view; }
        bytes.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        if (bytes.size() < 56) { return view; }
        const auto word = [&](size_t at) {
            return static_cast<uint32_t>(bytes[at]) |
                   (static_cast<uint32_t>(bytes[at + 1]) << 8) |
                   (static_cast<uint32_t>(bytes[at + 2]) << 16) |
                   (static_cast<uint32_t>(bytes[at + 3]) << 24);
        };
        view.generations.push_back(word(40));
        view.row = rowOf(bytes, key, text);
    }
    view.listed = !files.empty();
    return view;
}

// Reads a device's profile straight off disk, so an assertion about "both archives are
// unchanged" compares the bytes the user's own writer produced.
std::vector<uint8_t> profileBytesOf(Device &device) {
    std::ifstream in(device.profilePath(), std::ios::binary);
    if (!in) { return {}; }
    return std::vector<uint8_t>(std::istreambuf_iterator<char>(in),
                                std::istreambuf_iterator<char>());
}

bool waitStatus(SyncService &service, ErrorKind expected) {
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(12);
    while (std::chrono::steady_clock::now() < until) {
        Status status;
        if (service.poll(status) && status.error == expected &&
            (expected != ErrorKind::None || status.converged)) { return true; }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
}

} // namespace

int main(int argc, char **argv) {
    if (argc < 3) {
        std::fprintf(stderr, "usage: %s <server-url> <work-directory>\n", argv[0]);
        return 2;
    }
    Context context;
    context.serverUrl = argv[1];
    context.root = argv[2];
    context.control = fs::path(std::getenv("CHENGYIN_TEST_CONTROL") ? std::getenv("CHENGYIN_TEST_CONTROL") : "");
    context.serverRoot =
        fs::path(std::getenv("CHENGYIN_TEST_SERVER_ROOT") ? std::getenv("CHENGYIN_TEST_SERVER_ROOT") : "");
    context.credentials = Credentials{"tester", "correct horse battery staple"};
    fs::create_directories(context.root);

    // ---------------------------------------------------------------- 0. configuration
    begin("configuration is checked before any I/O");
    {
        SyncConfig bad;
        bad.serverUrl = "http://insecure.example/";
        bad.device = identity('a');
        WebDavClient probe(bad, *makePlatformTransport(""));
        std::string detail;
        CHECK(!probe.validate(detail));
        bad.serverUrl = "https://user:pass@example/";
        WebDavClient probe2(bad, *makePlatformTransport(""));
        CHECK(!probe2.validate(detail));
        bad.serverUrl = "https://example/";
        bad.directory = "../escape";
        WebDavClient probe3(bad, *makePlatformTransport(""));
        CHECK(!probe3.validate(detail));
        bad.directory = "chengyin/v1";
        std::array<uint8_t, kDeviceBytes> zero{};
        bad.device = zero;
        WebDavClient probe4(bad, *makePlatformTransport(""));
        CHECK(!probe4.validate(detail));
        bad.device = identity('a');
        WebDavClient good(bad, *makePlatformTransport(""));
        CHECK(good.validate(detail));
        CHECK(good.deviceUrl(bad.device).find("/chengyin/v1/devices/") != std::string::npos);
    }

    // ---------------------------------------------------------------- 1. first exchange
    begin("two fresh devices exchange an empty snapshot and then converge");
    {
        setControl(context.control, "auth=basic\n");
        const fs::path root = makeDir(context.root, "first");
        const std::string url = caseUrl(context.serverUrl, "first");
        Device a("A", root / "a", identity('a'), url, context.credentials);
        Device b("B", root / "b", identity('b'), url, context.credentials);

        // The empty first exchange. This is what teaches each side that the other exists, and
        // therefore which later confirmations are attributable rather than imported.
        Status sa = a.round();
        CHECK(sa.error == ErrorKind::None);
        CHECK(sa.uploaded);
        Status sb = b.round();
        CHECK(sb.error == ErrorKind::None);
        CHECK(sb.uploaded);

        // Both offline: A confirms the same word once, B twice.
        a.learn("ceshi", "测试", 1);
        b.learn("ceshi", "测试", 2);

        sa = a.round();
        CHECK(sa.error == ErrorKind::None);
        sb = b.round();
        CHECK(sb.error == ErrorKind::None);
        sa = a.round();
        CHECK(sa.error == ErrorKind::None);

        CHECK(a.row("ceshi", "测试").total == 3);
        CHECK(b.row("ceshi", "测试").total == 3);
        CHECK(a.row("ceshi", "测试").present && b.row("ceshi", "测试").present);
    }

    // ---------------------------------------------------------------- 2. Digest
    begin("the same exchange works with Digest authentication");
    {
        setControl(context.control, "auth=digest\nnonce=first-nonce\n");
        const fs::path root = makeDir(context.root, "digest");
        const std::string url = caseUrl(context.serverUrl, "digest");
        Device a("A", root / "a", identity('c'), url, context.credentials);
        Device b("B", root / "b", identity('d'), url, context.credentials);
        CHECK(a.round().error == ErrorKind::None);
        CHECK(b.round().error == ErrorKind::None);
        a.learn("jiancha", "检查", 2);
        b.learn("jiancha", "检查", 1);
        CHECK(a.round().error == ErrorKind::None);
        CHECK(b.round().error == ErrorKind::None);
        CHECK(a.round().error == ErrorKind::None);
        CHECK(a.row("jiancha", "检查").total == 3);
        CHECK(b.row("jiancha", "检查").total == 3);

        // A stale nonce is re-challenged with stale=true and answered again, not treated as a
        // credential failure.
        setControl(context.control, "auth=digest\nnonce=second-nonce\n");
        a.learn("jixu", "继续", 1);
        const Status next = a.round();
        CHECK(next.error == ErrorKind::None);
    }

    // ---------------------------------------------------------------- 3. replay
    begin("replaying the same remote snapshot changes nothing");
    {
        setControl(context.control, "auth=basic\n");
        const fs::path root = makeDir(context.root, "replay");
        const std::string url = caseUrl(context.serverUrl, "replay");
        Device a("A", root / "a", identity('e'), url, context.credentials);
        Device b("B", root / "b", identity('f'), url, context.credentials);
        a.round();
        b.round();
        a.learn("chongfu", "重复", 1);
        b.learn("chongfu", "重复", 2);
        a.round();
        b.round();
        a.round();
        const std::vector<uint8_t> after = profileBytesOf(a);
        // Ten more rounds read the identical envelopes again.
        for (int i = 0; i < 10; ++i) { CHECK(a.round().error == ErrorKind::None); }
        CHECK(profileBytesOf(a) == after);
        CHECK(a.row("chongfu", "重复").total == 3);

        // Re-uploading the remote file a peer already has is a no-op too.
        CHECK(b.round().error == ErrorKind::None);
        CHECK(b.row("chongfu", "重复").total == 3);
    }

    // ---------------------------------------------------------------- 4. clear + restart
    begin("an offline clear applies at once and completes after a restart");
    {
        setControl(context.control, "auth=basic\n");
        const fs::path root = makeDir(context.root, "clear");
        const std::string url = caseUrl(context.serverUrl, "clear");
        Device a("A", root / "a", identity('1'), url, context.credentials);
        Device b("B", root / "b", identity('2'), url, context.credentials);
        a.round();
        b.round();
        a.learn("qingchu", "清除", 2);
        b.learn("qingchu", "清除", 1);
        a.round();
        b.round();
        a.round();
        CHECK(a.row("qingchu", "清除").total == 3);

        // B is now unreachable from A's point of view: A has no credential, so the clear is
        // offline and must still take effect locally and be remembered.
        a.forget();
        const ClearOutcome cleared = a.clear();
        CHECK(cleared.error == ErrorKind::None);
        CHECK(cleared.applied);
        CHECK(!cleared.remoteCovered);
        CHECK(a.rows() == 0);
        const std::vector<uint8_t> pending = a.pendingBytes();
        CHECK(!pending.empty());
        // The clear survives a process restart: a new device object reads the same files.
        Device restarted("A", root / "a", identity('1'), url, context.credentials);
        CHECK(restarted.rows() == 0);
        CHECK(!restarted.pendingBytes().empty());

        // Learning something new while still disconnected, then reconnecting: the clear reaches
        // the remote and the new confirmation survives.
        restarted.learn("xuexi", "学习", 1);
        Status status = restarted.round();
        CHECK(status.error == ErrorKind::None);
        CHECK(status.completedClear);
        CHECK(restarted.row("xuexi", "学习").total == 1);
        status = b.round();
        CHECK(status.error == ErrorKind::None);
        CHECK(!b.row("qingchu", "清除").present);
        CHECK(b.row("xuexi", "学习").total == 1);
        status = restarted.round();
        CHECK(status.error == ErrorKind::None);
        CHECK(restarted.row("qingchu", "清除").total == 0);
        CHECK(restarted.row("xuexi", "学习").total == 1);
    }

    // ---------------------------------------------------------------- 5. lost receipt
    begin("a lost upload acknowledgement is reconciled, not duplicated");
    {
        setControl(context.control, "auth=basic\ndrop_put_receipt=1\n");
        const fs::path root = makeDir(context.root, "receipt");
        const std::string url = caseUrl(context.serverUrl, "receipt");
        const long writesBefore = controlCounter(context.control, "puts");
        Device a("A", root / "a", identity('3'), url, context.credentials);
        // The first write lands and answers 500: the client must retry, and the retry must
        // recognize that the remote already holds exactly these bytes.
        const Status first = a.round();
        CHECK(first.error == ErrorKind::Transient);
        CHECK(first.retried);
        setControl(context.control, "auth=basic\n");
        const Status second = a.round();
        CHECK(second.error == ErrorKind::None);
        CHECK(second.converged);
        CHECK(a.rows() == 0);
        // The retry must reconcile against the bytes the remote already holds, not write the
        // same snapshot again. Both writes of the first round landed even though neither answer
        // arrived; the second round must add none.
        CHECK(controlCounter(context.control, "puts") - writesBefore == 2);
    }

    // ---------------------------------------------------------------- 6. change during upload
    begin("learning made during an upload stays pending and is not lost");
    {
        setControl(context.control, "auth=basic\nstall_ms=250\n");
        const fs::path root = makeDir(context.root, "inflight");
        const std::string url = caseUrl(context.serverUrl, "inflight");
        Device a("A", root / "a", identity('4'), url, context.credentials);
        a.learn("shangchuan", "上传", 1);
        // Start the round on a worker thread, then write learning while the PUT is stalled.
        a.service().start();
        const fs::path marker = context.control;
        for (int i = 0; i < 200; ++i) {
            if (fs::exists(fs::path(marker.string() + ".inflight"))) { break; }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        CHECK(fs::exists(fs::path(marker.string() + ".inflight")));
        a.learn("xinzeng", "新增", 1);
        CHECK(a.service().request());
        CHECK(waitStatus(a.service(), ErrorKind::None));
        a.service().stop();
        setControl(context.control, "auth=basic\n");
        // Whatever the round managed to publish, the new confirmation is still here and the
        // next round sends it.
        CHECK(a.row("shangchuan", "上传").total == 1);
        CHECK(a.row("xinzeng", "新增").total == 1);
        Device peer("B", root / "b", identity('p'), url, context.credentials);
        CHECK(peer.round().converged);
        CHECK(peer.row("xinzeng", "新增").total == 1);
    }

    // ---------------------------------------------------------------- 7. auth failures
    begin("401 and 403 keep both archives and report a credential problem");
    {
        setControl(context.control, "auth=basic\n");
        const fs::path root = makeDir(context.root, "auth");
        const std::string url = caseUrl(context.serverUrl, "auth");
        Device a("A", root / "a", identity('5'), url, context.credentials);
        Device b("B", root / "b", identity('6'), url, context.credentials);
        a.round();
        b.round();
        a.learn("renzheng", "认证", 2);
        b.learn("renzheng", "认证", 1);
        const Status ok = a.round();
        CHECK(ok.error == ErrorKind::None);

        // A wrong password is Auth: not retried, and the local archive is untouched.
        const std::vector<uint8_t> before = profileBytesOf(a);
        const std::vector<uint8_t> beforePeer = profileBytesOf(b);
        a.setPassword("wrong password");
        const Status denied = a.round();
        CHECK(denied.error == ErrorKind::Auth);
        // Both archives, not only the one that talked to the server: a refused round must not
        // have let either side's learning move.
        CHECK(profileBytesOf(a) == before);
        CHECK(profileBytesOf(b) == beforePeer);
        // The user fixes the credential and continues, with the queue still intact.
        a.setPassword("correct horse battery staple");
        CHECK(a.round().error == ErrorKind::None);

        // A server that answers 403 on every write is Auth as well.
        setControl(context.control, "auth=basic\nfail_method=PUT\nfail_status=403\nfail_count=8\n");
        a.learn("jujue", "拒绝", 1);
        const std::vector<uint8_t> beforeForbidden = profileBytesOf(a);
        const Status forbidden = a.round();
        CHECK(forbidden.error == ErrorKind::Auth);
        CHECK(profileBytesOf(a) == beforeForbidden);
        CHECK(a.row("jujue", "拒绝").total == 1);
        setControl(context.control, "auth=basic\n");
        CHECK(a.round().error == ErrorKind::None);
    }

    // ---------------------------------------------------------------- 8. transient failures
    begin("timeouts and 5xx are retried within a bound and keep the queue");
    {
        setControl(context.control, "auth=basic\nfail_method=PROPFIND\nfail_status=503\nfail_count=1\n");
        const fs::path root = makeDir(context.root, "transient");
        const std::string url = caseUrl(context.serverUrl, "transient");
        Device a("A", root / "a", identity('7'), url, context.credentials);
        a.learn("duanshi", "暂时", 1);
        // One 503 is spent inside the retry budget, so the round still completes.
        const Status retried = a.round();
        CHECK(retried.error == ErrorKind::None);
        CHECK(retried.retried);

        // More failures than the budget: Transient, and the archive is unchanged.
        setControl(context.control, "auth=basic\nfail_method=PROPFIND\nfail_status=503\nfail_count=50\n");
        a.learn("shibai", "失败", 1);
        const std::vector<uint8_t> before = profileBytesOf(a);
        const Status exhausted = a.round();
        CHECK(exhausted.error == ErrorKind::Transient);
        CHECK(profileBytesOf(a) == before);
        // The to-do queue survived, so the next successful round uploads the confirmation.
        setControl(context.control, "auth=basic\n");
        CHECK(a.round().error == ErrorKind::None);
        Device peer("B", root / "b", identity('8'), url, context.credentials);
        CHECK(peer.round().error == ErrorKind::None);
        CHECK(peer.row("shibai", "失败").total == 1);
        CHECK(peer.row("duanshi", "暂时").total == 1);
    }

    // ---------------------------------------------------------------- 9. oversized snapshot
    begin("an oversized peer snapshot is refused without touching either archive");
    {
        setControl(context.control, "auth=basic\n");
        const fs::path root = makeDir(context.root, "oversize");
        const std::string url = caseUrl(context.serverUrl, "oversize");
        Device a("A", root / "a", identity('9'), url, context.credentials);
        Device b("B", root / "b", identity('a'), url, context.credentials);
        a.round();
        b.round();
        a.learn("chaoda", "超大", 1);
        CHECK(a.round().error == ErrorKind::None);

        // The server pads every GET by more than the client's cap.
        setControl(context.control,
                   "auth=basic\npad_bytes=4400000\n");
        const std::vector<uint8_t> before = profileBytesOf(b);
        const std::vector<uint8_t> beforePeer = profileBytesOf(a);
        const Status status = b.round();
        CHECK(status.error == ErrorKind::InvalidSnapshot);
        CHECK(!status.converged);
        CHECK(status.peersRejected >= 1);
        CHECK(profileBytesOf(b) == before);
        CHECK(profileBytesOf(a) == beforePeer);
        setControl(context.control, "auth=basic\n");
    }

    begin("a response timeout preserves the pending upload");
    {
        const auto root = makeDir(context.root, "timeout");
        const auto url = caseUrl(context.serverUrl, "timeout");
        Device a("A", root / "a", identity('t'), url, context.credentials, 500);
        CHECK(a.round().converged);
        a.learn("ceshi", "测试", 1);
        const auto before = profileBytesOf(a);
        setControl(context.control, "auth=basic\nstall_get_ms=1800\n");
        CHECK(a.round().error == ErrorKind::Transient);
        CHECK(profileBytesOf(a) == before);
        LocalState pending;
        std::string error;
        CHECK(a.store().load(pending, error));
        CHECK(pending.pending.needsUpload);
        setControl(context.control, "auth=basic\n");
        CHECK(a.round().converged);
    }

    // ---------------------------------------------------------------- 10. clear scope
    begin("a clear while sync is off leaves the peer and the remote alone");
    {
        setControl(context.control, "auth=basic\n");
        const fs::path root = makeDir(context.root, "scope");
        const std::string url = caseUrl(context.serverUrl, "scope");
        Device a("A", root / "a", identity('b'), url, context.credentials);
        Device b("B", root / "b", identity('c'), url, context.credentials);
        a.round();
        b.round();
        a.learn("fanwei", "范围", 1);
        b.learn("fanwei", "范围", 2);
        a.round();
        b.round();
        a.round();
        CHECK(b.row("fanwei", "范围").total == 3);

        a.disable();
        const ClearOutcome cleared = a.clear();
        CHECK(cleared.applied);
        CHECK(!cleared.remoteCovered);
        CHECK(a.rows() == 0);
        // B's own archive and the remote are untouched.
        CHECK(b.round().error == ErrorKind::None);
        CHECK(b.row("fanwei", "范围").total == 3);
        a.enable();
        CHECK(a.round().converged);
        CHECK(b.round().converged);
        CHECK(b.row("fanwei", "范围").total == 3);
        a.disable();
        CHECK(a.clear().applied);
        a.learn("fanwei", "范围", 1);
        Device restarted("A", root / "a", identity('b'), url, context.credentials);
        restarted.service().start();
        CHECK(waitStatus(restarted.service(), ErrorKind::None));
        restarted.service().stop();
        CHECK(b.round().converged);
        CHECK(b.row("fanwei", "范围").total == 4);
    }

    begin("a restarted worker keeps a clear pending after a peer GET fails");
    {
        const fs::path root = makeDir(context.root, "retry");
        const auto url = caseUrl(context.serverUrl, "retry");
        Device b("B", root / "b", identity('s'), url, context.credentials);
        b.learn("ceshi", "测试", 2);
        CHECK(b.round().converged);
        {
            Device a("A", root / "a", identity('r'), url, context.credentials);
            CHECK(a.clear().applied);
        }
        Device restarted("A", root / "a", identity('r'), url, context.credentials);
        setControl(context.control, "auth=basic\nfail_method=GET\nfail_status=503\nfail_count=2\n");
        restarted.service().setCredentialProvider([&context] { return context.credentials; });
        restarted.service().start();
        CHECK(waitStatus(restarted.service(), ErrorKind::Transient));
        LocalState pending;
        std::string error;
        CHECK(restarted.store().load(pending, error));
        CHECK(pending.pending.clearPending);
        CHECK(waitStatus(restarted.service(), ErrorKind::None));
        restarted.service().stop();
        CHECK(b.round().converged);
        CHECK(b.rows() == 0);
    }

    for (const bool pending : {true, false}) {
        begin(pending ? "local-only reset while a synchronized clear is pending"
                      : "local-only reset after a synchronized clear was delivered");
        const auto name = pending ? "toggle-pending" : "toggle-delivered";
        const auto root = makeDir(context.root, name);
        const auto url = caseUrl(context.serverUrl, name);
        setControl(context.control, "auth=basic\n");
        Device b("B", root / "b", identity('b'), url, context.credentials);
        b.learn("nihao", "你好", 2);
        CHECK(b.round().converged);
        {
            Device a("A", root / "a", identity('a'), url, context.credentials);
            a.forget();
            CHECK(a.clear().applied);
            if (!pending) {
                a.setPassword(context.credentials.secret);
                a.service().start();
                CHECK(waitStatus(a.service(), ErrorKind::None));
                a.service().stop();
                CHECK(b.round().converged);
                CHECK(b.rows() == 0);
            }
            // An independent confirmation, still offline in the pending case, or
            // published after the completed clear. Neither local reset should cover it.
            b.learn("shi", "是", 1);
            if (!pending) { CHECK(b.round().converged); }
            a.disable();
            a.learn("shi", "是", 1);
            CHECK(a.rows() == 1);
            const auto result = a.clear();
            CHECK(result.error == ErrorKind::None && result.applied);
            CHECK(a.rows() == 0);
            LocalState state;
            std::string error;
            CHECK(a.store().load(state, error));
            CHECK(state.pending.clearPending == pending);
        }
        Device restarted("A", root / "a", identity('a'), url, context.credentials);
        restarted.service().start();
        CHECK(waitStatus(restarted.service(), ErrorKind::None));
        CHECK(restarted.service().peek().completedClear == pending);
        restarted.service().stop();
        CHECK(b.round().converged);
        CHECK(b.rows() == 1);
        CHECK(!b.row("nihao", "你好").present);
        CHECK(b.row("shi", "是").total == 1);
    }

    // ---------------------------------------------------------------- 11. peer-side clear
    //
    // MYS-3190. Two devices have each confirmed the same word, sync has converged, and A then
    // clears while the network is up but the publish cannot finish: one of the three renames the
    // clear performs fails. The clear is recorded, A restarts holding the profile from before it,
    // and A's next round has to answer one question -- may it spend the recorded clear?
    //
    // The baseline answered yes. A's round completed the clear against the peers, uploaded an
    // archive whose own clock stood below the clear mark its metadata carried, and B refused the
    // whole envelope as contradictory. A reported `converged`, B kept its count, the remote kept
    // A's old row, and the two sides stayed at 2 while claiming the clear was done.
    //
    // Three boundaries are exercised, one per file the clear replaces: the record, the metadata and
    // the profile. In every one the record lands and a later write fails, which is the window the
    // review found. The assertions read both devices' archives off disk and the server's own copies
    // of what each device published, because a status a device reports about itself cannot prove
    // that a peer accepted anything.
    for (const char *boundary : {"record", "sync", "profile"}) {
        const std::string name = std::string("peer-") + boundary;
        begin((std::string("a clear interrupted at the ") + boundary +
               " boundary settles on both devices and on the remote")
                  .c_str());
        setControl(context.control, "auth=basic\n");
        const fs::path root = makeDir(context.root, name);
        const std::string url = caseUrl(context.serverUrl, name);
        Device a("A", root / "a", identity('1'), url, context.credentials);
        Device b("B", root / "b", identity('2'), url, context.credentials);
        // Each device confirms the word once. Converging before the clear is what makes this a
        // two-device history rather than a first-contact import.
        auto exchange = [&] {
            CHECK(a.round().converged);
            CHECK(b.round().converged);
            CHECK(a.round().converged);
        };
        exchange();
        a.learn("wu", "\u5434", 1);
        b.learn("wu", "\u5434", 1);
        exchange();
        CHECK(a.row("wu", "\u5434").total == 2);
        CHECK(b.row("wu", "\u5434").total == 2);
        const RemoteView prepared = remoteView(context.serverRoot, name, "wu", "\u5434");
        CHECK(prepared.listed);
        // The remote carries this device's own contribution, not the pair's sum: a row reports the
        // base once plus each device's lifetime, and after the first exchange the shared figure is
        // the base. Two devices on generation 0 is what "settled before the clear" means.
        CHECK(prepared.row.present && prepared.row.total == 2);
        CHECK(prepared.generations.size() == 2);
        CHECK(prepared.generations[0] == 0 && prepared.generations[1] == 0);

        // The interruption: the named file's temporary replacement cannot land, so that one write
        // fails while every write before it succeeds.
        const std::string obstruction =
            (std::string(boundary) == "record"
                 ? a.store().pendingPath()
                 : std::string(boundary) == "sync" ? a.store().syncPath() : a.profilePath()) +
            ".tmp";
        CHECK(fs::create_directory(obstruction));
        const ClearOutcome clear = a.clear();
        CHECK(fs::remove(obstruction));
        // Whatever the clear reports has to be true: a failure is a failure, and a success is only
        // a success if the obligation is actually recorded. What it must never do is report success
        // for a clear whose queue entry never landed.
        if (clear.applied) {
            CHECK(clear.error == ErrorKind::None);
            CHECK(clear.pending.clearPending);
        } else {
            CHECK(clear.error == ErrorKind::Storage);
        }
        // What landed, and what that means for the obligation. The clear always reports the failure
        // it saw, so nothing claims a clear the disk does not have.
        if (std::string(boundary) == "record") {
            // The record is the first write, so nothing about the clear reached the disk: the
            // archive is untouched and no obligation is owed. The retry the product promises works.
            CHECK(a.rows() == 1);
            CHECK(a.row("wu", "\u5434").total == 2);
            const ClearOutcome retried = a.clear();
            CHECK(retried.applied);
            CHECK(retried.error == ErrorKind::None);
            CHECK(retried.pending.clearPending);
            CHECK(a.rows() == 0);
        } else {
            // The record landed before the failed write, so the obligation is on disk even though
            // the caller was told the clear failed. The profile itself is still the pre-clear one
            // -- that is the stale window the review found -- and the next committing open is what
            // finishes the publish. An independent store reading the same directory is the check
            // that matters, because that is what a restart will do.
            LocalState onDisk;
            std::string readError;
            CHECK(a.store().load(onDisk, readError, Opening::Read));
            CHECK(onDisk.pending.clearPending);
        }

        // A restart: a new process reading the same directory, then its first round. This is the
        // step that used to spend the clear on an archive the peer refuses. Three rounds, so each
        // side has read the other twice -- the shape every converged exchange in this file uses.
        Device restarted("A", root / "a", identity('1'), url, context.credentials);
        const Status reconnect = restarted.round();
        CHECK(reconnect.error == ErrorKind::None);
        CHECK(reconnect.converged);
        const Status peerRound = b.round();
        CHECK(peerRound.error == ErrorKind::None);
        CHECK(peerRound.converged);
        const Status closing = restarted.round();
        CHECK(closing.error == ErrorKind::None);
        CHECK(closing.converged);
        // Nothing was refused on either side, in any round: a refusal is what the baseline produced,
        // and it was what left the two devices disagreeing about a clear both had "completed".
        CHECK(reconnect.peersRejected == 0);
        CHECK(peerRound.peersRejected == 0);
        CHECK(closing.peersRejected == 0);

        // Both archives agree, which is the property the defect broke: A said 0 while B said 2.
        CHECK(restarted.rows() == 0);
        CHECK(b.rows() == 0);
        CHECK(!b.row("wu", "\u5434").present);
        // And the server holds what both devices agree on, on one raised generation.
        const RemoteView settled = remoteView(context.serverRoot, name, "wu", "\u5434");
        CHECK(settled.listed);
        CHECK(!settled.row.present);
        CHECK(settled.generations.size() == 2);
        CHECK(settled.generations[0] == settled.generations[1]);
        CHECK(settled.generations[0] == 1);

        // A confirmation made after the clear still travels, so the clear did not leave the pair
        // unable to sync at all.
        restarted.learn("wu", "\u5434", 1);
        CHECK(restarted.round().converged);
        CHECK(b.round().converged);
        CHECK(restarted.round().converged);
        CHECK(restarted.row("wu", "\u5434").total == 3);
        CHECK(b.row("wu", "\u5434").total == 3);
    }

    // ---------------------------------------------------------------- 12. logs stay clean
    {
        // The server's own log is the only text the fixture writes, and the status strings are
        // the only text the module produces. Neither may contain the test password or a word
        // this test taught.
        const fs::path log = fs::path(context.control.string() + ".log");
        std::string text;
        {
            std::ifstream in(log);
            text.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        }
        CHECK(text.find("correct horse battery staple") == std::string::npos);
        CHECK(text.find("tester:") == std::string::npos);
        for (const char *word : {"测试", "检查", "清除", "学习", "认证", "超大", "范围"}) {
            CHECK(text.find(word) == std::string::npos);
        }
        // A status summary is built from counters and fixed words only.
        const Status status = Status{};
        CHECK(status.summary.find("tester") == std::string::npos);
        CHECK(std::string(errorName(ErrorKind::Auth)) == "auth");
        CHECK(std::string(errorName(ErrorKind::Transient)) == "transient");
    }

    std::printf("\n%d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
