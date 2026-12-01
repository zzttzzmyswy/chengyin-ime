// SPDX-License-Identifier: GPL-3.0-or-later
#include "credential_manager.h"

#include <wincred.h>

#include <algorithm>
#include <vector>

namespace chengyin {
namespace sync {
namespace {

std::wstring widen(const std::string &text) {
    if (text.empty()) { return std::wstring(); }
    const int needed =
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()),
                            nullptr, 0);
    if (needed <= 0) { return std::wstring(); }
    std::wstring out(static_cast<size_t>(needed), L'\0');
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()),
                            out.data(), needed) != needed) {
        return std::wstring();
    }
    return out;
}

} // namespace

CredentialStore::Result CredentialManagerStore::load(const std::string &target,
                                                     std::string &secret, std::string &error) {
    error.clear();
    secret.clear();
    if (target.empty()) {
        error = "凭据目标为空";
        return Result::Missing;
    }
    const std::wstring wide = widen(target);
    if (wide.empty()) {
        error = "凭据目标不是有效的 UTF-8";
        return Result::Failed;
    }
    const std::wstring &name = wide;
    PCREDENTIALW credential = nullptr;
    if (!CredReadW(name.c_str(), CRED_TYPE_GENERIC, 0, &credential)) {
        switch (GetLastError()) {
        case ERROR_NOT_FOUND:
        case ERROR_NO_SUCH_LOGON_SESSION:
            // Nothing stored yet. The second code also covers a logon session with no vault at
            // all, which for this feature is the same "the user has not saved a password".
            return Result::Missing;
        case ERROR_ACCESS_DENIED:
        case ERROR_NO_SUCH_DOMAIN:
            error = "Windows 凭据管理器拒绝了读取";
            return Result::Locked;
        default:
            error = "Windows 凭据管理器读取出错";
            return Result::Failed;
        }
    }
    secret.assign(reinterpret_cast<const char *>(credential->CredentialBlob),
                  credential->CredentialBlobSize);
    // The vault's own copy is a plaintext blob; wipe it before handing it back.
    if (credential->CredentialBlobSize != 0) {
        SecureZeroMemory(credential->CredentialBlob, credential->CredentialBlobSize);
    }
    CredFree(credential);
    return secret.empty() ? Result::Missing : Result::Stored;
}

bool CredentialManagerStore::store(const std::string &target, const std::string &secret,
                                   std::string &error) {
    // The vault entry's user name is this program's own: the account is part of `target`'s
    // attributes already, and a reader of the vault should see which program owns the entry.
    return storeFor(target, "ChengyinIME", secret, error);
}

bool CredentialManagerStore::storeFor(const std::string &target, const std::string &user,
                                      const std::string &secret, std::string &error) {
    error.clear();
    if (target.empty() || secret.empty()) {
        error = "凭据目标与密码都不能为空";
        return false;
    }
    const std::wstring name = widen(target);
    const std::wstring owner = widen(user);
    if (name.empty() || owner.empty()) {
        error = "凭据目标不是有效的 UTF-8";
        return false;
    }
    // CRED_PERSIST_LOCAL_MACHINE: the password survives a reboot but does not roam to another
    // machine, which is the scope a per-device sync account belongs to.
    CREDENTIALW credential{};
    credential.Type = CRED_TYPE_GENERIC;
    credential.TargetName = const_cast<LPWSTR>(name.c_str());
    credential.UserName = const_cast<LPWSTR>(owner.c_str());
    credential.Persist = CRED_PERSIST_LOCAL_MACHINE;
    credential.CredentialBlobSize = static_cast<DWORD>(secret.size());
    credential.CredentialBlob =
        reinterpret_cast<LPBYTE>(const_cast<char *>(secret.data()));
    if (!CredWriteW(&credential, 0)) {
        error = GetLastError() == ERROR_ACCESS_DENIED ? "Windows 凭据管理器拒绝了写入"
                                                      : "Windows 凭据管理器写入失败";
        return false;
    }
    return true;
}

bool CredentialManagerStore::erase(const std::string &target, std::string &error) {
    error.clear();
    if (target.empty()) {
        error = "凭据目标为空";
        return false;
    }
    const std::wstring name = widen(target);
    if (name.empty()) {
        error = "凭据目标不是有效的 UTF-8";
        return false;
    }
    if (!CredDeleteW(name.c_str(), CRED_TYPE_GENERIC, 0)) {
        // Deleting what is not there is success: "forget password" has to work on a
        // half-configured account as well.
        if (GetLastError() == ERROR_NOT_FOUND) { return true; }
        error = "Windows 凭据管理器删除失败";
        return false;
    }
    return true;
}

std::wstring CredentialManagerStore::storedUser(const std::string &target) {
    if (target.empty()) { return std::wstring(); }
    const std::wstring name = widen(target);
    if (name.empty()) { return std::wstring(); }
    PCREDENTIALW credential = nullptr;
    if (!CredReadW(name.c_str(), CRED_TYPE_GENERIC, 0, &credential)) { return std::wstring(); }
    std::wstring user = credential->UserName ? credential->UserName : L"";
    if (credential->CredentialBlobSize != 0) {
        SecureZeroMemory(credential->CredentialBlob, credential->CredentialBlobSize);
    }
    CredFree(credential);
    return user;
}

} // namespace sync
} // namespace chengyin
