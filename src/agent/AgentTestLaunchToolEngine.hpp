/**
 * @file AgentTestLaunchToolEngine.hpp
 * @brief `instance.testLaunch`：审批后在隔离工作区启动一次游戏，等里程碑/崩溃/超时。
 *
 * 工具只负责参数校验、审批和异步交付；建工作区、起进程、读日志、杀进程树在
 * `AgentLaunchHost` 的实现里（controllers 层）。每次独立调用都审批；计划批准不等于
 * 批准这一次启动。
 */

#pragma once

#include "AgentLaunchHost.hpp"
#include "AgentTool.hpp"

#include <QHash>
#include <QJsonObject>
#include <QString>

#include <atomic>
#include <memory>

class AgentTestLaunchToolEngine : public AgentToolEngine {
public:
    using ContextProvider = std::function<AgentToolContext(QString *problem)>;

    AgentTestLaunchToolEngine(AgentLaunchHost *host, ContextProvider provider);
    ~AgentTestLaunchToolEngine() override;

    static QList<AgentToolSpec> specs();
    static bool parseOptions(const QJsonObject &arguments, AgentTestLaunchOptions *options,
                             QString *problem);
    /// @param symptomKey `repair.verify` 传入的症状键：与本次的致命信号比对，全不命中时
    ///                  `targetSymptomResolved` 为 true（空串 = 没有可比对的症状）。
    static QJsonObject summaryJson(const AgentTestLaunchSummary &summary,
                                   const QString &symptomKey = QString());

    QJsonArray schemas() const override;
    AgentToolResult invoke(const Agent::ToolCall &call) override;
    AgentToolResult resolveApproval(const QString &approvalId, bool approved) override;
    void cancelPending() override;
    bool handles(const QString &internalName) const override;
    void setCompletionSink(AgentToolSink sink) override { m_sink = std::move(sink); }
    void setHost(AgentLaunchHost *host) { m_host = host; }

private:
    struct Pending {
        Agent::ToolCall call;
        AgentToolContext context;
        AgentTestLaunchOptions options;
        QString workspaceId;
    };

    void startApproved(const Pending &pending);
    AgentToolResult errorResult(Agent::ErrorKind kind, const QString &message,
                                const QString &errorCode = QString()) const;

    AgentLaunchHost *m_host = nullptr;
    ContextProvider m_provider;
    AgentToolSink m_sink;
    QHash<QString, Pending> m_pending;
    Agent::ToolCall m_activeCall;
    bool m_active = false;
    /// 存活令牌（#498）：宿主回调是异步的，引擎在 `AgentController::shutdown()` 里被删掉之后
    /// 晚到的回调靠它直接返回，不去碰已销毁的成员。
    std::shared_ptr<std::atomic_bool> m_alive = std::make_shared<std::atomic_bool>(true);
};
