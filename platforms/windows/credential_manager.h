// SPDX-License-Identifier: GPL-3.0-or-later
//
// The Windows Credential Manager half of `sync::CredentialStore` (stage 2, MYS-3170).
//
// One generic credential per account, named by `sync::credentialTarget`, persisted for the
// local machine so it survives a reboot but stays out of the user's roaming profile. The
// secret lives in the user's own credential vault, never in `preferences.ini`, never in the
// learning directory and never in a command line — the three places the task card names.
//
// `CredReadW`'s "not found" is reported as `Missing`; a vault that cannot be opened (a policy
// forbidding persistence, a roaming profile that is unavailable) is `Locked`, so the settings
// page says "credentials unavailable" instead of asking for the password again.
#pragma once

#include "sync_host.h"

#include <windows.h>
#include <string>

namespace chengyin {
namespace sync {

class CredentialManagerStore final : public CredentialStore {
  public:
    CredentialManagerStore() = default;
    ~CredentialManagerStore() override = default;
    CredentialManagerStore(const CredentialManagerStore &) = delete;
    CredentialManagerStore &operator=(const CredentialManagerStore &) = delete;

    Result load(const std::string &account, std::string &secret, std::string &error) override;
    bool store(const std::string &account, const std::string &secret, std::string &error) override;
    bool erase(const std::string &account, std::string &error) override;

    // The credential's user name as recorded beside the secret, or empty. Used by the settings
    // page to show which account a stored password belongs to without reading the password.
    static std::wstring storedUser(const std::string &account);
};

} // namespace sync
} // namespace chengyin
