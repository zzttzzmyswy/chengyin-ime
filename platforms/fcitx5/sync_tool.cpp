// SPDX-License-Identifier: GPL-3.0-or-later
//
// `chengyin-sync` — the Fcitx 5 side's non-GUI entry point for the WebDAV learning sync
// (stage 2, MYS-3170).
//
// The Fcitx config tool can edit the sync options (`Enabled`, `Server`, `Directory`, `Account`)
// because they are ordinary options in `conf/chengyin.conf`. A password must NOT be one: the
// config tool rewrites that file on every Apply, everything in it is world-readable text, and a
// password in it would also be copied into any backup or bug report the user attaches. So the
// password is written here, straight into the Secret Service, and this program is the only path
// that ever sees it in the clear.
//
//   chengyin-sync password [--account ACCOUNT]   read a password from stdin, store it
//   chengyin-sync forget   [--account ACCOUNT]   delete the stored password
//   chengyin-sync status                         report whether a password is stored
//   chengyin-sync clear                          "clear learning records" for this device
//   chengyin-sync now                            ask the running Fcitx to sync and report
//   chengyin-sync state                          the last round's outcome
//
// `clear` is the same operation the Windows settings page offers: with sync off it empties this
// copy only, with sync on it also queues the clear for the synced history of this account, and it
// works offline. The Fcitx configuration tool has no button for it, so this is how a Linux user
// reaches it without editing files by hand. The addon picks the result up through its ordinary
// reload channel; a running Fcitx does not need restarting.
//
// The password is read from stdin, never from an argument: an argument would be visible in the
// process list and in the shell's history. `--account` defaults to the account already
// configured, so the common case names no account at all.
#include "secret_service_store.h"
#include "sync_host.h"
#include "sync_settings.h"

#include <cstdio>
#include <cstring>
#include <memory>
#include <iostream>
#include <string>

namespace {

// Where the Fcitx adapter keeps its profile. The sync settings and the installation identity live
// beside it, so this program and the addon must agree on the location; `XDG_DATA_HOME` is honoured
// the same way Fcitx's own StandardPaths does.
std::string defaultProfilePath() {
    const char *data = std::getenv("XDG_DATA_HOME");
    std::string root;
    if (data != nullptr && data[0] != '\0') {
        root = data;
    } else {
        const char *home = std::getenv("HOME");
        if (home == nullptr || home[0] == '\0') { return {}; }
        root = std::string(home) + "/.local/share";
    }
    return root + "/fcitx5/chengyin/profile.bin";
}

// Reads one line from stdin without echoing anything into a log. A trailing newline is dropped;
// the rest is taken verbatim, so a passphrase with spaces survives.
std::string readPassword() {
    std::string line;
    if (!std::getline(std::cin, line)) { return {}; }
    if (!line.empty() && line.back() == '\r') { line.pop_back(); }
    return line;
}

void usage() {
    std::fputs(
        "用法：chengyin-sync <命令> [--account 账户]\n"
        "  password   从标准输入读取密码并保存到系统凭据库（推荐用应用专用密码）\n"
        "  forget     删除系统凭据库中该账户的密码\n"
        "  status     报告系统凭据库中是否已保存密码\n"
        "  clear      清除学习记录（同步关闭时只清本机；开启时也清除该同步档案已同步的记录）\n"
        "  now        请求正在运行的 Fcitx 立即同步（由持有后台 worker 的进程执行）\n"
        "  state      查看上一次同步的轮次结果\n"
        "密码只从标准输入读取，不要写在命令行参数里：命令行会进入进程列表与 shell 历史。\n",
        stderr);
}

} // namespace

int main(int argc, char **argv) {
    if (argc < 2) {
        usage();
        return 2;
    }
    const std::string command = argv[1];
    std::string account;
    for (int i = 2; i < argc; ++i) {
        const std::string argument = argv[i];
        if (argument == "--account" && i + 1 < argc) {
            account = argv[++i];
        } else if (argument.rfind("--account=", 0) == 0) {
            account = argument.substr(std::strlen("--account="));
        } else {
            usage();
            return 2;
        }
    }
    const std::string profile = defaultProfilePath();
    if (profile.empty()) {
        std::fputs("无法确定学习档案位置（HOME 与 XDG_DATA_HOME 都为空）。\n", stderr);
        return 1;
    }
    chengyin::sync::Settings settings;
    std::string error;
    // A damaged settings file is reported rather than ignored: this program must not store a
    // password against an account the addon will not use.
    if (!chengyin::sync::loadSettings(chengyin::sync::settingsPathFor(profile), settings, error)) {
        std::fprintf(stderr, "同步设置无法读取：%s\n", error.c_str());
        return 1;
    }
    if (account.empty()) { account = settings.account; }
    // `clear` is the one command that needs no account. Clearing local learning works on an
    // installation that has never configured sync at all -- that is the ordinary case for a user
    // who has never enabled it, and refusing there would make the entry point unusable exactly
    // where it is simplest. The host decides the scope from the saved settings: with sync off it
    // clears this copy only, with sync on it also queues the remote clear.
    if (command == "clear") {
        // The host owns the clear: it commits through the same transaction an ordinary save uses,
        // and decides the scope from the saved settings. No network is touched here; the remote
        // part is queued for whichever process runs the worker.
        auto credentials = std::make_shared<chengyin::sync::SecretServiceCredentialStore>();
        chengyin::sync::Host host(profile, credentials);
        if (!host.load(error)) {
            std::fprintf(stderr, "同步状态无法载入：%s\n", error.c_str());
            return 1;
        }
        const auto outcome = host.clearLearning(error);
        if (!outcome.applied) {
            std::fprintf(stderr, "清除学习记录失败：%s\n", error.c_str());
            return 1;
        }
        if (host.settings().enabled) {
            std::fputs("已清除本机学习记录，并已排入同步清除；重连后补齐其他设备。\n", stdout);
        } else {
            std::fputs("已清除本机学习记录（同步未启用，其他设备不受影响）。\n", stdout);
        }
        return 0;
    }
    if (command == "now") {
        // "立即同步" from outside the plugin: the Fcitx configuration tool has no button for it, and
        // the process that owns the worker is usually the long-running Fcitx, not this program. The
        // host writes a marker the owner's cadence loop consumes, so this returns immediately and
        // does not need an account of its own -- a client may not even be the elected owner.
        auto credentials = std::make_shared<chengyin::sync::SecretServiceCredentialStore>();
        chengyin::sync::Host host(profile, credentials);
        if (!host.load(error)) {
            std::fprintf(stderr, "同步状态无法载入：%s\n", error.c_str());
            return 1;
        }
        if (!host.settings().configured() || !host.settings().enabled) {
            std::fputs("同步未启用：请先在 Fcitx 配置工具里填写「同步」并打开开关。\n", stderr);
            return 1;
        }
        host.requestSyncNow();
        std::fputs("已请求同步：持有后台任务的 Fcitx 进程会在约一秒内执行一轮。\n", stdout);
        return 0;
    }
    if (command == "state") {
        auto credentials = std::make_shared<chengyin::sync::SecretServiceCredentialStore>();
        chengyin::sync::Host host(profile, credentials);
        if (!host.load(error, chengyin::sync::Host::Access::Observe)) {
            std::fprintf(stderr, "同步状态无法载入：%s\n", error.c_str());
            return 1;
        }
        const auto settings = host.settings();
        std::printf("同步：%s\n", settings.enabled ? "已开启" : "已关闭");
        if (settings.configured()) {
            std::printf("账户：%s\n服务根：%s\n目录：%s\n", settings.account.c_str(),
                        settings.serverUrl.c_str(), settings.directory.c_str());
        } else {
            std::fputs("账户：未配置\n", stdout);
        }
        // The credential is reported as a state, never as content.
        host.refreshCredential();
        std::printf("凭据：%s\n", host.credentialState().headline().c_str());
        // The last round is not this process's to know: whoever runs the worker writes each
        // finished round down beside the profile, so this prints the same answer whether the
        // terminal or the running Fcitx is the owner.
        const auto state = host.syncState();
        if (!state.configured) {
            std::fputs("上一轮：尚未配置账户\n", stdout);
            return 0;
        }
        if (state.runningHere) { std::fputs("正在同步…\n", stdout); }
        if (!state.ran) {
            std::fputs(state.enabled ? "上一轮：尚未运行（已启用，等待首轮）\n"
                                     : "上一轮：尚未运行（同步已关闭）\n",
                       stdout);
            return 0;
        }
        std::printf("上一轮：%s，%s，上传%s，对端 %zu/%zu 合并，变更 %zu 行\n",
                    state.round.error.c_str(), state.round.converged ? "已收敛" : "未收敛",
                    state.round.uploaded ? "完成" : "未完成", state.round.peersMerged,
                    state.round.peersListed, state.round.rowsMerged);
        if (state.round.completedClear) { std::fputs("        同步清除已补齐\n", stdout); }
        if (state.pendingClear) {
            std::fputs("本轮结果：清除待续传（重连后补齐该同步档案已同步的记录）\n", stdout);
        } else if (state.pendingUpload && state.offline) {
            std::fputs("本轮结果：断网待传（本机学习照常，重连后自动补传）\n", stdout);
        } else if (state.pendingUpload) {
            std::fputs("本轮结果：有待上传的改动（下一轮补传）\n", stdout);
        } else if (state.synced) {
            std::fputs("本轮结果：已同步\n", stdout);
        } else {
            std::fputs("本轮结果：未完成，详见上一轮\n", stdout);
        }
        return 0;
    }

    // Every remaining command is about a credential, and a credential belongs to an account.
    if (account.empty()) {
        std::fputs("尚未配置账户：请先在 Fcitx 配置工具里填写「同步 → 账户」，或用 --account 指定。\n",
                   stderr);
        return 1;
    }
    settings.account = account;
    if (!settings.configured()) {
        std::fputs("请先在 Fcitx 配置工具里填写同步服务地址。\n", stderr);
        return 1;
    }
    const auto target = chengyin::sync::credentialTarget(settings);
    chengyin::sync::SecretServiceCredentialStore store;
    if (command == "password") {
        std::string secret = readPassword();
        if (secret.empty()) {
            std::fputs("标准输入的密码为空，未保存。\n", stderr);
            return 1;
        }
        struct Wipe {
            std::string &value;
            ~Wipe() {
                std::fill(value.begin(), value.end(), '\0');
                value.clear();
            }
        } wipe{secret};
        if (!store.store(target, secret, error)) {
            std::fprintf(stderr, "保存失败：%s\n", error.c_str());
            return 1;
        }
        // The account is printed, the password never is.
        std::printf("已把账户 %s 的密码保存到系统凭据库。\n", account.c_str());
        return 0;
    }
    if (command == "forget") {
        if (!store.erase(target, error)) {
            std::fprintf(stderr, "删除失败：%s\n", error.c_str());
            return 1;
        }
        std::printf("已删除账户 %s 的系统凭据。\n", account.c_str());
        return 0;
    }
    if (command == "status") {
        std::string secret;
        const auto result = store.load(target, secret, error);
        if (!secret.empty()) {
            std::fill(secret.begin(), secret.end(), '\0');
        }
        switch (result) {
        case chengyin::sync::CredentialStore::Result::Stored:
            std::printf("账户 %s：系统凭据库中已保存密码。\n", account.c_str());
            return 0;
        case chengyin::sync::CredentialStore::Result::Missing:
            std::printf("账户 %s：尚未保存密码。\n", account.c_str());
            return 1;
        case chengyin::sync::CredentialStore::Result::Locked:
            std::fprintf(stderr, "系统凭据库当前无法读取（可能已锁定）：%s\n", error.c_str());
            return 1;
        case chengyin::sync::CredentialStore::Result::Failed:
            std::fprintf(stderr, "系统凭据库出错：%s\n", error.c_str());
            return 1;
        }
    }
    usage();
    return 2;
}
