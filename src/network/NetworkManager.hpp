/**
 * @file NetworkManager.hpp
 * @brief 联机逻辑层的门面：房间、邀请码、运行时、后端进程与服务器地址在这里串起来。
 *
 * 它不碰界面：状态用信号发出去，房间码与加入地址是纯数据。界面控制器只调这里的方法、
 * 收这里的信号。后端可以换（工厂注入），测试用假后端就能把整条流程跑完。
 *
 * NOTE: 房间密钥只在房间码与 rooms.json 里；不写日志、不进信号参数。
 */
#pragma once

#include "GameRelay.hpp"
#include "NetworkBackend.hpp"
#include "NetworkRoomStore.hpp"
#include "NetworkRuntimeManager.hpp"
#include "NetworkSecurityPolicy.hpp"
#include "NetworkTypes.hpp"
#include "ScaffoldingProtocol.hpp"

#include <QDateTime>
#include <QHash>
#include <QObject>
#include <QString>
#include <QStringList>

#include <functional>
#include <list>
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

    /// 房客：打算给游戏用的本机端口 P。连接房主之前启动器先监听它，并让引擎把一个回环端口转到房主的
    /// 中转口（信息口 + 1）；那时发现 P 被占就变回 0，由调用方另挑。
    void setGameLocalPort(quint16 port) { m_gameLocalPort = port; }
    quint16 gameLocalPort() const { return m_gameLocalPort; }
    /// 房客：让本机 localPort 通到房主的 hostPort，不重启引擎。localPort 由启动器监听（只放行本机），
    /// 引擎转的是另一个回环端口。到 hostPort 的规则已经在就回调成功；要新加时会断开信息连接，所以加好后
    /// 不回调，而是马上重连，等重新握手发出 guestHostResolved 再调一次。
    /// 端口监听不了或规则加不上时回调失败。原有的游戏转发会先撤掉。离开房间时监听和中转一起收掉。
    void mapGamePort(const QString &hostIp, quint16 hostPort, quint16 localPort,
                     std::function<void(bool ok, const QString &problem)> done);
    /// 房客：马上重连一次房主的联机信息服务。
    void retryGuestInfo();

    /// 用当前房间与原配置重启引擎（断线重连用）。房主的信息服务、批准与拉黑名单保留。
    bool restart(QString *problem = nullptr);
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
    /// 结束房间，立即返回。房主会通知房客离开的原因（默认房间已关闭，重置邀请码时是重置）；引擎在
    /// 后台多留 1 秒，把告别送出去再结束。
    void stop(GuestAccess farewell = GuestAccess::Closed);
    /// 立刻结束还在后台告别的引擎（要替换组件文件时用）。
    void finishRetiring() { m_retired.clear(); }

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
    /// 拒绝后对方离开虚拟网之前不再重复申请。
    void respondJoinRequest(const QString &requestId, bool approve);
    /// 房主：断开某个虚拟地址的所有连接；ban 在本次房间生命周期内拒绝再连。都不重启引擎。
    void kickPeer(const QString &virtualIp);
    void banPeer(const QString &virtualIp);
    /// 房主：当前房客，虚拟 IP → 玩家名（可空）。
    QHash<QString, QString> guests() const;
    /// 房主：带给房客的房间内容，运行中随时可改。
    void setSharedRoom(const SharedRoom &room);

signals:
    void stateChanged(Network::RoomState state);
    void snapshotChanged(const Network::NetworkSnapshot &snapshot);
    void logLine(const QString &line);
    void failed(const QString &reason);
    void roomsChanged();
    void historyChanged();
    void joinAddressChanged(const QString &address);
    /// 房客：拿到房主的游戏端口；每次重新握手或端口变化都发。
    void guestHostResolved(const QString &hostAddress, quint16 serverPort);
    /// 房客：房主的态度，时机见 ScaffoldingInfoClient::accessChanged。
    void guestAccessChanged(Network::GuestAccess access);
    void guestRoomReceived(const Network::SharedRoom &room);
    /// 房客：联系不上房主了（引擎还在运行）。
    void guestHostLost();
    /// 房主：有人申请加入（需房主批准模式）。displayName 可能为空：陶瓦房客此时还没报名字。
    void joinRequestReceived(const QString &requestId, const QString &displayName);
    /// 房主：申请还没处理，对方就走了。
    void joinRequestExpired(const QString &requestId);
    /// 房主：房客增减或改名。
    void guestsChanged();

private:
    std::unique_ptr<NetworkBackend> makeBackend(const InstalledRuntime &runtime, const QString &roomId,
                                                QString *problem);
    void bindBackend();
    void publishSnapshot();
    bool startHostInfoServer(const RoomRecord &room, QString *problem);
    void stopInfoClient();
    void maybeConnectGuestInfo();
    void addGuestInfoForward(const QString &hostIp, quint16 centerPort);
    bool openGamePort(quint16 port, QString *problem = nullptr);
    void connectGuestInfo(const QString &hostIp, quint16 localPort);

    NetworkRoomStore m_store;
    NetworkRuntimeManager m_runtime;
    NetworkEngineConfig m_engine;
    BackendFactory m_factory;
    PolicyOptions m_policy;
    QStringList m_defaultPeers;

    std::unique_ptr<NetworkBackend> m_backend;
    std::unique_ptr<ScaffoldingInfoServer> m_infoServer;
    ScaffoldingInfoClient *m_infoClient = nullptr;
    /// 已经结束、还在把告别送出去的房间。成员顺序有意义：引擎后于信息服务析构。
    struct Retired {
        std::unique_ptr<NetworkBackend> backend;
        std::unique_ptr<ScaffoldingInfoServer> server;
        std::unique_ptr<LocalGamePort> gamePort;
    };
    std::list<std::shared_ptr<Retired>> m_retired;
    SharedRoom m_sharedRoom;
    NetworkSnapshot m_snapshot;
    QString m_activeRoomId;
    QString m_roomScope;
    QString m_runtimeVersion;
    QString m_hostVirtualAddress;
    quint16 m_serverPort = 0;
    QString m_accessMode = QStringLiteral("code");
    bool m_guest = false;
    bool m_noTun = false;
    /// 房客：信息口的转发正在加；用的虚拟 IP 变了要重连，否则房主会认错人。
    bool m_guestInfoPending = false;
    QString m_guestLocalIp;
    PortForwardRule m_gameRule;  ///< 房客：引擎里现有的游戏端口转发，没有时 bindAddr 为空
    std::unique_ptr<LocalGamePort> m_gamePort;  ///< 房客：监听 m_gameLocalPort，中转到上面那条规则
    quint16 m_gameLocalPort = 0;
    QString m_playerName;
    QDateTime m_startedAt;
    bool m_loaded = false;
};

}  // namespace Network
