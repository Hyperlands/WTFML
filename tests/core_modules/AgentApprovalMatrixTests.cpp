/**
 * @file AgentApprovalMatrixTests.cpp
 * @brief #261 B1 + #279 C2-1：用决策矩阵钉死统一审批入口的行为。
 *
 * 决定 2 之后的三列：**计划内**（`planCovers` 为真，计划批准覆盖这一步）、**计划外**（逐次
 * 确认）、**Auto-safe 下计划外**（C2-2 收窄，本文件里仍是旧语义）。
 */

#include "Support.hpp"

#include "AgentLauncherTestHost.hpp"

#include "agent/AgentApprovalPolicy.hpp"
#include "agent/AgentAutoSafe.hpp"
#include "agent/AgentEgressPolicy.hpp"
#include "agent/AgentCompositeToolEngine.hpp"
#include "agent/AgentFileToolEngine.hpp"
#include "agent/AgentLauncherTools.hpp"
#include "agent/AgentSkill.hpp"
#include "agent/AgentWorkflow.hpp"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonObject>
#include <QStringList>
#include <QTemporaryDir>

namespace {

using AgentApprovalPolicy::Action;
using AgentApprovalPolicy::BlockKind;
using AgentApprovalPolicy::Context;
using AgentApprovalPolicy::Verdict;

Agent::ToolCall callFor(const QString &name, const QJsonObject &arguments = {}) {
    Agent::ToolCall call;
    call.id = QStringLiteral("approval-matrix");
    call.name = name;
    call.arguments = arguments;
    return call;
}

Context baseContext() {
    Context context;
    context.sessionId = QStringLiteral("session-1");
    context.instanceId = QStringLiteral("inst-1");
    context.modHostAvailable = true;
    context.diagnoseCommandsEnabled = true;
    return context;
}

Context generalContext() {
    Context context = baseContext();
    context.skill = AgentSkillRegistry::find(QStringLiteral("general"));
    context.checkWorkflowGate = true;
    return context;
}

Context playContext() {
    Context context = baseContext();
    context.skill = AgentSkillRegistry::find(QStringLiteral("play"));
    context.checkWorkflowGate = true;
    return context;
}

Context directContext() {
    Context context = baseContext();
    context.checkWorkflowGate = false;
    return context;
}

/// 计划内：计划已批准，而且这次调用就是当前这一步（工具名与整份参数都对得上）。
Context planContext() {
    Context context = baseContext();
    context.skill = AgentSkillRegistry::find(QStringLiteral("crash-rescue"));
    context.checkWorkflowGate = true;
    context.workflowActive = true;
    context.workflowStage = AgentWorkflowStage::Execute;
    context.planCovers = true;
    return context;
}

/// 计划外：修复模式里计划没批准、不是当前这一步，或参数对不上。
Context planOutsideContext() {
    Context context = planContext();
    context.planCovers = false;
    return context;
}

Context autoSafeContext(bool checkPreconditions = false) {
    Context context = planOutsideContext();
    context.workflowActive = false;
    context.autoSafeEnabled = true;
    context.autoSafeWorkspaceId = QStringLiteral("ws-1");
    context.checkPreconditions = checkPreconditions;
    return context;
}

void expectVerdict(const QString &label, const Agent::ToolCall &call, const Context &context,
                   Action action, BlockKind blockKind = BlockKind::None) {
    const Verdict verdict = AgentApprovalPolicy::decide(call, context);
    check(verdict.action == action && verdict.blockKind == blockKind, label,
          QStringLiteral("action=%1 block=%2 reason=%3")
              .arg(int(verdict.action))
              .arg(int(verdict.blockKind))
              .arg(verdict.reason));
}

void expectAllow(const QString &label, const Agent::ToolCall &call, const Context &context) {
    expectVerdict(label, call, context, Action::Allow);
}

void expectAsk(const QString &label, const Agent::ToolCall &call, const Context &context) {
    expectVerdict(label, call, context, Action::AskUser);
}

void expectBlock(const QString &label, const Agent::ToolCall &call, const Context &context,
                 BlockKind blockKind) {
    expectVerdict(label, call, context, Action::Block, blockKind);
}

}  // namespace

void runAgentApprovalMatrixTests() {
    // 本地只读：标准外发自动，严格外发逐次；无外发闸的只读工具严格模式也自动。
    const QStringList localReads{
        QStringLiteral("fs.list"), QStringLiteral("fs.read"), QStringLiteral("artifact.read"),
        QStringLiteral("instance.list"), QStringLiteral("instance.context"),
        QStringLiteral("diagnostics.startup"), QStringLiteral("diagnostics.crash"),
        QStringLiteral("diagnostics.crashSnapshot"), QStringLiteral("logs.tail"),
        QStringLiteral("logs.search"), QStringLiteral("logs.readRange"),
        QStringLiteral("crash.list"), QStringLiteral("crash.readFull"),
        QStringLiteral("instance.integrity"), QStringLiteral("mods.list"),
        QStringLiteral("mods.dependencyGraph"), QStringLiteral("mods.listIssues"),
        QStringLiteral("repair.diff"), QStringLiteral("settings.get"), QStringLiteral("java.list"),
        QStringLiteral("memory.suggest"), QStringLiteral("backup.list"),
        QStringLiteral("upgrade.inspect"), QStringLiteral("loader.listVersions"),
        QStringLiteral("loader.inspect"), QStringLiteral("loader.verify")};
    for (const QString &name : localReads) {
        Context context = directContext();
        context.hasEgressDecision = true;
        context.egressDecision = AgentEgressPolicy::Decision::Auto;
        expectAllow(QStringLiteral("审批矩阵：%1 标准外发自动").arg(name), callFor(name), context);
        context.strictEgress = true;
        context.egressDecision = AgentEgressPolicy::Decision::Confirm;
        expectAsk(QStringLiteral("审批矩阵：%1 严格外发逐次").arg(name), callFor(name), context);
        expectAllow(QStringLiteral("审批矩阵：%1 计划内只读自动").arg(name), callFor(name),
                    planContext());
    }

    const QStringList noEgressReads{QStringLiteral("repair.status"),
                                    QStringLiteral("launcher.openPage"),
                                    QStringLiteral("upgrade.openWizard"),
                                    QStringLiteral("workflow.finish"),
                                    QStringLiteral("workflow.requestBudget"),
                                    QStringLiteral("workflow.reportBlocked")};
    for (const QString &name : noEgressReads) {
        Context context = directContext();
        context.strictEgress = true;
        expectAllow(QStringLiteral("审批矩阵：%1 无外发闸严格模式自动").arg(name), callFor(name),
                    context);
    }

    const QStringList confirmedReads{QStringLiteral("fs.read"), QStringLiteral("fs.listNames"),
                                     QStringLiteral("instance.list"), QStringLiteral("crash.list"),
                                     QStringLiteral("mods.list")};
    for (const QString &name : confirmedReads) {
        Context context = directContext();
        context.hasEgressDecision = true;
        context.egressDecision = AgentEgressPolicy::Decision::Confirm;
        expectAsk(QStringLiteral("审批矩阵：%1 需外发确认").arg(name), callFor(name), context);
    }

    {
        Context context = generalContext();
        context.hasEgressDecision = true;
        context.egressDecision = AgentEgressPolicy::Decision::Block;
        context.egressReason = QStringLiteral("凭据或二进制");
        expectBlock("审批矩阵：凭据/二进制读取硬阻断",
                    callFor(QStringLiteral("fs.read"), {{QStringLiteral("path"), QStringLiteral(".env")}}),
                    context, BlockKind::Egress);
        expectBlock("审批矩阵：非白名单写路径硬阻断",
                    callFor(QStringLiteral("fs.write"),
                            {{QStringLiteral("path"), QStringLiteral("saves/level.dat")},
                             {QStringLiteral("workspaceId"), QStringLiteral("ws-1")}}),
                    context, BlockKind::Egress);
        // 计划闸不再拦人：计划外的写落到逐次确认，但外发硬阻断照旧先行。
        Context planOut = planOutsideContext();
        planOut.hasEgressDecision = true;
        planOut.egressDecision = AgentEgressPolicy::Decision::Block;
        expectBlock("审批矩阵：计划外写也躲不过外发硬阻断", callFor(QStringLiteral("fs.write")),
                    planOut, BlockKind::Egress);
    }

    // 写工具与 noop。
    const QJsonObject writeArgs{{QStringLiteral("path"), QStringLiteral("config/a.toml")},
                                {QStringLiteral("content"), QStringLiteral("{}")},
                                {QStringLiteral("workspaceId"), QStringLiteral("ws-1")}};
    const QJsonObject modArgs{{QStringLiteral("fileName"), QStringLiteral("a.jar")},
                              {QStringLiteral("enabled"), false},
                              {QStringLiteral("workspaceId"), QStringLiteral("ws-1")}};
    const QJsonObject settingsArgs{{QStringLiteral("key"), QStringLiteral("memory.xmx")},
                                   {QStringLiteral("value"), QStringLiteral("4096")}};
    /// 带工作区的设置写：Auto-safe 只放行落在本事务工作区里的那种。
    const QJsonObject workspaceSettingsArgs{
        {QStringLiteral("key"), QStringLiteral("memory.xmx")},
        {QStringLiteral("value"), QStringLiteral("4096")},
        {QStringLiteral("workspaceId"), QStringLiteral("ws-1")}};
    expectAsk("审批矩阵：general 配置写逐次", callFor(QStringLiteral("fs.write"), writeArgs),
              generalContext());
    {
        const Verdict verdict = AgentApprovalPolicy::decide(callFor(QStringLiteral("fs.write"), writeArgs),
                                                           planContext());
        check(verdict.action == Action::Allow && verdict.planApplied,
              "审批矩阵：计划内配置写由计划批准覆盖",
              QStringLiteral("action=%1 planApplied=%2").arg(int(verdict.action)).arg(verdict.planApplied));
    }
    expectAsk("审批矩阵：计划外配置写逐次", callFor(QStringLiteral("fs.write"), writeArgs),
              planOutsideContext());
    expectAllow("审批矩阵：Auto-safe 同工作区配置写自动",
                callFor(QStringLiteral("fs.write"), writeArgs), autoSafeContext());
    // 跨工作区的写不归 Auto-safe 管，回到逐次确认（不再硬拒）。
    expectAsk("审批矩阵：Auto-safe 异工作区配置写逐次",
              callFor(QStringLiteral("fs.write"),
                      {{QStringLiteral("path"), QStringLiteral("config/a.toml")},
                       {QStringLiteral("workspaceId"), QStringLiteral("ws-2")}}),
              autoSafeContext());
    {
        Context context = directContext();
        context.hasActiveTransaction = true;
        expectBlock("审批矩阵：活动事务缺 workspaceId 拒绝直写",
                    callFor(QStringLiteral("fs.write"),
                            {{QStringLiteral("path"), QStringLiteral("config/a.toml")}}),
                    context, BlockKind::Precondition);
    }

    expectAsk("审批矩阵：模组启停逐次", callFor(QStringLiteral("mods.setEnabled"), modArgs),
              generalContext());
    expectAllow("审批矩阵：Auto-safe 模组启停自动",
                callFor(QStringLiteral("mods.setEnabled"), modArgs), autoSafeContext());
    {
        Context noop = directContext();
        noop.operationNoop = true;
        expectAllow("审批矩阵：模组已是目标状态 noop 自动",
                    callFor(QStringLiteral("mods.setEnabled"), modArgs), noop);
        Context planOut = planOutsideContext();
        planOut.operationNoop = true;
        expectAllow("审批矩阵：计划外 noop 仍自动（不是一次写）",
                    callFor(QStringLiteral("mods.setEnabled"), modArgs), planOut);
    }

    const QJsonObject installFixArgs{{QStringLiteral("projectId"), QStringLiteral("proj-1")},
                                     {QStringLiteral("workspaceId"), QStringLiteral("ws-1")}};
    {
        Context context = directContext();
        context.hasActiveTransaction = true;
        expectAsk("审批矩阵：事务内模组修复逐次",
                  callFor(QStringLiteral("mods.installFix"), installFixArgs), context);
        expectAllow("审批矩阵：Auto-safe 模组修复自动",
                    callFor(QStringLiteral("mods.installFix"), installFixArgs), autoSafeContext());
        context.hasActiveTransaction = false;
        expectBlock("审批矩阵：无事务模组修复前置拒绝",
                    callFor(QStringLiteral("mods.installFix"), installFixArgs), context,
                    BlockKind::Precondition);
    }

    expectAsk("审批矩阵：普通设置写逐次", callFor(QStringLiteral("settings.set"), settingsArgs),
              generalContext());
    expectAllow("审批矩阵：Auto-safe 带工作区的设置写自动",
                callFor(QStringLiteral("settings.set"), workspaceSettingsArgs), autoSafeContext());
    // 不带工作区的设置写改的是原实例，不归 Auto-safe 管。
    expectAsk("审批矩阵：Auto-safe 直写设置逐次",
              callFor(QStringLiteral("settings.set"), settingsArgs), autoSafeContext());
    expectAsk("审批矩阵：Auto-safe 下 Java 路径仍逐次",
              callFor(QStringLiteral("settings.set"),
                      {{QStringLiteral("key"), QStringLiteral("java.path")},
                       {QStringLiteral("value"), QStringLiteral("java.exe")}}),
              autoSafeContext());
    expectAsk("审批矩阵：Auto-safe 下 extraJvm 仍逐次",
              callFor(QStringLiteral("settings.set"),
                      {{QStringLiteral("key"), QStringLiteral("args.extraJvm")},
                       {QStringLiteral("value"), QStringLiteral("-Xmx1G")}}),
              autoSafeContext());
    {
        Context context = directContext();
        context.hasActiveTransaction = true;
        expectBlock("审批矩阵：活动事务缺 workspaceId 拒绝直写设置",
                    callFor(QStringLiteral("settings.set"), settingsArgs), context,
                    BlockKind::Precondition);
    }

    expectAsk("审批矩阵：创建备份逐次", callFor(QStringLiteral("backup.create")), generalContext());
    expectAllow("审批矩阵：Auto-safe 创建备份自动", callFor(QStringLiteral("backup.create")),
                autoSafeContext());
    expectAsk("审批矩阵：恢复备份逐次", callFor(QStringLiteral("backup.restore")), directContext());
    expectAsk("审批矩阵：Auto-safe 下恢复备份仍逐次",
              callFor(QStringLiteral("backup.restore")), autoSafeContext());
    expectAsk("审批矩阵：核心文件修复逐次", callFor(QStringLiteral("instance.repairCore")),
              directContext());
    expectAsk("审批矩阵：Auto-safe 下核心文件修复仍逐次",
              callFor(QStringLiteral("instance.repairCore")), autoSafeContext());

    expectAsk("审批矩阵：加载器安装逐次", callFor(QStringLiteral("loader.install")), directContext());
    expectAsk("审批矩阵：Auto-safe 下加载器安装仍逐次",
              callFor(QStringLiteral("loader.install")), autoSafeContext());
    expectAsk("审批矩阵：Auto-safe 下加载器挂载仍逐次",
              callFor(QStringLiteral("loader.attach")), autoSafeContext());
    expectAsk("审批矩阵：Auto-safe 下加载器回滚仍逐次",
              callFor(QStringLiteral("loader.rollback")), autoSafeContext());
    {
        Context noop = directContext();
        noop.operationNoop = true;
        expectAllow("审批矩阵：加载器已挂载 noop 自动",
                    callFor(QStringLiteral("loader.attach")), noop);
    }

    expectAsk("审批矩阵：开始事务逐次", callFor(QStringLiteral("repair.begin")), directContext());
    expectAllow("审批矩阵：Auto-safe 开始事务自动", callFor(QStringLiteral("repair.begin")),
                autoSafeContext());
    expectAllow("审批矩阵：事务验证直接执行", callFor(QStringLiteral("repair.verify")),
                directContext());
    expectAllow("审批矩阵：Auto-safe 验证照旧直接执行", callFor(QStringLiteral("repair.verify")),
                autoSafeContext());
    expectAsk("审批矩阵：提交事务逐次",
              callFor(QStringLiteral("repair.finish"), {{QStringLiteral("action"), QStringLiteral("commit")}}),
              directContext());
    expectAllow("审批矩阵：回滚事务直接执行",
                callFor(QStringLiteral("repair.finish"), {{QStringLiteral("action"), QStringLiteral("rollback")}}),
                directContext());
    // Q4：提交不在 Auto-safe 的放行范围里，没有计划覆盖时仍要确认一次。
    expectAsk("审批矩阵：Auto-safe 提交事务仍逐次",
              callFor(QStringLiteral("repair.finish"), {{QStringLiteral("action"), QStringLiteral("commit")}}),
              autoSafeContext());
    expectAllow("审批矩阵：Auto-safe 回滚事务仍自动",
                callFor(QStringLiteral("repair.finish"), {{QStringLiteral("action"), QStringLiteral("rollback")}}),
                autoSafeContext());
    expectAsk("审批矩阵：测试启动逐次", callFor(QStringLiteral("instance.testLaunch")),
              directContext());
    {
        // 工作区里的启动验证自动，并记启动次数；目标是原实例的不归 Auto-safe 管。
        const QStringList launches{QStringLiteral("instance.testLaunch"), QStringLiteral("mods.bisect")};
        for (const QString &tool : launches) {
            const Agent::ToolCall call = callFor(tool, {{QStringLiteral("workspaceId"),
                                                        QStringLiteral("ws-1")}});
            const Verdict verdict = AgentApprovalPolicy::decide(call, autoSafeContext());
            check(verdict.action == Action::Allow && verdict.autoSafeApplied &&
                      verdict.autoSafeLaunches > 0,
                  QStringLiteral("审批矩阵：Auto-safe %1 在事务工作区里自动并记启动次数").arg(tool),
                  QStringLiteral("action=%1 applied=%2 launches=%3")
                      .arg(int(verdict.action))
                      .arg(verdict.autoSafeApplied)
                      .arg(verdict.autoSafeLaunches));
            expectAsk(QStringLiteral("审批矩阵：Auto-safe %1 打原实例逐次").arg(tool),
                      callFor(tool), autoSafeContext());
        }
    }
    {
        Context context = directContext();
        context.hasActiveTransaction = true;
        expectAsk("审批矩阵：事务内二分逐次", callFor(QStringLiteral("mods.bisect")), context);
        context.hasActiveTransaction = false;
        expectBlock("审批矩阵：无事务二分前置拒绝", callFor(QStringLiteral("mods.bisect")), context,
                    BlockKind::Precondition);
    }

    // 计划外写工具统一走工作流闸；repair.finish 的收尾豁免单独验证。
    // 计划外的写工具逐次确认（计划闸不再拦人）；repair.finish 的收尾豁免单独验证。
    struct PlanOutsideCase {
        QString tool;
        QJsonObject arguments;
        Action action;
        BlockKind block;
    };
    const QList<PlanOutsideCase> planWrites{
        {QStringLiteral("fs.write"), writeArgs, Action::AskUser, BlockKind::None},
        {QStringLiteral("mods.setEnabled"), modArgs, Action::AskUser, BlockKind::None},
        // 模组修复与二分只写事务工作区：没有活动事务时前置拒绝。
        {QStringLiteral("mods.installFix"), installFixArgs, Action::Block, BlockKind::Precondition},
        {QStringLiteral("settings.set"), settingsArgs, Action::AskUser, BlockKind::None},
        {QStringLiteral("backup.create"), {}, Action::AskUser, BlockKind::None},
        {QStringLiteral("backup.restore"), {}, Action::AskUser, BlockKind::None},
        {QStringLiteral("instance.repairCore"), {}, Action::AskUser, BlockKind::None},
        {QStringLiteral("loader.install"), {}, Action::AskUser, BlockKind::None},
        {QStringLiteral("loader.attach"), {}, Action::AskUser, BlockKind::None},
        {QStringLiteral("loader.rollback"), {}, Action::AskUser, BlockKind::None},
        {QStringLiteral("repair.begin"), {}, Action::AskUser, BlockKind::None},
        {QStringLiteral("repair.verify"), {}, Action::Allow, BlockKind::None},
        {QStringLiteral("instance.testLaunch"), {}, Action::AskUser, BlockKind::None},
        {QStringLiteral("mods.bisect"), installFixArgs, Action::Block, BlockKind::Precondition},
    };
    for (const PlanOutsideCase &item : planWrites) {
        expectVerdict(QStringLiteral("审批矩阵：计划外 %1").arg(item.tool),
                      callFor(item.tool, item.arguments), planOutsideContext(), item.action,
                      item.block);
    }
    expectAsk("审批矩阵：Auto-safe 下不带工作区的模组启停逐次",
              callFor(QStringLiteral("mods.setEnabled"),
                      {{QStringLiteral("fileName"), QStringLiteral("a.jar")},
                       {QStringLiteral("enabled"), false}}),
              autoSafeContext());
    {
        Context context = directContext();
        context.hasActiveTransaction = true;
        expectBlock("审批矩阵：活动事务拒绝恢复备份", callFor(QStringLiteral("backup.restore")),
                    context, BlockKind::Precondition);
        expectBlock("审批矩阵：活动事务拒绝核心文件修复",
                    callFor(QStringLiteral("instance.repairCore")), context,
                    BlockKind::Precondition);
        Context noop = autoSafeContext();
        noop.operationNoop = true;
        expectAllow("审批矩阵：Auto-safe 下加载器 noop 仍自动",
                    callFor(QStringLiteral("loader.attach")), noop);
    }

    // 模组平台查询：只 analyze/verify 共享会话内批准，list/resolve 仍逐次。
    expectAllow("审批矩阵：模组离线分析自动",
                callFor(QStringLiteral("mods.analyzeCompatibility"), {{QStringLiteral("offline"), true}}),
                directContext());
    expectAsk("审批矩阵：模组平台分析首次逐次",
              callFor(QStringLiteral("mods.analyzeCompatibility"), {{QStringLiteral("offline"), false}}),
              directContext());
    {
        Context context = directContext();
        context.modPlatformSessionApproved = true;
        expectAllow("审批矩阵：同会话同实例平台分析自动",
                    callFor(QStringLiteral("mods.analyzeCompatibility"), {{QStringLiteral("offline"), false}}),
                    context);
        expectAsk("审批矩阵：listVersions 不消费平台批准",
                  callFor(QStringLiteral("mods.listVersions")), context);
        expectAsk("审批矩阵：resolveProject 不消费平台批准",
                  callFor(QStringLiteral("mods.resolveProject")), context);
        context.strictEgress = true;
        expectAsk("审批矩阵：严格外发忽略平台批准",
                  callFor(QStringLiteral("mods.analyzeCompatibility"), {{QStringLiteral("offline"), false}}),
                  context);
    }
    expectAllow("审批矩阵：本地模组校验自动",
                callFor(QStringLiteral("mods.verifyFiles"), {{QStringLiteral("platform"), false}}),
                directContext());
    expectAsk("审批矩阵：平台模组校验逐次",
              callFor(QStringLiteral("mods.verifyFiles"), {{QStringLiteral("platform"), true}}),
              directContext());

    // 联网、诊断命令、MCP 与 play。
    expectAsk("审批矩阵：联网抓取逐次", callFor(QStringLiteral("web.fetch")), generalContext());
    {
        const Verdict verdict = AgentApprovalPolicy::decide(callFor(QStringLiteral("web.fetch")),
                                                            generalContext());
        check(verdict.sessionAllowAvailable, "审批矩阵：联网卡提供本会话放行");
        Context strict = generalContext();
        strict.strictEgress = true;
        const Verdict strictVerdict = AgentApprovalPolicy::decide(callFor(QStringLiteral("web.fetch")),
                                                                  strict);
        check(!strictVerdict.sessionAllowAvailable, "审批矩阵：严格外发隐藏本会话放行");
        Context allowed = directContext();
        allowed.webHostSessionAllowed = true;
        expectAllow("审批矩阵：同会话同 host 联网自动", callFor(QStringLiteral("web.fetch")),
                    allowed);
        allowed.strictEgress = true;
        expectAsk("审批矩阵：严格外发不消费会话放行", callFor(QStringLiteral("web.fetch")),
                  allowed);
    }
    // 崩溃急救的工具集与主入口相同：联网、诊断命令、MCP 在主入口里怎么确认，急救里也一样。
    expectAsk("审批矩阵：崩溃急救里联网照样逐次", callFor(QStringLiteral("web.fetch")),
              planContext());
    {
        Context context = generalContext();
        context.diagnoseCommandsEnabled = false;
        expectBlock("审批矩阵：诊断命令关闭前置拒绝", callFor(QStringLiteral("command.diagnose")),
                    context, BlockKind::Precondition);
        context.diagnoseCommandsEnabled = true;
        expectAsk("审批矩阵：诊断命令开启后逐次", callFor(QStringLiteral("command.diagnose")),
                  context);
    }
    expectAsk("审批矩阵：崩溃急救里诊断命令照样逐次",
              callFor(QStringLiteral("command.diagnose")), planContext());
    expectAsk("审批矩阵：MCP 工具逐次", callFor(QStringLiteral("mcp__demo__read")), directContext());
    expectAsk("审批矩阵：崩溃急救里 MCP 也逐次",
              callFor(QStringLiteral("mcp__demo__read")), planContext());
    {
        const Verdict verdict = AgentApprovalPolicy::decide(callFor(QStringLiteral("mcp__demo__read")),
                                                            directContext());
        check(verdict.batchForbidden, "审批矩阵：MCP 不可批量放行");
    }
    const QStringList playTools{QStringLiteral("play.instances"), QStringLiteral("play.launch"),
                                QStringLiteral("play.gameVersions"), QStringLiteral("play.loaderVersions"),
                                QStringLiteral("play.searchModpacks"),
                                QStringLiteral("play.modpackVersions")};
    // play 技能下才自动放行 `play.*`（Q11）：主入口就算下发了也不给。
    for (const QString &name : playTools) {
        expectAllow(QStringLiteral("审批矩阵：play 技能下 %1 自动").arg(name), callFor(name),
                    playContext());
    }
    {
        // 白名单放开也不给：第 5 段只认 play 技能。
        Context general = generalContext();
        general.skill.allowedTools.append(QStringLiteral("play.launch"));
        expectAsk("审批矩阵：general 下 play.launch 不自动", callFor(QStringLiteral("play.launch")),
                  general);
        Context noSkill = directContext();
        expectAsk("审批矩阵：没有技能上下文时 play.launch 不自动",
                  callFor(QStringLiteral("play.launch")), noSkill);
    }
    expectAsk("审批矩阵：play.install 异步校验后逐次", callFor(QStringLiteral("play.install")),
              playContext());
    // D2：往锁定实例里装资源，计划内、会话允许、Auto-safe 下都是逐次确认。
    {
        const Agent::ToolCall installCall =
            callFor(QStringLiteral("resources.install"),
                    {{QStringLiteral("kind"), QStringLiteral("mod")},
                     {QStringLiteral("projectId"), QStringLiteral("sodium")}});
        expectAsk("审批矩阵：resources.install 计划内仍逐次", installCall, planContext());
        expectAsk("审批矩阵：resources.install Auto-safe 下仍逐次", installCall,
                  autoSafeContext());
        expectAsk("审批矩阵：resources.install 主入口逐次", installCall, generalContext());
        const Verdict verdict = AgentApprovalPolicy::decide(installCall, planContext());
        check(verdict.batchForbidden &&
                  AgentApprovalPolicy::infoFor(verdict.tier).key ==
                      QStringLiteral("resource_install") &&
                  !verdict.sessionAllowAvailable,
              "审批矩阵：resources.install 单列资源安装档、不可批量、无会话放行");
        expectAsk("审批矩阵：resources.search 首次平台查询逐次",
                  callFor(QStringLiteral("resources.search"),
                          {{QStringLiteral("kind"), QStringLiteral("mod")},
                           {QStringLiteral("query"), QStringLiteral("sodium")}}),
                  generalContext());
        Context approved = generalContext();
        approved.modPlatformSessionApproved = true;
        expectAllow("审批矩阵：resources.search 同会话同实例不再询问",
                    callFor(QStringLiteral("resources.search"),
                            {{QStringLiteral("kind"), QStringLiteral("mod")},
                             {QStringLiteral("query"), QStringLiteral("sodium")}}),
                    approved);
        approved.strictEgress = true;
        expectAsk("审批矩阵：严格外发忽略 resources.search 的会话放行",
                  callFor(QStringLiteral("resources.search"),
                          {{QStringLiteral("kind"), QStringLiteral("mod")},
                           {QStringLiteral("query"), QStringLiteral("sodium")}}),
                  approved);
    }
    {
        Context context = playContext();
        context.strictEgress = true;
        context.hasEgressDecision = true;
        context.egressDecision = AgentEgressPolicy::Decision::Confirm;
        expectAllow("审批矩阵：play.instances 严格外发仍自动",
                    callFor(QStringLiteral("play.instances")), context);
    }

    // 计划工具与工作流失败收尾。计划不再是写操作的前提，主入口里提交计划按逐次确认走。
    expectAsk("审批矩阵：主入口提交计划逐次确认",
              callFor(QStringLiteral("workflow.submitPlan")), generalContext());
    expectAsk("审批矩阵：新计划逐次", callFor(QStringLiteral("workflow.submitPlan")), directContext());
    {
        Context reused = directContext();
        reused.planReused = true;
        expectAllow("审批矩阵：重复已批准计划复用", callFor(QStringLiteral("workflow.submitPlan")),
                    reused);
        Context failed = planOutsideContext();
        failed.workflowStage = AgentWorkflowStage::Failed;
        // #304：改计划与交计划同一道（新步骤要再点一次头），但不受“已失败”挡住。
        expectAsk("审批矩阵：改计划也要逐次确认",
                  callFor(QStringLiteral("workflow.amendPlan"),
                          {{QStringLiteral("planSteps"), QJsonArray{}}}),
                  generalContext());
        expectAsk("审批矩阵：失败之后仍能改计划（改完再点一次头）",
                  callFor(QStringLiteral("workflow.amendPlan"),
                          {{QStringLiteral("planSteps"), QJsonArray{}}}),
                  failed);
        expectAllow("审批矩阵：失败后仍可回滚事务",
                    callFor(QStringLiteral("repair.finish"),
                            {{QStringLiteral("action"), QStringLiteral("rollback")}}),
                    failed);
        expectAllow("审批矩阵：失败后仍可提交报告", callFor(QStringLiteral("workflow.finish")),
                    failed);
    }

    // ---------------------------------------------------------------- 事务前置 × Auto-safe
    {
        Context context = autoSafeContext(true);
        expectBlock("审批矩阵：Auto-safe 无事务拒绝模组二分",
                    callFor(QStringLiteral("mods.bisect")), context, BlockKind::Precondition);
        expectBlock("审批矩阵：Auto-safe 无事务拒绝模组修复",
                    callFor(QStringLiteral("mods.installFix"), installFixArgs), context,
                    BlockKind::Precondition);
        expectAllow("审批矩阵：Auto-safe 带工作区的设置写不受前置影响",
                    callFor(QStringLiteral("settings.set"), workspaceSettingsArgs), context);
        expectAsk("审批矩阵：Auto-safe 普通设置写带前置仍逐次",
                  callFor(QStringLiteral("settings.set"), settingsArgs), context);
        context.hasActiveTransaction = true;
        expectBlock("审批矩阵：Auto-safe 事务内直写设置拒绝",
                    callFor(QStringLiteral("settings.set"), settingsArgs), context,
                    BlockKind::Precondition);
        expectAllow("审批矩阵：Auto-safe 事务内模组修复自动",
                    callFor(QStringLiteral("mods.installFix"), installFixArgs), context);
        // 跨工作区的写不再硬拒，回到逐次确认（前置过了之后）。
        expectAsk("审批矩阵：Auto-safe 异工作区模组修复逐次",
                  callFor(QStringLiteral("mods.installFix"),
                          {{QStringLiteral("projectId"), QStringLiteral("proj-1")},
                           {QStringLiteral("workspaceId"), QStringLiteral("ws-2")}}),
                  context);
    }
    {
        Context context = autoSafeContext();
        context.autoSafeWorkspaceId.clear();
        expectAsk("审批矩阵：Auto-safe 缺事务工作区时写回到逐次确认",
                  callFor(QStringLiteral("fs.write"), writeArgs), context);
    }
    expectAsk("审批矩阵：Auto-safe 下写存档仍逐次（Q12）",
              callFor(QStringLiteral("fs.write"),
                      {{QStringLiteral("path"), QStringLiteral("saves/level.dat")},
                       {QStringLiteral("workspaceId"), QStringLiteral("ws-1")}}),
              autoSafeContext());
    expectBlock("审批矩阵：Auto-safe 拒绝带 .. 的写路径",
                callFor(QStringLiteral("fs.write"),
                        {{QStringLiteral("path"), QStringLiteral("config/../a.toml")},
                         {QStringLiteral("workspaceId"), QStringLiteral("ws-1")}}),
                autoSafeContext(), BlockKind::AutoSafeDeny);

    // 未注册工具先走白名单，白名单放行之后才按未知工具拒绝。
    expectBlock("审批矩阵：未注册工具直调按未知拒绝", callFor(QStringLiteral("custom.tool")),
                directContext(), BlockKind::Precondition);
    expectBlock("审批矩阵：未注册工具被 general 白名单拒绝",
                callFor(QStringLiteral("custom.tool")), generalContext(),
                BlockKind::WorkflowGate);
    expectBlock("审批矩阵：未注册工具被计划白名单拒绝",
                callFor(QStringLiteral("custom.tool")),
                planContext(), BlockKind::WorkflowGate);
    {
        Context context = generalContext();
        context.skill.allowedTools.append(QStringLiteral("custom.tool"));
        expectBlock("审批矩阵：白名单里的未注册工具仍按未知拒绝",
                    callFor(QStringLiteral("custom.tool")), context, BlockKind::Precondition);
    }

    // 已批准计划：不是当前这一步、或参数对不上，都按计划外逐次确认。
    expectAsk("审批矩阵：已批准计划里不是当前这一步的写逐次",
              callFor(QStringLiteral("fs.write"), writeArgs), planOutsideContext());
    {
        expectAsk("审批矩阵：计划执行完之后再写逐次",
                  callFor(QStringLiteral("fs.write"), writeArgs), planOutsideContext());
        // 生产里已经没有只读技能；直接构造一个只读技能，钉住策略里那条只读拦写分支。
        Context readOnly = planContext();
        readOnly.skill = AgentSkillRegistry::find(QStringLiteral("crash-rescue"));
        readOnly.skill.readOnly = true;
        expectBlock("审批矩阵：只读模式工作流拒绝写",
                    callFor(QStringLiteral("fs.write"), writeArgs), readOnly,
                    BlockKind::WorkflowGate);
        Context failedStage = planOutsideContext();
        failedStage.workflowStage = AgentWorkflowStage::Failed;
        expectAsk("审批矩阵：失败后提交事务仍逐次",
                  callFor(QStringLiteral("repair.finish"),
                          {{QStringLiteral("action"), QStringLiteral("commit")}}),
                  failedStage);
        expectAllow("审批矩阵：计划外回滚收尾豁免",
                    callFor(QStringLiteral("repair.finish"),
                            {{QStringLiteral("action"), QStringLiteral("rollback")}}),
                    planOutsideContext());
    }

    // 平台查询、联网、play 模式，以及 Auto-safe 覆盖不到的类型。
    {
        Context context = directContext();
        context.modPlatformSessionApproved = true;
        expectAllow("审批矩阵：平台模组校验消费平台批准",
                    callFor(QStringLiteral("mods.verifyFiles"),
                            {{QStringLiteral("platform"), true}}),
                    context);
    }
    expectAsk("审批矩阵：resolveCompatibleSet 逐次",
              callFor(QStringLiteral("mods.resolveCompatibleSet")), directContext());
    expectAsk("审批矩阵：崩溃急救里 resolveCompatibleSet 也逐次",
              callFor(QStringLiteral("mods.resolveCompatibleSet")), planContext());
    expectAsk("审批矩阵：联网搜索逐次", callFor(QStringLiteral("web.search")),
              directContext());
    {
        Context play = baseContext();
        play.skill = AgentSkillRegistry::find(QStringLiteral("play"));
        play.checkWorkflowGate = true;
        expectBlock("审批矩阵：play 模式拒绝文件读取", callFor(QStringLiteral("fs.read")), play,
                    BlockKind::WorkflowGate);
        expectAllow("审批矩阵：play 模式启动已有实例自动",
                    callFor(QStringLiteral("play.launch")), play);
    }
    {
        // 这里只验 Auto-safe 不覆盖这两类，白名单闸不参与（否则先被技能闸拦）。
        Context context = autoSafeContext();
        context.checkWorkflowGate = false;
        expectAsk("审批矩阵：Auto-safe 下诊断命令仍逐次",
                  callFor(QStringLiteral("command.diagnose")), context);
        expectAsk("审批矩阵：Auto-safe 下 MCP 仍逐次",
                  callFor(QStringLiteral("mcp__demo__read")), context);
    }

    // ---------------------------------------------------------------- 真实子引擎冒烟
    {
        QTemporaryDir sandbox;
        const QString root = sandbox.path() + QStringLiteral("/instance");
        QDir().mkpath(root + QStringLiteral("/config"));
        QFile configFile(root + QStringLiteral("/config/a.toml"));
        check(configFile.open(QIODevice::WriteOnly), "审批矩阵：造一个配置文件");
        configFile.write("maxMemory = 4096\n");
        configFile.close();

        AgentArtifactStore artifacts(sandbox.path() + QStringLiteral("/artifacts"));
        AgentFileTools files(true);
        AgentToolContext fileContext;
        fileContext.sessionId = QStringLiteral("session-1");
        fileContext.instanceId = QStringLiteral("inst-1");
        fileContext.rootPath = root;
        AgentFileToolEngine fileEngine(&files, &artifacts,
                                       [fileContext](QString *) { return fileContext; });
        fileEngine.setStrictEgress(true);
        AgentCompositeToolEngine fileComposite;
        fileComposite.addEngine(&fileEngine);

        const AgentToolResult read = fileComposite.invoke(
            callFor(QStringLiteral("fs.read"),
                    {{QStringLiteral("path"), QStringLiteral("config/a.toml")}}));
        check(read.status == AgentToolResult::Status::ApprovalRequired &&
                  !read.approval.value(QStringLiteral("approvalId")).toString().isEmpty(),
              "审批矩阵：严格外发下真实文件引擎读文件出确认卡", read.summary);
        fileComposite.cancelPending();

        // 计划外写：不再被闸拦下，落到逐次确认（真实文件引擎自己也要求审批）。
        AgentWorkflow workflow;
        workflow.setSkill(AgentSkillRegistry::find(QStringLiteral("crash-rescue")));
        AgentCompositeToolEngine planComposite;
        planComposite.addEngine(&fileEngine);
        planComposite.setWorkflow(&workflow);
        const AgentToolResult planOut = planComposite.invoke(
            callFor(QStringLiteral("fs.write"),
                    {{QStringLiteral("path"), QStringLiteral("config/a.toml")},
                     {QStringLiteral("content"), QStringLiteral("x")},
                     {QStringLiteral("workspaceId"), QStringLiteral("ws-1")}}));
        check(planOut.status != AgentToolResult::Status::Ok &&
                  !planOut.data.contains(QStringLiteral("autoSafeDenied")),
              "审批矩阵：计划外写在真实文件引擎上不会被自动放行", planOut.summary);
        planComposite.cancelPending();

        // 计划内的写：计划批准覆盖这一步，复合层替用户点「允许」，真的写进实例。
        AgentWorkflow planned;
        planned.setSkill(AgentSkillRegistry::find(QStringLiteral("crash-rescue")));
        AgentLauncherTestHost host;
        AgentToolContext launcherContext;
        launcherContext.sessionId = QStringLiteral("session-1");
        launcherContext.instanceId = QStringLiteral("inst-1");
        AgentLauncherTools launcher(&host,
                                    [launcherContext](QString *) { return launcherContext; });
        AgentPlanStep setStep;
        setStep.tool = QStringLiteral("settings.set");
        setStep.arguments = QJsonObject{{QStringLiteral("key"), QStringLiteral("memory.xmx")},
                                        {QStringLiteral("value"), QStringLiteral("3072")}};
        AgentPlanStep verifyStep;
        verifyStep.tool = QStringLiteral("logs.search");
        verifyStep.arguments = QJsonObject{{QStringLiteral("query"), QStringLiteral("ERROR")}};
        verifyStep.verify = true;
        QString planProblem;
        check(planned.submitPlan(QStringLiteral("调内存"), {setStep, verifyStep}, &planProblem),
              "审批矩阵：计划内写入的计划可提交", planProblem);
        planned.approvePlan(true);
        AgentCompositeToolEngine plannedComposite;
        plannedComposite.addEngine(&launcher);
        plannedComposite.setWorkflow(&planned);
        const AgentToolResult covered =
            plannedComposite.invoke(callFor(QStringLiteral("settings.set"), setStep.arguments));
        check(covered.status == AgentToolResult::Status::Ok &&
                  host.lastSettingKey == QStringLiteral("memory.xmx") &&
                  planned.nextStepIndex() == 1,
              "审批矩阵：计划内的写不弹卡、直接执行并推进步号", covered.summary);
        const AgentToolResult outside = plannedComposite.invoke(
            callFor(QStringLiteral("settings.set"),
                    {{QStringLiteral("key"), QStringLiteral("memory.xmx")},
                     {QStringLiteral("value"), QStringLiteral("4096")}}));
        check(outside.status == AgentToolResult::Status::ApprovalRequired &&
                  planned.nextStepIndex() == 1,
              "审批矩阵：同名不同参的写要逐次确认，也不推进步号", outside.summary);
        plannedComposite.cancelPending();

        // Auto-safe 开：真实启动器引擎对 java.path 也要逐次确认，而且没有真的改设置。
        AgentAutoSafe::Authorizer authorizer;
        authorizer.enable(QStringLiteral("inst-1"), QStringLiteral("session-1"),
                          QDateTime::currentDateTimeUtc());
        authorizer.bindTransaction(QStringLiteral("tx-1"), QStringLiteral("ws-1"));
        AgentCompositeToolEngine autoSafeComposite;
        autoSafeComposite.addEngine(&launcher);
        autoSafeComposite.setAutoSafe(&authorizer);
        autoSafeComposite.setAutoSafeContext(QStringLiteral("session-1"),
                                             QStringLiteral("inst-1"));
        const AgentToolResult denied = autoSafeComposite.invoke(
            callFor(QStringLiteral("settings.set"),
                    {{QStringLiteral("key"), QStringLiteral("java.path")},
                     {QStringLiteral("value"), QStringLiteral("/opt/java/bin/java")}}));
        check(denied.status == AgentToolResult::Status::ApprovalRequired &&
                  host.lastSettingKey != QStringLiteral("java.path"),
              "审批矩阵：Auto-safe 下真实启动器引擎对 java.path 也要逐次确认", denied.summary);
        autoSafeComposite.cancelPending();
    }

    // ---------------------------------------------------------------- 计划内 = 工具名 + 整份参数
    {
        AgentWorkflow workflow;
        workflow.setSkill(AgentSkillRegistry::find(QStringLiteral("crash-rescue")));
        const QJsonObject writeStep{{QStringLiteral("path"), QStringLiteral("options.txt")},
                                    {QStringLiteral("content"), QStringLiteral("x")},
                                    {QStringLiteral("workspaceId"), QStringLiteral("ws-1")}};
        AgentPlanStep step;
        step.tool = QStringLiteral("fs.write");
        step.arguments = writeStep;
        AgentPlanStep verifyStep;
        verifyStep.tool = QStringLiteral("logs.search");
        verifyStep.arguments = QJsonObject{{QStringLiteral("query"), QStringLiteral("ERROR")}};
        verifyStep.verify = true;
        QString problem;
        check(workflow.submitPlan(QStringLiteral("改配置"), {step, verifyStep}, &problem),
              "计划覆盖：计划可提交", problem);
        check(!workflow.planCovers(QStringLiteral("fs.write"), writeStep),
              "计划覆盖：计划没批准时不算计划内");
        workflow.approvePlan(true);
        check(workflow.planCovers(QStringLiteral("fs.write"), writeStep),
              "计划覆盖：同工具同参数算计划内");
        QJsonObject extra = writeStep;
        extra.insert(QStringLiteral("note"), QStringLiteral("多一个字段"));
        check(!workflow.planCovers(QStringLiteral("fs.write"), extra),
              "计划覆盖：调用比计划多一个字段 → 不算计划内");
        QJsonObject missing = writeStep;
        missing.remove(QStringLiteral("content"));
        check(!workflow.planCovers(QStringLiteral("fs.write"), missing),
              "计划覆盖：调用比计划少一个字段 → 不算计划内");
        QJsonObject otherValue = writeStep;
        otherValue.insert(QStringLiteral("path"), QStringLiteral("config/other.toml"));
        check(!workflow.planCovers(QStringLiteral("fs.write"), otherValue),
              "计划覆盖：同名不同参不算计划内");
        check(!workflow.planCovers(QStringLiteral("mods.setEnabled"), writeStep),
              "计划覆盖：不同工具不算计划内");

        // 多一个字段或少一个字段的调用按计划外逐次确认。
        Context outside = planContext();
        outside.planCovers = workflow.planCovers(QStringLiteral("fs.write"), extra);
        expectAsk("计划覆盖：多一个字段的调用逐次确认", callFor(QStringLiteral("fs.write"), extra),
                  outside);
        Context outsideMissing = planContext();
        outsideMissing.planCovers = workflow.planCovers(QStringLiteral("fs.write"), missing);
        expectAsk("计划覆盖：少一个字段的调用逐次确认", callFor(QStringLiteral("fs.write"), missing),
                  outsideMissing);

        // `$from` 字段由执行控制器解析后填进来：解析结果对上就算计划内。
        AgentWorkflow resolving;
        resolving.setSkill(AgentSkillRegistry::find(QStringLiteral("crash-rescue")));
        AgentPlanStep beginStep;
        beginStep.tool = QStringLiteral("repair.begin");
        beginStep.arguments = QJsonObject{{QStringLiteral("scopes"),
                                          QJsonArray{QStringLiteral("mods")}}};
        AgentPlanStep deferredStep;
        deferredStep.tool = QStringLiteral("fs.write");
        deferredStep.arguments = writeStep;
        deferredStep.arguments.insert(
            QStringLiteral("workspaceId"),
            QJsonObject{{QStringLiteral("$from"),
                         QStringLiteral("step:0.result.data.workspaceId")}});
        AgentPlanStep verify2 = verifyStep;
        check(resolving.submitPlan(QStringLiteral("改配置"), {beginStep, deferredStep, verify2},
                                   &problem),
              "计划覆盖：带 $from 的计划可提交", problem);
        resolving.approvePlan(true);
        QJsonObject beginResult;
        beginResult.insert(QStringLiteral("workspaceId"), QStringLiteral("ws-1"));
        AgentToolResult beginOk;
        beginOk.status = AgentToolResult::Status::Ok;
        beginOk.data = beginResult;
        resolving.recordResult(callFor(QStringLiteral("repair.begin"), beginStep.arguments),
                               beginOk);
        check(resolving.planCovers(QStringLiteral("fs.write"), writeStep),
              "计划覆盖：$from 解析出来的参数对上就算计划内");

        // 计划内的清单项、提交：一个逐次确认，一个由计划覆盖。
        expectAsk("计划覆盖：计划内的 java.path 仍逐次",
                  callFor(QStringLiteral("settings.set"),
                          {{QStringLiteral("key"), QStringLiteral("java.path")},
                           {QStringLiteral("value"), QStringLiteral("java.exe")}}),
                  planContext());
        expectAllow("计划覆盖：计划内的提交由计划批准覆盖",
                    callFor(QStringLiteral("repair.finish"),
                            {{QStringLiteral("action"), QStringLiteral("commit")}}),
                    planContext());
        expectAsk("计划覆盖：计划外的提交逐次",
                  callFor(QStringLiteral("repair.finish"),
                          {{QStringLiteral("action"), QStringLiteral("commit")}}),
                  planOutsideContext());
    }

    // #10：play.instances 只发实例名、游戏版本与加载器（P9 已说明自动放行），不再带外发提示。
    {
        AgentEgressPolicy::Request request;
        request.kind = AgentEgressPolicy::Kind::InstanceListFull;
        request.toolName = QStringLiteral("play.instances");
        const AgentEgressPolicy::Result result = AgentEgressPolicy::evaluate(request);
        check(result.decision == AgentEgressPolicy::Decision::Auto,
              "外发：play.instances 仍然自动放行");
        check(!result.needsNotice, "外发：play.instances 不再要求外发提示");
    }
}
