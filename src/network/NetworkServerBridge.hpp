/**
 * @file NetworkServerBridge.hpp
 * @brief 联机与现有服务端/局域网世界的接缝：从服务端配置和日志里拿真实监听端口，
 *        再把虚拟地址拼成好友能直接粘贴的服务器地址。
 *
 * 这里只放纯函数，不碰进程。真正启停服务端仍然走现有 ServerProcess / 服务端控制器；
 * 联机层只负责"端口是多少"和"地址怎么给"。
 *
 * NOTE: 端口来源有两处：`server.properties` 的 `server-port`（独立服务端）与游戏日志里
 * 的 "Started serving on <port>"（单人世界开放到局域网）。两处都可能被用户改，读不到
 * 就返回 0，由上层显示"未知"，不要猜一个默认值。
 */
#pragma once

#include <QString>

namespace Network {

class NetworkServerBridge {
public:
    /// 从 server.properties 文本里取 `server-port`；读不到返回 0，found 表示"找到且合法"。
    static quint16 portFromProperties(const QString &propertiesText, bool *found = nullptr);

    /// 从游戏/服务端日志里取最近一次开放局域网的端口（"Started serving on 54321"）。
    static quint16 lanPortFromLog(const QString &logText, bool *found = nullptr);

    /// 好友要填的地址：`<虚拟地址>:<端口>`；端口是 25565 时只给地址，与陶瓦一致。
    static QString joinAddress(const QString &virtualIp, quint16 port);
};

}  // namespace Network
