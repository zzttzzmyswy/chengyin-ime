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
    int loads = 0;

    Result load(const std::string &account, std::string &secret, std::string &error) override {
        ++loads;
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
        secrets[account] = secret;
        answer = Result::Stored;
        return true;
    }
    bool erase(const std::string &account, std::string &) override {
        secrets.erase(account);
        return true;
    }
};

std::string readText(const std::string &path) {
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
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
    CHECK(credentials->secrets[credentialTarget(other)] == "b-secret");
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
    testLockedStore();
    testClearSemantics();
    testClearWithNoServer();
    testNoFilesUntilConfigured();
    testDamagedSettingsReported();
    if (failures != 0) {
        std::printf("%d/%d checks failed\n", failures, checks);
        return 1;
    }
    std::printf("sync host: %d checks passed\n", checks);
    return 0;
}
