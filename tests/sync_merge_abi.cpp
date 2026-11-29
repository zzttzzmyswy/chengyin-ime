// SPDX-License-Identifier: GPL-3.0-or-later
// The sync half of the C ABI, exercised through the same calls a desktop adapter makes:
// two offline profiles, one envelope each way, then every ownership and refusal path.
//
// What this proves is the ABI contract, not the merge semantics — those are covered by
// crates/ime-core/tests/sync_merge.rs. Here the questions are: does every returned handle
// free exactly once, does a refused envelope really leave both handles untouched, and does
// a handle survive being copied out and read back?
#include "chengyin_ime.h"
#include <cassert>
#include <cstring>
#include <vector>

static std::vector<uint8_t> export_sync(ChengyinProfile *profile, const ChengyinSync *sync) {
    const int size = chengyin_profile_export_sync(profile, sync, nullptr, 0);
    assert(size > 0);
    std::vector<uint8_t> bytes(size);
    assert(chengyin_profile_export_sync(profile, sync, bytes.data(), bytes.size()) == size);
    return bytes;
}

static std::vector<uint8_t> profile_bytes(const ChengyinProfile *profile) {
    const int size = chengyin_profile_binary(profile, nullptr, 0);
    assert(size > 0);
    std::vector<uint8_t> bytes(size);
    assert(chengyin_profile_binary(profile, bytes.data(), bytes.size()) == size);
    return bytes;
}

static std::vector<uint8_t> sync_bytes(const ChengyinSync *sync) {
    const int size = chengyin_sync_binary(sync, nullptr, 0);
    assert(size > 0);
    std::vector<uint8_t> bytes(size);
    assert(chengyin_sync_binary(sync, bytes.data(), bytes.size()) == size);
    return bytes;
}

static void record(ChengyinProfile *profile, const char *key, const char *text, int times) {
    for (int i = 0; i < times; ++i) {
        assert(chengyin_profile_record_selection(
                   profile, reinterpret_cast<const uint8_t *>(key), std::strlen(key),
                   reinterpret_cast<const uint8_t *>(text), std::strlen(text), 0) == 0);
    }
}

int main() {
    // Exactly 16 bytes: the ABI's identity is opaque, so it is filled rather than written as a
    // string literal (which would need a 17th byte for the terminator).
    uint8_t a_id[16];
    uint8_t b_id[16];
    std::memcpy(a_id, "device-aaaaaaaaa", sizeof(a_id));
    std::memcpy(b_id, "device-bbbbbbbbb", sizeof(b_id));

    // A degenerate identity cannot tell two copies apart, so it is refused outright.
    const uint8_t zero_id[16] = {};
    uint8_t same_id[16];
    std::memset(same_id, 0x5a, sizeof(same_id));
    assert(chengyin_sync_new(nullptr) == nullptr);
    assert(chengyin_sync_new(zero_id) == nullptr);
    assert(chengyin_sync_new(same_id) == nullptr);

    auto *sync_a = chengyin_sync_new(a_id);
    auto *sync_b = chengyin_sync_new(b_id);
    assert(sync_a && sync_b);
    uint8_t read_back[16] = {};
    assert(chengyin_sync_device(sync_a, read_back) == 0);
    assert(!std::memcmp(read_back, a_id, sizeof(a_id)));
    assert(chengyin_sync_device(nullptr, read_back) == CHENGYIN_INVALID);

    auto *a = chengyin_profile_new(nullptr, 0);
    auto *b = chengyin_profile_new(nullptr, 0);
    assert(a && b);
    record(a, "shi", "是", 3);
    record(b, "shi", "是", 3);
    assert(chengyin_profile_count(a) == 1);

    // The shared base has to be established before either side's later confirmations can be
    // attributed; one exchange does that, exactly as the two-device test does.
    auto a_out = export_sync(a, sync_a);
    auto b_out = export_sync(b, sync_b);
    assert(chengyin_profile_merge_sync(a, sync_a, b_out.data(), b_out.size()) == 0);
    assert(chengyin_profile_merge_sync(b, sync_b, a_out.data(), a_out.size()) == 0);
    record(a, "shi", "是", 1);
    record(b, "shi", "是", 2);

    a_out = export_sync(a, sync_a);
    b_out = export_sync(b, sync_b);
    // One row changes on each side. The two archives are not byte-identical: a row keeps the
    // `sequence` this device last saw it at, and that is deliberately local. What must agree is
    // the count and the exported attribution.
    assert(chengyin_profile_merge_sync(a, sync_a, b_out.data(), b_out.size()) == 1);
    assert(chengyin_profile_merge_sync(b, sync_b, a_out.data(), a_out.size()) == 1);
    const auto a_after = export_sync(a, sync_a);
    const auto b_after = export_sync(b, sync_b);
    assert(a_after.size() == b_after.size());
    // Every envelope differs only in the reporting device id (bytes 12..28) and the CRC.
    assert(!std::memcmp(a_after.data() + 44, b_after.data() + 44,
                        a_after.size() - 44));

    // Replaying the same envelope must change neither the profile nor the outcome.
    const auto before = profile_bytes(a);
    assert(chengyin_profile_merge_sync(a, sync_a, b_out.data(), b_out.size()) == 0);
    assert(profile_bytes(a) == before);

    // A refused envelope changes NOTHING — not one byte of either handle.
    const auto state_before = sync_bytes(sync_a);
    std::vector<uint8_t> truncated(b_out.begin(), b_out.end() - 1);
    assert(chengyin_profile_merge_sync(a, sync_a, truncated.data(), truncated.size()) ==
           CHENGYIN_INVALID);
    assert(chengyin_profile_merge_sync(a, sync_a, nullptr, 0) == CHENGYIN_INVALID);
    assert(chengyin_profile_merge_sync(nullptr, sync_a, b_out.data(), b_out.size()) ==
           CHENGYIN_INVALID);
    assert(chengyin_profile_merge_sync(a, nullptr, b_out.data(), b_out.size()) == CHENGYIN_INVALID);
    assert(profile_bytes(a) == before);
    assert(sync_bytes(sync_a) == state_before);

    // A short output buffer writes nothing but still reports the required size.
    const auto envelope = export_sync(a, sync_a);
    std::vector<uint8_t> small(envelope.size() - 1, 0xff);
    assert(chengyin_profile_export_sync(a, sync_a, small.data(), small.size()) ==
           static_cast<int>(envelope.size()));
    assert(small.front() == 0xff);

    // The sync metadata round-trips through the ABI and is separately identified from the
    // envelope: neither is accepted where the other belongs.
    const auto metadata = sync_bytes(sync_a);
    auto *restored = chengyin_sync_new_binary(metadata.data(), metadata.size());
    assert(restored);
    assert(sync_bytes(restored) == metadata);
    assert(chengyin_sync_new_binary(envelope.data(), envelope.size()) == nullptr);
    assert(chengyin_sync_new_binary(metadata.data(), metadata.size() - 1) == nullptr);
    chengyin_sync_free(restored);

    // Clearing is a causal boundary: the profile empties and a pre-clear envelope cannot
    // bring the content back.
    assert(chengyin_profile_clear_sync(a, sync_a) == 0);
    assert(chengyin_profile_count(a) == 0);
    assert(chengyin_profile_merge_sync(a, sync_a, b_out.data(), b_out.size()) == 0);
    // B's single post-clear confirmation is what may cross; its pre-clear content may not.
    assert(chengyin_profile_count(a) <= 1);
    assert(chengyin_profile_clear_sync(nullptr, sync_a) == CHENGYIN_INVALID);

    chengyin_profile_free(a);
    chengyin_profile_free(b);
    chengyin_sync_free(sync_a);
    chengyin_sync_free(sync_b);
    // free(NULL) is safe for every owned type, as the header promises.
    chengyin_sync_free(nullptr);
    chengyin_profile_free(nullptr);
    return 0;
}
