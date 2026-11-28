// SPDX-License-Identifier: GPL-3.0-or-later
#include "official_dictionary.h"
#include "preferences.h"
#include "update.h"
#include <bcrypt.h>
#include <array>
#include <cstdio>
#include <filesystem>
#include <map>
#include <memory>
#include <stdexcept>

namespace {
using Bytes = std::vector<uint8_t>;
using Dictionary = std::unique_ptr<ChengyinDictionary, decltype(&chengyin_dictionary_free)>;
using Session = std::unique_ptr<ChengyinSession, decltype(&chengyin_session_free)>;
namespace fs = std::filesystem;
void require(bool condition, const char *why) {
    if (!condition) throw std::runtime_error(why);
}
Bytes bytes(const std::string &s) { return {s.begin(), s.end()}; }
struct FixtureFolder {
    fs::path path = fs::temp_directory_path() / (L"chengyin-official-" + std::to_wstring(GetCurrentProcessId())
                                                + L"-" + std::to_wstring(GetTickCount64()));
    FixtureFolder() { require(fs::create_directory(path), "create a new isolated fixture directory"); }
    ~FixtureFolder() { std::error_code ec; fs::remove_all(path, ec); }
};
Bytes read(const fs::path &path) {
    Bytes data;
    require(chengyin::readSmallFile(path.wstring(), data, 64 * 1024 * 1024), "read fixture");
    return data;
}
std::string digest(const Bytes &data) {
    BCRYPT_ALG_HANDLE algorithm{};
    std::array<uint8_t, 32> hash{};
    require(BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) >= 0, "open SHA-256");
    const auto result = BCryptHash(algorithm, nullptr, 0, const_cast<PUCHAR>(data.data()),
                                   static_cast<ULONG>(data.size()), hash.data(), static_cast<ULONG>(hash.size()));
    BCryptCloseAlgorithmProvider(algorithm, 0);
    require(result >= 0, "hash fixture");
    const char hex[] = "0123456789abcdef";
    std::string text;
    for (auto octet : hash) { text += hex[octet >> 4]; text += hex[octet & 15]; }
    return text;
}
Dictionary fromText(const std::string &text) {
    return {chengyin_dictionary_new_tsv(reinterpret_cast<const uint8_t *>(text.data()), text.size()), chengyin_dictionary_free};
}
Bytes serialize(const Dictionary &d) {
    const int size = chengyin_dictionary_binary(d.get(), nullptr, 0);
    require(size > 0, "fixture compiles to a binary dictionary");
    Bytes binary(size);
    require(chengyin_dictionary_binary(d.get(), binary.data(), binary.size()) == size, "serialize dictionary");
    return binary;
}
Session compose(ChengyinDictionary *dictionary) {
    Session s(chengyin_session_new_with_dictionary(dictionary), chengyin_session_free);
    require(s && chengyin_session_configure(s.get(), 9, 0) == 0, "create session, disable personal learning");
    for (char c : std::string("weixin"))
        require(chengyin_session_process(s.get(), c, 0) == CHENGYIN_HANDLED, "compose weixin");
    return s;
}
bool selectFirstPage(Session &s, const std::string &word) {
    std::array<uint8_t, CHENGYIN_MAX_TEXT_BYTES + 1> buffer{};
    for (int i = 0; i < chengyin_session_candidate_count(s.get()); ++i) {
        require(chengyin_session_text(s.get(), CHENGYIN_TEXT_CANDIDATE, i, buffer.data(), buffer.size()) > 0, "read candidate");
        if (reinterpret_cast<const char *>(buffer.data()) != word) continue;
        chengyin_session_process(s.get(), CHENGYIN_KEY_SELECT_1 + i, 0);
        require(chengyin_session_text(s.get(), CHENGYIN_TEXT_COMMIT, 0, buffer.data(), buffer.size()) > 0 &&
                reinterpret_cast<const char *>(buffer.data()) == word, "selected candidate commits its exact text");
        return true;
    }
    return false;
}
const std::wstring commitsUrl = L"https://api.github.com/repos/zzttzzmyswy/chengyin-ime/commits?sha=main&per_page=1";
const std::string sha(40, 'c');
const std::wstring manifestUrl = L"https://raw.githubusercontent.com/zzttzzmyswy/chengyin-ime/" +
                                 std::wstring(sha.begin(), sha.end()) + L"/data/dictionary-release.json";
struct Release {
    std::map<std::wstring, Bytes> files;
    std::vector<std::wstring> requests;
    std::wstring dictionaryUrl, noticesUrl;
    Release(uint32_t revision, const Bytes &dictionary) {
        const auto base = std::wstring(chengyin::kReleases) + L"/download/dictionary-r" + std::to_wstring(revision) + L"/";
        const Bytes notices = bytes("Provenance and redistribution notices for this fixture.");
        dictionaryUrl = base + L"daily.mswydict";
        noticesUrl = base + L"dictionary-notices.txt";
        files[commitsUrl] = bytes("[{\"sha\":\"" + sha + "\",\"commit\":{\"verification\":{\"verified\":true,\"reason\":\"valid\"}}}]");
        const auto description = [](const Bytes &data) {
            return "{\"bytes\":" + std::to_string(data.size()) + ",\"sha256\":\"" + digest(data) + "\"}";
        };
        files[manifestUrl] = bytes("{\"schema\":1,\"format\":2,\"revision\":" + std::to_string(revision)
            + ",\"files\":{\"daily.mswydict\":" + description(dictionary)
            + ",\"dictionary-notices.txt\":" + description(notices) + "}}");
        files[dictionaryUrl] = dictionary;
        files[noticesUrl] = notices;
    }
    chengyin::DictionaryFetch reader() {
        requests.clear();
        return [this](const std::wstring &url, Bytes &out, size_t limit) {
            requests.push_back(url);
            const auto it = files.find(url);
            if (it == files.end() || it->second.size() > limit) return false;
            out = it->second;
            return true;
        };
    }
};
}

int wmain(int argc, wchar_t **argv) try {
    using namespace chengyin;
    require(argc == 2, "pass the shipped daily.mswydict");
    FixtureFolder folder;
    const auto index = (folder.path / L"official-index").wstring();
    const auto custom = folder.path / L"dictionary.custom", profile = folder.path / L"learning.profile";
    const auto privateVocabulary = serialize(fromText("ce'shi\t测试私词\t100\n"));
    require(atomicWrite(custom.wstring(), privateVocabulary), "seed private vocabulary");
    auto *trained = chengyin_profile_new(nullptr, 0);
    require(trained && chengyin_profile_record_selection(trained, reinterpret_cast<const uint8_t *>("ceshi"), 5,
            reinterpret_cast<const uint8_t *>("测试"), 6, 0) == 0 && saveProfile(profile.wstring(), trained),
            "seed isolated learning data");
    chengyin_profile_free(trained);
    const auto privateProfile = read(profile);
    const auto builtIn = fromText("wei'xin\t维新\t500\n");
    auto oldSession = compose(builtIn.get());
    require(!selectFirstPage(oldSession, "微信"), "old fixture lacks WeChat");
    const uint32_t next = CHENGYIN_DATA_REVISION + 1, latest = next + 1;
    const Bytes shipped = read(argv[1]);
    Release published(next, shipped);
    std::wstring message;
    require(updateOfficialDictionary(index, message, published.reader()) &&
            published.requests == std::vector<std::wstring>{commitsUrl, manifestUrl, published.noticesUrl, published.dictionaryUrl},
            "verified commit, immutable manifest, notices and dictionary activate in sequence");
    auto current = [&](uint32_t expected) {
        OfficialState state;
        require(readOfficialState(index, state) && activeOfficialRevision(state) == expected, "active revision");
        return Dictionary(state.current ? loadOfficialDictionary(index, state.current) : chengyin_dictionary_clone(builtIn.get()),
                          chengyin_dictionary_free);
    };
    auto adopted = compose(current(next).get());
    require(selectFirstPage(adopted, "微信") && selectFirstPage(oldSession, "维新"),
            "new session can commit WeChat while the ongoing composition keeps its old candidate");
    const auto activeIndex = read(index);
    const auto freshBytes = serialize(fromText("wei'xin\t崭新候选\t500\n"));
    auto rejected = [&](Release &bad, size_t expectedRequests) {
        require(!updateOfficialDictionary(index, message, bad.reader()) && bad.requests.size() == expectedRequests,
                "invalid update is rejected at its expected verification step");
        require(read(index) == activeIndex, "invalid update preserves published pointer and rollback state");
    };
    Release bad(latest, freshBytes);
    const auto healthy = bad.files;
    bad.files.clear();
    rejected(bad, 1); // offline
    bad.files = healthy;
    bad.files[commitsUrl] = bytes("[{\"sha\":\"" + sha + "\",\"commit\":{\"verification\":{\"verified\":false,\"reason\":\"valid\"}}}]");
    rejected(bad, 1);
    bad.files[commitsUrl] = bytes("[{\"sha\":\"" + sha + "\",\"commit\":{\"verification\":{\"verified\":true,\"reason\":\"unknown_key\"}}}]");
    rejected(bad, 1);
    bad.files = healthy;
    bad.files[manifestUrl] = bytes("{\"schema\":1,\"format\":99}");
    rejected(bad, 2);
    bad.files = healthy;
    bad.files[bad.noticesUrl].back() ^= 1;
    rejected(bad, 3);
    bad.files = healthy;
    bad.files[bad.dictionaryUrl].back() ^= 1;
    rejected(bad, 4);
    Release malformed(latest, bytes("damaged dictionary with a matching SHA256"));
    rejected(malformed, 4);
    const auto prefs = (folder.path / L"preferences.ini").wstring();
    Preferences disabled;
    disabled.autoUpdate = true;
    disabled.dictionaryUpdates = false;
    require(savePreferences(prefs, disabled), "persist independent dictionary opt-out");
    Release newer(latest, freshBytes);
    auto noNetwork = [&] {
        require(updateOfficialDictionaryOnLogin(prefs, index, newer.reader()) && newer.requests.empty() && read(index) == activeIndex,
                "background worker makes no requests and leaves state alone");
    };
    noNetwork();
    const std::wstring legacyPrefs = L"\ufeffVersion=1\nAutoUpdate=0\n";
    const auto *legacyData = reinterpret_cast<const uint8_t *>(legacyPrefs.data());
    require(atomicWrite(prefs, {legacyData, legacyData + legacyPrefs.size() * sizeof(wchar_t)}), "seed a legacy opt-out");
    Preferences migrated;
    require(tryLoadPreferences(prefs, migrated) && !migrated.dictionaryUpdates, "valid legacy preferences preserve the opt-out");
    noNetwork();
    require(atomicWrite(prefs, bytes("invalid preferences")), "simulate damaged preferences");
    noNetwork();
    require(updateOfficialDictionary(index, message, newer.reader()), "second revision activates");
    auto second = compose(current(latest).get());
    require(selectFirstPage(second, "崭新候选"), "second revision supplies its own first page");
    require(rollbackOfficialDictionary(index), "rollback to preceding download");
    auto firstAgain = compose(current(next).get());
    require(selectFirstPage(firstAgain, "微信"), "preceding release restored");
    require(updateOfficialDictionary(index, message, newer.reader()) && newer.requests.size() == 2,
            "automatic recheck respects rollback and downloads no assets");
    require(rollbackOfficialDictionary(index), "rollback to offline installer data");
    auto initial = compose(current(CHENGYIN_DATA_REVISION).get());
    require(!selectFirstPage(initial, "微信") && selectFirstPage(initial, "维新"), "embedded data selected after final rollback");
    require(read(custom) == privateVocabulary && read(profile) == privateProfile, "user dictionaries and learning are byte-identical");
    std::puts("PASS: offline update promotion, rejection, opt-out, two rollbacks and private file preservation");
    return 0;
} catch (const std::exception &e) {
    std::fprintf(stderr, "official dictionary FAIL: %s\n", e.what());
    return 1;
}
