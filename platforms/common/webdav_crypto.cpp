// SPDX-License-Identifier: GPL-3.0-or-later
#include "webdav_crypto.h"

#include <algorithm>
#include <cstring>
#include <random>

namespace chengyin {
namespace webdav {
namespace {

// One 64-byte block step shared by both hashes, so the padding rule is written once.
class Stream {
  public:
    virtual ~Stream() = default;
    virtual void block(const uint8_t *) = 0;
};

// Merkle–Damgård padding: 0x80, zeros, then the message length in bits as a 64-bit word,
// processed one 64-byte block at a time. The length word is big-endian for SHA-256 and
// little-endian for MD5, which is the one place the two hashes' padding differs.
void pad(const uint8_t *data, size_t size, Stream &stream, bool littleEndianLength) {
    size_t full = size / 64;
    for (size_t i = 0; i < full; ++i) { stream.block(data + i * 64); }
    uint8_t tail[128] = {};
    const size_t rest = size - full * 64;
    if (rest != 0) { std::memcpy(tail, data + full * 64, rest); }
    tail[rest] = 0x80;
    const size_t tailSize = rest + 1 + 8 > 64 ? 128 : 64;
    const uint64_t bits = static_cast<uint64_t>(size) * 8;
    for (size_t i = 0; i < 8; ++i) {
        const auto byte = static_cast<uint8_t>(bits >> (8 * i));
        if (littleEndianLength) {
            tail[tailSize - 8 + i] = byte;
        } else {
            tail[tailSize - 1 - i] = byte;
        }
    }
    for (size_t at = 0; at < tailSize; at += 64) { stream.block(tail + at); }
}

uint32_t rotate(uint32_t value, unsigned count) {
    return (value << count) | (value >> (32 - count));
}

uint32_t little(const uint8_t *p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

uint32_t big(const uint8_t *p) {
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

void storeLittle(uint32_t value, uint8_t *p) {
    for (int i = 0; i < 4; ++i) { p[i] = static_cast<uint8_t>(value >> (8 * i)); }
}

void storeBig(uint32_t value, uint8_t *p) {
    for (int i = 0; i < 4; ++i) { p[3 - i] = static_cast<uint8_t>(value >> (8 * i)); }
}

class Md5 final : public Stream {
  public:
    std::array<uint8_t, 16> finish() {
        std::array<uint8_t, 16> out{};
        for (size_t i = 0; i < 4; ++i) { storeLittle(state_[i], out.data() + i * 4); }
        return out;
    }
    void block(const uint8_t *p) override {
        static const uint32_t k[64] = {
            0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613,
            0xfd469501, 0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193,
            0xa679438e, 0x49b40821, 0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d,
            0x02441453, 0xd8a1e681, 0xe7d3fbc8, 0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed,
            0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a, 0xfffa3942, 0x8771f681, 0x6d9d6122,
            0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70, 0x289b7ec6, 0xeaa127fa,
            0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665, 0xf4292244,
            0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
            0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb,
            0xeb86d391};
        static const unsigned s[64] = {7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
                                       5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20,
                                       4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
                                       6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21};
        uint32_t m[16];
        for (int i = 0; i < 16; ++i) { m[i] = little(p + i * 4); }
        uint32_t a = state_[0], b = state_[1], c = state_[2], d = state_[3];
        for (int i = 0; i < 64; ++i) {
            uint32_t f = 0;
            int g = 0;
            if (i < 16) {
                f = (b & c) | (~b & d);
                g = i;
            } else if (i < 32) {
                f = (d & b) | (~d & c);
                g = (5 * i + 1) % 16;
            } else if (i < 48) {
                f = b ^ c ^ d;
                g = (3 * i + 5) % 16;
            } else {
                f = c ^ (b | ~d);
                g = (7 * i) % 16;
            }
            const uint32_t next = d;
            d = c;
            c = b;
            b = b + rotate(a + f + k[i] + m[g], s[i]);
            a = next;
        }
        state_[0] += a;
        state_[1] += b;
        state_[2] += c;
        state_[3] += d;
    }

  private:
    uint32_t state_[4] = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476};
};

class Sha256 final : public Stream {
  public:
    Digest finish() {
        Digest out{};
        for (size_t i = 0; i < 8; ++i) { storeBig(state_[i], out.data() + i * 4); }
        return out;
    }
    void block(const uint8_t *p) override {
        static const uint32_t k[64] = {
            0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4,
            0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe,
            0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f,
            0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7,
            0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc,
            0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
            0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116,
            0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
            0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7,
            0xc67178f2};
        uint32_t w[64];
        for (int i = 0; i < 16; ++i) { w[i] = big(p + i * 4); }
        for (int i = 16; i < 64; ++i) {
            const uint32_t s0 = rotate(w[i - 15], 25) ^ rotate(w[i - 15], 14) ^ (w[i - 15] >> 3);
            const uint32_t s1 = rotate(w[i - 2], 15) ^ rotate(w[i - 2], 13) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = state_[0], b = state_[1], c = state_[2], d = state_[3];
        uint32_t e = state_[4], f = state_[5], g = state_[6], h = state_[7];
        for (int i = 0; i < 64; ++i) {
            const uint32_t s1 = rotate(e, 26) ^ rotate(e, 21) ^ rotate(e, 7);
            const uint32_t ch = (e & f) ^ (~e & g);
            const uint32_t t1 = h + s1 + ch + k[i] + w[i];
            const uint32_t s0 = rotate(a, 30) ^ rotate(a, 19) ^ rotate(a, 10);
            const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            const uint32_t t2 = s0 + maj;
            h = g;
            g = f;
            f = e;
            e = d + t1;
            d = c;
            c = b;
            b = a;
            a = t1 + t2;
        }
        state_[0] += a;
        state_[1] += b;
        state_[2] += c;
        state_[3] += d;
        state_[4] += e;
        state_[5] += f;
        state_[6] += g;
        state_[7] += h;
    }

  private:
    uint32_t state_[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                          0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
};

} // namespace

std::array<uint8_t, 16> md5(const uint8_t *data, size_t size) {
    Md5 hash;
    pad(data != nullptr ? data : reinterpret_cast<const uint8_t *>(""), size, hash, true);
    return hash.finish();
}

std::array<uint8_t, 16> md5(const std::string &text) {
    return md5(reinterpret_cast<const uint8_t *>(text.data()), text.size());
}

Digest sha256(const uint8_t *data, size_t size) {
    Sha256 hash;
    pad(data != nullptr ? data : reinterpret_cast<const uint8_t *>(""), size, hash, false);
    return hash.finish();
}

Digest sha256(const std::vector<uint8_t> &bytes) { return sha256(bytes.data(), bytes.size()); }

std::string hex(const uint8_t *data, size_t size) {
    static const char kDigits[] = "0123456789abcdef";
    std::string out;
    out.reserve(size * 2);
    for (size_t i = 0; i < size; ++i) {
        out.push_back(kDigits[data[i] >> 4]);
        out.push_back(kDigits[data[i] & 0x0f]);
    }
    return out;
}

std::string base64(const uint8_t *data, size_t size) {
    static const char kAlphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((size + 2) / 3 * 4);
    for (size_t i = 0; i < size; i += 3) {
        const size_t rest = size - i;
        uint32_t word = static_cast<uint32_t>(data[i]) << 16;
        if (rest > 1) { word |= static_cast<uint32_t>(data[i + 1]) << 8; }
        if (rest > 2) { word |= data[i + 2]; }
        out.push_back(kAlphabet[(word >> 18) & 0x3f]);
        out.push_back(kAlphabet[(word >> 12) & 0x3f]);
        out.push_back(rest > 1 ? kAlphabet[(word >> 6) & 0x3f] : '=');
        out.push_back(rest > 2 ? kAlphabet[word & 0x3f] : '=');
    }
    return out;
}

std::string base64(const std::string &text) {
    return base64(reinterpret_cast<const uint8_t *>(text.data()), text.size());
}

bool equalsIgnoreCase(const std::string &a, const std::string &b) {
    if (a.size() != b.size()) { return false; }
    for (size_t i = 0; i < a.size(); ++i) {
        const auto lower = [](char c) {
            return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
        };
        if (lower(a[i]) != lower(b[i])) { return false; }
    }
    return true;
}

std::string randomHex(size_t bytes) {
    std::random_device device;
    std::vector<uint8_t> buffer(bytes);
    for (auto &byte : buffer) { byte = static_cast<uint8_t>(device()); }
    return hex(buffer.data(), buffer.size());
}

} // namespace webdav
} // namespace chengyin
