// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "chengyin_ime.h"
#include <cstdint>
#include <string>
#include <vector>

namespace chengyin {
struct OfficialState {
    uint32_t current = 0, previous = 0, highest = 0;
};
// Zero identifies the offline dictionary embedded in this installation.
bool readOfficialState(const std::wstring &index, OfficialState &);
uint32_t activeOfficialRevision(const OfficialState &);
ChengyinDictionary *loadOfficialDictionary(const std::wstring &index, uint32_t revision);
bool activateOfficialDictionary(const std::wstring &index, uint32_t revision,
                                const std::vector<uint8_t> &binary, const std::vector<uint8_t> &notices);
bool rollbackOfficialDictionary(const std::wstring &index);
}
