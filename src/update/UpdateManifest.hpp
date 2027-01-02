/**
 * @file UpdateManifest.hpp
 * @brief 更新清单 update.json 的解析、签名核对与版本比较。格式见 docs/features/LAUNCHER_UPDATE.md。
 */
#pragma once

#include <QByteArray>
#include <QList>
#include <QString>

#include <optional>

namespace Update {

inline constexpr qint64 kMaxFileBytes = 512LL * 1024 * 1024;

struct Package {
    bool patch = false;  ///< 真 = .wtfmpatch，假 = zip
    QString from;        ///< 补丁对应的旧 exe 的 SHA-256
    QString name;
    qint64 size = 0;
    QString sha256;
    QString tag;        ///< 文件在哪个版本的发布页上
    QString to;         ///< 还原或解出的 exe 的 SHA-256
    qint64 toSize = 0;  ///< 还原或解出的 exe 的大小
};

struct Manifest {
    QString version;
    QString tag;
    qint64 exeSize = 0;
    QString exeSha256;
    QList<Package> packages;  ///< 恰好一个 zip，其余是补丁
    QList<Package> chain;     ///< 以前各版发布页上的补丁，用来接到 packages 里的补丁
};

/// 任何一处不合格式都回 nullopt。
std::optional<Manifest> parseManifest(const QByteArray &json);

/// 从 @p localSha256 这个程序更新到清单那一版要依次套用的补丁。
/// 接不上、绕成一圈、或接力合计不小于 zip 时为空，调用方下 zip。
QList<Package> patchRoute(const Manifest &manifest, const QString &localSha256);

/// @p signature 是 64 字节 r||s 的 base64；@p publicKey 是 64 字节 X||Y。非 Windows 一律回假。
bool verifySignature(const QByteArray &data, const QByteArray &signature, const QByteArray &publicKey);

/// 小于 / 等于 / 大于 0。任何一边认不出来时回 nullopt。
std::optional<int> compareVersions(const QString &left, const QString &right);

}  // namespace Update
