#include "update/UpdateManifest.hpp"

#include <QCryptographicHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QVersionNumber>

#include <algorithm>

#ifdef Q_OS_WIN
#include <windows.h>
#include <bcrypt.h>
#endif

namespace Update {
namespace {

bool isSha256(const QString &text) {
    static const QRegularExpression pattern(QStringLiteral("\\A[0-9a-f]{64}\\z"));
    return pattern.match(text).hasMatch();
}

/// 标签和文件名都会拼进网址与本机路径：只收普通文件名用的字符。
bool isPlainName(const QString &text) {
    static const QRegularExpression pattern(QStringLiteral("\\A[A-Za-z0-9][A-Za-z0-9._-]{0,199}\\z"));
    return pattern.match(text).hasMatch();
}

bool isFileSize(qint64 size) { return size > 0 && size <= kMaxFileBytes; }

/// packages 与 chain 共用的字段；from 只有补丁才核对。
bool readFile(const QJsonObject &object, bool patch, Package *package) {
    package->patch = patch;
    package->from = object.value(QLatin1String("from")).toString();
    package->name = object.value(QLatin1String("name")).toString();
    package->size = object.value(QLatin1String("size")).toInteger(-1);
    package->sha256 = object.value(QLatin1String("sha256")).toString();
    return (!patch || isSha256(package->from)) && isPlainName(package->name) && isFileSize(package->size) &&
           isSha256(package->sha256);
}

QVersionNumber parseVersion(const QString &text) {
    qsizetype end = 0;
    const auto version = QVersionNumber::fromString(text, &end);
    if (end != text.size() || version.segmentCount() < 2 || version.segmentCount() > 4) return {};
    return version;
}

}  // namespace

std::optional<int> compareVersions(const QString &left, const QString &right) {
    const auto a = parseVersion(left);
    const auto b = parseVersion(right);
    if (a.isNull() || b.isNull()) return std::nullopt;
    return QVersionNumber::compare(a.normalized(), b.normalized());
}

std::optional<Manifest> parseManifest(const QByteArray &json) {
    const auto document = QJsonDocument::fromJson(json);
    if (!document.isObject()) return std::nullopt;
    const auto root = document.object();
    if (root.value(QLatin1String("format")).toInteger(-1) != 1) return std::nullopt;

    Manifest manifest;
    manifest.version = root.value(QLatin1String("version")).toString();
    manifest.tag = root.value(QLatin1String("tag")).toString();
    const auto exe = root.value(QLatin1String("exe")).toObject();
    manifest.exeSize = exe.value(QLatin1String("size")).toInteger(-1);
    manifest.exeSha256 = exe.value(QLatin1String("sha256")).toString();
    if (parseVersion(manifest.version).isNull() || !isPlainName(manifest.tag) ||
        !isFileSize(manifest.exeSize) || !isSha256(manifest.exeSha256)) {
        return std::nullopt;
    }

    int zips = 0;
    for (const auto &value : root.value(QLatin1String("packages")).toArray()) {
        const auto object = value.toObject();
        const QString kind = object.value(QLatin1String("kind")).toString();
        Package package;
        const bool patch = kind == QLatin1String("patch");
        if ((!patch && kind != QLatin1String("zip")) || !readFile(object, patch, &package)) return std::nullopt;
        package.tag = manifest.tag;
        package.to = manifest.exeSha256;
        package.toSize = manifest.exeSize;
        zips += package.patch ? 0 : 1;
        manifest.packages.append(package);
    }
    if (zips != 1) return std::nullopt;

    const auto chain = root.value(QLatin1String("chain"));
    if (!chain.isUndefined() && !chain.isArray()) return std::nullopt;
    for (const auto &value : chain.toArray()) {
        const auto object = value.toObject();
        Package package;
        package.tag = object.value(QLatin1String("tag")).toString();
        package.to = object.value(QLatin1String("to")).toString();
        package.toSize = object.value(QLatin1String("toSize")).toInteger(-1);
        if (!readFile(object, true, &package) || !isPlainName(package.tag) || !isSha256(package.to) ||
            !isFileSize(package.toSize)) {
            return std::nullopt;
        }
        manifest.chain.append(package);
    }
    return manifest;
}

QList<Package> patchRoute(const Manifest &manifest, const QString &localSha256) {
    const auto startingAt = [](const QList<Package> &list, const QString &from) {
        return std::find_if(list.begin(), list.end(),
                            [&](const Package &package) { return package.patch && package.from == from; });
    };
    const auto zip = std::find_if(manifest.packages.begin(), manifest.packages.end(),
                                  [](const Package &package) { return !package.patch; });
    QList<Package> route;
    QString at = localSha256;
    qint64 total = 0;
    // 每份补丁最多走一次，绕成一圈时走满就停。
    while (route.size() <= manifest.chain.size()) {
        if (const auto last = startingAt(manifest.packages, at); last != manifest.packages.end()) {
            total += last->size;
            route.append(*last);
            return route.size() == 1 || total < zip->size ? route : QList<Package>();
        }
        const auto next = startingAt(manifest.chain, at);
        if (next == manifest.chain.end()) break;
        total += next->size;
        route.append(*next);
        at = next->to;
    }
    return {};
}

bool verifySignature(const QByteArray &data, const QByteArray &signature, const QByteArray &publicKey) {
#ifdef Q_OS_WIN
    const auto decoded = QByteArray::fromBase64Encoding(signature.trimmed(), QByteArray::AbortOnBase64DecodingErrors);
    if (!decoded || decoded.decoded.size() != 64 || publicKey.size() != 64) return false;

    BCRYPT_ECCKEY_BLOB header{BCRYPT_ECDSA_PUBLIC_P256_MAGIC, 32};
    QByteArray blob(reinterpret_cast<const char *>(&header), sizeof header);
    blob.append(publicKey);
    QByteArray digest = QCryptographicHash::hash(data, QCryptographicHash::Sha256);
    QByteArray rs = decoded.decoded;

    BCRYPT_ALG_HANDLE algorithm = nullptr;
    if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_ECDSA_P256_ALGORITHM, nullptr, 0) < 0) return false;
    BCRYPT_KEY_HANDLE key = nullptr;
    bool valid = false;
    if (BCryptImportKeyPair(algorithm, nullptr, BCRYPT_ECCPUBLIC_BLOB, &key,
                            reinterpret_cast<PUCHAR>(blob.data()), ULONG(blob.size()), 0) >= 0) {
        valid = BCryptVerifySignature(key, nullptr, reinterpret_cast<PUCHAR>(digest.data()), ULONG(digest.size()),
                                      reinterpret_cast<PUCHAR>(rs.data()), ULONG(rs.size()), 0) == 0;
        BCryptDestroyKey(key);
    }
    BCryptCloseAlgorithmProvider(algorithm, 0);
    return valid;
#else
    Q_UNUSED(data) Q_UNUSED(signature) Q_UNUSED(publicKey)
    return false;
#endif
}

}  // namespace Update
