/**
 * @file AgentLauncherToolsQueries.cpp
 * @brief `AgentLauncherTools` 的实例只读查询（见 .hpp）。
 *
 * 完整性、模组概况、设置、本机 Java、内存建议、备份列表、升级检查与打开页面；
 * 结果统一走 `deliverRead()`，不写盘、不改配置。
 */

#include "AgentLauncherTools.hpp"

#include "AgentApprovalPolicy.hpp"
#include "AgentDiagnosticProjection.hpp"
#include "AgentLauncherToolsInternals.hpp"

#include "../settings/GlobalJavaSettings.hpp"

#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QStringList>

using namespace AgentLauncherToolsInternals;

namespace {

constexpr int kModNameLimit = 2000;

QString missingUpgradeTarget(const QString &targetId) {
    return QCoreApplication::translate(
               "AgentLauncherTools",
               "本地没有目标实例「%1」。请用升级报告中的 gameVersion、loader 和 loaderVersion 调用 upgrade.preflight，省略 targetId。")
        .arg(targetId);
}

void describeUpgradeScope(QJsonObject &data) {
    data.insert(QStringLiteral("targetScope"), QStringLiteral("installed_local_instances"));
    data.insert(QStringLiteral("executionPath"),
                QStringLiteral("Only installed local IDs are queried. A missing ID says nothing about "
                               "wizard availability. For a failed upgrade or a new copy, call "
                               "upgrade.preflight with gameVersion, loader and loaderVersion from the "
                               "report or recentAttempts. Omit targetId. Apply via upgrade.openWizard."));
}

QJsonObject modCounts(int total, int enabled, int disabled, bool truncated) {
    return QJsonObject{{QStringLiteral("mods"), total},
                       {QStringLiteral("enabled"), enabled},
                       {QStringLiteral("disabled"), disabled},
                       {QStringLiteral("truncated"), truncated}};
}

}  // namespace

AgentToolResult AgentLauncherTools::handleIntegrity(const Agent::ToolCall &call,
                                                    const AgentToolContext &context) {
    if (context.instanceId.isEmpty()) {
        return errorResult(Agent::ErrorKind::ToolError, QCoreApplication::translate("AgentLauncherTools", "会话尚未锁定实例。"),
                           QStringLiteral("missing_required_context"));
    }
    VersionIntegrity::Report report;
    QString problem;
    if (!m_host->integrity(context.instanceId, &report, &problem)) {
        return errorResult(Agent::ErrorKind::ToolError, problem,
                           QStringLiteral("not_found"));
    }
    AgentDiagnosticProjection::InstanceFacts facts;
    if (!m_host->instanceFacts(context.instanceId, &facts, &problem)) {
        facts.instanceId = context.instanceId;
    }
    facts.instanceId = context.instanceId;
    QList<AgentDiagnosticProjection::Evidence> evidence;
    QJsonObject data = AgentDiagnosticProjection::integrity(report, facts, &evidence);
    data.insert(QStringLiteral("evidence"), evidenceJson(evidence));
    const QString summary = report.summary();
    return deliverRead(context, call, AgentEgressPolicy::Kind::InstanceMetadata, QString(),
                       QString::fromUtf8(QJsonDocument(data).toJson(QJsonDocument::Compact)),
                       QCoreApplication::translate("AgentLauncherTools", "完整性检查"), summary, summary, data);
}

AgentToolResult AgentLauncherTools::handleClasspath(const Agent::ToolCall &call,
                                                    const AgentToolContext &context) {
    if (context.instanceId.isEmpty()) {
        return errorResult(Agent::ErrorKind::ToolError, QCoreApplication::translate("AgentLauncherTools", "会话尚未锁定实例。"),
                           QStringLiteral("missing_required_context"));
    }
    QList<AgentHostClasspathEntry> entries;
    QString problem;
    if (!m_host->classpathEntries(context.instanceId, &entries, &problem)) {
        return errorResult(Agent::ErrorKind::ToolError, problem,
                           QStringLiteral("unsupported_operation"));
    }
    QJsonArray array;
    QStringList missing;
    QJsonObject kindCounts;
    for (const AgentHostClasspathEntry &entry : entries) {
        const QString kindKey = entry.kind.isEmpty() ? QStringLiteral("other") : entry.kind;
        kindCounts.insert(kindKey, kindCounts.value(kindKey).toInt() + 1);
        array.append(QJsonObject{{QStringLiteral("path"), entry.relativePath},
                                 {QStringLiteral("kind"), entry.kind},
                                 {QStringLiteral("label"), entry.label},
                                 {QStringLiteral("exists"), entry.exists}});
        if (!entry.exists && !missing.contains(entry.relativePath)) {
            missing.append(entry.relativePath);
        }
    }
    const bool full = wantsFull(call);
    const bool includeEntries = full || !missing.isEmpty();
    QJsonObject data{{QStringLiteral("kind"), QStringLiteral("classpath")},
                     {QStringLiteral("detail"),
                      full ? QStringLiteral("full") : QStringLiteral("summary")},
                     {QStringLiteral("checked"), entries.size()},
                     {QStringLiteral("missingCount"), missing.size()},
                     {QStringLiteral("missing"), QJsonArray::fromStringList(missing)},
                     {QStringLiteral("kindCounts"), kindCounts}};
    if (includeEntries) {
        data.insert(QStringLiteral("entries"), array);
    } else {
        data.insert(QStringLiteral("entriesOmitted"), true);
    }
    QList<AgentDiagnosticProjection::Evidence> evidence;
    addEvidence(&evidence, QStringLiteral("diagnostic"), QStringLiteral("instance.classpath"),
                QStringLiteral("checked=%1 missing=%2").arg(entries.size()).arg(missing.size()));
    data.insert(QStringLiteral("evidence"), evidenceJson(evidence));
    const QString summary =
        missing.isEmpty()
            ? QCoreApplication::translate("AgentLauncherTools", "类路径 %1 个条目都在盘上")
                  .arg(entries.size())
            : QCoreApplication::translate("AgentLauncherTools", "类路径 %1 个条目里 %2 个不在盘上")
                  .arg(entries.size())
                  .arg(missing.size());
    return deliverRead(context, call, AgentEgressPolicy::Kind::InstanceMetadata, QString(),
                       QString::fromUtf8(QJsonDocument(data).toJson(QJsonDocument::Compact)),
                       QCoreApplication::translate("AgentLauncherTools", "类路径检查"), summary,
                       summary, data);
}

AgentToolResult AgentLauncherTools::handleModsList(const Agent::ToolCall &call,
                                                   const AgentToolContext &context) {
    if (context.instanceId.isEmpty()) {
        return errorResult(Agent::ErrorKind::ToolError, QCoreApplication::translate("AgentLauncherTools", "会话尚未锁定实例。"),
                           QStringLiteral("missing_required_context"));
    }
    QList<AgentHostModEntry> mods;
    QString problem;
    if (!m_host->mods(context.instanceId, &mods, &problem)) {
        return errorResult(Agent::ErrorKind::ToolError, problem,
                           QStringLiteral("not_found"));
    }
    int enabled = 0;
    int disabled = 0;
    for (const AgentHostModEntry &entry : mods) {
        if (entry.enabled) {
            ++enabled;
        } else {
            ++disabled;
        }
    }
    const bool truncated = mods.size() > kModNameLimit;
    if (!wantsFull(call)) {
        QList<AgentDiagnosticProjection::Evidence> evidence;
        addEvidence(&evidence, QStringLiteral("tool"), QStringLiteral("mods.list"),
                    QStringLiteral("%1 mod(s) (%2 enabled, %3 disabled)")
                        .arg(mods.size())
                        .arg(enabled)
                        .arg(disabled));
        QJsonObject data = modCounts(mods.size(), enabled, disabled, truncated);
        data.insert(QStringLiteral("evidence"), evidenceJson(evidence));
        return deliverRead(context, call, AgentEgressPolicy::Kind::DirectoryMetadata,
                           QStringLiteral("mods"), QString(), QCoreApplication::translate("AgentLauncherTools", "模组概况"),
                           QCoreApplication::translate("AgentLauncherTools", "模组 %1 个：已启用 %2 个，已禁用 %3 个")
                               .arg(mods.size())
                               .arg(enabled)
                               .arg(disabled),
                           QString(), data);
    }
    QString preview;
    int count = 0;
    for (const AgentHostModEntry &entry : mods) {
        if (count >= kModNameLimit) break;
        preview += entry.enabled ? entry.fileName
                                 : QCoreApplication::translate("AgentLauncherTools", "%1（已禁用）").arg(entry.fileName);
        preview += QLatin1Char('\n');
        ++count;
    }
    QJsonObject data = modCounts(mods.size(), enabled, disabled, truncated);
    data.insert(QStringLiteral("names"), preview);
    return deliverRead(context, call, AgentEgressPolicy::Kind::FileNameList,
                       QStringLiteral("mods"), preview, QCoreApplication::translate("AgentLauncherTools", "模组清单"),
                       (truncated ? QCoreApplication::translate("AgentLauncherTools", "模组清单：%1 项（已截断）")
                                  : QCoreApplication::translate("AgentLauncherTools", "模组清单：%1 项"))
                           .arg(qMin(mods.size(), kModNameLimit)),
                       preview, data);
}

AgentToolResult AgentLauncherTools::handleSettingsGet(const Agent::ToolCall &call,
                                                       const AgentToolContext &context) {
    AgentHostSettings settings;
    QString problem;
    if (!m_host->settings(&settings, &problem)) {
        return errorResult(Agent::ErrorKind::ToolError, problem,
                           QStringLiteral("missing_required_context"));
    }
    QJsonObject values;
    QString preview;
    for (auto it = settings.values.begin(); it != settings.values.end(); ++it) {
        // 路径类字段一律不外发：`java.path` 只写不读。
        if (it.key() == QStringLiteral("java.path")) continue;
        if (it.value().isString() &&
            AgentDiagnosticProjection::containsLocalPath(it.value().toString())) {
            values.insert(it.key(), QStringLiteral("<local path hidden>"));
        } else {
            values.insert(it.key(), it.value());
        }
        preview += QStringLiteral("%1 = %2\n")
                       .arg(it.key(), it.value().toVariant().toString());
    }
    QList<AgentDiagnosticProjection::Evidence> evidence;
    addEvidence(&evidence, QStringLiteral("tool"), QStringLiteral("settings.get"),
                QStringLiteral("%1 launcher setting(s)").arg(values.size()));
    const QJsonObject data{{QStringLiteral("values"), values},
                           {QStringLiteral("writableKeys"),
                            QJsonArray::fromStringList(settings.writableKeys)},
                           {QStringLiteral("evidence"), evidenceJson(evidence)}};
    return deliverRead(context, call, AgentEgressPolicy::Kind::InstanceMetadata, QString(),
                       QString::fromUtf8(QJsonDocument(values).toJson(QJsonDocument::Compact)),
                       QCoreApplication::translate("AgentLauncherTools", "启动器设置"),
                       QCoreApplication::translate("AgentLauncherTools", "启动器设置当前值"), preview,
                       data);
}

AgentToolResult AgentLauncherTools::handleJavaList(const Agent::ToolCall &call,
                                                   const AgentToolContext &context) {
    QList<int> majors;
    QString problem;
    if (!m_host->javaVersions(&majors, &problem)) {
        return errorResult(Agent::ErrorKind::ToolError, problem,
                           QStringLiteral("not_found"));
    }
    QJsonArray array;
    for (int major : majors) array.append(major);
    QJsonArray details;
    QString detailProblem;
    if (!m_host->javaListDetails(&details, &detailProblem)) {
        details = QJsonArray{};
        for (int major : majors) {
            details.append(QJsonObject{{QStringLiteral("major"), major},
                                       {QStringLiteral("available"), true},
                                       {QStringLiteral("autoSelected"), false}});
        }
    }
    QList<AgentDiagnosticProjection::Evidence> evidence;
    addEvidence(&evidence, QStringLiteral("tool"), QStringLiteral("java.list"),
                QStringLiteral("%1 local Java major version(s)").arg(majors.size()));
    const QJsonObject data{{QStringLiteral("majors"), array},
                           {QStringLiteral("details"), details},
                           {QStringLiteral("count"), int(majors.size())},
                           {QStringLiteral("evidence"), evidenceJson(evidence)}};
    return deliverRead(context, call, AgentEgressPolicy::Kind::InstanceMetadata, QString(), QString(),
                       QCoreApplication::translate("AgentLauncherTools", "本机 Java"),
                       QCoreApplication::translate("AgentLauncherTools", "本机 Java 主版本：%1 个").arg(majors.size()),
                       QString(), data);
}

AgentToolResult AgentLauncherTools::handleJavaSelect(const Agent::ToolCall &call,
                                                     const AgentToolContext &context) {
    const int major = call.arguments.value(QStringLiteral("major")).toInt();
    if (major <= 0) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentLauncherTools",
                                                       "major 必须是正整数。"),
                           QStringLiteral("invalid_arguments"));
    }
    QList<int> majors;
    QString problem;
    if (!m_host->javaVersions(&majors, &problem)) {
        return errorResult(Agent::ErrorKind::ToolError, problem,
                           QStringLiteral("missing_required_context"));
    }
    if (!majors.contains(major)) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentLauncherTools",
                                                       "本机没有发现 Java %1；先用 java.list 看可用主版本。")
                               .arg(major),
                           QStringLiteral("invalid_arguments"));
    }
    Pending pending;
    pending.kind = Pending::Kind::JavaSelect;
    pending.call = call;
    pending.context = context;
    pending.javaMajor = major;
    pending.egress = writeEgress();
    const QString summary =
        QCoreApplication::translate("AgentLauncherTools", "选择本机 Java %1 写入启动器设置").arg(major);
    AgentApprovalPolicy::Context policy;
    policy.sessionId = context.sessionId;
    policy.instanceId = context.instanceId;
    policy.strictEgress = context.strictEgress || m_strictEgress;
    policy.permissionMode = context.permissionMode;
    const AgentApprovalPolicy::Verdict verdict = AgentApprovalPolicy::decide(call, policy);
    if (verdict.action == AgentApprovalPolicy::Action::Block) {
        return errorResult(Agent::ErrorKind::ToolError, verdict.reason,
                           QStringLiteral("permission_denied"));
    }
    return approvalRequired(
        pending, QCoreApplication::translate("AgentLauncherTools", "选择 Java"), summary,
        QCoreApplication::translate("AgentLauncherTools",
                                    "只写入启动器设置中的 Java 路径；不向模型返回本机路径。"),
        QString(), QCoreApplication::translate("AgentLauncherTools", "不填写或读取本机路径。"),
        pending.egress);
}

AgentToolResult AgentLauncherTools::handleMemorySuggest(const Agent::ToolCall &call,
                                                        const AgentToolContext &context) {
    // 系统内存经宿主取：生产宿主读真机，评测夹具给固定值，建议值才不会随宿主机波动。
    const SystemMemory::Usage usage = m_host->systemMemory();
    int modCount = 0;
    int suggested = 0;
    if (!context.instanceId.isEmpty()) {
        AgentDiagnosticProjection::InstanceFacts facts;
        QString problem;
        if (m_host->instanceFacts(context.instanceId, &facts, &problem)) {
            modCount = facts.modCount;
            suggested = facts.suggestedXmxMb;
        }
    }
    const int xmx = suggested > 0 ? suggested
                                  : GlobalJavaSettings::suggestXmxMb(usage.totalMb, usage.availableMb, modCount);
    const int xms = GlobalJavaSettings::suggestXmsMb(xmx);
    QList<AgentDiagnosticProjection::Evidence> evidence;
    addEvidence(&evidence, QStringLiteral("tool"), QStringLiteral("memory.suggest"),
                QStringLiteral("System memory %1 MB total, %2 MB available, %3 mod(s)")
                    .arg(usage.totalMb)
                    .arg(usage.availableMb)
                    .arg(modCount));
    const QJsonObject data{{QStringLiteral("totalMb"), qint64(usage.totalMb)},
                           {QStringLiteral("availableMb"), qint64(usage.availableMb)},
                           {QStringLiteral("suggestedXmxMb"), xmx},
                           {QStringLiteral("suggestedXmsMb"), xms},
                           {QStringLiteral("modCount"), modCount},
                           {QStringLiteral("evidence"), evidenceJson(evidence)}};
    return deliverRead(context, call, AgentEgressPolicy::Kind::InstanceMetadata, QString(), QString(),
                       QCoreApplication::translate("AgentLauncherTools", "内存建议"),
                       QCoreApplication::translate("AgentLauncherTools", "建议 Xmx %1 MB、Xms %2 MB").arg(xmx).arg(xms), QString(),
                       data);
}

AgentToolResult AgentLauncherTools::handleBackupList(const Agent::ToolCall &call,
                                                     const AgentToolContext &context) {
    QList<AgentHostBackupRef> backups;
    QString problem;
    if (!m_host->backups(&backups, &problem)) {
        return errorResult(Agent::ErrorKind::ToolError, problem,
                           QStringLiteral("not_found"));
    }
    QJsonArray array;
    QString preview;
    for (const AgentHostBackupRef &backup : backups) {
        array.append(QJsonObject{{QStringLiteral("backupId"), backup.backupId},
                                 {QStringLiteral("owner"), backup.owner},
                                 {QStringLiteral("source"), backup.source},
                                 {QStringLiteral("label"), backup.label},
                                 {QStringLiteral("createdAt"), backup.createdAt.toString(Qt::ISODate)},
                                 {QStringLiteral("bytes"), backup.bytes},
                                 {QStringLiteral("sourceSessionId"), backup.sourceSessionId},
                                 {QStringLiteral("instanceId"), backup.instanceId},
                                 {QStringLiteral("restorable"), backup.restorable}});
        preview += QStringLiteral("%1 · %2 · %3\n")
                       .arg(backup.owner, backup.label,
                            backup.createdAt.toLocalTime().toString(QStringLiteral("yyyy-MM-dd HH:mm")));
    }
    QList<AgentDiagnosticProjection::Evidence> evidence;
    addEvidence(&evidence, QStringLiteral("tool"), QStringLiteral("backup.list"),
                QStringLiteral("%1 backup(s)").arg(backups.size()));
    const QJsonObject data{{QStringLiteral("count"), int(backups.size())},
                           {QStringLiteral("backups"), array},
                           {QStringLiteral("evidence"), evidenceJson(evidence)}};
    return deliverRead(context, call, AgentEgressPolicy::Kind::InstanceMetadata, QString(), QString(),
                       QCoreApplication::translate("AgentLauncherTools", "备份列表"),
                       QCoreApplication::translate("AgentLauncherTools", "维护备份：%1 份").arg(backups.size()), preview, data);
}

AgentToolResult AgentLauncherTools::handleUpgradeInspect(const Agent::ToolCall &call,
                                                         const AgentToolContext &context) {
    if (context.instanceId.isEmpty()) {
        return errorResult(Agent::ErrorKind::ToolError, QCoreApplication::translate("AgentLauncherTools", "会话尚未锁定实例。"),
                           QStringLiteral("missing_required_context"));
    }
    QJsonObject data;
    QString problem;
    const QString targetId = call.arguments.value(QStringLiteral("targetId")).toString().trimmed();
    if (!m_host->upgradeInspect(context.instanceId, targetId, &data, &problem)) {
        return errorResult(Agent::ErrorKind::ToolError, problem,
                           QStringLiteral("not_found"));
    }
    // 默认每个目标只回 id / 游戏版本 / 加载器 / 兼容性代码；说明文字只在 detail=full 或
    // 点名 targetId 时给（兼容性说明是整张表里最长的一段，多数与当次任务无关）。
    const bool full = wantsFull(call) || !targetId.isEmpty();
    const QJsonArray all = data.value(QStringLiteral("targets")).toArray();
    const auto total = data.value(QStringLiteral("total")).toInteger(all.size());
    QJsonArray targets;
    bool found = false;
    for (const QJsonValue &value : all) {
        const QJsonObject target = value.toObject();
        if (!targetId.isEmpty() && target.value(QStringLiteral("id")).toString() != targetId) {
            continue;
        }
        found = true;
        if (full) {
            targets.append(target);
            continue;
        }
        targets.append(QJsonObject{
            {QStringLiteral("id"), target.value(QStringLiteral("id")).toString()},
            {QStringLiteral("gameVersion"), target.value(QStringLiteral("gameVersion")).toString()},
            {QStringLiteral("loaderName"), target.value(QStringLiteral("loaderName")).toString()},
            {QStringLiteral("compatibility"), target.value(QStringLiteral("compatibility")).toString()}});
    }
    if (!targetId.isEmpty() && !found) {
        auto failure = errorResult(Agent::ErrorKind::ToolError, missingUpgradeTarget(targetId),
                                   QStringLiteral("not_found"));
        describeUpgradeScope(failure.data);
        return failure;
    }
    describeUpgradeScope(data);
    data.insert(QStringLiteral("targets"), targets);
    data.insert(QStringLiteral("truncated"), targetId.isEmpty() && targets.size() < total);
    data.insert(QStringLiteral("detail"), full ? QStringLiteral("full") : QStringLiteral("summary"));
    QList<AgentDiagnosticProjection::Evidence> evidence;
    addEvidence(&evidence, QStringLiteral("tool"), QStringLiteral("upgrade.inspect"),
                QStringLiteral("%1 of %2 installed local targets").arg(targets.size()).arg(total));
    data.insert(QStringLiteral("evidence"), evidenceJson(evidence));
    const QString summary = QCoreApplication::translate("AgentLauncherTools", "升级检查：列出 %1 个本地实例，共 %2 个")
                                .arg(targets.size()).arg(total);
    return deliverRead(context, call, AgentEgressPolicy::Kind::InstanceMetadata, QString(),
                       QString::fromUtf8(QJsonDocument(data).toJson(QJsonDocument::Compact)),
                       QCoreApplication::translate("AgentLauncherTools", "升级检查"), summary, summary, data);
}

AgentToolResult AgentLauncherTools::handleUpgradePreflight(const Agent::ToolCall &call,
                                                           const AgentToolContext &context) {
    if (context.instanceId.isEmpty()) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentLauncherTools", "会话尚未锁定实例。"),
                           QStringLiteral("missing_required_context"));
    }
    const QString targetId = call.arguments.value(QStringLiteral("targetId")).toString().trimmed();
    const QString gameVersion =
        call.arguments.value(QStringLiteral("gameVersion")).toString().trimmed();
    QString loader = call.arguments.value(QStringLiteral("loader")).toString().trimmed().toLower();
    const QString loaderVersion =
        call.arguments.value(QStringLiteral("loaderVersion")).toString().trimmed();
    if (targetId.isEmpty() ? gameVersion.isEmpty()
                           : (!gameVersion.isEmpty() || !loader.isEmpty() || !loaderVersion.isEmpty())) {
        return errorResult(
            Agent::ErrorKind::ToolError,
            QCoreApplication::translate("AgentLauncherTools",
                                        "请提供本地实例的 targetId，或提供 gameVersion 和可选的 loader、loaderVersion。两种方式请分开使用。"),
            QStringLiteral("invalid_arguments"));
    }
    if (targetId.isEmpty() && loader.isEmpty()) {
        AgentDiagnosticProjection::InstanceFacts facts;
        QString problem;
        if (m_host->instanceFacts(context.instanceId, &facts, &problem)) {
            loader = facts.loaderName.trimmed().toLower();
        }
    }
    AgentApprovalPolicy::Context policy;
    policy.sessionId = context.sessionId;
    policy.instanceId = context.instanceId;
    policy.strictEgress = context.strictEgress || m_strictEgress;
    policy.permissionMode = context.permissionMode;
    const AgentApprovalPolicy::Verdict verdict = AgentApprovalPolicy::decide(call, policy);
    if (verdict.action == AgentApprovalPolicy::Action::Block) {
        return errorResult(Agent::ErrorKind::ToolError, verdict.reason,
                           verdict.blockKind == AgentApprovalPolicy::BlockKind::Egress
                               ? QStringLiteral("permission_denied")
                               : QStringLiteral("unsupported_operation"));
    }
    Pending pending;
    pending.kind = Pending::Kind::UpgradePreflight;
    pending.call = call;
    pending.context = context;
    pending.targetId = targetId;
    pending.targetGameVersion = gameVersion;
    pending.targetLoader = loader;
    pending.targetLoaderVersion = loaderVersion;
    pending.egress = QJsonObject{
        {QStringLiteral("kind"), QStringLiteral("platform-query")},
        {QStringLiteral("decision"), QStringLiteral("confirm")},
        {QStringLiteral("reason"),
         QCoreApplication::translate("AgentLauncherTools",
                                     "向 Modrinth / CurseForge 发送模组文件的 SHA-1 与目标版本，"
                                     "不发送文件名；不下载、不写入文件。")},
        {QStringLiteral("redactionHits"), 0}};
    if (verdict.action == AgentApprovalPolicy::Action::Allow) {
        return startUpgradePreflight(pending);
    }
    const QString label = !targetId.isEmpty()
                              ? targetId
                              : (loader.isEmpty() ? gameVersion
                                                  : gameVersion + QStringLiteral(" / ") + loader);
    const QString summary =
        QCoreApplication::translate("AgentLauncherTools",
                                    "预检升级到 %1：算出每个模组的替换发行版与依赖闭包")
            .arg(label);
    AgentToolResult asked = approvalRequired(
        pending, QCoreApplication::translate("AgentLauncherTools", "升级预检"), summary, summary,
        QString(),
        QCoreApplication::translate("AgentLauncherTools", "只读：仅计算计划，不下载、不修改任何文件。"),
        pending.egress);
    AgentApprovalPolicy::annotateApprovalReason(verdict, &asked);
    return asked;
}

AgentToolResult AgentLauncherTools::startUpgradePreflight(const Pending &pending) {
    m_async.insert(pending.call.id, pending.call);
    const QString targetId = pending.targetId;
    const QJsonObject egress = pending.egress;
    const auto done = [this, call = pending.call, targetId, egress, alive = m_alive](
                          const QJsonObject &data, const QString &problem) {
        if (!alive->load()) return;  // 引擎已随关窗销毁
        if (!m_async.contains(call.id)) return;
        if (!problem.isEmpty()) {
            AgentToolResult failure = errorResult(
                Agent::ErrorKind::ToolError, problem,
                data.value(QStringLiteral("errorCode")).toString(QStringLiteral("network_error")));
            deliver(call, failure);
            return;
        }
        AgentToolResult out;
        out.status = AgentToolResult::Status::Ok;
        out.data = data;
        if (!targetId.isEmpty()) out.data.insert(QStringLiteral("targetId"), targetId);
        out.data.insert(QStringLiteral("egress"), egress);
        out.summary = data.value(QStringLiteral("summary")).toString(
            QCoreApplication::translate("AgentLauncherTools", "升级预检完成。"));
        deliver(call, out);
    };
    QString problem;
    QString errorCode;
    const bool started =
        !targetId.isEmpty()
            ? m_host->upgradePreflight(pending.context.instanceId, targetId, done, &problem,
                                       &errorCode)
            : m_host->upgradePreflightTarget(pending.context.instanceId, pending.targetGameVersion,
                                             pending.targetLoader, pending.targetLoaderVersion,
                                             done, &problem, &errorCode);
    if (!started) {
        m_async.remove(pending.call.id);
        if (!targetId.isEmpty() && errorCode == QStringLiteral("not_found")) {
            auto failure = errorResult(Agent::ErrorKind::ToolError, missingUpgradeTarget(targetId),
                                       errorCode);
            describeUpgradeScope(failure.data);
            return failure;
        }
        return errorResult(Agent::ErrorKind::ToolError,
                           problem.isEmpty()
                               ? QCoreApplication::translate("AgentLauncherTools",
                                                             "升级预检未能开始。")
                               : problem,
                           errorCode.isEmpty() ? QStringLiteral("unsupported_operation")
                                               : errorCode);
    }
    AgentToolResult result;
    result.status = AgentToolResult::Status::Pending;
    result.summary = QCoreApplication::translate("AgentLauncherTools", "正在预检升级…");
    return result;
}

AgentToolResult AgentLauncherTools::handleOpenPage(const Agent::ToolCall &call,
                                                   const AgentToolContext &context) {
    const QString page = call.name == QStringLiteral("upgrade.openWizard")
                             ? QStringLiteral("upgrade")
                             : call.arguments.value(QStringLiteral("page")).toString();
    AgentApprovalPolicy::Context policy;
    policy.sessionId = context.sessionId;
    policy.instanceId = context.instanceId;
    policy.strictEgress = context.strictEgress || m_strictEgress;
    policy.permissionMode = context.permissionMode;
    const AgentApprovalPolicy::Verdict verdict = AgentApprovalPolicy::decide(call, policy);
    if (verdict.action == AgentApprovalPolicy::Action::Block) {
        // 打开页面在只读会话里也会被闸拦：这个会话不给这个入口。
        return errorResult(Agent::ErrorKind::ToolError, verdict.reason,
                           QStringLiteral("unsupported_operation"));
    }
    QString problem;
    if (!m_host->openPage(page, context.instanceId, &problem)) {
        return errorResult(Agent::ErrorKind::ToolError, problem,
                           QStringLiteral("not_found"));
    }
    return autoResult(QJsonObject{{QStringLiteral("page"), page}},
                      QCoreApplication::translate("AgentLauncherTools", "已打开：%1").arg(page), QJsonObject(), false);
}
