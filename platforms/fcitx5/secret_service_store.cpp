// SPDX-License-Identifier: GPL-3.0-or-later
#include "secret_service_store.h"

#include <algorithm>

#if defined(CHENGYIN_HAVE_LIBSECRET)
#include <libsecret/secret.h>
#endif

namespace chengyin {
namespace sync {
namespace {

#if defined(CHENGYIN_HAVE_LIBSECRET)
// This build's own namespace, so an entry can never be confused with another application's.
// `account` is the only attribute: the server and the directory are not part of the key,
// because a user who moves to another server with the same account still has one password to
// manage, and the settings page asks for it by account.
const SecretSchema *schema() {
    static const SecretSchema value = [] {
        SecretSchema schema{};
        schema.name = "top.zztweb.chengyin.WebDav";
        schema.flags = SECRET_SCHEMA_NONE;
        schema.attributes[0] = {"account", SECRET_SCHEMA_ATTRIBUTE_STRING};
        schema.attributes[1] = {nullptr, SECRET_SCHEMA_ATTRIBUTE_STRING};
        return schema;
    }();
    return &value;
}

// A fixed classification of the GError libsecret produced. The message itself is never shown
// or logged: a provider is free to put a path, a keyring name or a D-Bus name in it.
CredentialStore::Result classify(const GError *error) {
    if (error == nullptr) { return CredentialStore::Result::Missing; }
    switch (error->code) {
    case SECRET_ERROR_NO_SUCH_OBJECT: return CredentialStore::Result::Missing;
    // Locked, or the service is absent / unreachable. From the settings page both mean "the
    // keyring is not usable right now" and neither is a wrong password.
    case SECRET_ERROR_IS_LOCKED:
    case SECRET_ERROR_PROTOCOL: return CredentialStore::Result::Locked;
    default: return CredentialStore::Result::Failed;
    }
}

// Only libsecret's own enum is turned into text: no message, no D-Bus detail, no path.
const char *describeSecretError(const GError *error) {
    if (error == nullptr) { return "系统凭据库返回未知错误"; }
    switch (error->code) {
    case SECRET_ERROR_NO_SUCH_OBJECT: return "系统凭据库中没有该条目";
    case SECRET_ERROR_IS_LOCKED: return "系统凭据库已锁定";
    case SECRET_ERROR_PROTOCOL: return "系统凭据库服务未运行或无法连接";
    default: return "系统凭据库返回错误";
    }
}
#endif

} // namespace

SecretServiceCredentialStore::SecretServiceCredentialStore() = default;
SecretServiceCredentialStore::~SecretServiceCredentialStore() = default;

bool SecretServiceCredentialStore::available() {
#if defined(CHENGYIN_HAVE_LIBSECRET)
    return true;
#else
    return false;
#endif
}

CredentialStore::Result SecretServiceCredentialStore::load(const std::string &account,
                                                           std::string &secret,
                                                           std::string &error) {
    error.clear();
    secret.clear();
#if !defined(CHENGYIN_HAVE_LIBSECRET)
    (void)account;
    error = "本次构建未链接 libsecret，无法读取系统凭据库";
    return Result::Failed;
#else
    if (account.empty()) {
        error = "账户为空";
        return Result::Missing;
    }
    GError *failure = nullptr;
    // A synchronous lookup on the caller's thread. The callers are the worker's round start and
    // the settings page, never a key event: the task card requires that separation.
    gchar *value = secret_password_lookup_sync(schema(), nullptr, &failure, "account",
                                               account.c_str(), nullptr);
    if (failure != nullptr) {
        const auto result = classify(failure);
        error = describeSecretError(failure);
        g_error_free(failure);
        return result;
    }
    if (value == nullptr) {
        // No error and no value is the ordinary "nothing stored yet" answer.
        return Result::Missing;
    }
    secret.assign(value);
    // libsecret allocates the plaintext with g_strdup; wipe before freeing, so the value is not
    // left in a freed block the next allocation can hand out.
    volatile gchar *bytes = value;
    for (size_t i = 0; i < secret.size(); ++i) { bytes[i] = 0; }
    secret_password_free(value);
    return Result::Stored;
#endif
}

bool SecretServiceCredentialStore::store(const std::string &account, const std::string &secret,
                                         std::string &error) {
    error.clear();
#if !defined(CHENGYIN_HAVE_LIBSECRET)
    (void)account;
    (void)secret;
    error = "本次构建未链接 libsecret，无法保存到系统凭据库";
    return false;
#else
    if (account.empty() || secret.empty()) {
        error = "账户与密码都不能为空";
        return false;
    }
    GError *failure = nullptr;
    // `SECRET_COLLECTION_DEFAULT` is the session's default collection rather than a name this
    // build chooses: whichever provider answers decides where the item lives.
    const gboolean ok = secret_password_store_sync(schema(), SECRET_COLLECTION_DEFAULT,
                                                   "澄音输入法 WebDAV 同步", secret.c_str(), nullptr,
                                                   &failure, "account", account.c_str(), nullptr);
    if (failure != nullptr) {
        error = describeSecretError(failure);
        g_error_free(failure);
        return false;
    }
    if (!ok) {
        error = "系统凭据库拒绝了写入";
        return false;
    }
    return true;
#endif
}

bool SecretServiceCredentialStore::erase(const std::string &account, std::string &error) {
    error.clear();
#if !defined(CHENGYIN_HAVE_LIBSECRET)
    (void)account;
    error = "本次构建未链接 libsecret，无法访问系统凭据库";
    return false;
#else
    if (account.empty()) {
        error = "账户为空";
        return false;
    }
    GError *failure = nullptr;
    secret_password_clear_sync(schema(), nullptr, &failure, "account", account.c_str(), nullptr);
    if (failure != nullptr) {
        // Erasing something that is not there is success: the page's "forget" button has to work
        // on a half-configured account too.
        const bool missing = failure->code == SECRET_ERROR_NO_SUCH_OBJECT;
        error = missing ? std::string(describeSecretError(failure)) : std::string();
        g_error_free(failure);
        return missing;
    }
    // libsecret returns FALSE when nothing matched; that is not a storage failure either.
    return true;
#endif
}

} // namespace sync
} // namespace chengyin
