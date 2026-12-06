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

QString translate(const char *text) {
    return QCoreApplication::translate("AgentApprovalPolicy", text);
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
    // D2 资源安装单列一档：每次一张卡，计划批准与 Auto-safe 都不覆盖。
    if (toolName == QStringLiteral("resources.install")) return Tier::ResourceInstall;
    // 联网工具单独一档：它是唯一实现了"本会话允许此来源"的一档（`AgentWebTools`）。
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
        info.sessionScoped = false;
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
    // 外部 MCP：工具由第三方服务器声明，计划批准也不覆盖。注册表里查不到的工具不算这一类
    // （`AgentToolSpec` 的默认风险就是 `ExternalMcp`），按名字前缀认。
    const bool unregistered = spec.name.isEmpty();
    if (name.startsWith(QStringLiteral("mcp__")) ||
        (!unregistered && spec.risk == AgentRisk::ExternalMcp)) {
        return true;
    }
    // D9 诊断命令：默认关，开了也逐次确认。
    if (name == QStringLiteral("command.diagnose")) return true;
    // D13 新建实例：每次一张卡。
    if (name == QStringLiteral("play.install")) return true;
    // D2 往锁定实例里装资源：每次一张卡（计划批准、会话允许、Auto-safe 都不覆盖）。
    if (name == QStringLiteral("resources.install")) return true;
    // 决定 2 的逐次清单。
    if (name == QStringLiteral("settings.set")) {
        const QString key = argumentText(call, "key");
        return key == QStringLiteral("java.path") || key == QStringLiteral("args.extraJvm");
    }
    if (name == QStringLiteral("fs.write")) return isWorldPath(argumentText(call, "path"));
    if (name == QStringLiteral("backup.restore") || name == QStringLiteral("instance.repairCore")) {
        return true;
    }
    return name == QStringLiteral("loader.install") || name == QStringLiteral("loader.attach") ||
           name == QStringLiteral("loader.rollback");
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
    if (cut > 0) rememberPlayerReason(message, message.left(cut) + QChar(0x3002));
    return message;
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
    // 平台查询只有 `resources.search` 做了会话级放行（同一个会话 + 实例内不再询问）。
    if (name == QStringLiteral("resources.search") && !context.strictEgress) {
        verdict.sessionAllowAvailable = true;
    }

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

    // 1. 技能白名单、只读模式与失败阶段。计划不再在闸上拦：计划不覆盖的写操作落到后面的
    //    逐次确认（决定 2），见第 5b、5c 段。
    if (context.checkWorkflowGate) {
        if (!context.skill.allows(name)) {
            return block(BlockKind::WorkflowGate,
                         QCoreApplication::translate("AgentCompositeToolEngine", "当前模式（%1）不允许调用 %2。")
                             .arg(context.skill.name, name),
                         QCoreApplication::translate("AgentApprovalPolicy", "当前模式下不能执行此操作。"));
        }
        if (context.workflowActive) {
            if (context.skill.readOnly && isWriteRisk(risk)) {
                return block(BlockKind::WorkflowGate,
                             QCoreApplication::translate("AgentCompositeToolEngine", "当前模式（%1）为只读，不能执行写操作。")
                                 .arg(context.skill.name),
                             QCoreApplication::translate("AgentApprovalPolicy", "当前为只读模式，不能修改。"));
            }
            // rollback 是失败后的收尾动作；commit 仍由工具自己要求和验证证据与逐次审批。
            if (name != QStringLiteral("repair.finish")) {
                if (context.workflowStage == AgentWorkflowStage::Failed &&
                    name != QStringLiteral("workflow.finish") && isWriteRisk(risk)) {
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
                        "。现在能做的：用 workflow.amendPlan 交上剩下的步骤（已执行的不动、事务不重开），"
                        "或者 repair.finish 收尾（回滚）。若要改整份计划，先回滚再重新提交。");
                    return block(BlockKind::WorkflowGate, reason,
                                 QCoreApplication::translate("AgentApprovalPolicy", "前面的步骤已失败，暂时不能继续修改。"));
                }
            }
        }
    }

    // 1b. 不在注册表里的工具：白名单（上面那一关）放行之后才按未知工具拒绝。
    if (unregistered) {
        return block(BlockKind::Precondition, translate("未知工具。"), QCoreApplication::translate("AgentApprovalPolicy", "暂不支持此操作。"));
    }

    // 2. D11 的硬阻断由策略表达原因，检测仍留在文件/外发策略里。
    if (context.hasEgressDecision && context.egressDecision == AgentEgressPolicy::Decision::Block) {
        return block(BlockKind::Egress, context.egressReason);
    }

    // 3. 工作区与事务前置条件。控制器只传 workflowActive，子引擎再补活动事务事实。
    if (context.workflowActive && isWorkspaceBoundTool(name) && workspaceId.isEmpty()) {
        return block(BlockKind::Precondition,
                     QCoreApplication::translate("AgentExecutionController", "%1 必须带 workspaceId（写操作只能落到事务工作区）。").arg(name),
                     QCoreApplication::translate("AgentApprovalPolicy", "修复进行中，暂时不能直接修改原实例。"));
    }
    if (context.checkPreconditions) {
        if (name == QStringLiteral("command.diagnose") && !context.diagnoseCommandsEnabled) {
            return block(BlockKind::Precondition,
                         QCoreApplication::translate("AgentCommandTools", "诊断命令默认关闭，需先在智能体设置中开启「允许诊断命令」。"));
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

    // 4. 文件/状态已经是目标态：noop 不是一次写，不弹卡，也不受 Auto-safe 硬禁止影响。
    if (context.operationNoop &&
        (name == QStringLiteral("mods.setEnabled") || name == QStringLiteral("loader.attach"))) {
        return allow();
    }

    // 5. play 模式只有安装要卡；启动已有实例与平台查询都自动。限定在 play 技能下：
    //    主入口就算下发了 `play.*`，也不能凭工具名自动放行（Q11）。
    if (context.skill.id == QStringLiteral("play") &&
        name.startsWith(QStringLiteral("play.")) && name != QStringLiteral("play.install")) {
        return allow();
    }

    // 5b. 始终逐次确认（决定 2）：计划和 Auto-safe 都覆盖不了。
    if (alwaysConfirm(call)) {
        return ask(QCoreApplication::translate(
            "AgentApprovalPolicy", "这个操作不在计划批准与 Auto-safe 的覆盖范围内，每次都要确认。"));
    }

    // 5c. 计划内：计划已批准，而且这次调用的工具名与整份参数就是这一步 → 计划批准覆盖它。
    //     只看写类：只读与外发确认走各自的规则，不受计划影响。
    if (context.planCovers && isWriteRisk(risk)) {
        verdict.planApplied = true;
        return allow();
    }

    // 6. Auto-safe：只担保「同一事务工作区里的改动」与「不碰原实例的事务操作」这两类。
    //    逐次清单在第 5b 段已经变成逐次确认，这里不再判；提交（`repair.finish commit`）不在
    //    其中 —— 没有计划覆盖时它落到第 7 段，弹一张卡，卡上是最终差异。
    if (context.autoSafeEnabled) {
        // `fs.write` 的路径里带 `..` 越出工作区，换参数也绕不过去（§2.1 的硬阻断）。
        if (name == QStringLiteral("fs.write") &&
            argumentText(call, "path").contains(QStringLiteral(".."))) {
            return block(BlockKind::AutoSafeDeny,
                         QCoreApplication::translate("AgentAutoSafe", "路径里带 .. 不在授权范围"),
                         QCoreApplication::translate("AgentApprovalPolicy", "路径超出允许范围。"));
        }
        // 工作区写入：必须落在本事务的工作区里，换个工作区就回到逐次确认（不再硬拒）。
        const bool sameWorkspace =
            !context.autoSafeWorkspaceId.isEmpty() && workspaceId == context.autoSafeWorkspaceId;
        if (sameWorkspace &&
            (isWorkspaceBoundTool(name) || name == QStringLiteral("settings.set"))) {
            verdict.autoSafeApplied = true;
            return allow();
        }
        // 工作区内的启动验证：计进启动次数；目标是原实例的不归 Auto-safe 管。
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
    }

    // 7. 其余工具前置条件与现行特例。
    if (name == QStringLiteral("repair.verify")) return allow();
    if (name == QStringLiteral("repair.finish")) {
        return argumentText(call, "action") == QStringLiteral("rollback") ? allow() : ask();
    }
    if (name == QStringLiteral("workflow.submitPlan")) return context.planReused ? allow() : ask();
    // 改计划也是一张卡：批准的是“剩下这几步具体写什么”，与提交同一道。（#304）
    if (name == QStringLiteral("workflow.amendPlan")) return ask();
    if (name == QStringLiteral("web.search") || name == QStringLiteral("web.fetch")) {
        if (!context.strictEgress && context.webHostSessionAllowed) return allow();
        return ask();
    }
    if (name == QStringLiteral("resources.search")) {
        if (!context.strictEgress && context.modPlatformSessionApproved) return allow();
        return ask();
    }
    if (name == QStringLiteral("mods.analyzeCompatibility") ||
        name == QStringLiteral("mods.verifyFiles")) {
        const bool platformQuery =
            name == QStringLiteral("mods.analyzeCompatibility")
                ? !call.arguments.value(QStringLiteral("offline")).toBool(false)
                : call.arguments.value(QStringLiteral("platform")).toBool(false);
        if (!platformQuery || !context.modHostAvailable) return allow();
        if (!context.strictEgress && context.modPlatformSessionApproved) return allow();
        return ask();
    }
    if (name == QStringLiteral("mods.listVersions") ||
        name == QStringLiteral("mods.resolveProject") ||
        name == QStringLiteral("mods.resolveCompatibleSet")) {
        return ask();
    }
    if (name == QStringLiteral("fs.listNames")) return ask();
    if (isWriteRisk(risk)) return ask();
    if (context.hasEgressDecision &&
        context.egressDecision == AgentEgressPolicy::Decision::Confirm) {
        return ask();
    }
    return allow();
}

Decision decide(const QString &toolName, AgentRisk risk, bool egressNeedsConfirmation) {
    // 方案 P9/P10：`play.*` 只出现在 `play` 技能的白名单里，按工具名特判就等于按模式限定。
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
    return QJsonObject{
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
    };
}

bool approvalRequestLooksPersisted(const QJsonObject &object) {
    return object.value(QStringLiteral("schema")).toInt() > 0 &&
           !object.value(QStringLiteral("tool")).toString().isEmpty() &&
           !object.contains(QStringLiteral("approved"));
}

}  // namespace AgentApprovalPolicy
