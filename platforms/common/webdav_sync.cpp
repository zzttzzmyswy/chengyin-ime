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
#include <unistd.h>
#endif

namespace chengyin {
namespace webdav {
namespace {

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

constexpr uint8_t kFlagNeedsUpload = 1;
constexpr uint8_t kFlagClearPending = 2;
constexpr uint8_t kFlagHasDigest = 4;

uint32_t crc32Of(const uint8_t *data, size_t size) {
    static uint32_t table[256];
    static bool ready = false;
    if (!ready) {
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t value = i;
            for (int bit = 0; bit < 8; ++bit) {
                value = (value & 1) ? 0xedb88320u ^ (value >> 1) : value >> 1;
            }
            table[i] = value;
        }
        ready = true;
    }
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

// One file, replaced atomically: temp in the same directory, flushed, renamed, and (on POSIX)
// the directory flushed so the rename itself survives a power cut.
bool replaceFile(const std::string &path, const uint8_t *data, size_t size, std::string &error) {
    namespace fs = std::filesystem;
    std::error_code code;
    const fs::path target(path);
    if (target.has_parent_path()) {
        fs::create_directories(target.parent_path(), code);
        if (code) {
            error = "cannot create the profile directory";
            return false;
        }
    }
    const std::string temporary = path + ".tmp";
    {
        std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
        if (!out) {
            error = "cannot open the temporary file";
            return false;
        }
        if (size != 0) {
            out.write(reinterpret_cast<const char *>(data), static_cast<std::streamsize>(size));
        }
        out.flush();
        if (!out) {
            error = "cannot write the temporary file";
            return false;
        }
    }
#ifdef _WIN32
    {
        const std::wstring wide(temporary.begin(), temporary.end());
        const HANDLE handle = CreateFileW(wide.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                                          OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle != INVALID_HANDLE_VALUE) {
            FlushFileBuffers(handle);
            CloseHandle(handle);
        }
    }
#else
    const int descriptor = ::open(temporary.c_str(), O_RDONLY);
    if (descriptor >= 0) {
        ::fsync(descriptor);
        ::close(descriptor);
    }
#endif
    fs::rename(temporary, target, code);
    if (code) {
        error = "cannot replace the target file";
        return false;
    }
#ifndef _WIN32
    if (target.has_parent_path()) {
        const int directory = ::open(target.parent_path().c_str(), O_RDONLY | O_DIRECTORY);
        if (directory >= 0) {
            ::fsync(directory);
            ::close(directory);
        }
    }
#endif
    return true;
}

bool readFile(const std::string &path, std::vector<uint8_t> &out, std::string &error) {
    namespace fs = std::filesystem;
    std::error_code code;
    out.clear();
    if (!fs::exists(path, code) || code) { return true; }
    if (!fs::is_regular_file(path, code) || code) {
        error = "the local file is not a regular file";
        return false;
    }
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        error = "cannot read the local file";
        return false;
    }
    in.seekg(0, std::ios::end);
    const std::streamoff size = in.tellg();
    if (size < 0 || static_cast<uint64_t>(size) > kMaxSnapshotBytes) {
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

bool fileExists(const std::string &path) {
    std::error_code code;
    return std::filesystem::exists(path, code) && !code;
}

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
    if (authority.empty() || authority.find('@') != std::string::npos ||
        authority.find(' ') != std::string::npos) {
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
    const std::string ha2 = hex(md5(method + ":" + url));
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
          *nonce + "\", uri=\"" + url + "\", response=\"" + response + "\", algorithm=MD5" +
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

bool FileStore::load(LocalState &state, std::string &error) {
    std::lock_guard<std::mutex> lock(mutex_);
    state = LocalState{};
    if (!readFile(profilePath_, state.profile, error)) { return false; }
    if (!readFile(syncPath_, state.sync, error)) { return false; }
    std::vector<uint8_t> pending;
    if (!readFile(pendingPath_, pending, error)) { return false; }
    loadedProfile_ = state.profile;
    loaded_ = true;

    if (pending.size() == kPendingBytes &&
        std::memcmp(pending.data(), kPendingMagic, sizeof(kPendingMagic)) == 0 &&
        read16(pending, 8) == kPendingVersion &&
        read32(pending, 12) ==
            crc32Of(pending.data() + kPendingHeader, kPendingBytes - kPendingHeader)) {
        std::memcpy(state.device.data(), pending.data() + kPendingHeader, kDeviceBytes);
        state.hasDevice = true;
        const uint8_t flags = pending[kPendingHeader + kDeviceBytes];
        state.pending.needsUpload = (flags & kFlagNeedsUpload) != 0;
        state.pending.clearPending = (flags & kFlagClearPending) != 0;
        state.pending.hasUploadedDigest = (flags & kFlagHasDigest) != 0;
        if (state.pending.hasUploadedDigest) {
            std::memcpy(state.pending.uploadedDigest.data(), pending.data() + kDigestAt, 32);
        }
        const uint32_t profileSize = read32(pending, kProfileSizeAt);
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
        // An absent queue means "nothing known to be pending"; a damaged one is discarded and
        // the profile itself is still exactly as the user left it.
        state.pending = LocalState::Pending{};
        state.pending.needsUpload = fileExists(profilePath_) && !state.profile.empty();
    }
    return true;
}

bool FileStore::commit(const LocalState &state, std::string &error) {
    std::lock_guard<std::mutex> lock(mutex_);
    // Nothing may be published over a save this store did not make. The round's result is
    // dropped; merging is idempotent, so the next round recomputes it and the confirmation the
    // host just wrote is never overwritten.
    if (loaded_) {
        std::vector<uint8_t> current;
        std::string ignored;
        if (readFile(profilePath_, current, ignored) && current != loadedProfile_) {
            ++conflicts_;
            error = "local learning changed during sync";
            return false;
        }
    }
    if (!state.hasDevice) {
        error = "no device identity";
        return false;
    }
    std::vector<uint8_t> pending;
    pending.reserve(kPendingBytes);
    pending.insert(pending.end(), kPendingMagic, kPendingMagic + sizeof(kPendingMagic));
    append16(pending, kPendingVersion);
    append16(pending, 0);
    append32(pending, 0); // CRC, filled in below
    pending.insert(pending.end(), state.device.begin(), state.device.end());
    uint8_t flags = 0;
    if (state.pending.needsUpload) { flags |= kFlagNeedsUpload; }
    if (state.pending.clearPending) { flags |= kFlagClearPending; }
    if (state.pending.hasUploadedDigest) { flags |= kFlagHasDigest; }
    pending.push_back(flags);
    pending.push_back(0);
    append16(pending, 0);
    const auto digest = state.pending.hasUploadedDigest ? state.pending.uploadedDigest
                                                       : std::array<uint8_t, 32>{};
    pending.insert(pending.end(), digest.begin(), digest.end());
    append32(pending, static_cast<uint32_t>(state.profile.size()));
    const Digest profileDigest = sha256(state.profile);
    pending.insert(pending.end(), profileDigest.begin(), profileDigest.begin() + 16);
    const uint32_t crc = crc32Of(pending.data() + kPendingHeader, pending.size() - kPendingHeader);
    for (int i = 0; i < 4; ++i) {
        pending[12 + static_cast<size_t>(i)] = static_cast<uint8_t>(crc >> (8 * i));
    }

    // Queue and metadata first, profile last: a crash between them leaves a profile older than
    // its queue's remembered size, which `load` reconciles by re-uploading.
    if (!replaceFile(pendingPath_, pending.data(), pending.size(), error)) { return false; }
    if (!state.sync.empty() &&
        !replaceFile(syncPath_, state.sync.data(), state.sync.size(), error)) {
        return false;
    }
    if (!replaceFile(profilePath_, state.profile.data(), state.profile.size(), error)) {
        return false;
    }
    loadedProfile_ = state.profile;
    loaded_ = true;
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
            // Damaged or unknown metadata costs only the next merge's deduplication; the
            // profile itself is still valid, so a fresh handle is the right fallback.
            sync_ = chengyin_sync_new_binary(state.sync.data(), state.sync.size());
        }
        if (sync_ == nullptr) { sync_ = chengyin_sync_new(device.data()); }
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
    if (response.transportError && response.status == 0) { return ErrorKind::Transient; }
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
        if (success(response.status)) { return ErrorKind::None; }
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
    const std::vector<std::string> urls = {directoryUrl(), devicesUrl()};
    for (const auto &url : urls) {
        HttpResponse response;
        const ErrorKind kind = perform("MKCOL", url, std::vector<std::pair<std::string, std::string>>{},
                        std::string(), 4096, response);
        status = response.status;
        // 405 means the collection already exists, which is the ordinary steady state.
        if (kind == ErrorKind::None || response.status == 405) { continue; }
        if (kind == ErrorKind::Config && response.status == 404) {
            // A missing parent on a plain WebDAV server. Report the first missing level rather
            // than guessing how deep to create.
            return ErrorKind::Config;
        }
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
    // A server that answers 200 with a plain body instead of 207 is treated as a listing too:
    // the href scan below is the same either way.
    if (response.status != 207 && !success(response.status)) { return ErrorKind::Config; }

    // The response is a multistatus of `<...:href>` elements. The namespace prefix is chosen by
    // the server (`<d:href>`, `<D:href>`, `<lp1:href>` all occur), so the scan keys on the local
    // name rather than on one spelling. Only the file names directly inside `devices/` are
    // taken, and only ones shaped like `<32 hex>.sync`; anything else in the collection is
    // ignored, so a stray file cannot become a peer.
    out.clear();
    const std::string &xml = response.body;
    const std::string local = ":href>";
    size_t at = 0;
    for (;;) {
        const size_t found = xml.find(local, at);
        if (found == std::string::npos) { break; }
        // The byte before `:href>` must belong to a prefix, not be a stray colon in text.
        if (found == 0) { break; }
        const size_t open = xml.rfind('<', found);
        if (open == std::string::npos || open >= found) { break; }
        const size_t contentAt = found + local.size();
        // The closing tag repeats the same prefix.
        const std::string prefix = xml.substr(open + 1, found - open - 1);
        const std::string closing = "</" + prefix + ":href>";
        const size_t close = xml.find(closing, contentAt);
        if (close == std::string::npos) { break; }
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
        if (out.size() >= kMaxRemoteDevices) { break; }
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

// Reads the local triple, checks the identity, and opens the two core handles.
bool openLocal(const std::shared_ptr<LocalStore> &store,
               const std::array<uint8_t, kDeviceBytes> &device, LocalState &state, Core &core,
               ErrorKind &error, std::string &summary) {
    if (!store) {
        error = ErrorKind::Config;
        summary = "no local store";
        return false;
    }
    std::string detail;
    if (!store->load(state, detail)) {
        error = ErrorKind::Storage;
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
    if (!core.open(state, device, error)) {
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

SyncService::~SyncService() { stop(); }

void SyncService::start() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (worker_.joinable() || transport_ == nullptr) { return; }
    stopping_ = false;
    cancelling_ = false;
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
            std::lock_guard<std::mutex> lock(mutex_);
            running_ = false;
        }
    }
}

bool SyncService::request() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!enabled_ || stopping_ || running_ || requested_) { return false; }
        requested_ = true;
    }
    wake_.notify_all();
    return true;
}

void SyncService::publish(const Status &status) {
    std::lock_guard<std::mutex> lock(mutex_);
    status_ = status;
    hasStatus_ = true;
    statusConsumed_ = false;
    if (status.error == ErrorKind::Busy || status.error == ErrorKind::Disabled) { return; }
    ++counters_.rounds;
    if (status.error != ErrorKind::None) {
        ++counters_.failed;
        return;
    }
    if (status.uploaded) { ++counters_.uploaded; }
    counters_.merged += status.peersMerged;
    counters_.rejected += status.peersRejected;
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
}

void SyncService::clearCredentials() {
    std::lock_guard<std::mutex> lock(mutex_);
    credentials_.wipe();
    credentialsAvailable_ = false;
}

void SyncService::setEnabled(bool enabled) {
    std::lock_guard<std::mutex> lock(mutex_);
    enabled_ = enabled;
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
    Status status;
    Credentials credentials;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!enabled_) {
            status.error = ErrorKind::Disabled;
            status.summary = "sync disabled";
            return status;
        }
        if (!credentialsAvailable_) {
            status.error = ErrorKind::Auth;
            status.summary = "no stored credential";
            return status;
        }
        credentials = credentials_;
    }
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
    if (!openLocal(store_, config_.device, state, core, coreError, status.summary)) {
        status.error = coreError;
        return status;
    }

    WebDavClient client(config_, *transport_);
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
        if (device == config_.device) {
            if (read == ErrorKind::None) {
                ownRemote = std::move(bytes);
                ownRemoteRead = true;
            } else if (read == ErrorKind::Auth || read == ErrorKind::Config) {
                status.error = read;
                status.httpStatus = httpStatus;
                status.summary = std::string("reading the local upload failed: ") + errorName(read);
                return status;
            }
            continue;
        }
        if (read == ErrorKind::None) {
            envelopes.push_back(std::move(bytes));
            continue;
        }
        if (read == ErrorKind::Auth || read == ErrorKind::Config) {
            // A credential problem or a server that refuses reads is not a per-peer accident:
            // continuing would fold a partial view and then upload over it.
            status.error = read;
            status.httpStatus = httpStatus;
            status.retried = client.retried();
            status.attempts = client.attempts();
            status.summary = std::string("reading a peer failed: ") + errorName(read);
            return status;
        }
        // Transient or invalid: this peer is skipped for this round, which stays otherwise
        // useful. A retry next round is enough; a permanent defect keeps being counted.
        ++status.peersRejected;
    }

    if (cancelling_) { return cancelled(); }

    // 4. A clear that happened while disconnected is completed now, against the remote content
    //    that predates it. The core's generation rule keeps a retry from swallowing a
    //    confirmation a peer made after the clear.
    if (state.pending.clearPending && !envelopes.empty()) {
        for (const auto &envelope : envelopes) {
            chengyin_profile_complete_clear_sync(core.profile(), core.sync(), envelope.data(),
                                                envelope.size());
        }
        status.completedClear = true;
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
    state.pending.clearPending = false;
    state.pending.uploadedDigest = digest;
    state.pending.hasUploadedDigest = true;
    std::string detail;
    if (!store_->commit(state, detail)) {
        status.error = ErrorKind::Storage;
        status.summary = "local learning changed during sync; will retry";
        return status;
    }

    status.converged = true;
    status.summary = "sync ok";
    return status;
}

// ---------------------------------------------------------------- clear

namespace {

// One clear: the core bumps the generation once and empties the profile, then each envelope
// read at this moment widens that same boundary. Calling `complete_clear` per envelope rather
// than `clear_covering` over the union keeps the generation at exactly one increment, so a peer
// cannot read two clear generations out of one user action.
void applyClear(Core &core, const std::vector<std::vector<uint8_t>> &published) {
    chengyin_profile_clear_sync(core.profile(), core.sync());
    for (const auto &envelope : published) {
        chengyin_profile_complete_clear_sync(core.profile(), core.sync(), envelope.data(),
                                            envelope.size());
    }
}

} // namespace

ClearOutcome SyncService::clearThisDeviceOnly() {
    // No request is issued, so the peer and the remote are untouched *now*. The boundary is
    // still recorded locally, which is what makes a later re-enable converge instead of
    // resurrecting what the user just cleared: the next round uploads an envelope whose
    // generation is higher than anything a peer still holds, so the peer discards its own
    // older copy rather than folding it back in.
    ClearOutcome outcome;
    LocalState state;
    Core core;
    std::string summary;
    ErrorKind error = ErrorKind::None;
    if (!openLocal(store_, config_.device, state, core, error, summary)) {
        outcome.error = error;
        return outcome;
    }
    applyClear(core, {});
    outcome.applied = true;
    std::vector<uint8_t> profileBytes;
    std::vector<uint8_t> syncBytes;
    if (!core.profileBytes(profileBytes) || !core.syncBytes(syncBytes)) {
        outcome.error = ErrorKind::Storage;
        return outcome;
    }
    state.profile = std::move(profileBytes);
    state.sync = std::move(syncBytes);
    state.pending.needsUpload = true;
    state.pending.clearPending = false;
    std::string detail;
    if (!store_->commit(state, detail)) {
        outcome.error = ErrorKind::Storage;
        return outcome;
    }
    return outcome;
}

ClearOutcome SyncService::clearLocalLearning() {
    if (!enabled()) { return clearThisDeviceOnly(); }

    ClearOutcome outcome;
    Credentials credentials;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        credentials = credentials_;
    }
    struct Wipe {
        Credentials &value;
        ~Wipe() { value.wipe(); }
    } wipe{credentials};

    LocalState state;
    Core core;
    ErrorKind coreError = ErrorKind::None;
    std::string summary;
    if (!openLocal(store_, config_.device, state, core, coreError, summary)) {
        outcome.error = coreError;
        return outcome;
    }

    // What the remote publishes at this instant. Best effort by design: a clear must never wait
    // for the network, so an offline clear applies now and leaves the marker the next round
    // consumes. Every failure here — no credential, no transport, unreachable server, refused
    // credential — is therefore silent and shows up as `remoteCovered == false`.
    std::vector<std::vector<uint8_t>> published;
    if (transport_ != nullptr && credentials.usable()) {
        WebDavClient client(config_, *transport_);
        client.setCredentials(credentials);
        std::string detail;
        long httpStatus = 0;
        std::vector<std::array<uint8_t, kDeviceBytes>> devices;
        if (client.validate(detail) && client.list(devices, httpStatus) == ErrorKind::None) {
            for (const auto &device : devices) {
                if (device == config_.device) { continue; }
                std::vector<uint8_t> bytes;
                if (client.read(device, bytes, httpStatus) == ErrorKind::None) {
                    published.push_back(std::move(bytes));
                }
            }
        }
    }

    applyClear(core, published);
    outcome.applied = true;
    outcome.remoteCovered = !published.empty();
    outcome.peersRead = published.size();

    std::vector<uint8_t> profileBytes;
    std::vector<uint8_t> syncBytes;
    if (!core.profileBytes(profileBytes) || !core.syncBytes(syncBytes)) {
        outcome.error = ErrorKind::Storage;
        return outcome;
    }
    state.profile = std::move(profileBytes);
    state.sync = std::move(syncBytes);
    state.pending.needsUpload = true;
    // Offline: the same clear still has to reach records this device never downloaded, and that
    // can only happen once the remote is readable again.
    state.pending.clearPending = !outcome.remoteCovered;
    std::string detail;
    if (!store_->commit(state, detail)) {
        outcome.error = ErrorKind::Storage;
        return outcome;
    }
    return outcome;
}

} // namespace webdav
} // namespace chengyin
