/**
 * @file MultiplayerSessionController.hpp
 * @brief 联机会话控制器：界面和联机后端之间唯一的接口（issue #454）。
 *
 * 界面只跟这一层打交道：发命令，收信号，按 state() 决定显示哪一页。整个启动器建一个，
 * 和主窗口同寿命；析构时会结束联机引擎。用到的结构和枚举都在 MultiplayerSession.hpp。
 *
 * 通用约定：
 * - 所有命令都在主线程调用，立即返回，不弹窗。
 * - 返回 bool 的命令：false 表示没有执行，原因写进 problem（已翻译，可直接显示），会话不变，也
 *   不发 errorOccurred；唯一的例外是组件没装，这时状态转成 CoreMissing。true 表示已经开始，
 *   之后的失败走 errorOccurred。
 * - 没有返回值的命令在不适用的状态下调用会被忽略。
 * - 每个带数据的信号都有同内容的取值函数，页面晚建也能补上当前内容；数据先更新，再发信号。
 *
 * 各状态下能用的命令：
 * | 状态                          | 命令 |
 * | ---                           | --- |
 * | CoreMissing                   | installCore importCore |
 * | CoreInstalling                | cancelCoreInstall |
 * | Idle                          | createHostRoom joinRoom installCore importCore |
 * | HostPreparing                 | bindManualPort watchLanWorlds selectLanWorld setHostGame resetToIdle closeRoom |
 * | HostScanning                  | 同上，另加 HostActive 那几个成员与邀请码命令 |
 * | HostActive                    | bindManualPort watchLanWorlds selectLanWorld setHostGame resetInviteCode respondJoinRequest kickPeer banPeer closeRoom |
 * | GuestConnecting               | resetToIdle leaveRoom |
 * | GuestActive                   | leaveRoom |
 * | Reconnecting                  | reconnectNow；房主 closeRoom，房客 leaveRoom |
 * | Error                         | retry resetToIdle installCore importCore，也可以直接重新建房或加入 |
 * | Ended                         | resetToIdle installCore importCore，也可以直接重新建房或加入 |
 * checkCoreStatus probeNetwork diagnosticsSummary diagnosticDetails writeDiagnosticLog 任何状态都能用。
 */
#pragma once

#include "LanDiscovery.hpp"
#include "MultiplayerSession.hpp"
#include "NetworkRuntimeManager.hpp"
#include "NetworkTypes.hpp"
#include "download/DownloadRate.hpp"

#include <QElapsedTimer>
#include <QHash>
#include <QList>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QStringList>

#include <memory>

class QTimer;
class ResumableDownload;

namespace Network {

class NetworkManager;
enum class GuestAccess;
struct SharedRoom;

class MultiplayerSessionController : public QObject {
    Q_OBJECT

public:
    /// 产品用这个：房间记录与联机组件放在启动器目录的 `multiplayer/` 下。构造后状态是 Idle，
    /// 组件没装时是 CoreMissing；构造期间不发信号。
    explicit MultiplayerSessionController(QObject *parent = nullptr);
    /// 测试注入。两个指针由调用方持有，寿命要长过控制器。
    MultiplayerSessionController(NetworkManager *manager, NetworkRuntimeManager *runtime,
                                 QObject *parent = nullptr);
    ~MultiplayerSessionController() override;

    // ---- 取值 ----

    SessionState state() const { return m_session.state(); }
    RoomInfo roomInfo() const { return m_room; }
    /// 成员列表，自己排第一。不含公共发现节点，也不含等待批准、被拒绝和被拉黑的人。
    /// 会话结束或出错后保留最后一份，直到 resetToIdle()、下一次建房或加入。
    QList<MemberInfo> members() const { return m_members; }
    /// 房主：还没处理的入房申请，先到的在前。
    QList<JoinRequest> joinRequests() const { return m_requests; }
    /// 房主：监听到的本机局域网世界，按端口排序；来源不是局域网世界时为空。
    QList<LanWorld> lanWorlds() const { return m_worlds; }
    /// 建房或加入走到哪一步；没有会话时是 None。
    ConnectStep step() const { return m_step; }
    /// 最近一次进入 Error 的内容；state() 不是 Error 时不要用。
    SessionError lastError() const { return m_error; }

    // ---- 联机组件 ----

    CoreStatus checkCoreStatus() const;
    QString displayCoreVersion() const { return m_runtime->displayVersion(); }

    /// 下载并安装固定版本的联机组件，已经装了就重新安装。进入 CoreInstalling 并持续发
    /// coreInstallProgress；成功转 Idle 并发 coreInstallFinished，失败发 coreInstallFailed 并回到
    /// Idle（原来的组件还在）或 CoreMissing。房间运行中返回 false。
    bool installCore(QString *problem = nullptr);
    /// 从本地 zip 导入，之后的过程与信号同 installCore()，只是没有 Downloading 阶段。
    /// 只接受固定版本的官方压缩包，其他文件报 CoreChecksumMismatch。
    bool importCore(const QString &archivePath, QString *problem = nullptr);
    /// CoreInstalling：取消安装，回到 Idle 或 CoreMissing，不发完成或失败信号。已下载的部分留着，
    /// 下次接着下。Extracting 阶段不能取消，返回 false。
    bool cancelCoreInstall();

    // ---- 建房 ----

    /// Idle / Error / Ended：创建房间，进入 HostPreparing。网络就绪且节点表里出现节点后，来源是端口的
    /// 直接进 HostActive，来源是局域网世界的先进 HostScanning，绑定到世界后进 HostActive。30 秒内一个
    /// 发现节点都没连上报 RelayUnreachable。邀请码从 HostPreparing 起就在 roomInfo() 里，但
    /// HostPreparing 期间还不能用。
    /// 返回 false：玩家名为空、端口或人数不合法、已有房间在运行、组件没装。
    bool createHostRoom(const HostRoomRequest &request, QString *problem = nullptr);
    /// 房主：改为共享本机的一个端口（1024–65535），不再监听局域网世界。已连接的成员不断开。
    bool bindManualPort(quint16 port, QString *problem = nullptr);
    /// 房主：共享本地服务端的端口，定期查询服务端公开的在线人数和玩家名单。
    bool bindLocalServer(quint16 port, QString *problem = nullptr);
    /// 房主：改为（或重新）监听局域网世界，当前共享的世界或端口解除，回到 HostScanning。已连接的
    /// 成员不断开。只有一个世界时约 2 秒后自动绑定；有多个时等 selectLanWorld()。
    void watchLanWorlds();
    /// 房主：共享 lanWorlds() 里的一个世界，也可以在 HostActive 换到另一个。
    /// 返回 false：这个端口不在列表里。
    bool selectLanWorld(quint16 port, QString *problem = nullptr);
    /// 房主：房间开着时换了实例，把新的游戏信息（版本、加载器、实例名）带给房客。引擎不重启，
    /// 已连接的成员不断开，发 roomInfoUpdated。返回 false：当前没有房主房间在运行。
    bool setHostGame(const GameInfo &game, QString *problem = nullptr);
    /// 房主（HostScanning / HostActive）：换一个新邀请码。旧码立即失效，已加入的人全部断开，
    /// 界面调用前要确认。来源和端口不变，换码后发 roomInfoUpdated，回到 HostPreparing 等新网络的发现节点。
    bool resetInviteCode(QString *problem = nullptr);
    /// 房主：处理一条入房申请，处理后它立即从 joinRequests() 移除，不发 joinRequestExpired。
    /// 拒绝后对方不离开网络就不再重复申请。
    void respondJoinRequest(const QString &requestId, bool approve);
    /// 房主：踢出成员，对方可以再次加入。memberId 是 MemberInfo::id；对自己无效。
    void kickPeer(const QString &memberId);
    /// 房主：踢出成员，并在房间关闭前不再接受。
    void banPeer(const QString &memberId);
    /// 房主：关闭房间，转 Ended，原因 HostClosedBySelf。
    void closeRoom();

    // ---- 加入 ----

    /// 邀请码是否合法（含校验位）。忽略大小写和空格；不合法时 problem 带原因。
    static bool isInviteCodeValid(const QString &inviteCode, QString *problem = nullptr);
    /// Idle / Error / Ended：加入房间，进入 GuestConnecting，拿到房主的游戏端口后进 GuestActive。
    /// playerName 会显示给房主和其他成员。
    /// 返回 false：邀请码不合法、玩家名为空、已有房间在运行、组件没装。
    bool joinRoom(const QString &inviteCode, const QString &playerName, QString *problem = nullptr);
    /// 房客：离开房间，转 Ended，原因 LeftBySelf。
    void leaveRoom();

    // ---- 重连、重试与返回 ----

    /// Reconnecting：不等倒计时，马上重连一次。
    void reconnectNow();
    /// Error：按上一次的参数重新建房或加入（上次是建房就建房，邀请码会换新）。返回值同
    /// createHostRoom() / joinRoom()；返回 false 时仍停在 Error。
    bool retry(QString *problem = nullptr);
    /// 回到 Idle：取消正在进行的建房或加入，或者离开报错页、结束页。HostActive、GuestActive 和
    /// Reconnecting 不接受，要用 closeRoom() / leaveRoom()。
    void resetToIdle();

    // ---- 检测与诊断 ----

    /// 检测设置里的发现节点能不能连上，最多 3 秒后发一次 networkProbeUpdated。检测中再调不重复发起。
    void probeNetwork();
    /// 房客切换局域网广播名称时立即生效。
    void setBroadcastWorldName(bool enabled);

    /// 诊断摘要：时间范围、状态、角色、错误类别、引擎版本、端口、计数、地址和成员 NAT，遮盖
    /// 邀请码与公网 IPv4，供「复制摘要」。
    QString diagnosticsSummary() const;
    /// 诊断摘要加上本房间日志，遮盖邀请码与公网 IPv4，供导出日志。
    QString diagnosticDetails() const;
    static bool writeDiagnosticLog(const QString &path, const QString &snapshot, QString *problem = nullptr);

    // ---- 只给测试用 ----

    void setReconnectPolicy(int maxAttempts, int baseDelayMs);
    void setCorePackage(const RuntimePackage &package) { m_package = package; }

signals:
    /// 状态变化。发出时 state()、roomInfo()、step()、lastError() 都已是新内容。
    void stateChanged(Network::SessionState previous, Network::SessionState current, qint64 timestampMs);
    /// 房间信息有任何一项变化。
    void roomInfoUpdated(const Network::RoomInfo &room);
    /// 成员增减，或连接方式、延迟刷新；房间运行期间约每 2 秒一次。
    void membersUpdated(const QList<Network::MemberInfo> &members);
    /// 当前步骤变化；回到 Idle 时发 None。
    void stepChanged(Network::ConnectStep step);

    /// 房主：监听到的局域网世界有增减或改名。超过约 10 秒没有广播的世界会被移除；正在共享的那个被
    /// 移除时，开着自动关房就结束会话（GameExited），否则回到 HostScanning。
    void lanWorldsUpdated(const QList<Network::LanWorld> &worlds);
    /// 房主（需房主批准）：有人申请加入。同一个人在处理或过期之前只发一次。
    void joinRequestReceived(const Network::JoinRequest &request);
    /// 房主：申请还没处理，对方已离开，或会话已结束；对应的提示要收起。
    void joinRequestExpired(const QString &requestId);

    /// Reconnecting 期间：nextRetryMs > 0 表示多少毫秒后开始第 attempt 次；为 0 表示第 attempt
    /// 次正在进行。连上了由 stateChanged 通知，次数用完进 Error。
    void reconnectProgress(int attempt, int maxAttempts, int nextRetryMs, const QString &reason);
    /// 进入 Error 时发一次，紧跟在 stateChanged 之后；内容同 lastError()。
    void errorOccurred(const Network::SessionError &error);
    /// 进入 Ended 时发一次，紧跟在 stateChanged 之后。durationSec 从 RoomInfo::startedAt 算起，还没
    /// 开始就结束时为 0。peakMembers 在本地服房间取观测到的游戏在线峰值，其他房间取成员峰值。
    void sessionEnded(Network::EndReason reason, int durationSec, int peakMembers);

    /// CoreInstalling 期间：阶段变化，或下载进度刷新。
    void coreInstallProgress(const Network::CoreInstallProgress &progress);
    /// 组件安装成功，状态已是 Idle。
    void coreInstallFinished(const QString &version);
    /// 组件安装失败，状态已回到 Idle 或 CoreMissing；不会再发 errorOccurred。
    void coreInstallFailed(Network::MultiplayerErrorCode code, const QString &message);

    /// probeNetwork() 的结果：至少有一个发现节点能连上。
    void networkProbeUpdated(bool discoveryAvailable);

private slots:
    void onSnapshot(const Network::NetworkSnapshot &snapshot);
    void onManagerFailed(const QString &reason);
    void onJoinRequest(const QString &requestId, const QString &displayName);
    void onJoinRequestExpired(const QString &requestId);
    void onLanWorld(const Network::LanWorld &world);
    void onLanTick();
    void onGuestHostLost();
    void onJoinTimeout();
    void onHostNodeTimeout();
    void onGuestHostResolved(const QString &hostAddress, quint16 serverPort);
    void onReconnectTimeout();

private:
    void onGuestAccess(GuestAccess access);
    void onGuestRoom(const SharedRoom &room);
    void connectManager();
    bool sessionLive() const;
    bool canStartSession(QString *problem);
    void beginSession(SessionRole role, const QString &playerName);
    void clearSession();
    void stopLan();
    void stopBeacon();

    /// 换状态和步骤：两样都改好再发信号。
    void enter(SessionState next, ConnectStep step);
    void enterActive(SessionState next, ConnectStep step);
    void prepareHostNetwork(const QString &stage);
    void settleHost();
    MemberInfo selfMember() const;
    void updateMembers();
    /// 房主：把房间内容交给下层，带给房客。
    void shareRoom();
    /// 房客：把房主的游戏端口映射到本机；localPort 被占时往后换一个再试。
    void mapGame(quint16 localPort);
    quint16 freeLocalPort(int first) const;
    void enterGuestActive(quint16 localPort);
    /// 房客：按房主是否开着世界、世界叫什么，更新广播。
    void refreshBeacon();
    void setAwaitingApproval(bool awaiting);
    void clearRequests();
    void bindSource(HostSource source, quint16 port, const QString &worldName);
    bool bindPort(HostSource source, quint16 port, QString *problem);
    /// 房主共享端口时：看端口上还有没有服务，停了就告诉房客，恢复后自动接上。
    void probePort();
    void setHostReady(bool ready);
    void raiseError(MultiplayerErrorCode code, const QString &stage, const QString &message,
                    const QString &rawDetail = QString());
    /// 引擎起不来或中途退出：组件文件不在是 CoreNotFound，在而启动失败是 CoreStartFailed。
    MultiplayerErrorCode engineFailureCode() const;
    void endSession(EndReason reason);

    void startReconnect(const QString &reason);
    void scheduleReconnect(const QString &reason);
    void reconnectAttemptFailed(const QString &reason, MultiplayerErrorCode code);
    void tryReconnect();
    void stopReconnect();

    bool beginInstall(QString *problem);
    void runInstall(const QString &archivePath, bool downloaded);
    void finishInstall(MultiplayerErrorCode code, const QString &message);

    void appendLog(const QString &line);
    QString masked(const QString &text) const;

    std::unique_ptr<NetworkRuntimeManager> m_ownedRuntime;
    NetworkManager *m_manager = nullptr;
    NetworkRuntimeManager *m_runtime = nullptr;
    SessionStateMachine m_session;

    RoomInfo m_room;
    QString m_roomId;  ///< NetworkManager 房间表里的 id
    QList<MemberInfo> m_members;
    int m_peakMembers = 0;
    int m_peakServerPlayers = 0;
    QList<JoinRequest> m_requests;
    ConnectStep m_step = ConnectStep::None;
    SessionError m_error;
    bool m_networkUp = false;       ///< 引擎的虚拟网络可用
    bool m_startingEngine = false;  ///< 正在同步启动或重启引擎：失败由调用处处理

    LanWorldListener *m_listener = nullptr;
    QTimer *m_lanTimer = nullptr;
    QTimer *m_portTimer = nullptr;
    int m_portMisses = 0;
    quint64 m_portGeneration = 0;
    bool m_queryingServer = false;
    QList<LanWorld> m_worlds;
    QElapsedTimer m_firstWorldClock;
    bool m_broadcastWorldName = false;
    LanWorldBeacon *m_beacon = nullptr;

    HostRoomRequest m_lastHost;
    QString m_lastJoinCode;
    QString m_playerName;
    QString m_hostIp;             ///< 房客：房主的虚拟 IP
    quint16 m_hostGamePort = 0;   ///< 房客：房主给的游戏端口
    bool m_hostSeen = false;      ///< 房客：节点表里出现过房主
    /// 房客：房主给的成员表。不完整（陶瓦房主）时按节点表列。
    bool m_guestListKnown = false;
    QHash<QString, QString> m_guestList;
    QSet<QString> m_ownIps;  ///< 房客：自己用过的虚拟 IP；房主的名单更新慢一步，里面可能还是旧的
    QTimer *m_joinTimer = nullptr;  ///< 房客：找房主、连房主的时限
    QTimer *m_nodeTimer = nullptr;  ///< 房主：等发现节点连上的时限
    bool m_nodeSeen = false;        ///< 房主：节点表里出现过节点
    QString m_hostPrepareStage;     ///< 等待发现节点期间的失败归到建房或换码

    QTimer *m_reconnectTimer = nullptr;
    int m_reconnectAttempt = 0;
    int m_maxReconnect = 5;
    int m_reconnectBaseDelayMs = 1000;
    bool m_reconnectWaiting = false;  ///< 引擎已重启，正在等它连上
    QString m_reconnectReason;

    RuntimePackage m_package;
    ResumableDownload *m_download = nullptr;
    CoreInstallProgress m_installProgress;
    DownloadRate m_downloadRate;
    QElapsedTimer m_downloadClock;
    qint64 m_transferredBytes = 0;
    quint64 m_installSerial = 0;  ///< 取消后作废还在后台的校验结果
    QPointer<QObject> m_probe;
    QDateTime m_logStartedAt;
    QStringList m_log;
};

}  // namespace Network
