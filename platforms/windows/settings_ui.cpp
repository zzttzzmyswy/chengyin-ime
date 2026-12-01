// SPDX-License-Identifier: GPL-3.0-or-later
#include "common.h"
#include "settings.h"
#include "preferences.h"
#include "update.h"
#include "official_dictionary.h"
#include "theme_art.h"
#include "sync_host.h"
#include "credential_manager.h"
#include <commdlg.h>
#include <commctrl.h>
#include <shellapi.h>
#include <imm.h>
#include <inputscope.h>
#include <richedit.h>
#include <algorithm>
#include <atomic>
#include <cwchar>
#include <functional>
#include <memory>
#include <sstream>
#include <thread>
#include <vector>
namespace chengyin {
// How many settings pages this build has. The UI regression sizes its page sweep from this rather
// than from a literal, so adding a page cannot leave it silently testing one fewer than the window
// offers.
extern const size_t kSettingsPageCount = 9;
namespace {
constexpr UINT kImported = WM_APP + 31;
constexpr UINT kUpdateReady = WM_APP + 32, kUpdateDownloaded = WM_APP + 33;
constexpr UINT kDictionaryUpdated = WM_APP + 56;
constexpr UINT kSyncCredentialRead = WM_APP + 58;
constexpr UINT kDictionaryInspected = WM_APP + 57;
constexpr UINT_PTR kInspectDictionaryTimer = 1;
constexpr int kSave = 100, kDefaults = 101;
const wchar_t *kNames[] {L"输入", L"候选", L"主题", L"词库", L"学习", L"输入测试", L"关于", L"模糊音", L"同步"};
struct Control {
    HWND window;
    int x, y, width, height;
};
// The page-building helpers `buildPage` defines as lambdas. The sync page is a member method so
// its state lives with the rest of the settings, but its controls have to be laid out by those
// same helpers; passing them in is what keeps one geometry and one scrolling model.
struct PageHelpers {
    std::function<void(const wchar_t *)> begin;
    std::function<void()> end;
    std::function<void(const wchar_t *)> paragraph;
    std::function<void(int, const wchar_t *, bool)> checkbox;
    // A plain label at a given position, so the sync page can put its field captions where it
    // wants them rather than at the fixed indent `paragraph` uses.
    std::function<void(const wchar_t *, int, int, int, int)> label;
};

class Settings {
  public:
    Settings(HINSTANCE instance, int page): instance_(instance),
        draft_(loadPreferences(userFile(L"preferences.ini"))), page_(page) {}
    ~Settings() {
        if (import_.joinable())
            import_.join();
        if (updateWorker_.joinable())
            updateWorker_.join();
        if (statusWorker_.joinable())
            statusWorker_.join();
        if (credentialWorker_.joinable()) credentialWorker_.join();
        releaseFonts();
        if (surface_)
            DeleteObject(surface_);
        if (background_)
            DeleteObject(background_);
    }
    HWND window_ = nullptr, pane_ = nullptr;
    LRESULT message(HWND, UINT, WPARAM, LPARAM, bool);
  private:
    int scaled(int n)const {
        return MulDiv(n, static_cast<int>(dpi_), 96);
    }
    void fonts();
    void releaseFonts();
    void buildPage();
    void layout();
    void scroll(int);
    HWND control(const wchar_t *, const wchar_t *, DWORD, int, int, int, int, int, bool = false);
    void label(const wchar_t *, int, int, int, int, bool = false);
    HWND combo(int, int, int, int, const std::vector<std::wstring> &, int);
    void check(int, const wchar_t *, int, bool);
    void command(int, int);
    void collect(int);
    void paint(HWND, bool);
    bool chooseFile(std::wstring &, bool, const wchar_t *);
    void importDictionary(bool);
    void finishImport(bool);
    void notify(const std::wstring &, bool = false);
    std::wstring diagnostics();
    void copyDiagnostics();
    void testFields(int &);
    void checkUpdate(bool download = false);
    void updateDictionary(bool rollback);
    void inspectDictionary();
    void saveDraftSkin(const Skin &);
    void stageSkin(const Skin &);
    Skin editableSkin() const;
    std::vector<std::wstring> skinFiles_;
    HINSTANCE instance_;
    Preferences draft_;
    HFONT body_ = nullptr, sample_ = nullptr;
    HBRUSH surface_ = nullptr, background_ = nullptr;
    Palette colors_{};
    UINT dpi_ = 96;
    int page_ = 0, scroll_ = 0, horizontal_ = 0, totalHeight_ = 0, paneWidth_ = 700;
    bool dirty_ = false, closing_ = false;
    std::wstring notification_ = L"修改后点击“应用”，已打开的应用会自动接收新设置。";
    std::vector<Control> controls_, testControls_;
    std::thread import_;
    std::thread updateWorker_;
    std::thread statusWorker_;
    OfficialDictionaryProbe statusProbe_;
    OfficialDictionaryStatus pendingStatus_;
    std::wstring statusLabel_;
    bool canRollback_ = false;
    unsigned statusGeneration_ = 0;
    ULONGLONG nextStatusCheck_ = 0;
    ReleaseUpdate release_;
    ReleaseUpdate pendingRelease_;
    std::wstring updateMessage_ = L"尚未检查更新。", updatePath_;
    std::wstring dictionaryMessage_, pendingDictionaryMessage_;
    bool updating_ = false;
    std::vector<DictionaryEntry> dictionaries_;
    std::atomic<bool> importing_{false};
    // ---- multi-device sync (stage 2, MYS-3170) ----
    // The host owns the settings file, the installation identity and the session-wide worker
    // election; this page only edits a draft and hands it over on Apply. It is created on first
    // use, so opening the settings window never touches the network or the credential store.
    std::unique_ptr<sync::Host> syncHost_;
    std::thread credentialWorker_;
    sync::Settings credentialScope_{};
    HWND credentialLabel_ = nullptr, assessmentLabel_ = nullptr;
    void inspectSyncCredential();
    void showSyncCredential();
    sync::Settings syncDraft_{};
    // The three non-secret field values, kept so a page rebuild (a tab switch, a DPI change) does
    // not lose what was typed. The password is deliberately absent: it lives only in its own
    // control, is handed to the credential store once, and is never kept here.
    std::wstring syncServer_, syncDirectory_, syncAccount_;
    std::wstring syncMessage_;
    bool syncMessageError_ = false;
    void ensureSyncHost();
    // Reads the three non-secret fields from their controls into the draft. Called before any
    // action that acts on what the user typed, so a value typed but not applied is not lost.
    void readSyncFields();
    void buildSyncPage(int &y, const PageHelpers &);
    bool applySyncSettings();
    void saveSyncCredential();
    void forgetSyncCredential();
    void syncNow();
    void setSyncMessage(const std::wstring &, bool error = false);
};
void Settings::releaseFonts() {
    if (body_)
        DeleteObject(body_);
    if (sample_)
        DeleteObject(sample_);
    body_ = sample_ = nullptr;
}
void Settings::fonts() {
    // The settings dialog follows native Windows colors. The theme option only
    // changes the candidate window, so common controls stay visually consistent.
    const HFONT oldBody = body_, oldSample = sample_;
    HFONT body = createUIFont(14, dpi_);
    HFONT sample = createUIFont(draft_.fontSize, dpi_, draft_.font);
    if (!body || !sample) {
        if (body) DeleteObject(body);
        if (sample) DeleteObject(sample);
        return;
    }
    body_ = body;
    sample_ = sample;
    // All HWNDs must stop referring to the old HFONT before DeleteObject.
    // Native themes can defer their next paint until the pointer hovers a control.
    if (window_)
        EnumChildWindows(window_, [](HWND child, LPARAM target) -> BOOL {
            auto *self = reinterpret_cast<Settings *>(target);
            SendMessageW(child, WM_SETFONT, reinterpret_cast<WPARAM>(GetDlgCtrlID(child) == 308 ? self->sample_ : self->body_), TRUE);
            return TRUE;
        }, reinterpret_cast<LPARAM>(this));
    if (oldBody) DeleteObject(oldBody);
    if (oldSample) DeleteObject(oldSample);
    colors_ = {GetSysColor(COLOR_BTNFACE), GetSysColor(COLOR_BTNFACE), GetSysColor(COLOR_BTNTEXT), GetSysColor(COLOR_GRAYTEXT), GetSysColor(COLOR_3DSHADOW), GetSysColor(COLOR_HIGHLIGHT), GetSysColor(COLOR_HIGHLIGHT), GetSysColor(COLOR_HIGHLIGHTTEXT)};
    if (surface_)
        DeleteObject(surface_);
    if (background_)
        DeleteObject(background_);
    surface_ = CreateSolidBrush(colors_.surface);
    background_ = CreateSolidBrush(colors_.background);
    for (auto &c : testControls_)
        SendMessageW(c.window, WM_SETFONT, reinterpret_cast<WPARAM>(body_), FALSE);
}
HWND Settings::control(const wchar_t *kind, const wchar_t *text, DWORD style, int id, int x, int y, int width,
                       int height, bool muted) {
    DWORD extra = (!std::wcscmp(kind, L"EDIT") || !std::wcscmp(kind, L"RICHEDIT50W")) ? WS_EX_CLIENTEDGE : 0;
    HWND hwnd = CreateWindowExW(extra, kind, text, WS_CHILD | WS_VISIBLE | style, scaled(x), scaled(y - scroll_),
                                scaled(width), scaled(height), pane_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), instance_, nullptr);
    SendMessageW(hwnd, WM_SETFONT, reinterpret_cast<WPARAM>(body_), FALSE);
    if (muted)
        SetPropW(hwnd, L"Chengyin.Muted", reinterpret_cast<HANDLE>(1));
    controls_.push_back({hwnd, x, y, width, height});
    return hwnd;
}
void Settings::label(const wchar_t *text, int x, int y, int width, int height, bool muted) {
    control(L"STATIC", text, SS_LEFT | SS_NOPREFIX, 0, x, y, width, height, muted);
}
HWND Settings::combo(int id, int x, int y, int width, const std::vector<std::wstring> &choices,
                     int selected) {
    HWND hwnd = control(L"COMBOBOX", L"", WS_TABSTOP | CBS_DROPDOWNLIST | WS_VSCROLL, id, x, y, width, 220);
    for (auto &text : choices)
        SendMessageW(hwnd, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(text.c_str()));
    SendMessageW(hwnd, CB_SETCURSEL, selected, 0);
    return hwnd;
}
void Settings::check(int id, const wchar_t *text, int y, bool selected) {
    HWND hwnd = control(L"BUTTON", text, WS_TABSTOP | BS_AUTOCHECKBOX | BS_MULTILINE, id, 20, y, paneWidth_ - 48,
                        28);
    SendMessageW(hwnd, BM_SETCHECK, selected ? BST_CHECKED : BST_UNCHECKED, 0);
}
void Settings::testFields(int &y) {
    const wchar_t *texts[] {L"普通编辑框", L"RichEdit 编辑框", L"密码框（不显示候选，不参与学习）"};
    if (testControls_.empty()) {
        for (int i = 0; i < 3; ++i) {
            HWND label = CreateWindowW(L"STATIC", texts[i], WS_CHILD | SS_NOPREFIX, 0, 0, 0, 0, pane_, nullptr, instance_,
                                       nullptr);
            testControls_.push_back({label, 20, 0, 0, 24});
            DWORD style = WS_CHILD | WS_TABSTOP | (i == 2 ? ES_PASSWORD | ES_AUTOHSCROLL : ES_MULTILINE | ES_AUTOVSCROLL |
                                                   WS_VSCROLL);
            HWND field = CreateWindowExW(WS_EX_CLIENTEDGE, i == 1 ? L"RICHEDIT50W" : L"EDIT", L"", style, 0, 0, 0, 0,
                                         pane_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(701 + i)), instance_, nullptr);
            if (!field && i == 1)
                field = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"", style, 0, 0, 0, 0, pane_,
                                        reinterpret_cast<HMENU>(702), instance_, nullptr);
            testControls_.push_back({field, 20, 0, 0, i == 2 ? 30 : 130});
            if (i == 1)
                SendMessageW(field, EM_SETEDITSTYLE, SES_USECTF, SES_USECTF);
            ImmAssociateContextEx(field, nullptr, IACE_DEFAULT);
            if (i == 2) {
                HMODULE library = LoadLibraryW(L"msctf.dll");
                using Scope = HRESULT(WINAPI *)(HWND, InputScope);
                auto scope = procedureAddress<Scope>(library, "SetInputScope");
                if (scope)
                    scope(field, IS_PASSWORD);
                if (library)
                    FreeLibrary(library);
            }
        }
    }
    for (int i = 0; i < 3; ++i) {
        auto &label = testControls_[i * 2], &field = testControls_[i * 2 + 1];
        label.y = y;
        label.width = paneWidth_ - 48;
        y += 26;
        field.y = y;
        field.width = paneWidth_ - 48;
        y += field.height + 16;
        for (auto *c : {
                    &label, &field
                }) {
            SendMessageW(c->window, WM_SETFONT, reinterpret_cast<WPARAM>(body_), FALSE);
            SetWindowPos(c->window, nullptr, scaled(c->x), scaled(c->y - scroll_), scaled(c->width), scaled(c->height),
                         SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        }
    }
}
// ---------------------------------------------------------------- multi-device sync

namespace {
// The page's own fixed strings. Anything derived from a round is built from counters and
// `webdav::errorName` only, so no URL, account, spelling or text ever reaches a control.
std::wstring widenUtf8(const std::string &text) {
    if (text.empty()) return {};
    const int needed = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (needed <= 0) return {};
    std::wstring out(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), needed);
    return out;
}
std::string narrowUtf8(const std::wstring &text) {
    if (text.empty()) return {};
    const int needed = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0,
                                           nullptr, nullptr);
    if (needed <= 0) return {};
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), needed, nullptr, nullptr);
    return out;
}
// The condition word the page shows for a finished round.
const wchar_t *conditionText(sync::Condition condition) {
    switch (condition) {
    case sync::Condition::Unconfigured: return L"未启用";
    case sync::Condition::Ready: return L"已配置，等待同步";
    case sync::Condition::Syncing: return L"正在同步…";
    case sync::Condition::Synced: return L"已同步";
    case sync::Condition::Pending: return L"离线，待续传（本机学习照常）";
    case sync::Condition::CredentialProblem: return L"凭据不可用";
    case sync::Condition::ConfigurationProblem: return L"同步配置有误";
    case sync::Condition::StorageProblem: return L"本地学习文件无法读写";
    }
    return L"未知状态";
}
} // namespace

void Settings::ensureSyncHost() {
#ifdef CHENGYIN_ISOLATED_UI_TEST
    // The UI regression drives every page of this window in a fixture whose only job is geometry:
    // it never saves, never stores a credential and never syncs. Building the sync host there would
    // put a file lock, a settings file and a worker election into a process that must not have any,
    // so the page is laid out from defaults instead.
    return;
#endif
    if (syncHost_) return;
    // Beside the wall-clock profile the rest of this page already reads, so one directory
    // describes one installation. Construction performs no I/O; `load` is what reads the files.
    syncHost_ = std::make_unique<sync::Host>(narrowUtf8(userFile(L"learning.profile")),
                                             std::make_shared<sync::CredentialManagerStore>());
    std::string error;
    if (!syncHost_->load(error)) {
        setSyncMessage(widenUtf8(error), true);
    }
    // The settings window can be the process that runs the worker, so it publishes a merged
    // profile the same way the input method does: advancing the configuration generation is what
    // every running application's watcher polls, so a sync started from here reaches them too.
    syncHost_->setMergeObserver([] { notifyConfiguration(); });
    // The sync worker only runs where learning does: with the learning switch off there is nothing
    // for it to merge, and an installation that deliberately records nothing must not have a
    // background writer either. Storing a credential or pressing "立即同步" still works, so a user
    // can set sync up before turning learning on.
    if (syncHost_->settings().enabled && draft_.learning) { syncHost_->start(); }
    const auto &settings = syncHost_->settings();
    syncDraft_ = settings;
    syncServer_ = widenUtf8(settings.serverUrl);
    syncDirectory_ = widenUtf8(settings.directory);
    syncAccount_ = widenUtf8(settings.account);
}

// A settings-only process can inspect the store without owning the sync worker.
void Settings::inspectSyncCredential() {
    if (!syncHost_->settings().configured()) {
        showSyncCredential();
        return;
    }
    if (credentialWorker_.joinable()) return;
    auto *host = syncHost_.get();
    const HWND window = window_;
    credentialScope_ = host->settings();
    try {
        credentialWorker_ = std::thread([host, window] {
            host->refreshCredential();
            PostMessageW(window, kSyncCredentialRead, 0, 0);
        });
    } catch (const std::system_error &) {
        SetWindowTextW(credentialLabel_, L"无法启动凭据检查。");
        SetWindowTextW(assessmentLabel_, L"请重新打开同步页。");
    }
}

void Settings::showSyncCredential() {
    const auto assessment = syncHost_->assessment();
    SetWindowTextW(credentialLabel_, widenUtf8(syncHost_->credentialState().headline()).c_str());
    SetWindowTextW(assessmentLabel_, (std::wstring(L"当前状态：") + conditionText(assessment.condition) +
                   L"。" + widenUtf8(assessment.headline)).c_str());
}

void Settings::setSyncMessage(const std::wstring &text, bool error) {
    syncMessage_ = text;
    syncMessageError_ = error;
}

void Settings::buildSyncPage(int &y, const PageHelpers &page) {
    ensureSyncHost();
    auto *host = syncHost_.get();
#ifdef CHENGYIN_ISOLATED_UI_TEST
    // Geometry only: the same controls from the saved defaults, with no host behind them. Every
    // action below is a no-op here, which is what keeps this fixture from touching any real file.
    page.begin(L"多设备同步（WebDAV）");
    page.paragraph(L"开启后，本机学习记录会与其他设备通过你的 WebDAV 服务双向合并：各设备的确认计数相加，"
              L"清除操作同步生效，断网期间照常在本机学习，恢复后自动续传。默认关闭，关闭时学习只保存在本机。");
    page.checkbox(901, L"通过 WebDAV 在多设备之间同步学习记录", false);
    page.paragraph(L"密码保存在 Windows 凭据管理器，不写入配置文件、日志或命令行；服务地址只接受 HTTPS。");
    page.label(L"服务根：", 20, y, 100, 24);
    control(L"EDIT", L"", WS_TABSTOP | ES_AUTOHSCROLL, 902, 130, y, paneWidth_ - 158, 28);
    y += 36;
    page.label(L"目录：", 20, y, 100, 24);
    control(L"EDIT", L"chengyin/v1", WS_TABSTOP | ES_AUTOHSCROLL, 903, 130, y, paneWidth_ - 158, 28);
    y += 36;
    page.label(L"账户：", 20, y, 100, 24);
    control(L"EDIT", L"", WS_TABSTOP | ES_AUTOHSCROLL, 904, 130, y, paneWidth_ - 158, 28);
    y += 36;
    page.label(L"密码：", 20, y, 100, 24);
    control(L"EDIT", L"", WS_TABSTOP | ES_PASSWORD | ES_AUTOHSCROLL, 905, 130, y, paneWidth_ - 158, 28);
    y += 36;
    page.paragraph(L"账户名与密码可用应用专用密码。保存后凭据立即写入系统凭据库；密码框不会回显或保留已保存的值，"
              L"留空并点“保存凭据”不会清除已保存的密码。");
    const int actions = (paneWidth_ - 68) / 3;
    control(L"BUTTON", L"保存凭据", WS_TABSTOP | BS_PUSHBUTTON, 906, 20, y, actions, 30);
    control(L"BUTTON", L"删除凭据", WS_TABSTOP | BS_PUSHBUTTON, 907, 30 + actions, y, actions, 30);
    control(L"BUTTON", L"立即同步", WS_TABSTOP | BS_PUSHBUTTON, 908, 40 + 2 * actions, y, actions, 30);
    y += 40;
    page.paragraph(L"尚未保存凭据。");
    page.paragraph(L"当前状态：未启用。未启用同步。学习只保存在本机。");
    page.end();
    page.begin(L"清除学习记录");
    page.paragraph(L"与“学习”页的“清除学习数据”是同一个操作：同步关闭时只清本机；同步开启时同一次操作也会清除"
              L"该同步档案中已同步的学习记录，其他设备收到后同样生效。断网时本机立即清除，重连后补传；"
              L"清除后可以重新学习。");
    control(L"BUTTON", L"清除学习记录", WS_TABSTOP | BS_PUSHBUTTON, 909, 20, y, 160, 30);
    y += 40;
    page.paragraph(L"词库、设置与备份文件不受影响。建议先到“学习”页备份。");
    page.end();
    return;
#endif
    page.begin(L"多设备同步（WebDAV）");
    page.paragraph(L"开启后，本机学习记录会与其他设备通过你的 WebDAV 服务双向合并：各设备的确认计数相加，"
              L"清除操作同步生效，断网期间照常在本机学习，恢复后自动续传。默认关闭，关闭时学习只保存在本机。");
    page.checkbox(901, L"通过 WebDAV 在多设备之间同步学习记录", host->settings().enabled);
    page.paragraph(L"密码保存在 Windows 凭据管理器，不写入配置文件、日志或命令行；服务地址只接受 HTTPS。");
    page.label(L"服务根：", 20, y, 100, 24);
    control(L"EDIT", syncServer_.c_str(), WS_TABSTOP | ES_AUTOHSCROLL, 902, 130, y, paneWidth_ - 158, 28);
    y += 36;
    page.label(L"目录：", 20, y, 100, 24);
    control(L"EDIT", syncDirectory_.c_str(), WS_TABSTOP | ES_AUTOHSCROLL, 903, 130, y, paneWidth_ - 158, 28);
    y += 36;
    page.label(L"账户：", 20, y, 100, 24);
    control(L"EDIT", syncAccount_.c_str(), WS_TABSTOP | ES_AUTOHSCROLL, 904, 130, y, paneWidth_ - 158, 28);
    y += 36;
    page.label(L"密码：", 20, y, 100, 24);
    control(L"EDIT", L"", WS_TABSTOP | ES_PASSWORD | ES_AUTOHSCROLL, 905, 130, y, paneWidth_ - 158, 28);
    y += 36;
    page.paragraph(L"账户名与密码可用应用专用密码。保存后凭据立即写入系统凭据库；密码框不会回显或保留已保存的值，"
              L"留空并点“保存凭据”不会清除已保存的密码。");
    int width = (paneWidth_ - 68) / 3;
    control(L"BUTTON", L"保存凭据", WS_TABSTOP | BS_PUSHBUTTON, 906, 20, y, width, 30);
    control(L"BUTTON", L"删除凭据", WS_TABSTOP | BS_PUSHBUTTON, 907, 30 + width, y, width, 30);
    control(L"BUTTON", L"立即同步", WS_TABSTOP | BS_PUSHBUTTON, 908, 40 + 2 * width, y, width, 30);
    y += 40;
    page.paragraph(L"正在检查系统凭据库。");
    credentialLabel_ = controls_.back().window;
    page.paragraph(L"当前状态：正在读取同步设置。");
    assessmentLabel_ = controls_.back().window;
    inspectSyncCredential();
    // The last round is the profile's, not this process's: the TSF service usually owns the worker
    // while this window asks, so the answer comes from the record that owner leaves beside the
    // profile. Without that, a configured and working installation would read "no round yet" here
    // for as long as the input method was the one syncing.
    const auto state = host->syncState();
    if (state.configured && state.ran) {
        std::wstring line = L"上一轮：";
        line += widenUtf8(state.round.error);
        line += state.round.converged ? L"，已收敛" : L"，未收敛";
        line += L"；上传" + std::wstring(state.round.uploaded ? L"完成" : L"未完成");
        line += L"；对端 " + std::to_wstring(state.round.peersMerged) + L"/" +
                std::to_wstring(state.round.peersListed);
        line += L" 合并，变更 " + std::to_wstring(state.round.rowsMerged) + L" 行";
        if (state.round.completedClear) line += L"；同步清除已补齐";
        page.paragraph(line.c_str());
        if (state.pendingClear) {
            page.paragraph(L"本轮结果：清除待续传（重连后补齐该同步档案已同步的记录）。");
        } else if (state.pendingUpload && state.offline) {
            page.paragraph(L"本轮结果：断网待传（本机学习照常，重连后自动补传）。");
        } else if (!state.pendingUpload && state.synced) {
            page.paragraph(L"本轮结果：已同步。");
        }
    } else if (state.configured && state.enabled) {
        page.paragraph(L"上一轮：已启用，尚未运行。");
    }
    if (!syncMessage_.empty()) page.paragraph(syncMessage_.c_str());
    page.end();
    page.begin(L"清除学习记录");
    page.paragraph(L"与“学习”页的“清除学习数据”是同一个操作：同步关闭时只清本机；同步开启时同一次操作也会清除"
              L"该同步档案中已同步的学习记录，其他设备收到后同样生效。断网时本机立即清除，重连后补传；"
              L"清除后可以重新学习。");
    control(L"BUTTON", L"清除学习记录", WS_TABSTOP | BS_PUSHBUTTON, 909, 20, y, 160, 30);
    y += 40;
    page.paragraph(L"词库、设置与备份文件不受影响。建议先到“学习”页备份。");
    page.end();
}

void Settings::readSyncFields() {
    auto read = [this](int id, std::wstring &target) {
        HWND field = GetDlgItem(pane_, id);
        if (!field) return;
        const int length = GetWindowTextLengthW(field);
        target.resize(static_cast<size_t>(std::max(0, length)));
        if (length > 0) GetWindowTextW(field, target.data(), length + 1);
    };
    read(902, syncServer_);
    read(903, syncDirectory_);
    read(904, syncAccount_);
}

bool Settings::applySyncSettings() {
    ensureSyncHost();
    if (!syncHost_) return false;
    sync::Settings next = syncDraft_;
    next.serverUrl = narrowUtf8(syncServer_);
    next.directory = narrowUtf8(syncDirectory_);
    next.account = narrowUtf8(syncAccount_);
    std::string error;
    if (!syncHost_->applySettings(next, error)) {
        setSyncMessage(L"无法保存同步设置：" + widenUtf8(error), true);
        return false;
    }
    syncDraft_ = next;
    setSyncMessage(L"同步设置已保存。");
    return true;
}

void Settings::saveSyncCredential() {
    ensureSyncHost();
    if (!syncHost_) return;
    auto account = narrowUtf8(syncAccount_);
    if (account.empty()) {
        setSyncMessage(L"请先填写账户名再保存凭据。", true);
        return;
    }
    // Nothing is read from the password field until the account is known: an empty box with no
    // account is a missing account, not a request to keep or erase anything. Once it is known the
    // field is read once, handed over and wiped here and inside the host, so nothing keeps it --
    // not this object, not the settings file, not a log line.
    std::wstring password;
    if (HWND field = GetDlgItem(pane_, 905)) {
        const int length = GetWindowTextLengthW(field);
        password.resize(static_cast<size_t>(std::max(0, length)));
        if (length > 0) GetWindowTextW(field, password.data(), length + 1);
        SetWindowTextW(field, L"");
    }
    if (password.empty()) {
        setSyncMessage(L"密码为空：已保存的凭据保持不变。");
        std::fill(password.begin(), password.end(), L'\0');
        return;
    }
    // The password is also handed over when it was typed before the account was saved: the user
    // should not have to retype it because they filled the fields in a different order.
    std::string secret = narrowUtf8(password);
    std::fill(password.begin(), password.end(), L'\0');
    std::string error;
    // The credential belongs to the whole relationship the fields describe -- server, directory
    // and account -- so those are saved first and the secret is stored against exactly them. That
    // is what keeps a password typed for one server from being offered to another that happens to
    // use the same account name.
    sync::Settings scope = syncDraft_;
    scope.account = account;
    scope.serverUrl = narrowUtf8(syncServer_);
    scope.directory = narrowUtf8(syncDirectory_);
    if (!syncHost_->applySettings(scope, error)) {
        std::fill(secret.begin(), secret.end(), '\0');
        setSyncMessage(L"凭据保存失败：同步设置无法保存（" + widenUtf8(error) + L"）", true);
        return;
    }
    syncDraft_ = scope;
    const bool ok = syncHost_->storeCredential(scope, secret, error);
    // `secret` is wiped by the host; clear anything the conversion left behind too.
    std::fill(secret.begin(), secret.end(), '\0');
    if (!ok) {
        setSyncMessage(L"凭据保存失败：" + widenUtf8(error), true);
        return;
    }
    setSyncMessage(L"凭据已保存到 Windows 凭据管理器。");
}

void Settings::forgetSyncCredential() {
    ensureSyncHost();
    if (!syncHost_) return;
    std::string error;
    if (!syncHost_->forgetCredential(error)) {
        setSyncMessage(L"删除凭据失败：" + widenUtf8(error), true);
        return;
    }
    setSyncMessage(L"已删除保存的凭据；服务地址与账户保留。");
}

void Settings::syncNow() {
    ensureSyncHost();
    if (!syncHost_) return;
    // Applying the fields first is what makes "立即同步" mean "sync what I just typed". A refused
    // configuration is reported and no round is asked for: syncing with the previous settings after
    // the user just changed the address would be the wrong thing to do silently.
    if (!applySyncSettings()) { return; }
    syncHost_->request();
    setSyncMessage(syncHost_->owner() ? L"已请求同步；进度见下方状态。"
                                      : L"另一个应用正在作为同步主进程运行；本机学习已保存，稍后自动同步。");
}

void Settings::buildPage() {
    SendMessageW(pane_, WM_SETREDRAW, FALSE, 0);
    for (auto &c : controls_)
        DestroyWindow(c.window);
    controls_.clear();
    for (auto &c : testControls_)
        ShowWindow(c.window, SW_HIDE);
    int y = 12;
    size_t group = 0;
    auto begin = [&](const wchar_t *text) {
        group = controls_.size();
        control(L"BUTTON", text, BS_GROUPBOX | WS_CLIPSIBLINGS, 0, 8, y, paneWidth_ - 24, 30);
        y += 28;
    };
    auto end = [&] {auto &c = controls_[group]; c.height = y - c.y + 10; SetWindowPos(c.window, HWND_BOTTOM, scaled(c.x), scaled(c.y - scroll_), scaled(c.width), scaled(c.height), SWP_NOACTIVATE); y += 26;};
    auto paragraph = [&](const wchar_t *text) {
        RECT measured{0, 0, scaled(paneWidth_ - 48), 0};
        HDC dc = GetDC(pane_);
        auto old = SelectObject(dc, body_);
        DrawTextW(dc, text, -1, &measured, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX);
        SelectObject(dc, old);
        ReleaseDC(pane_, dc);
        int height = std::max(20, MulDiv(measured.bottom, 96, static_cast<int>(dpi_)) + 6);
        label(text, 20, y, paneWidth_ - 48, height);
        y += height + 8;
    };
    auto checkbox = [&](int id, const wchar_t *text, bool value) {
        check(id, text, y, value);
        y += 34;
    };
    auto buttons = [&](int a, const wchar_t *ta, int b, const wchar_t *tb, int c, const wchar_t *tc) {
        int width = (paneWidth_ - 68) / 3;
        control(L"BUTTON", ta, WS_TABSTOP | BS_PUSHBUTTON, a, 20, y, width, 30);
        control(L"BUTTON", tb, WS_TABSTOP | BS_PUSHBUTTON, b, 30 + width, y, width, 30);
        control(L"BUTTON", tc, WS_TABSTOP | BS_PUSHBUTTON, c, 40 + 2 * width, y, width, 30);
        y += 40;
    };
    const PageHelpers helpers{begin, end, paragraph, checkbox,
                              [this](const wchar_t *text, int x, int y, int width, int height) {
                                  label(text, x, y, width, height);
                              }};
    switch (page_) {
    case 8: {
        buildSyncPage(y, helpers);
        break;
    }
    case 7: {
        begin(L"模糊音（双向匹配）");
        paragraph(L"整词和单字分别匹配、排序。各自优先显示准确历史（最多两项）、准确候选，再显示模糊历史（最多两项）、模糊候选。整词不混入前缀单字。各项默认关闭。");
        const wchar_t *pairs[]{L"zh ↔ z",L"ch ↔ c",L"sh ↔ s",L"n ↔ l",L"f ↔ h",L"l ↔ r",L"an ↔ ang",L"en ↔ eng",L"in ↔ ing",L"ian ↔ iang",L"uan ↔ uang"};
        for (int i=0;i<11;++i) checkbox(801+i,pairs[i],(draft_.matchingOptions&(1u<<i))!=0);
        end();
        begin(L"常见键盘失误");
        paragraph(L"以下是四类通用纠错规则，适用于词库中的拼音，不限于所列示例。");
        const wchar_t *errors[]{L"相邻字母按反（示例：zhnag → zhang）",L"漏按一个字母（示例：png → ping）",L"QWERTY 相邻键误按（示例：hso → hao）",L"重复按键（示例：shii → shi）"};
        for (int i=0;i<4;++i) checkbox(820+i,errors[i],(draft_.matchingOptions&(1u<<(16+i)))!=0);
        paragraph(L"键盘纠错用于至少三个输入字母；每音节最多一次，每个词最多两次。交换只限相邻字母；改动较少的真实词优先。开启候选拼音时，标准读音按字母加粗修正位置。空格提交原始输入。应用后从下一段输入生效。");
        end();
        break;
    }
    case 0:
        begin(L"输入模式");
        checkbox(202, L"启动输入服务时默认使用英文", draft_.defaultEnglish);
        checkbox(205, L"切换中/英文时在光标附近显示提示", draft_.modeHint);
        paragraph(
            L"修改默认模式不会改变当前的中英文状态。可随时用左 Shift 或 Ctrl+Space 切换。");
        label(L"Shift 切换键：", 20, y, 160, 24);
        combo(201, 180, y, 260, {L"不使用 Shift", L"左 Shift", L"左右 Shift"}, draft_.shiftSwitch);
        y += 36;
        paragraph(L"单独轻按 Shift 才切换；Shift+字母、组合键和长按不切换。");
        end();
        begin(L"标点与联想");
        checkbox(204, L"中文模式使用中文标点", draft_.chinesePunctuation);
        paragraph(
            L"中文模式输入 ，。？！ 和成对引号；英文模式保留英文标点。拼音中的 ' 仍用来分隔音节。");
        checkbox(203, L"提交中文后显示联想词", draft_.associations);
        paragraph(L"Tab 或鼠标选择联想词；空格、数字和 Enter 继续交给应用。");
        end();
        begin(L"输入操作");
        paragraph(
            L"空格提交原始拼音；数字或鼠标选词。PgUp/PgDn 或 -/= 翻页。\n左右键、Home、End 编辑拼音；Esc 取消。Shift 组合键直接输入大写和特殊字符。\n输入 xi'an 可明确选择“西安”。");
        end();
        break;
    case 1: {
        begin(L"字体与候选数量");
        paragraph((L"候选字体：" + draft_.font).c_str());
        control(L"BUTTON", L"选择字体…", WS_TABSTOP | BS_PUSHBUTTON, 301, 20, y, 130, 30);
        label(L"字号：", 170, y + 4, 60, 24);
        std::vector<std::wstring> sizes;
        for (int n = 12; n <= 32; ++n)
            sizes.push_back(std::to_wstring(n));
        combo(302, 240, y, 90, sizes, draft_.fontSize - 12);
        y += 40;
        label(L"每页候选数：", 20, y, 150, 24);
        combo(200, 180, y, 160, {L"5 个", L"7 个", L"9 个"}, (draft_.pageSize - 5) / 2);
        y += 36;
        end();
        begin(L"排列与显示");
        label(L"排列：", 20, y, 100, 24);
        combo(304, 130, y, 250, {L"纵向列表", L"横向排列，自动换行"}, draft_.layout);
        y += 36;
        label(L"间距：", 20, y, 100, 24);
        combo(305, 130, y, 250, {L"紧凑", L"标准"}, draft_.density);
        y += 36;
        checkbox(306, L"显示拼音音节分隔符，如 ni'hao", draft_.separators);
        checkbox(307, L"显示候选框拼音（默认关闭）", draft_.candidatePinyin);
        paragraph(L"关闭时隐藏候选框内的拼音，包括模糊音和纠错读音。开启后，纵向拼音放在右侧，横向放在下方，匹配位置按字母加粗。可直接编辑临时拼音时仍隐藏普通候选的重复拼音。应用后立即同步候选外观。");
        end();
        begin(L"字体预览");
        std::wstring text;
        if (draft_.layout)
            text += L"1. 你好    2. 拟好    3. 你号";
        else
            text += L"1. 你好\r\n2. 拟好\r\n3. 你号";
        int height = (draft_.fontSize + 8) * (draft_.layout ? 2 : 4) + 8;
        HWND preview = control(L"STATIC", text.c_str(), SS_LEFT | SS_NOPREFIX | WS_BORDER, 308, 20, y,
                               paneWidth_ - 48, height);
        SendMessageW(preview, WM_SETFONT, reinterpret_cast<WPARAM>(sample_), FALSE);
        y += height + 8;
        end();
        break;
    }
    case 2: {
        begin(L"候选主题");
        label(L"主题：", 20, y + 4, 100, 24);
        std::vector<std::wstring> names{L"Windows 系统（自动亮 / 暗）",L"白",L"黑",L"青瓷 · 雨后",L"夜航 · 星图",L"Q 版大肥鱼"};
        skinFiles_.clear();
        int selected=draft_.theme<3 ? draft_.theme : draft_.theme<=12 ? draft_.theme-7 : 0;
        WIN32_FIND_DATAW data{};
        const auto root=userFile(L"",false);
        HANDLE search=root.empty()?INVALID_HANDLE_VALUE:FindFirstFileW((root+L"skin-*.cyskin").c_str(),&data);
        if(search!=INVALID_HANDLE_VALUE) {
            do {
                if(data.dwFileAttributes&FILE_ATTRIBUTE_DIRECTORY) continue;
                if(skinFiles_.size()>=64) break;
                const auto name=skinName(root+data.cFileName); if(name.empty()) continue;
                if(draft_.theme==13 && draft_.skinFile==data.cFileName) selected=static_cast<int>(names.size());
                names.push_back(L"自定义 · "+name);skinFiles_.emplace_back(data.cFileName);
            } while(FindNextFileW(search,&data));
            FindClose(search);
        }
        if(draft_.theme==13 && draft_.skinFile.empty() && draft_.skin) {
            selected=static_cast<int>(names.size());names.push_back(L"未保存 · "+draft_.skin->name);skinFiles_.push_back(L"");
        }
        combo(303, 130, y, 380, names, selected);
        y += 40;
        paragraph(L"青瓷的枝叶、夜航的星图、深蓝来信的鲸鱼娘，均有独立装饰和选中样式。装饰避让文字；系统高对比度优先。鲸鱼娘参考 TreapGoGo 社区设定，非官方形象。");
        control(L"BUTTON",L"导入皮肤…",WS_TABSTOP,310,20,y,115,30);
        control(L"BUTTON",L"导出皮肤…",WS_TABSTOP,311,145,y,115,30);
        control(L"BUTTON",L"移除自定义",WS_TABSTOP,312,270,y,115,30);
        y+=40;
        check(316,L"显示皮肤装饰（关闭可进一步缩小候选框）",y,draft_.skinDecorations);y+=32;
        paragraph(L"支持单文件 .cyskin：配色、圆角、间距、装饰及 PNG 插画。导入后点击“应用”；可多次导入收藏皮肤。导出文件可用文本编辑器调整，再导入预览。");
        end();
        begin(L"主题预览");
        control(L"STATIC", L"", SS_OWNERDRAW, 309, 20, y, paneWidth_ - 48, std::max(130, (draft_.fontSize + 18) * 3 + 12));
        y += std::max(130, (draft_.fontSize + 18) * 3 + 12) + 10;
        end();
        begin(L"自定义配色");
        paragraph(L"以当前皮肤为基础另存新皮肤。文字对比度不足时会拒绝保存，避免候选难以阅读。");
        control(L"BUTTON",L"面板底色…",WS_TABSTOP,313,20,y,115,30);
        control(L"BUTTON",L"候选文字…",WS_TABSTOP,314,145,y,115,30);
        control(L"BUTTON",L"选中底色…",WS_TABSTOP,315,270,y,115,30);
        control(L"BUTTON",L"更换插画…",WS_TABSTOP,317,395,y,115,30);
        y+=40;
        const auto edited=draft_.skin ? draft_.skin : builtinSkin(draft_.theme);
        label(L"圆角 / 留白：",20,y+4,110,24);
        const int radii[]{0,4,8,12,16,24},padding[]{3,4,6,8,10,12};
        auto metric=[&](int id,int x,int width,const int *values,int current,std::vector<std::wstring> labels) {
            int index=0;while(index<6 && values[index]!=current) ++index;
            if(index==6) labels.push_back(L"自定义 "+std::to_wstring(current));
            combo(id,x,y,width,labels,index);
        };
        metric(318,140,150,radii,edited?edited->radius:12,{L"直角",L"小圆角 4",L"圆角 8",L"圆角 12",L"圆角 16",L"圆角 24"});
        metric(319,305,130,padding,edited?edited->padding:6,{L"紧凑 3",L"留白 4",L"留白 6",L"留白 8",L"留白 10",L"留白 12"});
        y+=36;label(L"装饰纹样：",20,y+4,110,24);
        combo(320,140,y,295,{L"无纹样",L"青瓷枝叶",L"夜航星图",L"海浪"},edited?edited->ornament:0);
        y+=40;end();
        break;
    }
    case 3: {
        begin(L"当前词库");
        paragraph(L"基础词库收录日常用语和专业词汇，来源包括 Rime、jieba、THUOCL、phrase-pinyin-data 和澄音维护的现代生活词。最新词库版本及更新选项见「关于」页。");
        paragraph(L"内置词库始终保留。每个导入文件为一个独立条目，可以手动启用、停用或删除。删除条目不会删除原始文件或学习数据。");
        end();
        begin(L"自定义词库列表");
        HWND list = control(L"LISTBOX", L"", WS_TABSTOP | WS_BORDER | WS_VSCROLL | WS_HSCROLL | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT,
                            405, 20, y, paneWidth_ - 48, 160);
        if (readDictionaryLibrary(customDictionaryPath(false), dictionaries_)) {
            int extent = 0;
            HDC dc = GetDC(list); auto old = SelectObject(dc, body_);
            for (const auto &entry : dictionaries_) {
                std::wstring text = (entry.enabled ? L"[启用]  " : L"[停用]  ") + entry.name;
                SendMessageW(list, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(text.c_str()));
                SIZE size{}; GetTextExtentPoint32W(dc, text.c_str(), static_cast<int>(text.size()), &size);
                extent = std::max(extent, static_cast<int>(size.cx) + scaled(16));
            }
            SelectObject(dc, old); ReleaseDC(list, dc);
            SendMessageW(list, LB_SETHORIZONTALEXTENT, extent, 0);
            if (!dictionaries_.empty()) SendMessageW(list, LB_SETCURSEL, 0, 0);
        } else {
            dictionaries_.clear();
            paragraph(L"现有自定义词库损坏或无法读取。请备份数据目录中的 dictionary.custom 后修复；原文件保留。");
        }
        y += 172;
        paragraph(
            L"支持搜狗 SCEL、UTF-8 / UTF-16 / GBK 文本、TSV 和本项目二进制词库。最多管理 64 个文件，总容量 64 MiB。");
        buttons(401, L"添加词库…", 406, L"启用 / 停用", 407, L"删除所选");
        for (int id : {401,406,407}) EnableWindow(GetDlgItem(pane_, id), !importing_);
        paragraph(
            L"导入后自动同步到已打开的应用；正在输入的拼音使用原词库完成。无效文件或保存失败会保留原词库。");
        end();
        break;
    }
    case 4: {
        begin(L"选词学习");
        checkbox(501, L"根据选词习惯排序", draft_.learning);
        paragraph(
            L"成功提交中文后记录拼写、选词、频次与顺序。整词、单字独立排序，准确和模糊历史各最多两项，数据只保存在本机。\n词库确认的词可立即学习；未知组合需选中三次才优先显示，近期低命中历史会取消优先。\n密码和私密输入不参与学习；关闭此项会停止记录和个性化排序。");
        end();
        begin(L"学习数据");
        auto *profile = loadProfile(userFile(L"learning.profile"));
        paragraph(profile ? (L"已保存 " + std::to_wstring(chengyin_profile_count(profile)) +
                             L" 项选词偏好，最多 8,192 项。").c_str() :
                  L"学习文件无法读取。可以导入有效备份或清除数据。");
        if (profile)
            chengyin_profile_free(profile);
        buttons(502, L"备份…", 503, L"导入备份…", 504, L"清除学习数据");
        paragraph(L"各输入会话使用 4–16 项动态查询缓存，按复用情况调整，数据变化后自动失效。\n命中率按成功选词计算：历史词参与当前拼音匹配算一次机会，选中它才算命中。旧统计每 256 次选词衰减一半；至少 16 次机会且命中率不超过 10% 的未选中记录会遗忘，容量满时优先淘汰近期命中率低的记录。");
        paragraph(L"旧备份可导入，命中统计随新版备份保存。清除或导入后自动同步；词库、设置与学习数据在升级和卸载后保留。");
        end();
        break;
    }
    case 5:
        begin(L"测试输入");
        paragraph(
            L"用 Win+Space 选择澄音，在下面输入 nihao、xi'an 或整句。左 Shift 切换中英文。\n本页不会保存测试内容；密码框应只输入英文且不显示候选。");
        testFields(y);
        end();
        break;
    case 6:
        begin(L"澄音输入法");
        paragraph(
            L"版本：" CHENGYIN_VERSION L" · Windows x64\n本机离线输入；采用共享 Rust 核心与 Windows TSF。");
        paragraph(
            L"代码开源协议：GPL-3.0-or-later · Copyright (C) 2026 Myswy IM contributors\n本程序是自由软件，按 GNU 通用公共许可证第 3 版或更高版本发布；按现状提供，不附带任何担保。完整协议文本见安装目录的 LICENSE。词库及运行库有各自许可，随安装包提供。");
        buttons(605, L"开源协议", 606, L"仓库链接", 607, L"发行说明");
        end();
        begin(L"自动更新");
        checkbox(608, L"打开设置时自动检查更新", draft_.autoUpdate);
        paragraph(L"仅访问本项目 GitHub Releases，不上传输入或学习数据。发现更新后，点击下载并更新；校验 SHA-256 后启动安装器。未发布安装包时可查看本版发行说明。");
        paragraph(updateMessage_.c_str());
        control(L"BUTTON", L"检查更新", WS_TABSTOP | BS_PUSHBUTTON, 609, 20, y, 150, 30);
        control(L"BUTTON", L"下载并更新", WS_TABSTOP | BS_PUSHBUTTON, 610, 190, y, 150, 30);
        EnableWindow(GetDlgItem(pane_, 609), !updating_);
        EnableWindow(GetDlgItem(pane_, 610), !updating_ && release_.available);
        y += 40;
        end();
        begin(L"官方基础词库");
        {
            inspectDictionary();
            paragraph(statusLabel_.empty() ? L"正在检查本机可加载的基础词库…" : statusLabel_.c_str());
            checkbox(611, L"登录 Windows 时自动更新官方词库", draft_.dictionaryUpdates);
            if (!dictionaryMessage_.empty()) paragraph(dictionaryMessage_.c_str());
            control(L"BUTTON", L"检查并更新词库", WS_TABSTOP | BS_PUSHBUTTON, 612, 20, y, 150, 30);
            control(L"BUTTON", L"回退词库", WS_TABSTOP | BS_PUSHBUTTON, 613, 190, y, 150, 30);
            EnableWindow(GetDlgItem(pane_, 612), !updating_);
            EnableWindow(GetDlgItem(pane_, 613), !updating_ && canRollback_);
            y += 40;
        }
        end();
        begin(L"诊断与数据目录");
        paragraph(
            L"诊断信息包含版本、架构、字体、配置和注册路径，不包含输入正文或候选词。");
        control(L"BUTTON", L"复制诊断信息", WS_TABSTOP | BS_PUSHBUTTON, 603, 20, y, 160, 30);
        control(L"BUTTON", L"打开数据目录", WS_TABSTOP | BS_PUSHBUTTON, 604, 200, y, 160, 30);
        y += 40;
        end();
        begin(L"传统输入框");
        checkbox(601, L"候选无法定位时尝试系统光标和当前输入视图", draft_.caretFallback);
        paragraph(
            L"本版本提供 x64 输入服务。32 位应用及 ARM64 需要对应架构版本。实际 Windows 11 任务栏与应用兼容性须分别验证。");
        end();
        break;
    }
    totalHeight_ = y;
    RECT rect{};
    GetClientRect(pane_, &rect);
    int visible = MulDiv(rect.bottom, 96, static_cast<int>(dpi_));
    scroll_ = std::min(scroll_, std::max(0, totalHeight_ - visible));
    SCROLLINFO info{sizeof(info), SIF_RANGE | SIF_PAGE | SIF_POS, 0, totalHeight_ - 1, static_cast<UINT>(visible), scroll_, 0};
    SetScrollInfo(pane_, SB_VERT, &info, TRUE);
    const int viewportWidth = MulDiv(rect.right, 96, static_cast<int>(dpi_));
    horizontal_ = std::min(horizontal_, std::max(0, paneWidth_ - viewportWidth));
    SCROLLINFO horizontal{sizeof(horizontal), SIF_RANGE | SIF_PAGE | SIF_POS, 0, paneWidth_ - 1, static_cast<UINT>(viewportWidth), horizontal_, 0};
    SetScrollInfo(pane_, SB_HORZ, &horizontal, TRUE);
    scroll(scroll_);
    SendMessageW(pane_, WM_SETREDRAW, TRUE, 0);
    RedrawWindow(pane_, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN);
    SendMessageW(GetDlgItem(window_, 102), WM_SETTEXT, 0, reinterpret_cast<LPARAM>(notification_.c_str()));
}
void Settings::layout() {
    RECT client{};
    GetClientRect(window_, &client);
    int width = MulDiv(client.right, 96, static_cast<int>(dpi_)), height = MulDiv(client.bottom, 96,
                static_cast<int>(dpi_));
    HWND tabs = GetDlgItem(window_, 10);
    SetWindowPos(tabs, nullptr, scaled(10), scaled(10), scaled(width - 20), scaled(height - 90),
                 SWP_NOZORDER | SWP_NOACTIVATE);
    RECT inner{};
    GetClientRect(tabs, &inner);
    SendMessageW(tabs, TCM_ADJUSTRECT, FALSE, reinterpret_cast<LPARAM>(&inner));
    MapWindowPoints(tabs, window_, reinterpret_cast<POINT *>(&inner), 2);
    inner.left += scaled(8);
    inner.top += scaled(4);
    inner.right -= scaled(8);
    inner.bottom -= scaled(4);
    paneWidth_ = std::max(560, MulDiv(inner.right - inner.left, 96, static_cast<int>(dpi_)));
    SetWindowPos(pane_, HWND_TOP, inner.left, inner.top, inner.right - inner.left, inner.bottom - inner.top,
                 SWP_NOACTIVATE);
    for (int id : {
                10, 100, 101, 102, 103
            })
        SendMessageW(GetDlgItem(window_, id), WM_SETFONT, reinterpret_cast<WPARAM>(body_), FALSE);
    SetWindowPos(GetDlgItem(window_, 102), nullptr, scaled(12), scaled(height - 74), scaled(width - 24),
                 scaled(32), SWP_NOZORDER | SWP_NOACTIVATE);
    SetWindowPos(GetDlgItem(window_, kDefaults), nullptr, scaled(12), scaled(height - 36), scaled(130),
                 scaled(28), SWP_NOZORDER | SWP_NOACTIVATE);
    SetWindowPos(GetDlgItem(window_, kSave), nullptr, scaled(width - 218), scaled(height - 36), scaled(96),
                 scaled(28), SWP_NOZORDER | SWP_NOACTIVATE);
    SetWindowPos(GetDlgItem(window_, 103), nullptr, scaled(width - 110), scaled(height - 36), scaled(96),
                 scaled(28), SWP_NOZORDER | SWP_NOACTIVATE);
    buildPage();
}
void Settings::scroll(int position) {
    RECT rect{};
    GetClientRect(pane_, &rect);
    int visible = MulDiv(rect.bottom, 96, static_cast<int>(dpi_));
    scroll_ = std::clamp(position, 0, std::max(0, totalHeight_ - visible));
    for (auto &c : controls_)
        SetWindowPos(c.window, nullptr, scaled(c.x - horizontal_), scaled(c.y - scroll_), scaled(c.width), scaled(c.height),
                     SWP_NOZORDER | SWP_NOACTIVATE);
    if (page_ == 5)
        for (auto &c : testControls_)
            SetWindowPos(c.window, nullptr, scaled(c.x - horizontal_), scaled(c.y - scroll_), scaled(c.width), scaled(c.height),
                         SWP_NOZORDER | SWP_NOACTIVATE);
    SetScrollPos(pane_, SB_VERT, scroll_, TRUE);
    InvalidateRect(pane_, nullptr, FALSE);
}
void Settings::notify(const std::wstring &text, bool error) {
    notification_ = text;
    SendMessageW(GetDlgItem(window_, 102), WM_SETTEXT, 0, reinterpret_cast<LPARAM>(text.c_str()));
    if (error)
        MessageBoxW(window_, text.c_str(), L"澄音", MB_OK | MB_ICONERROR);
}
bool Settings::chooseFile(std::wstring &path, bool save, const wchar_t *filter) {
    wchar_t file[32768] {};
    OPENFILENAMEW dialog{};
    dialog.lStructSize = sizeof(dialog);
    dialog.hwndOwner = window_;
    dialog.lpstrFilter = filter;
    dialog.lpstrFile = file;
    dialog.nMaxFile = static_cast<DWORD>(std::size(file));
    dialog.Flags = OFN_EXPLORER | OFN_NOCHANGEDIR | OFN_PATHMUSTEXIST | (save ? OFN_OVERWRITEPROMPT :
                   OFN_FILEMUSTEXIST);
    dialog.lpstrDefExt = save ? (std::wcsstr(filter,L"皮肤") ? L"cyskin" : L"chengyinuser") : nullptr;
    if (!(save ? GetSaveFileNameW(&dialog) : GetOpenFileNameW(&dialog)))
        return false;
    path = file;
    return true;
}
void Settings::collect(int id) {
    auto choice = [&](int controlId) {
        return static_cast<int>(SendMessageW(GetDlgItem(pane_, controlId), CB_GETCURSEL, 0, 0));
    };
    auto checked = [&](int controlId) {
        return SendMessageW(GetDlgItem(pane_, controlId), BM_GETCHECK, 0, 0) == BST_CHECKED;
    };
    if ((id>=801 && id<=811) || (id>=820 && id<=823)) {
        const uint32_t bit=1u<<(id<820?id-801:id-820+16);
        if (checked(id)) draft_.matchingOptions|=bit; else draft_.matchingOptions&=~bit;
        dirty_=true; notify(L"有未保存的更改。点击“应用”后从下一段输入生效。"); return;
    }
    switch (id) {
    case 200:
        draft_.pageSize = 5 + choice(id) * 2;
        break;
    case 201:
        draft_.shiftSwitch = choice(id);
        break;
    case 202:
        draft_.defaultEnglish = checked(id);
        break;
    case 205:
        draft_.modeHint = checked(id);
        break;
    case 204:
        draft_.chinesePunctuation = checked(id);
        break;
    case 203:
        draft_.associations = checked(id);
        break;
    case 302:
        draft_.fontSize = choice(id) + 12;
        break;
    case 303:
        if(choice(id)<6) {
            const int index=choice(id);draft_.theme=index<3?index:index+7;
            draft_.skin=builtinSkin(draft_.theme);draft_.skinFile.clear();
        } else {
            const size_t index=static_cast<size_t>(choice(id)-6);
            if(index>=skinFiles_.size()) return;
            if(skinFiles_[index].empty()) return;
            auto skin=loadSkin(userFile(skinFiles_[index].c_str()));
            if(!skin) {notify(L"皮肤无法加载，原设置保留。",true);return;}
            draft_.theme=13;draft_.skin=skin;draft_.skinFile=skinFiles_[index];
        }
        break;
    case 304:
        draft_.layout = choice(id);
        break;
    case 305:
        draft_.density = choice(id);
        break;
    case 306:
        draft_.separators = checked(id);
        break;
    case 307:
        draft_.candidatePinyin = checked(id);
        break;
    case 501:
        draft_.learning = checked(id);
        break;
    case 601:
        draft_.caretFallback = checked(id);
        break;
    case 608:
        draft_.autoUpdate = checked(id);
        break;
    case 611:
        draft_.dictionaryUpdates = checked(id);
        break;
    default:
        return;
    }
    dirty_ = true;
    notification_ = L"有未保存的更改。外观预览已更新，点击“应用”后自动同步。";
    if (id >= 302 && id <= 307) {
        fonts();
        buildPage();
        SetFocus(GetDlgItem(pane_, id));
    }
    notify(notification_);
    InvalidateRect(window_, nullptr, FALSE);
    InvalidateRect(pane_, nullptr, FALSE);
}
void Settings::importDictionary(bool) {
    if (importing_)
        return;
    std::wstring source;
    if (!chooseFile(source, false, L"词库文件\0*.scel;*.txt;*.tsv;*.mswydict\0所有文件\0*.*\0\0"))
        return;
    const auto target = customDictionaryPath(true);
    if (target.empty()) {
        notify(L"无法创建本地词库目录。", true);
        return;
    }
    if (import_.joinable())
        import_.join();
    importing_ = true;
    notify(L"正在校验并导入词库，输入法仍可继续使用…");
    buildPage();
    try {
        import_ = std::thread([this, source, target] {bool ok = false;
        try {
            ok = addDictionaryLibrary(source, target);
        } catch (...) {
            ok = false;
        }
        PostMessageW(window_, kImported, ok ? 1 : 0, 0);
                                                             })
        ;
    } catch (...) {
        importing_ = false;
        notify(L"无法启动词库导入，请稍后重试。", true);
        buildPage();
    }
}
void Settings::finishImport(bool ok) {
    if (import_.joinable())
        import_.join();
    importing_ = false;
    if (closing_ && !updating_) {
        DestroyWindow(window_);
        return;
    }
    notify(ok ? L"词库列表已更新。正在输入的拼音完成后自动使用新词库。" :
           L"导入未完成：格式、容量或保存校验失败；原词库保留。", !ok);
    buildPage();
}
void Settings::inspectDictionary() {
    if (page_ != 6 || updating_ || closing_ || statusWorker_.joinable() || GetTickCount64() < nextStatusCheck_) return;
    nextStatusCheck_ = GetTickCount64() + 3000;
    try {
        statusWorker_ = std::thread([this, generation = statusGeneration_] {
            try {
                pendingStatus_ = statusProbe_.inspect(userFile(L"official-index"));
                PostMessageW(window_, kDictionaryInspected, generation, TRUE);
            } catch (...) {
                PostMessageW(window_, kDictionaryInspected, generation, FALSE);
            }
        });
    } catch (...) {
        statusLabel_ = L"暂时无法检查本机词库。";
        canRollback_ = false;
    }
}
void Settings::updateDictionary(bool rollback) {
    if (updating_) return;
    if (updateWorker_.joinable()) updateWorker_.join();
    updating_ = true;
    dictionaryMessage_ = rollback ? L"正在回退词库…" : L"正在检查和验证官方词库…";
    if (page_ == 6) buildPage();
    try {
        updateWorker_ = std::thread([this, rollback] {
            try {
                const auto index = userFile(L"official-index", true);
                if (rollback)
                    pendingDictionaryMessage_ = rollbackOfficialDictionary(index) ? L"已回退基础词库。" : L"无法回退基础词库。";
                else
                    updateOfficialDictionary(index, pendingDictionaryMessage_);
            } catch (...) { pendingDictionaryMessage_ = L"操作失败，继续使用当前词库。"; }
            PostMessageW(window_, kDictionaryUpdated, 0, 0);
        });
    } catch (...) {
        updating_ = false;
        dictionaryMessage_ = L"未能启动后台词库更新。";
        if (page_ == 6) buildPage();
    }
}
void Settings::checkUpdate(bool download) {
    if (updating_ || (download && !release_.available)) return;
    if (updateWorker_.joinable()) updateWorker_.join();
    if (download) {
        updatePath_ = userFile((L"update-" + release_.version + L"-" + std::to_wstring(GetCurrentProcessId()) + L".exe").c_str(), true);
        if (updatePath_.empty()) { notify(L"无法创建更新文件。", true); return; }
    }
    updating_ = true;
    updateMessage_ = download ? L"正在下载并校验安装包…" : L"正在检查 GitHub Releases…";
    if (page_ == 6) buildPage();
    try {
        const auto release = release_;
        const auto path = updatePath_;
        updateWorker_ = std::thread([this, download, release, path] {
            bool ok = false;
            try {
                if (download) ok = downloadReleaseUpdate(release, path);
                else pendingRelease_ = checkReleaseUpdate();
            } catch (...) { pendingRelease_.message = L"更新检查失败，请稍后重试。"; }
            PostMessageW(window_, download ? kUpdateDownloaded : kUpdateReady, ok ? 1 : 0, 0);
        });
    } catch (...) { updating_ = false; updateMessage_ = L"无法启动更新检查。"; if (page_ == 6) buildPage(); }
}
std::wstring Settings::diagnostics() {
    std::wostringstream text;
    wchar_t executable[32768] {}, registered[32768] {};
    GetModuleFileNameW(nullptr, executable, 32768);
    DWORD size = sizeof(registered);
    LSTATUS status = RegGetValueW(HKEY_LOCAL_MACHINE,
                                  L"Software\\Classes\\CLSID\\{65C32A54-219A-4F0A-B44C-B963D7BA532F}\\InprocServer32", nullptr, RRF_RT_REG_SZ,
                                  nullptr, registered, &size);
    text << L"澄音 " CHENGYIN_VERSION L"\r\nArchitecture: x64\r\nExecutable: " << executable << L"\r\nTSF server: " <<
         (status == ERROR_SUCCESS ? registered : L"not registered") << L"\r\nDPI: " << dpi_ << L"\r\nFont: " <<
         draft_.font << L" / " << draft_.fontSize << L"\r\nPage size: " << draft_.pageSize << L"\r\nLearning: " <<
         draft_.learning << L"\r\nAssociation: " << draft_.associations << L"\r\nCaret fallback: " <<
         draft_.caretFallback << L"\r\nShift switch: " << draft_.shiftSwitch << L"\r\n";
    auto *profile = loadProfile(userFile(L"learning.profile"));
    text << L"Saved preferences: " << (profile ? chengyin_profile_count(profile) : -1) << L"\r\n";
    if (profile)
        chengyin_profile_free(profile);
    return text.str();
}
void Settings::copyDiagnostics() {
    auto text = diagnostics();
    if (!OpenClipboard(window_)) {
        notify(L"剪贴板暂不可用，请稍后重试。");
        return;
    }
    HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, (text.size() + 1) * sizeof(wchar_t));
    bool ok = false;
    if (memory) {
        void *data = GlobalLock(memory);
        if (data) {
            std::copy_n(text.c_str(), text.size() + 1, static_cast<wchar_t *>(data));
            GlobalUnlock(memory);
            EmptyClipboard();
            ok = SetClipboardData(CF_UNICODETEXT, memory) != nullptr;
        }
        if (!ok)
            GlobalFree(memory);
    }
    CloseClipboard();
    notify(ok ? L"诊断信息已复制，不含输入正文。" : L"无法复制诊断信息。");
}
void Settings::saveDraftSkin(const Skin &skin) {
    if(std::count_if(skinFiles_.begin(),skinFiles_.end(),[](const auto &name){return !name.empty();})>=64) {notify(L"最多收藏 64 个自定义皮肤，请先移除不再使用的皮肤。",true);return;}
    GUID guid{};
    if(FAILED(CoCreateGuid(&guid))) {notify(L"无法创建皮肤标识。",true);return;}
    wchar_t id[40]{};StringFromGUID2(guid,id,40);
    std::wstring name=L"skin-";
    for(wchar_t c:std::wstring(id)) if(c!=L'{' && c!=L'}') name+=c;
    name+=L".cyskin";
    auto bytes=encodeSkin(skin);
    const auto path=userFile(name.c_str(),true);
    if(bytes.empty() || !atomicWrite(path,bytes)) {notify(L"无法保存皮肤，原设置保留。",true);return;}
    auto loaded=loadSkin(path);
    if(!loaded) {DeleteFileW(path.c_str());notify(L"皮肤校验失败，原设置保留。",true);return;}
    draft_.theme=13;draft_.skinFile=name;draft_.skin=loaded;dirty_=true;buildPage();
    notify(L"皮肤已加入收藏并预览；点击“应用”同步到候选窗口。");
}
void Settings::stageSkin(const Skin &skin) {
    draft_.theme=13;draft_.skin=std::make_shared<Skin>(skin);draft_.skinFile.clear();dirty_=true;buildPage();
    notify(L"自定义皮肤预览已更新；点击“应用”另存并同步。");
}
Skin Settings::editableSkin() const {
    auto current=draft_.skin ? draft_.skin : builtinSkin(draft_.theme);
    if(current) return *current;
    auto p=palette(draft_);Skin s;s.name=L"我的皮肤";s.ornament=0;
    s.background=p.background;s.surface=p.surface;s.text=p.text;s.muted=p.muted;s.border=p.border;
    s.accent=p.accent;s.selected=p.selected;s.selectedText=p.selectedText;return s;
}
void Settings::command(int id, int event) {
    if(event==CBN_SELCHANGE && id>=318 && id<=320) {
        Skin skin=editableSkin();
        const int selected=static_cast<int>(SendMessageW(GetDlgItem(pane_,id),CB_GETCURSEL,0,0));
        if(selected<0 || selected>5) return;
        const int radii[]{0,4,8,12,16,24},padding[]{3,4,6,8,10,12};
        if(id==318) skin.radius=radii[selected];
        if(id==319) skin.padding=padding[selected];
        if(id==320) skin.ornament=std::min(3,selected);
        stageSkin(skin);return;
    }
    if (id >= 11 && id < 19) {
        page_ = id - 10;
        scroll_ = 0;
        buildPage();
        SendMessageW(GetDlgItem(window_, 10), TCM_SETCURSEL, page_, 0);
        return;
    }
    // The sync page's checkbox is a draft field like the rest; its edits do not take effect until
    // Apply, so a half-typed server address is never handed to a running worker.
    if (event == BN_CLICKED && id == 901) {
        syncDraft_.enabled = SendMessageW(GetDlgItem(pane_, id), BM_GETCHECK, 0, 0) == BST_CHECKED;
        dirty_ = true;
        buildPage();
        notify(L"有未保存的更改。点击“应用”后生效。");
        return;
    }
    if (event == BN_CLICKED && (id == 906 || id == 907 || id == 908)) {
        // The fields are read from the controls, so a value typed but not applied is what the
        // button acts on. Saving a credential or requesting a round persists the non-secret half
        // first, so "立即同步" means "sync what I just typed".
        readSyncFields();
        if (id == 906) saveSyncCredential();
        else if (id == 907) forgetSyncCredential();
        else syncNow();
        // The three fields are the page's only editable state, so they are re-read from the draft
        // after an action that changed them (the checkbox above all).
        syncServer_ = widenUtf8(syncDraft_.serverUrl);
        syncDirectory_ = widenUtf8(syncDraft_.directory);
        syncAccount_ = widenUtf8(syncDraft_.account);
        buildPage();
        return;
    }
    if ((event == CBN_SELCHANGE && (id == 200 || id == 201 || (id >= 302 && id <= 305))) || (event == BN_CLICKED
            && (id == 202 || id == 203 || id == 204 || id == 205 || id == 306 || id == 307 || id == 501 || id == 601 || id == 608 || id == 611
                || (id>=801 && id<=811) || (id>=820 && id<=823)))) {
        collect(id);
        return;
    }
    if (event != BN_CLICKED)
        return;
    if(id==316) {draft_.skinDecorations=SendMessageW(GetDlgItem(pane_,id),BM_GETCHECK,0,0)==BST_CHECKED;dirty_=true;buildPage();return;}
    if(id==317) {
        std::wstring path;if(!chooseFile(path,false,L"PNG 插画\0*.png\0\0")) return;
        Skin skin=editableSkin();
        if(!readSmallFile(path,skin.png,2*1024*1024)) {notify(L"图片读取失败或超过 2 MiB。",true);return;}
        Skin decoded;
        if(!parseSkin(encodeSkin(skin),decoded)) {notify(L"请选择有效的 PNG 图片，宽高均不超过 1024 像素。",true);return;}
        stageSkin(decoded);return;
    }
    if(id==310) {
        if(std::count_if(skinFiles_.begin(),skinFiles_.end(),[](const auto &name){return !name.empty();})>=64) {notify(L"最多收藏 64 个自定义皮肤，请先移除不再使用的皮肤。",true);return;}
        std::wstring path;
        if(!chooseFile(path,false,L"澄音皮肤\0*.cyskin\0\0")) return;
        auto skin=loadSkin(path);
        if(!skin) {notify(L"皮肤无效：请检查格式、颜色对比度和 PNG 尺寸（最大 1024 × 1024）。原设置保留。",true);return;}
        saveDraftSkin(*skin);return;
    }
    if(id==311) {
        auto skin=draft_.skin ? draft_.skin : builtinSkin(draft_.theme);
        Skin exported;
        if(skin) exported=*skin;
        else { auto p=palette(draft_);exported.background=p.background;exported.surface=p.surface;exported.text=p.text;
            exported.muted=p.muted;exported.border=p.border;exported.accent=p.accent;exported.selected=p.selected;exported.selectedText=p.selectedText;exported.ornament=0; }
        std::wstring path;if(!chooseFile(path,true,L"澄音皮肤\0*.cyskin\0\0")) return;
        if(path.size()<7 || path.substr(path.size()-7)!=L".cyskin") path+=L".cyskin";
        auto bytes=encodeSkin(exported);
        notify(!bytes.empty() && atomicWrite(path,bytes) ? L"皮肤已导出，插画包含在文件中。" : L"导出失败：请检查颜色对比度或目标文件。",false);return;
    }
    if(id==312) {
        if(draft_.theme!=13 || draft_.skinFile.empty()) {notify(L"内置主题无需移除。请选择一个自定义皮肤。");return;}
        const auto path=userFile(draft_.skinFile.c_str());
        if(!DeleteFileW(path.c_str())) {notify(L"皮肤文件暂时无法移除。",true);return;}
        draft_.theme=0;draft_.skin.reset();draft_.skinFile.clear();dirty_=true;buildPage();
        notify(L"已从收藏中移除；点击“应用”切换为系统主题。");return;
    }
    if(id>=313 && id<=315) {
        Skin skin=editableSkin();
        static COLORREF custom[16]{};CHOOSECOLORW picker{sizeof(picker)};
        picker.hwndOwner=window_;picker.lpCustColors=custom;picker.Flags=CC_FULLOPEN|CC_RGBINIT;
        picker.rgbResult=id==313?skin.surface:id==314?skin.text:skin.selected;
        if(!ChooseColorW(&picker)) return;
        if(id==313) skin.surface=skin.background=picker.rgbResult;
        if(id==314) skin.text=picker.rgbResult;
        if(id==315) skin.selected=picker.rgbResult;
        if(!validSkin(skin)) {notify(L"此配色的文字对比度不足 4.5:1，请选择更清晰的颜色。",true);return;}
        if(skin.name.size()<43) skin.name+=L" · 改";
        stageSkin(skin);return;
    }
    if (id == IDCANCEL) {
        SendMessageW(window_, WM_CLOSE, 0, 0);
        return;
    }
    if (id == IDOK)
        id = kSave;
    if (id == kSave) {
        if(draft_.theme==13 && draft_.skinFile.empty() && draft_.skin) {
            saveDraftSkin(*draft_.skin);
            if(draft_.skinFile.empty()) return;
        }
        if (savePreferences(userFile(L"preferences.ini", true), draft_)) {
            dirty_ = false;
            // The sync page's fields are part of "设置已应用" as well: they live in their own file
            // because they are not UI preferences, but one Apply has to persist both.
            if (syncHost_) {
                readSyncFields();
                applySyncSettings();
                // Learning is the switch that decides whether a sync worker may run at all, and a
                // save can move it in either direction.
                if (draft_.learning) {
                    syncHost_->start();
                } else {
                    syncHost_->stop();
                }
            }
            notify(L"设置已应用；候选外观立即同步，词库与纠错从下一段输入生效。");
        } else
            notify(L"无法保存设置，磁盘上的原配置保留。", true);
        return;
    }
    if (id == kDefaults) {
        draft_ = Preferences{};
        dirty_ = true;
        fonts();
        buildPage();
        notify(L"已恢复默认选项；点击“应用”保存。词库与学习数据保留。");
        return;
    }
    if (id == 301) {
        LOGFONTW font{};
        font.lfHeight = -scaled(draft_.fontSize);
        std::wcsncpy(font.lfFaceName, draft_.font.c_str(), LF_FACESIZE - 1);
        CHOOSEFONTW picker{};
        picker.lStructSize = sizeof(picker);
        picker.hwndOwner = window_;
        picker.lpLogFont = &font;
        picker.Flags = CF_SCREENFONTS | CF_INITTOLOGFONTSTRUCT | CF_LIMITSIZE | CF_NOSCRIPTSEL | CF_NOSTYLESEL;
        picker.nSizeMin = 9;
        picker.nSizeMax = 24;
        if (ChooseFontW(&picker)) {
            draft_.font = font.lfFaceName;
            draft_.fontSize = std::clamp(MulDiv(picker.iPointSize, 96, 720), 12, 32);
            dirty_ = true;
            fonts();
            buildPage();
            notify(L"字体预览已更新；保存后应用。");
        }
        return;
    }
    if (id == 401) {
        importDictionary(true);
        return;
    }
    if (id == 406 || id == 407) {
        if (importing_) return;
        const int selected = static_cast<int>(SendMessageW(GetDlgItem(pane_, 405), LB_GETCURSEL, 0, 0));
        if (selected < 0 || static_cast<size_t>(selected) >= dictionaries_.size()) return;
        const auto entry = dictionaries_[selected];
        const auto path = customDictionaryPath(false);
        if (id == 407 && MessageBoxW(window_, (L"从词库列表删除“" + entry.name + L"”？原文件和学习数据保留。").c_str(),
                                    L"删除自定义词库", MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) != IDYES) return;
        if (import_.joinable()) import_.join();
        importing_ = true;
        buildPage();
        try {
            import_ = std::thread([this, path, entry, id] {
                bool ok = false;
                try { ok = changeDictionaryLibrary(path, entry, id == 407); } catch (...) {}
                PostMessageW(window_, kImported, ok ? 1 : 0, 0);
            });
        } catch (...) { importing_ = false; notify(L"无法启动词库管理。", true); buildPage(); }
        return;
    }
    if (id == 605) {
        // GPLv3 is ~35 KB, too large for a message box, so this dialog shows the
        // copyright notice, the warranty disclaimer and where the full text lives.
        // GPLv3 section 4 requires the licence itself to accompany every copy, and
        // that copy is the LICENSE file installed next to the DLL; the installer's
        // own license page renders the same file.
        MessageBoxW(window_,
            L"GNU General Public License v3.0 or later (GPL-3.0-or-later)\n\n"
            L"Copyright (C) 2026 Myswy IM contributors\n\n"
            L"This program is free software: you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, either version 3 of the License, or (at your option) any later version.\n\n"
            L"This program is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License for more details.\n\n"
            L"You should have received a copy of the GNU General Public License along with this program; the complete text is the LICENSE file installed with 澄音输入法. If not, see https://www.gnu.org/licenses/.\n\n"
            L"词库与美术素材有各自许可，独立于代码；随安装包提供。",
            L"澄音开源协议 · GPL-3.0-or-later", MB_OK);
        return;
    }
    if (id == 606) {
        ShellExecuteW(window_, L"open", kRepository, nullptr, nullptr, SW_SHOWNORMAL); return;
    }
    if (id == 607) {
        MessageBoxW(window_, CHENGYIN_VERSION L"\n\n"
                    L"• 基础词库补充了微信、网约车、共享单车等日常用词。输入 weixin 后可在首页选择「微信」。\n"
                    L"• 在「关于」页可单独更新或回退官方词库，也可关闭登录时的自动更新。词库更新保留个人词库和学习记录。\n"
                    L"• 分段选词会保存已确认的片段和整词，例如依次选出「全家」和「桶」后可重新输入整词。清空或导入学习记录后，先前的片段不会重新写回。\n"
                    L"• 词库更新会在当前组合结束后生效。安装新版输入法程序后，请重新打开已加载旧版的应用。",
                    L"澄音发行说明", MB_OK);
        if (release_.available && !release_.notes.empty())
            MessageBoxW(window_, release_.notes.c_str(), release_.version.c_str(), MB_OK);
        return;
    }
    if (id == 609 || id == 610) { checkUpdate(id == 610); return; }
    if (id == 612 || id == 613) { updateDictionary(id == 613); return; }
    if (id == 502) {
        std::wstring target;
        if (chooseFile(target, true, L"澄音学习备份\0*.chengyinuser;*.myswyuser\0所有文件\0*.*\0\0")) {
            auto *profile = loadProfile(userFile(L"learning.profile"));
            bool ok = profile && saveProfile(target, profile);
            if (profile)
                chengyin_profile_free(profile);
            notify(ok ? L"学习数据已备份。" : L"无法备份学习数据；原数据保留。", !ok);
        }
        return;
    }
    if (id == 503) {
        std::wstring source;
        if (chooseFile(source, false, L"澄音学习备份\0*.chengyinuser;*.myswyuser\0所有文件\0*.*\0\0")) {
            bool ok = importProfile(source, userFile(L"learning.profile", true));
            notify(ok ? L"学习备份已导入，会自动同步到已打开的应用。" :
                   L"导入失败：文件损坏或无法保存；原学习数据保留。", !ok);
            buildPage();
        }
        return;
    }
    if (id == 504 || id == 909) {
        // One operation for both pages, as the product decision on MYS-3145 states: with sync off
        // it clears this copy, with sync on the same action also clears the synced history of
        // that account. The wording says which, so the user knows what will happen elsewhere.
        //
        // The learning page's button has to decide the scope from the SAVED configuration, so the
        // host is created before the prompt; the sync page's own fields are read first, so a
        // checkbox the user just ticked is honoured instead of being silently ignored.
        if (id == 909) readSyncFields();
        if (id == 909) applySyncSettings();
        ensureSyncHost();
        if (!syncHost_) return;
        const bool synchronized = syncHost_->settings().enabled;
        const wchar_t *prompt = synchronized
            ? L"清除已保存的选词偏好？同步已开启，这次清除也会作用到该同步档案中已同步的学习记录"
              L"（其他设备收到后同样生效），断网时先清本机、重连后补传。建议先使用“备份学习”。"
              L"此操作不会删除词库。"
            : L"清除已保存的选词偏好？建议先使用“备份学习”。此操作不会删除词库。";
        if (MessageBoxW(window_, prompt, L"清除学习记录",
                        MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) == IDYES) {
            std::string error;
            const auto outcome = syncHost_ ? syncHost_->clearLearning(error)
                                           : webdav::ClearOutcome{};
            const bool ok = syncHost_ ? outcome.applied : clearProfile(userFile(L"learning.profile"));
            if (ok) notifyConfiguration();
            notify(ok ? (synchronized ? L"学习数据已清除，并已排入同步清除；重连后补齐其他设备。"
                                      : L"学习数据已清除，已打开的应用会自动更新。")
                      : L"无法清除学习数据，请稍后重试。", !ok);
            buildPage();
        }
        return;
    }
    if (id == 602) {
        page_ = 5;
        scroll_ = 0;
        SendMessageW(GetDlgItem(window_, 10), TCM_SETCURSEL, page_, 0);
        buildPage();
        return;
    }
    if (id == 603) {
        copyDiagnostics();
        return;
    }
    if (id == 604) {
        auto path = userFile(L"preferences.ini", true);
        path = path.substr(0, path.find_last_of(L'\\'));
        ShellExecuteW(window_, L"open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        return;
    }
}

void Settings::paint(HWND hwnd, bool) {
    PAINTSTRUCT ps{};
    HDC dc = BeginPaint(hwnd, &ps);
    RECT rect{};
    GetClientRect(hwnd, &rect);
    FillRect(dc, &rect, background_);
    EndPaint(hwnd, &ps);
}
LRESULT Settings::message(HWND hwnd, UINT message, WPARAM w, LPARAM l, bool pane) {
    switch (message) {
    case WM_CREATE:
        if (!pane) {
            window_ = hwnd;
            dpi_ = windowDpi(hwnd);
            fonts();
            HWND tabs = CreateWindowW(WC_TABCONTROLW, L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_CLIPSIBLINGS | TCS_MULTILINE, 0, 0, 0,
                                      0, hwnd, reinterpret_cast<HMENU>(10), instance_, nullptr);
            SendMessageW(tabs, WM_SETFONT, reinterpret_cast<WPARAM>(body_), FALSE);
            for (int i = 0; i < static_cast<int>(std::size(kNames)); ++i) {
                TCITEMW item{};
                item.mask = TCIF_TEXT;
                item.pszText = const_cast<wchar_t *>(kNames[i]);
                SendMessageW(tabs, TCM_INSERTITEMW, i, reinterpret_cast<LPARAM>(&item));
            }
            SendMessageW(tabs, TCM_SETCURSEL, page_, 0);
            pane_ = CreateWindowExW(WS_EX_CONTROLPARENT, L"Chengyin.Settings.Content", L"",
                                    WS_CHILD | WS_VISIBLE | WS_VSCROLL | WS_HSCROLL | WS_CLIPSIBLINGS, 0, 0, 0, 0, hwnd, nullptr, instance_,
                                    this);
            CreateWindowW(L"BUTTON", L"应用", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON, 0, 0, 0, 0, hwnd,
                          reinterpret_cast<HMENU>(100), instance_, nullptr);
            CreateWindowW(L"BUTTON", L"恢复默认值", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON, 0, 0, 0, 0,
                          hwnd, reinterpret_cast<HMENU>(101), instance_, nullptr);
            CreateWindowW(L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_NOPREFIX, 0, 0, 0, 0, hwnd,
                          reinterpret_cast<HMENU>(102), instance_, nullptr);
            CreateWindowW(L"BUTTON", L"关闭", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON, 0, 0, 0, 0, hwnd,
                          reinterpret_cast<HMENU>(103), instance_, nullptr);
            SendMessageW(hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(LoadIconW(instance_,
                         MAKEINTRESOURCEW(201))));
            SetTimer(hwnd, kInspectDictionaryTimer, 3000, nullptr);
            layout();
        }
        return 0;
    case WM_NOTIFY:
        if (!pane && reinterpret_cast<NMHDR *>(l)->idFrom == 10
                && reinterpret_cast<NMHDR *>(l)->code == TCN_SELCHANGE) {
            page_ = static_cast<int>(SendMessageW(GetDlgItem(hwnd, 10), TCM_GETCURSEL, 0, 0));
            scroll_ = 0;
            buildPage();
        }
        return 0;
    case WM_GETMINMAXINFO:
        if (!pane) {
            MONITORINFO monitor{sizeof(monitor), {}, {}, 0};
            GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &monitor);
            reinterpret_cast<MINMAXINFO *>(l)->ptMinTrackSize = {
                std::min<LONG>(scaled(620), monitor.rcWork.right - monitor.rcWork.left),
                std::min<LONG>(scaled(420), monitor.rcWork.bottom - monitor.rcWork.top)};
        }
        return 0;
    case WM_SIZE:
        if (!pane && pane_)
            layout();
        return 0;
    case WM_DPICHANGED:
        if (!pane) {
            dpi_ = HIWORD(w);
            fonts();
            auto *rect = reinterpret_cast<const RECT *>(l);
            SetWindowPos(hwnd, nullptr, rect->left, rect->top, rect->right - rect->left, rect->bottom - rect->top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
            layout();
        }
        return 0;
    case WM_COMMAND:
        if (LOWORD(w) == 103) {
            SendMessageW(window_, WM_CLOSE, 0, 0);
            return 0;
        }
        command(LOWORD(w), HIWORD(w));
        return 0;
    case WM_DRAWITEM:
        if (pane && w == 309) {
            auto *item = reinterpret_cast<DRAWITEMSTRUCT *>(l);
            const auto colors = palette(draft_);
            const int style=skinSelectionStyle(draft_);
            const int rail=skinRail(draft_,dpi_);
            drawSkinSurface(item->hDC,item->rcItem,colors,draft_,dpi_,rail);
            RECT selected = item->rcItem;
            selected.left += scaled(6); selected.right -= scaled(6)+rail;
            auto old = SelectObject(item->hDC, sample_);
            TEXTMETRICW metrics{}; GetTextMetricsW(item->hDC, &metrics);
            const int rowHeight = metrics.tmHeight + scaled(6);
            selected.top+=scaled(6); selected.bottom = selected.top + rowHeight;
            SetBkMode(item->hDC, TRANSPARENT);
            for (int i=0;i<3;++i) {
                RECT row=selected; OffsetRect(&row,0,i*rowHeight);
                drawThemeSelection(item->hDC,row,colors,style,dpi_,i==0,false);
                RECT number=row; number.left+=scaled(5); number.right=number.left+scaled(18);
                drawThemeBadge(item->hDC,number,colors,style,dpi_,i==0);
                SelectObject(item->hDC,body_); SetTextColor(item->hDC,i==0 ? colors.selectedText : colors.muted);
                wchar_t digit[2]{static_cast<wchar_t>(L'1'+i),0};
                DrawTextW(item->hDC,digit,1,&number,DT_SINGLELINE|DT_VCENTER|DT_NOPREFIX);
                row.left+=scaled(30); SelectObject(item->hDC,sample_);
                SetTextColor(item->hDC,i==0 ? colors.selectedText : colors.text);
                DrawTextW(item->hDC,i==0 ? L"清风" : i==1 ? L"轻风" : L"青峰",-1,&row,DT_SINGLELINE|DT_VCENTER|DT_NOPREFIX);
            }
            SelectObject(item->hDC, old);
            return TRUE;
        }
        break;
    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLORBTN: {
        HDC dc = reinterpret_cast<HDC>(w);
        SetTextColor(dc, colors_.text);
        SetBkColor(dc, colors_.background);
        return reinterpret_cast<LRESULT>(background_);
    }
    case WM_ERASEBKGND: {
        // Native group boxes ask their parent to paint the background. Fill
        // their interiors as well, including areas formerly occupied by controls.
        RECT rect{};
        GetClientRect(hwnd, &rect);
        FillRect(reinterpret_cast<HDC>(w), &rect, background_);
        return 1;
    }
    case WM_PAINT:
        paint(hwnd, pane);
        return 0;
    case WM_MOUSEWHEEL:
        scroll(scroll_ - GET_WHEEL_DELTA_WPARAM(w) / WHEEL_DELTA * 48);
        return 0;
    case WM_VSCROLL:
        if (pane) {
            SCROLLINFO info{sizeof(info), SIF_ALL, 0, 0, 0, 0, 0};
            GetScrollInfo(pane_, SB_VERT, &info);
            int at = scroll_;
            switch (LOWORD(w)) {
            case SB_LINEUP:
                at -= 24;
                break;
            case SB_LINEDOWN:
                at += 24;
                break;
            case SB_PAGEUP:
                at -= static_cast<int>(info.nPage);
                break;
            case SB_PAGEDOWN:
                at += static_cast<int>(info.nPage);
                break;
            case SB_TOP:
                at = 0;
                break;
            case SB_BOTTOM:
                at = info.nMax;
                break;
            case SB_THUMBTRACK:
            case SB_THUMBPOSITION:
                at = info.nTrackPos;
                break;
            default:
                break;
            }
            scroll(at);
        }
        return 0;
    case WM_HSCROLL:
        if (pane) {
            SCROLLINFO info{sizeof(info), SIF_ALL, 0,0,0,0,0};
            GetScrollInfo(pane_, SB_HORZ, &info);
            int at = horizontal_;
            switch (LOWORD(w)) {
            case SB_LINELEFT: at -= 24; break; case SB_LINERIGHT: at += 24; break;
            case SB_PAGELEFT: at -= info.nPage; break; case SB_PAGERIGHT: at += info.nPage; break;
            case SB_LEFT: at = 0; break; case SB_RIGHT: at = info.nMax; break;
            case SB_THUMBTRACK: case SB_THUMBPOSITION: at = info.nTrackPos; break;
            default: break;
            }
            horizontal_ = std::clamp(at, 0, std::max(0, info.nMax + 1 - static_cast<int>(info.nPage)));
            SetScrollPos(pane_, SB_HORZ, horizontal_, TRUE);
            scroll(scroll_);
        }
        return 0;
    case kImported:
        finishImport(w != 0);
        return 0;
    case WM_TIMER:
        if (!pane && w == kInspectDictionaryTimer) inspectDictionary();
        return 0;
    case kSyncCredentialRead:
        if (credentialWorker_.joinable()) credentialWorker_.join();
        if (!closing_ && page_ == 8) {
            if (credentialScope_ == syncHost_->settings()) showSyncCredential();
            else inspectSyncCredential();
        }
        return 0;
    case kDictionaryInspected: {
        if (statusWorker_.joinable()) statusWorker_.join();
        if (w != statusGeneration_) {
            inspectDictionary();
            return 0;
        }
        const auto label = l ? pendingStatus_.description() : L"暂时无法检查本机词库。";
        const bool rollback = l && pendingStatus_.canRollback;
        if (label != statusLabel_ || rollback != canRollback_) {
            statusLabel_ = label;
            canRollback_ = rollback;
            if (page_ == 6 && !closing_) buildPage();
        }
        return 0;
    }
    case kDictionaryUpdated:
        if (updateWorker_.joinable()) updateWorker_.join();
        updating_ = false;
        ++statusGeneration_;
        nextStatusCheck_ = 0;
        canRollback_ = false;
        statusLabel_.clear();
        dictionaryMessage_ = std::move(pendingDictionaryMessage_);
        if (closing_ && !importing_) DestroyWindow(window_);
        else if (page_ == 6) buildPage();
        return 0;
    case kUpdateReady:
    case kUpdateDownloaded:
        if (updateWorker_.joinable()) updateWorker_.join();
        updating_ = false;
        if (message == kUpdateReady) {
            release_ = std::move(pendingRelease_);
            updateMessage_ = release_.message;
        } else {
            updateMessage_ = w ? L"安装包校验成功，正在启动更新安装器。" : L"下载或 SHA-256 校验失败，未运行安装包。请稍后重试。";
            if (w && reinterpret_cast<INT_PTR>(ShellExecuteW(window_, L"open", updatePath_.c_str(), nullptr, nullptr, SW_SHOWNORMAL)) <= 32)
                updateMessage_ = L"安装包已校验，但启动失败。请稍后重试。";
        }
        if (closing_ && !importing_) DestroyWindow(window_);
        else if (page_ == 6) buildPage();
        return 0;
    case WM_CLOSE:
        if (!pane) {
            if (importing_ || updating_) {
                closing_ = true;
                notify(L"正在完成后台操作，完成后关闭。");
                return 0;
            }
            if (dirty_) {
                int answer = MessageBoxW(window_, L"应用尚未保存的设置？", L"澄音设置",
                                         MB_YESNOCANCEL | MB_ICONQUESTION);
                if (answer == IDCANCEL)
                    return 0;
                if (answer == IDYES && !savePreferences(userFile(L"preferences.ini", true), draft_)) {
                    notify(L"保存失败，原设置保留。", true);
                    return 0;
                }
            }
            DestroyWindow(hwnd);
        }
        return 0;
    case WM_DESTROY:
        if (!pane)
            PostQuitMessage(0);
        return 0;
    case WM_SETTINGCHANGE:
    case WM_THEMECHANGED:
        if (!pane) {
            fonts();
            layout();
        }
        return 0;
    default:
        break;
    }
    return DefWindowProcW(hwnd, message, w, l);
}
LRESULT CALLBACK settingsProcedure(HWND hwnd, UINT message, WPARAM w, LPARAM l) {
    if (message == WM_NCCREATE) {
        auto *create = reinterpret_cast<CREATESTRUCTW *>(l);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
    }
    auto *settings = reinterpret_cast<Settings *>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    wchar_t name[64] {};
    GetClassNameW(hwnd, name, 64);
    return settings ? settings->message(hwnd, message, w, l, !std::wcscmp(name,
                                        L"Chengyin.Settings.Content")) : DefWindowProcW(hwnd, message, w, l);
}
}
int runSettings(HINSTANCE instance, int show, ITfMessagePump *pump, ITfKeystrokeMgr *keys, int initialPage, bool automaticUpdates) {
    INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_TAB_CLASSES | ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&controls);
    for (const wchar_t *name : {
                L"Chengyin.Settings", L"Chengyin.Settings.Content"
            }) {
        WNDCLASSW cls{};
        cls.hInstance = instance;
        cls.lpfnWndProc = settingsProcedure;
        cls.lpszClassName = name;
        cls.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        if (!RegisterClassW(&cls) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
            return 1;
    }
    Settings settings(instance, std::clamp(initialPage, 0, 7));
    RECT work{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    HWND window = CreateWindowExW(0, L"Chengyin.Settings", L"澄音输入法设置",
                                  WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, CW_USEDEFAULT, CW_USEDEFAULT, std::min(860,
                                          static_cast<int>(work.right - work.left) - 24), std::min(760, static_cast<int>(work.bottom - work.top) - 24),
                                  nullptr, nullptr, instance, &settings);
    if (!window)
        return 1;
    UINT dpi = windowDpi(window);
    SetWindowPos(window, nullptr, 0, 0, std::min(MulDiv(860, static_cast<int>(dpi), 96),
                 static_cast<int>(work.right - work.left) - 24), std::min(MulDiv(760, static_cast<int>(dpi), 96),
                         static_cast<int>(work.bottom - work.top) - 24), SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    ShowWindow(window, show);
    // Select a real child after the window is shown. An implicit first-key
    // focus change can otherwise leave TSF attached to its floating context.
    HWND pane = FindWindowExW(window, nullptr, L"Chengyin.Settings.Content", nullptr);
    SetFocus(initialPage == 5 ? GetDlgItem(pane, 701) : GetDlgItem(window, 10));
    if (automaticUpdates && loadPreferences(userFile(L"preferences.ini")).autoUpdate)
        PostMessageW(window, WM_COMMAND, MAKEWPARAM(609, BN_CLICKED), 0);
    MSG message{};
    for (;;) {
        BOOL received = FALSE;
        HRESULT hr = pump ? pump->GetMessageW(&message, nullptr, 0, 0, &received) : E_FAIL;
        if (FAILED(hr))
            received = GetMessageW(&message, nullptr, 0, 0);
        if (received <= 0)
            break;
        BOOL tested = FALSE, eaten = FALSE;
        if (keys) {
            bool down = message.message == WM_KEYDOWN
                        || message.message == WM_SYSKEYDOWN, up = message.message == WM_KEYUP || message.message == WM_SYSKEYUP;
            if (down && SUCCEEDED(keys->TestKeyDown(message.wParam, message.lParam, &tested)) && tested)
                keys->KeyDown(message.wParam, message.lParam, &eaten);
            else if (up && SUCCEEDED(keys->TestKeyUp(message.wParam, message.lParam, &tested)) && tested)
                keys->KeyUp(message.wParam, message.lParam, &eaten);
        }
        if (eaten)
            continue;
        if (!IsDialogMessageW(window, &message)) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
    }
    return 0;
}
}
