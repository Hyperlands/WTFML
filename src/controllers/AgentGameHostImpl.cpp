/**
 * @file AgentGameHostImpl.cpp
 * @brief `AgentGameHost` 的启动器实现（见 .hpp）。
 */

#include "AgentGameHostImpl.hpp"

#include "agent/GameBridge.hpp"

#include <QCoreApplication>

namespace {

/// 没有游戏连着时给模型的那句话：说清没连上、也告诉它现在该干什么，别让它在这里等或者
/// 反复重试同一个工具。
QString notConnectedText() {
    return QCoreApplication::translate(
        "AgentGameHostImpl",
        "游戏未连接：游戏内提问仅在游戏运行时可用，当前没有已连接的模组。"
        "请改用已有资料（模组页面、实例中的文件、日志与崩溃信息）回答；资料中查不到时，请如实说明。");
}

}  // namespace

AgentGameHostImpl::AgentGameHostImpl(GameBridge *bridge) : m_bridge(bridge) {}

bool AgentGameHostImpl::connected(QString *problem) {
    if (m_bridge != nullptr && !m_bridge->activeSessionId().isEmpty()) return true;
    if (problem != nullptr) *problem = notConnectedText();
    return false;
}

bool AgentGameHostImpl::query(const QString &name, const QJsonObject &args,
                              const QueryCompletion &done, QString *problem) {
    const QString sessionId = m_bridge != nullptr ? m_bridge->activeSessionId() : QString();
    if (sessionId.isEmpty()) {
        if (problem != nullptr) *problem = notConnectedText();
        return false;
    }
    return m_bridge->query(sessionId, name, args, done, problem);
}
