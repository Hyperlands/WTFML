/**
 * @file AssetNames.hpp
 * @brief 版本 json 里那两个**会变成盘上路径**的名字：资源索引号、资源对象的哈希。
 *
 * 【为什么单独一层】
 *
 * `<assets>/indexes/<id>.json` 和 `<assets>/objects/<hash 前两位>/<hash>` 这两条路都是拿
 * version.json 里的字符串**原样拼**出来的。version.json 平时来自 Mojang，可它不是只有
 * Mojang 会写：别的启动器、手工放进去的实例、出过事之后从别处拷来的那一份，都能改这两
 * 个字段。`"assetIndex": {"id": "../../../..\\启动项"}` 这一类值拼出来的路径会跑到
 * `assets/` 外面 —— 而且那条路上是"先建目录、再把下载内容写进去"，等于让一份 json 决定
 * 往盘上哪儿写。
 *
 * 所以这两个名字在**落盘那一层**当数据看（这里统一校验并选择索引文件）：索引号必须
 * 能当**一段文件名**（一套规矩在 `InstanceFiles::validatePathSegment`），哈希必须是
 * 40 位十六进制 —— 后者还顺带保证了 `objects/<前两位>/` 那一段永远是两位十六进制，
 * 而不是 `..`。
 */
#pragma once

#include <QCryptographicHash>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonObject>
#include <QString>

#include "manage/InstanceFiles.hpp"

namespace AssetNames {

/// 资源对象哈希的长度（SHA-1 的十六进制写法）。
constexpr int kSha1HexLength = 40;

/// 资源索引号的长度上限。真机上最长的是 `pre-1.6` / `legacy` 这一档，留的余量足够。
constexpr int kMaxIndexIdLength = 64;

/// @p hash 是不是 40 位十六进制（大小写都收：接口两边都用过，落盘那份就按它原样命名）。
inline bool isSha1Hex(const QString &hash) {
    if (hash.size() != kSha1HexLength) {
        return false;
    }
    for (const QChar ch : hash) {
        const ushort code = ch.unicode();
        const bool digit = code >= u'0' && code <= u'9';
        const bool lower = code >= u'a' && code <= u'f';
        const bool upper = code >= u'A' && code <= u'F';
        if (!digit && !lower && !upper) {
            return false;
        }
    }
    return true;
}

/// 同一个音效等资源可以有多个逻辑名。下载和体检按实际文件计数，磁盘上的原始索引保留所有名字。
inline QJsonObject uniqueObjects(const QJsonObject &objects) {
    QHash<QString, QString> names;
    names.reserve(objects.size());
    QJsonObject files;
    for (auto it = objects.constBegin(); it != objects.constEnd(); ++it) {
        const auto object = it.value().toObject();
        QString hash = object.value(QStringLiteral("hash")).toString();
        if (!isSha1Hex(hash)) continue;
#ifdef Q_OS_WIN
        hash = hash.toLower();
#endif
        const auto previous = names.constFind(hash);
        if (previous != names.cend()) {
            // 旧索引有时只给其中一个名字填了大小，保留能校验字节数的那条。
            if (object.value(QStringLiteral("size")).toInteger() <= 0 ||
                files.value(*previous).toObject().value(QStringLiteral("size")).toInteger() > 0) continue;
            files.remove(*previous);
        }
        names.insert(hash, it.key());
        files.insert(it.key(), object);
    }
    return files;
}

/// @p id 能不能当 `<assets>/indexes/<id>.json` 里那一段。判据只有一份（见文件头）。
inline bool isSafeIndexId(const QString &id) {
    if (id.isEmpty() || id.length() > kMaxIndexIdLength) {
        return false;
    }
    return InstanceFiles::validatePathSegment(id).isEmpty();
}

/// Minecraft 由启动参数选择文件名。官方编号仍用于联网，同一摘要在本地只存一份。
inline QString storedIndexId(const QString &id, const QString &sha1) {
    if (!isSafeIndexId(id)) return {};
    return isSha1Hex(sha1) ? QStringLiteral("wtfml-sha1-") + sha1.toLower() : id;
}

inline QString indexPath(const QString &assetsRoot, const QString &id) {
    return assetsRoot + QStringLiteral("/indexes/") + id + QStringLiteral(".json");
}

constexpr qint64 kMaxIndexBytes = 32 * 1024 * 1024;

inline QByteArray readIndex(const QString &path) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly) || file.size() > kMaxIndexBytes) return {};
    const auto bytes = file.read(kMaxIndexBytes + 1);
    return file.error() == QFileDevice::NoError && bytes.size() <= kMaxIndexBytes ? bytes : QByteArray{};
}

inline bool matchesIndex(QByteArrayView bytes, const QString &sha1, qint64 size) {
    return !bytes.isEmpty() && (size <= 0 || bytes.size() == size) &&
           (sha1.isEmpty() || (isSha1Hex(sha1) &&
               QLatin1String(QCryptographicHash::hash(bytes, QCryptographicHash::Sha1).toHex())
                   .compare(sha1, Qt::CaseInsensitive) == 0));
}

/// 老启动器留下的编号文件通过校验后可直接用，新的下载统一写入摘要文件。
inline QString localIndexId(const QString &assetsRoot, const QString &id, const QString &sha1, qint64 size) {
    const QString stored = storedIndexId(id, sha1);
    if (stored.isEmpty() || stored == id || QFileInfo::exists(indexPath(assetsRoot, stored))) return stored;
    const QString legacyPath = indexPath(assetsRoot, id);
    return matchesIndex(readIndex(legacyPath), sha1, size) ? id : stored;
}

} // namespace AssetNames
