// SPDX-License-Identifier: GPL-3.0-or-later
#include "sync_host.h"

#include "chengyin_ime.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <future>
#include <system_error>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

namespace chengyin {
namespace sync {
namespace {

// How often the owning process looks for work nobody announced in this process: a save another
// application made, a clear the settings page queued, or a queue left over from a previous run.
// The transport never polls the network by itself, so this timer is the only periodic work.
constexpr unsigned kCadenceSeconds = 20;

namespace fs = std::filesystem;

#ifdef _WIN32
// The host hands paths over as UTF-8 (Windows' `userFile` widens a wide path into UTF-8 bytes).
// On Windows a `std::filesystem::path` built from a narrow string is read in the ANSI code page,
// so the conversion has to be explicit or a profile directory containing a non-ASCII character is
// silently addressed as a different directory.
fs::path filePath(const std::string &path) {
    if (path.empty()) { return fs::path(); }
    const int needed = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path.data(),
                                           static_cast<int>(path.size()), nullptr, 0);
    if (needed <= 0) { return fs::path(path); }
    std::wstring wide(static_cast<size_t>(needed), L'\0');
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path.data(),
                            static_cast<int>(path.size()), wide.data(), needed) != needed) {
        return fs::path(path);
    }
    return fs::path(wide);
}
#else
fs::path filePath(const std::string &path) { return fs::path(path); }
#endif

std::string directoryOf(const std::string &path) {
    const auto slash = path.find_last_of("/\\");
    return slash == std::string::npos ? std::string() : path.substr(0, slash + 1);
}

// Moves one file, treating "there is nothing there" as success and refusing anything else, so a
// park or a restore can never leave two scopes half-swapped.
bool moveFile(const fs::path &from, const fs::path &to, std::string &error) {
    std::error_code code;
    if (!fs::exists(from, code)) { return true; }
    if (to.has_parent_path()) {
        fs::create_directories(to.parent_path(), code);
        if (code) {
            error = "cannot create the parked-sync directory";
            return false;
        }
    }
    fs::rename(from, to, code);
    if (code) {
        error = "cannot move the sync state between scopes";
        return false;
    }
    return true;
}

webdav::Credentials readCredential(const std::shared_ptr<CredentialStore> &store,
                                   const Settings &scope, CredentialStore::Result &outcome) {
    webdav::Credentials credentials;
    if (!store || scope.account.empty()) {
        outcome = CredentialStore::Result::Missing;
        return credentials;
    }
    std::string secret;
    std::string detail;
    CredentialStore::Result result = CredentialStore::Result::Failed;
    try {
        // Looked up by the whole relationship, so a password saved for another server or
        // directory that happens to use this account name is not offered here.
        result = store->load(credentialTarget(scope), secret, detail);
    } catch (...) {
        result = CredentialStore::Result::Failed;
    }
    if (result != CredentialStore::Result::Stored || secret.empty()) {
        std::fill(secret.begin(), secret.end(), '\0');
        outcome = result == CredentialStore::Result::Stored ? CredentialStore::Result::Missing : result;
        return credentials;
    }
    // The Basic/Digest user is the account name the user typed; a separate login name is not
    // part of this version's scope, so the two cannot disagree.
    credentials.user = scope.account;
    credentials.secret = secret;
    std::fill(secret.begin(), secret.end(), '\0');
    outcome = CredentialStore::Result::Stored;
    return credentials;
}

// Keep code and provider alive until the platform call returns. On Windows the
// pool releases its DLL reference after the callback has returned. On Linux the
// module owns the futures and joins any outstanding calls at module teardown.
#ifdef _WIN32
struct CredentialWork {
    std::function<void()> run;
    HMODULE module = nullptr;
};
void CALLBACK runCredentialWork(PTP_CALLBACK_INSTANCE instance, void *context) {
    std::unique_ptr<CredentialWork> work(static_cast<CredentialWork *>(context));
    FreeLibraryWhenCallbackReturns(instance, work->module);
    work->run();
}
#endif

bool submitCredentialWork(std::function<void()> run) {
#ifdef _WIN32
    auto work = std::make_unique<CredentialWork>();
    work->run = std::move(run);
    static const wchar_t moduleAnchor = 0;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, &moduleAnchor, &work->module)) {
        return false;
    }
    auto *context = work.release();
    if (TrySubmitThreadpoolCallback(runCredentialWork, context, nullptr)) { return true; }
    FreeLibrary(context->module);
    delete context;
    return false;
#else
    static std::mutex mutex;
    static std::vector<std::future<void>> tasks;
    std::lock_guard<std::mutex> lock(mutex);
    tasks.erase(std::remove_if(tasks.begin(), tasks.end(), [](const std::future<void> &task) {
        return task.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
    }), tasks.end());
    try {
        tasks.emplace_back(std::async(std::launch::async, [job = std::move(run)]() mutable {
            auto callback = std::move(job);
            callback();
        }));
    } catch (const std::system_error &) {
        return false;
    }
    return true;
#endif
}

} // namespace

std::string CredentialState::headline() const {
    switch (result) {
    case CredentialStore::Result::Stored: return "凭据已保存在系统凭据库。";
    case CredentialStore::Result::Missing: return "尚未保存凭据。";
    case CredentialStore::Result::Locked:
        return "系统凭据库当前无法读取（可能已锁定）。解锁后重试，或重新保存密码。";
    case CredentialStore::Result::Failed: return "系统凭据库读取出错，请重新保存密码。";
    }
    return "系统凭据库状态未知。";
}

// ---------------------------------------------------------------- Host

struct Host::CredentialReader : std::enable_shared_from_this<CredentialReader> {
    struct Lookup {
        Settings scope;
        webdav::Credentials value;
        bool round = false;
        bool done = false;
        ~Lookup() { value.wipe(); }
    };
    std::mutex mutex;
    std::condition_variable wake;
    std::shared_ptr<Lookup> current;
    CredentialState state;
    bool running = false;

    void cancel() {
        std::lock_guard<std::mutex> lock(mutex);
        current.reset();
        wake.notify_all();
    }
    void set(CredentialStore::Result result) {
        std::lock_guard<std::mutex> lock(mutex);
        current.reset();
        state.result = result;
        wake.notify_all();
    }
    std::shared_ptr<Lookup> enqueue(const Settings &scope, bool round,
                                    const std::shared_ptr<CredentialStore> &store) {
        std::lock_guard<std::mutex> lock(mutex);
        // A page inspection may observe an active round's answer. It must
        // never replace the lookup that the transport is waiting for.
        if (!round && current && current->scope == scope) { return current; }
        auto lookup = std::make_shared<Lookup>();
        lookup->scope = scope;
        lookup->round = round;
        current = lookup;
        wake.notify_all();
        if (!running) {
            running = submitCredentialWork([self = shared_from_this(), store] { self->run(store); });
            if (!running) {
                state.result = CredentialStore::Result::Failed;
                lookup->done = true;
            }
        }
        return lookup;
    }
    void run(const std::shared_ptr<CredentialStore> &store) {
        std::unique_lock<std::mutex> lock(mutex);
        while (current && !current->done) {
            auto lookup = current;
            lock.unlock();
            CredentialStore::Result outcome;
            auto value = readCredential(store, lookup->scope, outcome);
            lock.lock();
            if (lookup == current) {
                state.result = outcome;
                if (lookup->round) { lookup->value = std::move(value); }
                lookup->done = true;
                if (!lookup->round) { current.reset(); }
                wake.notify_all();
            }
            value.wipe();
        }
        running = false;
    }
};

Host::Host(std::string profilePath, std::shared_ptr<CredentialStore> credentials,
           std::string caBundle)
    : reader_(std::make_shared<CredentialReader>()), profilePath_(std::move(profilePath)), credentials_(std::move(credentials)),
      caBundle_(std::move(caBundle)),
      settingsPath_(settingsPathFor(profilePath_)), devicePath_(devicePathFor(profilePath_)),
      syncPath_(profilePath_ + ".sync") {
    // The identity file is loaded here rather than in load() so every path that needs the
    // device bytes -- including a clear issued before a successful load -- has them. A damaged
    // file leaves `device_` zeroed, which the transport refuses rather than silently minting a
    // second identity for the same installation.
    // Only an identity that already exists is read here; minting one is `load()`'s job, and only
    // once sync has actually been configured. A host built for an installation that never enabled
    // sync must not write anything.
    std::string error;
    std::array<uint8_t, kDeviceBytes> device{};
    bool present = false;
    if (readDeviceFile(devicePath_, device, present, error) && present) {
        device_ = device;
        identityLoaded_ = true;
    }
}

Host::~Host() {
    stop();
#ifdef _WIN32
    if (ownerHandle_ != nullptr) {
        CloseHandle(static_cast<HANDLE>(ownerHandle_));
        ownerHandle_ = nullptr;
    }
#else
    if (ownerFd_ >= 0) {
        ::close(ownerFd_);
        ownerFd_ = -1;
    }
#endif
}

bool Host::takeOwnership() {
    // One worker per user session, won by an advisory lock on a file beside the profile.
    //
    // A lock file rather than a named mutex, for two reasons that both matter here. Windows'
    // `CreateMutexW` only reports "already exists" on the call that creates the handle, so a
    // retry after the previous owner exited could not tell whether it had actually won; and a
    // mutex that is *owned* is owned by a thread, while this host starts its worker on one thread
    // and stops it on another. An advisory lock has neither restriction: it belongs to the open
    // file description, so any thread may take it, and asking again is a real question.
    //
    // Ownership is therefore retried rather than decided once. The process that held it last may
    // have exited at any time -- the settings program, or the first application that loaded the
    // input method -- and without a retry, closing that one window would stop syncing for every
    // application still running.
    if (owner_) { return true; }
    const std::string lockPath = profilePath_ + ".sync.owner";
    std::error_code code;
    if (fs::path(lockPath).has_parent_path()) {
        fs::create_directories(filePath(lockPath).parent_path(), code);
    }
#ifdef _WIN32
    if (ownerHandle_ == nullptr) {
        ownerHandle_ = CreateFileW(filePath(lockPath).wstring().c_str(), GENERIC_READ | GENERIC_WRITE,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
                                   FILE_ATTRIBUTE_NORMAL, nullptr);
        if (ownerHandle_ == INVALID_HANDLE_VALUE) {
            ownerHandle_ = nullptr;
            return false;
        }
    }
    OVERLAPPED offset{};
    // LOCKFILE_FAIL_IMMEDIATELY is the try-lock: a held file answers ERROR_LOCK_VIOLATION, and a
    // released one lets the caller in.
    if (!LockFileEx(static_cast<HANDLE>(ownerHandle_), LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY,
                    0, 1, 0, &offset)) {
        return false;
    }
    return owner_ = true;
#else
    if (ownerFd_ < 0) {
        ownerFd_ = ::open(lockPath.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
        if (ownerFd_ < 0) { return false; }
    }
    return owner_ = ::flock(ownerFd_, LOCK_EX | LOCK_NB) == 0;
#endif
}

void Host::releaseOwnership() {
    if (!owner_) { return; }
#ifdef _WIN32
    if (ownerHandle_ != nullptr) {
        OVERLAPPED offset{};
        UnlockFileEx(static_cast<HANDLE>(ownerHandle_), 0, 1, 0, &offset);
    }
#else
    if (ownerFd_ >= 0) { ::flock(ownerFd_, LOCK_UN); }
#endif
    owner_ = false;
}

bool Host::load(std::string &error) {
    error.clear();
    Settings loaded;
    if (!loadSettings(settingsPath_, loaded, error)) {
        error = "同步设置无法读取：" + error;
        return false;
    }
    if (!loaded.configured()) {
        // Nothing has ever been configured, which is the state of every installation that has not
        // switched sync on. No identity, no lock, no worker: an upgrade must leave the profile
        // directory untouched.
        std::lock_guard<std::mutex> lock(mutex_);
        settings_ = std::move(loaded);
        return true;
    }
    // A configured installation does get an identity, and takes the exclusion so a client never
    // starts a worker.
    std::array<uint8_t, kDeviceBytes> device{};
    if (!loadDeviceFile(devicePath_, device, error)) {
        error = "同步设备身份无法读取：" + error;
        return false;
    }
    takeOwnership();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        settings_ = std::move(loaded);
        device_ = device;
        identityLoaded_ = true;
    }
    // The active scope is established before the service is built, because the files the worker
    // will read are the ones the current scope owns: a settings file that was edited by hand while
    // the process was not running must still find the queue that belongs to it.
    if (owner_) { adoptScope(); }
    reconfigure();
    return true;
}

void Host::reconfigure() {
    std::shared_ptr<webdav::SyncService> previous;
    Settings current;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        current = settings_;
        previous = std::move(service_);
        service_.reset();
    }
    if (previous) {
        previous->stop();
        previous->clearCredentials();
    }
    started_ = false;
    if (!current.configured()) { return; }
    webdav::SyncConfig config;
    config.serverUrl = current.serverUrl;
    config.directory = current.directory;
    config.device = device_;
    config.caBundlePath = caBundle_;
    auto store = std::make_shared<webdav::FileStore>(profilePath_);
    auto service = std::make_shared<webdav::SyncService>(config, store);
    // The worker asks for the secret at the start of every round, never the settings thread and
    // never a key event. A locked keyring therefore reports Auth instead of blocking input.
    service->setCredentialProvider([this, current] { return workerCredential(current); });
    service->setEnabled(current.enabled);
    // A round whose content changed -- rows folded in from a peer, or a clear another device
    // issued and this device just completed -- means the learning file its running applications
    // hold is stale. The observer turns that into a reload; it runs on the worker, so nothing here
    // may block on input.
    //
    // The hook is installed unconditionally rather than latching; the transport decides whether a
    // round changed anything and only calls it then.
    service->setMergeObserverHook([this] {
        std::function<void()> observer;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            observer = mergeObserver_;
        }
        if (observer) { observer(); }
    });
    // Every finished round is written down beside the profile, so a second process -- the status
    // command, the settings page while a TSF host owns the worker -- reports what actually happened
    // instead of "another process has it". The record carries counters and a fixed word only.
    service->setRoundObserverHook([this](const webdav::Status &status) {
        std::array<uint8_t, kDeviceBytes> device;
        Settings scope;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            device = device_;
            scope = settings_;
        }
        std::string error;
        // The record names the whole relationship, so a round of directory A is never reported for
        // directory B under the same account.
        webdav::writeRoundRecord(roundRecordPath(), device, scopeId(scope), status, error);
    });
    {
        std::lock_guard<std::mutex> lock(mutex_);
        service_ = std::move(service);
    }
}

// Only one platform read runs at a time. Stopping the transport drops its lookup
// immediately, even if the platform call is still waiting for an unlocked store.
webdav::Credentials Host::workerCredential(const Settings &scope) {
    std::shared_ptr<CredentialReader::Lookup> lookup;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!acceptLookup_) { return {}; }
        lookup = reader_->enqueue(scope, true, credentials_);
    }
    std::unique_lock<std::mutex> lock(reader_->mutex);
    reader_->wake.wait(lock, [&] { return reader_->current != lookup || lookup->done; });
    if (reader_->current != lookup) { return {}; }
    reader_->current.reset();
    return std::move(lookup->value);
}

void Host::inspectCredential() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (settings_.configured()) { reader_->enqueue(settings_, false, credentials_); }
}

bool Host::credentialPending() const {
    std::lock_guard<std::mutex> lock(reader_->mutex);
    return reader_->current && !reader_->current->done;
}

Assessment Host::assessment() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return assess(settings_, credentialState().ready());
}

bool Host::lastStatus(webdav::Status &out) const {
    std::shared_ptr<webdav::SyncService> service;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        service = service_;
    }
    if (!service) { return false; }
    webdav::Status status;
    if (!service->poll(status)) {
        status = service->peek();
        if (status.error == webdav::ErrorKind::None && !status.converged && !status.uploaded) {
            return false;
        }
    }
    out = status;
    return true;
}

CredentialState Host::credentialState() const {
    std::lock_guard<std::mutex> lock(reader_->mutex);
    return reader_->state;
}

webdav::RoundSummary Host::roundSummary() {
    // The queue, the metadata and the parked copies are per relationship, and `adoptScope` is what
    // makes the active files the ones this configuration owns. Without it a reader that changed
    // directory would summarise whatever the previous scope left in the active path.
    if (owner_) { adoptScope(); }
    Settings current;
    std::array<uint8_t, kDeviceBytes> device;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        current = settings_;
        device = device_;
    }
    if (!usableDevice(device)) {
        // A status read never creates an identity: an installation that has never committed
        // anything has nothing to summarise. `readDeviceFile` only looks.
        bool present = false;
        std::string detail;
        if (!readDeviceFile(devicePath_, device, present, detail) || !present) { return {}; }
    }
    webdav::SyncConfig config;
    config.serverUrl = current.serverUrl.empty() ? "https://localhost/" : current.serverUrl;
    config.directory = current.directory;
    config.device = device;
    auto store = std::make_shared<webdav::FileStore>(profilePath_);
    webdav::SyncService local(config, store);
    return local.summarize(device);
}

SyncState Host::syncState() {
    SyncState state;
    Settings current;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        current = settings_;
    }
    state.configured = current.configured();
    state.enabled = current.enabled;
    state.runningHere = busy();
    // Nothing configured means nothing is owed: a queue left by a previous relationship is parked
    // with that relationship and must not be reported as this configuration's work.
    if (!current.configured()) { return state; }
    const auto summary = roundSummary();
    state.pendingUpload = summary.pendingRounds != 0;
    state.pendingClear = summary.clearPending;
    webdav::RoundRecord record;
    std::string error;
    // The record has to match the whole relationship, not just the installation: directory A's
    // successful round must not be reported while directory B has never run, and an account switch
    // must not inherit the previous account's result.
    //
    // The identity compared is the one this scope's own transaction records, not the host's
    // in-memory copy: this host may be a client that never loaded an identity (the sync settings
    // were unconfigured when it started), and the transaction is written by the process that did.
    const std::string scope = scopeId(current);
    std::array<uint8_t, kDeviceBytes> device = summary.recorded ? summary.device : decltype(device){};
    if (!usableDevice(device)) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (identityLoaded_ && usableDevice(device_)) { device = device_; }
    }
    const bool read = webdav::readRoundRecord(roundRecordPath(), scope, record, error) &&
                      record.present &&
                      (!usableDevice(device) || record.device == device);
    // This process's own newest round wins when it has one: it is fresher than the file and it is
    // the same shape, so a caller that happens to be the owner never reads a stale line. It is the
    // round of THIS configuration, because a settings change rebuilds the service.
    webdav::Status live;
    if (lastStatus(live) && live.error != webdav::ErrorKind::Busy &&
        live.error != webdav::ErrorKind::Disabled) {
        state.ran = true;
        state.round.present = true;
        state.round.device = device;
        state.round.scope = scope;
        state.round.error = webdav::errorName(live.error);
        state.round.converged = live.converged;
        state.round.uploaded = live.uploaded;
        state.round.completedClear = live.completedClear;
        state.round.unreachable = live.error != webdav::ErrorKind::None && live.httpStatus == 0;
        state.round.peersListed = live.peersListed;
        state.round.peersMerged = live.peersMerged;
        state.round.rowsMerged = live.rowsMerged;
    } else if (read) {
        state.ran = true;
        state.round = record;
    }
    if (state.ran) {
        state.offline = state.round.unreachable &&
                        state.round.error == webdav::errorName(webdav::ErrorKind::Transient);
    }
    state.synced = state.ran && !state.pendingUpload && !state.pendingClear &&
                   state.round.error == webdav::errorName(webdav::ErrorKind::None);
    return state;
}

bool Host::refreshCredential() {
    auto outcome = CredentialStore::Result::Missing;
    Settings scope;
    uint64_t revision;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        scope = settings_;
        revision = credentialRevision_;
    }
    webdav::Credentials credentials = readCredential(credentials_, scope, outcome);
    const bool ready = credentials.usable();
    credentials.wipe();
    std::lock_guard<std::mutex> lock(mutex_);
    // The store's own classification is kept: a keyring that could not be read reports Locked and
    // an empty slot reports Missing, which are different things for the page to say.
    if (revision != credentialRevision_) { return false; }
    std::lock_guard<std::mutex> readerLock(reader_->mutex);
    reader_->state.result = outcome;
    return ready;
}

void Host::adoptScope() {
    std::lock_guard<std::mutex> lock(scopeMutex_);
    std::string scope;
    std::string previous;
    {
        std::lock_guard<std::mutex> inner(mutex_);
        scope = scopeId(settings_);
        previous = activeScope_;
    }
    const fs::path root = filePath(directoryOf(profilePath_) + "sync.scopes/");
    const fs::path pendingPath = filePath(profilePath_ + ".sync.pending");
    const fs::path activeState = filePath(syncPath_);
    // The round record belongs to the relationship too. Left in the active path it would be read as
    // the answer for whatever scope came next -- the first review's "B reports A's success" -- so it
    // travels with the metadata and the queue and comes back when that scope does.
    const fs::path activeRound = filePath(roundRecordPath());
    std::string error;
    if (!previous.empty() && previous != scope) {
        // The outgoing relationship's metadata, its to-do queue and its last round travel together:
        // a queue without the metadata it was written against would be replayed elsewhere, and a
        // round without its scope would be reported for another one.
        const fs::path parked = root / previous;
        moveFile(activeState, parked / "state", error);
        moveFile(pendingPath, parked / "pending", error);
        moveFile(activeRound, parked / "round", error);
    }
    if (previous != scope) {
        const fs::path parked = root / scope;
        std::error_code code;
        // A scope's parked files are restored only when the active ones are absent, so a clear
        // or a save this process already published is never overwritten by an older copy.
        const fs::path state = parked / "state";
        if (fs::exists(state, code) && !fs::exists(activeState, code)) {
            moveFile(state, activeState, error);
        }
        const fs::path queued = parked / "pending";
        if (fs::exists(queued, code) && !fs::exists(pendingPath, code)) {
            moveFile(queued, pendingPath, error);
        }
        const fs::path round = parked / "round";
        if (fs::exists(round, code) && !fs::exists(activeRound, code)) {
            moveFile(round, activeRound, error);
        }
    }
    std::lock_guard<std::mutex> inner(mutex_);
    activeScope_ = scope;
}

bool Host::applySettings(const Settings &next, std::string &error) {
    error.clear();
    Settings previous;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        previous = settings_;
    }
    if (next == previous) { return true; }
    // The file is written first: a save that cannot be persisted must not change what this
    // process is doing, or the page and the worker would disagree after a restart.
    if (!saveSettings(settingsPath_, next, error)) { return false; }
    const bool scopeChanged = scopeId(previous) != scopeId(next) || previous.configured() != next.configured();
    const bool switchChanged = previous.enabled != next.enabled;
    if (next.configured() && !previous.configured()) {
        // The first time sync is actually configured is when this installation needs an identity.
        // Minting it here -- not at startup -- is what keeps an upgraded profile directory free of
        // sync artifacts until the user asks for sync.
        //
        // A clear issued before any account was configured may already have created it, and that
        // is the identity the transaction on disk is recorded under. Reusing it is what keeps the
        // cleared profile adopted rather than rejected as another device's.
        std::string identityError;
        std::array<uint8_t, kDeviceBytes> identity = device_;
        bool known = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            known = identityLoaded_ && usableDevice(device_);
        }
        if (!known) {
            // Not read during `load()` (the settings were unconfigured then); read or create it
            // through the same path a clear uses, so the two cannot disagree.
            if (!commitIdentity(identity, identityError)) {
                error = "同步设备身份无法创建：" + identityError;
                return false;
            }
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            device_ = identity;
            identityLoaded_ = true;
        }
        takeOwnership();
    }
    if (scopeChanged || (switchChanged && !next.enabled)) {
        // The previous worker has to be joined before its files move: it may be mid-round
        // against the old directory, and its cadence thread must not outlive the settings that
        // started it. `stop()` is bounded by one in-flight request.
        stopWorker(!next.enabled);
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        settings_ = next;
        if (scopeChanged || switchChanged) {
            ++credentialRevision_;
            reader_->set(CredentialStore::Result::Missing);
        }
    }
    if (scopeChanged) {
        if (next.configured() && (owner_ || takeOwnership())) { adoptScope(); }
        reconfigure();
    } else if (switchChanged) {
        std::shared_ptr<webdav::SyncService> service;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            service = service_;
        }
        if (service) { service->setEnabled(next.enabled); }
    }
    if (next.enabled) {
        start();
    }
    return true;
}

bool Host::storeCredential(const Settings &scope, std::string &secret, std::string &error) {
    error.clear();
    // The secret is wiped before this returns, whatever happened: no copy survives in this
    // object, so a later save, status or crash dump cannot reproduce it.
    struct Wipe {
        std::string &value;
        ~Wipe() {
            std::fill(value.begin(), value.end(), '\0');
            value.clear();
        }
    } wipe{secret};
    if (!credentials_) {
        error = "此版本没有可用的系统凭据库";
        return false;
    }
    if (scope.account.empty() || scope.serverUrl.empty() || secret.empty()) {
        error = "账户、服务地址与密码都不能为空";
        return false;
    }
    bool ok = false;
    try {
        ok = credentials_->store(credentialTarget(scope), secret, error);
    } catch (...) {
        error = "系统凭据库写入失败";
        ok = false;
    }
    if (!ok) { return false; }
    bool configured = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        configured = credentialTarget(scope) == credentialTarget(settings_);
        if (configured) {
            ++credentialRevision_;
            reader_->set(CredentialStore::Result::Stored);
        }
    }
    if (configured && settings_.enabled) { start(); }
    return true;
}

bool Host::hasCredential(const Settings &scope) {
    if (!credentials_ || scope.account.empty()) { return false; }
    std::string secret;
    std::string detail;
    auto result = CredentialStore::Result::Failed;
    try {
        result = credentials_->load(credentialTarget(scope), secret, detail);
    } catch (...) {
        result = CredentialStore::Result::Failed;
    }
    std::fill(secret.begin(), secret.end(), '\0');
    return result == CredentialStore::Result::Stored;
}

bool Host::forgetCredential(std::string &error) {
    error.clear();
    std::string account;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        account = settings_.account;
    }
    if (!credentials_ || account.empty()) {
        error = "尚未配置账户";
        return false;
    }
    bool ok = false;
    try {
        Settings scope;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            scope = settings_;
        }
        ok = credentials_->erase(credentialTarget(scope), error);
    } catch (...) {
        error = "系统凭据库删除失败";
        ok = false;
    }
    if (ok) {
        std::lock_guard<std::mutex> lock(mutex_);
        ++credentialRevision_;
        reader_->set(CredentialStore::Result::Missing);
    }
    return ok;
}

void Host::start() {
    // Nothing to start before an account exists. Checking this first is what keeps the promise
    // `load()` makes for every installation that has never switched sync on: no lock file, no
    // worker. Taking the exclusion to answer "is there a service yet?" would leave a
    // `<profile>.sync.owner` in a directory that is supposed to stay untouched, and an ordinary
    // selection calls this through `request()` on every save.
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!settings_.configured()) { return; }
    }
    // See `takeOwnership`: the previous owner may have exited since this host was built.
    if (!owner_) { takeOwnership(); }
    if (started_ || !owner_) { return; }
    // A joinable cadence thread here would mean a previous stop() never ran; joining it is the
    // only safe move, because reassigning a joinable std::thread terminates the process.
    if (cadence_.joinable()) { return; }
    Settings current;
    std::shared_ptr<webdav::SyncService> service;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        current = settings_;
        service = service_;
    }
    if (!service || !current.enabled || !current.configured()) { return; }
    adoptScope();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        acceptLookup_ = true;
    }
    service->setEnabled(true);
    service->start();
    started_ = true;
    {
        std::lock_guard<std::mutex> lock(cadenceMutex_);
        cadenceStop_ = false;
    }
    try {
        cadence_ = std::thread([this] {
            std::unique_lock<std::mutex> lock(cadenceMutex_);
            auto nextCadence = std::chrono::steady_clock::now() + std::chrono::seconds(kCadenceSeconds);
            while (!cadenceStop_) {
                // Short slices, so an explicit "立即同步" written by another process is picked up in
                // about a second rather than up to a full cadence later. The periodic round itself
                // still runs only every kCadenceSeconds.
                cadenceWake_.wait_for(lock, std::chrono::seconds(1), [this] { return cadenceStop_; });
                if (cadenceStop_) { return; }
                lock.unlock();
                // A marker from another process means "run now"; this process owns the worker, so
                // it is the one that has to honour it.
                std::error_code code;
                const std::string marker = profilePath_ + ".sync.request";
                bool requested = fs::exists(filePath(marker), code);
                if (requested) {
                    // A settings window may have saved a different account before clicking Now.
                    // Leave its request for the configuration watcher to adopt that relationship.
                    Settings saved;
                    std::string error;
                    const bool loaded = loadSettings(settingsPath_, saved, error);
                    std::lock_guard<std::mutex> inner(mutex_);
                    requested = loaded && saved == settings_ && saved.enabled;
                    if (requested) { fs::remove(filePath(marker), code); }
                }
                const bool due = std::chrono::steady_clock::now() >= nextCadence;
                if (due) { nextCadence = std::chrono::steady_clock::now() + std::chrono::seconds(kCadenceSeconds); }
                std::shared_ptr<webdav::SyncService> service;
                {
                    std::lock_guard<std::mutex> inner(mutex_);
                    service = service_;
                }
                // Only announces work; the transport decides whether a round is needed and a
                // converged, unchanged profile turns it into a no-op commit.
                // An explicit post-save request may arrive after an in-flight round
                // read the old disk revision. Queue one follow-up even when busy.
                if (service && (requested || (due && !service->busy()))) { service->request(); }
                lock.lock();
            }
        });
    } catch (...) {
        // A process that cannot start the timer still syncs whenever its own learning asks for
        // a round; only the cross-process wakeup is missing.
        cadence_ = std::thread();
    }
}

void Host::stop() { stopWorker(true); }

void Host::stopWorker(bool release) {
    {
        std::lock_guard<std::mutex> lock(cadenceMutex_);
        cadenceStop_ = true;
    }
    cadenceWake_.notify_all();
    if (cadence_.joinable()) { cadence_.join(); }
    std::shared_ptr<webdav::SyncService> service;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        service = service_;
        if (service) { service->setEnabled(false); }
        acceptLookup_ = false;
        reader_->cancel();
    }
    if (service) {
        service->stop();
    }
    started_ = false;
    // The exclusion goes with the worker. Releasing it here -- rather than only when the process
    // ends -- is what lets another application that is already running take over: a host whose
    // window closes must not leave the whole session un-synced.
    if (release) { releaseOwnership(); }
}

void Host::notifyLearningSaved() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!settings_.enabled || !settings_.configured()) { return; }
    std::ofstream marker(filePath(profilePath_ + ".sync.request"), std::ios::binary | std::ios::trunc);
    if (marker) { marker.put('\n'); }
}

void Host::requestSyncNow() {
    // One empty marker file. A file rather than a named event or a socket because it works the same
    // way on both platforms, costs nothing when unused, and leaves no handle to leak.
    const std::string marker = profilePath_ + ".sync.request";
    std::ofstream out(filePath(marker), std::ios::binary | std::ios::trunc);
    if (out) { out.put('\n'); }
    // The owner may be this process; then the request does not need a round trip through the file.
    request();
}

bool Host::reloadFromDisk(std::string &error) {
    error.clear();
    Settings loaded;
    if (!loadSettings(settingsPath_, loaded, error)) { return false; }
    Settings previous;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        previous = settings_;
    }
    if (loaded == previous) { return true; }
    // Reuse the same path a settings save takes, so an edit made in another process lands in the
    // same order: park or restore the scope, rebuild the transport, then start or stop the worker.
    return applySettings(loaded, error);
}

void Host::request() {
    // A client whose owner has exited takes the election over here, so the first save after that
    // resumes syncing instead of waiting for the next cadence tick.
    if (!started_) { start(); }
    if (!started_ || !owner_) { return; }
    std::shared_ptr<webdav::SyncService> service;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        service = service_;
    }
    if (service) { service->request(); }
}

void Host::setMergeObserver(std::function<void()> observer) {
    std::lock_guard<std::mutex> lock(mutex_);
    mergeObserver_ = std::move(observer);
}

bool Host::busy() const {
    std::shared_ptr<webdav::SyncService> service;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        service = service_;
    }
    return started_ && service && service->busy();
}

bool Host::commitIdentity(std::array<uint8_t, kDeviceBytes> &out, std::string &error) {
    error.clear();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (identityLoaded_ && usableDevice(device_)) {
            out = device_;
            return true;
        }
    }
    // A persisted identity is authoritative whenever it exists: it names this installation's remote
    // files, and a transaction recorded under a different one belongs to another installation.
    std::array<uint8_t, kDeviceBytes> device{};
    bool present = false;
    std::string detail;
    if (!readDeviceFile(devicePath_, device, present, detail)) {
        error = "同步设备身份无法使用：" + detail;
        return false;
    }
    if (present) {
        std::lock_guard<std::mutex> lock(mutex_);
        device_ = device;
        identityLoaded_ = true;
        out = device;
        return true;
    }
    // No identity file. Candidates up to `fdf0ac14` cleared learning without ever configuring sync by
    // minting a throwaway identity per call and recording it in the queue, and wrote no identity
    // beside the profile. An upgraded installation therefore starts with a queue that names an
    // identity nothing else knows; creating a *different* one here made `openLocal` refuse that queue
    // as another device's, so the first clear after the upgrade failed with `config` and the new
    // words stayed on disk.
    //
    // Adopting the recorded identity is safe precisely because no identity file exists: there is
    // nothing for it to disagree with. The protection that matters -- refusing a transaction written
    // by a different installation -- is unchanged and still keyed on the file, which every installed
    // copy has from its first configuration onwards.
    std::array<uint8_t, kDeviceBytes> recorded{};
    bool recordedPresent = false;
    if (readRecordedIdentity(recorded, recordedPresent, detail) && recordedPresent) {
        device = recorded;
    } else if (!loadDeviceFile(devicePath_, device, detail)) {
        error = "同步设备身份无法使用：" + detail;
        return false;
    } else {
        // `loadDeviceFile` created one; nothing was recorded, so a fresh identity is the only answer.
    }
    if (!saveDeviceFile(devicePath_, device, detail)) {
        error = "同步设备身份无法使用：" + detail;
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        device_ = device;
        identityLoaded_ = true;
    }
    out = device;
    return true;
}

bool Host::readRecordedIdentity(std::array<uint8_t, kDeviceBytes> &out, bool &present,
                                std::string &error) {
    out = {};
    present = false;
    error.clear();
    // Read-only use of the store: this only wants to know which identity the queue names, before
    // deciding whether to adopt it. It must not finish an interrupted publish on the way -- the
    // caller has not yet established that this profile is this installation's, and finishing one
    // would rewrite a snapshot it may be about to refuse.
    auto store = std::make_shared<webdav::FileStore>(profilePath_);
    webdav::LocalState state;
    if (!store->load(state, error, webdav::Opening::Read)) { return false; }
    if (!state.hasDevice || !usableDevice(state.device)) { return true; }
    out = state.device;
    present = true;
    return true;
}

webdav::ClearOutcome Host::clearLearning(std::string &error) {
    error.clear();
    adoptScope();
    Settings current;
    std::array<uint8_t, kDeviceBytes> device{};
    {
        std::lock_guard<std::mutex> lock(mutex_);
        current = settings_;
    }
    // The identity this clear commits under, created on first use. Without it the transport has
    // nothing to attribute the commit to, and -- the defect this replaces -- a throwaway per call
    // made the second clear look like another installation's file and be refused.
    if (!commitIdentity(device, error)) { return {}; }
    // The clear is a local commit through the same store an ordinary save uses, so it works
    // with no network and no worker. `synchronized` decides the scope: with sync on, the same
    // operation is queued to reach the synced history of this account; with it off, only this
    // copy goes and the published history stays available for a later re-enable.
    webdav::SyncConfig config;
    // The transport is never asked to make a request here; a placeholder root keeps the
    // configuration valid for a host that has never had a server.
    config.serverUrl = current.serverUrl.empty() ? "https://localhost/" : current.serverUrl;
    config.directory = current.directory;
    // An installation that has never been configured has no identity, and must still be able to
    // clear -- that is the ordinary case a clear exists for. `device` is left degenerate rather
    // than filled with a throwaway: the transport reconciles against the identity the transaction
    // already records, so two clears in a row work, and the first is what writes the identity the
    // next one reads. Minting a fresh throwaway here is exactly what made the second clear fail.
    config.device = device;
    auto store = std::make_shared<webdav::FileStore>(profilePath_);
    webdav::SyncService local(config, store);
    // The switch decides the SCOPE of the clear, and `clearLocalLearning()` reads it as "queue the
    // remote obligation too". Leaving it off here made both branches of the choice below identical,
    // so a clear with sync on quietly became device-only: the local rows went and the synced
    // history kept them, which is not what the product decision or the settings page promise. The
    // worker is never started for this service, so nothing here touches the network.
    local.setEnabled(current.enabled);
    webdav::ClearOutcome outcome;
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
        // With sync enabled the synced history is covered too; disabled, only this copy is
        // retired. A concurrent save from another process is an ordinary conflict, retried a
        // bounded number of times so one keystroke cannot defeat a user's clear.
        outcome = current.enabled ? local.clearLocalLearning() : local.clearThisDeviceOnly();
        if (outcome.applied) { break; }
    }
    if (!outcome.applied) {
        // The transport's own reason is a fixed word, never content; naming it is what makes a
        // failed clear diagnosable from the settings page or a log.
        error = std::string("清除学习数据失败：") + webdav::errorName(outcome.error) +
                "（请稍后重试；本机学习数据未被改动）";
        return outcome;
    }
    if (current.enabled) { request(); }
    return outcome;
}

} // namespace sync
} // namespace chengyin
