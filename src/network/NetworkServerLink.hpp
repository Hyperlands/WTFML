/**
 * @file NetworkServerLink.hpp
 * @brief 把服务端的真实监听端口接到联机层：服务端进入 Running 时读一次配置，
 *        退出/停止时清掉。
 *
 * 这里不启停服务端，也不碰界面：服务端控制器在状态变成 Running 时调 sync()，
 * 变成 Ready/Stopped/Crashed 时调 clear()。联机层只认端口。
 *
 * NOTE: 只读 `<服务端目录>/server.properties` 的 `server-port`。读不到就返回 false
 * 并留空端口，界面显示"端口未知"，不猜 25565。
 */
#pragma once

#include <QString>

namespace Network {

class NetworkManager;

class NetworkServerLink {
public:
    explicit NetworkServerLink(NetworkManager *manager);

    /// 读服务端配置并把端口喂给 manager。读不到时端口清零并返回 false。
    bool sync(const QString &serverDir, QString *problem = nullptr);

    /// 清空端口（服务端停止/退出时调用）。
    void clear();

    quint16 port() const { return m_port; }
    QString serverDirectory() const { return m_dir; }

    /// 纯函数：从服务端目录读端口。文件缺失或没有合法 `server-port` 时返回 0。
    static quint16 readServerPort(const QString &serverDir, QString *problem = nullptr);

private:
    NetworkManager *m_manager = nullptr;
    QString m_dir;
    quint16 m_port = 0;
};

}  // namespace Network
