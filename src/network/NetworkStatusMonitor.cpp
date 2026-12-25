/**
 * @file NetworkStatusMonitor.cpp
 * @brief 房间状态机的迁移表与推导规则。
 *
 * 迁移表是「允许发生」的集合，不是唯一路径：引擎重启、节点全掉、中继出现都会
 * 跳状态，表里把这些跳法都列上，漏列的边按非法处理并保留原状态。
 */

#include <QCoreApplication>
#include "NetworkStatusMonitor.hpp"

#include <QList>

namespace Network {
namespace {

/// 直接可达的边。新增状态时这张表必须同步，测试会逐条核对。
QList<RoomState> allowedTargets(RoomState from) {
    switch (from) {
    case RoomState::Stopped:
        return {RoomState::Starting};
    case RoomState::Starting:
        return {RoomState::RpcReady, RoomState::NetworkConnecting, RoomState::Failed, RoomState::Stopping};
    case RoomState::RpcReady:
        return {RoomState::NetworkConnecting, RoomState::RpcReady, RoomState::Failed, RoomState::Stopping};
    case RoomState::NetworkConnecting:
        return {RoomState::NetworkReady, RoomState::RpcReady, RoomState::Failed, RoomState::Stopping};
    case RoomState::NetworkReady:
        return {RoomState::PeerConnecting, RoomState::PeerOnline, RoomState::P2pEstablished,
                RoomState::RelayDetected, RoomState::NetworkConnecting, RoomState::Failed,
                RoomState::Stopping};
    case RoomState::PeerConnecting:
        return {RoomState::PeerOnline, RoomState::P2pEstablished, RoomState::NetworkReady,
                RoomState::Failed, RoomState::Stopping};
    case RoomState::PeerOnline:
        return {RoomState::P2pEstablished, RoomState::RelayDetected, RoomState::PeerConnecting,
                RoomState::NetworkReady, RoomState::Failed, RoomState::Stopping};
    case RoomState::P2pEstablished:
        return {RoomState::PeerOnline, RoomState::RelayDetected, RoomState::NetworkReady,
                RoomState::Failed, RoomState::Stopping};
    case RoomState::RelayDetected:
        return {RoomState::PeerOnline, RoomState::P2pEstablished, RoomState::NetworkReady,
                RoomState::Failed, RoomState::Stopping};
    case RoomState::Failed:
        return {RoomState::Starting, RoomState::Stopped, RoomState::Stopping};
    case RoomState::Stopping:
        return {RoomState::Stopped, RoomState::Failed};
    }
    return {};
}

}  // namespace

bool NetworkStatusMonitor::isTransitionAllowed(RoomState from, RoomState to) {
    return from == to || allowedTargets(from).contains(to);
}

bool NetworkStatusMonitor::reachable(RoomState from, RoomState to) {
    // 两次采样之间可能跨过好几步（房客第一次查通时往往已经直连），沿表里的边搜一遍。
    QList<RoomState> frontier{from};
    QList<RoomState> seen{from};
    while (!frontier.isEmpty()) {
        const RoomState current = frontier.takeFirst();
        for (const RoomState next : allowedTargets(current)) {
            if (next == to) return true;
            if (!seen.contains(next)) {
                seen.append(next);
                frontier.append(next);
            }
        }
    }
    return false;
}

RoomState NetworkStatusMonitor::derive(const NetworkObservation &observation) {
    if (observation.failure) return RoomState::Failed;
    if (!observation.processRunning) return RoomState::Stopped;
    if (!observation.rpcReady) return RoomState::Starting;
    if (!observation.networkReady) return RoomState::RpcReady;
    // 中继优先于 P2P：同时存在时界面必须给出中继警告，不能只说"直连可用"。
    if (observation.dataRelay) return RoomState::RelayDetected;
    if (observation.peersP2p > 0) return RoomState::P2pEstablished;
    if (observation.peersOnline > 0) return RoomState::PeerOnline;
    return RoomState::NetworkReady;
}

QString NetworkStatusMonitor::explain(const NetworkObservation &observation) {
    if (observation.failure) {
        return observation.failureReason.isEmpty() ? QCoreApplication::translate("Network", "联机组件报告失败")
                                                   : observation.failureReason;
    }
    if (!observation.processRunning) return QCoreApplication::translate("Network", "联机组件进程未运行");
    if (!observation.rpcReady) return QCoreApplication::translate("Network", "等本机 RPC 就绪");
    if (!observation.networkReady) return QCoreApplication::translate("Network", "等虚拟网络就绪");
    if (observation.dataRelay) {
        return QCoreApplication::translate("Network", "节点经中继转发，没有 P2P 直连");
    }
    if (observation.peersP2p > 0) {
        return QCoreApplication::translate("Network", "%1 个节点，其中 %2 个 P2P 直连")
            .arg(observation.peersOnline)
            .arg(observation.peersP2p);
    }
    if (observation.peersOnline > 0) {
        return QCoreApplication::translate("Network", "%1 个节点在线，还没有 P2P 直连").arg(observation.peersOnline);
    }
    return QCoreApplication::translate("Network", "虚拟网络就绪，等待好友加入");
}

bool NetworkStatusMonitor::transitionTo(RoomState next, const QString &reason) {
    if (!isTransitionAllowed(m_state, next)) return false;
    m_state = next;
    if (!reason.isEmpty()) m_reason = reason;
    return true;
}

void NetworkStatusMonitor::reset(RoomState state, const QString &reason) {
    m_state = state;
    m_reason = reason;
}

RoomState NetworkStatusMonitor::apply(const NetworkObservation &observation) {
    const RoomState target = derive(observation);
    const QString why = explain(observation);
    if (target == m_state) {
        m_reason = why;
        return m_state;
    }
    if (isTransitionAllowed(m_state, target) || reachable(m_state, target)) {
        m_state = target;
        m_reason = why;
        return m_state;
    }
    // 表里没有这条边：保留原状态，把原因写进诊断，交给调用方决定要不要显式迁移。
    m_reason = QCoreApplication::translate("Network", "%1（从 %2 跳过非法迁移到 %3）")
                   .arg(why, stateKey(m_state), stateKey(target));
    return m_state;
}

}  // namespace Network
