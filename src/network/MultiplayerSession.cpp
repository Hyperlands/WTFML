/**
 * @file MultiplayerSession.cpp
 * @brief 会话状态迁移表、状态键与错误码文案。
 */

#include "MultiplayerSession.hpp"

#include <QCoreApplication>
#include <QList>

namespace Network {
namespace {



QList<SessionState> allowedTargets(SessionState from) {
    switch (from) {
    case SessionState::CoreMissing:
        return {SessionState::CoreInstalling, SessionState::Idle};
    case SessionState::CoreInstalling:
        return {SessionState::Idle, SessionState::CoreMissing};
    case SessionState::Idle:
        return {SessionState::HostPreparing, SessionState::GuestConnecting, SessionState::CoreMissing,
                SessionState::CoreInstalling};
    case SessionState::HostPreparing:
        return {SessionState::HostScanning, SessionState::HostActive, SessionState::Idle,
                SessionState::Error, SessionState::Ended};
    case SessionState::HostScanning:
        return {SessionState::HostActive, SessionState::Reconnecting, SessionState::Idle,
                SessionState::Error, SessionState::Ended};
    case SessionState::HostActive:
        return {SessionState::HostScanning, SessionState::Reconnecting, SessionState::Ended,
                SessionState::Error};
    case SessionState::GuestConnecting:
        return {SessionState::GuestActive, SessionState::Idle, SessionState::Error,
                SessionState::Ended};
    case SessionState::GuestActive:
        return {SessionState::Reconnecting, SessionState::Ended, SessionState::Error};
    case SessionState::Reconnecting:
        return {SessionState::HostScanning, SessionState::HostActive, SessionState::GuestActive,
                SessionState::Error, SessionState::Ended};
    case SessionState::Error:
        return {SessionState::HostPreparing, SessionState::GuestConnecting, SessionState::Idle,
                SessionState::CoreMissing, SessionState::CoreInstalling};
    case SessionState::Ended:
        return {SessionState::Idle, SessionState::CoreInstalling};
    }
    return {};
}

}  // namespace

bool SessionStateMachine::isTransitionAllowed(SessionState from, SessionState to) {
    return from == to || allowedTargets(from).contains(to);
}

bool SessionStateMachine::transitionTo(SessionState next, const QString &reason) {
    if (!isTransitionAllowed(m_state, next)) return false;
    m_state = next;
    if (!reason.isEmpty()) m_reason = reason;
    return true;
}

void SessionStateMachine::reset(SessionState state, const QString &reason) {
    m_state = state;
    m_reason = reason;
}

QString SessionStateMachine::stateKey(SessionState state) {
    switch (state) {
    case SessionState::CoreMissing: return QStringLiteral("core-missing");
    case SessionState::CoreInstalling: return QStringLiteral("core-installing");
    case SessionState::Idle: return QStringLiteral("idle");
    case SessionState::HostPreparing: return QStringLiteral("host-preparing");
    case SessionState::HostScanning: return QStringLiteral("host-scanning");
    case SessionState::HostActive: return QStringLiteral("host-active");
    case SessionState::GuestConnecting: return QStringLiteral("guest-connecting");
    case SessionState::GuestActive: return QStringLiteral("guest-active");
    case SessionState::Reconnecting: return QStringLiteral("reconnecting");
    case SessionState::Error: return QStringLiteral("error");
    case SessionState::Ended: return QStringLiteral("ended");
    }
    return QStringLiteral("idle");
}

QString SessionStateMachine::errorKey(MultiplayerErrorCode code) {
    switch (code) {
    case MultiplayerErrorCode::None: return QStringLiteral("NONE");
    case MultiplayerErrorCode::CoreNotFound: return QStringLiteral("CORE_NOT_FOUND");
    case MultiplayerErrorCode::CoreChecksumMismatch: return QStringLiteral("CORE_CHECKSUM_MISMATCH");
    case MultiplayerErrorCode::CoreStartFailed: return QStringLiteral("CORE_START_FAILED");
    case MultiplayerErrorCode::InvalidInviteCode: return QStringLiteral("INVALID_INVITE_CODE");
    case MultiplayerErrorCode::RoomNotFound: return QStringLiteral("ROOM_NOT_FOUND");
    case MultiplayerErrorCode::RoomFull: return QStringLiteral("ROOM_FULL");
    case MultiplayerErrorCode::JoinRejected: return QStringLiteral("JOIN_REJECTED");
    case MultiplayerErrorCode::JoinBanned: return QStringLiteral("JOIN_BANNED");
    case MultiplayerErrorCode::HostNotFound: return QStringLiteral("HOST_NOT_FOUND");
    case MultiplayerErrorCode::DirectConnectFailed: return QStringLiteral("DIRECT_CONNECT_FAILED");
    case MultiplayerErrorCode::HandshakeTimeout: return QStringLiteral("HANDSHAKE_TIMEOUT");
    case MultiplayerErrorCode::RelayUnreachable: return QStringLiteral("RELAY_UNREACHABLE");
    case MultiplayerErrorCode::PortInUse: return QStringLiteral("PORT_IN_USE");
    case MultiplayerErrorCode::PortUnreachable: return QStringLiteral("PORT_UNREACHABLE");
    case MultiplayerErrorCode::VirtualNicFailed: return QStringLiteral("VIRTUAL_NIC_FAILED");
    case MultiplayerErrorCode::GameLanLost: return QStringLiteral("GAME_LAN_LOST");
    case MultiplayerErrorCode::Unknown: return QStringLiteral("UNKNOWN");
    }
    return QStringLiteral("NONE");
}

QString SessionStateMachine::errorSuggestion(MultiplayerErrorCode code) {
    switch (code) {
    case MultiplayerErrorCode::None: return {};
    case MultiplayerErrorCode::CoreNotFound:
        return QCoreApplication::translate("Network", "组件没有下载完成，重新安装一次联机组件。");
    case MultiplayerErrorCode::CoreChecksumMismatch:
        return QCoreApplication::translate("Network", "下载的文件不完整，换一个网络环境重新下载。");
    case MultiplayerErrorCode::CoreStartFailed:
        return QCoreApplication::translate("Network", "组件被安全软件或权限拦住了，允许它运行后再试。");
    case MultiplayerErrorCode::InvalidInviteCode:
        return QCoreApplication::translate("Network", "检查邀请码是否完整；`U/` 后面应有四组字符。");
    case MultiplayerErrorCode::RoomNotFound:
        return QCoreApplication::translate("Network", "房间已关闭或邀请码被重置，请向房主确认。");
    case MultiplayerErrorCode::RoomFull:
        return QCoreApplication::translate("Network", "房间人数已满，请房主调大上限或稍后再进。");
    case MultiplayerErrorCode::JoinRejected:
        return QCoreApplication::translate("Network", "房主拒绝了这次加入；可以请房主重新批准。");
    case MultiplayerErrorCode::JoinBanned:
        return QCoreApplication::translate("Network", "房主把这部设备移出了房间，请联系房主。");
    case MultiplayerErrorCode::HostNotFound:
        return QCoreApplication::translate("Network", "没有找到房主。确认双方使用的是同一个发现节点，或让房主把节点填进设置。");
    case MultiplayerErrorCode::DirectConnectFailed:
        return QCoreApplication::translate("Network", "找到了房主但双方网络无法直连。可以换一个网络，或换一个人当房主。");
    case MultiplayerErrorCode::HandshakeTimeout:
        return QCoreApplication::translate("Network", "连接房主超时。检查网络后重试。");
    case MultiplayerErrorCode::RelayUnreachable:
        return QCoreApplication::translate("Network", "发现节点不可达。换成自动节点或换一个自定义节点。");
    case MultiplayerErrorCode::PortInUse:
        return QCoreApplication::translate("Network", "本机端口被占用了，换一个端口或关掉占用它的程序。");
    case MultiplayerErrorCode::PortUnreachable:
        return QCoreApplication::translate("Network", "这个端口上没有服务在监听，确认服务端已经启动。");
    case MultiplayerErrorCode::VirtualNicFailed:
        return QCoreApplication::translate("Network", "虚拟网卡没有创建成功；以管理员身份运行启动器，或检查网络驱动。");
    case MultiplayerErrorCode::GameLanLost:
        return QCoreApplication::translate("Network", "共享的世界或服务端已经不在了，房间会自动关闭。");
    case MultiplayerErrorCode::Unknown:
        return QCoreApplication::translate("Network", "出现了未归类的问题，导出联机日志后反馈。");
    }
    return {};
}

}  // namespace Network
