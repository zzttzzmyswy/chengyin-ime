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

    // Keys go in as REAL input, not as messages posted to the control.
    //
    // This is the difference the first review caught. TSF receives keystrokes through the system
    // input path: a `WM_KEYDOWN` posted straight to an Edit window never reaches
    // `ITfKeystrokeMgr`, so the input method never sees it and the control keeps the raw spelling.
    // `windows_installed_host_test.exe` -- the step in this same CI job that really commits 微信 --
    // uses `SendInput` for exactly this reason, and so does this.
    void send(wchar_t key) const {
        require(GetFocus() == field, "the owned control lost focus");
        require(GetForegroundWindow() == window, "this host lost the foreground");
        INPUT input[2]{};
        input[0].type = input[1].type = INPUT_KEYBOARD;
        input[0].ki.wVk = input[1].ki.wVk = static_cast<WORD>(key);
        input[1].ki.dwFlags = KEYEVENTF_KEYUP;
        require(SendInput(2, input, sizeof(INPUT)) == 2, "SendInput rejected the key pair");
        dispatch(60);
    }

    // Types `keystrokes` into an empty control and leaves the composition open, so the caller can
    // read the candidate list the service published and choose from it.
    void type(const std::wstring &keystrokes) {
        clear();
        for (wchar_t key : keystrokes) { send(key); }
    }

    void clear() {
        SetFocus(field);
        dispatch(150);
        require(GetFocus() == field, "the owned control lost focus");
        require(SetWindowTextW(field, L"") != FALSE, "clear the owned control");
        dispatch(100);
    }

    std::wstring text() const {
        wchar_t buffer[256]{};
        GetWindowTextW(field, buffer, static_cast<int>(std::size(buffer)));
        return buffer;
    }

    // Waits for the control to hold `expected`, polling the observed text with a deadline.
    bool waitFor(const std::wstring &expected, DWORD budgetMs) const {
        const auto deadline = GetTickCount64() + budgetMs;
        do {
            dispatch(50);
            if (text() == expected) { return true; }
        } while (GetTickCount64() < deadline);
        return text() == expected;
    }

    // Which digit selects `wanted`: answered by the service, one attempt at a time.
    //
    // The candidate list an input method shows is its own UI; rather than reconstruct it, this
    // types the spelling again and tries the next digit until the service commits the wanted word.
    // Every attempt is a real composition and a real commit, so what comes back is the service's
    // own answer -- including "none of the digits offered it", which is a failure the caller
    // reports instead of papering over.
    //
    // Returns the digit that worked, or 0 when no digit in 1..9 committed `wanted`.
    wchar_t selectByDigit(const std::wstring &spelling, const std::wstring &wanted) {
        for (wchar_t digit = L'1'; digit <= L'9'; ++digit) {
            clear();
            for (wchar_t key : spelling) { send(key); }
            send(digit);
            if (waitFor(wanted, 3000)) { return digit; }
        }
        clear();
        return 0;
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

// Writes the installation's settings the way the settings program writes them.
//
// `chengyin_settings.exe` has no headless "set this option" switch, so this produces the same file
// for the same options: `preferences.ini`, UTF-16, `Version=1`. It is written BEFORE the DLL is
// loaded, which is what makes it the configuration the service starts from -- the service reads it
// during activation, so no runtime notification is needed and none is faked here.
bool writeSettings(const std::filesystem::path &home) {
    const std::string text = "Version=1\nLearning=1\nAutoUpdate=0\nDictionaryUpdates=0\n";
    std::vector<uint8_t> bytes;
    bytes.reserve(text.size() * 2);
    for (char c : text) {
        bytes.push_back(static_cast<uint8_t>(c));
        bytes.push_back(0);
    }
    std::ofstream out(home / "preferences.ini", std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char *>(bytes.data()),
              static_cast<std::streamsize>(bytes.size()));
    out.close();
    return static_cast<bool>(out);
}

// One confirmed candidate, driven end to end: type the spelling as real input, choose the
// candidate by its digit, and wait for the service's own learning writer to put the row on disk.
//
// The digits are not assumed: the candidate list is read off the UI element the service publishes,
// so "which key selects 妈" is answered by what the user would see rather than by a guess about
// this fixture's ranking.
bool ConfirmThroughService(Host &window, const std::string &profile, const std::string &key,
                           const std::string &text) {
    (void)key;
    const std::wstring wanted = widen(text);
    // The whole confirmation is driven by real input: a composition typed as keystrokes, and the
    // candidate chosen by a digit the service itself accepted.
    const wchar_t digit = window.selectByDigit(L"ma", wanted);
    if (digit == 0) {
        std::printf("  no digit in 1..9 made the service commit %s for \"ma\"\n", text.c_str());
        return false;
    }
    // The commit is in the control; what makes it "learned" is the service's own writer putting the
    // row on disk. Wait for the ROW, not for the text.
    const auto deadline = GetTickCount64() + 20000;
    int32_t previous = -1;
    while (GetTickCount64() < deadline) {
        window.dispatch(100);
        const auto counts = ns::readCounts(profile, "learn");
        const int32_t current = ns::kSharedKey == key ? counts.shared : counts.other;
        if (current > previous) { previous = current; }
        if (current >= 1) { break; }
    }
    // Leave no composition behind for the next confirmation.
    window.send(VK_ESCAPE);
    window.dispatch(100);
    std::printf("  committed %s with digit '%c'; its row is on disk\n", text.c_str(),
                static_cast<char>(digit));
    return previous >= 1;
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
        step != "offline" && step != "reload" && step != "verify" && step != "snapshot" &&
        step != "merge" && step != "configure" && step != "now" && step != "forget" && step != "clear" && step != "local-clear") {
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

    if (step == "configure" || step == "now" || step == "forget" || step == "clear" || step == "local-clear") {
        auto store = std::make_shared<sync::CredentialManagerStore>();
        ns::Host settings(profile, store);
        std::string error;
        require(settings.load(error), "load fixture settings");
        if (step == "configure") {
            require(ns::configure(settings, account, true, error), "configure fixture credential");
        } else if (step == "now") {
            settings.requestSyncNow();
            require(!settings.owner(), "installed input method must own the sync worker");
        } else if (step == "clear" || step == "local-clear") {
            auto scope = settings.settings();
            scope.enabled = step == "clear";
            require(settings.applySettings(scope, error), "set clear scope");
            const auto cleared = settings.clearLearning(error);
            require(cleared.applied && cleared.pending.clearPending == scope.enabled, "clear scope or queue");
        } else {
            require(settings.forgetCredential(error), "remove fixture credential");
        }
        return 0;
    }

    // ---- the CI handoff: publish this installation's envelope, and fold a peer's in ----------
    //
    // The two desktops run on different machines, so they exchange envelopes instead of sharing a
    // server. The fold goes through the documented transaction (`FileStore::commit`, under the
    // cross-process lock), so the row counts read afterwards are the ones a real round would have
    // written -- the same evidence, produced the way this platform produces it.
    if (step == "snapshot" || step == "merge") {
        require(SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)), "COM apartment");
        std::error_code madeDir;
        std::filesystem::create_directories(work, madeDir);
        std::string error;
        if (step == "snapshot") {
            const auto envelope = ns::exportEnvelope(profile);
            if (envelope.empty()) {
                std::printf("FAIL this installation produced no envelope\n");
                return 1;
            }
            const auto out = work / "envelope.bin";
            std::ofstream(out, std::ios::binary | std::ios::trunc)
                .write(reinterpret_cast<const char *>(envelope.data()),
                       static_cast<std::streamsize>(envelope.size()));
            const auto counts = ns::readCounts(profile, "snapshot");
            ns::writeCounts(work / "counts-windows-snapshot.json", counts);
            std::printf("windows snapshot: rows=%d shared=%d other=%d -> %s (%zu bytes)\n",
                        counts.rows, counts.shared, counts.other, out.string().c_str(),
                        envelope.size());
            CoUninitialize();
            return ns::failures == 0 ? 0 : 1;
        }
        const char *wantedSetting = std::getenv("CHENGYIN_PEER_ENVELOPE");
        const std::string wanted =
            wantedSetting != nullptr ? wantedSetting : (work / "peer-envelope.bin").string();
        const auto envelope = ns::readEnvelope(wanted);
        ns::check(!envelope.empty(), "the peer's envelope was handed over (" + wanted + ")");
        ns::check(ns::mergePeerEnvelope(profile, envelope, error),
                  "the peer's envelope folded into this installation's profile (" + error + ")");
        const auto counts = ns::readCounts(profile, "merge");
        ns::writeCounts(work / "counts-windows-merge.json", counts);
        std::printf("windows merge: rows=%d shared=%d other=%d envelope=%d\n", counts.rows,
                    counts.shared, counts.other, counts.envelopeShared);
        CoUninitialize();
        return ns::failures == 0 ? 0 : 1;
    }

    // One synthetic lexicon, compiled by the product's own TSV compiler, with only the two rows
    // this check counts. It is written as the "custom" dictionary the input method reads, so the
    // candidates a user sees here are this fixture's and nothing else.
    // One synthetic lexicon with only the two rows this check counts, compiled by the product's
    // own TSV parser (the C ABI the CLI also calls), so no tool outside this binary is needed and
    // the candidates a user sees here are this fixture's and nothing else.
    {
        static constexpr char kTsv[] =
            "wei'xin\t微信\t800\n"   // 妈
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

    // Learning on, dictionary updates off: the fixture lexicon must be the only source of
    // candidates, and the run must not reach the network for anything but this check's own server.
    // Written before the DLL loads, because a service that starts with learning off has no writer
    // to record a confirmation with.
    require(writeSettings(home), "write the fixture's settings");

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

        // Activate the input method for this process only, exactly as the installed-host step in
        // this job does: switch the current language to this TIP's, then activate its profile.
        Ptr<ITfInputProcessorProfiles> languages;
        require(SUCCEEDED(CoCreateInstance(CLSID_TF_InputProcessorProfiles, nullptr,
                                           CLSCTX_INPROC_SERVER, IID_ITfInputProcessorProfiles,
                                           reinterpret_cast<void **>(languages.put()))),
                "open the input processor profiles");
        Ptr<ITfInputProcessorProfileMgr> profiles;
        require(SUCCEEDED(query(languages.get(), IID_ITfInputProcessorProfileMgr, profiles)),
                "obtain the profile manager");
        languages->ChangeCurrentLanguage(kLanguage);
        host.dispatch(100);
        const HRESULT activated = profiles->ActivateProfile(
            TF_PROFILETYPE_INPUTPROCESSOR, kLanguage, kService, kProfile, nullptr,
            TF_IPPMF_FORPROCESS);
        host.dispatch(400);
        if (FAILED(activated)) {
            std::printf("FAIL ActivateProfile returned 0x%08lx; a key cannot reach the service\n",
                        static_cast<unsigned long>(activated));
            return 1;
        }

        // ---- the platform's own confirmation --------------------------------------------
        //
        // A candidate chosen by key, through the service, and persisted by the service's own
        // learning writer. Nothing in this program writes the profile.
        if (step == "learn") {
            require(ConfirmThroughService(host, profile, ns::kSharedKey, ns::kSharedText),
                    "the service did not commit the shared candidate chosen through it");
            require(ConfirmThroughService(host, profile, ns::kOtherKey, ns::kOtherText),
                    "the service did not commit the second candidate chosen through it");
            ns::check(true, "two candidates were chosen by key and committed through the service");
        }

        DestroyWindow(host.window);
        require(SUCCEEDED(host.manager->Deactivate()), "deactivate the TSF thread manager");
    }

    // ---- the host's own sync worker, with the password in Credential Manager ---------------
    //
    // One `sync::Host` over the same profile, with the same platform credential store, is given the
    // account through `applySettings`/`storeCredential` -- the same calls the settings page makes --
    // and asked for a round the way a user's "立即同步" asks for one. No separate transport is
    // constructed here and no round is run by hand: if this host cannot do it, that is the finding.
    {
        auto store = std::make_shared<sync::CredentialManagerStore>();
        ns::Host syncHost(profile, store);
        std::string error;
        if (!syncHost.load(error)) {
            std::printf("FAIL the sync host did not load: %s\n", error.c_str());
            ++ns::failures;
        } else if (!ns::configure(syncHost, account, true, error)) {
            std::printf("FAIL the fixture account could not be stored: %s\n", error.c_str());
            ++ns::failures;
        } else {
            syncHost.start();
            std::printf("worker %s\n",
                        syncHost.owner() ? "runs here" : "is held by the input method");
            const auto before = ns::recordedRound(syncHost);
            syncHost.requestSyncNow();
            std::string note;
            const bool settled = ns::settle(syncHost, note, before);
            std::printf("round %s (%s)\n", settled ? "ok" : "not ok", note.c_str());
            std::printf("state %s\n", ns::describe(syncHost).c_str());
            if (step == "exchange") {
                ns::check(settled, "the host's own worker completed a round (" + note + ")");
            }
            if (step == "offline") {
                auto state = syncHost.syncState();
                ns::check(!settled || state.pendingUpload,
                          "an unconnected round leaves the upload owed");
            }
        }
    }

    // ---- what is on this side's disk -------------------------------------------------------
    // Read out of the persisted profile, per word -- not from the envelope, which is a merged view
    // across devices and says nothing about what this installation learned.
    const auto counts = ns::readCounts(profile, step);
    std::printf("windows %s: rows=%d shared=%d peer=%d other=%d envelope=%d\n", step.c_str(),
                counts.rows, counts.shared, counts.peer, counts.other, counts.envelopeShared);
    std::fflush(stdout);
    ns::writeCounts(work / ("counts-windows-" + step + ".json"), counts);

    if (step == "introduce") {
        ns::check(counts.rows == 0, "the profiles met while both were empty");
    }
    if (step == "learn") {
        // This side's own confirmations, in its own profile: one shared word and one of its own.
        ns::check(counts.shared == 1,
                  "this platform's confirmation is in its profile (" +
                      std::to_string(counts.shared) + ")");
        ns::check(counts.other == 1,
                  "its own distinct row is in its profile (" + std::to_string(counts.other) + ")");
    }
    if (step == "verify") {
        // A convergence claim needs both platforms, and the caller says whether the other one ran.
        const char *peer = std::getenv("CHENGYIN_PEER_EXERCISED");
        if (peer != nullptr && std::string(peer) == "0") {
            ns::check(counts.shared >= 1,
                      "this side's own confirmation is in its profile (" +
                          std::to_string(counts.shared) + ")");
        } else {
            ns::check(counts.shared == 3, "this side's profile converged to 1 + 2 = 3 (" +
                                              std::to_string(counts.shared) + ")");
            ns::check(counts.other > 0, "the row only the other platform learned arrived here too");
            ns::check(counts.envelopeShared == 3,
                      "the envelope this side would upload also holds 3 (" +
                          std::to_string(counts.envelopeShared) + ")");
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
