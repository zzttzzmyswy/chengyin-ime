// SPDX-License-Identifier: GPL-3.0-or-later
#include "chengyin_ime.h"
#include <array>
#include <cstdio>
#include <vector>

int main() {
    std::array<uint8_t, 65536> buffer{};
    std::vector<uint8_t> bytes;
    while (const size_t count = std::fread(buffer.data(), 1, buffer.size(), stdin)) {
        if (bytes.size() + count > (64u << 20)) { return 1; }
        bytes.insert(bytes.end(), buffer.begin(), buffer.begin() + count);
    }
    if (std::ferror(stdin) || bytes.empty()) { return 1; }
    auto *dictionary = chengyin_dictionary_new_tsv(bytes.data(), bytes.size());
    if (!dictionary) { return 1; }
    const bool usable = chengyin_dictionary_entry_count(dictionary) > 0;
    chengyin_dictionary_free(dictionary);
    return usable ? 0 : 1;
}
