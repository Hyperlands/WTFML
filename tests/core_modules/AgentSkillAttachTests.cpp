/**
 * @file AgentSkillAttachTests.cpp
 * @brief #317 E3：自动附 skill 的几个场景（系统提示不换、计划被拒附 repair-plan、旧会话读回）。
 *
 * 崩溃卡片转发与 HUD 那两个入口在控制器里，用例在 `mw_check/modules/MwAgentCheck.cpp`；
 * 这里钉住不需要窗口的那几条。
 */

#include "Support.hpp"

#include "agent/AgentCompositeToolEngine.hpp"
#include "agent/AgentExecutionController.hpp"
#include "agent/AgentRepairState.hpp"
#include "agent/AgentSession.hpp"
#include "agent/AgentSkill.hpp"
#include "agent/AgentTool.hpp"
#include "agent/AgentWorkflow.hpp"
#include "agent/AgentWorkflowEngine.hpp"

#include "controllers/AgentControllerInternals.hpp"

#include <QJsonObject>
#include <QStringList>

namespace {

Agent::ToolCall toolCall(const QString &id, const QString &name,
                         const QJsonObject &arguments = {}) {
    Agent::ToolCall call;
    call.id = id;
    call.name = name;
    call.arguments = arguments;
    return call;
}

AgentToolResult okWithEvidence(const QString &evidenceId) {
    AgentToolResult result;
    result.status = AgentToolResult::Status::Ok;
    result.summary = QStringLiteral("ok");
    result.data = QJsonObject{
        {QStringLiteral("evidence"),
         QJsonArray{QJsonObject{{QStringLiteral("id"), evidenceId},
                                {QStringLiteral("kind"), QStringLiteral("tool")}}}}};
    return result;
}

/// 只认计划相关的两家引擎，其余工具一律回「未知」。
class MinimalEngine : public AgentToolEngine {
public:
    explicit MinimalEngine(AgentWorkflow *workflow) : m_workflowEngine(workflow) {}

    QJsonArray schemas() const override {
        QJsonArray out = m_workflowEngine.schemas();
        for (const AgentToolSpec &spec : AgentToolRegistry::builtins()) {
            if (spec.name != QStringLiteral("diagnostics.crashSnapshot")) continue;
            out.append(QJsonObject{
                {QStringLiteral("type"), QStringLiteral("function")},
                {QStringLiteral("function"),
                 QJsonObject{{QStringLiteral("name"), AgentToolRegistry::wireName(spec.name)},
                             {QStringLiteral("description"), spec.description},
                             {QStringLiteral("parameters"), spec.schema}}}});
        }
        return out;
    }
    AgentToolResult invoke(const Agent::ToolCall &call) override {
        const QString internal = AgentToolRegistry::internalName(call.name);
        if (internal == QStringLiteral("workflow.submitPlan") ||
            internal == QStringLiteral("workflow.finish") ||
            internal == QStringLiteral("workflow.amendPlan") ||
            internal == QStringLiteral("workflow.startNewIncident")) {
            return m_workflowEngine.invoke(call);
        }
        if (internal == QStringLiteral("diagnostics.crashSnapshot")) {
            return okWithEvidence(QStringLiteral("E1"));
        }
        return {};
    }
    AgentToolResult resolveApproval(const QString &, bool) override { return {}; }
    void cancelPending() override {}
    bool handles(const QString &internalName) const override {
        return AgentWorkflowEngine::isWorkflowTool(internalName) ||
               internalName == QStringLiteral("diagnostics.crashSnapshot");
    }

private:
    AgentWorkflowEngine m_workflowEngine;
};

}  // namespace

void runAgentSkillAttachTests() {
    // ---------------------------------------------------------------- 回合内发现崩溃：系统提示不变
    {
        AgentWorkflow workflow;
        workflow.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
        const QString promptBefore = workflow.skill().systemPrompt;
        const QString hashBefore = workflow.skill().promptHash;
        const QString sessionId = QStringLiteral("session-crash-attach");

        int notifications = 0;
        // 现场：崩溃报告里带异常。诊断工具自己回的数据由夹具给，这里只用 `source.reportId`。
        AgentToolResult crash = okWithEvidence(QStringLiteral("E1"));
        crash.data = QJsonObject{
            {QStringLiteral("crashDetected"), true},
            {QStringLiteral("instanceId"), QStringLiteral("inst-1")},
            {QStringLiteral("source"),
             QJsonObject{{QStringLiteral("kind"), QStringLiteral("crash-report")},
                         {QStringLiteral("reportId"), QStringLiteral("crash-1.txt")},
                         {QStringLiteral("modifiedAt"), QStringLiteral("2026-12-03T09:59:50Z")}}}};

        // 让执行控制器走一遍「工具结果里首次发现崩溃」：直接调它的 observe 不行（私有），
        // 所以走派发路径 —— 用一家只回这份结果的引擎替掉夹具。
        class CrashOnlyEngine : public AgentToolEngine {
        public:
            explicit CrashOnlyEngine(const AgentToolResult &result) : m_result(result) {}
            QJsonArray schemas() const override { return {}; }
            AgentToolResult invoke(const Agent::ToolCall &) override { return m_result; }
            AgentToolResult resolveApproval(const QString &, bool) override { return {}; }
            void cancelPending() override {}
            bool handles(const QString &internalName) const override {
                return internalName == QStringLiteral("diagnostics.crashSnapshot");
            }

        private:
            AgentToolResult m_result;
        };
        CrashOnlyEngine crashEngine(crash);
        AgentCompositeToolEngine crashComposite;
        crashComposite.addEngine(&crashEngine);
        crashComposite.setWorkflow(&workflow);
        AgentExecutionController crashController;
        crashController.setEngine(&crashComposite);
        crashController.setWorkflow(&workflow);
        crashController.setRepairState(
            sessionId,
            AgentRepairState::fresh(sessionId, QStringLiteral("inst-1"),
                                    QStringLiteral("general"),
                                    QString::fromLatin1(AgentRepairState::Reason::kNewSession)),
            [] { return QStringLiteral("fp-1"); });
        crashController.onCrashDetected = [&notifications](const QString &, bool isNew) {
            if (!isNew) ++notifications;
        };

        const AgentToolResult result =
            crashController.invoke(toolCall(QStringLiteral("c1"),
                                            QStringLiteral("diagnostics.crashSnapshot")));
        check(result.status == AgentToolResult::Status::Ok, "系统提示：发现崩溃那一发跑完",
              result.summary);
        check(!crashController.repairState().crashKey.isEmpty(),
              "系统提示：发现崩溃写了 crashKey",
              crashController.repairState().crashKey);
        check(result.attachedSkills.contains(QStringLiteral("Attached skill: crash-rescue")) &&
                  result.attachedSkills.contains(QStringLiteral("Attached skill: repair-plan")),
              "系统提示：发现崩溃那条工具结果带上两份手册",
              result.attachedSkills.left(80));
        check(workflow.skill().systemPrompt == promptBefore &&
                  workflow.skill().promptHash == hashBefore &&
                  workflow.skill().id == QStringLiteral("general"),
              "系统提示：回合内发现崩溃前后系统提示（含 hash）不变",
              workflow.skill().promptHash.left(12));
        check(notifications == 1, "系统提示：首次发现崩溃照旧出一次通知",
              QString::number(notifications));
    }

    // ---------------------------------------------------------------- 计划校验被拒：附 repair-plan
    {
        AgentWorkflow workflow;
        workflow.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
        MinimalEngine engine(&workflow);
        AgentCompositeToolEngine composite;
        composite.addEngine(&engine);
        composite.setWorkflow(&workflow);
        AgentExecutionController controller;
        controller.setEngine(&composite);
        controller.setWorkflow(&workflow);
        const QString sessionId = QStringLiteral("session-plan-reject");
        controller.setRepairState(
            sessionId,
            AgentRepairState::fresh(sessionId, QStringLiteral("inst-1"),
                                    QStringLiteral("general"),
                                    QString::fromLatin1(AgentRepairState::Reason::kNewSession)),
            [] { return QString(); });

        // 缺 goal：本地校验拒收（invalid_arguments），手册要跟着这一条走。
        const AgentToolResult rejected = controller.invoke(
            toolCall(QStringLiteral("p1"), QStringLiteral("workflow.submitPlan"),
                     QJsonObject{{QStringLiteral("steps"), QJsonArray{}}}));
        check(rejected.status == AgentToolResult::Status::Error &&
                  rejected.data.value(QStringLiteral("errorCode")).toString() ==
                      QLatin1String("invalid_arguments"),
              "计划拒绝：缺 goal 的计划被拒", rejected.summary);
        check(rejected.attachedSkills.contains(QStringLiteral("Attached skill: repair-plan")),
              "计划拒绝：那条工具结果带上 repair-plan",
              rejected.attachedSkills.left(80));
        check(controller.repairState().loadedSkills.contains(QStringLiteral("repair-plan")),
              "计划拒绝：repair-plan 记进 loadedSkills",
              controller.repairState().loadedSkills.join(QLatin1Char(',')));

        // 第二次再被拒：已经加载过，不再重复附。
        const AgentToolResult again = controller.invoke(
            toolCall(QStringLiteral("p2"), QStringLiteral("workflow.submitPlan"),
                     QJsonObject{{QStringLiteral("steps"), QJsonArray{}}}));
        check(again.status == AgentToolResult::Status::Error &&
                  again.attachedSkills.isEmpty(),
              "计划拒绝：同一个会话里手册只附一次",
              again.attachedSkills.left(40));
    }

    // ---------------------------------------------------------------- 旧会话：meta.skill 读到 general
    {
        AgentSession legacy;
        legacy.meta.skill = QStringLiteral("play");
        check(AgentControllerInternals::usableSkill(legacy.meta.skill).id == QStringLiteral("general"),
              "旧会话：meta.skill=play 读回 general", legacy.meta.skill);
        legacy.meta.skill = QStringLiteral("crash-rescue");
        check(AgentControllerInternals::usableSkill(legacy.meta.skill).id == QStringLiteral("general"),
              "旧会话：meta.skill=crash-rescue 读回 general", legacy.meta.skill);
        legacy.meta.skill = QStringLiteral("mods");
        check(AgentControllerInternals::usableSkill(legacy.meta.skill).id == QStringLiteral("general"),
              "旧会话：更早删掉的 meta.skill 也读回 general", legacy.meta.skill);

        // 落盘再读回来：字段本身保留原值，由 `usableSkill()` 落到 general，不做迁移写回。
        const QJsonObject json = legacy.meta.toJson();
        const AgentSessionMeta restored = AgentSessionMeta::fromJson(json);
        check(restored.skill == QStringLiteral("mods"),
              "旧会话：meta.skill 字段原样落盘（不强制改写）", restored.skill);
    }
}
