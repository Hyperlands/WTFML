/**
 * @file AgentCompositeToolEngine.cpp
 * @brief 子引擎分派、技能闸与结果记账（见 .hpp）。
 */

#include "AgentCompositeToolEngine.hpp"

#include "AgentApprovalPolicy.hpp"

#include <utility>

#include <QCoreApplication>
#include <QDateTime>
#include <QJsonArray>

void AgentCompositeToolEngine::addEngine(AgentToolEngine *engine) {
    if (engine != nullptr && !m_engines.contains(engine)) m_engines.append(engine);
}

AgentToolEngine *AgentCompositeToolEngine::findEngine(const QString &internalName) const {
    for (AgentToolEngine *engine : m_engines) {
        if (engine->handles(internalName)) return engine;
    }
    return nullptr;
}

AgentToolAvailability AgentCompositeToolEngine::currentAvailability() const {
    return m_availability ? m_availability() : AgentToolAvailability{};
}

void AgentCompositeToolEngine::setCompletionSink(AgentToolSink sink) {
    m_sink = std::move(sink);
    for (AgentToolEngine *engine : m_engines) {
        engine->setCompletionSink([this, engine](const Agent::ToolCall &call,
                                                 AgentToolResult result) {
            // 异步工具也能在结果里要一次审批（`play.install` 先查在线列表再弹卡就是这一种）。
            // 这一段与 `invoke()` 里那一趟同义：计划覆盖或 Auto-safe 授权内替用户点「允许」，
            // 其余交回 UI，并记住这一发是哪个引擎在处理。
            bool alreadyObserved = false;
            if (result.status == AgentToolResult::Status::ApprovalRequired) {
                result = applyAllowance(call, result, engine);
                if (result.status == AgentToolResult::Status::ApprovalRequired) {
                    const QString approvalId =
                        result.approval.value(QStringLiteral("approvalId")).toString();
                    if (!approvalId.isEmpty()) {
                        m_approvalOwner.insert(approvalId, engine);
                        m_approvalCalls.insert(approvalId, call);
                        m_approvalRequests.insert(approvalId, result.approval);
                    }
                    if (m_sink) m_sink(call, result);
                    return;
                }
                // 放行之后又是一发异步（`resolveApproval()` 回 Pending）：结果还会从 sink
                // 回来，这一发不往 UI 交。
                if (result.status == AgentToolResult::Status::Pending) return;
                alreadyObserved = !result.data.value(QStringLiteral("autoSafeDenied")).toBool();
            }
            if (!alreadyObserved) observeResult(call, &result);
            if (m_pendingAutoExecuted.remove(call.id) &&
                result.status == AgentToolResult::Status::Ok) {
                notifyAutoExecuted(call, result);
            }
            if (m_workflow != nullptr) m_workflow->recordResult(call, result);
            if (m_sink) m_sink(call, result);
        });
    }
}

void AgentCompositeToolEngine::beginToolBatch() {
    for (AgentToolEngine *engine : std::as_const(m_engines)) {
        if (engine != nullptr) engine->beginToolBatch();
    }
}

void AgentCompositeToolEngine::setSkillLoadState(const QStringList &loadedIds, bool compacted) {
    for (AgentToolEngine *engine : std::as_const(m_engines)) {
        if (engine != nullptr) engine->setSkillLoadState(loadedIds, compacted);
    }
}

void AgentCompositeToolEngine::observeResult(const Agent::ToolCall &call,
                                             AgentToolResult *result) {
    if (m_autoSafe == nullptr || result == nullptr) return;
    // 异步工具尚在 Pending 或待审批时未产生终态，不能提前写审计。
    if (result->status == AgentToolResult::Status::Pending ||
        result->status == AgentToolResult::Status::ApprovalRequired) {
        return;
    }
    if (!m_autoSafe->enabled() && m_autoSafe->audit().value(QStringLiteral("state")).toString() !=
                                      QStringLiteral("active")) {
        return;
    }
    const QString tool = AgentToolRegistry::internalName(call.name);
    const QDateTime now = QDateTime::currentDateTimeUtc();
    if (tool == QStringLiteral("repair.begin") &&
        result->status == AgentToolResult::Status::Ok) {
        const QString transactionId = result->data.value(QStringLiteral("transactionId")).toString();
        const QString workspaceId = result->data.value(QStringLiteral("workspaceId")).toString();
        if (!transactionId.isEmpty()) m_autoSafe->bindTransaction(transactionId, workspaceId);
        m_autoSafe->record(call, *result, 0, now);
        return;
    }
    if (tool == QStringLiteral("repair.verify")) {
        const QJsonObject verification = result->data.value(QStringLiteral("verification")).toObject();
        if (!verification.isEmpty()) m_autoSafe->noteVerification(verification);
        int launches = verification.value(QStringLiteral("runs")).toArray().size();
        if (launches <= 0 && !verification.isEmpty()) {
            launches = qBound(1, call.arguments.value(QStringLiteral("repeat")).toInt(1), 3);
        }
        m_autoSafe->record(call, *result, launches, now);
        return;
    }
    if (tool == QStringLiteral("repair.finish")) {
        const bool committed = result->data.value(QStringLiteral("committed")).toBool();
        const QString state = committed ? QStringLiteral("committed")
                             : result->status == AgentToolResult::Status::Ok
                                 ? QStringLiteral("rolled_back")
                                 : QStringLiteral("failed");
        const QJsonObject audit = m_autoSafe->finish(state, QString(), now);
        result->data.insert(QStringLiteral("autoSafeAudit"), audit);
        result->data.insert(QStringLiteral("autoSafe"),
                            QJsonObject{{QStringLiteral("state"), state},
                                        {QStringLiteral("launches"), m_autoSafe->launchesUsed()}});
        return;
    }
    const AgentToolSpec spec = AgentToolRegistry::find(tool);
    const bool trackable = (spec.risk == AgentRisk::Write || spec.risk == AgentRisk::Destructive ||
                            spec.risk == AgentRisk::Command) &&
                           tool != QStringLiteral("repair.recover") &&
                           !tool.startsWith(QLatin1String("workflow."));
    if (trackable && (!m_autoSafe->transactionId().isEmpty() ||
                      tool == QStringLiteral("backup.create"))) {
        int launches = 0;
        if (tool == QStringLiteral("instance.testLaunch")) {
            launches = result->data.value(QStringLiteral("runs")).toArray().size();
            if (launches <= 0 && result->status == AgentToolResult::Status::Ok) {
                launches = qBound(1, call.arguments.value(QStringLiteral("repeat")).toInt(1), 3);
            }
        } else if (tool == QStringLiteral("mods.bisect")) {
            launches = result->data.value(QStringLiteral("launches")).toInt(0);
            if (launches <= 0) {
                launches = result->data.value(QStringLiteral("steps")).toArray().size();
            }
            if (launches <= 0 && result->status == AgentToolResult::Status::Ok) launches = 1;
        }
        m_autoSafe->record(call, *result, launches, now);
    }
}

void AgentCompositeToolEngine::notifyAutoExecuted(const Agent::ToolCall &call,
                                                  const AgentToolResult &result) const {
    if (!m_autoExecutedSink) return;
    m_autoExecutedSink(AgentApprovalPolicy::buildAutoExecutedRecord(
        call, result, m_autoSafeSessionId, m_autoSafeInstanceId));
}

AgentToolResult AgentCompositeToolEngine::applyAllowance(const Agent::ToolCall &call,
                                                         const AgentToolResult &result,
                                                         AgentToolEngine *engine) {
    if (engine == nullptr) return result;
    const QString internal = AgentToolRegistry::internalName(call.name);
    const AgentToolSpec spec = AgentToolRegistry::find(internal);
    const bool planApproval = internal == QStringLiteral("workflow.submitPlan") ||
                              internal == QStringLiteral("workflow.amendPlan");
    const bool approvable = planApproval || spec.risk == AgentRisk::Write ||
                            spec.risk == AgentRisk::Destructive ||
                            spec.risk == AgentRisk::Command;
    // 只读（计划提交/修订除外）、外发读与外部 MCP 不归复合层替点「允许」：它们各自按策略判。
    if (!approvable) return result;
    // 预算确认卡（`repair.begin` 批到的预算超过自动上限）与「验证没过仍要提交」的卡不在计划批准与
    // Auto-safe 的覆盖范围：前者花的是真盘空间，后者是用户自己的判断，都得用户自己点头。
    // 切档重算（`pendingApprovalAllowsNow`）同样不替点。
    if (result.approval.value(QStringLiteral("budgetRequiresConfirm")).toBool() ||
        result.approval.value(QStringLiteral("requiresUserConfirm")).toBool()) {
        AgentToolResult pending = result;
        pending.approval.insert(QStringLiteral("autoSafeReason"),
                                result.approval.value(QStringLiteral("budgetRequiresConfirm")).toBool()
                                    ? QCoreApplication::translate("AgentCompositeToolEngine",
                                                                  "本次事务预算超过自动上限，需要确认。")
                                    : QCoreApplication::translate("AgentCompositeToolEngine",
                                                                  "验证未通过，确认后才能提交。"));
        return pending;
    }
    const AgentApprovalPolicy::Context context = policyContext(call, false);
    const AgentApprovalPolicy::Verdict verdict = AgentApprovalPolicy::decide(call, context);
    if (verdict.action == AgentApprovalPolicy::Action::AskUser) {
        AgentToolResult pending = result;
        // 自动审批/完全访问下因底线或范围外退回逐次确认时，把原因附到卡上。
        const bool showReason = context.autoSafeEnabled ||
                                context.permissionMode != AgentPermissionMode::Ask;
        if (!verdict.reason.isEmpty() && showReason) {
            pending.approval.insert(QStringLiteral("autoSafeReason"), verdict.reason);
        }
        return pending;
    }
    if (verdict.action == AgentApprovalPolicy::Action::Block) {
        if (verdict.blockKind != AgentApprovalPolicy::BlockKind::AutoSafeDeny &&
            !context.autoSafeEnabled) {
            return result;
        }
        const QString approvalId = result.approval.value(QStringLiteral("approvalId")).toString();
        if (!approvalId.isEmpty()) engine->discardApproval(approvalId);
        AgentToolResult denied;
        denied.status = AgentToolResult::Status::Error;
        denied.summary = QCoreApplication::translate("AgentCompositeToolEngine",
                                                     "Auto-safe 拒绝：%1")  // i18n-ignore
                             .arg(verdict.reason);
        denied.error.kind = Agent::ErrorKind::ToolError;
        denied.error.message = denied.summary;
        denied.data = QJsonObject{{QStringLiteral("errorCode"),
                                   QStringLiteral("permission_denied")},
                                  {QStringLiteral("autoSafeDenied"), true},
                                  {QStringLiteral("cardReason"), verdict.playerReason},
                                  {QStringLiteral("autoSafeReason"), verdict.reason}};
        if (m_autoSafe != nullptr && m_autoSafe->enabled()) {
            m_autoSafe->record(call, denied, 0, QDateTime::currentDateTimeUtc());
        }
        return denied;
    }
    const QString approvalId = result.approval.value(QStringLiteral("approvalId")).toString();
    AgentToolResult resolved = engine->resolveApproval(approvalId, true);
    if (resolved.status != AgentToolResult::Status::Pending) {
        observeResult(call, &resolved);
    }
    if (verdict.fullAccessApplied) {
        if (resolved.status == AgentToolResult::Status::Pending) {
            if (!call.id.isEmpty()) m_pendingAutoExecuted.insert(call.id);
        } else if (resolved.status == AgentToolResult::Status::Ok) {
            notifyAutoExecuted(call, resolved);
        }
    }
    return resolved;
}

bool AgentCompositeToolEngine::handles(const QString &internalName) const {
    return findEngine(internalName) != nullptr;
}

bool AgentCompositeToolEngine::allowsResultReuse(const Agent::ToolCall &call) const {
    return m_workflow == nullptr || !m_workflow->requiresPlan() ||
           !m_workflow->stepAllows(AgentToolRegistry::internalName(call.name));
}

bool AgentCompositeToolEngine::allowsConcurrentRead(const Agent::ToolCall &call) const {
    // 分派到哪个子引擎就问哪个：单槽引擎（模组引擎的写任务 / 二分）自己回 false。
    const AgentToolEngine *engine = findEngine(AgentToolRegistry::internalName(call.name));
    return engine != nullptr && engine->allowsConcurrentRead(call);
}

QJsonArray AgentCompositeToolEngine::engineSchemas() const {
    QJsonArray result;
    for (const AgentToolEngine *engine : m_engines) {
        for (const QJsonValue &value : engine->schemas()) result.append(value);
    }
    return result;
}

QJsonArray AgentCompositeToolEngine::schemas() const {
    QJsonArray result;
    const AgentSkill skill = m_workflow != nullptr ? m_workflow->skill() : AgentSkill{};
    const AgentToolAvailability availability = currentAvailability();
    for (const QJsonValue &value : engineSchemas()) {
        const QJsonObject tool = value.toObject();
        const QJsonObject function = tool.value(QStringLiteral("function")).toObject();
        const QString wire = function.value(QStringLiteral("name")).toString();
        const QString internal = AgentToolRegistry::internalName(wire);
        if (!skill.allows(internal)) continue;
        // 服务端会话没有客户端实例：需要实例的工具在这里永远只会回「会话尚未锁定实例」，
        // 不如不下发；模型硬调时 invoke() 会说清该用哪几个。
        if (!AgentToolRegistry::availableInSession(internal, availability)) continue;
        // #317 工具定义压缩：发给模型的那一份去掉纯校验用的长度/下限约束。
        // 只改注册表里有的内置工具；MCP 工具的 schema 由第三方服务器声明，原样下发。
        // 本地校验照旧用 `spec.schema`（完整），见 `AgentToolRegistry::validateArguments()`。
        if (AgentToolRegistry::find(internal).name == internal) {
            const QJsonObject parameters =
                function.value(QStringLiteral("parameters")).toObject();
            QJsonObject filteredFunction = function;
            filteredFunction.insert(QStringLiteral("parameters"),
                                    AgentToolRegistry::modelSchema(parameters));
            QJsonObject filteredTool = tool;
            filteredTool.insert(QStringLiteral("function"), filteredFunction);
            result.append(filteredTool);
            continue;
        }
        result.append(value);
    }
    return result;
}

AgentApprovalPolicy::Context AgentCompositeToolEngine::policyContext(const Agent::ToolCall &call,
                                                                     bool workflowGate) const {
    AgentApprovalPolicy::Context context;
    context.sessionId = m_autoSafeSessionId;
    context.instanceId = m_autoSafeInstanceId;
    context.strictEgress = m_strictEgress;
    context.permissionMode = m_permissionMode;
    context.skill = m_workflow != nullptr ? m_workflow->skill() : AgentSkill{};
    context.checkWorkflowGate = workflowGate;
    context.workflowActive = workflowGate && m_workflow != nullptr && m_workflow->active();
    context.workflowStage =
        m_workflow != nullptr ? m_workflow->stage() : AgentWorkflowStage::Collect;
    // 失败原因是“哪一步 + 失败摘要”：闸门拒绝时模型得知道是哪一步，才能只改那之后的部分（#304）。
    if (m_workflow != nullptr && m_workflow->stage() == AgentWorkflowStage::Failed) {
        context.workflowFailure = m_workflow->failureReason();
    }
    context.autoSafeEnabled = m_autoSafe != nullptr && m_autoSafe->enabled();
    context.autoSafeWorkspaceId = context.autoSafeEnabled ? m_autoSafe->workspaceId() : QString();
    context.checkPreconditions = false;
    // 计划内：计划已批准，而且这次调用的工具名与**整份参数**就是当前这一步（`$from` 字段已经
    // 由执行控制器换成真值 —— 换不出来时它不会派发到这里）。
    context.planCovers =
        m_workflow != nullptr &&
        m_workflow->planCovers(AgentToolRegistry::internalName(call.name), call.arguments);
    // 原地重发同一步且还有重试次数：失败阶段那道闸放行（#A8）。
    context.stepRetryAvailable =
        m_workflow != nullptr &&
        m_workflow->stepRetryAvailable(AgentToolRegistry::internalName(call.name), call.arguments);
    return context;
}

AgentCompositeToolEngine::GateDecision AgentCompositeToolEngine::gate(
    const Agent::ToolCall &call) const {
    // 白名单、只读与失败阶段由统一审批入口判断；这里只保留结果映射。
    // 顺手把判闸用的 `context` 交回调用方，`invoke()` 按它定错误码，不再重判一遍。
    GateDecision decision;
    Agent::ToolCall routed = call;
    routed.name = AgentToolRegistry::internalName(call.name);
    const AgentApprovalPolicy::Context context = policyContext(routed, true);
    const AgentApprovalPolicy::Verdict verdict = AgentApprovalPolicy::decide(routed, context);
    decision.context = context;
    if (verdict.action == AgentApprovalPolicy::Action::Block &&
        verdict.blockKind == AgentApprovalPolicy::BlockKind::WorkflowGate) {
        decision.reason = verdict.reason;
    }
    return decision;
}

namespace {

/// gate() 拦截按原因分码。拦与不拦由 `AgentApprovalPolicy::decide()` 决定，这里只挑码：
/// 当前会话根本不支持（技能白名单外、只读会话里的写）→ `unsupported_operation`；
/// 计划未批 / 步序不符 / 工作流已失败 → `missing_required_context`（补上下一步就能接着调）。
QString workflowGateErrorCode(const QString &internalName,
                              const AgentApprovalPolicy::Context &context) {
    const AgentRisk risk = AgentToolRegistry::find(internalName).risk;
    const bool writeRisk = risk == AgentRisk::Write || risk == AgentRisk::Destructive ||
                           risk == AgentRisk::Command || risk == AgentRisk::ExternalMcp;
    if (!context.skill.allows(internalName)) return QStringLiteral("unsupported_operation");
    if (context.skill.readOnly && writeRisk) return QStringLiteral("unsupported_operation");
    return QStringLiteral("missing_required_context");
}

}  // namespace

AgentToolResult AgentCompositeToolEngine::invoke(const Agent::ToolCall &call) {
    // Auto-safe 实时复核：每次工具调用前先确认这面授权还落在同一条会话、同一个实例上。
    // 换会话 / 换实例当场失效，下一次写工具照旧要逐次审批 —— 不再只在开关那一刻判一次。
    if (m_autoSafe != nullptr && m_autoSafe->enabled()) {
        m_autoSafe->revalidate(m_autoSafeSessionId, m_autoSafeInstanceId);
    }
    // 事务与工作区取自本处置的任务状态：每次调用前现查一次刷新，先 repair.begin 再开
    // Auto-safe 也拿得到工作区；事务收尾后来源回空，绑定跟着清掉，下一次写就重新拒。
    if (m_autoSafe != nullptr && m_autoSafe->enabled() && m_transactionSource) {
        const QPair<QString, QString> transaction = m_transactionSource();
        m_autoSafe->bindTransaction(transaction.first, transaction.second);
    }
    Agent::ToolCall routed = call;
    routed.name = AgentToolRegistry::internalName(call.name);
    AgentToolEngine *engine = findEngine(routed.name);
    if (engine == nullptr) {
        AgentToolResult result;
        result.status = AgentToolResult::Status::Error;
        result.summary = QCoreApplication::translate("AgentCompositeToolEngine", "未知工具。");
        result.error.kind = Agent::ErrorKind::ToolError;
        result.error.message = result.summary;
        result.data = QJsonObject{{QStringLiteral("errorCode"),
                                   QStringLiteral("unsupported_operation")}};
        return result;
    }
    // 可用性先于阶段闸：这一发在本会话里根本用不了，不必先判计划、也不必弹审批。
    const AgentToolAvailability availability = currentAvailability();
    if (!AgentToolRegistry::availableInSession(routed.name, availability)) {
        AgentToolResult result;
        result.status = AgentToolResult::Status::Error;
        if (availability.inGameTurn) {
            result.summary = QCoreApplication::translate(
                                 "AgentCompositeToolEngine",
                                 "游戏内提问只答不改，这一回合不提供这个工具：%1。改动要等玩家退出游戏后在启动器里做。")
                                 .arg(routed.name);
        } else if (availability.serverSession) {
            result.summary = QCoreApplication::translate(
                                 "AgentCompositeToolEngine",
                                 "服务端会话没有客户端实例，该工具不可用：%1。服务端证据请使用 logs.* / crash.* / diagnostics.crashSnapshot。")
                                 .arg(routed.name);
        } else {
            result.summary = QCoreApplication::translate(
                                 "AgentCompositeToolEngine",
                                 "这个会话关联的是客户端实例，服务端工具不可用：%1。服务端概况要在服务端会话里查。")
                                 .arg(routed.name);
        }
        result.error.kind = Agent::ErrorKind::ToolError;
        result.error.message = result.summary;
        result.data = QJsonObject{
            {QStringLiteral("unavailable"), true},
            {QStringLiteral("scope"),
             availability.inGameTurn
                 ? QStringLiteral("in-game")
                 : (availability.serverSession ? QStringLiteral("instance")
                                               : QStringLiteral("server"))},
            {QStringLiteral("serverSession"), availability.serverSession},
            {QStringLiteral("inGameTurn"), availability.inGameTurn},
            {QStringLiteral("errorCode"), availability.inGameTurn
                                              ? QStringLiteral("unsupported_operation")
                                              : QStringLiteral("missing_required_context")}};
        if (m_workflow != nullptr) m_workflow->recordResult(routed, result);
        return result;
    }
    // 越界判断先于阶段闸：只回「不提供」的引擎自己答复，别再被改写成 `missing_required_context`。
    const GateDecision gated = engine->passesWorkflowGate() ? gate(routed) : GateDecision{};
    if (!gated.reason.isEmpty()) {
        AgentToolResult result;
        result.status = AgentToolResult::Status::Error;
        result.summary = gated.reason;
        result.error.kind = Agent::ErrorKind::ToolError;
        result.error.message = gated.reason;
        // 提示里写清下一步：未批就先提交计划等批准，已失败就重新提交计划；这个码不封口，
        // 模型补上那一步之后同一个调用还能接着走。
        result.data = QJsonObject{{QStringLiteral("blockedByWorkflow"), true}};
        result.data.insert(QStringLiteral("errorCode"),
                           workflowGateErrorCode(routed.name, gated.context));
        if (m_workflow != nullptr) m_workflow->recordResult(routed, result);
        return result;
    }
    const AgentToolResult raw = engine->invoke(routed);
    if (raw.status == AgentToolResult::Status::Pending) return raw;  // 结果从 sink 回来
    if (raw.status == AgentToolResult::Status::ApprovalRequired) {
        // Auto-safe 授权的写/启动工具在这里替用户点"允许"；范围外的仍旧交给 UI。
        const AgentToolResult result = applyAllowance(routed, raw, engine);
        if (result.status == AgentToolResult::Status::ApprovalRequired) {
            const QString approvalId = result.approval.value(QStringLiteral("approvalId")).toString();
            if (!approvalId.isEmpty()) {
                m_approvalOwner.insert(approvalId, engine);
                m_approvalCalls.insert(approvalId, routed);
                m_approvalRequests.insert(approvalId, result.approval);
            }
            return result;
        }
        if (result.status == AgentToolResult::Status::Pending ||
            result.data.value(QStringLiteral("autoSafeDenied")).toBool()) return result;
        if (m_workflow != nullptr && !routed.name.startsWith(QStringLiteral("workflow."))) {
            m_workflow->recordResult(routed, result);
        }
        return result;
    }
    AgentToolResult result = raw;
    observeResult(routed, &result);
    if (m_workflow != nullptr) m_workflow->recordResult(routed, result);
    return result;
}

AgentToolResult AgentCompositeToolEngine::resolveApproval(const QString &approvalId,
                                                          bool approved) {
    return resolveApprovalInternal(approvalId, approved, false);
}

bool AgentCompositeToolEngine::pendingApprovalAllowsNow(const QString &approvalId) const {
    if (approvalId.isEmpty() || !m_approvalOwner.contains(approvalId)) return false;
    // 预算确认卡与「验证没过仍要提交」的卡不随切档自动放行：换档位不改变「这次要占多少盘」，
    // 也不替用户改「没验证过也提交」这个判断。
    const QJsonObject stored = m_approvalRequests.value(approvalId);
    if (stored.value(QStringLiteral("budgetRequiresConfirm")).toBool() ||
        stored.value(QStringLiteral("requiresUserConfirm")).toBool()) {
        return false;
    }
    const Agent::ToolCall call = m_approvalCalls.value(approvalId);
    if (call.name.isEmpty()) return false;
    AgentApprovalPolicy::Context context = policyContext(call, false);
    const QString internal = AgentToolRegistry::internalName(call.name);
    // 平台查询能弹出审批卡就说明宿主已接入；不置 true 时 `mods.analyzeCompatibility` /
    // `mods.verifyFiles` 会误按「未接平台」直接放行，连严格外发都会漏放。
    if (internal == QStringLiteral("mods.analyzeCompatibility") ||
        internal == QStringLiteral("mods.verifyFiles")) {
        context.modHostAvailable = true;
    }
    // 没出现过的网址：切到自动审批也不放行，只有完全访问放行。
    context.webUrlUnseen = stored.value(QStringLiteral("webUrlUnseen")).toBool();
    // 外发只读卡要按**现在的** `m_strictEgress` 与 `m_permissionMode` 重算外发结论：
    // 直接照抄建卡当时存的 `decision == "confirm"` 会让切档 / 关严格外发永远放行不了只读卡。
    const QJsonObject egress = m_approvalRequests.value(approvalId)
                                   .value(QStringLiteral("egress"))
                                   .toObject();
    if (!egress.isEmpty()) {
        const QString decision = egress.value(QStringLiteral("decision")).toString();
        const QString kindText = egress.value(QStringLiteral("kind")).toString();
        AgentEgressPolicy::Kind kind = AgentEgressPolicy::Kind::OtherText;
        if (decision == QLatin1String("block")) {
            context.hasEgressDecision = true;
            context.egressDecision = AgentEgressPolicy::Decision::Block;
            context.egressReason = egress.value(QStringLiteral("reason")).toString();
        } else if (AgentEgressPolicy::kindFromKey(kindText, &kind)) {
            AgentEgressPolicy::Request request;
            request.kind = kind;
            request.toolName = internal;
            request.strictMode = m_strictEgress;
            request.autoApproveReads = m_permissionMode != AgentPermissionMode::Ask;
            const AgentEgressPolicy::Result evaluated = AgentEgressPolicy::evaluate(request);
            context.hasEgressDecision = true;
            context.egressDecision = evaluated.decision;
            context.egressReason = evaluated.reason;
        }
    }
    return AgentApprovalPolicy::decide(call, context).action == AgentApprovalPolicy::Action::Allow;
}

AgentToolResult AgentCompositeToolEngine::resolveSessionApproval(const QString &approvalId) {
    return resolveApprovalInternal(approvalId, true, true);
}

AgentToolResult AgentCompositeToolEngine::resolveApprovalInternal(const QString &approvalId,
                                                                 bool approved,
                                                                 bool sessionScope) {
    AgentToolEngine *engine = m_approvalOwner.take(approvalId);
    m_approvalRequests.remove(approvalId);
    if (engine == nullptr) {
        AgentToolResult result;
        result.status = AgentToolResult::Status::Error;
        result.summary = QCoreApplication::translate("AgentCompositeToolEngine", "审批请求已失效。");
        result.error.kind = Agent::ErrorKind::ToolError;
        result.error.message = result.summary;
        // 这张卡要么已经决定过、要么随取消/换会话一起作废了：与活动事务冲突同一类，重放同一张卡没有意义。
        result.data = QJsonObject{{QStringLiteral("errorCode"),
                                   QStringLiteral("transaction_conflict")}};
        return result;
    }
    const Agent::ToolCall call = m_approvalCalls.take(approvalId);
    AgentToolResult result = sessionScope ? engine->resolveSessionApproval(approvalId)
                                          : engine->resolveApproval(approvalId, approved);
    if (result.status == AgentToolResult::Status::Pending) return result;
    observeResult(call, &result);
    // 审批通过后的只读结果也带证据：照样记账，否则完成闸会漏掉这一条。
    if (m_workflow != nullptr && !call.name.isEmpty() && !call.name.startsWith(QStringLiteral("workflow."))) {
        m_workflow->recordResult(call, result);
    }
    return result;
}

void AgentCompositeToolEngine::cancelPending() {
    m_approvalOwner.clear();
    m_approvalCalls.clear();
    m_approvalRequests.clear();
    m_pendingAutoExecuted.clear();
    for (AgentToolEngine *engine : m_engines) engine->cancelPending();
}

bool AgentCompositeToolEngine::committing() const {
    for (const AgentToolEngine *engine : m_engines) {
        if (engine->committing()) return true;
    }
    return false;
}
