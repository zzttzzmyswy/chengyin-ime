// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "version_generated.h"
#include <string>
#include <vector>
#include <cstdint>
#include <functional>
namespace chengyin {
inline constexpr wchar_t kRepository[] = L"https://github.com/zzttzzmyswy/chengyin-ime";
inline constexpr wchar_t kReleases[] = L"https://github.com/zzttzzmyswy/chengyin-ime/releases";
struct ReleaseUpdate {
    bool available = false;
    std::wstring version, notes, url, digest, message;
};
bool parseReleases(const std::vector<uint8_t> &, ReleaseUpdate &);
bool verifyReleaseImage(const ReleaseUpdate &, const std::vector<uint8_t> &);
ReleaseUpdate checkReleaseUpdate();
bool downloadReleaseUpdate(const ReleaseUpdate &, const std::wstring &path);
using DictionaryFetch = std::function<bool(const std::wstring &, std::vector<uint8_t> &, size_t)>;
bool updateOfficialDictionary(const std::wstring &index, std::wstring &message, DictionaryFetch reader = {});
bool updateOfficialDictionaryOnLogin(const std::wstring &preferences, const std::wstring &index, DictionaryFetch reader = {});
}
