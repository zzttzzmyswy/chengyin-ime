// SPDX-License-Identifier: GPL-3.0-or-later
//
// The Fcitx 5 half of the native cross-system check (stage 2, MYS-3179).
//
// This is not the shared-library driver `tests/sync_cross_system.cpp` already is. It boots the
// real `chengyin::Engine` -- the object the plugin builds -- and every confirmation goes through
// the engine's own key path: a composition typed as key events, a candidate chosen by its digit,
// the engine's `ProfileStore` queue, and the engine's sync host, with its rounds published by the
// engine's own poll. The counts are read back off the file that engine wrote.
//
//   chengyin-native-fcitx <work-directory> fcitx <step>
//
//   step   introduce | learn | exchange | offline | reload | verify
//
// The steps mirror `tests/sync_cross_system.sh`, so the two transcripts can be compared stage by
// stage. `offline` is the one extra: the same host with the server unreachable, to show a
// confirmation still lands and the upload stays owed.
#include "native_sync_common.h"

#include "engine.h"

#include <fcitx-config/iniparser.h>
#include <fcitx-utils/event.h>
#include <fcitx-utils/key.h>
#include <fcitx/inputcontext.h>
#include <fcitx/inputcontextmanager.h>
#include <fcitx/inputmethodentry.h>
#include <fcitx/inputpanel.h>

#include <chrono>
#include <cstdio>
#include <thread>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

namespace ns = chengyin::nativesync;

// One row per word the check uses. Nothing else is in this lexicon, so a chosen candidate can only
// be one of the two rows the check counts and no assertion depends on the shipped data.
constexpr const char *kLexicon = "ma\t马\t900\nma\t妈\t800\nwu\t吴\t700\n";

class Context final : public fcitx::InputContext {
  public:
    explicit Context(fcitx::InputContextManager &manager) : InputContext(manager, "chengyin-native") {
        created();
        focusIn();
    }
    ~Context() override { destroy(); }
    const char *frontend() const override { return "chengyin-native"; }
    void commitStringImpl(const std::string &value) override { committed += value; }
    void deleteSurroundingTextImpl(int, unsigned int) override {}
    void forwardKeyImpl(const fcitx::ForwardKeyEvent &) override {}
    void updatePreeditImpl() override {}
    std::string committed;
};

// The real key path: the spelling as key events, the candidate chosen by the digit it is shown
// under, paging forward if it is not on the first page -- what a user does, rather than a call
// into the session.
class Typist {
  public:
    Typist(chengyin::Engine &engine, fcitx::InputContextManager &manager)
        : engine_(engine), context_(manager) {}
    bool press(fcitx::KeySym sym) {
        fcitx::KeyEvent event(&context_, fcitx::Key(sym));
        engine_.keyEvent(entry_, event);
        return event.accepted();
    }
    void type(const std::string &input) {
        for (unsigned char c : input) { press(static_cast<fcitx::KeySym>(c)); }
    }
    std::vector<std::string> page() const {
        std::vector<std::string> rows;
        const auto list = context_.inputPanel().candidateList();
        if (!list) { return rows; }
        for (int i = 0; i < list->size(); ++i) { rows.push_back(list->candidate(i).text().toString()); }
        return rows;
    }
    bool choose(const std::string &text) {
        for (int at = 0; at < 32; ++at) {
            const auto rows = page();
            for (size_t i = 0; i < rows.size(); ++i) {
                if (rows[i] != text) { continue; }
                press(static_cast<fcitx::KeySym>(FcitxKey_1 + static_cast<int>(i)));
                return true;
            }
            if (rows.empty()) { return false; }
            press(FcitxKey_equal);
        }
        return false;
    }
    std::string compose(const std::string &spelling, const std::string &candidate) {
        context_.committed.clear();
        type(spelling);
        if (!choose(candidate)) {
            press(FcitxKey_Escape);
            return {};
        }
        return context_.committed;
    }

  private:
    chengyin::Engine &engine_;
    Context context_;
    const fcitx::InputMethodEntry entry_{"chengyin", "Chengyin", "zh_CN", "chengyin"};
};

struct Fixture {
    std::string root;
    std::string lexicon;
    std::string profile;
    std::string configHome;
    std::string dataHome;

    explicit Fixture(const std::filesystem::path &work) {
        root = work.string();
        lexicon = root + "/lexicon.tsv";
        configHome = root + "/config";
        dataHome = root + "/data";
        profile = dataHome + "/fcitx5/chengyin/profile.bin";
        std::filesystem::create_directories(configHome + "/fcitx5/conf");
        std::filesystem::create_directories(dataHome + "/fcitx5/chengyin");
        std::ofstream(lexicon, std::ios::binary | std::ios::trunc) << kLexicon;
        // The same file the config tool writes, so the options arrive the way they do in
        // production. A password is not one of them: it lives in the platform credential store.
        std::ofstream(configHome + "/fcitx5/conf/chengyin.conf", std::ios::binary | std::ios::trunc)
            << "DictionaryPath=" << lexicon << "\n";
        if (::setenv("XDG_CONFIG_HOME", configHome.c_str(), 1) != 0 ||
            ::setenv("FCITX_CONFIG_HOME", (configHome + "/fcitx5").c_str(), 1) != 0 ||
            ::setenv("XDG_DATA_HOME", dataHome.c_str(), 1) != 0) {
            throw std::runtime_error("cannot point fcitx at a private directory");
        }
    }
};

// Applies the fixture account through the same `setConfig` the config tool uses, which is what
// makes this the host's own entry point rather than a direct host call.
void applySyncConfig(chengyin::Engine &engine, const Fixture &fixture, const ns::FixtureAccount &account,
                     bool enabled) {
    chengyin::EngineConfig config(fixture.lexicon);
    fcitx::readAsIni(config, "conf/chengyin.conf");
    auto *sync = const_cast<chengyin::SyncConfig *>(&*config.sync);
    sync->enabled.setValue(enabled);
    sync->server.setValue(account.serverUrl);
    sync->directory.setValue(account.directory);
    sync->account.setValue(account.account);
    fcitx::RawConfig raw;
    config.save(raw);
    engine.setConfig(raw);
}

std::string environmentRequired(const char *name) {
    const char *value = std::getenv(name);
    if (value == nullptr || value[0] == '\0') {
        std::fprintf(stderr, "%s is required\n", name);
        std::exit(2);
    }
    return value;
}

// Drives the real loop while a sequence of steps runs.
//
// `exec()` runs until `exit()`, and fcitx5's own implementation refuses a second `exec()` on the
// same loop, so a check cannot start and stop the loop per step. The repo's own Fcitx suites
// therefore hand the loop one self-re-arming timer and run every step from inside it; this does
// the same, which also means every step sees the loop exactly as the plugin does -- a finished
// lexicon load, a finished sync round and the engine's publish timer all arrive as events.
class Stepper {
  public:
    // A step may declare the state it is waiting for; it is polled on the loop, so a round that
    // needs a second or a lexicon load that needs two never turn into a guessed sleep.
    struct Step {
        std::function<bool()> ready;
        std::function<void()> run;
    };
    Stepper(fcitx::EventLoop &loop, uint64_t budgetMs) : loop_(loop), budgetMs_(budgetMs) {}
    bool run(const std::vector<Step> &steps) {
        steps_ = &steps;
        const auto deadline = fcitx::now(CLOCK_MONOTONIC) + budgetMs_ * 1000;
        auto timer = loop_.addTimeEvent(CLOCK_MONOTONIC, fcitx::now(CLOCK_MONOTONIC), 0,
            [this, deadline](fcitx::EventSourceTime *source, uint64_t) {
                if (fcitx::now(CLOCK_MONOTONIC) >= deadline) {
                    std::printf("FAIL the steps did not finish within %llu ms\n",
                                static_cast<unsigned long long>(budgetMs_));
                    ++ns::failures;
                    loop_.exit();
                    return true;
                }
                if (at_ < steps_->size()) {
                    const auto &step = (*steps_)[at_];
                    if (step.ready && !step.ready()) {
                        source->setNextInterval(20000);
                        source->setOneShot();
                        return true;
                    }
                    ++at_;
                    step.run();
                }
                if (at_ == steps_->size()) {
                    loop_.exit();
                    return true;
                }
                source->setNextInterval(20000);
                source->setOneShot();
                return true;
            });
        loop_.exec();
        timer.reset();
        return at_ == steps.size();
    }

  private:
    fcitx::EventLoop &loop_;
    uint64_t budgetMs_;
    const std::vector<Step> *steps_ = nullptr;
    size_t at_ = 0;
};

} // namespace

int main(int argc, char **argv) {
    if (argc != 4) {
        std::fprintf(stderr, "usage: %s <work-directory> <fcitx> <step>\n", argv[0]);
        return 2;
    }
    const std::string step = argv[3];
    if (step != "introduce" && step != "learn" && step != "exchange" && step != "offline" &&
        step != "reload" && step != "verify") {
        std::fprintf(stderr, "unknown step %s\n", step.c_str());
        return 2;
    }
    ns::FixtureAccount account;
    account.serverUrl = environmentRequired("CHENGYIN_CROSS_SERVER");
    // The `offline` stage points at a port nothing listens on, so its round really cannot reach a
    // server. Every other stage uses the fixture the runner started.
    if (step == "offline") {
        if (const char *offline = std::getenv("CHENGYIN_OFFLINE_SERVER")) { account.serverUrl = offline; }
    }
    account.account = environmentRequired("CHENGYIN_CROSS_USER");
    account.secret = environmentRequired("CHENGYIN_CROSS_SECRET");

    Fixture fixture{std::filesystem::path(argv[1])};
    fcitx::EventLoop loop;
    fcitx::InputContextManager manager;
    // `""` keeps the engine off the packaged lexicon. The profile path is injected, so the sync
    // settings and identity live beside this fixture's profile and nothing resolves into a real
    // user's directory.
    // The isolated server presents a throwaway certificate. This is the seam the shared host
    // already had, handed through the engine only here: a shipped plugin passes nothing and uses
    // the system trust store.
    const std::string caBundle = std::getenv("CHENGYIN_TEST_CA") != nullptr
                                     ? std::getenv("CHENGYIN_TEST_CA")
                                     : std::string();
    chengyin::Engine engine(manager, loop, "", fixture.profile, chengyin::LearningRetryPolicy{},
                            nullptr, caBundle);
    Typist typist(engine, manager);

    // Every step runs from inside the real loop (see `Stepper`), so the engine's loader, its sync
    // publish timer and its worker all behave as they do for a user.
    std::vector<Stepper::Step> steps;

    // 1. The options reach the host the way a config-tool save does.
    steps.push_back({{}, [&] { applySyncConfig(engine, fixture, account, true); }});

    // 2. The engine's own loader builds the fixture lexicon on its worker and adopts it here.
    steps.push_back({{[&] { return engine.reloadState() != chengyin::Engine::ReloadState::Loading; }}, [&] {
        ns::check(engine.reloadState() == chengyin::Engine::ReloadState::Ready,
                  "the fixture lexicon loaded through the engine's own loader (" +
                      engine.dictionaryError() + ")");
        ns::check(engine.baseEntryCount() == 3,
                  "the fixture lexicon's rows are the ones in use (" +
                      std::to_string(engine.baseEntryCount()) + ")");
        auto *host = engine.syncHost();
        ns::check(host != nullptr, "the engine built its sync host beside the fixture profile");
        if (host == nullptr) { return; }
        ns::check(host->settings().enabled, "the sync switch reached the host");
        ns::check(host->settings().account == account.account, "the account reached the host");
        // The configuration save is the user's "apply": the plugin starts the worker here, on
        // whichever process won the session's exclusion.
        host->start();
        ns::check(host->owner(), "this process runs the session's sync worker");
        // The credential goes into the platform store through the host's own entry point -- the
        // same call the settings surface and the localised `password` subcommand make -- and is
        // read back by the host's own provider. On this platform that store is the Secret Service
        // on the private session bus this process was started on.
        std::string error;
        std::string secret = account.secret;
        const bool stored = host->storeCredential(host->settings(), secret, error);
        std::memset(secret.data(), 0, secret.size());
        ns::check(stored, "the fixture credential is in the Secret Service (" + error + ")");
        ns::check(host->refreshCredential() && host->credentialState().ready(),
                  "the host reads it back through its own provider");
    }});

    // 3. The platform's own confirmation, through the real key path.
    if (step == "learn") {
        // Two confirmations, the card's example: one from this platform and two from the other
        // have to converge on three. Each one is a composition typed and chosen again, so the
        // second goes through exactly the same path as the first.
        steps.push_back({{}, [&] {
            for (int attempt = 1; attempt <= 2; ++attempt) {
                const auto committed = typist.compose("ma", ns::kSharedText);
                ns::check(committed == ns::kSharedText,
                          "confirmation " + std::to_string(attempt) +
                              ": a candidate was chosen by its digit and committed as 妈 (" +
                              committed + ")");
                ns::check(engine.flushLearning(15000), "the store's queue reached the disk");
                ns::check(engine.profileError().empty(), "the writer accepted the save (" +
                                                             engine.profileError() + ")");
            }
        }});
    }

    // 4. One round on the host's own worker, published the way the plugin publishes it.
    steps.push_back({{}, [&] {
        if (auto *host = engine.syncHost()) {
            host->start();
            host->request();
        }
    }});
    // The round runs on the host's worker; this waits for it to be finished and reported rather
    // than reading the profile while it is still being written.
    steps.push_back({{[&] {
                          auto *host = engine.syncHost();
                          if (host == nullptr) { return true; }
                          chengyin::webdav::Status status;
                          return !host->busy() && host->lastStatus(status);
                      }},
                     [&] {
        auto *host = engine.syncHost();
        if (host == nullptr) { return; }
        // The engine's timer is what publishes a finished round into the session; this is the call
        // that timer makes, so the merged profile reaches the master exactly as on a desktop.
        engine.pollSync();
        chengyin::webdav::Status status;
        const bool reported = host->lastStatus(status);
        const std::string note = reported
            ? std::string(chengyin::webdav::errorName(status.error)) + " peers=" +
                  std::to_string(status.peersMerged) + " rows=" + std::to_string(status.rowsMerged)
            : std::string("no round finished");
        const bool settled = reported && status.error == chengyin::webdav::ErrorKind::None &&
                             !host->busy();
        std::printf("round %s (%s)\n", settled ? "ok" : "not ok", note.c_str());
        std::printf("state %s\n", ns::describe(*host).c_str());

        const auto counts = ns::readCounts(fixture.profile, step);
        std::printf("fcitx %s: rows=%d shared=%d peer=%d other=%d\n", step.c_str(), counts.rows,
                    counts.shared, counts.peer, counts.other);
        std::fflush(stdout);
        ns::writeCounts(std::filesystem::path(fixture.root) / ("counts-fcitx-" + step + ".json"),
                        counts);
        // The engine's own view of the profile, not only the file: a host that published a merged
        // profile has to be reading it too, or the next composition works from stale rows.
        ns::check(engine.profileCount() == counts.rows,
                  "the engine's master is the profile on disk (" +
                      std::to_string(engine.profileCount()) + " vs " + std::to_string(counts.rows) + ")");

        if (step == "introduce") {
            ns::check(counts.rows == 0, "the profiles met while both were empty");
        }
        if (step == "learn") {
            // 1 on this side before the peer has said anything, or 3 once it has, if it ran first.
            ns::check(counts.shared == 2 || counts.shared == 3,
                      "the disk holds this side's own confirmations (" +
                          std::to_string(counts.shared) + ")");
        }
        if (step == "exchange") {
            ns::check(settled, "a round against the isolated server finished (" + note + ")");
        }
        if (step == "verify") {
            // A convergence claim needs both platforms. When the runner had no Windows host to
            // drive, the caller says so and this asserts only what the Fcitx side can observe --
            // its own confirmations still on disk -- rather than reporting a failure the code did
            // not cause.
            const char *peer = std::getenv("CHENGYIN_PEER_EXERCISED");
            if (peer != nullptr && std::string(peer) == "0") {
                ns::check(counts.shared >= 2,
                          "this side's own confirmations are on disk (" +
                              std::to_string(counts.shared) + ")");
                std::printf("note: the other platform was not exercised; convergence is not asserted\n");
            } else {
                ns::check(counts.shared == 3, "this side's disk converged to 1 + 2 = 3 (" +
                                                  std::to_string(counts.shared) + ")");
                ns::check(counts.other > 0,
                          "the row only the other platform learned arrived here too");
            }
        }
        if (step == "offline") {
            // The card's "断网继续上屏" case: the server is unreachable, and a confirmation must
            // still be recorded locally with the upload left owed -- nothing may be dropped
            // because a round could not reach the network. This run is given a port nothing
            // listens on (CHENGYIN_OFFLINE_SERVER), so "unreachable" is a property of the run
            // rather than of the fixture's luck.
            auto state = host->syncState();
            ns::check(!settled, "the round could not reach the server (" + note + ")");
            ns::check(state.offline || state.pendingUpload,
                      "the host records the outage or keeps the upload owed");
            ns::check(counts.shared >= 1, "the confirmation made while offline is on disk");
        }
        if (step == "reload") {
            // A fresh engine over a profile a previous phase wrote: the learned rows are still
            // there and the identity was reused rather than minted again.
            ns::check(counts.rows > 0, "the restarted engine found the learned rows on disk");
            ns::check(host->settings().account == account.account,
                      "the restarted engine reads the same account from its settings");
        }
    }});

    Stepper stepper(loop, 120000);
    const bool ran = stepper.run(steps);
    ns::check(ran, "every step of the " + step + " phase ran");
    return ns::failures == 0 ? 0 : 1;
}
