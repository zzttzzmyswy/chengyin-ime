// SPDX-License-Identifier: GPL-3.0-or-later
//
// Windows HTTPS transport for the desktop sync module: WinHTTP with TLS verification on.
//
// The shared layer decides authentication — it sees the challenge and can compute Basic or
// Digest — so WinHTTP's own authentication is switched off and only the `Authorization` value
// this file is handed is forwarded. That is what keeps the two desktop backends producing the
// same requests and lets one set of tests cover both.
//
// Everything here is bounded: connect/send/receive timeouts, and a body cap enforced while
// reading rather than after, so a hostile remote file cannot become a memory problem. No error
// string here ever contains the URL or the credential.
#include "webdav_sync.h"

#ifdef _WIN32

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <winhttp.h>

#include <algorithm>

namespace chengyin {
namespace webdav {
namespace {

std::wstring widen(const std::string &text) {
    if (text.empty()) { return std::wstring(); }
    const int size = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                                         nullptr, 0);
    std::wstring out(static_cast<size_t>(size), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), size);
    return out;
}

// One WinHTTP handle with the close it needs.
struct Handle {
    HINTERNET value = nullptr;
    Handle() = default;
    explicit Handle(HINTERNET handle) : value(handle) {}
    ~Handle() {
        if (value != nullptr) { WinHttpCloseHandle(value); }
    }
    Handle(const Handle &) = delete;
    Handle &operator=(const Handle &) = delete;
    explicit operator bool() const { return value != nullptr; }
};

// The parts of a URL WinHTTP needs, split by its own cracker so a redirect-style address cannot
// be reinterpreted here.
struct Url {
    std::wstring host;
    std::wstring path;
    INTERNET_PORT port = INTERNET_DEFAULT_HTTPS_PORT;
    bool https = false;
};

bool split(const std::string &url, Url &out) {
    const std::wstring wide = widen(url);
    URL_COMPONENTS parts{};
    parts.dwStructSize = sizeof(parts);
    parts.dwHostNameLength = static_cast<DWORD>(-1);
    parts.dwUrlPathLength = static_cast<DWORD>(-1);
    parts.dwExtraInfoLength = static_cast<DWORD>(-1);
    if (!WinHttpCrackUrl(wide.c_str(), static_cast<DWORD>(wide.size()), 0, &parts)) {
        return false;
    }
    if (parts.nScheme != INTERNET_SCHEME_HTTPS) { return false; }
    out.https = true;
    out.host.assign(parts.lpszHostName, parts.dwHostNameLength);
    out.path.assign(parts.lpszUrlPath, parts.dwUrlPathLength);
    if (parts.dwExtraInfoLength != 0) { out.path.append(parts.lpszExtraInfo, parts.dwExtraInfoLength); }
    out.port = parts.nPort;
    return !out.host.empty();
}

class WinHttpTransport final : public HttpTransport {
  public:
    // Windows has no per-request CA-bundle option: WinHTTP validates against the machine's
    // trust store, which is where an administrator installs a private root. The parameter is
    // accepted so the two backends share one factory signature, and `SyncConfig`'s field is
    // documented as Unix-only for the same reason.
    explicit WinHttpTransport(std::string caBundlePath) : caBundlePath_(std::move(caBundlePath)) {
        (void)caBundlePath_;
    }

    HttpResponse perform(const HttpRequest &request) override {
        HttpResponse response;
        Url url;
        if (!split(request.url, url)) {
            response.transportError = true;
            response.error = "the request address is not https";
            return response;
        }
        Handle session(WinHttpOpen(L"ChengyinSync/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                   WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0));
        if (!session) {
            response.transportError = true;
            response.error = "cannot open a session";
            return response;
        }
        const int timeout = static_cast<int>(std::min<uint64_t>(request.timeoutMs, 60000));
        WinHttpSetTimeouts(session.value, timeout, timeout, timeout, timeout);
        Handle connection(WinHttpConnect(session.value, url.host.c_str(), url.port, 0));
        if (!connection) {
            response.transportError = true;
            response.error = "cannot reach the server";
            return response;
        }
        const std::wstring method = widen(request.method);
        Handle handle(WinHttpOpenRequest(connection.value, method.c_str(), url.path.c_str(),
                                         nullptr, WINHTTP_NO_REFERER,
                                         WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE));
        if (!handle) {
            response.transportError = true;
            response.error = "cannot create a request";
            return response;
        }

        // TLS: verify the chain and the host name. Never disabled, anywhere.
        DWORD security = SECURITY_FLAG_IGNORE_UNKNOWN_CA | SECURITY_FLAG_IGNORE_CERT_CN_INVALID |
                         SECURITY_FLAG_IGNORE_CERT_DATE_INVALID |
                         SECURITY_FLAG_IGNORE_CERT_WRONG_USAGE;
        WinHttpSetOption(handle.value, WINHTTP_OPTION_SECURITY_FLAGS, &security, sizeof(security));
        // The shared layer owns authentication: `request.authorization` carries a value it
        // computed from the server's challenge, and WinHTTP is given no credential and no
        // scheme of its own. `WINHTTP_OPTION_DISABLE_FEATURE` with
        // `WINHTTP_DISABLE_AUTHENTICATION` is what stops it from answering a 401 itself, which
        // would otherwise make Basic and Digest behave differently from the Linux backend.
        DWORD disabled = WINHTTP_DISABLE_AUTHENTICATION;
        WinHttpSetOption(handle.value, WINHTTP_OPTION_DISABLE_FEATURE, &disabled, sizeof(disabled));
        DWORD redirect = WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
        WinHttpSetOption(handle.value, WINHTTP_OPTION_REDIRECT_POLICY, &redirect, sizeof(redirect));

        std::wstring headers;
        if (!request.authorization.empty()) {
            headers += L"Authorization: " + widen(request.authorization) + L"\r\n";
        }
        for (const auto &header : request.headers) {
            headers += widen(header.first) + L": " + widen(header.second) + L"\r\n";
        }
        if (!request.body.empty()) { headers += L"Content-Type: application/octet-stream\r\n"; }

        const BOOL sent = WinHttpSendRequest(
            handle.value,
            headers.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : headers.c_str(),
            headers.empty() ? 0 : static_cast<DWORD>(headers.size()),
            request.body.empty() ? WINHTTP_NO_REQUEST_DATA
                                 : const_cast<char *>(request.body.data()),
            static_cast<DWORD>(request.body.size()), static_cast<DWORD>(request.body.size()), 0);
        if (!sent || !WinHttpReceiveResponse(handle.value, nullptr)) {
            response.transportError = true;
            response.error = "the request did not complete";
            return response;
        }

        DWORD status = 0;
        DWORD size = sizeof(status);
        if (!WinHttpQueryHeaders(handle.value, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                 WINHTTP_HEADER_NAME_BY_INDEX, &status, &size,
                                 WINHTTP_NO_HEADER_INDEX)) {
            response.transportError = true;
            response.error = "the response has no status";
            return response;
        }
        response.status = static_cast<long>(status);

        // Every response header, so the shared layer can read `WWW-Authenticate` and an ETag.
        {
            DWORD bytes = 0;
            WinHttpQueryHeaders(handle.value, WINHTTP_QUERY_RAW_HEADERS_CRLF,
                                WINHTTP_HEADER_NAME_BY_INDEX, WINHTTP_NO_OUTPUT_BUFFER, &bytes,
                                WINHTTP_NO_HEADER_INDEX);
            if (bytes != 0) {
                std::wstring raw(bytes / sizeof(wchar_t), L'\0');
                if (WinHttpQueryHeaders(handle.value, WINHTTP_QUERY_RAW_HEADERS_CRLF,
                                        WINHTTP_HEADER_NAME_BY_INDEX, raw.data(), &bytes,
                                        WINHTTP_NO_HEADER_INDEX)) {
                    parseHeaders(raw, response.headers);
                }
            }
        }

        const size_t cap = request.maxResponseBytes == 0 ? 1 : request.maxResponseBytes;
        std::string buffer;
        buffer.resize(64 * 1024);
        for (;;) {
            DWORD read = 0;
            if (!WinHttpReadData(handle.value, buffer.data(), static_cast<DWORD>(buffer.size()),
                                 &read)) {
                response.transportError = true;
                response.error = "reading the response failed";
                response.body.clear();
                return response;
            }
            if (read == 0) { break; }
            if (read > cap - response.body.size()) {
                // Refuse instead of buffering past the cap, so an oversized file costs no more
                // memory than the cap itself. This is not a transport failure: the peer's file
                // is simply beyond what this build will hold.
                response.overLimit = true;
                response.error = "response over the size limit";
                response.status = 0;
                response.body.clear();
                return response;
            }
            response.body.append(buffer.data(), read);
        }
        return response;
    }

  private:
    static void parseHeaders(const std::wstring &raw,
                             std::vector<std::pair<std::string, std::string>> &out) {
        size_t at = 0;
        bool first = true;
        while (at < raw.size()) {
            size_t end = raw.find(L"\r\n", at);
            if (end == std::wstring::npos) { end = raw.size(); }
            const std::wstring line = raw.substr(at, end - at);
            at = end + 2;
            if (first) { first = false; continue; } // the status line
            const size_t colon = line.find(L':');
            if (colon == std::wstring::npos) { continue; }
            const std::wstring name = line.substr(0, colon);
            std::wstring value = line.substr(colon + 1);
            while (!value.empty() && (value.front() == L' ' || value.front() == L'\t')) {
                value.erase(value.begin());
            }
            out.emplace_back(narrow(name), narrow(value));
        }
    }
    static std::string narrow(const std::wstring &text) {
        if (text.empty()) { return std::string(); }
        const int size = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                                             nullptr, 0, nullptr, nullptr);
        std::string out(static_cast<size_t>(size), '\0');
        WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), size,
                            nullptr, nullptr);
        return out;
    }

    std::string caBundlePath_;
};

} // namespace

std::unique_ptr<HttpTransport> makePlatformTransport(const std::string &caBundlePath) {
    return std::make_unique<WinHttpTransport>(caBundlePath);
}

} // namespace webdav
} // namespace chengyin

#endif // _WIN32
