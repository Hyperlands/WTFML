/**
 * @file AgentModPlatform.cpp
 * @brief 平台查询与地址解析（见 .hpp）。
 */

#include "AgentModPlatform.hpp"
#include "net/CurseForgeAuth.hpp"

#include "manage/ModpackExport.hpp"
#include "manage/ModpackImport.hpp"

#include "download/ResourceCatalog.hpp"
#include "net/HttpClient.hpp"

#include <QCoreApplication>
#include <QDebug>
#include <QElapsedTimer>
#include <QJsonDocument>
#include <QNetworkAccessManager>
#include <QSet>
#include <QUrl>

namespace {

constexpr int kLookupChunk = 100;
/// `GET /projects?ids=[…]` 一发最多带多少个项目号（接口上限 100）。
constexpr int kProjectLookupChunk = 100;

/// 把每个条目声明的必需前置项目号（不在已问到的项目里那些）补问一次项目身份，
/// 写进 `requiredProjectIdentities`。失败只记一行警告，不改主结果。
void fillRequiredProjectIdentities(AgentModPlatform::LookupResult *result,
                                   const QString &apiBase, const QElapsedTimer &clock,
                                   const std::shared_ptr<std::atomic<bool>> &cancelled,
                                   int timeoutMs) {
    if (result == nullptr) return;
    if (cancelled && cancelled->load(std::memory_order_relaxed)) return;
    QSet<QString> known;
    for (const AgentModCompat::PlatformEntry &entry : std::as_const(result->entries)) {
        if (!entry.projectId.isEmpty()) known.insert(entry.projectId);
    }
    QStringList unresolved;
    for (const AgentModCompat::PlatformEntry &entry : std::as_const(result->entries)) {
        for (const QString &project : entry.requiredProjectIds) {
            if (project.isEmpty() || known.contains(project) || unresolved.contains(project)) {
                continue;
            }
            unresolved.append(project);
            if (unresolved.size() >= kProjectLookupChunk * 2) break;
        }
        if (unresolved.size() >= kProjectLookupChunk * 2) break;
    }
    if (unresolved.isEmpty()) return;
    AgentModPlatform::ProjectQuery query;
    query.projectIds = unresolved;
    query.source = QStringLiteral("modrinth");
    query.apiBase = apiBase;
    query.deadlineMs = qMax<qint64>(0, 180000 - clock.elapsed());
    query.timeoutMs = timeoutMs;
    query.cancelled = cancelled;
    const AgentModPlatform::ProjectListResult projects = AgentModPlatform::lookupProjects(query);
    if (projects.projects.isEmpty()) {
        if (!projects.problem.isEmpty()) {
            qWarning().noquote() << QStringLiteral("platform query failed: operation=modrinth-projects error=%1")
                                       .arg(projects.problem);
        }
        return;
    }
    QHash<QString, QStringList> identities;
    for (const AgentModCompat::ProjectInfo &info : projects.projects) {
        if (info.problem.isEmpty()) {
            identities.insert(info.projectId,
                              AgentModCompat::projectIdentityCandidates(info.slug, info.title));
        }
    }
    for (AgentModCompat::PlatformEntry &entry : result->entries) {
        for (const QString &project : std::as_const(entry.requiredProjectIds)) {
            const auto it = identities.constFind(project);
            if (it != identities.constEnd()) entry.requiredProjectIdentities.insert(project, it.value());
        }
    }
}

const QByteArray &userAgent() {
    static const QByteArray agent("WTFML-Agent-ModCompat/1.0");
    return agent;
}

QString tr(const char *text) {
    return QCoreApplication::translate("AgentModPlatform", text);
}

QString apiRoot(const QString &override) {
    return override.isEmpty() ? ResourceCatalog::modrinthApiRoot() : override;
}

bool sourceFromQuery(const QString &key, ResourceCatalog::Source *source) {
    const QString lowered = key.trimmed().toLower();
    if (lowered.isEmpty() || lowered == QStringLiteral("modrinth")) {
        *source = ResourceCatalog::Source::Modrinth;
        return true;
    }
    if (lowered == QStringLiteral("curseforge")) {
        *source = ResourceCatalog::Source::CurseForge;
        return true;
    }
    return ResourceCatalog::sourceFromKey(lowered, source);
}

QString platformLabel(ResourceCatalog::Source source) {
    return source == ResourceCatalog::Source::CurseForge ? QStringLiteral("CurseForge")
                                                         : QStringLiteral("Modrinth");
}

QString apiBaseFor(const QString &override, ResourceCatalog::Source source, const QString &apiKey) {
    if (source == ResourceCatalog::Source::CurseForge) {
        return ModpackImport::curseForgeApiBase(apiKey, override);
    }
    return apiRoot(override);
}

QList<QPair<QByteArray, QByteArray>> headersFor(const QString &root, ResourceCatalog::Source source,
                                               const QString &apiKey) {
    QList<QPair<QByteArray, QByteArray>> headers{
        {QByteArrayLiteral("User-Agent"), userAgent()}};
    if (source == ResourceCatalog::Source::CurseForge && !apiKey.trimmed().isEmpty() &&
        CurseForgeAuth::allowsKey(QUrl(root))) {
        headers.append({QByteArrayLiteral("x-api-key"), apiKey.trimmed().toUtf8()});
    }
    return headers;
}

QString requestProblem(const ResourceCatalog::Source source, const HttpClient::Reply &reply,
                       bool hasKey) {
    const QString platform = platformLabel(source);
    if (!reply.networkError.isEmpty()) {
        QString text = QCoreApplication::translate("AgentModPlatform",
                                                   "无法连接 %1 的版本列表：%2")
                           .arg(platform, reply.networkError);
        if (source == ResourceCatalog::Source::CurseForge && !hasKey) {
            text += QStringLiteral("\n\n") + ModpackImport::curseForgeKeyHint(false);
        }
        return text;
    }
    return QCoreApplication::translate("AgentModPlatform", "%1 的版本列表返回 HTTP %2。")
        .arg(platform)
        .arg(reply.status);
}

void logQueryFailure(const char *operation, const QUrl &url, const HttpClient::Reply &reply) {
    if (reply.errorCode == QNetworkReply::OperationCanceledError) return;
    const QUrl safe = url.adjusted(QUrl::RemoveUserInfo | QUrl::RemoveFragment);
    qWarning().noquote()
        << QStringLiteral("platform query failed: operation=%1 url=%2 http=%3 errorCode=%4 "
                          "error=%5")
               .arg(QString::fromLatin1(operation), QString::fromUtf8(safe.toEncoded()),
                    QString::number(reply.status), QString::number(reply.errorCode),
                    reply.networkError);
}

bool isPositiveDecimal(const QString &text) {
    if (text.isEmpty()) return false;
    for (const QChar ch : text) {
        if (!ch.isDigit()) return false;
    }
    bool ok = false;
    const qint64 value = text.toLongLong(&ok);
    return ok && value > 0 && value <= 9007199254740991LL;
}

bool isNonRunnableModAttachment(const QString &fileName) {
    const QString lower = fileName.trimmed().toLower();
    return lower.endsWith(QStringLiteral("-sources.jar")) ||
           lower.endsWith(QStringLiteral("-javadoc.jar")) ||
           lower.endsWith(QStringLiteral("-javadocs.jar")) ||
           lower.endsWith(QStringLiteral("-sources-dev.jar"));
}

}  // namespace

namespace AgentModPlatform {

LookupResult lookupModrinth(const LookupQuery &query) {
    LookupResult result;
    if (query.sha1s.isEmpty()) return result;
    QNetworkAccessManager network;
    const QString root = apiRoot(query.apiBase);
    const QList<QPair<QByteArray, QByteArray>> headers{
        {QByteArrayLiteral("User-Agent"), userAgent()}};
    QElapsedTimer clock;
    clock.start();
    const QStringList sha1s = query.sha1s.mid(0, 2000);
    for (int offset = 0; offset < sha1s.size(); offset += kLookupChunk) {
        if (query.cancelled && query.cancelled->load(std::memory_order_relaxed)) {
            result.problem = tr("平台查询已取消。");
            return result;
        }
        if (clock.elapsed() > query.deadlineMs) {
            result.problem = tr("平台查询超过 %1 秒，已返回部分结果。").arg(query.deadlineMs / 1000);
            break;
        }
        const QByteArray body = ModpackExport::modrinthVersionFilesRequestBody(
            sha1s.mid(offset, kLookupChunk));
        if (body.isEmpty()) continue;
        const QUrl url(root + QStringLiteral("/version_files"));
        const HttpClient::Reply reply = HttpClient::sendRetrying(
            &network, url, HttpClient::Verb::Post,
            body, QByteArrayLiteral("application/json"), QByteArray(),
            query.timeoutMs, headers, HttpClient::kDefaultMaxBodyBytes,
            HttpClient::ResponseFormat::Json, 3, query.cancelled.get());
        if (!reply.ok()) {
            logQueryFailure("modrinth-lookup", url, reply);
            result.problem = reply.networkError.isEmpty()
                                 ? tr("Modrinth 反查回了 HTTP %1。").arg(reply.status)
                                 : tr("Modrinth 反查没连上：%1").arg(reply.networkError);
            return result;
        }
        QString parseProblem;
        const QHash<QString, ModpackExport::ModrinthHit> hits =
            ModpackExport::parseModrinthVersionFiles(reply.raw, &parseProblem);
        if (!parseProblem.isEmpty()) {
            result.problem = parseProblem;
            return result;
        }
        const QHash<QString, ResourceCatalog::VersionEntry> versions =
            ResourceCatalog::parseVersionFilesUpdate(reply.raw);
        for (auto it = hits.constBegin(); it != hits.constEnd(); ++it) {
            AgentModCompat::PlatformEntry entry;
            entry.sha1 = it.key().toLower();
            entry.projectId = it.value().projectId;
            const ResourceCatalog::VersionEntry version = versions.value(it.key());
            entry.versionId = version.id;
            entry.versionNumber = version.versionNumber.isEmpty() ? it.value().versionNumber
                                                                  : version.versionNumber;
            entry.gameVersions = version.gameVersions;
            entry.loaders = version.loaders;
            for (const ResourceCatalog::Dependency &dependency : version.dependencies) {
                if (dependency.required() && !dependency.projectId.isEmpty()) {
                    entry.requiredProjectIds.append(dependency.projectId);
                }
            }
            if (entry.projectId.isEmpty()) entry.problem = tr("Modrinth 中没有该哈希对应的项目号");
            result.entries.append(entry);
        }
    }
    if (result.problem.isEmpty()) {
        fillRequiredProjectIdentities(&result, query.apiBase, clock, query.cancelled,
                                      query.timeoutMs);
    }
    return result;
}

ProjectListResult lookupProjects(const ProjectQuery &query) {
    ProjectListResult result;
    ResourceCatalog::Source source = ResourceCatalog::Source::Modrinth;
    if (!sourceFromQuery(query.source, &source)) {
        result.problem = tr("无法识别来源「%1」。").arg(query.source);
        return result;
    }
    QStringList ids;
    for (const QString &raw : query.projectIds) {
        const QString id = raw.trimmed();
        if (!id.isEmpty() && !ids.contains(id)) ids.append(id);
        if (ids.size() >= kProjectLookupChunk * 2) break;
    }
    if (ids.isEmpty()) return result;
    QNetworkAccessManager network;
    const QString root = apiBaseFor(query.apiBase, source, query.apiKey);
    const QList<QPair<QByteArray, QByteArray>> headers = headersFor(root, source, query.apiKey);
    const bool hasKey = !query.apiKey.trimmed().isEmpty();
    QElapsedTimer clock;
    clock.start();
    QList<ResourceCatalog::Hit> hits;
    if (source == ResourceCatalog::Source::CurseForge) {
        QList<int> numeric;
        for (const QString &id : std::as_const(ids)) {
            bool ok = false;
            const int value = id.toInt(&ok);
            if (ok && value > 0) numeric.append(value);
        }
        if (numeric.isEmpty()) {
            result.problem = tr("CurseForge 项目号必须是正整数。");
            return result;
        }
        const QByteArray body = ModpackImport::curseForgeModsRequestBody(numeric);
        const QUrl url(root + QStringLiteral("/mods"));
        const HttpClient::Reply reply = HttpClient::sendRetrying(
            &network, url, HttpClient::Verb::Post, body,
            QByteArrayLiteral("application/json"), QByteArray(), query.timeoutMs,
            headers, HttpClient::kDefaultMaxBodyBytes, HttpClient::ResponseFormat::Json, 3,
            query.cancelled.get());
        if (!reply.ok()) {
            logQueryFailure("curseforge-projects", url, reply);
            result.problem = reply.networkError.isEmpty()
                                 ? tr("CurseForge 项目查询回了 HTTP %1。").arg(reply.status)
                                 : tr("CurseForge 项目查询没连上：%1").arg(reply.networkError);
            if (!hasKey) result.problem += QStringLiteral("\n\n") + ModpackImport::curseForgeKeyHint(false);
            return result;
        }
        hits = ResourceCatalog::parseCurseForgeMods(reply.raw);
    } else {
        for (int offset = 0; offset < ids.size(); offset += kProjectLookupChunk) {
            if (query.cancelled && query.cancelled->load(std::memory_order_relaxed)) {
                result.problem = tr("平台查询已取消。");
                return result;
            }
            if (clock.elapsed() > query.deadlineMs) {
                result.problem = tr("项目查询超过 %1 秒，已返回部分结果。").arg(query.deadlineMs / 1000);
                break;
            }
            const QUrl url(ResourceCatalog::projectsRequestUrl(ids.mid(offset, kProjectLookupChunk),
                                                              query.apiBase));
            const HttpClient::Reply reply = HttpClient::sendRetrying(
                &network, url, HttpClient::Verb::Get, QByteArray(), QByteArray(), QByteArray(),
                query.timeoutMs, headers, HttpClient::kDefaultMaxBodyBytes,
                HttpClient::ResponseFormat::Json, 3, query.cancelled.get());
            if (!reply.ok()) {
                logQueryFailure("modrinth-projects", url, reply);
                result.problem = reply.networkError.isEmpty()
                                     ? tr("Modrinth 项目查询回了 HTTP %1。").arg(reply.status)
                                     : tr("Modrinth 项目查询没连上：%1").arg(reply.networkError);
                return result;
            }
            hits.append(ResourceCatalog::parseProjects(reply.raw));
        }
    }
    const QString sourceKey = ResourceCatalog::sourceKey(source);
    QSet<QString> answered;
    for (const ResourceCatalog::Hit &hit : std::as_const(hits)) {
        if (hit.projectId.isEmpty()) continue;
        answered.insert(hit.projectId);
        AgentModCompat::ProjectInfo info;
        info.projectId = hit.projectId;
        info.title = hit.title;
        info.slug = hit.slug;
        info.description = hit.description;
        info.loaders = hit.loaders();
        info.gameVersions = hit.gameVersions;
        info.clientSide = hit.clientSide;
        info.serverSide = hit.serverSide;
        info.body = hit.body;
        info.source = sourceKey;
        result.projects.append(info);
    }
    for (const QString &id : std::as_const(ids)) {
        if (answered.contains(id)) continue;
        AgentModCompat::ProjectInfo missing;
        missing.projectId = id;
        missing.source = sourceKey;
        missing.problem = tr("平台中没有该项目号");
        result.projects.append(missing);
    }
    return result;
}

LookupResult lookupCurseForgeFingerprints(const CurseForgeFingerprintQuery &query) {
    LookupResult result;
    if (query.fingerprints.isEmpty()) return result;
    QNetworkAccessManager network;
    const QString root = apiBaseFor(query.apiBase, ResourceCatalog::Source::CurseForge, query.apiKey);
    const QList<QPair<QByteArray, QByteArray>> headers =
        headersFor(root, ResourceCatalog::Source::CurseForge, query.apiKey);
    const bool hasKey = !query.apiKey.trimmed().isEmpty();
    const QList<quint32> unique = ModpackExport::uniqueFingerprints(query.fingerprints);
    const QByteArray body = ModpackExport::curseForgeFingerprintsRequestBody(unique);
    if (body.isEmpty()) return result;
    if (query.cancelled && query.cancelled->load(std::memory_order_relaxed)) {
        result.problem = tr("平台查询已取消。");
        return result;
    }
    const QUrl url(root + QStringLiteral("/fingerprints"));
    const HttpClient::Reply reply = HttpClient::sendRetrying(
        &network, url, HttpClient::Verb::Post, body, QByteArrayLiteral("application/json"),
        QByteArray(), query.timeoutMs, headers, HttpClient::kDefaultMaxBodyBytes,
        HttpClient::ResponseFormat::Json, 3, query.cancelled.get());
    if (!reply.ok()) {
        logQueryFailure("curseforge-fingerprints", url, reply);
        result.problem = requestProblem(ResourceCatalog::Source::CurseForge, reply, hasKey);
        return result;
    }
    QString parseProblem;
    const QHash<quint32, ModpackExport::CurseForgeHit> hits =
        ModpackExport::parseCurseForgeFingerprints(reply.raw, &parseProblem);
    if (!parseProblem.isEmpty()) {
        result.problem = parseProblem;
        return result;
    }
    for (const quint32 fp : unique) {
        const auto it = hits.constFind(fp);
        if (it == hits.constEnd()) continue;
        const ModpackExport::CurseForgeHit &hit = it.value();
        AgentModCompat::PlatformEntry entry;
        entry.sha1 = hit.sha1.trimmed().toLower();
        entry.projectId = hit.projectId > 0 ? QString::number(hit.projectId) : QString();
        entry.versionId = hit.fileId > 0 ? QString::number(hit.fileId) : QString();
        entry.versionNumber = !hit.displayName.isEmpty() ? hit.displayName : hit.fileName;
        result.entries.append(entry);
    }
    return result;
}

VersionListResult listVersions(const VersionQuery &query) {
    VersionListResult result;
    ResourceCatalog::Source source = ResourceCatalog::Source::Modrinth;
    if (!sourceFromQuery(query.source, &source)) {
        result.problem = tr("无法识别来源「%1」。").arg(query.source);
        return result;
    }
    result.source = ResourceCatalog::sourceKey(source);
    QNetworkAccessManager network;
    const QString root = apiBaseFor(query.apiBase, source, query.apiKey);
    const QList<QPair<QByteArray, QByteArray>> headers = headersFor(root, source, query.apiKey);
    const bool hasKey = !query.apiKey.trimmed().isEmpty();
    if (query.cancelled && query.cancelled->load(std::memory_order_relaxed)) {
        result.problem = tr("平台查询已取消。");
        return result;
    }
    const QUrl url(ResourceCatalog::versionsUrl(query.projectId, query.gameVersion, query.loader,
                                                source, root));
    const HttpClient::Reply reply = HttpClient::sendRetrying(
        &network, url, HttpClient::Verb::Get, QByteArray(), QByteArray(), QByteArray(),
        query.timeoutMs, headers, HttpClient::kDefaultMaxBodyBytes,
        HttpClient::ResponseFormat::Json, qMax(1, query.maxAttempts), query.cancelled.get());
    result.httpStatus = reply.status;
    if (!reply.ok()) {
        logQueryFailure("versions", url, reply);
        result.problem = requestProblem(source, reply, hasKey);
        return result;
    }
    result.versions = ResourceCatalog::parseVersions(reply.raw);
    if (result.versions.isEmpty()) {
        result.problem = tr("该项目在 %1 / %2 下没有可用版本。")
                             .arg(query.gameVersion, query.loader);
        return result;
    }
    if (query.limit > 0 && result.versions.size() > query.limit) {
        result.versions = result.versions.mid(0, query.limit);
    }
    return result;
}

VersionListResult listModrinthVersions(const VersionQuery &query) {
    VersionQuery normal = query;
    normal.source = QStringLiteral("modrinth");
    return listVersions(normal);
}

TargetResult resolveTarget(const TargetQuery &query) {
    TargetResult result;
    ResourceCatalog::Source source = ResourceCatalog::Source::Modrinth;
    if (!sourceFromQuery(query.source, &source)) {
        result.problem = tr("无法识别来源「%1」。").arg(query.source);
        return result;
    }
    QNetworkAccessManager network;
    const QString root = apiBaseFor(query.apiBase, source, query.apiKey);
    const QList<QPair<QByteArray, QByteArray>> headers = headersFor(root, source, query.apiKey);
    const bool hasKey = !query.apiKey.trimmed().isEmpty();
    QList<ResourceCatalog::VersionEntry> versions;
    if (source == ResourceCatalog::Source::CurseForge &&
        isPositiveDecimal(query.projectId) && isPositiveDecimal(query.versionId)) {
        const QUrl fileUrl =
            ResourceCatalog::curseForgeFileUrl(query.projectId, query.versionId, root);
        const HttpClient::Reply fileReply = HttpClient::sendRetrying(
            &network, fileUrl, HttpClient::Verb::Get, QByteArray(), QByteArray(), QByteArray(),
            HttpClient::kDefaultTimeoutMs, headers);
        if (fileReply.ok()) {
            versions = ResourceCatalog::parseCurseForgeFile(fileReply.raw);
            if (versions.size() != 1 || versions.constFirst().id != query.versionId) {
                versions.clear();
            }
        } else if (fileReply.status != 404) {
            // 只有 404（镜像可能没实现单文件接口）或答复解析不合格才退回完整版本列表；
            // 429/401/5xx/断连已经用尽重试预算，再换接口重发只会放大失败。
            logQueryFailure("resolve-target", fileUrl, fileReply);
            result.problem = requestProblem(source, fileReply, hasKey);
            return result;
        }
    }
    if (versions.isEmpty()) {
        const QUrl url(ResourceCatalog::versionsUrl(query.projectId, query.gameVersion,
                                                    query.loader, source, root));
        const HttpClient::Reply reply = HttpClient::sendRetrying(
            &network, url, HttpClient::Verb::Get, QByteArray(), QByteArray(), QByteArray(),
            HttpClient::kDefaultTimeoutMs, headers);
        if (!reply.ok()) {
            logQueryFailure("resolve-target", url, reply);
            result.problem = requestProblem(source, reply, hasKey);
            return result;
        }
        versions = ResourceCatalog::parseVersions(reply.raw);
    }
    if (versions.isEmpty()) {
        result.problem = tr("该项目没有可用的版本。");
        return result;
    }
    const ResourceCatalog::VersionEntry *chosen = nullptr;
    if (!query.versionId.isEmpty()) {
        for (const ResourceCatalog::VersionEntry &version : versions) {
            if (version.id == query.versionId) {
                chosen = &version;
                break;
            }
        }
    } else {
        chosen = &versions.constFirst();
    }
    if (chosen == nullptr) {
        result.problem = tr("版本列表里没有 %1。").arg(query.versionId);
        return result;
    }
    const ResourceCatalog::FileEntry *file = nullptr;
    const ResourceCatalog::FileEntry *primary = chosen->primaryFile();
    if (!query.expectedSha1.isEmpty()) {
        for (const ResourceCatalog::FileEntry &candidate : chosen->files) {
            if (candidate.sha1.compare(query.expectedSha1, Qt::CaseInsensitive) == 0) {
                file = &candidate;
                break;
            }
        }
        if (file == nullptr) {
            result.problem = tr("该版本中没有哈希为 %1 的文件。").arg(query.expectedSha1);
            return result;
        }
        if (!file->primary && primary != nullptr && primary != file &&
            isNonRunnableModAttachment(file->filename)) {
            result.problem =
                tr("哈希 %1 指向非主文件附件 %2，拒绝作为模组安装；请改用主文件 %3（sha1 %4）。")
                    .arg(query.expectedSha1, file->filename, primary->filename, primary->sha1);
            return result;
        }
    } else {
        file = primary;
        if (file == nullptr && !chosen->files.isEmpty()) file = &chosen->files.constFirst();
    }
    if (file == nullptr || file->url.isEmpty()) {
        result.problem = file != nullptr && !file->unavailableNote.isEmpty()
                             ? file->unavailableNote
                             : tr("这一版没有可下载的文件。");
        return result;
    }
    result.target.projectId = query.projectId;
    result.target.versionId = chosen->id;
    result.target.versionNumber = chosen->versionNumber;
    result.target.fileName = file->filename;
    result.target.url = file->url;
    result.target.sha1 = file->sha1;
    result.target.size = file->size;
    result.target.source = ResourceCatalog::sourceKey(source);
    for (const ResourceCatalog::Dependency &dependency : chosen->dependencies) {
        if (dependency.required() && !dependency.projectId.isEmpty()) {
            result.target.requiredProjectIds.append(dependency.projectId);
        }
    }
    return result;
}

TargetResult resolveModrinth(const TargetQuery &query) {
    TargetQuery normal = query;
    normal.source = QStringLiteral("modrinth");
    return resolveTarget(normal);
}

}  // namespace AgentModPlatform
