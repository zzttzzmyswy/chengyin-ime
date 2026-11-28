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
std::wstring OfficialDictionaryStatus::description() const {
    auto text = L"新开应用使用基础词库 r" + std::to_wstring(revision);
    if (!indexReadable) return text + L"（内置）。无法读取版本索引，暂时无法回退。";
    if (state.current > revision)
        text += L"（内置）。下载的 r" + std::to_wstring(state.current) + L" 缺失、损坏或暂时无法读取";
    else if (state.current <= CHENGYIN_DATA_REVISION)
        text += L"（内置）";
    if (canRollback)
        text += L"。可回退到 r" + std::to_wstring(std::max<uint32_t>(CHENGYIN_DATA_REVISION, state.previous));
    else if (state.current > CHENGYIN_DATA_REVISION)
        text += L"。上一版本暂不可用，无法回退";
    return text + L"。";
}
bool OfficialDictionaryProbe::valid(const std::wstring &index, uint32_t revision, CheckedFile &checked) {
    const auto path = artifact(index, revision, L".mswydict");
    struct File {
        HANDLE value;
        ~File() { if (value != INVALID_HANDLE_VALUE) CloseHandle(value); }
    } file{CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
                       OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr)};
    BY_HANDLE_FILE_INFORMATION info{};
    if (file.value == INVALID_HANDLE_VALUE || !GetFileInformationByHandle(file.value, &info)) return false;
    const std::array<uint32_t, 7> identity{info.dwVolumeSerialNumber, info.nFileIndexHigh, info.nFileIndexLow,
        info.nFileSizeHigh, info.nFileSizeLow, info.ftLastWriteTime.dwHighDateTime, info.ftLastWriteTime.dwLowDateTime};
    if (checked.known && checked.identity == identity) return checked.valid;
    bool validImage = false;
    if (!info.nFileSizeHigh && info.nFileSizeLow && info.nFileSizeLow <= 64 * 1024 * 1024) {
        std::vector<uint8_t> bytes(info.nFileSizeLow);
        DWORD count = 0;
        if (!ReadFile(file.value, bytes.data(), info.nFileSizeLow, &count, nullptr) || count != info.nFileSizeLow)
            return false; // Retry a short read even if the artifact's identity stays the same.
        auto *dictionary = chengyin_dictionary_new_binary(bytes.data(), bytes.size());
        validImage = dictionary != nullptr;
        chengyin_dictionary_free(dictionary);
    }
    checked = {identity, true, validImage};
    return validImage;
}
OfficialDictionaryStatus OfficialDictionaryProbe::inspect(const std::wstring &index) {
    OfficialDictionaryStatus status;
    status.indexReadable = readOfficialState(index, status.state);
    if (!status.indexReadable || status.state.current <= CHENGYIN_DATA_REVISION) return status;
    if (valid(index, status.state.current, current_)) status.revision = status.state.current;
    status.canRollback = status.state.previous <= CHENGYIN_DATA_REVISION || valid(index, status.state.previous, previous_);
    return status;
}
ChengyinDictionary *loadOfficialDictionary(const std::wstring &index, uint32_t revision) {
    if (index.empty() || revision <= CHENGYIN_DATA_REVISION) return nullptr;
    std::vector<uint8_t> bytes;
    return readSmallFile(artifact(index, revision, L".mswydict"), bytes, 64 * 1024 * 1024)
        ? chengyin_dictionary_new_binary(bytes.data(), bytes.size()) : nullptr;
}
bool activateOfficialDictionary(const std::wstring &index, uint32_t revision,
                                const std::vector<uint8_t> &binary, const std::vector<uint8_t> &notices, bool repairOnly) {
    if (notices.empty() || binary.empty() || revision <= CHENGYIN_DATA_REVISION) return false;
    auto *verified = chengyin_dictionary_new_binary(binary.data(), binary.size());
    if (!verified) return false;
    chengyin_dictionary_free(verified);
    UpdateLock guard;
    OfficialState state;
    if (!guard.held || !readOfficialState(index, state)) return false;
    const auto noticeFile = artifact(index, revision, L".txt"), binaryFile = artifact(index, revision, L".mswydict");
    if (revision == state.current && revision == state.highest) {
        // Another worker may have repaired this revision, or the user may have
        // rolled back during download. Only the still-active revision is eligible.
        const auto matches = [](const std::wstring &path, const std::vector<uint8_t> &expected) {
            std::vector<uint8_t> local;
            return readSmallFile(path, local, expected.size()) && local == expected;
        };
        const bool noticesMatch = matches(noticeFile, notices), binaryMatches = matches(binaryFile, binary);
        if (noticesMatch && binaryMatches) return true;
        if ((!noticesMatch && !atomicWrite(noticeFile, notices)) || (!binaryMatches && !atomicWrite(binaryFile, binary)))
            return false;
        return publish(index, state); // wake pending hosts, preserving both rollback revisions
    }
    // A reset index is an empty state. A download started as a repair cannot
    // turn that explicit reset into an installation.
    if (repairOnly || revision <= state.highest || !atomicWrite(noticeFile, notices) || !atomicWrite(binaryFile, binary)) return false;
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
