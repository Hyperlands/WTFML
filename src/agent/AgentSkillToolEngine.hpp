/**
 * @file AgentSkillToolEngine.hpp
 * @brief `skill.load`：模型按需取一份内置 skill 的全文（#317 E1）。
 *
 * 本地只读、自动执行、不弹审批卡：tool id 的 enum 由 `AgentSkillLibrary::registeredIds()` 生成，
 * 结果 `{id, version, text}`。同一会话没压缩过时重复加载由执行控制器的「同参重复读」规则
 * 回 `reusedRepeat`；压缩之后再加载不判重复（那层见 `AgentExecutionController::setCompacted`）。
 */

#pragma once

#include "AgentTool.hpp"

#include <QJsonArray>
#include <QList>
#include <QString>

class AgentSkillToolEngine : public AgentToolEngine {
public:
    static QList<AgentToolSpec> specs();
    static bool isSkillTool(const QString &internalName);

    QJsonArray schemas() const override;
    AgentToolResult invoke(const Agent::ToolCall &call) override;
    AgentToolResult resolveApproval(const QString &approvalId, bool approved) override;
    void cancelPending() override {}
    bool handles(const QString &internalName) const override;

private:
    static AgentToolResult errorResult(Agent::ErrorKind kind, const QString &message,
                                       const QString &errorCode);
};
