// SPDX-License-Identifier: GPL-3.0-or-later
#include "learning_writer.h"
#include "preferences.h"
#include <algorithm>
#include <chrono>
namespace chengyin {
LearningWriter::LearningWriter(std::wstring path, LearningRetryPolicy policy,
                               std::function<void()> saved) : path_(std::move(path)),
    epoch_(profileEpochName(path_).c_str()), policy_(policy), saved_(std::move(saved)), events_(128), thread_([this] {
    run();
}) {}
LearningWriter::~LearningWriter() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stop_ = true;
    }
    wake_.notify_one();
    if (thread_.joinable())
        thread_.join();
}
bool LearningWriter::enqueue(const uint8_t *key, size_t keySize, const uint8_t *text, size_t textSize, uint32_t matchingFlags) {
    return enqueue(LearningSelection::single(key, keySize, text, textSize), matchingFlags, generation());
}
bool LearningWriter::acknowledge(ChengyinSession *session, DWORD sessionGeneration, DWORD editGeneration, uint32_t flags) {
    if (generation() != editGeneration)
        return false; // A clear/import intervened while the host was writing.
    auto selection = LearningSelection::capture(session);
    if (sessionGeneration != editGeneration) {
        // The active composition is still using the retired profile. Keep only
        // the segment confirmed in the new generation, never its earlier prefix.
        selection.phrase = {};
        if (selection.segment.valid())
            enqueue(selection, flags, editGeneration);
        return false;
    }
    if (chengyin_session_learn_commit(session) <= 0)
        return false;
    enqueue(selection, flags, editGeneration);
    return true;
}
bool LearningWriter::enqueue(const LearningSelection &selection, uint32_t matchingFlags, DWORD editGeneration) {
    if (!epoch_.valid() || (!selection.segment.valid() && !selection.phrase.valid())) {
        std::lock_guard<std::mutex> lock(mutex_);
        ++stats_.rejected; // counted without any input content
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stop_ || count_ == events_.size()) {
            ++stats_.rejected; // full queue or shutting down; content never recorded
            return false;
        }
        auto &event = events_[(first_ + count_) % events_.size()];
        event.selection = selection;
        event.epoch = editGeneration;
        event.matchingFlags = matchingFlags;
        ++count_;
    }
    wake_.notify_one();
    return true;
}
LearningWriterStats LearningWriter::stats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return stats_;
}
bool LearningWriter::pending() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return count_ > 0;
}
bool LearningWriter::supersedes(DWORD revision) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return count_ > 0 || revision < savedRevision_;
}
void LearningWriter::run() {
    for (;;) {
        Event event;
        std::unique_lock<std::mutex> lock(mutex_);
        wake_.wait(lock, [this] {return stop_ || count_ > 0;});
        if (!count_)
            return;
        // Peek: the head stays queued until it is finished with, so a temporary
        // storage failure never loses a selection that input already confirmed.
        event = events_[first_];
        if (!attempts_)
            firstAttempt_ = GetTickCount64();
        lock.unlock();
        // Reload under the cross-process named lock, so another app's selection
        // or a Settings clear/import cannot be overwritten by a stale snapshot.
        ProfileUpdate outcome = ProfileUpdate::retry;
        DWORD writtenRevision = 0;
        try {
            outcome = updateProfile(path_, event.selection, &event.epoch, event.matchingFlags, writtenRevision);
        } catch (...) { /* Input remains usable if learning storage fails. */ }
        if (outcome == ProfileUpdate::saved && saved_) {
            try { saved_(); } catch (...) { /* Disk commit succeeded; periodic sync can retry. */ }
        }
        lock.lock();
        if (outcome == ProfileUpdate::saved || outcome == ProfileUpdate::invalidated) {
            first_ = (first_ + 1) % events_.size();
            --count_;
            attempts_ = 0;
            firstAttempt_ = 0;
            if (outcome == ProfileUpdate::saved) {
                ++stats_.saved;
                // Record what this save published so a snapshot the watcher
                // loaded before it is recognised as stale afterwards.
                savedRevision_ = writtenRevision;
            } else
                ++stats_.invalidated; // a clear/import generation moved under it
            continue;
        }
        ++attempts_;
        ++stats_.retried;
        // Bounded: the head is abandoned as soon as EITHER bound is spent, so a
        // permanently unavailable store cannot stall the queue or the unload.
        const auto spent = GetTickCount64() - firstAttempt_;
        if (attempts_ >= policy_.attempts || spent >= policy_.window) {
            first_ = (first_ + 1) % events_.size();
            --count_;
            attempts_ = 0;
            firstAttempt_ = 0;
            ++stats_.exhausted;
            continue;
        }
        // Unload does not wait out the budget: once a save has actually failed
        // while stopping, the remaining events are dropped instead of each
        // repeating the same timeout. Events that still save do get drained.
        if (stop_) {
            stats_.abandoned += count_;
            count_ = 0;
            return;
        }
        // Back off outside the lock; input keeps queueing while we wait. The shift
        // is capped so a large injected attempt budget cannot shift out of range.
        const unsigned shift = std::min(attempts_ - 1, 16u);
        const auto backoff = std::min<ULONGLONG>(policy_.window - spent,
                                                 static_cast<ULONGLONG>(policy_.backoff) << shift);
        wake_.wait_for(lock, std::chrono::milliseconds(backoff), [this] {return stop_;});
    }
}
}
