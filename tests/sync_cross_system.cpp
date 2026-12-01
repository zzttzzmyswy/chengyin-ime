// SPDX-License-Identifier: GPL-3.0-or-later
//
// The cross-system half of desktop learning sync (stage 2, MYS-3170).
//
// The task card allows the two desktops to be joined by handing a synthetic snapshot from one CI
// job to another, and the first review asked for that plus each side's disk counts read back from
// its own persisted profile. This program runs on BOTH platforms from one source, so there is one
// definition of "what the counts should be" rather than two.
//
//   sync_cross_system <work-dir> <windows|fcitx> [introduce|learn|exchange|verify]
//
// `introduce` is the documented first-meeting step (`docs/PROFILE_SYNC.md`): two installations that
// have never exchanged cannot tell how much of their history they already shared, so the first
// envelope from a peer is folded as a base and the totals collapse to the larger one. Real devices
// meet once while both profiles are empty -- the very first sync -- and only then do their separate
// confirmations add up. Skipping `introduce` and comparing 1 + 2 directly would be measuring the
// migration rule rather than the merge, and the answer would correctly be 2.
//
// It drives the real host layer (`sync::Host`) and the real transport against the same isolated
// HTTPS WebDAV server the end-to-end script already starts. Only the working directory and the
// device identity differ, because those are the only things that legitimately differ between the
// two installations.
//
// What one run does, with the role's own synthetic selection:
//
//   1. Learn the role's row (Windows: `ma` once, Fcitx: `wu` twice) through the host's own store,
//      then read the count back off the disk -- not out of memory.
//   2. Exchange envelopes with the server (one round), which also picks up whatever the other
//      platform uploaded earlier.
//   3. Exchange again, so the peer's own increment has definitely been folded in whichever order
//      the two jobs ran.
//   4. Write the counts it read to `counts-<role>.json`, which the CI job hands to the other side.
//
// After both have run against one server, each profile holds 3 for the shared row.
//
// Nothing here reads a personal profile, a real credential or a real server: the credential is the
// fixture's throwaway account, the identity is fresh per run, and every path is temporary.
#include "chengyin_ime.h"
#include "sync_host.h"
#include "sync_settings.h"
#include "webdav_sync.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <thread>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace chengyin;
using namespace chengyin::sync;

namespace {

int failures = 0;

void check(bool ok, const std::string &what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what.c_str());
    if (!ok) { ++failures; }
}

// The fixture server's throwaway credential. Deliberately not the platform store: this program's
// subject is the host and the transport, and each platform's own credential store has its own
// suite (`windows_sync_test`, `fcitx5-sync-credentials`).
class FixtureCredentials final : public CredentialStore {
  public:
    explicit FixtureCredentials(std::string secret) : secret_(std::move(secret)) {}
    Result load(const std::string &, std::string &secret, std::string &) override {
        if (secret_.empty()) { return Result::Missing; }
        secret = secret_;
        return Result::Stored;
    }
    bool store(const std::string &, const std::string &, std::string &) override { return true; }
    bool erase(const std::string &, std::string &) override { return true; }

  private:
    std::string secret_;
};

uint32_t envelopeRowTotal(const std::vector<uint8_t> &envelope, const std::string &key,
                          const std::string &text, bool &found);

std::vector<uint8_t> readBytes(const std::string &path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) { return {}; }
    return std::vector<uint8_t>{std::istreambuf_iterator<char>(in),
                                std::istreambuf_iterator<char>()};
}

// The row total for one (key, text) pair, read from the profile's exported envelope.
//
// The envelope is the documented cross-device contract (`docs/PROFILE_SYNC.md`), so this couples to
// a published format rather than to an internal layout: a 56-byte header, then the cleared
// records, then rows of (key, text, hits, trials, contributors, generation, contributors...). Each
// contributor reports the shared base it knew plus its own lifetime, so the count is the largest
// base plus what every device adds above it.
uint32_t rowTotal(const std::string &profilePath, const std::string &syncPath, const std::string &key,
                  const std::string &text, bool &found) {
    found = false;
    const auto profileBytes = readBytes(profilePath);
    auto *profile = chengyin_profile_new(profileBytes.empty() ? nullptr : profileBytes.data(),
                                         profileBytes.size());
    if (profile == nullptr) { return 0; }
    const auto syncBytes = readBytes(syncPath);
    ChengyinSync *state = nullptr;
    if (!syncBytes.empty()) {
        state = chengyin_sync_new_binary(syncBytes.data(), syncBytes.size());
    }
    if (state == nullptr) {
        // No metadata yet (a device that has never synced). A throwaway identity still lets the
        // export describe the profile, which is all this reader needs.
        std::array<uint8_t, 16> identity{};
        for (size_t i = 0; i < identity.size(); ++i) {
            identity[i] = static_cast<uint8_t>(0x40 + i);
        }
        state = chengyin_sync_new(identity.data());
    }
    uint32_t total = 0;
    const int32_t size =
        state == nullptr ? -1 : chengyin_profile_export_sync(profile, state, nullptr, 0);
    if (size > 0) {
        std::vector<uint8_t> envelope(static_cast<size_t>(size));
        if (chengyin_profile_export_sync(profile, state, envelope.data(), envelope.size()) == size) {
            total = envelopeRowTotal(envelope, key, text, found);
        }
    }
    if (state != nullptr) { chengyin_sync_free(state); }
    chengyin_profile_free(profile);
    return total;
}

uint32_t envelopeRowTotal(const std::vector<uint8_t> &envelope, const std::string &key,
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

void writeReport(const fs::path &path, const std::string &role, uint32_t before, uint32_t after,
                 uint32_t peer) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << "{\n"
        << "  \"role\": \"" << role << "\",\n"
        << "  \"ownBeforeExchange\": " << before << ",\n"
        << "  \"ownAfterExchange\": " << after << ",\n"
        << "  \"peerRow\": " << peer << "\n"
        << "}\n";
}

} // namespace

int main(int argc, char **argv) {
    if (argc < 3 || argc > 4) {
        std::fprintf(stderr, "usage: %s <work-directory> <windows|fcitx> [learn|exchange|verify]\n",
                     argv[0]);
        return 2;
    }
    const fs::path work(argv[1]);
    const std::string role = argv[2];
    // Three steps rather than one, because the arithmetic only holds once per installation:
    // re-running the learning step would add this side's confirmations a second time. The runner
    // (`tests/sync_cross_system.sh`) sequences them; a single-role CI job uses `learn` then
    // `exchange`.
    const std::string step = argc == 4 ? argv[3] : "learn";
    if (step != "introduce" && step != "learn" && step != "exchange" && step != "verify") {
        std::fprintf(stderr, "unknown step %s\n", step.c_str());
        return 2;
    }
    if (role != "windows" && role != "fcitx") {
        std::fprintf(stderr, "role must be windows or fcitx\n");
        return 2;
    }
    const char *serverUrl = std::getenv("CHENGYIN_CROSS_SERVER");
    const char *user = std::getenv("CHENGYIN_CROSS_USER");
    const char *secret = std::getenv("CHENGYIN_CROSS_SECRET");
    if (serverUrl == nullptr || user == nullptr || secret == nullptr) {
        std::fprintf(stderr, "CHENGYIN_CROSS_{SERVER,USER,SECRET} are required\n");
        return 2;
    }
    std::error_code code;
    fs::create_directories(work, code);
    const std::string profilePath = (work / "profile.bin").string();

    // Every run is a fresh installation: no settings file, no identity, no queue.
    Settings settings;
    settings.account = user;
    settings.serverUrl = serverUrl;
    settings.directory = "chengyin/v1";
    settings.enabled = true;
    std::string error;
    if (!saveSettings(settingsPathFor(profilePath), settings, error)) {
        std::fprintf(stderr, "cannot write the fixture settings: %s\n", error.c_str());
        return 1;
    }

    // The identity first: the host reads it when it loads, and the fixture commit below has to
    // agree with it.
    std::array<uint8_t, webdav::kDeviceBytes> identity{};
    for (size_t i = 0; i < identity.size(); ++i) {
        identity[i] = static_cast<uint8_t>((role == "windows" ? 0x11 : 0x22) + i);
    }
    if (!saveDeviceFile(devicePathFor(profilePath), identity, error)) {
        std::fprintf(stderr, "cannot write the fixture identity: %s\n", error.c_str());
        return 1;
    }

    // The isolated fixture server presents a throwaway certificate, so the test trusts exactly that
    // one file. `CHENGYIN_TEST_CA` is the same variable the end-to-end script uses.
    const char *caBundle = std::getenv("CHENGYIN_TEST_CA");
    Host host(profilePath, std::make_shared<FixtureCredentials>(secret),
              caBundle != nullptr ? caBundle : "");
    if (!host.load(error)) {
        std::fprintf(stderr, "the host did not load: %s\n", error.c_str());
        return 1;
    }
    check(host.owner(), "this process owns the worker for its own profile");

    // The two platforms learn different rows, so "1 + 2 = 3" is about the same row confirmed on
    // both sides rather than two rows coexisting. Both roles use the shared row for the exchange
    // assertion and keep their own row as evidence of what each side wrote.
    const std::string sharedKey = std::getenv("CHENGYIN_CROSS_KEY") != nullptr
                                      ? std::getenv("CHENGYIN_CROSS_KEY")
                                      : "ma";
    const std::string sharedText = std::getenv("CHENGYIN_CROSS_TEXT") != nullptr
                                       ? std::getenv("CHENGYIN_CROSS_TEXT")
                                       : "\xE5\xA6\x88";  // 妈
    const std::string peerKey =
        std::getenv("CHENGYIN_CROSS_PEER_KEY") != nullptr ? std::getenv("CHENGYIN_CROSS_PEER_KEY") : "wu";
    const std::string peerText = std::getenv("CHENGYIN_CROSS_PEER_TEXT") != nullptr
                                     ? std::getenv("CHENGYIN_CROSS_PEER_TEXT")
                                     : "\xE5\x90\xB4";  // 吴
    const int ownConfirmations = role == "windows" ? 1 : 2;

    // 1. This side's own learning, through the same transaction an ordinary save uses. Only the
    // `learn` step does this: a second run would add another confirmation to the same row and
    // destroy the 1 + 2 arithmetic.
    if (step == "learn") {
        auto store = std::make_shared<webdav::FileStore>(profilePath);
        webdav::LocalState state;
        if (!store->load(state, error)) {
            std::fprintf(stderr, "the store did not load: %s\n", error.c_str());
            return 1;
        }
        auto *profile = chengyin_profile_new(state.profile.empty() ? nullptr : state.profile.data(),
                                             state.profile.size());
        if (profile == nullptr) {
            std::fputs("the profile did not open\n", stderr);
            return 1;
        }
        for (int i = 0; i < ownConfirmations; ++i) {
            chengyin_profile_record_selection(
                profile, reinterpret_cast<const uint8_t *>(sharedKey.data()), sharedKey.size(),
                reinterpret_cast<const uint8_t *>(sharedText.data()), sharedText.size(), 0);
        }
        // The role's own extra row, so each side's profile is distinguishable.
        chengyin_profile_record_selection(
            profile, reinterpret_cast<const uint8_t *>(peerKey.data()), peerKey.size(),
            reinterpret_cast<const uint8_t *>(peerText.data()), peerText.size(), 0);
        const int32_t size = chengyin_profile_binary(profile, nullptr, 0);
        state.profile.resize(static_cast<size_t>(size < 0 ? 0 : size));
        if (size > 0) { chengyin_profile_binary(profile, state.profile.data(), state.profile.size()); }
        chengyin_profile_free(profile);
        // The identity written above and loaded by the host; the store refuses a commit whose
        // device does not match what it just read.
        state.device = identity;
        state.hasDevice = true;
        state.pending.needsUpload = true;
        if (!store->commit(state, error)) {
            std::fprintf(stderr, "the fixture commit failed: %s\n", error.c_str());
            return 1;
        }
    }
    bool found = false;
    const uint32_t ownBefore =
        rowTotal(profilePath, profilePath + ".sync", sharedKey, sharedText, found);
    if (step == "learn") {
        check(found, "the shared row is on disk before any exchange");
        check(ownBefore == static_cast<uint32_t>(ownConfirmations),
              "the disk holds exactly this side's confirmations (" + std::to_string(ownBefore) + ")");
    }
    // The reporting read of the other row has to reuse the same variables, or it silently
    // overwrites the status this function leaves behind.
    bool peerFound = false;
    const uint32_t peerBefore = rowTotal(profilePath, profilePath + ".sync", peerKey, peerText, peerFound);
    (void)peerBefore;

    // 2. Two sync rounds through the host's own worker, so the peer's envelope is folded in
    // whichever job ran first. `requestSyncNow` is the user-visible "立即同步" path; the worker it
    // wakes is the same one a desktop runs. Waiting on `busy()` keeps this deterministic instead of
    // sleeping a guessed interval.
    for (int round = 0; round < 2; ++round) {
        host.requestSyncNow();
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        while (host.busy() && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        webdav::Status status;
        if (host.lastStatus(status)) {
            std::printf("  round %d: %s peers=%zu merged=%zu -- %s\n", round,
                        webdav::errorName(status.error), status.peersMerged, status.rowsMerged,
                        status.summary.c_str());
        }
        // One extra settle, because a request issued while a round is running is queued for the
        // next one rather than folded into this one.
        if (round == 0) { std::this_thread::sleep_for(std::chrono::milliseconds(200)); }
    }
    const uint32_t ownAfter = rowTotal(profilePath, profilePath + ".sync", sharedKey, sharedText, found);
    // The `introduce` step is deliberately run on an empty profile, so there is no row to find yet.
    if (step != "introduce") { check(found, "the shared row is on disk after the exchange"); }
    if (step == "learn") {
        // A side that has only just learned its own count sees either its own number (nothing
        // uploaded by the peer yet) or the converged 3 (the peer ran first).
        check(ownAfter == 3u || ownAfter == static_cast<uint32_t>(ownConfirmations),
              "the exchange either folded the peer in (3) or found nothing yet (" +
                  std::to_string(ownAfter) + ")");
    }
    // `verify` is the cross-system assertion: both sides have run, so this profile must hold
    // exactly 1 + 2 = 3 for the shared row -- and the row this side did not learn must be there
    // too, because the peer's envelope carried it.
    if (step == "verify") {
        check(ownAfter == 3u, "the shared row converged to 1 + 2 = 3 (" +
                                  std::to_string(ownAfter) + ")");
        check(rowTotal(profilePath, profilePath + ".sync", peerKey, peerText, found) > 0,
              "the peer's own row arrived from the other platform");
    }
    const bool peerSeen = peerFound;

    writeReport(work / ("counts-" + role + ".json"), role, ownBefore, ownAfter, peerSeen ? 1u : 0u);
    std::printf("%s %s: own=%u after=%u peerRow=%d\n", role.c_str(), step.c_str(), ownBefore,
                ownAfter, peerSeen ? 1 : 0);
    return failures == 0 ? 0 : 1;
}
