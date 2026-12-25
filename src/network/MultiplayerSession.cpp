/**
 * @file MultiplayerSession.cpp
 * @brief 会话状态迁移表、状态键与错误码的键。
 */

#include "MultiplayerSession.hpp"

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

}  // namespace Network
