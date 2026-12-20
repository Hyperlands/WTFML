/**
 * @file MultiplayerSession.hpp
 * @brief 联机会话状态机与结构化错误码（issue #454 的界面契约）。
 *
 * 这一层只描述「界面该看到什么」：11 个会话状态、允许的迁移、错误码与建议文案。
 * 后端自己的 `RoomState` 更细（进程、RPC、网络、节点），两者不互相替代：
 * 会话状态机由控制器按命令与后端事件推进，界面只认会话状态。
 */
#pragma once

#include <QString>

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
    CoreNotFound,
    CoreChecksumMismatch,
    CoreStartFailed,
    InvalidInviteCode,
    RoomNotFound,
    RoomFull,
    JoinRejected,
    JoinBanned,
    HostNotFound,
    DirectConnectFailed,
    HandshakeTimeout,
    RelayUnreachable,
    PortInUse,
    PortUnreachable,
    VirtualNicFailed,
    GameLanLost,
    Unknown,  ///< 后端只给了一句文字、对不上已知分类时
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

    /// 给玩家看的建议，失败原因与解决办法分开写。
    static QString errorSuggestion(MultiplayerErrorCode code);

private:
    SessionState m_state = SessionState::Idle;
    QString m_reason;
};

}  // namespace Network
