// SPDX-License-Identifier: GPL-3.0-or-later
//
// Desktop WebDAV transport and background sync (stage 2, MYS-3164).
//
// The merge itself never happens here: every envelope goes through the C ABI
// (`chengyin_profile_merge_sync`, `chengyin_profile_clear_*`), so there is exactly one
// implementation of the semantics. What this file adds is the part the core refuses to own —
// URLs, credentials, retries, a to-do queue that survives a restart, and an atomic commit.
#include "webdav_sync.h"

#include "chengyin_ime.h"
#include "webdav_crypto.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <random>
#include <sstream>
#include <system_error>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <io.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

namespace chengyin {
namespace webdav {
namespace {

#ifdef _WIN32
// Every path this module touches comes from the host as UTF-8 (`userFile` produces UTF-8 bytes
// from a wide path), so on Windows it must be widened explicitly: constructing a
// `std::filesystem::path` or an `ifstream` from a narrow string there reads it in the ANSI code
// page, which silently mangles a profile directory that has a non-ASCII character in it — a
// Chinese user name under C:\Users, for instance — and makes the transport read and write a
// different file from the one the input method uses.
std::wstring widePath(const std::string &path) {
    if (path.empty()) { return std::wstring(); }
    const int needed =
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path.data(), static_cast<int>(path.size()),
                           nullptr, 0);
    if (needed <= 0) { return std::wstring(); }
    std::wstring out(static_cast<size_t>(needed), L'\0');
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path.data(), static_cast<int>(path.size()),
                            out.data(), needed) != needed) {
        return std::wstring();
    }
    return out;
}
std::filesystem::path filePath(const std::string &path) {
    const auto wide = widePath(path);
    return wide.empty() ? std::filesystem::path(path) : std::filesystem::path(wide);
}
#else
std::filesystem::path filePath(const std::string &path) { return std::filesystem::path(path); }
#endif

// The to-do queue file's own magic, so a profile or a sync file can never be mistaken for it.
constexpr char kPendingMagic[8] = {'M', 'S', 'W', 'Y', 'Q', 'U', 'E', '0'};
constexpr uint16_t kPendingVersion = 1;
constexpr size_t kPendingHeader = 8 + 2 + 2 + 4;
// device(16) flags(1) reserved(1) reserved(2) digest(32) profile size(4) profile prefix(16)
constexpr size_t kPendingBody = kDeviceBytes + 1 + 1 + 2 + 32 + 4 + 16;
constexpr size_t kPendingBytes = kPendingHeader + kPendingBody;
constexpr size_t kDigestAt = kPendingHeader + kDeviceBytes + 4;
constexpr size_t kProfileSizeAt = kDigestAt + 32;
constexpr size_t kProfilePrefixAt = kProfileSizeAt + 4;

// v2 stores the complete transaction after the v1 receipt fields.
constexpr size_t kPreviousAt = kPendingBytes + kDeviceBytes;
constexpr size_t kSyncSizeAt = kPreviousAt + 32;
constexpr size_t kPayloadAt = kSyncSizeAt + 4;
constexpr size_t kTransactionLimit = kPayloadAt + 2 * kMaxSnapshotBytes;

// The first byte reserved after the flags records the commit order this write used.
//
// `commit` writes the profile, then the metadata, then this record. That order is what makes the
// record the commit point: a record that landed is proof that both files before it landed, so a
// reader that finds one never has to finish anything. The reverse order -- record first -- cannot
// work, and the second review proved it twice:
//
//   * A reader that finds the record newer than the profile has to decide whether to finish the
//     publish, and the files cannot answer. A clear commits an empty profile; re-learning the word
//     that clear removed reproduces the captured pre-clear bytes exactly. "Interrupted publish" and
//     "learning made after a finished one" are the same bytes, so any rule picks one and loses the
//     other -- one way it wipes learning, the other way it drops an applied clear.
//   * A flag that says "a publish is in flight" makes it worse, not better: a single failed write on
//     the step that clears the flag is indistinguishable from a crash before the first write, so a
//     failed acknowledgement recovers a cleared profile over learning made after it. That is exactly
//     the ENOSPC case the second review recorded (disk 1 -> 0, server export 0 rows).
//
// Writing the record last removes the question instead of answering it. A crash before that write
// leaves the *previous* record, which describes the previous committed state; the profile may be
// newer, which the "profile the queue does not describe" rule already reads as "there is something
// new to upload". Nothing is ever finished on a reader's guess.
//
// A record with `kFormatAt == 0` predates this order (the previous build wrote the record first).
// Such a record keeps the previous content-based recovery -- it is the only signal those bytes offer
// -- and is upgraded on the next committing open. That is the compatibility boundary.
constexpr size_t kFormatAt = kPendingHeader + kDeviceBytes + 1;
constexpr uint8_t kFormatMarker = 1;
constexpr uint8_t kInProgressMarker = 0;

constexpr uint8_t kFlagNeedsUpload = 1;
constexpr uint8_t kFlagClearPending = 2;
constexpr uint8_t kFlagHasDigest = 4;

uint32_t crc32Of(const uint8_t *data, size_t size) {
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
    for (size_t i = 0; i < size; ++i) { crc = table[(crc ^ data[i]) & 0xff] ^ (crc >> 8); }
    return crc ^ 0xffffffffu;
}

void append16(std::vector<uint8_t> &out, uint16_t value) {
    out.push_back(static_cast<uint8_t>(value));
    out.push_back(static_cast<uint8_t>(value >> 8));
}
void append32(std::vector<uint8_t> &out, uint32_t value) {
    for (int i = 0; i < 4; ++i) { out.push_back(static_cast<uint8_t>(value >> (8 * i))); }
}
uint16_t read16(const std::vector<uint8_t> &in, size_t at) {
    return static_cast<uint16_t>(in[at] | (in[at + 1] << 8));
}
uint32_t read32(const std::vector<uint8_t> &in, size_t at) {
    return static_cast<uint32_t>(in[at]) | (static_cast<uint32_t>(in[at + 1]) << 8) |
           (static_cast<uint32_t>(in[at + 2]) << 16) | (static_cast<uint32_t>(in[at + 3]) << 24);
}
// Recomputes the header CRC after an in-place edit of a transaction this store just read.
void sealQueue(std::vector<uint8_t> &pending) {
    const uint32_t crc = crc32Of(pending.data() + kPendingHeader, pending.size() - kPendingHeader);
    for (int i = 0; i < 4; ++i) {
        pending[12 + static_cast<size_t>(i)] = static_cast<uint8_t>(crc >> (8 * i));
    }
}

// One file, replaced atomically: temp in the same directory, flushed, renamed, and (on POSIX)
// the directory flushed so the rename itself survives a power cut.
bool replaceFile(const std::string &path, const uint8_t *data, size_t size, std::string &error) {
    namespace fs = std::filesystem;
    std::error_code code;
    const fs::path target = filePath(path);
    if (target.has_parent_path()) {
        fs::create_directories(target.parent_path(), code);
        if (code) {
            error = "cannot create the profile directory";
            return false;
        }
    }
    const std::string temporary = path + ".tmp";
    {
        std::ofstream out(filePath(temporary), std::ios::binary | std::ios::trunc);
        if (!out) {
            error = "cannot open the temporary file";
            return false;
        }
        if (size != 0) {
            out.write(reinterpret_cast<const char *>(data), static_cast<std::streamsize>(size));
        }
        out.close();
        if (!out) {
            error = "cannot write the temporary file";
            return false;
        }
    }
#ifdef _WIN32
    const auto tmp = fs::path(temporary).wstring();
    HANDLE handle = CreateFileW(tmp.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    bool flushed = handle != INVALID_HANDLE_VALUE && FlushFileBuffers(handle);
    if (handle != INVALID_HANDLE_VALUE) { CloseHandle(handle); }
    if (!flushed || !MoveFileExW(tmp.c_str(), target.wstring().c_str(),
                                 MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        error = "cannot publish the file";
        return false;
    }
#else
    const int fd = ::open(temporary.c_str(), O_RDONLY);
    bool flushed = fd >= 0 && ::fsync(fd) == 0;
    if (fd >= 0) { ::close(fd); }
    if (!flushed) { error = "cannot flush the file"; return false; }
    fs::rename(temporary, target, code);
    if (code) { error = "cannot publish the file"; return false; }
    const auto parent = target.has_parent_path() ? target.parent_path() : fs::path(".");
    const int dir = ::open(parent.c_str(), O_RDONLY | O_DIRECTORY);
    flushed = dir >= 0 && ::fsync(dir) == 0;
    if (dir >= 0) { ::close(dir); }
    if (!flushed) { error = "cannot flush the directory"; return false; }
#endif
    return true;
}

bool readFile(const std::string &path, std::vector<uint8_t> &out, std::string &error,
              size_t limit = kMaxSnapshotBytes) {
    namespace fs = std::filesystem;
    std::error_code code;
    out.clear();
    const bool exists = fs::exists(filePath(path), code);
    if (code) { error = "cannot inspect the local file"; return false; }
    if (!exists) { return true; }
    if (!fs::is_regular_file(filePath(path), code) || code) {
        error = "the local file is not a regular file";
        return false;
    }
    std::ifstream in(filePath(path), std::ios::binary);
    if (!in) {
        error = "cannot read the local file";
        return false;
    }
    in.seekg(0, std::ios::end);
    const std::streamoff size = in.tellg();
    if (size < 0 || static_cast<uint64_t>(size) > limit) {
        error = "the local file is over the size limit";
        return false;
    }
    in.seekg(0, std::ios::beg);
    out.resize(static_cast<size_t>(size));
    if (size != 0) { in.read(reinterpret_cast<char *>(out.data()), size); }
    if (!in && size != 0) {
        error = "cannot read the local file";
        return false;
    }
    return true;
}

// Writes a transaction this store just read back in place: the completion marker or the captured
// digest moved, so the header CRC has to follow. `error` is left empty on success.
bool rewriteQueue(const std::string &path, std::vector<uint8_t> &pending, std::string &error) {
    sealQueue(pending);
    return replaceFile(path, pending.data(), pending.size(), error);
}

// Serialize short local file transactions across service instances and processes.
class StoreLock {
  public:
    bool acquire(const std::string &path, std::string &error) {
        std::error_code ec;
        const auto parent = filePath(path).parent_path();
        if (!parent.empty()) { std::filesystem::create_directories(parent, ec); }
        if (ec) { error = "cannot create profile directory"; return false; }
#ifdef _WIN32
        handle_ = CreateFileW(filePath(path).wstring().c_str(),
                              GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                              nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        OVERLAPPED offset{};
        if (handle_ != INVALID_HANDLE_VALUE &&
            LockFileEx(handle_, LOCKFILE_EXCLUSIVE_LOCK, 0, 1, 0, &offset)) { return true; }
#else
        fd_ = ::open(path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
        if (fd_ >= 0 && ::flock(fd_, LOCK_EX) == 0) { return true; }
#endif
        error = "cannot lock the local state";
        return false;
    }
    ~StoreLock() {
#ifdef _WIN32
        if (handle_ != INVALID_HANDLE_VALUE) { CloseHandle(handle_); }
#else
        if (fd_ >= 0) { ::close(fd_); }
#endif
    }
  private:
#ifdef _WIN32
    HANDLE handle_ = INVALID_HANDLE_VALUE;
#else
    int fd_ = -1;
#endif
};

// Percent-encodes one path segment. Only what RFC 3986 allows inside a segment stays literal,
// so a directory name cannot smuggle a query, a fragment or an extra path.
std::string encodeSegment(const std::string &segment) {
    static const char kHex[] = "0123456789ABCDEF";
    std::string out;
    for (const char raw : segment) {
        const auto byte = static_cast<unsigned char>(raw);
        const bool plain = (byte >= 'A' && byte <= 'Z') || (byte >= 'a' && byte <= 'z') ||
                           (byte >= '0' && byte <= '9') || byte == '-' || byte == '.' ||
                           byte == '_' || byte == '~';
        if (plain) {
            out.push_back(static_cast<char>(byte));
        } else {
            out.push_back('%');
            out.push_back(kHex[byte >> 4]);
            out.push_back(kHex[byte & 0x0f]);
        }
    }
    return out;
}

std::string decodeSegment(const std::string &segment) {
    std::string out;
    for (size_t i = 0; i < segment.size(); ++i) {
        if (segment[i] == '%' && i + 2 < segment.size()) {
            const auto nibble = [](char c) -> int {
                if (c >= '0' && c <= '9') { return c - '0'; }
                if (c >= 'a' && c <= 'f') { return c - 'a' + 10; }
                if (c >= 'A' && c <= 'F') { return c - 'A' + 10; }
                return -1;
            };
            const int high = nibble(segment[i + 1]);
            const int low = nibble(segment[i + 2]);
            if (high >= 0 && low >= 0) {
                out.push_back(static_cast<char>((high << 4) | low));
                i += 2;
                continue;
            }
        }
        out.push_back(segment[i]);
    }
    return out;
}

// `<scheme>://<authority><path>` with no user info, query or fragment.
bool parseHttpsUrl(const std::string &url, std::string &authority, std::string &path) {
    const std::string scheme = "https://";
    if (url.size() <= scheme.size() || !equalsIgnoreCase(url.substr(0, scheme.size()), scheme)) {
        return false;
    }
    const size_t pathAt = url.find('/', scheme.size());
    authority = url.substr(scheme.size(), pathAt == std::string::npos ? std::string::npos
                                                                     : pathAt - scheme.size());
    path = pathAt == std::string::npos ? std::string() : url.substr(pathAt);
    if (authority.empty() || authority.find_first_of("@?#\\\\ \t\r\n") != std::string::npos) {
        return false;
    }
    if (path.find('?') != std::string::npos || path.find('#') != std::string::npos) {
        return false;
    }
    return true;
}

// A directory below the URL prefix: segments, no empty/`.`/`..`, no smuggled separators.
bool splitDirectory(const std::string &directory, std::vector<std::string> &segments) {
    segments.clear();
    if (directory.empty() || directory.front() == '/' || directory.back() == '/') {
        return false;
    }
    size_t at = 0;
    for (;;) {
        const size_t slash = directory.find('/', at);
        const size_t end = slash == std::string::npos ? directory.size() : slash;
        const std::string segment = directory.substr(at, end - at);
        if (segment.empty() || segment == "." || segment == ".." ||
            segment.find('\\') != std::string::npos || segment.find('?') != std::string::npos ||
            segment.find('#') != std::string::npos) {
            return false;
        }
        segments.push_back(segment);
        if (slash == std::string::npos) { break; }
        at = slash + 1;
    }
    return !segments.empty();
}

std::string deviceFileName(const std::array<uint8_t, kDeviceBytes> &device) {
    return hex(device) + ".sync";
}

bool transientStatus(long status) {
    return status == 408 || status == 425 || status == 429 || status == 507 ||
           (status >= 500 && status <= 599);
}

bool success(long status) { return status >= 200 && status <= 299; }

// Extracts the parameters of one `Digest` challenge. Only the fields the answer needs are
// kept; an unsupported algorithm is refused by the caller instead of guessed at.
std::vector<std::pair<std::string, std::string>> parseDigestChallenge(const std::string &value) {
    std::vector<std::pair<std::string, std::string>> out;
    const size_t start = value.find("Digest");
    if (start == std::string::npos) { return out; }
    size_t at = start + 6;
    while (at < value.size()) {
        while (at < value.size() && (value[at] == ' ' || value[at] == ',')) { ++at; }
        const size_t equals = value.find('=', at);
        if (equals == std::string::npos) { break; }
        std::string key = value.substr(at, equals - at);
        while (!key.empty() && (key.back() == ' ' || key.back() == '\t')) { key.pop_back(); }
        at = equals + 1;
        std::string parameter;
        if (at < value.size() && value[at] == '"') {
            ++at;
            while (at < value.size() && value[at] != '"') { parameter.push_back(value[at++]); }
            if (at < value.size()) { ++at; }
        } else {
            while (at < value.size() && value[at] != ',' && value[at] != ' ') {
                parameter.push_back(value[at++]);
            }
        }
        out.emplace_back(key, parameter);
    }
    return out;
}

const std::string *field(const std::vector<std::pair<std::string, std::string>> &fields,
                         const char *name) {
    for (const auto &entry : fields) {
        if (equalsIgnoreCase(entry.first, name)) { return &entry.second; }
    }
    return nullptr;
}

// RFC 7616 with qop=auth, or the older no-qop form. MD5 only, because that is what RFC 2617
// defines and what a WebDAV server offers; anything else is reported as Auth rather than
// guessed at.
bool digestAuthorization(const Credentials &credentials, const std::string &challenge,
                        const std::string &method, const std::string &url, std::string &out) {
    const auto fields = parseDigestChallenge(challenge);
    const std::string *realm = field(fields, "realm");
    const std::string *nonce = field(fields, "nonce");
    const std::string *opaque = field(fields, "opaque");
    const std::string *qop = field(fields, "qop");
    const std::string *algorithm = field(fields, "algorithm");
    if (realm == nullptr || nonce == nullptr) { return false; }
    if (algorithm != nullptr && !equalsIgnoreCase(*algorithm, "MD5")) { return false; }
    // A quote would end the quoted-string early; refuse rather than send a malformed header.
    if (credentials.user.find('"') != std::string::npos ||
        credentials.secret.find('"') != std::string::npos ||
        credentials.user.find('\r') != std::string::npos ||
        credentials.secret.find('\r') != std::string::npos) {
        return false;
    }
    const std::string ha1 = hex(md5(credentials.user + ":" + *realm + ":" + credentials.secret));
    const std::string target = url.substr(url.find('/', sizeof("https://") - 1));
    const std::string ha2 = hex(md5(method + ":" + target));
    std::string response;
    std::string extra;
    if (qop != nullptr && qop->find("auth") != std::string::npos) {
        const std::string counter = "00000001";
        const std::string cnonce = randomHex(16);
        response = hex(md5(ha1 + ":" + *nonce + ":" + counter + ":" + cnonce + ":auth:" + ha2));
        extra = ", qop=auth, nc=" + counter + ", cnonce=\"" + cnonce + "\"";
    } else {
        response = hex(md5(ha1 + ":" + *nonce + ":" + ha2));
    }
    out = "Digest username=\"" + credentials.user + "\", realm=\"" + *realm + "\", nonce=\"" +
          *nonce + "\", uri=\"" + target + "\", response=\"" + response + "\", algorithm=MD5" +
          extra;
    if (opaque != nullptr) { out += ", opaque=\"" + *opaque + "\""; }
    return true;
}

// The scheme word in front of a `WWW-Authenticate` value, lower-cased.
std::string challengeScheme(const std::string &value) {
    size_t at = 0;
    while (at < value.size() && (value[at] == ' ' || value[at] == '\t')) { ++at; }
    std::string scheme;
    while (at < value.size() && value[at] != ' ' && value[at] != '\t') {
        const char c = value[at++];
        scheme.push_back(c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c);
    }
    return scheme;
}

} // namespace

const char *errorName(ErrorKind kind) noexcept {
    switch (kind) {
    case ErrorKind::None: return "ok";
    case ErrorKind::Config: return "config";
    case ErrorKind::Auth: return "auth";
    case ErrorKind::Transient: return "transient";
    case ErrorKind::InvalidSnapshot: return "invalid-snapshot";
    case ErrorKind::Storage: return "storage";
    case ErrorKind::Busy: return "busy";
    case ErrorKind::Disabled: return "disabled";
    }
    return "unknown";
}

void Credentials::wipe() noexcept {
    // volatile, so the stores are not optimised away as dead writes.
    if (!user.empty()) {
        volatile char *bytes = &user[0];
        for (size_t i = 0; i < user.size(); ++i) { bytes[i] = 0; }
    }
    if (!secret.empty()) {
        volatile char *bytes = &secret[0];
        for (size_t i = 0; i < secret.size(); ++i) { bytes[i] = 0; }
    }
    user.clear();
    secret.clear();
}

std::string HttpResponse::header(const std::string &name) const {
    for (const auto &entry : headers) {
        if (equalsIgnoreCase(entry.first, name)) { return entry.second; }
    }
    return std::string();
}

// ---------------------------------------------------------------- round record

namespace {

// A tiny `key=value` file, so a person can read it and a bug report can attach it. Every value is
// written from a fixed word or a counter; nothing the user typed is ever in here.
constexpr char kRoundRecordMagic[] = "ChengyinSyncRound=1\n";
constexpr size_t kMaxRoundRecordBytes = 2048;

void appendCounter(std::string &out, const char *key, size_t value) {
    out += key;
    out += '=';
    out += std::to_string(value);
    out += '\n';
}

} // namespace

bool writeRoundRecord(const std::string &path, const std::array<uint8_t, kDeviceBytes> &device,
                      const std::string &scope, const Status &status, std::string &error) {
    error.clear();
    std::string text = kRoundRecordMagic;
    text += std::string("Device=") + hex(device) + "\n";
    // The relationship the round belongs to. A round of directory A says nothing about directory B
    // under the same account, and a reader asking about B must not be answered with A's.
    text += std::string("Scope=") + scope + "\n";
    text += std::string("Error=") + errorName(status.error) + "\n";
    text += std::string("Converged=") + (status.converged ? "1" : "0") + "\n";
    text += std::string("Uploaded=") + (status.uploaded ? "1" : "0") + "\n";
    text += std::string("CompletedClear=") + (status.completedClear ? "1" : "0") + "\n";
    // No answer at all -- refused, timed out, TLS failed -- is the "断网待传" case, and it is the
    // only one a later reader cannot infer from the queue: a queue is pending whether the server
    // refused the password or was never reached. A round that finished is reachable by definition,
    // so only a failed round with no HTTP status counts.
    const bool unreachable = status.error != ErrorKind::None && status.httpStatus == 0;
    text += std::string("Unreachable=") + (unreachable ? "1" : "0") + "\n";
    appendCounter(text, "PeersListed", status.peersListed);
    appendCounter(text, "PeersMerged", status.peersMerged);
    appendCounter(text, "RowsMerged", status.rowsMerged);
    const std::vector<uint8_t> bytes(text.begin(), text.end());
    return replaceFile(path, bytes.data(), bytes.size(), error);
}

bool readRoundRecord(const std::string &path, const std::string &scope, RoundRecord &out,
                     std::string &error) {
    error.clear();
    out = RoundRecord{};
    std::vector<uint8_t> bytes;
    if (!readFile(path, bytes, error, kMaxRoundRecordBytes)) { return false; }
    if (bytes.empty()) { return true; }
    const std::string text(bytes.begin(), bytes.end());
    if (text.rfind(kRoundRecordMagic, 0) != 0) {
        // A file this build does not recognise is "no record", not damage worth reporting: the
        // record only ever makes a status report richer.
        return true;
    }
    std::map<std::string, std::string> values;
    std::istringstream stream(text);
    std::string line;
    while (std::getline(stream, line)) {
        const auto at = line.find('=');
        if (at == std::string::npos) { continue; }
        values.emplace(line.substr(0, at), line.substr(at + 1));
    }
    const auto flag = [&values](const char *key) {
        const auto at = values.find(key);
        return at != values.end() && at->second == "1";
    };
    const auto counter = [&values](const char *key) -> size_t {
        const auto at = values.find(key);
        if (at == values.end()) { return 0; }
        try {
            return static_cast<size_t>(std::stoull(at->second));
        } catch (...) {
            return 0;
        }
    };
    const auto named = values.find("Error");
    if (named == values.end() || values.find("Device") == values.end()) { return true; }
    // A record written before the scope was part of it names no relationship: it cannot be shown
    // to belong to the one being asked about, so it is not reported. The alternative -- trusting it
    // -- is exactly the cross-scope leak this field removes.
    const auto namedScope = values.find("Scope");
    if (namedScope == values.end() || namedScope->second != scope) { return true; }
    // The identity is written as hex; a record that does not carry one is not this device's.
    const std::string identity = values["Device"];
    if (identity.size() != 2 * kDeviceBytes) { return true; }
    for (size_t i = 0; i < kDeviceBytes; ++i) {
        unsigned value = 0;
        if (std::sscanf(identity.c_str() + 2 * i, "%2x", &value) != 1) { return true; }
        out.device[i] = static_cast<uint8_t>(value);
    }
    out.present = true;
    out.scope = namedScope->second;
    out.error = named->second;
    out.converged = flag("Converged");
    out.uploaded = flag("Uploaded");
    out.completedClear = flag("CompletedClear");
    out.unreachable = flag("Unreachable");
    out.peersListed = counter("PeersListed");
    out.peersMerged = counter("PeersMerged");
    out.rowsMerged = counter("RowsMerged");
    return true;
}

// ---------------------------------------------------------------- FileStore

FileStore::FileStore(std::string profilePath)
    : profilePath_(std::move(profilePath)),
      syncPath_(profilePath_ + ".sync"),
      pendingPath_(profilePath_ + ".sync.pending") {}

size_t FileStore::commits() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return commits_;
}

size_t FileStore::conflicts() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return conflicts_;
}

bool FileStore::load(LocalState &state, std::string &error, Opening opening) {
    std::lock_guard<std::mutex> lock(mutex_);
    StoreLock transaction;
    if (!transaction.acquire(profilePath_ + ".sync.lock", error)) { return false; }
    // The identity an `Identity` caller asserts. It is read before anything else so the gate below
    // can run before the first write.
    const std::array<uint8_t, kDeviceBytes> asserted = state.device;
    state = LocalState{};
    state.device = asserted;
    std::vector<uint8_t> pending;
    if (!readFile(profilePath_, state.profile, error) ||
        !readFile(syncPath_, state.sync, error) ||
        !readFile(pendingPath_, pending, error, kTransactionLimit)) { return false; }
    state.queueRevision = sha256(pending);
    // Finishing an interrupted publish and settling the in-progress flag are both writes, so they
    // are reserved for a caller that is going to write. A status command (`chengyin-sync state`, the
    // settings page) passes `Read` and leaves all three files exactly as it found them.
    const bool mayWrite = opening != Opening::Read;
    bool queueRewriteFailed = false;
    if (!pending.empty()) {
        if (pending.size() < kPendingBytes ||
            std::memcmp(pending.data(), kPendingMagic, sizeof(kPendingMagic)) != 0 ||
            read32(pending, 12) != crc32Of(pending.data() + kPendingHeader,
                                           pending.size() - kPendingHeader)) {
            error = "invalid local sync transaction";
            return false;
        }
        // The identity gate runs before any write, for every opening that carries an identity. A
        // caller may not finish, settle, or rewrite a transaction another installation wrote: such a
        // directory is what a restored backup or a copied profile looks like, and the caller was
        // refused precisely so that copy could be inspected untouched.
        std::memcpy(state.device.data(), pending.data() + kPendingHeader, kDeviceBytes);
        state.hasDevice = true;
        if (opening == Opening::Identity && state.device != asserted) {
            error = "sync metadata belongs to another device identity";
            return false;
        }
        const auto version = read16(pending, 8);
        size_t payloadAt = 0;
        if (version == 2 && pending.size() >= kPayloadAt) {
            payloadAt = kPayloadAt;
        } else if (version != kPendingVersion || pending.size() != kPendingBytes) {
            error = "unknown local sync transaction version";
            return false;
        }
        // The source identity belongs to the generation this transaction describes; a device-only
        // clear draws a new one, so recovering it from the queue is what lets the core open the
        // metadata at all.
        std::copy_n(pending.data() + kPendingBytes, kDeviceBytes, state.source.begin());
        const size_t profileSize = read32(pending, kProfileSizeAt);
        const size_t syncSize = read32(pending, kSyncSizeAt);
        if (payloadAt != 0 &&
            (profileSize > kMaxSnapshotBytes || syncSize > kMaxSnapshotBytes ||
             profileSize + syncSize != pending.size() - payloadAt)) {
            error = "invalid local sync transaction size";
            return false;
        }
        const auto split = pending.begin() + static_cast<std::ptrdiff_t>(payloadAt + profileSize);
        // What this transaction says the files should hold, taken from the queue rather than from
        // the mirrors -- a read-only or refused caller never materializes them.
        std::vector<uint8_t> committedProfile;
        std::vector<uint8_t> committedSync;
        bool unfinished = false;
        if (payloadAt != 0) {
            committedProfile.assign(pending.begin() + static_cast<std::ptrdiff_t>(payloadAt), split);
            committedSync.assign(split, pending.end());
            // Only a record written before the commit order changed can describe an unfinished
            // publish. This build writes the record last, so a record it wrote is proof that the
            // metadata and the profile were already there -- there is nothing to finish, and the
            // profile on disk is whatever the user has now, including learning made after the
            // commit. That is what closes both review cases at once.
            //
            // An older record was written first, so it can be newer than the profile. Its bytes offer
            // exactly one signal, the captured pre-transaction digest, and that signal is ambiguous
            // in the one case that matters (a clear followed by re-learning the same word). The
            // previous behaviour is kept for those bytes, and the recovery upgrades the record so the
            // same directory is judged by the new order from then on.
            const bool commitOrderRecorded = pending[kFormatAt] == kFormatMarker;
            const auto current = sha256(state.profile);
            const bool atPrevious =
                std::equal(current.begin(), current.end(), pending.begin() + kPreviousAt);
            unfinished = !commitOrderRecorded && atPrevious;
        }
        if (mayWrite) {
            if (payloadAt != 0 && state.sync != committedSync) {
                if (!replaceFile(syncPath_, committedSync.data(), committedSync.size(), error)) {
                    return false;
                }
                state.sync = committedSync;
            }
            if (unfinished && state.profile != committedProfile) {
                if (!replaceFile(profilePath_, committedProfile.data(), committedProfile.size(),
                                 error)) {
                    return false;
                }
                state.profile = committedProfile;
            }
            // The publish is settled now: either this open finished it or it was already finished.
            // Clearing the flag -- and stamping the format this build understands -- is a write like
            // any other, so it sits behind the same gate. Doing it here is what keeps a record from
            // being re-judged on later reads against a profile the user has since changed.
            // Stamping the order this build commits in is a write like any other, so it sits behind
            // the same gate. It is what stops an upgraded directory from being judged by the old
            // record-first rule on later reads.
            if (pending[kFormatAt] != kFormatMarker) {
                pending[kFormatAt] = kFormatMarker;
                std::string ignored;
                queueRewriteFailed = !rewriteQueue(pendingPath_, pending, ignored);
            }
        } else {
            // Read-only: answer as a committing open would have left the files, and write nothing.
            if (payloadAt != 0) {
                state.sync = committedSync;
                if (unfinished) { state.profile = committedProfile; }
            }
        }
        const uint8_t flags = pending[kPendingHeader + kDeviceBytes];
        state.pending.needsUpload = (flags & kFlagNeedsUpload) != 0;
        state.pending.clearPending = (flags & kFlagClearPending) != 0;
        state.pending.hasUploadedDigest = (flags & kFlagHasDigest) != 0;
        if (state.pending.hasUploadedDigest) {
            std::memcpy(state.pending.uploadedDigest.data(), pending.data() + kDigestAt, 32);
        }
        // A profile the queue does not describe means a local save landed after the queue was
        // written (a crash between the two renames, or a host save this store did not perform).
        // The safe reading is "there is something new to upload": one redundant write, never a
        // lost confirmation.
        const Digest digest = sha256(state.profile);
        if (profileSize != state.profile.size() ||
            std::memcmp(digest.data(), pending.data() + kProfilePrefixAt, 16) != 0) {
            state.pending.needsUpload = true;
        }
    } else {
        // No transaction at all: there is nothing to recover and nothing that could disagree with
        // the caller's identity, so this is an ordinary first commit -- or a profile that never
        // synced. `hasDevice` stays false: this store has not read an identity from disk, and a
        // caller that wants one either mints it or is told by `readRecordedIdentity`.
        state.hasDevice = false;
        state.pending.needsUpload = !state.profile.empty();
    }
    // Both revisions describe the files as they are on disk now. A commit handed a stale revision
    // would see its own store's rewrite as a concurrent edit and refuse a save that is valid.
    if (!queueRewriteFailed) { state.queueRevision = sha256(pending); }
    state.profileRevision = sha256(state.profile);
    return true;
}

bool FileStore::commit(const LocalState &state, std::string &error) {
    std::lock_guard<std::mutex> lock(mutex_);
    StoreLock transaction;
    if (!transaction.acquire(profilePath_ + ".sync.lock", error)) { return false; }
    std::vector<uint8_t> current, previousQueue;
    if (!readFile(profilePath_, current, error) ||
        !readFile(pendingPath_, previousQueue, error, kTransactionLimit)) { return false; }
    if (sha256(current) != state.profileRevision || sha256(previousQueue) != state.queueRevision) {
        ++conflicts_;
        error = "local learning changed during sync";
        return false;
    }
    if (!state.hasDevice || state.profile.size() > kMaxSnapshotBytes ||
        state.sync.size() > kMaxSnapshotBytes) {
        error = "invalid local state";
        return false;
    }
    std::vector<uint8_t> pending;
    pending.reserve(kPayloadAt + state.profile.size() + state.sync.size());
    pending.insert(pending.end(), kPendingMagic, kPendingMagic + sizeof(kPendingMagic));
    append16(pending, 2);
    append16(pending, 0);
    append32(pending, 0); // CRC, filled in below
    pending.insert(pending.end(), state.device.begin(), state.device.end());
    uint8_t flags = 0;
    if (state.pending.needsUpload) { flags |= kFlagNeedsUpload; }
    if (state.pending.clearPending) { flags |= kFlagClearPending; }
    if (state.pending.hasUploadedDigest) { flags |= kFlagHasDigest; }
    pending.push_back(flags);
    // The publish protocol this record is written under: "this build tracks publishing" and "a
    // publish is in flight". Both are in the record *before* the first rename, so every position a
    // crash can leave behind is a complete, valid record that says which question to ask.
    // Three bytes follow the flags -- one reserved byte and the reserved uint16 -- and the payload
    // digest lands immediately after them. The protocol therefore lives in the first two, and the
    // third stays zero for the layout older builds parse.
    pending.push_back(kFormatMarker);
    pending.push_back(kInProgressMarker);
    pending.push_back(0);
    const auto digest = state.pending.hasUploadedDigest ? state.pending.uploadedDigest
                                                       : std::array<uint8_t, 32>{};
    pending.insert(pending.end(), digest.begin(), digest.end());
    append32(pending, static_cast<uint32_t>(state.profile.size()));
    const Digest profileDigest = sha256(state.profile);
    pending.insert(pending.end(), profileDigest.begin(), profileDigest.begin() + 16);
    pending.insert(pending.end(), state.source.begin(), state.source.end());
    pending.insert(pending.end(), state.profileRevision.begin(), state.profileRevision.end());
    append32(pending, static_cast<uint32_t>(state.sync.size()));
    pending.insert(pending.end(), state.profile.begin(), state.profile.end());
    pending.insert(pending.end(), state.sync.begin(), state.sync.end());
    sealQueue(pending);

    // Write the profile, then the metadata, then the record. The record is the commit point: its
    // presence is proof that both files before it were published, which is why a reader never has to
    // finish a publish and never has to guess from content. See the block at `kFormatAt`.
    //
    // A failure on any step leaves the previous record, which describes the previous committed
    // state. The profile may already hold the new bytes; the "profile the queue does not describe"
    // rule reads that as "there is something new to upload", so nothing is lost -- the next round
    // simply publishes it again.
    //
    // The caller is told the truth except for the last step: replacing the record can still fail
    // after both payload files landed, and reporting that as a failed save would be wrong about the
    // profile. It costs one redundant unlock round trip, never data.
    if (!replaceFile(profilePath_, state.profile.data(), state.profile.size(), error) ||
        !replaceFile(syncPath_, state.sync.data(), state.sync.size(), error)) {
        return false;
    }
    if (!replaceFile(pendingPath_, pending.data(), pending.size(), error)) {
        error.clear();
        ++commits_; // the payload files are published; the record catches up next round
        return true;
    }
    ++commits_;
    return true;
}

// ---------------------------------------------------------------- core handles

namespace {

// Owns the two core handles for one round and hides the two-call size protocol.
class Core final {
  public:
    Core() = default;
    ~Core() { reset(); }
    Core(const Core &) = delete;
    Core &operator=(const Core &) = delete;

    bool open(const LocalState &state, const std::array<uint8_t, kDeviceBytes> &device,
              ErrorKind &error) {
        reset();
        profile_ = chengyin_profile_new(state.profile.empty() ? nullptr : state.profile.data(),
                                        state.profile.size());
        if (profile_ == nullptr) {
            error = ErrorKind::Storage;
            return false;
        }
        if (!state.sync.empty()) {
            sync_ = chengyin_sync_new_binary(state.sync.data(), state.sync.size());
            if (!sync_) { error = ErrorKind::Storage; return false; }
        } else {
            sync_ = chengyin_sync_new(device.data());
        }
        if (sync_ == nullptr) {
            error = ErrorKind::Config;
            return false;
        }
        uint8_t current[kDeviceBytes] = {};
        if (chengyin_sync_device(sync_, current) != 0 ||
            std::memcmp(current, device.data(), kDeviceBytes) != 0) {
            // The metadata belongs to another identity. Adopting it would attribute this
            // device's confirmations to a stranger, so refuse and let the caller reconcile.
            error = ErrorKind::Config;
            return false;
        }
        return true;
    }

    void reset() {
        if (sync_ != nullptr) { chengyin_sync_free(sync_); }
        if (profile_ != nullptr) { chengyin_profile_free(profile_); }
        sync_ = nullptr;
        profile_ = nullptr;
    }

    ChengyinProfile *profile() { return profile_; }
    ChengyinSync *sync() { return sync_; }

    bool exportEnvelope(std::vector<uint8_t> &out) {
        const int32_t size = chengyin_profile_export_sync(profile_, sync_, nullptr, 0);
        if (size <= 0 || static_cast<size_t>(size) > kMaxSnapshotBytes) { return false; }
        out.resize(static_cast<size_t>(size));
        return chengyin_profile_export_sync(profile_, sync_, out.data(), out.size()) == size;
    }
    bool profileBytes(std::vector<uint8_t> &out) {
        const int32_t size = chengyin_profile_binary(profile_, nullptr, 0);
        if (size < 0) { return false; }
        out.resize(static_cast<size_t>(size));
        return size == 0 || chengyin_profile_binary(profile_, out.data(), out.size()) == size;
    }
    bool syncBytes(std::vector<uint8_t> &out) {
        const int32_t size = chengyin_sync_binary(sync_, nullptr, 0);
        if (size <= 0) { return false; }
        out.resize(static_cast<size_t>(size));
        return chengyin_sync_binary(sync_, out.data(), out.size()) == size;
    }

  private:
    ChengyinProfile *profile_ = nullptr;
    ChengyinSync *sync_ = nullptr;
};

} // namespace

// ---------------------------------------------------------------- WebDavClient

WebDavClient::WebDavClient(const SyncConfig &config, HttpTransport &transport)
    : config_(config), transport_(transport) {
    std::string path;
    if (parseHttpsUrl(config_.serverUrl, authority_, path)) {
        prefix_ = path;
        while (!prefix_.empty() && prefix_.back() == '/') { prefix_.pop_back(); }
    }
    splitDirectory(config_.directory, segments_);
}

bool WebDavClient::validate(std::string &detail) const {
    std::string authority;
    std::string path;
    if (!parseHttpsUrl(config_.serverUrl, authority, path)) {
        detail = "the server address must be https://host[:port][/path] with no user info";
        return false;
    }
    std::vector<std::string> segments;
    if (!splitDirectory(config_.directory, segments)) {
        detail = "the remote directory must be relative segments";
        return false;
    }
    if (config_.maxSnapshotBytes == 0 || config_.maxSnapshotBytes > kMaxSnapshotBytes) {
        detail = "the snapshot limit is out of range";
        return false;
    }
    uint8_t first = 0;
    bool same = true;
    bool zero = true;
    for (const uint8_t byte : config_.device) {
        if (first == 0 && byte != 0) { first = byte; }
        if (byte != config_.device[0]) { same = false; }
        if (byte != 0) { zero = false; }
    }
    if (zero || same) {
        detail = "the device identity is degenerate";
        return false;
    }
    return true;
}

void WebDavClient::setCredentials(const Credentials &credentials) { credentials_ = credentials; }

std::string WebDavClient::directoryUrl() const {
    std::string url = "https://" + authority_ + prefix_;
    for (const auto &segment : segments_) { url += "/" + encodeSegment(segment); }
    return url;
}

std::string WebDavClient::devicesUrl() const { return directoryUrl() + "/devices"; }

std::string WebDavClient::deviceUrl(const std::array<uint8_t, kDeviceBytes> &device) const {
    return devicesUrl() + "/" + deviceFileName(device);
}

ErrorKind WebDavClient::classify(const HttpResponse &response) const {
    // An oversized body is not an accident that a retry could fix: the peer's file is beyond
    // what this build will hold, so it is an unusable snapshot.
    if (response.overLimit) { return ErrorKind::InvalidSnapshot; }
    if (response.transportError) { return ErrorKind::Transient; }
    if (response.status == 401 || response.status == 403) { return ErrorKind::Auth; }
    if (success(response.status)) { return ErrorKind::None; }
    if (transientStatus(response.status)) { return ErrorKind::Transient; }
    // 400/404/405/409/412/413/422/… mean the server understood and refused. Retrying the same
    // bytes cannot change that.
    return ErrorKind::Config;
}

ErrorKind WebDavClient::perform(const char *method, const std::string &url,
                                const std::vector<std::pair<std::string, std::string>> &headers,
                                const std::string &body, size_t maxBytes,
                                HttpResponse &response) {
    lastAttempts_ = 0;
    // The authentication exchange has its own budget. Answering a server's challenge is not a
    // retry — every first request to a protected collection is challenged — so letting it spend
    // the transient budget would make a server that both challenges and hiccups fail a round
    // that a second attempt would have completed.
    constexpr unsigned kAuthAttempts = 2;
    unsigned transientAttempts = 0;
    std::chrono::steady_clock::time_point first;
    uint64_t backoff = config_.backoffMs == 0 ? 1 : config_.backoffMs;
    for (;;) {
        // One transient attempt is one complete request, challenge answered or not. The
        // challenge round trip is not a retry, so it does not spend this budget.
        ++transientAttempts;
        lastAttempts_ = transientAttempts;
        ++attempts_;
        std::string authorization;
        bool answered = false;
        for (unsigned authAttempt = 0; authAttempt < kAuthAttempts; ++authAttempt) {
            HttpRequest request;
            request.method = method;
            request.url = url;
            request.body = body;
            request.timeoutMs = config_.timeoutMs;
            request.maxResponseBytes = maxBytes;
            request.authorization = authorization;
            request.headers = headers;
            if (!body.empty()) {
                request.headers.emplace_back("Content-Type", "application/octet-stream");
            }
            response = transport_.perform(request);
            lastStatus_ = response.status;
            if (response.status != 401) { break; }
            const std::string challenge = response.header("WWW-Authenticate");
            if (answered || !credentials_.usable() || challenge.empty()) { break; }
            const std::string scheme = challengeScheme(challenge);
            if (scheme == "basic") {
                authorization = "Basic " + base64(credentials_.user + ":" + credentials_.secret);
                answered = true;
                continue;
            }
            if (scheme == "digest" &&
                digestAuthorization(credentials_, challenge, method, url, authorization)) {
                answered = true;
                continue;
            }
            break;
        }
        // Checked before the success branch: a transport that aborted the body leaves no
        // usable status, and the snapshot is unusable whatever the server was answering.
        if (response.overLimit) { return ErrorKind::InvalidSnapshot; }
        if (response.status == 401) {
            // Either the credential was refused, the challenge was answered and refused again,
            // or the scheme is one this build cannot speak. All are Auth: the user can fix the
            // stored credential, and retrying the same value would only risk a lockout.
            return ErrorKind::Auth;
        }
        const ErrorKind kind = classify(response);
        if (kind != ErrorKind::Transient) { return kind; }
        const auto now = std::chrono::steady_clock::now();
        if (transientAttempts == 1) { first = now; }
        if (transientAttempts >= config_.attempts ||
            now - first >= std::chrono::milliseconds(config_.windowMs)) {
            return ErrorKind::Transient;
        }
        retried_ = true;
        const auto delay = std::min<uint64_t>(backoff, 2000);
        std::this_thread::sleep_for(std::chrono::milliseconds(delay));
        backoff = std::min<uint64_t>(backoff * 2, 2000);
    }
}

ErrorKind WebDavClient::ensureCollections(long &status) {
    std::string url = "https://" + authority_ + prefix_;
    auto collections = segments_;
    collections.emplace_back("devices");
    for (const auto &segment : collections) {
        url += "/" + encodeSegment(segment);
        HttpResponse response;
        const ErrorKind kind = perform("MKCOL", url, std::vector<std::pair<std::string, std::string>>{},
                        std::string(), 4096, response);
        status = response.status;
        // 405 means the collection already exists, which is the ordinary steady state.
        if (kind == ErrorKind::None || response.status == 405) { continue; }
        return kind;
    }
    return ErrorKind::None;
}

ErrorKind WebDavClient::list(std::vector<std::array<uint8_t, kDeviceBytes>> &out, long &status) {
    // A PROPFIND body asks only for the properties this client reads; Depth:1 is what makes the
    // server enumerate the device files.
    const std::string body =
        "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
        "<d:propfind xmlns:d=\"DAV:\"><d:prop>"
        "<d:getcontentlength/><d:resourcetype/>"
        "</d:prop></d:propfind>";
    HttpResponse response;
    // A listing is names, never snapshots, so it has its own small cap.
    const ErrorKind kind =
        perform("PROPFIND", devicesUrl(), {{"Depth", "1"}}, body, 1024 * 1024, response);
    status = response.status;
    if (kind != ErrorKind::None) { return kind; }
    if (response.status != 207) { return ErrorKind::InvalidSnapshot; }
    out.clear();
    const std::string &xml = response.body;
    const auto last = xml.find_last_not_of(" \t\r\n");
    const std::string suffix = "multistatus>";
    if (last == std::string::npos || last + 1 < suffix.size() ||
        xml.compare(last + 1 - suffix.size(), suffix.size(), suffix) != 0) {
        return ErrorKind::InvalidSnapshot;
    }
    size_t at = 0;
    while ((at = xml.find('<', at)) != std::string::npos) {
        const size_t start = ++at;
        const size_t end = xml.find_first_of(" />\t\r\n", start);
        if (end == std::string::npos) { return ErrorKind::InvalidSnapshot; }
        const std::string tag = xml.substr(start, end - start);
        const size_t colon = tag.rfind(':');
        if (tag.substr(colon == std::string::npos ? 0 : colon + 1) != "href") { continue; }
        const size_t openEnd = xml.find('>', end);
        if (openEnd == std::string::npos) { return ErrorKind::InvalidSnapshot; }
        const size_t contentAt = openEnd + 1;
        const std::string closing = "</" + tag + ">";
        const size_t close = xml.find('<', contentAt);
        if (close == std::string::npos || xml.compare(close, closing.size(), closing) != 0) {
            return ErrorKind::InvalidSnapshot;
        }
        at = close + closing.size();
        std::string href = xml.substr(contentAt, close - contentAt);
        // Strip any XML entity the server escaped into the path. A plain array rather than a
        // braced initialiser list: MSVC decides the element type of a mixed list differently
        // from GCC/Clang, and this table must not depend on that.
        static const struct {
            const char *escaped;
            const char *plain;
        } kEntities[] = {{"&amp;", "&"}, {"&lt;", "<"}, {"&gt;", ">"}, {"&quot;", "\""}};
        for (const auto &entity : kEntities) {
            size_t position = 0;
            while ((position = href.find(entity.escaped, position)) != std::string::npos) {
                href.replace(position, std::strlen(entity.escaped), entity.plain);
                position += std::strlen(entity.plain);
            }
        }
        while (!href.empty() && href.back() == '/') { href.pop_back(); }
        const size_t slash = href.find_last_of('/');
        if (slash == std::string::npos) { continue; }
        const std::string name = decodeSegment(href.substr(slash + 1));
        if (name.size() != 32 + 5 || name.compare(name.size() - 5, 5, ".sync") != 0) { continue; }
        std::array<uint8_t, kDeviceBytes> device{};
        bool valid = true;
        for (size_t i = 0; i < kDeviceBytes && valid; ++i) {
            const auto nibble = [](char c) -> int {
                if (c >= '0' && c <= '9') { return c - '0'; }
                if (c >= 'a' && c <= 'f') { return c - 'a' + 10; }
                if (c >= 'A' && c <= 'F') { return c - 'A' + 10; }
                return -1;
            };
            const int high = nibble(name[i * 2]);
            const int low = nibble(name[i * 2 + 1]);
            if (high < 0 || low < 0) {
                valid = false;
                break;
            }
            device[i] = static_cast<uint8_t>((high << 4) | low);
        }
        if (!valid) { continue; }
        if (std::find(out.begin(), out.end(), device) != out.end()) { continue; }
        if (out.size() >= kMaxRemoteDevices + 1) { return ErrorKind::InvalidSnapshot; }
        out.push_back(device);
    }
    return ErrorKind::None;
}

ErrorKind WebDavClient::read(const std::array<uint8_t, kDeviceBytes> &device,
                             std::vector<uint8_t> &out, long &status) {
    out.clear();
    // Read exactly one byte more than the cap: the transport stops there, and this method can
    // then tell "exactly at the limit" from "over it" without ever holding more than the cap.
    HttpResponse response;
    const ErrorKind kind =
        perform("GET", deviceUrl(device), std::vector<std::pair<std::string, std::string>>{},
                std::string(), config_.maxSnapshotBytes + 1, response);
    status = response.status;
    if (kind != ErrorKind::None) { return kind; }
    if (response.body.size() > config_.maxSnapshotBytes) {
        return ErrorKind::InvalidSnapshot;
    }
    out.assign(response.body.begin(), response.body.end());
    return ErrorKind::None;
}

ErrorKind WebDavClient::write(const std::vector<uint8_t> &bytes, long &status) {
    HttpResponse response;
    const ErrorKind kind =
        perform("PUT", deviceUrl(config_.device),
                std::vector<std::pair<std::string, std::string>>{},
                std::string(bytes.begin(), bytes.end()), config_.maxSnapshotBytes + 1, response);
    status = response.status;
    return kind;
}

// ---------------------------------------------------------------- SyncService

namespace {

// `sync_settings.cpp` owns the public predicate, but this module must not depend on it: the
// transport is compiled on its own by the integration fixtures. The rule is the same one
// `chengyin_sync_new` enforces -- all zero and sixteen equal bytes cannot name a device.
bool usableIdentity(const std::array<uint8_t, kDeviceBytes> &device) {
    bool same = true;
    bool zero = true;
    for (const auto byte : device) {
        if (byte != device[0]) { same = false; }
        if (byte != 0) { zero = false; }
    }
    return !zero && !same;
}

// Reads the local triple, checks the identity, and opens the two core handles.
//
// The identity check is unconditional, whichever entry point got here, and it runs inside `load`
// *before* that function writes anything. A caller whose identity disagrees with the one the
// transaction records is looking at another installation's profile -- the shape a shared or
// restored profile directory produces -- and adopting it would attribute this device's
// confirmations to a stranger. Refusing, with a fixed word, is the only safe answer, and the store
// guarantees the refusal changes not one byte of the snapshot it was pointed at.
//
// `callerWrites` is what separates the two kinds of caller: a round or a clear publishes its result
// and so may finish an interrupted publish on the way in; a status summary only reads and must not.
bool openLocal(const std::shared_ptr<LocalStore> &store,
               const std::array<uint8_t, kDeviceBytes> &device, LocalState &state, Core &core,
               ErrorKind &error, std::string &summary, bool callerWrites = true) {
    if (!store) {
        error = ErrorKind::Config;
        summary = "no local store";
        return false;
    }
    if (!usableIdentity(device)) {
        // Every entry point that commits has to name the installation it commits for, and this is
        // also what `Config` reports on the settings page. The host mints and persists one at the
        // first commit for a scope, so reaching this with nothing is a caller asking to write
        // unattributed learning.
        error = ErrorKind::Config;
        summary = "no installation identity to commit under";
        return false;
    }
    // The identity travels into `load` so its gate can run before the first write.
    state.device = device;
    state.hasDevice = true;
    std::string detail;
    if (!store->load(state, detail,
                     callerWrites ? Opening::Identity : Opening::Read)) {
        // A refusal is a configuration answer, not a storage failure: the snapshot is intact and the
        // caller has to change something (its identity, or which profile it pointed at).
        error = detail == "sync metadata belongs to another device identity" ? ErrorKind::Config
                                                                           : ErrorKind::Storage;
        summary = "cannot read local files: " + detail;
        return false;
    }
    if (state.hasDevice && state.device != device) {
        error = ErrorKind::Config;
        summary = "device identity changed; reconcile the stored identity first";
        return false;
    }
    state.device = device;
    state.hasDevice = true;
    if (state.source == decltype(state.source){}) { state.source = device; }
    if (!core.open(state, state.source, error)) {
        summary = error == ErrorKind::Config
                      ? "sync metadata belongs to another device identity"
                      : "cannot load the local profile";
        return false;
    }
    return true;
}

} // namespace

SyncService::SyncService(SyncConfig config, std::shared_ptr<LocalStore> store,
                         std::shared_ptr<HttpTransport> transport)
    : config_(std::move(config)), store_(std::move(store)), transport_(std::move(transport)) {
    if (transport_ == nullptr) { transport_ = makePlatformTransport(config_.caBundlePath); }
}

SyncService::~SyncService() { stop(); clearCredentials(); }

void SyncService::start() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (worker_.joinable() || transport_ == nullptr) { return; }
    stopping_ = false;
    cancelling_ = false;
    requested_ = enabled_;
    worker_ = std::thread([this] { run(); });
}

void SyncService::stop() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopping_ = true;
        cancelling_ = true;
    }
    wake_.notify_all();
    if (worker_.joinable()) { worker_.join(); }
}

void SyncService::run() {
    uint64_t delay = 200;
    for (;;) {
        {
            std::unique_lock<std::mutex> lock(mutex_);
            wake_.wait(lock, [this] { return stopping_ || requested_; });
            if (stopping_) {
                requested_ = false;
                return;
            }
            requested_ = false;
            running_ = true;
        }
        const Status status = round();
        publish(status);
        {
            std::unique_lock<std::mutex> lock(mutex_);
            running_ = false;
            if (enabled_ && (status.error == ErrorKind::Transient || status.error == ErrorKind::Busy)) {
                wake_.wait_for(lock, std::chrono::milliseconds(delay),
                               [this] { return stopping_ || requested_ || !enabled_; });
                requested_ = enabled_ && !stopping_;
                delay = std::min<uint64_t>(delay * 2, 30000);
            } else {
                delay = 200;
            }
        }
    }
}

bool SyncService::request() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!enabled_ || stopping_ || requested_) { return false; }
        requested_ = true;
    }
    wake_.notify_all();
    return true;
}

void SyncService::publish(const Status &status) {
    std::function<void(const Status &)> observer;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        status_ = status;
        hasStatus_ = true;
        statusConsumed_ = false;
        if (status.error == ErrorKind::Busy || status.error == ErrorKind::Disabled) {
            // A cancelled or switched-off round is not an outcome anyone can act on: reporting it
            // would make the persisted record say "the last round failed" for a shutdown.
            return;
        }
        ++counters_.rounds;
        if (status.error != ErrorKind::None) {
            ++counters_.failed;
        } else {
            if (status.uploaded) { ++counters_.uploaded; }
            counters_.merged += status.peersMerged;
            counters_.rejected += status.peersRejected;
        }
        observer = roundObserverHook_;
    }
    // Called with no lock held: the host writes it down, and a host lock taken from inside this
    // module's mutex would order the two the wrong way round.
    if (observer) { observer(status); }
}

bool SyncService::poll(Status &out) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!hasStatus_ || statusConsumed_) { return false; }
    out = status_;
    statusConsumed_ = true;
    return true;
}

Status SyncService::peek() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return status_;
}

void SyncService::setCredentials(Credentials credentials) {
    std::lock_guard<std::mutex> lock(mutex_);
    credentials_.wipe();
    credentials_ = std::move(credentials);
    credentialsAvailable_ = credentials_.usable();
    credentialProvider_ = {};
    if (enabled_ && worker_.joinable()) { requested_ = true; wake_.notify_one(); }
}

void SyncService::setMergeObserverHook(std::function<void()> hook) {
    std::lock_guard<std::mutex> lock(mutex_);
    mergeObserverHook_ = std::move(hook);
}

void SyncService::setRoundObserverHook(std::function<void(const Status &)> hook) {
    std::lock_guard<std::mutex> lock(mutex_);
    roundObserverHook_ = std::move(hook);
}

void SyncService::setCredentialProvider(std::function<Credentials()> provider) {
    std::lock_guard<std::mutex> lock(mutex_);
    credentials_.wipe();
    credentialsAvailable_ = false;
    credentialProvider_ = std::move(provider);
    if (enabled_ && worker_.joinable()) { requested_ = true; wake_.notify_one(); }
}

void SyncService::clearCredentials() {
    std::lock_guard<std::mutex> lock(mutex_);
    credentials_.wipe();
    credentialsAvailable_ = false;
    credentialProvider_ = {};
}

void SyncService::setEnabled(bool enabled) {
    std::lock_guard<std::mutex> lock(mutex_);
    enabled_ = enabled;
    requested_ = enabled && worker_.joinable();
    cancelling_ = !enabled || stopping_;
    wake_.notify_all();
}

bool SyncService::enabled() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return enabled_;
}

bool SyncService::busy() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return running_ || requested_;
}

SyncService::Counters SyncService::counters() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return counters_;
}

namespace {
// A round's cancellation checkpoint. Placed before every step that is about to do real work, so
// an unload waits for at most the request already in flight instead of the whole retry schedule.
Status cancelled() {
    Status status;
    status.error = ErrorKind::Busy;
    status.summary = "sync cancelled";
    return status;
}
} // namespace

Status SyncService::round() {
    std::unique_lock<std::mutex> oneRound(roundMutex_, std::try_to_lock);
    if (!oneRound.owns_lock()) { return cancelled(); }
    Status status;
    std::function<Credentials()> provider;
    Credentials credentials;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!enabled_) {
            status.error = ErrorKind::Disabled;
            status.summary = "sync disabled";
            return status;
        }
        provider = credentialProvider_;
        if (!provider && !credentialsAvailable_) {
            status.error = ErrorKind::Auth;
            status.summary = "no stored credential";
            return status;
        }
        credentials = credentials_;
    }
    if (provider) { credentials = provider(); }
    if (!credentials.usable()) { status.error = ErrorKind::Auth; return status; }
    struct Wipe {
        Credentials &value;
        ~Wipe() { value.wipe(); }
    } wipe{credentials};

    if (transport_ == nullptr) {
        status.error = ErrorKind::Config;
        status.summary = "no HTTPS transport in this build";
        return status;
    }
    // Validate before any I/O, so a typo in the server address cannot cost a round trip.
    {
        WebDavClient probe(config_, *transport_);
        std::string detail;
        if (!probe.validate(detail)) {
            status.error = ErrorKind::Config;
            status.summary = "configuration rejected: " + detail;
            return status;
        }
    }

    LocalState state;
    Core core;
    ErrorKind coreError = ErrorKind::None;
    uint64_t revision;
    {
        std::lock_guard<std::mutex> lock(localMutex_);
        revision = localRevision_;
        if (!openLocal(store_, config_.device, state, core, coreError, status.summary)) {
            status.error = coreError;
            return status;
        }
    }

    auto activeConfig = config_;
    activeConfig.device = state.source;
    WebDavClient client(activeConfig, *transport_);
    client.setCredentials(credentials);
    client.beginRound();

    if (cancelling_) { return cancelled(); }

    // 1. The collections. A first sync on an empty server creates them; 405 means they were
    //    already there, which is the ordinary steady state.
    long httpStatus = 0;
    ErrorKind kind = client.ensureCollections(httpStatus);
    if (kind != ErrorKind::None) {
        status.error = kind;
        status.httpStatus = httpStatus;
        status.retried = client.retried();
        status.attempts = client.attempts();
        status.summary = std::string("collection setup failed: ") + errorName(kind);
        return status;
    }

    if (cancelling_) { return cancelled(); }

    // 2. What the remote holds.
    std::vector<std::array<uint8_t, kDeviceBytes>> devices;
    kind = client.list(devices, httpStatus);
    if (kind != ErrorKind::None) {
        status.error = kind;
        status.httpStatus = httpStatus;
        status.retried = client.retried();
        status.attempts = client.attempts();
        status.summary = std::string("listing peers failed: ") + errorName(kind);
        return status;
    }
    status.peersListed = devices.size();

    // 3. Read each peer's envelope. This device's own upload is read too: comparing its bytes
    //    with the ones about to be sent is what turns a lost acknowledgement into "already
    //    uploaded" instead of a second write.
    std::vector<std::vector<uint8_t>> envelopes;
    std::vector<uint8_t> ownRemote;
    bool ownRemoteRead = false;
    for (const auto &device : devices) {
        if (cancelling_) { return cancelled(); }
        std::vector<uint8_t> bytes;
        const ErrorKind read = client.read(device, bytes, httpStatus);
        if (read != ErrorKind::None) {
            ++status.peersRejected;
            status.error = read;
            status.httpStatus = httpStatus;
            status.retried = client.retried();
            status.attempts = client.attempts();
            status.summary = std::string("snapshot read failed: ") + errorName(read);
            return status;
        }
        if (device == state.source) {
            ownRemote = std::move(bytes);
            ownRemoteRead = true;
        } else {
            // A reset creates a new origin. All its confirmations are independent
            // of every remote origin, even if this is their first exchange. Register
            // an empty exchange before importing history, regardless of listing order.
            if (state.source != state.device) {
                Core peer;
                std::vector<uint8_t> empty;
                if (!peer.open(LocalState{}, device, status.error) || !peer.exportEnvelope(empty) ||
                    chengyin_profile_merge_sync(core.profile(), core.sync(), empty.data(),
                                                empty.size()) < 0) {
                    status.error = ErrorKind::InvalidSnapshot;
                    return status;
                }
            }
            envelopes.push_back(std::move(bytes));
        }
    }

    if (cancelling_) { return cancelled(); }

    // 4. A clear that happened while disconnected is completed now, against the remote content
    //    that predates it. The core's generation rule keeps a retry from swallowing a
    //    confirmation a peer made after the clear.
    if (state.pending.clearPending && !envelopes.empty()) {
        for (const auto &envelope : envelopes) {
            if (chengyin_profile_complete_clear_sync(core.profile(), core.sync(), envelope.data(),
                                                     envelope.size()) < 0) {
                ++status.peersRejected;
                status.error = ErrorKind::InvalidSnapshot;
                return status;
            }
        }
    }

    // 5. Fold every peer in. Merging is idempotent, so a repeated envelope is a no-op and this
    //    step is safe to re-run after any failure.
    for (const auto &envelope : envelopes) {
        const int32_t merged = chengyin_profile_merge_sync(core.profile(), core.sync(),
                                                          envelope.data(), envelope.size());
        if (merged >= 0) {
            ++status.peersMerged;
            status.rowsMerged += static_cast<size_t>(merged);
        } else {
            // Refused whole (corrupt, contradictory, or this profile is at capacity), so
            // nothing changed and the local archive is still exactly as the user left it.
            ++status.peersRejected;
            status.error = ErrorKind::InvalidSnapshot;
            return status;
        }
    }

    if (cancelling_) { return cancelled(); }

    // 6. Upload this device's envelope, unless the remote already holds exactly these bytes.
    std::vector<uint8_t> exported;
    if (!core.exportEnvelope(exported)) {
        status.error = ErrorKind::Storage;
        status.summary = "cannot export the local snapshot";
        return status;
    }
    const Digest digest = sha256(exported);
    const bool alreadyRemote = ownRemoteRead && sha256(ownRemote) == digest;
    if (!alreadyRemote) {
        kind = client.write(exported, httpStatus);
        status.retried = status.retried || client.retried();
        status.attempts = client.attempts();
        status.httpStatus = httpStatus;
        if (kind != ErrorKind::None) {
            status.error = kind;
            status.summary = std::string("upload failed: ") + errorName(kind);
            return status;
        }
    }
    status.uploaded = true;

    // 7. Publish: profile, metadata and the to-do queue in one commit. A conflict means the
    //    host saved learning while this round ran; its save wins and the round's result is
    //    dropped, which is exactly what preserves a confirmation made during an upload.
    std::vector<uint8_t> profileBytes;
    std::vector<uint8_t> syncBytes;
    if (!core.profileBytes(profileBytes) || !core.syncBytes(syncBytes)) {
        status.error = ErrorKind::Storage;
        status.summary = "cannot serialize the merged state";
        return status;
    }
    state.profile = std::move(profileBytes);
    state.sync = std::move(syncBytes);
    state.pending.needsUpload = false;
    const bool completedClear = state.pending.clearPending;
    state.pending.clearPending = false;
    state.pending.uploadedDigest = digest;
    state.pending.hasUploadedDigest = true;
    std::string detail;
    {
        std::lock_guard<std::mutex> guard(localMutex_);
        if (revision != localRevision_ || cancelling_) { return cancelled(); }
        if (!store_->commit(state, detail)) {
            status.error = detail == "local learning changed during sync" ? ErrorKind::Busy : ErrorKind::Storage;
            status.summary = "cannot commit the sync result";
            return status;
        }
    }

    status.completedClear = completedClear;
    status.converged = true;
    status.summary = "sync ok";
    // A committed round whose content actually moved tells the host that readers it owns are now
    // holding a stale snapshot: rows folded in from a peer, or a clear another device issued and
    // this round just completed. `rowsMerged` counts only the folds, so the clear has to be named
    // separately — a clear removes rows and merges none, which is exactly a round that matters and
    // would otherwise be silent. A completely unchanged round reports neither and stays silent, so
    // an idle installation does not churn its readers every cadence tick.
    //
    // The hook is fetched and called with no lock of this module's held -- the commit above has
    // already released `localMutex_` -- because it is the host's callback and it may take its own
    // locks. Calling it from inside `localMutex_` would order this module's local mutex against a
    // host mutex that could be held in the opposite order.
    if (status.rowsMerged != 0 || completedClear) {
        std::function<void()> hook;
        {
            std::lock_guard<std::mutex> guard(mutex_);
            hook = mergeObserverHook_;
        }
        if (hook) { hook(); }
    }
    return status;
}

// ---------------------------------------------------------------- clear

ClearOutcome SyncService::clearThisDeviceOnly() { return clear(false); }

ClearOutcome SyncService::clearLocalLearning() { return clear(enabled()); }

ClearOutcome SyncService::clear(bool synchronized) {
    std::lock_guard<std::mutex> lock(localMutex_);
    ClearOutcome outcome;
    LocalState state;
    Core core;
    std::string detail;
    // The clear names the identity the host commits under, and `openLocal` checks it against the one
    // the transaction already records. Whether sync is on decides what happens to the remote, never
    // whether the local half is allowed to run -- an installation that never configured sync is
    // exactly where the local half matters most.
    if (!openLocal(store_, config_.device, state, core, outcome.error, detail)) { return outcome; }
    if (synchronized) {
        if (chengyin_profile_clear_sync(core.profile(), core.sync()) < 0) {
            outcome.error = ErrorKind::Storage;
            return outcome;
        }
    } else {
        // Retire this copy. Published history remains available at its original URL.
        // The new source records independent confirmations, including the same word.
        //
        // The retired source has to be an identity the core has not already seen, because the core
        // refuses one that is already in play: a copy cannot be retired in favour of itself. A
        // fresh draw satisfies that for every shape of the transaction -- no metadata yet (the
        // handle is then built from the committed identity), metadata naming the original source,
        // or metadata naming a previous clear's source.
        std::random_device entropy;
        for (auto &byte : state.source) { byte = static_cast<uint8_t>(entropy()); }
        if (chengyin_profile_reset_local_source(core.profile(), core.sync(), state.source.data()) < 0) {
            outcome.error = ErrorKind::Storage;
            return outcome;
        }
        // The receipt belonged to the retired source. A prior synchronized clear
        // still has to reach the server, even after one or more local-only resets.
        state.pending.hasUploadedDigest = false;
        state.pending.uploadedDigest = {};
    }
    if (!core.profileBytes(state.profile) || !core.syncBytes(state.sync)) {
        outcome.error = ErrorKind::Storage;
        return outcome;
    }
    state.pending.needsUpload = true;
    state.pending.clearPending = state.pending.clearPending || synchronized;
    if (!store_->commit(state, detail)) { outcome.error = ErrorKind::Storage; return outcome; }
    ++localRevision_;
    outcome.applied = true;
    outcome.pending = state.pending;
    if (synchronized) { request(); }
    return outcome;
}

RoundSummary SyncService::summarize(const std::array<uint8_t, kDeviceBytes> &device) {
    RoundSummary summary;
    LocalState state;
    Core core;
    ErrorKind error = ErrorKind::None;
    std::string detail;
    // The same entry point the clear uses, so a status command reports on the transaction this
    // device actually wrote and refuses to summarise another installation's.
    //
    // It opens under the identity gate, not read-only: a status command is where an interrupted
    // publish is normally finished, and the queue it reports on has to be the finished one or the
    // answer is stale. The gate is what makes that safe -- a snapshot whose transaction records
    // another installation is refused before the first write, so the copy the second review pointed
    // at keeps every byte of all three files.
    if (!openLocal(store_, device, state, core, error, detail)) { return summary; }
    summary.recorded = state.hasDevice;
    summary.device = state.device;
    summary.clearPending = state.pending.clearPending;
    summary.acknowledged = state.pending.hasUploadedDigest && !state.pending.clearPending;
    if (state.pending.needsUpload) { ++summary.pendingRounds; }
    if (state.pending.clearPending) { ++summary.pendingRounds; }
    return summary;
}

} // namespace webdav
} // namespace chengyin
