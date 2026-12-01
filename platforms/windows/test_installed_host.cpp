// SPDX-License-Identifier: GPL-3.0-or-later
// Runs only in a disposable GitHub-hosted VM with the release installed.
#include "common.h"
#include <shobjidl.h>
#include <array>
#include <cstdio>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <stdexcept>

namespace {
using namespace chengyin;
void require(bool success, const char *operation) {
    if (!success) throw std::runtime_error(operation);
}
void check(HRESULT hr, const char *operation) {
    if (hr != S_OK) {
        std::fprintf(stderr, "%s HRESULT=0x%08lx\n", operation, static_cast<unsigned long>(hr));
        throw std::runtime_error(operation);
    }
}
std::string utf8(const wchar_t *text) {
    const int count = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
    if (!count) return {};
    std::string result(static_cast<size_t>(count), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text, -1, result.data(), count, nullptr, nullptr);
    result.pop_back();
    return result;
}
int verifyShortcut(const wchar_t *path, const wchar_t *expected) {
    std::error_code error;
    const auto bytes = std::filesystem::file_size(path, error);
    std::fprintf(stderr, "Startup link '%s', bytes=%llu, expected '%s'\n", utf8(path).c_str(),
                 static_cast<unsigned long long>(bytes), utf8(expected).c_str());
    require(!error, "read shortcut metadata");
    check(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED), "initialize shell link inspection");
    {
        Ptr<IShellLinkW> link;
        Ptr<IPersistFile> file;
        check(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_IShellLinkW,
                               reinterpret_cast<void **>(link.put())), "create Unicode shell link reader");
        check(query(link.get(), IID_IPersistFile, file), "obtain Unicode shortcut persistence");
        check(file->Load(path, STGM_READ | STGM_SHARE_DENY_NONE), "load existing shortcut file");
        std::array<wchar_t, 32768> target{}, args{}, expanded{};
        const HRESULT targetResult = link->GetPath(target.data(), static_cast<int>(target.size()), nullptr, 0);
        const HRESULT argsResult = link->GetArguments(args.data(), static_cast<int>(args.size()));
        std::fprintf(stderr, "IShellLinkW target='%s' hr=%08lx arguments='%s' hr=%08lx\n", utf8(target.data()).c_str(),
                     static_cast<unsigned long>(targetResult), utf8(args.data()).c_str(), static_cast<unsigned long>(argsResult));
        check(targetResult, "read shortcut target");
        check(argsResult, "read shortcut arguments");
        const auto count = ExpandEnvironmentStringsW(target.data(), expanded.data(), static_cast<DWORD>(expanded.size()));
        require(count && count <= expanded.size() && std::filesystem::equivalent(expanded.data(), expected, error) && !error,
                "startup shortcut points to the wrong file");
        require(std::wcscmp(args.data(), L"--update-dictionary") == 0, "startup shortcut contains incorrect arguments");
    }
    CoUninitialize();
    std::puts("PASS: on-disk startup shortcut targets the installed settings executable with --update-dictionary");
    return 0;
}
struct Host {
    Ptr<ITfThreadMgr> manager;
    Ptr<ITfMessagePump> pump;
    Ptr<ITfKeystrokeMgr> keys;
    Ptr<ITfInputProcessorProfileMgr> profiles;
    HWND window{};

    void dispatch(DWORD milliseconds) const {
        const auto deadline = GetTickCount64() + milliseconds;
        do {
            MSG message{};
            BOOL found = FALSE;
            for (;;) {
                check(pump->PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE, &found), "TSF message pump");
                if (!found) break;
                BOOL tested = FALSE, handled = FALSE;
                if (message.message == WM_KEYDOWN && SUCCEEDED(keys->TestKeyDown(message.wParam, message.lParam, &tested)) && tested)
                    check(keys->KeyDown(message.wParam, message.lParam, &handled), "TSF key down");
                if (message.message == WM_KEYUP && SUCCEEDED(keys->TestKeyUp(message.wParam, message.lParam, &tested)) && tested)
                    check(keys->KeyUp(message.wParam, message.lParam, &handled), "TSF key up");
                if (!handled) {
                    TranslateMessage(&message);
                    DispatchMessageW(&message);
                }
            }
            MsgWaitForMultipleObjects(0, nullptr, FALSE, 10, QS_ALLINPUT);
        } while (GetTickCount64() < deadline);
    }
    void send(HWND field, wchar_t key, bool systemInput) const {
        require(GetFocus() == field, "owned field lost focus");
        if (systemInput) {
            require(GetForegroundWindow() == window, "host lost the input desktop foreground");
            INPUT input[2]{};
            input[0].type = input[1].type = INPUT_KEYBOARD;
            input[0].ki.wVk = input[1].ki.wVk = key;
            input[1].ki.dwFlags = KEYEVENTF_KEYUP;
            require(SendInput(2, input, sizeof(INPUT)) == 2, "SendInput rejected the key pair");
        } else {
            const LPARAM scan = static_cast<LPARAM>(MapVirtualKeyW(key, MAPVK_VK_TO_VSC)) << 16;
            require(PostMessageW(field, WM_KEYDOWN, key, scan | 1) &&
                    PostMessageW(field, WM_KEYUP, key, scan | 0xc0000001), "post key to owned control");
        }
        dispatch(60);
    }
    std::string test(HWND field, const char *kind, bool systemInput, const wchar_t *keystrokes, const wchar_t *expected,
              bool cancelRemainder = false) const {
        SetFocus(field);
        dispatch(250);
        require(GetFocus() == field, "Windows did not focus the native control");
        require(SetWindowTextW(field, L"") != FALSE, "clear the owned field before typing");
        for (wchar_t key : std::wstring(keystrokes)) send(field, key, systemInput);
        if (cancelRemainder) send(field, VK_ESCAPE, systemInput);
        wchar_t text[64]{};
        const auto deadline = GetTickCount64() + 3000;
        do {
            dispatch(30);
            GetWindowTextW(field, text, static_cast<int>(std::size(text)));
            if (!std::wcscmp(text, expected)) {
                send(field, VK_ESCAPE, systemInput);
                GetWindowTextW(field, text, static_cast<int>(std::size(text)));
                require(!std::wcscmp(text, expected), "Escape cancelled an uncommitted composition");
                std::printf("PASS: %s typed %s%s and committed %s via %s\n", kind, utf8(keystrokes).c_str(),
                            cancelRemainder ? " + Escape" : "",
                            utf8(expected).c_str(), systemInput ? "SendInput" : "window queue");
                return utf8(text);
            }
        } while (GetTickCount64() < deadline);
        std::fprintf(stderr, "%s final UTF-16:", kind);
        for (const auto *at = text; *at; ++at) std::fprintf(stderr, " %04x", static_cast<unsigned>(*at));
        std::fputc('\n', stderr);
        Ptr<ITfDocumentMgr> document;
        Ptr<ITfContext> context;
        const HRESULT docResult = manager->GetFocus(document.put());
        const HRESULT ctxResult = document ? document->GetTop(context.put()) : E_POINTER;
        std::fprintf(stderr, "TSF focus document=%d hr=%08lx context=%d hr=%08lx installedDllLoaded=%d\n",
                     !!document, static_cast<unsigned long>(docResult), !!context, static_cast<unsigned long>(ctxResult),
                     GetModuleHandleW(L"chengyin_tsf.dll") != nullptr);
        throw std::runtime_error("native control did not commit the selected candidate");
    }
};
bool environmentIs(const wchar_t *name, const wchar_t *expected) {
    wchar_t value[64]{};
    const auto size = GetEnvironmentVariableW(name, value, static_cast<DWORD>(std::size(value)));
    return size && size < std::size(value) && !std::wcscmp(value, expected);
}
}
int wmain(int argc, wchar_t **argv) try {
    using namespace chengyin;
    if (argc == 4 && !std::wcscmp(argv[1], L"--verify-shortcut")) return verifyShortcut(argv[2], argv[3]);
    bool compounds = false, contextual = false, libraryTerms = false, updatedDictionary = false;
    for (int i = 2; i < argc; ++i) {
        if (std::wcscmp(argv[i], L"--compounds") == 0) compounds = true;
        else if (std::wcscmp(argv[i], L"--library-terms") == 0) libraryTerms = true;
        else if (std::wcscmp(argv[i], L"--context") == 0) contextual = true;
        else if (std::wcscmp(argv[i], L"--updated-dictionary") == 0) updatedDictionary = true;
        else throw std::runtime_error("unknown installed-host test option");
    }
    require(argc >= 2 && environmentIs(L"GITHUB_ACTIONS", L"true") && environmentIs(L"RUNNER_ENVIRONMENT", L"github-hosted"),
            "usage on a disposable GitHub-hosted runner: windows_installed_host_test.exe <installed DLL>");
    const std::filesystem::path expected(argv[1]);
    require(expected.is_absolute() && std::filesystem::is_regular_file(expected), "installed release DLL is required");
    check(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED), "COM apartment");
    {
        Host host;
        check(CoCreateInstance(CLSID_TF_ThreadMgr, nullptr, CLSCTX_INPROC_SERVER, IID_ITfThreadMgr,
                               reinterpret_cast<void **>(host.manager.put())), "create TSF thread manager");
        TfClientId client = TF_CLIENTID_NULL;
        check(host.manager->Activate(&client), "activate TSF thread manager");
        check(query(host.manager.get(), IID_ITfMessagePump, host.pump), "obtain TSF pump");
        check(query(host.manager.get(), IID_ITfKeystrokeMgr, host.keys), "obtain TSF keys");
        Ptr<ITfInputProcessorProfiles> languages;
        check(CoCreateInstance(CLSID_TF_InputProcessorProfiles, nullptr, CLSCTX_INPROC_SERVER, IID_ITfInputProcessorProfiles,
                               reinterpret_cast<void **>(languages.put())), "open registered profiles");
        check(query(languages.get(), IID_ITfInputProcessorProfileMgr, host.profiles), "obtain profile manager");
        require(LoadLibraryW(L"Msftedit.dll") != nullptr, "load Windows RichEdit");
        const auto instance = GetModuleHandleW(nullptr);
        host.window = CreateWindowExW(0, L"STATIC", L"Chengyin installed host test", WS_OVERLAPPEDWINDOW,
                                      0, 0, 460, 220, nullptr, nullptr, instance, nullptr);
        constexpr DWORD style = WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_MULTILINE;
        HWND edit = CreateWindowW(L"EDIT", L"", style, 12, 12, 390, 54, host.window, nullptr, instance, nullptr);
        HWND rich = CreateWindowW(L"RICHEDIT50W", L"", style, 12, 78, 390, 54, host.window, nullptr, instance, nullptr);
        require(host.window && edit && rich, "create real Edit and RichEdit controls");
        ShowWindow(host.window, SW_SHOWNORMAL);
        SetActiveWindow(host.window);
        SetForegroundWindow(host.window);
        SetFocus(edit);
        host.dispatch(200);
        USEROBJECTFLAGS station{};
        DWORD size = 0, session = 0;
        GetUserObjectInformationW(GetProcessWindowStation(), UOI_FLAGS, &station, sizeof(station), &size);
        ProcessIdToSessionId(GetCurrentProcessId(), &session);
        HDESK desktop = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
        const bool systemInput = (station.dwFlags & WSF_VISIBLE) && desktop && GetForegroundWindow() == host.window;
        std::printf("Session=%lu visibleStation=%d inputDesktop=%d ownedForeground=%d keyRoute=%s\n", session,
                    !!(station.dwFlags & WSF_VISIBLE), desktop != nullptr, GetForegroundWindow() == host.window,
                    systemInput ? "SendInput" : "owned window queue");
        if (desktop) CloseDesktop(desktop);
        LANGID language{};
        check(languages->GetCurrentLanguage(&language), "read current input language");
        std::printf("Initial input language=%04x; target=%04x\n", static_cast<unsigned>(language), static_cast<unsigned>(kLanguage));
        if (language != kLanguage) {
            const auto queued = host.profiles->ActivateProfile(TF_PROFILETYPE_INPUTPROCESSOR, kLanguage, kService, kProfile,
                nullptr, TF_IPPMF_FORPROCESS | TF_IPPMF_ENABLEPROFILE | TF_IPPMF_DONTCARECURRENTINPUTLANGUAGE);
            const auto changed = languages->ChangeCurrentLanguage(kLanguage);
            host.dispatch(200);
            check(languages->GetCurrentLanguage(&language), "read language after switching");
            std::printf("Activate on language switch=%08lx ChangeCurrentLanguage=%08lx resulting language=%04x\n",
                        static_cast<unsigned long>(queued), static_cast<unsigned long>(changed), static_cast<unsigned>(language));
            if (language != kLanguage) {
                // Select the installed Chinese layout for this foreground host
                // before requiring immediate activation of its specific TIP.
                std::array<HKL, 128> layouts{};
                const auto count = GetKeyboardLayoutList(static_cast<int>(layouts.size()), layouts.data());
                HKL chinese = nullptr;
                for (int i = 0; i < count; ++i)
                    if (LOWORD(reinterpret_cast<ULONG_PTR>(layouts[i])) == kLanguage) { chinese = layouts[i]; break; }
                if (!chinese) chinese = LoadKeyboardLayoutW(L"00000804", KLF_ACTIVATE);
                if (chinese) {
                    ActivateKeyboardLayout(chinese, 0);
                    SendMessageW(host.window, WM_INPUTLANGCHANGEREQUEST, 0, reinterpret_cast<LPARAM>(chinese));
                    host.dispatch(200);
                }
                std::printf("Loaded layouts=%d selected zh-CN HKL=%p active HKL=%p\n", count, static_cast<void *>(chinese),
                            static_cast<void *>(GetKeyboardLayout(0)));
            }
        }
        check(host.profiles->ActivateProfile(TF_PROFILETYPE_INPUTPROCESSOR, kLanguage, kService, kProfile, nullptr,
                                              TF_IPPMF_FORPROCESS | TF_IPPMF_ENABLEPROFILE), "activate installed keyboard profile");
        host.dispatch(400);
        TF_INPUTPROCESSORPROFILE active{};
        check(host.profiles->GetActiveProfile(GUID_TFCAT_TIP_KEYBOARD, &active), "read active keyboard profile");
        std::printf("Active input language=%04x CLSID.Data1=%08lx profile.Data1=%08lx\n", static_cast<unsigned>(active.langid),
                    active.clsid.Data1, active.guidProfile.Data1);
        require(active.langid == kLanguage && active.clsid == kService && active.guidProfile == kProfile,
                "wrong installed profile active");
        const bool syncFixture = environmentIs(L"CHENGYIN_INSTALLED_SYNC", L"1");
        if (syncFixture) {
            require(systemInput, "installed sync test requires foreground SendInput");
            wchar_t directory[MAX_PATH]{};
            const auto length = GetEnvironmentVariableW(L"CHENGYIN_SYNC_STAGE", directory, MAX_PATH);
            require(length && length < MAX_PATH, "missing sync fixture directory");
            const std::filesystem::path stage(directory);
            std::ofstream(stage / "ready").put('1');
            if (environmentIs(L"CHENGYIN_SYNC_LEARN", L"1")) {
                const auto text = host.test(edit, "Edit", true, L"WEIXIN1", L"微信");
                std::ofstream(stage / "committed", std::ios::binary) << text;
            }
            if (environmentIs(L"CHENGYIN_SYNC_INTERLEAVE", L"1")) {
                const auto waitUntil = GetTickCount64() + 45000;
                while (!std::filesystem::exists(stage / "select") && GetTickCount64() < waitUntil)
                    host.dispatch(20);
                require(std::filesystem::exists(stage / "select"), "no peer merge in flight");
                const auto text = host.test(edit, "Edit", true, L"NI1", L"你");
                std::ofstream(stage / "committed", std::ios::binary) << text;
            }
            const auto deadline = GetTickCount64() + 75000;
            while (!std::filesystem::exists(stage / "observed") && GetTickCount64() < deadline)
                host.dispatch(50);
            require(std::filesystem::exists(stage / "observed"), "missing disk and server evidence");
        } else {
            host.test(edit, "Edit", systemInput, L"WEIXIN1", L"微信");
        }
        std::array<wchar_t, 32768> modulePath{};
        HMODULE loaded = GetModuleHandleW(L"chengyin_tsf.dll");
        require(loaded && GetModuleFileNameW(loaded, modulePath.data(), static_cast<DWORD>(modulePath.size())) &&
                std::filesystem::equivalent(expected, modulePath.data()), "active host did not load the installed DLL");
        if (!syncFixture) host.test(rich, "RichEdit", systemInput, L"WEIXIN1", L"微信");
        if (updatedDictionary) {
            host.test(edit, "Edit", systemInput, L"TOUPING1", L"投屏");
            host.test(rich, "RichEdit", systemInput, L"TOUPING1", L"投屏");
            host.test(edit, "Edit", systemInput, L"LANJINGBEN1", L"蓝鲸本");
        }
        if (compounds) {
            host.test(edit, "Edit", systemInput, L"GENGGAISHOUHUODIZHI2", L"更改", true);
            host.test(rich, "RichEdit", systemInput, L"GENGGAISHOUHUODIZHI21", L"更改收货地址");
        }
        if (contextual) {
            host.test(edit, "Edit", systemInput, L"DANDUQINGXI1", L"单独清洗");
        }
        if (libraryTerms) {
            host.test(edit, "Edit", systemInput, L"HUANSHURIQI2", L"还书", true);
            host.test(rich, "RichEdit", systemInput, L"HUANSHURIQI21", L"还书日期");
        }
        DestroyWindow(host.window);
        check(host.profiles->DeactivateProfile(TF_PROFILETYPE_INPUTPROCESSOR, kLanguage, kService, kProfile, nullptr,
                                                TF_IPPMF_FORPROCESS), "deactivate installed profile");
        check(host.manager->Deactivate(), "deactivate TSF manager");
    }
    CoUninitialize();
    return 0;
} catch (const std::exception &e) {
    std::fprintf(stderr, "Installed Windows host FAIL: %s\n", e.what());
    return 1;
}
