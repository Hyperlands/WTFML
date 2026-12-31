/**
 * @file UpdateSources.hpp
 * @brief 启动器更新的下载线路与签名公钥。加一条线路就在 updateSources() 里加一行前缀。
 */
#pragma once

#include <QByteArray>
#include <QList>
#include <QString>
#include <QUrl>

namespace Update {

struct Source {
    QString manifestBase;  ///< 其下是 update.json 与 update.json.sig
    QString filesBase;     ///< 其下是 <标签>/<文件>

    /// 其他线路：清单与各版本文件夹放在同一个前缀下。
    static Source mirror(const QString &prefix) { return {prefix, prefix}; }

    QUrl manifestUrl() const { return QUrl(manifestBase + QStringLiteral("/update.json")); }
    QUrl signatureUrl() const { return QUrl(manifestBase + QStringLiteral("/update.json.sig")); }
    QUrl fileUrl(const QString &tag, const QString &name) const {
        return QUrl(filesBase + QLatin1Char('/') + tag + QLatin1Char('/') + name);
    }
};

/// 按顺序试，一条不通换下一条。必须是 HTTPS。
inline QList<Source> updateSources() {
    return {
        {QStringLiteral("https://github.com/Hyperlands/WTFML/releases/latest/download"),
         QStringLiteral("https://github.com/Hyperlands/WTFML/releases/download")},
    };
}

/// ECDSA P-256 公钥，X||Y 的十六进制。
inline constexpr char kPublicKeyHex[] =
    "65bea598ebc8bc62ca354cd71e20f736951fbd3e0780bca0c2e137334a55c4e8"
    "cffd739f645375130c816020c20b8c3afd02be5e49ea94e9f5a8fc233a2dda89";

}  // namespace Update
