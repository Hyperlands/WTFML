/**
 * @file AgentExecutionControllerState.cpp
 * @brief `AgentExecutionController` 的证据、阶段、预算与跨重启状态（见 .hpp）。
 *
 * 这一份只动账本：处置状态、证据复用、阶段名与状态行、按工具计的预算、两个内置工具
 * 的 schema。工具调用本身在 `AgentExecutionController.cpp`。
 */

#include "AgentExecutionController.hpp"

#include "AgentCrashSnapshot.hpp"
#include "AgentSkill.hpp"
#include "AgentSkillLibrary.hpp"

#include <QCoreApplication>
#include <QDateTime>
#include <QJsonArray>
#include <QJsonObject>
#include <QStringList>

namespace {

QJsonObject objectSchema(const QStringList &required, const QJsonObject &properties) {
    return QJsonObject{{QStringLiteral("type"), QStringLiteral("object")},
                       {QStringLiteral("required"), QJsonArray::fromStringList(required)},
                       {QStringLiteral("properties"), properties},
                       {QStringLiteral("additionalProperties"), false}};
}

QJsonObject stringField(int maxLength) {
    return QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                       {QStringLiteral("maxLength"), maxLength}};
}

AgentExecutionController::Phase phaseFromName(const QString &stage) {
    using P = AgentExecutionController::Phase;
    if (stage == QStringLiteral("diagnosing")) return P::Diagnosing;
    if (stage == QStringLiteral("solution_ready")) return P::SolutionReady;
    if (stage == QStringLiteral("blocked")) return P::Blocked;
    if (stage == QStringLiteral("verifying")) return P::Verifying;
    if (stage == QStringLiteral("completed")) return P::Completed;
    if (stage == QStringLiteral("failed")) return P::Failed;
    return P::Collecting;
}

/// 上一步是已知的写工具时，这次采集是否仍可能看到新信息。只列能证明无关的组合；
/// 其它一律按“受影响”处理，宁可多采一次，不拿旧证据下结论。
bool collectAffectedByChange(const QString &collectTool, const QString &changeTool) {
    if (changeTool == QStringLiteral("mods.setEnabled") ||
        changeTool == QStringLiteral("mods.installFix") ||
        changeTool == QStringLiteral("mods.remove")) {
        return !(collectTool == QStringLiteral("loader.inspect") ||
                 collectTool == QStringLiteral("java.list") ||
                 collectTool == QStringLiteral("instance.integrity"));
    }
    if (changeTool == QStringLiteral("settings.set")) {
        return !(collectTool == QStringLiteral("mods.list") ||
                 collectTool == QStringLiteral("mods.analyzeCompatibility") ||
                 collectTool == QStringLiteral("loader.inspect") ||
                 collectTool == QStringLiteral("instance.integrity"));
    }
    return true;
}

}  // namespace

void AgentExecutionController::setRepairState(const QString &sessionId,
                                            AgentRepairState::State state,
                                            std::function<QString()> fingerprint) {
    // 换会话 = 另一次处置（#221 第 4 项）：状态上记着它属于哪个会话，对不上就把证据丢掉。
    // 调用方本该给 fresh()，这里再兜一层 —— 传进来一份旧状态也不会让本会话复用
    // 上一个会话的证据。旧文件没有这个字段，按"归属不明"处理，不清。
    if (!state.sessionId.isEmpty() && !sessionId.isEmpty() && state.sessionId != sessionId) {
        state.evidence.clear();
        state.sessionId = sessionId;
    }
    m_repairState = state;
    m_fingerprint = std::move(fingerprint);
    m_lastStateChangeFingerprint.clear();
    if (m_repairState.requiredMilestone.isEmpty() && !m_repairState.diagnosis.isEmpty()) {
        // 有诊断结论但还没定验证目标：按故障类型补上（重启之后也能算回来）。
        m_repairState.requiredMilestone = AgentRepairState::milestoneForFault(
            AgentRepairState::faultTypeOf(m_repairState.diagnosis),
            m_repairState.diagnosis.value(QStringLiteral("stage")).toString());
    }
    // 计划批准不跨重启：盘上那一份只作记录，读回来既不算已批准，也不算工作流当前阶段。
    if (!m_repairState.plan.isEmpty()) {
        m_repairState.plan.approved = false;
        m_repairState.plan.workflowStage = QStringLiteral("restored");
    }
    // 已执行步骤留下的 id 类结果跟着状态一起读回来：重启后 `$from` 引用不至于断档（阶段 C）。
    m_stepResults.clear();
    for (auto it = m_repairState.plan.stepOutputs.constBegin();
         it != m_repairState.plan.stepOutputs.constEnd(); ++it) {
        bool ok = false;
        const int index = it.key().toInt(&ok);
        if (!ok || index < 0) continue;
        m_stepResults.append(AgentPlanArguments::StepResult{index, it.value().toObject()});
    }
    // 工作流里没有这份计划，`syncPlanRecord()` 不能把它清掉。
    m_planSynced = false;
    // P6（Q8）：从盘上读回的阶段映射到内存阶段，避免第一个只读工具把盘上的 stage 覆盖成 collecting。
    m_phase = phaseFromName(m_repairState.stage);
    if (m_repairState.isValid()) m_started = true;
}

QString AgentExecutionController::crashNoticeText(bool isNew) {
    if (isNew) {
        return QCoreApplication::translate(
            "AgentController", "检测到新的崩溃，已按新问题处理；之前的对话保留。");
    }
    return QCoreApplication::translate("AgentController", "已按崩溃急救流程处理。");
}

bool AgentExecutionController::observeCrashDetection(const QString &internal,
                                                     const Agent::ToolCall &routed,
                                                     AgentToolResult &result) {
    if (result.status != AgentToolResult::Status::Ok || result.data.contains(QStringLiteral("serverId"))) return false;
    const bool isCrashDiag = internal == QStringLiteral("diagnostics.crash");
    if (!isCrashDiag && internal != QStringLiteral("diagnostics.crashSnapshot")) return false;
    // 事务工作区里的测试启动/验证崩溃不写 crashKey、不算新的崩溃。
    if (!routed.arguments.value(QStringLiteral("workspaceId")).toString().trimmed().isEmpty() ||
        !result.data.value(QStringLiteral("workspaceId")).toString().trimmed().isEmpty()) {
        return false;
    }
    const QJsonObject source = result.data.value(QStringLiteral("source")).toObject();
    const bool crashDetected =
        result.data.contains(QStringLiteral("crashDetected"))
            ? result.data.value(QStringLiteral("crashDetected")).toBool()
            : isCrashDiag
                  ? (result.data.value(QStringLiteral("abnormal")).toBool() ||
                     result.data.value(QStringLiteral("crashed")).toBool())
                  : (!source.value(QStringLiteral("reportId")).toString().isEmpty() ||
                     !result.data.value(QStringLiteral("crash")).toObject()
                          .value(QStringLiteral("exception")).toString().isEmpty() ||
                     !result.data.value(QStringLiteral("matchedRules")).toArray().isEmpty() ||
                     result.data.value(QStringLiteral("fabricResolution")).toObject()
                         .value(QStringLiteral("detected")).toBool());
    if (!crashDetected) return false;

    QString instanceId = result.data.value(QStringLiteral("instanceId")).toString().trimmed();
    if (instanceId.isEmpty()) {
        instanceId = result.data.value(QStringLiteral("instance")).toObject()
                         .value(QStringLiteral("instanceId")).toString().trimmed();
    }
    if (instanceId.isEmpty()) instanceId = m_repairState.instanceId;
    if (instanceId.isEmpty()) return false;
    if (!m_repairState.instanceId.isEmpty() && instanceId != m_repairState.instanceId) return false;

    QString reportId = source.value(QStringLiteral("reportId")).toString().trimmed();
    if (reportId.isEmpty()) reportId = result.data.value(QStringLiteral("reportId")).toString().trimmed();
    QDateTime crashTime;
    for (const QString &raw : {result.data.value(QStringLiteral("crashAt")).toString(),
                               source.value(QStringLiteral("modifiedAt")).toString(),
                               result.data.value(QStringLiteral("exitedAt")).toString()}) {
        const QDateTime parsed = raw.isEmpty() ? QDateTime() : QDateTime::fromString(raw, Qt::ISODate);
        if (parsed.isValid()) {
            crashTime = parsed.toUTC();
            break;
        }
    }
    const QString key = AgentCrashSnapshot::crashKey(
        instanceId, reportId, crashTime.isValid() ? crashTime : QDateTime::currentDateTimeUtc());
    if (key.isEmpty()) return false;

    if (m_repairState.crashKey.isEmpty()) {
        // 会话内首次发现崩溃：并入当前处置、保留计划与证据。系统提示与工具列表不变，
        // crash-rescue / repair-plan 由调用方附在这条工具结果上（#317 E3）。
        m_repairState.crashKey = key;
        if (crashTime.isValid()) m_repairState.crashAt = crashTime.toString(Qt::ISODate);
        if (onRepairStateChanged) onRepairStateChanged(m_repairState);
        if (onCrashDetected) onCrashDetected(key, false);
        return true;
    }
    if (m_repairState.crashKey == key) return false;

    const QDateTime incidentStart =
        QDateTime::fromString(m_repairState.incidentStartedAt, Qt::ISODate).toUTC();
    const QDateTime currentCrashAt =
        QDateTime::fromString(m_repairState.crashAt, Qt::ISODate).toUTC();
    // 更晚的新崩溃须同时晚于 incidentStartedAt 与当前崩溃时间，未记 crashAt 时退回只比前者。
    const bool afterIncident =
        crashTime.isValid() && incidentStart.isValid() && crashTime > incidentStart;
    const bool afterCurrent =
        !currentCrashAt.isValid() || (crashTime.isValid() && crashTime > currentCrashAt);
    if (afterIncident && afterCurrent) {
        // 不同且更晚的崩溃：本回合不重置，只标 newCrash=true，由外层在回合结束时处理。
        result.data.insert(QStringLiteral("newCrash"), true);
        if (onCrashDetected) onCrashDetected(key, true);
        return false;
    }
    // 卡片路径拿不到报告时用 `exit@` 建的会话，会话内检测拿到报告文件名后补写，判重以补写后为准。
    if (AgentCrashSnapshot::isExitFallbackKey(m_repairState.crashKey) &&
        !AgentCrashSnapshot::isExitFallbackKey(key)) {
        m_repairState.crashKey = key;
        if (crashTime.isValid()) m_repairState.crashAt = crashTime.toString(Qt::ISODate);
        if (onRepairStateChanged) onRepairStateChanged(m_repairState);
    }
    return false;
}

// 仅在没有 AgentController 的场合（核心测试、评测程序）起作用；
// 主程序由 AgentController::applyNewIncidentFromTool() 先重置并清掉 m_pendingNewIncident。
void AgentExecutionController::applyPendingNewIncident() {
    m_pendingNewIncident = false;
    // 只有一种会话：`startNewIncident` 只重置处置，不再切技能（#317 E3）。
    if (m_workflow != nullptr) m_workflow->reset();
    const QString sessionId = m_repairState.sessionId;
    const QString instanceId = m_repairState.instanceId;
    const QString skillId =
        m_workflow != nullptr ? m_workflow->skill().id : m_repairState.skill;
    const AgentRepairState::State previous = m_repairState;
    beginIncident();
    m_repairState = AgentRepairState::fresh(
        sessionId, instanceId, skillId,
        QString::fromLatin1(AgentRepairState::Reason::kUserNewProblem));
    // 写入流水与认领记录跨处置沿用（#300）：换一次事故不撤销这个会话已经写下的文件。
    AgentRepairState::carryOverSessionWrites(&m_repairState, previous);
    if (onRepairStateChanged) onRepairStateChanged(m_repairState);
}

void AgentExecutionController::setStage(const QString &stage) {
    if (m_repairState.stage == stage) return;
    m_repairState.stage = stage;
    if (onRepairStateChanged) onRepairStateChanged(m_repairState);
}

void AgentExecutionController::noteTransaction(const QString &transactionId) {
    // 只引用 `AgentRepairTransaction`：过不了 `validId()` 的 id（工作区 id、loader 记录 id）
    // 一律不收，免得别的 id 混进事务字段。
    if (!AgentRepairTransactionStore::validId(transactionId)) return;
    if (m_repairState.transactionId == transactionId) return;
    m_repairState.transactionId = transactionId;
    if (onRepairStateChanged) onRepairStateChanged(m_repairState);
}

void AgentExecutionController::setRequiredMilestone(const QString &milestone) {
    if (m_repairState.requiredMilestone == milestone) return;
    m_repairState.requiredMilestone = milestone;
    if (onRepairStateChanged) onRepairStateChanged(m_repairState);
}

bool AgentExecutionController::milestoneReached() const {
    if (m_repairState.requiredMilestone.isEmpty()) return false;
    // 只有"达到或超过"才算：进程起来 < 主菜单 < 进入世界。`instance.testLaunch` 只认这三档；
    // 资源加载完成 / 持续运行 / 渲染就绪没有观测手段，验证目标不会落在它们上面。
    static const QStringList order{QStringLiteral("process_started"), QStringLiteral("main_menu"),
                                   QStringLiteral("world_loaded")};
    const int required = order.indexOf(m_repairState.requiredMilestone);
    const int reached = order.indexOf(m_repairState.reachedMilestone);
    if (m_repairState.reachedMilestone.isEmpty()) return false;
    if (required < 0 || reached < 0) return m_repairState.reachedMilestone == m_repairState.requiredMilestone;
    return reached >= required;
}

QJsonObject AgentExecutionController::verificationJson() const {
    return QJsonObject{{QStringLiteral("requiredMilestone"), m_repairState.requiredMilestone},
                       {QStringLiteral("reachedMilestone"), m_repairState.reachedMilestone},
                       {QStringLiteral("satisfied"), milestoneReached()},
                       {QStringLiteral("incidentId"), m_repairState.incidentId}};
}

void AgentExecutionController::recordEvidence(const Agent::ToolCall &call,
                                             const AgentToolResult &result,
                                             const QString &internal) {
    if (!AgentRepairState::isCollectTool(internal)) return;
    if (result.status != AgentToolResult::Status::Ok) return;
    AgentRepairState::Evidence evidence;
    evidence.key = signatureOf(call);
    evidence.tool = internal;
    evidence.fingerprint = m_fingerprint ? m_fingerprint() : QString();
    evidence.summary = result.summary.left(300);
    evidence.capturedAt = QDateTime::currentDateTimeUtc().toString(Qt::ISODate);
    evidence.data = result.data;  // 只在内存里：`$from` 引用复用的步骤时要用完整 data
    for (const QJsonValue &value : result.data.value(QStringLiteral("evidence")).toArray()) {
        const QString id = value.toObject().value(QStringLiteral("id")).toString();
        if (!id.isEmpty() && !evidence.evidenceIds.contains(id)) evidence.evidenceIds.append(id);
    }
    for (const QJsonValue &value : result.data.value(QStringLiteral("evidenceIds")).toArray()) {
        const QString id = value.toString();
        if (!id.isEmpty() && !evidence.evidenceIds.contains(id)) evidence.evidenceIds.append(id);
    }
    m_repairState.evidence.insert(evidence.key, evidence);

    // 采集类工具顺手把阶段与诊断摘要记下来：这就是"继续"时先读的那一份。
    if (internal == QStringLiteral("diagnostics.crashSnapshot") ||
        internal == QStringLiteral("diagnostics.crash") ||
        internal == QStringLiteral("diagnostics.startup")) {
        QJsonObject diagnosis;
        for (const QString &key : {QStringLiteral("phase"), QStringLiteral("stage"),
                                   QStringLiteral("matchedRules"), QStringLiteral("signature")}) {
            if (!result.data.contains(key)) continue;
            diagnosis.insert(key, result.data.value(key));
        }
        // `diagnostics.crashSnapshot` 把 `phase` 放在 `data.crash.phase` 里（#501 第 7 节）。
        if (!diagnosis.contains(QStringLiteral("phase"))) {
            const QString crashPhase = result.data.value(QStringLiteral("crash"))
                                           .toObject()
                                           .value(QStringLiteral("phase"))
                                           .toString();
            if (!crashPhase.isEmpty()) diagnosis.insert(QStringLiteral("phase"), crashPhase);
        }
        if (!diagnosis.isEmpty()) {
            m_repairState.diagnosis = diagnosis;
            const QString faultType = AgentRepairState::faultTypeOf(diagnosis);
            const QString stage = diagnosis.value(QStringLiteral("stage")).toString();
            m_repairState.requiredMilestone = AgentRepairState::milestoneForFault(
                faultType,
                stage.isEmpty() ? diagnosis.value(QStringLiteral("phase")).toString() : stage);
        }
    }
    if (onRepairStateChanged) onRepairStateChanged(m_repairState);
}

bool AgentExecutionController::reuseValidEvidence(const Agent::ToolCall &call,
                                                  const QString &internal,
                                                  const QString &signature,
                                                  AgentToolResult *out,
                                                  QJsonObject *fullData) {
    Q_UNUSED(call);
    // 只对采集类成立，且必须"指纹算得出来 + 存过同签名的证据 + 指纹没变"。
    if (!AgentRepairState::isCollectTool(internal)) return false;
    if (out == nullptr || !m_fingerprint) return false;
    const auto it = m_repairState.evidence.constFind(signature);
    if (it == m_repairState.evidence.constEnd()) return false;
    const QString current = m_fingerprint();
    if (current.isEmpty() || it->fingerprint.isEmpty()) return false;
    const bool sameFingerprint = current == it->fingerprint;
    const bool inferredFromKnownChange =
        !sameFingerprint && !m_lastStateChange.isEmpty() &&
        current == m_lastStateChangeFingerprint &&
        !collectAffectedByChange(internal, m_lastStateChange);
    if (!sameFingerprint && !inferredFromKnownChange) return false;

    AgentToolResult result;
    result.status = AgentToolResult::Status::Ok;
    result.summary = inferredFromKnownChange
        ? QCoreApplication::translate(
              "AgentExecutionController",
              "上一步仅修改了「%1」，%2 类证据不受影响；已沿用此前采集的证据，未重新采集。")
              .arg(m_lastStateChange, internal)
        : QCoreApplication::translate(
              "AgentExecutionController",
              "现场未变，已沿用 %1 此前采集的证据，未重新采集。")
              .arg(internal);
    result.data = QJsonObject{{QStringLiteral("reusedEvidence"), true},
                              {QStringLiteral("tool"), internal},
                              {QStringLiteral("newInformation"), false},
                              {QStringLiteral("stateChange"),
                               inferredFromKnownChange ? m_lastStateChange : QString()},
                              {QStringLiteral("capturedAt"), it->capturedAt},
                              {QStringLiteral("previousSummary"), it->summary},
                              {QStringLiteral("evidenceIds"),
                               QJsonArray::fromStringList(it->evidenceIds)}};
    *out = result;
    if (fullData != nullptr) *fullData = it->data;
    return true;
}

void AgentExecutionController::beginIncident() {
    m_started = true;
    ++m_epoch;
    m_phase = Phase::Collecting;
    m_used.clear();
    m_usedIncident.clear();
    m_incidentFingerprints.clear();
    m_evidenceSeq = 0;
    m_cache.clear();
    m_batchCache.clear();
    m_batchEpoch = -1;
    m_hardFailures.clear();
    m_hardFailureFingerprints.clear();
    m_retryableFailures.clear();
    m_planRejects = 0;
    m_planSynced = false;
    m_pendingNewIncident = false;
    m_operations = QJsonArray{};
    m_blocked = QJsonObject{};
    m_stepResults.clear();
    m_rewriteOrigin.clear();
    m_approvalCalls.clear();
    m_approvalPlanIndex.clear();
    m_pendingPlanIndex.clear();
    m_argumentNotes.clear();
    m_lastStateChange.clear();
    m_lastStateChangeFingerprint.clear();
    m_evidence.clear();
    m_bonus.clear();
    // 持久化的证据由 `setRepairState` 按会话归属决定是否沿用；内存里的证据 id 和追加额度
    // 只属于上一次处置。
}

void AgentExecutionController::ensureIncident() {
    if (!m_started) beginIncident();
}

QString AgentExecutionController::phaseName() const {
    switch (m_phase) {
    case Phase::Collecting: return QStringLiteral("collecting");
    case Phase::Diagnosing: return QStringLiteral("diagnosing");
    case Phase::SolutionReady: return QStringLiteral("solution_ready");
    case Phase::Blocked: return QStringLiteral("blocked");
    case Phase::Verifying: return QStringLiteral("verifying");
    case Phase::Completed: return QStringLiteral("completed");
    case Phase::Failed: return QStringLiteral("failed");
    }
    return QStringLiteral("collecting");
}

QString AgentExecutionController::phaseLabel() const {
    switch (m_phase) {
    case Phase::Collecting: return QCoreApplication::translate("AgentExecutionController", "收集信息");
    case Phase::Diagnosing: return QCoreApplication::translate("AgentExecutionController", "诊断问题");
    case Phase::SolutionReady: return QCoreApplication::translate("AgentExecutionController", "方案就绪");
    case Phase::Blocked: return QCoreApplication::translate("AgentExecutionController", "受阻");
    case Phase::Verifying: return QCoreApplication::translate("AgentExecutionController", "验证结果");
    case Phase::Completed: return QCoreApplication::translate("AgentExecutionController", "已完成");
    case Phase::Failed: return QCoreApplication::translate("AgentExecutionController", "已失败");
    }
    return {};
}

void AgentExecutionController::noteStateChange(const QString &reason) {
    ++m_epoch;
    m_used.clear();  // 按故障事件计的那一份留着（`m_usedIncident`）
    m_cache.clear();
    // 同一批的同参复用表跟着状态走：读→写→读 里的第二次读不能拿到写之前的旧内容（#294-1）。
    m_batchCache.clear();
    m_batchEpoch = -1;
    m_hardFailures.clear();
    m_hardFailureFingerprints.clear();
    m_retryableFailures.clear();
    m_planRejects = 0;
    m_rewriteOrigin.clear();
    m_lastStateChange = reason;
    m_lastStateChangeFingerprint = m_fingerprint ? m_fingerprint() : QString();
}

void AgentExecutionController::setCompacted(bool compacted, const QStringList &skillsInContext) {
    m_compacted = compacted;
    m_skillsInContext = compacted ? skillsInContext : QStringList{};
}

QStringList AgentExecutionController::attachSkillsToUserMessage(Agent::Message *message,
                                                                const QStringList &ids) {
    const QStringList attached =
        AgentSkillLibrary::attachSkillsToUserMessage(message, ids, &m_repairState);
    if (!attached.isEmpty()) {
        noteSkillsInContext(attached);
        if (onRepairStateChanged) onRepairStateChanged(m_repairState);
    }
    return attached;
}

QStringList AgentExecutionController::evidenceIds() const { return m_evidence; }

QStringList AgentExecutionController::sealedSignatures() const {
    QStringList out;
    for (const QString &signature : m_hardFailures.keys()) {
        const qsizetype newline = signature.indexOf(QLatin1Char('\n'));
        const QString tool = newline < 0 ? signature : signature.left(newline);
        const QString arguments = newline < 0 ? QString() : signature.mid(newline + 1);
        out.append(arguments.isEmpty() ? tool : tool + QLatin1Char(' ') + arguments.left(160));
    }
    out.sort();
    return out;
}

int AgentExecutionController::budgetFor(const QString &internal) const {
    const auto it = m_limits.perTool.constFind(internal);
    const int base = it == m_limits.perTool.cend() ? 0 : it.value();
    if (base <= 0) return 0;  // 0 = 不限
    return base + m_bonus.value(internal, 0);
}

int AgentExecutionController::usedFor(const QString &internal) const {
    return m_perIncident.contains(internal) ? m_usedIncident.value(internal, 0)
                                            : m_used.value(internal, 0);
}

void AgentExecutionController::countUse(const QString &internal) {
    if (m_perIncident.contains(internal)) {
        m_usedIncident[internal] = m_usedIncident.value(internal, 0) + 1;
        // 记下这次采集时的现场指纹：下次预算撞顶时靠它判「现场换过没有」。
        if (m_fingerprint) m_incidentFingerprints.insert(internal, m_fingerprint());
        return;
    }
    m_used[internal] = m_used.value(internal, 0) + 1;
}

void AgentExecutionController::attachBudget(const QString &internal, AgentToolResult *result) const {
    if (result == nullptr) return;
    const int limit = budgetFor(internal);
    if (limit <= 0) return;  // 不限次的工具不带这一份
    const int used = usedFor(internal);
    result->data.insert(QStringLiteral("budget"),
                        QJsonObject{{QStringLiteral("tool"), internal},
                                    {QStringLiteral("used"), used},
                                    {QStringLiteral("limit"), limit},
                                    {QStringLiteral("remaining"), qMax(0, limit - used)}});
}

bool AgentExecutionController::autoGrantsBudget(const QString &tool) const {
    if (m_permissionMode == AgentPermissionMode::Ask) return false;
    const AgentToolSpec spec = AgentToolRegistry::find(tool);
    if (spec.name.isEmpty()) return false;  // 注册表里没有的（含 MCP）不算只读
    return spec.risk == AgentRisk::ReadOnly || spec.risk == AgentRisk::NetworkRead;
}

QStringList AgentExecutionController::knownEvidenceIds() const {
    QStringList known = m_evidence;
    if (m_workflow != nullptr) {
        for (const QString &id : m_workflow->evidenceIds()) {
            if (!known.contains(id)) known.append(id);
        }
    }
    for (auto it = m_repairState.evidence.cbegin(); it != m_repairState.evidence.cend(); ++it) {
        for (const QString &id : it.value().evidenceIds) {
            if (!known.contains(id)) known.append(id);
        }
    }
    return known;
}

QJsonObject AgentExecutionController::statusJson() const {
    QJsonObject budgets;
    for (auto it = m_used.cbegin(); it != m_used.cend(); ++it) {
        budgets.insert(it.key(), QJsonObject{{QStringLiteral("used"), it.value()},
                                             {QStringLiteral("limit"), budgetFor(it.key())}});
    }
    return QJsonObject{
        {QStringLiteral("phase"), phaseName()},
        {QStringLiteral("epoch"), m_epoch},
        {QStringLiteral("budgets"), budgets},
        {QStringLiteral("evidenceIds"), QJsonArray::fromStringList(m_evidence)},
        {QStringLiteral("planRejects"), m_planRejects},
        {QStringLiteral("blocked"), m_blocked},
        {QStringLiteral("lastStateChange"), m_lastStateChange}};
}

QString AgentExecutionController::statusLine(const QString &workflowLine) const {
    QString line = workflowLine;
    if (line.isEmpty()) {
        line = QCoreApplication::translate("AgentExecutionController", "阶段：%1").arg(phaseLabel());
        if (!m_evidence.isEmpty()) {
            line += QStringLiteral(" · ") + QCoreApplication::translate("AgentExecutionController",
                                                                        "证据 %1 条")
                                                .arg(m_evidence.size());
        }
    }
    if (!m_blocked.isEmpty()) {
        line += QStringLiteral(" · ") +
                QCoreApplication::translate("AgentExecutionController", "缺少能力");
    }
    return line;
}

QJsonObject AgentExecutionController::budgetSchema() {
    return objectSchema(
        {QStringLiteral("tool"), QStringLiteral("reason")},
        {{QStringLiteral("tool"), stringField(64)},
         {QStringLiteral("reason"), stringField(300)},
         {QStringLiteral("extraCalls"),
          QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")},
                      {QStringLiteral("minimum"), 1},
                      {QStringLiteral("maximum"), 20}}}});
}

QJsonObject AgentExecutionController::blockedSchema() {
    // 上限放宽（阶段 C）：500/200 字在写清「为什么走不通」时不够用，模型写满被本地校验拒收，
    // 报错里又只有一句「超长」，只能反复削字数。
    return objectSchema(
        {QStringLiteral("task"), QStringLiteral("reason"), QStringLiteral("detail")},
        {{QStringLiteral("task"), stringField(400)},
         {QStringLiteral("reason"),
          QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                      {QStringLiteral("enum"),
                       QJsonArray::fromStringList(
                           {QStringLiteral("missing_capability"),
                            QStringLiteral("missing_permission"),
                            QStringLiteral("missing_information"),
                            QStringLiteral("not_retryable")})}}},
         {QStringLiteral("requiredCapability"), stringField(120)},
         {QStringLiteral("detail"), stringField(2000)},
         {QStringLiteral("rootCause"),
          QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                      {QStringLiteral("maxLength"), 64},
                      {QStringLiteral("description"),
                       QStringLiteral("Crash rule id in UPPER_SNAKE_CASE, or unknown.")}}},
         {QStringLiteral("status"),
          QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                      {QStringLiteral("enum"),
                       QJsonArray::fromStringList({QStringLiteral("needs_user")})},
                      {QStringLiteral("description"),
                       QStringLiteral("Repair outcome status (only needs_user is allowed when blocked).")}}},
         {QStringLiteral("evidenceIds"),
          QJsonObject{{QStringLiteral("type"), QStringLiteral("array")},
                      {QStringLiteral("maxItems"), 64},
                      {QStringLiteral("items"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                                   {QStringLiteral("maxLength"), 64}}},
                      {QStringLiteral("description"),
                       QStringLiteral("Evidence ids supporting the diagnosis.")}}}});
}
