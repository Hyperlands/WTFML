/**
 * @file MultiplayerSession.hpp
 * @brief 联机会话的状态、错误码与数据结构（issue #454 的界面契约）。
 *
 * 这一层只描述「界面该看到什么」：11 个会话状态、允许的迁移、错误码，以及
 * MultiplayerSessionController 的命令参数和信号里用到的结构。
 * 后端自己的 `RoomState` 更细（进程、RPC、网络、节点），两者不互相替代：
 * 会话状态机由控制器按命令与后端事件推进，界面只认会话状态。
 */
#pragma once

#include <QDateTime>
#include <QString>
#include <QStringList>
#include <QtGlobal>

namespace Network {

/// 会话状态，名称与 issue #454 的 SessionState 一一对应。
enum class SessionState {
    CoreMissing,     ///< 启动检测无核心
    CoreInstalling,  ///< 正在下载 / 校验组件
    Idle,            ///< 空闲入口
    HostPreparing,   ///< 房主：网络准备
    HostScanning,    ///< 房主：等待局域网世界
    HostActive,      ///< 房主：房间运行中
    GuestConnecting, ///< 房客：连接中
    GuestActive,     ///< 房客：已加入
    Reconnecting,    ///< 断线重连中
    Error,           ///< 结构化报错
    Ended,           ///< 会话结束摘要
};

/// 结构化错误码。文案由界面按 UI_COPY 映射，`rawDetail` 收进技术详情。
enum class MultiplayerErrorCode {
    None,
    CoreNotFound,          ///< 组件没有下载完成
    CoreChecksumMismatch,  ///< 组件包校验不通过（下载损坏，或导入的不是固定版本）
    CoreStartFailed,       ///< 组件解压、发布或启动失败
    RoomFull,
    JoinRejected,
    JoinBanned,
    HostNotFound,
    DirectConnectFailed,
    HandshakeTimeout,
    RelayUnreachable,
    PortInUse,
    Unknown,  ///< 没有更具体的分类，例如换码写盘失败
};

enum class SessionRole {
    None,
    Host,
    Guest,
};

/// 房主共享的是什么。
enum class HostSource {
    LanWorld,  ///< 监听本机游戏「对局域网开放」的世界
    Port,      ///< 用户指定的端口，不假定其协议
    Server,    ///< 本地 Minecraft 服务端，允许查询状态协议
};

/// 游戏在线人数与房间准入无关。名字来自服务端公开的 sample，可能只包含部分玩家。
struct ServerPopulation {
    int online = -1;
    int maximum = -1;
    QStringList names{};
    bool operator==(const ServerPopulation &) const = default;
    static ServerPopulation fromSample(int online, int maximum, const QStringList &sample);
};

/// 游戏信息。房主建房时由界面填；房客从房主那里得到，房主是陶瓦或还没传到时四项全空。
struct GameInfo {
    QString mcVersion;      ///< 如 1.21.4
    QString loader;         ///< 如 Fabric；原版为空
    QString loaderVersion;  ///< 原版为空
    QString instanceName;
};

/// 建房参数。
struct HostRoomRequest {
    QString playerName;  ///< 房主的玩家名，必填
    QString roomName;    ///< 可空；空时房客看到的房间名也为空
    HostSource source = HostSource::LanWorld;
    quint16 port = 0;    ///< Port 和 Server 时必填，1024–65535
    QString accessMode = QStringLiteral("code");  ///< code（凭邀请码）/ approval（需房主批准）
    int maxPlayers = 8;  ///< 人数上限，含房主，2–32
    GameInfo game;
};

/// 当前房间。没有会话时 role 为 None，其余为空；会话结束或出错后保留最后的内容，
/// 直到 resetToIdle()、下一次建房或加入。
struct RoomInfo {
    SessionRole role = SessionRole::None;
    QString roomName;      ///< 房客：房主是陶瓦、没填或还没传到时为空
    QString worldName;     ///< 局域网世界名；来源是端口、还没有世界、房主是陶瓦时为空
    QString hostName;      ///< 房主的玩家名；房客还没拿到时为空
    QString inviteCode;    ///< `U/XXXX-XXXX-XXXX-XXXX`
    QString accessMode;    ///< code / approval；只有房主有，房客为空
    int maxPlayers = 0;    ///< 只有房主有，房客为 0
    QDateTime startedAt;   ///< 第一次进入 HostActive / GuestActive 的时刻（UTC），之前无效
    HostSource source = HostSource::LanWorld;  ///< 房客通过扩展协议区分本地服务端与普通房间
    quint16 gamePort = 0;  ///< 房主本机正在共享的端口，还没有世界时为 0；房客恒为 0
    QString localAddress;  ///< 房客在游戏里直接连接用的 `127.0.0.1:<端口>`；拿到前、结束后和房主为空
    bool lanAnnounced = false;  ///< 房客：房间正在广播进本机游戏的局域网列表
    /// 房主正在共享世界，或共享的端口上有服务。房主关了世界、停了服务而房间还在时为 false，两边都有。
    bool hostReady = false;
    bool awaitingApproval = false;  ///< 房客：已找到房主，正在等房主批准；批准、被拒或结束后变回 false
    GameInfo game;
    ServerPopulation players{};
};

/// 与成员之间的连接方式。
enum class LinkMode {
    Self,          ///< 自己（界面显示「本机」）
    Direct,        ///< 直连
    Relay,         ///< 经中继（首版固定只走直连，一般不会出现）
    Connecting,    ///< 刚发现，还没连通
    Disconnected,  ///< 正在重连，暂时断开
};

struct MemberInfo {
    QString id;         ///< 传回 kickPeer() / banPeer() 用，界面不解析、不显示
    QString name;       ///< 玩家名；空时界面显示「未知玩家」
    QString virtualIp;
    bool isSelf = false;
    bool isHost = false;
    LinkMode link = LinkMode::Connecting;
    qint64 latencyMs = -1;  ///< -1 表示未知；自己恒为 -1
    QString natType;        ///< 引擎报的 NAT 类型原文，未知时为空
};

struct JoinRequest {
    QString id;    ///< 传回 respondJoinRequest() 用
    QString name;  ///< 玩家名；对方是陶瓦时为空，界面显示「未知玩家」
    QDateTime requestedAt;  ///< UTC
};

/// 建房和加入的分步进度。同一角色的步骤按枚举顺序走：排在当前步之前的已完成，之后的在等待。
/// 房主到 HostReady、房客的会话状态进 GuestActive 时全部完成；会话状态是 Error 时，当前步就是失败的那一步。
enum class ConnectStep {
    None,
    HostPrepareNetwork,       ///< 房主 1/3：准备网络
    HostWaitWorld,            ///< 房主 2/3：等待世界
    HostReady,                ///< 房主 3/3：完成
    GuestVerifyCode,          ///< 房客 1/4：验证邀请码
    GuestPrepareEnvironment,  ///< 房客 2/4：准备联机环境
    GuestConnectHost,         ///< 房客 3/4：连接房主；需房主批准时等批准也停在这一步
    GuestFetchWorld,          ///< 房客 4/4：获取世界信息；房主还没打开世界时停在这一步，不算失败
};

/// 会话为什么结束。
enum class EndReason {
    HostClosedBySelf,  ///< 房主自己关闭了房间
    LeftBySelf,        ///< 房客自己离开
    HostClosed,        ///< 房客：房主关闭了房间
    InviteReset,       ///< 房客：房主重置了邀请码
    Kicked,            ///< 房客：被踢出
    Banned,            ///< 房客：被拉黑
    GameExited,        ///< 房主：共享的局域网世界已关闭，且开着「游戏退出自动关房」
};

/// 进入 Error 时的报错内容。
struct SessionError {
    MultiplayerErrorCode code = MultiplayerErrorCode::None;
    QString stage;       ///< 出错阶段的稳定键：create / join / network / map / reset / reconnect
    QString message;     ///< 原因，已翻译
    QString rawDetail;   ///< 技术详情，可空
    QString selfNat;     ///< 自己的 NAT 类型，未知时为空
    QString hostNat;     ///< 房客：房主的 NAT 类型，未知或自己是房主时为空
};

enum class CoreInstallPhase {
    Downloading,
    Verifying,
    Extracting,  ///< 正在解压并替换，这一段不能取消
};

struct CoreInstallProgress {
    CoreInstallPhase phase = CoreInstallPhase::Downloading;
    qint64 receivedBytes = 0;    ///< 只在 Downloading 有意义
    qint64 totalBytes = 0;       ///< 只在 Downloading 有意义
    qint64 bytesPerSecond = -1;  ///< -1 表示还算不出速度
};

struct CoreStatus {
    bool installed = false;
    QString version;     ///< 如 v2.6.4；没装时为空
    QString binaryPath;  ///< 没装时为空
};

class SessionStateMachine {
public:
    SessionState state() const { return m_state; }
    QString reason() const { return m_reason; }

    bool transitionTo(SessionState next, const QString &reason = QString());
    void reset(SessionState state = SessionState::Idle, const QString &reason = QString());

    static bool isTransitionAllowed(SessionState from, SessionState to);

    /// 稳定的存档 / 日志键（界面文案另走 tr）。
    static QString stateKey(SessionState state);
    static QString errorKey(MultiplayerErrorCode code);

private:
    SessionState m_state = SessionState::Idle;
    QString m_reason;
};

}  // namespace Network
