// SPDX-License-Identifier: GPL-3.0-or-later
#include "secret_service_store.h"

#include <algorithm>
#include <string>

#if defined(CHENGYIN_HAVE_LIBSECRET)
#include <libsecret/secret.h>
#endif

namespace chengyin {
namespace sync {
namespace {

#if defined(CHENGYIN_HAVE_LIBSECRET)
// This build's own namespace, so an entry can never be confused with another application's.
// The only attribute is the relationship's own name (`sync::credentialTarget`), which already
// folds in server, directory and account. Keying on the account alone would let a password saved
// for one server be offered to another that happens to use the same login name.
const SecretSchema *schema() {
    static const SecretSchema value = [] {
        SecretSchema schema{};
        schema.name = "top.zztweb.chengyin.WebDav";
        schema.flags = SECRET_SCHEMA_NONE;
        schema.attributes[0] = {"target", SECRET_SCHEMA_ATTRIBUTE_STRING};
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

// Only libsecret's own enum is turned into text: no message, no D-Bus detail, no path. The
// numeric code is appended because it is an enum, not content, and without it a failure reported
// from a machine this project cannot inspect is undiagnosable.
std::string describeSecretError(const GError *error) {
    if (error == nullptr) {
        // libsecret answers a call it could not perform with a success flag AND no GError when
        // the session has no bus or no provider at all. Naming that case explicitly is what turns
        // "code 0" into something a user or a log can act on.
        return "系统没有可用的 Secret Service（未运行或未连接会话总线）";
    }
    std::string text;
    switch (error->code) {
    case SECRET_ERROR_NO_SUCH_OBJECT: text = "系统凭据库中没有该条目"; break;
    case SECRET_ERROR_IS_LOCKED: text = "系统凭据库已锁定"; break;
    case SECRET_ERROR_PROTOCOL: text = "系统凭据库服务未运行或无法连接"; break;
    case SECRET_ERROR_ALREADY_EXISTS: text = "系统凭据库中已存在同一条目"; break;
    case SECRET_ERROR_INVALID_FILE_FORMAT: text = "系统凭据库的文件格式无效"; break;
    case SECRET_ERROR_MISMATCHED_SCHEMA: text = "系统凭据库中的条目属性不匹配"; break;
    case SECRET_ERROR_NO_MATCHING_ATTRIBUTE: text = "系统凭据库请求缺少必要属性"; break;
    case SECRET_ERROR_WRONG_TYPE: text = "系统凭据库中的条目类型不符"; break;
    default: text = "系统凭据库返回错误"; break;
    }
    text += "（libsecret 代码 " + std::to_string(error->code) + "）";
    return text;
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

CredentialStore::Result SecretServiceCredentialStore::load(const std::string &target,
                                                           std::string &secret,
                                                           std::string &error) {
    error.clear();
    secret.clear();
#if !defined(CHENGYIN_HAVE_LIBSECRET)
    (void)target;
    error = "本次构建未链接 libsecret，无法读取系统凭据库";
    return Result::Failed;
#else
    if (target.empty()) {
        error = "凭据目标为空";
        return Result::Missing;
    }
    GError *failure = nullptr;
    // A synchronous lookup on the caller's thread. The callers are the worker's round start and
    // the settings page, never a key event: the task card requires that separation.
    gchar *value = secret_password_lookup_sync(schema(), nullptr, &failure, "target",
                                               target.c_str(), nullptr);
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

bool SecretServiceCredentialStore::store(const std::string &target, const std::string &secret,
                                         std::string &error) {
    error.clear();
#if !defined(CHENGYIN_HAVE_LIBSECRET)
    (void)target;
    (void)secret;
    error = "本次构建未链接 libsecret，无法保存到系统凭据库";
    return false;
#else
    if (target.empty() || secret.empty()) {
        error = "凭据目标与密码都不能为空";
        return false;
    }
    GError *failure = nullptr;
    // `SECRET_COLLECTION_DEFAULT` is the session's default collection rather than a name this
    // build chooses: whichever provider answers decides where the item lives.
    const gboolean ok = secret_password_store_sync(schema(), SECRET_COLLECTION_DEFAULT,
                                                   "澄音输入法 WebDAV 同步", secret.c_str(), nullptr,
                                                   &failure, "target", target.c_str(), nullptr);
    if (failure != nullptr) {
        error = describeSecretError(failure);
        g_error_free(failure);
        return false;
    }
    if (!ok) {
        error = "系统凭据库拒绝了写入";
        return false;
    }
    // libsecret can answer "no error" without having stored anything -- on a session with no bus
    // it reports success and simply does nothing. Reading the value back is the only way to tell a
    // real write from that, and reporting success for a password that was silently dropped would
    // leave the user with a sync that reports Auth on every round and no explanation.
    gchar *check = secret_password_lookup_sync(schema(), nullptr, nullptr, "target",
                                               target.c_str(), nullptr);
    const bool landed = check != nullptr && secret == check;
    if (check != nullptr) {
        volatile gchar *bytes = check;
        for (size_t i = 0; i < secret.size(); ++i) { bytes[i] = 0; }
        secret_password_free(check);
    }
    if (!landed) {
        error = "系统凭据库未保存该密码（会话没有可用的 Secret Service）";
        return false;
    }
    return true;
#endif
}

bool SecretServiceCredentialStore::erase(const std::string &target, std::string &error) {
    error.clear();
#if !defined(CHENGYIN_HAVE_LIBSECRET)
    (void)target;
    error = "本次构建未链接 libsecret，无法访问系统凭据库";
    return false;
#else
    if (target.empty()) {
        error = "凭据目标为空";
        return false;
    }
    GError *failure = nullptr;
    secret_password_clear_sync(schema(), nullptr, &failure, "target", target.c_str(), nullptr);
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
