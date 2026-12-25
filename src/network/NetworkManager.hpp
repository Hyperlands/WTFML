/**
 * @file NetworkManager.hpp
 * @brief 联机逻辑层的门面：房间、邀请码、运行时、后端进程与服务器地址在这里串起来。
 *
 * 它不碰界面：状态用信号发出去，房间码与加入地址是纯数据。界面控制器只调这里的方法、
 * 收这里的信号。后端可以换（工厂注入），测试用假后端就能把整条流程跑完。
 *
 * NOTE: 房间凭据只经 RoomCode 编进邀请码，或留在 rooms.json；不写日志、不进信号参数。
 */
#pragma once

#include "NetworkBackend.hpp"
#include "NetworkRoomStore.hpp"
#include "NetworkRuntimeManager.hpp"
#include "NetworkSecurityPolicy.hpp"
#include "NetworkTypes.hpp"

#include <QDateTime>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QSet>

#include <functional>
#include <memory>

namespace Network {

/// 引擎配置。paths 为空时由当前安装的运行时解析。
struct NetworkEngineConfig {
    QString coreBinary;
    QString cliBinary;
    int startTimeoutMs = 15000;
    int rpcTimeoutMs = 5000;
    int stopTimeoutMs = 5000;
};

class NetworkManager : public QObject {
    Q_OBJECT

public:
    using BackendFactory = std::function<std::unique_ptr<NetworkBackend>()>;

    NetworkManager(QString roomStoreRoot, QString runtimeRoot, QObject *parent = nullptr);
    ~NetworkManager() override;

    void setEngineConfig(const NetworkEngineConfig &config);
    void setBackendFactory(BackendFactory factory);  ///< 测试注入；不设时用 EasyTier
    void setDefaultPeers(const QStringList &peers);
    void setPolicy(const PolicyOptions &policy);
    /// 房客：心跳里报给房主的玩家名；加入前设。
    void setPlayerName(const QString &name) { m_playerName = name; }

    /// 房客：追加一条「房主虚拟端口 → 本机回环」转发规则（已处理过同一端口的返回 true）。
    bool ensureGuestForward(quint16 virtualPort, quint16 localPort, const QString &hostIp);
    /// 把刚加的一条转发规则热应用到正在运行的引擎（支持的后端不重启；不支持时留给下次启动）。
    bool applyPortForwardNow();

    /// 用当前房间与原配置重启引擎（房客拿到房主地址后加转发规则用）。
    bool restart(QString *problem = nullptr);
    /// 是否正在重启引擎：这段时间里发出的 Stopped 不算会话结束。
    bool restarting() const { return m_restarting; }

    /// 读房间表。失败时房间表按空处理，problem 带原因。
    bool load(QString *problem = nullptr);

    /// 建房间：同时生成网络名与 128 位房间凭据。房间码由 createInvite() 另出。
    RoomRecord createRoom(const QString &displayName, int maxPeers, bool p2pOnly,
                          QString *problem = nullptr);

    /// 生成 Scaffolding 房间码（U/...，含网络名与密钥；旧 8 位邀请码已删除）。
    QString createInvite(const QString &roomId, int ttlMinutes, QString *problem = nullptr);


    /// 加入：先认本地邀请码，再按自包含房间码解码；成功后把房间写进本地房间表。
    RoomRecord joinByInvite(const QString &code, QString *problem = nullptr);

    QList<RoomRecord> rooms() const;
    RoomRecord room(const QString &roomId) const;
    QList<RoomHistoryEntry> history(int limit = 50) const;

    bool start(const QString &roomId, QString *problem = nullptr);
    void stop();

    bool running() const;
    NetworkSnapshot snapshot() const { return m_snapshot; }
    RoomState state() const { return m_snapshot.state; }
    QString activeRoomId() const { return m_activeRoomId; }
    QString runtimeVersion() const { return m_runtimeVersion; }

    /// 房主侧：服务端（或单人世界）实际监听的端口。联机层只读不猜。
    void setServerPort(quint16 port);
    quint16 serverPort() const { return m_serverPort; }

    /// 房主侧：好友要填的地址；网络没就绪或端口未知时返回空。
    QString joinAddress() const;
    /// 加入侧：房主虚拟地址（网络就绪后才有）。
    QString hostVirtualAddress() const { return m_hostVirtualAddress; }

    /// 房间访问方式：`code`（凭房间码）或 `approval`（需房主批准）。
    /// 无网卡模式：不需要管理员权限，靠端口转发接入；房主默认开。
    void setNoTun(bool enabled) { m_noTun = enabled; }

    /// 重置房间码：换一套网络名/密钥（旧码立即失效，已连成员会掉线）。
    QString resetInvite(const QString &roomId, QString *problem = nullptr);

    /// 当前房间码；没有时返回空。
    QString inviteCodeFor(const QString &roomId) const;

    void setAccessMode(const QString &mode);
    QString accessMode() const { return m_accessMode; }

    /// 房主：批准 / 拒绝一条入房申请（requestId 来自 joinRequestReceived）。
    /// 拒绝后这个虚拟 IP 离开网络之前不再重复申请。
    void respondJoinRequest(const QString &requestId, bool approve);
    /// 房主：这个虚拟 IP 是否算成员。等待批准、被拒绝和被拉黑的不算；非审批模式恒为 true。
    bool isAdmitted(const QString &virtualIp) const;
    /// 房主：断开 / 拒绝某个虚拟地址；ban 在本次房间生命周期内生效。
    void kickPeer(const QString &virtualIp);
    void banPeer(const QString &virtualIp);

signals:
    void stateChanged(Network::RoomState state);
    void snapshotChanged(const Network::NetworkSnapshot &snapshot);
    void logLine(const QString &line);
    void failed(const QString &reason);
    void roomsChanged();
    void historyChanged();
    void joinAddressChanged(const QString &address);
    /// 房客：联机信息协议解析出房主地址与服务端口。
    void guestHostResolved(const QString &hostAddress, quint16 serverPort);
    /// 房客：房主的联机信息服务第一次有应答，接下来等它给出游戏端口。
    void guestHostConnected();
    /// 房主：有人申请加入（需房主批准模式）。displayName 可能为空，协议里 ping 不带玩家名。
    void joinRequestReceived(const QString &requestId, const QString &virtualIp);
    /// 房主：申请还没处理，对方就离开了虚拟网。
    void joinRequestExpired(const QString &requestId);

private:
    std::unique_ptr<NetworkBackend> makeBackend(const InstalledRuntime &runtime, const QString &roomId,
                                                QString *problem);
    void bindBackend();
    void publishSnapshot();
    void startHostInfoServer(quint16 centerPort);
    void stopInfoServer();
    void maybeConnectGuestInfo();

    NetworkRoomStore m_store;
    NetworkRuntimeManager m_runtime;
    NetworkEngineConfig m_engine;
    BackendFactory m_factory;
    PolicyOptions m_policy;
    QStringList m_defaultPeers;

    std::unique_ptr<NetworkBackend> m_backend;
    class ScaffoldingInfoServer *m_infoServer = nullptr;
    class ScaffoldingInfoClient *m_infoClient = nullptr;
    NetworkSnapshot m_snapshot;
    QString m_activeRoomId;
    QString m_runtimeVersion;
    QString m_hostVirtualAddress;
    quint16 m_serverPort = 0;
    quint16 m_centerPort = 0;
    QString m_accessMode = QStringLiteral("code");
    bool m_guest = false;
    bool m_noTun = false;
    bool m_restarting = false;
    QList<PortForwardRule> m_portForwards;
    /// 需房主批准（无网卡模式）：已批准 / 已拉黑 / 已提过申请的房客虚拟 IP。
    QStringList m_approvedPeerIps;
    QStringList m_bannedPeerIps;
    QSet<QString> m_requestedPeerIps;
    /// 房客侧已排过的「房主虚拟端口 → 本机回环端口」映射：中心端口与游戏端口各一条。
    QSet<quint16> m_guestForwardedPorts;
    quint16 m_guestLocalCenterPort = 0;
    quint16 m_guestLocalGamePort = 0;
    QString m_guestRoomId;
    QString m_playerName;
    QDateTime m_startedAt;
    bool m_loaded = false;
};

}  // namespace Network
