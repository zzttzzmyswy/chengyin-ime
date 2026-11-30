// SPDX-License-Identifier: GPL-3.0-or-later
//
// The transaction record `<profile>.sync.pending`, as a format rather than as one file's private
// business.
//
// It lives in a header because two translation units have to agree on it and only one of them can
// link the transport:
//
//  * `platforms/common/webdav_sync.cpp` owns the record: `commit` writes it, `load` reads it.
//  * `platforms/fcitx5/profile_store.cpp` is the host's writer. It reads the *profile* file as its
//    baseline, and a record whose publish was interrupted means that profile is stale. It has to
//    settle the record before reading, or the confirmation the user just made is recorded on top of
//    the history the clear removed. It deliberately does not link the transport, so the rule has to
//    be reachable without libcurl.
//
// One definition, two callers: the format lives here so the two cannot drift.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace chengyin {
namespace webdav {
namespace record {

// The record's own magic, so a profile or a sync file can never be mistaken for it.
inline constexpr char kPendingMagic[8] = {'M', 'S', 'W', 'Y', 'Q', 'U', 'E', '0'};
// v1 is the receipt fields alone; v2 appends the complete committed transaction.
inline constexpr uint16_t kPendingVersion = 1;
inline constexpr size_t kPendingHeader = 8 + 2 + 2 + 4;
// device(16) flags(1) reserved(1) reserved(2) digest(32) profile size(4) profile prefix(16)
inline constexpr size_t kPendingBody = 16 + 1 + 1 + 2 + 32 + 4 + 16;
inline constexpr size_t kPendingBytes = kPendingHeader + kPendingBody;
inline constexpr size_t kDigestAt = kPendingHeader + 16 + 4;
inline constexpr size_t kProfileSizeAt = kDigestAt + 32;
inline constexpr size_t kProfilePrefixAt = kProfileSizeAt + 4;

// v2 stores the complete transaction after the v1 receipt fields.
inline constexpr size_t kPreviousAt = kPendingBytes;
inline constexpr size_t kRevisionAt = kPreviousAt + 16;
inline constexpr size_t kSyncSizeAt = kRevisionAt + 32;
inline constexpr size_t kPayloadAt = kSyncSizeAt + 4;

inline constexpr uint8_t kFlagNeedsUpload = 1;
inline constexpr uint8_t kFlagClearPending = 2;
inline constexpr uint8_t kFlagHasDigest = 4;

// `MSWYUSR1`/`MSWYUSR2` both carry the event clock as one little-endian word at the same offset,
// which is why the test below needs no parse.
inline constexpr size_t kProfileClockAt = 12;
inline constexpr size_t kProfileMinimum = 20;
// `MSWYSYN0`'s clear mark (`SyncState::cleared_at`) and its fixed header size.
inline constexpr size_t kSyncMagicBytes = 8;
inline constexpr size_t kSyncHeader = 52;
inline constexpr size_t kSyncClearMarkAt = 32;

inline uint32_t crc32(const uint8_t *data, size_t size) {
    static const auto table = [] {
        std::array<uint32_t, 256> entries{};
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t value = i;
            for (int bit = 0; bit < 8; ++bit) {
                value = (value & 1) ? 0xedb88320u ^ (value >> 1) : value >> 1;
            }
            entries[i] = value;
        }
        return entries;
    }();
    uint32_t crc = 0xffffffffu;
    for (size_t i = 0; i < size; ++i) {
        crc = table[(crc ^ data[i]) & 0xff] ^ (crc >> 8);
    }
    return crc ^ 0xffffffffu;
}

inline uint16_t read16(const std::vector<uint8_t> &in, size_t at) {
    return static_cast<uint16_t>(in[at] | (in[at + 1] << 8));
}
inline uint32_t read32(const std::vector<uint8_t> &in, size_t at) {
    return static_cast<uint32_t>(in[at]) | (static_cast<uint32_t>(in[at + 1]) << 8) |
           (static_cast<uint32_t>(in[at + 2]) << 16) | (static_cast<uint32_t>(in[at + 3]) << 24);
}

// What a record says, once it has been proven to be one this build understands.
struct Record {
    uint16_t version = 0;
    std::array<uint8_t, 16> device{};
    uint8_t flags = 0;
    // The profile and metadata the transaction committed. Only v2 carries them.
    std::vector<uint8_t> profile;
    std::vector<uint8_t> sync;
    bool hasPayload = false;

    bool clearPending() const { return (flags & kFlagClearPending) != 0; }
    bool needsUpload() const { return (flags & kFlagNeedsUpload) != 0; }
};

// Parses `raw` as a record. False when the bytes are not a record this build understands, so the
// caller treats the file as absent rather than guessing.
inline bool parse(const std::vector<uint8_t> &raw, Record &out) {
    if (raw.size() < kPendingBytes || std::memcmp(raw.data(), kPendingMagic, sizeof(kPendingMagic)) != 0) {
        return false;
    }
    if (read32(raw, 12) != crc32(raw.data() + kPendingHeader, raw.size() - kPendingHeader)) { return false; }
    const uint16_t version = read16(raw, 8);
    out = Record{};
    out.version = version;
    std::memcpy(out.device.data(), raw.data() + kPendingHeader, 16);
    out.flags = raw[kPendingHeader + 16];
    if (version == kPendingVersion) {
        // A v1 record ends here. Reading the v2 fields out of it is an over-read for every
        // legitimate v1 queue, which the third review measured under AddressSanitizer.
        return raw.size() == kPendingBytes;
    }
    if (!(version == 2 && raw.size() >= kPayloadAt)) { return false; }
    const size_t profileSize = read32(raw, kProfileSizeAt);
    const size_t syncSize = read32(raw, kSyncSizeAt);
    if (profileSize > (4u * 1024u * 1024u) || syncSize > (4u * 1024u * 1024u + 64u * 1024u) ||
        profileSize + syncSize != raw.size() - kPayloadAt) {
        return false;
    }
    out.hasPayload = true;
    out.profile.assign(raw.begin() + static_cast<std::ptrdiff_t>(kPayloadAt),
                       raw.begin() + static_cast<std::ptrdiff_t>(kPayloadAt + profileSize));
    out.sync.assign(raw.begin() + static_cast<std::ptrdiff_t>(kPayloadAt + profileSize), raw.end());
    return true;
}

// This device's event clock as a profile file records it, or 0 when there is no usable header.
inline uint32_t profileClock(const std::vector<uint8_t> &profile) {
    if (profile.size() < kProfileMinimum) { return 0; }
    if (std::memcmp(profile.data(), "MSWYUSR1", 8) != 0 &&
        std::memcmp(profile.data(), "MSWYUSR2", 8) != 0) {
        return 0;
    }
    return read32(profile, kProfileClockAt);
}

// The metadata's clear mark, or 0 when it carries none (absent, malformed, or never cleared).
inline uint32_t clearMark(const std::vector<uint8_t> &metadata) {
    if (metadata.size() < kSyncHeader) { return 0; }
    if (std::memcmp(metadata.data(), "MSWYSYN0", kSyncMagicBytes) != 0) { return 0; }
    return read32(metadata, kSyncClearMarkAt);
}

// Whether a record's *prefix* claims a pending clear. Deliberately not validated: this is a cheap
// filter for a caller on a hot path, which may skip reading a multi-megabyte payload when the answer
// is no. A caller that gets `true` still parses the whole record before acting on it, so a damaged
// prefix can only cost a wasted read, never a wrong decision.
inline bool prefixClaimsClearPending(const std::vector<uint8_t> &prefix) {
    if (prefix.size() < kPendingHeader + 16 + 1) { return false; }
    if (std::memcmp(prefix.data(), kPendingMagic, sizeof(kPendingMagic)) != 0) { return false; }
    return (prefix[kPendingHeader + 16] & kFlagClearPending) != 0;
}

// Whether a profile can be published under this metadata. An envelope must satisfy
// `cleared_at <= clock`, so a profile whose clock has fallen *below* the mark cannot be the history
// the transaction describes: the clear that set the mark also raised this profile's clock.
//
// Strictly below, not at-or-below. A profile that has been learned on since the transaction sits at
// or above the mark and must be left alone -- and a profile learned on *after an interrupted clear*
// can land exactly on the mark, which this test therefore cannot catch. That case is prevented by
// settling the record before the host reads its baseline (see `staleProfile` below), not by widening
// this test: widening it would discard the very learning it is meant to keep.
inline bool clockBelowMark(const std::vector<uint8_t> &profile,
                           const std::vector<uint8_t> &metadata) {
    const uint32_t mark = clearMark(metadata);
    return mark != 0 && profileClock(profile) < mark;
}

// Whether the profile a caller is about to use is provably the one the recorded transaction did not
// finish publishing, and what to use instead.
//
// True only when all of the following hold, each of which the format guarantees rather than infers:
//  * the record carries a payload, so it names a complete committed profile;
//  * it also records a pending clear, so its metadata carries the clear mark that dates the publish;
//  * the profile on disk carries no clear mark of its own yet (its clock is below the record's), so
//    it predates the clear instead of postdating it.
//
// `committed` receives the record's profile. Nothing here writes; the caller publishes it through
// whatever atomic replace it already owns.
inline bool staleProfile(const std::vector<uint8_t> &onDisk, const Record &record,
                         std::vector<uint8_t> &committed) {
    if (!record.hasPayload || !record.clearPending()) { return false; }
    if (!clockBelowMark(onDisk, record.sync)) { return false; }
    committed = record.profile;
    return true;
}

} // namespace record
} // namespace webdav
} // namespace chengyin
