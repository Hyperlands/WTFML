/**
 * @file MultiplayerSessionController.hpp
 * @brief 联机会话控制器：把 issue #454 的命令/事件接到 NetworkManager。
 *
 * 界面只跟这一层打交道：发命令（建房、加入、关房、审批…），收会话状态与结构化错误。
 * 后端（EasyTier、Scaffolding 协议、局域网广播）都在下面，控制器不改它们。
 *
 * NOTE: 这里只做状态映射与命令编排，不碰界面控件，也不决定界面怎么画。
 */
#pragma once

#include "MultiplayerSession.hpp"
#include "NetworkTypes.hpp"

#include <QDateTime>
#include <QList>
#include <QUrl>

#include <functional>
#include <QObject>
#include <QString>
#include <QStringList>

class QTimer;

namespace Network {

class LanWorldBeacon;
class LanWorldListener;
class NetworkManager;
class NetworkRuntimeManager;
struct LanWorld;
struct RuntimePackage;

class MultiplayerSessionController : public QObject {
    Q_OBJECT

public:
    struct CoreStatus {
        bool installed = false;
        QString version;
        QString binaryPath;
        QString engineId = QStringLiteral("easytier");
    };

    MultiplayerSessionController(NetworkManager *manager, NetworkRuntimeManager *runtime,
                                 QObject *parent = nullptr);
    ~MultiplayerSessionController() override;

    SessionState state() const { return m_session.state(); }
    QString role() const { return m_role; }
    QString roomId() const { return m_roomId; }
    QString inviteCode() const;
    QString joinAddress() const;
    quint16 serverPort() const { return m_serverPort; }

    CoreStatus checkCoreStatus() const;

    /// 从本地压缩包安装组件（导入 / 测试用）；正式下载走运行时管理器的下载器。
    bool installCore(const QString &archivePath, const RuntimePackage &package, QString *problem = nullptr);

    /// 带下载的组件安装：下载器由界面/下载队列注入，过程发 coreInstallProgress。
    using Downloader = std::function<bool(const QUrl &, const QString &, QString *, const std::function<bool()> &)>;
    bool installCoreFromUrl(const RuntimePackage &package, const Downloader &downloader,
                            QString *problem = nullptr);

    /// 重连策略（测试用；产品默认最多 5 次、1 秒起步）。
    void setReconnectPolicy(int maxAttempts, int baseDelayMs);

    /// 网络检测用的发现节点列表（默认由设置注入）。
    void setDiscoveryNodes(const QStringList &nodes) { m_discoveryNodes = nodes; }

    /// 检测核心版本与发现节点可达性；NAT 类型暂固定 Unknown（EasyTier 没稳定接口）。
    void probeNetwork();

    /// 房主：建房。accessMode 是 code / approval；watchLan 表示共享来源是局域网世界。
    bool createHostRoom(const QString &displayName, const QString &accessMode, int maxPlayers,
                        bool watchLan, QString *problem = nullptr);
    void watchLanWorlds(bool watch);
    bool bindManualPort(quint16 port, QString *problem = nullptr);

    /// 房客：加入。码格式不对时直接返回错误，不切状态（与界面约定一致）。
    bool joinRoom(const QString &inviteCode, QString *problem = nullptr);

    bool resetInviteCode(QString *problem = nullptr);
    void respondJoinRequest(const QString &requestId, bool approve);
    void kickPeer(const QString &virtualIp);
    void banPeer(const QString &virtualIp);

    void closeRoom();   ///< 房主：关闭房间
    void leaveRoom();   ///< 房客：离开房间
    void cancel();      ///< 取消建房 / 加入
    void retry();       ///< 错误态：按上次角色重新发起（调用方随后重发命令）
    void resetToIdle();

    /// 诊断摘要：引擎、状态、端口、节点数、地址；不含凭据。
    QString diagnosticsSummary() const;

    /// 导出联机日志与诊断摘要。邀请码与公网 IPv4 会被遮盖。
    bool exportLogs(const QString &directory, QString *problem = nullptr);

signals:
    void stateChanged(Network::SessionState previous, Network::SessionState current, qint64 timestampMs);
    void roomInfoUpdated(const QString &roomId, const QString &inviteCode, const QString &role,
                         const QString &joinAddress, quint16 serverPort);
    void joinRequestReceived(const QString &requestId, const QString &virtualIp);
    void coreInstallProgress(const QString &phase, qint64 receivedBytes, qint64 totalBytes);
    void reconnectProgress(int attempt, int maxAttempts, int nextRetryMs, const QString &reason);
    void networkProbeUpdated(const QString &coreVersion, const QString &natType,
                            bool discoveryAvailable);
    void peersUpdated(int onlinePeers, int p2pPeers, bool relayActive);
    /// 成员列表：名称（房主 hostname）、虚拟 IP、链路（直连 / 中继）、延迟（毫秒，-1 未知）。
    void peerListUpdated(const QList<Network::PeerInfo> &peers, const QString &selfVirtualIp);
    void errorOccurred(Network::MultiplayerErrorCode code, const QString &stage, const QString &message,
                       const QString &suggestion, const QString &rawDetail);
    void sessionEnded(const QString &reason, int durationSec, int peakPeerCount);
    void coreInstallFinished(bool ok, const QString &detail);

private slots:
    void onBackendState(Network::RoomState state);
    void onSnapshot(const Network::NetworkSnapshot &snapshot);
    void onManagerFailed(const QString &reason);
    void onJoinAddress(const QString &address);
    void onJoinRequest(const QString &requestId, const QString &virtualIp);
    void onLanWorld(const Network::LanWorld &world);
    void onGuestHostResolved(const QString &hostAddress, quint16 serverPort);
    void onReconnectTimeout();

private:
    bool setState(SessionState next, const QString &reason = QString());
    void raiseError(MultiplayerErrorCode code, const QString &stage, const QString &message,
                    const QString &rawDetail = QString());
    MultiplayerErrorCode classify(const QString &text) const;
    void finishSession(const QString &reason);
    void scheduleReconnect(const QString &reason);
    void stopReconnect();
    void emitRoomInfo();
    void appendLog(const QString &line);
    QString masked(const QString &text) const;
    QString natSummary() const;

    NetworkManager *m_manager = nullptr;
    NetworkRuntimeManager *m_runtime = nullptr;
    SessionStateMachine m_session;
    LanWorldListener *m_listener = nullptr;
    LanWorldBeacon *m_beacon = nullptr;
    QString m_roomId;
    QString m_role;  ///< host / guest
    quint16 m_serverPort = 0;
    quint16 m_localMapPort = 0;
    QString m_mappedAddress;
    QDateTime m_startedAt;
    int m_peakPeers = 0;
    bool m_watchingLan = false;
    QString m_lastError;
    QStringList m_discoveryNodes;
    struct PendingCommand {
        QString displayName;
        QString accessMode;
        int maxPlayers = 8;
        bool watchLan = false;
        QString inviteCode;
    };
    PendingCommand m_lastHost;
    QString m_lastJoinCode;
    QTimer *m_reconnectTimer = nullptr;
    int m_reconnectAttempt = 0;
    int m_maxReconnect = 5;
    int m_reconnectBaseDelayMs = 1000;
    bool m_reconnecting = false;
    bool m_resetting = false;
    QStringList m_log;
};

}  // namespace Network
