// SPDX-License-Identifier: GPL-3.0-or-later
// The Windows adapter's real capture/replay code, compiled portably against
// the C ABI. The background profile must match the live session byte-for-byte.
#include "../platforms/windows/learning_selection.h"
#include <cassert>
#include <cstring>
#include <string>
#include <vector>

static void type(ChengyinSession *session, const char *pinyin) {
    for (; *pinyin; ++pinyin) {
        assert(chengyin_session_process(session, *pinyin, 0) == CHENGYIN_HANDLED);
    }
}
static void select(ChengyinSession *session, const char *word) {
    for (;;) {
        for (int i = 0; i < chengyin_session_candidate_count(session); ++i) {
            uint8_t candidate[CHENGYIN_MAX_TEXT_BYTES + 1]{};
            assert(chengyin_session_text(session, CHENGYIN_TEXT_CANDIDATE, i, candidate, sizeof(candidate)) > 0);
            if (!std::strcmp(reinterpret_cast<char *>(candidate), word)) {
                assert(chengyin_session_process(session, CHENGYIN_KEY_SELECT_1 + i, 0) == CHENGYIN_HANDLED);
                return;
            }
        }
        assert(chengyin_session_has_next_page(session) > 0);
        chengyin_session_process(session, CHENGYIN_KEY_PAGE_DOWN, 0);
    }
}
static std::vector<uint8_t> serialize(ChengyinProfile *profile) {
    const int size = chengyin_profile_binary(profile, nullptr, 0);
    assert(size > 0);
    std::vector<uint8_t> bytes(size);
    assert(chengyin_profile_binary(profile, bytes.data(), bytes.size()) == size);
    return bytes;
}
static void round_trip(const char *spelling) {
    const char source[] = "quan'jia\t全家\t900\ntong\t童\t1000\ntong\t桶\t800\n";
    auto *dict = chengyin_dictionary_new_tsv(reinterpret_cast<const uint8_t *>(source), sizeof(source) - 1);
    assert(dict);
    auto *s = chengyin_session_new_with_dictionary(dict);
    auto *disk = chengyin_profile_new(nullptr, 0);
    assert(s && disk);
    assert(chengyin_session_configure(s, 9, 1) == 0);
    assert(chengyin_session_configure_incremental(s, 1) == 0);

    type(s, spelling);
    select(s, "全家");
    auto prefix = chengyin::LearningSelection::capture(s);
    assert(prefix.segment.valid() && !prefix.phrase.valid());
    assert(chengyin_session_learn_commit(s) == 1 && prefix.record(disk, 0));
    select(s, "桶");
    auto final = chengyin::LearningSelection::capture(s);
    assert(final.segment.valid() && final.phrase.valid());
    assert(!std::strcmp(reinterpret_cast<char *>(final.phrase.key.data()), spelling));
    assert(!std::strcmp(reinterpret_cast<char *>(final.phrase.text.data()), "全家桶"));
    assert(chengyin_session_learn_commit(s) == 1 && final.record(disk, 0));
    assert(!chengyin::LearningSelection::capture(s).phrase.valid());
    auto *memory = chengyin_session_profile(s);
    const auto bytes = serialize(disk);
    assert(bytes == serialize(memory));
    auto *reopened = chengyin_profile_new(bytes.data(), bytes.size());
    assert(reopened && chengyin_profile_count(reopened) == 3);
    chengyin_profile_free(reopened);
    chengyin_profile_free(memory);
    chengyin_profile_free(disk);
    chengyin_session_free(s);
    chengyin_dictionary_free(dict);
}
int main() {
    round_trip("quanjiatong");
    round_trip("quan'jia'tong"); // explicit segment boundaries survive a reload
}
