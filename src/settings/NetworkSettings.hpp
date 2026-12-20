/**
 * @file NetworkSettings.hpp
 * @brief 联机相关的启动器设置：开关、默认节点、P2P-only、人数与运行时版本偏好。
 *
 * 键名带 `Network/` 前缀，和 `Java/`、`Download/`、`Launcher/` 那几组共用同一个
 * QSettings。写入立即落盘（小配置，没有批量改的必要），读回时做范围夹取。
 *
 * NOTE: 默认节点是发现/协调节点，不是房间成员；房间里真正的成员由房间码决定。
 */
#pragma once

#include "network/NetworkSecurityPolicy.hpp"

#include <QString>
#include <QStringList>

namespace Network {

class NetworkSettings {
public:
    /// 从 QSettings 读回全部设置。构造后调用一次。
    void load();

    bool enabled() const { return m_enabled; }
    void setEnabled(bool value);

    bool p2pOnly() const { return m_p2pOnly; }
    void setP2pOnly(bool value);

    int maxPeers() const { return m_maxPeers; }
    void setMaxPeers(int value);

    int inviteTtlMinutes() const { return m_inviteTtlMinutes; }
    void setInviteTtlMinutes(int value);

    QStringList defaultPeers() const { return m_defaultPeers; }
    void setDefaultPeers(const QStringList &peers);

    /// 固定运行时版本（空 = 用当前最新已校验版本）。升级/回滚时由运行时管理器读取。
    QString pinnedRuntimeVersion() const { return m_pinnedRuntimeVersion; }
    void setPinnedRuntimeVersion(const QString &version);

    /// 把设置折成引擎策略。人数与 p2p-only 从这里进，其余安全默认值不随设置放宽。
    PolicyOptions policy() const;

private:
    bool m_enabled = false;
    bool m_p2pOnly = true;
    int m_maxPeers = 8;
    int m_inviteTtlMinutes = 30;
    QStringList m_defaultPeers;
    QString m_pinnedRuntimeVersion;
};

}  // namespace Network
