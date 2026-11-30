// SPDX-License-Identifier: GPL-3.0-or-later
//
// Linux HTTPS transport for the desktop sync module: libcurl with TLS verification on.
//
// The shared layer decides authentication (it is the one that sees a challenge and can compute
// either scheme), so this file sets `CURLOPT_HTTPAUTH` to nothing and only forwards the
// `Authorization` value it is handed. Everything else here is bounded: a stall timeout, a body
// cap that aborts the transfer instead of buffering past it, no redirects except same-scheme
// HTTPS, and no credentials in any error string.
#include "webdav_sync.h"
#include "webdav_crypto.h"

#ifndef _WIN32

#include <curl/curl.h>

#include <cstdio>
#include <cstring>
#include <mutex>

namespace chengyin {
namespace webdav {
namespace {

// curl_global_init is process-wide and not thread safe before it has run, so the first
// transport construction does it exactly once.
void globalInit() {
    static std::once_flag once;
    std::call_once(once, [] { curl_global_init(CURL_GLOBAL_DEFAULT); });
}

struct Sink {
    std::string body;
    size_t limit = 0;
    bool overflow = false;
};

size_t onWrite(char *data, size_t size, size_t count, void *user) {
    auto *sink = static_cast<Sink *>(user);
    const size_t bytes = size * count;
    if (bytes > sink->limit - sink->body.size()) {
        // Refuse the transfer rather than allocate past the cap. curl turns a short write into
        // CURLE_WRITE_ERROR, which the caller reports as a transport failure.
        sink->overflow = true;
        return 0;
    }
    sink->body.append(data, bytes);
    return bytes;
}

size_t onHeader(char *data, size_t size, size_t count, void *user) {
    auto *sink = static_cast<std::vector<std::pair<std::string, std::string>> *>(user);
    const size_t bytes = size * count;
    const std::string line(data, bytes);
    const size_t colon = line.find(':');
    if (colon == std::string::npos) { return bytes; } // status line or the blank separator
    std::string name = line.substr(0, colon);
    std::string value = line.substr(colon + 1);
    while (!name.empty() && (name.back() == ' ' || name.back() == '\t')) { name.pop_back(); }
    size_t start = 0;
    while (start < value.size() && (value[start] == ' ' || value[start] == '\t')) { ++start; }
    while (!value.empty() && (value.back() == '\r' || value.back() == '\n' || value.back() == ' ')) {
        value.pop_back();
    }
    value = value.substr(start >= value.size() ? value.size() : start);
    // A redirect chain re-sends headers; keep the last value seen, which belongs to the final
    // response.
    for (auto &entry : *sink) {
        if (equalsIgnoreCase(entry.first, name)) {
            entry.second = value;
            return bytes;
        }
    }
    sink->emplace_back(std::move(name), std::move(value));
    return bytes;
}

class CurlTransport final : public HttpTransport {
  public:
    explicit CurlTransport(std::string caBundlePath) : caBundlePath_(std::move(caBundlePath)) {
        globalInit();
    }

    HttpResponse perform(const HttpRequest &request) override {
        HttpResponse response;
        CURL *curl = curl_easy_init();
        if (curl == nullptr) {
            response.transportError = true;
            response.error = "cannot create a request handle";
            return response;
        }
        Sink sink;
        // +1 so a response exactly at the limit is accepted and the next byte aborts.
        sink.limit = request.maxResponseBytes == 0 ? 1 : request.maxResponseBytes;

        std::string url = request.url;
        curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, onWrite);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &sink);
        curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, onHeader);
        curl_easy_setopt(curl, CURLOPT_HEADERDATA, &response.headers);
        // Bounded in every direction: connect timeout, a stall timeout that does not cap the
        // whole transfer (a large snapshot over a slow link is still legitimate), and no
        // unbounded retry of curl's own.
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS,
                         static_cast<long>(request.timeoutMs < 10000 ? request.timeoutMs : 10000));
        curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1L);
        curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME,
                         static_cast<long>((request.timeoutMs + 999) / 1000));
        // TLS: verify the certificate chain and the host name. Never disabled, anywhere.
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
        curl_easy_setopt(curl, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);
        // A redirect may keep HTTPS, never downgrade. The sync URLs are absolute, and a server
        // that redirects a PUT is not a WebDAV collection this client can use anyway.
        curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
        curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "https");
        curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS_STR, "https");
        // No credential of ours lives in the URL or in curl's own auth machinery.
        curl_easy_setopt(curl, CURLOPT_HTTPAUTH, static_cast<long>(CURLAUTH_NONE));
        curl_easy_setopt(curl, CURLOPT_NETRC, static_cast<long>(CURL_NETRC_IGNORED));
        if (!caBundlePath_.empty()) {
            curl_easy_setopt(curl, CURLOPT_CAINFO, caBundlePath_.c_str());
        }

        // The verb is set explicitly for every method this client uses. CURLOPT_HTTPGET and
        // CURLOPT_UPLOAD are the two libcurl understands natively; everything else (MKCOL,
        // PROPFIND, and anything a future verb needs) goes through CUSTOMREQUEST, because
        // libcurl would otherwise send a GET with the body attached.
        if (request.method == "GET") {
            curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);
        } else if (request.method == "PUT") {
            curl_easy_setopt(curl, CURLOPT_UPLOAD, 1L);
            curl_easy_setopt(curl, CURLOPT_INFILESIZE_LARGE,
                             static_cast<curl_off_t>(request.body.size()));
            curl_easy_setopt(curl, CURLOPT_UPLOAD_BUFFERSIZE, 64L * 1024L);
        } else if (request.method == "HEAD") {
            curl_easy_setopt(curl, CURLOPT_NOBODY, 1L);
        } else {
            curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, request.method.c_str());
            if (!request.body.empty()) {
                curl_easy_setopt(curl, CURLOPT_POSTFIELDS, request.body.c_str());
                curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE,
                                 static_cast<curl_off_t>(request.body.size()));
            }
        }

        curl_slist *headers = nullptr;
        if (!request.authorization.empty()) {
            const std::string line = "Authorization: " + request.authorization;
            headers = curl_slist_append(headers, line.c_str());
        }
        for (const auto &header : request.headers) {
            const std::string line = header.first + ": " + header.second;
            headers = curl_slist_append(headers, line.c_str());
        }
        if (headers != nullptr) { curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers); }

        // A PUT body is read from a callback over the caller's buffer, so nothing is copied.
        struct Body {
            const std::string *text;
            size_t at;
        } body{&request.body, 0};
        if (request.method == "PUT") {
            curl_easy_setopt(curl, CURLOPT_READFUNCTION,
                             +[](char *buffer, size_t size, size_t count, void *user) -> size_t {
                                 auto *state = static_cast<Body *>(user);
                                 const size_t room = size * count;
                                 const size_t left = state->text->size() - state->at;
                                 const size_t take = left < room ? left : room;
                                 if (take != 0) {
                                     std::memcpy(buffer, state->text->data() + state->at, take);
                                 }
                                 state->at += take;
                                 return take;
                             });
            curl_easy_setopt(curl, CURLOPT_READDATA, &body);
        }

        const CURLcode code = curl_easy_perform(curl);
        long status = 0;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
        response.status = status;
        response.body = std::move(sink.body);
        if (headers != nullptr) { curl_slist_free_all(headers); }
        curl_easy_cleanup(curl);

        if (code != CURLE_OK) {
            // Fixed text only: `curl_easy_strerror` never contains the URL, and the URL is
            // never appended here.
            response.error = sink.overflow ? "response over the size limit" : curl_easy_strerror(code);
            if (sink.overflow) {
                // Reported separately from a transport failure: the snapshot is unusable, and
                // retrying the same request cannot change that.
                response.overLimit = true;
                response.status = 0;
            } else {
                response.transportError = true;
            }
        }
        return response;
    }

  private:
    std::string caBundlePath_;
};

} // namespace

std::unique_ptr<HttpTransport> makePlatformTransport(const std::string &caBundlePath) {
    return std::make_unique<CurlTransport>(caBundlePath);
}

} // namespace webdav
} // namespace chengyin

#endif // !_WIN32
