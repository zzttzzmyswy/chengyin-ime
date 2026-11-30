// SPDX-License-Identifier: GPL-3.0-or-later
//
// The parts of the desktop sync module that need no network: URL and configuration validation,
// the published hash test vectors, the challenge parser, and the crash-recovery rules of the
// local store. This is what the Windows CI runner can execute (no WebDAV server, no TLS), while
// the full two-device exchange runs end to end on Linux through `tests/webdav_sync_e2e.sh`.
#include "webdav_crypto.h"
#include "webdav_sync.h"

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <algorithm>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace chengyin::webdav;

namespace {

int failures = 0;
int checks = 0;

void check(bool ok, const char *what) {
    ++checks;
    if (!ok) {
        ++failures;
        std::printf("FAIL %s\n", what);
    }
}

#define CHECK(condition) check((condition), #condition)

std::array<uint8_t, kDeviceBytes> identity(uint8_t seed) {
    std::array<uint8_t, kDeviceBytes> id{};
    for (size_t i = 0; i < id.size(); ++i) { id[i] = static_cast<uint8_t>(seed + i); }
    return id;
}

bool writeAll(const std::string &path, const std::vector<uint8_t> &bytes) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) { return false; }
    if (!bytes.empty()) {
        out.write(reinterpret_cast<const char *>(bytes.data()),
                  static_cast<std::streamsize>(bytes.size()));
    }
    return static_cast<bool>(out);
}

std::vector<uint8_t> readAll(const std::string &path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) { return {}; }
    return std::vector<uint8_t>(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

// The byte after the flags records the commit order: header(16)+device(16)+flags(1).
constexpr size_t kFormatByte = 8 + 2 + 2 + 4 + 16 + 1;

// Rebuilds a queue as a build that committed *record-first* would have left it: the order byte is
// clear, so a reader falls back to the content test. This is the only shape that can describe an
// unfinished publish now, and it is what the boundaries below restore.
std::vector<uint8_t> recordFirstQueue(std::vector<uint8_t> queue) {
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
    queue[kFormatByte] = 0;
    uint32_t crc = 0xffffffffu;
    for (size_t i = 16; i < queue.size(); ++i) { crc = table[(crc ^ queue[i]) & 0xff] ^ (crc >> 8); }
    crc ^= 0xffffffffu;
    for (int i = 0; i < 4; ++i) { queue[12 + static_cast<size_t>(i)] = static_cast<uint8_t>(crc >> (8 * i)); }
    return queue;
}

struct NoTransport final : HttpTransport {
    HttpResponse perform(const HttpRequest &) override {
        HttpResponse response;
        response.transportError = true;
        response.error = "no transport in this test";
        return response;
    }
};

// A transport that answers from a script. It records what it was sent, so a test can assert the
// exact `Authorization` header the shared layer produced — the only way to cover the challenge
// exchange without a live server, and the reason both desktop backends behave identically.
struct ScriptedTransport final : HttpTransport {
    struct Reply {
        long status = 200;
        std::string body;
        std::vector<std::pair<std::string, std::string>> headers;
        bool transportError = false;
        bool overLimit = false;
        std::string error;
    };
    std::vector<Reply> replies;
    std::vector<HttpRequest> seen;
    size_t next = 0;

    // Named builders: a reply carries several booleans, and a positional initialiser list is
    // exactly how a regression ends up asserting the wrong one.
    static Reply answer(long status, std::string body = "") {
        Reply reply;
        reply.status = status;
        reply.body = std::move(body);
        return reply;
    }
    static Reply challenge(long status, std::string header) {
        Reply reply;
        reply.status = status;
        reply.headers.emplace_back("WWW-Authenticate", std::move(header));
        return reply;
    }
    static Reply failure(std::string error) {
        Reply reply;
        reply.status = 0;
        reply.transportError = true;
        reply.error = std::move(error);
        return reply;
    }
    static Reply capped() {
        Reply reply;
        reply.status = 0;
        reply.overLimit = true;
        reply.error = "response over the size limit";
        return reply;
    }

    HttpResponse perform(const HttpRequest &request) override {
        seen.push_back(request);
        HttpResponse response;
        if (next >= replies.size()) {
            response.transportError = true;
            response.error = "no more replies";
            return response;
        }
        const Reply &reply = replies[next++];
        response.status = reply.status;
        response.body = reply.body;
        response.headers = reply.headers;
        response.transportError = reply.transportError;
        response.overLimit = reply.overLimit;
        response.error = reply.error;
        return response;
    }
};

} // namespace

int main(int argc, char **argv) {
    if (argc == 3) {
        HttpRequest request;
        request.url = argv[2];
        request.method = "GET";
        const auto response = makePlatformTransport("")->perform(request);
        if (std::string(argv[1]) == "--trusted") {
            return !response.transportError && response.status == 401 ? 0 : 1;
        }
        if (std::string(argv[1]) == "--untrusted") {
            return response.transportError && response.status == 0 ? 0 : 1;
        }
        return 2;
    }
    // -------------------------------------------------------------- hashes
    // Published test vectors: the transport's upload receipt is only meaningful if the digest
    // is the standard one.
    {
        CHECK(hex(md5(std::string(""))) == "d41d8cd98f00b204e9800998ecf8427e");
        CHECK(hex(md5(std::string("abc"))) == "900150983cd24fb0d6963f7d28e17f72");
        CHECK(hex(md5(std::string("The quick brown fox jumps over the lazy dog"))) ==
              "9e107d9d372bb6826bd81d3542a419d6");
        CHECK(hex(sha256(std::vector<uint8_t>{})) ==
              "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
        const std::string abc = "abc";
        CHECK(hex(sha256(reinterpret_cast<const uint8_t *>(abc.data()), abc.size())) ==
              "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
        CHECK(hex(sha256(std::vector<uint8_t>(
                  reinterpret_cast<const uint8_t *>("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq"),
                  reinterpret_cast<const uint8_t *>("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq") + 56))) ==
              "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
        CHECK(base64(std::string("abc")) == "YWJj");
        CHECK(base64(std::string("ab")) == "YWI=");
        CHECK(base64(std::string("a")) == "YQ==");
        CHECK(equalsIgnoreCase("Digest", "dIGEST"));
        CHECK(!equalsIgnoreCase("Digest", "Digests"));
    }

    // -------------------------------------------------------------- configuration
    {
        NoTransport transport;
        SyncConfig config;
        config.serverUrl = "https://dav.example/prefix";
        config.device = identity(1);
        WebDavClient client(config, transport);
        std::string detail;
        CHECK(client.validate(detail));
        // The exact layouts the card specifies: `<base>/chengyin/v1/devices/<id>.sync`.
        CHECK(client.directoryUrl() == "https://dav.example/prefix/chengyin/v1");
        CHECK(client.devicesUrl() == "https://dav.example/prefix/chengyin/v1/devices");
        const std::string expected = "https://dav.example/prefix/chengyin/v1/devices/" +
                                     hex(identity(1)) + ".sync";
        CHECK(client.deviceUrl(identity(1)) == expected);

        // Anything but HTTPS, and anything that hides a credential in the URL, is refused.
        for (const char *bad : {"http://dav.example/", "ftp://dav.example/", "dav.example/",
                                "https://user:pass@dav.example/", "https://dav.example/?x=1",
                                "https:///nohost"}) {
            SyncConfig other;
            other.serverUrl = bad;
            other.device = identity(1);
            WebDavClient probe(other, transport);
            std::string why;
            CHECK(!probe.validate(why));
            CHECK(!why.empty());
        }
        // A directory cannot escape the prefix or smuggle a second path.
        for (const char *bad : {"/absolute", "trailing/", "a//b", "a/../b", "a?x=1", "a#f",
                                "a\\b", "."}) {
            SyncConfig other;
            other.serverUrl = "https://dav.example/";
            other.device = identity(1);
            other.directory = bad;
            WebDavClient probe(other, transport);
            std::string why;
            CHECK(!probe.validate(why));
        }
        // A copied installation that kept a degenerate identity is refused rather than silently
        // sharing another device's file.
        {
            SyncConfig other;
            other.serverUrl = "https://dav.example/";
            other.device = std::array<uint8_t, kDeviceBytes>{};
            WebDavClient probe(other, transport);
            std::string why;
            CHECK(!probe.validate(why));
            other.device.fill(0x5a);
            WebDavClient flat(other, transport);
            CHECK(!flat.validate(why));
        }
        // Every URL this client builds stays on https.
        CHECK(client.deviceUrl(identity(9)).rfind("https://", 0) == 0);
    }

    // -------------------------------------------------------------- challenge exchange
    {
        SyncConfig config;
        config.serverUrl = "https://dav.example/";
        config.device = identity(6);

        // Basic: the challenge is answered with the base64 pair, and the request is re-sent.
        {
            ScriptedTransport transport;
            transport.replies.push_back(ScriptedTransport::challenge(401, "Basic realm=\"test\""));
            transport.replies.push_back(ScriptedTransport::answer(
                207, "<d:multistatus xmlns:d=\"DAV:\"></d:multistatus>"));
            WebDavClient client(config, transport);
            client.setCredentials(Credentials{"user", "secret"});
            std::vector<std::array<uint8_t, kDeviceBytes>> devices;
            long status = 0;
            CHECK(client.list(devices, status) == ErrorKind::None);
            CHECK(transport.seen.size() == 2u);
            CHECK(transport.seen[0].authorization.empty());
            CHECK(transport.seen[1].authorization == "Basic " + base64(std::string("user:secret")));
            // The retried request is the same PROPFIND, not a GET.
            CHECK(transport.seen[1].method == "PROPFIND");
            CHECK(std::find(transport.seen[1].headers.begin(), transport.seen[1].headers.end(),
                            std::make_pair(std::string("Depth"), std::string("1"))) !=
                  transport.seen[1].headers.end());
        }

        // Digest: the published RFC 7616 example, with a cnonce this client generates.
        {
            ScriptedTransport transport;
            transport.replies.push_back(ScriptedTransport::challenge(
                401,
                "Digest realm=\"testrealm@host.com\", qop=\"auth\", algorithm=MD5, "
                "nonce=\"dcd98b7102dd2f0e8b11d0f600bfb0c093\", "
                "opaque=\"5ccc069c403ebaf9f0171e9517f40e41\""));
            transport.replies.push_back(ScriptedTransport::answer(200, "ok"));
            SyncConfig digestConfig = config;
            digestConfig.serverUrl = "https://host/dir/index.html";
            WebDavClient client(digestConfig, transport);
            client.setCredentials(Credentials{"Mufasa", "Circle Of Life"});
            std::vector<uint8_t> body;
            long status = 0;
            CHECK(client.read(identity(7), body, status) == ErrorKind::None);
            CHECK(transport.seen.size() == 2u);
            CHECK(transport.seen[1].authorization.rfind("Digest ", 0) == 0);
            // The response hash is computed over the published HA1/HA2 with this client's own
            // cnonce, so it must be a valid 32-hex value rather than the published constant.
            const std::string &auth = transport.seen[1].authorization;
            const size_t response = auth.find("response=\"");
            CHECK(response != std::string::npos);
            if (response != std::string::npos) {
                const std::string value = auth.substr(response + 10, 32);
                CHECK(value.size() == 32u);
                CHECK(value.find_first_not_of("0123456789abcdef") == std::string::npos);
            }
            CHECK(auth.find("cnonce=\"") != std::string::npos);
            CHECK(auth.find("nc=00000001") != std::string::npos);
        }

        // A challenge this build cannot answer (SHA-256) is Auth, with no second request.
        {
            ScriptedTransport transport;
            transport.replies.push_back(ScriptedTransport::challenge(
                401, "Digest realm=\"r\", qop=\"auth\", algorithm=SHA-256, nonce=\"n\""));
            transport.replies.push_back(ScriptedTransport::answer(200, "ok"));
            WebDavClient client(config, transport);
            client.setCredentials(Credentials{"user", "secret"});
            std::vector<std::array<uint8_t, kDeviceBytes>> devices;
            long status = 0;
            CHECK(client.list(devices, status) == ErrorKind::Auth);
            CHECK(transport.seen.size() == 1u);
        }

        // A wrong credential is answered once and then reported, never retried blind.
        {
            ScriptedTransport transport;
            for (int i = 0; i < 8; ++i) {
                transport.replies.push_back(
                    ScriptedTransport::challenge(401, "Basic realm=\"test\""));
            }
            WebDavClient client(config, transport);
            client.setCredentials(Credentials{"user", "wrong"});
            std::vector<std::array<uint8_t, kDeviceBytes>> devices;
            long status = 0;
            CHECK(client.list(devices, status) == ErrorKind::Auth);
            CHECK(transport.seen.size() == 2u); // the unauthenticated try and one answer
            CHECK(!client.retried());
        }

        // With no credential at all, a challenge is Auth immediately — there is nothing to try.
        {
            ScriptedTransport transport;
            transport.replies.push_back(
                ScriptedTransport::challenge(401, "Basic realm=\"test\""));
            WebDavClient client(config, transport);
            std::vector<std::array<uint8_t, kDeviceBytes>> devices;
            long status = 0;
            CHECK(client.list(devices, status) == ErrorKind::Auth);
            CHECK(transport.seen.size() == 1u);
        }

        // A listing is read from any namespace prefix the server chose, and only `.sync` names
        // become peers.
        {
            const std::string hexId = hex(identity(8));
            ScriptedTransport transport;
            transport.replies.push_back(ScriptedTransport::answer(
                207,
                "<?xml version=\"1.0\"?><D:multistatus xmlns:D=\"DAV:\">"
                "<D:response><D:href>/chengyin/v1/devices/</D:href></D:response>"
                "<D:response><D:href>/chengyin/v1/devices/" + hexId + ".sync</D:href></D:response>"
                "<D:response><D:href>/chengyin/v1/devices/notes.txt</D:href></D:response>"
                "<D:response><D:href>/chengyin/v1/devices/abc.sync</D:href></D:response>"
                "<D:response><D:href>/chengyin/v1/devices/" + hexId + ".sync.tmp</D:href></D:response>"
                "</D:multistatus>"));
            WebDavClient client(config, transport);
            client.setCredentials(Credentials{"user", "secret"});
            std::vector<std::array<uint8_t, kDeviceBytes>> devices;
            long status = 0;
            CHECK(client.list(devices, status) == ErrorKind::None);
            CHECK(devices.size() == 1u);
            if (devices.size() == 1u) { CHECK(devices[0] == identity(8)); }
        }

        // A 404 on the collection is a configuration problem, not a transient one.
        {
            ScriptedTransport transport;
            transport.replies.push_back(ScriptedTransport::answer(404));
            WebDavClient client(config, transport);
            client.setCredentials(Credentials{"user", "secret"});
            std::vector<std::array<uint8_t, kDeviceBytes>> devices;
            long status = 0;
            CHECK(client.list(devices, status) == ErrorKind::Config);
        }

        // An oversized body is an unusable snapshot, not a transient failure: retrying would
        // download the same too-large file again. This is what keeps one hostile peer file from
        // spending a retry budget and from being mistaken for "you are offline".
        {
            ScriptedTransport transport;
            for (int i = 0; i < 4; ++i) {
                transport.replies.push_back(ScriptedTransport::capped());
            }
            WebDavClient client(config, transport);
            client.setCredentials(Credentials{"user", "secret"});
            std::vector<uint8_t> bytes;
            long status = 0;
            CHECK(client.read(identity(9), bytes, status) == ErrorKind::InvalidSnapshot);
            // No retry: one request, because the same bytes cannot become small.
            CHECK(transport.seen.size() == 1u);
            CHECK(!client.retried());
        }

        // A transient 503 is retried within the bound and then reported, with no state change.
        {
            ScriptedTransport transport;
            config.attempts = 2;
            config.backoffMs = 1;
            for (int i = 0; i < 8; ++i) {
                transport.replies.push_back(ScriptedTransport::answer(503));
            }
            WebDavClient client(config, transport);
            client.setCredentials(Credentials{"user", "secret"});
            std::vector<std::array<uint8_t, kDeviceBytes>> devices;
            long status = 0;
            CHECK(client.list(devices, status) == ErrorKind::Transient);
            CHECK(transport.seen.size() == 2u);
            CHECK(client.retried());
            // The counter is the round's, not the last request's: two challenge round trips per
            // request plus the retry all count.
            CHECK(client.attempts() == 2u);
        }
    }

    // -------------------------------------------------------------- local store
    {
        const fs::path directory =
            fs::temp_directory_path() /
            ("chengyin-webdav-unit-" + std::to_string(static_cast<unsigned long long>(
                                          std::chrono::steady_clock::now().time_since_epoch().count())));
        fs::remove_all(directory);
        fs::create_directories(directory);
        const std::string profilePath = (directory / "profile.bin").string();
        FileStore store(profilePath);

        // A store with no files starts from nothing and has nothing to upload.
        LocalState state;
        std::string error;
        CHECK(store.load(state, error));
        CHECK(!state.hasDevice);
        CHECK(!state.pending.needsUpload);
        CHECK(state.profile.empty());

        // A commit writes all three parts, and a reload returns them exactly.
        const std::vector<uint8_t> profile = {'M', 'S', 'W', 'Y', 'U', 'S', 'R', '2', 1, 2, 3};
        const std::vector<uint8_t> metadata = {'M', 'S', 'W', 'Y', 'S', 'Y', 'N', '0', 7};
        state.profile = profile;
        state.sync = metadata;
        state.device = identity(3);
        state.hasDevice = true;
        state.pending.needsUpload = true;
        state.pending.clearPending = true;
        state.pending.uploadedDigest = sha256(profile);
        state.pending.hasUploadedDigest = true;
        CHECK(store.commit(state, error));
        CHECK(store.commits() == 1u);

        LocalState reloaded;
        CHECK(store.load(reloaded, error));
        CHECK(reloaded.profile == profile);
        CHECK(reloaded.sync == metadata);
        CHECK(reloaded.hasDevice);
        CHECK(reloaded.device == identity(3));
        CHECK(reloaded.pending.needsUpload);
        CHECK(reloaded.pending.clearPending);
        CHECK(reloaded.pending.hasUploadedDigest);
        CHECK(reloaded.pending.uploadedDigest == sha256(profile));

        // A profile written behind the store's back is a conflict, not something to overwrite:
        // this is what keeps a confirmation the host saved during an upload.
        {
            FileStore fresh(profilePath);
            LocalState loaded;
            CHECK(fresh.load(loaded, error));
            writeAll(profilePath, std::vector<uint8_t>{'l', 'o', 'c', 'a', 'l'});
            LocalState next = loaded;
            next.profile = profile;
            CHECK(!fresh.commit(next, error));
            CHECK(fresh.conflicts() == 1u);
            // The host's save is still the file on disk.
            CHECK(readAll(profilePath) == (std::vector<uint8_t>{'l', 'o', 'c', 'a', 'l'}));
        }

        // Corruption may hide a pending clear. Refuse it and preserve the profile.
        {
            const auto goodQueue = readAll(store.pendingPath());
            writeAll((directory / "profile.bin").string(), profile);
            writeAll((directory / "profile.bin.sync.pending").string(),
                     std::vector<uint8_t>{'g', 'a', 'r', 'b', 'a', 'g', 'e'});
            FileStore recovered(profilePath);
            LocalState loaded;
            CHECK(!recovered.load(loaded, error));
            CHECK(readAll(profilePath) == profile);
            CHECK(readAll(store.pendingPath()).size() == 7u);
            CHECK(writeAll(store.pendingPath(), goodQueue));
        }

        // A profile that no longer matches the queue's remembered size (a crash between the two
        // renames) also means "there is something new to upload".
        {
            LocalState committed;
            FileStore writer(profilePath);
            CHECK(writer.load(committed, error));
            committed.device = identity(4);
            committed.hasDevice = true;
            committed.pending = LocalState::Pending{};
            committed.profile = profile;
            committed.pending.needsUpload = false;
            CHECK(writer.commit(committed, error));
            writeAll(profilePath, std::vector<uint8_t>(profile.begin(), profile.end() - 1));
            FileStore after(profilePath);
            LocalState loaded;
            CHECK(after.load(loaded, error));
            CHECK(loaded.pending.needsUpload);
        }

        // Restore the durable bytes at each rename boundary in a fresh directory.
        // Both the pending clear and the upload receipt belong to the selected generation.
        LocalState before;
        CHECK(store.load(before, error));
        const auto oldQueue = readAll(store.pendingPath());
        LocalState after = before;
        after.profile = {8, 9};
        after.sync = {3, 4, 5};
        after.pending.clearPending = true;
        after.pending.hasUploadedDigest = true;
        after.pending.uploadedDigest = sha256(after.profile);
        CHECK(store.commit(after, error));
        const auto newQueue = readAll(store.pendingPath());
        // `commit` writes profile, metadata, then record, so the *record* is the commit point. A
        // boundary is therefore described by a record-first queue -- the shape an older build could
        // leave mid-publish -- with the payload files at whatever stage the crash reached.
        const auto openQueue = recordFirstQueue(newQueue);
        for (unsigned stage = 0; stage <= 3; ++stage) {
            const auto cut = directory / std::to_string(stage);
            fs::create_directories(cut);
            FileStore restarted((cut / "profile").string());
            CHECK(writeAll(restarted.pendingPath(), stage >= 1 ? openQueue : oldQueue));
            CHECK(writeAll(restarted.syncPath(), stage >= 2 ? after.sync : before.sync));
            CHECK(writeAll(restarted.profilePath(), stage >= 3 ? after.profile : before.profile));
            LocalState result;
            CHECK(restarted.load(result, error));
            const auto &expected = stage == 0 ? before : after;
            CHECK(result.profile == expected.profile);
            CHECK(result.sync == expected.sync);
            CHECK(result.pending == expected.pending);
            CHECK(readAll(restarted.profilePath()) == expected.profile);
            // A committing open stamps the order it commits in, so the next read is judged by it.
            CHECK(readAll(restarted.pendingPath())[kFormatByte] == 1u);
        }

        // Force each real temporary write to fail, then reopen without the obstruction. `commit`
        // writes profile, metadata, record, so a failure on either payload file is reported and
        // leaves the previous record -- the previous committed state -- in place. The profile may
        // already hold the new bytes; that is read as "something to upload", never as a lost clear.
        for (unsigned stage = 0; stage < 2; ++stage) {
            const auto cut = directory / ("failure-" + std::to_string(stage));
            fs::create_directories(cut);
            FileStore writer((cut / "profile").string());
            CHECK(writeAll(writer.pendingPath(), oldQueue));
            CHECK(writeAll(writer.syncPath(), before.sync));
            CHECK(writeAll(writer.profilePath(), before.profile));
            LocalState next;
            CHECK(writer.load(next, error));
            next.profile = after.profile;
            next.sync = after.sync;
            next.pending = after.pending;
            const std::string paths[] = {writer.profilePath(), writer.syncPath()};
            const auto obstruction = paths[stage] + ".tmp";
            CHECK(fs::create_directory(obstruction));
            CHECK(!writer.commit(next, error));
            CHECK(fs::remove(obstruction));
            FileStore reopened(writer.profilePath());
            LocalState recovered;
            CHECK(reopened.load(recovered, error));
            // Whichever payload file landed, the record is still the previous one, so nothing is
            // treated as committed: the state read back is the previous one, marked for upload.
            CHECK(recovered.profile == (stage == 0 ? before.profile : after.profile));
            CHECK(recovered.pending.needsUpload);
            CHECK(recovered.profileRevision == sha256(recovered.profile));
        }

        // A failure on the record itself is the one step that is not reported: both payload files
        // are published and only the bookkeeping is behind, so the caller is told the save happened
        // and the next commit publishes the record.
        {
            const auto cut = directory / "failure-record";
            fs::create_directories(cut);
            FileStore writer((cut / "profile").string());
            CHECK(writeAll(writer.pendingPath(), oldQueue));
            CHECK(writeAll(writer.syncPath(), before.sync));
            CHECK(writeAll(writer.profilePath(), before.profile));
            LocalState next;
            CHECK(writer.load(next, error));
            next.profile = after.profile;
            next.sync = after.sync;
            next.pending = after.pending;
            const auto obstruction = writer.pendingPath() + ".tmp";
            CHECK(fs::create_directory(obstruction));
            CHECK(writer.commit(next, error)); // the payload is published; only the record lags
            CHECK(fs::remove(obstruction));
            CHECK(readAll(writer.profilePath()) == after.profile);
            CHECK(readAll(writer.syncPath()) == after.sync);
            CHECK(readAll(writer.pendingPath()) == oldQueue);
            FileStore reopened(writer.profilePath());
            LocalState recovered;
            CHECK(reopened.load(recovered, error));
            CHECK(recovered.profile == after.profile);
            CHECK(recovered.pending.needsUpload); // the record does not describe it yet
        }

        fs::remove_all(directory);
    }

    // -------------------------------------------------------------- service surface
    {
        // With no transport and no credential, a round reports the class the settings page acts
        // on, and neither waits for a network nor touches the disk.
        NoTransport transport;
        SyncConfig config;
        config.serverUrl = "https://dav.example/";
        config.device = identity(5);
        const fs::path directory =
            fs::temp_directory_path() /
            ("chengyin-webdav-service-" + std::to_string(static_cast<unsigned long long>(
                                             std::chrono::steady_clock::now().time_since_epoch().count())));
        auto store = std::make_shared<FileStore>((directory / "profile.bin").string());
        auto transportPtr = std::make_shared<NoTransport>();
        SyncService service(config, store, transportPtr);
        const Status noCredential = service.round();
        CHECK(noCredential.error == ErrorKind::Auth);
        CHECK(noCredential.summary.find("credential") != std::string::npos);
        service.setCredentials(Credentials{"user", "secret"});
        const Status unreachable = service.round();
        // The fake transport answers no response, which is exactly "the network is down".
        CHECK(unreachable.error == ErrorKind::Transient);
        service.setEnabled(false);
        CHECK(service.round().error == ErrorKind::Disabled);
        // A disabled service refuses to start a round rather than queueing one.
        CHECK(!service.request());
        // The summaries are content-free: fixed words and counters only.
        CHECK(noCredential.summary.find("secret") == std::string::npos);
        CHECK(std::string(errorName(ErrorKind::Config)) == "config");
        CHECK(std::string(errorName(ErrorKind::InvalidSnapshot)) == "invalid-snapshot");
        CHECK(std::string(errorName(ErrorKind::Storage)) == "storage");
        CHECK(std::string(errorName(ErrorKind::None)) == "ok");
        fs::remove_all(directory);
    }

    std::printf("%d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
