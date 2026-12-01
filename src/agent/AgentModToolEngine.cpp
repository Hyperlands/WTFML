/**
 * @file AgentModToolEngine.cpp
 * @brief S5.4 模组工具的审批、异步编排与交付（见 .hpp）。
 */

#include "AgentModToolEngine.hpp"

#include "AgentApprovalPolicy.hpp"
#include "AgentPaths.hpp"
#include "AgentDiagnosticProjection.hpp"
#include "AgentModGraph.hpp"
#include "AgentSessionLog.hpp"
#include "AgentRepairTransaction.hpp"

#include "../operations/ModDeclarations.hpp"
#include "../util/AppPaths.hpp"
#include "../util/ZipUtil.hpp"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QSaveFile>
#include <QMetaObject>
#include <QUuid>
#include <QtConcurrent/QtConcurrentRun>

#include <algorithm>

namespace {

constexpr qint64 kMaxHashBytes = 512ll * 1024 * 1024;  ///< 单文件哈希上限（S5.4：512 MB）
constexpr int kMaxPlatformHashes = 2000;
constexpr int kMaxInstallFiles = 10;
constexpr qint64 kMaxInstallBytes = 500ll * 1024 * 1024;
constexpr qint64 kMaxSingleDownloadBytes = 100ll * 1024 * 1024;
constexpr int kIssuePageSize = 20;        ///< `issues` 一页多少条（分析结果与 `mods.listIssues` 同）
constexpr int kIssuePageLimitMax = 50;    ///< `mods.listIssues` 的 limit 上限
constexpr int kMaxModFiles = 2000;

QJsonObject stringField(const QString &type, int maxLength) {
    return QJsonObject{{QStringLiteral("type"), type}, {QStringLiteral("maxLength"), maxLength}};
}

QJsonObject objectSchema(const QStringList &required, const QJsonObject &properties) {
    return QJsonObject{{QStringLiteral("type"), QStringLiteral("object")},
                       {QStringLiteral("required"), QJsonArray::fromStringList(required)},
                       {QStringLiteral("properties"), properties},
                       {QStringLiteral("additionalProperties"), false}};
}

QJsonObject boolField() {
    return QJsonObject{{QStringLiteral("type"), QStringLiteral("boolean")}};
}

QJsonObject enumField(const QStringList &values) {
    return QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                       {QStringLiteral("enum"), QJsonArray::fromStringList(values)}};
}

AgentToolSpec spec(const QString &name, const QString &displayName, const QString &description,
                   AgentRisk risk, const QJsonObject &schema) {
    return AgentToolSpec{name, displayName, description, risk, schema};
}

QString sha1OfFile(const QString &path) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return QString();
    QCryptographicHash hash(QCryptographicHash::Sha1);
    while (!file.atEnd()) {
        const QByteArray chunk = file.read(1024 * 1024);
        if (chunk.isEmpty()) break;
        hash.addData(chunk);
    }
    return QString::fromLatin1(hash.result().toHex());
}

bool safeFileName(const QString &fileName) {
    return !fileName.isEmpty() && fileName.size() <= 200 &&
           !fileName.contains(QLatin1Char('/')) && !fileName.contains(QLatin1Char('\\')) &&
           fileName != QStringLiteral(".") && fileName != QStringLiteral("..") &&
           fileName.endsWith(QStringLiteral(".jar"), Qt::CaseInsensitive);
}

QStringList sha1List(const QList<AgentModCompat::InstalledFile> &files) {
    QStringList sha1s;
    for (const AgentModCompat::InstalledFile &file : files) {
        const QString sha1 = file.sha1.trimmed().toLower();
        if (sha1.isEmpty() || sha1s.contains(sha1)) continue;
        sha1s.append(sha1);
        if (sha1s.size() >= kMaxPlatformHashes) break;
    }
    return sha1s;
}

QJsonObject issueJson(const AgentModCompat::Issue &issue) {
    QJsonObject object{{QStringLiteral("type"), issue.type},
                       {QStringLiteral("severity"), issue.severity}};
    if (!issue.modId.isEmpty()) object.insert(QStringLiteral("modId"), issue.modId);
    if (!issue.fileName.isEmpty()) object.insert(QStringLiteral("fileName"), issue.fileName);
    if (!issue.detail.isEmpty()) object.insert(QStringLiteral("detail"), issue.detail);
    if (!issue.evidence.isEmpty()) {
        object.insert(QStringLiteral("evidenceBasis"), QJsonArray::fromStringList(issue.evidence));
    }
    return object;
}

/// 严重度排序权重：problem → warning → info（认不出的排最后，不丢）。
int severityRank(const QString &severity) {
    if (severity == QStringLiteral("problem")) return 0;
    if (severity == QStringLiteral("warning")) return 1;
    if (severity == QStringLiteral("info")) return 2;
    return 3;
}

QJsonObject countsJson(const AgentModCompat::Analysis &analysis) {
    QJsonObject counts{{QStringLiteral("problem"), 0},
                       {QStringLiteral("warning"), 0},
                       {QStringLiteral("info"), 0}};
    for (const AgentModCompat::Issue &issue : analysis.issues) {
        counts.insert(issue.severity, counts.value(issue.severity).toInt() + 1);
    }
    return counts;
}

/// 候选声明的 `depends` / `breaks` 是 Modrinth **项目号**，已装模组按 mod id 与 `provides`
/// 登记；两边混在同一个表里比，正常数据下永远查不到（依赖 Fabric API 的模组被判"缺前置"）。
/// 求解前先把项目号换成 mod id：换得出来的按 mod id 判，换不出来的记 `unknown_mapping`，
/// **不判缺前置**（把"不认识"说成"没装"会让模型去装一个已经装了的模组）。
///
/// 映射只有两个来源：调用方给的 `targets[{projectId, modId}]`（与 `mods.resolveProject`
/// 的哈希认领同源）和候选版本自己的 `projectId` / `modId`。
struct IdNormalization {
    QHash<QString, QString> projectToModId;
    QSet<QString> knownModIds;   ///< 已装模组的 mod id 与 `provides`、目标模组的 mod id
    QSet<QString> seen;          ///< 去重键：同一个项目号被多个候选声明时只记一次
    QList<QJsonObject> unknown;
};

QStringList normalizeIds(const QStringList &ids, const QString &kind, const QString &fromModId,
                         IdNormalization *map) {
    QStringList out;
    for (const QString &id : ids) {
        const QString mapped = map->projectToModId.value(id);
        if (!mapped.isEmpty()) {
            out.append(mapped);
            continue;
        }
        if (map->knownModIds.contains(id)) {
            out.append(id);
            continue;
        }
        const QString key = kind + QLatin1Char('|') + fromModId + QLatin1Char('|') + id;
        if (!map->seen.contains(key)) {
            map->seen.insert(key);
            map->unknown.append(QJsonObject{{QStringLiteral("kind"), kind},
                                            {QStringLiteral("modId"), fromModId},
                                            {QStringLiteral("projectId"), id}});
        }
    }
    out.removeDuplicates();
    return out;
}

}  // namespace

QJsonArray AgentModToolEngine::mergeIssues(const QList<AgentModCompat::Issue> &issues) {
    // 稳定排序：同严重度内保持原顺序（扫描顺序 = 文件名顺序，读起来跟盘上一致）。
    QList<AgentModCompat::Issue> sorted = issues;
    std::stable_sort(sorted.begin(), sorted.end(),
                     [](const AgentModCompat::Issue &a, const AgentModCompat::Issue &b) {
                         return severityRank(a.severity) < severityRank(b.severity);
                     });
    struct Merged {
        QJsonObject object;
        QStringList fileNames;
        QStringList evidence;
        int occurrences = 0;
    };
    QList<Merged> merged;
    QHash<QString, int> index;
    for (const AgentModCompat::Issue &issue : std::as_const(sorted)) {
        const QString key = issue.type + QLatin1Char('\x1f') + issue.severity + QLatin1Char('\x1f') +
                            issue.modId + QLatin1Char('\x1f') + issue.detail;
        const auto known = index.constFind(key);
        if (known == index.constEnd()) {
            Merged entry;
            entry.object = issueJson(issue);
            entry.occurrences = 1;
            if (!issue.fileName.isEmpty()) entry.fileNames.append(issue.fileName);
            entry.evidence = issue.evidence;
            index.insert(key, int(merged.size()));
            merged.append(entry);
            continue;
        }
        Merged &entry = merged[known.value()];
        ++entry.occurrences;
        if (!issue.fileName.isEmpty() && !entry.fileNames.contains(issue.fileName)) {
            entry.fileNames.append(issue.fileName);
        }
        for (const QString &basis : issue.evidence) {
            if (!entry.evidence.contains(basis)) entry.evidence.append(basis);
        }
    }
    QJsonArray out;
    for (const Merged &entry : std::as_const(merged)) {
        QJsonObject object = entry.object;
        if (entry.fileNames.size() > 1) {
            object.insert(QStringLiteral("fileNames"),
                          QJsonArray::fromStringList(entry.fileNames.mid(0, 5)));
            object.insert(QStringLiteral("occurrences"), entry.occurrences);
        }
        if (!entry.evidence.isEmpty()) {
            object.insert(QStringLiteral("evidenceBasis"), QJsonArray::fromStringList(entry.evidence));
        }
        out.append(object);
    }
    return out;
}

QList<AgentToolSpec> AgentModToolEngine::specs() {
    QList<AgentToolSpec> list;
    list.append(spec(
        QStringLiteral("mods.analyzeCompatibility"), QCoreApplication::translate("AgentModToolEngine", "模组兼容性分析"),
        QStringLiteral("读每个模组 JAR 的本地声明（加载器/游戏版本/Java/前置），对照实例判断"  // i18n-ignore
                       "加载器不匹配、版本不兼容、缺前置、重复、文件损坏；offline=false 时"  // i18n-ignore
                       "经确认后把 SHA-1 发给 Modrinth 补平台结论。"  // i18n-ignore
                       "issues 只返回前 20 条，其余用 mods.listIssues 按 nextOffset 取。"),  // i18n-ignore
        AgentRisk::NetworkRead,
        objectSchema({}, {{QStringLiteral("offline"), boolField()}})));
    list.append(spec(
        QStringLiteral("mods.verifyFiles"), QCoreApplication::translate("AgentModToolEngine", "校验模组文件"),
        QStringLiteral("逐个检查 mods/ 下的 JAR：zip 结构、大小、SHA-1；platform=true 时经确认"  // i18n-ignore
                       "后按哈希在 Modrinth 找回候选版本。"),  // i18n-ignore
        AgentRisk::NetworkRead,
        objectSchema({}, {{QStringLiteral("platform"), boolField()}})));
    list.append(spec(
        QStringLiteral("mods.dependencyGraph"),
        QCoreApplication::translate("AgentModToolEngine", "模组依赖图"),
        QStringLiteral("按需取依赖图：节点是哪个文件提供哪些 id（自己的 id + provides + 嵌套 JAR），"  // i18n-ignore
                       "边带语义（depends / breaks / provides / nested）、声明原文的版本区间与本地判定"  // i18n-ignore
                       "（yes / no / unknown）。可传 modIds + depth 只取子图。"  // i18n-ignore
                       "graphRef 绑清单指纹：模组变了旧图就作废。"),  // i18n-ignore
        AgentRisk::ReadOnly,
        objectSchema({}, {{QStringLiteral("modIds"),
                           QJsonObject{{QStringLiteral("type"), QStringLiteral("array")},
                                       {QStringLiteral("maxItems"), 20}}},
                          {QStringLiteral("depth"),
                           QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")},
                                       {QStringLiteral("minimum"), 1},
                                       {QStringLiteral("maximum"), 6}}},
                          {QStringLiteral("graphRef"), stringField(QStringLiteral("string"), 40)}})));
    list.append(spec(
        QStringLiteral("mods.listIssues"),
        QCoreApplication::translate("AgentModToolEngine", "模组兼容性问题"),
        QStringLiteral("按 graphRef 分页取 mods.analyzeCompatibility 的问题列表"  // i18n-ignore
                       "（已按严重度排序并去重）。offset 取上一页的 nextOffset；"  // i18n-ignore
                       "nextOffset 为 null 表示没有下一页。graphRef 绑清单指纹："  // i18n-ignore
                       "模组变了需重新分析。"),  // i18n-ignore
        AgentRisk::ReadOnly,
        objectSchema({QStringLiteral("graphRef")},
                     {{QStringLiteral("graphRef"), stringField(QStringLiteral("string"), 40)},
                      {QStringLiteral("offset"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")},
                                   {QStringLiteral("minimum"), 0}}},
                      {QStringLiteral("limit"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")},
                                   {QStringLiteral("minimum"), 1},
                                   {QStringLiteral("maximum"), kIssuePageLimitMax}}}})));
    list.append(spec(
        QStringLiteral("mods.listVersions"),
        QCoreApplication::translate("AgentModToolEngine", "查询模组版本"),
        QStringLiteral("列出这个项目在当前 Minecraft 版本与加载器下的可用版本（新到旧，最多 100 条）："  // i18n-ignore
                       "versionId / 版本号 / 支持的游戏版本与加载器 / 文件（主文件、sha1、大小）/"  // i18n-ignore
                       "依赖（required / optional / incompatible / embedded）。**不返回下载地址**，"  // i18n-ignore
                       "地址由 mods.installFix 本地解析。"),  // i18n-ignore
        AgentRisk::NetworkRead,
        objectSchema({QStringLiteral("projectId")},
                     {{QStringLiteral("projectId"), stringField(QStringLiteral("string"), 64)},
                      {QStringLiteral("limit"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")},
                                   {QStringLiteral("minimum"), 1},
                                   {QStringLiteral("maximum"), 100}}},
                      {QStringLiteral("versionType"),
                       enumField({QStringLiteral("release"), QStringLiteral("beta"),
                                  QStringLiteral("alpha")})},
                      {QStringLiteral("cursor"), stringField(QStringLiteral("string"), 40)}})));
    list.append(spec(
        QStringLiteral("mods.resolveProject"),
        QCoreApplication::translate("AgentModToolEngine", "解析模组项目号"),
        QStringLiteral("把本地模组文件解析成平台项目号：按 mod id 或文件名找到 mods/ 下的 jar，"  // i18n-ignore
                       "算 SHA-1，再让 Modrinth 按哈希认领（**不按名字猜**）。"  // i18n-ignore
                       "返回 modId / fileName / sha1 / projectId / versionId；认不出就明确说没认出。"),  // i18n-ignore
        AgentRisk::NetworkRead,
        objectSchema({},
                     {{QStringLiteral("modId"), stringField(QStringLiteral("string"), 80)},
                      {QStringLiteral("fileName"), stringField(QStringLiteral("string"), 260)}})));
    list.append(spec(
        QStringLiteral("mods.resolveCompatibleSet"),
        QCoreApplication::translate("AgentModToolEngine", "求解兼容版本集"),
        QStringLiteral("给定要装的模组（projectId + modId），拉每个项目的候选版本，再在本地"  // i18n-ignore
                       "做确定性的约束求解：depends / breaks / 嵌套 provides / 游戏版本 / 加载器。"  // i18n-ignore
                       "目标是少禁用、少改动；无解时回具体没满足的约束（errorCode=no_solution），不猜版本号。"  // i18n-ignore
                       "换不出 mod id 的项目号记进 unknownMapping，按不认识处理，不当缺前置。"),  // i18n-ignore
        AgentRisk::NetworkRead,
        objectSchema({QStringLiteral("targets")},
                     {{QStringLiteral("targets"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("array")},
                                   {QStringLiteral("minItems"), 1},
                                   {QStringLiteral("maxItems"), 4},
                                   {QStringLiteral("items"),
                                    QJsonObject{
                                        {QStringLiteral("type"), QStringLiteral("object")},
                                        {QStringLiteral("required"),
                                         QJsonArray{QStringLiteral("projectId")}},
                                        {QStringLiteral("properties"),
                                         QJsonObject{
                                             {QStringLiteral("projectId"),
                                              stringField(QStringLiteral("string"), 64)},
                                             {QStringLiteral("modId"),
                                              stringField(QStringLiteral("string"), 80)}}},
                                        {QStringLiteral("additionalProperties"), false}}}}},
                      {QStringLiteral("keep"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("array")},
                                   {QStringLiteral("maxItems"), 50},
                                   {QStringLiteral("items"),
                                    QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                                                {QStringLiteral("maxLength"), 80}}}}},
                      {QStringLiteral("allowDisable"), boolField()}})));
    list.append(spec(
        QStringLiteral("mods.installFix"), QCoreApplication::translate("AgentModToolEngine", "修复模组文件"),
        QStringLiteral("只接受 projectId/versionId/expectedSha1：本地解析下载地址，下载到暂存目录，"  // i18n-ignore
                       "校验大小和 SHA-1 后写进事务工作区（可补齐必需前置）；没有活动事务时拒绝。"),  // i18n-ignore
        AgentRisk::Write,
        objectSchema({QStringLiteral("projectId"), QStringLiteral("workspaceId")},
                     {{QStringLiteral("projectId"), stringField(QStringLiteral("string"), 64)},
                      {QStringLiteral("versionId"), stringField(QStringLiteral("string"), 64)},
                      {QStringLiteral("expectedSha1"), stringField(QStringLiteral("string"), 40)},
                      {QStringLiteral("workspaceId"), stringField(QStringLiteral("string"), 80)},
                      {QStringLiteral("installDependencies"), boolField()}})));
    list.append(spec(
        QStringLiteral("mods.bisect"),
        QCoreApplication::translate("AgentModToolEngine", "依赖感知二分"),
        QStringLiteral("Repeatedly toggle mods and launch the game inside a transaction workspace using delta debugging "
                       "to find which mods crash together; mandatory dependencies stay enabled and the workspace baseline is restored afterwards."),
        AgentRisk::Command,
        objectSchema({QStringLiteral("workspaceId")},
                     {{QStringLiteral("workspaceId"), stringField(QStringLiteral("string"), 80)},
                      {QStringLiteral("prioritizedCandidates"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("array")},
                                   {QStringLiteral("maxItems"), 50}}},
                      {QStringLiteral("maxLaunches"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")},
                                   {QStringLiteral("maximum"), AgentModBisect::Bisect::maxLaunchesLimit()}}},
                      {QStringLiteral("repeatPerCandidate"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")},
                                   {QStringLiteral("maximum"), AgentModBisect::Bisect::maxRepeatLimit()}}},
                      {QStringLiteral("timeoutSeconds"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")},
                                   {QStringLiteral("maximum"), 600}}},
                      {QStringLiteral("respectDependencies"), boolField()}})));
    list.append(spec(
        QStringLiteral("instance.repairCore"), QCoreApplication::translate("AgentModToolEngine", "修复游戏核心文件"),
        QStringLiteral("按实例声明的官方大小与 SHA-1 重下客户端 jar、库和资源索引；"  // i18n-ignore
                       "每次审批，事务活动期间拒绝。"),  // i18n-ignore
        AgentRisk::Destructive, objectSchema({}, {})));
    return list;
}

AgentModToolEngine::AgentModToolEngine(AgentLauncherHost *launcherHost, AgentModHost *modHost,
                                       ContextProvider provider, QObject *dispatcher,
                                       AgentLaunchHost *launchHost)
    : m_launcherHost(launcherHost),
      m_modHost(modHost),
      m_launchHost(launchHost),
      m_provider(std::move(provider)),
      m_dispatcher(dispatcher) {}

QJsonArray AgentModToolEngine::schemas() const {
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

bool AgentModToolEngine::handles(const QString &internalName) const {
    for (const AgentToolSpec &item : specs()) {
        if (item.name == internalName) return true;
    }
    return false;
}

int AgentModToolEngine::platformHashLimit() { return kMaxPlatformHashes; }

AgentToolResult AgentModToolEngine::errorResult(Agent::ErrorKind kind,
                                                const QString &message) const {
    AgentToolResult result;
    result.status = AgentToolResult::Status::Error;
    result.summary = message;
    result.error.kind = kind;
    result.error.message = message;
    return result;
}

QJsonObject AgentModToolEngine::externalSendEgress(const QString &reason, int fileCount) const {
    return QJsonObject{{QStringLiteral("kind"), QStringLiteral("platform-query")},
                       {QStringLiteral("decision"), QStringLiteral("confirm")},
                       {QStringLiteral("reason"), reason},
                       {QStringLiteral("fileCount"), fileCount},
                       {QStringLiteral("redactionHits"), 0}};
}

void AgentModToolEngine::post(const std::function<void()> &work) {
    if (m_dispatcher.isNull()) {
        work();
        return;
    }
    QMetaObject::invokeMethod(m_dispatcher.data(), work, Qt::QueuedConnection);
}

bool AgentModToolEngine::runAlive(const Run &run) const {
    return m_active && run.generation == m_generation;
}

void AgentModToolEngine::cleanupStaging(const QString &stagingDir) {
    if (!stagingDir.isEmpty()) QDir(stagingDir).removeRecursively();
}

QString AgentModToolEngine::workspaceModsDir(const AgentWorkspaceRecord &workspace) const {
    return workspace.rootPath + QStringLiteral("/versions/") + workspace.versionId +
           QStringLiteral("/mods");
}

void AgentModToolEngine::deliver(const Agent::ToolCall &call, const AgentToolResult &result) {
    if (m_sink) m_sink(call, result);
}

void AgentModToolEngine::finishWithData(Run run, const QJsonObject &data,
                                        const QString &summary) {
    if (!runAlive(run)) return;
    m_active = false;
    AgentToolResult result;
    result.status = AgentToolResult::Status::Ok;
    result.summary = summary;
    result.data = data;
    deliver(run.pending.call, result);
}

void AgentModToolEngine::finishWithError(Run run, Agent::ErrorKind kind,
                                         const QString &message) {
    cleanupStaging(run.stagingDir);
    if (!runAlive(run)) return;
    m_active = false;
    deliver(run.pending.call, errorResult(kind, message));
}

AgentToolResult AgentModToolEngine::approvalRequired(const Pending &pending,
                                                     const QString &displayName,
                                                     const QString &summary,
                                                     const QString &preview,
                                                     const QString &backupHint,
                                                     const QJsonObject &egress) {
    const QString approvalId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    AgentToolSpec toolSpec = AgentToolRegistry::find(pending.call.name);
    QJsonObject request = AgentApprovalPolicy::request(
        pending.call.name, displayName.isEmpty() ? toolSpec.displayName : displayName,
        pending.context.instanceName, summary, preview, QString(), backupHint, egress);
    request.insert(QStringLiteral("approvalId"), approvalId);
    m_pending.insert(approvalId, pending);
    AgentToolResult result;
    result.status = AgentToolResult::Status::ApprovalRequired;
    result.summary = summary;
    result.approval = request;
    return result;
}

bool AgentModToolEngine::needsPlatformApproval(const Pending &pending) const {
    if (!pending.platform || m_modHost == nullptr) return false;
    if (pending.context.strictEgress) return true;
    return !m_platformApproved.contains(pending.context.instanceId);
}

AgentToolResult AgentModToolEngine::invoke(const Agent::ToolCall &call) {
    const QString internal = AgentToolRegistry::internalName(call.name);
    if (!handles(internal)) {
        return errorResult(Agent::ErrorKind::ToolError, QCoreApplication::translate("AgentModToolEngine", "未知工具。"));
    }
    const AgentToolSpec toolSpec = AgentToolRegistry::find(internal);
    QString problem;
    if (!AgentToolRegistry::validateArguments(toolSpec.schema, call.arguments, &problem)) {
        return errorResult(Agent::ErrorKind::ToolError, problem);
    }
    if (m_launcherHost == nullptr) {
        return errorResult(Agent::ErrorKind::ToolError, QCoreApplication::translate("AgentModToolEngine", "启动器工具宿主未接入。"));
    }
    QString contextProblem;
    const AgentToolContext context =
        m_provider != nullptr ? m_provider(&contextProblem) : AgentToolContext{};
    if (!contextProblem.isEmpty()) {
        return errorResult(Agent::ErrorKind::ToolError, contextProblem);
    }
    if (context.instanceId.isEmpty()) {
        return errorResult(Agent::ErrorKind::ToolError, QCoreApplication::translate("AgentModToolEngine", "会话还没有锁定实例。"));
    }

    Pending pending;
    pending.call = call;
    pending.context = context;

    if (internal == QStringLiteral("mods.dependencyGraph")) {
        // 按需取图：每次都现场扫描本地声明（只读，不联网），用当前清单指纹判断传进来的
        // graphRef 是否过期；没过期就按 roots / depth 取子图。
        const QStringList roots =
            [&call] {
                QStringList list;
                for (const QJsonValue &value :
                     call.arguments.value(QStringLiteral("modIds")).toArray()) {
                    const QString id = value.toString().trimmed();
                    if (!id.isEmpty()) list.append(id);
                }
                return list;
            }();
        const int depth = qBound(1, call.arguments.value(QStringLiteral("depth")).toInt(2), 6);
        const QString wantedRef =
            call.arguments.value(QStringLiteral("graphRef")).toString().trimmed();
        QString problem;
        AgentDiagnosticProjection::InstanceFacts facts;
        if (!m_launcherHost->instanceFacts(context.instanceId, &facts, &problem)) {
            return errorResult(Agent::ErrorKind::ToolError, problem);
        }
        QList<AgentHostModEntry> entries;
        if (!m_launcherHost->mods(context.instanceId, &entries, &problem)) {
            return errorResult(Agent::ErrorKind::ToolError, problem);
        }
        QString modsDir;
        QString modsProblem;
        m_launcherHost->modsDirectory(context.instanceId, &modsDir, &modsProblem);
        QList<AgentHostModFile> modFiles;
        for (const AgentHostModEntry &entry : entries) {
            if (modFiles.size() >= kMaxModFiles) break;
            AgentHostModFile file;
            file.fileName = entry.fileName;
            file.enabled = entry.enabled;
            file.bytes = entry.bytes;
            file.path = entry.path.isEmpty() && !modsDir.isEmpty()
                            ? modsDir + QLatin1Char('/') + entry.fileName
                            : entry.path;
            modFiles.append(file);
        }
        AgentModCompat::Target target;
        target.gameVersion = facts.minecraftVersion;
        target.loader = ModDeclarations::loaderKey(ModDeclarations::loaderFromKey(facts.loaderName));
        target.loaderVersion = facts.loaderVersion;
        target.javaMajor = facts.usedJavaMajor;
        const LocalScan scan = scanMods(modsDir, modFiles, target, 15000, /*expandNested=*/true);
        const AgentModGraph::Graph graph = AgentModGraph::build(scan.files, target);
        // 指纹绑清单：模型拿旧 graphRef 来问时直接说"图作废"，不拿旧图制定方案。
        if (!wantedRef.isEmpty() && wantedRef != AgentModGraph::refFor(graph.hash)) {
            return errorResult(Agent::ErrorKind::ToolError,
                               QCoreApplication::translate(
                                   "AgentModToolEngine",
                                   "这张图已经过期（模组清单变了，现在的 graphRef 是 %1）。"
                                   "请重新用返回的图。")
                                   .arg(AgentModGraph::refFor(graph.hash)));
        }
        QJsonObject data = graph.subgraph(roots, depth);
        QJsonArray evidence;
        evidence.append(QJsonObject{
            {QStringLiteral("id"), QStringLiteral("E1")},
            {QStringLiteral("kind"), QStringLiteral("tool")},
            {QStringLiteral("source"), QStringLiteral("mods.dependencyGraph")},
            {QStringLiteral("capturedAt"), QDateTime::currentDateTimeUtc().toString(Qt::ISODate)},
            {QStringLiteral("excerpt"),
             QStringLiteral("%1 node(s), %2 edge(s)")
                 .arg(graph.nodes.size())
                 .arg(graph.edges.size())}});
        data.insert(QStringLiteral("evidence"), evidence);
        data.insert(QStringLiteral("truncated"), scan.truncated);
        AgentToolResult out;
        out.status = AgentToolResult::Status::Ok;
        out.summary = QCoreApplication::translate(
                          "AgentModToolEngine", "依赖图：%1 个模组、%2 条边%3")
                          .arg(graph.nodes.size())
                          .arg(graph.edges.size())
                          .arg(roots.isEmpty()
                                   ? QString()
                                   : QCoreApplication::translate("AgentModToolEngine",
                                                                 "（子图：%1）")
                                         .arg(roots.join(QStringLiteral(", "))));
        out.data = data;
        return out;
    }

    if (internal == QStringLiteral("mods.listIssues")) {
        // 分页取分析时缓存的那份问题列表：不读盘内容、不联网。
        // 先认 graphRef（绑依赖图指纹），再按同一口径现算顶层清单指纹：分析之后模组
        // 增删或启停变了，光比 graphRef 发现不了（拿旧 graphRef 仍能翻到旧问题）。
        const QString wantedRef =
            call.arguments.value(QStringLiteral("graphRef")).toString().trimmed();
        const int offset = qMax(0, call.arguments.value(QStringLiteral("offset")).toInt(0));
        const int limit = qBound(1, call.arguments.value(QStringLiteral("limit")).toInt(kIssuePageSize),
                                 kIssuePageLimitMax);
        const auto stale = [this] {
            return errorResult(Agent::ErrorKind::ToolError,
                               QCoreApplication::translate(
                                   "AgentModToolEngine",
                                   "问题列表已过期或不存在，请重新运行 mods.analyzeCompatibility。"));
        };
        if (m_issuesRef.isEmpty() || wantedRef != m_issuesRef) {
            // 没有缓存（还没分析过）或 graphRef 对不上：只能重新分析，这里不猜。
            return stale();
        }
        // 只列目录（`AgentLauncherHost::mods` 走 entryInfoList），不调 scanMods、不解析 jar。
        QList<AgentHostModEntry> entries;
        if (!m_launcherHost->mods(context.instanceId, &entries, &problem)) {
            return problem.isEmpty() ? stale() : errorResult(Agent::ErrorKind::ToolError, problem);
        }
        if (context.instanceId != m_issuesInstanceId ||
            listingFingerprint(entries) != m_issuesListing) {
            return stale();
        }
        QJsonArray page;
        for (int index = offset; index < m_issues.size() && page.size() < limit; ++index) {
            page.append(m_issues.at(index));
        }
        const int nextOffset = offset + page.size();
        AgentToolResult out;
        out.status = AgentToolResult::Status::Ok;
        out.summary =
            QCoreApplication::translate("AgentModToolEngine", "兼容性问题：本页 %1 条，共 %2 条")
                .arg(page.size())
                .arg(m_issues.size());
        out.data = QJsonObject{{QStringLiteral("issues"), page},
                               {QStringLiteral("issueTotal"), m_issues.size()},
                               {QStringLiteral("nextOffset"),
                                nextOffset < m_issues.size() ? QJsonValue(nextOffset)
                                                             : QJsonValue(QJsonValue::Null)},
                               {QStringLiteral("graphRef"), m_issuesRef}};
        return out;
    }

    if (internal == QStringLiteral("mods.listVersions")) {
        // 只读的版本列表：给模型挑 versionId 用，**不返回下载地址**（地址只在
        // mods.installFix 里本地解析）。这一步走网络，属"按内容判定"的元数据读取。
        const QString projectId =
            call.arguments.value(QStringLiteral("projectId")).toString().trimmed();
        if (projectId.isEmpty()) {
            return errorResult(Agent::ErrorKind::ToolError,
                               QCoreApplication::translate("AgentModToolEngine",
                                                           "需要 projectId（先用 mods.verifyFiles "
                                                           "或平台记录拿到）。"));
        }
        if (m_modHost == nullptr) {
            // 平台没接上不是网络错：补上上下文（接进平台）才可能成功。
            AgentToolResult notWired =
                errorResult(Agent::ErrorKind::ToolError,
                            QCoreApplication::translate("AgentModToolEngine", "模组平台未接入。"));
            notWired.data.insert(QStringLiteral("errorCode"),
                                 QStringLiteral("missing_required_context"));
            return notWired;
        }
        const int limit = qBound(1, call.arguments.value(QStringLiteral("limit")).toInt(20), 100);
        const QJsonObject egress =
            QJsonObject{{QStringLiteral("decision"), QStringLiteral("confirm")},
                        {QStringLiteral("kind"), QStringLiteral("platform-query")},
                        {QStringLiteral("reason"),
                         QCoreApplication::translate(
                             "AgentModToolEngine",
                             "向 Modrinth 查这个项目的版本列表（只发项目号与版本筛选条件，不发文件名与哈希）")},
                        {QStringLiteral("redactionHits"), 0}};
        pending.job = Job::VersionList;
        pending.projectId = projectId;
        pending.limit = limit;
        pending.versionType =
            call.arguments.value(QStringLiteral("versionType")).toString().trimmed();
        pending.cursor = call.arguments.value(QStringLiteral("cursor")).toString().trimmed();
        pending.egress = egress;
        const QString summary =
            QCoreApplication::translate("AgentModToolEngine", "列出项目 %1 的可用版本（最多 %2 条）")
                .arg(projectId)
                .arg(limit);
        return approvalRequired(pending, QCoreApplication::translate("AgentModToolEngine", "查询模组版本"),
                                summary, summary, QString(), egress);
    }

    if (internal == QStringLiteral("mods.resolveProject")) {
        // 按本地文件认项目号：先把 mods/ 扫一遍拿到 mod id 与 SHA-1，再让平台按哈希认领。
        // **绝不按模组名字猜** —— 同名不同项目是这一类误配最常见的来源。
        const QString wantModId =
            call.arguments.value(QStringLiteral("modId")).toString().trimmed();
        const QString wantFileName =
            call.arguments.value(QStringLiteral("fileName")).toString().trimmed();
        if (wantModId.isEmpty() && wantFileName.isEmpty()) {
            return errorResult(Agent::ErrorKind::ToolError,
                               QCoreApplication::translate("AgentModToolEngine",
                                                           "给 modId 或 fileName 之一。"));
        }
        if (!fillInstanceMods(context.instanceId, &pending, &problem)) {
            return errorResult(Agent::ErrorKind::ToolError, problem);
        }
        // 本地先认：按 mod id 或文件名找到那一个 jar 并算 SHA-1。
        // **放在弹审批之前**：找不到的文件不该先让用户确认一次再报错。
        const LocalScan scan =
            scanMods(pending.modsDir, pending.mods, pending.target, 5000, false);
        const AgentModCompat::InstalledFile *match = nullptr;
        for (const AgentModCompat::InstalledFile &file : scan.files) {
            if (!wantFileName.isEmpty()) {
                if (file.fileName.compare(wantFileName, Qt::CaseInsensitive) == 0) {
                    match = &file;
                    break;
                }
                continue;
            }
            if (file.declaration.modId.compare(wantModId, Qt::CaseInsensitive) == 0) {
                match = &file;
                break;
            }
        }
        if (match == nullptr) {
            AgentToolResult missing;
            missing.status = AgentToolResult::Status::Error;
            missing.summary = QCoreApplication::translate(
                                  "AgentModToolEngine",
                                  "mods/ 里找不到%1；先用 mods.list 拿到真实文件名，再按文件名解析。")
                                  .arg(wantFileName.isEmpty()
                                           ? QCoreApplication::translate(
                                                 "AgentModToolEngine", "该 mod id 对应的文件")
                                           : wantFileName);
            missing.error.kind = Agent::ErrorKind::ToolError;
            missing.error.message = missing.summary;
            missing.data = QJsonObject{{QStringLiteral("errorCode"), QStringLiteral("not_found")},
                                       {QStringLiteral("modId"), wantModId},
                                       {QStringLiteral("fileName"), wantFileName}};
            return missing;
        }
        if (match->sha1.trimmed().isEmpty()) {
            AgentToolResult noHash;
            noHash.status = AgentToolResult::Status::Error;
            noHash.summary = QCoreApplication::translate(
                "AgentModToolEngine", "算不出这个文件的 SHA-1，无法按哈希认领项目号。");
            noHash.error.kind = Agent::ErrorKind::ToolError;
            noHash.error.message = noHash.summary;
            noHash.data = QJsonObject{{QStringLiteral("errorCode"),
                                       QStringLiteral("integrity_failure")},
                                      {QStringLiteral("fileName"), match->fileName}};
            return noHash;
        }
        pending.job = Job::ResolveProject;
        pending.wantModId = match->declaration.modId.isEmpty() ? wantModId
                                                              : match->declaration.modId;
        pending.wantFileName = match->fileName;
        pending.resolvedSha1 = match->sha1.trimmed().toLower();
        if (m_modHost == nullptr) return startResolveProject(pending);
        const QString reason = QCoreApplication::translate(
            "AgentModToolEngine", "向 Modrinth 发送 1 个模组文件的 SHA-1，用于识别所属项目。");
        return approvalRequired(pending,
                                QCoreApplication::translate("AgentModToolEngine", "解析模组项目号"),
                                QCoreApplication::translate("AgentModToolEngine",
                                                            "识别模组所属项目（%1）")
                                    .arg(wantFileName.isEmpty() ? wantModId : wantFileName),
                                QString(), QString(), externalSendEgress(reason, 1));
    }

    if (internal == QStringLiteral("mods.resolveCompatibleSet")) {
        if (m_modHost == nullptr) {
            // 平台没接上不是网络错：补上上下文（接进平台）才可能成功。
            AgentToolResult notWired =
                errorResult(Agent::ErrorKind::ToolError,
                            QCoreApplication::translate("AgentModToolEngine", "模组平台未接入。"));
            notWired.data.insert(QStringLiteral("errorCode"),
                                 QStringLiteral("missing_required_context"));
            return notWired;
        }
        AgentDiagnosticProjection::InstanceFacts facts;
        if (!m_launcherHost->instanceFacts(context.instanceId, &facts, &problem)) {
            return errorResult(Agent::ErrorKind::ToolError, problem);
        }
        if (facts.minecraftVersion.isEmpty() || facts.versionConflicted()) {
            return errorResult(
                Agent::ErrorKind::ToolError,
                QCoreApplication::translate(
                    "AgentModToolEngine",
                    "实例的 Minecraft 版本不可用（缺失或来源冲突），不能求解兼容版本集。"));
        }
        if (!fillInstanceMods(context.instanceId, &pending, &problem)) {
            return errorResult(Agent::ErrorKind::ToolError, problem);
        }
        for (const QJsonValue &value : call.arguments.value(QStringLiteral("targets")).toArray()) {
            const QJsonObject object = value.toObject();
            const QString projectId = object.value(QStringLiteral("projectId")).toString().trimmed();
            if (projectId.isEmpty()) continue;
            pending.targets.append(
                {projectId, object.value(QStringLiteral("modId")).toString().trimmed()});
        }
        if (pending.targets.isEmpty()) {
            return errorResult(Agent::ErrorKind::ToolError,
                               QCoreApplication::translate("AgentModToolEngine",
                                                           "targets 里至少要有一个 projectId。"));
        }
        for (const QJsonValue &value : call.arguments.value(QStringLiteral("keep")).toArray()) {
            const QString id = value.toString().trimmed();
            if (!id.isEmpty()) pending.keep.append(id);
        }
        pending.allowDisable = call.arguments.value(QStringLiteral("allowDisable")).toBool(true);
        pending.job = Job::ResolveSet;
        const QString reason = QCoreApplication::translate(
            "AgentModToolEngine", "向 Modrinth 查询 %1 个项目的可用版本，不发送文件名。")
                                   .arg(pending.targets.size());
        return approvalRequired(
            pending, QCoreApplication::translate("AgentModToolEngine", "求解兼容版本集"),
            QCoreApplication::translate("AgentModToolEngine", "拉取 %1 个项目的候选版本并在本地求解")
                .arg(pending.targets.size()),
            QCoreApplication::translate(
                "AgentModToolEngine",
                "仅在本机计算兼容的版本组合，不安装、不修改文件。安装前会再次请你确认。"),
            QString(), externalSendEgress(reason, 1));
    }

    if (internal == QStringLiteral("mods.analyzeCompatibility") ||
        internal == QStringLiteral("mods.verifyFiles")) {
        AgentDiagnosticProjection::InstanceFacts facts;
        if (!m_launcherHost->instanceFacts(context.instanceId, &facts, &problem)) {
            return errorResult(Agent::ErrorKind::ToolError, problem);
        }
        QList<AgentHostModEntry> entries;
        if (!m_launcherHost->mods(context.instanceId, &entries, &problem)) {
            return errorResult(Agent::ErrorKind::ToolError, problem);
        }
        QString modsDir;
        QString modsProblem;
        m_launcherHost->modsDirectory(context.instanceId, &modsDir, &modsProblem);
        // 分析开始时的顶层清单指纹：`mods.listIssues` 翻页前现算一遍比对，模组变了就报过期。
        pending.listingHash = listingFingerprint(entries);
        for (const AgentHostModEntry &entry : entries) {
            if (pending.mods.size() >= kMaxModFiles) {
                pending.modsTruncated = true;
                break;
            }
            AgentHostModFile file;
            file.fileName = entry.fileName;
            file.enabled = entry.enabled;
            file.bytes = entry.bytes;
            file.path = entry.path;
            if (file.path.isEmpty() && !modsDir.isEmpty()) {
                file.path = modsDir + QLatin1Char('/') + entry.fileName;
            }
            pending.mods.append(file);
        }
        pending.modsDir = modsDir;
        pending.target.gameVersion = facts.minecraftVersion;
        pending.target.loader = ModDeclarations::loaderKey(
            ModDeclarations::loaderFromKey(facts.loaderName));
        pending.target.loaderVersion = facts.loaderVersion;
        pending.target.javaMajor = facts.usedJavaMajor;
        pending.job = internal == QStringLiteral("mods.analyzeCompatibility") ? Job::Analyze
                                                                            : Job::Verify;
        const bool wantsPlatform = internal == QStringLiteral("mods.analyzeCompatibility")
                                       ? !call.arguments.value(QStringLiteral("offline")).toBool(false)
                                       : call.arguments.value(QStringLiteral("platform")).toBool(false);
        pending.platform = wantsPlatform && m_modHost != nullptr;
        if (needsPlatformApproval(pending)) {
            const QString reason =
                QCoreApplication::translate("AgentModToolEngine", "把 %1 个模组文件的 SHA-1 发给 Modrinth，不发文件名").arg(pending.mods.size());
            const QString summary =
                QCoreApplication::translate("AgentModToolEngine", "分析模组兼容性：%1 个文件（%2 %3）")
                    .arg(pending.mods.size())
                    .arg(facts.minecraftVersion.isEmpty() ? QCoreApplication::translate("AgentModToolEngine", "版本未知") : facts.minecraftVersion,
                         facts.loaderName.isEmpty() ? QCoreApplication::translate("AgentModToolEngine", "原版") : facts.loaderName);
            const QString preview =
                QCoreApplication::translate("AgentModToolEngine", "本地先读每个 JAR 的声明（不联网）；平台查询只发 SHA-1，不发文件名，"
                      "结果按哈希缓存。加 offline=true / platform=false 可只做本地分析。");  // i18n-ignore
            return approvalRequired(pending,
                           QCoreApplication::translate("AgentModToolEngine", "模组兼容性分析"),
                           summary, preview,
                                    QCoreApplication::translate("AgentModToolEngine", "平台查询只发 SHA-1；本地分析不写盘。"),
                                    externalSendEgress(reason, pending.mods.size()));
        }
        return startAnalyzeOrVerify(pending);
    }

    if (internal == QStringLiteral("mods.bisect")) {
        const QString workspaceId = call.arguments.value(QStringLiteral("workspaceId")).toString();
        AgentWorkspaceStore workspaces;
        AgentWorkspaceRecord workspace;
        if (!workspaces.load(workspaceId, &workspace, &problem)) {
            return errorResult(Agent::ErrorKind::ToolError,
                               problem.isEmpty() ? QCoreApplication::translate("AgentModToolEngine", "没有这个工作区。") : problem);  // i18n-ignore
        }
        if (workspace.sourceInstanceId != context.instanceId) {
            return errorResult(Agent::ErrorKind::ToolError,
                               QCoreApplication::translate("AgentModToolEngine", "工作区不属于当前锁定的实例。"));  // i18n-ignore
        }
        const QString root = QDir(workspaces.workspacesRoot()).absolutePath();
        if (!QDir::cleanPath(workspace.rootPath).startsWith(root + QLatin1Char('/'))) {
            return errorResult(Agent::ErrorKind::ToolError,
                               QCoreApplication::translate("AgentModToolEngine", "工作区路径不在登记目录下，拒绝执行。"));  // i18n-ignore
        }
        AgentRepairTransactionStore transactions;
        AgentRepairTransactionRecord record;
        if (!transactions.loadByWorkspace(workspaceId, &record, &problem) || !record.active()) {
            return errorResult(Agent::ErrorKind::ToolError,
                               QCoreApplication::translate("AgentModToolEngine", "二分只从事务工作区：先 repair.begin，再带 workspaceId 调这里。"));  // i18n-ignore
        }
        if (m_launchHost == nullptr) {
            return errorResult(Agent::ErrorKind::ToolError,
                               QCoreApplication::translate("AgentModToolEngine", "测试启动宿主未接入。"));  // i18n-ignore
        }
        pending.job = Job::Bisect;
        pending.workspace = workspace;
        pending.transactionId = record.id;
        pending.respectDependencies = call.arguments.value(QStringLiteral("respectDependencies")).toBool(true);
        pending.maxLaunches = call.arguments.value(QStringLiteral("maxLaunches")).toInt(8);
        pending.maxLaunches = qBound(1, pending.maxLaunches, AgentModBisect::Bisect::maxLaunchesLimit());
        pending.repeatPerCandidate =
            call.arguments.value(QStringLiteral("repeatPerCandidate")).toInt(2);
        pending.repeatPerCandidate =
            qBound(1, pending.repeatPerCandidate, AgentModBisect::Bisect::maxRepeatLimit());
        pending.timeoutSeconds = call.arguments.value(QStringLiteral("timeoutSeconds")).toInt(120);
        pending.timeoutSeconds = qBound(10, pending.timeoutSeconds, 600);
        for (const QJsonValue &value :
             call.arguments.value(QStringLiteral("prioritizedCandidates")).toArray()) {
            if (!value.isString()) continue;
            const QString token = value.toString().trimmed();
            if (token.isEmpty() || token.size() > 200) continue;
            if (pending.prioritizedCandidates.size() >= 50) break;
            pending.prioritizedCandidates.append(token);
        }
        const QString summary =
            QCoreApplication::translate("AgentModToolEngine",
                                        "在事务工作区 %1 里二分：最多 %2 次启动、每次最多 %3 秒。")  // i18n-ignore
                .arg(workspaceId)
                .arg(pending.maxLaunches)
                .arg(pending.timeoutSeconds);
        const QString preview =
            QCoreApplication::translate("AgentModToolEngine",
                                        "反复启用/停用工作区 mods/ 并启动游戏，每轮把 config/ 与 options.txt "  // i18n-ignore
                                        "重置到二分开始时的快照；不写原实例、不下载、不改世界。结束后把 "  // i18n-ignore
                                        "mods/、config/、options.txt 恢复成二分前的样子。");  // i18n-ignore
        return approvalRequired(pending,
                                QCoreApplication::translate("AgentModToolEngine", "依赖感知二分"),
                                summary, preview,
                                QCoreApplication::translate("AgentModToolEngine", "只启动隔离工作区里的游戏；进程用 Job Object 清理。"),  // i18n-ignore
                                QJsonObject{{QStringLiteral("kind"), QStringLiteral("local")},
                                            {QStringLiteral("decision"), QStringLiteral("auto")},
                                            {QStringLiteral("reason"), QCoreApplication::translate("AgentModToolEngine", "只在本机工作区启动")},  // i18n-ignore
                                            {QStringLiteral("redactionHits"), 0}});
    }

    if (internal == QStringLiteral("mods.installFix")) {
        const QString workspaceId = call.arguments.value(QStringLiteral("workspaceId")).toString();
        AgentWorkspaceStore workspaces;
        AgentWorkspaceRecord workspace;
        if (!workspaces.load(workspaceId, &workspace, &problem)) {
            return errorResult(Agent::ErrorKind::ToolError,
                               problem.isEmpty() ? QCoreApplication::translate("AgentModToolEngine", "没有这个工作区。") : problem);
        }
        if (workspace.sourceInstanceId != context.instanceId) {
            return errorResult(Agent::ErrorKind::ToolError,
                               QCoreApplication::translate("AgentModToolEngine", "工作区不属于当前锁定的实例。"));
        }
        const QString root = QDir(workspaces.workspacesRoot()).absolutePath();
        if (!QDir::cleanPath(workspace.rootPath).startsWith(root + QLatin1Char('/'))) {
            return errorResult(Agent::ErrorKind::ToolError,
                               QCoreApplication::translate("AgentModToolEngine", "工作区路径不在登记目录下，拒绝写入。"));
        }
        AgentRepairTransactionStore transactions;
        AgentRepairTransactionRecord record;
        if (!transactions.loadByWorkspace(workspaceId, &record, &problem) || !record.active()) {
            return errorResult(Agent::ErrorKind::ToolError,
                               QCoreApplication::translate("AgentModToolEngine", "模组修复只写事务工作区：先 repair.begin，再带 workspaceId 调这里。"));
        }
        pending.job = Job::Install;
        pending.workspace = workspace;
        pending.transactionId = record.id;
        pending.projectId = call.arguments.value(QStringLiteral("projectId")).toString().trimmed();
        pending.versionId = call.arguments.value(QStringLiteral("versionId")).toString().trimmed();
        pending.expectedSha1 =
            call.arguments.value(QStringLiteral("expectedSha1")).toString().trimmed().toLower();
        pending.installDependencies =
            call.arguments.value(QStringLiteral("installDependencies")).toBool(true);
        const QString summary =
            QCoreApplication::translate("AgentModToolEngine", "修复模组：%1%2 → 事务工作区 %3")
                .arg(pending.projectId,
                     pending.versionId.isEmpty() ? QString()
                                                 : QStringLiteral(" @ ") + pending.versionId,
                     workspaceId);
        // 两个分支各是一句完整的话：不在句子里插可选子句，译文也不靠结尾的空格拼接。
        const QString preview =
            pending.installDependencies
                ? QCoreApplication::translate(
                      "AgentModToolEngine",
                      "先把文件下载到暂存目录并校验大小与 SHA-1，全部通过后才复制进工作区 mods/。"
                      "会补齐版本声明的必需前置，任何一步失败都不改工作区，也不碰原实例。")
                : QCoreApplication::translate(
                      "AgentModToolEngine",
                      "先把文件下载到暂存目录并校验大小与 SHA-1，全部通过后才复制进工作区 mods/。"
                      "任何一步失败都不改工作区，也不碰原实例。");
        return approvalRequired(pending,
                           QCoreApplication::translate("AgentModToolEngine", "修复模组文件"),
                           summary, preview,
                                QCoreApplication::translate("AgentModToolEngine", "只写事务工作区；提交/回滚由 repair.finish 决定。"),
                                QJsonObject{{QStringLiteral("kind"), QStringLiteral("local")},
                                            {QStringLiteral("decision"), QStringLiteral("auto")},
                                            {QStringLiteral("reason"), QCoreApplication::translate("AgentModToolEngine", "下载与写盘都在本机")},
                                            {QStringLiteral("redactionHits"), 0}});
    }

    // instance.repairCore
    {
        AgentRepairTransactionStore transactions;
        AgentRepairTransactionRecord active;
        if (transactions.activeForInstance(context.instanceId, &active, &problem)) {
            return errorResult(
                Agent::ErrorKind::ToolError,
                QCoreApplication::translate("AgentModToolEngine", "事务活动期间不能改共享库/资源；先提交或回滚事务。"));
        }
        if (m_modHost == nullptr) {
            return errorResult(Agent::ErrorKind::ToolError, QCoreApplication::translate("AgentModToolEngine", "模组宿主未接入。"));
        }
        pending.job = Job::RepairCore;
        const QString summary = QCoreApplication::translate("AgentModToolEngine", "重下实例 %1 的客户端 jar、库和资源索引").arg(context.instanceName);
        const QString preview =
            QCoreApplication::translate("AgentModToolEngine", "按实例声明的官方大小与 SHA-1 校验并重下；会动全体版本共用的 libraries/ 与 assets/。");
        return approvalRequired(pending,
                           QCoreApplication::translate("AgentModToolEngine", "修复游戏核心文件"),
                           summary, preview,
                                QCoreApplication::translate("AgentModToolEngine", "共享库/资源不保留旧副本；失败时按官方哈希重下。"),
                                QJsonObject{{QStringLiteral("kind"), QStringLiteral("local")},
                                            {QStringLiteral("decision"), QStringLiteral("auto")},
                                            {QStringLiteral("reason"), QCoreApplication::translate("AgentModToolEngine", "只从官方源重下")},
                                            {QStringLiteral("redactionHits"), 0}});
    }
}

namespace {

QString nestedCachePath(const QString &sha1) {
    return AgentPaths::dataDir() + QStringLiteral("/cache/nested/") + sha1 + QStringLiteral(".json");
}

/// 读缓存（空 = 没有）。缓存里只存 id 列表。
QStringList readNestedCache(const QString &sha1) {
    if (sha1.isEmpty()) return {};
    QFile file(nestedCachePath(sha1));
    if (!file.open(QIODevice::ReadOnly)) return {};
    QStringList ids;
    for (const QJsonValue &value :
         QJsonDocument::fromJson(file.readAll()).object().value(QStringLiteral("ids")).toArray()) {
        const QString id = value.toString().trimmed();
        if (!id.isEmpty()) ids.append(id);
    }
    return ids;
}

void writeNestedCache(const QString &sha1, const QStringList &ids) {
    if (sha1.isEmpty()) return;
    QDir().mkpath(AgentPaths::dataDir() + QStringLiteral("/cache/nested"));
    QSaveFile file(nestedCachePath(sha1));
    if (!file.open(QIODevice::WriteOnly)) return;
    QJsonObject object{{QStringLiteral("schema"), 1},
                       {QStringLiteral("ids"), QJsonArray::fromStringList(ids)}};
    file.write(QJsonDocument(object).toJson(QJsonDocument::Compact));
    file.commit();
}

}  // namespace

/// 只在"真有依赖解不开"时解嵌套 JAR，并按外层 SHA-1 缓存。声明里没有 `jars` 的模组
/// 一个进程都不会起。
void AgentModToolEngine::expandNestedIfNeeded(LocalScan *scan,
                                              const AgentModCompat::Target &target) {
    Q_UNUSED(target);
    if (scan == nullptr || scan->files.isEmpty()) return;
    // 第一遍（不解包）的结论：只跑依赖解析那一段太绕，这里用"声明的 required 里有没有
    // 谁都提供不了的"来判。没有缺口就什么都不做。
    QSet<QString> provided;
    QSet<QString> required;
    for (const AgentModCompat::InstalledFile &file : std::as_const(scan->files)) {
        if (!file.enabled) continue;
        const QString own = file.declaration.modId.toLower();
        if (!own.isEmpty()) provided.insert(own);
        for (const QString &id : file.declaration.providedIds) provided.insert(id.toLower());
        for (const QString &id : file.declaration.requiredModIds) required.insert(id.toLower());
    }
    QSet<QString> missing;
    for (const QString &id : std::as_const(required)) {
        if (!provided.contains(id)) missing.insert(id);
    }
    if (missing.isEmpty()) return;  // 没有缺口：一个嵌套包都不解

    // 有缺口才动手，而且只动"声明了 jars 的模组"，按 SHA-1 缓存。
    const QString staging = AgentPaths::dataDir() + QStringLiteral("/staging/nested");
    QDir().mkpath(staging);
    bool expanded = false;
    for (AgentModCompat::InstalledFile &file : scan->files) {
        if (file.path.isEmpty()) continue;
        if (ModDeclarations::nestedJarEntries(file.declaration).isEmpty()) continue;
        const QString sha1 = file.sha1.isEmpty() ? QString() : file.sha1.toLower();
        QStringList ids = readNestedCache(sha1);
        if (ids.isEmpty()) {
            ModDeclarations::collectEmbeddedIds(&file.declaration, file.path, 2, 8,
                                                16 * 1024 * 1024, staging);
            ids = file.declaration.embeddedIds;
            if (!ids.isEmpty()) writeNestedCache(sha1, ids);
        } else {
            for (const QString &id : std::as_const(ids)) {
                if (!file.declaration.embeddedIds.contains(id)) {
                    file.declaration.embeddedIds.append(id);
                }
                if (!file.declaration.providedIds.contains(id)) {
                    file.declaration.providedIds.append(id);
                }
            }
        }
        if (!ids.isEmpty()) expanded = true;
    }
    if (expanded) {
        // 补进来的 id 可能把缺口填掉一部分，调用方直接拿新的 providedIds 去分析就行。
        qDebug("agent: nested jars expanded for %lld mod(s)", qint64(scan->files.size()));
    }
}

AgentModToolEngine::LocalScan AgentModToolEngine::scanMods(const QString &modsDir,
                                                          const QList<AgentHostModFile> &mods,
                                                          const AgentModCompat::Target &target,
                                                          int hashBudgetMs,
                                                          bool expandNested) {
    LocalScan scan;
    if (mods.isEmpty()) return scan;
    QList<AgentHostModFile> resolved;
    QStringList archives;
    for (const AgentHostModFile &mod : mods) {
        AgentHostModFile file = mod;
        if (file.path.isEmpty() && !modsDir.isEmpty()) {
            file.path = modsDir + QLatin1Char('/') + mod.fileName;
        }
        resolved.append(file);
        if (!file.path.isEmpty() && QFileInfo(file.path).isFile()) archives.append(file.path);
    }
    QString batchProblem;
    const QHash<QString, ZipUtil::ArchiveMetadata> metadata =
        archives.isEmpty()
            ? QHash<QString, ZipUtil::ArchiveMetadata>{}
            : ZipUtil::readMetadataBatch(archives, ModDeclarations::metadataEntries(),
                                         &batchProblem);
    QElapsedTimer hashClock;
    hashClock.start();
    for (const AgentHostModFile &mod : resolved) {
        AgentModCompat::InstalledFile file;
        file.fileName = mod.fileName;
        file.enabled = mod.enabled;
        file.path = mod.path;
        const QFileInfo info(mod.path);
        file.bytes = info.size();
        if (mod.path.isEmpty() || !info.isFile()) {
            file.readProblem = QCoreApplication::translate("AgentModToolEngine", "文件不存在或读不动");
            scan.files.append(file);
            continue;
        }
        const auto record = metadata.constFind(mod.path);
        if (record == metadata.constEnd()) {
            file.readProblem = batchProblem.isEmpty() ? QCoreApplication::translate("AgentModToolEngine", "未检查：本轮未返回声明结果")
                                                      : batchProblem;
        } else if (!record->problem.isEmpty()) {
            file.readProblem = record->problem;
        } else {
            ModDeclarations::parse(mod.fileName, record->entries, record->entryProblems,
                                   &file.declaration);
        }
        if (file.readProblem.isEmpty() && file.bytes > 0) {
            if (file.bytes > kMaxHashBytes) {
                scan.truncated = true;  // 超大文件不算损坏，只是没算哈希
            } else if (hashClock.elapsed() >= hashBudgetMs) {
                scan.truncated = true;
            } else {
                file.sha1 = sha1OfFile(mod.path);
                if (file.sha1.isEmpty()) {
                    file.readProblem = QCoreApplication::translate("AgentModToolEngine", "算不出 SHA-1（文件读不动）");
                } else {
                    ++scan.hashed;
                }
            }
        }
        scan.files.append(file);
    }
    // 嵌套 JAR **不在这里解**：这段跑在 QtConcurrent 的工作线程里，而解包要起
    // PowerShell 进程（`ZipUtil` 走的是那条路），87 个模组里几十个声明了 `jars` 时
    // 会把分析拖到分钟级、还把工作线程占死（r139 反馈的"卡死/等很久"）。
    // 只在"确实需要知道某个 id 谁提供"时才解，而且只在调用方**显式要求**时
    // （`mods.dependencyGraph` 那条路），结果按外层 SHA-1 缓存。
    if (expandNested) expandNestedIfNeeded(&scan, target);
    scan.analysis = AgentModCompat::analyzeLocal(scan.files, target);
    return scan;
}

QString AgentModToolEngine::listingFingerprint(const QList<AgentHostModEntry> &entries) {
    // 与 `mods.dependencyGraph` 构造 `modFiles` 的口径一致：`mods/` 下一层文件，受
    // `kMaxModFiles` 限制。只列目录，不读 jar。
    QList<AgentModCompat::InstalledFile> files;
    for (const AgentHostModEntry &entry : entries) {
        if (files.size() >= kMaxModFiles) break;
        AgentModCompat::InstalledFile file;
        file.fileName = entry.fileName;
        file.enabled = entry.enabled;
        file.bytes = entry.bytes;
        files.append(file);
    }
    return AgentModGraph::fingerprint(files);
}

AgentToolResult AgentModToolEngine::startAnalyzeOrVerify(const Pending &pending) {
    if (m_active) {
        return errorResult(Agent::ErrorKind::ToolError, QCoreApplication::translate("AgentModToolEngine", "已有一个模组任务在运行。"));
    }
    Run run;
    run.pending = pending;
    run.generation = ++m_generation;
    m_run = run;
    m_active = true;
    if (pending.job == Job::Analyze) m_analysisClock.start();
    const Run captured = run;
    const QList<AgentHostModFile> mods = pending.mods;
    const QString modsDir = pending.modsDir;
    const AgentModCompat::Target target = pending.target;
    (void)QtConcurrent::run([this, captured, mods, modsDir, target] {
        const LocalScan scan = scanMods(modsDir, mods, target, 60000);
        post([this, captured, scan] {
            if (!runAlive(captured)) return;
            if (captured.pending.job == Job::Analyze) {
                if (!captured.pending.platform || m_modHost == nullptr) {
                    finishAnalyze(captured, scan, {}, false, QString());
                    return;
                }
                beginPlatformLookup(captured, scan);
                return;
            }
            if (!captured.pending.platform || m_modHost == nullptr) {
                finishVerify(captured, scan, {}, false, QString());
                return;
            }
            beginPlatformLookup(captured, scan);
        });
    });
    AgentToolResult result;
    result.status = AgentToolResult::Status::Pending;
    result.summary = QCoreApplication::translate("AgentModToolEngine", "正在读模组声明…");
    return result;
}

void AgentModToolEngine::beginPlatformLookup(Run run, const LocalScan &scan) {
    const QStringList sha1s = sha1List(scan.files);
    if (sha1s.isEmpty()) {
        if (run.pending.job == Job::Analyze) {
            finishAnalyze(run, scan, {}, false, QCoreApplication::translate("AgentModToolEngine", "没有算成 SHA-1 的文件，跳过平台查询"));
        } else {
            finishVerify(run, scan, {}, false, QCoreApplication::translate("AgentModToolEngine", "没有算成 SHA-1 的文件，跳过平台查询"));
        }
        return;
    }
    QString problem;
    const bool started = m_modHost->lookupModPlatform(
        run.pending.context.instanceId, run.pending.target.gameVersion,
        run.pending.target.loaderVersion, run.pending.target.loader, sha1s,
        [this, run, scan](const QList<AgentModCompat::PlatformEntry> &entries,
                          const QString &problem) {
            post([this, run, scan, entries, problem] {
                if (!runAlive(run)) return;
                if (run.pending.job == Job::Analyze) {
                    finishAnalyze(run, scan, entries, problem.isEmpty(), problem);
                } else {
                    finishVerify(run, scan, entries, problem.isEmpty(), problem);
                }
            });
        },
        &problem);
    if (!started) {
        if (run.pending.job == Job::Analyze) {
            finishAnalyze(run, scan, {}, false, problem);
        } else {
            finishVerify(run, scan, {}, false, problem);
        }
    }
}

void AgentModToolEngine::finishAnalyze(Run run, const LocalScan &scan,
                                       const QList<AgentModCompat::PlatformEntry> &entries,
                                       bool platformComplete, const QString &platformProblem) {
    // 单行计时进会话日志：卡住/等很久的时候先看这条（扫描了多少文件、耗时、走了几个平台请求）。
    AgentSessionLog::append(
        run.pending.context.sessionId, QStringLiteral("tool"),
        QStringLiteral("analyze scanned=%1 hashed=%2 issues=%3 platform=%4 elapsed=%5ms")
            .arg(scan.files.size())
            .arg(scan.hashed)
            .arg(scan.analysis.issues.size())
            .arg(run.pending.platform ? (platformComplete ? QStringLiteral("done")
                                                          : QStringLiteral("partial"))
                                      : QStringLiteral("off"))
            .arg(m_analysisClock.isValid() ? m_analysisClock.elapsed() : -1));
    AgentModCompat::Analysis analysis = scan.analysis;
    if (run.pending.platform && (platformComplete || !entries.isEmpty())) {
        AgentModCompat::applyPlatform(&analysis, scan.files, entries, run.pending.target,
                                      platformComplete);
    }
    // 按严重度排好、去重后**整份**缓存：输出只放前 20 条，其余走 mods.listIssues 按 nextOffset 取。
    // 缓存与依赖图绑同一个清单指纹（`refFor(graph.hash)`），模组变了整份作废。
    const QJsonArray allIssues = mergeIssues(analysis.issues);
    QJsonArray issues;
    for (const QJsonValue &value : allIssues) {
        if (issues.size() >= kIssuePageSize) break;
        issues.append(value);
    }
    QJsonArray files;
    for (const AgentModCompat::InstalledFile &file : scan.files) {
        files.append(QJsonObject{{QStringLiteral("fileName"), file.fileName},
                                 {QStringLiteral("enabled"), file.enabled},
                                 {QStringLiteral("bytes"), double(file.bytes)},
                                 {QStringLiteral("sha1"), file.sha1},
                                 {QStringLiteral("modId"), file.declaration.modId},
                                 {QStringLiteral("version"), file.declaration.version}});
    }
    QJsonObject platform{{QStringLiteral("queried"), run.pending.platform},
                         {QStringLiteral("complete"), platformComplete},
                         {QStringLiteral("entries"), int(entries.size())}};
    if (!platformProblem.isEmpty()) platform.insert(QStringLiteral("problem"), platformProblem);
    // 依赖图单独缓存：这里只放引用与指纹，边表走 mods.dependencyGraph 按需取。
    // 指纹绑这份清单（文件名 + 大小 + 启用状态），改了模组旧图就作废。
    const AgentModGraph::Graph graph = AgentModGraph::build(scan.files, run.pending.target);
    m_graph = graph;
    // 问题列表与图绑同一个指纹：`mods.listIssues` 拿旧 graphRef 来问时整份作废。
    // 另存一份分析开始时的顶层清单指纹：graphRef 对得上但模组增删/启停变了，也按过期处理。
    m_issues = allIssues;
    m_issuesRef = AgentModGraph::refFor(graph.hash);
    m_issuesListing = run.pending.listingHash;
    m_issuesInstanceId = run.pending.context.instanceId;
    const QJsonObject data{{QStringLiteral("issues"), issues},
                           {QStringLiteral("issueTotal"), allIssues.size()},
                           {QStringLiteral("nextOffset"),
                            allIssues.size() > kIssuePageSize ? QJsonValue(kIssuePageSize)
                                                              : QJsonValue(QJsonValue::Null)},
                           {QStringLiteral("graphRef"), m_issuesRef},
                           {QStringLiteral("graphHash"), graph.hash},
                           {QStringLiteral("graphNodes"), graph.nodes.size()},
                           {QStringLiteral("graphEdges"), graph.edges.size()},
                           {QStringLiteral("counts"), countsJson(analysis)},
                           {QStringLiteral("unknown"), analysis.unknownCount},
                           {QStringLiteral("scanned"), analysis.scanned},
                           {QStringLiteral("hashed"), scan.hashed},
                           {QStringLiteral("truncated"),
                            scan.truncated || analysis.truncated || run.pending.modsTruncated},
                           {QStringLiteral("files"), files},
                           {QStringLiteral("platform"), platform},
                           {QStringLiteral("target"),
                            QJsonObject{{QStringLiteral("gameVersion"), run.pending.target.gameVersion},
                                        {QStringLiteral("loader"), run.pending.target.loader},
                                        {QStringLiteral("loaderVersion"), run.pending.target.loaderVersion},
                                        {QStringLiteral("javaMajor"), run.pending.target.javaMajor}}}};
    const QString summary = QCoreApplication::translate("AgentModToolEngine", "模组兼容性：%1 个文件，%2 个问题、%3 个提醒、%4 个未知")
                                .arg(analysis.scanned)
                                .arg(data.value(QStringLiteral("counts")).toObject().value(QStringLiteral("problem")).toInt())
                                .arg(data.value(QStringLiteral("counts")).toObject().value(QStringLiteral("warning")).toInt())
                                .arg(analysis.unknownCount);
    finishWithData(run, data, summary);
}

void AgentModToolEngine::finishVerify(Run run, const LocalScan &scan,
                                      const QList<AgentModCompat::PlatformEntry> &entries,
                                      bool platformComplete, const QString &platformProblem) {
    QHash<QString, AgentModCompat::PlatformEntry> bySha1;
    for (const AgentModCompat::PlatformEntry &entry : entries) {
        bySha1.insert(entry.sha1.trimmed().toLower(), entry);
    }
    QJsonArray files;
    QJsonArray candidates;
    int corrupt = 0;
    int unknown = 0;
    int platformUnknown = 0;
    for (const AgentModCompat::InstalledFile &file : scan.files) {
        QString status = QStringLiteral("ok");
        QString detail;
        if (!file.readProblem.isEmpty() || file.bytes == 0) {
            status = QStringLiteral("corrupt");
            detail = file.readProblem.isEmpty() ? QCoreApplication::translate("AgentModToolEngine", "文件大小为 0") : file.readProblem;
            ++corrupt;
        } else if (file.declaration.declarations.isEmpty()) {
            status = QStringLiteral("unknown");
            detail = QCoreApplication::translate("AgentModToolEngine", "JAR 里没有可识别的模组声明");
            ++unknown;
        }
        files.append(QJsonObject{{QStringLiteral("fileName"), file.fileName},
                                 {QStringLiteral("enabled"), file.enabled},
                                 {QStringLiteral("bytes"), double(file.bytes)},
                                 {QStringLiteral("sha1"), file.sha1},
                                 {QStringLiteral("status"), status},
                                 {QStringLiteral("detail"), detail}});
        if (!run.pending.platform || !platformComplete || file.sha1.isEmpty()) continue;
        const auto entry = bySha1.constFind(file.sha1);
        if (entry == bySha1.constEnd()) {
            ++platformUnknown;
            continue;
        }
        candidates.append(QJsonObject{{QStringLiteral("fileName"), file.fileName},
                                      {QStringLiteral("projectId"), entry->projectId},
                                      {QStringLiteral("versionId"), entry->versionId},
                                      {QStringLiteral("versionNumber"), entry->versionNumber},
                                      {QStringLiteral("sha1"), file.sha1}});
    }
    QJsonObject platform{{QStringLiteral("queried"), run.pending.platform},
                         {QStringLiteral("complete"), platformComplete},
                         {QStringLiteral("entries"), int(entries.size())}};
    if (!platformProblem.isEmpty()) platform.insert(QStringLiteral("problem"), platformProblem);
    const QJsonObject data{{QStringLiteral("files"), files},
                           {QStringLiteral("candidates"), candidates},
                           {QStringLiteral("scanned"), int(scan.files.size())},
                           {QStringLiteral("hashed"), scan.hashed},
                           {QStringLiteral("corrupt"), corrupt},
                           {QStringLiteral("unknown"), unknown},
                           {QStringLiteral("platformUnknown"), platformUnknown},
                           {QStringLiteral("truncated"),
                            scan.truncated || run.pending.modsTruncated},
                           {QStringLiteral("platform"), platform}};
    const QString summary = QCoreApplication::translate("AgentModToolEngine", "模组校验：%1 个文件，%2 个损坏、%3 个无法确认")
                                .arg(scan.files.size())
                                .arg(corrupt)
                                .arg(unknown);
    finishWithData(run, data, summary);
}

void AgentModToolEngine::startInstall(const Pending &pending) {
    if (m_active) {
        return;  // 审批后目标已被别的作业占用：不交付（调用方已收到 Pending 之外的结果）
    }
    Run run;
    run.pending = pending;
    run.generation = ++m_generation;
    m_run = run;
    m_active = true;
    run.stagingDir = AgentPaths::modStagingDir() + QLatin1Char('/') + run.pending.transactionId +
                     QLatin1Char('-') + QUuid::createUuid().toString(QUuid::WithoutBraces);
    if (!QDir().mkpath(run.stagingDir)) {
        finishWithError(run, Agent::ErrorKind::ToolError, QCoreApplication::translate("AgentModToolEngine", "建不出暂存目录，未下载任何文件。"));
        return;
    }
    resolveNext(run);
}

void AgentModToolEngine::resolveNext(Run run) {
    if (!runAlive(run)) return;
    const Pending &pending = run.pending;
    QString projectId;
    QString expectedSha1;
    if (run.resolveIndex == 0) {
        projectId = pending.projectId;
        expectedSha1 = pending.expectedSha1;
    } else {
        if (!pending.installDependencies) {
            downloadNext(run);
            return;
        }
        const QStringList dependencies = run.targets.constFirst().requiredProjectIds;
        const int index = run.resolveIndex - 1;
        if (index >= dependencies.size() || run.targets.size() >= kMaxInstallFiles) {
            downloadNext(run);
            return;
        }
        projectId = dependencies.at(index);
    }
    QString problem;
    const bool started = m_modHost->resolveModTarget(
        pending.context.instanceId, projectId,
        run.resolveIndex == 0 ? pending.versionId : QString(), expectedSha1,
        [this, run](const AgentHostModTarget &target, const QString &problem) {
            post([this, run, target, problem] { onResolved(run, target, problem); });
        },
        &problem);
    if (!started) {
        finishWithError(run, Agent::ErrorKind::ToolError,
                        problem.isEmpty() ? QCoreApplication::translate("AgentModToolEngine", "解析下载地址失败，未下载任何文件。") : problem);
    }
}

void AgentModToolEngine::onResolved(Run run, const AgentHostModTarget &target,
                                    const QString &problem) {
    if (!runAlive(run)) return;
    if (!problem.isEmpty()) {
        finishWithError(run, Agent::ErrorKind::ToolError,
                        QCoreApplication::translate("AgentModToolEngine", "解析下载地址失败：%1（未下载任何文件）").arg(problem));
        return;
    }
    if (!safeFileName(target.fileName)) {
        finishWithError(run, Agent::ErrorKind::ToolError,
                        QCoreApplication::translate("AgentModToolEngine", "平台给的文件名不合法，拒绝写入。"));
        return;
    }
    if (!run.pending.expectedSha1.isEmpty() && run.resolveIndex == 0 &&
        target.sha1.compare(run.pending.expectedSha1, Qt::CaseInsensitive) != 0) {
        finishWithError(run, Agent::ErrorKind::ToolError,
                        QCoreApplication::translate("AgentModToolEngine", "平台记录的哈希与 expectedSha1 不一致，拒绝下载。"));
        return;
    }
    if (target.size > 0 && target.size > kMaxSingleDownloadBytes) {
        finishWithError(run, Agent::ErrorKind::ToolError,
                        QCoreApplication::translate("AgentModToolEngine", "文件超过 100 MB，不在自动修复范围内。"));
        return;
    }
    run.targets.append(target);
    ++run.resolveIndex;
    resolveNext(run);
}

void AgentModToolEngine::downloadNext(Run run) {
    if (!runAlive(run)) return;
    if (run.downloadIndex >= run.targets.size()) {
        qint64 total = 0;
        for (const AgentHostModTarget &target : run.targets) {
            if (target.size > 0) total += target.size;
        }
        if (total > kMaxInstallBytes) {
            finishWithError(run, Agent::ErrorKind::ToolError,
                            QCoreApplication::translate("AgentModToolEngine", "这一批超过 500 MB，整批拒绝，工作区未改动。"));
            return;
        }
        copyStagedIntoWorkspace(run);
        return;
    }
    const AgentHostModTarget target = run.targets.at(run.downloadIndex);
    QString problem;
    const bool started = m_modHost->downloadModFile(
        target, run.stagingDir,
        [this, run, target](const AgentModHost::DownloadOutcome &outcome) {
            post([this, run, target, outcome] {
                if (!runAlive(run)) return;
                if (!outcome.ok) {
                    finishWithError(run, Agent::ErrorKind::ToolError,
                                    QCoreApplication::translate("AgentModToolEngine", "下载失败：%1（整批停止，工作区未改动）")
                                        .arg(outcome.problem));
                    return;
                }
                if (!target.sha1.isEmpty() &&
                    outcome.sha1.compare(target.sha1, Qt::CaseInsensitive) != 0) {
                    finishWithError(run, Agent::ErrorKind::ToolError,
                                    QCoreApplication::translate("AgentModToolEngine", "下载回来的哈希与平台记录不一致（%1），整批停止。")
                                        .arg(target.fileName));
                    return;
                }
                Run next = run;
                next.staged.append(qMakePair(target, outcome.stagedPath));
                ++next.downloadIndex;
                downloadNext(next);
            });
        },
        &problem);
    if (!started) {
        finishWithError(run, Agent::ErrorKind::ToolError,
                        problem.isEmpty() ? QCoreApplication::translate("AgentModToolEngine", "下载没有开始，未写任何文件。") : problem);
    }
}

void AgentModToolEngine::copyStagedIntoWorkspace(Run run) {
    if (!runAlive(run)) return;
    const QString modsDir = workspaceModsDir(run.pending.workspace);
    if (!QDir().mkpath(modsDir)) {
        finishWithError(run, Agent::ErrorKind::ToolError, QCoreApplication::translate("AgentModToolEngine", "建不出工作区 mods 目录。"));
        return;
    }
    QStringList copied;
    for (const auto &staged : run.staged) {
        const AgentHostModTarget &target = staged.first;
        const QString source = staged.second;
        const QString destination = modsDir + QLatin1Char('/') + target.fileName;
        if (QFileInfo::exists(destination)) {
            for (const QString &path : copied) QFile::remove(path);
            finishWithError(run, Agent::ErrorKind::ToolError,
                            QCoreApplication::translate("AgentModToolEngine", "工作区里已经有 %1，拒绝覆盖（已撤销本次复制的文件）。")
                                .arg(target.fileName));
            return;
        }
        const QString temp =
            destination + QStringLiteral(".wtfml-tmp-") +
            QUuid::createUuid().toString(QUuid::WithoutBraces);
        if (!QFile::copy(source, temp)) {
            QFile::remove(temp);
            for (const QString &path : copied) QFile::remove(path);
            finishWithError(run, Agent::ErrorKind::ToolError,
                            QCoreApplication::translate("AgentModToolEngine", "复制 %1 失败（已撤销本次复制的文件）。").arg(target.fileName));
            return;
        }
        const QString copiedSha1 = sha1OfFile(temp);
        if (!target.sha1.isEmpty() &&
            copiedSha1.compare(target.sha1, Qt::CaseInsensitive) != 0) {
            QFile::remove(temp);
            for (const QString &path : copied) QFile::remove(path);
            finishWithError(run, Agent::ErrorKind::ToolError,
                            QCoreApplication::translate("AgentModToolEngine", "复制后校验 %1 失败（已撤销本次复制的文件）。")
                                .arg(target.fileName));
            return;
        }
        if (!QFile::rename(temp, destination)) {
            QFile::remove(temp);
            for (const QString &path : copied) QFile::remove(path);
            finishWithError(run, Agent::ErrorKind::ToolError,
                            QCoreApplication::translate("AgentModToolEngine", "落盘 %1 失败（已撤销本次复制的文件）。").arg(target.fileName));
            return;
        }
        copied.append(destination);
    }
    cleanupStaging(run.stagingDir);
    QJsonArray installed;
    for (const auto &staged : run.staged) {
        const AgentHostModTarget &target = staged.first;
        installed.append(QJsonObject{{QStringLiteral("fileName"), target.fileName},
                                     {QStringLiteral("projectId"), target.projectId},
                                     {QStringLiteral("versionId"), target.versionId},
                                     {QStringLiteral("versionNumber"), target.versionNumber},
                                     {QStringLiteral("sha1"), target.sha1},
                                     {QStringLiteral("bytes"), double(target.size)}});
    }
    const QJsonObject data{{QStringLiteral("transactionId"), run.pending.transactionId},
                           {QStringLiteral("workspaceId"), run.pending.workspace.id},
                           {QStringLiteral("installed"), installed},
                           {QStringLiteral("dependenciesFetched"), int(run.targets.size()) - 1},
                           {QStringLiteral("note"),
                            QStringLiteral("Only modified the transaction workspace; inspect with repair.diff, "
                                           "verify with repair.verify, and commit or roll back with repair.finish.")}};
    const QString summary = QCoreApplication::translate("AgentModToolEngine", "模组修复：%1 个文件已写进工作区（事务 %2）")
                                .arg(run.staged.size())
                                .arg(run.pending.transactionId);
    finishWithData(run, data, summary);
}

void AgentModToolEngine::startRepairCore(const Pending &pending) {
    if (m_active) return;
    Run run;
    run.pending = pending;
    run.generation = ++m_generation;
    m_run = run;
    m_active = true;
    QString problem;
    const bool started = m_modHost->repairCoreFiles(
        pending.context.instanceId, pending.flaggedPaths,
        [this, run](const AgentModHost::RepairOutcome &outcome) {
            post([this, run, outcome] {
                if (!runAlive(run)) return;
                if (!outcome.ok) {
                    finishWithError(run, Agent::ErrorKind::ToolError,
                                    outcome.problem.isEmpty() ? QCoreApplication::translate("AgentModToolEngine", "核心文件修复失败。")
                                                              : outcome.problem);
                    return;
                }
                const QJsonObject data{{QStringLiteral("repaired"), true},
                                       {QStringLiteral("note"),
                                        QStringLiteral("Queued missing or hash-mismatched files for download and awaited completion; "
                                                       "run instance.integrity again to recheck category counts.")}};
                finishWithData(run, data,
                               QCoreApplication::translate("AgentModToolEngine", "核心文件已按官方大小与 SHA-1 修复完成。"));
            });
        },
        &problem);
    if (!started) {
        finishWithError(run, Agent::ErrorKind::ToolError,
                        problem.isEmpty() ? QCoreApplication::translate("AgentModToolEngine", "核心文件修复没有开始。") : problem);
    }
}

// ---------------------------------------------------------------- 依赖感知二分

namespace {

/// 有界递归复制（config/ 这种小目录）；超出上限就失败，不半截继续。
bool copyTree(const QString &from, const QString &to, int *filesLeft, qint64 *bytesLeft,
              QString *problem) {
    QDir source(from);
    if (!source.exists()) return true;
    if (!QDir().mkpath(to)) {
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentModToolEngine", "建不出快照目录。");  // i18n-ignore
        return false;
    }
    const QFileInfoList entries =
        source.entryInfoList(QDir::Files | QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);
    for (const QFileInfo &entry : entries) {
        if (entry.isSymLink() || entry.isJunction()) continue;
        const QString target = to + QLatin1Char('/') + entry.fileName();
        if (entry.isDir()) {
            if (!copyTree(entry.absoluteFilePath(), target, filesLeft, bytesLeft, problem)) {
                return false;
            }
            continue;
        }
        if (*filesLeft <= 0 || entry.size() > *bytesLeft) {
            if (problem != nullptr) {
                *problem = QCoreApplication::translate("AgentModToolEngine", "config/ 超过快照上限（5000 个文件 / 200 MB）。");  // i18n-ignore
            }
            return false;
        }
        --(*filesLeft);
        *bytesLeft -= entry.size();
        if (!QFile::copy(entry.absoluteFilePath(), target)) {
            if (problem != nullptr) *problem = QCoreApplication::translate("AgentModToolEngine", "复制 config/ 失败。");  // i18n-ignore
            return false;
        }
    }
    return true;
}

}  // namespace

void AgentModToolEngine::startBisect(const Pending &pending) {
    if (m_active) return;
    if (m_launchHost == nullptr) {
        m_run.pending = pending;
        m_active = true;
        finishWithError(m_run, Agent::ErrorKind::ToolError,
                        QCoreApplication::translate("AgentModToolEngine", "测试启动宿主未接入。"));  // i18n-ignore
        return;
    }
    m_active = true;
    m_generation += 1;
    m_run = Run{};
    m_run.pending = pending;
    m_run.generation = m_generation;
    m_bisect.reset();
    m_bisectState = BisectState{};
    m_bisectState.timer.start();
    const AgentWorkspaceRecord &workspace = pending.workspace;
    m_bisectState.versionDir = workspace.rootPath + QStringLiteral("/versions/") + workspace.versionId;
    m_bisectState.modsDir = m_bisectState.versionDir + QStringLiteral("/mods");
    m_bisectState.configDir = m_bisectState.versionDir + QStringLiteral("/config");
    m_bisectState.optionsPath = m_bisectState.versionDir + QStringLiteral("/options.txt");
    m_bisectState.stagingDir = AgentPaths::modStagingDir() + QStringLiteral("/bisect-") +
                               pending.transactionId + QLatin1Char('-') +
                               QUuid::createUuid().toString(QUuid::WithoutBraces);

    // 1) 清点工作区的模组（同一基名只认启用的那份）。
    QList<AgentModBisect::Mod> mods;
    QList<QPair<int, QString>> archives;  // mod 下标 → 本地路径
    QDir modsDir(m_bisectState.modsDir);
    const QFileInfoList files = modsDir.entryInfoList(
        {QStringLiteral("*.jar"), QStringLiteral("*.jar.disabled")}, QDir::Files, QDir::Name);
    QSet<QString> seenBase;
    QStringList archivePaths;
    for (const QFileInfo &file : files) {
        QString base = file.fileName();
        const bool enabled = base.endsWith(QStringLiteral(".jar"));
        if (!enabled) base.chop(QStringLiteral(".disabled").size());
        if (seenBase.contains(base)) continue;  // 同名两份：先到的是启用那份
        seenBase.insert(base);
        AgentModBisect::Mod mod;
        mod.fileName = base;
        mod.initiallyEnabled = enabled;
        mod.modifiedMs = file.lastModified().toMSecsSinceEpoch();
        mods.append(mod);
        archives.append({int(mods.size()) - 1, file.absoluteFilePath()});
        archivePaths.append(file.absoluteFilePath());
    }
    if (!archivePaths.isEmpty()) {
        QString batchProblem;
        const QHash<QString, ZipUtil::ArchiveMetadata> metadata = ZipUtil::readMetadataBatch(
            archivePaths, ModDeclarations::metadataEntries(), &batchProblem);
        for (const auto &item : archives) {
            const auto record = metadata.constFind(item.second);
            if (record == metadata.constEnd()) continue;
            ModDeclarations::Mod parsed;
            ModDeclarations::parse(QFileInfo(item.second).fileName(), record->entries,
                                   record->entryProblems, &parsed);
            mods[item.first].modId = parsed.modId;
            mods[item.first].requiredModIds = parsed.requiredModIds;
        }
    }
    for (const AgentModBisect::Mod &mod : mods) {
        m_bisectState.initialEnabled.insert(mod.fileName, mod.initiallyEnabled);
        m_bisectState.installedBaseNames.append(mod.fileName);
    }

    // 2) config/ 与 options.txt 的快照（每轮启动前恢复它）。
    int filesLeft = 5000;
    qint64 bytesLeft = 200ll * 1024 * 1024;
    QString snapshotProblem;
    const bool snapshotOk =
        QDir().mkpath(m_bisectState.stagingDir) &&
        copyTree(m_bisectState.configDir, m_bisectState.stagingDir + QStringLiteral("/config"),
                 &filesLeft, &bytesLeft, &snapshotProblem);
    m_bisectState.optionsExisted = QFileInfo(m_bisectState.optionsPath).isFile();
    if (snapshotOk && m_bisectState.optionsExisted &&
        !QFile::copy(m_bisectState.optionsPath,
                     m_bisectState.stagingDir + QStringLiteral("/options.txt"))) {
        finishWithError(m_run, Agent::ErrorKind::ToolError,
                        QCoreApplication::translate("AgentModToolEngine", "复制 options.txt 快照失败，未开始二分。"));  // i18n-ignore
        return;
    }
    if (!snapshotOk) {
        finishWithError(m_run, Agent::ErrorKind::ToolError,
                        snapshotProblem.isEmpty()
                            ? QCoreApplication::translate("AgentModToolEngine", "准备快照目录失败，未开始二分。")  // i18n-ignore
                            : snapshotProblem);
        return;
    }

    // 3) 规划器。
    AgentModBisect::Options options;
    options.maxLaunches = pending.maxLaunches;
    options.repeatPerCandidate = pending.repeatPerCandidate;
    options.maxMinutes = AgentModBisect::Bisect::maxMinutesLimit();
    options.respectDependencies = pending.respectDependencies;
    options.prioritizedCandidates = pending.prioritizedCandidates;
    m_bisect = std::make_unique<AgentModBisect::Bisect>(mods, options);
    bisectNext();
}

void AgentModToolEngine::clearBisectLogs() {
    QDir(m_bisectState.versionDir + QStringLiteral("/logs")).removeRecursively();
    QDir(m_bisectState.versionDir + QStringLiteral("/crash-reports")).removeRecursively();
    const QFileInfoList crashes = QDir(m_bisectState.versionDir).entryInfoList(
        {QStringLiteral("hs_err_pid*")}, QDir::Files);
    for (const QFileInfo &file : crashes) QFile::remove(file.absoluteFilePath());
}

bool AgentModToolEngine::applyBisectEnabledSet(const QStringList &enabledFiles) {
    QDir modsDir(m_bisectState.modsDir);
    const QSet<QString> desired(enabledFiles.cbegin(), enabledFiles.cend());
    const QFileInfoList files = modsDir.entryInfoList(
        {QStringLiteral("*.jar"), QStringLiteral("*.jar.disabled")}, QDir::Files, QDir::Name);
    QSet<QString> seen;
    for (const QFileInfo &file : files) {
        QString base = file.fileName();
        if (!base.endsWith(QStringLiteral(".jar"))) base.chop(QStringLiteral(".disabled").size());
        if (seen.contains(base)) continue;
        seen.insert(base);
        // base 是**启用形态**（`x.jar`）；停用形态是在后面加 `.disabled`。
        const QString target = desired.contains(base) ? base
                                                      : base + QStringLiteral(".disabled");
        if (file.fileName() == target) continue;
        const QString targetPath = m_bisectState.modsDir + QLatin1Char('/') + target;
        if (QFileInfo::exists(targetPath)) {
            m_bisectState.problem = QCoreApplication::translate("AgentModToolEngine", "工作区里有重名文件：%1").arg(target);  // i18n-ignore
            return false;
        }
        if (!QFile::rename(file.absoluteFilePath(), targetPath)) {
            m_bisectState.problem = QCoreApplication::translate("AgentModToolEngine", "改不了模组文件名：%1").arg(base);  // i18n-ignore
            return false;
        }
    }
    for (const QString &base : desired) {
        if (!seen.contains(base)) {
            m_bisectState.problem = QCoreApplication::translate("AgentModToolEngine", "工作区里找不到模组：%1").arg(base);  // i18n-ignore
            return false;
        }
    }
    return true;
}

bool AgentModToolEngine::resetBisectWorkspace() {
    int filesLeft = 5000;
    qint64 bytesLeft = 200ll * 1024 * 1024;
    QString problem;
    QDir(m_bisectState.configDir).removeRecursively();
    if (!copyTree(m_bisectState.stagingDir + QStringLiteral("/config"), m_bisectState.configDir,
                  &filesLeft, &bytesLeft, &problem)) {
        m_bisectState.problem = problem;
        return false;
    }
    QFile::remove(m_bisectState.optionsPath);
    if (m_bisectState.optionsExisted &&
        !QFile::copy(m_bisectState.stagingDir + QStringLiteral("/options.txt"),
                     m_bisectState.optionsPath)) {
        m_bisectState.problem = QCoreApplication::translate("AgentModToolEngine", "恢复 options.txt 失败。");  // i18n-ignore
        return false;
    }
    clearBisectLogs();
    return true;
}

void AgentModToolEngine::bisectNext() {
    if (!m_active || !m_bisect) return;
    const AgentModBisect::Step step = m_bisect->step();
    if (step.kind == AgentModBisect::Step::Kind::Finished) {
        finishBisect();
        return;
    }
    m_bisectState.problem.clear();
    bool prepared = applyBisectEnabledSet(step.enabledFiles);
    if (prepared) prepared = resetBisectWorkspace();
    if (!prepared) {
        AgentModBisect::LaunchOutcome failure;
        failure.completed = false;
        failure.detail = m_bisectState.problem;
        m_bisect->report(failure, m_bisectState.timer.elapsed());
        bisectNext();
        return;
    }
    QJsonObject record{{QStringLiteral("index"), ++m_bisectState.launchIndex},
                       {QStringLiteral("purpose"), step.purpose},
                       {QStringLiteral("enabled"), int(step.enabledFiles.size())}};
    m_bisectState.evidence.append(record);

    AgentTestLaunchOptions options;
    options.timeoutSeconds = m_run.pending.timeoutSeconds;
    options.settleSeconds = 5;
    options.milestone = QStringLiteral("main_menu");
    options.repeat = 1;
    options.captureLogs = true;
    options.expectCrash = false;
    const int generation = m_generation;
    QString startProblem;
    const bool started = m_launchHost->startTestLaunch(
        m_run.pending.context.instanceId, m_run.pending.workspace.id, options,
        [this, generation](const AgentTestLaunchSummary &summary) {
            post([this, generation, summary] {
                if (!m_active || generation != m_generation) return;
                onBisectLaunchDone(summary, QString());
            });
        },
        &startProblem);
    if (!started) {
        onBisectLaunchDone(AgentTestLaunchSummary{}, startProblem);
    }
}

void AgentModToolEngine::onBisectLaunchDone(const AgentTestLaunchSummary &summary,
                                            const QString &problem) {
    if (!m_active || !m_bisect) return;
    AgentModBisect::LaunchOutcome outcome;
    QString detail;
    if (!problem.isEmpty() || summary.runs.isEmpty()) {
        outcome.completed = false;
        detail = problem.isEmpty()
                     ? QCoreApplication::translate("AgentModToolEngine", "测试启动没有开始")  // i18n-ignore
                     : problem;
    } else {
        const AgentTestLaunchRunResult &run = summary.runs.constFirst();
        outcome.completed = run.processStarted;
        outcome.crashed = run.crashed || run.newCrashReport;
        detail = run.detail;
        if (!outcome.completed) {
            detail = run.detail.isEmpty()
                         ? QCoreApplication::translate("AgentModToolEngine", "进程没有起来")  // i18n-ignore
                         : run.detail;
        }
    }
    outcome.detail = detail.left(200);
    if (!m_bisectState.evidence.isEmpty()) {
        QJsonObject record = m_bisectState.evidence.last().toObject();
        record.insert(QStringLiteral("completed"), outcome.completed);
        record.insert(QStringLiteral("crashed"), outcome.crashed);
        if (!outcome.detail.isEmpty()) record.insert(QStringLiteral("detail"), outcome.detail);
        m_bisectState.evidence.replace(m_bisectState.evidence.size() - 1, record);
    }
    m_bisect->report(outcome, m_bisectState.timer.elapsed());
    bisectNext();
}

void AgentModToolEngine::restoreBisectBaseline() {
    QStringList enabled;
    for (auto it = m_bisectState.initialEnabled.constBegin();
         it != m_bisectState.initialEnabled.constEnd(); ++it) {
        if (it.value()) enabled.append(it.key());
    }
    applyBisectEnabledSet(enabled);
    resetBisectWorkspace();
}

void AgentModToolEngine::finishBisect() {
    if (!m_bisect) return;
    const AgentModBisect::Result result = m_bisect->result();
    const bool restored = applyBisectEnabledSet([this] {
        QStringList enabled;
        for (auto it = m_bisectState.initialEnabled.constBegin();
             it != m_bisectState.initialEnabled.constEnd(); ++it) {
            if (it.value()) enabled.append(it.key());
        }
        return enabled;
    }());
    const bool reset = resetBisectWorkspace();
    const bool workspaceRestored = restored && reset;
    if (!m_bisectState.stagingDir.isEmpty()) QDir(m_bisectState.stagingDir).removeRecursively();
    QJsonArray culprits;
    for (const QString &culprit : result.culprits) culprits.append(culprit);
    QJsonArray minimal;
    for (const QString &file : result.minimalSet) minimal.append(file);
    QJsonArray notes;
    for (const QString &note : result.notes) notes.append(note);
    const QJsonObject data{
        {QStringLiteral("result"), result.result},
        {QStringLiteral("culprits"), culprits},
        {QStringLiteral("minimalSet"), minimal},
        {QStringLiteral("launches"), result.launches},
        {QStringLiteral("budgetExhausted"), result.budgetExhausted},
        {QStringLiteral("flaky"), result.flaky},
        {QStringLiteral("notes"), notes},
        {QStringLiteral("evidence"), m_bisectState.evidence},
        {QStringLiteral("workspaceRestored"), workspaceRestored},
        {QStringLiteral("transactionId"), m_run.pending.transactionId},
        {QStringLiteral("workspaceId"), m_run.pending.workspace.id},
        {QStringLiteral("limits"),
         QJsonObject{{QStringLiteral("maxLaunches"), m_run.pending.maxLaunches},
                     {QStringLiteral("repeatPerCandidate"), m_run.pending.repeatPerCandidate},
                     {QStringLiteral("timeoutSeconds"), m_run.pending.timeoutSeconds}}}};
    const QString summary =
        QCoreApplication::translate("AgentModToolEngine", "二分结果：%1（%2 次启动）")  // i18n-ignore
            .arg(result.result)
            .arg(result.launches);
    m_bisect.reset();
    m_bisectState = BisectState{};
    finishWithData(m_run, data, summary);
}

AgentToolResult AgentModToolEngine::resolveApproval(const QString &approvalId, bool approved) {
    if (!m_pending.contains(approvalId)) {
        return errorResult(Agent::ErrorKind::ToolError, QCoreApplication::translate("AgentModToolEngine", "审批请求已失效。"));
    }
    const Pending pending = m_pending.take(approvalId);
    if (!approved) {
        AgentToolResult result = errorResult(
            Agent::ErrorKind::ApprovalDenied,
            QCoreApplication::translate("AgentModToolEngine", "用户拒绝了这次操作；没有发平台请求，也没有读写任何文件。"));
        result.data = QJsonObject{{QStringLiteral("denied"), true}};
        return result;
    }
    if (pending.job == Job::Analyze || pending.job == Job::Verify) {
        if (pending.platform && !pending.context.strictEgress) {
            m_platformApproved.insert(pending.context.instanceId);
        }
        return startAnalyzeOrVerify(pending);
    }
    if (pending.job == Job::Bisect) {
        startBisect(pending);
        AgentToolResult result;
        result.status = AgentToolResult::Status::Pending;
        result.summary = QCoreApplication::translate("AgentModToolEngine", "正在准备二分…");  // i18n-ignore
        return result;
    }
    if (pending.job == Job::VersionList) {
        return startVersionList(pending);
    }
    if (pending.job == Job::ResolveProject) return startResolveProject(pending);
    if (pending.job == Job::ResolveSet) return startResolveSet(pending);
    if (pending.job == Job::Install) {
        startInstall(pending);
        AgentToolResult result;
        result.status = AgentToolResult::Status::Pending;
        result.summary = QCoreApplication::translate("AgentModToolEngine", "正在解析下载地址…");
        return result;
    }
    startRepairCore(pending);
    AgentToolResult result;
    result.status = AgentToolResult::Status::Pending;
    result.summary = QCoreApplication::translate("AgentModToolEngine", "正在修复核心文件…");
    return result;
}

QJsonObject AgentModToolEngine::pageVersions(const QJsonArray &versions,
                                               const QString &versionType,
                                               const QString &gameVersion,
                                               const QString &loader, int limit,
                                               const QString &cursor, int *totalOut) {
    // 1) 过滤：发布状态、游戏版本、加载器。平台侧已经按 gameVersion/loader 查过，
    //    这里再判一次是因为某些项目会给出"声称支持"的整表，筛掉不该试的能省一次下载。
    QList<QJsonObject> kept;
    for (const QJsonValue &value : versions) {
        const QJsonObject object = value.toObject();
        if (!versionType.isEmpty()) {
            const QString type = object.value(QStringLiteral("versionType")).toString();
            if (type.compare(versionType, Qt::CaseInsensitive) != 0) continue;
        }
        if (!gameVersion.isEmpty()) {
            bool matches = false;
            const QJsonArray games = object.value(QStringLiteral("gameVersions")).toArray();
            for (const QJsonValue &game : games) {
                if (game.toString().compare(gameVersion, Qt::CaseInsensitive) == 0) {
                    matches = true;
                    break;
                }
            }
            if (!games.isEmpty() && !matches) continue;
        }
        if (!loader.isEmpty()) {
            bool matches = false;
            const QJsonArray loaders = object.value(QStringLiteral("loaders")).toArray();
            for (const QJsonValue &item : loaders) {
                if (item.toString().compare(loader, Qt::CaseInsensitive) == 0) {
                    matches = true;
                    break;
                }
            }
            if (!loaders.isEmpty() && !matches) continue;
        }
        kept.append(object);
    }

    // 2) 排序：稳定版在前；同档按版本号里的数字段降序。
    const auto numericParts = [](const QString &text) {
        QList<int> parts;
        QString current;
        for (const QChar ch : text) {
            if (ch.isDigit()) {
                current.append(ch);
                continue;
            }
            if (!current.isEmpty()) {
                parts.append(current.toInt());
                current.clear();
            }
            if (ch != QLatin1Char('.') && ch != QLatin1Char('-') && ch != QLatin1Char('+')) break;
        }
        if (!current.isEmpty()) parts.append(current.toInt());
        return parts;
    };
    const auto newer = [&numericParts](const QString &left, const QString &right) {
        const QList<int> a = numericParts(left);
        const QList<int> b = numericParts(right);
        const int size = qMax(a.size(), b.size());
        for (int i = 0; i < size; ++i) {
            const int x = i < a.size() ? a.at(i) : 0;
            const int y = i < b.size() ? b.at(i) : 0;
            if (x != y) return x > y;
        }
        return false;
    };
    std::stable_sort(kept.begin(), kept.end(), [&newer](const QJsonObject &left,
                                                        const QJsonObject &right) {
        const bool leftStable = left.value(QStringLiteral("versionType")).toString() ==
                                QLatin1String("release");
        const bool rightStable = right.value(QStringLiteral("versionType")).toString() ==
                                 QLatin1String("release");
        if (leftStable != rightStable) return leftStable;
        return newer(left.value(QStringLiteral("versionNumber")).toString(),
                     right.value(QStringLiteral("versionNumber")).toString());
    });

    // 3) 分页：游标就是偏移量。越界当空页（不报错：模型多翻一页不该变成一次失败）。
    bool ok = false;
    const int offset = cursor.isEmpty() ? 0 : cursor.toInt(&ok);
    const int start = ok ? qMax(0, offset) : 0;
    const int bounded = qBound(1, limit, 100);
    QJsonArray page;
    for (int i = start; i < kept.size() && page.size() < bounded; ++i) {
        page.append(kept.at(i));
    }
    const int next = start + page.size();
    if (totalOut != nullptr) *totalOut = kept.size();
    QJsonObject result{{QStringLiteral("count"), page.size()},
                       {QStringLiteral("total"), kept.size()},
                       {QStringLiteral("filtered"), versions.size() - kept.size()},
                       {QStringLiteral("versions"), page}};
    if (next < kept.size()) result.insert(QStringLiteral("nextCursor"), QString::number(next));
    return result;
}

AgentToolResult AgentModToolEngine::startVersionList(const Pending &pending) {
    if (m_modHost == nullptr) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentModToolEngine", "模组平台未接入。"));
    }
    const QString instanceId = pending.context.instanceId;
    const int limit = pending.limit;
    AgentToolSink sink = m_sink;
    // 和其它异步任务一样占住 Run：**回调里必须用模型发来的那个 call**（含它自己的 id），
    // 不能自己造一个。造 id 的后果是会话里 assistant 的 tool_calls 与 tool 消息的
    // tool_call_id 对不上，下一次请求直接被服务端拒绝：
    // "The following tool_call_ids did not have response messages: versions-<实例>"。
    m_active = true;
    m_generation += 1;
    Run run;
    run.pending = pending;
    run.generation = m_generation;
    m_run = run;  // cancelPending() 要拿这个 call 回一条取消
    const bool started = m_modHost->listModVersions(
        instanceId, pending.projectId, limit,
        [this, sink, run](const QJsonArray &versions, const QString &problem) {
            if (!runAlive(run)) return;  // 已取消/换代：丢弃迟到的结果
            m_active = false;
            AgentToolResult out;
            if (!problem.isEmpty() && versions.isEmpty()) {
                out.status = AgentToolResult::Status::Error;
                out.summary = problem;
                out.error.kind = Agent::ErrorKind::ToolError;
                out.error.message = problem;
            } else {
                int total = 0;
                const QJsonObject page = pageVersions(
                    versions, run.pending.versionType, run.pending.target.gameVersion,
                    run.pending.target.loader, run.pending.limit, run.pending.cursor, &total);
                out.status = AgentToolResult::Status::Ok;
                out.summary = problem.isEmpty()
                                  ? QCoreApplication::translate(
                                        "AgentModToolEngine",
                                        "可用版本 %1 个（本页 %2 条）；挑一个 versionId 交给 mods.installFix。")
                                        .arg(total)
                                        .arg(page.value(QStringLiteral("count")).toInt())
                                  : problem;
                QJsonArray evidence;
                evidence.append(QJsonObject{
                    {QStringLiteral("id"), QStringLiteral("E1")},
                    {QStringLiteral("kind"), QStringLiteral("network")},
                    {QStringLiteral("source"), QStringLiteral("mods.listVersions")},
                    {QStringLiteral("capturedAt"),
                     QDateTime::currentDateTimeUtc().toString(Qt::ISODate)},
                    {QStringLiteral("excerpt"), QStringLiteral("%1 version(s)").arg(total)}});
                out.data = page;
                out.data.insert(QStringLiteral("evidence"), evidence);
            }
            if (sink) sink(run.pending.call, out);
        },
        nullptr);
    if (!started) {
        m_active = false;
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentModToolEngine",
                                                       "无法开始查询版本列表。"));
    }
    AgentToolResult result;
    result.status = AgentToolResult::Status::Pending;
    result.summary = QCoreApplication::translate("AgentModToolEngine", "正在查询版本列表…");
    return result;
}

bool AgentModToolEngine::fillInstanceMods(const QString &instanceId, Pending *pending,
                                           QString *problem) {
    if (pending == nullptr || m_launcherHost == nullptr) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentModToolEngine", "启动器工具宿主未接入。");
        }
        return false;
    }
    AgentDiagnosticProjection::InstanceFacts facts;
    if (!m_launcherHost->instanceFacts(instanceId, &facts, problem)) return false;
    QList<AgentHostModEntry> entries;
    if (!m_launcherHost->mods(instanceId, &entries, problem)) return false;
    QString modsDir;
    QString modsProblem;
    m_launcherHost->modsDirectory(instanceId, &modsDir, &modsProblem);
    for (const AgentHostModEntry &entry : entries) {
        if (pending->mods.size() >= kMaxModFiles) {
            pending->modsTruncated = true;
            break;
        }
        AgentHostModFile file;
        file.fileName = entry.fileName;
        file.enabled = entry.enabled;
        file.bytes = entry.bytes;
        file.path = entry.path;
        if (file.path.isEmpty() && !modsDir.isEmpty()) {
            file.path = modsDir + QLatin1Char('/') + entry.fileName;
        }
        pending->mods.append(file);
    }
    pending->modsDir = modsDir;
    pending->target.gameVersion = facts.minecraftVersion;
    pending->target.loader =
        ModDeclarations::loaderKey(ModDeclarations::loaderFromKey(facts.loaderName));
    pending->target.loaderVersion = facts.loaderVersion;
    pending->target.javaMajor = facts.usedJavaMajor;
    return true;
}

AgentToolResult AgentModToolEngine::startResolveProject(const Pending &pending) {
    // 本地那一步已经在 invoke 里做完了（找不到就不弹审批），这里只剩发请求。
    const QString sha1 = pending.resolvedSha1;
    AgentToolResult out;
    out.data = QJsonObject{{QStringLiteral("modId"), pending.wantModId},
                           {QStringLiteral("fileName"), pending.wantFileName},
                           {QStringLiteral("sha1"), sha1}};
    if (sha1.isEmpty()) {
        out.status = AgentToolResult::Status::Error;
        out.summary = QCoreApplication::translate(
            "AgentModToolEngine", "这个文件没有算出来的 SHA-1，无法按哈希认领项目号。");
        out.error.kind = Agent::ErrorKind::ToolError;
        out.error.message = out.summary;
        out.data.insert(QStringLiteral("errorCode"), QStringLiteral("integrity_failure"));
        return out;
    }
    if (m_modHost == nullptr || m_active) {
        out.status = AgentToolResult::Status::Error;
        out.summary = QCoreApplication::translate(
            "AgentModToolEngine", "平台未接入或已有任务在跑，稍后再试。");
        out.error.kind = Agent::ErrorKind::ToolError;
        out.error.message = out.summary;
        out.data.insert(QStringLiteral("errorCode"), QStringLiteral("missing_required_context"));
        return out;
    }

    m_active = true;
    m_generation += 1;
    Run run;
    run.pending = pending;
    run.generation = m_generation;
    m_run = run;
    AgentToolSink sink = m_sink;
    const QString instanceId = pending.context.instanceId;
    const bool started = m_modHost->lookupModPlatform(
        instanceId, pending.target.gameVersion, pending.target.loaderVersion, pending.target.loader,
        QStringList{sha1},
        [this, sink, run, sha1](const QList<AgentModCompat::PlatformEntry> &entries,
                                const QString &problem) {
            if (!runAlive(run)) return;
            m_active = false;
            AgentToolResult result;
            const AgentModCompat::PlatformEntry entry =
                entries.isEmpty() ? AgentModCompat::PlatformEntry{} : entries.constFirst();
            if (!problem.isEmpty() || entry.projectId.isEmpty()) {
                result.status = AgentToolResult::Status::Error;
                result.summary =
                    problem.isEmpty()
                        ? QCoreApplication::translate(
                              "AgentModToolEngine",
                              "Modrinth 没认出这个文件（%1）；不按名字猜项目号。")
                              .arg(sha1)
                        : problem;
                result.error.kind = Agent::ErrorKind::ToolError;
                result.error.message = result.summary;
                result.data = QJsonObject{
                    {QStringLiteral("errorCode"), QStringLiteral("not_found")},
                    {QStringLiteral("sha1"), sha1},
                    {QStringLiteral("fileName"), run.pending.wantFileName}};
                if (sink) sink(run.pending.call, result);
                return;
            }
            result.status = AgentToolResult::Status::Ok;
            result.summary =
                QCoreApplication::translate("AgentModToolEngine", "已按哈希认领：%1 → 项目 %2")
                    .arg(entry.versionNumber, entry.projectId);
            result.data = QJsonObject{{QStringLiteral("modId"), run.pending.wantModId},
                                      {QStringLiteral("fileName"), run.pending.wantFileName},
                                      {QStringLiteral("sha1"), sha1},
                                      {QStringLiteral("projectId"), entry.projectId},
                                      {QStringLiteral("versionId"), entry.versionId},
                                      {QStringLiteral("versionNumber"), entry.versionNumber},
                                      {QStringLiteral("matchedBy"), QStringLiteral("sha1")}};
            if (sink) sink(run.pending.call, result);
        },
        nullptr);
    if (!started) {
        m_active = false;
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentModToolEngine",
                                                       "无法开始平台查询。"));
    }
    AgentToolResult pendingResult;
    pendingResult.status = AgentToolResult::Status::Pending;
    pendingResult.summary =
        QCoreApplication::translate("AgentModToolEngine", "正在按哈希认领项目号…");
    return pendingResult;
}

AgentToolResult AgentModToolEngine::startResolveSet(const Pending &pending) {
    if (m_active) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentModToolEngine",
                                                       "已有一个模组任务在运行。"));
    }
    m_active = true;
    m_generation += 1;
    Run run;
    run.pending = pending;
    run.generation = m_generation;
    // 候选放进 run：回调按值捕获 run，列表的地址不再指向调用方的栈。
    run.setCandidates = std::make_shared<QList<AgentModSolve::Candidate>>();
    m_run = run;
    querySetTargets(run, 0);
    AgentToolResult result;
    result.status = AgentToolResult::Status::Pending;
    result.summary = QCoreApplication::translate("AgentModToolEngine",
                                                 "正在拉取 %1 个项目的候选版本…")
                         .arg(pending.targets.size());
    return result;
}

void AgentModToolEngine::querySetTargets(const Run &run, int index) {
    if (!runAlive(run) || !run.setCandidates) return;
    if (m_modHost == nullptr) {
        finishSetProblem(run,
                         QCoreApplication::translate("AgentModToolEngine", "模组平台未接入。"),
                         Agent::ErrorKind::ToolError,
                         QStringLiteral("missing_required_context"), false);
        return;
    }
    if (index >= run.pending.targets.size()) {
        solveSet(run);
        return;
    }
    const QPair<QString, QString> target = run.pending.targets.at(index);
    const bool started = m_modHost->listModVersions(
        run.pending.context.instanceId, target.first, 100,
        [this, run, index, target](const QJsonArray &versions,
                                   const QString &problem) {
            if (!runAlive(run) || !run.setCandidates) return;
            if (!problem.isEmpty() && versions.isEmpty()) {
                finishSetProblem(run, problem, Agent::ErrorKind::Network,
                                 QStringLiteral("network_error"), true);
                return;
            }
            for (const QJsonValue &value : versions) {
                const QJsonObject object = value.toObject();
                AgentModSolve::Candidate candidate;
                candidate.projectId = target.first;
                candidate.modId = target.second;
                candidate.versionId = object.value(QStringLiteral("versionId")).toString();
                candidate.versionNumber = object.value(QStringLiteral("versionNumber")).toString();
                for (const QJsonValue &game : object.value(QStringLiteral("gameVersions")).toArray()) {
                    candidate.gameVersions.append(game.toString());
                }
                for (const QJsonValue &loader : object.value(QStringLiteral("loaders")).toArray()) {
                    candidate.loaders.append(loader.toString());
                }
                candidate.stable =
                    object.value(QStringLiteral("versionType")).toString() ==
                    QLatin1String("release");
                for (const QJsonValue &dep : object.value(QStringLiteral("dependencies")).toArray()) {
                    const QJsonObject dependency = dep.toObject();
                    const QString type =
                        dependency.value(QStringLiteral("dependencyType")).toString();
                    const QString projectId =
                        dependency.value(QStringLiteral("projectId")).toString();
                    if (projectId.isEmpty()) continue;
                    if (type == QLatin1String("required")) candidate.depends.append(projectId);
                    else if (type == QLatin1String("incompatible")) candidate.breaks.append(projectId);
                }
                run.setCandidates->append(candidate);
            }
            querySetTargets(run, index + 1);
        },
        nullptr);
    if (!started) {
        finishSetProblem(run,
                         QCoreApplication::translate("AgentModToolEngine",
                                                     "无法开始查询可用版本。"),
                         Agent::ErrorKind::ToolError,
                         QStringLiteral("missing_required_context"), false);
    }
}

void AgentModToolEngine::finishSetProblem(const Run &run, const QString &problem,
                                          Agent::ErrorKind kind, const QString &errorCode,
                                          bool retryable) {
    m_active = false;
    AgentToolResult result;
    result.status = AgentToolResult::Status::Error;
    result.summary = problem;
    result.error.kind = kind;
    result.error.message = problem;
    result.error.retryable = retryable;
    result.data = QJsonObject{{QStringLiteral("errorCode"), errorCode},
                              {QStringLiteral("retryable"), retryable}};
    if (m_sink) m_sink(run.pending.call, result);
}

void AgentModToolEngine::solveSet(const Run &run) {
    m_active = false;
    const QList<AgentModSolve::Candidate> candidates =
        run.setCandidates ? *run.setCandidates : QList<AgentModSolve::Candidate>{};
    // 本地清单：从盘上读声明（不联网），再交给纯函数求解。
    const LocalScan scan = scanMods(run.pending.modsDir, run.pending.mods, run.pending.target,
                                    15000, true);

    // 项目号 → mod id 的映射表：先收 targets（模型经 `mods.resolveProject` 认领来的），
    // 再收候选自己的 `projectId` / `modId`；已装模组的 mod id 与 provides 算已知。
    IdNormalization ids;
    for (const auto &target : run.pending.targets) {
        if (target.second.isEmpty()) continue;
        ids.projectToModId.insert(target.first, target.second);
        ids.knownModIds.insert(target.second);
    }
    for (const AgentModSolve::Candidate &candidate : candidates) {
        if (!candidate.projectId.isEmpty() && !candidate.modId.isEmpty()) {
            ids.projectToModId.insert(candidate.projectId, candidate.modId);
        }
        if (!candidate.modId.isEmpty()) ids.knownModIds.insert(candidate.modId);
        for (const QString &alias : candidate.provides) ids.knownModIds.insert(alias);
    }
    for (const AgentModCompat::InstalledFile &file : scan.files) {
        if (file.declaration.modId.isEmpty()) continue;
        ids.knownModIds.insert(file.declaration.modId);
        for (const auto &declaration : file.declaration.declarations) {
            for (const QString &id : declaration.providedIds) {
                if (!id.isEmpty()) ids.knownModIds.insert(id);
            }
        }
        for (const QString &id : file.declaration.embeddedIds) ids.knownModIds.insert(id);
    }

    AgentModSolve::Request request;
    request.gameVersion = run.pending.target.gameVersion;
    request.loader = run.pending.target.loader;
    request.loaderVersion = run.pending.target.loaderVersion;
    for (const AgentModSolve::Candidate &candidate : candidates) {
        // 项目号 → mod id：候选的 depends/breaks 是平台项目号，已装模组按 mod id 登记。
        // 映射只从 targets（模型的哈希认领结果）与候选自身来；换不出的记 unknown_mapping。
        AgentModSolve::Candidate normalized = candidate;
        normalized.depends =
            normalizeIds(candidate.depends, QStringLiteral("depends"), candidate.modId, &ids);
        normalized.breaks =
            normalizeIds(candidate.breaks, QStringLiteral("breaks"), candidate.modId, &ids);
        request.candidates.append(normalized);
    }
    for (const AgentModCompat::InstalledFile &file : scan.files) {
        if (file.declaration.modId.isEmpty()) continue;
        AgentModSolve::Installed installed;
        installed.modId = file.declaration.modId;
        installed.fileName = file.fileName;
        installed.version = file.declaration.version;
        installed.enabled = file.enabled;
        for (const auto &declaration : file.declaration.declarations) {
            for (const QString &id : declaration.providedIds) {
                if (!id.isEmpty() && id != installed.modId) installed.provides.append(id);
            }
        }
        installed.provides.append(file.declaration.embeddedIds);
        installed.provides.removeDuplicates();
        request.installed.append(installed);
        if (file.enabled) request.mayDisable.append(installed.modId);
    }
    if (!run.pending.allowDisable) request.mayDisable.clear();
    for (const auto &target : run.pending.targets) {
        if (!target.second.isEmpty()) request.mustEnable.append(target.second);
    }
    for (const QString &keep : run.pending.keep) {
        request.mustEnable.append(keep);
        request.mayDisable.removeAll(keep);
    }
    request.mustEnable.removeDuplicates();

    const AgentModSolve::Solution solution = AgentModSolve::solve(request);
    AgentToolResult result;
    result.status = solution.solved ? AgentToolResult::Status::Ok
                                    : AgentToolResult::Status::Error;
    result.summary = solution.solved
                         ? QCoreApplication::translate(
                               "AgentModToolEngine",
                               "求得方案：%1 项变更、%2 个模组被禁用；仍需启动验证。")
                               .arg(solution.changes.size())
                               .arg(solution.disabledMods.size())
                         : QCoreApplication::translate("AgentModToolEngine",
                                                       "没有可行方案：%1")
                               .arg(solution.explanation);
    result.data = solution.toJson();
    QJsonArray unknownMapping;
    for (const QJsonObject &one : ids.unknown) unknownMapping.append(one);
    result.data.insert(QStringLiteral("unknownMapping"), unknownMapping);
    result.data.insert(QStringLiteral("gameVersion"), request.gameVersion);
    result.data.insert(QStringLiteral("loader"), request.loader);
    result.data.insert(QStringLiteral("candidateCount"), candidates.size());
    result.data.insert(QStringLiteral("scannedFiles"), scan.files.size());
    if (!solution.solved) {
        result.error.kind = Agent::ErrorKind::ToolError;
        result.error.message = result.summary;
        result.data.insert(QStringLiteral("errorCode"),
                           solution.exhausted ? QStringLiteral("timeout")
                                              : QStringLiteral("no_solution"));
    }
    if (m_sink) m_sink(run.pending.call, result);
}

void AgentModToolEngine::cancelPending() {
    m_pending.clear();
    const bool wasActive = m_active;
    const Agent::ToolCall call = m_run.pending.call;
    const bool wasBisect = m_bisect != nullptr;
    m_active = false;
    ++m_generation;
    if (wasBisect) {
        if (m_launchHost != nullptr) m_launchHost->cancelTestLaunch();
        restoreBisectBaseline();
        if (!m_bisectState.stagingDir.isEmpty()) {
            QDir(m_bisectState.stagingDir).removeRecursively();
        }
        m_bisect.reset();
        m_bisectState = BisectState{};
    }
    if (wasActive && m_sink && !call.name.isEmpty()) {
        cleanupStaging(m_run.stagingDir);
        m_sink(call, errorResult(Agent::ErrorKind::Cancelled, QCoreApplication::translate("AgentModToolEngine", "这次模组任务已取消。")));
    }
}
