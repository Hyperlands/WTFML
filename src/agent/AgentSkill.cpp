/**
 * @file AgentSkill.cpp
 * @brief 内置技能清单（编译进程序，不从远程下载）；提示词正文在 assets/agent/prompts。
 */

#include "AgentSkill.hpp"

#include "AgentPromptLibrary.hpp"
#include "AgentTool.hpp"

#include <QCoreApplication>

namespace {

/// 主入口（`general` 与 `crash-rescue`）的工具清单：`AgentToolRegistry` 里登记的全部内置工具
/// 减去 `play.*`，再加 MCP 工具（#209 决定 1）。
///
/// 从注册表现取而不是手写，是为了以后新加工具不会漏登记；`play.*` 只由 HUD 发起的启动游戏
/// 用。执行控制器自己的两个工具（追加预算 / 上报阻塞）没有进注册表，得在这里显式列上，
/// 否则下发时会被白名单过滤掉。`skill.load`（#317 E1，按需加载内置 skill）在注册表里，
/// 跟着全量进来。
QStringList mainTools() {
    static const QStringList tools = [] {
        QStringList list;
        for (const AgentToolSpec &spec : AgentToolRegistry::builtins()) {
            if (!spec.name.startsWith(QLatin1String("play."))) list.append(spec.name);
        }
        list.append(QStringLiteral("workflow.requestBudget"));
        list.append(QStringLiteral("workflow.reportBlocked"));
        list.append(QStringLiteral("mcp__*"));
        return list;
    }();
    return tools;
}

/// 启动游戏模式：白名单**恰好**是这 7 个工具（方案 §5.3、D13）。不锁实例，也没有任何
/// 按会话实例工作的 `fs.*` / `mods.*` 工具。
QStringList playTools() {
    return {QStringLiteral("play.instances"),
            QStringLiteral("play.launch"),
            QStringLiteral("play.gameVersions"),
            QStringLiteral("play.loaderVersions"),
            QStringLiteral("play.searchModpacks"),
            QStringLiteral("play.modpackVersions"),
            QStringLiteral("play.install")};
}

AgentSkill make(const QString &id, const QString &name, const QString &description,
                const QString &promptId, bool includeRepairProtocol, QStringList tools,
                bool readOnly, bool requiresPlan, const QStringList &requiredTools,
                const QString &completion, int promptVersion = 1) {
    AgentSkill skill;
    skill.id = id;
    skill.name = name;
    skill.description = description;
    skill.promptId = promptId;
    skill.promptVersion = promptVersion;
    QString problem;
    const AgentPrompt prompt =
        AgentPromptLibrary::compose(promptId, includeRepairProtocol, &problem);
    skill.systemPrompt = prompt.text;
    skill.commonPromptLength = prompt.commonLength;
    skill.promptHash = prompt.hash;
    skill.promptProblem = problem;
    skill.allowedTools = tools;
    skill.requiredTools = requiredTools;
    skill.readOnly = readOnly;
    skill.requiresPlan = requiresPlan;
    skill.completionCriteria = completion;
    skill.maxSteps = 0;  // 不限制计划步数：修复类模式要能一次列完几十个模组的动作
    skill.version = 1;
    return skill;
}

}  // namespace

QList<AgentSkill> AgentSkillRegistry::builtins() {
    QList<AgentSkill> list;

    // 主入口：除 `play.*` 外的全部内置工具，加 MCP 工具。计划可选，写操作靠审批规则管。
    list.append(make(
        QStringLiteral("general"), QCoreApplication::translate("AgentSkill", "自由对话"),
        QCoreApplication::translate("AgentSkill", "主入口：除启动游戏外的全部内置工具，写操作逐次确认，多步修复可先提交计划一次批准。"),
        QStringLiteral("general"), true, mainTools(), false, false, {}, {}, 10));

    // 崩溃急救：工具与 general 完全相同，只换提示词；检测到崩溃时自动进入（§2.3）。
    list.append(make(
        QStringLiteral("crash-rescue"), QCoreApplication::translate("AgentSkill", "崩溃急救"),
        QCoreApplication::translate("AgentSkill", "支持诊断、计划、逐步审批修复与验证，每步均可拒绝或回滚。"),
        QStringLiteral("crash_rescue"), true, mainTools(), false, false,
        {QStringLiteral("diagnostics.crash")},
        QStringLiteral("Plan approved; results for every step; at least one evidence item; verification step completed; report states rollback method and unresolved items."),  // i18n-ignore
        18));

    // 启动游戏：只由 HUD 发起，不进模式胶囊（方案 P4）。
    list.append(make(
        QStringLiteral("play"), QCoreApplication::translate("AgentSkill", "启动游戏"),
        QCoreApplication::translate("AgentSkill", "查找、安装并启动实例：已有实例直接启动，没有则逐步确认后安装。"),
        QStringLiteral("play"), false, playTools(), false, false, {},
        QStringLiteral("Requested instance launched, or an install approved once and queued for auto-launch."),  // i18n-ignore
        3));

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
