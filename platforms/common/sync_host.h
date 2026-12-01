// SPDX-License-Identifier: GPL-3.0-or-later
//
// The host half of desktop learning sync (stage 2, MYS-3170).
//
// `webdav_sync.cpp` is the transport: HTTPS, retries, the device envelope, one atomic local
// commit. `sync_settings.cpp` is the saved configuration and the installation identity. This
// file is what a settings page and an input-method process actually talk to, and it owns the
// decisions neither of those may make on its own:
//
//  1. **Which process runs the worker.** A TSF installation runs one process per application
//     that loaded the DLL, and Fcitx runs one plugin process per session; letting each of them
//     poll a WebDAV server would multiply the traffic and have several fold the same peer into
//     one profile at once. One process per user session therefore holds a named exclusion and
//     runs the only worker; the others keep reading the merged profile from disk through the
//     channel their platform already has (`LearningEpoch` on Windows, `ProfileStore::reload`
//     on Fcitx).
//
//  2. **Which account and directory a pending queue belongs to.** Changing either one starts a
//     different remote relationship, so the local sync metadata and the to-do queue are parked
//     under the scope they were written for and restored when that scope comes back. A
//     half-finished upload to account A is never delivered to account B, and switching back to
//     A resumes it.
//
//  3. **What "clear learning records" means.** With sync off it empties this copy only. With
//     sync on it is one operation over this copy *and* the synced history of the same scope,
//     exactly as the product decision on MYS-3145 states. Both are local commits; the network
//     part is queued for the process that holds the worker, so a clear works while offline.
//
//  4. **When learning may be merged.** Never on the thread that handled a keystroke. The only
//     entry points that touch the network are `request()` (non-blocking) and the worker.
//
// Every rule here is platform-neutral, so Windows and Fcitx 5 are verified by the same tests
// (`tests/sync_host_unit.cpp`) and cannot drift apart. The only platform-specific piece is the
// credential store, which is injected.
#pragma once

#include "sync_settings.h"
#include "webdav_sync.h"

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace chengyin {
namespace sync {

// The platform credential store: Windows Credential Manager, or the Secret Service on Linux.
// Only the secret is stored; the account is the store key, so two accounts never share an entry
// and changing the account cannot overwrite the old one.
//
// Every implementation keeps the secret out of `error` and out of any log line, and reports a
// locked or unreadable store as `Locked`/`Failed` rather than as "no password", so the settings
// page can say "unlock the keyring" instead of "wrong password".
class CredentialStore {
  public:
    virtual ~CredentialStore() = default;
    enum class Result {
        Stored,  // the secret is in `secret`
        Missing, // nothing is stored for this target
        Locked,  // the store exists but could not be read (locked, denied)
        Failed,  // an unexpected storage error
    };
    // `target` is what `sync::credentialTarget` builds from the whole sync relationship -- server,
    // directory and account -- so a password saved for one relationship is never offered to
    // another that happens to use the same account name.
    virtual Result load(const std::string &target, std::string &secret, std::string &error) = 0;
    virtual bool store(const std::string &target, const std::string &secret,
                       std::string &error) = 0;
    virtual bool erase(const std::string &target, std::string &error) = 0;
};

// The settings page's view of one account's stored secret. Never holds the secret itself.
struct CredentialState {
    CredentialStore::Result result = CredentialStore::Result::Missing;
    bool ready() const { return result == CredentialStore::Result::Stored; }
    // Fixed Chinese text; never the platform store's own error text, which could name a path,
    // a collection or an attribute.
    std::string headline() const;
};

// What the last round of THIS sync relationship did, wherever it ran.
//
// A desktop sync has no single process that always knows the answer: the TSF service owner runs the
// rounds while the settings program asks, and on Fcitx the plugin runs them while `chengyin-sync
// state` asks from a terminal. The owning process therefore writes each finished round down beside
// the profile, and every process reports from that record plus the persisted queue. The result is
// one answer, not "another process has it".
struct SyncState {
    // No account is configured, or sync is switched off: nothing is owed and nothing has run.
    bool configured = false;
    bool enabled = false;
    // Whether a round has ever been recorded for this relationship.
    bool ran = false;
    // A round is running (or queued) in THIS process.
    bool runningHere = false;
    // The persisted queue still owes an upload or a clear.
    bool pendingUpload = false;
    bool pendingClear = false;
    // The last recorded round found the server unreachable.
    bool offline = false;
    // The last recorded round finished and nothing is owed.
    bool synced = false;
    // The recorded round, when there is one; counters and a fixed word only.
    webdav::RoundRecord round;
};

// One host per process. The constructor performs no I/O; `load()` is what reads the files.
class Host {
  public:
    // `profilePath` is the learning profile this host syncs (`learning.profile` on Windows,
    // `profile.bin` on Fcitx); the settings, identity and parked scopes live beside it.
    //
    // `caBundle` is empty in every shipped build, which means the platform trust store. It exists
    // because the transport seam already allows a private CA (`webdav::SyncConfig::caBundlePath`)
    // and an isolated fixture on the loopback interface needs exactly that: the task card forbids
    // pointing a test at a real server, so the certificate a test trusts has to be injectable.
    // It is never read from a file the user can edit, so it cannot be turned into a way to weaken
    // certificate checking in production -- `webdav_winhttp.cpp` ignores it and always uses the
    // machine store.
    Host(std::string profilePath, std::shared_ptr<CredentialStore>, std::string caBundle = {});
    ~Host();
    Host(const Host &) = delete;
    Host &operator=(const Host &) = delete;

    // Reads the saved settings, takes the session-wide worker exclusion and builds the transport.
    //
    // An installation that has never configured sync is left exactly as it was: no settings file,
    // no identity file, no lock file and no worker. An upgrade therefore puts nothing new in the
    // user's profile directory, and the identity is minted the first time sync is actually saved
    // and switched on. False only when a file that does exist is damaged, in which case the caller
    // keeps everything as it was and reports `error`, which is fixed text.
    bool load(std::string &error);

    const Settings &settings() const { return settings_; }
    // Drives the settings page. Reads only in-memory state: no network, no credential store.
    Assessment assessment() const;
    // The newest round's outcome in THIS process; false when this process has not run one.
    bool lastStatus(webdav::Status &out) const;
    // The profile's last round, whoever ran it: this process's own result when it has one, else
    // the record the owner wrote beside the profile. This is what a status command reports, so a
    // command line and the settings page cannot disagree about what happened.
    SyncState syncState();
    // The last credential store answer, refreshed by `refreshCredential()`.
    CredentialState credentialState() const;

    // Persists the settings, parks/restores the pending queue when the scope changed and
    // reconfigures the worker. False when the file could not be written, in which case nothing
    // changed. Never reads the credential store and never performs a request.
    bool applySettings(const Settings &, std::string &error);
    // Stores the secret for `scope`'s relationship; `secret` is wiped before returning either way.
    // The caller passes the settings the secret belongs to, which is what keeps two relationships
    // that share an account name apart.
    bool storeCredential(const Settings &scope, std::string &secret, std::string &error);
    // Removes the configured relationship's stored secret. The rest of the settings stay, so the
    // page shows "no credential" rather than losing the server address the user typed.
    bool forgetCredential(std::string &error);
    // Whether the configured relationship has a stored secret, without changing anything. Used by
    // the Fcitx command-line entry point to report status for a scope other than the active one.
    bool hasCredential(const Settings &scope);
    // Reads the configured account's secret once and remembers only whether it was usable.
    bool refreshCredential();

    // Starts the worker when this process holds the exclusion, sync is on and an account is
    // configured. Safe to call repeatedly; a client process simply never starts one.
    void start();
    // Stops and joins this host's worker. Bounded by one in-flight request.
    void stop();
    // Asks for a round in THIS process. Non-blocking and coalescing; a no-op on a client process.
    // Called on the learning-save path, which must never write a file.
    void request();
    // Asks for a round in whichever process owns the worker, including another one: "立即同步" from
    // the settings program has to reach the application that loaded the input method, which is
    // usually the owner. Writes one small marker file and consumes it in the owner's cadence loop.
    void requestSyncNow();
    // Writer thread: wake the elected host after the learning transaction reaches disk.
    void notifyLearningSaved();
    // Re-reads the saved settings and reconfigures. The settings program and the input method are
    // different processes, so an edit made in the first has to reach the second's worker: the
    // platform calls this from its existing configuration-change notification.
    bool reloadFromDisk(std::string &error);
    // True while a round is running or queued in this process.
    bool busy() const;

    // Empties this copy's learning and, with sync on, queues the same clear for the synced
    // history of this scope. Bounded local work only: no request happens here.
    //
    // A clear works on an installation that never configured sync, and repeated clears keep
    // working. The identity it commits under is this installation's persisted one, created on the
    // first commit for the active scope -- so a later configure finds the same identity instead of
    // minting a second one and rejecting the file the clear wrote as another device's.
    webdav::ClearOutcome clearLearning(std::string &error);

    // Called on the worker after a round that changed this device's learning — rows merged from a
    // peer, or a clear another device propagated — so the host can publish the new snapshot to
    // its own readers. It runs on the sync worker, never on a key event, and must not block: the
    // Windows adapter advances the learning generation (which every process polls) and the Fcitx
    // adapter leaves it unset because its engine already polls the file.
    void setMergeObserver(std::function<void()> observer);

    // True when this process holds the session-wide worker exclusion.
    bool owner() const { return owner_; }
    // Where the active sync state lives, for diagnostics and for tests.
    const std::string &activeSyncPath() const { return syncPath_; }
    const std::string &profilePath() const { return profilePath_; }

  private:
    // Builds the transport and service for the current settings. Stops any previous one.
    void reconfigure();
    // Parks the outgoing scope's files and restores the incoming one's.
    void adoptScope();
    // The identity a local commit uses: the in-memory one when this host already has it, otherwise
    // one read from -- or created in -- the identity file. A clear runs without `load()`, so it
    // reaches this too. False with fixed-text `error` when the file exists but is not a usable
    // identity, which is reported rather than replaced.
    bool commitIdentity(std::array<uint8_t, kDeviceBytes> &out, std::string &error);
    // The identity the active scope's transaction records, read without committing anything. This is
    // what lets an installation upgraded from a candidate that wrote no identity file adopt the one
    // its own queue already names, instead of minting a second identity that queue would be refused
    // under. `present` false means the scope has never committed (or wrote no identity at all).
    bool readRecordedIdentity(std::array<uint8_t, kDeviceBytes> &out, bool &present,
                              std::string &error);
    // Where the owner publishes each finished round for the other processes to read.
    std::string roundRecordPath() const { return profilePath_ + ".sync.round"; }
    // Reads the persisted queue under the active scope's identity, for `syncState`.
    webdav::RoundSummary roundSummary();
    // Reads one secret for the configured relationship. Never retained. `outcome` receives the
    // store's own classification, so "nothing saved" and "the keyring is locked" stay distinct.
    webdav::Credentials readCredential(const Settings &scope, CredentialStore::Result &outcome);
    webdav::Credentials workerCredential(const Settings &scope);
    void credentialLoop();
    struct Lookup {
        Settings scope;
        webdav::Credentials value;
        bool started = false;
        bool done = false;
        ~Lookup() { value.wipe(); }
    };
    std::shared_ptr<Lookup> lookup_;
    std::condition_variable credentialWake_;
    std::thread credentialReader_;
    bool acceptLookup_ = false;
    bool closing_ = false;
    bool takeOwnership();
    void releaseOwnership();

    std::string profilePath_;
    std::shared_ptr<CredentialStore> credentials_;
    std::string caBundle_;
    Settings settings_;
    std::array<uint8_t, kDeviceBytes> device_{};
    // Whether `device_` holds a usable identity. An installation that never enabled sync has no
    // identity file; `clearLearning` creates one, and this is what makes the second call reuse it
    // instead of creating another.
    bool identityLoaded_ = false;
    std::string settingsPath_;
    std::string devicePath_;
    std::string syncPath_;
    // The scope the active files were written for, from `<profile>.sync.scope`.
    std::string activeScope_;
    std::shared_ptr<webdav::SyncService> service_;
    bool owner_ = false;
    std::atomic<bool> started_{false};
    // Guards `settings_`, `credentialState_` and `activeScope_`.
    mutable std::mutex mutex_;
    CredentialState credentialState_;
    uint64_t credentialRevision_ = 0;
    // Park and restore run under their own lock so two settings saves cannot interleave them.
    std::mutex scopeMutex_;
    // Invoked on the worker when a round changed this device's learning.
    std::function<void()> mergeObserver_;
    std::thread cadence_;
    std::mutex cadenceMutex_;
    std::condition_variable cadenceWake_;
    bool cadenceStop_ = false;
    // The session-wide exclusion's handles; released in the destructor.
#ifdef _WIN32
    void *ownerHandle_ = nullptr;
#else
    int ownerFd_ = -1;
#endif
};

} // namespace sync
} // namespace chengyin
