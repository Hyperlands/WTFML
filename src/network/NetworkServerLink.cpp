/**
 * @file NetworkServerLink.cpp
 * @brief 服务端端口读取与转交。
 */

#include "NetworkServerLink.hpp"

#include "NetworkManager.hpp"
#include "NetworkServerBridge.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QFile>

namespace Network {

NetworkServerLink::NetworkServerLink(NetworkManager *manager) : m_manager(manager) {}

quint16 NetworkServerLink::readServerPort(const QString &serverDir, QString *problem) {
    if (problem) problem->clear();
    if (serverDir.isEmpty()) {
        if (problem) *problem = QCoreApplication::translate("Network", "服务端目录为空");
        return 0;
    }
    const QString path = QDir(serverDir).filePath(QStringLiteral("server.properties"));
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        if (problem) {
            *problem = QCoreApplication::translate("Network", "无法读取服务端配置：%1").arg(file.errorString());
        }
        return 0;
    }
    bool found = false;
    const quint16 port = NetworkServerBridge::portFromProperties(QString::fromUtf8(file.readAll()), &found);
    if (!found) {
        if (problem) *problem = QCoreApplication::translate("Network", "服务端配置中没有有效的 server-port");
        return 0;
    }
    return port;
}

bool NetworkServerLink::sync(const QString &serverDir, QString *problem) {
    const quint16 port = readServerPort(serverDir, problem);
    if (m_manager) m_manager->setServerPort(port);
    m_dir = port == 0 ? QString() : serverDir;
    m_port = port;
    return port != 0;
}

void NetworkServerLink::clear() {
    if (m_manager) m_manager->setServerPort(0);
    m_dir.clear();
    m_port = 0;
}

}  // namespace Network
