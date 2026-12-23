/**
 * @file NetworkStatusMonitor.hpp
 * @brief 房间状态机：把「进程在不在、RPC 通不通、网络可不可用、节点直连还是中继」推成 RoomState。
 *
 * 这里是纯逻辑，不碰进程和网络，验证工程可以直接跑。后端每次采样得到一份
 * NetworkObservation，交给 apply() 落成稳定状态；界面与任务中心只认 RoomState。
 */
#pragma once

#include "NetworkTypes.hpp"

#include <QString>

namespace Network {

/// 一次采样的原始观测。来源可以是 RPC、easytier-cli 或进程本身，合并后填这一份。
struct NetworkObservation {
    bool processRunning = false;
    bool rpcReady = false;
    bool networkReady = false;
    bool dataRelay = false;  ///< 节点表里出现经中继的路径
    int peersOnline = 0;
    int peersP2p = 0;
    bool failure = false;
    QString failureReason;
};

class NetworkStatusMonitor {
public:
    RoomState state() const { return m_state; }
    QString reason() const { return m_reason; }

    /// 按观测推一个状态并尝试落库；返回落库后的状态（推出来的状态非法时保持原状）。
    RoomState apply(const NetworkObservation &observation);

    /// 显式迁移。不允许的边返回 false，状态不变。
    bool transitionTo(RoomState next, const QString &reason = QString());

    void reset(RoomState state = RoomState::Stopped, const QString &reason = QString());

    /// 状态机允许的迁移。表里没有的边一律不接受。
    static bool isTransitionAllowed(RoomState from, RoomState to);

    /// 只推状态，不改状态机。
    static RoomState derive(const NetworkObservation &observation);

    /// 给诊断日志的一句话，说明为什么是这个状态。
    static QString explain(const NetworkObservation &observation);

private:
    bool reachableWithinTwoSteps(RoomState from, RoomState to) const;

    RoomState m_state = RoomState::Stopped;
    QString m_reason;
};

}  // namespace Network
