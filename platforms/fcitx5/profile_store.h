// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <array>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include "chengyin_ime.h"

namespace chengyin {
// Bounded retry budget for one failed save. The shape and the defaults match the
// Windows writer (`platforms/windows/preferences.h`): at most this many attempts,
// never longer than this window measured from the first failure, backing off by
// doubling from backoffMs. Injectable so a regression can spend a whole budget in
// milliseconds instead of waiting out the production window.
struct LearningRetryPolicy {
    unsigned attempts = 4;
    uint64_t windowMs = 30000;
    unsigned backoffMs = 50;
};

// Counters that never hold input content, so they are safe to log or print.
struct ProfileStoreStats {
    uint64_t saved = 0;      // confirmed selections serialized into the file
    uint64_t superseded = 0; // dropped because reload() replaced the file first
    uint64_t rejected = 0;   // never queued: full queue, stopping, or writes disabled
    uint64_t retried = 0;    // publish attempts that failed against storage
    uint64_t exhausted = 0;  // batches whose retry budget ran out
    uint64_t dropped = 0;    // selections in those batches, plus those still queued at stop
};

// Disk half of the Fcitx learning path: one worker thread with its own profile
// copy, a bounded queue of confirmed selections, and an atomic replace (temporary
// file, fsync, rename, directory fsync). The input thread only copies bytes into
// the queue -- reading, serialization, fsync and rename never run there.
//
// The sync worker writes the same file through `FileStore` (webdav_sync), so this
// store is also its transaction seam: `adoptExternal` tells the worker's own view
// of the disk what the sync layer just published, and `publish`/`readBack` let the
// sync layer write through the writer that owns this file instead of beside it.
// Without that handover the writer's own "the file changed under me" guard fires
// on every save after a sync round, and the selections of that whole session are
// lost -- which is exactly what a clear followed by another selection showed.
//
// Linux runs one plugin process, so unlike Windows this class needs no
// cross-process lock and no destructive-generation or revision channels: the
// engine that owns this store is its only writer, and reload() is how a clear or
// an import happens.
//
// Queue bookkeeping and file I/O use separate mutexes on purpose. The state mutex
// only ever covers counters and the queue, so enqueue() never waits on a disk
// operation; the I/O mutex serializes one save against reload(), which is what
// keeps a save that was already in flight when the user cleared or imported from
// publishing the content that replaced it.
class ProfileStore final {
public:
    // Reads the file before the worker starts, so the caller can build its own
    // master profile from the very revision this store adopted. An empty `path`
    // means there is nowhere to persist to: no read, no write, available() false.
    explicit ProfileStore(std::string path, LearningRetryPolicy policy = {});
    ~ProfileStore();
    ProfileStore(const ProfileStore &) = delete;
    ProfileStore &operator=(const ProfileStore &) = delete;

    // False when there is nowhere to persist to. That is not the same as the file
    // being damaged; `warning()` says which.
    bool available() const { return !path_.empty(); }
    // The file this store owns. The sync host keeps its settings, installation identity and
    // parked per-account queues beside it, so one directory describes one installation.
    const std::string &path() const { return path_; }
    // The file's own bytes when they were usable, empty when it was absent or
    // unusable. Hand this to chengyin_profile_new.
    const std::vector<uint8_t> &initialBytes() const { return adopted_; }
    // Why this store started without a usable file, without any spelling or text.
    // Empty when the file was valid or simply absent.
    const std::string &warning() const { return requestWarning_.empty() ? warning_ : requestWarning_; }
    ProfileStoreStats stats() const;
    // Last failure, without any spelling or text. Empty when nothing failed.
    std::string lastError() const;

    // One host-confirmed selection. Never touches the disk and never waits for the
    // worker. Returns false when the event was refused.
    bool enqueue(const uint8_t *key, size_t keySize, const uint8_t *text, size_t textSize, uint32_t flags);

    // Ordinary reconfiguration keeps queued selections and the live master. Only
    // a changed file or an explicit .replace request supersedes the old generation.
    // When changed, adopted is the snapshot the caller must publish (empty on clear).
    bool reload(std::vector<uint8_t> &adopted, bool &changed);

    // Waits until nothing is queued and no batch is still being published, bounded
    // by timeoutMs. False means the bound was reached, not that data was lost: the
    // caller's own in-memory profile still has every selection.
    bool flush(uint64_t timeoutMs);

    // ---- the sync layer's transaction seam ----
    //
    // The WebDAV worker commits through `FileStore`, which publishes this very
    // file. Telling this store what landed is what keeps its own external-change
    // guard meaningful: the guard exists to refuse publishing over an edit this
    // store did not make, and a sync commit is an edit it has now been told about.
    // Called with `bytes` as published (the complete new profile). The master copy
    // and its `adopted_` baseline move to those bytes, so a selection queued after
    // the sync result is recorded on top of it rather than on the pre-sync copy.
    void adoptExternal(const std::vector<uint8_t> &bytes);
    // The bytes this store would write for the batch it holds. Used by the sync
    // layer when it has to publish a profile: it goes through this store, so the
    // result and an ordinary save share one queue and one baseline.
    void publish(const std::vector<uint8_t> &bytes);

private:
    // CHENGYIN_MAX_INPUT_BYTES and CHENGYIN_MAX_TEXT_BYTES, plus the NUL the ABI
    // getters reserve.
    struct Event {
        std::array<uint8_t, 64> key{};
        std::array<uint8_t, 257> text{};
        size_t keySize = 0;
        size_t textSize = 0;
        uint32_t flags = 0;
    };
    // What the target path turned out to hold.
    //
    // Unreadable, non-regular and over-limit paths may contain user data.
    // As with invalid profile bytes, a reload must succeed before writes resume.
    enum class FileState { Ready, Absent, Damaged, Blocked };
    // Outcome of one publish attempt. `Superseded` is not a failure: reload()
    // already discarded those selections on purpose.
    enum class SaveOutcome { Saved, Failed, Superseded };
    struct Shared;
    struct ReadResult {
        FileState state = FileState::Absent;
        std::vector<uint8_t> bytes;
    };
    // Bounded read: regular files only, at most MaxProfileBytes, validated through
    // the ABI so both this store and its caller start from bytes the ABI accepted.
    static ReadResult read(const std::string &path, bool validate = true);
    // Worker body. A member rather than a free function because the destructor
    // joins the thread before any member is destroyed, so it may safely touch
    // `shared_`, `path_` and `policy_`.
    void run();
    // Rebase the worker's master and its disk baseline on what the file now holds,
    // when something other than this store published it (the sync worker's
    // `FileStore`). A no-op for an unchanged file.
    void refreshFromDisk();
    // Publish the transaction record's profile when it provably did not reach the file, so the
    // batch about to be applied starts from the history the clear actually committed instead of
    // the one it removed. Called before any baseline is read; writes nothing in the ordinary case.
    void settleRecordedTransaction();
    // Publishes one serialized profile as a temporary file plus fsync plus rename
    // plus directory fsync. `generation` is the value the batch was collected
    // under; a mismatch means reload() replaced the file meanwhile, so the batch is
    // dropped rather than resurrecting it.
    SaveOutcome save(const std::vector<uint8_t> &bytes, uint64_t generation, std::string &error);

    std::string path_;
    LearningRetryPolicy policy_;
    std::shared_ptr<Shared> shared_;
    std::vector<uint8_t> adopted_;
    std::string warning_;
    std::string requestWarning_;
    // Declared last, so it is destroyed first and the join in the destructor body
    // is the only thing that ever touches a stopped worker.
    std::thread worker_;
};
} // namespace chengyin
