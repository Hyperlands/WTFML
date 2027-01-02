/**
 * @file AgentSkill.cpp
 * @brief 唯一的会话定义（#317 E3 去模式）：常驻 core.md + skill 索引，全部内置工具一个白名单。
 */

#include "AgentSkill.hpp"

#include "AgentPromptLibrary.hpp"
#include "AgentSettings.hpp"
#include "AgentTool.hpp"

#include <QCoreApplication>

namespace {

/// 白名单：`AgentToolRegistry` 里登记的全部内置工具（含 `play.*` 与 `skill.load`），加执行
/// 控制器自己的两个工具（追加预算 / 上报阻塞，它们没有进注册表）与 MCP 工具。
///
/// 按配置下发的例外按**当前设置**算：设置很少改，改了从下一条消息起生效，会话内多一次
/// 前缀缓存失效可接受（`docs/features/AGENT.md` #317）。设置没变时清单也不变：
/// - `command.diagnose` 只在「允许诊断命令」开着时下发；
/// - `game.*` 只在「游戏内提问」开着时下发（#204，默认开）。
QStringList allTools() {
    const bool diagnoseEnabled = AgentSettings::diagnoseCommandsEnabled();
    const bool gameEnabled = AgentSettings::gameAskEnabled();
    QStringList list;
    for (const AgentToolSpec &spec : AgentToolRegistry::builtins()) {
        if (spec.name == QStringLiteral("command.diagnose") && !diagnoseEnabled) continue;
        // `perf.jfr` 跑的是 jcmd / jfr：与诊断命令同一个开关。
        if (spec.name == QStringLiteral("perf.jfr") && !diagnoseEnabled) continue;
        if (spec.name.startsWith(QLatin1String("game.")) && !gameEnabled) continue;
        list.append(spec.name);
    }
    list.append(QStringLiteral("workflow.requestBudget"));
    list.append(QStringLiteral("workflow.reportBlocked"));
    list.append(QStringLiteral("mcp__*"));
    return list;
}

AgentSkill make(const QString &id, const QString &name, const QString &description,
                const QString &promptId, QStringList tools, bool readOnly, bool requiresPlan,
                int promptVersion = 1) {
    AgentSkill skill;
    skill.id = id;
    skill.name = name;
    skill.description = description;
    skill.promptId = promptId;
    skill.promptVersion = promptVersion;
    QString problem;
    const AgentPrompt prompt = AgentPromptLibrary::composeCore(&problem);
    skill.systemPrompt = prompt.text;
    skill.commonPromptLength = prompt.commonLength;
    skill.promptHash = prompt.hash;
    skill.promptProblem = problem;
    skill.allowedTools = tools;
    skill.readOnly = readOnly;
    skill.requiresPlan = requiresPlan;
    skill.maxSteps = 0;  // 不限制计划步数：修复类工具链要能一次列完几十个模组的动作
    skill.version = 1;
    return skill;
}

}  // namespace

QList<AgentSkill> AgentSkillRegistry::builtins() {
    QList<AgentSkill> list;
    // 唯一的会话定义。id 仍是 `general`：旧会话（`crash-rescue` / `play`）读回落这里，免迁移。
    list.append(make(
        QStringLiteral("general"), QCoreApplication::translate("AgentSkill", "智能体"),
        QCoreApplication::translate("AgentSkill", "主入口：全部内置工具，写操作按权限档审批，多步修复可先提交计划一次批准。"),
        QStringLiteral("core"), allTools(), false, false, 14));
    return list;
}

bool AgentSkillRegistry::contains(const QString &id) {
    for (const AgentSkill &skill : builtins()) {
        if (skill.id == id) return true;
    }
    return false;
}

AgentSkill AgentSkillRegistry::find(const QString &id) {
    for (const AgentSkill &skill : builtins()) {
        if (skill.id == id) return skill;
    }
    return {};
}
