// SPDX-License-Identifier: GPL-3.0-or-later
//
// The two hashes the desktop sync transport needs, plus the encodings that go with them.
//
// They live here rather than being borrowed from the TLS stack so that both desktop backends
// (WinHTTP and libcurl) compute byte-identical values with no extra link dependency, and so
// the integration test can assert published test vectors instead of trusting a library.
//
// Nothing in this file performs I/O, allocates unboundedly or keeps state.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace chengyin {
namespace webdav {

using Digest = std::array<uint8_t, 32>;

// RFC 1321. Needed because RFC 7616/2617 Digest authentication is defined over MD5 for the
// scheme every WebDAV server actually offers, and the shared layer answers the challenge
// itself so both backends behave the same.
std::array<uint8_t, 16> md5(const uint8_t *data, size_t size);
std::array<uint8_t, 16> md5(const std::string &text);

// FIPS 180-4. The `vector` overload is what the transport uses: the digest of the exact bytes a
// device uploaded is the only upload receipt the core says a transport may keep.
Digest sha256(const uint8_t *data, size_t size);
Digest sha256(const std::vector<uint8_t> &bytes);

// Lower-case hex, no separators.
std::string hex(const uint8_t *data, size_t size);
template <size_t N> std::string hex(const std::array<uint8_t, N> &bytes) {
    return hex(bytes.data(), bytes.size());
}

// Standard alphabet with '=' padding, which is what HTTP Basic authentication needs.
std::string base64(const uint8_t *data, size_t size);
std::string base64(const std::string &text);

// Case-insensitive comparison for header names and auth scheme words.
bool equalsIgnoreCase(const std::string &a, const std::string &b);

// A fresh unpredictable value for a Digest `cnonce`. Uses the platform entropy source
// (`std::random_device`), so it is not derived from a clock another device could guess.
std::string randomHex(size_t bytes);

} // namespace webdav
} // namespace chengyin
