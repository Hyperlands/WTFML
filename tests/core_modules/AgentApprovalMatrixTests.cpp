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
#include "agent/AgentLoaderTransaction.hpp"
#include "agent/AgentSettings.hpp"
#include "agent/AgentSkill.hpp"
#include "agent/AgentWorkflow.hpp"
#include "agent/AgentWorkflowEngine.hpp"
#include "util/AppPaths.hpp"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSettings>
#include <QStringList>
#include <QTemporaryDir>
#include <QUuid>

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
    // #317 E3：只剩一种会话。原来的 play 上下文改成同一个 general 白名单（含 play.*）。
    return generalContext();
}

/// #317 E3：`command.diagnose` 只在对应设置打开时下发。测试里要把它们放进上下文白名单，
/// 否则先被技能闸拦下，验不到审批档。
Context withTools(Context context, const QStringList &tools) {
    context.skill.allowedTools.append(tools);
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
    context.skill = AgentSkillRegistry::find(QStringLiteral("general"));
    context.checkWorkflowGate = true;
    context.workflowActive = true;
    context.workflowStage = AgentWorkflowStage::Execute;
    context.planCovers = true;
    return context;
}

/// 计划外：修复处置里计划没批准、不是当前这一步，或参数对不上。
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
        QStringLiteral("artifact.search"),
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

    // 三档 × 外发只读（文件名清单 / 配置 / 普通文本 / 完整实例列表）。
    // 逐项确认档逐次；自动审批与完全访问档放行已脱敏内容；严格外发压过档位并给出原因。
    {
        const QStringList egressReads{QStringLiteral("fs.read"), QStringLiteral("fs.listNames"),
                                      QStringLiteral("instance.list"), QStringLiteral("crash.list"),
                                      QStringLiteral("mods.list")};
        for (const QString &name : egressReads) {
            for (const AgentPermissionMode mode :
                 {AgentPermissionMode::Ask, AgentPermissionMode::Auto, AgentPermissionMode::Full}) {
                const QString tag = AgentSettings::permissionModeKey(mode);
                Context context = directContext();
                context.permissionMode = mode;
                context.hasEgressDecision = true;
                context.egressDecision = AgentEgressPolicy::Decision::Confirm;
                context.egressReason = QStringLiteral("需逐次确认；确认后仅发送脱敏片段。");
                const Verdict verdict = AgentApprovalPolicy::decide(callFor(name), context);
                if (mode == AgentPermissionMode::Ask) {
                    check(verdict.action == Action::AskUser && !verdict.reason.isEmpty(),
                          QStringLiteral("三档外发读[%1]：%2 逐次且带原因").arg(tag, name),
                          QStringLiteral("action=%1 reason=%2")
                              .arg(int(verdict.action))
                              .arg(verdict.reason));
                } else {
                    // 子引擎按权限档向 AgentEgressPolicy 要 Auto（autoApproveReads），
                    // 这里直接给 Auto 结论；Confirm 只会在逐项确认档与严格模式出现。
                    context.egressDecision = AgentEgressPolicy::Decision::Auto;
                    expectAllow(QStringLiteral("三档外发读[%1]：%2 自动").arg(tag, name),
                                callFor(name), context);
                    context.egressDecision = AgentEgressPolicy::Decision::Confirm;
                    context.strictEgress = true;
                    const Verdict strict = AgentApprovalPolicy::decide(callFor(name), context);
                    check(strict.action == Action::AskUser && !strict.reason.isEmpty(),
                          QStringLiteral("三档外发读严格[%1]：%2 仍逐次且带原因").arg(tag, name),
                          QStringLiteral("action=%1 reason=%2")
                              .arg(int(strict.action))
                              .arg(strict.reason));
                }
            }
        }
        // `fs.listNames` 不再无条件逐次确认：外发自动时逐项确认档也直接放行。
        Context autoEgress = directContext();
        autoEgress.hasEgressDecision = true;
        autoEgress.egressDecision = AgentEgressPolicy::Decision::Auto;
        expectAllow("审批矩阵：fs.listNames 外发自动时不弹卡", callFor(QStringLiteral("fs.listNames")),
                    autoEgress);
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
        expectAllow("审批矩阵：listVersions 消费平台批准",
                    callFor(QStringLiteral("mods.listVersions")), context);
        expectAllow("审批矩阵：resolveProject 消费平台批准",
                    callFor(QStringLiteral("mods.resolveProject")), context);
        context.strictEgress = true;
        expectAsk("审批矩阵：严格外发忽略平台批准",
                  callFor(QStringLiteral("mods.analyzeCompatibility"), {{QStringLiteral("offline"), false}}),
                  context);
        expectAsk("审批矩阵：严格外发下 listVersions 也逐次",
                  callFor(QStringLiteral("mods.listVersions")), context);
    }
    expectAllow("审批矩阵：本地模组校验自动",
                callFor(QStringLiteral("mods.verifyFiles"), {{QStringLiteral("platform"), false}}),
                directContext());
    expectAsk("审批矩阵：平台模组校验逐次",
              callFor(QStringLiteral("mods.verifyFiles"), {{QStringLiteral("platform"), true}}),
              directContext());

    // 联网、诊断命令、MCP 与 play。
    expectAsk("审批矩阵：联网抓取逐次", callFor(QStringLiteral("web.fetch")),
              withTools(generalContext(), {QStringLiteral("web.fetch")}));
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
        allowed.webSessionAllowed = true;
        expectAllow("审批矩阵：本会话允许后联网自动", callFor(QStringLiteral("web.fetch")),
                    allowed);
        // 没出现过的网址：会话放行不覆盖，卡上也不给会话放行。
        allowed.webUrlUnseen = true;
        const Verdict unseen = AgentApprovalPolicy::decide(callFor(QStringLiteral("web.fetch")), allowed);
        check(unseen.action == Action::AskUser && !unseen.sessionAllowAvailable &&
                  unseen.reason.contains(QStringLiteral("未在对话中出现")),
              "审批矩阵：没出现过的网址仍要问，并写明原因", unseen.reason);
        allowed.webUrlUnseen = false;
        allowed.strictEgress = true;
        expectAsk("审批矩阵：严格外发不消费会话放行", callFor(QStringLiteral("web.fetch")),
                  allowed);
    }
    // 工具集只剩一份：联网、诊断命令、MCP 在普通处置与崩溃处置里怎么确认都一样（白名单见 AgentSkillsTests）。
    expectAsk("审批矩阵：崩溃处置里联网照样逐次", callFor(QStringLiteral("web.fetch")),
              withTools(planContext(), {QStringLiteral("web.fetch")}));
    {
        Context context = withTools(generalContext(), {QStringLiteral("command.diagnose")});
        context.diagnoseCommandsEnabled = false;
        expectBlock("审批矩阵：诊断命令关闭前置拒绝", callFor(QStringLiteral("command.diagnose")),
                    context, BlockKind::Precondition);
        context.diagnoseCommandsEnabled = true;
        expectAsk("审批矩阵：诊断命令开启后逐次", callFor(QStringLiteral("command.diagnose")),
                  context);
    }
    expectAsk("审批矩阵：崩溃处置里诊断命令照样逐次",
              callFor(QStringLiteral("command.diagnose")),
              withTools(planContext(), {QStringLiteral("command.diagnose")}));
    expectAsk("审批矩阵：MCP 工具逐次", callFor(QStringLiteral("mcp__demo__read")), directContext());
    expectAsk("审批矩阵：崩溃急救里 MCP 也逐次",
              callFor(QStringLiteral("mcp__demo__read")), planContext());
    {
        const Verdict verdict = AgentApprovalPolicy::decide(callFor(QStringLiteral("mcp__demo__read")),
                                                            directContext());
        check(verdict.batchForbidden, "审批矩阵：MCP 不可批量放行");
    }
    // #317 E4 删掉 play 技能特判、E3 去掉 play 技能：play.* 按工具类别与权限档判定。
    const QStringList playReadTools{QStringLiteral("play.instances"),
                                    QStringLiteral("play.gameVersions"),
                                    QStringLiteral("play.loaderVersions"),
                                    QStringLiteral("play.launch")};
    for (const QString &name : playReadTools) {
        expectAllow(QStringLiteral("审批矩阵：无技能上下文时 %1 仍自动").arg(name), callFor(name),
                    directContext());
        expectAllow(QStringLiteral("审批矩阵：统一白名单下 %1 自动").arg(name), callFor(name),
                    playContext());
    }
    expectAllow("审批矩阵：统一白名单含 play.launch 时也自动",
                callFor(QStringLiteral("play.launch")), generalContext());
    expectAsk("审批矩阵：逐项确认档下 play.searchModpacks 逐次",
              callFor(QStringLiteral("play.searchModpacks")), directContext());
    expectAsk("审批矩阵：逐项确认档下 play.modpackVersions 逐次",
              callFor(QStringLiteral("play.modpackVersions")), directContext());
    expectAsk("审批矩阵：play.install 异步校验后在逐项确认档逐次",
              callFor(QStringLiteral("play.install")), playContext());
    // #317 E4：resources.install 移出底线清单，改为按档决定（逐项/自动审批问，完全访问自动）。
    {
        const Agent::ToolCall installCall =
            callFor(QStringLiteral("resources.install"),
                    {{QStringLiteral("kind"), QStringLiteral("mod")},
                     {QStringLiteral("projectId"), QStringLiteral("sodium")}});
        expectAsk("审批矩阵：resources.install 计划外在逐项确认档逐次", installCall,
                  planOutsideContext());
        expectAsk("审批矩阵：resources.install Auto-safe 下仍逐次", installCall,
                  autoSafeContext());
        expectAsk("审批矩阵：resources.install 主入口逐项确认档逐次", installCall, generalContext());
        const Verdict verdict = AgentApprovalPolicy::decide(installCall, generalContext());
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
        // 严格外发正交：外发策略若返回 Confirm，任何档都逐次确认。
        Context context = playContext();
        context.permissionMode = AgentPermissionMode::Full;
        context.strictEgress = true;
        context.hasEgressDecision = true;
        context.egressDecision = AgentEgressPolicy::Decision::Confirm;
        expectAsk("审批矩阵：完全访问档遇到严格外发 Confirm 仍逐次",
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
    expectBlock("审批矩阵：未注册工具被统一白名单拒绝",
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
        // 生产里没有只读技能；直接构造一个只读变体，钉住策略里那条只读拦写分支。
        Context readOnly = planContext();
        readOnly.skill = AgentSkillRegistry::find(QStringLiteral("general"));
        readOnly.skill.readOnly = true;
        expectBlock("审批矩阵：只读变体工作流拒绝写",
                    callFor(QStringLiteral("fs.write"), writeArgs), readOnly,
                    BlockKind::WorkflowGate);
        Context failedStage = planOutsideContext();
        failedStage.workflowStage = AgentWorkflowStage::Failed;
        expectAsk("审批矩阵：失败后提交事务仍逐次",
                  callFor(QStringLiteral("repair.finish"),
                          {{QStringLiteral("action"), QStringLiteral("commit")}}),
                  failedStage);
        // #317 E3：失败阶段只停「继续改这个实例」，`play.*` 不碰修复文件与事务，按档位判。
        expectAsk("审批矩阵：失败阶段下 play.install 按档位判（不被失败闸拦）",
                  callFor(QStringLiteral("play.install")), failedStage);
        expectAllow("审批矩阵：失败阶段下 play.launch 仍自动",
                    callFor(QStringLiteral("play.launch")), failedStage);
        expectBlock("审批矩阵：失败阶段下别的写仍被拦住",
                    callFor(QStringLiteral("fs.write"), writeArgs), failedStage,
                    BlockKind::WorkflowGate);
        expectAllow("审批矩阵：计划外回滚收尾豁免",
                    callFor(QStringLiteral("repair.finish"),
                            {{QStringLiteral("action"), QStringLiteral("rollback")}}),
                    planOutsideContext());
    }

    // 平台查询、联网、play 技能，以及 Auto-safe 覆盖不到的类型。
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
    expectAsk("审批矩阵：崩溃处置里 resolveCompatibleSet 也逐次",
              callFor(QStringLiteral("mods.resolveCompatibleSet")), planContext());
    expectAsk("审批矩阵：联网搜索逐次", callFor(QStringLiteral("web.search")),
              directContext());
    {
        Context play = playContext();
        // #317 E3：白名单是全部内置工具，文件读取不再被闸挡住。
        expectAllow("审批矩阵：文件读取在白名单里自动", callFor(QStringLiteral("fs.read")), play);
        expectAllow("审批矩阵：启动已有实例自动", callFor(QStringLiteral("play.launch")), play);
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
        workflow.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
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
        planned.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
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
        workflow.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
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
        resolving.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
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

    // ---------------------------------------------------------------- #317 E4 三档权限矩阵
    {
        // 设置读写：缺省 auto，ask/auto/full 往返，非法值回退 auto。
        QSettings settings;
        settings.remove(AgentSettings::permissionModeSettingKey());
        settings.sync();
        check(AgentSettings::permissionMode() == AgentPermissionMode::Auto,
              "权限档设置：缺省为 auto");
        AgentSettings::setPermissionMode(AgentPermissionMode::Ask);
        check(AgentSettings::permissionMode() == AgentPermissionMode::Ask &&
                  settings.value(AgentSettings::permissionModeSettingKey()).toString() ==
                      QStringLiteral("ask"),
              "权限档设置：写入 ask 并读回");
        AgentSettings::setPermissionMode(AgentPermissionMode::Full);
        check(AgentSettings::permissionMode() == AgentPermissionMode::Full &&
                  settings.value(AgentSettings::permissionModeSettingKey()).toString() ==
                      QStringLiteral("full"),
              "权限档设置：写入 full 并读回");
        settings.setValue(AgentSettings::permissionModeSettingKey(), QStringLiteral("bogus"));
        settings.sync();
        check(AgentSettings::permissionMode() == AgentPermissionMode::Auto,
              "权限档设置：未知键值回退 auto");
        AgentSettings::setPermissionMode(AgentPermissionMode::Auto);
    }

    {
        const QList<AgentPermissionMode> allModes{AgentPermissionMode::Ask,
                                                  AgentPermissionMode::Auto,
                                                  AgentPermissionMode::Full};
        const auto modeLabel = [](AgentPermissionMode mode) {
            return AgentSettings::permissionModeKey(mode);
        };
        const auto modeContext = [](AgentPermissionMode mode, bool withWorkspace = true) {
            Context ctx = directContext();
            ctx.permissionMode = mode;
            if (withWorkspace) {
                ctx.autoSafeWorkspaceId = QStringLiteral("ws-1");
                ctx.hasActiveTransaction = true;
            }
            return ctx;
        };

        // 1. 底线 6 项：三档都 Ask（即使计划内也 Ask），且文案不再提 Auto-safe。
        const QList<QPair<QString, Agent::ToolCall>> bottomLine{
            {QStringLiteral("saves 写"),
             callFor(QStringLiteral("fs.write"),
                     {{QStringLiteral("path"), QStringLiteral("saves/world/level.dat")},
                      {QStringLiteral("workspaceId"), QStringLiteral("ws-1")}})},
            {QStringLiteral("instance.repairCore"), callFor(QStringLiteral("instance.repairCore"))},
            {QStringLiteral("java.path"),
             callFor(QStringLiteral("settings.set"),
                     {{QStringLiteral("key"), QStringLiteral("java.path")},
                      {QStringLiteral("value"), QStringLiteral("java.exe")},
                      {QStringLiteral("workspaceId"), QStringLiteral("ws-1")}})},
            {QStringLiteral("args.extraJvm"),
             callFor(QStringLiteral("settings.set"),
                     {{QStringLiteral("key"), QStringLiteral("args.extraJvm")},
                      {QStringLiteral("value"), QStringLiteral("-Xmx2G")},
                      {QStringLiteral("workspaceId"), QStringLiteral("ws-1")}})},
            {QStringLiteral("mcp__*"), callFor(QStringLiteral("mcp__ext__run"))},
            {QStringLiteral("command.diagnose"), callFor(QStringLiteral("command.diagnose"))},
            {QStringLiteral("backup.restore"), callFor(QStringLiteral("backup.restore"))},
        };
        for (const AgentPermissionMode mode : allModes) {
            Context ctx = modeContext(mode, false);
            ctx.planCovers = true;
            ctx.autoSafeWorkspaceId = QStringLiteral("ws-1");
            for (const auto &entry : bottomLine) {
                const Verdict v = AgentApprovalPolicy::decide(entry.second, ctx);
                check(v.action == Action::AskUser && !v.reason.isEmpty() &&
                          !v.reason.contains(QStringLiteral("Auto-safe")),
                      QStringLiteral("三档底线[%1]：%2 逐次且文案按档")
                          .arg(modeLabel(mode), entry.first),
                      QStringLiteral("action=%1 reason=%2").arg(int(v.action)).arg(v.reason));
            }
        }

        // 2. Block 段（1–4）+ 定案第 2 条：三档都 Block。
        for (const AgentPermissionMode mode : allModes) {
            const QString tag = modeLabel(mode);
            // D11 外发硬阻断
            {
                Context ctx = modeContext(mode);
                ctx.hasEgressDecision = true;
                ctx.egressDecision = AgentEgressPolicy::Decision::Block;
                ctx.egressReason = QStringLiteral("凭据");
                expectBlock(QStringLiteral("三档阻断[%1]：外发硬阻断").arg(tag),
                            callFor(QStringLiteral("fs.read"),
                                    {{QStringLiteral("path"), QStringLiteral(".env")}}),
                            ctx, BlockKind::Egress);
            }
            // .. 越界（三档一律 Block）
            {
                Context ctx = modeContext(mode);
                expectBlock(QStringLiteral("三档阻断[%1]：.. 路径越界").arg(tag),
                            callFor(QStringLiteral("fs.write"),
                                    {{QStringLiteral("path"), QStringLiteral("config/../a.toml")},
                                     {QStringLiteral("workspaceId"), QStringLiteral("ws-1")}}),
                            ctx, BlockKind::AutoSafeDeny);
            }
            // 计划失败态下的写
            {
                Context ctx = planOutsideContext();
                ctx.permissionMode = mode;
                ctx.workflowStage = AgentWorkflowStage::Failed;
                expectBlock(QStringLiteral("三档阻断[%1]：计划失败态下的写").arg(tag),
                            callFor(QStringLiteral("fs.write"), writeArgs), ctx,
                            BlockKind::WorkflowGate);
            }
            // 事务期间直写原实例
            {
                Context ctx = modeContext(mode);
                ctx.hasActiveTransaction = true;
                expectBlock(QStringLiteral("三档阻断[%1]：事务期间直写原实例").arg(tag),
                            callFor(QStringLiteral("settings.set"), settingsArgs), ctx,
                            BlockKind::Precondition);
            }
            // 诊断命令总开关关闭
            {
                Context ctx = modeContext(mode, false);
                ctx.diagnoseCommandsEnabled = false;
                expectBlock(QStringLiteral("三档阻断[%1]：诊断命令总开关关闭").arg(tag),
                            callFor(QStringLiteral("command.diagnose")), ctx,
                            BlockKind::Precondition);
            }
            // 写类工具缺 workspaceId：确有活动事务或获批计划时三档都硬拦（#500）；
            // 两者都没有时不再硬拦，单步写落到逐次确认。
            {
                Context ctx = generalContext();
                ctx.permissionMode = mode;
                ctx.workflowActive = true;
                ctx.hasActiveTransaction = true;
                expectBlock(QStringLiteral("三档阻断[%1]：活动事务下 fs.write 缺 workspaceId 被拦")
                                .arg(tag),
                            callFor(QStringLiteral("fs.write"),
                                    {{QStringLiteral("path"), QStringLiteral("config/a.toml")},
                                     {QStringLiteral("content"), QStringLiteral("{}")}}),
                            ctx, BlockKind::Precondition);
                expectBlock(QStringLiteral("三档阻断[%1]：活动事务下 mods.setEnabled 缺 workspaceId 被拦")
                                .arg(tag),
                            callFor(QStringLiteral("mods.setEnabled"),
                                    {{QStringLiteral("fileName"), QStringLiteral("a.jar")},
                                     {QStringLiteral("enabled"), false}}),
                            ctx, BlockKind::Precondition);

                Context planned = generalContext();
                planned.permissionMode = mode;
                planned.workflowActive = true;
                planned.planApproved = true;
                expectBlock(QStringLiteral("三档阻断[%1]：获批计划下 fs.write 缺 workspaceId 被拦")
                                .arg(tag),
                            callFor(QStringLiteral("fs.write"),
                                    {{QStringLiteral("path"), QStringLiteral("config/a.toml")},
                                     {QStringLiteral("content"), QStringLiteral("{}")}}),
                            planned, BlockKind::Precondition);

                Context noTransaction = generalContext();
                noTransaction.permissionMode = mode;
                noTransaction.workflowActive = true;
                expectAsk(QStringLiteral("三档阻断[%1]：没有事务也没有计划时单步写逐次确认").arg(tag),
                          callFor(QStringLiteral("fs.write"),
                                  {{QStringLiteral("path"), QStringLiteral("config/a.toml")},
                                   {QStringLiteral("content"), QStringLiteral("{}")}}),
                          noTransaction);
                expectAsk(QStringLiteral("三档阻断[%1]：没有事务也没有计划时单步启停逐次确认").arg(tag),
                          callFor(QStringLiteral("mods.setEnabled"),
                                  {{QStringLiteral("fileName"), QStringLiteral("a.jar")},
                                   {QStringLiteral("enabled"), false}}),
                          noTransaction);
            }
        }

        // 3. 三档按工具行为矩阵（含严格外发正交）。
        const QList<QPair<QString, Agent::ToolCall>> platformQueries{
            {QStringLiteral("resources.search"),
             callFor(QStringLiteral("resources.search"),
                     {{QStringLiteral("kind"), QStringLiteral("mod")},
                      {QStringLiteral("query"), QStringLiteral("sodium")}})},
            {QStringLiteral("mods.listVersions"), callFor(QStringLiteral("mods.listVersions"))},
            {QStringLiteral("mods.projectInfo"),
             callFor(QStringLiteral("mods.projectInfo"),
                     {{QStringLiteral("projectIds"), QJsonArray{QStringLiteral("1vrSzlao")}}})},
            {QStringLiteral("upgrade.preflight"),
             callFor(QStringLiteral("upgrade.preflight"),
                     {{QStringLiteral("targetId"), QStringLiteral("26.2-fabric")}})},
            {QStringLiteral("mods.resolveProject"), callFor(QStringLiteral("mods.resolveProject"))},
            {QStringLiteral("mods.resolveCompatibleSet"),
             callFor(QStringLiteral("mods.resolveCompatibleSet"))},
            {QStringLiteral("mods.analyzeCompatibility"),
             callFor(QStringLiteral("mods.analyzeCompatibility"),
                     {{QStringLiteral("offline"), false}})},
            {QStringLiteral("mods.verifyFiles"),
             callFor(QStringLiteral("mods.verifyFiles"), {{QStringLiteral("platform"), true}})},
            {QStringLiteral("play.searchModpacks"), callFor(QStringLiteral("play.searchModpacks"))},
            {QStringLiteral("play.modpackVersions"),
             callFor(QStringLiteral("play.modpackVersions"))},
        };
        const QList<QPair<QString, Agent::ToolCall>> autoWorkspaceOps{
            {QStringLiteral("fs.write(ws)"), callFor(QStringLiteral("fs.write"), writeArgs)},
            {QStringLiteral("mods.setEnabled(ws)"),
             callFor(QStringLiteral("mods.setEnabled"), modArgs)},
            {QStringLiteral("mods.remove(ws)"),
             callFor(QStringLiteral("mods.remove"),
                     {{QStringLiteral("fileName"), QStringLiteral("a.jar")},
                      {QStringLiteral("workspaceId"), QStringLiteral("ws-1")}})},
            {QStringLiteral("mods.installFix(ws)"),
             callFor(QStringLiteral("mods.installFix"), installFixArgs)},
            {QStringLiteral("settings.set(ws)"),
             callFor(QStringLiteral("settings.set"), workspaceSettingsArgs)},
            {QStringLiteral("instance.testLaunch(ws)"),
             callFor(QStringLiteral("instance.testLaunch"),
                     {{QStringLiteral("workspaceId"), QStringLiteral("ws-1")}})},
            {QStringLiteral("mods.bisect(ws)"),
             callFor(QStringLiteral("mods.bisect"),
                     {{QStringLiteral("workspaceId"), QStringLiteral("ws-1")}})},
            {QStringLiteral("repair.begin"), callFor(QStringLiteral("repair.begin"))},
            {QStringLiteral("backup.create"), callFor(QStringLiteral("backup.create"))},
        };
        const QList<QPair<QString, Agent::ToolCall>> fullOnlyOps{
            {QStringLiteral("workflow.submitPlan"), callFor(QStringLiteral("workflow.submitPlan"))},
            {QStringLiteral("workflow.amendPlan"), callFor(QStringLiteral("workflow.amendPlan"))},
            {QStringLiteral("repair.finish commit"),
             callFor(QStringLiteral("repair.finish"),
                     {{QStringLiteral("action"), QStringLiteral("commit")}})},
            {QStringLiteral("resources.install"), callFor(QStringLiteral("resources.install"))},
            {QStringLiteral("play.install"), callFor(QStringLiteral("play.install"))},
            {QStringLiteral("loader.install"), callFor(QStringLiteral("loader.install"))},
            {QStringLiteral("loader.attach"), callFor(QStringLiteral("loader.attach"))},
            {QStringLiteral("loader.rollback"), callFor(QStringLiteral("loader.rollback"))},
        };

        for (const AgentPermissionMode mode : allModes) {
            const QString tag = modeLabel(mode);
            const Action expectPlatform =
                mode == AgentPermissionMode::Ask ? Action::AskUser : Action::Allow;
            const Action expectAutoWs =
                mode == AgentPermissionMode::Ask ? Action::AskUser : Action::Allow;
            const Action expectFullOnly =
                mode == AgentPermissionMode::Full ? Action::Allow : Action::AskUser;
            const Action expectWeb =
                mode == AgentPermissionMode::Ask ? Action::AskUser : Action::Allow;

            // 平台查询
            for (const auto &entry : platformQueries) {
                Context ctx = modeContext(mode, false);
                expectVerdict(QStringLiteral("三档平台查询[%1]：%2").arg(tag, entry.first),
                              entry.second, ctx, expectPlatform);
                ctx.strictEgress = true;
                expectAsk(QStringLiteral("三档平台查询严格外发[%1]：%2").arg(tag, entry.first),
                          entry.second, ctx);
            }
            // web.*
            for (const QString &webTool :
                 {QStringLiteral("web.search"), QStringLiteral("web.fetch")}) {
                Context ctx = modeContext(mode, false);
                const Verdict v = AgentApprovalPolicy::decide(callFor(webTool), ctx);
                check(v.action == expectWeb && v.sessionAllowAvailable,
                      QStringLiteral("三档联网[%1]：%2").arg(tag, webTool));
                Context odd = ctx;
                odd.webUrlUnseen = true;
                check(AgentApprovalPolicy::decide(callFor(webTool), odd).action ==
                          (webTool == QStringLiteral("web.search") ? expectWeb
                           : mode == AgentPermissionMode::Full    ? Action::Allow
                                                                  : Action::AskUser),
                      QStringLiteral("三档联网没出现过的网址[%1]：%2").arg(tag, webTool));
                ctx.strictEgress = true;
                ctx.webSessionAllowed = true;
                const Verdict sv = AgentApprovalPolicy::decide(callFor(webTool), ctx);
                check(sv.action == Action::AskUser && !sv.sessionAllowAvailable,
                      QStringLiteral("三档联网严格外发[%1]：%2 仍逐次且无会话放行")
                          .arg(tag, webTool));
            }
            // 工作区写 / 启动 / begin / backup.create
            for (const auto &entry : autoWorkspaceOps) {
                Context ctx = modeContext(mode, true);
                expectVerdict(QStringLiteral("三档工作区[%1]：%2").arg(tag, entry.first),
                              entry.second, ctx, expectAutoWs);
            }
            // 完全访问放开的 8 项
            for (const auto &entry : fullOnlyOps) {
                Context ctx = modeContext(mode, false);
                const Verdict v = AgentApprovalPolicy::decide(entry.second, ctx);
                check(v.action == expectFullOnly &&
                          v.fullAccessApplied == (mode == AgentPermissionMode::Full),
                      QStringLiteral("三档完全访问项[%1]：%2").arg(tag, entry.first),
                      QStringLiteral("action=%1 full=%2")
                          .arg(int(v.action))
                          .arg(v.fullAccessApplied));
            }
        }
    }

    // ---------------------------------------------------------------- #500 档位行为补齐
    {
        // 不带 workspaceId 的测试启动：工具自己新建临时工作区，原实例一个字节不改。
        const Agent::ToolCall tempLaunch = callFor(QStringLiteral("instance.testLaunch"),
                                                   {{QStringLiteral("repeat"), 2}});
        const Agent::ToolCall settingsWrite = callFor(QStringLiteral("settings.set"), settingsArgs);
        const Agent::ToolCall javaSelect = callFor(QStringLiteral("java.select"),
                                                   {{QStringLiteral("major"), 17}});
        Context ask = directContext();
        ask.permissionMode = AgentPermissionMode::Ask;
        expectAsk("#500：逐项确认档下临时隔离测试启动逐次", tempLaunch, ask);
        expectAsk("#500：逐项确认档下设置写逐次", settingsWrite, ask);
        expectAsk("#500：逐项确认档下 Java 选择逐次", javaSelect, ask);

        Context autoTier = directContext();
        autoTier.permissionMode = AgentPermissionMode::Auto;
        {
            const Verdict v = AgentApprovalPolicy::decide(tempLaunch, autoTier);
            check(v.action == Action::Allow && v.autoSafeLaunches == 2,
                  "#500：自动审批档放行临时隔离测试启动并计启动次数",
                  QStringLiteral("action=%1 launches=%2").arg(int(v.action)).arg(v.autoSafeLaunches));
        }
        expectAsk("#500：自动审批档下设置写逐次", settingsWrite, autoTier);
        expectAsk("#500：自动审批档下 Java 选择逐次", javaSelect, autoTier);
        // 二分要改的就是活动事务的工作区：没有工作区仍按前置拒绝。
        expectBlock("#500：自动审批档下无工作区的二分前置拒绝",
                    callFor(QStringLiteral("mods.bisect")), autoTier, BlockKind::Precondition);

        Context full = directContext();
        full.permissionMode = AgentPermissionMode::Full;
        {
            const Verdict v = AgentApprovalPolicy::decide(tempLaunch, full);
            check(v.action == Action::Allow && v.autoSafeLaunches == 2,
                  "#500：完全访问档放行临时隔离测试启动并计启动次数",
                  QStringLiteral("action=%1 launches=%2").arg(int(v.action)).arg(v.autoSafeLaunches));
        }
        {
            const Verdict v = AgentApprovalPolicy::decide(settingsWrite, full);
            check(v.action == Action::Allow && v.fullAccessApplied,
                  "#500：完全访问档自动放行非底线设置写并产出记录",
                  QStringLiteral("action=%1 full=%2").arg(int(v.action)).arg(v.fullAccessApplied));
        }
        {
            const Verdict v = AgentApprovalPolicy::decide(javaSelect, full);
            check(v.action == Action::Allow && v.fullAccessApplied,
                  "#500：完全访问档自动放行 Java 选择并产出记录",
                  QStringLiteral("action=%1 full=%2").arg(int(v.action)).arg(v.fullAccessApplied));
        }
        // 底线清单里的设置键：完全访问档也逐次。
        expectAsk("#500：完全访问档下 java.path 仍逐次",
                  callFor(QStringLiteral("settings.set"),
                          {{QStringLiteral("key"), QStringLiteral("java.path")},
                           {QStringLiteral("value"), QStringLiteral("java.exe")}}),
                  full);
        expectAsk("#500：完全访问档下 args.extraJvm 仍逐次",
                  callFor(QStringLiteral("settings.set"),
                          {{QStringLiteral("key"), QStringLiteral("args.extraJvm")},
                           {QStringLiteral("value"), QStringLiteral("-Xmx1G")}}),
                  full);
    }

    // ---------------------------------------------------------------- 权限档变了之后重算挂起的审批卡
    {
        AgentWorkflow pendingWf;
        pendingWf.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
        AgentWorkflowEngine pendingEngine(&pendingWf);
        AgentCompositeToolEngine pendingComposite;
        pendingComposite.addEngine(&pendingEngine);
        pendingComposite.setWorkflow(&pendingWf);
        pendingComposite.setPermissionMode(AgentPermissionMode::Ask);
        const QJsonObject submitArgs{
            {QStringLiteral("goal"), QStringLiteral("修复配置")},
            {QStringLiteral("steps"),
             QJsonArray{QJsonObject{{QStringLiteral("tool"), QStringLiteral("settings.set")},
                                    {QStringLiteral("arguments"), settingsArgs},
                                    {QStringLiteral("reason"), QStringLiteral("改内存")}},
                        QJsonObject{{QStringLiteral("tool"), QStringLiteral("logs.tail")},
                                    {QStringLiteral("arguments"), QJsonObject{}},
                                    {QStringLiteral("reason"), QStringLiteral("核对")},
                                    {QStringLiteral("verify"), true}}}}} ;
        const AgentToolResult asked =
            pendingComposite.invoke(callFor(QStringLiteral("workflow.submitPlan"), submitArgs));
        const QString askedId = asked.approval.value(QStringLiteral("approvalId")).toString();
        check(asked.status == AgentToolResult::Status::ApprovalRequired && !askedId.isEmpty(),
              "重算审批卡：逐项确认档下计划卡挂起", asked.summary);
        check(!pendingComposite.pendingApprovalAllowsNow(askedId),
              "重算审批卡：逐项确认档下仍需人工确认");
        check(!pendingComposite.pendingApprovalAllowsNow(QStringLiteral("no-such-card")),
              "重算审批卡：不存在的卡不放行");
        pendingComposite.setPermissionMode(AgentPermissionMode::Full);
        check(pendingComposite.pendingApprovalAllowsNow(askedId),
              "重算审批卡：切到完全访问后同一张卡可以直接放行");
        const AgentToolResult resolved = pendingComposite.resolveApproval(askedId, true);
        check(resolved.status == AgentToolResult::Status::Ok && pendingWf.planApproved(),
              "重算审批卡：放行走与用户点「允许」同一条路", resolved.summary);

        // 外发只读卡（严格外发 / 逐项确认）：关严格外发或切到自动审批/完全访问后，
        // 必须按新设置重算外发结论并放行（不能拿着建卡时存的旧 decision == confirm 原地卡住）。
        QTemporaryDir dir;
        QDir().mkpath(dir.path() + QStringLiteral("/config"));
        QFile cfg(dir.path() + QStringLiteral("/config/a.toml"));
        check(cfg.open(QIODevice::WriteOnly), "重算审批卡：建临时配置文件");
        cfg.write("key = 1\n");
        cfg.close();
        AgentFileTools fileTools(true);
        AgentArtifactStore artifacts(dir.path() + QStringLiteral("/artifacts"));
        AgentToolContext readCtx;
        readCtx.sessionId = QStringLiteral("sess-reeval");
        readCtx.instanceId = QStringLiteral("inst-reeval");
        readCtx.rootPath = dir.path();
        readCtx.permissionMode = AgentPermissionMode::Ask;
        readCtx.strictEgress = true;
        AgentFileToolEngine fileEngine(&fileTools, &artifacts,
                                       [&readCtx](QString *) { return readCtx; });
        fileEngine.setStrictEgress(true);
        AgentCompositeToolEngine readComposite;
        readComposite.addEngine(&fileEngine);
        readComposite.setPermissionMode(AgentPermissionMode::Ask);
        readComposite.setStrictEgress(true);
        const AgentToolResult readAsked = readComposite.invoke(callFor(
            QStringLiteral("fs.read"), {{QStringLiteral("path"), QStringLiteral("config/a.toml")}}));
        const QString readId = readAsked.approval.value(QStringLiteral("approvalId")).toString();
        check(readAsked.status == AgentToolResult::Status::ApprovalRequired && !readId.isEmpty(),
              "重算审批卡：严格外发下配置读挂起", readAsked.summary);
        // 只切完全访问、严格外发仍开着：仍不放行。
        readComposite.setPermissionMode(AgentPermissionMode::Full);
        check(!readComposite.pendingApprovalAllowsNow(readId),
              "重算审批卡：严格外发开着时切完全访问仍不放行只读卡");
        // 关掉严格外发：按新配置重算外发结论，立刻放行。
        readComposite.setStrictEgress(false);
        check(readComposite.pendingApprovalAllowsNow(readId),
              "重算审批卡：关掉严格外发后挂起的只读卡直接放行");
        const AgentToolResult readDone = readComposite.resolveApproval(readId, true);
        check(readDone.status == AgentToolResult::Status::Ok,
              "重算审批卡：只读卡自动放行后返回结果", readDone.summary);

        // 非严格模式下，逐项确认档挂起的 fs.listNames 切到自动审批后也要放行。
        readCtx.strictEgress = false;
        readCtx.permissionMode = AgentPermissionMode::Ask;
        fileEngine.setStrictEgress(false);
        readComposite.setStrictEgress(false);
        readComposite.setPermissionMode(AgentPermissionMode::Ask);
        const AgentToolResult namesAsked = readComposite.invoke(
            callFor(QStringLiteral("fs.listNames"), {{QStringLiteral("path"), QStringLiteral(".")}}));
        const QString namesId = namesAsked.approval.value(QStringLiteral("approvalId")).toString();
        check(namesAsked.status == AgentToolResult::Status::ApprovalRequired && !namesId.isEmpty(),
              "重算审批卡：逐项确认档下 fs.listNames 挂起", namesAsked.summary);
        check(!readComposite.pendingApprovalAllowsNow(namesId),
              "重算审批卡：逐项确认档下 fs.listNames 仍需确认");
        readComposite.setPermissionMode(AgentPermissionMode::Auto);
        check(readComposite.pendingApprovalAllowsNow(namesId),
              "重算审批卡：切到自动审批后挂起的 fs.listNames 直接放行");
        readComposite.cancelPending();
    }

    // ---------------------------------------------------------------- 完全访问自动执行记录 + loader.rollback 写前快照
    {
        // 同步：workflow.submitPlan 在完全访问下自动批准并产出 AutoExecutedRecord。
        AgentWorkflow wf;
        wf.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
        AgentWorkflowEngine wfEngine(&wf);
        AgentCompositeToolEngine fullComposite;
        fullComposite.addEngine(&wfEngine);
        fullComposite.setWorkflow(&wf);
        fullComposite.setPermissionMode(AgentPermissionMode::Full);
        fullComposite.setAutoSafeContext(QStringLiteral("sess-full"), QStringLiteral("inst-full"));
        QList<AgentApprovalPolicy::AutoExecutedRecord> recorded;
        fullComposite.setAutoExecutedSink(
            [&recorded](const AgentApprovalPolicy::AutoExecutedRecord &rec) {
                recorded.append(rec);
            });
        const QJsonObject submitArgs{
            {QStringLiteral("goal"), QStringLiteral("修复配置")},
            {QStringLiteral("steps"),
             QJsonArray{QJsonObject{{QStringLiteral("tool"), QStringLiteral("settings.set")},
                                    {QStringLiteral("arguments"), settingsArgs},
                                    {QStringLiteral("reason"), QStringLiteral("改内存")}},
                        QJsonObject{{QStringLiteral("tool"), QStringLiteral("logs.tail")},
                                    {QStringLiteral("arguments"), QJsonObject{}},
                                    {QStringLiteral("reason"), QStringLiteral("核对")},
                                    {QStringLiteral("verify"), true}}}}};
        const AgentToolResult planRes =
            fullComposite.invoke(callFor(QStringLiteral("workflow.submitPlan"), submitArgs));
        check(planRes.status == AgentToolResult::Status::Ok && wf.planApproved() &&
                  recorded.size() == 1 &&
                  recorded.constFirst().toolName == QStringLiteral("workflow.submitPlan") &&
                  recorded.constFirst().undoKind == AgentApprovalPolicy::UndoKind::None,
              "完全访问：workflow.submitPlan 自动批准并产出无还原句柄记录", planRes.summary);

        // 记录序列化与各工具还原句柄提取。
        {
            AgentToolResult commitOk;
            commitOk.status = AgentToolResult::Status::Ok;
            commitOk.summary = QStringLiteral("修复已应用。");
            commitOk.data = QJsonObject{{QStringLiteral("transactionId"), QStringLiteral("tx-9")},
                                        {QStringLiteral("backupId"), QStringLiteral("bk-commit")}};
            const auto rec = AgentApprovalPolicy::buildAutoExecutedRecord(
                callFor(QStringLiteral("repair.finish"),
                        {{QStringLiteral("action"), QStringLiteral("commit")}}),
                commitOk, QStringLiteral("sess-1"), QStringLiteral("inst-1"));
            const auto round = AgentApprovalPolicy::AutoExecutedRecord::fromJson(rec.toJson());
            check(rec.canUndo() && rec.undoKind == AgentApprovalPolicy::UndoKind::BackupRestore &&
                      round.undoHandle.value(QStringLiteral("backupId")).toString() ==
                          QStringLiteral("bk-commit"),
                  "完全访问记录：repair.finish commit 提取 backupId 且 JSON 往返一致");
        }
        {
            AgentToolResult resOk;
            resOk.status = AgentToolResult::Status::Ok;
            resOk.summary = QStringLiteral("已安装 Sodium。");
            resOk.data = QJsonObject{{QStringLiteral("backupId"), QStringLiteral("bk-res")}};
            const auto rec = AgentApprovalPolicy::buildAutoExecutedRecord(
                callFor(QStringLiteral("resources.install")), resOk);
            check(rec.canUndo() && rec.undoKind == AgentApprovalPolicy::UndoKind::BackupRestore &&
                      rec.undoHandle.value(QStringLiteral("backupId")).toString() ==
                          QStringLiteral("bk-res"),
                  "完全访问记录：resources.install 提取 backupId");
        }
        {
            AgentToolResult playOk;
            playOk.status = AgentToolResult::Status::Ok;
            playOk.summary = QStringLiteral("已开始安装。");
            playOk.data = QJsonObject{{QStringLiteral("instanceName"), QStringLiteral("ATM10")},
                                      {QStringLiteral("taskId"), 42}};
            const auto rec = AgentApprovalPolicy::buildAutoExecutedRecord(
                callFor(QStringLiteral("play.install")), playOk);
            check(rec.canUndo() && rec.undoKind == AgentApprovalPolicy::UndoKind::DeleteInstance &&
                      rec.undoHandle.value(QStringLiteral("instanceName")).toString() ==
                          QStringLiteral("ATM10") &&
                      rec.undoHandle.value(QStringLiteral("taskId")).toInt() == 42,
                  "完全访问记录：play.install 提取 instanceName 与 taskId");
        }

        // loader.attach + loader.rollback 在完全访问下均自动执行、写前落快照并可一键还原。
        const QString instanceId = QStringLiteral("matrix-loader-inst-") +
                                   QUuid::createUuid().toString(QUuid::WithoutBraces).left(8);
        const QString loaderId = QStringLiteral("fabric-loader-0.16.0-1.20.1");
        QDir().mkpath(AppPaths::versionDir(instanceId));
        QDir().mkpath(AppPaths::versionDir(loaderId));
        const QString instJsonPath = AppPaths::versionJsonPath(instanceId);
        const QString loaderJsonPath = AppPaths::versionJsonPath(loaderId);
        const QByteArray initialJson =
            QJsonDocument(QJsonObject{{QStringLiteral("id"), instanceId},
                                      {QStringLiteral("inheritsFrom"), QStringLiteral("1.20.1")},
                                      {QStringLiteral("type"), QStringLiteral("release")}})
                .toJson(QJsonDocument::Indented);
        {
            QFile f(instJsonPath);
            check(f.open(QIODevice::WriteOnly), "完全访问 loader：创建实例 json");
            f.write(initialJson);
            f.close();
            QFile lf(loaderJsonPath);
            check(lf.open(QIODevice::WriteOnly), "完全访问 loader：创建目标加载器 json");
            lf.write(R"({"id":"fabric-loader-0.16.0-1.20.1","inheritsFrom":"1.20.1"})");
            lf.close();
        }
        AgentLauncherTestHost loaderHost;
        AgentToolContext loaderCtx;
        loaderCtx.sessionId = QStringLiteral("sess-loader");
        loaderCtx.instanceId = instanceId;
        loaderCtx.permissionMode = AgentPermissionMode::Full;
        AgentLauncherTools loaderEngine(&loaderHost,
                                        [loaderCtx](QString *) { return loaderCtx; });
        AgentCompositeToolEngine loaderComposite;
        loaderComposite.addEngine(&loaderEngine);
        loaderComposite.setPermissionMode(AgentPermissionMode::Full);
        loaderComposite.setAutoSafeContext(loaderCtx.sessionId, loaderCtx.instanceId);
        QList<AgentApprovalPolicy::AutoExecutedRecord> loaderRecords;
        loaderComposite.setAutoExecutedSink(
            [&loaderRecords](const AgentApprovalPolicy::AutoExecutedRecord &rec) {
                loaderRecords.append(rec);
            });

        const AgentToolResult attachRes = loaderComposite.invoke(
            callFor(QStringLiteral("loader.attach"), {{QStringLiteral("loaderId"), loaderId}}));
        const QString attachRecordId = attachRes.data.value(QStringLiteral("recordId")).toString();
        check(attachRes.status == AgentToolResult::Status::Ok && !attachRecordId.isEmpty() &&
                  loaderRecords.size() == 1 &&
                  loaderRecords.last().undoKind ==
                      AgentApprovalPolicy::UndoKind::LoaderRollback &&
                  loaderRecords.last().undoHandle.value(QStringLiteral("recordId")).toString() ==
                      attachRecordId,
              "完全访问 loader.attach：自动执行、落盘前存快照并产出还原句柄", attachRes.summary);

        const AgentToolResult rbRes = loaderComposite.invoke(
            callFor(QStringLiteral("loader.rollback"),
                    {{QStringLiteral("recordId"), attachRecordId}}));
        const QString preRbId =
            rbRes.data.value(QStringLiteral("preRollbackRecordId")).toString();
        check(rbRes.status == AgentToolResult::Status::Ok && !preRbId.isEmpty() &&
                  loaderRecords.size() == 2 &&
                  loaderRecords.last().undoKind ==
                      AgentApprovalPolicy::UndoKind::LoaderRollback &&
                  loaderRecords.last().undoHandle.value(QStringLiteral("recordId")).toString() ==
                      preRbId,
              "完全访问 loader.rollback：回滚前存 pre_rollback 快照并产出还原句柄",
              rbRes.summary);
        // 核实 pre_rollback 快照真能把版本 json 还原回 attach 后的状态，且不污染 latestForInstance。
        check(AgentLoaderTransaction::latestForInstance(instanceId).id.isEmpty(),
              "loader.rollback：pre_rollback 记录不干扰 latestForInstance");
        bool already = false;
        QString restoreProblem;
        check(AgentLoaderTransaction::restore(preRbId, &already, &restoreProblem) && !already,
              "loader.rollback：按 preRollbackRecordId 一键还原回滚前状态", restoreProblem);
        {
            QFile checkFile(instJsonPath);
            const QString restoredLoader =
                checkFile.open(QIODevice::ReadOnly)
                    ? QJsonDocument::fromJson(checkFile.readAll())
                          .object()
                          .value(QStringLiteral("inheritsFrom"))
                          .toString()
                    : QString();
            check(restoredLoader == loaderId,
                  "loader.rollback：一键还原后 inheritsFrom 回到回滚前目标", restoredLoader);
        }
        QDir(AppPaths::versionDir(instanceId)).removeRecursively();
        QDir(AppPaths::versionDir(loaderId)).removeRecursively();
    }
}
