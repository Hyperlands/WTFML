/**
 * @file AgentApprovalPolicy.cpp
 * @brief 审批矩阵（见 .hpp）。
 */

#include "AgentApprovalPolicy.hpp"

#include "AgentTool.hpp"

#include <QCoreApplication>
#include <QHash>
#include <QMutex>
#include <QMutexLocker>

namespace AgentApprovalPolicy {

namespace {

bool isWriteRisk(AgentRisk risk) {
    return risk == AgentRisk::Write || risk == AgentRisk::Destructive ||
           risk == AgentRisk::Command || risk == AgentRisk::ExternalMcp;
}

QString argumentText(const Agent::ToolCall &call, const char *key) {
    return call.arguments.value(QLatin1String(key)).toString().trimmed();
}

bool isWorldPath(const QString &path) {
    const QString normalized = path.trimmed().toLower();
    return normalized == QStringLiteral("saves") || normalized.startsWith(QStringLiteral("saves/")) ||
           normalized.startsWith(QStringLiteral("saves\\"));
}

int launchCountOf(const Agent::ToolCall &call) {
    const QString name = AgentToolRegistry::internalName(call.name);
    if (name == QStringLiteral("mods.bisect")) {
        int value = call.arguments.value(QStringLiteral("maxLaunches")).toInt(8);
        if (value <= 0) value = 8;
        return qBound(1, value, 20);
    }
    if (name == QStringLiteral("instance.testLaunch") || name == QStringLiteral("repair.verify")) {
        int value = call.arguments.value(QStringLiteral("repeat")).toInt(1);
        if (value <= 0) value = 1;
        return qBound(1, value, 3);
    }
    return 0;
}

/// 给模型的拒绝原因 → 给玩家的那句。原因里带技能名、工具名的有几种变体，各记一条；
/// 上限只防异常增长，正常用不到。
// shortcut: 按原句文本匹配，旧会话里的老记录没有 cardReason；引擎统一改为携带 verdict 时升级
QMutex &playerReasonLock() {
    static QMutex lock;
    return lock;
}
QHash<QString, QString> &playerReasons() {
    static QHash<QString, QString> table;
    return table;
}
constexpr int kMaxPlayerReasons = 256;

}  // namespace

bool isWorkspaceBoundTool(const QString &name) {
    return name == QStringLiteral("fs.write") || name == QStringLiteral("mods.setEnabled") ||
           name == QStringLiteral("mods.installFix") || name == QStringLiteral("mods.remove");
}

Tier tierOf(const QString &toolName, AgentRisk risk, const QString &workspaceId) {
    // 各档按"它会动到哪一层盘"分，不是按风险等级分。风险等级只用来兜底。
    //
    // 为什么单独分"真实 versions/ 写入"与"共享 libraries/ 写入"：两者都动盘，
    // 但后者修的是所有实例共用的一份库，一个实例修坏就一起坏，不能让一次会话放行批量生效。
    if (toolName.startsWith(QStringLiteral("loader."))) return Tier::RealVersionWrite;
    if (toolName == QStringLiteral("instance.repairCore")) return Tier::SharedLibraryWrite;
    // D2 资源安装单列一档：只决定卡上的档位键与撤销说明；审批仍按 5b/5c/6 的顺序判
    // （计划内、底线清单、权限档）。
    if (toolName == QStringLiteral("resources.install")) return Tier::ResourceInstall;
    // 联网工具单独一档：它是唯一实现了"本会话允许联网"的一档（`AgentWebTools`）。
    // 平台查询与外部 MCP 的卡上不给这个按钮，点了也没有对应的实现。
    if (toolName == QStringLiteral("web.search") || toolName == QStringLiteral("web.fetch")) {
        return Tier::WebSource;
    }
    if (risk == AgentRisk::ReadOnly) return Tier::LocalRead;
    // 外部 MCP 单列：工具由第三方服务器声明，不能按"平台查询"给会话级放行。
    if (risk == AgentRisk::ExternalMcp) return Tier::ExternalMcp;
    if (risk == AgentRisk::NetworkRead) return Tier::PlatformQuery;
    if (toolName == QStringLiteral("command.diagnose")) return Tier::LocalRead;
    // 写类：**只有带工作区的**才算工作区修改（改的是副本）。不带 workspaceId 的写
    // 直接落到真实实例上，比工作区那一档重，按真实写入处理 —— 这一条不能放宽，
    // 放宽一次就等于给"跨工作区/原实例写入"开了会话级放行的口子。
    if (risk == AgentRisk::Write || risk == AgentRisk::Destructive || risk == AgentRisk::Command) {
        if (!workspaceId.isEmpty()) return Tier::WorkspaceWrite;
        return Tier::RealVersionWrite;
    }
    return Tier::LocalRead;
}

TierInfo infoFor(Tier tier, bool strictEgress) {
    TierInfo info;
    info.tier = tier;
    switch (tier) {
    case Tier::LocalRead:
        info.key = QStringLiteral("local_read");
        info.autoApprove = true;
        info.sessionScoped = false;
        info.batchForbidden = false;
        break;
    case Tier::PlatformQuery:
        info.key = QStringLiteral("platform_query");
        info.autoApprove = false;
        // 平台查询只发 SHA-1 / 项目号这类标识，不发文件名与路径：非严格外发下可以「本会话允许」，
        // 同一会话同一实例里后续的平台查询不再逐次弹卡（严格外发在函数末尾统一收掉）。
        info.sessionScoped = true;
        info.batchForbidden = false;
        break;
    case Tier::WebSource:
        info.key = QStringLiteral("web_source");
        info.autoApprove = false;
        info.sessionScoped = true;
        info.batchForbidden = false;
        break;
    case Tier::WorkspaceWrite:
        info.key = QStringLiteral("workspace_write");
        info.autoApprove = false;
        info.sessionScoped = false;
        info.batchForbidden = false;
        break;
    case Tier::ExternalMcp:
        info.key = QStringLiteral("external_mcp");
        info.autoApprove = false;
        info.sessionScoped = false;
        info.batchForbidden = true;
        break;
    case Tier::RealVersionWrite:
        info.key = QStringLiteral("real_version_write");
        info.autoApprove = false;
        info.sessionScoped = false;
        info.batchForbidden = true;
        break;
    case Tier::SharedLibraryWrite:
        info.key = QStringLiteral("shared_library_write");
        info.autoApprove = false;
        info.sessionScoped = false;
        info.batchForbidden = true;
        break;
    case Tier::ResourceInstall:
        info.key = QStringLiteral("resource_install");
        info.autoApprove = false;
        info.sessionScoped = false;
        info.batchForbidden = true;
        break;
    }
    // 严格外发模式（D11）：连元数据都要逐次确认，会话放行一律不给。
    if (strictEgress) info.sessionScoped = false;
    return info;
}

bool allowsSessionApproval(const QString &toolName, const QString &workspaceId) {
    const TierInfo info = infoFor(tierOf(toolName, AgentToolRegistry::find(toolName).risk, workspaceId));
    return info.sessionScoped;
}

bool allowsSessionApproval(const QString &toolName) {
    return allowsSessionApproval(toolName, QString());
}

bool alwaysConfirm(const Agent::ToolCall &call) {
    const QString name = AgentToolRegistry::internalName(call.name);
    const AgentToolSpec spec = AgentToolRegistry::find(name);
    // 外部 MCP：工具由第三方服务器声明，三档与计划批准都不覆盖。注册表里查不到的工具不算这一类
    // （`AgentToolSpec` 的默认风险就是 `ExternalMcp`），按名字前缀认。
    const bool unregistered = spec.name.isEmpty();
    if (name.startsWith(QStringLiteral("mcp__")) ||
        (!unregistered && spec.risk == AgentRisk::ExternalMcp)) {
        return true;
    }
    // D9 诊断命令：默认关，开了也三档逐次确认。`perf.jfr` 跑的是 jcmd / jfr，同一档。
    if (name == QStringLiteral("command.diagnose") || name == QStringLiteral("perf.jfr")) {
        return true;
    }
    // 底线清单：`java.path` / `args.extraJvm` / `launch.wrapper`、`saves/` 下写、
    // `backup.restore`、`instance.repairCore`。
    //
    // NOTE: `launch.wrapper` 和 `args.extraJvm` 同一档：它往 java 前面插一条**任意命令**，
    // 比一条 JVM 参数更能干坏事。跟着一条走，不然底线清单就等于给这一项开了个口子。
    if (name == QStringLiteral("settings.set")) {
        const QString key = argumentText(call, "key");
        return key == QStringLiteral("java.path") || key == QStringLiteral("args.extraJvm") ||
               key == QStringLiteral("launch.wrapper");
    }
    if (name == QStringLiteral("fs.write")) return isWorldPath(argumentText(call, "path"));
    return name == QStringLiteral("backup.restore") || name == QStringLiteral("instance.repairCore");
}

QString playerReason(const QString &modelReason) {
    QMutexLocker locker(&playerReasonLock());
    return playerReasons().value(modelReason);
}

void rememberPlayerReason(const QString &modelReason, const QString &playerText) {
    if (modelReason.isEmpty() || playerText.isEmpty() || modelReason == playerText) return;
    QMutexLocker locker(&playerReasonLock());
    if (playerReasons().size() >= kMaxPlayerReasons && !playerReasons().contains(modelReason)) return;
    playerReasons().insert(modelReason, playerText);
}

QString rememberSystemTextReason(const QString &message) {
    const int cut = message.indexOf(QChar(0xFF1A));  // 全角冒号
    if (cut > 0) {
        rememberPlayerReason(message, message.left(cut) + QChar(0x3002));
        return message;
    }
    // 英文界面下系统句子用的是半角冒号加空格：同样只留冒号前那一句，句末补半角句号。
    const int asciiCut = message.indexOf(QStringLiteral(": "));
    if (asciiCut > 0) rememberPlayerReason(message, message.left(asciiCut) + QLatin1Char('.'));
    return message;
}

void annotateApprovalReason(const Verdict &verdict, AgentToolResult *result) {
    if (result == nullptr || result->status != AgentToolResult::Status::ApprovalRequired) return;
    if (verdict.reason.isEmpty()) return;
    result->approval.insert(QStringLiteral("autoSafeReason"), verdict.reason);
}

Verdict decide(const Agent::ToolCall &call, const Context &context) {
    Verdict verdict;
    const QString name = AgentToolRegistry::internalName(call.name);
    const AgentToolSpec spec = AgentToolRegistry::find(name);
    AgentRisk risk = spec.risk;
    // 不在注册表里的工具也要先走技能白名单：否则自定义工具会绕过计划/只读闸。
    bool unregistered = false;
    if (spec.name.isEmpty()) {
        if (name.startsWith(QStringLiteral("mcp__"))) {
            risk = AgentRisk::ExternalMcp;
        } else if (name == QStringLiteral("workflow.requestBudget") ||
                   name == QStringLiteral("workflow.reportBlocked")) {
            risk = AgentRisk::ReadOnly;
        } else {
            unregistered = true;
        }
    }

    const QString workspaceId = argumentText(call, "workspaceId");
    const TierInfo tier = infoFor(tierOf(name, risk, workspaceId), context.strictEgress);
    verdict.tier = tier.tier;
    verdict.sessionAllowAvailable = tier.sessionScoped;
    verdict.batchForbidden = tier.batchForbidden;

    // @p playerText 为空 = 这句原因本来就是人话，卡上照用。
    const auto block = [&verdict](BlockKind kind, const QString &reason, const QString &playerText = QString()) {
        verdict.action = Action::Block;
        verdict.blockKind = kind;
        verdict.reason = reason;
        verdict.playerReason = playerText.isEmpty() ? reason : playerText;
        rememberPlayerReason(reason, verdict.playerReason);
        return verdict;
    };
    const auto allow = [&verdict]() {
        verdict.action = Action::Allow;
        verdict.blockKind = BlockKind::None;
        verdict.reason.clear();
        verdict.playerReason.clear();
        return verdict;
    };
    const auto ask = [&verdict](const QString &reason = QString()) {
        verdict.action = Action::AskUser;
        verdict.blockKind = BlockKind::None;
        verdict.reason = reason;
        return verdict;
    };

    // 1. 会话白名单、只读变体与失败阶段。计划不再在闸上拦：计划不覆盖的写操作落到后面的
    //    逐次确认（决定 2），见第 5b、5c 段。
    if (context.checkWorkflowGate) {
        if (!context.skill.allows(name)) {
            // #317 E3：只剩一种会话。白名单外的原因按工具给 —— 诊断命令是设置没开，其余是真没有。
            if (name == QStringLiteral("command.diagnose")) {
                return block(BlockKind::WorkflowGate,
                             QCoreApplication::translate(
                                 "AgentCompositeToolEngine",
                                 "诊断命令未开启：需在智能体设置中打开「允许诊断命令」。"),
                             QCoreApplication::translate("AgentApprovalPolicy", "诊断命令未开启。"));
            }
            return block(BlockKind::WorkflowGate,
                         QCoreApplication::translate("AgentCompositeToolEngine",
                                                     "此工具在当前会话中不可用。"),
                         QCoreApplication::translate("AgentApprovalPolicy", "暂不支持此操作。"));
        }
        if (context.workflowActive) {
            if (context.skill.readOnly && isWriteRisk(risk)) {
                return block(BlockKind::WorkflowGate,
                             QCoreApplication::translate("AgentCompositeToolEngine", "当前会话为只读，不能执行写操作。"),
                             QCoreApplication::translate("AgentApprovalPolicy", "当前会话只读，不能修改。"));
            }
            // rollback 是失败后的收尾动作；`repair.recover` 是遗留事务的恢复入口；
            // commit 仍由工具自己要求和验证证据与逐次审批。
            if (name != QStringLiteral("repair.finish") &&
                name != QStringLiteral("repair.recover")) {
                // `play.*` 不碰修复文件与事务：计划停在失败阶段只该停住"继续改这个实例"，
                // 不该连启动/装个新实例也拦（#317 E3）。
                if (context.workflowStage == AgentWorkflowStage::Failed &&
                    name != QStringLiteral("workflow.finish") &&
                    !name.startsWith(QLatin1String("play.")) && isWriteRisk(risk) &&
                    !context.stepRetryAvailable) {
                    // 只说“不能继续写入”模型只能重交整份计划（#304 那次会话交了 10 次）。
                    // 把失败的是哪一步、失败摘要、现在能做什么一起说清。
                    QString reason = QCoreApplication::translate(
                        "AgentCompositeToolEngine",
                        "计划已停在这一步，不能再写入：%1")
                                         .arg(context.workflowFailure.isEmpty()
                                                  ? QCoreApplication::translate(
                                                        "AgentCompositeToolEngine",
                                                        "（没记到失败原因）")
                                                  : context.workflowFailure);
                    reason += QCoreApplication::translate(
                        "AgentCompositeToolEngine",
                        "。可行的操作：用 workflow.amendPlan 提交剩余步骤（已执行的步骤不变，事务不重新开启），"
                        "或用 repair.finish 结束（回滚）。若要修改整份计划，请先回滚再重新提交。");
                    return block(BlockKind::WorkflowGate, reason,
                                 QCoreApplication::translate("AgentApprovalPolicy", "前面的步骤已失败，暂时不能继续修改。"));
                }
            }
        }
    }

    // 1b. 不在注册表里的工具：白名单（上面那一关）放行之后才按未知工具拒绝。
    if (unregistered) {
        return block(BlockKind::Precondition,
                     QCoreApplication::translate("AgentApprovalPolicy", "未知工具。"),
                     QCoreApplication::translate("AgentApprovalPolicy", "暂不支持此操作。"));
    }

    // 2. D11 的硬阻断由策略表达原因，检测仍留在文件/外发策略里。
    if (context.hasEgressDecision && context.egressDecision == AgentEgressPolicy::Decision::Block) {
        return block(BlockKind::Egress, context.egressReason);
    }

    // 2b. `fs.write` 路径里带 `..` 越界：三档一律硬阻断。
    if (name == QStringLiteral("fs.write") &&
        argumentText(call, "path").contains(QStringLiteral(".."))) {
        return block(BlockKind::AutoSafeDeny,
                     QCoreApplication::translate("AgentAutoSafe", "路径里带 .. 不在授权范围"),
                     QCoreApplication::translate("AgentApprovalPolicy", "路径超出允许范围。"));
    }

    // 3. 工作区与事务前置条件。控制器只传 workflowActive，子引擎再补活动事务事实。
    //    写类工具缺 workspaceId 只在**确有活动事务或已批准的修复计划**时硬拦：这两种情况下
    //    直写原实例会和正在修的那份工作区分叉。没有事务也没有计划时，单步写按权限档走
    //    逐次确认，不再逼模型为一次改文件去开一套多 GB 的 repair.begin → verify → finish。
    if (context.workflowActive && isWorkspaceBoundTool(name) && workspaceId.isEmpty() &&
        (context.hasActiveTransaction || context.planApproved)) {
        return block(BlockKind::Precondition,
                     QCoreApplication::translate("AgentExecutionController", "%1 必须带 workspaceId（写操作只能落到事务工作区）。").arg(name),
                     QCoreApplication::translate("AgentApprovalPolicy", "修复进行中，暂时不能直接修改原实例。"));
    }
    if (context.checkPreconditions) {
        if (name == QStringLiteral("command.diagnose") && !context.diagnoseCommandsEnabled) {
            return block(BlockKind::Precondition,
                         QCoreApplication::translate("AgentCommandTools", "诊断命令默认关闭，需先在智能体设置中开启「允许诊断命令」。"));
        }
        if (name == QStringLiteral("perf.jfr") && !context.diagnoseCommandsEnabled) {
            return block(BlockKind::Precondition,
                         QCoreApplication::translate("AgentJfrToolEngine",
                                                     "JFR 录制默认关闭，需先在智能体设置中开启「允许诊断命令」。"));
        }
        if (context.hasActiveTransaction) {
            if (isWorkspaceBoundTool(name) && workspaceId.isEmpty()) {
                const QString reason = name == QStringLiteral("fs.write")
                                           ? QCoreApplication::translate("AgentFileToolEngine", "修复事务进行中，不能直接写入原实例。请带 workspaceId 写入工作区。")
                                           : name == QStringLiteral("mods.setEnabled")
                                               ? QCoreApplication::translate("AgentLauncherTools", "修复事务进行中，不能直接修改原实例。请带 workspaceId 调用。")
                                               : name == QStringLiteral("mods.remove")
                                                     ? QCoreApplication::translate("AgentLauncherTools", "删除只作用于事务工作区：先 repair.begin，再带 workspaceId 调用。")
                                                     : QCoreApplication::translate("AgentModToolEngine", "模组修复只写事务工作区：先 repair.begin，再带 workspaceId 调这里。");
                return block(BlockKind::Precondition, reason,
                             name == QStringLiteral("fs.write") || name == QStringLiteral("mods.setEnabled")
                                 ? QCoreApplication::translate("AgentApprovalPolicy", "修复进行中，暂时不能直接修改原实例。")
                                 : QCoreApplication::translate("AgentApprovalPolicy", "修复尚未开始，暂时不能执行此修改。"));
            }
            if (name == QStringLiteral("settings.set") && workspaceId.isEmpty()) {
                return block(BlockKind::Precondition,
                             QCoreApplication::translate("AgentLauncherTools", "修复事务进行中，不能直接修改启动器设置。请带 workspaceId 调用。"),
                             QCoreApplication::translate("AgentApprovalPolicy", "修复进行中，暂时不能直接修改启动器设置。"));
            }
            if (name == QStringLiteral("backup.restore")) {
                return block(BlockKind::Precondition,
                             QCoreApplication::translate("AgentLauncherTools", "修复事务进行中，不能直接恢复备份。请先提交或回滚事务。"),
                             QCoreApplication::translate("AgentApprovalPolicy", "修复进行中，暂时不能恢复备份。"));
            }
            if (name == QStringLiteral("instance.repairCore")) {
                return block(BlockKind::Precondition,
                             QCoreApplication::translate("AgentModToolEngine", "事务活动期间不能改共享库/资源；先提交或回滚事务。"),
                             QCoreApplication::translate("AgentApprovalPolicy", "修复进行中，暂时不能修改共享文件。"));
            }
        }
        // 模组修复、二分与删除只写事务工作区：没有活动事务时在这里拒绝，不能落到 Auto-safe。
        if ((name == QStringLiteral("mods.installFix") || name == QStringLiteral("mods.bisect") ||
             name == QStringLiteral("mods.remove")) &&
            !context.hasActiveTransaction) {
            return block(BlockKind::Precondition,
                         QCoreApplication::translate("AgentModToolEngine", "模组修复、二分与删除只写事务工作区：先 repair.begin，再带 workspaceId 调用。"),
                         QCoreApplication::translate("AgentApprovalPolicy", "修复尚未开始，暂时不能执行此修改。"));
        }
    }

    // 4. 文件/状态已经是目标态：noop 不是一次写，不弹卡，也不受硬禁止影响。
    if (context.operationNoop &&
        (name == QStringLiteral("mods.setEnabled") || name == QStringLiteral("loader.attach"))) {
        return allow();
    }

    // 5b. 底线清单：三档与计划批准都不覆盖，每次都需确认。
    if (alwaysConfirm(call)) {
        const QString reason =
            context.permissionMode == AgentPermissionMode::Full
                ? QCoreApplication::translate("AgentApprovalPolicy",
                                              "此操作属于安全底线，完全访问档仍需逐次确认。")
                : context.permissionMode == AgentPermissionMode::Auto
                      ? QCoreApplication::translate("AgentApprovalPolicy",
                                                    "此操作不在自动审批覆盖范围内，每次都需确认。")
                      : QCoreApplication::translate("AgentApprovalPolicy",
                                                    "此操作不在计划批准覆盖范围内，每次都需确认。");
        return ask(reason);
    }

    // 5c. 计划内：计划已批准，而且这次调用的工具名与整份参数就是这一步 → 计划批准覆盖它。
    //     只看写类：只读与外发确认走各自的规则，不受计划影响。
    if (context.planCovers && isWriteRisk(risk)) {
        verdict.planApplied = true;
        return allow();
    }

    const bool platformAuto = context.permissionMode == AgentPermissionMode::Auto ||
                              context.permissionMode == AgentPermissionMode::Full;
    const bool autoWorkspace = platformAuto || context.autoSafeEnabled;
    const bool fullTier = context.permissionMode == AgentPermissionMode::Full;

    // 6. 自动审批 / Auto-safe：担保「同一事务工作区里的改动」与「不碰原实例的事务操作」。
    //    底线清单在第 5b 段已转逐次确认；提交（`repair.finish commit`）在第 7 段按档判。
    if (autoWorkspace) {
        // 工作区写入：必须落在本事务的工作区里，换个工作区就回到逐次确认（不再硬拒）。
        const bool sameWorkspace =
            !context.autoSafeWorkspaceId.isEmpty() && workspaceId == context.autoSafeWorkspaceId;
        if (sameWorkspace &&
            (isWorkspaceBoundTool(name) || name == QStringLiteral("settings.set"))) {
            verdict.autoSafeApplied = true;
            return allow();
        }
        // 工作区内的启动验证：计进启动次数；目标是原实例的不归自动审批管。
        if (sameWorkspace &&
            (name == QStringLiteral("instance.testLaunch") || name == QStringLiteral("mods.bisect"))) {
            verdict.autoSafeApplied = true;
            verdict.autoSafeLaunches = launchCountOf(call);
            return allow();
        }
        // 不碰原实例的两步：开隔离副本、建备份。
        if (name == QStringLiteral("repair.begin") || name == QStringLiteral("backup.create")) {
            verdict.autoSafeApplied = true;
            return allow();
        }
        // 不带 workspaceId 的测试启动：工具自己新建一份临时工作区跑一次，原实例一个字节不改
        // （与「开隔离副本」同一类），自动审批 / 完全访问档直接放行并计启动次数。
        // `mods.bisect` 不算：它要改的就是活动事务的工作区，没工作区就不该跑。
        if (platformAuto && name == QStringLiteral("instance.testLaunch") &&
            workspaceId.isEmpty()) {
            verdict.autoSafeLaunches = launchCountOf(call);
            return allow();
        }
    }

    // 7. 按权限档与工具类别判定；严格外发（D11）与权限档正交，开着时外发确认一律逐次。
    //    逐次确认时把原因写进 Verdict：子引擎会把它贴到审批卡上、会话日志里也有，
    //    免得用户切了自动审批 / 完全访问却只看到一张没有理由的卡。
    const QString strictReason = context.strictEgress
                                     ? QCoreApplication::translate(
                                           "AgentApprovalPolicy",
                                           "严格外发模式已开启，此操作需逐次确认；可在智能体设置中关闭严格模式。")
                                     : QString();
    if (name == QStringLiteral("repair.verify")) return allow();
    // 遗留事务的恢复：`adopt` 只把事务绑到当前会话；`rollback` 只关掉未提交、无备份、无设置待恢复的
    // 草稿事务，原实例一个字节都不碰（不是草稿时由工具自己拒绝）。两步都不需要再弹一张卡。
    if (name == QStringLiteral("repair.recover")) return allow();
    if (name == QStringLiteral("repair.finish")) {
        if (argumentText(call, "action") == QStringLiteral("rollback")) return allow();
        if (fullTier) {
            verdict.fullAccessApplied = true;
            return allow();
        }
        return ask();
    }
    if (name == QStringLiteral("workflow.submitPlan")) {
        if (context.planReused) return allow();
        if (fullTier) {
            verdict.fullAccessApplied = true;
            return allow();
        }
        return ask();
    }
    // 改计划与交计划同一道（#304）。
    if (name == QStringLiteral("workflow.amendPlan")) {
        if (fullTier) {
            verdict.fullAccessApplied = true;
            return allow();
        }
        return ask();
    }
    // 启动已有实例不改盘：三档都自动（不再按 play 技能特判）。
    if (name == QStringLiteral("play.launch")) return allow();
    // 落盘前有备份或新建独立目录的操作：逐项确认 / 自动审批问，完全访问自动并产出还原记录。
    if (name == QStringLiteral("resources.install") || name == QStringLiteral("play.install") ||
        name == QStringLiteral("loader.install") || name == QStringLiteral("loader.attach") ||
        name == QStringLiteral("loader.rollback")) {
        if (fullTier) {
            verdict.fullAccessApplied = true;
            return allow();
        }
        return ask();
    }
    // 启动器设置与 Java 选择（底线清单里的键已在第 5b 段转逐次确认）：完全访问档自动放行，
    // 照旧产出「已自动执行」记录；逐项确认与自动审批档逐次确认。
    if (name == QStringLiteral("settings.set") || name == QStringLiteral("java.select")) {
        if (fullTier) {
            verdict.fullAccessApplied = true;
            return allow();
        }
        return ask();
    }
    if (name == QStringLiteral("web.search") || name == QStringLiteral("web.fetch")) {
        // 网页里的文字可能骗模型把信息拼进网址带出去：没出现过的网址，本会话放行与自动审批都不覆盖。
        const bool unseen = name == QStringLiteral("web.fetch") && context.webUrlUnseen;
        if (unseen) verdict.sessionAllowAvailable = false;
        if (!context.strictEgress &&
            (fullTier || (!unseen && (platformAuto || context.webSessionAllowed)))) {
            return allow();
        }
        return ask(unseen ? QCoreApplication::translate("AgentApprovalPolicy",
                                                        "此网址不是搜索结果，也未在对话中出现。")
                          : strictReason);
    }
    if (name == QStringLiteral("resources.search")) {
        if (!context.strictEgress && (platformAuto || context.modPlatformSessionApproved)) {
            return allow();
        }
        return ask(strictReason);
    }
    if (name == QStringLiteral("mods.analyzeCompatibility") ||
        name == QStringLiteral("mods.verifyFiles")) {
        const bool platformQuery =
            name == QStringLiteral("mods.analyzeCompatibility")
                ? !call.arguments.value(QStringLiteral("offline")).toBool(false)
                : call.arguments.value(QStringLiteral("platform")).toBool(false);
        if (!platformQuery || !context.modHostAvailable) return allow();
        if (!context.strictEgress && (platformAuto || context.modPlatformSessionApproved)) {
            return allow();
        }
        return ask(strictReason);
    }
    if (name == QStringLiteral("mods.listVersions") ||
        name == QStringLiteral("mods.projectInfo") ||
        name == QStringLiteral("mods.resolveProject") ||
        name == QStringLiteral("mods.resolveCompatibleSet") ||
        name == QStringLiteral("upgrade.preflight") ||
        name == QStringLiteral("play.searchModpacks") ||
        name == QStringLiteral("play.modpackVersions")) {
        if (!context.strictEgress && (platformAuto || context.modPlatformSessionApproved)) {
            return allow();
        }
        return ask(strictReason);
    }
    // 平台查询档的其余工具：用户点过「本会话允许」之后，同一会话同一实例不再逐次确认。
    if (verdict.tier == Tier::PlatformQuery && !context.strictEgress &&
        context.modPlatformSessionApproved) {
        return allow();
    }
    if (isWriteRisk(risk)) return ask();
    if (context.hasEgressDecision &&
        context.egressDecision == AgentEgressPolicy::Decision::Confirm) {
        // 只读外发（文件名清单、配置、普通文本、完整实例列表、日志）：自动审批 / 完全访问档
        // 放行已脱敏的内容（由 AgentEgressPolicy 按权限档给出 Auto）；逐项确认与严格模式逐次。
        // `fs.listNames` 不再无条件逐次确认 —— 那一条让「切到完全访问仍弹卡」变成常态。
        return ask(context.egressReason.isEmpty() ? strictReason : context.egressReason);
    }
    return allow();
}

Decision decide(const QString &toolName, AgentRisk risk, bool egressNeedsConfirmation) {
    // 方案 P9/P10：`play.*` 只出现在 `play` 技能的白名单里，按工具名特判就等于按技能限定。
    // 启动已有实例与启动器自家的平台查询都自动；新建实例是「确认一次」，逐次审批。
    if (toolName.startsWith(QStringLiteral("play."))) {
        return toolName == QStringLiteral("play.install") ? Decision::PerAction : Decision::Auto;
    }
    if (risk == AgentRisk::Write || risk == AgentRisk::Destructive ||
        risk == AgentRisk::Command || risk == AgentRisk::ExternalMcp) {
        return Decision::PerAction;
    }
    if (egressNeedsConfirmation) return Decision::PerAction;
    if (toolName == QStringLiteral("fs.listNames")) return Decision::PerAction;
    return Decision::Auto;
}

QJsonObject request(const QString &toolName, const QString &displayName, const QString &target,
                    const QString &summary, const QString &preview, const QString &diff,
                    const QString &backupHint, const QJsonObject &egress, bool strictEgress) {
    return requestForTool(toolName, QString(), displayName, target, summary, preview, diff,
                          backupHint, egress, strictEgress);
}

QJsonObject requestForTool(const QString &toolName, const QString &workspaceId,
                          const QString &displayName, const QString &target,
                          const QString &summary, const QString &preview, const QString &diff,
                          const QString &backupHint, const QJsonObject &egress,
                          bool strictEgress) {
    // 审批卡上把档位摆出来：同一句"允许"在不同档上的后果不一样，用户有权知道。
    const TierInfo tier = infoFor(tierOf(toolName, AgentToolRegistry::find(toolName).risk, workspaceId),
                                  strictEgress);
    QJsonObject card{
        {QStringLiteral("schema"), 1},
        {QStringLiteral("tool"), toolName},
        {QStringLiteral("displayName"), displayName},
        {QStringLiteral("target"), target},
        {QStringLiteral("summary"), summary},
        {QStringLiteral("preview"), preview},
        {QStringLiteral("diff"), diff},
        {QStringLiteral("backupHint"), backupHint},
        {QStringLiteral("egress"), egress},
        {QStringLiteral("approvalTier"), tier.key},
        {QStringLiteral("batchForbidden"), tier.batchForbidden},
        {QStringLiteral("sessionAllowAvailable"), tier.sessionScoped},
        // 同一批 `tool_calls` 里的只读调用可以并成一张卡：严格外发与不可批量放行的档位不给。
        {QStringLiteral("batchMergeable"),
         !tier.batchForbidden && !strictEgress &&
             (tier.tier == Tier::LocalRead || tier.tier == Tier::PlatformQuery ||
              tier.tier == Tier::WebSource)},
    };
    if (tier.tier == Tier::PlatformQuery && !strictEgress) {
        // 平台查询卡上写清到底发出去了什么：只发标识，不发文件名与路径。
        card.insert(QStringLiteral("platformNote"),
                    QCoreApplication::translate("AgentApprovalPolicy",
                                                "仅发送 SHA-1 / 项目号，不发送文件名与路径。"));
    }
    return card;
}

QString AutoExecutedRecord::undoKindKey(UndoKind kind) {
    switch (kind) {
    case UndoKind::None: return QStringLiteral("none");
    case UndoKind::BackupRestore: return QStringLiteral("backup_restore");
    case UndoKind::LoaderRollback: return QStringLiteral("loader_rollback");
    case UndoKind::DeleteInstance: return QStringLiteral("delete_instance");
    case UndoKind::DiscardLoaderDir: return QStringLiteral("discard_loader_dir");
    }
    return QStringLiteral("none");
}

UndoKind AutoExecutedRecord::undoKindFromKey(const QString &key) {
    const QString normalized = key.trimmed().toLower();
    if (normalized == QLatin1String("backup_restore")) return UndoKind::BackupRestore;
    if (normalized == QLatin1String("loader_rollback")) return UndoKind::LoaderRollback;
    if (normalized == QLatin1String("delete_instance")) return UndoKind::DeleteInstance;
    if (normalized == QLatin1String("discard_loader_dir")) return UndoKind::DiscardLoaderDir;
    return UndoKind::None;
}

QJsonObject AutoExecutedRecord::toJson() const {
    return QJsonObject{{QStringLiteral("schema"), 1},
                       {QStringLiteral("id"), id},
                       {QStringLiteral("sessionId"), sessionId},
                       {QStringLiteral("instanceId"), instanceId},
                       {QStringLiteral("toolName"), toolName},
                       {QStringLiteral("displayName"), displayName},
                       {QStringLiteral("summary"), summary},
                       {QStringLiteral("undoKind"), undoKindKey(undoKind)},
                       {QStringLiteral("undoHandle"), undoHandle},
                       {QStringLiteral("executedAt"), executedAt.toString(Qt::ISODate)}};
}

AutoExecutedRecord AutoExecutedRecord::fromJson(const QJsonObject &object) {
    AutoExecutedRecord record;
    record.id = object.value(QStringLiteral("id")).toString();
    record.sessionId = object.value(QStringLiteral("sessionId")).toString();
    record.instanceId = object.value(QStringLiteral("instanceId")).toString();
    record.toolName = object.value(QStringLiteral("toolName")).toString();
    record.displayName = object.value(QStringLiteral("displayName")).toString();
    record.summary = object.value(QStringLiteral("summary")).toString();
    record.undoKind = undoKindFromKey(object.value(QStringLiteral("undoKind")).toString());
    record.undoHandle = object.value(QStringLiteral("undoHandle")).toObject();
    record.executedAt = QDateTime::fromString(
        object.value(QStringLiteral("executedAt")).toString(), Qt::ISODate);
    return record;
}

AutoExecutedRecord buildAutoExecutedRecord(const Agent::ToolCall &call,
                                           const AgentToolResult &result,
                                           const QString &sessionId, const QString &instanceId) {
    AutoExecutedRecord record;
    const QString name = AgentToolRegistry::internalName(call.name);
    const AgentToolSpec spec = AgentToolRegistry::find(name);
    record.id = call.id;
    record.sessionId = sessionId;
    record.instanceId = instanceId;
    record.toolName = name;
    record.displayName = spec.displayName.isEmpty() ? name : spec.displayName;
    record.summary = result.summary;
    record.executedAt = QDateTime::currentDateTimeUtc();

    if (name == QStringLiteral("repair.finish")) {
        const QString backupId = result.data.value(QStringLiteral("backupId")).toString();
        if (!backupId.isEmpty()) {
            record.undoKind = UndoKind::BackupRestore;
            record.undoHandle = QJsonObject{
                {QStringLiteral("backupId"), backupId},
                {QStringLiteral("transactionId"),
                 result.data.value(QStringLiteral("transactionId")).toString()}};
        }
    } else if (name == QStringLiteral("resources.install")) {
        const QString backupId = result.data.value(QStringLiteral("backupId")).toString();
        if (!backupId.isEmpty()) {
            record.undoKind = UndoKind::BackupRestore;
            record.undoHandle = QJsonObject{{QStringLiteral("backupId"), backupId}};
        }
    } else if (name == QStringLiteral("play.install")) {
        QString nameOut = result.data.value(QStringLiteral("instanceName")).toString();
        if (nameOut.isEmpty()) {
            nameOut = call.arguments.value(QStringLiteral("instanceName")).toString().trimmed();
        }
        if (!nameOut.isEmpty()) {
            record.undoKind = UndoKind::DeleteInstance;
            QJsonObject handle{{QStringLiteral("instanceName"), nameOut}};
            if (result.data.contains(QStringLiteral("taskId"))) {
                handle.insert(QStringLiteral("taskId"), result.data.value(QStringLiteral("taskId")));
            }
            record.undoHandle = handle;
        }
    } else if (name == QStringLiteral("loader.attach")) {
        const QString recordId = result.data.value(QStringLiteral("recordId")).toString();
        if (!recordId.isEmpty()) {
            record.undoKind = UndoKind::LoaderRollback;
            record.undoHandle = QJsonObject{{QStringLiteral("recordId"), recordId}};
        }
    } else if (name == QStringLiteral("loader.rollback")) {
        const QString preId = result.data.value(QStringLiteral("preRollbackRecordId")).toString();
        if (!preId.isEmpty()) {
            record.undoKind = UndoKind::LoaderRollback;
            record.undoHandle = QJsonObject{{QStringLiteral("recordId"), preId}};
        }
    } else if (name == QStringLiteral("loader.install")) {
        const bool created = result.data.value(QStringLiteral("createdNewDir")).toBool(false);
        QString targetId = result.data.value(QStringLiteral("installedLoaderId")).toString();
        if (targetId.isEmpty()) {
            targetId = result.data.value(QStringLiteral("targetVersionId")).toString();
        }
        if (created && !targetId.isEmpty()) {
            record.undoKind = UndoKind::DiscardLoaderDir;
            record.undoHandle = QJsonObject{
                {QStringLiteral("targetVersionId"), targetId},
                {QStringLiteral("installRecordId"),
                 result.data.value(QStringLiteral("installRecordId")).toString()}};
        }
    }
    return record;
}

bool approvalRequestLooksPersisted(const QJsonObject &object) {
    return object.value(QStringLiteral("schema")).toInt() > 0 &&
           !object.value(QStringLiteral("tool")).toString().isEmpty() &&
           !object.contains(QStringLiteral("approved"));
}

}  // namespace AgentApprovalPolicy
