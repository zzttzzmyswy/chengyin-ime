// SPDX-License-Identifier: GPL-3.0-or-later
//
// Desktop transport for cross-device learning sync (stage 2, MYS-3164).
//
// `chengyin-core` owns the merge semantics: one device's envelope in, one deterministic fold
// out (`docs/PROFILE_SYNC.md`). This module owns everything the core deliberately refuses to
// do — sockets, credentials, retries, files — and nothing else. A host hands it a server URL,
// a directory, a 16-byte device identity and a credential; it hands back progress counters and
// a diagnosable error class.
//
// Rules this module keeps, because the task card and AGENTS.md require them:
//
//  * No request ever runs on the input thread. `SyncService` owns one worker; the host calls
//    `request()` (bounded, no I/O) and applies the result in its own thread after a
//    composition ends.
//  * The credential is supplied by the caller for one round, is never stored in the config,
//    is never written to a file, and never appears in a status, an error or a log line.
//    Nothing here formats a spelling, a candidate text or a snapshot into a message.
//  * TLS peer and host verification is unconditional. There is deliberately no switch to turn
//    it off.
//  * A failed round commits nothing. The store replaces the profile, the sync metadata and the
//    to-do queue in one atomic step at the very end.
//  * Each device writes only its own remote file, so a server that ignores conditional writes
//    (measured: `rclone serve webdav` ignores both `If-Match` and `If-None-Match`) cannot make
//    two devices overwrite each other.
#pragma once

#include "webdav_crypto.h"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace chengyin {
namespace webdav {

// Mirrors `chengyin-core`'s MAX_SYNC_BYTES (MAX_PROFILE_BYTES + 64 KiB of row metadata), so a
// hostile or truncated remote file cannot become a memory problem.
inline constexpr size_t kMaxSnapshotBytes = 4u * 1024u * 1024u + 64u * 1024u;
inline constexpr size_t kDeviceBytes = 16;
// The core remembers at most 64 peers; a remote listing is not trusted to be shorter.
inline constexpr size_t kMaxRemoteDevices = 64;

// Why a round did not finish, in the classes a caller has to tell apart. Every value except
// `None` means nothing was merged and both local files are exactly as they were. A single
// boolean would not be enough: "type the password again" and "you are offline" lead to
// different UI.
enum class ErrorKind {
    None,
    // The configuration itself is unusable (non-HTTPS URL, unusable identity, bad directory).
    // Retrying cannot help; the settings page has to change something.
    Config,
    // 401/403, or an authentication challenge this build cannot answer. The user may fix the
    // stored credential and retry; the to-do queue is kept.
    Auth,
    // Timeouts, connection failures, 408/429/5xx. Bounded retry, then the queue stays pending.
    Transient,
    // A peer file arrived but is not a snapshot this build can prove it understands (corrupt,
    // truncated, unknown version, over the size cap).
    InvalidSnapshot,
    // Local files could not be read or replaced.
    Storage,
    // Another round is already running.
    Busy,
    // Sync is switched off on this device.
    Disabled,
};

// `ErrorKind` as a stable lower-case word. Safe in a settings page or a log: it carries no URL,
// no path, no spelling and no text.
const char *errorName(ErrorKind) noexcept;

// One round's outcome: counters only, the shape `ProfileStoreStats` already established, so a
// line built from this can be printed without leaking what the user typed.
struct Status {
    ErrorKind error = ErrorKind::None;
    // Every local change reached the remote and every peer was read and folded in.
    bool converged = false;
    // This device's envelope is on the remote (written now, or already confirmed earlier).
    bool uploaded = false;
    // A pending clear was widened over remote content read this round.
    bool completedClear = false;
    // At least one request had to be retried.
    bool retried = false;
    unsigned attempts = 0;
    size_t peersListed = 0;
    size_t peersMerged = 0;
    // Rows this round's folds changed. The core's merge returns added + updated per envelope,
    // which is the only per-row figure it reports; this is that sum.
    size_t rowsMerged = 0;
    // Peer files skipped because they could not be read or were refused by the core.
    size_t peersRejected = 0;
    // Highest HTTP status seen this round; 0 when no request was answered.
    long httpStatus = 0;
    // Built only from `errorName`, counters and fixed text. Never from a URL, a credential, a
    // spelling or a text.
    std::string summary;
};

// The credential, valid for one round. The host reads it from the platform store (Windows
// Credential Manager, Fcitx/libsecret) right before a round; this module wipes its copy as
// soon as the round ends.
struct Credentials {
    std::string user;
    std::string secret;
    bool usable() const { return !user.empty() && !secret.empty(); }
    // Overwrites both strings in place. Not proof against a core dump, but it keeps the value
    // out of the next allocation that reuses the buffer.
    void wipe() noexcept;
};

// One HTTPS request. A transport must not follow a redirect that changes the scheme to HTTP,
// must not buffer more than `maxResponseBytes` of body, and must not log anything.
struct HttpRequest {
    std::string method;
    std::string url;
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;
    // Abort once the transfer has made no progress for this long.
    uint64_t timeoutMs = 20000;
    // Abort the transfer once the response body would exceed this many bytes.
    size_t maxResponseBytes = kMaxSnapshotBytes;
    // The `WWW-Authenticate` challenge to answer, already resolved by the shared layer: an
    // empty value means "send no Authorization header", and the transport must not attempt an
    // authentication scheme of its own. This is what makes Basic and Digest behave identically
    // on Windows and on Linux.
    std::string authorization;
};

struct HttpResponse {
    // 0 together with `transportError` means no response arrived at all (refused, timeout,
    // TLS failure).
    long status = 0;
    std::string body;
    std::vector<std::pair<std::string, std::string>> headers;
    bool transportError = false;
    // The body exceeded `maxResponseBytes` and the transfer was aborted rather than buffered
    // past it. Separate from `transportError` because it is not a network accident: retrying
    // the same request cannot help, and a caller must report it as an unusable snapshot.
    bool overLimit = false;
    // A fixed, content-free description of the transport failure.
    std::string error;
    std::string header(const std::string &name) const;
};

// The transport seam: WinHTTP on Windows, libcurl on Linux, a fake in a regression.
class HttpTransport {
  public:
    virtual ~HttpTransport() = default;
    virtual HttpResponse perform(const HttpRequest &) = 0;
};

// The platform transport, or nullptr when this build has none (a Linux build without libcurl,
// for instance). `caBundlePath` empty means the platform trust store; on Windows it is ignored
// and the machine store is always used.
std::unique_ptr<HttpTransport> makePlatformTransport(const std::string &caBundlePath);

// What has to survive a restart. The three parts are committed together or not at all.
struct LocalState {
    // MSWYUSR1/MSWYUSR2 bytes; empty for a profile that has never been saved.
    std::vector<uint8_t> profile;
    // MSWYSYN0 bytes; empty when this device has never synced.
    std::vector<uint8_t> sync;
    // This device's identity. Persisted beside the queue so losing the sync metadata does not
    // silently mint a second identity for the same installation.
    std::array<uint8_t, kDeviceBytes> device{};
    bool hasDevice = false;
    // Optional source identity for learning after a device-only reset. The installation
    // identity above stays stable across settings reloads.
    std::array<uint8_t, kDeviceBytes> source{};
    // Optimistic transaction preconditions captured by FileStore::load.
    Digest profileRevision{}, queueRevision{};
    // The to-do queue.
    struct Pending {
        // The remote may not hold this device's current envelope.
        bool needsUpload = false;
        // A clear happened locally and still has to be widened over remote content.
        bool clearPending = false;
        // SHA-256 of the last envelope the remote confirmed.
        std::array<uint8_t, 32> uploadedDigest{};
        bool hasUploadedDigest = false;
        bool operator==(const Pending &other) const {
            return needsUpload == other.needsUpload && clearPending == other.clearPending &&
                   hasUploadedDigest == other.hasUploadedDigest &&
                   (!hasUploadedDigest || uploadedDigest == other.uploadedDigest);
        }
        bool operator!=(const Pending &other) const { return !(*this == other); }
    } pending;
};

// Whether a caller is about to write through this store, or is only reading it.
//
// It matters because finishing an interrupted publish and upgrading an old transaction are both
// writes, and a caller that was refused -- a foreign profile, or one it has no business rewriting --
// must leave every byte where it found it. A read-only open therefore never writes; it reports what
// it read and, when the transaction cannot be trusted, says so instead.
enum class Opening {
    // The caller will commit. Recovery and format upgrade happen here, because the caller's own
    // commit publishes all three files anyway.
    Commit,
    // The caller only reads (a status command, the settings page, a summary). Nothing is written.
    Read,
    // The caller will commit and has presented the identity it believes this profile belongs to.
    // A transaction that records another identity, or none at all, is refused before anything is
    // touched -- including before an interrupted publish is finished, which is what a snapshot of
    // another installation must never have happen to it.
    Identity,
};

// Persistence seam. `commit` is the only write a `Commit`/`Identity` open may perform. A host that
// owns its own writer (Windows `LearningWriter`, Fcitx `ProfileStore`) implements this on top of it,
// so the sync result is published where an ordinary save is published, and a save that happens
// meanwhile is never overwritten: `commit` returns false, the round's result is dropped, and
// merging -- which is idempotent -- recomputes it next round.
class LocalStore {
  public:
    virtual ~LocalStore() = default;
    // `opening` defaults to `Commit`: the transport's own reads on the round path are followed by a
    // commit, and every existing caller wants that. Only a caller that provably will not write may
    // pass `Read`.
    virtual bool load(LocalState &, std::string &error, Opening opening = Opening::Commit) = 0;
    virtual bool commit(const LocalState &, std::string &error) = 0;
};

// FileStore atomically publishes the complete transaction in .sync.pending. Recovery
// materializes the profile and .sync mirrors before returning them to a host.
class FileStore final : public LocalStore {
  public:
    explicit FileStore(std::string profilePath, std::string scope = {});
    // Only the elected host moves the active files. Transactions and readers use
    // the same profile lock as this restartable switch.
    bool activateScope(std::string &error);
    std::string parkedPath(const std::string &name) const;
    bool load(LocalState &, std::string &error, Opening opening = Opening::Commit) override;
    bool commit(const LocalState &, std::string &error) override;
    const std::string &profilePath() const { return profilePath_; }
    const std::string &syncPath() const { return syncPath_; }
    const std::string &pendingPath() const { return pendingPath_; }
    // Counters for a settings page; never any content.
    size_t commits() const;
    size_t conflicts() const;

  private:
    bool resolveScope(bool reading, std::string &error);
    std::string scope_;
    std::string profilePath_;
    std::string syncPath_;
    std::string pendingPath_;
    mutable std::mutex mutex_;
    size_t commits_ = 0;
    size_t conflicts_ = 0;
};

struct SyncConfig {
    // `https://host[:port][/path-prefix]`. No user info, no query, no fragment. Any other
    // scheme is refused with ErrorKind::Config — the card allows HTTPS only.
    std::string serverUrl;
    // Directory below the URL prefix. Files land in `<directory>/devices/<device-id>.sync`, the
    // layout `docs/PROFILE_SYNC.md` specifies. Segments are percent-encoded; empty, `.` and
    // `..` segments are refused.
    std::string directory = "chengyin/v1";
    // This device's identity. `chengyin_sync_new` refuses a degenerate value, so the first
    // round reports Config rather than silently sharing another device's file.
    std::array<uint8_t, kDeviceBytes> device{};
    uint64_t timeoutMs = 20000;
    size_t maxSnapshotBytes = kMaxSnapshotBytes;
    // Bounded retry for transient failures: at most `attempts` tries inside `windowMs`,
    // starting at `backoffMs` and doubling, capped at 2 s. A longer outage is not waited out;
    // the queue simply stays pending for the next round.
    unsigned attempts = 4;
    uint64_t windowMs = 30000;
    uint64_t backoffMs = 200;
    // Optional private CA PEM file, used by the libcurl backend (the integration fixture).
    // Empty uses the platform trust store. On Windows this is ignored: WinHTTP validates
    // against the machine trust store, where a private root is installed.
    std::string caBundlePath;
};

// What "clear learning" did while sync was enabled.
struct ClearOutcome {
    ErrorKind error = ErrorKind::None;
    // The local profile was emptied.
    bool applied = false;
    // Local operations return false here. Observe Status::completedClear on the worker.
    bool remoteCovered = false;
    // Local operations read zero peers.
    size_t peersRead = 0;
    // The queue the clear left behind, read back from the same transaction it committed. It is
    // what a status report has to say when no round of this process ever ran: "the last thing
    // that happened to this device's learning is an unsent clear", which is not the same answer
    // as "nothing has happened yet".
    LocalState::Pending pending;
};

// What this device's learning has last done, read back from the persisted transaction rather
// than from any process's memory. It is deliberately coarser than `Status`: it has to answer the
// same way from a command line that never runs a worker as from the process that does.
//
// The counter distinction is the one the second review asked for. `pendingRounds` is how many
// uploads the remote has not confirmed yet -- zero is "this device's learning is on the server",
// non-zero with an unsynchronized queue is "changed here, not sent yet". A queue with no upload
// obligation is not a failure to report: it is a clear that this copy already completed locally
// and that only has to reach the peers.
struct RoundSummary {
    // The active scope's identity is on disk, i.e. this device has ever committed a transaction.
    bool recorded = false;
    // Uploads the remote has not confirmed.
    size_t pendingRounds = 0;
    // A clear still has to be widened over the synced history.
    bool clearPending = false;
    // The remote already holds this device's last upload (its digest is recorded beside it).
    bool acknowledged = false;
    // Nothing at all is owed: no upload and no clear.
    bool settled() const { return !pendingRounds && !clearPending; }
    // The identity this scope's transaction records, which is the one the caller must present to
    // `readRoundRecord`: a scope's queue and its round record are written by the same installation.
    // False with `recorded == false` when the scope has never committed anything.
    std::array<uint8_t, kDeviceBytes> device{};
};

// The last round the process that owns the worker finished, as it wrote it down for every other
// process to read. Only counters and fixed words, so the file can be shown or attached to a bug
// report: no URL, no account, no spelling, no text.
struct RoundRecord {
    // False when no round has been recorded for the scope being asked about.
    bool present = false;
    // The full scope the round belongs to: which installation, talking to which server, in which
    // directory, as which account. A round belongs to a relationship, not to an installation: two
    // directories under one account are two separate remote histories, and reporting directory A's
    // successful round while directory B has never run is the defect this field exists to prevent.
    std::array<uint8_t, kDeviceBytes> device{};
    std::string scope;
    // `Status::error` as its stable lower-case word ("ok", "transient", "auth", ...).
    std::string error;
    bool converged = false;
    bool uploaded = false;
    bool completedClear = false;
    size_t peersListed = 0;
    size_t peersMerged = 0;
    size_t rowsMerged = 0;
    // No HTTP answer arrived at all: refused, timed out, or TLS failed. This is what tells "the
    // server cannot be reached" apart from "the server answered and refused us", and it cannot be
    // recovered from the queue alone.
    bool unreachable = false;
    // The round reached the server: at least one request was answered.
    bool remoteReached() const { return present && !unreachable; }
};

// Reads and writes that record beside the profile. Both are best-effort and content-free; a
// failed write costs the next process a lookup, never a round.
//
// `scope` is `sync::scopeId(settings)` -- the digest of server, directory and account. The host
// passes its active scope, so a record left by another relationship is simply not returned.
bool readRoundRecord(const std::string &path, const std::string &scope, RoundRecord &out,
                     std::string &error);
bool writeRoundRecord(const std::string &path, const std::array<uint8_t, kDeviceBytes> &device,
                      const std::string &scope, const Status &status, std::string &error);

// The WebDAV client. Standard verbs only: PROPFIND Depth:1 to list, GET to read, PUT to write,
// MKCOL to create the two collections a first sync needs. A transport failure is retried under
// the bounded policy; an authentication challenge is answered once and never retried blind, so
// a wrong password cannot lock an account.
class WebDavClient {
  public:
    WebDavClient(const SyncConfig &, HttpTransport &);
    ~WebDavClient() { credentials_.wipe(); }

    // Validates the configuration without any I/O. `detail` is a fixed string.
    bool validate(std::string &detail) const;
    // The credential the next requests authenticate with. Held for the client's lifetime only.
    void setCredentials(const Credentials &);
    // Clears the per-round retry observation. The service calls this once per round, so
    // `retried()` and `attempts()` describe the round rather than only the last request.
    void beginRound() {
        retried_ = false;
        attempts_ = 0;
        lastAttempts_ = 0;
    }
    // Any request in this round needed a second try.
    bool retried() const { return retried_; }
    // Requests issued in this round, challenge round trips included. A round that reads four
    // peers issues at least five of these, which is what a settings page shows as "work done",
    // and why it is accumulated instead of taken from the last request alone.
    unsigned attempts() const { return attempts_; }
    // The last request's own attempt count, for a regression that wants that figure.
    unsigned lastAttempts() const { return lastAttempts_; }
    long lastStatus() const { return lastStatus_; }

    // Both URLs, for diagnostics in tests. Never printed by the module itself.
    std::string directoryUrl() const;
    std::string devicesUrl() const;
    std::string deviceUrl(const std::array<uint8_t, kDeviceBytes> &) const;

    // `kind == ErrorKind::None` on success. `status` is the last HTTP status seen.
    ErrorKind ensureCollections(long &status);
    ErrorKind list(std::vector<std::array<uint8_t, kDeviceBytes>> &out, long &status);
    ErrorKind read(const std::array<uint8_t, kDeviceBytes> &, std::vector<uint8_t> &out,
                   long &status);
    ErrorKind write(const std::vector<uint8_t> &bytes, long &status);

  private:
    // One logical request: the unauthenticated attempt, the challenge, the authenticated retry,
    // and the bounded transient retry around all of it.
    ErrorKind perform(const char *method, const std::string &url,
                      const std::vector<std::pair<std::string, std::string>> &headers,
                      const std::string &body, size_t maxBytes, HttpResponse &response);
    ErrorKind classify(const HttpResponse &) const;

    SyncConfig config_;
    HttpTransport &transport_;
    Credentials credentials_;
    std::string authority_;
    std::string prefix_;
    std::vector<std::string> segments_;
    bool retried_ = false;
    unsigned attempts_ = 0;
    unsigned lastAttempts_ = 0;
    long lastStatus_ = 0;
};

// The background interface a desktop host calls.
//
//   SyncService service(config, store);
//   service.setCredentials(readPlatformCredential());
//   service.start();
//   service.request();                  // returns immediately
//   ...                                 // typing is unaffected
//   Status status;
//   if (service.poll(status)) { /* end of composition: adopt the merged profile */ }
class SyncService {
  public:
    SyncService(SyncConfig, std::shared_ptr<LocalStore>,
                std::shared_ptr<HttpTransport> = nullptr);
    ~SyncService();
    SyncService(const SyncService &) = delete;
    SyncService &operator=(const SyncService &) = delete;

    // Starts the worker. The host calls this once during startup, never from the input thread.
    void start();
    // Cancels between network steps and joins the worker. Use on the shutdown thread.
    void stop();

    // Coalesces requests, including one follow-up while a round is running.
    // Returns true when a new request was queued.
    bool request();
    // Takes the newest status; true when there is one this caller has not seen yet.
    bool poll(Status &);
    // The newest status without consuming it.
    Status peek() const;

    // The credential for the next round. Called by the settings thread after the user edits
    // the account. Retained in memory until replaced or cleared.
    void setCredentials(Credentials);
    // The credential store had nothing usable: the next round reports Auth without sending a
    // request.
    void clearCredentials();
    // Called on the worker for each round, outside service locks.
    void setCredentialProvider(std::function<Credentials()> provider);
    // Called on the worker right after a round that committed rows this device did not already
    // have — a peer's confirmations folded in, or a clear another device propagated. The host
    // uses it to make its own readers reload; it must not block, because the worker is the only
    // thread that performs rounds.
    void setMergeObserverHook(std::function<void()> hook);
    // Called on the worker after every finished round, with the same counters `poll` would hand
    // out. The host persists them so a second process — `chengyin-sync state`, or the Windows
    // settings program while a TSF host owns the worker — can report what this profile's last
    // round actually did instead of "another process has it". Must not block.
    void setRoundObserverHook(std::function<void(const Status &)> hook);

    // Commit the local clear first. When enabled, queue remote coverage on the worker.
    ClearOutcome clearLocalLearning();
    // The same restricted to this device: used when sync is off, and by a host that has no
    // sync configured at all. Never touches a remote.
    ClearOutcome clearThisDeviceOnly();

    // What the persisted transaction says about this device's learning, with no network and no
    // worker. This is what a status command answers with when it is not the process running the
    // rounds: the queue and the clear obligation are on disk, so every process can read the same
    // answer instead of one of them saying "another process has it".
    //
    // `round` is the last finished round as the owning process recorded it, when it recorded one
    // under this device's identity. It is what turns "the queue is empty" into "the queue is empty
    // because a round just succeeded" or "because no round has run yet". `remoteReached` is the
    // one thing no queue can prove: it is true only when a recorded round reached the server.
    RoundSummary summarize(const std::array<uint8_t, kDeviceBytes> &device, bool recover = true);

    void setEnabled(bool);
    bool enabled() const;
    // True while a round is running or one has been requested and not started.
    bool busy() const;

    // Runs one round on the calling thread, bypassing the worker. The integration test steps
    // through an offline/online sequence with this; a desktop host uses `request()`.
    Status round();

    // Content-free counters, safe to log. `size_t` rather than `unsigned long`: the peer and row
    // figures they accumulate are `size_t`, and on MSVC x64 `unsigned long` is 32-bit, so the
    // narrower type would be a truncating conversion there.
    struct Counters {
        size_t rounds = 0;
        size_t failed = 0;
        size_t uploaded = 0;
        size_t merged = 0;
        size_t rejected = 0;
    };
    Counters counters() const;

  private:
    void run();
    void publish(const Status &);
    ClearOutcome clear(bool synchronized);

    SyncConfig config_;
    std::shared_ptr<LocalStore> store_;
    std::shared_ptr<HttpTransport> transport_;

    mutable std::mutex mutex_;
    std::condition_variable wake_;
    bool stopping_ = false;
    bool running_ = false;
    bool requested_ = false;
    bool enabled_ = true;
    std::mutex roundMutex_;
    std::mutex localMutex_;
    uint64_t localRevision_ = 0;
    bool hasStatus_ = false;
    bool statusConsumed_ = true;
    Status status_;
    std::function<Credentials()> credentialProvider_;
    std::function<void()> mergeObserverHook_;
    std::function<void(const Status &)> roundObserverHook_;
    Credentials credentials_;
    bool credentialsAvailable_ = false;
    Counters counters_{};
    // Set by `stop()`, read between a round's steps. A transport call already in flight cannot be
    // interrupted, so the wait is bounded by one request's timeout, not by the retry budget.
    std::atomic<bool> cancelling_{false};

    std::thread worker_;
};

} // namespace webdav
} // namespace chengyin
