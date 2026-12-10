/**
 * @file AgentSkillToolEngine.hpp
 * @brief `skill.load`：模型按需取一份内置 skill 的全文（#317 E1 / E5）。
 *
 * 本地只读、自动执行、不弹审批卡：tool id 的 enum 由 `AgentSkillLibrary::registeredIds()` 生成，
 * 结果 `{id, version, text}`。同一会话没压缩过时重复加载由执行控制器的「同参重复读」规则
 * 回 `reusedRepeat`；压缩之后再加载不判重复（那层见 `AgentExecutionController::setCompacted`）。
 *
 * #317 E5：同一个会话里已经附上过（`Attached skill:`）或加载过的 skill，再调只回
 * `{id, version, alreadyLoaded: true}`，不再重复正文；压缩过之后正文可能已经被摘要掉，
 * 照旧回全文。已加载的 id 与会话的压缩状态由执行控制器每次派发前推过来
 * （`setSkillLoadState()`，见 `AgentToolEngine`）。
 */

#pragma once

#include "AgentTool.hpp"

#include <QJsonArray>
#include <QList>
#include <QString>
#include <QStringList>

class AgentSkillToolEngine : public AgentToolEngine {
public:
    static QList<AgentToolSpec> specs();
    static bool isSkillTool(const QString &internalName);

    /// @param loadedIds 本会话已经附上或加载过的 skill id。
    /// @param compacted 会话压缩过：正文可能已被摘要掉，`skill.load` 要真的回全文。
    void setSkillLoadState(const QStringList &loadedIds, bool compacted) override;

    QJsonArray schemas() const override;
    AgentToolResult invoke(const Agent::ToolCall &call) override;
    AgentToolResult resolveApproval(const QString &approvalId, bool approved) override;
    void cancelPending() override {}
    bool handles(const QString &internalName) const override;

private:
    static AgentToolResult errorResult(Agent::ErrorKind kind, const QString &message,
                                       const QString &errorCode);

    QStringList m_loadedSkills;
    bool m_compacted = false;
};
