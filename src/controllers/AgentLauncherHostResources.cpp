/**
 * @file AgentLauncherHostResources.cpp
 * @brief `AgentLauncherHostImpl` 的资源搜索 / 两段安装 / 安装后撤销备份（#283 D2-3）。
 *
 * 三个入口都不收实例 id：会话锁是唯一的实例来源。预览出来的 plan 含下载地址，只留在
 * `m_resourcePreviews` 里，按 token 取回；审批请求和模型结果只见名字、版本、大小。
 */

#include "AgentLauncherHostImpl.hpp"

#include "MainWindow.hpp"

#include "InstancePagesController.hpp"
#include "MainWindowViewData.hpp"
#include "agent/AgentInstanceLock.hpp"
#include "agent/AgentPaths.hpp"
#include "agent/AgentSession.hpp"
#include "download/ResourceStore.hpp"
#include "launcher/LauncherManager.hpp"
#include "manage/VersionManager.hpp"
#include "util/AppPaths.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QSet>
#include <QUuid>

namespace {

QString noInstanceProblem() {
    return QCoreApplication::translate("AgentLauncherHostImpl", "请先在对话中选择实例。");
}

/// 从会话锁取实例。锁失效、游戏目录换了、实例目录没了都算「没有可用实例」。
bool readLockedInstance(const QString &sessionId, AgentSessionMeta *meta,
                        AgentInstanceLock *lock, QString *problem, QString *errorCode) {
    if (meta == nullptr || lock == nullptr || sessionId.isEmpty()) {
        if (problem != nullptr) *problem = noInstanceProblem();
        if (errorCode != nullptr) *errorCode = QStringLiteral("no_instance");
        return false;
    }
    QFile file(AgentPaths::sessionMetaPath(sessionId));
    if (!file.open(QIODevice::ReadOnly)) {
        if (problem != nullptr) *problem = noInstanceProblem();
        if (errorCode != nullptr) *errorCode = QStringLiteral("no_instance");
        return false;
    }
    *meta = AgentSessionMeta::fromJson(QJsonDocument::fromJson(file.readAll()).object());
    if (!meta->instanceLock.isValid() || meta->instanceLock.server ||
        meta->instanceLock.gameRootId !=
            AgentInstanceLocks::gameRootId(AppPaths::minecraftDir()) ||
        !QDir(AppPaths::versionDir(meta->instanceLock.id)).exists()) {
        if (problem != nullptr) *problem = noInstanceProblem();
        if (errorCode != nullptr) *errorCode = QStringLiteral("no_instance");
        return false;
    }
    *lock = meta->instanceLock;
    return true;
}

bool kindOf(const QString &key, ResourceCatalog::Kind *kind) {
    if (key == QStringLiteral("resourcepack")) {
        *kind = ResourceCatalog::Kind::ResourcePack;
        return true;
    }
    if (key == QStringLiteral("shader")) {
        *kind = ResourceCatalog::Kind::Shader;
        return true;
    }
    if (key == QStringLiteral("mod")) {
        *kind = ResourceCatalog::Kind::Mod;
        return true;
    }
    return false;
}

bool sourceOf(const QString &key, ResourceCatalog::Source *source) {
    if (key.isEmpty() || key == QStringLiteral("modrinth")) {
        *source = ResourceCatalog::Source::Modrinth;
        return true;
    }
    if (key == QStringLiteral("curseforge")) {
        *source = ResourceCatalog::Source::CurseForge;
        return true;
    }
    return false;
}

QString instanceRelative(const QString &instanceId, const QString &path) {
    QString relative = QDir(AppPaths::versionDir(instanceId)).relativeFilePath(path);
    relative.replace(QLatin1Char('\\'), QLatin1Char('/'));
    return relative;
}

}  // namespace

bool AgentLauncherHostImpl::searchResources(const QString &sessionId,
                                            const AgentHostResourceSearchRequest &request,
                                            const ResourceSearchCompletion &done,
                                            QString *problem, QString *errorCode) {
    if (m_owner == nullptr || m_owner->m_resourceStore == nullptr ||
        m_owner->m_versionManager == nullptr) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentLauncherHostImpl", "资源搜索还没接好。");
        }
        if (errorCode != nullptr) *errorCode = QStringLiteral("unsupported_operation");
        return false;
    }
    AgentSessionMeta meta;
    AgentInstanceLock lock;
    if (!readLockedInstance(sessionId, &meta, &lock, problem, errorCode)) return false;
    ResourceCatalog::Kind kind = ResourceCatalog::Kind::Mod;
    ResourceCatalog::Source source = ResourceCatalog::Source::Modrinth;
    if (!kindOf(request.kind, &kind)) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentLauncherHostImpl", "认不出资源类别「%1」。")
                           .arg(request.kind);
        }
        if (errorCode != nullptr) *errorCode = QStringLiteral("invalid_arguments");
        return false;
    }
    if (!sourceOf(request.source, &source)) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentLauncherHostImpl", "认不出来源「%1」。")
                           .arg(request.source);
        }
        if (errorCode != nullptr) *errorCode = QStringLiteral("invalid_arguments");
        return false;
    }
    const QString gameVersion = m_owner->m_versionManager->instanceMinecraftVersion(lock.id);
    QString loader;
    if (kind == ResourceCatalog::Kind::Mod) {
        const VersionDisplayParts parts = m_owner->m_versionManager->displayParts(lock.id);
        loader = MainWindowViewData::loaderGroupKey(
            InstancePagesController::loaderName(parts, m_owner->m_versionManager, nullptr));
    }
    QSet<QString> installedKeys;
    bool installedKnown = false;
    if (kind == ResourceCatalog::Kind::Mod) {
        installedKeys = m_owner->installedModKeys(lock.id, &installedKnown);
    }
    const QString requestId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    const QString requestKey = QStringLiteral("agent-resources-%1").arg(requestId);
    auto connection = std::make_shared<QMetaObject::Connection>();
    *connection = QObject::connect(
        m_owner->m_resourceStore, &ResourceStore::searchFinished, m_owner,
        [done, requestKey, request, kind, installedKeys, installedKnown,
         connection](const QString &key, const ResourceCatalog::SearchResult &result) {
            if (key != requestKey) return;
            QObject::disconnect(*connection);
            AgentHostResourceSearchResult out;
            out.ok = result.ok && result.problem.isEmpty();
            out.error = out.ok ? QString()
                               : (result.problem.isEmpty()
                                      ? QCoreApplication::translate("AgentLauncherHostImpl",
                                                                    "资源搜索失败。")
                                      : result.problem);
            if (!out.ok) out.errorCode = QStringLiteral("network_error");
            for (const ResourceCatalog::Hit &hit : result.hits) {
                if (out.hits.size() >= request.limit) break;
                AgentHostResourceHit row;
                row.source = ResourceCatalog::sourceKey(hit.source);
                row.projectId = hit.projectId;
                row.title = hit.title;
                row.summary = hit.description;
                row.downloads = hit.downloads;
                row.clientSide = hit.clientSide;
                row.serverSide = hit.serverSide;
                if (kind == ResourceCatalog::Kind::Mod && installedKnown) {
                    row.installedKnown = true;
                    // 键是 `<来源>-<项目号>`（`ResourceCatalog::Hit::iconCacheId()`）：
                    // `installedModKeys()` 递回来的就是这张表，拼错了这里永远是「没装」。
                    row.installed = installedKeys.contains(hit.iconCacheId());
                }
                out.hits.append(row);
            }
            if (done) done(out);
        });
    m_owner->m_resourceStore->search(requestKey, kind, source, request.query, gameVersion,
                                     loader);
    return true;
}

bool AgentLauncherHostImpl::previewResourceInstall(
    const QString &sessionId, const AgentHostResourceInstallRequest &request,
    const ResourcePreviewCompletion &done, QString *problem, QString *errorCode) {
    if (m_owner == nullptr || m_owner->m_resourceInstall == nullptr) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentLauncherHostImpl", "资源安装还没接好。");
        }
        if (errorCode != nullptr) *errorCode = QStringLiteral("unsupported_operation");
        return false;
    }
    AgentSessionMeta meta;
    AgentInstanceLock lock;
    if (!readLockedInstance(sessionId, &meta, &lock, problem, errorCode)) return false;
    ResourceCatalog::Kind kind = ResourceCatalog::Kind::Mod;
    ResourceCatalog::Source source = ResourceCatalog::Source::Modrinth;
    if (!kindOf(request.kind, &kind) || !sourceOf(request.source, &source)) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentLauncherHostImpl", "资源参数不完整。");
        }
        if (errorCode != nullptr) *errorCode = QStringLiteral("invalid_arguments");
        return false;
    }
    ResourceInstallController::HeadlessInstallRequest install;
    install.instanceId = lock.id;
    install.kind = kind;
    install.source = source;
    install.projectId = request.projectId;
    install.versionId = request.versionId;
    install.installDependencies = request.installDependencies;
    install.ownerSessionId = sessionId;
    install.ownerSessionTitle = meta.title;
    const QString token = QUuid::createUuid().toString(QUuid::WithoutBraces);
    const auto completion = [this, done, token, sessionId, request](
                                const ResourceInstallController::HeadlessInstallResult &result) {
        AgentHostResourcePreviewResult out;
        if (!result.ok || !result.plan.has_value()) {
            out.errorCode = result.errorCode;
            out.error = result.error;
            out.installedFile = result.installedFile;
            out.suggestion = result.suggestion;
            out.unverified = result.unverified;
            if (done) done(out);
            return;
        }
        // 同一个会话只留最新一份 plan：旧卡再来点就取不到了。
        for (auto it = m_resourcePreviews.begin(); it != m_resourcePreviews.end();) {
            if (it->sessionId == sessionId && it.key() != token) {
                it = m_resourcePreviews.erase(it);
            } else {
                ++it;
            }
        }
        ResourcePreview preview;
        preview.sessionId = sessionId;
        preview.plan = *result.plan;
        m_resourcePreviews.insert(token, preview);

        out.ok = true;
        out.token = token;
        out.title = preview.plan.request.title;
        out.versionNumber = preview.plan.version.versionNumber;
        out.kind = request.kind;
        out.source = request.source;
        for (const ModDependencies::Resolved &dependency : preview.plan.dependencies) {
            out.dependencies.append({dependency.title, dependency.version.versionNumber});
        }
        out.totalSize = preview.plan.totalSize;
        out.skippedFileCount = int(preview.plan.skippedFiles.size());
        if (done) done(out);
    };
    return m_owner->m_resourceInstall->previewHeadless(install, completion, problem);
}

bool AgentLauncherHostImpl::installResource(const QString &sessionId, const QString &token,
                                            const ResourceInstallCompletion &done,
                                            QString *problem, QString *errorCode) {
    const auto found = m_resourcePreviews.find(token);
    if (m_owner == nullptr || m_owner->m_resourceInstall == nullptr ||
        found == m_resourcePreviews.end()) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentLauncherHostImpl",
                                                   "这次安装的内容已经失效，请重新发起安装。");
        }
        if (errorCode != nullptr) *errorCode = QStringLiteral("not_found");
        return false;
    }
    ResourcePreview preview = found.value();
    m_resourcePreviews.erase(found);
    AgentSessionMeta meta;
    AgentInstanceLock lock;
    if (!readLockedInstance(sessionId, &meta, &lock, problem, errorCode)) return false;
    if (lock.id != preview.plan.request.instanceId) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentLauncherHostImpl",
                                                   "会话锁定的实例已经变了，请重新发起安装。");
        }
        if (errorCode != nullptr) *errorCode = QStringLiteral("no_instance");
        return false;
    }
    const QString instanceId = lock.id;
    const QString sessionTitle = meta.title;
    const QString title = preview.plan.request.title;
    const auto completion = [this, done, preview, instanceId, sessionId, sessionTitle, title](
                                const ResourceInstallController::HeadlessInstallResult &result) {
        AgentHostResourceInstallResult out;
        out.ok = result.ok;
        out.cancelled = result.cancelled;
        out.errorCode = result.errorCode;
        out.error = result.error;
        out.title = result.title.isEmpty() ? title : result.title;
        out.versionNumber = result.versionNumber;
        QStringList added;
        QHash<QString, QString> addedHashes;
        for (const ResourceInstallController::HeadlessInstalledFile &file : result.files) {
            const QString relative = instanceRelative(instanceId, file.path);
            out.files.append(relative);
            added.append(relative);
            addedHashes.insert(relative, file.sha1);
        }
        for (const QString &path : result.skippedFiles) {
            out.skippedFiles.append(instanceRelative(instanceId, path));
        }
        for (const ModDependencies::Resolved &dependency : preview.plan.dependencies) {
            out.dependencies.append({dependency.title, dependency.version.versionNumber});
        }
        if (m_owner->m_launcherManager != nullptr) {
            out.needsRestart = m_owner->m_launcherManager->isVersionRunning(instanceId);
        }
        if (out.ok && !added.isEmpty()) {
            QString backupProblem;
            if (!AgentBackups::writeResourceInstall(instanceId, sessionId, sessionTitle, out.title,
                                                    added, addedHashes, &out.backupId,
                                                    &backupProblem)) {
                out.backupError = backupProblem;
            }
        }
        if (done) done(out);
    };
    QString why;
    if (!m_owner->m_resourceInstall->installHeadlessPlanned(preview.plan, completion, &why)) {
        if (problem != nullptr) *problem = why;
        if (errorCode != nullptr) *errorCode = QStringLiteral("unsupported_operation");
        return false;
    }
    return true;
}

void AgentLauncherHostImpl::discardResourcePreview(const QString &token) {
    m_resourcePreviews.remove(token);
}
