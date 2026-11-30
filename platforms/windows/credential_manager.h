// SPDX-License-Identifier: GPL-3.0-or-later
//
// The Windows Credential Manager half of `sync::CredentialStore` (stage 2, MYS-3170).
//
// One generic credential per sync relationship -- server, directory and account -- named by
// `sync::credentialTarget` and persisted for the local machine, so it survives a reboot but stays
// out of the user's roaming profile. Keying on the relationship rather than the account is what
// keeps a password saved for one server from being offered to another that happens to use the
// same account name.
//
// The secret lives in the user's own credential vault, never in `preferences.ini`, never in the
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

    // `target` is `sync::credentialTarget(settings)`: the relationship, already encoded. `user` is
    // the account name recorded beside the secret, kept so the vault entry reads sensibly.
    Result load(const std::string &target, std::string &secret, std::string &error) override;
    bool store(const std::string &target, const std::string &secret, std::string &error) override;
    bool erase(const std::string &target, std::string &error) override;
    // Stores with the account name recorded beside the secret, so the vault entry shows who it
    // belongs to. The lookup itself is always by `target`.
    bool storeFor(const std::string &target, const std::string &user, const std::string &secret,
                  std::string &error);

    // The credential's user name as recorded beside the secret, or empty. Used by the settings
    // page to show which account a stored password belongs to without reading the password.
    static std::wstring storedUser(const std::string &target);
};

} // namespace sync
} // namespace chengyin
