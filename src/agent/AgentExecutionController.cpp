/**
 * @file AgentExecutionController.cpp
 * @brief 执行控制器（见 .hpp）：状态机、参数校验、预算、去重、事务与证据。
 *
 * 证据、阶段、预算与状态那一组在 `AgentExecutionControllerState.cpp`；这一份只留
 * `invoke()`、`onResult()`、审批与两侧的工具规格/签名。
 */

#include "AgentExecutionController.hpp"

#include "AgentApprovalPolicy.hpp"
#include "AgentCrashSnapshot.hpp"
#include "AgentSessionLog.hpp"
#include "AgentSkillLibrary.hpp"
#include "AgentToolError.hpp"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QJsonArray>
#include <QJsonDocument>

#include <algorithm>
#include <limits>

namespace {

/// 编辑距离（Levenshtein）：给未知工具名找最近的一个。
int editDistance(const QString &left, const QString &right) {
    QList<int> previous(right.size() + 1);
    QList<int> current(right.size() + 1);
    for (int j = 0; j <= right.size(); ++j) previous[j] = j;
    for (int i = 1; i <= left.size(); ++i) {
        current[0] = i;
        for (int j = 1; j <= right.size(); ++j) {
            const int cost = left.at(i - 1) == right.at(j - 1) ? 0 : 1;
            current[j] = std::min({previous[j] + 1, current[j - 1] + 1, previous[j - 1] + cost});
        }
        previous = current;
    }
    return previous.constLast();
}

/// 未知工具名找最相近的一个**线上名**；够近才给建议（`workflow_reportBlocked` 这类下划线写法
/// 就是这么撞出来的），不然宁可只说「未知」。@p internals 是注册表里的内部名。
QString closestWireToolName(const QString &name, const QStringList &internals) {
    const QString wanted = name.trimmed().toLower();
    if (wanted.isEmpty()) return {};
    QString best;
    int bestDistance = std::numeric_limits<int>::max();
    for (const QString &internal : internals) {
        const QString wire = AgentToolRegistry::wireName(internal);
        const int distance = editDistance(wanted, wire.toLower());
        if (distance < bestDistance) {
            bestDistance = distance;
            best = wire;
        }
    }
    return bestDistance <= qMax(2, wanted.size() / 3) ? best : QString();
}

QJsonObject toolSchemaShape(const AgentToolSpec &spec) {
    return QJsonObject{
        {QStringLiteral("type"), QStringLiteral("function")},
        {QStringLiteral("function"),
         QJsonObject{{QStringLiteral("name"), AgentToolRegistry::wireName(spec.name)},
                     {QStringLiteral("description"), spec.description},
                     {QStringLiteral("parameters"), spec.schema}}}};
}

bool isWriteRisk(AgentRisk risk) {
    return risk == AgentRisk::Write || risk == AgentRisk::Destructive ||
           risk == AgentRisk::Command || risk == AgentRisk::ExternalMcp;
}

bool shouldSealHardFailure(const AgentToolResult &result, const AgentToolError::Info &info) {
    using C = AgentToolError::Code;
    if (info.code == C::None || info.code == C::MissingRequiredContext ||
        info.code == C::ElevationRequired || info.code == C::PermissionDenied ||
        info.code == C::BudgetExceeded || info.code == C::InsufficientSpace) {
        return false;
    }
    return AgentToolError::isTerminal(result) || !info.retryable;
}

/// `{"$from":"..."}` 执行期引用占位：只由计划步骤的执行器解析，直接调用必须先拒绝。
/// 只看顶层字段值，不往计划提交参数（`steps[].arguments`）或正文内容里递归找：
/// `workflow.submitPlan` / `workflow.amendPlan` 的步骤参数本来就要带占位。
bool isFromPlaceholder(const QJsonValue &value, QString *reference) {
    if (!value.isObject()) return false;
    const QJsonObject object = value.toObject();
    if (object.size() != 1 || !object.value(QStringLiteral("$from")).isString()) return false;
    const QString path = object.value(QStringLiteral("$from")).toString().trimmed();
    if (path.isEmpty()) return false;
    if (reference != nullptr) *reference = path;
    return true;
}

/// 顶层参数里带 `$from` 占位的字段名。
QStringList fromPlaceholderFields(const QJsonObject &arguments, QString *firstReference,
                                  QString *firstField) {
    QStringList fields;
    for (auto it = arguments.begin(); it != arguments.end(); ++it) {
        QString reference;
        if (!isFromPlaceholder(it.value(), &reference)) continue;
        fields.append(it.key());
        if (firstReference != nullptr && firstReference->isEmpty()) *firstReference = reference;
        if (firstField != nullptr && firstField->isEmpty()) *firstField = it.key();
    }
    return fields;
}

/// 这些工具成功之后，实例状态就变了：旧证据可能失效，按状态计的预算与去重缓存都要重来。
bool isStateChangingTool(const QString &internal) {
    return internal == QStringLiteral("fs.write") ||
           internal == QStringLiteral("settings.set") ||
           internal == QStringLiteral("mods.setEnabled") ||
           internal == QStringLiteral("mods.installFix") ||
           internal == QStringLiteral("mods.remove") ||
           internal == QStringLiteral("instance.repairCore") ||
           internal == QStringLiteral("instance.testLaunch") ||
           internal == QStringLiteral("mods.bisect") ||
           internal == QStringLiteral("repair.begin") ||
           internal == QStringLiteral("repair.verify") ||
           internal == QStringLiteral("repair.finish") ||
           internal == QStringLiteral("repair.recover") ||
           internal == QStringLiteral("backup.restore");
}

void splitCitedEvidence(const QJsonArray &requested, const QStringList &known,
                        QStringList *cited, QStringList *unknown) {
    for (const QJsonValue &item : requested) {
        const QString id = item.toString();
        if (known.contains(id)) {
            if (!cited->contains(id)) cited->append(id);
        } else {
            if (!unknown->contains(id)) unknown->append(id);
        }
    }
}

/// 只读工具在「自动审批」/「完全访问」档一次给几次追加额度（#B3）。
constexpr int kAutoBudgetGrantCalls = 2;

/// 预算用尽时的替代路径（#B3）：给模型一条不申请额度也能继续走的路，没有就回空串。
QString budgetAlternativePath(const QString &internal) {
    if (internal == QStringLiteral("logs.search")) {
        return QCoreApplication::translate(
            "AgentExecutionController",
            "上一次测试启动或验证的日志已保存为模型可读 artifact（结果中的 logArtifactId）："
            "请改用 artifact.search 在该日志中搜索同一关键词。");
    }
    if (internal == QStringLiteral("mods.analyzeCompatibility")) {
        return QCoreApplication::translate(
            "AgentExecutionController",
            "改用 mods.listIssues（按 graphRef 分页取上一次分析出的问题）"
            "或 mods.dependencyGraph（取依赖图）。");
    }
    return QString();
}

/// 写入流水与认领记录各留多少条：一轮长修复会写上百次，封顶免得状态文件无限长大。
constexpr int kMaxWriteRecords = 200;
constexpr int kMaxResolvedProjects = 200;

void appendUniquePath(QStringList *paths, const QString &value) {
    const QString text = value.trimmed();
    if (text.isEmpty() || paths->contains(text)) return;
    paths->append(text);
}

/// 写类工具成功一次写了哪些路径：结果里带路径的优先；结果里只有哈希的（`fs.write`）回参数取。
QStringList writtenPaths(const Agent::ToolCall &call, const QJsonObject &data) {
    QStringList paths;
    for (const char *key : {"files", "changedFiles"}) {
        for (const QJsonValue &value : data.value(QLatin1String(key)).toArray()) {
            appendUniquePath(&paths, value.toString());
        }
    }
    for (const QJsonValue &value : data.value(QStringLiteral("installed")).toArray()) {
        appendUniquePath(&paths, value.toObject().value(QStringLiteral("fileName")).toString());
    }
    appendUniquePath(&paths, data.value(QStringLiteral("fileName")).toString());
    appendUniquePath(&paths, data.value(QStringLiteral("path")).toString());
    const QString settingKey = data.value(QStringLiteral("key")).toString().trimmed();
    if (!settingKey.isEmpty()) appendUniquePath(&paths, QStringLiteral("settings:") + settingKey);
    // `fs.write` 的结果只有哈希与备份 id，路径在参数里。
    if (paths.isEmpty()) {
        appendUniquePath(&paths, call.arguments.value(QStringLiteral("path")).toString());
    }
    return paths;
}

/// 真的动过盘、但结果里报不出路径的那几个：开事务、验证与测试启动不算。
bool writesWithoutPath(const QString &internal) {
    return internal == QStringLiteral("backup.restore") ||
           internal == QStringLiteral("loader.attach") ||
           internal == QStringLiteral("loader.install") ||
           internal == QStringLiteral("loader.rollback") ||
           internal == QStringLiteral("instance.repairCore") ||
           internal == QStringLiteral("repair.finish");
}

/// 模型这一发里这个字段是不是**真值**：非空字面量，不是 `{"$from":…}` 占位。
/// 空串、null、对象占位都当作「没给」，仍按计划里的引用去上一步的结果里取。
bool isLiteralArgument(const QJsonValue &value) {
    if (value.isUndefined() || value.isNull()) return false;
    if (value.isObject()) {
        const QJsonObject object = value.toObject();
        // `{"$from":"…"}` 仍是引用占位，照计划解析；其它对象按字面值收下。
        return !object.contains(QStringLiteral("$from")) && !object.isEmpty();
    }
    if (value.isString()) return !value.toString().trimmed().isEmpty();
    return true;
}

/// 落盘用的步骤结果：只留 id 类小标量。`fs.write` 的文件内容、日志原文这类大文本不进状态文件。
QJsonObject persistableStepOutputs(const QJsonObject &data) {
    static const QStringList keys{QStringLiteral("transactionId"), QStringLiteral("workspaceId"),
                                  QStringLiteral("loaderId"), QStringLiteral("installedLoaderId"),
                                  QStringLiteral("backupId"), QStringLiteral("recordId")};
    QJsonObject out;
    for (const QString &key : keys) {
        const QString value = data.value(key).toString().trimmed();
        if (!value.isEmpty()) out.insert(key, value);
    }
    return out;
}

QString sha256OfJson(const QJsonDocument &document) {
    return QString::fromLatin1(
        QCryptographicHash::hash(document.toJson(QJsonDocument::Compact), QCryptographicHash::Sha256)
            .toHex());
}

/// 工作流里那份计划 → 落盘快照。只留哈希：`fs.write` 的参数里带文件内容原文。
AgentRepairState::PlanRecord planRecordOf(const AgentWorkflow &workflow) {
    AgentRepairState::PlanRecord record;
    QJsonArray canonical;
    for (const AgentPlanStep &step : workflow.planSteps()) {
        const QJsonObject arguments{{QStringLiteral("arguments"), step.arguments},
                                    {QStringLiteral("deferredArguments"), step.deferredArguments}};
        AgentRepairState::PlanStepRecord stepRecord;
        stepRecord.tool = step.tool;
        stepRecord.verify = step.verify;
        stepRecord.argumentsSha256 = sha256OfJson(QJsonDocument(arguments));
        record.steps.append(stepRecord);
        canonical.append(QJsonObject{{QStringLiteral("tool"), step.tool},
                                     {QStringLiteral("arguments"), step.arguments},
                                     {QStringLiteral("deferredArguments"), step.deferredArguments},
                                     {QStringLiteral("verify"), step.verify}});
    }
    record.sha256 = sha256OfJson(QJsonDocument(canonical));
    record.goal = workflow.planGoal();
    record.approved = workflow.planApproved();
    record.executedSteps = workflow.nextStepIndex();
    // 失败步数：工作流没有读出口，按阶段推（失败即停，最多记一步）。
    record.failedSteps = workflow.stageName() == QStringLiteral("failed") ? 1 : 0;
    record.workflowStage = workflow.stageName();
    return record;
}

}  // namespace

AgentExecutionController::Limits AgentExecutionController::Limits::defaults() {
    Limits limits;
    // 一次故障处置里，"同一状态只值得做一次"的那几件。用完要用 workflow.requestBudget
    // 申请追加并说明理由 —— 这是省钱，不是禁用。
    limits.perTool.insert(QStringLiteral("diagnostics.crashSnapshot"), 1);
    limits.perTool.insert(QStringLiteral("diagnostics.crash"), 1);
    limits.perTool.insert(QStringLiteral("diagnostics.startup"), 1);
    limits.perTool.insert(QStringLiteral("crash.readFull"), 1);
    limits.perTool.insert(QStringLiteral("instance.context"), 2);
    limits.perTool.insert(QStringLiteral("mods.analyzeCompatibility"), 1);
    limits.perTool.insert(QStringLiteral("mods.verifyFiles"), 2);
    limits.perTool.insert(QStringLiteral("mods.bisect"), 1);
    limits.perTool.insert(QStringLiteral("logs.search"), 6);
    limits.perTool.insert(QStringLiteral("logs.readRange"), 6);
    limits.perTool.insert(QStringLiteral("logs.tail"), 3);
    limits.perTool.insert(QStringLiteral("instance.testLaunch"), 6);
    limits.perTool.insert(QStringLiteral("repair.finish"), 4);
    limits.planCorrections = 1;
    return limits;
}

AgentExecutionController::AgentExecutionController() : m_limits(Limits::defaults()) {
    // 一次事故只看一份现场：这几个不随"状态变了"回额度。
    m_perIncident = {QStringLiteral("diagnostics.crashSnapshot"),
                     QStringLiteral("diagnostics.crash"),
                     QStringLiteral("crash.readFull")};
}

QJsonArray AgentExecutionController::schemas() const {
    QJsonArray result;
    if (m_inner != nullptr) result = m_inner->schemas();
    const AgentSkill skill = m_workflow != nullptr ? m_workflow->skill() : AgentSkill{};
    const AgentToolAvailability availability =
        m_availability ? m_availability() : AgentToolAvailability{};
    const auto append = [&result, &skill, &availability](const QString &name,
                                                         const QString &description,
                                                         const QJsonObject &schema) {
        if (!skill.allowedTools.isEmpty() && !skill.allows(name)) return;
        // 游戏内提问那一回合只留 `workflow.reportBlocked`：追加预算那一条用不上。
        if (!AgentToolRegistry::availableInSession(name, availability)) return;
        AgentToolSpec spec;
        spec.name = name;
        spec.description = description;
        // 与复合引擎一致：发给模型的 schema 去掉纯校验用的长度/下限约束（#317 工具定义压缩）。
        spec.schema = AgentToolRegistry::modelSchema(schema);
        result.append(toolSchemaShape(spec));
    };
    append(budgetToolName(),
           QStringLiteral("Request extra calls for a tool's call budget and state the reason. "
                          "Use it only when you really need to look up the same thing again. "
                          "Every result of a budgeted tool carries data.budget "
                          "{tool, used, limit, remaining}: check it before spending the last "
                          "calls on a read that will not decide anything."),
           budgetSchema());
    append(blockedToolName(),
           QStringLiteral("Mark the current subtask blocked (missing tool, permission or "
                          "information, or a non-retryable error); then stop retrying that "
                          "approach."),
           blockedSchema());
    return result;
}

bool AgentExecutionController::handles(const QString &internalName) const {
    if (internalName == budgetToolName() || internalName == blockedToolName()) return true;
    return m_inner != nullptr && m_inner->handles(internalName);
}

QString AgentExecutionController::signatureOf(const Agent::ToolCall &call) {
    QJsonObject sorted;
    QStringList keys = call.arguments.keys();
    keys.sort();
    for (const QString &key : std::as_const(keys)) sorted.insert(key, call.arguments.value(key));
    return AgentToolRegistry::internalName(call.name) + QLatin1Char('\n') +
           QString::fromUtf8(QJsonDocument(sorted).toJson(QJsonDocument::Compact));
}

bool AgentExecutionController::changesState(const QString &internal, AgentRisk risk,
                                            const AgentToolResult &result) {
    if (result.status != AgentToolResult::Status::Ok) return false;
    return isStateChangingTool(internal) || isWriteRisk(risk);
}

void AgentExecutionController::beginToolBatch() {
    // 上一批的复用表作废：它记的是「模型这一轮里同参的调用」，下一轮模型再问同一个
    // 说明它要的是新答案（比如刚写完盘）。跨批的去重交给 `m_cache`（按 epoch 失效）。
    m_batchCache.clear();
    if (m_inner != nullptr) m_inner->beginToolBatch();
}

void AgentExecutionController::recordOperation(const Agent::ToolCall &call,
                                               const AgentToolResult &result,
                                               const QString &extra) {
    const QString internal = AgentToolRegistry::internalName(call.name);
    QJsonArray ids;
    for (const QJsonValue &value : result.data.value(QStringLiteral("evidence")).toArray()) {
        const QString id = value.toObject().value(QStringLiteral("id")).toString();
        if (id.isEmpty()) continue;
        ids.append(id);
        if (!m_evidence.contains(id)) m_evidence.append(id);
    }
    for (const QJsonValue &value : result.data.value(QStringLiteral("evidenceIds")).toArray()) {
        const QString id = value.toString();
        if (id.isEmpty()) continue;
        ids.append(id);
        if (!m_evidence.contains(id)) m_evidence.append(id);
    }
    QJsonObject operation{
        {QStringLiteral("at"), QDateTime::currentDateTimeUtc().toString(Qt::ISODate)},
        {QStringLiteral("tool"), internal},
        {QStringLiteral("status"), result.status == AgentToolResult::Status::Ok
                                       ? QStringLiteral("ok")
                                       : QStringLiteral("error")},
        {QStringLiteral("summary"), result.summary.left(300)},
        {QStringLiteral("evidence"), ids}};
    if (!extra.isEmpty()) operation.insert(QStringLiteral("note"), extra);
    m_operations.append(operation);
    while (m_operations.size() > 200) m_operations.removeFirst();
}

void AgentExecutionController::advancePhase(const QString &internal,
                                            const AgentToolResult &result) {
    if (m_phase == Phase::Blocked) return;  // 已经上报阻塞就不再回到"看着在干活"
    if (result.status == AgentToolResult::Status::Error) {
        if (internal == QStringLiteral("repair.finish") ||
            internal == QStringLiteral("workflow.submitPlan") ||
            internal == QStringLiteral("workflow.amendPlan")) {
            // 计划被拒/事务收尾失败：不是"诊断失败"，阶段仍由工作流自己说。
        }
        return;
    }
    // 改计划与交计划同一档：改完等批准，阶段回“方案就绪”。失败过的阶段不再挡着。
    if (internal == QStringLiteral("workflow.submitPlan") ||
        internal == QStringLiteral("workflow.amendPlan")) {
        m_phase = Phase::SolutionReady;
        if (internal == QStringLiteral("workflow.submitPlan")) m_planRejects = 0;
        return;
    }
    if (internal == QStringLiteral("repair.verify") ||
        internal == QStringLiteral("instance.testLaunch")) {
        m_phase = Phase::Verifying;
        return;
    }
    if (internal == QStringLiteral("workflow.finish")) {
        m_phase = Phase::Completed;
        return;
    }
    if (m_phase == Phase::Collecting) {
        if (internal.startsWith(QStringLiteral("diagnostics.")) ||
            internal.startsWith(QStringLiteral("logs.")) ||
            internal == QStringLiteral("crash.readFull")) {
            m_phase = Phase::Diagnosing;
        }
    }
}

AgentToolResult AgentExecutionController::invokeOwnTool(const Agent::ToolCall &call, bool *handled) {
    const QString internal = AgentToolRegistry::internalName(call.name);
    if (handled != nullptr) *handled = false;
    if (internal != budgetToolName() && internal != blockedToolName()) return {};

    AgentToolResult result;
    if (handled != nullptr) *handled = true;
    // 没下发的工具硬调：当场说清，不给额度也不上报成功。
    if (m_availability && !AgentToolRegistry::availableInSession(
                              internal, m_availability())) {
        result.status = AgentToolResult::Status::Error;
        result.summary = QCoreApplication::translate(
            "AgentExecutionController", "这一回合不提供这个工具：%1。").arg(internal);
        result.error.kind = Agent::ErrorKind::ToolError;
        result.error.message = result.summary;
        result.data = QJsonObject{{QStringLiteral("unavailable"), true},
                                  {QStringLiteral("errorCode"),
                                   QStringLiteral("unsupported_operation")}};
        return result;
    }
    QString problem;
    const AgentToolSpec spec = internal == budgetToolName()
                                   ? AgentToolSpec{budgetToolName(), QString(),
                                                   QString(), AgentRisk::ReadOnly, budgetSchema()}
                                   : AgentToolSpec{blockedToolName(), QString(),
                                                   QString(), AgentRisk::ReadOnly, blockedSchema()};
    if (!AgentToolRegistry::validateArguments(spec.schema, call.arguments, &problem)) {
        result.status = AgentToolResult::Status::Error;
        result.summary = problem;
        result.error.kind = Agent::ErrorKind::ToolError;
        result.error.message = problem;
        // 参数错不是"未知异常"：按标准码回，把可重试/封口语义一起铺开（改完参数能再来）。
        result.data = AgentToolError::toJson(
            AgentToolError::infoFor(AgentToolError::Code::InvalidArguments));
        AgentToolError::annotate(&result);
        return result;
    }

    if (internal == budgetToolName()) {
        const QString tool = AgentToolRegistry::internalName(
            call.arguments.value(QStringLiteral("tool")).toString());
        const QString reason = call.arguments.value(QStringLiteral("reason")).toString().trimmed();
        const int requested = qBound(1, call.arguments.value(QStringLiteral("extraCalls")).toInt(1), 20);
        const auto it = m_limits.perTool.constFind(tool);
        if (it == m_limits.perTool.cend() || it.value() <= 0) {
            result.status = AgentToolResult::Status::Ok;
            result.summary = QCoreApplication::translate(
                                 "AgentExecutionController", "%1 本来就不限次，不需要申请。")
                                 .arg(tool);
            result.data = QJsonObject{{QStringLiteral("granted"), false}};
            return result;
        }
        // 只读工具在「自动审批」/「完全访问」档自动放行，一次固定给 2 次（#B3）：
        // 追加额度是省钱不是禁用，不该让模型为一次只读查询多走一轮。
        const bool autoApproved = autoGrantsBudget(tool);
        const int extra = autoApproved ? kAutoBudgetGrantCalls : requested;
        m_bonus[tool] = m_bonus.value(tool, 0) + extra;
        result.status = AgentToolResult::Status::Ok;
        result.summary = autoApproved
                             ? QCoreApplication::translate(
                                   "AgentExecutionController",
                                   "已按当前权限档自动放行：%1 追加 %2 次（理由：%3）。")
                                   .arg(tool)
                                   .arg(extra)
                                   .arg(reason)
                             : QCoreApplication::translate(
                                   "AgentExecutionController", "已为 %1 追加 %2 次（理由：%3）。")
                                   .arg(tool)
                                   .arg(extra)
                                   .arg(reason);
        result.data = QJsonObject{{QStringLiteral("granted"), true},
                                  {QStringLiteral("tool"), tool},
                                  {QStringLiteral("extraCalls"), extra},
                                  {QStringLiteral("requestedCalls"), requested},
                                  {QStringLiteral("autoApproved"), autoApproved},
                                  {QStringLiteral("reason"), reason}};
        return result;
    }

    // reportBlocked：记下来，阶段转 Blocked，让后面的重复尝试直接吃闭门羹。
    // 同时告诉工作流“这一路走不通”：否则 `canFinish()` 还要求已批准的计划、步骤全执行、
    // 验证过，于是“受阻后提交报告”必然失败，模型只能反复重提计划（P0 那一条的根因）。
    m_blocked = QJsonObject{
        {QStringLiteral("task"), call.arguments.value(QStringLiteral("task")).toString().left(400)},
        {QStringLiteral("reason"), call.arguments.value(QStringLiteral("reason")).toString()},
        {QStringLiteral("requiredCapability"),
         call.arguments.value(QStringLiteral("requiredCapability")).toString().left(120)},
        {QStringLiteral("detail"),
         call.arguments.value(QStringLiteral("detail")).toString().left(2000)}};
    const bool hasRootCause = call.arguments.contains(QStringLiteral("rootCause"));
    const bool hasStatus = call.arguments.contains(QStringLiteral("status"));
    const bool hasEvidenceIds = call.arguments.contains(QStringLiteral("evidenceIds"));
    const QStringList knownEvidence = knownEvidenceIds();
    QStringList citedEvidence;
    QStringList unknownEvidence;
    if (hasEvidenceIds) {
        splitCitedEvidence(call.arguments.value(QStringLiteral("evidenceIds")).toArray(),
                           knownEvidence, &citedEvidence, &unknownEvidence);
    }
    if (hasRootCause) {
        m_blocked.insert(QStringLiteral("rootCause"),
                         call.arguments.value(QStringLiteral("rootCause")).toString());
    }
    if (hasStatus) {
        m_blocked.insert(QStringLiteral("status"),
                         call.arguments.value(QStringLiteral("status")).toString());
    }
    if (hasEvidenceIds) {
        m_blocked.insert(QStringLiteral("citedEvidenceIds"),
                         QJsonArray::fromStringList(citedEvidence));
        m_blocked.insert(QStringLiteral("unknownEvidenceIds"),
                         QJsonArray::fromStringList(unknownEvidence));
    }
    m_phase = Phase::Blocked;
    if (m_workflow != nullptr) {
        m_workflow->markBlocked(call.arguments.value(QStringLiteral("task")).toString().left(400));
    }
    result.status = AgentToolResult::Status::Ok;
    result.summary = QCoreApplication::translate(
                         "AgentExecutionController", "已记为阻塞（%1）；不要再重复尝试同一条路。")
                         .arg(m_blocked.value(QStringLiteral("reason")).toString());
    QJsonObject data{{QStringLiteral("blocked"), m_blocked},
                     {QStringLiteral("evidenceIds"), QJsonArray::fromStringList(knownEvidence)}};
    if (hasRootCause) data.insert(QStringLiteral("rootCause"), m_blocked.value(QStringLiteral("rootCause")));
    if (hasStatus) data.insert(QStringLiteral("status"), m_blocked.value(QStringLiteral("status")));
    if (hasEvidenceIds) {
        data.insert(QStringLiteral("citedEvidenceIds"), QJsonArray::fromStringList(citedEvidence));
        data.insert(QStringLiteral("unknownEvidenceIds"), QJsonArray::fromStringList(unknownEvidence));
    }
    result.data = data;
    return result;
}

AgentToolResult AgentExecutionController::invoke(const Agent::ToolCall &call) {
    AgentToolResult result = invokeRouted(call);
    // 预算可见化（#B3）：每条结果都带回这个工具还剩多少额度，模型不必等撞顶才知道。
    attachBudget(AgentToolRegistry::internalName(call.name), &result);
    return result;
}

AgentToolResult AgentExecutionController::invokeRouted(const Agent::ToolCall &call) {
    if (m_pendingNewIncident) applyPendingNewIncident();
    ensureIncident();
    const QString internal = AgentToolRegistry::internalName(call.name);

    // 0a. 工具根本不存在：这一条比"权限档不允许"更准确，先判。
    const bool ownTool = internal == budgetToolName() || internal == blockedToolName();
    if (!ownTool && (m_inner == nullptr || !m_inner->handles(internal))) {
        AgentToolResult unknown;
        unknown.status = AgentToolResult::Status::Error;
        // 候选取自**这次真下发了的**工具表：registry 里登记且技能白名单放行的，加上眼下
        // 真可用的 MCP 工具（它们不在静态注册表里）。以前从注册表全量里挑，按 play 白名单时会
        // 推荐被禁用的 `resources_search`，也永远推荐不到 MCP 工具（#294-3）。
        const AgentSkill skill = m_workflow != nullptr ? m_workflow->skill() : AgentSkill{};
        const auto usable = [&skill](const QString &name) {
            return skill.allowedTools.isEmpty() || skill.allows(name);
        };
        QStringList offered;
        for (const AgentToolSpec &spec : AgentToolRegistry::builtins()) {
            if (usable(spec.name)) offered.append(spec.name);
        }
        if (usable(budgetToolName())) offered.append(budgetToolName());
        if (usable(blockedToolName())) offered.append(blockedToolName());
        if (m_inner != nullptr) {
            for (const QJsonValue &value : m_inner->schemas()) {
                const QString wire = value.toObject()
                                         .value(QStringLiteral("function"))
                                         .toObject()
                                         .value(QStringLiteral("name"))
                                         .toString();
                const QString name = AgentToolRegistry::internalName(wire);
                if (!wire.isEmpty() && usable(name) && !offered.contains(name)) {
                    offered.append(name);
                }
            }
        }
        const QString suggestion = closestWireToolName(internal, offered);
        unknown.summary = suggestion.isEmpty()
                              ? QCoreApplication::translate("AgentExecutionController",
                                                           "未知工具：%1。")
                                    .arg(internal)
                              : QCoreApplication::translate("AgentExecutionController",
                                                           "未知工具：%1。是不是想用 %2？")
                                    .arg(internal, suggestion);
        unknown.error.kind = Agent::ErrorKind::ToolError;
        unknown.error.message = unknown.summary;
        // 工具表里没有这个名字 = 能力不存在：换一条路，别重放同一个。
        // 分类字段直接按 `unsupported_operation` 那张码铺开（`annotate()` 遇到已有的码会
        // 原样保留，不会把这条改判成兜底码）。
        unknown.data = QJsonObject{
            {QStringLiteral("rejectedBy"), QStringLiteral("executionController")}};
        const QJsonObject classification = AgentToolError::toJson(
            AgentToolError::infoFor(AgentToolError::Code::UnsupportedOperation));
        for (auto it = classification.begin(); it != classification.end(); ++it) {
            unknown.data.insert(it.key(), it.value());
        }
        // 卡上那句给玩家看，不能把给模型的原句（含内部工具名）原样搬上去（#294-6）。
        unknown.data.insert(QStringLiteral("cardReason"),
                            QCoreApplication::translate("AgentExecutionController",
                                                        "当前会话没有该工具，已跳过。"));
        recordOperation(call, unknown);
        return unknown;
    }

    // 0b. 白名单对**所有**调用生效，包括这一层自己的两个工具。
    if (m_workflow != nullptr) {
        Agent::ToolCall policyCall = call;
        policyCall.name = internal;
        AgentApprovalPolicy::Context context;
        context.skill = m_workflow->skill();
        context.checkWorkflowGate = true;
        context.checkPreconditions = false;
        const AgentApprovalPolicy::Verdict verdict = AgentApprovalPolicy::decide(policyCall, context);
        if (verdict.action == AgentApprovalPolicy::Action::Block &&
            verdict.blockKind == AgentApprovalPolicy::BlockKind::WorkflowGate) {
            AgentToolResult denied;
            denied.status = AgentToolResult::Status::Error;
            denied.summary = verdict.reason;
            denied.error.kind = Agent::ErrorKind::ToolError;
            denied.error.message = denied.summary;
            // 技能白名单拒绝：这个会话里根本不给这条能力，授权也解不开，只能换一条路。
            denied.data = QJsonObject{
                {QStringLiteral("rejectedBy"), QStringLiteral("executionController")},
                {QStringLiteral("cardReason"), verdict.playerReason},
                {QStringLiteral("errorCode"), QStringLiteral("unsupported_operation")}};
            recordOperation(call, denied);
            return denied;
        }
    }

    bool ownHandled = false;
    const AgentToolResult ownResult = invokeOwnTool(call, &ownHandled);
    if (ownHandled) {
        recordOperation(call, ownResult);
        return ownResult;
    }

    // `$from` 解析后的那一发：封口的记录与检查都只认它（见第 4 步与 `onResult`）。
    Agent::ToolCall routed = call;
    routed.name = internal;
    const auto fail = [&routed, this](const QString &message, const QString &hint,
                                      bool hard, const QString &errorCode = QString()) {
        AgentToolResult result;
        result.status = AgentToolResult::Status::Error;
        result.summary = message;
        result.error.kind = Agent::ErrorKind::ToolError;
        result.error.message = message;
        result.data = QJsonObject{{QStringLiteral("rejectedBy"), QStringLiteral("executionController")},
                                  {QStringLiteral("hint"), hint},
                                  {QStringLiteral("hardFailure"), hard}};
        const QString shown = AgentApprovalPolicy::playerReason(message);
        if (!shown.isEmpty()) result.data.insert(QStringLiteral("cardReason"), shown);
        if (!errorCode.isEmpty()) {
            result.data.insert(QStringLiteral("errorCode"), errorCode);
            // 顺手把这张码的自带语义（可重试/要不要补证据）一起铺开：模型不用再猜。
            const QJsonObject fields = AgentToolError::toJson(AgentToolError::infoFor(
                AgentToolError::codeFromKey(errorCode)));
            for (auto it = fields.begin(); it != fields.end(); ++it) {
                result.data.insert(it.key(), it.value());
            }
        }
        if (hard) sealHardFailure(routed, result);
        recordOperation(routed, result, hint);
        // 计划校验被拒：把 repair-plan 附在这一条上，模型下一发按手册改（#317 E3）。
        const QString failedTool = AgentToolRegistry::internalName(routed.name);
        if (failedTool == QStringLiteral("workflow.submitPlan") ||
            failedTool == QStringLiteral("workflow.amendPlan")) {
            attachPlanSkillToRejectedResult(&result);
        }
        return result;
    };

    if (!call.argumentsError.isEmpty()) {
        return fail(QCoreApplication::translate("AgentExecutionController",
                                                "工具参数 JSON 无法解析：%1")
                        .arg(call.argumentsError),
                    QCoreApplication::translate("AgentExecutionController",
                                                "请输出合法的 JSON 对象作为工具参数后重试。"),
                    false, QStringLiteral("invalid_arguments"));
    }

    // 2a. 计划参数纠错次数：用完就拒绝（不写入硬错误封口，采集新信息后可恢复提交）。
    if (internal == QStringLiteral("workflow.submitPlan") &&
        m_planRejects > m_limits.planCorrections) {
        return fail(QCoreApplication::translate(
                        "AgentExecutionController",
                        "计划已连续 %1 次未通过本地校验，不再接受重新提交。"
                        "请先用只读工具补齐信息；无法继续时，调用 workflow.reportBlocked 说明缺少什么。")
                        .arg(m_planRejects),
                    QString(), false, QStringLiteral("unsupported_operation"));
    }

    // 2a-1. 空值剥离、安全类型归一与别名归一：只读/联网读工具接受 `AgentToolSpec::argAliases`
    //       里登记的别名，改回正名再校验与派发；写类工具不改写，照旧由校验拒绝（报错里直说正名）。
    //       被接受的别名记进结果里的 `data.argumentNotes`，模型看得见「写的是哪个别名、实际按哪个字段执行」。
    const AgentToolSpec spec = AgentToolRegistry::find(internal);
    QJsonArray argumentNotes;
    if (!spec.name.isEmpty()) {
        const QJsonObject cleaned = AgentToolRegistry::normalizeToolArguments(
            internal, AgentToolRegistry::stripNullOptionals(spec.schema, call.arguments));
        routed.arguments = AgentToolRegistry::canonicalArguments(spec, cleaned, &argumentNotes);
    }
    const auto withArgumentNotes = [&argumentNotes](AgentToolResult result) {
        if (!argumentNotes.isEmpty()) {
            result.data.insert(QStringLiteral("argumentNotes"), argumentNotes);
        }
        return result;
    };

    // 2a-2. 工作区/事务上下文自动注入（M7）：属于事务工具的调用省略 workspaceId / transactionId
    //       时，按当前锁定实例的活动事务补上；显式值不覆盖，没有活动事务时不补、沿用原校验。
    const bool wantsWorkspace =
        internal == QStringLiteral("mods.installFix") || internal == QStringLiteral("mods.remove") ||
        internal == QStringLiteral("mods.setEnabled") || internal == QStringLiteral("mods.bisect") ||
        internal == QStringLiteral("fs.write") || internal == QStringLiteral("settings.set");
    const bool wantsTransaction =
        internal == QStringLiteral("repair.diff") || internal == QStringLiteral("repair.verify") ||
        internal == QStringLiteral("repair.finish") || internal == QStringLiteral("mods.installFix");
    const bool contextBoundTool = wantsWorkspace || wantsTransaction;
    QJsonObject impliedContext;
    if (contextBoundTool && !spec.name.isEmpty()) {
        const QJsonObject properties =
            spec.schema.value(QStringLiteral("properties")).toObject();
        const bool acceptsWorkspace = properties.contains(QStringLiteral("workspaceId"));
        const bool acceptsTransaction = properties.contains(QStringLiteral("transactionId"));
        if ((wantsWorkspace && acceptsWorkspace) || (wantsTransaction && acceptsTransaction)) {
            QString instanceId = m_workflow != nullptr ? m_workflow->instanceId() : QString();
            if (instanceId.isEmpty()) instanceId = m_repairState.instanceId;
            if (!instanceId.isEmpty()) {
                AgentRepairTransactionStore store;
                AgentRepairTransactionRecord active;
                if (store.activeForInstance(instanceId, &active, nullptr)) {
                    if (wantsWorkspace && acceptsWorkspace && !active.workspaceId.isEmpty()) {
                        impliedContext.insert(QStringLiteral("workspaceId"), active.workspaceId);
                    }
                    if (wantsTransaction && acceptsTransaction && !active.id.isEmpty()) {
                        impliedContext.insert(QStringLiteral("transactionId"), active.id);
                    }
                }
            }
        }
    }
    const auto withImpliedContext = [&impliedContext](const QJsonObject &arguments,
                                                      QStringList *injected) {
        QJsonObject out = arguments;
        for (auto it = impliedContext.begin(); it != impliedContext.end(); ++it) {
            const QJsonValue current = out.value(it.key());
            const bool missing = !out.contains(it.key()) || current.isNull() ||
                                 (current.isString() && current.toString().trimmed().isEmpty());
            if (!missing) continue;
            out.insert(it.key(), it.value());
            if (injected != nullptr && !injected->contains(it.key())) injected->append(it.key());
        }
        return out;
    };
    QJsonObject validationArguments = withImpliedContext(routed.arguments, nullptr);

    const int planIndex = m_workflow != nullptr ? m_workflow->nextStepIndex() : -1;
    AgentPlanStep planned;
    bool plannedDeferredMatch = false;
    if (m_workflow != nullptr && planIndex >= 0 &&
        planIndex < m_workflow->planSteps().size()) {
        planned = m_workflow->planSteps().at(planIndex);
        plannedDeferredMatch = !planned.deferredArguments.isEmpty() &&
                               AgentToolRegistry::internalName(planned.tool) == internal &&
                               AgentWorkflow::matchesPlannedStep(planned, validationArguments);
    }
    QString placeholderReference;
    QString placeholderField;
    const QStringList placeholderFields =
        fromPlaceholderFields(validationArguments, &placeholderReference, &placeholderField);
    if (!placeholderFields.isEmpty()) {
        bool coveredByPlan = plannedDeferredMatch;
        if (coveredByPlan) {
            for (const QString &field : placeholderFields) {
                if (!planned.deferredArguments.contains(field)) {
                    coveredByPlan = false;
                    break;
                }
            }
        }
        if (!coveredByPlan) {
            return fail(QCoreApplication::translate(
                            "AgentExecutionController",
                            "参数 %1 是 $from 占位符（%2）。占位符仅在计划步骤中由启动器解析；"
                            "直接调用时请填写上一步结果中的具体值，或将该调用写成计划步骤。")
                            .arg(placeholderField, placeholderReference),
                        QCoreApplication::translate(
                            "AgentExecutionController",
                            "填具体值后重新调用；不要原样重试占位符。"),
                        false, QStringLiteral("missing_required_context"));
        }
    }

    // 3b. 计划里带执行期引用（`$from`）：先换成真值再做参数校验，避免必填字段由计划代填时被误拒。
    //     典型场景：`workspaceId` 由 `repair.begin` 生成，`loaderId` 由 `loader.install` 生成。
    int rewrittenPlanIndex = -1;
    // 先判「模型这一发是不是计划里的那一步」：只看工具名会把同一批同名调用全压到同一步
    // 上，第一发失败后其余几发按同一份参数命中封口（#296）。
    if (plannedDeferredMatch) {
        // 模型自己给了真值的引用字段就照它给的走：计划里写的是引用，可模型这一发已经把
        // `workspaceId` / `transactionId` 填成了真值（上一轮的工具结果就在它上下文里），
        // 再拿上一步的结果盖一遍只会把它拒在门外 —— 重启后 `m_stepResults` 断档时尤其明显。
        // 只把「模型没给、或给的还是 `{"$from":…}` 占位」的那些字段交给 `$from` 解析。
        QJsonObject staticArguments = planned.arguments;
        QJsonObject deferred = planned.deferredArguments;
        for (auto it = deferred.begin(); it != deferred.end();) {
            if (isLiteralArgument(routed.arguments.value(it.key()))) {
                staticArguments.insert(it.key(), routed.arguments.value(it.key()));
                it = deferred.erase(it);
                continue;
            }
            ++it;
        }
        AgentPlanArguments::Resolved resolved;
        if (deferred.isEmpty()) {
            resolved.ok = true;
            resolved.arguments = staticArguments;
        } else {
            resolved = AgentPlanArguments::resolve(staticArguments, deferred, m_stepResults);
        }
        if (!resolved.ok) {
            return fail(resolved.problem,
                        QCoreApplication::translate(
                            "AgentExecutionController",
                            "无法填写第 %1 步的参数：%2。请确认被引用的步骤已成功，或将该字段"
                            "改为具体值。")
                            .arg(planIndex + 1)
                            .arg(resolved.failedReference),
                        false, QStringLiteral("missing_required_context"));
        }
        // 引用（或模型自己填的字面值）指到的是**上一份计划**留下的结果时，id 会指到一个早已
        // 结束的事务：派发下去只会得到一条指向文件名的 not_found，模型永远纠正不了（#295）。
        const QString activeTx = m_repairState.transactionId;
        const QString resolvedTx =
            resolved.arguments.value(QStringLiteral("transactionId")).toString();
        if (!activeTx.isEmpty() && !resolvedTx.isEmpty() && resolvedTx != activeTx) {
            return fail(QCoreApplication::translate(
                            "AgentExecutionController",
                            "第 %1 步引用的 %2 属于已结束的事务（当前活动事务是 %3），该步骤未执行。")
                            .arg(planIndex + 1)
                            .arg(resolvedTx, activeTx),
                        QCoreApplication::translate(
                            "AgentExecutionController",
                            "重新提交计划，让引用指向本次事务里那一步的结果。"),
                        false, QStringLiteral("transaction_conflict"));
        }
        routed.arguments = resolved.arguments;
        rewrittenPlanIndex = planIndex;
        if (!m_repairState.sessionId.isEmpty()) {
            // 改写后的参数进会话日志：不然事后只能靠磁盘反推这一发到底打到哪个工作区。
            AgentSessionLog::append(
                m_repairState.sessionId, QStringLiteral("tool"),
                QStringLiteral("routed id=%1 name=%2 planStep=%3 args=%4")
                    .arg(call.id, internal)
                    .arg(planIndex + 1)
                    .arg(QString::fromUtf8(QJsonDocument(routed.arguments)
                                               .toJson(QJsonDocument::Compact))
                             .left(400)));
        }
    }

    // 计划匹配与 `$from` 解析之后统一补上省略的事务上下文；已解析/显式填写的值不被覆盖。
    QStringList injectedContextKeys;
    routed.arguments = withImpliedContext(routed.arguments, &injectedContextKeys);

    // 2b. 参数校验：不合法直接回，不派发。错误里带具体字段，模型照着改一次就够了。
    //     用认得工具名的那一个重载：未知字段的报错会点名「这个字段其实是哪个工具的」并附改对后的示例。
    if (!spec.name.isEmpty()) {
        QString problem;
        if (!AgentToolRegistry::validateArguments(spec, routed.arguments, &problem)) {
            if (internal == QStringLiteral("workflow.submitPlan")) ++m_planRejects;
            return fail(QCoreApplication::translate("AgentExecutionController", "参数无效：%1")
                            .arg(problem),
                        QCoreApplication::translate("AgentExecutionController",
                                                    "请根据该错误改正参数后重新提交，"
                                                    "不要原样重试。"),
                        false, QStringLiteral("invalid_arguments"));
        }
    }

    if (rewrittenPlanIndex >= 0) {
        m_rewriteOrigin.insert(signatureOf(routed), signatureOf(call));
    }

    // 项目号与版本号的字面格式相同，只根据本会话的解析结果识别错位。
    if (internal.startsWith(QLatin1String("mods.")) ||
        (internal == QStringLiteral("resources.install") &&
         routed.arguments.value(QStringLiteral("source")).toString(QStringLiteral("modrinth")) ==
             QLatin1String("modrinth"))) {
        QJsonArray targets = routed.arguments.value(QStringLiteral("targets")).toArray();
        targets.append(routed.arguments);
        for (const QJsonValue &target : targets) {
            const QString id =
                target.toObject().value(QStringLiteral("projectId")).toString().trimmed();
            const auto project = m_resolvedVersions.constFind(id);
            if (project != m_resolvedVersions.cend() && !m_resolvedProjects.contains(id)) {
                return fail(QCoreApplication::translate(
                                "AgentExecutionController",
                                "%1 是版本号（versionId），请使用同一解析结果里的 projectId：%2。")
                                .arg(id, *project),
                            QString(), false, QStringLiteral("invalid_arguments"));
            }
        }
    }

    // 4. 硬错误封口：同一次调用（含参数）上次回的是不可重试的错，就不再执行。
    //    参数被 `$from` 改写过时按**模型原始那一发**的签名判，改写后的签名不进封口表。
    //    `not_found` 若外部磁盘现场指纹已经变化，自动解封放行重查。
    const QString signature = signatureOf(routed);
    const QString sealKey = m_rewriteOrigin.value(signature, signature);
    auto sealed = m_hardFailures.find(sealKey);
    if (sealed != m_hardFailures.end() &&
        sealed.value().data.value(QStringLiteral("errorCode")).toString() ==
            QLatin1String("not_found") &&
        m_fingerprint) {
        const QString oldFp = m_hardFailureFingerprints.value(sealKey);
        const QString currentFp = m_fingerprint();
        if (!oldFp.isEmpty() && !currentFp.isEmpty() && currentFp != oldFp) {
            m_hardFailures.erase(sealed);
            m_hardFailureFingerprints.remove(sealKey);
            sealed = m_hardFailures.end();
        }
    }
    if (sealed != m_hardFailures.end()) {
        const bool rewritten = m_rewriteOrigin.contains(signature);
        AgentToolResult sealedResult = fail(
            rewritten
                ? QCoreApplication::translate(
                      "AgentExecutionController",
                      "该调用上次已失败且不可重试；其参数已由计划第 %1 步改写，"
                      "请按该步骤的参数重新发送，不要改用其他文件。")
                      .arg(rewrittenPlanIndex + 1)
                : QCoreApplication::translate(
                      "AgentExecutionController",
                      "该调用上次已失败且不可重试，未再执行。请更换参数或改用其他方法。"),
            QString(), false,
            rewritten ? QStringLiteral("invalid_arguments")
                      : QStringLiteral("unsupported_operation"));
        // 上一次到底错在哪：否则模型分不清「同一个错」与「被同批兄弟调用连坐」。
        sealedResult.data.insert(QStringLiteral("previousErrorCode"),
                                 sealed.value().data.value(QStringLiteral("errorCode")));
        sealedResult.data.insert(QStringLiteral("previousSummary"),
                                 sealed.value().summary.left(300));
        if (rewritten) sealedResult.data.insert(QStringLiteral("planStep"), rewrittenPlanIndex + 1);
        return sealedResult;
    }

    // 4b. 证据仍有效（R12）：采集类工具 + 现场指纹没变 → 回一条短结果，不重跑。
    //     这一条跨回合、跨重启都成立（去重缓存只看进程内的 epoch），所以放在它前面判。
    if (AgentRepairState::isCollectTool(internal)) {
        AgentToolResult reusedEvidence;
        QJsonObject reusedStepData;
        if (reuseValidEvidence(call, internal, signature, &reusedEvidence, &reusedStepData)) {
            // 给模型看的是短结果（不重塞整份旧数据）；`$from` 要的是那一步当时的完整 data，
            // 所以按步号另外记一份，复用过的步骤照样能被后面的步骤引用。
            recordStepResult(routed, reusedStepData, planIndex);
            // 复用这一发没有派发到复合引擎，计划步数得在这里推进：否则计划卡在原地，
            // 后面的步骤会被"须按顺序执行"挡住。
            if (m_workflow != nullptr) m_workflow->recordResult(routed, reusedEvidence);
            recordOperation(routed, reusedEvidence, QStringLiteral("evidence-reused"));
            return withArgumentNotes(reusedEvidence);
        }
    }

    // 5. 重复检测：同一状态、同参数、上次成功过 → 直接回上次结果。
    //    只对读类（只读/联网读）成立 —— 写与启动每次都真执行，去重会让用户以为动过而其实没动。
    //    若采集工具的磁盘现场指纹已变化（例如会话外又崩了一次），不复用旧缓存。
    //    `skill.load` 不走这里：回全文还是短句由第 8 步按加载记账与压缩情况决定。走去重会把
    //    上一次的全文原样再回一遍，或者压缩后把模型该拿到的全文挡成「已复用」。
    const bool dedupeEligible =
        (spec.risk == AgentRisk::ReadOnly || spec.risk == AgentRisk::NetworkRead) &&
        internal != QStringLiteral("mods.dependencyGraph") &&
        internal != QStringLiteral("mods.listIssues") &&
        // artifact.read / artifact.search 每次都重新走外发确认（脱敏 + 严格模式逐次审批），不能用去重缓存绕过。
        internal != QStringLiteral("artifact.read") &&
        internal != QStringLiteral("artifact.search") &&
        internal != QStringLiteral("skill.load");
    bool staleFingerprint = false;
    if (dedupeEligible && AgentRepairState::isCollectTool(internal) && m_fingerprint) {
        const auto ev = m_repairState.evidence.constFind(signature);
        if (ev != m_repairState.evidence.constEnd() && !ev->fingerprint.isEmpty()) {
            const QString currentFp = m_fingerprint();
            if (!currentFp.isEmpty() && currentFp != ev->fingerprint) staleFingerprint = true;
        }
    }
    // 5a. 同一批里同参的调用已经执行过（**成功失败都算**）：直接抄回那一条。
    //     模型一轮里连发 5 个同参数的 `mods.listVersions` 是常态，失败的那一份也得复用 ——
    //     否则同一轮里同一个错真执行五次（#294-1）。
    //     `missing_required_context` 除外：它本身就是「把缺的东西补上再来」，复用会把重试卡死。
    if (!staleFingerprint && m_batchEpoch == m_epoch) {
        if (auto batch = m_batchCache.find(signature);
            dedupeEligible && batch != m_batchCache.end() &&
            batch->data.value(QStringLiteral("errorCode")).toString() != QLatin1String("missing_required_context")) {
            AgentToolResult reused = batch.value();
            reused.summary = QCoreApplication::translate(
                                 "AgentExecutionController",
                                 "本轮已执行过相同参数的调用，已直接复用其结果（未重新执行）。") +
                             (reused.summary.isEmpty() ? QString()
                                                       : QLatin1Char('\n') + reused.summary);
            reused.data.insert(QStringLiteral("reusedRepeat"), true);
            recordOperation(routed, reused, QStringLiteral("reused-batch"));
            recordStepResult(routed, reused.data, planIndex);
            if (m_workflow != nullptr) m_workflow->recordResult(routed, reused);
            return withArgumentNotes(reused);
        }
    }
    if (auto cached = m_cache.find(signature);
        dedupeEligible && !staleFingerprint && cached != m_cache.end()) {
        AgentToolResult reused = cached.value();
        reused.summary = QCoreApplication::translate(
                             "AgentExecutionController",
                             "与上次调用完全相同且状态未变，已直接复用上次结果（未重新执行）。") +
                         (reused.summary.isEmpty() ? QString()
                                                   : QLatin1Char('\n') + reused.summary);
        reused.data.insert(QStringLiteral("reusedRepeat"), true);
        recordOperation(routed, reused, QStringLiteral("reused"));
        // 复用的结果也是“这一步的结果”：后面的 `$from` 可能指向它。
        recordStepResult(routed, reused.data, planIndex);
        // 同证据复用：没有派发到复合引擎，计划步数在这里推进。
        if (m_workflow != nullptr) m_workflow->recordResult(routed, reused);
        return withArgumentNotes(reused);
    }

    // 6. 预算：同一状态下做过的次数用完就要申请，不是硬上限。
    //    按故障事件计的那几样（崩溃快照这类）先看现场：磁盘指纹变了就是新现场（又崩了一次、
    //    文件被改过），旧额度跟着作废；不然验证失败之后模型只能去申请追加额度，而现场明明
    //    已经换了一份（阶段 C）。
    if (m_perIncident.contains(internal) && m_fingerprint) {
        const QString current = m_fingerprint();
        const QString last = m_incidentFingerprints.value(internal);
        if (!current.isEmpty() && !last.isEmpty() && current != last) {
            m_usedIncident.insert(internal, 0);
            m_incidentFingerprints.insert(internal, current);
        }
    }
    const int limit = budgetFor(internal);
    if (limit > 0 && usedFor(internal) >= limit) {
        QString hint = QCoreApplication::translate("AgentExecutionController",
                                                   "如确需继续查询，请用 %1 申请追加并写明理由；"
                                                   "否则请更换诊断路径。")
                           .arg(budgetToolName());
        // 替代路径（#B3）：申请额度之外再给一条不用额度就能走的路。
        const QString alternative = budgetAlternativePath(internal);
        if (!alternative.isEmpty()) hint += QLatin1Char(' ') + alternative;
        if (autoGrantsBudget(internal)) {
            hint += QLatin1Char(' ') +
                    QCoreApplication::translate(
                        "AgentExecutionController",
                        "当前权限档下只读工具的申请会自动放行，一次给 %1 次。")
                        .arg(kAutoBudgetGrantCalls);
        }
        return fail(QCoreApplication::translate(
                        "AgentExecutionController",
                        "%1 在当前状态下已经调用 %2 次（预算 %3）。")
                        .arg(internal)
                        .arg(usedFor(internal))
                        .arg(limit),
                    hint, false, QStringLiteral("budget_exceeded"));
    }

    // 7. 写操作必须落到一个明确的工作区（事务开着的时候尤其如此）。
    //    这里看的是**解析后**的参数：`workspaceId` 可能来自上一步的 `$from` 引用。
    //    只有确有活动事务或已批准计划时才硬拦（#500）；两者都没有时单步写按权限档走逐次确认。
    if (isWriteRisk(spec.risk) && m_workflow != nullptr && m_workflow->active()) {
        // 加载器三兄弟是受控的真实写入，不属于工作区那一类；统一入口只对绑定工作区的工具判。
        AgentApprovalPolicy::Context context;
        context.workflowActive = true;
        context.checkPreconditions = false;
        // 活动事务现查（与第 2a-2 步同一个口径）：状态文件里那份 id 可能是自动回滚之后留下的旧值。
        QString instanceId = m_workflow->instanceId();
        if (instanceId.isEmpty()) instanceId = m_repairState.instanceId;
        AgentRepairTransactionStore transactions;
        AgentRepairTransactionRecord active;
        context.hasActiveTransaction =
            !instanceId.isEmpty() && transactions.activeForInstance(instanceId, &active, nullptr);
        context.planApproved = m_workflow->planApproved();
        const AgentApprovalPolicy::Verdict verdict = AgentApprovalPolicy::decide(routed, context);
        if (verdict.action == AgentApprovalPolicy::Action::Block &&
            verdict.blockKind == AgentApprovalPolicy::BlockKind::Precondition) {
            // 只有确实要落到事务工作区的写工具才提 workspaceId；其他前置阻断照原话回。
            const bool workspaceBound = AgentApprovalPolicy::isWorkspaceBoundTool(internal);
            const QString hint =
                workspaceBound
                    ? QCoreApplication::translate("AgentExecutionController",
                                                  "先 repair.begin 拿 workspaceId，"
                                                  "再把每一步都带上它。")
                    : QString();
            // 缺 workspaceId 补上参数就能重来（invalid_arguments）；这里只剩"工具名不在注册表里"
            // 另一种前置阻断 —— 那条路不存在，只能换一条。
            const QString errorCode = workspaceBound ? QStringLiteral("invalid_arguments")
                                                     : QStringLiteral("unsupported_operation");
            return fail(verdict.reason, hint, false, errorCode);
        }
    }

    // 8. 派发。内层（复合引擎）还会判白名单、只读、已批准计划与 Auto-safe。
    //    `skill.load` 要按本会话的加载记账决定回全文还是只回摘要（#317 E5）：派发前推一份。
    //    压缩之后：正文仍在上下文里的（窗口里原样发、或被压缩投影捡回）照旧算已加载、只回短句；
    //    没捡回来的从清单里拿掉，让它回全文。已经按压缩筛过，所以 compacted 传 false。
    QStringList skillsInContext;
    for (const QString &id : m_repairState.loadedSkills) {
        if (!skillLostToCompaction(id)) skillsInContext.append(id);
    }
    m_inner->setSkillLoadState(skillsInContext, false);
    // 别名备注先按签名记一份：审批放行与异步完成的结果都从别的出口回来，在 `onResult` 里补。
    if (!argumentNotes.isEmpty()) m_argumentNotes.insert(signature, argumentNotes);
    AgentToolResult result = m_inner->invoke(routed);
    if (result.status == AgentToolResult::Status::Pending) {
        // 异步工具：结果从 sink 回来时再记账；步号先记下，回来时才知道记到哪一步。
        if (planIndex >= 0) m_pendingPlanIndex.insert(signature, planIndex);
        return result;
    }
    if (result.status == AgentToolResult::Status::ApprovalRequired) {
        // 本地校验已通过，清空连续拒收计数。
        if (internal == QStringLiteral("workflow.submitPlan")) m_planRejects = 0;
        // 审批卡出去之后这一发就挂起了：调用与步号挂在 approvalId 上，放行时才知道记到哪一步。
        const QString approvalId = result.approval.value(QStringLiteral("approvalId")).toString();
        if (!approvalId.isEmpty()) {
            m_approvalCalls.insert(approvalId, routed);
            m_approvalPlanIndex.insert(approvalId, planIndex);
        }
        // 计划已提交（或改过）、卡在等批准：先把快照记下来（计划卡回来之前这份就是待批的那份）。
        if (internal == QStringLiteral("workflow.submitPlan") ||
            internal == QStringLiteral("workflow.amendPlan")) {
            syncPlanRecord();
        }
    }
    onResult(routed, result, planIndex);
    return result;
}

void AgentExecutionController::renumberEvidence(const QString &internal, AgentToolResult *result) {
    if (result == nullptr) return;
    const QJsonArray evidence = result->data.value(QStringLiteral("evidence")).toArray();
    const QJsonArray evidenceIds = result->data.value(QStringLiteral("evidenceIds")).toArray();
    if (evidence.isEmpty() && evidenceIds.isEmpty()) return;
    // 只给**这一条结果自己产出的**证据重新编号：映射表来自 `evidence[].id`。
    // 碰撞检查仅看控制器账本与持久化处置状态，不看 m_workflow（内层复合引擎刚写入未重编的本地 E1）。
    QSet<QString> usedIds;
    for (const QString &id : std::as_const(m_evidence)) usedIds.insert(id);
    for (auto it = m_repairState.evidence.cbegin(); it != m_repairState.evidence.cend(); ++it) {
        for (const QString &id : std::as_const(it.value().evidenceIds)) usedIds.insert(id);
    }
    QHash<QString, QString> assigned;
    const auto globalId = [this, &assigned, &usedIds](const QString &local) {
        const auto it = assigned.constFind(local);
        if (it != assigned.constEnd()) return it.value();
        QString id;
        do {
            id = QStringLiteral("E%1").arg(++m_evidenceSeq);
        } while (usedIds.contains(id));
        usedIds.insert(id);
        assigned.insert(local, id);
        return id;
    };
    if (!evidence.isEmpty()) {
        QJsonArray renamed;
        for (const QJsonValue &value : evidence) {
            QJsonObject item = value.toObject();
            const QString local = item.value(QStringLiteral("id")).toString();
            if (!local.isEmpty()) item.insert(QStringLiteral("id"), globalId(local));
            if (!item.contains(QStringLiteral("tool"))) item.insert(QStringLiteral("tool"), internal);
            renamed.append(item);
        }
        result->data.insert(QStringLiteral("evidence"), renamed);
    }
    // `evidenceIds` 里不在映射表中的那些**已经是全局号**（`workflow.finish` 回显的已知证据、
    // 证据复用那条路回放的旧 id）：再编一次会把模型引用的 id 换成对不上的一条。
    if (!evidenceIds.isEmpty()) {
        QJsonArray renamed;
        for (const QJsonValue &value : evidenceIds) {
            const QString id = value.toString();
            const auto mapped = assigned.constFind(id);
            renamed.append(mapped != assigned.constEnd() ? QJsonValue(mapped.value()) : value);
        }
        result->data.insert(QStringLiteral("evidenceIds"), renamed);
    }
}

void AgentExecutionController::sealHardFailure(const Agent::ToolCall &routed,
                                              const AgentToolResult &result) {
    // 参数被 `$from` 改写过时封模型原始那一发：改写后的签名是计划那一步的，同批的兄弟调用
    // 会拿到同一份改写参数，按它封口就变成连坐（#296）。
    const QString signature = signatureOf(routed);
    const QString key = m_rewriteOrigin.value(signature, signature);
    m_hardFailures.insert(key, result);
    const QString fingerprint = m_fingerprint ? m_fingerprint() : QString();
    if (!fingerprint.isEmpty()) {
        m_hardFailureFingerprints.insert(key, fingerprint);
    } else {
        m_hardFailureFingerprints.remove(key);
    }
}

void AgentExecutionController::attachPlanSkillToRejectedResult(AgentToolResult *result) {
    if (result == nullptr || result->status == AgentToolResult::Status::Ok) return;
    const QString code = result->data.value(QStringLiteral("errorCode")).toString();
    if (code != QLatin1String("invalid_arguments") &&
        code != QLatin1String("missing_required_context")) {
        return;
    }
    const QStringList attached = AgentSkillLibrary::attachSkillsToToolResult(
        result, {QStringLiteral("repair-plan")}, &m_repairState);
    if (!attached.isEmpty()) {
        noteSkillsInContext(attached);
        if (onRepairStateChanged) onRepairStateChanged(m_repairState);
    }
}

void AgentExecutionController::recordStepResult(const Agent::ToolCall &call,
                                               const QJsonObject &data, int planIndex) {
    if (planIndex < 0 || m_workflow == nullptr) return;
    const QList<AgentPlanStep> steps = m_workflow->planSteps();
    if (planIndex >= steps.size()) return;
    // 只记计划里这一格自己的工具：计划进行中顺手查的别的工具不能占这个步号，
    // 否则后面的 `$from` 会取到不相干的数据。
    if (AgentToolRegistry::internalName(steps.at(planIndex).tool) !=
        AgentToolRegistry::internalName(call.name)) {
        return;
    }
    // 同一步重跑以最新一条为准：旧计划留下的同号结果不能盖过本次这一步（#295）。
    for (AgentPlanArguments::StepResult &existing : m_stepResults) {
        if (existing.index == planIndex) {
            existing.data = data;
            persistStepOutputs(planIndex, data);
            return;
        }
    }
    m_stepResults.append(AgentPlanArguments::StepResult{planIndex, data});
    persistStepOutputs(planIndex, data);
}

void AgentExecutionController::persistStepOutputs(int planIndex, const QJsonObject &data) {
    // 只落 id 类小标量：重启之后 `$from` 靠它续上（阶段 C）。
    const QJsonObject outputs = persistableStepOutputs(data);
    const QString slot = QString::number(planIndex);
    const bool had = m_repairState.plan.stepOutputs.contains(slot);
    if (outputs.isEmpty()) {
        if (!had) return;
        m_repairState.plan.stepOutputs.remove(slot);
    } else {
        if (had && m_repairState.plan.stepOutputs.value(slot).toObject() == outputs) return;
        m_repairState.plan.stepOutputs.insert(slot, outputs);
    }
    if (onRepairStateChanged) onRepairStateChanged(m_repairState);
}

void AgentExecutionController::onResult(const Agent::ToolCall &routed, AgentToolResult &result,
                                        int planIndex) {
    const QString internal = AgentToolRegistry::internalName(routed.name);
    const AgentToolSpec spec = AgentToolRegistry::find(internal);
    const bool wasBlocked = m_phase == Phase::Blocked;
    // 本处置首次发现崩溃：这条工具结果要附 crash-rescue + repair-plan（#317 E3）。
    bool firstCrash = false;

    // 证据 id 统一编成本次事故里的全局号：各子引擎都从 `E1` 起编，连着跑三个诊断工具
    // 就得到三个 `E1`，`workflow.finish` 引用的到底是哪一条分不清（阶段 C）。
    renumberEvidence(internal, &result);

    // 审批放行 / 异步回来的那一发：把派发时记下的别名备注补回结果（同步那一发已经在 invoke 里贴了）。
    {
        const auto notes = m_argumentNotes.constFind(signatureOf(routed));
        if (notes != m_argumentNotes.constEnd()) {
            if (!notes.value().isEmpty()) {
                result.data.insert(QStringLiteral("argumentNotes"), notes.value());
            }
            m_argumentNotes.remove(signatureOf(routed));
        }
    }

    // 规则拒绝的结果：把卡上给玩家看的那句写进结果（落盘后重开会话也读得到）。给模型的原句不动。
    if (result.status != AgentToolResult::Status::Ok && result.status != AgentToolResult::Status::Pending &&
        result.status != AgentToolResult::Status::ApprovalRequired &&
        !result.data.contains(QStringLiteral("cardReason"))) {
        const QString shown = AgentApprovalPolicy::playerReason(result.summary);
        if (!shown.isEmpty()) result.data.insert(QStringLiteral("cardReason"), shown);
    }

    if (result.status == AgentToolResult::Status::Ok) {
        // 只有真实执行成功才扣预算；失败、参数错、被拒绝或取消不消耗次数。
        if (!result.data.value(QStringLiteral("reusedRepeat")).toBool()) countUse(internal);
        // 模型按提示补查了只读/联网读信息后，允许重新提交计划。
        if (!internal.startsWith(QLatin1String("workflow.")) &&
            (spec.risk == AgentRisk::ReadOnly || spec.risk == AgentRisk::NetworkRead)) {
            m_planRejects = 0;
        }
        if (internal == QStringLiteral("mods.resolveProject")) {
            const QString project = result.data.value(QStringLiteral("projectId")).toString();
            const QString version = result.data.value(QStringLiteral("versionId")).toString();
            if (!project.isEmpty()) {
                m_resolvedProjects.insert(project);
                if (!version.isEmpty()) m_resolvedVersions.insert(version, project);
            }
        }
        firstCrash = observeCrashDetection(internal, routed, result);
        if (internal == QStringLiteral("skill.load")) {
            // #317 E1：加载记账。压缩状态块与自动附上都靠这份去重；同一 id 只记一次。
            const QString loaded = result.data.value(QStringLiteral("id")).toString();
            if (!loaded.isEmpty() && !m_repairState.loadedSkills.contains(loaded)) {
                m_repairState.loadedSkills.append(loaded);
                if (onRepairStateChanged) onRepairStateChanged(m_repairState);
            }
            // 回了全文：正文就在这条工具结果里，之后不再算「压缩丢掉的」。
            if (!loaded.isEmpty() && result.data.contains(QStringLiteral("text"))) {
                noteSkillsInContext({loaded});
            }
        }
        if ((spec.risk == AgentRisk::ReadOnly || spec.risk == AgentRisk::NetworkRead) &&
            internal != QStringLiteral("workflow.startNewIncident") &&
            internal != QStringLiteral("mods.dependencyGraph") &&
            internal != QStringLiteral("mods.listIssues") &&
            internal != QStringLiteral("artifact.read") &&
            internal != QStringLiteral("artifact.search")) {
            m_cache.insert(signatureOf(routed), result);
        }
        if (internal == QStringLiteral("workflow.startNewIncident")) {
            // 不在本次调用还在执行控制器里时调 beginIncident()，否则会清掉 m_approvalPlanIndex；
            // 先把结果交回，在下一次请求/调用前重置。
            m_pendingNewIncident = true;
        }
        // 只读结果（含审批放行的平台查询）不改现场：不清去重缓存，也不回按状态计的预算。
        if (changesState(internal, spec.risk, result)) {
            noteStateChange(internal);
            // 共享库/资源/加载器或事务提交改的是实例目录指纹之外的文件：
            // 把这些写操作后的旧证据指纹清空，下一次采集必须重新读盘。
            if (internal == QStringLiteral("instance.repairCore") ||
                internal == QStringLiteral("repair.finish") ||
                internal == QStringLiteral("resources.install") ||
                internal == QStringLiteral("loader.install") ||
                internal == QStringLiteral("loader.attach") ||
                internal == QStringLiteral("loader.rollback") ||
                internal == QStringLiteral("backup.restore")) {
                bool invalidated = false;
                for (auto it = m_repairState.evidence.begin();
                     it != m_repairState.evidence.end(); ++it) {
                    if (!it->fingerprint.isEmpty()) {
                        it->fingerprint.clear();
                        invalidated = true;
                    }
                }
                if (invalidated && onRepairStateChanged) onRepairStateChanged(m_repairState);
            }
        }
        // 计划步骤的结果按步号存一份：后面步骤的 `$from` 从这里取值。
        recordStepResult(routed, result.data, planIndex);
        recordEvidence(routed, result, internal);
        recordWrite(routed, result, internal, spec);
        recordResolvedProject(result, internal);
        if (internal == QStringLiteral("repair.begin")) {
            // 只记事务 id：工作区不存副本，要它的时候向事务记录现查。
            noteTransaction(result.data.value(QStringLiteral("transactionId")).toString());
        }
        if (internal == QStringLiteral("repair.recover")) {
            // 认领遗留事务：绑到本会话，后续步骤的 `$from` 与省略的上下文才取得到它。
            if (result.data.value(QStringLiteral("adopted")).toBool()) {
                noteTransaction(result.data.value(QStringLiteral("transactionId")).toString());
            } else if (routed.arguments.value(QStringLiteral("action")).toString() ==
                       QLatin1String("rollback")) {
                // 草稿事务已经结束：留着 id 会把「还有活动事务」说成现状。
                if (!m_repairState.transactionId.isEmpty()) {
                    m_repairState.transactionId.clear();
                    if (onRepairStateChanged) onRepairStateChanged(m_repairState);
                }
            }
        }
        if (internal == QStringLiteral("workflow.submitPlan") ||
            internal == QStringLiteral("workflow.amendPlan")) {
            // 计划（或剩下的步骤）获批 = 用户重新给了执行许可：先前那几条封口作废，让新的步骤能跑。
            // 只清这一项：去重缓存与按状态计的预算照旧（它们说的是"同一状态下别重复做"）。
            m_hardFailures.clear();
            m_hardFailureFingerprints.clear();
            m_retryableFailures.clear();
            // 新计划清掉旧步骤结果（#295）。修改剩余步骤时，已执行步骤仍可被引用。
            if (internal == QStringLiteral("workflow.submitPlan") &&
                !result.data.value(QStringLiteral("reusedRepeat")).toBool()) {
                m_stepResults.clear();
                m_repairState.plan.stepOutputs = QJsonObject{};
            }
            m_rewriteOrigin.clear();
        }
        if (internal == QStringLiteral("repair.verify") ||
            internal == QStringLiteral("instance.testLaunch")) {
            const QString milestone = result.data.value(QStringLiteral("milestone")).toString();
            if (!milestone.isEmpty() && m_repairState.reachedMilestone != milestone) {
                m_repairState.reachedMilestone = milestone;
                if (onRepairStateChanged) onRepairStateChanged(m_repairState);
            }
        }
        if (internal == QStringLiteral("repair.finish")) {
            // 事务收尾：不管提交还是回滚，先把 id 清掉——留着会把"还有活动事务"说成现状。
            if (!m_repairState.transactionId.isEmpty()) {
                m_repairState.transactionId.clear();
                if (onRepairStateChanged) onRepairStateChanged(m_repairState);
            }
            // 回滚之后这份计划写下的东西全部作废：旧步骤结果里的 `workspaceId` / `transactionId`
            // 指回一个已经结束的事务，后面的 `$from` 再取到它只会撞 transaction_conflict。
            if (routed.arguments.value(QStringLiteral("action")).toString() ==
                QLatin1String("rollback")) {
                m_stepResults.clear();
                m_repairState.plan.stepOutputs = QJsonObject{};
            }
        }
        if (internal == QStringLiteral("workflow.finish")) {
            const QStringList known = knownEvidenceIds();
            result.data.insert(QStringLiteral("evidenceIds"), QJsonArray::fromStringList(known));
            if (routed.arguments.contains(QStringLiteral("evidenceIds"))) {
                QStringList cited;
                QStringList unknown;
                splitCitedEvidence(routed.arguments.value(QStringLiteral("evidenceIds")).toArray(),
                                   known, &cited, &unknown);
                result.data.insert(QStringLiteral("citedEvidenceIds"),
                                   QJsonArray::fromStringList(cited));
                result.data.insert(QStringLiteral("unknownEvidenceIds"),
                                   QJsonArray::fromStringList(unknown));
            }
            if (!m_repairState.requiredMilestone.isEmpty()) {
                // 报告结论要带验证结果：没打到原来那个失败上，结论只能是"已修复未验证"。
                result.data.insert(QStringLiteral("verification"), verificationJson());
                if (result.data.value(QStringLiteral("status")).toString() ==
                        QStringLiteral("fixed") &&
                    !milestoneReached()) {
                    result.data.insert(QStringLiteral("status"), QStringLiteral("fixed_unverified"));
                }
            }
        }
    } else if (result.status != AgentToolResult::Status::Pending &&
               result.status != AgentToolResult::Status::ApprovalRequired) {
        // 统一分类（R11）：把"能不能重试/要不要补证据/是不是到此为止"挂到结果上，
        // 封口判据按码走，而不是按 ErrorKind 一个抽屉。
        AgentToolError::annotate(&result);
        const AgentToolError::Info info = AgentToolError::describe(result);
        if (internal == QStringLiteral("workflow.submitPlan") &&
            info.code == AgentToolError::Code::InvalidArguments) {
            ++m_planRejects;
        }
        // 缺上下文补上就能成功（补参数、等前一步结果）：不封口。
        // 封口记的签名必须是第 4 步检查用的那一个 —— 也就是 `$from` 解析后的这一发。
        if (AgentToolError::isRetryableStepFailure(result)) {
            // 原地重试类失败（事务冲突 / 工作区登记失效 / 网络 / 超时）：先不封口，同一步可以原样重发；
            // 次数用完才封，免得无限重放。
            const QString key = m_rewriteOrigin.value(signatureOf(routed), signatureOf(routed));
            const int attempts = m_retryableFailures.value(key, 0) + 1;
            m_retryableFailures.insert(key, attempts);
            if (attempts > AgentToolError::kMaxStepRetries) sealHardFailure(routed, result);
        } else if (shouldSealHardFailure(result, info)) {
            sealHardFailure(routed, result);
        }
        // 验证没过：现场已经被这一轮改动过，原来那份崩溃快照不再代表现在。
        // 直接给一次追加额度，省掉 workflow.requestBudget 那一轮（#297）。
        if (internal == QStringLiteral("repair.verify") ||
            internal == QStringLiteral("instance.testLaunch")) {
            m_bonus[QStringLiteral("diagnostics.crashSnapshot")] =
                m_bonus.value(QStringLiteral("diagnostics.crashSnapshot"), 0) + 1;
        }
    }
    // 同一批里同参的读类调用：成功失败都进这一批的复用表。写一类不进（写两次是两回事），
    // 改了状态就在 `noteStateChange()` 里整表清掉。
    if (result.status == AgentToolResult::Status::Ok ||
        result.status == AgentToolResult::Status::Error ||
        result.status == AgentToolResult::Status::Blocked) {
        const AgentToolSpec spec = AgentToolRegistry::find(internal);
        const bool batchEligible =
            (spec.risk == AgentRisk::ReadOnly || spec.risk == AgentRisk::NetworkRead) &&
            internal != QStringLiteral("mods.dependencyGraph") &&
            internal != QStringLiteral("mods.listIssues");
        if (batchEligible) {
            if (m_batchEpoch != m_epoch) {
                m_batchCache.clear();
                m_batchEpoch = m_epoch;
            }
            m_batchCache.insert(signatureOf(routed), result);
        }
    }
    // #317 E3：自动附上的 skill 正文放在这一层的两处复用缓存（`m_cache` / `m_batchCache`）之后：
    // 缓存里存的是原样结果，复用回来不会把同一段正文再带一次。
    if (firstCrash) {
        const QStringList attached = AgentSkillLibrary::attachSkillsToToolResult(
            &result, {QStringLiteral("crash-rescue"), QStringLiteral("repair-plan")},
            &m_repairState);
        if (!attached.isEmpty()) {
            noteSkillsInContext(attached);
            if (onRepairStateChanged) onRepairStateChanged(m_repairState);
        }
    }
    if (internal == QStringLiteral("workflow.submitPlan") ||
        internal == QStringLiteral("workflow.amendPlan")) {
        // 计划被本地校验拒收：把 repair-plan 附在这条工具结果上（同样在缓存之后）。
        attachPlanSkillToRejectedResult(&result);
    }
    if (wasBlocked) m_phase = Phase::Blocked;
    else advancePhase(internal, result);
    // 阶段同步到跨重启的那一份：重启后"继续"要看到上次停在哪。
    setStage(phaseName());
    // 预算可见化（#B3）：审批放行与异步完成的结果也带回剩余额度。
    attachBudget(internal, &result);
    // 流水在最后记：审批与异步两个出口也要留下这一条。
    recordOperation(routed, result);
    // 将统一重编后的全局证据 id 同步回工作流，避免 workflow.evidenceIds() 停留在未重编的本地 E1。
    if (m_workflow != nullptr && internal != QStringLiteral("workflow.finish") &&
        !m_evidence.isEmpty()) {
        m_workflow->syncEvidenceIds(m_evidence);
    }
    // 计划快照同理放在最后：提交、批准、拒绝、执行一步都经过这里。
    syncPlanRecord();
}

void AgentExecutionController::recordWrite(const Agent::ToolCall &call,
                                          const AgentToolResult &result,
                                          const QString &internal, const AgentToolSpec &spec) {
    if (!isWriteRisk(spec.risk)) return;
    AgentRepairState::WriteRecord record;
    record.tool = internal;
    record.paths = writtenPaths(call, result.data);
    if (record.paths.isEmpty() && !writesWithoutPath(internal)) return;
    record.transactionId = result.data.value(QStringLiteral("transactionId")).toString().trimmed();
    if (record.transactionId.isEmpty()) {
        record.transactionId =
            call.arguments.value(QStringLiteral("transactionId")).toString().trimmed();
    }
    record.workspaceId = result.data.value(QStringLiteral("workspaceId")).toString().trimmed();
    if (record.workspaceId.isEmpty()) {
        record.workspaceId =
            call.arguments.value(QStringLiteral("workspaceId")).toString().trimmed();
    }
    record.backupId = result.data.value(QStringLiteral("backupId")).toString().trimmed();
    record.at = QDateTime::currentDateTimeUtc().toString(Qt::ISODate);
    m_repairState.writes.append(record);
    while (m_repairState.writes.size() > kMaxWriteRecords) m_repairState.writes.removeFirst();
    if (onRepairStateChanged) onRepairStateChanged(m_repairState);
}

void AgentExecutionController::recordResolvedProject(const AgentToolResult &result,
                                                     const QString &internal) {
    if (internal != QStringLiteral("mods.resolveProject")) return;
    AgentRepairState::ResolvedProject record;
    record.fileName = result.data.value(QStringLiteral("fileName")).toString().trimmed();
    record.versionNumber = result.data.value(QStringLiteral("versionNumber")).toString().trimmed();
    record.projectId = result.data.value(QStringLiteral("projectId")).toString().trimmed();
    if (record.fileName.isEmpty()) return;
    record.at = QDateTime::currentDateTimeUtc().toString(Qt::ISODate);
    for (qsizetype i = 0; i < m_repairState.resolvedProjects.size(); ++i) {
        // 同一个文件重新认领一次：只留最新那一条。
        if (m_repairState.resolvedProjects.at(i).fileName == record.fileName) {
            m_repairState.resolvedProjects.removeAt(i);
            break;
        }
    }
    m_repairState.resolvedProjects.append(record);
    while (m_repairState.resolvedProjects.size() > kMaxResolvedProjects) {
        m_repairState.resolvedProjects.removeFirst();
    }
    if (onRepairStateChanged) onRepairStateChanged(m_repairState);
}

void AgentExecutionController::syncPlanRecord() {
    if (m_workflow == nullptr) return;
    const AgentRepairState::PlanRecord before = m_repairState.plan;
    AgentRepairState::PlanRecord after;
    if (m_workflow->planSteps().isEmpty()) {
        // 计划被拒或工作流被重置：本进程里写过的那一份跟着清。从盘上读回的那份只是记录，
        // 工作流里本来就没有计划，不能因为一次工具调用就把它抹掉。
        if (!m_planSynced) return;
        m_planSynced = false;
    } else {
        after = planRecordOf(*m_workflow);
        // 步骤结果跟着状态走：换计划（提交新计划）与回滚在 `onResult` 里显式清空，
        // 其余情况（改计划、只是又跑了一步）原样带着。
        after.stepOutputs = before.stepOutputs;
        // 批准时间跟着同一份计划走：之前已经是这份计划的批准状态才沿用，计划换了（哈希变了）
        // 或者上一次压根没批准（重启读回的那份一律 approved=false）都按这次批准重新记。
        if (after.approved && before.approved && !before.sha256.isEmpty() &&
            before.sha256 == after.sha256) {
            after.approvedAt = before.approvedAt;
        }
        if (after.approved && after.approvedAt.isEmpty()) {
            after.approvedAt = QDateTime::currentDateTimeUtc().toString(Qt::ISODate);
        }
        m_planSynced = true;
    }
    if (before.toJson() == after.toJson()) return;
    m_repairState.plan = after;
    if (onRepairStateChanged) onRepairStateChanged(m_repairState);
}

AgentToolResult AgentExecutionController::resolveApproval(const QString &approvalId,
                                                          bool approved) {
    if (m_inner == nullptr) return {};
    const Agent::ToolCall call = m_approvalCalls.take(approvalId);
    const auto pending = m_approvalPlanIndex.constFind(approvalId);
    const int planIndex = pending == m_approvalPlanIndex.cend() ? -1 : pending.value();
    m_approvalPlanIndex.remove(approvalId);
    AgentToolResult result = m_inner->resolveApproval(approvalId, approved);
    if (result.status == AgentToolResult::Status::Pending) {
        // 放行之后又是一发异步：最终结果从 sink 回来，步号先记下。
        if (planIndex >= 0 && !call.name.isEmpty()) {
            m_pendingPlanIndex.insert(signatureOf(call), planIndex);
        }
        return result;
    }
    if (call.name.isEmpty()) return result;  // 不是这一层发起的审批（例如工作流计划卡）
    // 审批放行 / 拒绝的结果照样走统一记账：证据、事务、里程碑、阶段都不断档。
    onResult(call, result, planIndex);
    return result;
}

AgentToolResult AgentExecutionController::resolveSessionApproval(const QString &approvalId) {
    if (m_inner == nullptr) return {};
    const Agent::ToolCall call = m_approvalCalls.take(approvalId);
    const auto pending = m_approvalPlanIndex.constFind(approvalId);
    const int planIndex = pending == m_approvalPlanIndex.cend() ? -1 : pending.value();
    m_approvalPlanIndex.remove(approvalId);
    AgentToolResult result = m_inner->resolveSessionApproval(approvalId);
    if (result.status == AgentToolResult::Status::Pending) {
        if (planIndex >= 0 && !call.name.isEmpty()) {
            m_pendingPlanIndex.insert(signatureOf(call), planIndex);
        }
        return result;
    }
    if (call.name.isEmpty()) return result;
    onResult(call, result, planIndex);
    return result;
}

void AgentExecutionController::cancelPending() {
    m_approvalCalls.clear();
    m_approvalPlanIndex.clear();
    m_pendingPlanIndex.clear();
    m_argumentNotes.clear();
    if (m_inner != nullptr) m_inner->cancelPending();
}

bool AgentExecutionController::committing() const {
    return m_inner != nullptr && m_inner->committing();
}

bool AgentExecutionController::allowsConcurrentRead(const Agent::ToolCall &call) const {
    return m_inner != nullptr && m_inner->allowsConcurrentRead(call);
}

void AgentExecutionController::setCompletionSink(AgentToolSink sink) {
    if (m_inner == nullptr) return;
    m_inner->setCompletionSink([this, sink](const Agent::ToolCall &call,
                                            const AgentToolResult &result) {
        AgentToolResult copy = result;
        const QString signature = signatureOf(call);
        const auto pending = m_pendingPlanIndex.constFind(signature);
        const int planIndex = pending == m_pendingPlanIndex.cend() ? -1 : pending.value();
        if (copy.status == AgentToolResult::Status::ApprovalRequired) {
            // 异步工具中途又要审批：这一发从"挂起"转到审批卡，步号跟着走。
            const QString approvalId =
                copy.approval.value(QStringLiteral("approvalId")).toString();
            if (!approvalId.isEmpty()) {
                m_approvalCalls.insert(approvalId, call);
                m_approvalPlanIndex.insert(approvalId, planIndex);
            }
            recordOperation(call, copy);
        } else if (copy.status == AgentToolResult::Status::Pending) {
            recordOperation(call, copy);
        } else {
            m_pendingPlanIndex.remove(signature);
            onResult(call, copy, planIndex);
        }
        if (sink) sink(call, copy);
    });
}
