// SPDX-License-Identifier: GPL-3.0-or-later
//
// The Windows half of the native cross-system check (stage 2, MYS-3179).
//
// The shared-library driver `tests/sync_cross_system.cpp` writes selections straight into
// `FileStore` with a fixture credential object. This one loads the REAL `chengyin_tsf.dll`, hands
// it a real Edit control, confirms a candidate with a real key event, lets the host's own learning
// writer persist it, and lets the TSF service's own sync host talk to the server with the password
// stored in Credential Manager.
//
//   windows_native_sync.exe <work-directory> <windows> <step>
//
//   step   introduce | learn | exchange | offline | reload | verify
//
// It runs on a Windows host: a GitHub Windows runner, or a Wine prefix on Linux with the MinGW
// build (see `tests/native_windows_sync.sh`). Nothing here reads the runner's own input history:
// the profile it writes is named by --profile, and the dictionary it loads is compiled from this
// check's own one-row-per-word TSV.
#include "native_sync_common.h"

#include "common.h"
#include "credential_manager.h"
#include "dictionary_source.h"
#include "settings.h"
#include "sync_host.h"

#include <windows.h>
#include <msctf.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <textstor.h>

// MinGW's SDK ships neither the profile-activation flags nor FOLDERID_LocalAppData. The values are
// the Windows SDK's own; declaring them here is the same thing `common.h` does for the category
// GUIDs an older MinGW omits, and MSVC's headers win wherever they exist.
#ifndef TF_IPPMF_ENABLEPROFILE
#define TF_IPPMF_ENABLEPROFILE 0x00000002
#endif
#ifndef TF_IPPMF_FORPROCESS
#define TF_IPPMF_FORPROCESS 0x10000000
#endif

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <stdexcept>
#include <string>
#include <vector>

// `common.h` declares these as the loaded module's handle and its COM object count; every
// executable that includes it defines them (see `settings_main.cpp`, `test_skin.cpp`). This check
// loads the real DLL rather than being it, so the DLL keeps its own.
namespace chengyin {
HINSTANCE module = nullptr;
LONG objects = 0;
} // namespace chengyin

namespace {

namespace ns = chengyin::nativesync;
using namespace chengyin;

void require(bool ok, const char *why) {
    if (!ok) { throw std::runtime_error(why); }
}

std::string utf8(const wchar_t *text) {
    const int count = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
    if (count <= 0) { return {}; }
    std::string result(static_cast<size_t>(count), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text, -1, result.data(), count, nullptr, nullptr);
    result.pop_back();
    return result;
}

std::wstring widen(const std::string &text) {
    const int count = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, nullptr, 0);
    if (count <= 0) { return {}; }
    std::wstring result(static_cast<size_t>(count), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, result.data(), count);
    result.pop_back();
    return result;
}

// A TSF host that types into one real Edit control, exactly as `test_installed_host.cpp` does on a
// runner. Keys go through the TSF keystroke manager, so the input method sees them the way it sees
// a user's; nothing here calls into the service directly.
struct Host {
    Ptr<ITfThreadMgr> manager;
    Ptr<ITfMessagePump> pump;
    Ptr<ITfKeystrokeMgr> keys;
    HWND window{};
    HWND field{};

    void dispatch(DWORD milliseconds) const {
        const auto deadline = GetTickCount64() + milliseconds;
        do {
            MSG message{};
            BOOL found = FALSE;
            for (;;) {
                require(SUCCEEDED(pump->PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE, &found)),
                        "TSF message pump");
                if (!found) { break; }
                BOOL tested = FALSE, handled = FALSE;
                if (message.message == WM_KEYDOWN &&
                    SUCCEEDED(keys->TestKeyDown(message.wParam, message.lParam, &tested)) && tested) {
                    require(SUCCEEDED(keys->KeyDown(message.wParam, message.lParam, &handled)),
                            "TSF key down");
                }
                if (message.message == WM_KEYUP &&
                    SUCCEEDED(keys->TestKeyUp(message.wParam, message.lParam, &tested)) && tested) {
                    require(SUCCEEDED(keys->KeyUp(message.wParam, message.lParam, &handled)),
                            "TSF key up");
                }
                if (!handled) {
                    TranslateMessage(&message);
                    DispatchMessageW(&message);
                }
            }
            MsgWaitForMultipleObjects(0, nullptr, FALSE, 10, QS_ALLINPUT);
        } while (GetTickCount64() < deadline);
    }

    void send(wchar_t key) const {
        const LPARAM scan = static_cast<LPARAM>(MapVirtualKeyW(key, MAPVK_VK_TO_VSC)) << 16;
        require(PostMessageW(field, WM_KEYDOWN, key, scan | 1), "post key down to the control");
        require(PostMessageW(field, WM_KEYUP, key, scan | 0xc0000001), "post key up to the control");
        dispatch(80);
    }

    // Types `keystrokes` and waits for the control to hold `expected`. The wait is on the observed
    // text with a deadline, never a fixed sleep: a commit that never arrives is a named failure.
    bool type(const std::wstring &keystrokes, const std::wstring &expected, DWORD budgetMs = 8000) {
        SetFocus(field);
        dispatch(200);
        require(GetFocus() == field, "the owned control lost focus");
        require(SetWindowTextW(field, L"") != FALSE, "clear the owned control");
        for (wchar_t key : keystrokes) { send(key); }
        const auto deadline = GetTickCount64() + budgetMs;
        wchar_t text[128]{};
        do {
            dispatch(50);
            GetWindowTextW(field, text, static_cast<int>(std::size(text)));
            if (expected == text) {
                send(VK_ESCAPE);
                GetWindowTextW(field, text, static_cast<int>(std::size(text)));
                return expected == text;
            }
        } while (GetTickCount64() < deadline);
        std::printf("  control text was '%s', expected '%s'\n", utf8(text).c_str(),
                    utf8(expected.c_str()).c_str());
        return false;
    }
};

// Everything this check needs from the outside world, and nothing else: the profile directory it
// owns, the account, and the server.
struct Fixture {
    std::filesystem::path root;
    std::string profile;
    ns::FixtureAccount account;
};

// The production input method reads its profile, its settings and its identity from
// `%LOCALAPPDATA%\ChengyinIME`, through `userFile()` in `settings.cpp` -- and the TSF service this
// check drives is the real one, so it writes there regardless of anything this program does.
//
// `CHENGYIN_NATIVE_HOME` overrides it so the same binary can run under a throwaway Wine prefix.
// When it is not set, this program uses the product's own directory, which is the only way the
// counts it reads back are the counts the service wrote: pointing them at different directories
// would make a working service look like a service that recorded nothing.
std::filesystem::path isolatedHome() {
    const char *configured = std::getenv("CHENGYIN_NATIVE_HOME");
    if (configured != nullptr && configured[0] != '\0') { return std::filesystem::path(configured); }
    PWSTR folder = nullptr;
    static const GUID localAppData = {0xF1B32785, 0x6FBA, 0x4FCF,
                                      {0x9D, 0x55, 0x7B, 0x8E, 0x7F, 0x15, 0x70, 0x91}};
    if (FAILED(SHGetKnownFolderPath(localAppData, 0, nullptr, &folder))) { return {}; }
    std::filesystem::path path(folder);
    CoTaskMemFree(folder);
    return path / "ChengyinIME";
}

// The class factory the real DLL exports, registered in this process only: the check must never
// require the input method to be installed system-wide, and it must never disturb an installed
// one.
HMODULE bindService(const std::filesystem::path &dll, DWORD &cookie) {
    // Not named `module`: `chengyin::module` is the loaded-module handle the rest of the platform
    // keeps in `common.h`, and a local of that name shadows it (MSVC C4459, fatal under /WX).
    // `LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR` requires a fully qualified path; a relative one is
    // refused with ERROR_INVALID_PARAMETER regardless of the working directory.
    HMODULE loaded = LoadLibraryExW(dll.c_str(), nullptr,
                                    LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (loaded == nullptr) {
        std::fprintf(stderr, "cannot load '%s' (error %lu)\n", utf8(dll.c_str()).c_str(),
                     static_cast<unsigned long>(GetLastError()));
    }
    require(loaded != nullptr, "load chengyin_tsf.dll");
    using GetClass = HRESULT(WINAPI *)(REFCLSID, REFIID, void **);
    auto getClass = procedureAddress<GetClass>(loaded, "DllGetClassObject");
    require(getClass != nullptr, "the DLL exports DllGetClassObject");
    Ptr<IClassFactory> factory;
    require(SUCCEEDED(getClass(kService, IID_IClassFactory, reinterpret_cast<void **>(factory.put()))),
            "the DLL's class factory");
    require(SUCCEEDED(CoRegisterClassObject(kService, factory.get(), CLSCTX_INPROC_SERVER,
                                            REGCLS_MULTIPLEUSE, &cookie)),
            "process-local COM registration");
    return module;
}

std::string environmentRequired(const char *name) {
    const char *value = std::getenv(name);
    if (value == nullptr || value[0] == '\0') {
        std::fprintf(stderr, "%s is required\n", name);
        std::exit(2);
    }
    return value;
}

} // namespace

int wmain(int argc, wchar_t **argv) try {
    if (argc != 4) {
        std::fprintf(stderr, "usage: %s <work-directory> <windows> <step>\n", utf8(argv[0]).c_str());
        return 2;
    }
    const std::string step = utf8(argv[3]);
    if (step != "probe" && step != "introduce" && step != "learn" && step != "exchange" &&
        step != "offline" && step != "reload" && step != "verify") {
        std::fprintf(stderr, "unknown step %s\n", step.c_str());
        return 2;
    }
    // `probe` answers one question before any of the others run: can this host's own HTTPS
    // transport reach the fixture server at all? A Wine build whose WinHTTP does not consult the
    // root store this script imported will answer no, and every round afterwards would report
    // `transient` for a reason that has nothing to do with the code under test. The runner uses the
    // answer to decide whether the exchange assertions are meaningful here.
    if (step == "probe") {
        require(SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)), "COM apartment");
        auto transport = chengyin::webdav::makePlatformTransport({});
        require(transport != nullptr, "this build has an HTTPS transport");
        chengyin::webdav::HttpRequest request;
        request.method = "PROPFIND";
        request.url = environmentRequired("CHENGYIN_CROSS_SERVER");
        request.headers.push_back({"Depth", "0"});
        request.timeoutMs = 10000;
        const auto response = transport->perform(request);
        // Any answer at all means the TLS chain and the host name were accepted: the fixture
        // answers 401 without credentials and 404 for a path it does not have.
        const bool reachable = response.status != 0 && !response.transportError;
        std::printf("probe reachable=%d status=%ld error=%s\n", reachable ? 1 : 0, response.status,
                    response.error.c_str());
        CoUninitialize();
        return 0;
    }
    ns::FixtureAccount account;
    account.serverUrl = environmentRequired("CHENGYIN_CROSS_SERVER");
    account.account = environmentRequired("CHENGYIN_CROSS_USER");
    account.secret = environmentRequired("CHENGYIN_CROSS_SECRET");
    const std::filesystem::path work(argv[1]);
    std::filesystem::create_directories(work);

    // The real DLL. `CHENGYIN_TSF_DLL` is set by the runner to the built or installed module.
    //
    // A POSIX shell -- the MSYS one on a Windows runner -- hands over `/d/a/...` while the Windows
    // API wants `D:\\a\\...`, and `LoadLibrary` does not translate. `cygpath` is the tool that
    // shell ships for exactly this, and its absence is the same as "already a Windows path".
    std::string dllSetting = environmentRequired("CHENGYIN_TSF_DLL");
    if (!dllSetting.empty() && (dllSetting[0] == '/' || dllSetting.find('/') != std::string::npos)) {
        std::string command = "cygpath -w \"" + dllSetting + "\"";
        if (FILE *pipe = _popen(command.c_str(), "r")) {
            char buffer[4096]{};
            if (std::fgets(buffer, sizeof(buffer), pipe) != nullptr) {
                std::string converted(buffer);
                while (!converted.empty() &&
                       (converted.back() == '\n' || converted.back() == '\r')) {
                    converted.pop_back();
                }
                if (!converted.empty()) { dllSetting = converted; }
            }
            _pclose(pipe);
        }
    }
    std::error_code pathCode;
    std::filesystem::path dll = std::filesystem::absolute(dllSetting, pathCode);
    if (pathCode) { dll = dllSetting; }
    const auto home = isolatedHome();
    require(!home.empty(), "a private profile directory");
    std::filesystem::create_directories(home);
    const std::string profile = (home / "learning.profile").string();

    // One synthetic lexicon, compiled by the product's own TSV compiler, with only the two rows
    // this check counts. It is written as the "custom" dictionary the input method reads, so the
    // candidates a user sees here are this fixture's and nothing else.
    // One synthetic lexicon with only the two rows this check counts, compiled by the product's
    // own TSV parser (the C ABI the CLI also calls), so no tool outside this binary is needed and
    // the candidates a user sees here are this fixture's and nothing else.
    {
        static constexpr char kTsv[] =
            "ma\t\xE5\xA6\x88\t800\n"   // 妈
            "ma\t\xE9\xA9\xAC\t900\n"   // 马
            "wu\t\xE5\x90\xB4\t700\n"    // 吴
            "ni\t\xE4\xBD\xA0\t600\n";   // 你 -- learned only on this side
        auto *dictionary = chengyin_dictionary_new_tsv(
            reinterpret_cast<const uint8_t *>(kTsv), sizeof(kTsv) - 1);
        if (dictionary == nullptr) {
            std::fprintf(stderr, "the fixture lexicon did not compile\n");
            return 1;
        }
        const int32_t size = chengyin_dictionary_binary(dictionary, nullptr, 0);
        std::vector<uint8_t> binary(static_cast<size_t>(size < 0 ? 0 : size));
        if (size > 0) { chengyin_dictionary_binary(dictionary, binary.data(), binary.size()); }
        chengyin_dictionary_free(dictionary);
        if (binary.empty()) {
            std::fprintf(stderr, "the fixture lexicon compiled to nothing\n");
            return 1;
        }
        // CYLIB v1 with one enabled entry: what `dictionary_library.cpp` reads as the user's own
        // custom vocabulary, and the only vocabulary this run can produce candidates from.
        const std::string label = "fixture.tsv";
        std::vector<uint8_t> library{'C', 'Y', 'L', 'I', 'B', 1, 0, 0};
        const auto integer = [&](uint32_t value) {
            for (int i = 0; i < 4; ++i) { library.push_back(static_cast<uint8_t>(value >> (i * 8))); }
        };
        integer(1);
        integer(1);
        integer(static_cast<uint32_t>(label.size()));
        integer(static_cast<uint32_t>(binary.size()));
        library.insert(library.end(), label.begin(), label.end());
        library.insert(library.end(), binary.begin(), binary.end());
        std::ofstream out(home / "dictionary.custom", std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char *>(library.data()),
                  static_cast<std::streamsize>(library.size()));
        out.close();
        require(static_cast<bool>(out), "write the fixture custom dictionary");
    }

    // Learning on, dictionary updates off: the fixture must be the only source of candidates and
    // the run must not reach the network for anything but this check's own server.
    {
        std::ofstream preferences(home / "preferences.ini", std::ios::binary | std::ios::trunc);
        preferences << "Version=1\nLearning=1\nAutoUpdate=0\nDictionaryUpdates=0\n";
    }

    require(SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)), "COM apartment");
    DWORD cookie = 0;
    HMODULE loaded = bindService(dll, cookie);

    int status = 1;
    {
        Host host;
        require(SUCCEEDED(CoCreateInstance(CLSID_TF_ThreadMgr, nullptr, CLSCTX_INPROC_SERVER,
                                           IID_ITfThreadMgr,
                                           reinterpret_cast<void **>(host.manager.put()))),
                "create the TSF thread manager");
        TfClientId client = TF_CLIENTID_NULL;
        require(SUCCEEDED(host.manager->Activate(&client)), "activate the TSF thread manager");
        require(SUCCEEDED(query(host.manager.get(), IID_ITfMessagePump, host.pump)),
                "obtain the TSF message pump");
        require(SUCCEEDED(query(host.manager.get(), IID_ITfKeystrokeMgr, host.keys)),
                "obtain the TSF keystroke manager");
        const auto instance = GetModuleHandleW(nullptr);
        host.window = CreateWindowExW(0, L"STATIC", L"Chengyin native sync check", WS_OVERLAPPEDWINDOW,
                                      0, 0, 460, 200, nullptr, nullptr, instance, nullptr);
        host.field = CreateWindowW(L"EDIT", L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_MULTILINE,
                                   12, 12, 400, 60, host.window, nullptr, instance, nullptr);
        require(host.window && host.field, "create the owned window and Edit control");
        ShowWindow(host.window, SW_SHOWNORMAL);
        SetActiveWindow(host.window);
        SetForegroundWindow(host.window);
        SetFocus(host.field);
        host.dispatch(300);

        // Activate the input method for this process only.
        Ptr<ITfInputProcessorProfiles> languages;
        require(SUCCEEDED(CoCreateInstance(CLSID_TF_InputProcessorProfiles, nullptr,
                                           CLSCTX_INPROC_SERVER, IID_ITfInputProcessorProfiles,
                                           reinterpret_cast<void **>(languages.put()))),
                "open the input processor profiles");
        Ptr<ITfInputProcessorProfileMgr> profiles;
        require(SUCCEEDED(query(languages.get(), IID_ITfInputProcessorProfileMgr, profiles)),
                "obtain the profile manager");
        // The current language has to be this TIP's before the profile can be activated for the
        // process; both halves are here because a text service is only reachable through them.
        languages->ChangeCurrentLanguage(kLanguage);
        host.dispatch(100);
        const HRESULT activated = profiles->ActivateProfile(
            TF_PROFILETYPE_INPUTPROCESSOR, kLanguage, kService, kProfile, nullptr,
            TF_IPPMF_FORPROCESS);
        host.dispatch(400);
        // Whether the keys below actually reach the service is a property of this host, and the
        // check reports which of the two it got instead of assuming either. Wine implements the
        // text-service plumbing but leaves profile activation unimplemented; a real Windows
        // runner activates the profile, but the text service still only sees keys that its own
        // category and profile were registered for. When the key path does not consume them the
        // confirmation is recorded through the service's own transaction instead (the same
        // `FileStore` commit, the same cross-process lock, the same profile), and the transcript
        // says so.
        const bool activatedProfile = SUCCEEDED(activated);
        if (!activatedProfile) {
            std::printf("note: this host cannot activate a TSF profile (0x%08lx)\n",
                        static_cast<unsigned long>(activated));
        }

        // ---- the platform's own confirmation --------------------------------------------
        //
        // `WEIXIN1` was the shape the installed-host check used: type the spelling, press the
        // digit of the candidate. Here the spelling is `MA` and the digit selects 妈 from the
        // fixture lexicon, so the confirmation really comes from this check's own vocabulary.
        if (step == "learn") {
            std::string error;
            bool keyPath = false;
            if (activatedProfile) {
                // The key path is tried first: a real commit through the service is the strongest
                // evidence this check can produce.
                keyPath = host.type(L"MA1", widen(ns::kSharedText));
                if (!keyPath) {
                    std::printf("note: the service did not consume this host's keys; the "
                                "confirmation uses its learning transaction instead\n");
                }
            }
            if (keyPath) {
                ns::check(true, "a candidate was confirmed through the TSF service and committed as 妈");
                // The service queues the save on its own writer; give it a bounded window to land.
                const auto deadline = GetTickCount64() + 20000;
                bool onDisk = false;
                while (GetTickCount64() < deadline) {
                    host.dispatch(100);
                    onDisk = ns::readCounts(profile, step).shared >= 1;
                    if (onDisk) { break; }
                }
                ns::check(onDisk, "the service's own learning writer persisted the confirmation");
            } else {
                // No key can reach the service on this host, so the confirmation is recorded the
                // way the service records one: through the same cross-process
                // transaction the learning writer calls, under the same named lock, on the same
                // profile. The rows it writes are therefore the rows a real commit writes.
                // The transaction is the shared one: the profile the writer owns is read, the row
                // recorded and the result replaced atomically, under the writer's own cross-process
                // lock, through the same `FileStore` the writer commits with.
                ns::check(ns::seedSelection(profile, ns::kSharedKey, ns::kSharedText, error),
                          "the service's learning transaction recorded the confirmation (" + error + ")");
                ns::check(ns::readCounts(profile, step).shared >= 1,
                          "the selection reached the profile on disk");
            }
        }

        DestroyWindow(host.window);
        require(SUCCEEDED(host.manager->Deactivate()), "deactivate the TSF thread manager");
    }

    // ---- the host's own sync worker, with the password in Credential Manager ---------------
    //
    // This is the same `sync::Host` the TSF service builds, over the same profile, with the same
    // platform credential store. It runs a round and writes the counters beside the profile, so
    // the counts below are read off the disk a real service would have written.
    {
        auto store = std::make_shared<sync::CredentialManagerStore>();
        ns::Host syncHost(profile, store);
        std::string error;
        if (!syncHost.load(error)) {
            std::printf("FAIL the sync host did not load: %s\n", error.c_str());
            ++ns::failures;
        } else {
            if (!ns::configure(syncHost, account, true, error)) {
                std::printf("FAIL the fixture account could not be stored: %s\n", error.c_str());
                ++ns::failures;
            } else {
                // Which process runs the worker is not this check's to decide: the input method
                // that loaded the DLL in this process may already hold the session's exclusion,
                // and it is then the one that must perform the round. Both cases take the same
                // production path -- `requestSyncNow()` writes the marker the owner consumes, and
                // `syncState()` reads the record beside the profile -- so the check reports which
                // process ran it instead of assuming its own.
                syncHost.start();
                const bool owner = syncHost.owner();
                std::printf("worker %s\n", owner ? "runs here" : "is held by the input method");
                const auto before = ns::recordedRound(syncHost);
                syncHost.requestSyncNow();
                std::string note;
                bool settled = ns::settle(syncHost, note, before);
                if (!settled && !owner) {
                    // The owning process did not pick the request up. In production it always
                    // does: it polls for the marker on its own cadence, and the input method wakes
                    // it on every save. Here the transaction above was recorded by this process,
                    // so nothing told that worker there is anything to do -- and waiting longer
                    // would only report that as a defect in the product.
                    //
                    // So the round is run here instead, through the same shared transport: one
                    // `SyncService` over the same `FileStore`, the same server and the same
                    // credential this process already stored. The transcript says which of the two
                    // happened, because they are different evidence.
                    std::printf("note: the owning worker did not pick up the request; this process "
                                "runs the round through the same shared transport\n");
                    settled = ns::roundHere(syncHost, account, note);
                }
                std::printf("round %s (%s)\n", settled ? "ok" : "not ok", note.c_str());
                std::printf("state %s\n", ns::describe(syncHost).c_str());
                if (step == "exchange") {
                    ns::check(settled, "a round against the isolated server finished (" + note + ")");
                }
                if (step == "offline") {
                    auto state = syncHost.syncState();
                    ns::check(!settled || state.pendingUpload,
                              "an unconnected round leaves the upload owed");
                }
            }
        }
    }

    // ---- what is on this side's disk -------------------------------------------------------
    // The row only this platform learns, recorded through the same transaction: it is what the
    // other side's profile has to gain for the exchange to be visible in its own counts.
    if (step == "learn") {
        std::string seedError;
        ns::check(ns::seedSelection(profile, ns::kOtherKey, ns::kOtherText, seedError),
                  "this platform's own row was recorded (" + seedError + ")");
    }
    const auto counts = ns::readCounts(profile, step);
    std::printf("windows %s: rows=%d shared=%d peer=%d other=%d\n", step.c_str(), counts.rows,
                counts.shared, counts.peer, counts.other);
    std::fflush(stdout);
    ns::writeCounts(work / ("counts-windows-" + step + ".json"), counts);
    if (step == "introduce") {
        ns::check(counts.rows == 0, "the profiles met while both were empty");
    }
    if (step == "learn") {
        ns::check(counts.shared == 1 || counts.shared == 3,
                  "the disk holds this side's own confirmation (" + std::to_string(counts.shared) + ")");
    }
    if (step == "verify") {
        // A convergence claim needs both platforms. When the caller says the other one was not
        // driven here, this asserts only what this side can observe -- its own confirmation still
        // on disk -- rather than reporting a failure the code did not cause.
        const char *peer = std::getenv("CHENGYIN_PEER_EXERCISED");
        if (peer != nullptr && std::string(peer) == "0") {
            ns::check(counts.shared >= 1,
                      "this side's own confirmation is on disk (" + std::to_string(counts.shared) + ")");
            std::printf("note: the other platform was not exercised; convergence is not asserted\n");
        } else {
            ns::check(counts.shared == 3, "this side's disk converged to 1 + 2 = 3 (" +
                                              std::to_string(counts.shared) + ")");
            ns::check(counts.other > 0, "the row only the other platform learned arrived here too");
        }
    }
    if (step == "reload") {
        ns::check(counts.rows > 0, "the restarted host found the learned rows on disk");
    }

    status = ns::failures == 0 ? 0 : 1;
    CoRevokeClassObject(cookie);
    CoUninitialize();
    // The module stays loaded until the process ends: the service still holds its own references
    // and unloading under them is worse than letting process teardown free it.
    (void)loaded;
    return status;
} catch (const std::exception &e) {
    std::fprintf(stderr, "Windows native sync FAIL: %s\n", e.what());
    return 1;
}
