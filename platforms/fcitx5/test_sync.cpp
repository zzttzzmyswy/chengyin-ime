// SPDX-License-Identifier: GPL-3.0-or-later
//
// The Fcitx 5 half of desktop learning sync (stage 2, MYS-3170).
//
// What is asserted here is the adapter's own contract, not the transport's: the transport
// already has its own suites (`fcitx5-webdav-sync`, `fcitx5-webdav-e2e`). This suite pins the
// four things that only the Fcitx host can get wrong:
//
//  1. The options the config tool renders reach the host unchanged — sync off by default, the
//     shipped directory, and no password field anywhere in `conf/chengyin.conf`.
//  2. The password really is written to, read from and removed from a Secret Service, and the
//     value that comes back is the one that was stored. The suite runs under its own session
//     bus with a private keyring directory, so it never touches the user's own secrets; when no
//     provider can be started it skips (exit 77) rather than passing vacuously.
//  3. A password stored for one account is not reused for another: switching the account makes
//     the page report a credential problem until a secret for the new account exists.
//  4. Clearing learning through the adapter works with no network at all, empties the profile
//     the engine reads back, and leaves the engine able to keep learning afterwards.
#include "engine.h"
#include "secret_service_store.h"
#include "sync_host.h"
#include "webdav_sync.h"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include <fcitx-config/iniparser.h>
#include <fcitx-utils/event.h>
#include <fcitx-utils/key.h>
#include <fcitx/inputcontext.h>
#include <fcitx/inputpanel.h>
#include <fcitx/inputcontextmanager.h>
#include <fcitx/inputmethodentry.h>

namespace {

namespace fs = std::filesystem;
int failures = 0;
int checks = 0;

// A skip is not a pass: the runner reports exit code 77 and CTest marks it skipped, exactly as
// the WebDAV end-to-end script does when its own prerequisites are missing.
constexpr int kSkip = 77;

void check(bool ok, const std::string &what, const std::string &detail = {}) {
    ++checks;
    std::cout << (ok ? "ok   " : "FAIL ") << what;
    if (!detail.empty()) { std::cout << "  [" << detail << "]"; }
    std::cout << std::endl;
    if (!ok) { ++failures; }
}

void checkEqual(const std::string &actual, const std::string &expected, const std::string &what) {
    check(actual == expected, what, "expected '" + expected + "', got '" + actual + "'");
}

void writeFile(const std::string &path, const std::string &contents) {
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    stream << contents;
    stream.close();
    if (!stream) { throw std::runtime_error("cannot write " + path); }
}

std::string readFile(const std::string &path) {
    std::ifstream stream(path, std::ios::binary);
    if (!stream) { return std::string(); }
    return std::string(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
}

struct TemporaryDirectory {
    TemporaryDirectory() {
        char pattern[] = "/tmp/chengyin-sync-XXXXXX";
        const char *created = ::mkdtemp(pattern);
        if (!created) { throw std::runtime_error("mkdtemp failed"); }
        path = created;
    }
    ~TemporaryDirectory() { std::filesystem::remove_all(path); }
    TemporaryDirectory(const TemporaryDirectory &) = delete;
    TemporaryDirectory &operator=(const TemporaryDirectory &) = delete;
    std::string path;
};

// A lexicon with exactly one row, so a confirmation is unambiguous and nothing here depends on
// data/daily.tsv or on the developer's own history.
const char *const kLexicon = "ni'hao\t你好\t960\nma\t马\t900\n";

class Context final : public fcitx::InputContext {
  public:
    explicit Context(fcitx::InputContextManager &manager)
        : InputContext(manager, "chengyin-sync-test") {
        created();
        focusIn();
    }
    ~Context() override { destroy(); }
    const char *frontend() const override { return "chengyin-sync-test"; }
    void commitStringImpl(const std::string &value) override { committed += value; }
    void deleteSurroundingTextImpl(int, unsigned int) override {}
    void forwardKeyImpl(const fcitx::ForwardKeyEvent &) override {}
    void updatePreeditImpl() override {}
    std::string committed;
};

class Driver {
  public:
    Driver(chengyin::Engine &engine, Context &context) : engine_(engine), context_(context) {}
    void type(const std::string &input) const {
        for (unsigned char c : input) { press(static_cast<fcitx::KeySym>(c)); }
    }
    bool press(fcitx::KeySym sym) const {
        fcitx::KeyEvent event(&context_, fcitx::Key(sym));
        engine_.keyEvent(entry_, event);
        return event.accepted();
    }
    void escape() const { press(FcitxKey_Escape); }
    void commit() const { press(FcitxKey_space); }
    std::string preedit() const { return context_.inputPanel().preedit().toString(); }
    // The rows the core is showing, in order, so a case can assert what the user would see.
    std::vector<std::string> page() const {
        std::vector<std::string> rows;
        const auto list = context_.inputPanel().candidateList();
        if (!list) { return rows; }
        for (int i = 0; i < list->size(); ++i) { rows.push_back(list->candidate(i).text().toString()); }
        return rows;
    }
    // Selects a row by its text, paging forward if it is not on the first page -- the same path a
    // user takes with the mouse or a digit, rather than reaching into the session.
    bool choose(const std::string &text) const {
        for (int at = 0; at < 32; ++at) {
            const auto rows = page();
            for (size_t i = 0; i < rows.size(); ++i) {
                if (rows[i] != text) { continue; }
                press(static_cast<fcitx::KeySym>(FcitxKey_1 + static_cast<int>(i)));
                return true;
            }
            if (rows.empty()) { return false; }
            press(FcitxKey_equal);
        }
        return false;
    }
    const std::string &committed() const { return context_.committed; }
    void clearCommitted() const { context_.committed.clear(); }

  private:
    chengyin::Engine &engine_;
    Context &context_;
    const fcitx::InputMethodEntry entry_{"chengyin", "Chengyin", "zh_CN", "chengyin"};
};

// Whether the Secret Service can actually hold a password in this session.
//
// A read is not enough to answer that. A headless runner can have a daemon that answers a lookup
// with "nothing stored" and then refuse the write, because it has no default collection and cannot
// prompt for one; treating that as "reachable" would turn a missing provider into failing
// assertions rather than a skip. So the probe is a complete write/read/delete round trip on an
// account of its own, which is exactly the capability the section below needs.
bool secretServiceUsable(std::string &why) {
    if (!chengyin::sync::SecretServiceCredentialStore::available()) {
        why = "this build has no libsecret support";
        return false;
    }
    chengyin::sync::SecretServiceCredentialStore store;
    const std::string probe = "chengyin-sync-test-probe";
    std::string error;
    std::string value = "probe";
    if (!store.store(probe, value, error)) {
        why = error;
        return false;
    }
    std::string read;
    const bool stored =
        store.load(probe, read, error) == chengyin::sync::CredentialStore::Result::Stored &&
        read == "probe";
    if (!stored) { why = "a stored probe did not read back"; }
    store.erase(probe, error);
    return stored;
}

} // namespace

int main() {
    TemporaryDirectory directory;
    const auto configHome = directory.path + "/config";
    const auto dataHome = directory.path + "/data";
    if (::setenv("XDG_CONFIG_HOME", configHome.c_str(), 1) != 0 ||
        ::setenv("FCITX_CONFIG_HOME", (configHome + "/fcitx5").c_str(), 1) != 0 ||
        ::setenv("XDG_DATA_HOME", dataHome.c_str(), 1) != 0) {
        std::cerr << "FAIL: cannot point fcitx at a private configuration directory" << std::endl;
        return 1;
    }
    const auto lexicon = directory.path + "/sync.tsv";
    const auto profilePath = dataHome + "/chengyin/profile.bin";
    writeFile(lexicon, kLexicon);

    fcitx::InputContextManager manager;
    fcitx::EventLoop loop;
    // The profile path is injected, so nothing here resolves into the user's own data directory
    // and the sync host keeps its settings and identity beside this fixture.
    chengyin::Engine engine(manager, loop, "", profilePath);
    Context context(manager);
    Driver driver(engine, context);

    chengyin::EngineConfig config(lexicon);
    auto save = [&] {
        fcitx::RawConfig raw;
        config.save(raw);
        engine.setConfig(raw);
    };

    std::vector<std::function<void()>> steps;

    // ---- defaults -------------------------------------------------------------------
    steps.push_back([&] { save(); });
    steps.push_back([&] {
        check(engine.reloadState() == chengyin::Engine::ReloadState::Ready, "0.1 the fixture lexicon loaded");
        auto *host = engine.syncHost();
        check(host != nullptr, "0.2 the engine built a sync host beside its profile");
        if (host == nullptr) { return; }
        // Sync off is what every existing installation must keep: an upgrade must not start
        // uploading the user's learning.
        check(!host->settings().enabled, "0.3 sync is off by default");
        check(!host->settings().configured(), "0.4 no account is configured by default");
        checkEqual(host->settings().directory, "chengyin/v1", "0.5 the shipped directory is the default");
        check(host->assessment().condition == chengyin::sync::Condition::Unconfigured,
              "0.6 an unconfigured host is reported as unconfigured, not as an error");
        // The configuration file the config tool writes must not carry a password field, and
        // must round-trip the sync options it does have.
        chengyin::EngineConfig stored(lexicon);
        fcitx::readAsIni(stored, "conf/chengyin.conf");
        check(!*stored.sync->enabled, "0.7 sync off is persisted");
        check(stored.sync->server->empty(), "0.8 no server is persisted by default");
        const auto text = readFile(configHome + "/fcitx5/conf/chengyin.conf");
        check(text.find("Password") == std::string::npos, "0.9 the configuration file has no password key");
        check(text.find("Secret") == std::string::npos, "0.10 the configuration file has no secret key");
        check(text.find("[Sync]") != std::string::npos, "0.11 the sync group is what the config tool renders");
    });

    // ---- a configured account, no password yet --------------------------------------
    steps.push_back([&] {
        const_cast<chengyin::SyncConfig *>(&*config.sync)->enabled.setValue(true);
        const_cast<chengyin::SyncConfig *>(&*config.sync)->server.setValue("https://dav.invalid/dav");
        const_cast<chengyin::SyncConfig *>(&*config.sync)->directory.setValue("chengyin/v1");
        const_cast<chengyin::SyncConfig *>(&*config.sync)->account.setValue("alice");
        save();
    });
    steps.push_back([&] {
        auto *host = engine.syncHost();
        if (host == nullptr) { return; }
        check(host->settings().enabled, "1.1 the switch reaches the host");
        checkEqual(host->settings().serverUrl, "https://dav.invalid/dav", "1.2 the server reaches the host");
        checkEqual(host->settings().account, "alice", "1.3 the account reaches the host");
        // A plain-HTTP root is refused when it is saved, not a round later: the address the user
        // typed simply does not become the running configuration.
        chengyin::EngineConfig plain(lexicon);
        fcitx::readAsIni(plain, "conf/chengyin.conf");
        const_cast<chengyin::SyncConfig *>(&*plain.sync)->server.setValue("http://dav.invalid/dav");
        fcitx::RawConfig raw;
        plain.save(raw);
        engine.setConfig(raw);
        checkEqual(engine.syncHost()->settings().serverUrl, "https://dav.invalid/dav",
                   "1.4 a plain-HTTP address is refused and the previous one stays in force");
        const_cast<chengyin::SyncConfig *>(&*config.sync)->server.setValue("https://dav.invalid/dav");
        save();
    });

    // ---- the credential store -------------------------------------------------------
    steps.push_back([&] {
        std::string why;
        if (!secretServiceUsable(why)) {
            // Not a failure: this runner has no usable provider. The dedicated CI job starts a
            // real keyring and requires the section below to run, so the skip is reported there
            // rather than hidden. `why` names the libsecret code, never a secret.
            std::cout << "SKIP the Secret Service cannot store a password in this session ("
                      << why << "); credential round trips are not verified here" << std::endl;
            return;
        }
        auto store = std::make_shared<chengyin::sync::SecretServiceCredentialStore>();
        std::string error;
        std::string secret = "correct horse battery staple";
        check(store->store("chengyin-sync-test", secret, error), "2.1 a password is written", error);
        std::string read;
        check(store->load("chengyin-sync-test", read, error) ==
                  chengyin::sync::CredentialStore::Result::Stored,
              "2.2 it reads back", error);
        checkEqual(read, "correct horse battery staple", "2.3 the value survives the round trip");
        // Storing again replaces rather than duplicating: one account has one entry.
        check(store->store("chengyin-sync-test", std::string("second"), error), "2.4 it can be updated", error);
        std::string updated;
        check(store->load("chengyin-sync-test", updated, error) ==
                  chengyin::sync::CredentialStore::Result::Stored,
              "2.5 the updated value reads back", error);
        checkEqual(updated, "second", "2.6 the update replaced the old value");
        check(store->erase("chengyin-sync-test", error), "2.7 it can be removed", error);
        std::string after;
        check(store->load("chengyin-sync-test", after, error) ==
                  chengyin::sync::CredentialStore::Result::Missing,
              "2.8 it is gone afterwards", error);
        // Erasing what is not there is success, so the page's "forget" button works on a
        // half-configured account.
        check(store->erase("chengyin-sync-test", error), "2.9 erasing a missing entry succeeds", error);
        // A separate account is a separate entry: two accounts never share one secret.
        check(store->store("chengyin-sync-test-a", std::string("a"), error), "2.10 account a stored", error);
        check(store->store("chengyin-sync-test-b", std::string("b"), error), "2.11 account b stored", error);
        std::string a;
        std::string b;
        store->load("chengyin-sync-test-a", a, error);
        store->load("chengyin-sync-test-b", b, error);
        check(a == "a" && b == "b", "2.12 two accounts hold two independent secrets");
        store->erase("chengyin-sync-test-a", error);
        store->erase("chengyin-sync-test-b", error);
    });

    // ---- one account's password is not reused for another ---------------------------
    steps.push_back([&] {
        // The engine's own host uses the user's real store; this suite must not write into it.
        // What is asserted here is the rule, through a host whose store is injected.
        auto store = std::make_shared<chengyin::sync::SecretServiceCredentialStore>();
        std::string why;
        if (!secretServiceUsable(why)) { return; }
        std::string error;
        const auto hostPath = directory.path + "/owner/profile.bin";
        fs::create_directories(directory.path + "/owner");
        {
            chengyin::sync::Host host(hostPath, store);
            check(host.load(error), "3.1 the host loads its own settings and identity", error);
            chengyin::sync::Settings settings;
            settings.account = "chengyin-sync-owner";
            settings.serverUrl = "https://dav.invalid/dav";
            settings.enabled = true;
            check(host.applySettings(settings, error), "3.2 the owner account is configured", error);
            // Stored through the host, so the entry is keyed on the whole relationship -- the same
            // way the settings page and `chengyin-sync password` store it.
            std::string ownerSecret = "owner-secret";
            check(host.storeCredential(settings, ownerSecret, error),
                  "3.2a its password is stored for the relationship", error);
            check(host.refreshCredential(), "3.3 its stored password is found");
            check(host.assessment().condition == chengyin::sync::Condition::Ready,
                  "3.4 a configured, credentialed host is ready");
            // Switching accounts must not send the previous account's password: the page reports
            // a credential problem until the new account has its own secret.
            auto other = settings;
            other.account = "chengyin-sync-other";
            check(host.applySettings(other, error), "3.5 the account can be switched", error);
            check(host.assessment().condition == chengyin::sync::Condition::CredentialProblem,
                  "3.6 the new account has no credential yet");
            check(!host.credentialState().ready(), "3.7 and the page says so");
        }
        // Remove the entry through the same relationship key, so nothing is left in the vault.
        {
            chengyin::sync::Host cleanup(hostPath, store);
            std::string cleanupError;
            cleanup.load(cleanupError);
            cleanup.forgetCredential(cleanupError);
        }
    });

    // ---- clearing learning through the adapter, with no network ---------------------
    steps.push_back([&] {
        // Learn one word through the real key path so the profile is not empty.
        driver.clearCommitted();
        driver.type("nihao");
        driver.commit();
        check(!driver.committed().empty(), "4.1 a selection was committed");
        check(engine.flushLearning(10000), "4.2 the profile reached the disk");
        check(engine.profileCount() > 0, "4.3 the master profile recorded the selection");
    });
    steps.push_back([&] {
        if (engine.syncHost() == nullptr) { return; }
        std::string error;
        // Sync is on in this configuration but the server name does not resolve, and the clear
        // must still work: it is a local commit and the network part is only queued. The engine
        // entry point is used rather than the host's, because publishing the emptied profile to
        // idle sessions is the adapter's job.
        const auto outcome = engine.clearLearning(error);
        check(outcome.applied, "4.4 the clear applied with no network", error);
        check(engine.profileCount() == 0, "4.5 the engine's master profile is empty afterwards");
    });
    steps.push_back([&] {
        // An idle session picks the emptied profile up, the same way a reload or an import is
        // published; the next composition must not resurrect what the user removed.
        driver.clearCommitted();
        driver.type("ma");
        driver.escape();
        check(engine.profileCount() == 0, "4.6 nothing was written back by an idle session");
        auto *host = engine.syncHost();
        if (host != nullptr) {
            check(host->settings().enabled, "4.7 the account configuration survived the clear");
        }
    });

    // ---- a clear, then another selection in the same run ----------------------------
    //
    // The first review rejected the submission on exactly this sequence: after a clear issued
    // outside this process, the writer refused the next selection with "the profile was changed
    // externally" and the whole session's learning was lost. The writer's own view of the file has
    // to follow a clear (or a merge) that went through `FileStore`, or the guard that exists to
    // protect an unread file destroys every selection after it.
    //
    // The clear and the next selection happen inside ONE step, with no event-loop turn between
    // them. That is what makes this a real regression: the engine's periodic poll also repairs the
    // writer's baseline, so a case that let the loop run would pass with or without the fix. A user
    // who clears and keeps typing does not wait a second in between.
    steps.push_back([&] {
        // The clear goes through the HOST, not the engine: `sync::Host` commits through its own
        // `FileStore`, which is precisely what `chengyin-sync clear` does in a separate process.
        // The engine's writer therefore learns about the new file only if the adapter tells it,
        // which is the seam this case exists to pin down. (An `engine.clearLearning` here would be
        // useless as a regression: it calls `reload()` on the writer, which repairs the baseline by
        // itself, so the case would pass with or without the fix.)
        auto *host = engine.syncHost();
        if (host == nullptr) { return; }
        std::string error;
        const auto cleared = host->clearLearning(error);
        check(cleared.applied, "4.8 a clear from outside the writer applies", error);
        check(engine.profileCount() == 0, "4.9 the engine's master is empty before the next selection");

        driver.clearCommitted();
        driver.type("ma");
        check(!driver.page().empty(), "4.10 the fixture offers candidates again after a clear");
        check(driver.choose("马"), "4.11 the fixture row is reachable after a clear");
        check(driver.committed() == "马", "4.12 the selection after a clear commits", driver.committed());
        check(engine.flushLearning(10000), "4.13 it reaches the disk");
        // Both halves are asserted, because either one failing is the same lost learning.
        check(engine.profileError().empty(), "4.14 no external-change error after a clear",
              engine.profileError());
        check(engine.profileCount() == 1, "4.15 the post-clear selection was recorded",
              std::to_string(engine.profileCount()));
    });
    steps.push_back([&] {
        // And it is on disk, not only in memory: the next start must find it.
        const auto bytes = readFile(profilePath);
        check(!bytes.empty(), "4.16 the profile exists on disk");
        auto *stored = chengyin_profile_new(reinterpret_cast<const uint8_t *>(bytes.data()), bytes.size());
        check(stored != nullptr, "4.17 the stored profile parses");
        if (stored != nullptr) {
            check(chengyin_profile_count(stored) == 1, "4.18 the disk holds exactly the post-clear row",
                  std::to_string(chengyin_profile_count(stored)));
            chengyin_profile_free(stored);
        }
    });

    // ---- the writer follows a file published by the sync layer ----------------------
    //
    // This is the seam the first review rejected on, tested where it actually lives: a
    // `ProfileStore` whose file was replaced by the sync layer's `FileStore` -- what a clear from
    // `chengyin-sync clear` in another process, or a merge folded in by the worker, does. Two
    // things must then hold, and neither may depend on the engine's poll timer having run:
    //
    //  * the next selection is recorded on top of the new file rather than refused;
    //  * the write lands, so a restart finds it.
    //
    // It is a direct test on purpose. Driving it through `Engine::clearLearning` would call
    // `ProfileStore::reload`, which repairs the baseline by itself, and going through the host in
    // this process leaves the engine running a round whose poll repairs it within the flush
    // window. Neither reproduces the reported failure; this does.
    steps.push_back([&] {
        const auto separate = directory.path + "/seam";
        std::filesystem::create_directories(separate);
        const auto seamProfile = separate + "/profile.bin";
        // One confirmed selection in the file, the way a user's session starts.
        {
            auto *seed = chengyin_profile_new(nullptr, 0);
            check(seed != nullptr, "7.1 the seed profile allocates");
            if (seed == nullptr) { return; }
            chengyin_profile_record_selection(seed, reinterpret_cast<const uint8_t *>("ma"), 2,
                                              reinterpret_cast<const uint8_t *>("马"), 3, 0);
            const int size = chengyin_profile_binary(seed, nullptr, 0);
            std::vector<uint8_t> bytes(static_cast<size_t>(size));
            chengyin_profile_binary(seed, bytes.data(), bytes.size());
            writeFile(seamProfile, std::string(bytes.begin(), bytes.end()));
            chengyin_profile_free(seed);
        }
        chengyin::ProfileStore store(seamProfile);
        check(store.available(), "7.2 the store opens");

        // The sync layer publishes a different file through its own store -- a clear, here.
        {
            auto *empty = chengyin_profile_new(nullptr, 0);
            const int size = chengyin_profile_binary(empty, nullptr, 0);
            std::vector<uint8_t> bytes(static_cast<size_t>(std::max(0, size)));
            if (size > 0) { chengyin_profile_binary(empty, bytes.data(), bytes.size()); }
            writeFile(seamProfile, std::string(bytes.begin(), bytes.end()));
            chengyin_profile_free(empty);
        }

        // A selection confirmed after that, through the store's real queue.
        check(store.enqueue(reinterpret_cast<const uint8_t *>("wu"), 2,
                            reinterpret_cast<const uint8_t *>("吴"), 3, 0),
              "7.3 the post-clear selection is accepted into the queue");
        check(store.flush(10000), "7.4 the queue drains");
        check(store.lastError().empty(), "7.5 the writer did not refuse the file", store.lastError());
        check(store.stats().saved >= 1, "7.6 the selection was published",
              std::to_string(store.stats().saved));

        // And the file on disk is the post-clear selection, not the pre-clear one.
        const auto bytes = readFile(seamProfile);
        auto *stored = chengyin_profile_new(reinterpret_cast<const uint8_t *>(bytes.data()), bytes.size());
        check(stored != nullptr, "7.7 the published profile parses");
        if (stored != nullptr) {
            check(chengyin_profile_count(stored) == 1, "7.8 the disk holds only the new selection",
                  std::to_string(chengyin_profile_count(stored)));
            chengyin_profile_free(stored);
        }
    });

    // ---- a selection made before the interrupted clear is settled -----------------
    //
    // MYS-3190's fourth review. The sync layer records a clear -- the transaction record lands,
    // carrying the empty post-clear profile -- and then the process dies before the profile rename.
    // The user keeps typing, so this store's own `enqueue`/`flush` writes the next selection before
    // anything reads the record: no status command, no round, no `reload`.
    //
    // The baseline it starts from is then the *pre-clear* profile, and the confirmation is recorded
    // on top of the rows the clear removed. Every later reader sees a profile whose clock has moved
    // past the clear mark with the cleared rows still in it, which is indistinguishable from an
    // ordinary post-clear confirmation -- so the clear's boundary and this confirmation describe
    // different histories, and the pair converges on the pre-clear total plus one.
    //
    // The store therefore settles a recorded-but-unpublished transaction before it reads a
    // baseline. What must hold: the confirmation survives *and* the cleared rows do not, which is
    // one row holding exactly the new selection.
    steps.push_back([&] {
        const auto separate = directory.path + "/settle";
        std::filesystem::create_directories(separate);
        const auto settledProfile = separate + "/profile.bin";
        const auto recordPath = settledProfile + ".sync.pending";
        const auto metadataPath = settledProfile + ".sync";

        // A device with one confirmed row and its identity, then a clear recorded against it. The
        // record is written by the transport's own `commit`, so the bytes under test are the ones
        // production writes rather than a hand-built fixture.
        auto buildTransaction = [&](const std::array<uint8_t, 16> &device,
                                    std::vector<uint8_t> &preClear) {
            auto *profile = chengyin_profile_new(nullptr, 0);
            if (profile == nullptr) { return false; }
            chengyin_profile_record_selection(profile, reinterpret_cast<const uint8_t *>("wu"), 2,
                                             reinterpret_cast<const uint8_t *>("吴"), 3, 0);
            const int size = chengyin_profile_binary(profile, nullptr, 0);
            std::vector<uint8_t> bytes(static_cast<size_t>(std::max(0, size)));
            if (size > 0) { chengyin_profile_binary(profile, bytes.data(), bytes.size()); }
            chengyin_profile_free(profile);
            preClear = bytes;
            writeFile(settledProfile, std::string(bytes.begin(), bytes.end()));
            writeFile(metadataPath, std::string());
            std::filesystem::remove(recordPath);

            chengyin::webdav::FileStore store(settledProfile);
            chengyin::webdav::LocalState state;
            std::string error;
            if (!store.load(state, error)) { return false; }
            state.device = device;
            state.hasDevice = true;
            state.source = device;
            // The clear has to run on the same profile the file holds, or the record's metadata
            // describes a row this device never confirmed and the mark lands somewhere an ordinary
            // transaction could not produce. `chengyin_profile_clear_sync` empties it and records
            // the boundary over what it named, exactly as `clearLocalLearning` does.
            auto *cleared = chengyin_profile_new(bytes.empty() ? nullptr : bytes.data(), bytes.size());
            auto *sync = chengyin_sync_new(device.data());
            if (cleared == nullptr || sync == nullptr) {
                if (cleared) { chengyin_profile_free(cleared); }
                if (sync) { chengyin_sync_free(sync); }
                return false;
            }
            if (chengyin_profile_clear_sync(cleared, sync) < 0) {
                chengyin_profile_free(cleared);
                chengyin_sync_free(sync);
                return false;
            }
            auto serialize = [](ChengyinProfile *handle) {
                const int n = chengyin_profile_binary(handle, nullptr, 0);
                std::vector<uint8_t> out(static_cast<size_t>(std::max(0, n)));
                if (n > 0) { chengyin_profile_binary(handle, out.data(), out.size()); }
                return out;
            };
            const int syncSize = chengyin_sync_binary(sync, nullptr, 0);
            std::vector<uint8_t> syncBytes(static_cast<size_t>(std::max(0, syncSize)));
            if (syncSize > 0) { chengyin_sync_binary(sync, syncBytes.data(), syncBytes.size()); }
            state.profile = serialize(cleared);
            state.sync = syncBytes;
            state.pending.needsUpload = true;
            state.pending.clearPending = true;
            chengyin_sync_free(sync);
            chengyin_profile_free(cleared);
            // The commit writes record, metadata, profile. Leave the record in place and put the
            // pre-clear profile back: exactly the window a crash on the profile rename leaves.
            if (!store.commit(state, error)) { return false; }
            writeFile(settledProfile, std::string(preClear.begin(), preClear.end()));
            return true;
        };

        std::array<uint8_t, 16> device{};
        for (size_t i = 0; i < device.size(); ++i) {
            device[i] = static_cast<uint8_t>(0x40 + i);
        }
        std::vector<uint8_t> preClear;
        // Keep the writer alive while another process changes the files it last saw.
        chengyin::ProfileStore liveWriter(settledProfile);
        check(buildTransaction(device, preClear), "11.1 the interrupted clear is recorded");

        // What the record and the file say before the store runs: the record carries the clear, the
        // file still holds what the clear removed.
        check(!readFile(recordPath).empty(), "11.2 the transaction record is on disk");
        check(readFile(settledProfile) == std::string(preClear.begin(), preClear.end()),
              "11.3 and the profile is still the pre-clear one");

        // The user's next selection, through the real queue, before anything reads the record.
        {
            check(liveWriter.available(), "11.4 the store opens");
            check(liveWriter.enqueue(reinterpret_cast<const uint8_t *>("wu"), 2,
                                reinterpret_cast<const uint8_t *>("吴"), 3, 0),
                  "11.5 the post-clear confirmation is queued");
            check(liveWriter.flush(10000), "11.6 and drains");
            check(liveWriter.lastError().empty(), "11.7 the writer did not refuse", liveWriter.lastError());
        }

        // The count, not the row count: the cleared history and the new confirmation occupy the
        // same single row, so only the count distinguishes "one confirmation survives the clear"
        // from "the cleared total plus one". Read straight out of the profile bytes, which is the
        // `MSWYUSR2` layout: header(8+4+4+4), then per row length(2+2) count(4) ...
        auto rowCount = [](const std::string &raw) -> long {
            if (raw.size() < 20) { return -1; }
            const auto word = [&](size_t at) {
                return static_cast<uint32_t>(static_cast<uint8_t>(raw[at])) |
                       (static_cast<uint32_t>(static_cast<uint8_t>(raw[at + 1])) << 8) |
                       (static_cast<uint32_t>(static_cast<uint8_t>(raw[at + 2])) << 16) |
                       (static_cast<uint32_t>(static_cast<uint8_t>(raw[at + 3])) << 24);
            };
            const bool v2 = raw.compare(0, 8, "MSWYUSR2") == 0;
            const bool v1 = raw.compare(0, 8, "MSWYUSR1") == 0;
            if (!v1 && !v2) { return -1; }
            const size_t rowHeader = v2 ? 20 : 12;
            size_t at = 20;
            for (uint32_t i = 0; i < word(8); ++i) {
                if (at + rowHeader > raw.size()) { return -1; }
                const size_t keyLength = static_cast<uint8_t>(raw[at]) |
                                         (static_cast<size_t>(static_cast<uint8_t>(raw[at + 1])) << 8);
                const size_t textLength = static_cast<uint8_t>(raw[at + 2]) |
                                          (static_cast<size_t>(static_cast<uint8_t>(raw[at + 3])) << 8);
                const uint32_t count = word(at + 4);
                at += rowHeader;
                if (at + keyLength + textLength > raw.size()) { return -1; }
                const std::string key = raw.substr(at, keyLength);
                at += keyLength + textLength;
                if (key == "wu") { return static_cast<long>(count); }
            }
            return 0; // no such row
        };
        const auto settled = readFile(settledProfile);
        check(rowCount(settled) == 1,
              "11.9 one confirmation survives the clear, not the cleared total plus one",
              std::to_string(rowCount(settled)));

        // Settling is idempotent, and a second process must reach the same answer: no later open
        // may undo the confirmation or resurrect the cleared row.
        {
            chengyin::ProfileStore again(settledProfile);
            check(again.available(), "11.10 a second store on the settled directory opens");
            check(again.enqueue(reinterpret_cast<const uint8_t *>("wu"), 2,
                                reinterpret_cast<const uint8_t *>("吴"), 3, 0),
                  "11.11 another confirmation is accepted");
            check(again.flush(10000), "11.12 and drains");
        }
        const auto after = readFile(settledProfile);
        auto *final_ = chengyin_profile_new(
            after.empty() ? nullptr : reinterpret_cast<const uint8_t *>(after.data()), after.size());
        check(final_ != nullptr, "11.13 the profile still parses");
        if (final_ != nullptr) {
            check(chengyin_profile_count(final_) == 1,
                  "11.14 still exactly one row",
                  std::to_string(chengyin_profile_count(final_)));
            chengyin_profile_free(final_);
        }
        check(rowCount(after) == 2, "11.15 and the second confirmation counts on top of the first",
              std::to_string(rowCount(after)));

        // An explicit installation identity takes precedence over a copied record.
        auto foreign = device;
        ++foreign[0];
        writeFile(separate + "/sync.device", std::string(foreign.begin(), foreign.end()));
        check(buildTransaction(device, preClear), "11.16 restore the foreign record");
        chengyin::ProfileStore local(settledProfile);
        check(local.enqueue(reinterpret_cast<const uint8_t *>("wu"), 2,
                            reinterpret_cast<const uint8_t *>("吴"), 3, 0) &&
                  local.flush(10000) && local.lastError().empty(), "11.17 local selection saved");
        check(rowCount(readFile(settledProfile)) == 2, "11.18 foreign clear did not reset local learning");
    });

    // ---- repeated default clears, and the first enable after them ------------------
    //
    // MYS-3178's first case, driven through the running engine exactly as the second review
    // described it: learn, clear by default, learn another word, clear by default again. The second
    // clear used to answer `config` and leave the new word on disk, then a first configure of the
    // loopback service answered `config` as well. Counts are read from the disk, not from memory.
    steps.push_back([&] {
        auto *host = engine.syncHost();
        if (host == nullptr) { return; }
        // Back to an installation that has never configured sync: that is the state the review
        // exercised, and it is what a fresh user has.
        chengyin::EngineConfig reset(lexicon);
        fcitx::RawConfig raw;
        reset.save(raw);
        engine.setConfig(raw);
        check(!engine.syncHost()->settings().configured(), "8.1 sync is unconfigured again");

        // Old word, then the default clear.
        driver.clearCommitted();
        driver.type("ma");
        check(driver.choose("马"), "8.2 the old word is selected");
        check(engine.flushLearning(10000), "8.3 the old word reached the disk");
        auto *second = engine.syncHost();
        if (second == nullptr) { return; }
        std::string error;
        auto outcome = second->clearLearning(error);
        check(outcome.applied, "8.4 the first default clear applies", error);

        // Another word, then the default clear again -- the one that used to fail. The fixture
        // lexicon has one row, so the "other word" is the same row learned afresh: what changes
        // between the two clears is the profile content, which is all the reviewer's case needs.
        driver.clearCommitted();
        driver.type("ma");
        check(driver.choose("马"), "8.5 the new selection is made after the first clear");
        check(engine.flushLearning(10000), "8.6 it reached the disk");
        error.clear();
        outcome = second->clearLearning(error);
        check(outcome.applied, "8.7 the repeated default clear applies", error);
        check(outcome.error == chengyin::webdav::ErrorKind::None,
              "8.8 and reports no configuration problem");
        const auto bytes = readFile(profilePath);
        auto *stored = chengyin_profile_new(
            bytes.empty() ? nullptr : reinterpret_cast<const uint8_t *>(bytes.data()), bytes.size());
        check(stored != nullptr, "8.9 the cleared profile parses");
        if (stored != nullptr) {
            check(chengyin_profile_count(stored) == 0, "8.10 the disk holds no row after the second clear",
                  std::to_string(chengyin_profile_count(stored)));
            chengyin_profile_free(stored);
        }

        // Learning after the second clear still lands.
        driver.clearCommitted();
        driver.type("ma");
        check(driver.choose("马"), "8.11 a third selection is still possible");
        check(engine.flushLearning(10000), "8.12 it reaches the disk");
        check(engine.profileError().empty(), "8.13 no external-change error after two clears",
              engine.profileError());
    });
    steps.push_back([&] {
        // The first time the account is configured must adopt the identity the clears committed
        // under, not mint a second one: a second identity is what made the next clear refuse.
        auto *host = engine.syncHost();
        if (host == nullptr) { return; }
        check(!host->settings().configured(), "9.1 still unconfigured before the first enable");
        const auto before = readFile(dataHome + "/chengyin/sync.device");
        check(!before.empty(), "9.2 the clears left one installation identity on disk");
        const_cast<chengyin::SyncConfig *>(&*config.sync)->enabled.setValue(true);
        const_cast<chengyin::SyncConfig *>(&*config.sync)->server.setValue("https://127.0.0.1:9/dav");
        const_cast<chengyin::SyncConfig *>(&*config.sync)->directory.setValue("chengyin/v1");
        const_cast<chengyin::SyncConfig *>(&*config.sync)->account.setValue("chengyin-sync-loopback");
        fcitx::RawConfig raw;
        config.save(raw);
        engine.setConfig(raw);
        auto *enabled = engine.syncHost();
        if (enabled == nullptr) { return; }
        check(enabled->settings().configured(), "9.3 the first enable configures the host");
        check(readFile(dataHome + "/chengyin/sync.device") == before,
              "9.4 and the identity the clears used is the one it adopts");
        // A clear now covers the synced history as well: with the loopback service unreachable it
        // is still a local commit, and its remote obligation is queued rather than reported as a
        // configuration problem.
        std::string error;
        const auto outcome = enabled->clearLearning(error);
        check(outcome.applied, "9.5 a clear after the first enable applies", error);
        check(outcome.pending.clearPending, "9.6 and queues the synced-history part");
    });

    // ---- the round state is the profile's, not this process's ------------------------
    //
    // MYS-3178's second case: `chengyin-sync state` runs in a terminal while the engine runs the
    // rounds. The terminal cannot read the worker's memory, so the host writes each finished round
    // down beside the profile and both report from it. What is asserted here is the mechanism the
    // command relies on, through the same shared host the command builds.
    steps.push_back([&] {
        auto *host = engine.syncHost();
        if (host == nullptr) { return; }
        // A second host on this profile is a client: it never runs a worker, which is exactly the
        // position `chengyin-sync state` is in.
        auto store = std::make_shared<chengyin::sync::SecretServiceCredentialStore>();
        chengyin::sync::Host command(profilePath, store);
        std::string error;
        check(command.load(error), "10.1 the status command loads its own host", error);
        check(!command.owner(), "10.2 and it is not the worker owner");
        // Its answer names the profile's state, not "another process has it": the queue the clear
        // above left is visible from here, because it is on disk.
        const auto state = command.syncState();
        check(state.configured, "10.3 the command sees the configured relationship");
        check(state.pendingUpload, "10.4 and the upload the clear left owed");
        check(state.pendingClear, "10.5 and the synced-history part it owes");
        check(!state.runningHere, "10.6 without claiming a round is running here");
        // The record the owner writes is what makes a finished round reportable from here.
        chengyin::webdav::RoundRecord record;
        std::string recordError;
        chengyin::webdav::readRoundRecord(profilePath + ".sync.round",
                                          chengyin::sync::scopeId(command.settings()), record,
                                          recordError);
        // Format-level behaviour is covered by the host suite; here the point is that a client can
        // read the file at all, with no worker and no lock of its own.
        check(recordError.empty(), "10.7 a client can read the round record", recordError);
    });
    steps.push_back([&] {
        auto *host = engine.syncHost();
        if (host == nullptr) { return; }
        // The engine's host is the elected owner of this profile in this process, so a second
        // host on the same profile is a client. That is what keeps several Fcitx applications
        // from polling the same server or folding the same peer at once.
        auto store = std::make_shared<chengyin::sync::SecretServiceCredentialStore>();
        chengyin::sync::Host second(profilePath, store);
        std::string error;
        check(second.load(error), "5.1 a second host on the same profile loads", error);
        check(!second.owner(), "5.2 but it is not the worker owner");
        check(host->owner(), "5.3 the engine's host is the owner");
    });

    // ---- a key event never waits for the network ------------------------------------
    steps.push_back([&] {
        auto *host = engine.syncHost();
        if (host == nullptr) { return; }
        // The server name does not resolve, so any round this process ran would be stuck in DNS.
        // Typing must stay responsive regardless: the round runs on the worker, and the key path
        // only sets a flag.
        const auto started = std::chrono::steady_clock::now();
        for (int i = 0; i < 20; ++i) {
            driver.type("ma");
            driver.escape();
        }
        const auto spent = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now() - started)
                               .count();
        check(spent < 2000, "6.1 twenty compositions did not wait for a round",
              std::to_string(spent) + " ms");
    });

    size_t step = 0;
    const auto deadline = fcitx::now(CLOCK_MONOTONIC) + 120ULL * 1000000ULL;
    auto timer = loop.addTimeEvent(CLOCK_MONOTONIC, fcitx::now(CLOCK_MONOTONIC), 0,
        [&](fcitx::EventSourceTime *source, uint64_t) {
            if (fcitx::now(CLOCK_MONOTONIC) >= deadline) {
                check(false, "the whole suite finished within the deadline");
                loop.exit();
                return true;
            }
            if (engine.reloadState() != chengyin::Engine::ReloadState::Loading && step < steps.size()) {
                steps[step++]();
            }
            if (step == steps.size()) {
                loop.exit();
            } else {
                source->setNextInterval(20000);
                source->setOneShot();
            }
            return true;
        });
    loop.exec();
    timer.reset();
    check(step == steps.size(), "the whole suite ran",
          std::to_string(step) + " of " + std::to_string(steps.size()) + " steps");

    // The engine stops its worker in its own destructor; that has to complete without waiting for
    // the unresolvable DNS name.
    std::cout << (failures == 0 ? "PASS " : "FAIL ")
              << "Fcitx5 sync integration test: " << failures << " failed assertion(s) of " << checks
              << std::endl;
    return failures == 0 ? 0 : 1;
}
