/**
 * @file MultiplayerConfig.hpp
 * @brief 联机设置的持久化结构（issue #454 第 6 节）。
 *
 * 键放在 QSettings 的 `Multiplayer/` 前缀下；Windows 上它就是
 * `HKCU\Software\WTFML\Multiplayer`，与启动器现有配置路径一致。
 *
 * 首版没有中继：`routePolicy`、`relayNodeId`、`customRelayUrl` 不实现，
 * 用一个「发现节点」替代（默认自动使用内置公共节点，可填自定义地址）。
 */
#pragma once

#include <QString>

namespace Network {

struct MultiplayerConfig {
    QString defaultAccessMode = QStringLiteral("code");  ///< code / approval
    int defaultMaxPlayers = 8;
    bool autoCloseOnGameExit = true;
    QString engineId = QStringLiteral("easytier");
    bool enableEncryption = true;
    QString localMapPortRange = QStringLiteral("25565-25665");
    QString virtualSubnet = QStringLiteral("10.144.0.0/24");
    bool enableIpv6Punch = true;
    QString logLevel = QStringLiteral("info");           ///< error / warn / info / debug
    QString discoveryNode = QStringLiteral("auto");      ///< auto 或自定义 https 地址
};

class MultiplayerConfigStore {
public:
    void load();
    void save() const;

    MultiplayerConfig config() const { return m_config; }
    void set(const MultiplayerConfig &config);

    /// 就地修正越界 / 非法值，返回是否改动过。
    static bool normalize(MultiplayerConfig *config);

    static QStringList knownLogLevels();
    static QStringList knownAccessModes();

private:
    MultiplayerConfig m_config;
};

}  // namespace Network
