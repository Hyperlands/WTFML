/**
 * @file UpdateSources.hpp
 * @brief 启动器更新的下载线路、地区探测地址与签名公钥。加一条线路就在 updateSources() 里加一行前缀。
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
    /// 大陆线路：出口 IP 在中国大陆时排到最前，其余时候排到最后。清单验过签，线路只影响快慢。
    bool chinaMirror = false;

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
        // Gitee 的 releases/latest/download 会跳到源码归档，取不到附件，所以清单放在固定标签的通道发行版里。
        // 附件不支持 Range，启动器会退成单流下载；文件名大小写敏感，发行版里要和清单一字不差。
        {QStringLiteral("https://gitee.com/loserkugua/WTFML/releases/download/update-channel"),
         QStringLiteral("https://gitee.com/loserkugua/WTFML/releases/download"), true},
    };
}

/// 探测出口 IP 所在国家的地址：同时发，先答对的算数。全都不通时按 Windows 的「国家或地区」收场。
/// 走启动器自己的网络管理器，所以判的是代理之后的出口。
inline QList<QUrl> regionProbeEndpoints() {
    return {
        QUrl(QStringLiteral("https://www.cloudflare.com/cdn-cgi/trace")),  // 正文里 loc=CN
        QUrl(QStringLiteral("https://api.ip.sb/geoip")),                   // JSON 的 country_code
        QUrl(QStringLiteral("https://ipapi.co/country/")),                 // 纯两位国家码
    };
}

/// @p chinaFirst 时把大陆线路排到最前，否则排到最后；其余线路保持原来的相对顺序。
inline QList<Source> orderSources(QList<Source> sources, bool chinaFirst) {
    QList<Source> ordered;
    ordered.reserve(sources.size());
    for (const Source &source : sources)
        if (source.chinaMirror == chinaFirst) ordered.append(source);
    for (const Source &source : sources)
        if (source.chinaMirror != chinaFirst) ordered.append(source);
    return ordered;
}

/// ECDSA P-256 公钥，X||Y 的十六进制。
inline constexpr char kPublicKeyHex[] =
    "65bea598ebc8bc62ca354cd71e20f736951fbd3e0780bca0c2e137334a55c4e8"
    "cffd739f645375130c816020c20b8c3afd02be5e49ea94e9f5a8fc233a2dda89";

}  // namespace Update
