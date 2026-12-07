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
    QList<AgentDiagnosticProjection::Evidence> evidence;
    addEvidence(&evidence, QStringLiteral("tool"), QStringLiteral("java.list"),
                QStringLiteral("%1 local Java major version(s)").arg(majors.size()));
    const QJsonObject data{{QStringLiteral("majors"), array},
                           {QStringLiteral("count"), int(majors.size())},
                           {QStringLiteral("evidence"), evidenceJson(evidence)}};
    return deliverRead(context, call, AgentEgressPolicy::Kind::InstanceMetadata, QString(), QString(),
                       QCoreApplication::translate("AgentLauncherTools", "本机 Java"),
                       QCoreApplication::translate("AgentLauncherTools", "本机 Java 主版本：%1 个").arg(majors.size()),
                       QString(), data);
}

AgentToolResult AgentLauncherTools::handleMemorySuggest(const Agent::ToolCall &call,
                                                        const AgentToolContext &context) {
    // 系统内存经宿主取：生产宿主读真机，评测夹具给固定值，建议值才不会随宿主机波动。
    const SystemMemory::Usage usage = m_host->systemMemory();
    int modCount = 0;
    if (!context.instanceId.isEmpty()) {
        AgentDiagnosticProjection::InstanceFacts facts;
        QString problem;
        if (m_host->instanceFacts(context.instanceId, &facts, &problem)) {
            modCount = facts.modCount;
        }
    }
    const int xmx = GlobalJavaSettings::suggestXmxMb(usage.totalMb, usage.availableMb, modCount);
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
        preview += QStringLiteral("%1 · %2 · %3 · %4\n")
                       .arg(backup.backupId, backup.owner, backup.label,
                            backup.createdAt.toString(QStringLiteral("yyyy-MM-dd HH:mm")));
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
    if (!m_host->upgradeInspect(context.instanceId, &data, &problem)) {
        return errorResult(Agent::ErrorKind::ToolError, problem,
                           QStringLiteral("not_found"));
    }
    QList<AgentDiagnosticProjection::Evidence> evidence;
    addEvidence(&evidence, QStringLiteral("tool"), QStringLiteral("upgrade.inspect"),
                QStringLiteral("%1 upgrade candidate target(s)")
                    .arg(data.value(QStringLiteral("targets")).toArray().size()));
    data.insert(QStringLiteral("evidence"), evidenceJson(evidence));
    const QString summary = QCoreApplication::translate("AgentLauncherTools", "升级检查：%1 个候选目标")
                                .arg(data.value(QStringLiteral("targets")).toArray().size());
    return deliverRead(context, call, AgentEgressPolicy::Kind::InstanceMetadata, QString(),
                       QString::fromUtf8(QJsonDocument(data).toJson(QJsonDocument::Compact)),
                       QCoreApplication::translate("AgentLauncherTools", "升级检查"), summary, summary, data);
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
        // 打开页面在只读模式里也会被闸拦：当前模式不允许这个入口。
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
