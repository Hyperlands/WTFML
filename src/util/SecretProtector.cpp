/**
 * @file SecretProtector.cpp
 * @brief Windows DPAPI 和 Linux Secret Service 加密存储。
 */

#include "SecretProtector.hpp"

#include <QCoreApplication>
#include <QDebug>

// Linux 移植：此分支只在 Windows 目标或指定的 Windows 工具链启用。
#if defined(Q_OS_WIN)
// NOTE: windows.h 放在所有 Qt 头之后；NOMINMAX 给 std::min/std::max 让路。
#ifndef NOMINMAX
#define NOMINMAX
#endif
// Linux 移植：此头文件来自 Windows SDK，Linux 目标应使用独立平台实现。
#include <windows.h>
#include <dpapi.h>
#elif defined(Q_OS_LINUX)
#include <QDir>
#include <QLockFile>
#include <QScopeGuard>
#include <QStandardPaths>
#include <chrono>
#include <condition_variable>
#include <limits>
#include <memory>
#include <mutex>
#include <thread>
#pragma push_macro("signals")
#undef signals
#include <libsecret/secret.h>
#pragma pop_macro("signals")
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#endif

namespace SecretProtector {

QByteArray withMagic(const QByteArray &blob, const QByteArray &magic) {
    return magic + blob;
}

bool hasMagic(const QByteArray &stored, const QByteArray &magic) {
    return !magic.isEmpty() && stored.startsWith(magic);
}

// Linux 移植：此分支只在 Windows 目标或指定的 Windows 工具链启用。
#if defined(Q_OS_WIN)
namespace {
/// 调 DPAPI 的公共部分。out 用 LocalFree 还回去是微软的约定。
QByteArray dpapiCall(const QByteArray &input, bool protect, const wchar_t *description) {
    if (input.isEmpty()) {
        return {};
    }

    DATA_BLOB in{};
    in.pbData = reinterpret_cast<BYTE *>(const_cast<char *>(input.constData()));
    in.cbData = static_cast<DWORD>(input.size());

    DATA_BLOB out{};
    const BOOL ok = protect
                        ? CryptProtectData(&in, description, nullptr, nullptr, nullptr,
                                           CRYPTPROTECT_UI_FORBIDDEN, &out)
                        : CryptUnprotectData(&in, nullptr, nullptr, nullptr, nullptr,
                                             CRYPTPROTECT_UI_FORBIDDEN, &out);
    if (ok == FALSE) {
        qWarning() << "DPAPI" << (protect ? "加密" : "解密") << "失败，错误码"
                   << int(GetLastError());
        return {};
    }

    const QByteArray result(reinterpret_cast<const char *>(out.pbData), int(out.cbData));
    LocalFree(out.pbData);
    return result;
}
}  // namespace
#elif defined(Q_OS_LINUX)
namespace {
constexpr int kKeyBytes = 32;
constexpr int kNonceBytes = 12;
constexpr int kTagBytes = 16;
constexpr auto kLinuxMagic = "WTFML-GCM-1\n";

const SecretSchema kSchema{
    "io.github.wtfml.LauncherKey", SECRET_SCHEMA_NONE,
    {{"version", SECRET_SCHEMA_ATTRIBUTE_STRING}, {nullptr, SECRET_SCHEMA_ATTRIBUTE_STRING}},
    0, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr
};

// 桌面提示服务可能一直不返回。取消正在等待的 D-Bus 请求，让用户能重试。
template <typename Action>
auto withPromptDeadline(Action action) {
    const std::unique_ptr<GCancellable, decltype(&g_object_unref)> request(g_cancellable_new(), &g_object_unref);
    std::mutex mutex;
    std::condition_variable_any wait;
    const std::jthread deadline([&](std::stop_token stop) {
        std::unique_lock guard(mutex);
        wait.wait_for(guard, stop, std::chrono::seconds(60), [] { return false; });
        if (!stop.stop_requested()) g_cancellable_cancel(request.get());
    });
    return action(request.get());
}

QByteArray lookupKey(bool allowUnlock, bool &missing) {
    missing = false;
    GHashTable *attributes = secret_attributes_build(&kSchema, "version", "1", nullptr);
    GError *error = nullptr;
    GList *items = secret_service_search_sync(nullptr, &kSchema, attributes, SECRET_SEARCH_LOAD_SECRETS, nullptr, &error);
    g_hash_table_unref(attributes);
    const auto freeItems = qScopeGuard([&] { g_list_free_full(items, g_object_unref); });
    if (error) {
        g_error_free(error);
        return {};
    }
    if (!items) {
        missing = true;
        return {};
    }
    auto *item = SECRET_ITEM(items->data);
    if (allowUnlock && secret_item_get_locked(item)) {
        const bool unlocked = withPromptDeadline([&](GCancellable *request) {
            GList *locked = g_list_prepend(nullptr, item);
            const int count = secret_service_unlock_sync(secret_item_get_service(item), locked,
                                                         request, nullptr, nullptr);
            g_list_free(locked);
            return count > 0 && secret_item_load_secret_sync(item, request, nullptr);
        });
        if (!unlocked) return {};
    }
    SecretValue *value = secret_item_get_secret(item);
    if (!value) return {};
    gsize size = 0;
    const char *encoded = secret_value_get(value, &size);
    QByteArray key;
    if (encoded && size == 44) {
        key = QByteArray::fromBase64(QByteArray::fromRawData(encoded, qsizetype(size)),
                                     QByteArray::AbortOnBase64DecodingErrors);
    }
    secret_value_unref(value);
    if (key.size() == kKeyBytes) return key;
    OPENSSL_cleanse(key.data(), size_t(key.size()));
    return {};
}

QByteArray loadKey(bool create, bool allowUnlock, bool &missing) {
    QByteArray existing = lookupKey(allowUnlock, missing);
    if (!create || !missing) return existing;

    const QString runtime = QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation);
    if (runtime.isEmpty()) return {};
    QLockFile lock(QDir(runtime).filePath(QStringLiteral("wtfml-secret-service-key.lock")));
    // 检查不到密钥才加锁。已有项目仍锁定或本次取消解锁时，禁止重建该项目。
    if (!lock.tryLock(2000)) return {};
    existing = lookupKey(allowUnlock, missing);
    if (!missing) return existing;

    QByteArray key(kKeyBytes, Qt::Uninitialized);
    if (RAND_bytes(reinterpret_cast<unsigned char *>(key.data()), kKeyBytes) != 1) return {};
    auto encoded = key.toBase64();
    const auto wipe = qScopeGuard([&] { OPENSSL_cleanse(encoded.data(), size_t(encoded.size())); });
    const bool stored = withPromptDeadline([&](GCancellable *request) {
        return secret_password_store_sync(&kSchema, SECRET_COLLECTION_DEFAULT,
            "WTFML data protection", encoded.constData(), request, nullptr, "version", "1", nullptr);
    });
    if (stored) return key;
    OPENSSL_cleanse(key.data(), size_t(key.size()));
    return {};
}

QByteArray cryptLinux(const QByteArray &payload, const QByteArray &magic, bool encrypt, bool allowUnlock) {
    if (payload.size() > std::numeric_limits<int>::max() - kTagBytes) return {};
    bool missing = false;
    QByteArray key = loadKey(encrypt, allowUnlock, missing);
    if (key.size() != kKeyBytes) return {};
    const auto wipeKey = qScopeGuard([&] { OPENSSL_cleanse(key.data(), size_t(key.size())); });
    QByteArray nonce(kNonceBytes, Qt::Uninitialized);
    QByteArray tag(kTagBytes, Qt::Uninitialized);
    QByteArrayView content(payload);
    if (encrypt) {
        if (RAND_bytes(reinterpret_cast<unsigned char *>(nonce.data()), kNonceBytes) != 1) return {};
    } else {
        if (payload.size() <= kNonceBytes + kTagBytes) return {};
        nonce = content.first(kNonceBytes).toByteArray();
        tag = content.last(kTagBytes).toByteArray();
        content = content.sliced(kNonceBytes, content.size() - kNonceBytes - kTagBytes);
    }

    std::unique_ptr<EVP_CIPHER_CTX, decltype(&EVP_CIPHER_CTX_free)> context(EVP_CIPHER_CTX_new(), EVP_CIPHER_CTX_free);
    if (!context) return {};
    auto *ctx = context.get();
    if (EVP_CipherInit_ex(ctx, EVP_aes_256_gcm(), nullptr,
                         reinterpret_cast<const unsigned char *>(key.constData()),
                         reinterpret_cast<const unsigned char *>(nonce.constData()), encrypt ? 1 : 0) != 1) return {};
    const QByteArray authenticated = magic + kLinuxMagic;
    int ignored = 0;
    if (EVP_CipherUpdate(ctx, nullptr, &ignored,
            reinterpret_cast<const unsigned char *>(authenticated.constData()), int(authenticated.size())) != 1) return {};
    if (!encrypt && EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_TAG, kTagBytes, tag.data()) != 1) return {};

    QByteArray output(content.size() + kTagBytes, Qt::Uninitialized);
    auto *raw = reinterpret_cast<unsigned char *>(output.data());
    int written = 0;
    int final = 0;
    if (EVP_CipherUpdate(ctx, raw, &written, reinterpret_cast<const unsigned char *>(content.data()), int(content.size())) != 1 ||
        EVP_CipherFinal_ex(ctx, raw + written, &final) != 1) {
        OPENSSL_cleanse(output.data(), size_t(output.size()));
        return {};
    }
    output.resize(written + final);
    if (!encrypt) return output;
    if (EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_GET_TAG, kTagBytes, tag.data()) != 1) return {};
    return authenticated + nonce + output + tag;
}
}  // namespace
#endif

#ifdef Q_OS_LINUX
QString prepareKeyring(bool allowCreate) {
    GError *error = nullptr;
    GDBusConnection *bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &error);
    if (!bus) {
        g_clear_error(&error);
        return QCoreApplication::translate("SecretProtector",
            "无法连接当前 Linux 用户会话的 D-Bus。请从已登录的桌面启动 WTFML，再重试微软登录。");
    }
    g_object_unref(bus);

    SecretService *service = secret_service_get_sync(SECRET_SERVICE_NONE, nullptr, &error);
    if (!service) {
        g_clear_error(&error);
        return QCoreApplication::translate("SecretProtector",
            "当前用户会话没有可用的系统密钥环。请启动 Secret Service 密钥环服务后重试。");
    }
    g_object_unref(service);

    bool missing = false;
    QByteArray key = loadKey(allowCreate, true, missing);
    if (key.isEmpty()) {
        if (missing && !allowCreate) {
            return QCoreApplication::translate("SecretProtector",
                "当前密钥环中找不到 WTFML 原有的加密密钥。请使用保存账号时的系统用户和密钥环。");
        }
        return QCoreApplication::translate("SecretProtector",
            "无法解锁或写入系统密钥环。若系统未弹出解锁窗口，请在系统的密码和密钥管理器中解锁密钥环后重试。");
    }
    OPENSSL_cleanse(key.data(), size_t(key.size()));
    return {};
}
#endif

QByteArray protect(const QByteArray &plain, const QByteArray &magic) {
    if (plain.isEmpty() || magic.isEmpty()) {
        return {};
    }
// Linux 移植：此分支只在 Windows 目标或指定的 Windows 工具链启用。
#if defined(Q_OS_WIN)
    const QByteArray blob = dpapiCall(plain, true, L"WTFML 敏感数据");
    if (blob.isEmpty()) {
        return {};
    }
    return withMagic(blob, magic);
#elif defined(Q_OS_LINUX)
    return cryptLinux(plain, magic, true, true);
#else
    // Windows 是发布目标。别的平台上不假装有加密：返回空 = 拒绝保存。
    return {};
#endif
}

QByteArray unprotect(const QByteArray &stored, const QByteArray &magic, [[maybe_unused]] bool allowUnlock) {
    if (!hasMagic(stored, magic)) {
        return {};
    }
// Linux 移植：此分支只在 Windows 目标或指定的 Windows 工具链启用。
#if defined(Q_OS_WIN)
    return dpapiCall(stored.mid(magic.size()), false, nullptr);
#elif defined(Q_OS_LINUX)
    const auto header = magic + kLinuxMagic;
    if (!stored.startsWith(header)) return {};
    return cryptLinux(stored.mid(header.size()), magic, false, allowUnlock);
#else
    return {};
#endif
}

}  // namespace SecretProtector
