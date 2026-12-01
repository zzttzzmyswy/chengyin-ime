// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "common.h"
#include "preferences.h"
#include <algorithm>
#include <functional>
#include <vector>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <string>
namespace chengyin {
// Bounded event queue. No disk access or profile serialization on the key thread.
// A failed save keeps the event at the head and retries it under a bounded
// budget; only shutdown abandons the remaining queue. The destructor joins
// before the TIP can unload.
class LearningWriter {
  public:
    // The retry budget is injectable so regressions exercise recovery and
    // exhaustion deterministically instead of waiting out the production budget.
    explicit LearningWriter(std::wstring path, LearningRetryPolicy policy = {},
                            std::function<void()> saved = {});
    ~LearningWriter();
    bool enqueue(const uint8_t *, size_t, const uint8_t *, size_t, uint32_t matchingFlags = 0);
    DWORD generation() const { return epoch_.current(); }
    // Called only after the host accepted the write. Return true when the local
    // session learned it and its updated profile may be adopted.
    bool acknowledge(ChengyinSession *, DWORD sessionGeneration, DWORD editGeneration, uint32_t matchingFlags);
    LearningWriterStats stats() const;
    // True while a confirmed selection is still queued or being saved. The disk
    // snapshot is older than it, so a plain reload must not adopt that snapshot
    // over the choice the user already made.
    bool pending() const;
    // True when a snapshot carrying `revision` predates this writer's own last
    // successful save, or a save is still in flight. Adopting such a snapshot
    // would roll the in-memory profile back behind a choice already persisted
    // here; the next revision poll supersedes it instead.
    bool supersedes(DWORD revision) const;
  private:
    bool enqueue(const LearningSelection &, uint32_t matchingFlags, DWORD editGeneration);
    void run();
    struct Event {
        LearningSelection selection;
        DWORD epoch = 0;
        uint32_t matchingFlags = 0;
    };
    ModuleLifetime lifetime_;
    std::wstring path_;
    LearningEpoch epoch_;
    LearningRetryPolicy policy_;
    std::function<void()> saved_;
    mutable std::mutex mutex_;
    std::condition_variable wake_;
    // Fixed-size ring allocated once before the worker starts, outside the
    // caller's (possibly small) thread stack. Enqueue never resizes it.
    std::vector<Event> events_;
    size_t first_ = 0, count_ = 0;
    bool stop_ = false;
    // Retry state for the head event, and counters that never hold input text.
    unsigned attempts_ = 0;
    ULONGLONG firstAttempt_ = 0;
    // Highest revision this writer has published, so a stale snapshot can be
    // recognised after the queue has already drained.
    DWORD savedRevision_ = 0;
    mutable LearningWriterStats stats_{};
    std::thread thread_;
};
}
