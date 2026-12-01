// SPDX-License-Identifier: GPL-3.0-or-later
//
// Installs one PEM certificate into the current Windows root store.
//
// The add-in-* commands of `certutil` exist only on real Windows; under Wine they silently do
// nothing, so a Wine prefix never trusts the loopback fixture's throwaway certificate and every
// WinHTTP round reports "the request did not complete". crypt32's own store API works on both, and
// that is all this needs.
//
//   trust_ca.exe <certificate.pem>
//
// Used only by `tests/native_windows_sync.sh`, against a throwaway Wine prefix or a disposable CI
// runner. It never touches a real user's machine: the script it is called from creates the prefix
// per run and deletes it afterwards on a real runner.
#include <windows.h>
#include <wincrypt.h>

#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace {

// PEM to DER for the one block a certificate file holds. `CertAddEncodedCertificateToStore`
// accepts either encoding, so a PEM file only has to be handed over as its bytes; the base64 body
// is decoded here so a file with several blocks still yields one certificate.
std::vector<unsigned char> decode(const std::vector<unsigned char> &file) {
    static const char *const kBegin = "-----BEGIN CERTIFICATE-----";
    static const char *const kEnd = "-----END CERTIFICATE-----";
    const std::string text(file.begin(), file.end());
    const auto begin = text.find(kBegin);
    if (begin == std::string::npos) { return file; }  // already DER
    const auto end = text.find(kEnd, begin);
    if (end == std::string::npos) { return {}; }
    std::string body = text.substr(begin + std::strlen(kBegin), end - begin - std::strlen(kBegin));
    std::string cleaned;
    for (char c : body) {
        if (c != '\r' && c != '\n' && c != ' ') { cleaned.push_back(c); }
    }
    static const char kAlphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::vector<unsigned char> out;
    unsigned int buffer = 0;
    int bits = 0;
    for (char c : cleaned) {
        if (c == '=') { break; }
        const char *at = std::strchr(kAlphabet, c);
        if (at == nullptr) { return {}; }
        buffer = (buffer << 6) | static_cast<unsigned int>(at - kAlphabet);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<unsigned char>((buffer >> bits) & 0xFF));
        }
    }
    return out;
}

} // namespace

int main(int argc, char **argv) {
    if (argc != 2) {
        std::fprintf(stderr, "usage: %s <certificate.pem>\n", argv[0]);
        return 2;
    }
    std::ifstream in(argv[1], std::ios::binary);
    if (!in) {
        std::fprintf(stderr, "cannot read %s\n", argv[1]);
        return 2;
    }
    const std::vector<unsigned char> file{std::istreambuf_iterator<char>(in),
                                          std::istreambuf_iterator<char>()};
    const auto der = decode(file);
    if (der.empty()) {
        std::fprintf(stderr, "%s holds no certificate\n", argv[1]);
        return 2;
    }
    HCERTSTORE store = CertOpenSystemStoreW(0, L"ROOT");
    if (store == nullptr) {
        std::fprintf(stderr, "cannot open the root store (%lu)\n", GetLastError());
        return 1;
    }
    const BOOL added = CertAddEncodedCertificateToStore(
        store, X509_ASN_ENCODING | PKCS_7_ASN_ENCODING, der.data(),
        static_cast<DWORD>(der.size()), CERT_STORE_ADD_REPLACE_EXISTING, nullptr);
    if (!added) {
        std::fprintf(stderr, "cannot add the certificate (%lu)\n", GetLastError());
    }
    CertCloseStore(store, 0);
    if (added) { std::puts("fixture CA installed in the root store"); }
    return added ? 0 : 1;
}
