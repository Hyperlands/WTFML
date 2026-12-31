#pragma once

#include <QHostAddress>
#include <QString>

// 「这个主机在不在本机或局域网里」的唯一出处：代理规则（LauncherProxyFactory）与智能体
// 读网页的地址检查（AgentWebPolicy）都问这里。
namespace LocalHost {

/// 去掉结尾的点：`127.0.0.1.`、`localhost.` 和不带点的是同一个地方。
inline QString trimmed(const QString &host) {
    QString name = host.toLower();
    while (name.endsWith(QLatin1Char('.'))) name.chop(1);
    return name;
}

/// 主机名只在本机或局域网里有意义：单段名、`.local` / `.lan` / `.internal` / `.localhost`。
inline bool isLocalName(const QString &host) {
    const QString name = trimmed(host);
    if (!QHostAddress(name).isNull()) return false;
    if (!name.contains(QLatin1Char('.'))) return true;
    for (const char *suffix : {".local", ".lan", ".internal", ".localhost"}) {
        if (name.endsWith(QLatin1String(suffix))) return true;
    }
    return false;
}

/// 局域网主机名，或者回环、私网、链路本地地址。
inline bool isLocal(const QString &host) {
    if (isLocalName(host)) return true;
    QHostAddress address(trimmed(host));
    bool mapped = false;
    const quint32 v4 = address.toIPv4Address(&mapped);
    if (mapped) address = QHostAddress(v4);  // `::ffff:192.168.1.1`
    return address.isLoopback() || address.isPrivateUse() || address.isLinkLocal();
}

}  // namespace LocalHost
