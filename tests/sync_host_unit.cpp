// SPDX-License-Identifier: GPL-3.0-or-later
//
// The host layer both desktops share (stage 2, MYS-3170), exercised with no network, no real
// credential store and no personal data.
//
// What this suite pins down is exactly what the task card asks the two hosts to agree on:
//
//  * a settings file round-trips, refuses what the transport would refuse, and never gains a
//    password field;
//  * the installation identity is created once and read back, and a damaged one is reported
//    instead of being silently replaced;
//  * one process per session runs the worker, a second one does not;
//  * switching account, server or directory parks the pending queue and brings it back intact,
//    so a clear queued offline for account A is never delivered to account B;
//  * "clear learning" clears only this copy with sync off and covers the synced history with it
//    on, and works while the host has no network at all.
#include "chengyin_ime.h"
#include "sync_host.h"
#include "sync_settings.h"
#include "webdav_sync.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <regex>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
using namespace chengyin;
using namespace chengyin::sync;

namespace {

int failures = 0;
int checks = 0;

void check(bool ok, const char *what) {
    ++checks;
    if (!ok) {
        ++failures;
        std::printf("FAIL %s\n", what);
    }
}
#define CHECK(condition) check((condition), #condition)

struct Sandbox {
    fs::path root;
    Sandbox() {
        root = fs::temp_directory_path() /
               ("chengyin-sync-host-" + std::to_string(static_cast<unsigned long long>(
                                            std::chrono::steady_clock::now().time_since_epoch().count())));
        fs::remove_all(root);
        fs::create_directories(root);
    }
    ~Sandbox() {
        std::error_code code;
        fs::remove_all(root, code);
    }
    std::string profile() const { return (root / "profile.bin").string(); }
    std::string path(const char *name) const { return (root / name).string(); }
};

// An in-memory credential store with an injectable answer, so a "locked keyring" and a wrong
// password are distinguishable without any platform service.
class FakeCredentials final : public CredentialStore {
  public:
    std::map<std::string, std::string> secrets;
    Result answer = Result::Stored;
    std::mutex mutex;

    Result load(const std::string &account, std::string &secret, std::string &error) override {
        std::lock_guard<std::mutex> lock(mutex);
        if (answer != Result::Stored) {
            error = "injected";
            return answer;
        }
        const auto at = secrets.find(account);
        if (at == secrets.end()) { return Result::Missing; }
        secret = at->second;
        return Result::Stored;
    }
    bool store(const std::string &account, const std::string &secret, std::string &) override {
        std::lock_guard<std::mutex> lock(mutex);
        secrets[account] = secret;
        answer = Result::Stored;
        return true;
    }
    bool erase(const std::string &account, std::string &) override {
        std::lock_guard<std::mutex> lock(mutex);
        secrets.erase(account);
        return true;
    }
};

std::string readText(const std::string &path) {
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

// The transaction file's own CRC (webdav_sync.cpp), so a test can rebuild the exact crash window a
// commit leaves when it stops between the queue rename and the profile rename.
uint32_t crc32OfTest(const uint8_t *data, size_t size) {
    static const auto table = [] {
        std::array<uint32_t, 256> entries{};
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t value = i;
            for (int bit = 0; bit < 8; ++bit) {
                value = (value & 1) ? 0xedb88320u ^ (value >> 1) : value >> 1;
            }
            entries[i] = value;
        }
        return entries;
    }();
    uint32_t crc = 0xffffffffu;
    for (size_t i = 0; i < size; ++i) { crc = table[(crc ^ data[i]) & 0xff] ^ (crc >> 8); }
    return crc ^ 0xffffffffu;
}

// The byte after the flags records the commit order this build uses: profile, metadata, then the
// record itself. A record is therefore the commit point, and its presence is proof that everything
// before it landed. Records with the byte clear were written *record-first* by the previous build and
// are the only ones a reader can find mid-publish.
constexpr size_t kFormatByte = 8 + 2 + 2 + 4 + kDeviceBytes + 1;
constexpr size_t kPendingHeaderAt = 8 + 2 + 2 + 4;

// Rewrites the order byte with the header CRC resealed, so the record stays valid.
std::vector<uint8_t> withCommitOrder(std::vector<uint8_t> queue, uint8_t format) {
    queue[kFormatByte] = format;
    const auto crc = crc32OfTest(queue.data() + 16, queue.size() - 16);
    for (int i = 0; i < 4; ++i) {
        queue[12 + static_cast<size_t>(i)] = static_cast<uint8_t>(crc >> (8 * i));
    }
    return queue;
}


// A record written by a build that predates the protocol: no format byte, so its content alone is
// what any reader has to go on.
std::vector<uint8_t> withoutProtocol(std::vector<uint8_t> queue) {
    return withCommitOrder(std::move(queue), 0);
}

std::vector<uint8_t> readQueue(const std::string &path) {
    std::ifstream in(path, std::ios::binary);
    return std::vector<uint8_t>{std::istreambuf_iterator<char>(in),
                                std::istreambuf_iterator<char>()};
}

void writeQueue(const std::string &path, const std::vector<uint8_t> &bytes) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char *>(bytes.data()),
              static_cast<std::streamsize>(bytes.size()));
}

// A usable-looking profile with one confirmation, so a clear has something to remove and the
// resulting bytes are not trivially empty.
bool seedProfile(const std::string &path, const char *key, const char *text) {
    auto *profile = chengyin_profile_new(nullptr, 0);
    if (profile == nullptr) { return false; }
    const bool recorded =
        chengyin_profile_record_selection(profile, reinterpret_cast<const uint8_t *>(key),
                                          std::strlen(key),
                                          reinterpret_cast<const uint8_t *>(text),
                                          std::strlen(text), 0) >= 0;
    const int size = chengyin_profile_binary(profile, nullptr, 0);
    bool ok = false;
    if (recorded && size > 0) {
        std::vector<uint8_t> bytes(static_cast<size_t>(size));
        ok = chengyin_profile_binary(profile, bytes.data(), bytes.size()) == size;
        if (ok) {
            std::ofstream out(path, std::ios::binary | std::ios::trunc);
            out.write(reinterpret_cast<const char *>(bytes.data()),
                      static_cast<std::streamsize>(bytes.size()));
            ok = static_cast<bool>(out);
        }
    }
    chengyin_profile_free(profile);
    return ok;
}

// One confirmation on top of whatever the archive already holds, the way a host's writer does it:
// load the file, train the handle, write it back. Unlike `seedProfile`, which starts from an empty
// profile, this continues the on-disk event clock -- which is exactly the property the MYS-3190
// recovery rule relies on to tell learning from a stale archive.
bool learnOnTop(const std::string &path, const char *key, const char *text) {
    const std::string bytes = readText(path);
    auto *profile = chengyin_profile_new(bytes.empty() ? nullptr : reinterpret_cast<const uint8_t *>(bytes.data()),
                                        bytes.size());
    if (profile == nullptr) { return false; }
    const bool recorded =
        chengyin_profile_record_selection(profile, reinterpret_cast<const uint8_t *>(key),
                                          std::strlen(key),
                                          reinterpret_cast<const uint8_t *>(text),
                                          std::strlen(text), 0) >= 0;
    const int size = chengyin_profile_binary(profile, nullptr, 0);
    bool ok = false;
    if (recorded && size > 0) {
        std::vector<uint8_t> out(static_cast<size_t>(size));
        ok = chengyin_profile_binary(profile, out.data(), out.size()) == size;
        if (ok) {
            std::ofstream stream(path, std::ios::binary | std::ios::trunc);
            stream.write(reinterpret_cast<const char *>(out.data()),
                         static_cast<std::streamsize>(out.size()));
            ok = static_cast<bool>(stream);
        }
    }
    chengyin_profile_free(profile);
    return ok;
}

bool profileIsEmpty(const std::string &path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) { return true; }
    const std::vector<uint8_t> bytes{std::istreambuf_iterator<char>(in),
                                      std::istreambuf_iterator<char>()};
    if (bytes.empty()) { return true; }
    auto *profile = chengyin_profile_new(bytes.data(), bytes.size());
    const bool empty = profile != nullptr && chengyin_profile_count(profile) == 0;
    if (profile) { chengyin_profile_free(profile); }
    return empty;
}

// ---------------------------------------------------------------- settings

void testSettingsRoundTrip() {
    Sandbox box;
    const std::string path = box.path("sync.conf");
    Settings saved;
    saved.account = "alice";
    saved.serverUrl = "https://dav.example/remote.php/dav/files/alice";
    saved.directory = "chengyin/v1";
    saved.enabled = true;
    std::string error;
    CHECK(saveSettings(path, saved, error));
    CHECK(error.empty());
    Settings loaded;
    CHECK(loadSettings(path, loaded, error));
    CHECK(loaded == saved);

    // The file never gains a secret field: the password is not part of Settings at all, and a
    // hand-added key is ignored rather than adopted.
    const std::string text = readText(path);
    CHECK(text.find("Password") == std::string::npos);
    CHECK(text.find("Secret") == std::string::npos);
    CHECK(text.find("alice") != std::string::npos);
}

void testSettingsDefaults() {
    Sandbox box;
    Settings loaded;
    std::string error;
    // A missing file is the ordinary first run, not damage.
    CHECK(loadSettings(box.path("absent.conf"), loaded, error));
    CHECK(!loaded.enabled);
    CHECK(loaded.directory == "chengyin/v1");
    CHECK(!loaded.configured());
    // An upgraded profile therefore starts with sync off and keeps learning locally.
    const auto assessment = assess(loaded, false);
    CHECK(assessment.condition == Condition::Unconfigured);
    CHECK(!assessment.needsSettings);
}

void testSettingsRejections() {
    Sandbox box;
    const std::string path = box.path("sync.conf");
    std::string error;
    // Plain HTTP is refused at save time: the task card allows HTTPS only, and saying so on the
    // settings page beats a round that fails a minute later.
    Settings plain;
    plain.account = "alice";
    plain.serverUrl = "http://dav.example/x";
    CHECK(!saveSettings(path, plain, error));
    CHECK(!error.empty());

    Settings badDirectory;
    badDirectory.account = "alice";
    badDirectory.serverUrl = "https://dav.example/x";
    badDirectory.directory = "../escape";
    CHECK(!saveSettings(path, badDirectory, error));

    Settings withLineBreak;
    withLineBreak.account = "ali\nce";
    withLineBreak.serverUrl = "https://dav.example/x";
    CHECK(!saveSettings(path, withLineBreak, error));

    // A hand-edited file with a key this build does not know, a repeated key, or a bad version
    // is refused whole: the previous settings stay in force.
    std::ofstream(path, std::ios::trunc) << "Version=1\nAccount=alice\nServer=https://dav.example/x\n"
                                            "Account=bob\n";
    Settings loaded;
    CHECK(!loadSettings(path, loaded, error));
    std::ofstream(path, std::ios::trunc) << "Version=9\nAccount=alice\n";
    CHECK(!loadSettings(path, loaded, error));
    std::ofstream(path, std::ios::trunc) << "Account=alice\n";
    CHECK(!loadSettings(path, loaded, error));
    // A configured address the transport would refuse is refused here too.
    std::ofstream(path, std::ios::trunc) << "Version=1\nAccount=alice\nServer=ftp://dav.example/x\n";
    CHECK(!loadSettings(path, loaded, error));
}

void testAssessment() {
    Settings settings;
    settings.account = "alice";
    settings.serverUrl = "https://dav.example/dav";
    settings.enabled = false;
    auto result = assess(settings, true);
    CHECK(result.condition == Condition::Unconfigured);
    CHECK(!result.needsSettings);

    settings.enabled = true;
    result = assess(settings, true);
    CHECK(result.condition == Condition::Ready);

    // No stored secret and a locked keyring are the same shape here: the settings page has to
    // ask for a password rather than claim the server refused it.
    result = assess(settings, false);
    CHECK(result.condition == Condition::CredentialProblem);
    CHECK(result.needsSettings);

    settings.serverUrl.clear();
    result = assess(settings, true);
    CHECK(result.condition == Condition::Unconfigured);
    CHECK(result.needsSettings);

    // Every transport error class maps to a distinct page state, so "offline" and "wrong
    // password" never read the same.
    CHECK(conditionForError("transient", false) == Condition::Pending);
    CHECK(conditionForError("auth", false) == Condition::CredentialProblem);
    CHECK(conditionForError("config", false) == Condition::ConfigurationProblem);
    CHECK(conditionForError("invalid-snapshot", false) == Condition::ConfigurationProblem);
    CHECK(conditionForError("storage", false) == Condition::StorageProblem);
    CHECK(conditionForError("busy", false) == Condition::Syncing);
    CHECK(conditionForError("ok", true) == Condition::Synced);
    CHECK(conditionForError("transient", true) == Condition::Synced);
}

// ---------------------------------------------------------------- identity

void testIdentity() {
    Sandbox box;
    const std::string path = box.path("sync.device");
    std::array<uint8_t, kDeviceBytes> first{};
    std::string error;
    CHECK(loadDeviceFile(path, first, error));
    CHECK(usableDevice(first));
    CHECK(fs::exists(path));
    CHECK(fs::file_size(path) == kDeviceBytes);
    // Reading it again returns the same identity: a second start must not mint a new one, or
    // the device's own remote envelope would be stranded.
    std::array<uint8_t, kDeviceBytes> second{};
    CHECK(loadDeviceFile(path, second, error));
    CHECK(first == second);

    // A damaged file is reported, never replaced: re-minting would orphan everything this
    // installation already uploaded.
    std::ofstream(path, std::ios::binary | std::ios::trunc) << "short";
    std::array<uint8_t, kDeviceBytes> third{};
    CHECK(!loadDeviceFile(path, third, error));
    CHECK(!error.empty());
    CHECK(fs::file_size(path) == 5u);

    // A copy of one identity onto another machine is the case the settings page has to mention;
    // what this layer can do is refuse the degenerate placeholder someone types in.
    std::array<uint8_t, kDeviceBytes> zeros{};
    CHECK(!usableDevice(zeros));
    std::array<uint8_t, kDeviceBytes> constant{};
    constant.fill(7);
    CHECK(!usableDevice(constant));
    CHECK(!saveDeviceFile(box.path("constant.device"), constant, error));
}

// ---------------------------------------------------------------- ownership

void testSingleOwner() {
    Sandbox box;
    auto credentials = std::make_shared<FakeCredentials>();
    Settings settings;
    settings.account = "alice";
    settings.serverUrl = "https://dav.example/dav";
    settings.enabled = true;
    std::string error;
    CHECK(saveSettings(box.path("sync.conf"), settings, error));
    credentials->secrets[credentialTarget(settings)] = "s3cret";

    {
        Host first(box.profile(), credentials);
        CHECK(first.load(error));
        CHECK(first.owner());
        // A second host on the same profile is a client: it never starts a worker, so two
        // applications cannot poll the same server or fold the same peer at once.
        Host second(box.profile(), credentials);
        CHECK(second.load(error));
        CHECK(!second.owner());
        // A client's clear still works -- it is a local commit -- it simply does not announce a
        // round itself.
        CHECK(seedProfile(box.profile(), "nihao", "你好"));
        std::string clearError;
        const auto outcome = second.clearLearning(clearError);
        CHECK(outcome.applied);
        CHECK(clearError.empty());
        CHECK(profileIsEmpty(box.profile()));
        // The election is re-attempted rather than decided once: while `first` lives, a client
        // still cannot take over, which is what keeps exactly one worker. Asking again is what
        // makes the handover below possible without restarting the client.
        CHECK(!second.owner());
        CHECK(!second.owner());
        // A client cannot start a worker either; `start()` is a no-op without the exclusion.
        second.start();
        CHECK(!second.owner());
    }

    // The exclusion is released with the host that held it. The process that held it may exit at
    // any time -- the settings program, or the first application to load the input method -- and
    // without a retry, closing that one window would stop syncing for every application still
    // running.
    {
        auto late = std::make_shared<FakeCredentials>();
        Host takeover(box.profile(), late);
        CHECK(takeover.load(error));
        CHECK(takeover.owner());
        // Stopping gives the exclusion up as well, so an installation whose settings window closes
        // does not leave the session without a worker for good.
        takeover.stop();
        CHECK(!takeover.owner());
        Host next(box.profile(), late);
        CHECK(next.load(error));
        CHECK(next.owner());
    }
}

void testScopeParking() {
    Sandbox box;
    auto credentials = std::make_shared<FakeCredentials>();
    Settings settings;
    settings.account = "alice";
    settings.serverUrl = "https://dav.example/dav";
    settings.directory = "chengyin/v1";
    settings.enabled = true;
    credentials->secrets[credentialTarget(settings)] = "s3cret";
    std::string error;
    CHECK(saveSettings(box.path("sync.conf"), settings, error));

    Host host(box.profile(), credentials);
    CHECK(host.load(error));
    CHECK(seedProfile(box.profile(), "nihao", "你好"));

    // A clear while offline leaves a pending obligation on disk for account A.
    std::string clearError;
    auto outcome = host.clearLearning(clearError);
    CHECK(outcome.applied);
    const std::string pending = box.profile() + ".sync.pending";
    const std::string syncState = box.profile() + ".sync";
    CHECK(fs::exists(pending));
    const std::string queueA = readText(pending);
    CHECK(!queueA.empty());
    const std::string stateA = readText(syncState);
    const std::string scopeA = scopeId(settings);

    // Switching to another account parks A's whole relationship: the metadata and the to-do
    // queue travel together, so B never inherits a queue written against A's remote history.
    Settings other = settings;
    other.account = "bob";
    CHECK(host.applySettings(other, error));
    CHECK(!fs::exists(pending));
    CHECK(fs::exists(fs::path(box.path("sync.scopes")) / scopeA / "pending"));
    CHECK(readText((fs::path(box.path("sync.scopes")) / scopeA / "pending").string()) == queueA);
    // B's own relationship starts empty, because A's was parked rather than moved.
    CHECK(!fs::exists(pending));

    // Switching back restores the exact queue, byte for byte: the offline clear A owed is still
    // owed, and is not lost by an excursion through another account.
    CHECK(host.applySettings(settings, error));
    CHECK(fs::exists(pending));
    CHECK(readText(pending) == queueA);
    CHECK(readText(syncState) == stateA);

    // Changing the directory is a different remote relationship as well.
    Settings moved = settings;
    moved.directory = "chengyin/other";
    CHECK(host.applySettings(moved, error));
    CHECK(!fs::exists(pending));
    CHECK(host.applySettings(settings, error));
    CHECK(readText(pending) == queueA);
    CHECK(readText(syncState) == stateA);
}

void testCredentialScoping() {
    Sandbox box;
    auto credentials = std::make_shared<FakeCredentials>();
    Settings settings;
    settings.account = "alice";
    settings.serverUrl = "https://dav.example/dav";
    settings.enabled = true;
    credentials->secrets[credentialTarget(settings)] = "s3cret";
    std::string error;
    CHECK(saveSettings(box.path("sync.conf"), settings, error));
    Host host(box.profile(), credentials);
    CHECK(host.load(error));
    CHECK(host.refreshCredential());
    CHECK(host.credentialState().ready());

    // Switching the account must not keep reusing A's secret: until the page stores one for
    // the new relationship, the worker reports Auth rather than sending A's password to B's
    // server.
    Settings other = settings;
    other.account = "bob";
    CHECK(host.applySettings(other, error));
    CHECK(!host.credentialState().ready());
    CHECK(host.assessment().condition == Condition::CredentialProblem);

    // Storing B's secret makes it usable, and the local copy is wiped by the call.
    std::string secret = "b-secret";
    CHECK(host.storeCredential(other, secret, error));
    CHECK(secret.empty());
    {
        std::lock_guard<std::mutex> lock(credentials->mutex);
        CHECK(credentials->secrets.at(credentialTarget(other)) == "b-secret");
    }
    CHECK(host.credentialState().ready());

    // Forgetting removes only the stored secret; the address the user typed stays.
    CHECK(host.forgetCredential(error));
    CHECK(credentials->secrets.count(credentialTarget(other)) == 0);
    CHECK(!host.credentialState().ready());
    CHECK(host.settings().serverUrl == settings.serverUrl);
    // A's secret is untouched: forgetting one relationship must not clear another.
    CHECK(credentials->secrets.count(credentialTarget(settings)) == 1);
}

// The reviewer's second requirement: a saved password belongs to one relationship, not to one
// account name. Two WebDAV providers routinely use the same login, and the same user may point one
// installation at a personal server and a work server under one name, so keying on the account
// would offer the first server's password to the second.
// The reviewer's cross-process requirement: the settings program and the input method are
// different processes, so an edit in the first has to reach the second's worker -- both the
// settings themselves and an explicit "立即同步".
void testCrossProcessSettingsAndRequest() {
    Sandbox box;
    auto credentials = std::make_shared<FakeCredentials>();
    Settings first;
    first.account = "alice";
    first.serverUrl = "https://first.invalid/dav";
    first.directory = "one";
    first.enabled = true;
    std::string error;
    CHECK(saveSettings(box.path("sync.conf"), first, error));

    // The input-method process.
    Host host(box.profile(), credentials);
    CHECK(host.load(error));
    CHECK(host.owner());
    CHECK(host.settings() == first);

    // The settings program, a second process: it owns no worker, so it only writes the file.
    {
        Host settingsProcess(box.profile(), credentials);
        CHECK(settingsProcess.load(error));
        CHECK(!settingsProcess.owner());
        Settings edited = first;
        edited.directory = "two";
        edited.account = "bob";
        CHECK(settingsProcess.applySettings(edited, error));
    }

    // The input method's host has not seen it yet, exactly as in production; its existing
    // configuration-change notification calls this.
    CHECK(host.settings() == first);
    CHECK(host.reloadFromDisk(error));
    CHECK(host.settings().account == "bob");
    CHECK(host.settings().directory == "two");

    // "立即同步" from the settings process is a marker file the owner consumes; a client that asks
    // must not be required to hold the worker itself.
    CHECK(!fs::exists(box.profile() + ".sync.request"));
    {
        Host settingsProcess(box.profile(), credentials);
        CHECK(settingsProcess.load(error));
        settingsProcess.requestSyncNow();
    }
    CHECK(fs::exists(box.profile() + ".sync.request"));

    // The owner's cadence loop consumes it; `busy()`/status are what a UI polls afterwards.
    host.start();
    host.stop();
    CHECK(host.settings().account == "bob");
}

void testCredentialScopingByRelationship() {
    Sandbox box;
    auto credentials = std::make_shared<FakeCredentials>();
    Settings original;
    original.account = "same@example.com";
    original.serverUrl = "https://first.invalid/dav";
    original.directory = "one";
    original.enabled = false;  // sync off throughout, exactly as the review asked
    std::string error;
    CHECK(saveSettings(box.path("sync.conf"), original, error));
    Host host(box.profile(), credentials);
    CHECK(host.load(error));

    std::string marker = "local-fixture";
    CHECK(host.storeCredential(original, marker, error));
    CHECK(marker.empty());
    CHECK(host.hasCredential(original));

    // Changing the directory is a different relationship: no password has been saved for it.
    Settings otherDirectory = original;
    otherDirectory.directory = "two";
    CHECK(host.applySettings(otherDirectory, error));
    host.refreshCredential();
    CHECK(!host.credentialState().ready());
    CHECK(!host.hasCredential(otherDirectory));

    // So is changing the server, with the directory held fixed.
    Settings otherServer = original;
    otherServer.serverUrl = "https://second.invalid/dav";
    CHECK(host.applySettings(otherServer, error));
    host.refreshCredential();
    CHECK(!host.credentialState().ready());
    CHECK(!host.hasCredential(otherServer));

    // Switching back to the first relationship finds its password again: switching does not
    // destroy what the other relationship saved.
    CHECK(host.applySettings(original, error));
    CHECK(host.refreshCredential());
    CHECK(host.credentialState().ready());
    CHECK(host.hasCredential(original));
    // And the three targets really are three entries, not one shared by the account name.
    CHECK(credentials->secrets.size() == 1u);
    CHECK(credentials->secrets.count(credentialTarget(original)) == 1u);

    // Saving a password for the second relationship must not disturb the first.
    std::string secondSecret = "second-fixture";
    CHECK(host.storeCredential(otherServer, secondSecret, error));
    CHECK(host.hasCredential(original));
    CHECK(host.hasCredential(otherServer));
    CHECK(!host.hasCredential(otherDirectory));
}

// Hold the old provider until the caller has saved a selection and switched
// directory. A bounded fallback turns a blocking regression into an assertion.
void testBackgroundCredentialSwitch() {
    class Gate final : public CredentialStore {
      public:
        const std::thread::id caller = std::this_thread::get_id();
        std::mutex mutex;
        std::condition_variable wake;
        std::vector<std::string> targets;
        bool release = false;
        bool releaseSecond = false;
        bool timedOut = false;
        bool onCaller = false;

        Result load(const std::string &target, std::string &, std::string &) override {
            std::unique_lock<std::mutex> lock(mutex);
            onCaller |= std::this_thread::get_id() == caller;
            targets.push_back(target);
            wake.notify_all();
            if (targets.size() == 1) {
                timedOut = !wake.wait_for(lock, std::chrono::seconds(4), [&] { return release; });
                return Result::Locked;
            }
            timedOut |= !wake.wait_for(lock, std::chrono::seconds(4), [&] { return releaseSecond; });
            return Result::Locked;
        }
        bool store(const std::string &, const std::string &, std::string &) override { return false; }
        bool erase(const std::string &, std::string &) override { return false; }
    };
    Sandbox box;
    auto gate = std::make_shared<Gate>();
    Settings scope;
    scope.account = "test";
    scope.serverUrl = "https://127.0.0.1:9";
    scope.enabled = false;
    std::string error;
    CHECK(saveSettings(box.path("sync.conf"), scope, error));
    Host host(box.profile(), gate);
    CHECK(host.load(error));
    host.start();
    {
        std::lock_guard<std::mutex> lock(gate->mutex);
        CHECK(gate->targets.empty());
    }
    scope.enabled = true;
    CHECK(host.applySettings(scope, error));
    {
        std::unique_lock<std::mutex> lock(gate->mutex);
        CHECK(gate->wake.wait_for(lock, std::chrono::seconds(4), [&] { return !gate->targets.empty(); }));
    }
    CHECK(seedProfile(box.profile(), "wu", "吴"));
    host.notifyLearningSaved();
    CHECK(!profileIsEmpty(box.profile()));
    Settings other = scope;
    other.directory = "other";
    CHECK(host.applySettings(other, error));
    {
        std::unique_lock<std::mutex> lock(gate->mutex);
        gate->release = true;
        gate->wake.notify_all();
        CHECK(gate->wake.wait_for(lock, std::chrono::seconds(4), [&] { return gate->targets.size() >= 2; }));
        CHECK(!gate->timedOut && !gate->onCaller);
        CHECK(gate->targets.front() == credentialTarget(scope));
        CHECK(gate->targets.back() == credentialTarget(other));
    }
    CHECK(host.credentialState().result == CredentialStore::Result::Missing);
    other.enabled = false;
    CHECK(host.applySettings(other, error));
    {
        std::lock_guard<std::mutex> lock(gate->mutex);
        CHECK(!gate->timedOut);
        gate->releaseSecond = true;
        gate->wake.notify_all();
    }
    CHECK(host.credentialState().result == CredentialStore::Result::Missing);
}

// Test both the transport and a settings-only inspection. The provider is the
// last owner of its gate; the test observes its destruction after late return.
void testDestroyDuringCredentialRead(bool settingsPage) {
    struct Gate {
        std::mutex mutex;
        std::condition_variable wake;
        bool entered = false, release = false, timedOut = false, destroyed = false;
    };
    struct Store final : CredentialStore {
        explicit Store(std::shared_ptr<Gate> value) : gate(std::move(value)) {}
        std::shared_ptr<Gate> gate;
        ~Store() override {
            std::lock_guard<std::mutex> lock(gate->mutex);
            gate->destroyed = true;
            gate->wake.notify_all();
        }
        Result load(const std::string &, std::string &secret, std::string &) override {
            std::unique_lock<std::mutex> lock(gate->mutex);
            gate->entered = true;
            gate->wake.notify_all();
            gate->timedOut = !gate->wake.wait_for(lock, std::chrono::seconds(3), [&] { return gate->release; });
            secret = "fixture";
            return Result::Stored;
        }
        bool store(const std::string &, const std::string &, std::string &) override { return false; }
        bool erase(const std::string &, std::string &) override { return false; }
    };
    Sandbox box;
    Settings scope;
    scope.account = "fixture";
    scope.serverUrl = "https://127.0.0.1:9";
    scope.enabled = !settingsPage;
    std::string error;
    CHECK(saveSettings(box.path("sync.conf"), scope, error));
    auto gate = std::make_shared<Gate>();
    auto host = std::make_unique<Host>(box.profile(), std::make_shared<Store>(gate));
    CHECK(host->load(error));
    if (settingsPage) { host->inspectCredential(); } else { host->start(); }
    {
        std::unique_lock<std::mutex> lock(gate->mutex);
        CHECK(gate->wake.wait_for(lock, std::chrono::seconds(3), [&] { return gate->entered; }));
    }
    host->stop();
    host.reset();
    std::unique_lock<std::mutex> lock(gate->mutex);
    CHECK(!gate->timedOut && !gate->destroyed);
    gate->release = true;
    gate->wake.notify_all();
    CHECK(gate->wake.wait_for(lock, std::chrono::seconds(3), [&] { return gate->destroyed; }));
    CHECK(!fs::exists(box.profile() + ".sync.round"));
}

void testLockedStore() {
    Sandbox box;
    auto credentials = std::make_shared<FakeCredentials>();
    Settings settings;
    settings.account = "alice";
    settings.serverUrl = "https://dav.example/dav";
    settings.enabled = true;
    credentials->secrets[credentialTarget(settings)] = "s3cret";
    std::string error;
    CHECK(saveSettings(box.path("sync.conf"), settings, error));
    credentials->answer = FakeCredentials::Result::Locked;
    Host host(box.profile(), credentials);
    CHECK(host.load(error));
    // A locked keyring is a credential problem, not a network one, and not a wrong password.
    CHECK(!host.credentialState().ready());
    CHECK(host.assessment().condition == Condition::CredentialProblem);
    // Unlocking it later is picked up by the next refresh without any settings change.
    credentials->answer = FakeCredentials::Result::Stored;
    CHECK(host.refreshCredential());
    CHECK(host.credentialState().ready());
    CHECK(host.assessment().condition == Condition::Ready);
}

// ---------------------------------------------------------------- clear

void testClearSemantics() {
    Sandbox box;
    auto credentials = std::make_shared<FakeCredentials>();
    credentials->secrets["alice"] = "s3cret";
    std::string error;

    // With sync off, a clear touches only this copy: the published history keeps its snapshot,
    // which is what lets a later re-enable download it again.
    Settings off;
    off.account = "alice";
    off.serverUrl = "https://dav.example/dav";
    off.enabled = false;
    CHECK(saveSettings(box.path("sync.conf"), off, error));
    CHECK(seedProfile(box.profile(), "nihao", "你好"));
    Host host(box.profile(), credentials);
    CHECK(host.load(error));
    std::string clearError;
    auto outcome = host.clearLearning(clearError);
    CHECK(outcome.applied);
    CHECK(profileIsEmpty(box.profile()));
    // A device-only clear still queues its own upload (the retired copy's new source has to be
    // published), but it carries no remote clear: the flag is what makes a peer's history go, and
    // with sync off this device has no authority over anyone else's records.
    CHECK(fs::exists(box.profile() + ".sync.pending"));

    // With sync on, the same operation queues a remote obligation as well.
    Sandbox synced;
    Settings on = off;
    on.enabled = true;
    CHECK(saveSettings(synced.path("sync.conf"), on, error));
    CHECK(seedProfile(synced.profile(), "nihao", "你好"));
    Host syncedHost(synced.profile(), credentials);
    CHECK(syncedHost.load(error));
    outcome = syncedHost.clearLearning(clearError);
    CHECK(outcome.applied);
    CHECK(profileIsEmpty(synced.profile()));
    const std::string pending = synced.profile() + ".sync.pending";
    CHECK(fs::exists(pending));
    CHECK(!readText(pending).empty());
    // The queued transaction carries the clear flag: that is what the owning process later
    // completes against the remote snapshot, including history this device never downloaded.
    const std::string queue = readText(pending);
    CHECK(queue.size() > 16u);
}

void testClearWithNoServer() {
    Sandbox box;
    auto credentials = std::make_shared<FakeCredentials>();
    std::string error;
    // A host that has never had a server still clears: the clear is local and must not depend on
    // a configuration that cannot sync.
    Host host(box.profile(), credentials);
    CHECK(host.load(error));
    CHECK(seedProfile(box.profile(), "nihao", "你好"));
    std::string clearError;
    const auto outcome = host.clearLearning(clearError);
    check(outcome.applied, clearError.c_str());
    CHECK(profileIsEmpty(box.profile()));
}

// An installation that never enabled sync must be left bit for bit as it was: an upgrade that
// quietly added a sync settings file, an identity file or a lock file to the user's profile
// directory would show up in every diff, backup and packaging check of that directory.
void testNoFilesUntilConfigured() {
    Sandbox box;
    auto credentials = std::make_shared<FakeCredentials>();
    Host host(box.profile(), credentials);
    std::string error;
    CHECK(host.load(error));
    CHECK(!host.owner());
    CHECK(!fs::exists(box.path("sync.conf")));
    CHECK(!fs::exists(box.path("sync.device")));
    CHECK(!fs::exists(box.profile() + ".sync.owner"));
    CHECK(!fs::exists(box.path("sync.scopes")));

    // Saving an ordinary selection asks the host for a round on every commit (`request()` is the
    // one call the key path makes). That must not be what creates the exclusion, either: the
    // reported defect was exactly this -- an upgraded installation had no sync configuration and
    // still gained `<profile>.sync.owner` the first time a word was learned.
    host.start();
    host.request();
    host.requestSyncNow();
    CHECK(!host.owner());
    CHECK(!fs::exists(box.profile() + ".sync.owner"));
    CHECK(!fs::exists(box.path("sync.device")));
    CHECK(!fs::exists(box.path("sync.scopes")));

    // Saving an account is what creates them, and only then.
    Settings settings;
    settings.account = "alice";
    settings.serverUrl = "https://dav.example/dav";
    settings.enabled = true;
    CHECK(host.applySettings(settings, error));
    CHECK(fs::exists(box.path("sync.conf")));
    CHECK(fs::exists(box.path("sync.device")));
    CHECK(host.owner());
    std::array<uint8_t, kDeviceBytes> device{};
    bool present = false;
    CHECK(readDeviceFile(box.path("sync.device"), device, present, error));
    CHECK(present);
    CHECK(usableDevice(device));
}

void testDamagedSettingsReported() {
    Sandbox box;
    auto credentials = std::make_shared<FakeCredentials>();
    std::ofstream(box.path("sync.conf"), std::ios::trunc) << "Version=1\nServer=http://plain/x\n";
    Host host(box.profile(), credentials);
    std::string error;
    CHECK(!host.load(error));
    CHECK(!error.empty());
    // Nothing was replaced: the account the user typed is worth more than a clean start.
    CHECK(readText(box.path("sync.conf")).find("http://plain/x") != std::string::npos);
}

// ---------------------------------------------------------------- repeated clears (MYS-3178)

// The second review's first case, reproduced exactly: an installation that never configured sync
// learns a word, clears, learns another word and clears again. The second clear used to report
// `config` and leave the new word on disk, because the host minted a throwaway identity per call
// and the store then saw its own previous commit as another device's file.
//
// The sequence is run through `Host` with a credential store that has nothing, which is the state
// the review described. Every count below is read back off the disk, not out of memory.
void testRepeatedDefaultClear() {
    Sandbox box;
    auto credentials = std::make_shared<FakeCredentials>();
    Host host(box.profile(), credentials);
    std::string error;
    CHECK(host.load(error));
    CHECK(!host.settings().configured());

    // Round 1: the old word.
    CHECK(seedProfile(box.profile(), "nihao", "你好"));
    CHECK(!profileIsEmpty(box.profile()));
    std::string clearError;
    auto outcome = host.clearLearning(clearError);
    check(outcome.applied, clearError.c_str());
    CHECK(profileIsEmpty(box.profile()));

    // Round 2: a different word, then the default clear again. This is the one that used to fail.
    CHECK(seedProfile(box.profile(), "wu", "吴"));
    CHECK(!profileIsEmpty(box.profile()));
    clearError.clear();
    outcome = host.clearLearning(clearError);
    check(outcome.applied, clearError.c_str());
    CHECK(outcome.error == webdav::ErrorKind::None);
    CHECK(profileIsEmpty(box.profile()));

    // Learning after the second clear still lands: the clear must not leave the file in a shape the
    // writer refuses.
    CHECK(seedProfile(box.profile(), "ma", "马"));
    CHECK(!profileIsEmpty(box.profile()));

    // The identity the two clears used is a persisted one, not a throwaway: exactly one identity
    // file, and it is the one a later configuration adopts.
    std::array<uint8_t, kDeviceBytes> device{};
    bool present = false;
    CHECK(readDeviceFile(box.path("sync.device"), device, present, error));
    CHECK(present);
    CHECK(usableDevice(device));

    // Now configure a relationship for the first time. It must adopt that identity rather than
    // mint a second one, or the profile the clear wrote is refused as another device's.
    Settings settings;
    settings.account = "tester";
    settings.serverUrl = "https://127.0.0.1:9/dav";
    settings.directory = "chengyin/v1";
    settings.enabled = true;
    CHECK(host.applySettings(settings, error));
    std::array<uint8_t, kDeviceBytes> after{};
    bool stillPresent = false;
    CHECK(readDeviceFile(box.path("sync.device"), after, stillPresent, error));
    CHECK(stillPresent);
    CHECK(after == device);

    // And a clear issued AFTER sync was switched on still applies, with its remote obligation
    // queued. This is the "first enable then clear" half of the case.
    clearError.clear();
    outcome = host.clearLearning(clearError);
    check(outcome.applied, clearError.c_str());
    CHECK(profileIsEmpty(box.profile()));
    CHECK(outcome.pending.clearPending);
    CHECK(outcome.pending.needsUpload);
}

// The control the review described: skipping the first clear must still report the expected
// transient state rather than a configuration failure. A configured host whose server cannot be
// reached is "pending", never "config".
void testFirstEnableDoesNotReportConfig() {
    Sandbox box;
    auto credentials = std::make_shared<FakeCredentials>();
    Host host(box.profile(), credentials);
    std::string error;
    CHECK(host.load(error));
    CHECK(seedProfile(box.profile(), "wu", "吴"));

    Settings settings;
    settings.account = "tester";
    settings.serverUrl = "https://127.0.0.1:9/dav";
    settings.enabled = true;
    CHECK(host.applySettings(settings, error));
    CHECK(host.settings().configured());

    // The clear after the first enable is a local commit; the network part is only queued. It must
    // not report a configuration problem -- the configuration is exactly what was just saved.
    std::string clearError;
    const auto outcome = host.clearLearning(clearError);
    check(outcome.applied, clearError.c_str());
    CHECK(outcome.error == webdav::ErrorKind::None);
    CHECK(profileIsEmpty(box.profile()));
    CHECK(outcome.pending.clearPending);
    // The state the page reports for the queued obligation is "pending", not "configuration".
    CHECK(conditionForError(webdav::errorName(webdav::ErrorKind::Transient), false) ==
          Condition::Pending);
}

// A restart between two clears: the second process has never seen an identity in memory and has to
// find the persisted one. This is the shape a user produces by clearing today and again tomorrow.
void testClearSurvivesRestart() {
    Sandbox box;
    auto credentials = std::make_shared<FakeCredentials>();
    {
        Host first(box.profile(), credentials);
        std::string error;
        CHECK(first.load(error));
        CHECK(seedProfile(box.profile(), "nihao", "你好"));
        std::string clearError;
        CHECK(first.clearLearning(clearError).applied);
        CHECK(profileIsEmpty(box.profile()));
    }
    CHECK(seedProfile(box.profile(), "wu", "吴"));
    {
        Host second(box.profile(), credentials);
        std::string error;
        CHECK(second.load(error));
        std::string clearError;
        const auto outcome = second.clearLearning(clearError);
        check(outcome.applied, clearError.c_str());
        CHECK(profileIsEmpty(box.profile()));
    }
    // And a third clear, still in a process that loaded no identity (sync unconfigured), works too.
    CHECK(seedProfile(box.profile(), "ma", "马"));
    {
        Host third(box.profile(), credentials);
        std::string error;
        CHECK(third.load(error));
        std::string clearError;
        CHECK(third.clearLearning(clearError).applied);
        CHECK(profileIsEmpty(box.profile()));
    }
}

// A profile directory that really does belong to another installation is still refused: the
// protection this fix had to keep. Two identities, one transaction, must not be reconciled.
// The third review's first case, reproduced from its actual artefact: an installation upgraded from
// the `fdf0ac14` candidate. That candidate cleared learning on a never-configured install by minting a
// throwaway identity per call and recording it in the queue, and wrote NO identity file beside the
// profile. An upgraded copy therefore starts with a queue naming an identity nothing else knows.
//
// The fixture below is that directory, built the way the old candidate built it: a v2 transaction
// whose recorded device is a throwaway, a profile learned after that clear, and no `sync.device`.
// The new code must adopt the recorded identity, not mint a second one and then refuse its own queue.
void testUpgradeFromCandidateWithoutIdentityFile() {
    Sandbox box;
    auto credentials = std::make_shared<FakeCredentials>();
    const std::string profile = box.profile();
    std::string error;

    // A throwaway identity, exactly what the old candidate recorded.
    std::array<uint8_t, kDeviceBytes> legacy{};
    CHECK(freshDevice(legacy));
    // The profile the user had learned after that clear.
    CHECK(seedProfile(profile, "wu", "吴"));

    // The transaction: the same layout `FileStore` writes, with `legacy` as the recorded device.
    {
        webdav::LocalState state;
        state.profile = [&] {
            std::ifstream in(profile, std::ios::binary);
            return std::vector<uint8_t>{std::istreambuf_iterator<char>(in),
                                        std::istreambuf_iterator<char>()};
        }();
        state.device = legacy;
        state.source = legacy;
        state.hasDevice = true;
        state.pending.needsUpload = true;
        auto store = std::make_shared<webdav::FileStore>(profile);
        webdav::LocalState loaded;
        CHECK(store->load(loaded, error));
        // The transaction is committed against the revisions the load observed, the way a host does.
        state.profileRevision = loaded.profileRevision;
        state.queueRevision = loaded.queueRevision;
        CHECK(store->commit(state, error));
    }
    // The old candidate left no identity beside the profile. That is the whole point of the case.
    CHECK(!fs::exists(box.path("sync.device")));

    // Only a missing identity can be recovered from this queue. An existing but damaged
    // identity must survive for diagnosis, along with the learning the clear would remove.
    {
        const auto identityPath = box.path("sync.device");
        std::ofstream(identityPath, std::ios::binary) << "short";
        const auto before = readText(profile);
        const auto queue = readText(profile + ".sync.pending");
        Host host(profile, credentials);
        CHECK(host.load(error));
        CHECK(!host.clearLearning(error).applied);
        CHECK(!error.empty());
        CHECK(readText(identityPath) == "short");
        CHECK(readText(profile) == before);
        CHECK(readText(profile + ".sync.pending") == queue);
        fs::remove(identityPath);
    }

    // A fresh process, as after an upgrade: no in-memory identity, nothing to read.
    {
        Host host(profile, credentials);
        CHECK(host.load(error));
        std::string clearError;
        const auto outcome = host.clearLearning(clearError);
        check(outcome.applied, clearError.c_str());
        CHECK(profileIsEmpty(profile));
        // The adoption is what makes the second and further clears work as well.
        CHECK(seedProfile(profile, "ma", "马"));
        clearError.clear();
        const auto again = host.clearLearning(clearError);
        check(again.applied, clearError.c_str());
        CHECK(profileIsEmpty(profile));
    }
    // And an identity file now exists, holding the identity the legacy transaction named -- so a
    // later configure adopts it instead of inventing a third one.
    std::array<uint8_t, kDeviceBytes> written{};
    bool present = false;
    CHECK(readDeviceFile(box.path("sync.device"), written, present, error));
    CHECK(present);
    CHECK(written == legacy);

    // First configuration after the upgrade finds that same identity and does not rewrite it.
    {
        Host host(profile, credentials);
        CHECK(host.load(error));
        Settings settings;
        settings.account = "fixture";
        settings.serverUrl = "https://127.0.0.1:9/dav";
        settings.directory = "first";
        settings.enabled = true;
        CHECK(host.applySettings(settings, error));
        std::array<uint8_t, kDeviceBytes> after{};
        bool stillPresent = false;
        CHECK(readDeviceFile(box.path("sync.device"), after, stillPresent, error));
        CHECK(stillPresent);
        CHECK(after == legacy);
    }
}

void testForeignIdentityStillRefused() {
    Sandbox box;
    auto credentials = std::make_shared<FakeCredentials>();
    std::string error;
    Host host(box.profile(), credentials);
    CHECK(host.load(error));
    // Commit once so the transaction records an identity.
    CHECK(seedProfile(box.profile(), "nihao", "你好"));
    std::string clearError;
    CHECK(host.clearLearning(clearError).applied);
    // Replace the identity file with another installation's, as restoring a backup of a different
    // machine would.
    std::array<uint8_t, kDeviceBytes> foreign{};
    CHECK(freshDevice(foreign));
    std::array<uint8_t, kDeviceBytes> original{};
    bool present = false;
    CHECK(readDeviceFile(box.path("sync.device"), original, present, error));
    CHECK(present);
    while (foreign == original) { CHECK(freshDevice(foreign)); }
    CHECK(saveDeviceFile(box.path("sync.device"), foreign, error));

    // A clear now refuses instead of adopting the other identity's transaction, and the profile is
    // left exactly as it was.
    CHECK(seedProfile(box.profile(), "wu", "吴"));
    Host other(box.profile(), credentials);
    CHECK(other.load(error));
    clearError.clear();
    const auto outcome = other.clearLearning(clearError);
    CHECK(!outcome.applied);
    CHECK(outcome.error == webdav::ErrorKind::Config);
    CHECK(!clearError.empty());
    CHECK(!profileIsEmpty(box.profile()));
}

// ---------------------------------------------------------------- cross-process round state

// The second review's second case. The engine process runs the rounds; a terminal runs
// `chengyin-sync state` in a different process. The terminal cannot see the worker's memory, so the
// owner writes each finished round down and both report from that record plus the persisted queue.
//
// These checks drive the pieces that make that answer, with no network: the record's own round trip
// and the classification `SyncState` builds out of it.
void testRoundStateSurvivesProcesses() {
    Sandbox box;
    const std::string recordPath = box.profile() + ".sync.round";
    std::array<uint8_t, kDeviceBytes> device{};
    CHECK(freshDevice(device));
    // A round belongs to a relationship, so every read and write names one. Two scope words stand in
    // for two directories under one account.
    Settings here;
    here.account = "alice";
    here.serverUrl = "https://dav.example/dav";
    here.directory = "one";
    Settings elsewhere = here;
    elsewhere.directory = "two";
    const std::string scope = scopeId(here);
    const std::string otherScope = scopeId(elsewhere);
    CHECK(scope != otherScope);

    // No record yet: a fresh installation reports "nothing has run", not "another process has it".
    webdav::RoundRecord none;
    std::string error;
    CHECK(webdav::readRoundRecord(recordPath, scope, none, error));
    CHECK(!none.present);
    CHECK(!none.remoteReached());

    // A successful round, written by the owner.
    webdav::Status ok;
    ok.converged = true;
    ok.uploaded = true;
    ok.httpStatus = 207;
    ok.summary = "fixture-summary-119";
    ok.peersListed = 1;
    ok.peersMerged = 1;
    ok.rowsMerged = 3;
    CHECK(webdav::writeRoundRecord(recordPath, device, scope, ok, error));
    webdav::RoundRecord read;
    CHECK(webdav::readRoundRecord(recordPath, scope, read, error));
    CHECK(read.present);
    CHECK(read.device == device);
    CHECK(read.scope == scope);
    CHECK(read.error == "ok");
    CHECK(read.converged);
    CHECK(read.uploaded);
    CHECK(read.rowsMerged == 3u);
    CHECK(read.peersMerged == 1u);
    CHECK(read.remoteReached());
    // The file holds counters and fixed words; nothing the user typed can be in it.
    const std::string text = readText(recordPath);
    CHECK(text.find("Device=") != std::string::npos);
    CHECK(text.find("Scope=") != std::string::npos);
    // A random public device identifier can contain "119" in its hex digits.
    // Check the actual user-supplied values rather than a substring of the ID.
    CHECK(text.find(here.account) == std::string::npos);
    CHECK(text.find(here.serverUrl) == std::string::npos);
    CHECK(text.find(ok.summary) == std::string::npos);

    // The same record asked about ANOTHER relationship is "no round": that is the cross-scope leak
    // the first review found, where directory B reported directory A's success.
    webdav::RoundRecord crossed;
    CHECK(webdav::readRoundRecord(recordPath, otherScope, crossed, error));
    CHECK(!crossed.present);

    // An offline round: no answer at all. That is the one classification a later reader cannot
    // recover from the queue alone, so it has to be recorded.
    webdav::Status offline;
    offline.error = webdav::ErrorKind::Transient;
    offline.httpStatus = 0;
    CHECK(webdav::writeRoundRecord(recordPath, device, scope, offline, error));
    CHECK(webdav::readRoundRecord(recordPath, scope, read, error));
    CHECK(read.error == "transient");
    CHECK(read.unreachable);
    CHECK(!read.remoteReached());

    // A record written under another identity says nothing about this one: that is how a replaced
    // identity's round is kept from being reported as this device's.
    std::array<uint8_t, kDeviceBytes> other{};
    CHECK(freshDevice(other));
    while (other == device) { CHECK(freshDevice(other)); }
    CHECK(webdav::writeRoundRecord(recordPath, other, scope, ok, error));
    CHECK(webdav::readRoundRecord(recordPath, scope, read, error));
    CHECK(read.present);
    CHECK(!(read.device == device));

    // A record written before the scope was part of the format cannot be shown to belong to the
    // relationship being asked about, so it is not reported either.
    std::ofstream(recordPath, std::ios::trunc) << "ChengyinSyncRound=1\nDevice=" << webdav::hex(device)
                                              << "\nError=ok\nConverged=1\nUploaded=1\n";
    CHECK(webdav::readRoundRecord(recordPath, scope, read, error));
    CHECK(!read.present);

    // A damaged or foreign file is "no record", never an error the page has to report.
    std::ofstream(recordPath, std::ios::trunc) << "garbage\n";
    CHECK(webdav::readRoundRecord(recordPath, scope, read, error));
    CHECK(!read.present);
    std::filesystem::remove(recordPath);
    CHECK(webdav::readRoundRecord(recordPath, scope, read, error));
    CHECK(!read.present);
}

// The queue half of the same answer: `SyncState` has to distinguish "nothing owed" from "an upload
// is owed" and from "a clear is owed", reading the transaction rather than any process's memory.
// ---------------------------------------------------------------- scope isolation (3rd review)

void testInterruptedScopeMove(bool restoring) {
    Sandbox box;
    std::string error;
    Settings a;
    a.account = "fixture";
    a.serverUrl = "https://127.0.0.1:9";
    a.enabled = true;
    {
        Host owner(box.profile(), nullptr);
        CHECK(owner.load(error));
        CHECK(owner.applySettings(a, error));
        CHECK(owner.clearLearning(error).applied);
    }
    const auto queue = readText(box.profile() + ".sync.pending");
    auto parked = fs::path(box.path("sync.scopes")) / scopeId(a);
    fs::create_directories(parked);
    fs::rename(box.profile() + ".sync.pending", parked / "pending");
    // The owner exited between renames. The next process wants B in both cases.
    std::ofstream(box.profile() + ".sync.scope") << (restoring ? "+" : "-") << scopeId(a);
    Settings b = a;
    b.directory = "other";
    CHECK(saveSettings(box.path("sync.conf"), b, error));
    Host successor(box.profile(), nullptr);
    CHECK(successor.load(error));
    CHECK(!successor.syncState().pendingClear);
    CHECK(readText((parked / "pending").string()) == queue);
    CHECK(successor.applySettings(a, error));
    CHECK(successor.syncState().pendingClear);
}

void testUnboundLegacyQueue() {
    Sandbox box;
    std::string error;
    Settings a;
    a.account = "fixture";
    a.serverUrl = "https://127.0.0.1:9";
    a.enabled = true;
    {
        Host owner(box.profile(), nullptr);
        CHECK(owner.load(error));
        CHECK(owner.applySettings(a, error));
        CHECK(owner.clearLearning(error).applied);
    }
    const auto pending = readText(box.profile() + ".sync.pending");
    CHECK(fs::remove(box.profile() + ".sync.scope"));
    a.directory = "another";
    CHECK(saveSettings(box.path("sync.conf"), a, error));
    Host observer(box.profile(), nullptr);
    CHECK(observer.load(error, Host::Access::Observe));
    CHECK(!observer.syncState().pendingClear);
    CHECK(!fs::exists(box.profile() + ".sync.scope"));
    CHECK(readText(box.profile() + ".sync.pending") == pending);
    Host owner(box.profile(), nullptr);
    CHECK(owner.load(error));
    CHECK(!owner.syncState().pendingClear);
    CHECK(readText(box.path("sync.scopes/legacy/pending")) == pending);
}

void testOwnerHandoff(bool reload) {
    Sandbox box;
    std::string error;
    Settings a;
    a.account = "fixture";
    a.serverUrl = "https://127.0.0.1:9";
    a.enabled = true;
    CHECK(saveSettings(box.path("sync.conf"), a, error));
    Settings b = a;
    b.directory = "other";
    {
        Host owner(box.profile(), nullptr);
        CHECK(owner.load(error));
        CHECK(owner.clearLearning(error).applied);
        Host observer(box.profile(), nullptr);
        CHECK(observer.load(error));
        CHECK(!observer.owner());
        CHECK(observer.applySettings(b, error));
        CHECK(!observer.syncState().pendingClear);
        CHECK(!observer.syncState().ran);
        if (reload) { CHECK(owner.reloadFromDisk(error)); }
    }
    Host successor(box.profile(), nullptr);
    CHECK(successor.load(error));
    CHECK(!successor.syncState().pendingClear);
    CHECK(successor.applySettings(a, error));
    CHECK(successor.syncState().pendingClear);
    CHECK(successor.syncState().pendingUpload);
}

// The third review's second case: directory A syncs successfully, sync is switched off, the directory
// is changed to a B that has never run, and then the account changes as well. An independent
// `chengyin-sync state` reported A's `ok`/converged/uploaded for B and for the new account.
//
// The record now names the whole relationship, and `syncState` reads the queue of the ACTIVE scope
// (whose files `adoptScope` swapped) together with a record that must match it. Nothing here needs a
// network: what is asserted is which evidence each scope is allowed to see.
void testRoundStateIsScoped() {
    Sandbox box;
    auto credentials = std::make_shared<FakeCredentials>();
    Settings a;
    a.account = "alice";
    a.serverUrl = "https://dav.example/dav";
    a.directory = "one";
    // Sync stays OFF so no worker and no ownership election runs: this case is about which evidence
    // each relationship is allowed to read, and an owner's live round would be a different question.
    a.enabled = false;
    std::string error;
    CHECK(saveSettings(box.path("sync.conf"), a, error));

    // A has synced once: the queue is settled and the round is recorded as successful, which is what
    // the reviewer's directory A looked like after its upload.
    CHECK(seedProfile(box.profile(), "nihao", "你好"));
    std::array<uint8_t, kDeviceBytes> device{};
    {
        Host setup(box.profile(), credentials);
        CHECK(setup.load(error));
        std::string clearError;
        CHECK(setup.clearLearning(clearError).applied);
        bool present = false;
        CHECK(readDeviceFile(box.path("sync.device"), device, present, error));
        CHECK(present);
    }
    // Publish the settled transaction a converged round commits: nothing owed, upload acknowledged.
    {
        auto store = std::make_shared<webdav::FileStore>(box.profile());
        webdav::LocalState state;
        CHECK(store->load(state, error));
        state.pending.needsUpload = false;
        state.pending.clearPending = false;
        state.pending.hasUploadedDigest = true;
        CHECK(store->commit(state, error));
    }
    webdav::Status ok;
    ok.converged = true;
    ok.uploaded = true;
    ok.httpStatus = 207;
    CHECK(webdav::writeRoundRecord(box.profile() + ".sync.round", device, scopeId(a), ok, error));

    // Read from a separate host with no worker, which is exactly where `chengyin-sync state` stands.
    Host client(box.profile(), credentials);
    CHECK(client.load(error));
    auto state = client.syncState();
    CHECK(state.ran);
    CHECK(state.synced);
    CHECK(!state.pendingUpload);

    // Switch sync OFF and move to directory B, which has never run anything for this account --
    // exactly the reviewer's sequence. Sync stays off so no worker starts: a live round of B would
    // be B's own answer, and this case is about B not inheriting A's.
    Settings b = a;
    b.directory = "two";
    b.enabled = false;
    CHECK(client.applySettings(b, error));
    state = client.syncState();
    CHECK(state.configured);
    // The point of the review: B must NOT inherit A's successful round.
    CHECK(!state.ran);
    CHECK(!state.synced);
    CHECK(state.round.error.empty());
    // A's queue was parked with A rather than left in the active path, so B owes no *clear*. It does
    // owe an upload, and that is the correct answer rather than a leak: B has never synced while the
    // profile holds learning, so its own first round still has something to send.
    CHECK(!state.pendingClear);
    CHECK(state.pendingUpload);

    // Switch the account as well. C has never run anything either.
    Settings c = b;
    c.account = "bob";
    CHECK(client.applySettings(c, error));
    state = client.syncState();
    CHECK(!state.ran);
    CHECK(!state.synced);
    CHECK(state.round.error.empty());

    // Coming back through B to A finds A's round again, because the record and the parked queue both
    // belong to A's relationship. This is the "切回" half of the review.
    CHECK(client.applySettings(b, error));
    CHECK(client.applySettings(a, error));
    state = client.syncState();
    CHECK(state.ran);
    CHECK(state.round.error == "ok");
    CHECK(state.synced);
}

// A scope that has run gets its OWN round, distinct from the previous scope's. Without this the
// isolation above could be satisfied by simply never reporting anything.
void testScopeOwnRoundReplacesTheRecord() {
    Sandbox box;
    auto credentials = std::make_shared<FakeCredentials>();
    Settings a;
    a.account = "alice";
    a.serverUrl = "https://dav.example/dav";
    a.directory = "one";
    a.enabled = false;  // no worker, so the records below are the only rounds
    std::string error;
    CHECK(saveSettings(box.path("sync.conf"), a, error));

    Host host(box.profile(), credentials);
    CHECK(host.load(error));
    std::array<uint8_t, kDeviceBytes> device{};
    bool present = false;
    CHECK(readDeviceFile(box.path("sync.device"), device, present, error));
    CHECK(present);

    // A converged round for A.
    webdav::Status ok;
    ok.converged = true;
    ok.uploaded = true;
    ok.httpStatus = 207;
    CHECK(webdav::writeRoundRecord(box.profile() + ".sync.round", device, scopeId(a), ok, error));

    // B fails offline. Its record belongs to B, and B reports its own failure -- not A's ok.
    Settings b = a;
    b.directory = "two";
    CHECK(host.applySettings(b, error));
    {
        webdav::Status offline;
        offline.error = webdav::ErrorKind::Transient;
        offline.httpStatus = 0;
        CHECK(webdav::writeRoundRecord(box.profile() + ".sync.round", device, scopeId(b), offline,
                                       error));
    }
    auto state = host.syncState();
    CHECK(state.ran);
    CHECK(state.round.error == "transient");
    CHECK(state.offline);
    CHECK(!state.synced);

    // A credential lookup can fail before sending any HTTP request.
    webdav::Status missingCredential;
    missingCredential.error = webdav::ErrorKind::Auth;
    CHECK(webdav::writeRoundRecord(box.profile() + ".sync.round", device, scopeId(b),
                                   missingCredential, error));
    state = host.syncState();
    CHECK(state.ran && state.round.error == "auth");
    CHECK(!state.offline);

    webdav::Status unavailable;
    unavailable.error = webdav::ErrorKind::Transient;
    unavailable.httpStatus = 503;
    CHECK(webdav::writeRoundRecord(box.profile() + ".sync.round", device, scopeId(b),
                                   unavailable, error));
    state = host.syncState();
    CHECK(state.ran && state.round.error == "transient");
    CHECK(!state.offline);

    // Back on A: A's own record comes back with its scope, so A reports what A actually did -- not
    // B's failure, and not "nothing ever ran".
    CHECK(host.applySettings(a, error));
    state = host.syncState();
    CHECK(state.ran);
    CHECK(state.round.error == "ok");
    CHECK(state.synced);
}

// MYS-3186: a status read must not recover a finished transaction over learning made after it.
//
// The sequence is ordinary. Sync is never configured, so a default clear runs as this-device-only:
// the transaction records the pre-clear profile digest and commits an empty one. The user then
// re-learns the very word the clear removed.
//
// The defect: `FileStore::load` decided whether to finish an interrupted publish by comparing the
// profile with the pre-transaction digest alone. After a committed clear that digest is what a
// re-learned profile looks like again -- same rows, same length, same score -- so a plain status
// read (`chengyin-sync state`, or the settings page while another process owns the worker) wrote the
// cleared profile back over the word, and the round that followed uploaded the empty history.
//
// The fix: `commit` marks a transaction published only after the profile rename, and a published
// transaction is never recovered over. Contents still decide the interrupted case, which the
// companion test below covers.
void testStatusReadKeepsRelearnedWord() {
    Sandbox box;
    auto credentials = std::make_shared<FakeCredentials>();
    const std::string profile = box.profile();
    std::string error;

    // Learn, then clear with sync off. This is the transaction the review's directory holds.
    std::string preClear;
    {
        Host host(profile, credentials);
        CHECK(host.load(error));
        CHECK(!host.settings().configured());
        CHECK(seedProfile(profile, "ma", "马"));
        preClear = readText(profile);
        std::string clearError;
        const auto outcome = host.clearLearning(clearError);
        check(outcome.applied, clearError.c_str());
        CHECK(profileIsEmpty(profile));
    }
    CHECK(!preClear.empty());

    // Re-learn the word the clear removed. `preClear` is what the transaction captured, so this is
    // exactly the shape that used to be mistaken for an unfinished publish.
    CHECK(seedProfile(profile, "ma", "马"));
    CHECK(!profileIsEmpty(profile));
    const std::string learned = readText(profile);
    // The coincidence the defect needs: same size as the capture, so the length half of the old
    // test cannot tell them apart either.
    CHECK(learned.size() == preClear.size());

    // A status read from another process, with no worker and no round -- `chengyin-sync state`.
    // This is the exact operation that destroyed the word.
    {
        Host client(profile, credentials);
        CHECK(client.load(error));
        CHECK(!client.busy());
        const auto state = client.syncState();
        CHECK(!state.synced);
    }
    CHECK(readText(profile) == learned);
    CHECK(!profileIsEmpty(profile));

    // Restarting and reading again does not recover it either.
    for (int attempt = 0; attempt < 3; ++attempt) {
        Host restarted(profile, credentials);
        CHECK(restarted.load(error));
        const auto state = restarted.syncState();
        CHECK(!state.synced);
        CHECK(readText(profile) == learned);
        CHECK(!profileIsEmpty(profile));
    }

    // The queue still owes the upload, and what would be uploaded is the re-learned word rather
    // than the cleared history the defect put on the server.
    Settings settings;
    settings.account = "tester";
    settings.serverUrl = "https://127.0.0.1:9/dav";
    settings.directory = "first";
    settings.enabled = false;
    Host host(profile, credentials);
    CHECK(host.load(error));
    CHECK(host.applySettings(settings, error));
    const auto state = host.syncState();
    CHECK(state.pendingUpload);
    CHECK(!state.synced);
    CHECK(readText(profile) == learned);
}

// The complement: an interrupted publish is still finished. Without this, the fix above would be
// "stop recovering", and a crash between the queue and the profile rename would lose the clear the
// transaction committed.

// The compatibility boundary, stated as a test: a record written by a build that predates the
// publish protocol has no format byte, so its content is all a reader has. A crash it left behind is
// still recovered by the next committing open, and that open upgrades the record so the same
// directory is never re-judged against a profile the user has changed since.
void testLegacyRecordRecoversThenUpgrades() {
    Sandbox box;
    auto credentials = std::make_shared<FakeCredentials>();
    const std::string profile = box.profile();
    const std::string queuePath = profile + ".sync.pending";
    std::string error;

    Settings settings;
    settings.account = "tester";
    settings.serverUrl = "https://127.0.0.1:9/dav";
    settings.directory = "first";
    settings.enabled = false;
    std::string preClear;
    {
        Host host(profile, credentials);
        CHECK(host.load(error));
        CHECK(host.applySettings(settings, error));
        CHECK(seedProfile(profile, "ma", "马"));
        preClear = readText(profile);
        std::string clearError;
        CHECK(host.clearLearning(clearError).applied);
        CHECK(profileIsEmpty(profile));
    }
    // A crash this build's predecessor could have left: no protocol bytes, the metadata rename lost,
    // the profile still holding what the transaction started from.
    {
        writeQueue(queuePath, withoutProtocol(readQueue(queuePath)));
        std::ofstream restored(profile, std::ios::binary | std::ios::trunc);
        restored.write(preClear.data(), static_cast<std::streamsize>(preClear.size()));
    }
    CHECK(readText(profile) == preClear);
    // A committing open recovers it, exactly as the previous build did.
    {
        Host writer(profile, credentials);
        CHECK(writer.load(error));
        std::string clearError;
        CHECK(writer.clearLearning(clearError).applied);
        CHECK(profileIsEmpty(profile));
    }
    // So re-learning the same word is no longer at risk: a plain status read leaves it alone.
    CHECK(seedProfile(profile, "ma", "马"));
    const std::string relearned = readText(profile);
    {
        Host client(profile, credentials);
        CHECK(client.load(error));
        client.syncState();
        CHECK(readText(profile) == relearned);
    }
}

// The second review's first case, exactly as recorded: a single ENOSPC on the *last* rename of a
// successful clear, then the engine re-learns the word and a status read follows.
//
// The reviewer measured: clear exit 0, disk back to 1 after re-learning, then 0 after the status
// read, one PUT, server export 0 rows. The mechanism is that the clear left a record newer than the
// profile -- and the profile it captured, once the word is re-learned, is byte-identical to the file
// now on disk. Every content-based rule therefore calls that "an unfinished publish" and writes the
// cleared profile back.
//
// The fixture below reproduces that state directly: the record of an *applied* clear, with the
// profile restored to the bytes that record captured. A reader must leave it alone and simply say
// the queue owes an upload -- the state a failed final write legitimately leaves.
void testFailedLastWriteKeepsRelearnedWord() {
    Sandbox box;
    auto credentials = std::make_shared<FakeCredentials>();
    const std::string profile = box.profile();
    const std::string queuePath = profile + ".sync.pending";
    std::string error;

    Settings settings;
    settings.account = "tester";
    settings.serverUrl = "https://127.0.0.1:9/dav";
    settings.directory = "first";
    std::string captured;
    {
        Host host(profile, credentials);
        CHECK(host.load(error));
        CHECK(host.applySettings(settings, error));
        CHECK(seedProfile(profile, "wu", "\u5434"));
        captured = readText(profile);
    }
    // One of the clear's renames fails, the way the review injected ENOSPC. Which files reach the
    // disk is exactly what the commit order decides, and that is the point of the test.
    {
        auto store = std::make_shared<webdav::FileStore>(profile);
        webdav::SyncConfig config;
        config.serverUrl = settings.serverUrl;
        config.directory = settings.directory;
        std::array<uint8_t, kDeviceBytes> device{};
        bool present = false;
        CHECK(readDeviceFile(box.path("sync.device"), device, present, error));
        CHECK(present);
        config.device = device;
        webdav::SyncService service(config, store);
        service.setEnabled(false);
        // Obstruct the profile's temporary file, so that rename cannot land.
        const std::string obstruction = profile + ".tmp";
        CHECK(fs::create_directory(obstruction));
        const auto outcome = service.clearThisDeviceOnly();
        CHECK(!outcome.applied);
        CHECK(fs::remove(obstruction));
    }
    // Whatever landed, the word the user had must still be what a reader sees: either the clear did
    // not apply (nothing landed) or it did (everything landed). What must never happen is a reader
    // finishing a half-publish over the word -- which is what the record-first order produced.
    CHECK(readText(profile) == captured || profileIsEmpty(profile));
    const bool clearedApplied = profileIsEmpty(profile);
    if (!clearedApplied) {
        // Nothing was published, so nothing may be recovered later either.
        CHECK(readText(profile) == captured);
    }
    // Re-learn the word: this reproduces the captured bytes exactly, which is the coincidence every
    // content-only recovery rule mistakes for an unfinished publish.
    CHECK(seedProfile(profile, "wu", "\u5434"));
    const std::string learned = readText(profile);
    CHECK(learned == captured);
    // The review's sequence: three status reads, then a round's state. None may lose the word.
    for (int attempt = 0; attempt < 3; ++attempt) {
        Host client(profile, credentials);
        CHECK(client.load(error));
        CHECK(!client.syncState().synced);
        CHECK(readText(profile) == learned);
    }
    {
        Host host(profile, credentials);
        CHECK(host.load(error));
        CHECK(host.syncState().pendingUpload);
        CHECK(readText(profile) == learned);
    }
}

// The second review's second case: a refused snapshot was rewritten anyway.
//
// Take a directory in the middle of an interrupted publish (the record replaced, the metadata not),
// then present another installation's real identity to it. The refusal has to be byte-for-byte: the
// review measured all three files rewritten, and the cleared profile recovered over the word, both
// from `clear` (exit 1) and from a bare `state`.
void testRefusedSnapshotIsLeftByteForByte() {
    Sandbox box;
    auto credentials = std::make_shared<FakeCredentials>();
    const std::string profile = box.profile();
    const std::string queuePath = profile + ".sync.pending";
    std::string error;

    Settings settings;
    settings.account = "tester";
    settings.serverUrl = "https://127.0.0.1:9/dav";
    settings.directory = "first";
    settings.enabled = false;
    std::string preClear;
    {
        Host host(profile, credentials);
        CHECK(host.load(error));
        CHECK(host.applySettings(settings, error));
        CHECK(seedProfile(profile, "wu", "吴"));
        preClear = readText(profile);
        std::string clearError;
        CHECK(host.clearLearning(clearError).applied);
        CHECK(profileIsEmpty(profile));
    }
    // Make the snapshot one whose record is mid-publish, which is what the review constructed: a
    // record this build would only ever write after both payload files landed, paired with a profile
    // that still holds what that record captured. However it is read, the identity gate has to refuse
    // before touching it.
    {
        auto queue = readQueue(queuePath);
        queue[kFormatByte] = 0; // an older record: "verify me against content"
        writeQueue(queuePath, withCommitOrder(std::move(queue), 0));
        std::ofstream restored(profile, std::ios::binary | std::ios::trunc);
        restored.write(preClear.data(), static_cast<std::streamsize>(preClear.size()));
    }
    CHECK(readText(profile) == preClear);

    // Snapshot every byte of the directory, then present another installation's identity.
    std::map<std::string, std::string> before;
    for (const auto &entry : fs::directory_iterator(box.root)) {
        if (entry.is_regular_file()) { before[entry.path().filename().string()] = readText(entry.path().string()); }
    }
    CHECK(!before.empty());
    {
        std::array<uint8_t, kDeviceBytes> foreign{};
        CHECK(freshDevice(foreign));
        // Written the way a restored backup brings one: the file, without any transaction agreeing.
        CHECK(saveDeviceFile(box.path("sync.device"), foreign, error));
        std::map<std::string, std::string> withIdentity;
        for (const auto &entry : fs::directory_iterator(box.root)) {
            if (entry.is_regular_file()) {
                withIdentity[entry.path().filename().string()] = readText(entry.path().string());
            }
        }
        // `state` must refuse and change nothing.
        {
            Host client(profile, credentials);
            CHECK(client.load(error));
            const auto state = client.syncState();
            CHECK(!state.synced);
        }
        // `clear` must refuse with the configuration class and change nothing.
        {
            Host host(profile, credentials);
            CHECK(host.load(error));
            std::string clearError;
            const auto outcome = host.clearLearning(clearError);
            CHECK(!outcome.applied);
            CHECK(outcome.error == webdav::ErrorKind::Config);
        }
        // Byte for byte, every file the fixture had -- including the profile the recovery would
        // otherwise have overwritten.
        for (const auto &[name, bytes] : withIdentity) {
            CHECK(readText((box.root / name).string()) == bytes);
        }
        CHECK(readText(profile) == preClear);
        CHECK(!profileIsEmpty(profile));
    }
}

void testInterruptedPublishStillRecovers() {
    Sandbox box;
    auto credentials = std::make_shared<FakeCredentials>();
    const std::string profile = box.profile();
    const std::string queuePath = profile + ".sync.pending";
    std::string error;

    Settings settings;
    settings.account = "tester";
    settings.serverUrl = "https://127.0.0.1:9/dav";
    settings.directory = "first";
    settings.enabled = false;
    std::string preClear;
    std::vector<uint8_t> committedQueue;
    {
        Host host(profile, credentials);
        CHECK(host.load(error));
        CHECK(host.applySettings(settings, error));
        CHECK(seedProfile(profile, "ma", "马"));
        preClear = readText(profile);
        std::string clearError;
        check(host.clearLearning(clearError).applied, clearError.c_str());
        CHECK(profileIsEmpty(profile));
        committedQueue = readQueue(queuePath);
    }
    // The window an older build could leave: a record that describes the clear, with the profile
    // still holding what that record captured (the profile rename lost). This build writes the
    // record last, so it cannot produce this state -- but it can still meet it, and it still has to
    // finish it rather than drop an applied clear.
    {
        auto queue = committedQueue;
        queue[kFormatByte] = 0; // written by the record-first build
        writeQueue(queuePath, withCommitOrder(std::move(queue), 0));
        std::ofstream restored(profile, std::ios::binary | std::ios::trunc);
        restored.write(preClear.data(), static_cast<std::streamsize>(preClear.size()));
    }
    CHECK(readText(profile) == preClear);

    // A committing open finishes it: the empty profile is what the transaction committed.
    {
        Host writer(profile, credentials);
        CHECK(writer.load(error));
        std::string clearError;
        const auto outcome = writer.clearLearning(clearError);
        check(outcome.applied, clearError.c_str());
        CHECK(profileIsEmpty(profile));
    }
    // Learning made afterwards is not mistaken for an unfinished publish, no matter how closely it
    // resembles one: a reader never writes the profile from the record.
    CHECK(seedProfile(profile, "ma", "马"));
    const std::string relearned = readText(profile);
    {
        Host reader(profile, credentials);
        CHECK(reader.load(error));
        reader.syncState();
        CHECK(readText(profile) == relearned);
    }
}

// The third review's first case: the clear's *last* write fails and the pending clear must survive.
//
// The reviewer's harness obstructs the record's temporary file so its rename cannot land, then
// reopens the directory from an independent process. With the record written last, the payload was
// published without the flags and the reopening reported `clearPending=0` -- the clear was silently
// dropped, so the remote history was never cleared. `applied=1 error=ok clearPending=1` came from the
// in-memory result, which was true and useless.
//
// The record now lands first, so a failure after it cannot lose the flags. What the caller is told
// still has to be true, which is the other half of this test.
void testFailedPayloadWriteKeepsPendingClear() {
    Sandbox box;
    auto credentials = std::make_shared<FakeCredentials>();
    const std::string profile = box.profile();
    const std::string queuePath = profile + ".sync.pending";
    std::string error;

    Settings settings;
    settings.account = "tester";
    settings.serverUrl = "https://127.0.0.1:9/dav";
    settings.directory = "first";
    // Sync ON: the clear has to queue its remote half, which is the obligation the review saw dropped.
    settings.enabled = true;
    {
        Host host(profile, credentials);
        CHECK(host.load(error));
        CHECK(host.applySettings(settings, error));
        CHECK(seedProfile(profile, "wu", "\u5434"));
    }
    // The reviewer's injection: the record's rename cannot land.
    webdav::FileStore store(profile);
    const auto obstruction = store.pendingPath() + ".tmp";
    CHECK(fs::create_directory(obstruction));
    webdav::ClearOutcome outcome;
    {
        Host host(profile, credentials);
        CHECK(host.load(error));
        std::string clearError;
        outcome = host.clearLearning(clearError);
    }
    CHECK(fs::remove(obstruction));

    // Whatever it reports must be true on disk. A clear that could not be queued is not applied.
    CHECK(!outcome.applied);
    CHECK(!profileIsEmpty(profile));
    // Reopening an independent store must agree -- the reviewer's own check.
    {
        webdav::SyncConfig config;
        config.serverUrl = settings.serverUrl;
        config.directory = settings.directory;
        std::array<uint8_t, kDeviceBytes> device{};
        bool present = false;
        CHECK(readDeviceFile(box.path("sync.device"), device, present, error));
        CHECK(present);
        config.device = device;
        webdav::FileStore reopened(profile);
        webdav::SyncService service(config, std::make_shared<webdav::FileStore>(profile));
        const auto summary = service.summarize(device);
        CHECK(summary.recorded);
        // Nothing is owed by a clear that did not apply, and the word is still there to clear.
        CHECK(!profileIsEmpty(profile));
    }
    // The retry works: the user is not stuck.
    {
        Host host(profile, credentials);
        CHECK(host.load(error));
        std::string clearError;
        const auto retried = host.clearLearning(clearError);
        check(retried.applied, clearError.c_str());
        CHECK(profileIsEmpty(profile));
        CHECK(retried.pending.clearPending);
    }
    // And the obligation survives a restart, which is what the reviewer measured as 0.
    {
        webdav::SyncConfig config;
        config.serverUrl = settings.serverUrl;
        config.directory = settings.directory;
        std::array<uint8_t, kDeviceBytes> device{};
        bool present = false;
        CHECK(readDeviceFile(box.path("sync.device"), device, present, error));
        config.device = device;
        webdav::SyncService service(config, std::make_shared<webdav::FileStore>(profile));
        const auto summary = service.summarize(device);
        CHECK(summary.recorded);
        CHECK(summary.clearPending);
        CHECK(summary.pendingRounds != 0);
    }
    // The record on disk carries the flags, which is what every later process reads.
    const auto queue = readQueue(queuePath);
    CHECK(!queue.empty());
    CHECK((queue[kPendingHeaderAt + kDeviceBytes] & 0x2) != 0); // kFlagClearPending
}

// The third review's second case: a legitimate v1 queue was read past its end.
//
// A v1 record ends at 88 bytes -- the receipt fields only. The source identity and the metadata
// length are v2 fields, and reading them out of a v1 record read 16 bytes past the allocation
// (`webdav_sync.cpp:686`, confirmed under AddressSanitizer). Every installation upgrading from v1 had
// this path taken on its first open.
void testV1QueueIsReadByVersion() {
    Sandbox box;
    std::string error;
    const std::string profile = box.profile();
    // A well-formed v1 queue: header(16) device(16) flags(1) reserved(1) reserved(2) digest(32)
    // profile size(4) profile prefix(16).
    std::vector<uint8_t> queue(88, 0);
    std::memcpy(queue.data(), "MSWYQUE0", 8);
    queue[8] = 1; // version 1
    queue[9] = 0;
    for (size_t i = 16; i < 32; ++i) { queue[i] = static_cast<uint8_t>(0x40 + i); } // device
    queue[32] = 1; // needsUpload
    const auto sealed = withCommitOrder(queue, 0); // reseals the CRC
    writeQueue(profile + ".sync.pending", sealed);
    // A profile the queue's (zero-length) capture does not describe, so it must read as "upload it".
    CHECK(seedProfile(profile, "wu", "\u5434"));

    webdav::FileStore store(profile);
    webdav::LocalState state;
    CHECK(store.load(state, error)); // must not read past the record
    CHECK(state.hasDevice);
    CHECK(state.device[0] == queue[16]);
    CHECK(state.pending.needsUpload);
    // A v1 record carries no source identity and no metadata; neither is invented from past its end.
    CHECK(state.sync.empty());
    // The upgrade path: a commit rewrites the queue as v2 and the next load sees a payload.
    webdav::LocalState next = state;
    next.profile = {'M', 'S', 'W', 'Y', 'U', 'S', 'R', '2', 1, 2, 3};
    next.sync = {'M', 'S', 'W', 'Y', 'S', 'Y', 'N', '0', 7};
    next.pending = webdav::LocalState::Pending{};
    CHECK(store.commit(next, error));
    CHECK(readQueue(profile + ".sync.pending")[8] == 2u); // version 2 now
    webdav::FileStore reopened(profile);
    webdav::LocalState loaded;
    CHECK(reopened.load(loaded, error));
    CHECK(loaded.profile == next.profile);
    CHECK(loaded.sync == next.sync);
}

// MYS-3190: a recorded clear whose profile publish never landed.
//
// The review's two-device case, reduced to the storage layer it turns on. A sync-on clear succeeds
// as far as the record -- the record carries the clear flags and the empty profile -- and then the
// profile rename fails, so the disk still holds the pre-clear archive while the transaction
// describes the cleared one.
//
// What the baseline did with that directory: the next committing open read the record's flags,
// spent the clear over the peers, and published whichever profile happened to be on disk. Its own
// envelope then carried a clear mark above its own clock, which every peer refuses as
// contradictory, so both sides kept their counts while the device reported a completed clear.
//
// The fix rests on an invariant rather than on content: an envelope must satisfy
// `cleared_at <= clock`, and the metadata's clear mark comes from the record. A profile whose clock
// has fallen below that mark cannot be the history the transaction describes, so a committing open
// finishes the publish from the record. Learning only raises the clock, so re-learned learning is
// never mistaken for a stale profile -- which is the trap every content-based rule fell into.
void testStaleProfileUnderRecordedClearIsRecovered() {
    Sandbox box;
    auto credentials = std::make_shared<FakeCredentials>();
    const std::string profile = box.profile();
    const std::string queuePath = profile + ".sync.pending";
    std::string error;

    Settings settings;
    settings.account = "tester";
    settings.serverUrl = "https://127.0.0.1:9/dav";
    settings.directory = "first";
    settings.enabled = true; // sync on: the clear records a remote obligation too
    std::string preClear;
    std::vector<uint8_t> clearedQueue;
    {
        Host host(profile, credentials);
        CHECK(host.load(error));
        CHECK(host.applySettings(settings, error));
        CHECK(seedProfile(profile, "wu", "吴"));
        preClear = readText(profile);
        std::string clearError;
        CHECK(host.clearLearning(clearError).applied);
        CHECK(profileIsEmpty(profile));
        clearedQueue = readQueue(queuePath);
    }
    CHECK(!preClear.empty());
    CHECK(!clearedQueue.empty());
    // The record describes the clear; the profile is the one from before it. This is exactly what a
    // failure on the profile rename leaves behind, since the record is written first.
    {
        std::ofstream restored(profile, std::ios::binary | std::ios::trunc);
        restored.write(preClear.data(), static_cast<std::streamsize>(preClear.size()));
    }
    CHECK(readText(profile) == preClear);

    // A read-only open must not touch it: a status command is not where a publish is finished.
    {
        webdav::FileStore reader(profile);
        webdav::LocalState state;
        CHECK(reader.load(state, error, webdav::Opening::Read));
        CHECK(readText(profile) == preClear);
        // It still reports the recorded obligation, which is what it read.
        CHECK(state.pending.clearPending);
    }

    // A committing open finishes the publish from the record: the clear is what that transaction
    // committed, and the archive it describes is the one that belongs with the flags.
    {
        webdav::FileStore writer(profile);
        webdav::LocalState state;
        CHECK(writer.load(state, error));
        CHECK(profileIsEmpty(profile));
        CHECK(state.pending.clearPending);
        // The metadata the clear wrote is what makes the profile identifiable as stale, so the
        // recovery has to have kept it.
        CHECK(!state.sync.empty());
    }
    // Repeating the read is stable: the answer is a property of the files, not of a first pass.
    for (int attempt = 0; attempt < 3; ++attempt) {
        webdav::FileStore repeated(profile);
        webdav::LocalState state;
        CHECK(repeated.load(state, error));
        CHECK(profileIsEmpty(profile));
        CHECK(state.pending.clearPending);
    }

    // The complement the previous three reviews insisted on: learning made *after* the clear is
    // never recovered over. This is the case every content-based rule got wrong, and the reason the
    // rule above is an invariant rather than a comparison: the host continues from the archive on
    // disk, so a confirmation raises the clock past the record's clear mark and the test cannot
    // fire, however closely the bytes come to resemble the pre-clear ones.
    CHECK(learnOnTop(profile, "wu", "吴"));
    const std::string relearned = readText(profile);
    CHECK(!relearned.empty());
    for (int attempt = 0; attempt < 3; ++attempt) {
        webdav::FileStore reader(profile);
        webdav::LocalState read;
        CHECK(reader.load(read, error, webdav::Opening::Read));
        CHECK(readText(profile) == relearned);
        webdav::FileStore writer(profile);
        webdav::LocalState committed;
        CHECK(writer.load(committed, error));
        CHECK(readText(profile) == relearned);
        CHECK(committed.profile.size() == relearned.size());
    }
}

void testSyncStateClassification() {
    Sandbox box;
    auto credentials = std::make_shared<FakeCredentials>();
    Host host(box.profile(), credentials);
    std::string error;
    CHECK(host.load(error));

    // Nothing configured: nothing is owed and nothing has run.
    auto state = host.syncState();
    CHECK(!state.configured);
    CHECK(!state.ran);
    CHECK(!state.pendingUpload);
    CHECK(!state.pendingClear);

    Settings settings;
    settings.account = "tester";
    settings.serverUrl = "https://127.0.0.1:9/dav";
    settings.enabled = false;  // off: the clear is device-only
    CHECK(host.applySettings(settings, error));
    CHECK(seedProfile(box.profile(), "nihao", "你好"));
    std::string clearError;
    const auto cleared = host.clearLearning(clearError);
    check(cleared.applied, clearError.c_str());

    // With sync off, the device-only clear still queues its own upload but owes no remote clear.
    state = host.syncState();
    CHECK(state.configured);
    CHECK(state.pendingUpload);
    CHECK(!state.pendingClear);
    CHECK(!state.synced);

    // Switching sync on and clearing again adds the remote obligation.
    Settings on = settings;
    on.enabled = true;
    CHECK(host.applySettings(on, error));
    clearError.clear();
    CHECK(host.clearLearning(clearError).applied);
    state = host.syncState();
    CHECK(state.pendingUpload);
    CHECK(state.pendingClear);
    CHECK(!state.synced);

    // Learning after the clear keeps an upload owed; nothing here claims the server has it.
    CHECK(seedProfile(box.profile(), "wu", "吴"));
    state = host.syncState();
    CHECK(state.pendingUpload);
    CHECK(!state.synced);
}

} // namespace

int main() {
    testSettingsRoundTrip();
    testSettingsDefaults();
    testSettingsRejections();
    testAssessment();
    testIdentity();
    testSingleOwner();
    testScopeParking();
    testCredentialScoping();
    testCrossProcessSettingsAndRequest();
    testCredentialScopingByRelationship();
    testBackgroundCredentialSwitch();
    testDestroyDuringCredentialRead(false);
    testDestroyDuringCredentialRead(true);
    testLockedStore();
    testClearSemantics();
    testClearWithNoServer();
    testNoFilesUntilConfigured();
    testDamagedSettingsReported();
    // MYS-3178: the second review's two reproducible defects.
    testRepeatedDefaultClear();
    testFirstEnableDoesNotReportConfig();
    testClearSurvivesRestart();
    testForeignIdentityStillRefused();
    testRoundStateSurvivesProcesses();
    testUpgradeFromCandidateWithoutIdentityFile();
    testInterruptedScopeMove(false);
    testInterruptedScopeMove(true);
    testUnboundLegacyQueue();
    testOwnerHandoff(false);
    testOwnerHandoff(true);
    testRoundStateIsScoped();
    testScopeOwnRoundReplacesTheRecord();
    // MYS-3186: a status read must not recover a clear over learning made after it.
    testStatusReadKeepsRelearnedWord();
    testInterruptedPublishStillRecovers();
    // MYS-3186 second review: a failed final write, and a refusal that rewrote the snapshot.
    testFailedLastWriteKeepsRelearnedWord();
    testRefusedSnapshotIsLeftByteForByte();
    testLegacyRecordRecoversThenUpgrades();
    // MYS-3186 third review: a failed payload write must not drop the pending clear, and a v1 queue
    // must be parsed by its own version.
    testV1QueueIsReadByVersion();
    testFailedPayloadWriteKeepsPendingClear();
    // MYS-3190: a recorded clear whose profile publish never landed must be finished by the next
    // committing open rather than spent on an archive the peer refuses.
    testStaleProfileUnderRecordedClearIsRecovered();
    testSyncStateClassification();
    if (failures != 0) {
        std::printf("%d/%d checks failed\n", failures, checks);
        return 1;
    }
    std::printf("sync host: %d checks passed\n", checks);
    return 0;
}
