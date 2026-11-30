// SPDX-License-Identifier: GPL-3.0-or-later
//
// The Secret Service half of `sync::CredentialStore` (stage 2, MYS-3170).
//
// The Fcitx adapter talks to whatever provider the session's D-Bus offers — GNOME Keyring,
// KWallet's Secret Service bridge, KeePassXC — through libsecret. It never sees a file path, a
// keyring name or a collection: an item is looked up by the schema's own attributes, so the
// store that answers is the user's choice, not this build's.
//
// Two rules from the task card are enforced here rather than in the caller:
//
//  * **The secret never leaves this class in any other form.** No method logs, formats or
//    reports it; every failure is a fixed word. The only strings that travel out are the
//    target (a store key, not a secret) and a short classification.
//  * **A locked collection is not "no password".** libsecret reports the difference through
//    `Secret.Error`/the daemon's own error, and mapping it to `Locked` is what lets the settings
//    page say "unlock the keyring" instead of asking the user to retype a correct password.
#pragma once

#include "sync_host.h"

#include <string>

namespace chengyin {
namespace sync {

// libsecret-backed store for one host. Construction is cheap and performs no I/O; the first
// load() is what talks to D-Bus. `available` reports whether this build was compiled against
// libsecret at all, so a distribution without it still links and reports a clear message
// instead of silently pretending to save passwords.
class SecretServiceCredentialStore final : public CredentialStore {
  public:
    SecretServiceCredentialStore();
    ~SecretServiceCredentialStore() override;
    SecretServiceCredentialStore(const SecretServiceCredentialStore &) = delete;
    SecretServiceCredentialStore &operator=(const SecretServiceCredentialStore &) = delete;

    static bool available();
    // `target` is `sync::credentialTarget(settings)`: the whole relationship, already encoded.
    Result load(const std::string &target, std::string &secret, std::string &error) override;
    bool store(const std::string &target, const std::string &secret, std::string &error) override;
    bool erase(const std::string &target, std::string &error) override;

};

} // namespace sync
} // namespace chengyin
