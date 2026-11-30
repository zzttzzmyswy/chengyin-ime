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
        check(fs::exists(root + "/profile.bin.sync.round"),
              "2.10 and the owner wrote the round down for other processes");

        // Keep holding the worker while the reporting process runs. A real installation's owner
        // is a long-lived process; if this one exited, the reporter would simply be elected in its
        // place and the "another process owns it" property under test would evaporate.
        const std::string release = root + "/release";
        for (int waited = 0; waited < 600; ++waited) {
            if (fs::exists(release)) { break; }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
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
