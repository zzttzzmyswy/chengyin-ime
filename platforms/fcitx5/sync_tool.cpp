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
    if (account.empty()) {
        std::fputs("尚未配置账户：请先在 Fcitx 配置工具里填写「同步 → 账户」，或用 --account 指定。\n",
                   stderr);
        return 1;
    }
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
        if (!store.store(account, secret, error)) {
            std::fprintf(stderr, "保存失败：%s\n", error.c_str());
            return 1;
        }
        // The account is printed, the password never is.
        std::printf("已把账户 %s 的密码保存到系统凭据库。\n", account.c_str());
        return 0;
    }
    if (command == "forget") {
        if (!store.erase(account, error)) {
            std::fprintf(stderr, "删除失败：%s\n", error.c_str());
            return 1;
        }
        std::printf("已删除账户 %s 的系统凭据。\n", account.c_str());
        return 0;
    }
    if (command == "status") {
        std::string secret;
        const auto result = store.load(account, secret, error);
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
