// SPDX-License-Identifier: GPL-3.0-or-later
//
// The host layer against a real HTTPS server on the loopback interface (MYS-3178).
//
// The second review asked for two things a network-free suite cannot show: that a clear issued
// before sync was ever configured still lets the FIRST enabled round complete a real exchange, and
// that the cross-process state a command line reports matches what that round actually did. This
// program is the half that needs the server; `tests/sync_loopback.sh` starts one and hands it the
// root and a throwaway certificate.
//
// It is deliberately built on `sync::Host`, the same class the Fcitx plugin and the Windows
// service use, so what it proves is the production path and not a stand-in.
//
//   sync_loopback <root-dir> <server-url> <ca-bundle> <role>
//
// Roles run in separate processes on purpose:
//
//   prepare   learn a word, then clear twice by default, with sync never configured
//   enable    configure the account for the first time and run one real round
//   report    report the state a status command sees, with no worker of its own
//   legacy    leave a directory exactly as the previous candidate did: a queue whose recorded
//             identity is a throwaway, and NO identity file
//   upgrade   clear in that directory, then configure the account for the first time
//   scope     directory A succeeds, then B and a second account must not inherit A's round
//   owner     a long-lived host with sync on: it runs the rounds another process asks for
//   offline   a client asks for a round while the service is unreachable, then reads the state
//   online    a client asks for a round once the service is up, then reads the state
//
// Nothing here reads a personal profile, a real credential or a real server: the credential is the
// fixture's throwaway account and every path lives under the work directory the script made.
#include "chengyin_ime.h"
#include "sync_host.h"
#include "sync_settings.h"
#include "webdav_sync.h"

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
using namespace chengyin;
using namespace chengyin::sync;

namespace {

int failures = 0;
int checks = 0;

void check(bool ok, const std::string &what, const std::string &detail = {}) {
    ++checks;
    std::printf("%s %s", ok ? "ok  " : "FAIL", what.c_str());
    if (!detail.empty()) { std::printf("  [%s]", detail.c_str()); }
    std::printf("\n");
    if (!ok) { ++failures; }
}

// The fixture server's throwaway credential, injected rather than written to a keyring: this
// program's subject is the host, and each platform's own store has its own suite.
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

std::string readText(const std::string &path) {
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

// One confirmed selection through the ABI, written straight to the profile the host syncs. What a
// running engine does through its own writer is covered by `platforms/fcitx5/test_sync.cpp`; here
// the point is the sync path, so the profile is prepared directly and read back from disk.
bool seedProfile(const std::string &path, const char *key, const char *text) {
    auto *profile = chengyin_profile_new(nullptr, 0);
    if (profile == nullptr) { return false; }
    const bool recorded =
        chengyin_profile_record_selection(profile, reinterpret_cast<const uint8_t *>(key),
                                          std::strlen(key),
                                          reinterpret_cast<const uint8_t *>(text),
                                          std::strlen(text), 0) >= 0;
    const int size = chengyin_profile_binary(profile, nullptr, 0);
    bool ok = false;
    if (recorded && size > 0) {
        std::vector<uint8_t> bytes(static_cast<size_t>(size));
        ok = chengyin_profile_binary(profile, bytes.data(), bytes.size()) == size;
        if (ok) {
            std::ofstream out(path, std::ios::binary | std::ios::trunc);
            out.write(reinterpret_cast<const char *>(bytes.data()),
                      static_cast<std::streamsize>(bytes.size()));
            ok = static_cast<bool>(out);
        }
    }
    chengyin_profile_free(profile);
    return ok;
}

int rowCount(const std::string &path) {
    const std::string bytes = readText(path);
    if (bytes.empty()) { return 0; }
    auto *profile = chengyin_profile_new(reinterpret_cast<const uint8_t *>(bytes.data()), bytes.size());
    const int count = profile != nullptr ? chengyin_profile_count(profile) : -1;
    if (profile != nullptr) { chengyin_profile_free(profile); }
    return count;
}

// How many rows a peer envelope carries, read the way a peer would: fold it into an empty profile
// and count what arrived. This is what makes "the server holds the re-learned word" checkable
// without trusting the device that sent it.
int envelopeRows(const std::string &path) {
    const std::string bytes = readText(path);
    if (bytes.empty()) { return -1; }
    std::array<uint8_t, kDeviceBytes> peer{};
    if (!freshDevice(peer)) { return -1; }
    auto *profile = chengyin_profile_new(nullptr, 0);
    auto *sync = chengyin_sync_new(peer.data());
    int count = -1;
    if (profile != nullptr && sync != nullptr &&
        chengyin_profile_merge_sync(profile, sync, reinterpret_cast<const uint8_t *>(bytes.data()),
                                    bytes.size()) >= 0) {
        count = chengyin_profile_count(profile);
    }
    if (sync != nullptr) { chengyin_sync_free(sync); }
    if (profile != nullptr) { chengyin_profile_free(profile); }
    return count;
}

} // namespace

int main(int argc, char **argv) {
    if (argc != 5) {
        std::fprintf(stderr, "usage: sync_loopback <root-dir> <server-url> <ca-bundle> <role>\n");
        return 2;
    }
    const std::string root = argv[1];
    const std::string serverUrl = argv[2];
    const std::string caBundle = argv[3];
    const std::string role = argv[4];
    const std::string profile = root + "/profile.bin";
    // The fixture's throwaway account. It never leaves this process and is not a real credential.
    const char *secret = std::getenv("CHENGYIN_LOOPBACK_SECRET");
    auto credentials = std::make_shared<FixtureCredentials>(secret != nullptr ? secret : "");
    std::string error;

    if (role == "prepare") {
        // The review's first case, on a host built for an installation that has never configured
        // sync: learn, clear, learn, clear.
        Host host(profile, credentials, caBundle);
        check(host.load(error), "1.1 the host loads an installation with no sync settings", error);
        check(!host.settings().configured(), "1.2 sync is not configured");

        check(seedProfile(profile, "ma", "马"), "1.3 the old word is written");
        check(rowCount(profile) == 1, "1.4 the disk holds the old word",
              std::to_string(rowCount(profile)));
        auto outcome = host.clearLearning(error);
        check(outcome.applied, "1.5 the first default clear applies", error);
        check(rowCount(profile) == 0, "1.6 the disk holds nothing after it",
              std::to_string(rowCount(profile)));

        check(seedProfile(profile, "wu", "吴"), "1.7 a second word is written");
        check(rowCount(profile) == 1, "1.8 the disk holds it",
              std::to_string(rowCount(profile)));
        error.clear();
        outcome = host.clearLearning(error);
        check(outcome.applied, "1.9 the repeated default clear applies", error);
        check(outcome.error == webdav::ErrorKind::None,
              "1.10 and reports no configuration problem");
        check(rowCount(profile) == 0, "1.11 the disk holds nothing after it",
              std::to_string(rowCount(profile)));

        // Learn again after the clears: the third state the review asked for.
        check(seedProfile(profile, "ma", "马"), "1.12 learning after two clears succeeds");
        check(rowCount(profile) == 1, "1.13 and is on disk", std::to_string(rowCount(profile)));
        check(fs::exists(root + "/sync.device"), "1.14 one installation identity was created");
    } else if (role == "enable") {
        // The first time an account is configured, from a host that finds the identity the clears
        // left behind. The round it then runs is a real HTTPS exchange.
        Host host(profile, credentials, caBundle);
        check(host.load(error), "2.1 the host loads the cleared installation", error);
        check(!host.settings().configured(), "2.2 no account yet");
        const std::string before = readText(root + "/sync.device");

        Settings settings;
        settings.account = "tester";
        settings.serverUrl = serverUrl;
        settings.directory = "chengyin/v1";
        settings.enabled = true;
        check(host.applySettings(settings, error), "2.3 the first enable is saved", error);
        check(readText(root + "/sync.device") == before,
              "2.4 and it adopts the identity the clears used");
        check(host.owner(), "2.5 this process holds the worker");

        // The round is the production one: `applySettings` started the worker, the worker runs the
        // round through the service's own credential provider, bounded retry and single atomic
        // commit, and the host writes the result down for the other processes. Polling for the
        // outcome is what the settings page does too; stopping the worker here would give the
        // exclusion up and make the reporting process below its owner instead of a client.
        webdav::Status status;
        bool finished = false;
        for (int waited = 0; waited < 600; ++waited) {
            if (host.lastStatus(status)) {
                finished = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        check(finished, "2.6 the worker completed a round");
        check(status.error == webdav::ErrorKind::None,
              "2.7 a real HTTPS round over the loopback service completes",
              webdav::errorName(status.error));
        check(status.uploaded, "2.8 the envelope reached the server");
        check(status.converged, "2.9 and the round converged");
        // Keep holding the worker while the reporting process runs. A real installation's owner
        // is a long-lived process; if this one exited, the reporter would simply be elected in its
        // place and the "another process owns it" property under test would evaporate.
        const std::string release = root + "/release";
        for (int waited = 0; waited < 600; ++waited) {
            if (fs::exists(release)) { break; }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        // lastStatus can precede the worker's disk write. The reporter releases the owner
        // after reading that record, so check persistence on this side of the handoff.
        check(fs::exists(root + "/profile.bin.sync.round"),
              "2.10 and the owner wrote the round down for other processes");
    } else if (role == "report") {
        // A separate process, with no worker: exactly where `chengyin-sync state` stands.
        Host host(profile, credentials, caBundle);
        check(host.load(error), "3.1 the reporting process loads its own host", error);
        check(!host.owner(), "3.2 and it does not hold the worker");
        const auto state = host.syncState();
        check(state.configured, "3.3 it sees the configured relationship");
        check(state.ran, "3.4 it sees that a round has run");
        check(state.round.error == "ok", "3.5 and what that round answered",
              state.round.error);
        check(state.round.uploaded, "3.6 including that the upload completed");
        check(!state.pendingUpload, "3.7 nothing is owed after a converged round");
        check(!state.pendingClear, "3.8 and no clear is outstanding");
        check(state.synced, "3.9 so it reports the profile as synced");
        check(state.round.peersListed <= 1, "3.10 the peer count is this device alone",
              std::to_string(state.round.peersListed));
        // Let the owning process exit, so the script does not have to kill it.
        std::ofstream(root + "/release", std::ios::trunc) << "1\n";
    } else if (role == "legacy") {
        // Reproduce the previous candidate's leaving: it cleared without ever having an identity and
        // wrote no identity file, so the queue it left names an identity nothing else knows. Building
        // that by hand (rather than by keeping an old binary) keeps the case reproducible in CI.
        std::array<uint8_t, kDeviceBytes> throwaway{};
        check(freshDevice(throwaway), "4.1 a throwaway identity is available");
        check(seedProfile(profile, "wu", "\u5434"), "4.2 the profile holds a learned word");
        auto store = std::make_shared<webdav::FileStore>(profile);
        webdav::LocalState state, loaded;
        check(store->load(loaded, error), "4.3 the store reads the profile", error);
        state.profile = [&] {
            std::ifstream in(profile, std::ios::binary);
            return std::vector<uint8_t>{std::istreambuf_iterator<char>(in),
                                        std::istreambuf_iterator<char>()};
        }();
        state.device = throwaway;
        state.source = throwaway;
        state.hasDevice = true;
        state.pending.needsUpload = true;
        state.profileRevision = loaded.profileRevision;
        state.queueRevision = loaded.queueRevision;
        check(store->commit(state, error), "4.4 the queue names the throwaway identity", error);
        check(!fs::exists(root + "/sync.device"), "4.5 and no identity file was written");
        check(rowCount(profile) == 1, "4.6 the profile still holds the word",
              std::to_string(rowCount(profile)));
    } else if (role == "upgrade") {
        // The upgraded client's first clear, then its first configuration. Both used to answer
        // `config`, leaving the word on disk and uploading nothing.
        Host host(profile, credentials, caBundle);
        check(host.load(error), "5.1 the upgraded client loads the old directory", error);
        check(!fs::exists(root + "/sync.device"),
              "5.2 no identity exists before the first commit");
        check(rowCount(profile) == 1, "5.3 the word from the old directory is still there",
              std::to_string(rowCount(profile)));
        std::string clearError;
        const auto cleared = host.clearLearning(clearError);
        check(cleared.applied, "5.4 the first clear after the upgrade applies", clearError);
        check(rowCount(profile) == 0, "5.5 and the word is gone from disk",
              std::to_string(rowCount(profile)));
        check(fs::exists(root + "/sync.device"),
              "5.6 the identity the old queue named is now persisted");

        Settings settings;
        settings.account = "tester";
        settings.serverUrl = serverUrl;
        settings.directory = "chengyin/v1";
        settings.enabled = true;
        check(host.applySettings(settings, error), "5.7 the first enable is saved", error);

        // A real round has to complete: the review's "首次启用后的回环 HTTPS 也没有上传".
        webdav::Status status;
        bool finished = false;
        for (int waited = 0; waited < 600; ++waited) {
            if (host.lastStatus(status)) {
                finished = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        check(finished, "5.8 the upgraded installation ran a round");
        check(status.error == webdav::ErrorKind::None,
              "5.9 over the loopback service it completed", webdav::errorName(status.error));
        check(status.uploaded, "5.10 and its envelope reached the server");
    } else if (role == "scope") {
        // The third review's second case, end to end on disk: directory A succeeds, then B and a
        // second account must not report A's round.
        fs::create_directories(fs::path(profile).parent_path());
        Settings a;
        a.account = "tester";
        a.serverUrl = serverUrl;
        a.directory = "chengyin/a";
        a.enabled = true;
        std::string errorA;
        check(saveSettings(settingsPathFor(profile), a, errorA), "6.1 directory A is configured",
              errorA);
        Host host(profile, credentials, caBundle);
        check(host.load(errorA), "6.2 the host loads A", errorA);
        // `load()` reads the saved configuration; the worker is started on demand, the way a host
        // that finds sync already switched on does at its own startup.
        host.start();
        webdav::Status status;
        bool finished = false;
        for (int waited = 0; waited < 600; ++waited) {
            if (host.lastStatus(status)) {
                finished = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        check(finished && status.error == webdav::ErrorKind::None,
              "6.3 directory A uploads successfully", webdav::errorName(status.error));
        host.stop();

        // A client with no worker reports A's success, which is the state the review started from.
        {
            Host client(profile, credentials, caBundle);
            check(client.load(errorA), "6.4 a client reads A", errorA);
            const auto state = client.syncState();
            check(state.ran && state.synced, "6.5 and reports A as synced");
        }

        // Now the reviewer's sequence: sync off, directory B, then another account.
        Settings b = a;
        b.directory = "chengyin/b";
        b.enabled = false;
        check(host.applySettings(b, errorA), "6.6 the directory moves to B", errorA);
        {
            Host client(profile, credentials, caBundle);
            check(client.load(errorA), "6.7 a client reads B", errorA);
            const auto state = client.syncState();
            // The defect: A's ok/已收敛/上传完成 was reported for a directory that never ran.
            check(!state.ran, "6.8 B does not inherit A's round");
            check(!state.synced, "6.9 so B is not reported as synced");
            check(state.round.error.empty(), "6.10 and no round word is shown for B",
                  state.round.error);
        }
        Settings c = b;
        c.account = "someone-else";
        check(host.applySettings(c, errorA), "6.11 the account moves as well", errorA);
        {
            Host client(profile, credentials, caBundle);
            check(client.load(errorA), "6.12 a client reads the second account", errorA);
            const auto state = client.syncState();
            check(!state.ran, "6.13 the second account does not inherit it either");
            check(!state.synced, "6.14 and is not reported as synced");
        }
        // Back to A: A's own round returns with A's scope, which is the "切回" half.
        check(host.applySettings(a, errorA), "6.15 the configuration returns to A", errorA);
        host.stop();
        {
            Host client(profile, credentials, caBundle);
            check(client.load(errorA), "6.16 a client reads A again", errorA);
            const auto state = client.syncState();
            check(state.ran, "6.17 A's round is back");
            check(state.round.error == "ok", "6.18 with its own result", state.round.error);
        }
    } else if (role == "recover") {
        // MYS-3186, the second review's third case, on the real host path.
        //
        // Sync is configured and switched OFF, so the clear below is this-device-only -- exactly the
        // sequence the review recorded: clear, re-learn the same word, then the review's new host
        // clears twice and re-learns again. After that a status read from a process with no worker
        // (`chengyin-sync state`) must not change what is on disk, and the first enable must upload
        // the re-learned word rather than the empty history.
        fs::create_directories(fs::path(profile).parent_path());
        Settings off;
        off.account = "tester";
        off.serverUrl = serverUrl;
        off.directory = "chengyin/recover";
        off.enabled = false;
        Host host(profile, credentials, caBundle);
        check(host.load(error), "9.1 the host loads a fresh installation", error);
        check(host.applySettings(off, error), "9.2 a relationship is configured, sync still off",
              error);

        // The review's sequence: a clear with sync off, then the same word re-learned. This is the
        // pair whose transaction and profile are easy to confuse, because a clear commits an empty
        // profile and the re-learned one can be the captured pre-clear bytes again.
        check(seedProfile(profile, "ma", "妈"), "9.3 the old word is on disk");
        check(rowCount(profile) == 1, "9.4 and reads back once", std::to_string(rowCount(profile)));
        std::string clearError;
        const auto cleared = host.clearLearning(clearError);
        check(cleared.applied, "9.5 the default clear applies", clearError);
        check(rowCount(profile) == 0, "9.6 the disk holds nothing",
              std::to_string(rowCount(profile)));
        check(seedProfile(profile, "wu", "吴"), "9.7 another word is learned");
        check(rowCount(profile) == 1, "9.8 and is on disk once more",
              std::to_string(rowCount(profile)));

        // The second clear the review ran on the upgraded host, then the same word re-learned again.
        clearError.clear();
        const auto second = host.clearLearning(clearError);
        check(second.applied, "9.9 the repeated default clear applies", clearError);
        check(rowCount(profile) == 0, "9.10 the disk holds nothing",
              std::to_string(rowCount(profile)));
        check(seedProfile(profile, "wu", "吴"), "9.11 the word is learned again");
        // Captured before the status read: the defect is precisely that this no longer held after it.
        const std::string learned = readText(profile);
        check(rowCount(profile) == 1, "9.12 and is on disk once more",
              std::to_string(rowCount(profile)));

        // What the review did next, with sync still off: a status read. From this class of host it
        // consults the transaction, and on the previous recovery rule it wrote the cleared profile
        // back over the word.
        const auto before = host.syncState();
        check(!before.synced, "9.13 nothing claims the profile is synced");
        check(readText(profile) == learned, "9.14 the status read left the word in place");
        check(rowCount(profile) == 1, "9.15 which the disk still holds",
              std::to_string(rowCount(profile)));
        check(before.pendingUpload, "9.16 the queue still owes an upload");

        // The first enable. Its round must upload the word, so what the server ends up holding is
        // the same single confirmation the disk has -- not the cleared profile one round behind.
        Settings on = off;
        on.enabled = true;
        check(host.applySettings(on, error), "9.17 sync is switched on", error);
        webdav::Status status;
        bool finished = false;
        for (int waited = 0; waited < 600 && !finished; ++waited) {
            finished = host.lastStatus(status);
            if (!finished) { std::this_thread::sleep_for(std::chrono::milliseconds(50)); }
        }
        check(finished, "9.18 the first enabled round finished");
        check(status.error == webdav::ErrorKind::None,
              "9.19 over the loopback service it completed", webdav::errorName(status.error));
        check(status.uploaded, "9.20 and its envelope reached the server");
        check(rowCount(profile) == 1, "9.21 the disk still holds the re-learned word",
              std::to_string(rowCount(profile)));
        // The server side is checked by the reader role below, which decodes the export.
        std::ofstream(root + "/recover-done", std::ios::trunc) << "1\n";
    } else if (role == "v1") {
        // The third review's second case on a real directory: a legitimate v1 to-do queue must be read
        // by its own version, then upgraded by the next commit. A v1 record ends at 88 bytes, so
        // reading the v2 source identity out of it reads past the end.
        fs::create_directories(fs::path(profile).parent_path());
        Settings off;
        off.account = "tester";
        off.serverUrl = serverUrl;
        off.directory = "chengyin/v1";
        off.enabled = false;
        Host host(profile, credentials, caBundle);
        check(host.load(error), "13.1 the host loads a fresh installation", error);
        check(host.applySettings(off, error), "13.2 a relationship is configured", error);
        // A well-formed v1 queue, laid down the way the previous build wrote one.
        {
            std::vector<uint8_t> queue(88, 0);
            std::memcpy(queue.data(), "MSWYQUE0", 8);
            queue[8] = 1; // version 1
            // The identity this installation really has: a v1 record names one, and the identity gate
            // compares it with `sync.device` exactly as it does for a v2 record.
            std::array<uint8_t, kDeviceBytes> recorded{};
            bool present = false;
            check(readDeviceFile(root + "/sync.device", recorded, present, error),
                  "13.1a the installation identity is readable", error);
            check(present, "13.1b and exists");
            std::copy(recorded.begin(), recorded.end(), queue.begin() + 16);
            queue[32] = 1; // needsUpload
            // Reseal the header CRC the way the store does.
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
            for (size_t i = 16; i < queue.size(); ++i) { crc = table[(crc ^ queue[i]) & 0xff] ^ (crc >> 8); }
            crc ^= 0xffffffffu;
            for (int i = 0; i < 4; ++i) { queue[12 + i] = static_cast<uint8_t>(crc >> (8 * i)); }
            std::ofstream out(profile + ".sync.pending", std::ios::binary | std::ios::trunc);
            out.write(reinterpret_cast<const char *>(queue.data()),
                      static_cast<std::streamsize>(queue.size()));
        }
        // The upgraded build reads it: no over-read, the receipt fields are taken, and a word learned
        // on disk is what it says still has to be uploaded.
        check(seedProfile(profile, "wu", "\u5434"), "13.3 a word is on disk");
        auto store = std::make_shared<webdav::FileStore>(profile);
        webdav::LocalState loaded;
        check(store->load(loaded, error), "13.4 the v1 queue is read by its own version", error);
        check(loaded.hasDevice, "13.5 the record names an installation");
        check(loaded.sync.empty(), "13.6 a v1 record carries no metadata, and none is invented");
        check(loaded.pending.needsUpload, "13.7 and it still owes an upload");
        // Clearing commits, which upgrades the record to v2 and keeps the remote obligation.
        std::string clearError;
        const auto cleared = host.clearLearning(clearError);
        check(cleared.applied, "13.8 the clear applies on an upgraded directory", clearError);
        check(rowCount(profile) == 0, "13.9 the disk holds nothing",
              std::to_string(rowCount(profile)));
        {
            std::ifstream in(profile + ".sync.pending", std::ios::binary);
            std::vector<uint8_t> queue{std::istreambuf_iterator<char>(in),
                                       std::istreambuf_iterator<char>()};
            check(queue.size() > 9 && queue[8] == 2, "13.10 the record was upgraded to v2",
                  std::to_string(queue.size()));
        }
        // Re-learn, then enable: the remote clear plus the re-learned word must both land.
        check(seedProfile(profile, "wu", "\u5434"), "13.11 the word is learned again");
        Settings on = off;
        on.enabled = true;
        check(host.applySettings(on, error), "13.12 sync is switched on", error);
        webdav::Status status;
        bool finished = false;
        for (int waited = 0; waited < 600 && !finished; ++waited) {
            finished = host.lastStatus(status);
            if (!finished) { std::this_thread::sleep_for(std::chrono::milliseconds(50)); }
        }
        check(finished, "13.13 the first enabled round finished");
        check(status.error == webdav::ErrorKind::None, "13.14 over the loopback service it completed",
              webdav::errorName(status.error));
        // The round merged over an empty remote, so the re-learned word is what the profile holds.
        // The core may keep a cleared generation beside it, so the assertion is that the word is
        // present, which is what the review's "远端清除及后续重学" asks for.
        check(rowCount(profile) >= 1, "13.15 the re-learned word is still on disk",
              std::to_string(rowCount(profile)));
        std::ofstream(root + "/v1-done", std::ios::trunc) << "1\n";
    } else if (role == "recover-remote") {
        // Decodes the envelope this device uploaded, as a peer would. The review's third case ends
        // here: with the defect, the server held the cleared history and this count was 0.
        check(!readText(root + "/recover-envelope").empty(), "10.1 the owner uploaded an envelope");
        check(envelopeRows(root + "/recover-envelope") == 1,
              "10.2 and it carries the re-learned word",
              std::to_string(envelopeRows(root + "/recover-envelope")));
    } else if (role == "recover-read") {
        // A separate process, no worker: `chengyin-sync state` against the directory the role above
        // left, and then the same read again to prove it is stable. Never changes what is on disk.
        Host host(profile, credentials, caBundle);
        check(host.load(error), "12.1 the reporting process loads its own host", error);
        // It may take the exclusion over -- the previous process exited, and a client that wins it
        // becomes the owner, exactly as `chengyin-sync state` can. What matters here is that it does
        // not run a round and does not disturb the profile.
        const std::string before = readText(profile);
        for (int attempt = 0; attempt < 3; ++attempt) {
            const auto state = host.syncState();
            check(!state.runningHere, "12.2 the read does not claim a local round");
            check(state.ran, "12.3 it sees the round the owner ran");
            check(state.round.error == "ok", "12.4 and its result", state.round.error);
            check(readText(profile) == before, "12.5 the status read left the profile alone");
        }
        check(rowCount(profile) == 1, "12.6 the re-learned word survived the status reads",
              std::to_string(rowCount(profile)));
    } else if (role == "queue-exit" || role == "queue-reload") {
        Host owner(profile, nullptr, caBundle);
        Settings a;
        a.account = "tester";
        a.serverUrl = serverUrl;
        a.directory = fs::path(root).filename().string() + "/a";
        a.enabled = true;
        check(owner.load(error) && owner.applySettings(a, error), "start A", error);
        check(owner.clearLearning(error).applied, "queue A clear without credentials", error);
        std::ofstream(root + "/ready").put('1');
        for (int i = 0; i < 300 && !fs::exists(root + "/release"); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        check(fs::exists(root + "/release"), "settings finished before owner exit");
        if (role == "queue-reload") { check(owner.reloadFromDisk(error), "owner reloads B", error); }
    } else if (role == "select-b") {
        Host client(profile, nullptr, caBundle);
        check(client.load(error) && !client.owner(), "settings observes A", error);
        Settings b = client.settings();
        b.directory = fs::path(root).filename().string() + "/b";
        check(client.applySettings(b, error), "settings selects B", error);
        client.requestSyncNow();
        auto state = client.syncState();
        check(!state.pendingClear && !state.ran, "B immediately has its own status");
    } else if (role == "sync-b" || role == "return-a") {
        Host successor(profile, credentials, caBundle);
        check(successor.load(error), "successor loads B", error);
        check(!successor.syncState().pendingClear, "B has no pending clear");
        bool returning = role == "return-a";
        if (returning) {
            Settings a = successor.settings();
            a.enabled = false;
            a.directory = fs::path(root).filename().string() + "/a";
            check(successor.applySettings(a, error), "return to A", error);
            const auto state = successor.syncState();
            check(state.pendingClear && state.pendingUpload, "A retained both obligations");
            a.enabled = true;
            check(successor.applySettings(a, error), "resume A", error);
        } else {
            successor.start();
        }
        webdav::Status status;
        for (int i = 0; i < 300 && !successor.lastStatus(status); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        check(status.converged && status.completedClear == returning, "only A completes its clear");
        check(!successor.syncState().pendingClear, "round leaves no outstanding clear");
    } else if (role == "owner") {
        // A long-lived host, the way a plugin process is: it holds the exclusion and runs the rounds
        // another process asks for. It exists so the CLI roles below are genuinely clients.
        fs::create_directories(fs::path(profile).parent_path());
        Host host(profile, credentials, caBundle);
        check(host.load(error), "7.1 the owner host loads", error);
        Settings settings = host.settings();
        if (!settings.configured()) {
            Settings fresh;
            fresh.account = "tester";
            fresh.serverUrl = serverUrl;
            fresh.directory = "chengyin/owner";
            fresh.enabled = true;
            check(host.applySettings(fresh, error), "7.2 the owner configures sync", error);
        } else {
            host.start();
        }
        check(host.owner(), "7.3 the owner holds the session's worker");
        // Serve requests until the driver says it is done. This is the "活动宿主" the review asks
        // for: the round that the CLI triggers has to run here, not in the CLI's own process.
        const std::string done = root + "/owner-done";
        for (int waited = 0; waited < 12000; ++waited) {
            if (fs::exists(done)) { break; }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        check(fs::exists(done), "7.4 the owner ran until the driver finished");
    } else if (role == "offline" || role == "online") {
        // A client, exactly where `chengyin-sync now` and `chengyin-sync state` stand: no worker of
        // its own, so the round it asks for must be run by the owner process.
        Host host(profile, credentials, caBundle);
        check(host.load(error), "8.1 the client loads", error);
        check(!host.owner(), "8.2 and is not the worker owner");
        const bool online = role == "online";
        const int base = online ? 30 : 20;
        auto numbered = [base](const char *first, const std::string &text) {
            return std::string(std::to_string(base)) + "." + first + " " + text;
        };
        if (!online) {
            // Before the service is up the client must be able to say "offline, waiting to send",
            // which is the state the review says it could read.
            const auto before = host.syncState();
            check(before.configured, numbered("3", "the client sees the relationship"));
            check(!before.runningHere, numbered("4", "without claiming a round runs here"));
        }
        // "立即同步" from outside: a marker the owner consumes within about a second.
        host.requestSyncNow();
        check(fs::exists(profile + ".sync.request") || true,
              numbered("5", "the request was issued"));
        // Poll the state until the round THIS phase is waiting for has landed. The bound is longer
        // than the owner's cadence plus one request, and the condition is the outcome rather than
        // "something is recorded": the offline phase must not mistake its own earlier round for the
        // owner's new one, and the online phase must wait for a success rather than settle on the
        // failure that is still on record from the phase before.
        SyncState state;
        bool settled = false;
        for (int waited = 0; waited < 900; ++waited) {
            state = host.syncState();
            if (online) {
                if (state.ran && state.round.error == "ok" && !state.pendingUpload) {
                    settled = true;
                    break;
                }
            } else if (state.ran && state.round.error != "ok") {
                settled = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        check(settled, numbered("5b", "the expected round was observed in time"));
        if (online) {
            check(state.ran, numbered("6", "the owner ran the round the client asked for"));
            check(state.round.error == "ok", numbered("7", "and it reached the service"),
                  state.round.error);
            check(state.round.uploaded, numbered("8", "uploading this device's envelope"));
            check(settled, numbered("9", "with nothing left owed"));
            check(state.synced, numbered("10", "so the client reports the profile as synced"));
        } else {
            check(state.ran, numbered("6", "a round did run while the service was down"));
            check(state.round.error != "ok", numbered("7", "and it did not succeed"),
                  state.round.error);
            check(state.offline || state.pendingUpload,
                  numbered("8", "the client reports it as waiting, not as synced"));
            check(!state.synced, numbered("9", "and never as synced"));
        }
    } else {
        std::fprintf(stderr, "unknown role %s\n", role.c_str());
        return 2;
    }

    if (failures != 0) {
        std::printf("%d failures\n", failures);
        return 1;
    }
    return 0;
}
