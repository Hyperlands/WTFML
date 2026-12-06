/**
 * @file AgentControllerInternals.hpp
 * @brief `AgentController` 的几个 .cpp 之间共用的、只在实现层存在的小工具。
 *
 * 【为什么单独拿一个头文件】
 *
 * `AgentController` 按职责拆成了七个 .cpp：主文件（构造 / 接线 / 审批 / 任务）、会话、
 * 实例与崩溃、发送、技能与 Auto-safe、MCP、模型设置。这些视图转换与提示词兜底原来住在
 * 主文件的匿名命名空间里 —— 匿名命名空间是**内部链接**，另外几个 .cpp 看不见。拆文件
 * 的时候它们必须有个共同的家。
 *
 * 【写法】
 *
 * 函数一律 `inline`：头文件里有定义，非 inline 的函数被两个 .cpp 各包含一次就是
 * 链接期的 duplicate symbol。
 *
 * NOTE: 这里面的东西不属于 `AgentController` 的接口，也不许类外面用。
 */

#pragma once

#include "agent/AgentSkill.hpp"
#include "agent/AgentTool.hpp"
#include "agent/AgentToolDetailText.hpp"
#include "agent/AgentTypes.hpp"

#include "AgentViewTypes.hpp"

#include <QDebug>
#include <QString>

namespace AgentControllerInternals {

inline AgentView::MessageStatus viewStatus(Agent::MessageStatus status) {
    switch (status) {
    case Agent::MessageStatus::Streaming: return AgentView::MessageStatus::Streaming;
    case Agent::MessageStatus::Interrupted: return AgentView::MessageStatus::Interrupted;
    case Agent::MessageStatus::Error: return AgentView::MessageStatus::Error;
    case Agent::MessageStatus::ToolPending: return AgentView::MessageStatus::ToolPending;
    case Agent::MessageStatus::AwaitingApproval: return AgentView::MessageStatus::AwaitingApproval;
    case Agent::MessageStatus::Complete: break;
    }
    return AgentView::MessageStatus::Complete;
}

inline AgentView::Message viewMessage(const Agent::Message &message) {
    AgentView::Message view;
    view.id = message.id;
    view.user = message.role == Agent::Role::User;
    view.system = message.role == Agent::Role::System;
    view.content = message.content;
    view.reasoning = message.reasoning;
    view.status = viewStatus(message.status);
    view.errorText = message.errorText;
    return view;
}

/// 会话里记着的技能 id 认不出来时退回主入口 `general`：删掉的 `inspection` / `upgrade` /
/// `mods` 旧会话因此读回成 general，未知 id 也一样。提示词资源不可用（打包漏文件/编码坏）
/// 也走这条；general 自己也坏时返回同一个坏技能，由 onSend 拦住并报错。
inline AgentSkill usableSkill(const QString &id) {
    AgentSkill skill = AgentSkillRegistry::find(id);
    if (skill.id.isEmpty() || !skill.promptAvailable()) {
        skill = AgentSkillRegistry::find(QStringLiteral("general"));
    }
    return skill;
}

/// 工具卡的标题：用注册表里的显示名（已按界面语言翻译）；MCP 等外部工具没有登记，保留原名。
inline QString toolCardTitle(const QString &wireName) {
    const AgentToolSpec spec = AgentToolRegistry::find(wireName);
    return spec.displayName.isEmpty() ? wireName : spec.displayName;
}

/// 这一工具的风险是不是会改东西：ReadOnly / NetworkRead 算只读，其余（Write / Destructive / Command / ExternalMcp）
/// 算做了事。未登记的工具（含 MCP）按 ExternalMcp 算；执行控制器内置的 workflow.requestBudget / reportBlocked 算只读。
inline bool toolIsMutating(const QString &wireName) {
    const QString internal = AgentToolRegistry::internalName(wireName);
    const AgentToolSpec spec = AgentToolRegistry::find(internal);
    AgentRisk risk = spec.risk;
    if (spec.name.isEmpty()) {
        if (internal == QStringLiteral("workflow.requestBudget") ||
            internal == QStringLiteral("workflow.reportBlocked")) {
            risk = AgentRisk::ReadOnly;
        } else {
            risk = AgentRisk::ExternalMcp;
        }
    }
    return risk != AgentRisk::ReadOnly && risk != AgentRisk::NetworkRead;
}

/// 工具结果落到卡上的状态：用户点「取消」的是 Cancelled，不画成失败。
inline AgentView::ToolCardStatus toolCardStatus(AgentToolDetailText::Outcome outcome) {
    switch (outcome) {
    case AgentToolDetailText::Outcome::Done: return AgentView::ToolCardStatus::Done;
    case AgentToolDetailText::Outcome::Cancelled: return AgentView::ToolCardStatus::Cancelled;
    case AgentToolDetailText::Outcome::Failed: break;
    }
    return AgentView::ToolCardStatus::Error;
}

/// 内嵌提示词/知识文件坏了：细节只写日志，界面上只给一句兜底文案（§13.3 的“提示词不可用”）。
inline void logPromptProblem(const AgentSkill &skill) {
    if (!skill.promptProblem.isEmpty()) {
        qWarning("agent skill '%s' prompt unavailable: %s", qPrintable(skill.id),
                 qPrintable(skill.promptProblem));
    }
}

}  // namespace AgentControllerInternals
