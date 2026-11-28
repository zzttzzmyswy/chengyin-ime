// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "chengyin_ime.h"
#include <algorithm>
#include <array>

namespace chengyin {
// A single acknowledged host write can train a segment and its completed
// multi-segment phrase. Keep them together across queuing, retries and clears.
struct LearningPair {
    std::array<uint8_t, CHENGYIN_MAX_INPUT_BYTES + 1> key{};
    std::array<uint8_t, CHENGYIN_MAX_TEXT_BYTES + 1> text{};
    size_t keySize = 0, textSize = 0;

    bool valid() const {
        return keySize > 0 && keySize < key.size() && textSize > 0 && textSize < text.size();
    }
    static LearningPair capture(const ChengyinSession *session, uint32_t keyField, uint32_t textField) {
        LearningPair pair;
        const auto k = chengyin_session_text(session, keyField, 0, pair.key.data(), pair.key.size());
        const auto t = chengyin_session_text(session, textField, 0, pair.text.data(), pair.text.size());
        if (k > 1 && t > 1 && static_cast<size_t>(k) <= pair.key.size() && static_cast<size_t>(t) <= pair.text.size()) {
            pair.keySize = static_cast<size_t>(k - 1);
            pair.textSize = static_cast<size_t>(t - 1);
        }
        return pair;
    }
};
struct LearningSelection {
    LearningPair segment, phrase;

    static LearningSelection capture(const ChengyinSession *session) {
        return {LearningPair::capture(session, CHENGYIN_TEXT_LEARNING_KEY, CHENGYIN_TEXT_COMMIT),
                LearningPair::capture(session, CHENGYIN_TEXT_LEARNING_PHRASE_KEY, CHENGYIN_TEXT_LEARNING_PHRASE)};
    }
    // Convenience for a host event that has only one row.
    static LearningSelection single(const uint8_t *key, size_t k, const uint8_t *text, size_t t) {
        LearningSelection selection;
        auto &pair = selection.segment;
        if (key && k && k < pair.key.size() && text && t && t < pair.text.size()) {
            std::copy_n(key, k, pair.key.begin());
            std::copy_n(text, t, pair.text.begin());
            pair.keySize = k;
            pair.textSize = t;
        }
        return selection;
    }
    bool record(ChengyinProfile *profile, uint32_t flags) const {
        const auto apply = [profile, flags](const LearningPair &p) {
            return p.valid() && chengyin_profile_record_selection(
                                    profile, p.key.data(), p.keySize, p.text.data(), p.textSize, flags) == 0;
        };
        const bool one = apply(segment);
        return apply(phrase) || one;
    }
};
}
