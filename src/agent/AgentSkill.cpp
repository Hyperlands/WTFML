/**
 * @file AgentSkill.cpp
 * @brief 内置技能清单（编译进程序，不从远程下载）；提示词正文在 assets/agent/prompts。
 */

#include "AgentSkill.hpp"

#include "AgentPromptLibrary.hpp"

#include <QCoreApplication>

namespace {

/// 只读诊断类工具：体检和崩溃急救共用的那一批。
QStringList readOnlyTools() {
    return {QStringLiteral("instance.list"),
            QStringLiteral("instance.context"),
            QStringLiteral("diagnostics.startup"),
            QStringLiteral("diagnostics.crash"),
            QStringLiteral("diagnostics.crashSnapshot"),
            QStringLiteral("logs.tail"),
            QStringLiteral("logs.search"),
            QStringLiteral("logs.readRange"),
            QStringLiteral("crash.list"),
            QStringLiteral("crash.readFull"),
            QStringLiteral("instance.integrity"),
            QStringLiteral("mods.list"),
            QStringLiteral("mods.analyzeCompatibility"),
            QStringLiteral("mods.verifyFiles"),
            QStringLiteral("mods.dependencyGraph"),
            QStringLiteral("mods.listIssues"),
            QStringLiteral("mods.listVersions"),
            QStringLiteral("settings.get"),
            QStringLiteral("java.list"),
            QStringLiteral("memory.suggest"),
            QStringLiteral("backup.list"),
            QStringLiteral("upgrade.inspect"),
            QStringLiteral("upgrade.openWizard"),
            QStringLiteral("loader.listVersions"),
            QStringLiteral("loader.inspect"),
            QStringLiteral("loader.install"),
            QStringLiteral("loader.attach"),
            QStringLiteral("loader.verify"),
            QStringLiteral("loader.rollback"),
            QStringLiteral("launcher.openPage"),
            QStringLiteral("fs.list"),
            QStringLiteral("fs.read"),
            QStringLiteral("artifact.read"),
            QStringLiteral("workflow.submitPlan"),
            QStringLiteral("workflow.finish"),
            QStringLiteral("repair.diff"),
            QStringLiteral("repair.status"),
            // 执行控制器自己的两个工具：每个模式都能用（申请追加预算 / 上报阻塞）。
            QStringLiteral("workflow.requestBudget"),
            QStringLiteral("workflow.reportBlocked")};
}

/// 自由对话：Stage 1B/2/2A/3 的工具都能用，Stage 5 的修复工具（事务、启动测试、二分、
/// 安装修复、核心修复）与计划工具不进来（S5.6）。MCP 工具按前缀放行。
QStringList generalTools() {
    return {QStringLiteral("fs.list"),
            QStringLiteral("fs.listNames"),
            QStringLiteral("fs.read"),
            QStringLiteral("fs.write"),
            QStringLiteral("artifact.read"),
            QStringLiteral("instance.list"),
            QStringLiteral("instance.context"),
            QStringLiteral("diagnostics.startup"),
            QStringLiteral("diagnostics.crash"),
            QStringLiteral("diagnostics.crashSnapshot"),
            QStringLiteral("logs.tail"),
            QStringLiteral("logs.search"),
            QStringLiteral("logs.readRange"),
            QStringLiteral("crash.list"),
            QStringLiteral("crash.readFull"),
            QStringLiteral("instance.integrity"),
            QStringLiteral("mods.list"),
            QStringLiteral("mods.analyzeCompatibility"),
            QStringLiteral("mods.verifyFiles"),
            QStringLiteral("settings.get"),
            QStringLiteral("settings.set"),
            QStringLiteral("mods.setEnabled"),
            QStringLiteral("java.list"),
            QStringLiteral("memory.suggest"),
            QStringLiteral("backup.list"),
            QStringLiteral("backup.create"),
            QStringLiteral("backup.restore"),
            QStringLiteral("upgrade.inspect"),
            QStringLiteral("upgrade.openWizard"),
            QStringLiteral("launcher.openPage"),
            QStringLiteral("web.fetch"),
            QStringLiteral("web.search"),
            QStringLiteral("workflow.requestBudget"),
            QStringLiteral("workflow.reportBlocked"),
            QStringLiteral("command.diagnose"),
            QStringLiteral("mcp__*")};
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

/// 写类工具：必须在已批准的计划里才放行。
QStringList repairTools() {
    return {QStringLiteral("settings.set"),
            QStringLiteral("fs.write"),
            QStringLiteral("mods.setEnabled"),
            QStringLiteral("backup.create"),
            QStringLiteral("backup.restore"),
            QStringLiteral("instance.testLaunch"),
            QStringLiteral("repair.begin"),
            QStringLiteral("repair.verify"),
            QStringLiteral("repair.finish"),
            QStringLiteral("mods.installFix"),
            QStringLiteral("instance.repairCore"),
            QStringLiteral("mods.bisect")};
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

    list.append(make(
        QStringLiteral("general"), QCoreApplication::translate("AgentSkill", "自由对话"),
        QCoreApplication::translate("AgentSkill", "对话及锁定实例内的受控文件与诊断工具，不含修复事务、测试启动与二分定位。"),
        QStringLiteral("general"), false, generalTools(), false, false, {}, {}, 5));

    list.append(make(
        QStringLiteral("inspection"), QCoreApplication::translate("AgentSkill", "实例诊断"),
        QCoreApplication::translate("AgentSkill", "只读检查：运行启动诊断、完整性校验与模组统计，列出问题及后续操作。"),
        QStringLiteral("inspection"), false, readOnlyTools(), true, false,
        {QStringLiteral("diagnostics.startup")},
        QStringLiteral("At least one evidence item; severity-ranked findings and next steps; strictly read-only."),  // i18n-ignore
        5));

    list.append(make(
        QStringLiteral("crash-rescue"), QCoreApplication::translate("AgentSkill", "崩溃急救"),
        QCoreApplication::translate("AgentSkill", "支持诊断、计划、逐步审批修复与验证，每步均可拒绝或回滚。"),
        QStringLiteral("crash_rescue"), true, QStringList(readOnlyTools() + repairTools()), false,
         true, {QStringLiteral("diagnostics.crash")},
         QStringLiteral("Plan approved; results for every step; at least one evidence item; verification step completed; report states rollback method and unresolved items."),  // i18n-ignore
         10));

    list.append(make(
        QStringLiteral("upgrade"), QCoreApplication::translate("AgentSkill", "版本升级 / 移植"),
        QCoreApplication::translate("AgentSkill", "只读检查升级目标，执行升级时打开升级向导。"),
        QStringLiteral("upgrade"), false,
        QStringList(readOnlyTools() + QStringList{QStringLiteral("backup.create")}), false, true,
        {QStringLiteral("upgrade.inspect")},
        QStringLiteral("Compatibility verdict and risks provided; execution handed off to native wizard; backed by evidence."),  // i18n-ignore
        5));

    list.append(make(
        QStringLiteral("mods"), QCoreApplication::translate("AgentSkill", "模组维护"),
        QCoreApplication::translate("AgentSkill", "查看模组清单、解析声明检测兼容与前置、启用/禁用或备份、按平台记录修复文件。"),
        QStringLiteral("mods"), true, QStringList(readOnlyTools() + repairTools()), false, true,
         {QStringLiteral("mods.list")},
         QStringLiteral("Mod inventory backed by evidence; outcomes for every change; uncertainties explicitly noted."),  // i18n-ignore
         9));

    // 启动游戏：只由 HUD 发起，不进模式胶囊（方案 P4）。
    list.append(make(
        QStringLiteral("play"), QCoreApplication::translate("AgentSkill", "启动游戏"),
        QCoreApplication::translate("AgentSkill", "查找、安装并启动实例：已有实例直接启动，没有则逐步确认后安装。"),
        QStringLiteral("play"), false, playTools(), false, false, {},
        QStringLiteral("Requested instance launched, or an install approved once and queued for auto-launch."),  // i18n-ignore
        2));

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

QStringList AgentSkillRegistry::orderedIds() {
    return {QStringLiteral("general"), QStringLiteral("inspection"),
            QStringLiteral("crash-rescue"), QStringLiteral("upgrade"), QStringLiteral("mods")};
}
