/**
 * @file AgentOperationReportTools.cpp
 * @brief `operations.list` / `operations.report` 的实现（见 .hpp）。
 */

#include "AgentOperationReportTools.hpp"

#include "AgentApprovalPolicy.hpp"
#include "AgentDiagnosticProjection.hpp"
#include "AgentEgressPolicy.hpp"
#include "AgentRedaction.hpp"
#include "AgentSettings.hpp"

#include "../operations/OperationReport.hpp"
#include "../util/AppPaths.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QUuid>

#include <utility>

namespace {

constexpr int kDefaultListLimit = 5;
constexpr int kMaxListLimit = 20;
/// 一次列目录最多读多少份报告：目录里堆了几千份时不全读一遍。
constexpr int kMaxScannedReports = 200;
constexpr int kMaxUnfinishedEntries = 50;
constexpr int kFailureReasonChars = 200;
/// `<报告>.failure.txt` 读盘上限：报告正文再大也不该把内存撑起来。
constexpr qint64 kMaxFailureTextBytes = 256 * 1024;
/// 单条工具内联结果上限（与 `fs.read` 同一档），超出部分落模型可读 artifact。
constexpr int kInlineBytes = 16 * 1024;

QJsonObject objectSchema(const QStringList &required, const QJsonObject &properties) {
    return QJsonObject{{QStringLiteral("type"), QStringLiteral("object")},
                       {QStringLiteral("required"), QJsonArray::fromStringList(required)},
                       {QStringLiteral("properties"), properties},
                       {QStringLiteral("additionalProperties"), false}};
}

/// 正文统一出口：先遮凭据，再把本机路径、账户与硬件痕迹换成占位符。
QString scrub(const QString &text) {
    if (text.isEmpty()) return text;
    return AgentDiagnosticProjection::scrubLogText(AgentRedaction::redact(text).text);
}

AgentToolSpec makeSpec(const QString &name, const QString &displayName, const QString &description,
                       AgentRisk risk, const QJsonObject &schema) {
    return AgentToolSpec{name, displayName, description, risk, schema};
}

}  // namespace

QList<AgentToolSpec> AgentOperationReportTools::specs() {
    const QJsonObject kindField{
        {QStringLiteral("type"), QStringLiteral("string")},
        {QStringLiteral("enum"),
         QJsonArray::fromStringList({QStringLiteral("world-import"),
                                     QStringLiteral("instance-transfer"),
                                     QStringLiteral("file-copy"),
                                     QStringLiteral("batch"),
                                     QStringLiteral("mod-replacement")})}};
    const QJsonObject instanceField{{QStringLiteral("type"), QStringLiteral("string")},
                                    {QStringLiteral("maxLength"), 128}};
    const QJsonObject limitField{{QStringLiteral("type"), QStringLiteral("integer")},
                                 {QStringLiteral("minimum"), 1},
                                 {QStringLiteral("maximum"), kMaxListLimit}};
    const QJsonObject reportIdField{{QStringLiteral("type"), QStringLiteral("string")},
                                    {QStringLiteral("maxLength"), 64}};

    QList<AgentToolSpec> list;
    list.append(makeSpec(
        QStringLiteral("operations.list"),
        QCoreApplication::translate("AgentOperationReportTools", "列出操作报告"),
        QStringLiteral("列启动器最近的文件操作报告（升级失败、导入、迁移…）："  // i18n-ignore
                       "id、kind、title、instanceId、startedAt、complete、failedFiles 与失败原因前 200 字；"  // i18n-ignore
                       "默认最近 5 份。失败明细用 operations.report 按 id 读。"  // i18n-ignore
                       "报告在启动器数据目录里，不需要锁定实例。"),  // i18n-ignore
        AgentRisk::ReadOnly,
        objectSchema({}, {{QStringLiteral("kind"), kindField},
                          {QStringLiteral("instanceId"), instanceField},
                          {QStringLiteral("limit"), limitField}})));
    list.append(makeSpec(
        QStringLiteral("operations.report"),
        QCoreApplication::translate("AgentOperationReportTools", "读操作报告明细"),
        QStringLiteral("按 reportId 读一份文件操作报告的失败明细：kind、instanceId、failureReason、"  // i18n-ignore
                       "汇总、未完成项前 50 条（path / state / reason；模组适配那类还带 detail："  // i18n-ignore
                       "项目键、标题、选中发行版、前置及其支持的加载器）与原因报告全文（已脱敏，"  // i18n-ignore
                       "超过 16 KB 的部分落 artifact）。reportId 用 operations.list 给的 id，"  // i18n-ignore
                       "不接受路径参数；不要用 fs.read 读实例外路径。"  // i18n-ignore
                       "报告在启动器数据目录里，不需要锁定实例。"),  // i18n-ignore
        AgentRisk::ReadOnly,
        objectSchema({QStringLiteral("reportId")},
                     {{QStringLiteral("reportId"), reportIdField}})));
    return list;
}

bool AgentOperationReportTools::isOperationReportTool(const QString &internalName) {
    for (const AgentToolSpec &item : specs()) {
        if (item.name == internalName) return true;
    }
    return false;
}

AgentOperationReportTools::AgentOperationReportTools(AgentArtifactStore *artifacts,
                                                     SessionProvider sessionProvider)
    : m_artifacts(artifacts), m_sessionProvider(std::move(sessionProvider)) {}

QJsonArray AgentOperationReportTools::schemas() const {
    QJsonArray result;
    for (const AgentToolSpec &item : specs()) {
        result.append(QJsonObject{
            {QStringLiteral("type"), QStringLiteral("function")},
            {QStringLiteral("function"),
             QJsonObject{{QStringLiteral("name"), AgentToolRegistry::wireName(item.name)},
                         {QStringLiteral("description"), item.description},
                         {QStringLiteral("parameters"), item.schema}}}});
    }
    return result;
}

bool AgentOperationReportTools::handles(const QString &internalName) const {
    return isOperationReportTool(internalName);
}

void AgentOperationReportTools::cancelPending() { m_pending.clear(); }

AgentToolResult AgentOperationReportTools::errorResult(Agent::ErrorKind kind, const QString &message,
                                                       const QString &errorCode) const {
    AgentToolResult result;
    result.status = kind == Agent::ErrorKind::EgressBlocked ? AgentToolResult::Status::Blocked
                                                            : AgentToolResult::Status::Error;
    result.summary = message;
    result.error.kind = kind;
    result.error.message = message;
    if (!errorCode.isEmpty()) result.data.insert(QStringLiteral("errorCode"), errorCode);
    return result;
}

AgentToolResult AgentOperationReportTools::invoke(const Agent::ToolCall &call) {
    const QString internal = AgentToolRegistry::internalName(call.name);
    const AgentToolSpec spec = AgentToolRegistry::find(internal);
    if (!isOperationReportTool(internal)) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentOperationReportTools", "未知工具。"),
                           QStringLiteral("unsupported_operation"));
    }
    QString problem;
    if (!AgentToolRegistry::validateArguments(spec.schema, call.arguments, &problem)) {
        return errorResult(Agent::ErrorKind::ToolError, problem,
                           QStringLiteral("invalid_arguments"));
    }
    Agent::ToolCall routed = call;
    routed.name = internal;
    if (internal == QStringLiteral("operations.list")) return handleList(routed);
    return handleReport(routed);
}

AgentToolResult AgentOperationReportTools::handleList(const Agent::ToolCall &call) {
    const QString dataRoot = AppPaths::launcherGameDataDir();
    const QDir dir(OperationReport::reportDirectory(dataRoot));
    const QString kindFilter = call.arguments.value(QStringLiteral("kind")).toString().trimmed();
    const QString instanceFilter =
        call.arguments.value(QStringLiteral("instanceId")).toString().trimmed();
    const int limit = qBound(1, call.arguments.value(QStringLiteral("limit")).toInt(kDefaultListLimit),
                             kMaxListLimit);

    // `QDir::Time` 新到旧：最近的几份先读够数就停，不把整目录读一遍。
    const QFileInfoList files =
        dir.entryInfoList({QStringLiteral("*.json")}, QDir::Files, QDir::Time);
    QJsonArray reports;
    QStringList egressText;
    int scanned = 0;
    for (const QFileInfo &file : files) {
        if (reports.size() >= limit || scanned >= kMaxScannedReports) break;
        const QString id = file.completeBaseName();
        if (!OperationReport::validId(id)) continue;
        ++scanned;
        bool ok = false;
        const OperationReport::Report report =
            OperationReport::loadReport(file.absoluteFilePath(), &ok, nullptr);
        if (!ok) continue;
        if (!kindFilter.isEmpty() && OperationReport::kindKey(report.kind) != kindFilter) continue;
        if (!instanceFilter.isEmpty() && report.instanceId != instanceFilter) continue;
        const QString reason = scrub(report.failureReason);
        reports.append(QJsonObject{
            {QStringLiteral("reportId"), report.id},
            {QStringLiteral("kind"), OperationReport::kindKey(report.kind)},
            {QStringLiteral("title"), scrub(report.title)},
            {QStringLiteral("instanceId"), report.instanceId},
            {QStringLiteral("startedAt"),
             report.startedAt.toUTC().toString(Qt::ISODateWithMs)},
            {QStringLiteral("complete"), report.complete},
            {QStringLiteral("failedFiles"), report.failedFiles},
            {QStringLiteral("failureReason"), reason.left(kFailureReasonChars)}});
        egressText.append(reason.left(kFailureReasonChars));
    }

    const QJsonObject data{{QStringLiteral("reports"), reports},
                           {QStringLiteral("count"), reports.size()}};
    const QString summary =
        QCoreApplication::translate("AgentOperationReportTools", "操作报告：%1 份").arg(reports.size());
    return deliver(call, data, summary, AgentRedaction::preview(egressText.join(QLatin1Char('\n')), 4000),
                   egressText.join(QLatin1Char('\n')));
}

AgentToolResult AgentOperationReportTools::handleReport(const Agent::ToolCall &call) {
    const QString reportId = call.arguments.value(QStringLiteral("reportId")).toString().trimmed();
    // 路径只由 `reportPath()` 拼：报告 id 是唯一入口，写不出实例外路径。
    if (!OperationReport::validId(reportId)) {
        return errorResult(
            Agent::ErrorKind::ToolError,
            QCoreApplication::translate("AgentOperationReportTools",
                                        "reportId 不是合法的报告编号；用 operations.list 取 id。"),
            QStringLiteral("invalid_arguments"));
    }
    const QString dataRoot = AppPaths::launcherGameDataDir();
    const QString path = OperationReport::reportPath(dataRoot, reportId);
    bool ok = false;
    QString problem;
    const OperationReport::Report report = OperationReport::loadReport(path, &ok, &problem);
    if (!ok) {
        return errorResult(Agent::ErrorKind::ToolError,
                           problem.isEmpty()
                               ? QCoreApplication::translate("AgentOperationReportTools",
                                                             "读不到这份报告；用 operations.list 看看现在有哪些。")
                               : problem,
                           QStringLiteral("not_found"));
    }

    QJsonArray unfinished;
    int unfinishedTotal = 0;
    for (const OperationReport::Entry &entry : report.entries) {
        if (entry.state != OperationReport::EntryState::Pending &&
            entry.state != OperationReport::EntryState::Failed) {
            continue;
        }
        ++unfinishedTotal;
        if (unfinished.size() >= kMaxUnfinishedEntries) continue;
        QJsonObject item{{QStringLiteral("path"), scrub(entry.path)},
                         {QStringLiteral("state"), OperationReport::entryStateKey(entry.state)},
                         {QStringLiteral("reason"), scrub(entry.reason)}};
        // 条目的结构化补充（模组适配那类：项目键、标题、发行版、前置及其支持的加载器）：
        // 整体过一遍脱敏再原样交给模型，字段形状不变。
        if (!entry.detail.isEmpty()) {
            const QByteArray compact =
                QJsonDocument(entry.detail).toJson(QJsonDocument::Compact);
            const QJsonDocument scrubbed = QJsonDocument::fromJson(scrub(QString::fromUtf8(compact)).toUtf8());
            if (scrubbed.isObject()) item.insert(QStringLiteral("detail"), scrubbed.object());
        }
        unfinished.append(item);
    }

    // 原因报告（`<报告>.failure.txt`）：读盘有上限，正文照脱敏流程走一遍。
    QString failureText;
    QFile text(path + QStringLiteral(".failure.txt"));
    if (text.open(QIODevice::ReadOnly)) {
        failureText = QString::fromUtf8(text.read(kMaxFailureTextBytes));
        text.close();
    }
    failureText = scrub(failureText);
    QString modelArtifact;
    if (failureText.toUtf8().size() > kInlineBytes) {
        const QString sessionId = m_sessionProvider ? m_sessionProvider() : QString();
        QString artifactProblem;
        if (m_artifacts != nullptr && !sessionId.isEmpty() &&
            m_artifacts->putModelReadable(sessionId, failureText, &modelArtifact, &artifactProblem)) {
            failureText = failureText.left(kInlineBytes) + QChar(10) +
                          QStringLiteral("…(the rest of this failure text is stored in a model-readable artifact, also redacted)");
        }
    }

    const QString reason = scrub(report.failureReason);
    const QString summaryText = report.summaryText();
    const QJsonObject data{
        {QStringLiteral("reportId"), report.id},
        {QStringLiteral("kind"), OperationReport::kindKey(report.kind)},
        {QStringLiteral("title"), scrub(report.title)},
        {QStringLiteral("instanceId"), report.instanceId},
        {QStringLiteral("startedAt"), report.startedAt.toUTC().toString(Qt::ISODateWithMs)},
        {QStringLiteral("complete"), report.complete},
        {QStringLiteral("cancelled"), report.cancelled},
        {QStringLiteral("summary"), summaryText},
        {QStringLiteral("failureReason"), reason},
        {QStringLiteral("unfinished"), unfinished},
        {QStringLiteral("unfinishedTotal"), unfinishedTotal},
        {QStringLiteral("failureText"), failureText},
        {QStringLiteral("failureTextArtifact"), modelArtifact}};
    const QString summary =
        QCoreApplication::translate("AgentOperationReportTools", "操作报告 %1：%2")
            .arg(report.id, summaryText);
    return deliver(call, data, summary, AgentRedaction::preview(failureText, 4000),
                   reason + QLatin1Char('\n') + failureText);
}

AgentToolResult AgentOperationReportTools::deliver(const Agent::ToolCall &call,
                                                   const QJsonObject &data, const QString &summary,
                                                   const QString &preview,
                                                   const QString &egressContent) {
    // 权限档与严格外发只有一处出处（设置），每次调用现读：切档后不必等控制器逐个推。
    const bool strictEgress = AgentSettings::strictEgress();
    const AgentPermissionMode permissionMode = AgentSettings::permissionMode();
    AgentEgressPolicy::Request request;
    request.kind = AgentEgressPolicy::Kind::OtherText;
    request.content = egressContent;
    request.strictMode = strictEgress;
    request.autoApproveReads = permissionMode != AgentPermissionMode::Ask;
    const AgentEgressPolicy::Result egress = AgentEgressPolicy::evaluate(request);

    AgentApprovalPolicy::Context policy;
    policy.sessionId = m_sessionProvider ? m_sessionProvider() : QString();
    policy.strictEgress = strictEgress;
    policy.permissionMode = permissionMode;
    policy.hasEgressDecision = true;
    policy.egressDecision = egress.decision;
    policy.egressReason = egress.reason;
    policy.checkPreconditions = false;
    const AgentApprovalPolicy::Verdict verdict = AgentApprovalPolicy::decide(call, policy);
    if (verdict.action == AgentApprovalPolicy::Action::Block) {
        const bool egressBlock = verdict.blockKind == AgentApprovalPolicy::BlockKind::Egress;
        return errorResult(egressBlock ? Agent::ErrorKind::EgressBlocked : Agent::ErrorKind::ToolError,
                           verdict.reason,
                           egressBlock ? QStringLiteral("permission_denied")
                                       : QStringLiteral("unsupported_operation"));
    }

    const QJsonObject egressObject{
        {QStringLiteral("kind"), AgentEgressPolicy::kindKey(request.kind)},
        {QStringLiteral("decision"), AgentEgressPolicy::decisionKey(egress.decision)},
        {QStringLiteral("reason"), egress.reason},
        {QStringLiteral("redactionHits"), egress.redactionHits}};
    QJsonObject payload = data;
    payload.insert(QStringLiteral("egress"), egressObject);
    payload.insert(QStringLiteral("autoReadNotice"),
                   egress.decision == AgentEgressPolicy::Decision::Auto && egress.needsNotice);
    if (verdict.action == AgentApprovalPolicy::Action::Allow) {
        AgentToolResult result;
        result.status = AgentToolResult::Status::Ok;
        result.summary = summary;
        result.data = payload;
        return result;
    }

    const QString approvalId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    const AgentToolSpec toolSpec = AgentToolRegistry::find(call.name);
    QJsonObject approval = AgentApprovalPolicy::request(
        call.name, toolSpec.displayName, QString(), summary, preview, QString(),
        QCoreApplication::translate("AgentOperationReportTools", "确认后只发送脱敏片段。"),
        egressObject);
    approval.insert(QStringLiteral("approvalId"), approvalId);
    Pending pending;
    pending.call = call;
    pending.data = payload;
    pending.summary = summary;
    pending.egress = egressObject;
    m_pending.insert(approvalId, pending);
    AgentToolResult result;
    result.status = AgentToolResult::Status::ApprovalRequired;
    result.summary = summary;
    result.approval = approval;
    AgentApprovalPolicy::annotateApprovalReason(verdict, &result);
    return result;
}

AgentToolResult AgentOperationReportTools::resolveApproval(const QString &approvalId, bool approved) {
    if (!m_pending.contains(approvalId)) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentOperationReportTools", "审批请求已失效。"),
                           QStringLiteral("transaction_conflict"));
    }
    const Pending pending = m_pending.take(approvalId);
    if (!approved) {
        AgentToolResult result;
        result.status = AgentToolResult::Status::Error;
        result.summary =
            QCoreApplication::translate("AgentOperationReportTools", "用户已拒绝本次读取。");
        result.error.kind = Agent::ErrorKind::ApprovalDenied;
        result.error.message = result.summary;
        result.data = QJsonObject{{QStringLiteral("denied"), true},
                                  {QStringLiteral("errorCode"), QStringLiteral("permission_denied")}};
        return result;
    }
    AgentToolResult result;
    result.status = AgentToolResult::Status::Ok;
    result.summary = pending.summary;
    result.data = pending.data;
    return result;
}
