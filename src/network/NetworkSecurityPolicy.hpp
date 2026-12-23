/**
 * @file NetworkSecurityPolicy.hpp
 * @brief 联机的安全默认值：房间凭据、本机管理接口、EasyTier 配置与日志遮盖。
 *
 * 这里的输出直接决定引擎拿到什么权限，所以默认值按「最小权限」写死：只开 P2P、
 * 不转发子网、不做 LAN 路由、不开放退出节点、公共节点只用于发现。要放宽必须显式
 * 改 PolicyOptions，界面侧还要让用户确认。
 *
 * NOTE: 房间凭据和 RPC 令牌只进配置文件与内存，不进命令行、不进普通日志。
 */
#pragma once

#include "NetworkTypes.hpp"

#include <QString>
#include <QStringList>

namespace Network {

/// 放宽权限的入口。默认值就是产品默认策略，改它等于改产品约定。
struct PolicyOptions {
    bool p2pOnly = true;            ///< 只允许直连，检测到数据中继就报 RelayDetected
    bool allowSubnetProxy = false;  ///< 允许把子网转发给其他节点
    bool allowLanRouting = false;   ///< 允许其他节点访问本机所在局域网
    bool allowExitNode = false;     ///< 允许把本机当出口节点
    int maxPeers = 8;               ///< 房间人数上限，0 表示不限制
};

class NetworkSecurityPolicy {
public:
    /// 每次启动生成的 RPC 令牌，32 字节随机。
    static QString newRpcToken();

    /// 房间凭据：32 字节随机，十六进制。高熵，可撤销，不入分享链接的长效凭据。
    static QString newRoomSecret();

    /// 房间码用的凭据：16 字节随机（32 位十六进制），能塞进可手抄的房间码。
    static QString newRoomCodeSecret();

    /// 粗判房间凭据强度：长度、字符种类与重复度。用于拒绝手填的弱口令。
    static bool secretLooksStrong(const QString &secret);

    /// 只在 127.0.0.1 上取一个空闲 TCP 端口给 RPC 门户。
    static quint16 pickLoopbackPort(QString *problem = nullptr);

    /// 取一个空闲 UDP 端口给虚拟网络的入站监听。
    static quint16 pickUdpPort(QString *problem = nullptr);

    /// 生成 EasyTier 的 TOML 配置。凭据只出现在返回值里，调用方负责写进 0600 的文件。
    static QString easyTierConfig(const RoomConfig &room, const PolicyOptions &options, quint16 rpcPort,
                                  quint16 listenPort);

    /// 启动参数：只放非敏感项。测试会断言这里面不含网络名、房间凭据和令牌。
    static QStringList easyTierArguments(const RoomConfig &room, const PolicyOptions &options);

    /// 日志遮盖：把凭据、令牌从一行里抹掉，其余原样保留。
    static QString maskLine(const QString &line, const QStringList &secrets);

    /// 这一行里是否还留着明文凭据（写日志前的最后一道检查）。
    static bool containsSecret(const QString &line, const QStringList &secrets);

    /// 房间 id 转成可做目录名与实例名的形式：只留字母数字和连字符。
    static QString sanitizedRoomId(const QString &roomId);

    /// TOML 字符串字面量（含引号）。
    static QString tomlString(const QString &value);
};

}  // namespace Network
