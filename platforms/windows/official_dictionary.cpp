// SPDX-License-Identifier: GPL-3.0-or-later
#include "official_dictionary.h"
#include "preferences.h"
#include <algorithm>
#include <charconv>

namespace chengyin {
namespace {
class UpdateLock {
    HANDLE handle_ = CreateMutexW(nullptr, FALSE, L"Local\\ChengyinIME.OfficialDictionary");
  public:
    bool held = false;
    UpdateLock() {
        if (handle_) {
            const DWORD result = WaitForSingleObject(handle_, 5000);
            held = result == WAIT_OBJECT_0 || result == WAIT_ABANDONED;
        }
    }
    ~UpdateLock() {
        if (held) ReleaseMutex(handle_);
        if (handle_) CloseHandle(handle_);
    }
};
std::wstring artifact(const std::wstring &index, uint32_t revision, const wchar_t *extension) {
    return index + L"." + std::to_wstring(revision) + extension;
}
bool publish(const std::wstring &index, const OfficialState &s) {
    const std::string text = std::to_string(s.current) + "\n" + std::to_string(s.previous) + "\n"
                           + std::to_string(s.highest) + "\n";
    if (!atomicWrite(index, {text.begin(), text.end()})) return false;
    notifyConfiguration();
    return true;
}
}
bool readOfficialState(const std::wstring &index, OfficialState &state) {
    state = {};
    if (index.empty()) return false;
    if (GetFileAttributesW(index.c_str()) == INVALID_FILE_ATTRIBUTES) {
        const DWORD error = GetLastError();
        return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
    }
    std::vector<uint8_t> bytes;
    if (!readSmallFile(index, bytes, 64) || bytes.empty()) return false;
    OfficialState parsed;
    const char *at = reinterpret_cast<const char *>(bytes.data()), *end = at + bytes.size();
    for (auto *number : {&parsed.current, &parsed.previous, &parsed.highest}) {
        const auto result = std::from_chars(at, end, *number);
        if (result.ec != std::errc{} || result.ptr == end || *result.ptr != '\n') return false;
        at = result.ptr + 1;
    }
    if (at != end || parsed.current > parsed.highest || parsed.previous > parsed.highest) return false;
    state = parsed;
    return true;
}
uint32_t activeOfficialRevision(const OfficialState &state) {
    return std::max<uint32_t>(CHENGYIN_DATA_REVISION, state.current);
}
ChengyinDictionary *loadOfficialDictionary(const std::wstring &index, uint32_t revision) {
    if (index.empty() || revision <= CHENGYIN_DATA_REVISION) return nullptr;
    std::vector<uint8_t> bytes;
    return readSmallFile(artifact(index, revision, L".mswydict"), bytes, 64 * 1024 * 1024)
        ? chengyin_dictionary_new_binary(bytes.data(), bytes.size()) : nullptr;
}
bool activateOfficialDictionary(const std::wstring &index, uint32_t revision,
                                const std::vector<uint8_t> &binary, const std::vector<uint8_t> &notices) {
    if (notices.empty() || binary.empty() || revision <= CHENGYIN_DATA_REVISION) return false;
    auto *verified = chengyin_dictionary_new_binary(binary.data(), binary.size());
    if (!verified) return false;
    chengyin_dictionary_free(verified);
    UpdateLock guard;
    OfficialState state;
    if (!guard.held || !readOfficialState(index, state) || revision <= state.highest) return false;
    if (!atomicWrite(artifact(index, revision, L".txt"), notices)
        || !atomicWrite(artifact(index, revision, L".mswydict"), binary)) return false;
    const auto retired = state.previous;
    if (!publish(index, {revision, state.current, revision})) return false;
    if (retired && retired != state.current) {
        DeleteFileW(artifact(index, retired, L".mswydict").c_str());
        DeleteFileW(artifact(index, retired, L".txt").c_str());
    }
    return true;
}
bool rollbackOfficialDictionary(const std::wstring &index) {
    UpdateLock guard;
    OfficialState state;
    if (!guard.held || !readOfficialState(index, state) || state.current <= CHENGYIN_DATA_REVISION)
        return false;
    if (state.previous > CHENGYIN_DATA_REVISION) {
        auto *previous = loadOfficialDictionary(index, state.previous);
        if (!previous) return false;
        chengyin_dictionary_free(previous);
    }
    // Keep the high-water mark so the next automatic check respects a rollback.
    const uint32_t old = state.current;
    if (!publish(index, {state.previous, 0, state.highest})) return false;
    DeleteFileW(artifact(index, old, L".mswydict").c_str());
    DeleteFileW(artifact(index, old, L".txt").c_str());
    return true;
}
}
