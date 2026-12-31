/**
 * @file AgentOperationReportTools.hpp
 * @brief 操作报告只读工具：`operations.list` / `operations.report`。
 *
 * 升级失败、导入、迁移这类文件操作失败时，启动器把原因写进
 * `<游戏目录>/versions/.wtfml/cache/operation-reports/<id>.json` 与 `<id>.json.failure.txt`，
 * 而任务详情交给智能体的是**绝对路径** —— `fs.read` 只收实例内相对路径，读不到。
 * 这两个工具按报告 id 读，**不接受任何路径参数**：路径只由 `OperationReport::reportPath()`
 * 拼，id 必须过 `OperationReport::validId()`。
 *
 * 不需要实例锁（报告在启动器数据目录里，与锁定实例无关），服务端会话与未锁实例的会话都能用。
 * 正文先过 `AgentRedaction`（凭据）再过 `AgentDiagnosticProjection::scrubLogText()`
 * （本机路径、账户与硬件痕迹），超过 16 KB 的部分落模型可读 artifact。
 */

#pragma once

#include "AgentArtifactStore.hpp"
#include "AgentTool.hpp"

#include <QHash>
#include <QJsonObject>
#include <QString>

#include <functional>

class AgentOperationReportTools : public AgentToolEngine {
public:
    /// 当前会话 id（落 artifact 用）；拿不到就回空串，正文照旧返回、只是不外置。
    using SessionProvider = std::function<QString()>;

    AgentOperationReportTools(AgentArtifactStore *artifacts, SessionProvider sessionProvider);

    static QList<AgentToolSpec> specs();
    static bool isOperationReportTool(const QString &internalName);

    QJsonArray schemas() const override;
    AgentToolResult invoke(const Agent::ToolCall &call) override;
    AgentToolResult resolveApproval(const QString &approvalId, bool approved) override;
    void cancelPending() override;
    bool handles(const QString &internalName) const override;

private:
    struct Pending {
        Agent::ToolCall call;
        QJsonObject data;
        QString summary;
        QJsonObject egress;
    };

    AgentToolResult handleList(const Agent::ToolCall &call);
    AgentToolResult handleReport(const Agent::ToolCall &call);
    /// 只读结果的统一出口：D11 auto → 直接返回；confirm → 审批卡；block → 拒绝。
    AgentToolResult deliver(const Agent::ToolCall &call, const QJsonObject &data,
                            const QString &summary, const QString &preview,
                            const QString &egressContent);
    AgentToolResult errorResult(Agent::ErrorKind kind, const QString &message,
                                const QString &errorCode) const;

    AgentArtifactStore *m_artifacts = nullptr;
    SessionProvider m_sessionProvider;
    QHash<QString, Pending> m_pending;
};
