/**
 * @file NetworkServerBridge.cpp
 * @brief 端口读取与加入地址拼接。
 */

#include "NetworkServerBridge.hpp"

#include <QRegularExpression>

namespace Network {

quint16 NetworkServerBridge::portFromProperties(const QString &propertiesText, bool *found) {
    if (found) *found = false;
    static const QRegularExpression pattern(QStringLiteral("(?m)^\\s*server-port\\s*=\\s*(\\d{1,5})\\s*$"));
    const auto match = pattern.match(propertiesText);
    if (!match.hasMatch()) return 0;
    bool ok = false;
    const int port = match.captured(1).toInt(&ok);
    if (!ok || port <= 0 || port > 65535) return 0;
    if (found) *found = true;
    return static_cast<quint16>(port);
}

quint16 NetworkServerBridge::lanPortFromLog(const QString &logText, bool *found) {
    if (found) *found = false;
    // 单人世界开放到局域网的几种写法；取最后一次命中，旧端口会被新端口覆盖。
    static const QRegularExpression pattern(
        QStringLiteral("(?:Started serving on|Local game hosted on port|Opening to LAN on port|"
                       "已在端口|本地游戏已在端口)\\s*(\\d{1,5})"),  // i18n-ignore 日志里的固定词
        QRegularExpression::CaseInsensitiveOption);
    quint16 port = 0;
    auto it = pattern.globalMatch(logText);
    while (it.hasNext()) {
        const auto match = it.next();
        bool ok = false;
        const int value = match.captured(1).toInt(&ok);
        if (ok && value > 0 && value <= 65535) port = static_cast<quint16>(value);
    }
    if (port != 0 && found) *found = true;
    return port;
}

QString NetworkServerBridge::joinAddress(const QString &virtualIp, quint16 port) {
    if (virtualIp.isEmpty() || port == 0) return {};
    if (port == 25565) return virtualIp;
    return virtualIp + QLatin1Char(':') + QString::number(port);
}

}  // namespace Network
