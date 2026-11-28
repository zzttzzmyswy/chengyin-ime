// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "chengyin_ime.h"
#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace chengyin {
struct OfficialState {
    uint32_t current = 0, previous = 0, highest = 0;
};
// Zero identifies the offline dictionary embedded in this installation.
bool readOfficialState(const std::wstring &index, OfficialState &);
struct OfficialDictionaryStatus {
    OfficialState state{};
    uint32_t revision = CHENGYIN_DATA_REVISION;
    bool indexReadable = false;
    bool canRollback = false;
    std::wstring description() const;
};
// Used by a single background observer. File sharing is checked on every probe.
// Validation is reused only while the opened artifact retains its identity.
class OfficialDictionaryProbe {
  public:
    OfficialDictionaryStatus inspect(const std::wstring &index);
  private:
    struct CheckedFile {
        std::array<uint32_t, 7> identity{};
        bool known = false, valid = false;
    };
    CheckedFile current_, previous_;
    bool valid(const std::wstring &index, uint32_t revision, CheckedFile &);
};
ChengyinDictionary *loadOfficialDictionary(const std::wstring &index, uint32_t revision);
bool activateOfficialDictionary(const std::wstring &index, uint32_t revision,
                                const std::vector<uint8_t> &binary, const std::vector<uint8_t> &notices, bool repairOnly);
bool rollbackOfficialDictionary(const std::wstring &index);
}
