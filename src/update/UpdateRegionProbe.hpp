/**
 * @file UpdateRegionProbe.hpp
 * @brief 探测出口 IP 所在国家，用来决定更新线路的先后顺序。
 *
 * 走启动器自己的网络管理器，所以跟着「设置 → 下载 → 代理」走，判的是代理之后的出口。
 * 几个地址同时发，先答对的算数；全都不通就按调用方给的兜底地区收场。
 * 清单有签名、包有校验值，线路只影响快慢，所以这里只定顺序，不定唯一线路：判错最多慢一次超时。
 */
#pragma once

#include <QByteArray>
#include <QList>
#include <QObject>
#include <QString>
#include <QUrl>

#include <functional>

class QNetworkAccessManager;
class QNetworkReply;

namespace Update {

/// 认三种正文：Cloudflare 的 `loc=CN`、ip.sb 的 JSON `country_code`、ipapi.co 的纯两位码。
/// 认不出来回空串。
QString parseCountryCode(const QByteArray &body);

struct RegionProbeConfig {
    QList<QUrl> endpoints;
    int timeoutMs = 4000;
    QString userAgent;
    bool fallbackChina = false;  ///< 探测全都不通时按哪个地区排线路
};

class RegionProbe : public QObject {
public:
    using Done = std::function<void(bool china)>;

    RegionProbe(QObject *parent, QNetworkAccessManager *network, RegionProbeConfig config);

    /// 第一次问会发请求，之后直接回缓存的结果。一个进程只探一次：出口 IP 不会在一次运行里换地方。
    void start(Done done);

private:
    void finish(bool china, const QString &country);

    QNetworkAccessManager *m_network = nullptr;
    RegionProbeConfig m_config;
    QList<Done> m_waiting;
    int m_pending = 0;
    bool m_finished = false;
    bool m_haveResult = false;
    bool m_china = false;
};

}  // namespace Update
