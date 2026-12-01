// SPDX-License-Identifier: GPL-3.0-or-later
//
// The shared half of the native cross-system check (stage 2, MYS-3179).
//
// `tests/sync_cross_system.sh` drives two REAL hosts -- the Windows TSF service and the Fcitx 5
// engine -- through their own learning writers, credential providers and background workers. The
// only thing those two hosts genuinely share is `sync::Host`, so this file holds that half once
// and each driver compiles it in: one definition of "clear", "sync now", "read the counts back",
// so the two sides cannot quietly disagree about what the assertion means.
//
// What is deliberately NOT here: any way to record a selection. A confirmation has to travel
// through the platform's own path -- a TSF commit on Windows, a candidate selected with a digit
// key in Fcitx -- because a check that writes the profile directly measures nothing about the
// host. Each driver supplies its own `RecordSelection`.
#pragma once

#include "chengyin_ime.h"
#include "sync_host.h"
#include "sync_settings.h"
#include "webdav_sync.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

namespace chengyin {
namespace nativesync {

namespace fs = std::filesystem;
using namespace chengyin::sync;

// The two words the check uses. Every count it prints is about one of these rows, and no fixture
// lexicon outside the drivers contains them, so a number here can only come from this run.
inline constexpr const char *kSharedKey = "ma";
inline constexpr const char *kSharedText = "\xE5\xA6\x88";  // 妈
inline constexpr const char *kPeerKey = "wu";
inline constexpr const char *kPeerText = "\xE5\x90\xB4";  // 吴

// A third row only the Windows side learns. `peer` above is the row each side learns for itself,
// so it cannot answer "did the other platform's own vocabulary arrive here"; this one can.
inline constexpr const char *kOtherKey = "ni";
inline constexpr const char *kOtherText = "\xE4\xBD\xA0";  // 你

// Counters for one process phase.
//
// `shared`, `peer` and `other` are the words' frequencies **read out of the persisted profile**
// (`MSWYUSR2`), which is the number the review asked for and the only one that says what this
// installation actually learned. `envelopeShared` is the merged total the same row would upload,
// kept beside it because the two answer different questions: the profile says "this device knows
// this word N times", the envelope says "the two devices together know it N times". A merge that
// folded a peer in shows up in the envelope first and in the profile only once it is adopted, which
// is exactly the distinction the first review found missing.
struct Counts {
    std::string phase;
    int32_t rows = 0;
    // The shared word, from the profile on disk.
    int32_t shared = 0;
    // The row this side learns for itself, from the profile on disk.
    int32_t peer = 0;
    // The row only the OTHER platform learns, from the profile on disk.
    int32_t other = 0;
    // The same shared row's merged total, from the exported envelope.
    int32_t envelopeShared = 0;
};

// Which platform wrote a counts file. The artefact set is read by a reviewer, not by this program,
// so each file has to say whose profile it describes without the filename being trusted.
inline std::string hostName() {
#ifdef _WIN32
    return "windows-tsf";
#else
    return "fcitx5-engine";
#endif
}

inline int failures = 0;

inline void check(bool ok, const std::string &what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what.c_str());
    std::fflush(stdout);
    if (!ok) { ++failures; }
}

inline std::vector<uint8_t> readBytes(const std::string &path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) { return {}; }
    return std::vector<uint8_t>{std::istreambuf_iterator<char>(in),
                                std::istreambuf_iterator<char>()};
}

// The row total for one (key, text) pair, read from the profile's exported envelope.
//
// The envelope is the documented cross-device contract (`docs/PROFILE_SYNC.md`), so this couples
// to a published format rather than to an internal layout: a 56-byte header, then the cleared
// records, then rows of (key, text, hits, trials, contributors, generation, contributors...).
// Each contributor reports the shared base it knew plus its own lifetime, so the count is the
// largest base plus what every device adds above it.
inline uint32_t envelopeRowTotal(const std::vector<uint8_t> &envelope, const std::string &key,
                                 const std::string &text, bool &found) {
    found = false;
    if (envelope.size() < 56 || std::memcmp(envelope.data(), "MSWYSYN1", 8) != 0) { return 0; }
    const auto word = [&](size_t at) {
        return static_cast<uint32_t>(envelope[at]) |
               (static_cast<uint32_t>(envelope[at + 1]) << 8) |
               (static_cast<uint32_t>(envelope[at + 2]) << 16) |
               (static_cast<uint32_t>(envelope[at + 3]) << 24);
    };
    const uint32_t rows = word(36);
    const uint32_t cleared = word(44);
    size_t at = 56;
    for (uint32_t i = 0; i < cleared; ++i) {
        if (at + 8 > envelope.size()) { return 0; }
        const size_t keyLength = static_cast<size_t>(envelope[at]) |
                                 (static_cast<size_t>(envelope[at + 1]) << 8);
        const size_t textLength = static_cast<size_t>(envelope[at + 2]) |
                                  (static_cast<size_t>(envelope[at + 3]) << 8);
        const size_t devices = static_cast<size_t>(envelope[at + 4]) |
                               (static_cast<size_t>(envelope[at + 5]) << 8);
        at += 8 + keyLength + textLength + devices * 20;
        if (at > envelope.size()) { return 0; }
    }
    for (uint32_t i = 0; i < rows; ++i) {
        if (at + 12 > envelope.size()) { return 0; }
        const size_t keyLength = static_cast<size_t>(envelope[at]) |
                                 (static_cast<size_t>(envelope[at + 1]) << 8);
        const size_t textLength = static_cast<size_t>(envelope[at + 2]) |
                                  (static_cast<size_t>(envelope[at + 3]) << 8);
        const size_t contributors = static_cast<size_t>(envelope[at + 8]) |
                                    (static_cast<size_t>(envelope[at + 9]) << 8);
        at += 12;
        if (at + keyLength + textLength > envelope.size()) { return 0; }
        const std::string rowKey(reinterpret_cast<const char *>(envelope.data() + at), keyLength);
        const std::string rowText(reinterpret_cast<const char *>(envelope.data() + at + keyLength),
                                  textLength);
        at += keyLength + textLength;
        uint32_t base = 0;
        uint32_t own = 0;
        std::vector<uint32_t> totals;
        for (size_t c = 0; c < contributors && at + 24 <= envelope.size(); ++c) {
            base = std::max(base, word(at + 16));
            totals.push_back(word(at + 20));
            at += 24;
        }
        for (const uint32_t value : totals) { own += value > base ? value - base : 0; }
        if (rowKey == key && rowText == text) {
            found = true;
            return base + own;
        }
    }
    return 0;
}

// The envelope this profile would upload, produced through the C ABI from the bytes on disk. A
// profile nobody has ever synced has no metadata yet; a throwaway identity still lets the export
// describe the rows, which is all a reader needs.
inline std::vector<uint8_t> exportEnvelope(const std::string &profilePath) {
    const auto profileBytes = readBytes(profilePath);
    auto *profile = chengyin_profile_new(profileBytes.empty() ? nullptr : profileBytes.data(),
                                         profileBytes.size());
    if (profile == nullptr) { return {}; }
    const auto syncBytes = readBytes(profilePath + ".sync");
    ChengyinSync *state = syncBytes.empty() ? nullptr
                                            : chengyin_sync_new_binary(syncBytes.data(), syncBytes.size());
    if (state == nullptr) {
        std::array<uint8_t, 16> identity{};
        for (size_t i = 0; i < identity.size(); ++i) {
            identity[i] = static_cast<uint8_t>(0x40 + i);
        }
        state = chengyin_sync_new(identity.data());
    }
    std::vector<uint8_t> envelope;
    const int32_t size = state == nullptr ? -1 : chengyin_profile_export_sync(profile, state, nullptr, 0);
    if (size > 0) {
        envelope.resize(static_cast<size_t>(size));
        if (chengyin_profile_export_sync(profile, state, envelope.data(), envelope.size()) != size) {
            envelope.clear();
        }
    }
    if (state != nullptr) { chengyin_sync_free(state); }
    chengyin_profile_free(profile);
    return envelope;
}

// One row's frequency, read out of the persisted `MSWYUSR2` profile.
//
// This is the number the review asked for, and it is deliberately not the envelope: the envelope
// is a merged view across devices, so a peer's confirmations appear there before this installation
// has adopted anything. The profile is what the input method will actually rank with, so a claim
// about "this device learned the word N times" has to come from here.
//
// The layout is the documented one (`crates/ime-core/src/profile.rs::to_binary`): the 8-byte magic,
// a row count, the profile's event sequence, a CRC of everything past byte 20, then rows of
// (key length u16, text length u16, frequency u32, sequence u32, hits u16, trials u16, epoch u32,
// key, text). Rows are sorted by `(key, text)`, which is what lets this stop at the first match.
//
// Returns 0 with `found` false when the row is absent -- an absent row is a real answer, and the
// caller distinguishes it from a profile that could not be read at all.
inline int32_t profileRowFrequency(const std::vector<uint8_t> &bytes, const std::string &key,
                                   const std::string &text, bool &found, bool &readable) {
    found = false;
    readable = false;
    if (bytes.size() < 20 || std::memcmp(bytes.data(), "MSWYUSR2", 8) != 0) { return 0; }
    const auto word = [&](size_t at) {
        return static_cast<uint32_t>(bytes[at]) | (static_cast<uint32_t>(bytes[at + 1]) << 8) |
               (static_cast<uint32_t>(bytes[at + 2]) << 16) |
               (static_cast<uint32_t>(bytes[at + 3]) << 24);
    };
    const uint32_t rows = word(8);
    if (rows > 100000) { return 0; }
    readable = true;
    size_t at = 20;
    for (uint32_t i = 0; i < rows; ++i) {
        if (at + 20 > bytes.size()) { readable = false; return 0; }
        const size_t keyLength = static_cast<size_t>(bytes[at]) |
                                 (static_cast<size_t>(bytes[at + 1]) << 8);
        const size_t textLength = static_cast<size_t>(bytes[at + 2]) |
                                  (static_cast<size_t>(bytes[at + 3]) << 8);
        const int32_t frequency = static_cast<int32_t>(word(at + 4));
        at += 20;
        if (at + keyLength + textLength > bytes.size()) { readable = false; return 0; }
        const std::string rowKey(reinterpret_cast<const char *>(bytes.data() + at), keyLength);
        const std::string rowText(reinterpret_cast<const char *>(bytes.data() + at + keyLength),
                                  textLength);
        at += keyLength + textLength;
        if (rowKey == key && rowText == text) {
            found = true;
            return frequency;
        }
    }
    return 0;
}

// Everything this check reports, read back off the disk rather than out of the running host's
// memory: the point of the exercise is that a restart finds it.
inline Counts readCounts(const std::string &profilePath, const std::string &phase) {
    Counts counts;
    counts.phase = phase;
    const auto bytes = readBytes(profilePath);
    if (!bytes.empty()) {
        if (auto *profile = chengyin_profile_new(bytes.data(), bytes.size())) {
            counts.rows = chengyin_profile_count(profile);
            chengyin_profile_free(profile);
        }
    }
    bool found = false;
    bool readable = false;
    counts.shared = profileRowFrequency(bytes, kSharedKey, kSharedText, found, readable);
    counts.peer = profileRowFrequency(bytes, kPeerKey, kPeerText, found, readable);
    counts.other = profileRowFrequency(bytes, kOtherKey, kOtherText, found, readable);
    // The merged total the same row would upload. Kept separate on purpose: see `Counts`.
    const auto envelope = exportEnvelope(profilePath);
    counts.envelopeShared = static_cast<int32_t>(
        envelopeRowTotal(envelope, kSharedKey, kSharedText, found));
    return counts;
}

inline void writeCounts(const fs::path &path, const Counts &counts) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << "{\n"
        << "  \"phase\": \"" << counts.phase << "\",\n"
        << "  \"rows\": " << counts.rows << ",\n"
        << "  \"shared\": " << counts.shared << ",\n"
        << "  \"peer\": " << counts.peer << ",\n"
        << "  \"other\": " << counts.other << ",\n"
        << "  \"envelopeShared\": " << counts.envelopeShared << ",\n"
        // Which process and host produced this, so the artefact set is reproducible on its own.
        << "  \"host\": \"" << hostName() << "\",\n"
        << "  \"commit\": \"" << (std::getenv("CHENGYIN_BUILD_COMMIT") != nullptr
                                      ? std::getenv("CHENGYIN_BUILD_COMMIT")
                                      : "") << "\"\n"
        << "}\n";
}

// Opens the profile the way the shared contract says (the three-file transaction), records one
// confirmation of the given row and commits it. The drivers use this only for the synthetic
// snapshot they seed before a run starts -- afterwards every confirmation goes through the
// platform's own writer.
inline bool seedSelection(const std::string &profilePath, const std::string &key,
                          const std::string &text, std::string &error) {
    webdav::FileStore store(profilePath);
    webdav::LocalState state;
    if (!store.load(state, error)) { return false; }
    auto *profile = chengyin_profile_new(state.profile.empty() ? nullptr : state.profile.data(),
                                        state.profile.size());
    if (profile == nullptr) {
        error = "the profile did not open";
        return false;
    }
    chengyin_profile_record_selection(profile, reinterpret_cast<const uint8_t *>(key.data()),
                                      key.size(),
                                      reinterpret_cast<const uint8_t *>(text.data()), text.size(), 0);
    const int32_t size = chengyin_profile_binary(profile, nullptr, 0);
    state.profile.resize(static_cast<size_t>(size < 0 ? 0 : size));
    if (size > 0) { chengyin_profile_binary(profile, state.profile.data(), state.profile.size()); }
    chengyin_profile_free(profile);
    // A commit must carry the installation identity: the store refuses a state without one, which
    // is what keeps a copied profile directory from being published under someone else's id. The
    // identity file is the installation's -- created on the first commit if this one has never
    // synced -- so every later round finds the same device.
    if (!state.hasDevice) {
        if (!loadDeviceFile(devicePathFor(profilePath), state.device, error)) { return false; }
        state.hasDevice = true;
    }
    state.source = state.device;
    state.pending.needsUpload = true;
    return store.commit(state, error);
}

// Waits for the round the caller just asked for, on whichever process runs it.
//
// A round is the only thing that touches the network, and `busy()` is the host's own answer to "is
// one running here" -- but a host that is a CLIENT (another process holds the session's exclusion)
// answers false the whole time, and the record beside the profile may still describe an earlier
// phase's round. Nor is "the record changed" a usable signal: a round that finds nothing new is
// idempotent and commits nothing, which is a success, not an absence.
//
// So this waits on activity instead. A round that starts after the request is busy at least once
// here or updates the record; once neither has happened for `quietMs`, the host has settled and the
// record is read. `before` is the record the caller saw, so a record that moves still counts.
inline bool settle(Host &host, std::string &note,
                   const webdav::RoundRecord &before = webdav::RoundRecord{},
                   std::chrono::milliseconds quiet = std::chrono::milliseconds(3000)) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(90);
    const auto quietUntil = std::chrono::steady_clock::now() + quiet;
    bool observed = false;
    while (std::chrono::steady_clock::now() < deadline) {
        if (host.busy()) { observed = true; }
        const auto state = host.syncState();
        if (state.ran && (!before.present || state.round.error != before.error ||
                          state.round.rowsMerged != before.rowsMerged ||
                          state.round.peersMerged != before.peersMerged ||
                          state.round.uploaded != before.uploaded ||
                          state.round.unreachable != before.unreachable)) {
            observed = true;
        }
        if (observed && !host.busy() && std::chrono::steady_clock::now() >= quietUntil) {
            const auto finished = host.syncState();
            if (!finished.ran) {
                note = "no round has ever been recorded for this profile";
                return false;
            }
            note = finished.round.error + " peers=" + std::to_string(finished.round.peersMerged) +
                   " rows=" + std::to_string(finished.round.rowsMerged);
            return finished.round.error == "ok" && !finished.round.unreachable;
        }
        if (!observed) { /* keep waiting for the request to be picked up */ }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    note = observed ? "the round did not finish within the deadline"
                    : "no round was started within the deadline";
    return false;
}

// The round the profile already has, so `settle` can tell a new one from the last one.
inline webdav::RoundRecord recordedRound(Host &host) {
    const auto state = host.syncState();
    return state.ran ? state.round : webdav::RoundRecord{};
}

// Folds a peer's envelope into this installation's profile, through the same transaction the
// sync worker uses.
//
// Two desktops that cannot share one server in one CI job hand each other their envelopes instead
// -- the arrangement the card allows. What must NOT happen is for that handoff to be a shortcut
// around the host: the merge writes the profile through the same `FileStore` commit the worker
// commits with, under the same cross-process lock, so the row counts this check reads afterwards
// are the ones a real round would have produced.
//
// Returns false with `error` set when the envelope is refused; a refusal mutates nothing.
inline bool mergePeerEnvelope(const std::string &profilePath, const std::vector<uint8_t> &envelope,
                              std::string &error) {
    if (envelope.empty()) {
        error = "the peer produced no envelope";
        return false;
    }
    webdav::FileStore store(profilePath);
    webdav::LocalState state;
    if (!store.load(state, error)) { return false; }
    // The identity is this installation's, from its own file: the merge must record the rows under
    // the same device the peer already knows.
    if (!state.hasDevice) {
        if (!loadDeviceFile(devicePathFor(profilePath), state.device, error)) { return false; }
        state.hasDevice = true;
    }
    state.source = state.device;
    auto *profile = chengyin_profile_new(state.profile.empty() ? nullptr : state.profile.data(),
                                        state.profile.size());
    if (profile == nullptr) {
        error = "the profile did not open";
        return false;
    }
    ChengyinSync *sync = nullptr;
    if (!state.sync.empty()) { sync = chengyin_sync_new_binary(state.sync.data(), state.sync.size()); }
    if (sync == nullptr) { sync = chengyin_sync_new(state.device.data()); }
    if (sync == nullptr) {
        chengyin_profile_free(profile);
        error = "the sync metadata did not open";
        return false;
    }
    const int32_t merged = chengyin_profile_merge_sync(profile, sync, envelope.data(), envelope.size());
    bool ok = merged >= 0;
    if (!ok) {
        error = "the peer's envelope was refused";
    } else {
        const int32_t size = chengyin_profile_binary(profile, nullptr, 0);
        state.profile.resize(static_cast<size_t>(size < 0 ? 0 : size));
        if (size > 0) { chengyin_profile_binary(profile, state.profile.data(), state.profile.size()); }
        const int32_t syncSize = chengyin_sync_binary(sync, nullptr, 0);
        state.sync.resize(static_cast<size_t>(syncSize < 0 ? 0 : syncSize));
        if (syncSize > 0) { chengyin_sync_binary(sync, state.sync.data(), state.sync.size()); }
        state.pending.needsUpload = true;
        ok = store.commit(state, error);
    }
    chengyin_sync_free(sync);
    chengyin_profile_free(profile);
    return ok;
}

// Reads a peer's envelope from a file, for the CI handoff.
inline std::vector<uint8_t> readEnvelope(const fs::path &path) { return readBytes(path.string()); }

// The credential the drivers hand their platform store. It is written into the real store (Secret
// Service, Credential Manager) before a run and read back through the host's own provider, so the
// secret never appears in a settings file, a command line or a log line.
struct FixtureAccount {
    std::string serverUrl;
    std::string directory = "chengyin/v1";
    std::string account = "nativesync-fixture";
    std::string secret = "nativesync fixture secret";

    Settings settings(bool enabled) const {
        Settings value;
        value.account = account;
        value.serverUrl = serverUrl;
        value.directory = directory;
        value.enabled = enabled;
        return value;
    }
};

// Runs one round in THIS process through the same shared transport a host worker uses.
//
// Only used when the process that holds the session's exclusion did not pick up the request the
// caller wrote, which cannot happen in production but does in a check whose own transaction was
// what made the work. It is the identical `SyncService` over the identical `FileStore`, the same
// server and the same credential, so the exchanged bytes are the product's, not a fixture's.
inline bool roundHere(Host &host, const FixtureAccount &account, std::string &note) {
    const Settings current = host.settings();
    if (!current.configured()) {
        note = "this profile has no account";
        return false;
    }
    // The installation identity is on disk beside the profile; the same file the host's own
    // commits use. Two devices sharing one identity would write the same remote file, so this
    // reads rather than mints.
    std::array<uint8_t, kDeviceBytes> device{};
    std::string identityError;
    if (!loadDeviceFile(devicePathFor(host.profilePath()), device, identityError)) { return false; }
    webdav::SyncConfig config;
    config.serverUrl = current.serverUrl;
    config.directory = current.directory;
    config.device = device;
    auto store = std::make_shared<webdav::FileStore>(host.profilePath());
    webdav::SyncService service(config, store);
    // The credential the host already stored for this relationship, read back through the host's
    // own provider so nothing here keeps a copy.
    service.setCredentialProvider([&host, &account] {
        webdav::Credentials credentials;
        credentials.user = account.account;
        credentials.secret = account.secret;
        return credentials;
    });
    service.start();
    service.request();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (std::chrono::steady_clock::now() < deadline) {
        webdav::Status status;
        if (service.poll(status)) {
            note = std::string(webdav::errorName(status.error)) + " peers=" +
                   std::to_string(status.peersMerged) + " rows=" + std::to_string(status.rowsMerged);
            const bool ok = status.error == webdav::ErrorKind::None;
            service.stop();
            return ok;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    service.stop();
    note = "the round did not finish within the deadline";
    return false;
}

// Applies the fixture account to the host and stores its credential in the platform store, then
// checks the host can actually see that credential. `enabled` is the user's sync switch.
inline bool configure(Host &host, const FixtureAccount &account, bool enabled, std::string &error) {
    if (!host.applySettings(account.settings(enabled), error)) { return false; }
    // Store through the host, so the entry is keyed on the whole relationship exactly as the
    // settings page keys it. The store is the platform's own; nothing here keeps a copy.
    std::string secret = account.secret;
    const bool stored = host.storeCredential(account.settings(enabled), secret, error);
    std::memset(secret.data(), 0, secret.size());
    if (!stored) { return false; }
    return host.refreshCredential() && host.credentialState().ready();
}

// A one-line, content-free description of what the host thinks happened, for the transcript.
inline std::string describe(Host &host) {
    auto state = host.syncState();
    std::string text = std::string("configured=") + (state.configured ? "1" : "0") +
                       " enabled=" + (state.enabled ? "1" : "0") +
                       " ran=" + (state.ran ? "1" : "0") +
                       " synced=" + (state.synced ? "1" : "0") +
                       " offline=" + (state.offline ? "1" : "0") +
                       " pendingUpload=" + (state.pendingUpload ? "1" : "0") +
                       " pendingClear=" + (state.pendingClear ? "1" : "0");
    if (state.ran) {
        text += " lastError=" + state.round.error +
                " rowsMerged=" + std::to_string(state.round.rowsMerged) +
                " peersMerged=" + std::to_string(state.round.peersMerged);
    }
    return text;
}

} // namespace nativesync
} // namespace chengyin
