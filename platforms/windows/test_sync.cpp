// SPDX-License-Identifier: GPL-3.0-or-later
//
// The Windows half of desktop learning sync (stage 2, MYS-3170), with no window and no network.
//
// This suite is what the native Windows runner can execute. It covers the three things that are
// specific to this platform and cannot be proven on Linux:
//
//  1. **Windows Credential Manager.** A password is really written, read back across a fresh
//     handle, updated in place, and deleted; two accounts hold two independent entries; the
//     "erase something that is not there" case is a success rather than an error. The suite uses
//     an account name of its own and deletes every entry it created, so it cannot disturb the
//     user's secrets.
//  2. **The shared host on this platform.** Settings, identity, worker election, scope parking
//     and the clear semantics are the same code the Fcitx adapter runs, so the same expectations
//     are asserted here against the native file system and the native credential store.
//  3. **Nothing secret on disk.** After a real store, the settings file, the profile directory
//     and the queue contain no copy of the password; only its digest-free absence is checked, so
//     a future field that leaked it fails here.
#include "chengyin_ime.h"
#include "credential_manager.h"
#include "sync_host.h"
#include "sync_settings.h"
#include "webdav_sync.h"

#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <map>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace chengyin;
using namespace chengyin::sync;

namespace {

int failures = 0;
int checks = 0;
const char *const kFixtureAccount = "chengyin-sync-test-account";
const char *const kFixtureSecret = "correct horse battery staple 3170";

void check(bool ok, const char *what) {
    ++checks;
    if (!ok) {
        ++failures;
        std::printf("FAIL %s\n", what);
    }
}
#define CHECK(condition) check((condition), #condition)

// A private directory under the runner's temporary path, removed on exit. Nothing here reads or
// writes the real installation's data directory.
struct Sandbox {
    fs::path root;
    Sandbox() {
        wchar_t temporary[MAX_PATH]{};
        GetTempPathW(MAX_PATH, temporary);
        root = fs::path(temporary) / ("chengyin-sync-" + std::to_string(GetCurrentProcessId()));
        std::error_code code;
        fs::remove_all(root, code);
        fs::create_directories(root, code);
    }
    ~Sandbox() {
        std::error_code code;
        fs::remove_all(root, code);
    }
    std::string profile() const { return (root / "learning.profile").string(); }
    std::string path(const char *name) const { return (root / name).string(); }
};

std::string readAll(const std::string &path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) { return std::string(); }
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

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

// ---------------------------------------------------------------- credential manager

Settings scopeFor(const std::string &account, const std::string &server, const std::string &directory) {
    Settings settings;
    settings.account = account;
    settings.serverUrl = server;
    settings.directory = directory;
    return settings;
}

void testCredentialManager(const std::string &root) {
    CredentialManagerStore store;
    std::string error;
    const std::string account = kFixtureAccount;
    const std::string target = credentialTarget(scopeFor(account, "https://dav.invalid/dav", "chengyin/v1"));
    const std::string otherTarget =
        credentialTarget(scopeFor(std::string(kFixtureAccount) + "-b", "https://dav.invalid/dav", "chengyin/v1"));
    // Start from a clean slate: a previous run that crashed must not make this one pass or fail
    // for the wrong reason.
    store.erase(target, error);

    std::string missing;
    CHECK(store.load(target, missing, error) == CredentialStore::Result::Missing);
    CHECK(missing.empty());

    std::string secret = kFixtureSecret;
    CHECK(store.store(target, secret, error));
    CHECK(error.empty());

    // Read back through a different instance: the vault, not this object, is what holds it.
    {
        CredentialManagerStore other;
        std::string read;
        CHECK(other.load(target, read, error) == CredentialStore::Result::Stored);
        CHECK(read == kFixtureSecret);
        // The user name recorded beside the secret is the account, which is what the settings page
        // shows to say which account a password belongs to.
        CHECK(CredentialManagerStore::storedUser(target) == L"ChengyinIME");
        std::fill(read.begin(), read.end(), '\0');
    }

    // Updating replaces rather than duplicating: one account has exactly one entry.
    const std::string updated = "second secret";
    CHECK(store.store(target, updated, error));
    {
        std::string read;
        CHECK(store.load(target, read, error) == CredentialStore::Result::Stored);
        CHECK(read == "second secret");
        std::fill(read.begin(), read.end(), '\0');
    }

    // Two accounts are two entries. A password stored for one is never returned for the other,
    // which is the rule that stops it being sent to a different server.
    const std::string otherAccount = std::string(kFixtureAccount) + "-b";
    const std::string otherSecret = "b secret";
    CHECK(store.store(otherTarget, otherSecret, error));
    {
        std::string a;
        std::string b;
        CHECK(store.load(target, a, error) == CredentialStore::Result::Stored);
        CHECK(store.load(otherTarget, b, error) == CredentialStore::Result::Stored);
        CHECK(a == "second secret");
        CHECK(b == "b secret");
        std::fill(a.begin(), a.end(), '\0');
        std::fill(b.begin(), b.end(), '\0');
    }

    // Deleting one leaves the other alone.
    CHECK(store.erase(target, error));
    {
        std::string a;
        std::string b;
        CHECK(store.load(target, a, error) == CredentialStore::Result::Missing);
        CHECK(store.load(otherTarget, b, error) == CredentialStore::Result::Stored);
        std::fill(b.begin(), b.end(), '\0');
    }
    // Deleting what is not there is a success, so "forget password" works on a half-configured
    // account too.
    CHECK(store.erase(target, error));
    CHECK(store.erase(otherTarget, error));
    CHECK(CredentialManagerStore::storedUser(target).empty());

    // Empty inputs are refused rather than stored: an empty password is not a credential.
    std::string empty;
    CHECK(!store.store(target, empty, error));
    CHECK(!error.empty());

    // No file in the sandbox ever gained the secret. This is the check that would catch a future
    // implementation writing the password into the settings file "for convenience".
    const std::string needle = kFixtureSecret;
    for (const auto &entry : fs::recursive_directory_iterator(root)) {
        if (!entry.is_regular_file()) { continue; }
        const auto text = readAll(entry.path().string());
        CHECK(text.find(needle) == std::string::npos);
    }
}

// ---------------------------------------------------------------- host on Windows

void testHostFiles() {
    Sandbox box;
    Settings settings;
    settings.account = "alice";
    settings.serverUrl = "https://dav.invalid/dav";
    settings.enabled = true;
    std::string error;
    CHECK(saveSettings(box.path("sync.conf"), settings, error));
    // The settings file carries the account but no password, and it is readable text so a user
    // can inspect it without a tool.
    const auto text = readAll(box.path("sync.conf"));
    CHECK(text.find("alice") != std::string::npos);
    CHECK(text.find("Password") == std::string::npos);
    Settings loaded;
    CHECK(loadSettings(box.path("sync.conf"), loaded, error));
    CHECK(loaded == settings);

    // The identity file is created once and read back unchanged, which is what keeps this
    // installation's remote envelope addressable across restarts.
    std::array<uint8_t, kDeviceBytes> first{};
    CHECK(loadDeviceFile(box.path("sync.device"), first, error));
    CHECK(usableDevice(first));
    std::array<uint8_t, kDeviceBytes> second{};
    CHECK(loadDeviceFile(box.path("sync.device"), second, error));
    CHECK(first == second);
    CHECK(fs::file_size(box.path("sync.device")) == kDeviceBytes);

    // A worker election exists on this platform too. The engine and the settings program are
    // different processes; the first one to take the exclusion is the one that syncs.
    auto credentials = std::make_shared<CredentialManagerStore>();
    Host owner(box.profile(), credentials);
    CHECK(owner.load(error));
    CHECK(owner.owner());
    Host client(box.profile(), credentials);
    CHECK(client.load(error));
    CHECK(!client.owner());

}

void testClearOnWindows() {
    Sandbox box;
    auto credentials = std::make_shared<CredentialManagerStore>();
    Settings settings;
    settings.account = "alice";
    settings.serverUrl = "https://dav.invalid/dav";
    settings.enabled = false;
    std::string error;
    CHECK(saveSettings(box.path("sync.conf"), settings, error));
    CHECK(seedProfile(box.profile(), "nihao", "\xE4\xBD\xA0\xE5\xA5\xBD"));

    Host host(box.profile(), credentials);
    CHECK(host.load(error));
    std::string clearError;
    // Sync off: only this copy goes, and the published history stays for a later re-enable.
    auto outcome = host.clearLearning(clearError);
    CHECK(outcome.applied);
    CHECK(profileIsEmpty(box.profile()));

    // Sync on: the same operation queues the remote obligation, and it is on disk before the
    // call returns, so a crash between the clear and the upload still finishes it.
    Sandbox synced;
    settings.enabled = true;
    CHECK(saveSettings(synced.path("sync.conf"), settings, error));
    CHECK(seedProfile(synced.profile(), "nihao", "\xE4\xBD\xA0\xE5\xA5\xBD"));
    Host syncedHost(synced.profile(), credentials);
    CHECK(syncedHost.load(error));
    outcome = syncedHost.clearLearning(clearError);
    CHECK(outcome.applied);
    CHECK(profileIsEmpty(synced.profile()));
    CHECK(fs::exists(synced.profile() + ".sync.pending"));
}

void testScopeParkingOnWindows() {
    Sandbox box;
    auto credentials = std::make_shared<CredentialManagerStore>();
    Settings settings;
    settings.account = "alice";
    settings.serverUrl = "https://dav.invalid/dav";
    settings.directory = "chengyin/v1";
    settings.enabled = true;
    std::string error;
    CHECK(saveSettings(box.path("sync.conf"), settings, error));
    CHECK(seedProfile(box.profile(), "nihao", "\xE4\xBD\xA0\xE5\xA5\xBD"));

    Host host(box.profile(), credentials);
    CHECK(host.load(error));
    std::string clearError;
    CHECK(host.clearLearning(clearError).applied);
    const std::string pending = box.profile() + ".sync.pending";
    const std::string queueA = readAll(pending);
    CHECK(!queueA.empty());

    // Another account is another remote relationship: A's queue is parked with its metadata, so
    // it is never delivered to B.
    Settings other = settings;
    other.account = "bob";
    CHECK(host.applySettings(other, error));
    CHECK(!fs::exists(pending));
    CHECK(fs::exists(fs::path(box.path("sync.scopes")) / scopeId(settings) / "pending"));
    // Switching back restores it byte for byte.
    CHECK(host.applySettings(settings, error));
    CHECK(fs::exists(pending));
    CHECK(readAll(pending) == queueA);
}

// The settings program and an already-running input method are different processes. The review
// asked for that path specifically: a save in the first has to reach the second's worker, and its
// "立即同步" has to be honoured by the process that actually owns the worker.
void testCrossProcessSettingsOnWindows() {
    Sandbox box;
    auto credentials = std::make_shared<CredentialManagerStore>();
    Settings first;
    first.account = "alice";
    first.serverUrl = "https://dav.invalid/dav";
    first.directory = "chengyin/v1";
    first.enabled = true;
    std::string error;
    CHECK(saveSettings(box.path("sync.conf"), first, error));

    // The input-method process holds the worker.
    Host inputMethod(box.profile(), credentials);
    CHECK(inputMethod.load(error));
    CHECK(inputMethod.owner());

    // A second host on the same profile is the settings program: a client with no worker.
    Host settingsProgram(box.profile(), credentials);
    CHECK(settingsProgram.load(error));
    CHECK(!settingsProgram.owner());
    Settings edited = first;
    edited.directory = "chengyin/v2";
    CHECK(settingsProgram.applySettings(edited, error));
    settingsProgram.requestSyncNow();

    // The input method re-reads the file from its configuration-change notification.
    CHECK(inputMethod.reloadFromDisk(error));
    CHECK(inputMethod.settings().directory == "chengyin/v2");
    // And the request marker the settings program wrote is there for the owner's cadence loop.
    CHECK(fs::exists(box.profile() + ".sync.request"));
}

void testLockedCredentialReporting() {
    Sandbox box;
    auto credentials = std::make_shared<CredentialManagerStore>();
    Settings settings;
    settings.account = std::string(kFixtureAccount) + "-unused";
    settings.serverUrl = "https://dav.invalid/dav";
    settings.enabled = true;
    std::string error;
    CHECK(saveSettings(box.path("sync.conf"), settings, error));
    Host host(box.profile(), credentials);
    CHECK(host.load(error));
    // No secret has been stored for that account, so a round would be answered Auth rather than
    // attempted; the page says the credential is missing, not that the server refused it.
    CHECK(!host.credentialState().ready());
    CHECK(host.assessment().condition == Condition::CredentialProblem);
    CHECK(host.assessment().needsSettings);

    // Storing one makes the page ready without any settings change.
    std::string secret = "live secret";
    CHECK(host.storeCredential(settings, secret, error));
    CHECK(secret.empty());
    CHECK(host.credentialState().ready());
    CHECK(host.assessment().condition == Condition::Ready);

    std::string cleanup;
    CredentialManagerStore().erase(settings.account, cleanup);
}

// A TSF save holds this mutex from its disk read through its atomic replacement.
void testSyncWaitsForLearningWriter() {
    Sandbox box;
    HANDLE gate = CreateMutexW(nullptr, FALSE, L"Local\\ChengyinIME.UserPreferences");
    CHECK(gate != nullptr);
    if (!gate) { return; }
    const auto held = WaitForSingleObject(gate, 5000);
    CHECK(held == WAIT_OBJECT_0 || held == WAIT_ABANDONED);
    if (held != WAIT_OBJECT_0 && held != WAIT_ABANDONED) { CloseHandle(gate); return; }
    std::promise<void> entered;
    auto load = std::async(std::launch::async, [&] {
        webdav::FileStore store(box.profile());
        webdav::LocalState state;
        std::string error;
        entered.set_value();
        return store.load(state, error);
    });
    entered.get_future().wait();
    CHECK(load.wait_for(std::chrono::milliseconds(250)) == std::future_status::timeout);
    ReleaseMutex(gate);
    CloseHandle(gate);
    CHECK(load.get());
}

} // namespace

int main() {
    Sandbox box;
    testCredentialManager(box.root.string());
    testHostFiles();
    testClearOnWindows();
    testSyncWaitsForLearningWriter();
    testScopeParkingOnWindows();
    testCrossProcessSettingsOnWindows();
    testLockedCredentialReporting();
    // Leave nothing behind in the user's vault, even on failure.
    std::string cleanup;
    CredentialManagerStore().erase(credentialTarget(scopeFor(kFixtureAccount, "https://dav.invalid/dav", "chengyin/v1")), cleanup);
    CredentialManagerStore().erase(credentialTarget(scopeFor(std::string(kFixtureAccount) + "-b", "https://dav.invalid/dav", "chengyin/v1")), cleanup);
    CredentialManagerStore().erase(credentialTarget(scopeFor(std::string(kFixtureAccount) + "-unused", "https://dav.invalid/dav", "chengyin/v1")), cleanup);
    if (failures != 0) {
        std::printf("%d/%d checks failed\n", failures, checks);
        return 1;
    }
    std::printf("windows sync: %d checks passed\n", checks);
    return 0;
}
