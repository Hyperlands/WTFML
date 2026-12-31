/**
 * @file AgentLauncherToolsDiagnostics.cpp
 * @brief `AgentLauncherTools` 的诊断、日志与崩溃报告工具（见 .hpp）。
 *
 * 这一份只管读盘与投影：启动/崩溃诊断、日志尾、日志搜索与按行读、崩溃报告快照与全文。
 * 路径、账户与硬件痕迹先过 `AgentRedaction` / `AgentDiagnosticProjection`，再进模型上下文。
 */

#include "AgentLauncherTools.hpp"

#include "AgentArtifactStore.hpp"
#include "AgentCrashSnapshot.hpp"
#include "AgentDiagnosticProjection.hpp"
#include "AgentKnowledgeRules.hpp"
#include "AgentLauncherToolsInternals.hpp"
#include "AgentLogIndex.hpp"
#include "AgentMixinOwnership.hpp"
#include "AgentRedaction.hpp"
#include "AgentRepairCases.hpp"
#include "manage/LaunchHistory.hpp"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QSet>
#include <QStringList>

using namespace AgentLauncherToolsInternals;

namespace {

/// 崩溃快照/全文的读盘上限（docs/dev/AGENT_AUTONOMY.md S5.3：报告 8 MB）。
constexpr int kSnapshotReadLimit = 8 * 1024 * 1024;
/// 没有崩溃报告时用的是日志尾，不能把 100 MB 全读进来。
constexpr int kSnapshotLogTailBytes = 512 * 1024;
constexpr int kMixinScanMaxJars = 300;
constexpr int kSegmentLines = 2000;
constexpr int kMaxSegments = 24;
constexpr int kSummaryLineChars = 200;

QString contentDigest(const QString &text) {
    return QString::fromLatin1(
        QCryptographicHash::hash(text.toUtf8(), QCryptographicHash::Sha256).toHex());
}

QString scrubLine(const QString &text, int *hits) {
    const AgentRedaction::Result redacted = AgentRedaction::redact(text);
    if (hits != nullptr) *hits += redacted.hits;
    // 路径之外还有账户与硬件痕迹：启动参数、MAC、SID、本机用户名。
    return AgentDiagnosticProjection::scrubLogText(redacted.text);
}

/// 读文件前 @p maxBytes 字节；@p truncated 说明原文件更长（不是读失败）。
bool readCapped(const QString &path, int maxBytes, QString *text, qint64 *bytes, bool *truncated) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return false;
    if (bytes != nullptr) *bytes = file.size();
    QByteArray data = file.read(qint64(maxBytes) + 1);
    if (truncated != nullptr) *truncated = data.size() > maxBytes;
    if (data.size() > maxBytes) data.truncate(maxBytes);
    if (text != nullptr) *text = QString::fromUtf8(data);
    return true;
}

/// 读文件末尾 @p maxBytes 字节（日志可以是几百 MB，不能全读）。
bool readTailCapped(const QString &path, int maxBytes, QString *text, qint64 *bytes,
                    bool *truncated) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return false;
    const qint64 size = file.size();
    if (bytes != nullptr) *bytes = size;
    if (truncated != nullptr) *truncated = size > maxBytes;
    if (size > maxBytes) file.seek(size - maxBytes);
    if (text != nullptr) *text = QString::fromUtf8(file.readAll());
    return true;
}

/// 服务端没有客户端实例目录；询问退出原因时直接读它自己的 logs/。
QList<AgentHostLogSource> serverLogSources(const QString &serverPath) {
    QList<AgentHostLogSource> out;
    if (serverPath.isEmpty()) return out;
    const QDir logs(QDir(serverPath).filePath(QStringLiteral("logs")));
    const QFileInfo directory(logs.absolutePath());
    if (!directory.isDir() || directory.isSymLink() || directory.isJunction()) return out;
    QStringList names = logs.entryList({QStringLiteral("latest.log"), QStringLiteral("*.log"),
                                        QStringLiteral("*.log.gz")},
                                       QDir::Files, QDir::Time);
    // latest.log 永远优先，其余按修改时间补在后面。
    names.removeAll(QStringLiteral("latest.log"));
    names.prepend(QStringLiteral("latest.log"));
    for (const QString &name : std::as_const(names)) {
        const QFileInfo info(logs.filePath(name));
        if (!info.isFile() || info.isSymLink()) continue;
        AgentHostLogSource source;
        source.key = name == QStringLiteral("latest.log") ? QStringLiteral("latest")
                                                          : QStringLiteral("server/") + name;
        source.label = QStringLiteral("servers/logs/") + name;
        source.path = info.absoluteFilePath();
        source.bytes = info.size();
        source.modifiedAt = info.lastModified();
        out.append(source);
    }
    return out;
}

QList<AgentHostCrashReport> serverCrashReports(const QString &serverPath) {
    const QDir reports(QDir(serverPath).filePath(QStringLiteral("crash-reports")));
    const QFileInfo directory(reports.absolutePath());
    if (!directory.isDir() || directory.isSymLink() || directory.isJunction()) return {};
    QList<AgentHostCrashReport> result;
    for (const auto &file : reports.entryInfoList({QStringLiteral("crash-*.txt")}, QDir::Files | QDir::NoSymLinks, QDir::Time)) {
        if (result.size() >= 100) break;
        result.append({file.fileName(), file.absoluteFilePath(), QStringLiteral("crash-reports/") + file.fileName(),
                       file.lastModified(), file.size(), {}});
    }
    return result;
}

/// 从尾部读到的字节里取最后 N 行；日志按 UTF-8 处理，坏字节按替换字符显示。
QStringList lastLogLines(const QString &text, int count) {
    QStringList lines = text.split(QLatin1Char('\n'));
    while (!lines.isEmpty() && lines.last().isEmpty()) lines.removeLast();
    if (lines.size() <= count) return lines;
    return lines.mid(lines.size() - count);
}

const AgentHostLogSource *pickLogSource(const QList<AgentHostLogSource> &sources,
                                       const QString &key) {
    if (sources.isEmpty()) return nullptr;
    if (key.isEmpty() || key == QStringLiteral("auto")) return &sources.constFirst();
    for (const AgentHostLogSource &source : sources) {
        if (source.key == key) return &source;
    }
    return nullptr;
}

/// 报告里点到的实例 id：只认路径末两段 `versions/<id>`（`--gameDir` 后面那条）或正文里的
/// `versions/<id>`，按出现顺序去重。盘符、用户名与上层目录都不回显。
/// `authoritative` 为 false 表示这份报告属于哪个实例**认不出** —— 认不出不等于「属于别的实例」，
/// 调用方照旧按锁定实例处理。三种认不出的情形：
/// - `--gameDir` 后面不是 `…/versions/<id>`：Java 8 的 ASCII 别名指向
///   `versions/.wtfml/cache/ascii/<哈希>/game`，不是实例目录；
/// - 线索落在启动器自己的内部目录（`versions/.wtfml/…` 底下的别名与智能体工作区）；
/// - 正文里的 id 被空格截断（实例名允许带空格，`My Pack` 只读到 `My`）。
struct ReportInstanceEvidence {
    QStringList ids;
    bool authoritative = false;
};

/// 路径末两段是不是 `versions/<id>`；是就给出 id。`.` 开头的是启动器内部目录，不算实例。
bool instanceIdFromPathTail(const QString &path, QString *id) {
    QString trimmed = path.trimmed();
    while (trimmed.endsWith(QLatin1Char('/')) && trimmed.size() > 1) trimmed.chop(1);
    const QStringList parts = trimmed.split(QLatin1Char('/'), Qt::SkipEmptyParts);
    if (parts.size() < 2) return false;
    if (parts.at(parts.size() - 2).compare(QStringLiteral("versions"), Qt::CaseInsensitive) != 0) {
        return false;
    }
    const QString last = parts.constLast();
    if (last.startsWith(QLatin1Char('.'))) return false;
    if (id != nullptr) *id = last;
    return true;
}

ReportInstanceEvidence reportInstanceEvidence(const QString &text) {
    ReportInstanceEvidence evidence;
    if (text.trimmed().isEmpty()) return evidence;
    QString normalized = text;
    normalized.replace(QLatin1Char('\\'), QLatin1Char('/'));
    const auto addId = [&evidence](const QString &id) {
        const QString trimmed = id.trimmed();
        if (trimmed.isEmpty()) return;
        for (const QString &existing : evidence.ids) {
            if (existing.compare(trimmed, Qt::CaseInsensitive) == 0) return;
        }
        evidence.ids.append(trimmed);
    };
    // 1) `--gameDir` 后面那条路径：报告自己的现场，认得出就算数；认不出就整份存疑。
    bool gameDirResolved = false;
    bool gameDirUnresolved = false;
    static const QRegularExpression gameDirPattern(
        QStringLiteral("--gameDir\\s+(?:\"([^\"]+)\"|'([^']+)'|([^\\s]+))"),
        QRegularExpression::CaseInsensitiveOption);
    auto gameDirMatches = gameDirPattern.globalMatch(normalized);
    while (gameDirMatches.hasNext()) {
        const auto match = gameDirMatches.next();
        QString path;
        for (int i = 1; i <= 3; ++i) {
            if (!match.captured(i).isEmpty()) {
                path = match.captured(i);
                break;
            }
        }
        QString id;
        if (instanceIdFromPathTail(path, &id)) {
            addId(id);
            gameDirResolved = true;
        } else {
            gameDirUnresolved = true;
        }
    }
    // 2) 正文里的 `versions/<id>`：id 后面紧跟路径分隔符、引号或文本结束时才算读全；
    //    被空格截断的（实例名带空格）记成认不出，不拿半个 id 去判「属于别的实例」。
    bool textAmbiguous = false;
    static const QRegularExpression versionsInText(
        QStringLiteral(R"((?:^|/)versions/([^/\s"']+))"), QRegularExpression::CaseInsensitiveOption);
    auto versionMatches = versionsInText.globalMatch(normalized);
    while (versionMatches.hasNext()) {
        const auto match = versionMatches.next();
        const QString id = match.captured(1);
        if (id.isEmpty() || id.startsWith(QLatin1Char('.'))) continue;
        const int end = match.capturedEnd(1);
        const bool readWhole = end >= normalized.size() ||
                               QStringLiteral("/\"'").contains(normalized.at(end));
        if (!readWhole) {
            textAmbiguous = true;
            continue;
        }
        addId(id);
    }
    evidence.authoritative =
        !evidence.ids.isEmpty() && !gameDirUnresolved && (gameDirResolved || !textAmbiguous);
    return evidence;
}

/// 报告距今多少小时（一位小数）；修改时间拿不到时由调用方给 null。
double reportAgeHours(const QDateTime &modifiedAt) {
    const qint64 seconds = modifiedAt.toUTC().secsTo(QDateTime::currentDateTimeUtc());
    return double(qMax<qint64>(0, seconds) * 10 / 3600) / 10.0;
}

/// @p reportId 为空 = 最新一份；非空时只认真实存在的文件名（不做路径拼接）。
bool pickCrashReport(const QList<AgentHostCrashReport> &reports, const QString &reportId,
                     AgentHostCrashReport *out) {
    if (reports.isEmpty()) return false;
    if (reportId.isEmpty()) {
        if (out != nullptr) *out = reports.constFirst();
        return true;
    }
    for (const AgentHostCrashReport &report : reports) {
        if (report.fileName == reportId) {
            if (out != nullptr) *out = report;
            return true;
        }
    }
    return false;
}

}  // namespace

AgentToolResult AgentLauncherTools::handleInstanceList(const Agent::ToolCall &call,
                                                       const AgentToolContext &context) {
    QList<AgentDiagnosticProjection::InstanceFacts> items;
    QString problem;
    if (!m_host->instanceList(&items, &problem)) {
        return errorResult(Agent::ErrorKind::ToolError, problem,
                           QStringLiteral("missing_required_context"));
    }
    if (!wantsFull(call)) {
        QJsonObject data{{QStringLiteral("count"), int(items.size())}};
        return deliverRead(context, call, AgentEgressPolicy::Kind::InstanceListSummary, QString(),
                           QString(), QCoreApplication::translate("AgentLauncherTools", "实例总数"),
                           QCoreApplication::translate("AgentLauncherTools", "当前游戏目录共有 %1 个实例。").arg(items.size()),
                           QString(), data);
    }
    QJsonArray array;
    for (const AgentDiagnosticProjection::InstanceFacts &facts : items) {
        array.append(facts.toJson());
    }
    QList<AgentDiagnosticProjection::Evidence> evidence;
    QString preview;
    for (const AgentDiagnosticProjection::InstanceFacts &facts : items) {
        preview += QCoreApplication::translate("AgentLauncherTools", "%1（%2 · %3）")
                       .arg(facts.instanceName, facts.minecraftVersion,
                            facts.loaderName.isEmpty()
                                ? QCoreApplication::translate("AgentLauncherTools", "原版")
                                : facts.loaderName) +
                   QLatin1Char('\n');
    }
    addEvidence(&evidence, QStringLiteral("tool"), QStringLiteral("instance.list"),
                QStringLiteral("%1 instance(s)").arg(items.size()));
    const QJsonObject data{{QStringLiteral("count"), int(items.size())},
                           {QStringLiteral("instances"), array},
                           {QStringLiteral("evidence"), evidenceJson(evidence)}};
    const QString content = QString::fromUtf8(
        QJsonDocument(array).toJson(QJsonDocument::Compact));
    return deliverRead(context, call, AgentEgressPolicy::Kind::InstanceListFull, QString(), content,
                       QCoreApplication::translate("AgentLauncherTools", "完整实例清单"),
                       QCoreApplication::translate("AgentLauncherTools", "完整清单：%1 项").arg(items.size()), preview, data);
}

AgentToolResult AgentLauncherTools::handleInstanceContext(const Agent::ToolCall &call,
                                                          const AgentToolContext &context) {
    if (context.instanceId.isEmpty()) {
        AgentToolResult result =
            errorResult(Agent::ErrorKind::ToolError, QCoreApplication::translate("AgentLauncherTools", "会话尚未锁定实例。"),
                        QStringLiteral("missing_required_context"));
        result.data = QJsonObject{{QStringLiteral("needsInstanceLock"), true}};
        return result;
    }
    AgentDiagnosticProjection::InstanceFacts facts;
    QString problem;
    if (!m_host->instanceFacts(context.instanceId, &facts, &problem)) {
        return errorResult(Agent::ErrorKind::ToolError, problem,
                           QStringLiteral("not_found"));
    }
    facts.instanceId = context.instanceId;
    QList<AgentDiagnosticProjection::Evidence> evidence;
    addEvidence(&evidence, QStringLiteral("tool"), QStringLiteral("instance.context"),
                QStringLiteral("Instance %1").arg(facts.instanceName));
    QJsonObject data = facts.toJson();
    data.insert(QStringLiteral("evidence"), evidenceJson(evidence));
    const QString summary =
        (facts.autoMemory
             ? QCoreApplication::translate("AgentLauncherTools", "%1（%2 · %3），自动内存估算 Xmx %4 MB")
             : QCoreApplication::translate("AgentLauncherTools", "%1（%2 · %3），Xmx %4 MB"))
            .arg(facts.instanceName, facts.minecraftVersion,
                 facts.loaderName.isEmpty() ? QCoreApplication::translate("AgentLauncherTools", "原版")
                                            : facts.loaderName)
            .arg(facts.xmxMb);
    return deliverRead(context, call, AgentEgressPolicy::Kind::InstanceMetadata, QString(),
                       QString::fromUtf8(QJsonDocument(data).toJson(QJsonDocument::Compact)),
                       QCoreApplication::translate("AgentLauncherTools", "锁定实例"), summary, summary, data);
}

AgentToolResult AgentLauncherTools::handleStartupDiagnosis(const Agent::ToolCall &call,
                                                           const AgentToolContext &context) {
    if (context.instanceId.isEmpty()) {
        return errorResult(Agent::ErrorKind::ToolError, QCoreApplication::translate("AgentLauncherTools", "会话尚未锁定实例。"),
                           QStringLiteral("missing_required_context"));
    }
    StartupDiagnosis::Report report;
    QString problem;
    if (!m_host->startupDiagnosis(context.instanceId, &report, &problem)) {
        return errorResult(Agent::ErrorKind::ToolError, problem,
                           QStringLiteral("not_found"));
    }
    AgentDiagnosticProjection::InstanceFacts facts;
    if (!m_host->instanceFacts(context.instanceId, &facts, &problem)) {
        facts.instanceId = context.instanceId;
    }
    facts.instanceId = context.instanceId;
    QList<AgentDiagnosticProjection::Evidence> evidence;
    QJsonObject data =
        AgentDiagnosticProjection::startup(report, facts, &evidence);
    if (!AgentDiagnosticProjection::hasContent(data) && evidence.isEmpty()) {
        data.insert(QStringLiteral("abnormal"), false);
        addEvidence(&evidence, QStringLiteral("diagnostic"), QStringLiteral("diagnostics.startup"),
                    QStringLiteral("Startup diagnosis found 0 problems and 0 warnings"));
        data.insert(QStringLiteral("evidence"), evidenceJson(evidence));
        data.insert(QStringLiteral("evidenceIds"), QJsonArray{evidence.constFirst().id});
        const QString summary =
            QCoreApplication::translate("AgentLauncherTools",
                                        "启动诊断未发现问题（0 个问题、0 条提醒）。");
        return deliverRead(context, call, AgentEgressPolicy::Kind::InstanceMetadata, QString(),
                           QString::fromUtf8(QJsonDocument(data).toJson(QJsonDocument::Compact)),
                           QCoreApplication::translate("AgentLauncherTools", "启动诊断"), summary,
                           summary, data);
    }
    data.insert(QStringLiteral("abnormal"), report.problems > 0 || report.warnings > 0);
    data.insert(QStringLiteral("evidence"), evidenceJson(evidence));
    const QString summary = QCoreApplication::translate("AgentLauncherTools", "启动诊断：%1 个问题、%2 条提醒")
                                .arg(report.problems)
                                .arg(report.warnings);
    const QString preview = report.toText();
    return deliverRead(context, call, AgentEgressPolicy::Kind::InstanceMetadata, QString(),
                       QString::fromUtf8(QJsonDocument(data).toJson(QJsonDocument::Compact)),
                       QCoreApplication::translate("AgentLauncherTools", "启动诊断"), summary, summary, data);
}

AgentToolResult AgentLauncherTools::handleCrashDiagnosis(const Agent::ToolCall &call,
                                                         const AgentToolContext &context) {
    if (!context.serverPath.isEmpty()) return handleCrashSnapshot(call, context);
    if (context.instanceId.isEmpty()) {
        return errorResult(Agent::ErrorKind::ToolError, QCoreApplication::translate("AgentLauncherTools", "会话尚未锁定实例。"),
                           QStringLiteral("missing_required_context"));
    }
    GameExitDiagnosis::Facts facts;
    QStringList hints;
    QString problem;
    if (!m_host->crashFacts(context.instanceId, &facts, &hints, &problem)) {
        return errorResult(Agent::ErrorKind::ToolError, problem,
                           QStringLiteral("not_found"));
    }
    AgentDiagnosticProjection::InstanceFacts instance;
    if (!m_host->instanceFacts(context.instanceId, &instance, &problem)) {
        instance.instanceId = context.instanceId;
    }
    instance.instanceId = context.instanceId;
    QList<AgentDiagnosticProjection::Evidence> evidence;
    QJsonObject data = AgentDiagnosticProjection::crash(facts, hints, instance, &evidence);
    if (!GameExitDiagnosis::isAbnormal(facts) && hints.isEmpty()) {
        data.insert(QStringLiteral("crashDetected"), false);
        data.insert(QStringLiteral("evidence"), evidenceJson(evidence));
        const QString summary = QCoreApplication::translate(
            "AgentLauncherTools", "最近一次启动正常退出，没有发现崩溃或异常。");
        return deliverRead(context, call, AgentEgressPolicy::Kind::InstanceMetadata, QString(),
                           summary, QCoreApplication::translate("AgentLauncherTools", "崩溃诊断"),
                           summary, summary, data);
    }
    data.insert(QStringLiteral("crashDetected"), GameExitDiagnosis::isAbnormal(facts));
    if (GameExitDiagnosis::isAbnormal(facts)) {
        QList<AgentHostCrashReport> reports;
        AgentHostCrashReport latest;
        if (m_host->crashReports(context.instanceId, &reports, nullptr) &&
            pickCrashReport(reports, QString(), &latest)) {
            data.insert(QStringLiteral("reportId"), latest.fileName);
            if (latest.modifiedAt.isValid()) {
                data.insert(QStringLiteral("crashAt"),
                            latest.modifiedAt.toUTC().toString(Qt::ISODate));
            }
        }
    }
    data.insert(QStringLiteral("evidence"), evidenceJson(evidence));
    const QString summary = GameExitDiagnosis::summary(facts);
    QString preview = summary;
    for (const QString &hint : hints) preview += QLatin1Char('\n') + hint;
    return deliverRead(context, call, AgentEgressPolicy::Kind::CrashReport, QString(),
                       preview, QCoreApplication::translate("AgentLauncherTools", "崩溃诊断"), summary, preview, data);
}

AgentToolResult AgentLauncherTools::handleLogsTail(const Agent::ToolCall &call,
                                                   const AgentToolContext &context) {
    if (context.instanceId.isEmpty() && context.serverPath.isEmpty()) {
        return errorResult(Agent::ErrorKind::ToolError, QCoreApplication::translate("AgentLauncherTools", "会话尚未锁定实例。"),
                           QStringLiteral("missing_required_context"));
    }
    const int lines = call.arguments.value(QStringLiteral("lines")).toInt(kLogTailLinesDefault);
    const int bounded = qBound(1, lines, kLogTailLinesMax);
    QList<AgentHostLogSource> sources;
    QString problem;
    if (!context.serverPath.isEmpty()) {
        sources = serverLogSources(context.serverPath);
    } else if (!m_host->logSources(context.instanceId, &sources, &problem)) {
        return errorResult(Agent::ErrorKind::ToolError, problem,
                           QStringLiteral("not_found"));
    }
    QStringList keys;
    for (const AgentHostLogSource &candidate : sources) keys.append(candidate.key);

    QString text;
    QString sourceLabel;
    QString resolvedSource;
    if (sources.isEmpty()) {
        if (context.serverPath.isEmpty() &&
            m_host->logTail(context.instanceId, bounded, &text, &sourceLabel, &problem)) {
            // 旧假宿主没有 logSources 只有 logTail：沿用旧路径，字段补空。
        } else if (!context.serverPath.isEmpty()) {
            return errorResult(Agent::ErrorKind::ToolError,
                               QCoreApplication::translate("AgentLauncherTools", "服务端目录下没有可读的 logs/latest.log。"),
                               QStringLiteral("not_found"));
        } else {
            return errorResult(Agent::ErrorKind::ToolError, problem,
                               QStringLiteral("not_found"));
        }
    } else {
        const AgentHostLogSource *source =
            pickLogSource(sources, call.arguments.value(QStringLiteral("source")).toString());
        if (source == nullptr) {
            AgentToolResult missing = errorResult(
                Agent::ErrorKind::ToolError,
                QCoreApplication::translate("AgentLauncherTools",
                                            "找不到该日志。source 仅接受日志来源键，可用的有：%1。")
                    .arg(keys.join(QStringLiteral(", "))),
                QStringLiteral("not_found"));
            missing.data.insert(QStringLiteral("availableSources"),
                                QJsonArray::fromStringList(keys));
            return missing;
        }
        if (!readTailCapped(source->path, kSnapshotLogTailBytes, &text, nullptr, nullptr)) {
            return errorResult(Agent::ErrorKind::ToolError,
                               QCoreApplication::translate("AgentLauncherTools", "无法读取日志。"),
                               QStringLiteral("not_found"));
        }
        text = lastLogLines(text, bounded).join(QLatin1Char('\n'));
        sourceLabel = source->label;
        resolvedSource = source->key;
    }
    const QString scrubbed = AgentDiagnosticProjection::scrubLogText(text);
    const AgentRedaction::Result redacted = AgentRedaction::redact(scrubbed);
    // 与崩溃快照、验证结果同一份 A6 分类：致命信号进 failureSignals，authlib 401 / DNS /
    // 更新检查这类环境噪音只进 nonFatalSignals，不当本次失败。
    const AgentDiagnosticProjection::LaunchFailureFindings findings =
        AgentDiagnosticProjection::launchFailureFindings(redacted.text);
    QList<AgentDiagnosticProjection::Evidence> evidence;
    addEvidence(&evidence, QStringLiteral("log"), sourceLabel,
                QStringLiteral("Last %2 line(s) of %1").arg(sourceLabel).arg(bounded),
                contentDigest(redacted.text));
    const QJsonObject data{{QStringLiteral("source"), sourceLabel},
                           {QStringLiteral("resolvedSource"), resolvedSource},
                           {QStringLiteral("availableSources"), QJsonArray::fromStringList(keys)},
                           {QStringLiteral("lines"), bounded},
                           {QStringLiteral("content"), redacted.text},
                           {QStringLiteral("redactionHits"), redacted.hits},
                           {QStringLiteral("failureSummary"), findings.summary},
                           {QStringLiteral("failureSignals"), findings.failureSignals},
                           {QStringLiteral("nonFatalSignals"), findings.nonFatalSignals},
                           {QStringLiteral("evidence"), evidenceJson(evidence)}};
    const QString summary = QCoreApplication::translate("AgentLauncherTools", "日志结尾：%1（%2 行）").arg(sourceLabel).arg(bounded);
    return deliverRead(context, call, AgentEgressPolicy::Kind::Log, sourceLabel, redacted.text,
                       QCoreApplication::translate("AgentLauncherTools", "日志结尾"), summary,
                       AgentRedaction::preview(redacted.text, 4000), data);
}

AgentToolResult AgentLauncherTools::handleCrashList(const Agent::ToolCall &call,
                                                    const AgentToolContext &context) {
    if (context.instanceId.isEmpty() && context.serverPath.isEmpty()) {
        return errorResult(Agent::ErrorKind::ToolError, QCoreApplication::translate("AgentLauncherTools", "会话尚未锁定实例。"),
                           QStringLiteral("missing_required_context"));
    }
    QList<AgentHostCrashReport> reports;
    QString problem;
    if (!context.serverPath.isEmpty()) {
        reports = serverCrashReports(context.serverPath);
    } else if (!m_host->crashReports(context.instanceId, &reports, &problem)) {
        return errorResult(Agent::ErrorKind::ToolError, problem,
                           QStringLiteral("not_found"));
    }
    if (!wantsFull(call)) {
        QJsonObject newest;
        if (!reports.isEmpty()) {
            const AgentHostCrashReport &latest = reports.first();
            newest = QJsonObject{{QStringLiteral("modifiedAt"),
                                  latest.modifiedAt.toString(Qt::ISODate)},
                                 {QStringLiteral("bytes"), latest.bytes},
                                 {QStringLiteral("head"),
                                  AgentDiagnosticProjection::sanitizeEvidence(latest.headText)}};
        }
        QList<AgentDiagnosticProjection::Evidence> evidence;
        addEvidence(&evidence, QStringLiteral("file"), QStringLiteral("crash-reports"),
                    QStringLiteral("%1 crash report(s)").arg(reports.size()));
        const QJsonObject data{{QStringLiteral("count"), int(reports.size())},
                               {QStringLiteral("latest"), newest},
                               {QStringLiteral("evidence"), evidenceJson(evidence)}};
        return deliverRead(context, call, AgentEgressPolicy::Kind::CrashReport, QString(),
                           newest.value(QStringLiteral("head")).toString(),
                           QCoreApplication::translate("AgentLauncherTools", "崩溃报告概况"),
                           QCoreApplication::translate("AgentLauncherTools", "崩溃报告：%1 份").arg(reports.size()),
                           QString(), data);
    }
    QString preview;
    for (const AgentHostCrashReport &report : reports) {
        preview += QCoreApplication::translate("AgentLauncherTools", "%1 · %2 字节 · %3")
                       .arg(report.fileName)
                       .arg(report.bytes)
                       .arg(report.modifiedAt.toString(QStringLiteral("yyyy-MM-dd HH:mm"))) +
                   QLatin1Char('\n');
    }
    QJsonArray names;
    for (const AgentHostCrashReport &report : reports) names.append(report.fileName);
    const QJsonObject data{{QStringLiteral("count"), int(reports.size())},
                           {QStringLiteral("names"), names}};
    return deliverRead(context, call, AgentEgressPolicy::Kind::FileNameList,
                       QStringLiteral("crash-reports"), preview,
                       QCoreApplication::translate("AgentLauncherTools", "崩溃报告清单"),
                       QCoreApplication::translate("AgentLauncherTools", "崩溃报告清单：%1 份").arg(reports.size()), preview, data);
}

AgentToolResult AgentLauncherTools::handleLogsSearch(const Agent::ToolCall &call,
                                                     const AgentToolContext &context) {
    if (context.instanceId.isEmpty() && context.serverPath.isEmpty()) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentLauncherTools", "会话尚未锁定实例。"),
                           QStringLiteral("missing_required_context"));
    }
    QList<AgentHostLogSource> sources;
    QString problem;
    if (!context.serverPath.isEmpty()) {
        sources = serverLogSources(context.serverPath);
    } else if (!m_host->logSources(context.instanceId, &sources, &problem)) {
        return errorResult(Agent::ErrorKind::ToolError, problem,
                           QStringLiteral("not_found"));
    }
    QStringList keys;
    for (const AgentHostLogSource &candidate : sources) keys.append(candidate.key);
    const QString requestedSource = call.arguments.value(QStringLiteral("source")).toString();
    const bool autoMode = requestedSource.isEmpty() || requestedSource == QStringLiteral("auto");

    QList<const AgentHostLogSource *> candidates;
    if (autoMode) {
        for (int i = 0; i < sources.size(); ++i) candidates.append(&sources.at(i));
    } else {
        const AgentHostLogSource *source = pickLogSource(sources, requestedSource);
        if (source != nullptr) candidates.append(source);
    }
    if (candidates.isEmpty()) {
        AgentToolResult missing = errorResult(
            Agent::ErrorKind::ToolError,
            keys.isEmpty()
                ? QCoreApplication::translate("AgentLauncherTools",
                                              "实例尚无可读的日志文件。")
                : QCoreApplication::translate("AgentLauncherTools",
                                              "找不到该日志。source 仅接受日志来源键，可用的有：%1。")
                      .arg(keys.join(QStringLiteral(", "))),
            QStringLiteral("not_found"));
        missing.data.insert(QStringLiteral("availableSources"), QJsonArray::fromStringList(keys));
        return missing;
    }
    AgentLogIndex::SearchOptions options;
    options.query = call.arguments.value(QStringLiteral("query")).toString();
    options.before = call.arguments.value(QStringLiteral("before")).toInt(0);
    options.after = call.arguments.value(QStringLiteral("after")).toInt(0);
    options.maxMatches = call.arguments.value(QStringLiteral("maxMatches")).toInt(50);
    options.maxChars = qBound(kLogSearchCharsMin,
                              call.arguments.value(QStringLiteral("maxChars"))
                                  .toInt(kLogSearchCharsMax),
                              kLogSearchCharsMax);
    options.countOnly = call.arguments.value(QStringLiteral("countOnly")).toBool(false);

    AgentLogIndex::SearchResult found;
    const AgentHostLogSource *source = nullptr;
    QJsonArray searchedSources;
    for (int i = 0; i < candidates.size(); ++i) {
        const AgentHostLogSource *candidate = candidates.at(i);
        AgentLogIndex::SearchResult current;
        if (!AgentLogIndex::search(candidate->path, options, &current, &problem)) {
            return errorResult(Agent::ErrorKind::ToolError, problem,
                               QStringLiteral("not_found"));
        }
        searchedSources.append(QJsonObject{
            {QStringLiteral("key"), candidate->key},
            {QStringLiteral("label"), candidate->label},
            {QStringLiteral("totalMatches"), current.totalMatches},
            {QStringLiteral("returned"), int(current.matches.size())},
            {QStringLiteral("truncated"), current.truncated}});
        if (i == 0) {
            found = current;
            source = candidate;
        }
        if (current.totalMatches > 0) {
            found = current;
            source = candidate;
            break;
        }
        if (!autoMode) break;
    }
    if (source == nullptr) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentLauncherTools",
                                                       "实例尚无可读的日志文件。"),
                           QStringLiteral("not_found"));
    }
    int redactionHits = 0;
    QJsonArray matches;
    QString preview;
    // countOnly：只要命中总数，正文与上下文都不收（`found.matches` 本来就是空的）。
    for (const AgentLogIndex::Match &match : found.matches) {
        QJsonArray contextLines;
        for (const AgentLogIndex::Line &line : match.context) {
            contextLines.append(QJsonObject{
                {QStringLiteral("line"), line.number},
                {QStringLiteral("text"), scrubLine(line.text, &redactionHits)}});
        }
        const QString text = scrubLine(match.text, &redactionHits);
        matches.append(QJsonObject{{QStringLiteral("line"), match.line},
                                   {QStringLiteral("text"), text},
                                   {QStringLiteral("context"), contextLines}});
        preview += QStringLiteral("%1: %2\n").arg(match.line).arg(text);
    }
    QList<AgentDiagnosticProjection::Evidence> evidence;
    addEvidence(&evidence, QStringLiteral("log"), source->label,
                QStringLiteral("%1 search match(es)").arg(found.totalMatches),
                contentDigest(preview));
    const QJsonObject data{
        {QStringLiteral("source"), source->label},
        {QStringLiteral("resolvedSource"), source->key},
        {QStringLiteral("availableSources"), QJsonArray::fromStringList(keys)},
        {QStringLiteral("searchedSources"), searchedSources},
        {QStringLiteral("query"), options.query},
        {QStringLiteral("totalMatches"), found.totalMatches},
        {QStringLiteral("returned"), int(found.matches.size())},
        {QStringLiteral("maxMatches"), options.maxMatches},
        {QStringLiteral("maxChars"), options.maxChars},
        {QStringLiteral("countOnly"), options.countOnly},
        {QStringLiteral("bytes"), double(found.bytes)},
        {QStringLiteral("scannedLines"), found.scannedLines},
        {QStringLiteral("truncated"), found.truncated},
        {QStringLiteral("budgetExceeded"), found.budgetExceeded},
        {QStringLiteral("redactionHits"), redactionHits},
        {QStringLiteral("matches"), matches},
        {QStringLiteral("evidence"), evidenceJson(evidence)}};
    const QString summary =
        options.countOnly
            ? QCoreApplication::translate("AgentLauncherTools", "日志搜索：命中 %1 处（只计数）")
                  .arg(found.totalMatches)
            : QCoreApplication::translate("AgentLauncherTools", "日志搜索：命中 %1 处（返回 %2 处）")
                  .arg(found.totalMatches)
                  .arg(found.matches.size());
    return deliverRead(context, call, AgentEgressPolicy::Kind::Log, source->label, preview,
                       QCoreApplication::translate("AgentLauncherTools", "搜索日志"), summary,
                       AgentRedaction::preview(preview, 4000), data);
}

AgentToolResult AgentLauncherTools::handleLogsReadRange(const Agent::ToolCall &call,
                                                        const AgentToolContext &context) {
    if (context.instanceId.isEmpty() && context.serverPath.isEmpty()) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentLauncherTools", "会话尚未锁定实例。"),
                           QStringLiteral("missing_required_context"));
    }
    QList<AgentHostLogSource> sources;
    QString problem;
    if (!context.serverPath.isEmpty()) {
        sources = serverLogSources(context.serverPath);
    } else if (!m_host->logSources(context.instanceId, &sources, &problem)) {
        return errorResult(Agent::ErrorKind::ToolError, problem,
                           QStringLiteral("not_found"));
    }
    QStringList keys;
    for (const AgentHostLogSource &candidate : sources) keys.append(candidate.key);
    const AgentHostLogSource *source =
        pickLogSource(sources, call.arguments.value(QStringLiteral("source")).toString());
    if (source == nullptr) {
        AgentToolResult missing = errorResult(
            Agent::ErrorKind::ToolError,
            keys.isEmpty()
                ? QCoreApplication::translate("AgentLauncherTools",
                                              "实例尚无可读的日志文件。")
                : QCoreApplication::translate("AgentLauncherTools",
                                              "找不到该日志。source 仅接受日志来源键，可用的有：%1。")
                      .arg(keys.join(QStringLiteral(", "))),
            QStringLiteral("not_found"));
        missing.data.insert(QStringLiteral("availableSources"), QJsonArray::fromStringList(keys));
        return missing;
    }
    const int startLine = call.arguments.value(QStringLiteral("startLine")).toInt();
    if (startLine < 1) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentLauncherTools", "startLine 从 1 开始。"),
                           QStringLiteral("invalid_arguments"));
    }
    const int lineCount = qBound(1, call.arguments.value(QStringLiteral("lineCount"))
                                        .toInt(kLogRangeLinesDefault),
                                 AgentLogIndex::maxLinesLimit());
    // 字符预算的上限跟着索引走（256 KB）：schema 与 handler 两边都不再夹在默认值上，
    // 默认值见 `kLogRangeCharsDefault` —— 模型不写就按默认页读，写了就能一次读完。
    const int charBudget = qBound(1, call.arguments.value(QStringLiteral("maxChars"))
                                         .toInt(kLogRangeCharsDefault),
                                  AgentLogIndex::maxCharsLimit());
    AgentLogIndex::LineRange range;
    if (!AgentLogIndex::readRange(source->path, startLine, lineCount, charBudget, &range, &problem)) {
        return errorResult(Agent::ErrorKind::ToolError, problem,
                           QStringLiteral("not_found"));
    }
    int redactionHits = 0;
    QJsonArray lines;
    QString preview;
    for (const AgentLogIndex::Line &line : range.lines) {
        const QString text = scrubLine(line.text, &redactionHits);
        lines.append(QJsonObject{{QStringLiteral("line"), line.number},
                                 {QStringLiteral("text"), text}});
        preview += text;
        preview += QLatin1Char('\n');
    }
    QList<AgentDiagnosticProjection::Evidence> evidence;
    addEvidence(&evidence, QStringLiteral("log"), source->label,
                QStringLiteral("Lines %1-%2 (total %3)")
                    .arg(range.firstLine)
                    .arg(range.lastLine)
                    .arg(range.totalLines),
                contentDigest(preview));
    // 续页起点由 readRange 决定：已返回截断前缀时前进到下一行，避免超长行原地打转；
    // 没有下一页时给 null。
    const QJsonValue nextStartLine =
        range.nextStartLine > 0 && range.nextStartLine <= range.totalLines
            ? QJsonValue(range.nextStartLine)
            : QJsonValue(QJsonValue::Null);
    // 这次为什么停：模型靠它分清「预算不够」与「已经读完」，不用再靠 truncated 猜。
    QString truncatedBy = QStringLiteral("line_count");
    if (range.stop == AgentLogIndex::LineRange::Stop::CharBudget) {
        truncatedBy = QStringLiteral("char_budget");
    } else if (range.stop == AgentLogIndex::LineRange::Stop::EndOfFile) {
        truncatedBy = QStringLiteral("eof");
    }
    // 还有下一页时直接给出续读参数：字符预算卡住的那一页把预算翻四倍（不超索引上限）。
    const QJsonValue suggestedNext =
        range.nextStartLine > 0 && range.nextStartLine <= range.totalLines
            ? QJsonValue(QJsonObject{
                  {QStringLiteral("startLine"), range.nextStartLine},
                  {QStringLiteral("lineCount"), lineCount},
                  {QStringLiteral("maxChars"),
                   range.stop == AgentLogIndex::LineRange::Stop::CharBudget
                       ? qMin(AgentLogIndex::maxCharsLimit(),
                              qMax(charBudget * 4, kLogRangeCharsDefault))
                       : charBudget}})
            : QJsonValue(QJsonValue::Null);
    const QJsonObject data{
        {QStringLiteral("source"), source->label},
        {QStringLiteral("resolvedSource"), source->key},
        {QStringLiteral("availableSources"), QJsonArray::fromStringList(keys)},
        {QStringLiteral("firstLine"), range.firstLine},
        {QStringLiteral("lastLine"), range.lastLine},
        {QStringLiteral("nextStartLine"), nextStartLine},
        {QStringLiteral("truncatedBy"), truncatedBy},
        {QStringLiteral("suggestedNext"), suggestedNext},
        {QStringLiteral("indexComplete"), range.indexComplete},
        {QStringLiteral("totalLines"), range.totalLines},
        {QStringLiteral("truncated"), range.truncated},
        {QStringLiteral("truncatedLine"), range.truncatedLine},
        {QStringLiteral("redactionHits"), redactionHits},
        {QStringLiteral("lines"), lines},
        {QStringLiteral("evidence"), evidenceJson(evidence)}};
    const QString summary = QCoreApplication::translate("AgentLauncherTools", "日志第 %1–%2 行（共 %3 行）")
                                .arg(range.firstLine)
                                .arg(range.lastLine)
                                .arg(range.totalLines);
    return deliverRead(context, call, AgentEgressPolicy::Kind::Log, source->label, preview,
                       QCoreApplication::translate("AgentLauncherTools", "按行读日志"), summary,
                       AgentRedaction::preview(preview, 4000), data);
}

AgentToolResult AgentLauncherTools::handleCrashSnapshot(const Agent::ToolCall &call,
                                                        const AgentToolContext &context) {
    if (context.instanceId.isEmpty() && context.serverPath.isEmpty()) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentLauncherTools", "会话尚未锁定实例。"),
                           QStringLiteral("missing_required_context"));
    }
    QString problem;
    AgentDiagnosticProjection::InstanceFacts facts;
    bool hasInstanceFacts = false;
    if (context.serverPath.isEmpty()) {
        hasInstanceFacts = m_host->instanceFacts(context.instanceId, &facts, &problem);
        facts.instanceId = context.instanceId;
    } else {
        facts.instanceId = context.serverId;
        facts.instanceName = context.instanceName;
    }

    const QString requestedId = call.arguments.value(QStringLiteral("reportId")).toString();
    QList<AgentHostCrashReport> reports;
    if (!context.serverPath.isEmpty()) reports = serverCrashReports(context.serverPath);
    else m_host->crashReports(context.instanceId, &reports, &problem);
    AgentHostCrashReport report;
    QString text;
    QString label;
    QString sourceKind;
    QString reportId;
    QDateTime sourceModifiedAt;
    qint64 bytes = 0;
    bool truncated = false;
    if (pickCrashReport(reports, requestedId, &report)) {
        if (!readCapped(report.path, kSnapshotReadLimit, &text, &bytes, &truncated)) {
            return errorResult(Agent::ErrorKind::ToolError,
                               QCoreApplication::translate("AgentLauncherTools", "无法读取崩溃报告。"),
                               QStringLiteral("not_found"));
        }
        label = report.label;
        sourceKind = QStringLiteral("crash-report");
        reportId = report.fileName;
        sourceModifiedAt = report.modifiedAt;
    } else if (!requestedId.isEmpty()) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentLauncherTools", "找不到该崩溃报告；请先用 crash.list 查看可用的报告。"),
                           QStringLiteral("not_found"));
    } else {
        // 没有崩溃报告也可能崩过（进程直接死掉）：退回日志尾，并标明来源是日志。
        QList<AgentHostLogSource> sources;
        if (!context.serverPath.isEmpty()) sources = serverLogSources(context.serverPath);
        else m_host->logSources(context.instanceId, &sources, &problem);
        if (sources.isEmpty()) {
            return errorResult(Agent::ErrorKind::ToolError,
                               QCoreApplication::translate("AgentLauncherTools", "没有崩溃报告，也没有可读的游戏日志。"),
                               QStringLiteral("not_found"));
        }
        const AgentHostLogSource &source = sources.constFirst();
        if (!readTailCapped(source.path, kSnapshotLogTailBytes, &text, &bytes, &truncated)) {
            return errorResult(Agent::ErrorKind::ToolError,
                               QCoreApplication::translate("AgentLauncherTools", "无法读取日志。"),
                               QStringLiteral("not_found"));
        }
        label = source.label;
        sourceKind = context.serverPath.isEmpty() ? QStringLiteral("game-log") : QStringLiteral("server-log");
        sourceModifiedAt = source.modifiedAt;
    }

    QStringList staleReasons;
    QJsonObject latestLaunch;
    QString currentLaunchText;
    bool currentLaunchTruncated = false;
    // 报告属于哪个实例：读得到 id 且没有一个等于锁定实例，这份报告就不是本次现场。
    // 不看最近一次启动记录在不在 —— 记录丢了也照样认得出「报告是别的实例的」。
    // 报告里顺带提到别的实例时，报的仍是它所属的那一个：命中锁定实例就报锁定实例的 id。
    // 认不出（ASCII 别名、内部目录、id 被空格截断）时既不报 id 也不判成别的实例。
    const ReportInstanceEvidence instanceEvidence = reportInstanceEvidence(text);
    QString reportInstanceId;
    bool matchesLockedInstance = true;
    if (!instanceEvidence.ids.isEmpty()) {
        bool matched = false;
        for (const QString &id : instanceEvidence.ids) {
            if (!context.instanceId.isEmpty() &&
                id.compare(context.instanceId, Qt::CaseInsensitive) == 0) {
                matched = true;
                reportInstanceId = id;
                break;
            }
        }
        if (!matched && instanceEvidence.authoritative) {
            reportInstanceId = instanceEvidence.ids.constFirst();
            matchesLockedInstance = context.instanceId.isEmpty();
        }
    }
    if (context.serverPath.isEmpty()) {
        LaunchHistory::Record latestRecord;
        const QList<LaunchHistory::Record> records =
            LaunchHistory::load(LaunchHistory::historyPath());
        for (const LaunchHistory::Record &record : records) {
            if (record.instanceId != context.instanceId || !record.isValid()) continue;
            if (!latestRecord.isValid() || record.startedAt > latestRecord.startedAt) {
                latestRecord = record;
            }
        }
        if (latestRecord.isValid()) {
            if (latestRecord.startedAt.isValid() && sourceModifiedAt.isValid() &&
                latestRecord.startedAt > sourceModifiedAt) {
                staleReasons.append(QStringLiteral("latest_launch_newer_than_report"));
            }
        }
        if (!matchesLockedInstance) {
            staleReasons.append(QStringLiteral("report_game_dir_mismatch"));
        }
        if (!staleReasons.isEmpty()) {
            // 启动记录丢了也照样给最新启动日志的结论（startedAt 为 null、退出码未知）：
            // 报告不属于本实例时正是靠这份日志定位，光等启动记录会把路堵死。
            latestLaunch = QJsonObject{
                {QStringLiteral("startedAt"),
                 latestRecord.isValid()
                     ? QJsonValue(latestRecord.startedAt.toUTC().toString(Qt::ISODate))
                     : QJsonValue(QJsonValue::Null)},
                {QStringLiteral("exitCode"), latestRecord.isValid() ? latestRecord.exitCode : -1},
                {QStringLiteral("exitCodeKnown"),
                 latestRecord.isValid() && latestRecord.exitCode != -1},
                {QStringLiteral("logSource"), QString()},
                {QStringLiteral("summary"), QString()},
                {QStringLiteral("failureSignals"), QJsonArray{}},
                {QStringLiteral("nonFatalSignals"), QJsonArray{}}};
            QList<AgentHostLogSource> sources;
            if (m_host->logSources(context.instanceId, &sources, &problem)) {
                const AgentHostLogSource *launcher = pickLogSource(sources, "launcher");
                if (launcher != nullptr) {
                    QString launcherText;
                    qint64 launcherBytes = 0;
                    bool launcherTruncated = false;
                    if (readTailCapped(launcher->path, kSnapshotLogTailBytes, &launcherText,
                                       &launcherBytes, &launcherTruncated)) {
                        latestLaunch.insert(QStringLiteral("logSource"), launcher->key);
                        currentLaunchText = launcherText;
                        currentLaunchTruncated = launcherTruncated;
                        // 与 logs.tail、repair.verify 同一份 A6 分类：authlib 401 / DNS /
                        // 更新检查这类环境噪音只进 nonFatalSignals，不当本次失败。
                        const AgentDiagnosticProjection::LaunchFailureFindings finding =
                            AgentDiagnosticProjection::launchFailureFindings(launcherText);
                        latestLaunch.insert(QStringLiteral("failureSignals"),
                                             finding.failureSignals);
                        latestLaunch.insert(QStringLiteral("nonFatalSignals"),
                                             finding.nonFatalSignals);
                        if (!finding.summary.isEmpty()) {
                            latestLaunch.insert(QStringLiteral("summary"), finding.summary);
                        }
                    }
                }
            }
            if (latestLaunch.value(QStringLiteral("summary")).toString().isEmpty()) {
                GameExitDiagnosis::Facts exitFacts;
                QStringList exitHints;
                QString exitProblem;
                if (m_host->crashFacts(context.instanceId, &exitFacts, &exitHints, &exitProblem)) {
                    latestLaunch.insert(
                        QStringLiteral("summary"),
                        AgentDiagnosticProjection::scrubLogText(
                            GameExitDiagnosis::summary(exitFacts)));
                }
            }
        }
    }

    // 报告陈旧且读得到最新启动日志：解析源就是这一份日志，旧报告只是历史。旧报告拼在前面会让
    // `parsed` 锁死在旧报告的异常与前 40 帧堆栈上，Mixin 归属扫描也只看得到旧配置（#501 第 1 条）。
    const bool analyzeCurrentLaunch =
        !staleReasons.isEmpty() && !currentLaunchText.trimmed().isEmpty();
    AgentCrashSnapshot::SnapshotInput input;
    input.parsed = analyzeCurrentLaunch
                       ? AgentCrashSnapshot::parse(currentLaunchText, currentLaunchTruncated)
                       : AgentCrashSnapshot::parse(text, truncated);
    input.rules = AgentKnowledge::loadCrashRules();
    input.fallback.minecraftVersion = facts.minecraftVersion;
    input.fallback.loader = facts.loaderName;
    input.fallback.loaderVersion = facts.loaderVersion;
    input.fallback.javaMajor = facts.usedJavaMajor;
    input.sourceKind = sourceKind;
    input.sourceLabel = label;
    input.reportId = reportId;
    input.sourceModifiedAt = sourceModifiedAt;
    input.bytes = bytes;
    input.reportStale = !staleReasons.isEmpty();
    input.currentLaunchText = currentLaunchText;
    for (const AgentCrashSnapshot::ModEntry &entry : input.parsed.modList) {
        input.modVersions.insert(entry.modId.toLower(), entry.version);
        if (!entry.fileName.isEmpty()) {
            input.modFileNames.insert(entry.modId.toLower(), entry.fileName);
        }
    }
    // 只在文本真的点名了 mixin 配置时才扫 JAR：那是这个工具里唯一要起外部进程的一步。
    if (!context.instanceId.isEmpty() && !input.parsed.mixinConfigs.isEmpty()) {
        QString modsPath;
        QString mixinProblem;
        if (m_host->modsDirectory(context.instanceId, &modsPath, &mixinProblem)) {
            int skipped = 0;
            const QList<AgentMixinOwnership::Entry> owners =
                AgentMixinOwnership::scan(modsPath, kMixinScanMaxJars, &skipped, &mixinProblem);
            for (const AgentMixinOwnership::Entry &entry : owners) {
                if (entry.modId.isEmpty()) continue;
                input.mixinOwners.insert(entry.config, entry.modId);
                if (!entry.fileName.isEmpty()) {
                    input.mixinOwnerFiles.insert(entry.config, entry.fileName);
                    // mixin 扫到的 JAR 文件名也能给 `suspects[].fileName` 兜底：
                    // Fabric / 日志里的模组清单不带文件名。
                    const QString key = entry.modId.toLower();
                    if (!input.modFileNames.contains(key)) {
                        input.modFileNames.insert(key, entry.fileName);
                    }
                }
            }
        }
    }
    const AgentCrashSnapshot::Snapshot snapshot = AgentCrashSnapshot::build(input);
    QJsonObject data = snapshot.json;
    if (context.serverPath.isEmpty()) data.insert(QStringLiteral("instanceId"), context.instanceId);
    else data.insert(QStringLiteral("serverId"), context.serverId);
    // 已查得的实例事实直接带上：OOM 与 Java 崩溃原本还要再跑一次 `instance.context` / `settings.get`
    // 才能拿到内存与 Java 需求（#499 第 3 项）。读不到实例事实时不给这个键 —— 一份全 0 的摘要
    // 会被读成「没装模组」。服务端会话没有实例事实，同样不给。
    if (hasInstanceFacts) data.insert(QStringLiteral("instance"), facts.toJson());
    if (sourceKind == QStringLiteral("game-log") &&
        input.parsed.kind == QStringLiteral("game-log")) {
        // 来源为普通游戏日志时，须上一次启动确实异常退出（与 diagnostics.crash 同判据）才算崩溃。
        GameExitDiagnosis::Facts exitFacts;
        QStringList exitHints;
        QString exitProblem;
        const bool abnormalExit =
            m_host->crashFacts(context.instanceId, &exitFacts, &exitHints, &exitProblem) &&
            GameExitDiagnosis::isAbnormal(exitFacts);
        data.insert(QStringLiteral("crashDetected"),
                    data.value(QStringLiteral("crashDetected")).toBool() && abnormalExit);
    }
    const QJsonObject crash = data.value(QStringLiteral("crash")).toObject();
    const QString exception = crash.value(QStringLiteral("exception")).toString();
    const QString phase = crash.value(QStringLiteral("phase")).toString();
    // 症状键：结构字段拼出来的本地键，喂给 repair.begin 后能把结果记进病例库。
    const QString signature = AgentRepairCase::crashSignature(exception, phase,
                                                             snapshot.matchedRuleIds);
    if (!signature.isEmpty()) data.insert(QStringLiteral("signature"), signature);
    // 病例库默认关闭；开着时只给排在前面的几条动作标签与结果统计，不给原文和路径。
    AgentRepairCase::Store cases;
    QJsonArray priorCases;
    for (const AgentRepairCase::Entry &entry : cases.ranked(signature, 3)) {
        priorCases.append(entry.toModelJson());
    }
    if (!priorCases.isEmpty()) data.insert(QStringLiteral("priorCases"), priorCases);
    data.insert(QStringLiteral("staleCrashReport"), !staleReasons.isEmpty());
    data.insert(QStringLiteral("staleReasons"), QJsonArray::fromStringList(staleReasons));
    data.insert(QStringLiteral("sourceModifiedAt"),
                sourceModifiedAt.isValid()
                    ? sourceModifiedAt.toUTC().toString(Qt::ISODate)
                    : QString());
    data.insert(QStringLiteral("reportInstanceId"), reportInstanceId);
    data.insert(QStringLiteral("matchesLockedInstance"), matchesLockedInstance);
    if (sourceModifiedAt.isValid()) {
        data.insert(QStringLiteral("reportAgeHours"), reportAgeHours(sourceModifiedAt));
    } else {
        data.insert(QStringLiteral("reportAgeHours"), QJsonValue(QJsonValue::Null));
    }
    if (!staleReasons.isEmpty()) {
        // 启动记录与最新日志一样都拿不到时不塞空对象：空壳会被读成「有结论」，实际什么都没有。
        const bool hasLaunchFacts =
            !latestLaunch.isEmpty() &&
            (!latestLaunch.value(QStringLiteral("startedAt")).isNull() ||
             !latestLaunch.value(QStringLiteral("logSource")).toString().isEmpty() ||
             !latestLaunch.value(QStringLiteral("summary")).toString().isEmpty());
        if (hasLaunchFacts) {
            data.insert(QStringLiteral("latestLaunch"), latestLaunch);
            data.insert(QStringLiteral("suggestedAction"),
                        QStringLiteral("check_latest_launch_log"));
        }
    }
    if (!matchesLockedInstance) {
        // 报告属于别的实例：它的嫌疑与建议验证一律作废，直接给最新日志与复现两条路。
        data.insert(QStringLiteral("suspects"), QJsonArray{});
        data.insert(QStringLiteral("recommendedTests"), QJsonArray{});
        data.insert(QStringLiteral("nextTools"),
                    QJsonArray{QStringLiteral("logs.tail"),
                               QStringLiteral("instance.testLaunch")});
    }
    QString baseSummary =
        QCoreApplication::translate("AgentLauncherTools", "崩溃快照：%1，阶段 %2，命中 %3 条规则，嫌疑 %4 个")
            .arg(exception.isEmpty()
                     ? QCoreApplication::translate("AgentLauncherTools", "未识别异常")
                     : exception,
                 phase)
            .arg(snapshot.matchedRuleIds.size())
            .arg(data.value(QStringLiteral("suspects")).toArray().size());
    const QString summary = !matchesLockedInstance
        ? QCoreApplication::translate("AgentLauncherTools",
                                      "崩溃快照（该报告不属于锁定的实例，不能据此下结论）：%1")
              .arg(baseSummary)
        : staleReasons.isEmpty()
              ? baseSummary
              : QCoreApplication::translate("AgentLauncherTools",
                                            "崩溃快照（报告可能已过期，请以最新启动日志为准）：%1")
                    .arg(baseSummary);
    const QString content = QString::fromUtf8(QJsonDocument(data).toJson(QJsonDocument::Compact));
    return deliverRead(context, call, AgentEgressPolicy::Kind::CrashReport, label, content,
                       QCoreApplication::translate("AgentLauncherTools", "崩溃快照"), summary, summary, data);
}

AgentToolResult AgentLauncherTools::handleCrashReadFull(const Agent::ToolCall &call,
                                                        const AgentToolContext &context) {
    if (context.instanceId.isEmpty() && context.serverPath.isEmpty()) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentLauncherTools", "会话尚未锁定实例。"),
                           QStringLiteral("missing_required_context"));
    }
    const QString reportId = call.arguments.value(QStringLiteral("reportId")).toString();
    QList<AgentHostCrashReport> reports;
    QString problem;
    if (!context.serverPath.isEmpty()) {
        reports = serverCrashReports(context.serverPath);
    } else if (!m_host->crashReports(context.instanceId, &reports, &problem)) {
        return errorResult(Agent::ErrorKind::ToolError, problem,
                           QStringLiteral("not_found"));
    }
    AgentHostCrashReport report;
    if (reportId.isEmpty() || !pickCrashReport(reports, reportId, &report)) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentLauncherTools", "找不到该崩溃报告；请先用 crash.list 查看可用的报告。"),
                           QStringLiteral("not_found"));
    }
    QString raw;
    qint64 bytes = 0;
    bool truncated = false;
    if (!readCapped(report.path, kSnapshotReadLimit, &raw, &bytes, &truncated)) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentLauncherTools", "无法读取崩溃报告。"),
                           QStringLiteral("not_found"));
    }
    // 本机路径、账户与硬件痕迹先换掉再进 artifact：artifact.read 只做凭据遮挡，不管这些。
    const QString text = AgentDiagnosticProjection::scrubLogText(raw);
    AgentArtifactStore artifacts;
    QString artifactId;
    QString artifactProblem;
    if (!artifacts.putModelReadable(context.sessionId, text, &artifactId, &artifactProblem)) {
        return errorResult(Agent::ErrorKind::ToolError, artifactProblem,
                           QStringLiteral("missing_required_context"));
    }

    const QStringList lines = text.split(QLatin1Char('\n'));
    QJsonArray segments;
    QString firstSummary;
    int offset = 0;
    int segmentIndex = 0;
    for (int start = 0; start < lines.size() && segmentIndex < kMaxSegments;) {
        const int end = qMin(start + kSegmentLines, int(lines.size()));
        QStringList picked;
        for (int i = start; i < end && picked.size() < 2; ++i) {
            const QString trimmed = lines.at(i).trimmed();
            if (trimmed.isEmpty()) continue;
            const bool heading = trimmed.startsWith(QStringLiteral("--")) ||
                                 trimmed.startsWith(QStringLiteral("Caused by:")) ||
                                 trimmed.startsWith(QStringLiteral("Description:")) ||
                                 trimmed.contains(QStringLiteral("Exception")) ||
                                 trimmed.contains(QStringLiteral("Error"));
            if (heading) {
                picked.append(AgentRedaction::redact(trimmed).text.left(kSummaryLineChars));
            }
        }
        for (int i = start; i < end && picked.size() < 2; ++i) {
            const QString trimmed = lines.at(i).trimmed();
            if (!trimmed.isEmpty()) {
                picked.append(AgentRedaction::redact(trimmed).text.left(kSummaryLineChars));
            }
        }
        const QString segmentSummary = picked.join(QStringLiteral(" / "));
        if (firstSummary.isEmpty()) firstSummary = segmentSummary;
        int segmentChars = 0;
        for (int i = start; i < end; ++i) segmentChars += lines.at(i).size() + 1;
        segments.append(QJsonObject{{QStringLiteral("index"), segmentIndex + 1},
                                    {QStringLiteral("firstLine"), start + 1},
                                    {QStringLiteral("lastLine"), end},
                                    {QStringLiteral("artifactOffset"), offset},
                                    {QStringLiteral("summary"), segmentSummary}});
        offset += segmentChars;
        start = end;
        ++segmentIndex;
    }
    const bool segmentsTruncated =
        segmentIndex >= kMaxSegments && segmentIndex * kSegmentLines < lines.size();
    QList<AgentDiagnosticProjection::Evidence> evidence;
    addEvidence(&evidence, QStringLiteral("crash-report"), report.label, firstSummary,
                contentDigest(text));
    const QJsonObject data{{QStringLiteral("reportId"), report.fileName},
                           {QStringLiteral("source"), report.label},
                           {QStringLiteral("bytes"), double(bytes)},
                           {QStringLiteral("totalLines"), int(lines.size())},
                           {QStringLiteral("truncated"), truncated || segmentsTruncated},
                           {QStringLiteral("artifactId"), artifactId},
                           {QStringLiteral("segments"), segments},
                           {QStringLiteral("evidence"), evidenceJson(evidence)}};
    const QString summary =
        QCoreApplication::translate("AgentLauncherTools", "崩溃报告全文：%1 行、%2 段（原文已脱敏进 artifact）")
                                .arg(lines.size())
                                .arg(segments.size());
    return deliverRead(context, call, AgentEgressPolicy::Kind::CrashReport, report.label,
                       firstSummary, QCoreApplication::translate("AgentLauncherTools", "崩溃报告全文"), summary,
        summary, data);
}
