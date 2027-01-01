/**
 * @file AgentModToolEngineVersion.cpp
 * @brief `mods.listVersions`、`mods.resolveProject` 与 `mods.resolveCompatibleSet`（见 .hpp）。
 *
 * 版本列表只回元数据、不回下载地址；按哈希认领项目号只在本地算 SHA-1 后交给平台；
 * 兼容集把平台候选与本地清单一起交给纯函数 `AgentModSolve`，这里只做异步编排和错误码。
 */

#include "AgentModToolEngine.hpp"

#include "AgentDiagnosticProjection.hpp"
#include "AgentModToolEngineInternals.hpp"
#include "AgentRedaction.hpp"

#include "../operations/ModDeclarations.hpp"
#include "../operations/ModVersionDeclaration.hpp"

#include <QCoreApplication>
#include <QDateTime>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QSet>
#include <QStringList>

#include <algorithm>

using namespace AgentModToolEngineInternals;

namespace {

/// `mods.listVersions` 的一行只留这几格游戏版本：平台记录里整张表常常有十几个。
constexpr int kVersionRowGameLimit = 3;

/// 平台那一条版本记录能到几 KB（文件清单、依赖清单都在里面）；给模型挑版本只要这几格。
/// 地址从来不进结果（`mods.installFix` 本地解析），这里连文件名与依赖一并省掉。
///
/// 六格**恒定存在**：平台记录里缺哪一格就给空串 / 空数组（`QJsonObject` 不保留 undefined 值，
/// 缺一格就会让「这行只有哪几格」变成随平台而变）。
QJsonObject versionRow(const QJsonObject &object, bool includeDependencies) {
    const QJsonArray allGames = object.value(QStringLiteral("gameVersions")).toArray();
    QJsonArray games;
    for (int i = 0; i < allGames.size() && i < kVersionRowGameLimit; ++i) {
        games.append(allGames.at(i));
    }
    QJsonArray loaders;
    for (const QJsonValue &loader : object.value(QStringLiteral("loaders")).toArray()) {
        loaders.append(loader);
    }
    const QJsonArray files = object.value(QStringLiteral("files")).toArray();
    QString sha1;
    QString fileName;
    for (const QJsonValue &value : files) {
        const QJsonObject file = value.toObject();
        if (!file.value(QStringLiteral("primary")).toBool()) continue;
        sha1 = file.value(QStringLiteral("sha1")).toString();
        fileName = file.value(QStringLiteral("fileName")).toString();
        break;
    }
    if (sha1.isEmpty() && !files.isEmpty()) {
        sha1 = files.first().toObject().value(QStringLiteral("sha1")).toString();
    }
    if (fileName.isEmpty() && !files.isEmpty()) {
        fileName = files.first().toObject().value(QStringLiteral("fileName")).toString();
    }
    // 宿主写的是 `publishedAt`；老夹具里也有直接写 `datePublished` 的，两个都认。
    QString published = object.value(QStringLiteral("datePublished")).toString();
    if (published.isEmpty()) published = object.value(QStringLiteral("publishedAt")).toString();
    QJsonObject row{{QStringLiteral("versionId"), object.value(QStringLiteral("versionId")).toString()},
                    {QStringLiteral("versionNumber"), object.value(QStringLiteral("versionNumber")).toString()},
                    {QStringLiteral("gameVersions"), games},
                    {QStringLiteral("loaders"), loaders},
                    {QStringLiteral("datePublished"), published},
                    {QStringLiteral("sha1"), sha1}};
    if (includeDependencies) {
        QJsonArray required;
        QJsonObject pinned;
        QSet<QString> seen;
        for (const QJsonValue &value : object.value(QStringLiteral("dependencies")).toArray()) {
            const QJsonObject dep = value.toObject();
            if (dep.value(QStringLiteral("dependencyType")).toString() != QLatin1String("required")) {
                continue;
            }
            const QString projectId = dep.value(QStringLiteral("projectId")).toString().trimmed();
            const QString versionId = dep.value(QStringLiteral("versionId")).toString().trimmed();
            if (!projectId.isEmpty() && !versionId.isEmpty()) {
                pinned.insert(projectId, versionId);
            }
            if (projectId.isEmpty() || seen.contains(projectId)) continue;
            seen.insert(projectId);
            required.append(projectId);
        }
        row.insert(QStringLiteral("fileName"), fileName);
        row.insert(QStringLiteral("requiredDependencies"), required);
        if (!pinned.isEmpty()) {
            row.insert(QStringLiteral("pinnedDependencies"), pinned);
        }
    }
    return row;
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

QJsonObject AgentModToolEngine::pageVersions(const QJsonArray &versions,
                                               const QString &versionType,
                                               const QString &gameVersion,
                                               const QString &loader, int limit,
                                               const QString &cursor, int *totalOut,
                                               bool includeDependencies) {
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
        page.append(versionRow(kept.at(i), includeDependencies));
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

AgentToolResult AgentModToolEngine::versionPage(const Pending &pending,
                                                const QJsonArray &versions) const {
    AgentToolResult out;
    out.status = AgentToolResult::Status::Ok;
    out.data = pageVersions(versions, pending.versionType, pending.target.gameVersion,
                            pending.target.loader, pending.limit, pending.cursor, nullptr,
                            pending.includeDependencies);
    out.data.insert(QStringLiteral("source"),
                    pending.source.isEmpty() ? QStringLiteral("modrinth") : pending.source);
    const int total = out.data.value(QStringLiteral("total")).toInt();
    out.summary = QCoreApplication::translate(
                      "AgentModToolEngine",
                      "可用版本 %1 个（本页 %2 条）；请选择一个 versionId 传给 mods.installFix。")
                      .arg(total)
                      .arg(out.data.value(QStringLiteral("count")).toInt());
    out.data.insert(QStringLiteral("evidence"), QJsonArray{QJsonObject{
        {QStringLiteral("id"), QStringLiteral("E1")},
        {QStringLiteral("kind"), QStringLiteral("network")},
        {QStringLiteral("source"), QStringLiteral("mods.listVersions")},
        {QStringLiteral("capturedAt"), QDateTime::currentDateTimeUtc().toString(Qt::ISODate)},
        {QStringLiteral("excerpt"), QStringLiteral("%1 version(s)").arg(total)}}});
    return out;
}

AgentToolResult AgentModToolEngine::startVersionList(const Pending &pending) {
    if (m_modHost == nullptr) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentModToolEngine", "模组平台未接入。"),
                           QStringLiteral("missing_required_context"));
    }
    if (m_active) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentModToolEngine",
                                                       "已有一个模组任务在运行。"),
                           QStringLiteral("transaction_conflict"));
    }
    const QString instanceId = pending.context.instanceId;
    AgentToolSink sink = m_sink;
    // 只读联网查询按 call.id 记账（`beginReadRun`）：同批里别的只读查询照样能起。
    // **回调里必须用模型发来的那个 call**（含它自己的 id），不能自己造一个。造 id 的后果是
    // 会话里 assistant 的 tool_calls 与 tool 消息的 tool_call_id 对不上，下一次请求直接被
    // 服务端拒绝："The following tool_call_ids did not have response messages: versions-<实例>"。
    const Run run = beginReadRun(pending);
    QString problem;
    const bool started = m_modHost->listModVersions(
        instanceId, pending.projectId,
        pending.source.isEmpty() ? QStringLiteral("modrinth") : pending.source, 100,
        [this, sink, run, alive = m_alive](const QJsonArray &versions, const QString &problem,
                                           int httpStatus) {
            if (!alive->load()) return;  // 引擎已随关窗销毁
            if (!runAlive(run)) return;  // 已取消/换代：丢弃迟到的结果
            endRun(run);
            AgentToolResult out;
            if (!problem.isEmpty() && versions.isEmpty()) {
                out.status = AgentToolResult::Status::Error;
                out.summary = problem;
                out.error.kind = Agent::ErrorKind::ToolError;
                out.error.message = problem;
                out.error.httpStatus = httpStatus;
                if (httpStatus == 404) {
                    const QString platform = run.pending.source == QStringLiteral("curseforge")
                                                 ? QStringLiteral("CurseForge")
                                                 : QStringLiteral("Modrinth");
                    out.summary = QCoreApplication::translate(
                        "AgentModToolEngine", "%1 找不到该项目，请核对 projectId，且勿使用 versionId。")
                                      .arg(platform);
                    out.error.message = out.summary;
                    out.data.insert(QStringLiteral("errorCode"), QStringLiteral("invalid_arguments"));
                } else {
                    // 其余（5xx、超时、连不上）按网络错：可重试，不封口。
                    out.error.retryable = true;
                    out.data.insert(QStringLiteral("errorCode"), QStringLiteral("network_error"));
                    out.data.insert(QStringLiteral("retryable"), true);
                }
            } else {
                if (problem.isEmpty() && !run.pending.versionCacheKey.isEmpty() &&
                    run.pending.context.sessionId == m_cacheSession) {
                    m_versions.insert(run.pending.versionCacheKey, new QJsonArray(versions));
                }
                out = versionPage(run.pending, versions);
                if (!problem.isEmpty()) out.summary = problem;
            }
            if (sink) sink(run.pending.call, out);
        },
        &problem, pending.target.gameVersion, pending.target.loader);
    if (!started) {
        endRun(run);
        // 宿主写明的原因（版本认不出、来源矛盾、缺项目号）比「无法开始」有用得多。
        return errorResult(Agent::ErrorKind::ToolError,
                           problem.isEmpty()
                               ? QCoreApplication::translate("AgentModToolEngine",
                                                             "无法开始查询版本列表。")
                               : problem,
                           QStringLiteral("missing_required_context"));
    }
    AgentToolResult result;
    result.status = AgentToolResult::Status::Pending;
    result.summary = QCoreApplication::translate("AgentModToolEngine", "正在查询版本列表…");
    return result;
}

AgentToolResult AgentModToolEngine::startProjectInfo(const Pending &pending) {
    if (m_modHost == nullptr) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentModToolEngine", "模组平台未接入。"),
                           QStringLiteral("missing_required_context"));
    }
    if (m_active) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentModToolEngine",
                                                       "已有一个模组任务在运行。"),
                           QStringLiteral("transaction_conflict"));
    }
    const Run run = beginReadRun(pending);
    AgentToolSink sink = m_sink;
    QString problem;
    const bool started = m_modHost->lookupModProjects(
        pending.context.instanceId,
        pending.source.isEmpty() ? QStringLiteral("modrinth") : pending.source,
        pending.projectIds,
        [this, sink, run, alive = m_alive](const QList<AgentModCompat::ProjectInfo> &projects,
                                           const QString &problem) {
            if (!alive->load()) return;  // 引擎已随关窗销毁
            if (!runAlive(run)) return;
            endRun(run);
            AgentToolResult out;
            if (projects.isEmpty() && !problem.isEmpty()) {
                out.status = AgentToolResult::Status::Error;
                out.summary = problem;
                out.error.kind = Agent::ErrorKind::ToolError;
                out.error.message = problem;
                out.error.retryable = true;
                out.data = QJsonObject{{QStringLiteral("errorCode"), QStringLiteral("network_error")},
                                       {QStringLiteral("retryable"), true}};
                if (sink) sink(run.pending.call, out);
                return;
            }
            QJsonArray rows;
            QJsonArray notFound;
            for (const AgentModCompat::ProjectInfo &info : projects) {
                if (!info.problem.isEmpty()) {
                    notFound.append(QJsonObject{{QStringLiteral("projectId"), info.projectId},
                                                {QStringLiteral("reason"), info.problem}});
                    continue;
                }
                QJsonObject row{
                    {QStringLiteral("projectId"), info.projectId},
                    {QStringLiteral("title"), info.title},
                    {QStringLiteral("slug"), info.slug},
                    {QStringLiteral("description"), info.description},
                    {QStringLiteral("loaders"), QJsonArray::fromStringList(info.loaders)},
                    {QStringLiteral("gameVersions"), QJsonArray::fromStringList(info.gameVersions)},
                    {QStringLiteral("source"),
                     info.source.isEmpty() ? run.pending.source : info.source}};
                if (!info.clientSide.isEmpty()) {
                    row.insert(QStringLiteral("clientSide"), info.clientSide);
                }
                if (!info.serverSide.isEmpty()) {
                    row.insert(QStringLiteral("serverSide"), info.serverSide);
                }
                if (run.pending.includeBody && !info.body.trimmed().isEmpty()) {
                    constexpr int kMaxBodyChars = 1500;
                    QString body = AgentRedaction::redact(info.body.trimmed()).text;
                    body = AgentDiagnosticProjection::scrubPaths(body);
                    bool truncated = false;
                    if (body.size() > kMaxBodyChars) {
                        body = body.left(kMaxBodyChars) + QStringLiteral("…");
                        truncated = true;
                    }
                    row.insert(QStringLiteral("body"), body);
                    if (truncated) row.insert(QStringLiteral("bodyTruncated"), true);
                }
                rows.append(row);
            }
            out.status = AgentToolResult::Status::Ok;
            out.data = QJsonObject{{QStringLiteral("projects"), rows},
                                   {QStringLiteral("notFound"), notFound},
                                   {QStringLiteral("source"), run.pending.source},
                                   {QStringLiteral("count"), rows.size()}};
            if (!problem.isEmpty()) {
                out.data.insert(QStringLiteral("partial"), true);
                out.data.insert(QStringLiteral("problem"), problem);
            }
            out.data.insert(QStringLiteral("evidence"), QJsonArray{QJsonObject{
                {QStringLiteral("id"), QStringLiteral("E1")},
                {QStringLiteral("kind"), QStringLiteral("network")},
                {QStringLiteral("source"), QStringLiteral("mods.projectInfo")},
                {QStringLiteral("capturedAt"), QDateTime::currentDateTimeUtc().toString(Qt::ISODate)},
                {QStringLiteral("excerpt"), QStringLiteral("%1 project(s)").arg(rows.size())}}});
            out.summary = QCoreApplication::translate(
                              "AgentModToolEngine", "查到 %1 个项目的信息；%2 个项目号平台不认。")
                              .arg(rows.size())
                              .arg(notFound.size());
            if (sink) sink(run.pending.call, out);
        },
        &problem);
    if (!started) {
        endRun(run);
        return errorResult(Agent::ErrorKind::ToolError,
                           problem.isEmpty()
                               ? QCoreApplication::translate("AgentModToolEngine",
                                                             "无法开始查询项目信息。")
                               : problem,
                           QStringLiteral("missing_required_context"));
    }
    AgentToolResult result;
    result.status = AgentToolResult::Status::Pending;
    result.summary = QCoreApplication::translate("AgentModToolEngine", "正在查询项目信息…");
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
                           {QStringLiteral("sha1"), sha1},
                           {QStringLiteral("source"),
                            pending.source.isEmpty() ? QStringLiteral("modrinth") : pending.source},
                           {QStringLiteral("matchedVia"), pending.matchedVia}};
    if (!pending.duplicateFiles.isEmpty()) {
        out.data.insert(QStringLiteral("duplicateFiles"), pending.duplicateFiles);
    }
    if (sha1.isEmpty()) {
        out.status = AgentToolResult::Status::Error;
        out.summary = QCoreApplication::translate(
            "AgentModToolEngine", "该文件没有 SHA-1 计算结果，不能按哈希匹配项目号。");
        out.error.kind = Agent::ErrorKind::ToolError;
        out.error.message = out.summary;
        out.data.insert(QStringLiteral("errorCode"), QStringLiteral("integrity_failure"));
        return out;
    }
    if (m_modHost == nullptr || m_active) {
        out.status = AgentToolResult::Status::Error;
        out.summary = QCoreApplication::translate(
            "AgentModToolEngine", "平台未接入或已有任务正在运行，请稍后再试。");
        out.error.kind = Agent::ErrorKind::ToolError;
        out.error.message = out.summary;
        // 平台没接上 = 缺上下文；已有任务在跑 = 事务占用：两者对模型的处置不一样。
        out.data.insert(QStringLiteral("errorCode"),
                        m_modHost == nullptr ? QStringLiteral("missing_required_context")
                                             : QStringLiteral("transaction_conflict"));
        return out;
    }

    const Run run = beginReadRun(pending);
    AgentToolSink sink = m_sink;
    const QString instanceId = pending.context.instanceId;
    const auto buildResolvedOk = [](const Run &doneRun, const AgentModCompat::PlatformEntry &entry,
                                    const QString &sourceName, const QString &matchedBy) {
        AgentToolResult result;
        result.status = AgentToolResult::Status::Ok;
        result.summary =
            QCoreApplication::translate("AgentModToolEngine", "已按哈希匹配：%1 → 项目 %2")
                .arg(entry.versionNumber, entry.projectId);
        result.data = QJsonObject{{QStringLiteral("modId"), doneRun.pending.wantModId},
                                  {QStringLiteral("fileName"), doneRun.pending.wantFileName},
                                  {QStringLiteral("sha1"), doneRun.pending.resolvedSha1},
                                  {QStringLiteral("enabled"), doneRun.pending.resolvedEnabled},
                                  {QStringLiteral("projectId"), entry.projectId},
                                  {QStringLiteral("versionId"), entry.versionId},
                                  {QStringLiteral("versionNumber"), entry.versionNumber},
                                  {QStringLiteral("source"), sourceName},
                                  // 这次是按哪一格认上的：顶层 modId、嵌套 JAR 还是 provides。
                                  {QStringLiteral("matchedVia"), doneRun.pending.matchedVia},
                                  {QStringLiteral("matchedBy"), matchedBy}};
        if (!doneRun.pending.duplicateFiles.isEmpty()) {
            // 同一个 mod id 还有另外几份启用文件：模型必须看得见，否则会按“只有一个”去修。
            result.data.insert(QStringLiteral("duplicateFiles"),
                               doneRun.pending.duplicateFiles);
            result.summary += QCoreApplication::translate(
                                  "AgentModToolEngine", "（另有 %1 份同 id 的启用文件）")
                                  .arg(doneRun.pending.duplicateFiles.size());
        }
        return result;
    };
    const auto buildNotFound = [](const Run &doneRun, const QString &sourceName,
                                  const QString &hintKey, const QString &problemText) {
        AgentToolResult result;
        result.status = AgentToolResult::Status::Error;
        const QString base =
            problemText.isEmpty()
                ? (sourceName == QStringLiteral("curseforge")
                       ? QCoreApplication::translate(
                             "AgentModToolEngine",
                             "CurseForge 指纹库未识别该文件（%1）；不会按名称推测项目号。")
                             .arg(doneRun.pending.resolvedSha1)
                       : QCoreApplication::translate(
                             "AgentModToolEngine",
                             "Modrinth 未识别该文件（%1）；不会按名称推测项目号。")
                             .arg(doneRun.pending.resolvedSha1))
                : problemText;
        result.summary =
            base + QLatin1Char(' ') +
            QCoreApplication::translate(
                "AgentModToolEngine",
                "可用 resources.search 查 source=curseforge 的项目号。");
        result.error.kind = Agent::ErrorKind::ToolError;
        result.error.message = result.summary;
        result.data = QJsonObject{
            {QStringLiteral("errorCode"), QStringLiteral("not_found")},
            {QStringLiteral("source"), sourceName},
            {QStringLiteral("platformHint"), hintKey},
            {QStringLiteral("sha1"), doneRun.pending.resolvedSha1},
            {QStringLiteral("fileName"), doneRun.pending.wantFileName}};
        return result;
    };

    QString problem;
    if (pending.source == QStringLiteral("curseforge")) {
        const bool started = m_modHost->lookupCurseForgeModFile(
            instanceId, pending.resolvedFilePath,
            [this, sink, run, buildResolvedOk, buildNotFound, alive = m_alive](
                const QList<AgentModCompat::PlatformEntry> &entries, const QString &cfProblem) {
                if (!alive->load()) return;  // 引擎已随关窗销毁
                if (!runAlive(run)) return;
                endRun(run);
                const AgentModCompat::PlatformEntry entry =
                    entries.isEmpty() ? AgentModCompat::PlatformEntry{} : entries.constFirst();
                AgentToolResult result =
                    (cfProblem.isEmpty() && !entry.projectId.isEmpty())
                        ? buildResolvedOk(run, entry, QStringLiteral("curseforge"),
                                          QStringLiteral("fingerprint"))
                        : buildNotFound(run, QStringLiteral("curseforge"),
                                        QStringLiteral("curseforge_not_found"), cfProblem);
                if (sink) sink(run.pending.call, result);
            },
            &problem);
        if (!started) {
            endRun(run);
            return errorResult(Agent::ErrorKind::ToolError,
                               problem.isEmpty()
                                   ? QCoreApplication::translate("AgentModToolEngine",
                                                                 "无法开始 CurseForge 指纹查询。")
                                   : problem,
                               QStringLiteral("missing_required_context"));
        }
        AgentToolResult pendingResult;
        pendingResult.status = AgentToolResult::Status::Pending;
        pendingResult.summary =
            QCoreApplication::translate("AgentModToolEngine", "正在按 CurseForge 指纹匹配项目号…");
        return pendingResult;
    }

    const bool started = m_modHost->lookupModPlatform(
        instanceId, pending.target.gameVersion, pending.target.loaderVersion, pending.target.loader,
        QStringList{sha1},
        [this, sink, run, instanceId, buildResolvedOk, buildNotFound, alive = m_alive](
            const QList<AgentModCompat::PlatformEntry> &entries, const QString &problem) {
            if (!alive->load()) return;  // 引擎已随关窗销毁
            if (!runAlive(run)) return;
            const AgentModCompat::PlatformEntry entry =
                entries.isEmpty() ? AgentModCompat::PlatformEntry{} : entries.constFirst();
            if (!problem.isEmpty() || entry.projectId.isEmpty()) {
                // Modrinth 未命中（非网络错误）时自动改走 CurseForge 指纹反查，避免 CurseForge 独占模组盲搜。
                if (problem.isEmpty() && m_modHost != nullptr &&
                    m_modHost->supportsCurseForgeFingerprintLookup() &&
                    !run.pending.resolvedFilePath.isEmpty()) {
                    QString cfStartProblem;
                    const bool cfStarted = m_modHost->lookupCurseForgeModFile(
                        instanceId, run.pending.resolvedFilePath,
                        [this, sink, run, buildResolvedOk, buildNotFound, alive = m_alive](
                            const QList<AgentModCompat::PlatformEntry> &cfEntries,
                            const QString &cfProblem) {
                            if (!alive->load()) return;  // 引擎已随关窗销毁
                            if (!runAlive(run)) return;
                            endRun(run);
                            const AgentModCompat::PlatformEntry cfEntry =
                                cfEntries.isEmpty() ? AgentModCompat::PlatformEntry{}
                                                    : cfEntries.constFirst();
                            if (cfProblem.isEmpty() && !cfEntry.projectId.isEmpty()) {
                                if (sink) {
                                    sink(run.pending.call,
                                         buildResolvedOk(run, cfEntry,
                                                         QStringLiteral("curseforge"),
                                                         QStringLiteral("fingerprint")));
                                }
                                return;
                            }
                            if (sink) {
                                sink(run.pending.call,
                                     buildNotFound(run, QStringLiteral("modrinth"),
                                                   QStringLiteral("modrinth_not_found"), QString()));
                            }
                        },
                        &cfStartProblem);
                    if (cfStarted) return;
                }
                endRun(run);
                if (sink) {
                    sink(run.pending.call,
                         buildNotFound(run,
                                       run.pending.source.isEmpty() ? QStringLiteral("modrinth")
                                                                    : run.pending.source,
                                       QStringLiteral("modrinth_not_found"), problem));
                }
                return;
            }
            endRun(run);
            const QString sourceName =
                run.pending.source.isEmpty() ? QStringLiteral("modrinth") : run.pending.source;
            if (sink) sink(run.pending.call, buildResolvedOk(run, entry, sourceName, QStringLiteral("sha1")));
        },
        &problem);
    if (!started) {
        endRun(run);
        // 照实回宿主写下的原因：没说清才退回笼统的一句。
        return errorResult(Agent::ErrorKind::ToolError,
                           problem.isEmpty()
                               ? QCoreApplication::translate("AgentModToolEngine",
                                                             "无法开始平台查询。")
                               : problem,
                           QStringLiteral("missing_required_context"));
    }
    AgentToolResult pendingResult;
    pendingResult.status = AgentToolResult::Status::Pending;
    pendingResult.summary =
        QCoreApplication::translate("AgentModToolEngine", "正在按哈希匹配项目号…");
    return pendingResult;
}

AgentToolResult AgentModToolEngine::startResolveSet(const Pending &pending) {
    if (m_active) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentModToolEngine",
                                                       "已有一个模组任务在运行。"),
                           QStringLiteral("transaction_conflict"));
    }
    Run run = beginReadRun(pending);
    // 候选放进 run：回调按值捕获 run，列表的地址不再指向调用方的栈。
    run.setCandidates = std::make_shared<QList<AgentModSolve::Candidate>>();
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
    const Pending::SetTarget target = run.pending.targets.at(index);
    QString problem;
    const bool started = m_modHost->listModVersions(
        run.pending.context.instanceId, target.projectId, target.source, 100,
        [this, run, index, target, alive = m_alive](const QJsonArray &versions,
                                                    const QString &problem, int httpStatus) {
            if (!alive->load()) return;  // 引擎已随关窗销毁
            if (!runAlive(run) || !run.setCandidates) return;
            if (!problem.isEmpty() && versions.isEmpty()) {
                const bool invalidProject = httpStatus == 404;
                finishSetProblem(run, problem,
                                 invalidProject ? Agent::ErrorKind::ToolError : Agent::ErrorKind::Network,
                                 invalidProject ? QStringLiteral("invalid_arguments")
                                                : QStringLiteral("network_error"),
                                 !invalidProject);
                return;
            }
            for (const QJsonValue &value : versions) {
                const QJsonObject object = value.toObject();
                AgentModSolve::Candidate candidate;
                candidate.projectId = target.projectId;
                candidate.modId = target.modId;
                candidate.source = target.source;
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
        &problem, run.pending.target.gameVersion, run.pending.target.loader);
    if (!started) {
        finishSetProblem(run,
                         problem.isEmpty()
                             ? QCoreApplication::translate("AgentModToolEngine",
                                                           "无法开始查询可用版本。")
                             : problem,
                         Agent::ErrorKind::ToolError,
                         QStringLiteral("missing_required_context"), false);
    }
}

void AgentModToolEngine::finishSetProblem(const Run &run, const QString &problem,
                                          Agent::ErrorKind kind, const QString &errorCode,
                                          bool retryable) {
    endRun(run);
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
    endRun(run);
    const QList<AgentModSolve::Candidate> candidates =
        run.setCandidates ? *run.setCandidates : QList<AgentModSolve::Candidate>{};
    // 本地清单：从盘上读声明（不联网），再交给纯函数求解。
    const LocalScan scan = scanMods(run.pending.modsDir, run.pending.mods, run.pending.target,
                                    15000, true, run.pending.context.sessionId);

    // 项目号 → mod id 的映射表：先收 targets（模型经 `mods.resolveProject` 认领来的），
    // 再收候选自己的 `projectId` / `modId`；已装模组的 mod id 与 provides 算已知。
    IdNormalization ids;
    QHash<QString, QString> modIdToProject;
    for (const auto &target : run.pending.targets) {
        if (target.modId.isEmpty()) continue;
        ids.projectToModId.insert(target.projectId, target.modId);
        ids.knownModIds.insert(target.modId);
        modIdToProject.insert(target.modId, target.projectId);
    }
    for (const AgentModSolve::Candidate &candidate : candidates) {
        if (!candidate.projectId.isEmpty() && !candidate.modId.isEmpty()) {
            ids.projectToModId.insert(candidate.projectId, candidate.modId);
            modIdToProject.insert(candidate.modId, candidate.projectId);
        }
        if (!candidate.modId.isEmpty()) ids.knownModIds.insert(candidate.modId);
        for (const QString &alias : candidate.provides) ids.knownModIds.insert(alias);
    }
    for (const AgentModCompat::InstalledFile &file : scan.files) {
        if (!file.declaration.modId.isEmpty()) ids.knownModIds.insert(file.declaration.modId);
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
        // 读不出顶层 mod id 的文件（只靠嵌套 JAR / provides 提供的库 JAR）也要进清单：
        // 它提供的 id 决定了已装模组声明的前置算不算缺。
        AgentModSolve::Installed installed;
        installed.modId = file.declaration.modId;
        installed.projectId = modIdToProject.value(installed.modId);
        installed.fileName = file.fileName;
        installed.version = file.declaration.version;
        installed.enabled = file.enabled;
        const ModDeclarations::Declaration *chosen = nullptr;
        for (const ModDeclarations::Declaration &declaration : file.declaration.declarations) {
            if (!run.pending.target.loader.isEmpty() &&
                ModDeclarations::loaderKey(declaration.loader) == run.pending.target.loader) {
                chosen = &declaration;
                break;
            }
        }
        if (chosen == nullptr && !file.declaration.declarations.isEmpty()) {
            chosen = &file.declaration.declarations.constFirst();
        }
        const ModVersionDeclaration::Syntax syntax = ModVersionDeclaration::declarationSyntax(
            chosen != nullptr && chosen->mavenRanges,
            chosen != nullptr && (chosen->loader == ModDeclarations::Loader::Fabric ||
                                  chosen->loader == ModDeclarations::Loader::Quilt));
        for (const ModDeclarations::RequiredDependency &dependency :
             file.declaration.requiredDependencies) {
            installed.depends.append({dependency.id, dependency.range, syntax});
        }
        for (const QString &id : file.declaration.providedIds) {
            if (!id.isEmpty() && id.compare(installed.modId, Qt::CaseInsensitive) != 0) {
                installed.provides.append(id);
            }
        }
        installed.provides.append(file.declaration.embeddedIds);
        installed.provides.removeDuplicates();
        installed.providedVersions = file.declaration.providedVersions;
        request.installed.append(installed);
        if (file.enabled && !installed.modId.isEmpty()) request.mayDisable.append(installed.modId);
    }
    request.ignoreInstalledViolations = run.pending.ignoreInstalledViolations;
    if (!run.pending.allowDisable) request.mayDisable.clear();
    for (const auto &target : run.pending.targets) {
        if (!target.modId.isEmpty()) request.mustEnable.append(target.modId);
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
    result.data.insert(QStringLiteral("source"),
                       run.pending.source.isEmpty() ? QStringLiteral("modrinth")
                                                    : run.pending.source);
    result.data.insert(QStringLiteral("candidateCount"), candidates.size());
    result.data.insert(QStringLiteral("scannedFiles"), scan.files.size());
    QStringList coverageNotes;
    if (scan.truncated) {
        coverageNotes.append(QCoreApplication::translate(
            "AgentModToolEngine", "模组扫描未完整，部分已装声明未检查。"));
    }
    for (const AgentModCompat::InstalledFile &file : scan.files) {
        if (!file.readProblem.isEmpty()) {
            coverageNotes.append(
                QCoreApplication::translate("AgentModToolEngine", "无法读取文件 %1 的声明：%2")
                    .arg(file.fileName, file.readProblem));
        } else if (file.declaration.modId.isEmpty()) {
            coverageNotes.append(QCoreApplication::translate(
                "AgentModToolEngine", "文件 %1 没有可识别的 mod id，无法核对它的依赖。")
                                     .arg(file.fileName));
        }
    }
    result.data.insert(QStringLiteral("installedConstraintsChecked"), coverageNotes.isEmpty());
    if (!coverageNotes.isEmpty()) {
        result.data.insert(QStringLiteral("coverageNotes"),
                           QJsonArray::fromStringList(coverageNotes.mid(0, 20)));
    }
    if (!solution.solved) {
        result.error.kind = Agent::ErrorKind::ToolError;
        result.error.message = result.summary;
        result.data.insert(QStringLiteral("errorCode"),
                           solution.exhausted ? QStringLiteral("timeout")
                                              : QStringLiteral("no_solution"));
    }
    if (m_sink) m_sink(run.pending.call, result);
}
