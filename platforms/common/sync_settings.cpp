// SPDX-License-Identifier: GPL-3.0-or-later
#include "sync_settings.h"

#include "webdav_sync.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <system_error>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
// windows.h first: MinGW's bcrypt.h relies on the base integer types it defines.
#include <windows.h>
#include <bcrypt.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/random.h>
#endif
#endif

namespace chengyin {
namespace sync {
namespace {

constexpr size_t kMaxSettingsBytes = 16 * 1024;
// A server address longer than this is not a WebDAV root anyone typed on purpose, and the
// limit keeps a hand-edited file from turning into an unbounded parse.
constexpr size_t kMaxUrlBytes = 2048;
constexpr size_t kMaxAccountBytes = 254;
constexpr size_t kMaxDirectoryBytes = 512;

// The transport's validation, reused rather than re-implemented: one definition of "an HTTPS
// root with a relative directory" is what keeps the page's rejection and the worker's rejection
// from disagreeing. `validate` performs no I/O, so a transport that is never called is enough.
class UnusedTransport final : public webdav::HttpTransport {
  public:
    webdav::HttpResponse perform(const webdav::HttpRequest &) override { return {}; }
};

bool validTarget(const Settings &settings, std::string &detail) {
    webdav::SyncConfig config;
    config.serverUrl = settings.serverUrl;
    config.directory = settings.directory;
    // The device bytes are validated separately; give the transport a usable placeholder so a
    // "the identity is degenerate" answer does not mask a URL problem.
    config.device.fill(0);
    config.device[0] = 1;
    UnusedTransport transport;
    webdav::WebDavClient client(config, transport);
    return client.validate(detail);
}

bool readWholeFile(const std::string &path, std::vector<uint8_t> &out, size_t limit,
                   bool &missing, std::string &error) {
    missing = false;
    out.clear();
    std::error_code code;
    const auto status = std::filesystem::status(path, code);
    if (code || !std::filesystem::exists(status)) {
        // A path that does not resolve to anything is the ordinary first run, not damage.
        missing = true;
        return true;
    }
    if (!std::filesystem::is_regular_file(status)) {
        error = "not a regular file";
        return false;
    }
    const auto size = std::filesystem::file_size(path, code);
    if (code) {
        error = "cannot read the file size";
        return false;
    }
    if (size > limit) {
        error = "the file is larger than this build accepts";
        return false;
    }
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        error = "cannot open the file";
        return false;
    }
    out.resize(static_cast<size_t>(size));
    if (size != 0) {
        in.read(reinterpret_cast<char *>(out.data()), static_cast<std::streamsize>(size));
        if (!in) {
            error = "cannot read the file";
            return false;
        }
    }
    return true;
}

// Whole-file replacement: a temporary in the same directory, flushed, then renamed over the
// target. A reader therefore sees the old file or the new one, never a half-written one — which
// matters both for settings (a truncated file would reset the account) and for the identity
// (a truncated one would look like damage on every start).
bool replaceWholeFile(const std::string &path, const std::vector<uint8_t> &bytes,
                      std::string &error) {
    namespace fs = std::filesystem;
    std::error_code code;
    const fs::path target(path);
    if (target.has_parent_path()) {
        fs::create_directories(target.parent_path(), code);
        if (code) {
            error = "cannot create the settings directory";
            return false;
        }
    }
    const std::string temporary = path + ".tmp";
#ifdef _WIN32
    {
        std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
        if (!out) {
            error = "cannot open the temporary file";
            return false;
        }
        if (!bytes.empty()) {
            out.write(reinterpret_cast<const char *>(bytes.data()),
                      static_cast<std::streamsize>(bytes.size()));
        }
        out.close();
        if (!out) {
            error = "cannot write the temporary file";
            return false;
        }
    }
    if (!MoveFileExW(std::filesystem::path(temporary).wstring().c_str(),
                     std::filesystem::path(path).wstring().c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        std::error_code ignored;
        fs::remove(temporary, ignored);
        error = "cannot replace the file";
        return false;
    }
#else
    const int fd = ::open(temporary.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) {
        error = "cannot open the temporary file";
        return false;
    }
    size_t written = 0;
    bool ok = true;
    while (written < bytes.size()) {
        const auto count = ::write(fd, bytes.data() + written, bytes.size() - written);
        if (count < 0 && errno == EINTR) { continue; }
        if (count <= 0) {
            ok = false;
            break;
        }
        written += static_cast<size_t>(count);
    }
    if (ok && ::fsync(fd) != 0) { ok = false; }
    if (::close(fd) != 0) { ok = false; }
    if (!ok || ::rename(temporary.c_str(), path.c_str()) != 0) {
        ::unlink(temporary.c_str());
        error = "cannot replace the file";
        return false;
    }
    // The rename itself has to survive a power cut, which on POSIX means the directory too.
    const auto directory = target.parent_path();
    const int dir = directory.empty()
                        ? -1
                        : ::open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dir >= 0) {
        ::fsync(dir);
        ::close(dir);
    }
#endif
    return true;
}

bool inRange(const std::string &value, size_t limit) { return value.size() <= limit; }

// The settings file's keys. `Version=1` is required, so a file written by a future layout is
// refused instead of being read with today's meanings.
constexpr char kVersion[] = "Version";
constexpr char kAccount[] = "Account";
constexpr char kServer[] = "Server";
constexpr char kDirectory[] = "Directory";
constexpr char kEnabled[] = "Enabled";

bool parseFlag(const std::string &value, bool &out) {
    if (value == "0" || value == "false") { out = false; return true; }
    if (value == "1" || value == "true") { out = true; return true; }
    return false;
}

} // namespace

namespace {
// The scope's own name: a content digest of the relationship, so a directory listing never shows
// the account or the address, and two relationships cannot collide by accident.
std::string scopeName(const Settings &settings) {
    const std::string text =
        settings.serverUrl + "\n" + settings.directory + "\n" + settings.account;
    const auto digest = webdav::sha256(reinterpret_cast<const uint8_t *>(text.data()), text.size());
    return webdav::hex(digest).substr(0, 32);
}
} // namespace

std::string scopeId(const Settings &settings) {
    // A scope is the remote relationship as a whole: the same account on another server, or the
    // same server with another directory, is a different set of remote files.
    return scopeName(settings);
}

std::string credentialTarget(const Settings &settings) {
    // A fixed prefix plus the scope's own name, so the entry is recognisable in the platform's
    // credential UI while the account, the server and the directory together decide which entry
    // it is. The scope word is what makes two relationships with the same account name safe.
    return "ChengyinIME.WebDav." + scopeName(settings);
}

std::string settingsPathFor(const std::string &profilePath) {
    const auto slash = profilePath.find_last_of("/\\");
    const std::string directory =
        slash == std::string::npos ? std::string() : profilePath.substr(0, slash + 1);
    return directory + "sync.conf";
}

std::string devicePathFor(const std::string &profilePath) {
    const auto slash = profilePath.find_last_of("/\\");
    const std::string directory =
        slash == std::string::npos ? std::string() : profilePath.substr(0, slash + 1);
    return directory + "sync.device";
}

bool loadSettings(const std::string &path, Settings &out, std::string &error) {
    error.clear();
    std::vector<uint8_t> bytes;
    bool missing = false;
    if (!readWholeFile(path, bytes, kMaxSettingsBytes, missing, error)) { return false; }
    if (missing) {
        out = Settings{};
        return true;
    }
    // Reject anything that is not plain ASCII text: the account and the address are both
    // ASCII by protocol, and refusing early keeps a corrupt file from becoming a server URL.
    std::string text(bytes.begin(), bytes.end());
    if (text.find_first_of(std::string("\0\r", 2)) != std::string::npos) {
        error = "the settings file is not plain text";
        return false;
    }
    std::map<std::string, std::string> values;
    std::istringstream stream(text);
    std::string line;
    while (std::getline(stream, line)) {
        if (line.empty() || line[0] == '#') { continue; }
        const auto at = line.find('=');
        if (at == std::string::npos) { continue; }
        if (!values.emplace(line.substr(0, at), line.substr(at + 1)).second) {
            error = "the settings file repeats a key";
            return false;
        }
    }
    const auto version = values.find(kVersion);
    if (version == values.end() || version->second != "1") {
        error = "unknown settings version";
        return false;
    }
    Settings loaded;
    if (const auto at = values.find(kAccount); at != values.end()) {
        if (!inRange(at->second, kMaxAccountBytes) ||
            at->second.find_first_of("=\r\n") != std::string::npos) {
            error = "the account is not usable";
            return false;
        }
        loaded.account = at->second;
    }
    if (const auto at = values.find(kServer); at != values.end()) {
        if (!inRange(at->second, kMaxUrlBytes)) {
            error = "the server address is too long";
            return false;
        }
        loaded.serverUrl = at->second;
    }
    if (const auto at = values.find(kDirectory); at != values.end()) {
        if (!inRange(at->second, kMaxDirectoryBytes)) {
            error = "the directory is too long";
            return false;
        }
        loaded.directory = at->second;
    }
    if (const auto at = values.find(kEnabled); at != values.end()) {
        if (!parseFlag(at->second, loaded.enabled)) {
            error = "the sync switch is not a flag";
            return false;
        }
    }
    // A configured target has to be one the transport would accept, so a hand-edited file
    // reports the same problem the settings page would.
    if (!loaded.serverUrl.empty()) {
        std::string detail;
        if (!validTarget(loaded, detail)) {
            error = "the configured server is not usable: " + detail;
            return false;
        }
    }
    out = std::move(loaded);
    return true;
}

bool saveSettings(const std::string &path, const Settings &settings, std::string &error) {
    error.clear();
    if (!inRange(settings.account, kMaxAccountBytes) || !inRange(settings.serverUrl, kMaxUrlBytes) ||
        !inRange(settings.directory, kMaxDirectoryBytes)) {
        error = "a setting is too long";
        return false;
    }
    if (settings.account.find_first_of("=\r\n") != std::string::npos ||
        settings.serverUrl.find_first_of("\r\n") != std::string::npos ||
        settings.directory.find_first_of("\r\n") != std::string::npos) {
        error = "a setting contains a line break";
        return false;
    }
    if (!settings.serverUrl.empty()) {
        std::string detail;
        if (!validTarget(settings, detail)) {
            error = "the server address or directory is not usable: " + detail;
            return false;
        }
    }
    std::string text;
    text += std::string(kVersion) + "=1\n";
    text += std::string(kAccount) + "=" + settings.account + "\n";
    text += std::string(kServer) + "=" + settings.serverUrl + "\n";
    text += std::string(kDirectory) + "=" + settings.directory + "\n";
    text += std::string(kEnabled) + "=" + (settings.enabled ? "1" : "0") + "\n";
    std::vector<uint8_t> bytes(text.begin(), text.end());
    return replaceWholeFile(path, bytes, error);
}

bool usableDevice(const std::array<uint8_t, kDeviceBytes> &device) {
    // The same two shapes `chengyin_sync_new` refuses: all zero cannot name a device, and
    // sixteen equal bytes are a placeholder someone copied in by hand.
    uint8_t first = device[0];
    bool same = true;
    bool zero = true;
    for (const auto byte : device) {
        if (byte != first) { same = false; }
        if (byte != 0) { zero = false; }
    }
    return !zero && !same;
}

bool freshDevice(std::array<uint8_t, kDeviceBytes> &out) {
    for (;;) {
        bool ok = false;
#ifdef _WIN32
        ok = BCryptGenRandom(nullptr, out.data(), static_cast<ULONG>(out.size()),
                             BCRYPT_USE_SYSTEM_PREFERRED_RNG) >= 0;
#elif defined(__linux__)
        size_t got = 0;
        while (got < out.size()) {
            const auto count = ::getrandom(out.data() + got, out.size() - got, 0);
            if (count < 0) {
                if (errno == EINTR) { continue; }
                break;
            }
            got += static_cast<size_t>(count);
        }
        ok = got == out.size();
#else
        std::random_device entropy;
        for (auto &byte : out) { byte = static_cast<uint8_t>(entropy()); }
        ok = true;
#endif
        if (!ok) { return false; }
        if (usableDevice(out)) { return true; }
        // A degenerate draw is astronomically unlikely, but looping is cheaper than handing the
        // core an identity it will refuse.
    }
}

bool loadDeviceFile(const std::string &path, std::array<uint8_t, kDeviceBytes> &out,
                    std::string &error) {
    error.clear();
    std::vector<uint8_t> bytes;
    bool missing = false;
    if (!readWholeFile(path, bytes, 4096, missing, error)) { return false; }
    if (missing) {
        if (!freshDevice(out)) {
            error = "no random source is available for a device identity";
            return false;
        }
        return saveDeviceFile(path, out, error);
    }
    if (bytes.size() != kDeviceBytes) {
        // Deliberately not re-minted: the identity names this installation's remote files, so a
        // silent replacement would orphan them. The user is told and can delete the file.
        error = "the device identity file is not 16 bytes";
        return false;
    }
    std::copy(bytes.begin(), bytes.end(), out.begin());
    if (!usableDevice(out)) {
        error = "the device identity file holds a degenerate identity";
        return false;
    }
    return true;
}

bool readDeviceFile(const std::string &path, std::array<uint8_t, kDeviceBytes> &out, bool &present,
                    std::string &error) {
    error.clear();
    present = false;
    std::vector<uint8_t> bytes;
    bool missing = false;
    if (!readWholeFile(path, bytes, 4096, missing, error)) { return false; }
    if (missing) { return true; }
    if (bytes.size() != kDeviceBytes) {
        error = "the device identity file is not 16 bytes";
        return false;
    }
    std::copy(bytes.begin(), bytes.end(), out.begin());
    if (!usableDevice(out)) {
        error = "the device identity file holds a degenerate identity";
        return false;
    }
    present = true;
    return true;
}

bool saveDeviceFile(const std::string &path, const std::array<uint8_t, kDeviceBytes> &device,
                    std::string &error) {
    error.clear();
    if (!usableDevice(device)) {
        error = "refusing to store a degenerate device identity";
        return false;
    }
    const std::vector<uint8_t> bytes(device.begin(), device.end());
    return replaceWholeFile(path, bytes, error);
}

Assessment assess(const Settings &settings, bool credentialReady) {
    Assessment result;
    if (!settings.enabled) {
        result.condition = Condition::Unconfigured;
        result.headline = settings.configured()
                              ? "同步已关闭。学习只保存在本机，不上传也不下载。"
                              : "未启用同步。学习只保存在本机。";
        return result;
    }
    if (!settings.configured()) {
        result.condition = Condition::Unconfigured;
        result.headline = "请先填写 WebDAV 服务地址与账户，并保存凭据。";
        result.needsSettings = true;
        return result;
    }
    std::string detail;
    if (!validTarget(settings, detail)) {
        result.condition = Condition::ConfigurationProblem;
        result.headline = "服务地址或目录无法使用：" + detail;
        result.needsSettings = true;
        return result;
    }
    if (!credentialReady) {
        result.condition = Condition::CredentialProblem;
        result.headline = "尚无可用凭据，或系统凭据库当前锁定。填入密码或解锁后重试。";
        result.needsSettings = true;
        return result;
    }
    result.condition = Condition::Ready;
    result.headline = "已配置，等待同步。";
    return result;
}

Condition conditionForError(const std::string &errorName, bool converged) {
    if (converged || errorName == "ok") { return Condition::Synced; }
    if (errorName == "auth") { return Condition::CredentialProblem; }
    if (errorName == "config" || errorName == "invalid-snapshot") {
        return Condition::ConfigurationProblem;
    }
    if (errorName == "storage") { return Condition::StorageProblem; }
    if (errorName == "transient") { return Condition::Pending; }
    if (errorName == "busy") { return Condition::Syncing; }
    if (errorName == "disabled") { return Condition::Unconfigured; }
    return Condition::Pending;
}

} // namespace sync
} // namespace chengyin
