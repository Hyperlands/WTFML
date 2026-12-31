/**
 * @file AgentModToolEngineScan.cpp
 * @brief `AgentModToolEngine` 的扫描、兼容分析、依赖图与问题分页（见 .hpp）。
 *
 * 这一份是纯读盘那一路：`scanMods()` 只解析本地声明，平台查询由 `AgentModHost` 异步回来；
 * `mods.dependencyGraph` / `mods.listIssues` 的 `invoke()` 分支也在这里，避免主文件被
 * 两段大分支撑过 800 行。
 */

#include "AgentModToolEngine.hpp"
#include "AgentArtifactStore.hpp"

#include "AgentApprovalPolicy.hpp"
#include "AgentDiagnosticProjection.hpp"
#include "AgentModGraph.hpp"
#include "AgentModToolEngineInternals.hpp"
#include "AgentPaths.hpp"
#include "AgentSessionLog.hpp"

#include "../operations/ModDeclarations.hpp"
#include "../util/ZipUtil.hpp"

#include <QCoreApplication>
#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QSet>
#include <QtConcurrent/QtConcurrentRun>

#include <utility>

using namespace AgentModToolEngineInternals;

namespace {

constexpr qint64 kMaxHashBytes = 512ll * 1024 * 1024;  ///< 单文件哈希上限（S5.4：512 MB）
constexpr int kIssuePageSize = 20;        ///< `issues` 一页多少条（分析结果与 `mods.listIssues` 同）

bool safeCacheSessionId(const QString &sessionId) {
    if (sessionId.isEmpty() || sessionId.size() > 64) return false;
    for (const QChar ch : sessionId) {
        if (!ch.isLetterOrNumber() && ch != QLatin1Char('-') && ch != QLatin1Char('_')) {
            return false;
        }
    }
    return true;
}

QString nestedCachePath(const QString &sessionId, const QString &sha1) {
    if (!safeCacheSessionId(sessionId) || sha1.isEmpty()) return QString();
    return AgentPaths::cacheDir(sessionId) + QStringLiteral("/nested/") + sha1 +
           QStringLiteral(".json");
}

/// 缓存格式版本。4 = 在嵌套 JAR 的 id/provides/版本号之外，补充 game/depends/breaks 声明。
constexpr int kNestedCacheSchema = 4;

/// 一个外层 JAR 的嵌套 id 缓存（空 = 没有 / 版本不对）。
struct NestedCacheEntry {
    QStringList ids;
    QStringList provided;
    QHash<QString, QString> versions;
    QList<ModDeclarations::EmbeddedMod> declarations;
};

NestedCacheEntry readNestedCache(const QString &sessionId, const QString &sha1) {
    const QString path = nestedCachePath(sessionId, sha1);
    if (path.isEmpty()) return {};
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return {};
    const QJsonObject object = QJsonDocument::fromJson(file.readAll()).object();
    if (object.value(QStringLiteral("schema")).toInt(0) != kNestedCacheSchema) return {};
    NestedCacheEntry entry;
    for (const QJsonValue &value : object.value(QStringLiteral("ids")).toArray()) {
        const QString id = value.toString().trimmed();
        if (!id.isEmpty()) entry.ids.append(id);
    }
    for (const QJsonValue &value : object.value(QStringLiteral("provided")).toArray()) {
        const QString id = value.toString().trimmed();
        if (!id.isEmpty()) entry.provided.append(id);
    }
    const QJsonObject versions = object.value(QStringLiteral("versions")).toObject();
    for (auto it = versions.constBegin(); it != versions.constEnd(); ++it) {
        const QString version = it.value().toString().trimmed();
        if (!version.isEmpty()) entry.versions.insert(it.key().toLower(), version);
    }
    for (const QJsonValue &value : object.value(QStringLiteral("declarations")).toArray()) {
        const QJsonObject declObj = value.toObject();
        ModDeclarations::EmbeddedMod decl;
        decl.id = declObj.value(QStringLiteral("id")).toString().trimmed();
        if (decl.id.isEmpty()) continue;
        decl.version = declObj.value(QStringLiteral("version")).toString().trimmed();
        decl.game = declObj.value(QStringLiteral("game"));
        const QJsonObject depObj = declObj.value(QStringLiteral("depends")).toObject();
        for (auto it = depObj.constBegin(); it != depObj.constEnd(); ++it) {
            decl.requiredDependencies.append({it.key(), it.value().toString()});
        }
        const QJsonObject brkObj = declObj.value(QStringLiteral("breaks")).toObject();
        for (auto it = brkObj.constBegin(); it != brkObj.constEnd(); ++it) {
            decl.breaks.insert(it.key().toLower(), it.value().toString());
        }
        entry.declarations.append(decl);
    }
    return entry;
}

void writeNestedCache(const QString &sessionId, const QString &sha1,
                      const NestedCacheEntry &entry) {
    const QString path = nestedCachePath(sessionId, sha1);
    if (path.isEmpty()) return;
    QDir().mkpath(AgentPaths::cacheDir(sessionId) + QStringLiteral("/nested"));
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly)) return;
    QJsonObject versions;
    for (auto it = entry.versions.constBegin(); it != entry.versions.constEnd(); ++it) {
        versions.insert(it.key(), it.value());
    }
    QJsonArray declarations;
    for (const ModDeclarations::EmbeddedMod &decl : entry.declarations) {
        QJsonObject depObj;
        for (const ModDeclarations::RequiredDependency &dep : decl.requiredDependencies) {
            depObj.insert(dep.id, dep.range);
        }
        QJsonObject brkObj;
        for (auto it = decl.breaks.constBegin(); it != decl.breaks.constEnd(); ++it) {
            brkObj.insert(it.key(), it.value());
        }
        QJsonObject declObj{{QStringLiteral("id"), decl.id},
                            {QStringLiteral("version"), decl.version},
                            {QStringLiteral("depends"), depObj},
                            {QStringLiteral("breaks"), brkObj}};
        if (!decl.game.isNull() && !decl.game.isUndefined()) {
            declObj.insert(QStringLiteral("game"), decl.game);
        }
        declarations.append(declObj);
    }
    QJsonObject object{{QStringLiteral("schema"), kNestedCacheSchema},
                       {QStringLiteral("ids"), QJsonArray::fromStringList(entry.ids)},
                       {QStringLiteral("provided"), QJsonArray::fromStringList(entry.provided)},
                       {QStringLiteral("versions"), versions},
                       {QStringLiteral("declarations"), declarations}};
    file.write(QJsonDocument(object).toJson(QJsonDocument::Compact));
    file.commit();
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

QJsonObject countsJson(const QJsonArray &issues) {
    QJsonObject counts{{QStringLiteral("problem"), 0},
                       {QStringLiteral("warning"), 0},
                       {QStringLiteral("info"), 0}};
    for (const QJsonValue &issue : issues) {
        const QString severity = issue.toObject().value(QStringLiteral("severity")).toString();
        counts.insert(severity, counts.value(severity).toInt() + 1);
    }
    return counts;
}

QString compactJsonValue(const QJsonValue &value) {
    if (value.isObject()) {
        return QString::fromUtf8(QJsonDocument(value.toObject()).toJson(QJsonDocument::Compact));
    }
    if (value.isArray()) {
        return QString::fromUtf8(QJsonDocument(value.toArray()).toJson(QJsonDocument::Compact));
    }
    const QString wrapped =
        QString::fromUtf8(QJsonDocument(QJsonArray{value}).toJson(QJsonDocument::Compact));
    return wrapped.size() >= 2 ? wrapped.mid(1, wrapped.size() - 2) : QStringLiteral("null");
}

/// 逐项成行的标准 JSON 数组：兼容 `QJsonDocument::fromJson(...).array()`，也便于 `artifact.search` 按行检索。
QString formatJsonArrayPerLine(const QJsonArray &array) {
    if (array.isEmpty()) return QStringLiteral("[]");
    QStringList lines;
    lines.reserve(array.size() + 2);
    lines.append(QStringLiteral("["));
    for (int i = 0; i < array.size(); ++i) {
        QString row = compactJsonValue(array.at(i));
        if (i + 1 < array.size()) row += QLatin1Char(',');
        lines.append(row);
    }
    lines.append(QStringLiteral("]"));
    return lines.join(QLatin1Char('\n'));
}

/// 依赖图 artifact：标量键每键一行，数组键（nodes/edges/missing）逐项成行，兼容标准 JSON 解析。
QString formatGraphArtifactJson(const QJsonObject &object) {
    const QStringList keys = object.keys();
    if (keys.isEmpty()) return QStringLiteral("{}");
    QStringList lines;
    lines.append(QStringLiteral("{"));
    for (int i = 0; i < keys.size(); ++i) {
        const QString &key = keys.at(i);
        const QJsonValue value = object.value(key);
        const QString keyJson = compactJsonValue(QJsonValue(key));
        const QString comma = (i + 1 < keys.size()) ? QStringLiteral(",") : QString();
        if (value.isArray()) {
            const QJsonArray array = value.toArray();
            if (array.isEmpty()) {
                lines.append(keyJson + QStringLiteral(": []") + comma);
                continue;
            }
            lines.append(keyJson + QStringLiteral(": ["));
            for (int j = 0; j < array.size(); ++j) {
                QString itemJson = compactJsonValue(array.at(j));
                if (j + 1 < array.size()) itemJson += QLatin1Char(',');
                lines.append(itemJson);
            }
            lines.append(QStringLiteral("]") + comma);
        } else {
            lines.append(keyJson + QStringLiteral(": ") + compactJsonValue(value) + comma);
        }
    }
    lines.append(QStringLiteral("}"));
    return lines.join(QLatin1Char('\n'));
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

bool AgentModToolEngine::loadWorkspaceModEntries(const QString &workspaceId,
                                                 const AgentToolContext &context,
                                                 QList<AgentHostModEntry> *entries,
                                                 QString *modsDirOut,
                                                 AgentToolResult *errorOut) const {
    if (entries != nullptr) entries->clear();
    if (modsDirOut != nullptr) modsDirOut->clear();
    const auto fail = [errorOut](const AgentToolResult &result) {
        if (errorOut != nullptr) *errorOut = result;
        return false;
    };
    const auto withHint = [](AgentToolResult result) {
        const QJsonObject hint = AgentWorkspaceStore::registrationRecoveryHint();
        for (auto it = hint.begin(); it != hint.end(); ++it) result.data.insert(it.key(), it.value());
        return result;
    };
    AgentWorkspaceStore workspaces;
    AgentWorkspaceRecord workspace;
    QString problem;
    if (!workspaces.load(workspaceId, &workspace, &problem)) {
        return fail(withHint(errorResult(
            Agent::ErrorKind::ToolError,
            problem.isEmpty() ? QCoreApplication::translate("AgentModToolEngine", "找不到该工作区。")
                              : problem,
            QStringLiteral("not_found"))));
    }
    if (workspace.sourceInstanceId != context.instanceId) {
        return fail(errorResult(
            Agent::ErrorKind::ToolError,
            QCoreApplication::translate("AgentModToolEngine", "工作区不属于当前锁定的实例。"),
            QStringLiteral("transaction_conflict")));
    }
    const QString root = QDir(workspaces.workspacesRoot()).absolutePath();
    if (!QDir::cleanPath(workspace.rootPath).startsWith(root + QLatin1Char('/'))) {
        return fail(withHint(errorResult(
            Agent::ErrorKind::ToolError,
            QCoreApplication::translate("AgentModToolEngine", "工作区路径不在登记目录下，拒绝读取。"),
            QStringLiteral("permission_denied"))));
    }
    const QString modsDir = workspaceModsDir(workspace);
    if (modsDirOut != nullptr) *modsDirOut = modsDir;
    const QFileInfoList infoList =
        QDir(modsDir).entryInfoList(QDir::Files | QDir::NoDotAndDotDot, QDir::Name);
    for (const QFileInfo &info : infoList) {
        const QString name = info.fileName();
        const bool enabled = name.endsWith(QStringLiteral(".jar"), Qt::CaseInsensitive);
        const bool disabled = name.endsWith(QStringLiteral(".jar.disabled"), Qt::CaseInsensitive);
        if (!enabled && !disabled) continue;
        AgentHostModEntry entry;
        entry.fileName = name;
        entry.enabled = enabled;
        entry.bytes = info.size();
        entry.path = info.absoluteFilePath();
        if (entries != nullptr) entries->append(entry);
    }
    return true;
}

AgentToolResult AgentModToolEngine::handleDependencyGraph(const Agent::ToolCall &call,
                                                          const AgentToolContext &context) {
    // 清单与目标环境未变时复用依赖图，按 roots / depth 取子图。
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
    const QString workspaceId =
        call.arguments.value(QStringLiteral("workspaceId")).toString().trimmed();
    QString problem;
    AgentDiagnosticProjection::InstanceFacts facts;
    if (!m_launcherHost->instanceFacts(context.instanceId, &facts, &problem)) {
        return errorResult(Agent::ErrorKind::ToolError, problem,
                           QStringLiteral("missing_required_context"));
    }
    QList<AgentHostModEntry> entries;
    QString modsDir;
    if (!workspaceId.isEmpty()) {
        AgentToolResult wsError;
        if (!loadWorkspaceModEntries(workspaceId, context, &entries, &modsDir, &wsError)) {
            return wsError;
        }
    } else if (!m_launcherHost->mods(context.instanceId, &entries, &problem)) {
        return errorResult(Agent::ErrorKind::ToolError, problem,
                           QStringLiteral("missing_required_context"));
    }
    AgentModCompat::Target target;
    target.gameVersion = facts.minecraftVersion;
    target.loader = ModDeclarations::loaderKey(ModDeclarations::loaderFromKey(facts.loaderName));
    target.loaderVersion = facts.loaderVersion;
    target.javaMajor = facts.usedJavaMajor;
    const QString cacheKey = QString::fromUtf8(QJsonDocument(QJsonArray{
        context.instanceId, workspaceId, listingFingerprint(entries), target.gameVersion,
        target.loader, target.loaderVersion, target.javaMajor}).toJson(QJsonDocument::Compact));
    if (m_graphCacheKey != cacheKey) {
        if (workspaceId.isEmpty()) {
            QString modsProblem;
            m_launcherHost->modsDirectory(context.instanceId, &modsDir, &modsProblem);
        }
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
        const LocalScan scan =
            scanMods(modsDir, modFiles, target, 15000, /*expandNested=*/true, context.sessionId);
        m_graph = AgentModGraph::build(scan.files, target);
        m_graphTruncated = scan.truncated;
        if (!scan.truncated) m_graphCacheKey = cacheKey;
        else m_graphCacheKey.clear();
    }
    const AgentModGraph::Graph &graph = m_graph;
    // 指纹绑清单：模型拿旧 graphRef 来问时直接说"图作废"，不拿旧图制定方案。
    if (!wantedRef.isEmpty() && wantedRef != AgentModGraph::refFor(graph.hash)) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate(
                               "AgentModToolEngine",
                               "该依赖图已过期（模组清单已变化，当前 graphRef 为 %1）。"
                               "请使用新返回的依赖图。")
                               .arg(AgentModGraph::refFor(graph.hash)),
                           QStringLiteral("invalid_arguments"));
    }
    const QString requestedDetail =
        call.arguments.value(QStringLiteral("detail")).toString().trimmed().toLower();
    const QString detail = requestedDetail.isEmpty() ? QStringLiteral("summary") : requestedDetail;
    if (detail != QStringLiteral("summary") && detail != QStringLiteral("full")) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentModToolEngine",
                                                       "detail 只收 summary 或 full。"),
                           QStringLiteral("invalid_arguments"));
    }
    const QJsonObject fullSlice = graph.subgraph(roots, depth);
    const QJsonArray fullNodes = fullSlice.value(QStringLiteral("nodes")).toArray();
    const QJsonArray fullEdges = fullSlice.value(QStringLiteral("edges")).toArray();
    constexpr int kGraphInlineLimit = 12000;
    QString artifactId;
    const auto storeFullArtifact = [&](const QJsonObject &fullData) -> QString {
        if (m_artifacts == nullptr) return QString();
        const QByteArray compact = QJsonDocument(fullData).toJson(QJsonDocument::Compact);
        if (compact.size() <= kGraphInlineLimit) return QString();
        const QString json = formatGraphArtifactJson(fullData);
        QString id;
        if (m_artifacts->putModelReadable(context.sessionId, json, &id)) return id;
        return QString();
    };
    QJsonObject data;
    QString summary;
    if (detail == QStringLiteral("full")) {
        data = fullSlice;
        data.insert(QStringLiteral("detail"), QStringLiteral("full"));
        const QString storedId = storeFullArtifact(fullSlice);
        if (!storedId.isEmpty()) {
            data = QJsonObject{
                {QStringLiteral("graphRef"), fullSlice.value(QStringLiteral("graphRef"))},
                {QStringLiteral("graphHash"), fullSlice.value(QStringLiteral("graphHash"))},
                {QStringLiteral("nodeCount"), graph.nodes.size()},
                {QStringLiteral("edgeCount"), graph.edges.size()},
                {QStringLiteral("subgraphNodeCount"), fullNodes.size()},
                {QStringLiteral("subgraphEdgeCount"), fullEdges.size()},
                {QStringLiteral("detail"), QStringLiteral("full")},
                {QStringLiteral("artifactId"), storedId},
                {QStringLiteral("fullArtifactId"), storedId},
                {QStringLiteral("note"),
                 QCoreApplication::translate(
                     "AgentModToolEngine",
                     "完整依赖图超过内联上限，已写入 artifact；用 artifact.read 按 offset/length 读取。")}};
        }
        summary = QCoreApplication::translate(
                      "AgentModToolEngine", "依赖图：%1 个模组、%2 条边（完整）")
                      .arg(graph.nodes.size())
                      .arg(graph.edges.size());
    } else {
        QJsonArray unsatisfied;
        bool constraintsTruncated = false;
        bool missingTruncated = false;
        for (const QJsonValue &value : fullEdges) {
            const QJsonObject edge = value.toObject();
            if (edge.value(QStringLiteral("satisfied")).toString() != QStringLiteral("no")) {
                continue;
            }
            if (unsatisfied.size() >= 20) {
                constraintsTruncated = true;
                break;
            }
            QJsonObject row{{QStringLiteral("from"), edge.value(QStringLiteral("from"))},
                            {QStringLiteral("to"), edge.value(QStringLiteral("to"))},
                            {QStringLiteral("relation"), edge.value(QStringLiteral("relation"))},
                            {QStringLiteral("satisfied"), QStringLiteral("no")}};
            if (edge.contains(QStringLiteral("versionRange"))) {
                row.insert(QStringLiteral("versionRange"), edge.value(QStringLiteral("versionRange")));
            }
            if (edge.contains(QStringLiteral("source"))) {
                row.insert(QStringLiteral("source"), edge.value(QStringLiteral("source")));
            }
            unsatisfied.append(row);
        }
        QJsonArray missing;
        for (const QJsonValue &value : fullSlice.value(QStringLiteral("missing")).toArray()) {
            if (missing.size() >= 20) {
                missingTruncated = true;
                break;
            }
            missing.append(value);
        }
        data = QJsonObject{
            {QStringLiteral("graphRef"), fullSlice.value(QStringLiteral("graphRef"))},
            {QStringLiteral("graphHash"), fullSlice.value(QStringLiteral("graphHash"))},
            {QStringLiteral("detail"), QStringLiteral("summary")},
            {QStringLiteral("nodeCount"), graph.nodes.size()},
            {QStringLiteral("edgeCount"), graph.edges.size()},
            {QStringLiteral("nodes"), graph.nodes.size()},
            {QStringLiteral("edges"), graph.edges.size()},
            {QStringLiteral("subgraphNodes"), fullNodes.size()},
            {QStringLiteral("subgraphEdges"), fullEdges.size()},
            {QStringLiteral("unsatisfiedConstraints"), unsatisfied},
            {QStringLiteral("constraintsTruncated"), constraintsTruncated},
            {QStringLiteral("missing"), missing},
            {QStringLiteral("missingTruncated"), missingTruncated}};
        if (!roots.isEmpty()) {
            data.insert(QStringLiteral("subgraphRoots"), QJsonArray::fromStringList(roots));
            data.insert(QStringLiteral("subgraphDepth"), depth);
        }
        const QString storedId = storeFullArtifact(fullSlice);
        if (!storedId.isEmpty()) {
            data.insert(QStringLiteral("fullArtifactId"), storedId);
            data.insert(QStringLiteral("artifactId"), storedId);
        }
        summary = QCoreApplication::translate(
                      "AgentModToolEngine",
                      "依赖图：%1 个模组、%2 条边%3；%4 项不满足约束")
                      .arg(graph.nodes.size())
                      .arg(graph.edges.size())
                      .arg(roots.isEmpty()
                               ? QString()
                               : QCoreApplication::translate("AgentModToolEngine",
                                                             "（子图 %1 个节点）")
                                     .arg(fullNodes.size()))
                      .arg(unsatisfied.size());
    }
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
    data.insert(QStringLiteral("truncated"), m_graphTruncated);
    if (!workspaceId.isEmpty()) data.insert(QStringLiteral("workspaceId"), workspaceId);
    return deliverRead(context, call, AgentEgressPolicy::Kind::InstanceMetadata,
                       QCoreApplication::translate("AgentModToolEngine", "模组依赖图"), summary,
                       summary, std::move(data));
}

AgentToolResult AgentModToolEngine::deliverRead(const AgentToolContext &context,
                                                const Agent::ToolCall &call,
                                                AgentEgressPolicy::Kind kind,
                                                const QString &displayName, const QString &summary,
                                                const QString &preview, QJsonObject data) {
    AgentEgressPolicy::Request request;
    request.kind = kind;
    request.content = QString::fromUtf8(QJsonDocument(data).toJson(QJsonDocument::Compact));
    request.strictMode = context.strictEgress;
    // 自动审批 / 完全访问档：已脱敏的只读结果不再逐次确认（严格模式仍逐次）。
    request.autoApproveReads = context.permissionMode != AgentPermissionMode::Ask;
    const AgentEgressPolicy::Result egress = AgentEgressPolicy::evaluate(request);
    AgentApprovalPolicy::Context policyContext;
    policyContext.sessionId = context.sessionId;
    policyContext.instanceId = context.instanceId;
    policyContext.strictEgress = context.strictEgress;
    policyContext.permissionMode = context.permissionMode;
    policyContext.hasEgressDecision = true;
    policyContext.egressDecision = egress.decision;
    policyContext.egressReason = egress.reason;
    const AgentApprovalPolicy::Verdict verdict =
        AgentApprovalPolicy::decide(call, policyContext);
    if (verdict.action == AgentApprovalPolicy::Action::Block) {
        return errorResult(verdict.blockKind == AgentApprovalPolicy::BlockKind::Egress
                               ? Agent::ErrorKind::EgressBlocked
                               : Agent::ErrorKind::ToolError,
                           verdict.reason,
                           verdict.blockKind == AgentApprovalPolicy::BlockKind::Egress
                               ? QStringLiteral("permission_denied")
                               : QStringLiteral("unsupported_operation"));
    }
    const QJsonObject egressObject{
        {QStringLiteral("kind"), AgentEgressPolicy::kindKey(kind)},
        {QStringLiteral("decision"), AgentEgressPolicy::decisionKey(egress.decision)},
        {QStringLiteral("reason"), egress.reason},
        {QStringLiteral("redactionHits"), egress.redactionHits}};
    if (verdict.action == AgentApprovalPolicy::Action::AskUser) {
        Pending pending;
        pending.job = Job::ReadDeliver;
        pending.call = call;
        pending.context = context;
        pending.egress = egressObject;
        pending.readData = std::move(data);
        pending.readSummary = summary;
        AgentToolResult asked = approvalRequired(
            pending, displayName, summary, preview,
            QCoreApplication::translate("AgentModToolEngine", "不提供本会话放行，每次均需重新确认。"),
            egressObject);
        AgentApprovalPolicy::annotateApprovalReason(verdict, &asked);
        return asked;
    }
    AgentToolResult out;
    out.status = AgentToolResult::Status::Ok;
    out.summary = summary;
    out.data = std::move(data);
    out.data.insert(QStringLiteral("egress"), egressObject);
    out.data.insert(QStringLiteral("autoReadNotice"),
                    egress.decision == AgentEgressPolicy::Decision::Auto && egress.needsNotice);
    return out;
}

AgentToolResult AgentModToolEngine::handleListIssues(const Agent::ToolCall &call,
                                                     const AgentToolContext &context) {
    QString problem;
    // 分页取分析时缓存的那份问题列表：不读盘内容、不联网。
    // 先认 graphRef（绑依赖图指纹），再按同一口径现算顶层清单指纹：分析之后模组
    // 增删或启停变了，光比 graphRef 发现不了（拿旧 graphRef 仍能翻到旧问题）。
    const QString wantedRef =
        call.arguments.value(QStringLiteral("graphRef")).toString().trimmed();
    const int offset = qMax(0, call.arguments.value(QStringLiteral("offset")).toInt(0));
    const int limit = qBound(1, call.arguments.value(QStringLiteral("limit")).toInt(kIssuePageSize),
                             kIssuePageLimitMax);
    const auto stale = [this] {
        // 缓存没了或对不上：补上上下文（重新分析）才可能成功，不是参数写错。
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate(
                               "AgentModToolEngine",
                               "问题列表已过期或不存在，请重新运行 mods.analyzeCompatibility。"),
                           QStringLiteral("missing_required_context"));
    };
    if (m_issuesRef.isEmpty() || wantedRef != m_issuesRef) {
        // 没有缓存（还没分析过）或 graphRef 对不上：只能重新分析，这里不猜。
        return stale();
    }
    // 只列目录（`AgentLauncherHost::mods` 走 entryInfoList，工作区则直列工作区 mods/），不解析 jar。
    QList<AgentHostModEntry> entries;
    if (!m_issuesWorkspaceId.isEmpty()) {
        QString modsDir;
        AgentToolResult wsError;
        if (!loadWorkspaceModEntries(m_issuesWorkspaceId, context, &entries, &modsDir, &wsError)) {
            return stale();
        }
    } else if (!m_launcherHost->mods(context.instanceId, &entries, &problem)) {
        return problem.isEmpty()
                   ? stale()
                   : errorResult(Agent::ErrorKind::ToolError, problem,
                                 QStringLiteral("missing_required_context"));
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
    QString summary =
        QCoreApplication::translate("AgentModToolEngine", "兼容性问题：本页 %1 条，共 %2 条")
            .arg(page.size())
            .arg(m_issues.size());
    if (offset > 0 && page.size() < limit) {
        summary += QCoreApplication::translate(
            "AgentModToolEngine", "。如需从最严重的问题开始查看，请省略 offset 或设为 0。");
    }
    QJsonObject data{{QStringLiteral("issues"), page},
                     {QStringLiteral("issueTotal"), m_issues.size()},
                     {QStringLiteral("nextOffset"),
                      nextOffset < m_issues.size() ? QJsonValue(nextOffset)
                                                   : QJsonValue(QJsonValue::Null)},
                     {QStringLiteral("graphRef"), m_issuesRef}};
    return deliverRead(context, call, AgentEgressPolicy::Kind::InstanceMetadata,
                       QCoreApplication::translate("AgentModToolEngine", "模组兼容性问题"), summary,
                       summary, std::move(data));
}

/// 只在"真有依赖解不开"时读嵌套 JAR，并按外层 SHA-1 缓存。声明里没有 `jars` 的模组
/// 一个进程都不会起；真要读时整批只起**一个**进程（`ZipUtil::readNestedModIdsBatch`，
/// 嵌套条目全在内存里开），所以 `fabric-api` 那种 50+ 子模块的包也能一次读完。
void AgentModToolEngine::expandNestedIfNeeded(LocalScan *scan,
                                              const AgentModCompat::Target &target,
                                              bool forceExpand,
                                              const QString &sessionId) {
    Q_UNUSED(target);
    if (scan == nullptr || scan->files.isEmpty()) return;
    // 第一遍（不解包）的结论：只跑依赖解析那一段太绕，这里用"声明的 required 里有没有
    // 谁都提供不了的"来判。没有缺口就什么都不做（调用方显式要求按嵌套 id 反查时除外）。
    if (!forceExpand) {
        QSet<QString> provided;
        QSet<QString> required;
        bool hasWrapperCandidate = false;
        for (const AgentModCompat::InstalledFile &file : std::as_const(scan->files)) {
            if (!file.enabled) continue;
            const QString own = file.declaration.modId.toLower();
            if (!own.isEmpty()) provided.insert(own);
            for (const QString &id : file.declaration.providedIds) provided.insert(id.toLower());
            for (const QString &id : file.declaration.requiredModIds) required.insert(id.toLower());
            if (!ModDeclarations::nestedJarEntries(file.declaration).isEmpty()) {
                bool hasOuterGame = false;
                for (const ModDeclarations::Declaration &decl : file.declaration.declarations) {
                    if (!decl.game.isNull() && !decl.game.isUndefined()) {
                        hasOuterGame = true;
                        break;
                    }
                }
                if (!hasOuterGame && file.declaration.requiredModIds.isEmpty()) {
                    hasWrapperCandidate = true;
                }
            }
        }
        QSet<QString> missing;
        for (const QString &id : std::as_const(required)) {
            if (!provided.contains(id)) missing.insert(id);
        }
        if (missing.isEmpty() && !hasWrapperCandidate) return;
    }

    // 有缺口或存在包装器候选才动手，而且只动"声明了 jars 的模组"：缓存命中的直接用，没命中的凑成一批。
    struct Job {
        int index = 0;
        QString path;
        QString sha1;
    };
    QList<Job> jobs;
    QHash<QString, NestedCacheEntry> cached;
    for (int index = 0; index < scan->files.size(); ++index) {
        const AgentModCompat::InstalledFile &file = scan->files.at(index);
        if (file.path.isEmpty()) continue;
        if (ModDeclarations::nestedJarEntries(file.declaration).isEmpty()) continue;
        const QString sha1 = file.sha1.isEmpty() ? QString() : file.sha1.toLower();
        NestedCacheEntry entry = readNestedCache(sessionId, sha1);
        if (!entry.ids.isEmpty() || !entry.provided.isEmpty() || !entry.declarations.isEmpty()) {
            cached.insert(file.path, entry);
            continue;
        }
        jobs.append({index, file.path, sha1});
    }
    QHash<QString, ZipUtil::NestedModIds> batch;
    if (!jobs.isEmpty()) {
        QStringList paths;
        for (const Job &job : std::as_const(jobs)) paths.append(job.path);
        QString problem;
        batch = ZipUtil::readNestedModIdsBatch(paths, 128, 4ll * 1024 * 1024, &problem);
    }
    bool expanded = false;
    const auto apply = [&](AgentModCompat::InstalledFile *file, const NestedCacheEntry &entry) {
        for (const QString &id : entry.ids) {
            if (!file->declaration.embeddedIds.contains(id)) file->declaration.embeddedIds.append(id);
            if (!file->declaration.providedIds.contains(id)) file->declaration.providedIds.append(id);
        }
        for (const QString &id : entry.provided) {
            if (!file->declaration.providedIds.contains(id)) file->declaration.providedIds.append(id);
        }
        for (auto it = entry.versions.constBegin(); it != entry.versions.constEnd(); ++it) {
            if (!it.value().isEmpty() && !file->declaration.providedVersions.contains(it.key().toLower())) {
                file->declaration.providedVersions.insert(it.key().toLower(), it.value());
            }
        }
        for (const ModDeclarations::EmbeddedMod &decl : entry.declarations) {
            bool exists = false;
            for (const ModDeclarations::EmbeddedMod &cur : std::as_const(file->declaration.embeddedMods)) {
                if (cur.id.compare(decl.id, Qt::CaseInsensitive) == 0) {
                    exists = true;
                    break;
                }
            }
            if (!exists) file->declaration.embeddedMods.append(decl);
        }
        if (!entry.ids.isEmpty() || !entry.provided.isEmpty() || !entry.declarations.isEmpty()) {
            expanded = true;
        }
    };
    for (const Job &job : std::as_const(jobs)) {
        const ZipUtil::NestedModIds found = batch.value(job.path);
        NestedCacheEntry entry;
        entry.ids = found.ids;
        entry.provided = found.providedIds;
        for (auto it = found.versions.constBegin(); it != found.versions.constEnd(); ++it) {
            if (!it.value().isEmpty()) entry.versions.insert(it.key().toLower(), it.value());
        }
        for (const ZipUtil::NestedModDeclaration &src : found.declarations) {
            ModDeclarations::EmbeddedMod dst;
            dst.id = src.id;
            dst.version = src.version;
            dst.game = src.game;
            for (auto it = src.depends.constBegin(); it != src.depends.constEnd(); ++it) {
                dst.requiredDependencies.append({it.key(), it.value()});
            }
            dst.breaks = src.breaks;
            entry.declarations.append(dst);
        }
        if (!entry.ids.isEmpty() || !entry.provided.isEmpty() || !entry.declarations.isEmpty()) {
            writeNestedCache(sessionId, job.sha1, entry);
        }
        apply(&scan->files[job.index], entry);
    }
    for (auto it = cached.constBegin(); it != cached.constEnd(); ++it) {
        for (AgentModCompat::InstalledFile &file : scan->files) {
            if (file.path == it.key()) apply(&file, it.value());
        }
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
                                                          bool expandNested,
                                                          const QString &sessionId) {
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
            file.readProblem = QCoreApplication::translate("AgentModToolEngine", "文件不存在或无法读取");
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
                    file.readProblem = QCoreApplication::translate("AgentModToolEngine", "无法计算 SHA-1（文件无法读取）");
                } else {
                    ++scan.hashed;
                }
            }
        }
        scan.files.append(file);
    }
    // 嵌套 JAR **不在这里解**：这段跑在 QtConcurrent 的工作线程里，而解包要起
    // PowerShell 进程（`ZipUtil` 走的是那条路）。只在"确实需要知道某个 id 谁提供"时
    // 才读，而且只在调用方**显式要求**时（`mods.dependencyGraph` / `mods.analyzeCompatibility` /
    // `mods.resolveProject` 那三条路），结果按外层 SHA-1 缓存。
    if (expandNested) expandNestedIfNeeded(&scan, target, false, sessionId);
    scan.analysis = AgentModCompat::analyzeLocal(scan.files, target);
    return scan;
}

QString AgentModToolEngine::listingFingerprint(const QList<AgentHostModEntry> &entries) {
    // 与 `mods.dependencyGraph` 构造 `modFiles` 的口径一致：`mods/` 下一层文件，受
    // `kMaxModFiles` 限制。只列目录，不读 jar。
    QList<AgentModCompat::InstalledFile> files;
    QJsonArray modifiedTimes;
    for (const AgentHostModEntry &entry : entries) {
        if (files.size() >= kMaxModFiles) break;
        AgentModCompat::InstalledFile file;
        file.fileName = entry.fileName;
        file.enabled = entry.enabled;
        file.bytes = entry.bytes;
        files.append(file);
        const QDateTime modified = QFileInfo(entry.path).lastModified();
        modifiedTimes.append(QJsonArray{entry.fileName,
                                       modified.isValid() ? modified.toMSecsSinceEpoch() : 0});
    }
    return AgentModGraph::fingerprint(files) + QLatin1Char(':') +
           QString::fromUtf8(QJsonDocument(modifiedTimes).toJson(QJsonDocument::Compact));
}

AgentToolResult AgentModToolEngine::startAnalyzeOrVerify(const Pending &pending) {
    if (m_active) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentModToolEngine", "已有一个模组任务在运行。"),
                           QStringLiteral("transaction_conflict"));
    }
    // 只读分析按 call.id 记账：同批里两个分析可以并发，写任务在跑时上面那道闸照旧拒。
    const Run run = beginReadRun(pending);
    if (pending.job == Job::Analyze) m_analysisClock.start();
    const Run captured = run;
    const QList<AgentHostModFile> mods = pending.mods;
    const QString modsDir = pending.modsDir;
    const AgentModCompat::Target target = pending.target;
    const QString sessionId = pending.context.sessionId;
    const QPointer<QObject> dispatcher = m_dispatcher;
    const auto alive = m_alive;
    (void)QtConcurrent::run([this, captured, mods, modsDir, target, sessionId, dispatcher, alive] {
        if (!alive->load()) return;  // 引擎已随关窗销毁
        // 嵌套 JAR 也读：真要读时整批只起一个进程（内存里开嵌套条目），按会话与外层 SHA-1 缓存，
        // 第二次命中缓存零开销。不读的话 `fabric-api` 那些子模块会被成片报成“缺前置”。
        const LocalScan scan =
            scanMods(modsDir, mods, target, 60000, /*expandNested=*/true, sessionId);
        if (!alive->load()) return;  // 扫描期间已关窗：不在后台线程碰 this
        postGuarded(dispatcher, alive, [this, captured, scan] {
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
        [this, run, scan, alive = m_alive](const QList<AgentModCompat::PlatformEntry> &entries,
                                           const QString &problem) {
            if (!alive->load()) return;  // 引擎已随关窗销毁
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
    int disabledCount = 0;
    for (const AgentModCompat::InstalledFile &file : scan.files) {
        if (!file.enabled) ++disabledCount;
        QJsonObject fileObj{{QStringLiteral("fileName"), file.fileName},
                            {QStringLiteral("enabled"), file.enabled},
                            {QStringLiteral("bytes"), double(file.bytes)},
                            {QStringLiteral("sha1"), file.sha1},
                            {QStringLiteral("modId"), file.declaration.modId},
                            {QStringLiteral("version"), file.declaration.version},
                            // 与 `version` 同值，换个名字摆明它是 JAR 里**声明**的版本：
                            // 文件名里的版本号经常是旧的（`sodium-fabric-0.9.1` 实为 0.9.4），
                            // 按文件名删改之前先看这一格。
                            {QStringLiteral("declaredVersion"), file.declaration.version}};
        if (!file.declaration.environment.isEmpty()) {
            fileObj.insert(QStringLiteral("environment"), file.declaration.environment);
        }
        files.append(fileObj);
    }
    QJsonObject platform{{QStringLiteral("queried"), run.pending.platform},
                         {QStringLiteral("complete"), platformComplete},
                         {QStringLiteral("entries"), int(entries.size())}};
    if (!platformProblem.isEmpty()) platform.insert(QStringLiteral("problem"), platformProblem);
    // 依赖图单独缓存：这里只放引用与指纹，边表走 mods.dependencyGraph 按需取。
    // 指纹绑这份清单（文件名 + 大小 + 启用状态），改了模组旧图就作废。
    const AgentModGraph::Graph graph = AgentModGraph::build(scan.files, run.pending.target);
    // #498：图本身也缓存下来（键与 `mods.dependencyGraph` 现算的那一个同口径）。不缓存的话，
    // 紧接着的 `mods.dependencyGraph` 必然未命中，在主线程同步重扫全部 JAR 并起 PowerShell 扫
    // 嵌套包（最长卡 15 秒）。扫描被截断时不记键：下一次照旧重扫。
    m_graph = graph;
    m_graphTruncated = scan.truncated;
    m_graphCacheKey = scan.truncated
                          ? QString()
                          : QString::fromUtf8(QJsonDocument(QJsonArray{
                                run.pending.context.instanceId, run.pending.workspaceId,
                                run.pending.listingHash, run.pending.target.gameVersion,
                                run.pending.target.loader, run.pending.target.loaderVersion,
                                run.pending.target.javaMajor})
                                                   .toJson(QJsonDocument::Compact));
    // 问题列表与图绑同一个指纹：`mods.listIssues` 拿旧 graphRef 来问时整份作废。
    // 另存一份分析开始时的顶层清单指纹：graphRef 对得上但模组增删/启停变了，也按过期处理。
    m_issues = allIssues;
    m_issuesRef = AgentModGraph::refFor(graph.hash);
    m_issuesListing = run.pending.listingHash;
    m_issuesInstanceId = run.pending.context.instanceId;
    m_issuesWorkspaceId = run.pending.workspaceId;
    QJsonObject data{{QStringLiteral("issues"), issues},
                           {QStringLiteral("issueTotal"), allIssues.size()},
                           {QStringLiteral("nextOffset"),
                            allIssues.size() > kIssuePageSize ? QJsonValue(kIssuePageSize)
                                                              : QJsonValue(QJsonValue::Null)},
                           {QStringLiteral("graphRef"), m_issuesRef},
                           {QStringLiteral("graphHash"), graph.hash},
                           {QStringLiteral("graphNodes"), graph.nodes.size()},
                           {QStringLiteral("graphEdges"), graph.edges.size()},
                           {QStringLiteral("counts"), countsJson(allIssues)},
                           {QStringLiteral("unknown"), analysis.unknownCount},
                           {QStringLiteral("scanned"), analysis.scanned},
                           {QStringLiteral("hashed"), scan.hashed},
                           {QStringLiteral("truncated"),
                            scan.truncated || analysis.truncated || run.pending.modsTruncated},
                           // 禁用文件不加载：单独报数，模型不必自己数 `enabled: false`。
                           {QStringLiteral("enabledCount"), int(files.size()) - disabledCount},
                           {QStringLiteral("disabledCount"), disabledCount},
                           {QStringLiteral("platform"), platform},
                           {QStringLiteral("target"),
                            QJsonObject{{QStringLiteral("gameVersion"), run.pending.target.gameVersion},
                                        {QStringLiteral("loader"), run.pending.target.loader},
                                        {QStringLiteral("loaderVersion"), run.pending.target.loaderVersion},
                                        {QStringLiteral("javaMajor"), run.pending.target.javaMajor}}}};
    if (!run.pending.workspaceId.isEmpty()) {
        data.insert(QStringLiteral("workspaceId"), run.pending.workspaceId);
    }
    if (!files.isEmpty()) {
        QString artifactId;
        const QString json = formatJsonArrayPerLine(files);
        if (m_artifacts != nullptr &&
            m_artifacts->putModelReadable(run.pending.context.sessionId, json, &artifactId)) {
            data.insert(QStringLiteral("filesArtifactId"), artifactId);
        } else {
            data.insert(QStringLiteral("filesArtifactUnavailable"), true);
        }
    }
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
            detail = QCoreApplication::translate("AgentModToolEngine", "JAR 中没有可识别的模组声明");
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
