// SPDX-License-Identifier: GPL-3.0-or-later
//
// Desktop sync settings and the pieces both hosts need around them (stage 2, MYS-3170).
//
// A settings page, a profile path and an installation identity are the host-owned half of the
// transport in `webdav_sync.cpp`; the merge semantics stay in `chengyin-core`. Everything in
// this file is deliberately platform-neutral so Windows and Fcitx 5 answer the same questions
// the same way:
//
//  * What a saved configuration means, and what the user has to be told about it. A blank
//    account, a directory that is not a directory, or a server address that is not HTTPS is a
//    Settings problem rather than a network one, and saying so requires no I/O.
//  * How the installation identity is created, persisted and read back. A device identity is
//    16 bytes that must not be minted twice for one installation: re-minting it strands the
//    device's own remote envelope, and copying it to a second machine makes two hosts write
//    the same file. It lives beside the learning queue, in the clear, because it is not a
//    secret — it is a file name.
//  * The non-secret half of an account: the user name, which account a stored credential
//    belongs to, and whether the two still match. The password itself never appears here.
//
// What this file deliberately does NOT contain: any credential store, any UI toolkit, any
// socket. Those are the two per-platform adapters (`windows_sync.cpp`, the Fcitx addon) built
// on top of it.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

namespace chengyin {
namespace sync {

// The same 16 bytes `chengyin_sync_new` refuses to see degenerate: all zero, or sixteen equal
// bytes. Checking it here as well is what turns "the file on disk is nonsense" into a reported
// configuration error instead of a mysterious Auth round next to a network.
inline constexpr size_t kDeviceBytes = 16;

// What the settings page holds. The password is NOT part of it: the page writes it straight to
// the platform credential store and never keeps it, so no saved file, no log line, no status
// text and no crash dump of this struct can contain it.
struct Settings {
    // The account the user configured, in the credential store's own namespace.
    std::string account;
    // `https://host[:port][/path-prefix]`. Empty means sync has never been configured.
    std::string serverUrl;
    // Directory below the URL prefix. The transport's own default, so an empty value means the
    // shipped layout rather than "the root".
    std::string directory = "chengyin/v1";
    // Whether the user switched sync on. Off is the default for every existing installation:
    // an upgraded profile keeps learning locally and touches no network until asked.
    bool enabled = false;

    // True when there is a complete account to sync with. A blank server is "not configured"
    // rather than a malformed address, and the page says so differently.
    bool configured() const { return !serverUrl.empty() && !account.empty(); }
    bool operator==(const Settings &other) const {
        return account == other.account && serverUrl == other.serverUrl &&
               directory == other.directory && enabled == other.enabled;
    }
    bool operator!=(const Settings &other) const { return !(*this == other); }
};

// A digest of what a pending queue belongs to: server, directory and account. Short enough for
// a directory name, long enough that two scopes do not collide by accident.
std::string scopeId(const Settings &);

// The credential store's target name for one sync relationship.
//
// Keyed on the scope -- server, directory and account together -- rather than on the account
// alone. A saved account name is not unique across servers: two WebDAV providers routinely both
// use an address as the login, and the same person may point one installation at a personal
// server and a work server with the same name. Keying on the account would let a password saved
// for the first relationship be sent to the second, which is the one failure this whole layer
// exists to prevent. Switching between two configured relationships therefore keeps each one's
// password, and switching back finds it again.
std::string credentialTarget(const Settings &);

// Reads and writes the non-secret half. The text format is a small, strictly validated
// `key=value` file — the same shape `preferences.cpp` uses for the INI it already owns, minus
// the UTF-16 encoding, because this file is only ever read by this module.
//
// `load` leaves `out` untouched and returns false when the file is damaged or holds a value
// this build refuses; the caller then keeps its previous settings rather than half-adopting
// them. A missing file is not damage: it returns true with `out` set to the defaults.
bool loadSettings(const std::string &path, Settings &out, std::string &error);
bool saveSettings(const std::string &path, const Settings &, std::string &error);

// The account the user name came from when a sync was configured, and the check a settings
// page performs before it reuses a stored password: a credential saved for another account
// must not be sent to this one's server.
struct StoredAccount {
    std::string account;   // what `credentialTarget` was built from
    std::string userName;  // the Basic/Digest user recorded alongside it
};

// The installation identity: 16 bytes, persisted once, read back every start.
//
// It is created from the best entropy the platform offers and never from a counter or a clock,
// because two machines set up in the same second must not collide. `loadOrCreateDevice` reads
// the existing bytes when the file is intact, writes a fresh identity when the file is absent,
// and refuses — rather than silently re-minting — when the file exists but does not hold 16
// usable bytes. A damaged identity is a fact the user has to be told about: re-minting it would
// orphan everything this installation has already uploaded.
bool loadDeviceFile(const std::string &path, std::array<uint8_t, kDeviceBytes> &out,
                    std::string &error);
// Reads an existing identity without creating one. Returns true with `present == false` when there
// is no file, which is the ordinary state of an installation that has never enabled sync: creating
// the file there would put a sync artifact in a profile directory that does not use sync at all.
bool readDeviceFile(const std::string &path, std::array<uint8_t, kDeviceBytes> &out, bool &present,
                    std::string &error);
bool saveDeviceFile(const std::string &path, const std::array<uint8_t, kDeviceBytes> &,
                    std::string &error);
// True when the bytes can identify one of two replicas: not all zero, not all equal.
bool usableDevice(const std::array<uint8_t, kDeviceBytes> &);
// Fills `out` from the platform entropy source. False when none is available, in which case the
// caller must report a configuration error rather than invent an identity.
bool freshDevice(std::array<uint8_t, kDeviceBytes> &out);

// Binds the configured account to the user the credential store holds. Persisted inside the
// settings file's `StoredUser` key so the page can answer "is this password for this account?"
// without touching the credential store on every paint.
struct AccountBinding {
    std::string account;
    std::string user;
    bool matches(const Settings &settings) const {
        return !settings.account.empty() && account == settings.account;
    }
};

// What the settings page shows. Derived from the settings, the last round's outcome and the
// credential store's answer; every string here is fixed text plus counters, never a URL path,
// a user name or anything the user typed.
enum class Condition {
    // No account yet (or sync off): the page explains what to fill in.
    Unconfigured,
    // Configured and switched on, no round has run yet.
    Ready,
    // A round is running or queued.
    Syncing,
    // The last round converged: both sides hold the same learned preferences.
    Synced,
    // Offline or the server is unreachable; local learning continues and the queue is kept.
    Pending,
    // The stored credential was refused, or the credential store could not be read.
    CredentialProblem,
    // The server answered with something this build will not use (bad snapshot, wrong URL).
    ConfigurationProblem,
    // Local files could not be read or replaced.
    StorageProblem,
};

// What the page is told about one planned round, without any I/O.
struct Assessment {
    Condition condition = Condition::Unconfigured;
    // Fixed Chinese text for the settings page. Empty when `condition` already says everything.
    std::string headline;
    // True when the settings themselves have to change before a round can succeed. A transient
    // failure is not one: the queue is kept and the next round retries.
    bool needsSettings = false;
};

// Classifies the settings alone — before any network or credential access — so a typo is
// reported as a typo instead of as an authentication failure a round later. `credentialReady`
// is the credential store's own answer (false: nothing stored, locked, or unreadable).
Assessment assess(const Settings &, bool credentialReady);

// Folds one round's reported error into the condition. `errorName` is the transport's stable
// lower-case word from `webdav::Status`; keeping it a string here is what lets this file stay
// independent of the transport's header while still mapping every class.
Condition conditionForError(const std::string &errorName, bool converged);

// The default settings path for one host: the directory the profile lives in, plus this file.
std::string settingsPathFor(const std::string &profilePath);
std::string devicePathFor(const std::string &profilePath);

} // namespace sync
} // namespace chengyin
