/**
 * @file MultiplayerConfig.hpp
 * @brief 联机设置的持久化结构（issue #454 第 6 节）。
 *
 * 键放在 QSettings 的 `Multiplayer/` 前缀下；Windows 上它就是
 * `HKCU\Software\WTFML\Multiplayer`，与启动器现有配置路径一致。
 *
 * 界面改设置就是 load() → set() → save()。控制器不缓存这几项，用到时重新读，所以存盘后
 * 对下一次建房、加入、网络检测生效；`autoCloseOnGameExit` 对正在运行的房间也生效。
 */
#pragma once

#include <QString>
#include <QStringList>

#include <utility>

namespace Network {

struct MultiplayerConfig {
    QString defaultAccessMode = QStringLiteral("code");  ///< code / approval；界面用来预填建房选项
    int defaultMaxPlayers = 8;                           ///< 2–32；界面用来预填建房选项
    bool broadcastWorldName = false;  ///< 房客所在局域网默认只看到通用房间名。
    bool autoCloseOnGameExit = true;  ///< 共享的局域网世界关闭后自动关房；来源是端口时不起作用
    QString discoveryNode = QStringLiteral("auto");  ///< auto（内置公共节点）或一个 http(s) 地址
    QString localMapPortRange = QStringLiteral("25565-25665");  ///< 房客本机地址的端口从这里挑

    /// discoveryNode 对应的节点地址。
    QStringList discoveryNodes() const;
    /// localMapPortRange 拆成首尾端口；格式不对时按默认范围。
    std::pair<quint16, quint16> localPortRange() const;
};

class MultiplayerConfigStore {
public:
    void load();
    void save() const;

    MultiplayerConfig config() const { return m_config; }
    /// 越界或非法的值会被改回合法值，改完用 config() 读回实际生效的内容。
    void set(const MultiplayerConfig &config);

    /// 就地修正越界 / 非法值，返回是否改动过。
    static bool normalize(MultiplayerConfig *config);

private:
    MultiplayerConfig m_config;
};

}  // namespace Network
