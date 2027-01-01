/**
 * @file AgentPlayHostImpl.cpp
 * @brief 「启动游戏」的工具接到启动器现成流程上（见 .hpp）。
 */

#include "AgentPlayHostImpl.hpp"

#include "ActivityCenterController.hpp"
#include "AgentLauncherHostImpl.hpp"
#include "DownloadQueueController.hpp"
#include "InstallPageController.hpp"
#include "PlayAfterInstall.hpp"
#include "ResourceInstallController.hpp"

#include "auth/AuthManager.hpp"

#include "MainWindow.hpp"

#include "download/DownloadManager.hpp"
#include "download/ResourceStore.hpp"
#include "download/VersionCategory.hpp"
#include "launcher/LauncherManager.hpp"
#include "manage/InstanceFiles.hpp"
#include "settings/GlobalJavaSettings.hpp"
#include "tasks/TaskManager.hpp"
#include "util/AppPaths.hpp"

#include <QComboBox>
#include <QCoreApplication>
#include <QDateTime>
#include <QFile>
#include <QJsonArray>
#include <QJsonValue>
#include <QTimer>
#include <QUuid>

#include <memory>

namespace {

// 来源的键与那一行字都在 `ResourceCatalog` 里（`sourceKey` / `sourceFromKey` /
// `sourceLabel`），这一层不另写一份。
QString sourceKeyOf(ResourceCatalog::Source source) { return ResourceCatalog::sourceKey(source); }
QString sourceTitle(ResourceCatalog::Source source) { return ResourceCatalog::sourceLabel(source); }

bool loaderKindOf(const QString &type, VersionManager::LoaderKind *out) {
    const QString key = type.trimmed().toLower();
    if (key == QLatin1String("fabric")) {
        *out = VersionManager::LoaderKind::Fabric;
        return true;
    }
    if (key == QLatin1String("forge")) {
        *out = VersionManager::LoaderKind::Forge;
        return true;
    }
    if (key == QLatin1String("neoforge")) {
        *out = VersionManager::LoaderKind::NeoForge;
        return true;
    }
    if (key == QLatin1String("quilt")) {
        *out = VersionManager::LoaderKind::Quilt;
        return true;
    }
    return false;
}

/// 整合包那一版的缓存钥匙：`(source, projectId, versionId)` 三样一起认（方案 §5.3）。
QString modpackKey(const QString &source, const QString &projectId, const QString &versionId) {
    return source + QLatin1Char('|') + projectId + QLatin1Char('|') + versionId;
}

QString loaderKey(const QString &minecraftVersion, const QString &loader) {
    return minecraftVersion.trimmed().toLower() + QLatin1Char('|') + loader.trimmed().toLower();
}

/// 加载器那一行的 `type`：显示名（NeoForge / Forge / Fabric / Quilt），认不出时原样保留。
QString loaderDisplayNameOf(const QString &loaderKeyText) {
    VersionManager::LoaderKind kind = VersionManager::LoaderKind::Fabric;
    const QString key = loaderKeyText.trimmed().toLower();
    return loaderKindOf(key, &kind) ? VersionManager::loaderDisplayName(kind) : key;
}

/// 版本名去掉与标题重复的前缀（方案 §1 #7）：最长公共前缀要落在两侧的单词边界上，
/// 切完再掐掉首尾的 `-_ `；切完什么都没剩就保留原样（`All the Mods 10-8.6` 对
/// `All the Mods 10 - ATM10` 得到 `8.6`）。
QString stripTitlePrefix(const QString &title, const QString &versionName) {
    if (title.isEmpty() || versionName.isEmpty()) return versionName;
    const QString haystack = title.toLower();
    const QString needle = versionName.toLower();
    const auto atBoundary = [](const QString &text, int at) {
        return at >= text.size() || !text.at(at).isLetterOrNumber();
    };
    int common = 0;
    while (common < haystack.size() && common < needle.size() &&
           haystack.at(common) == needle.at(common)) {
        ++common;
    }
    // 退到最近的单词边界：`Foo` 与 `Foobar 1.0` 这种不能切出半截词。
    int cut = common;
    while (cut > 0 && !(atBoundary(haystack, cut) && atBoundary(needle, cut))) --cut;
    if (cut <= 0) return versionName;
    const QString rest = versionName.mid(cut);
    const auto trimChar = [](QChar ch) {
        return ch == QLatin1Char('-') || ch == QLatin1Char('_') || ch == QLatin1Char(' ');
    };
    int begin = 0;
    int end = int(rest.size());
    while (begin < end && trimChar(rest.at(begin))) ++begin;
    while (end > begin && trimChar(rest.at(end - 1))) --end;
    const QString trimmed = rest.mid(begin, end - begin);
    return trimmed.isEmpty() ? versionName : trimmed;
}

/// 重名时给模型一个能直接问用户的候选名（方案 P11：不弹「校验并修复」）。
QString suggestedNameFor(const QString &name) {
    for (int i = 2; i <= 99; ++i) {
        const QString candidate = name + QString::number(i);
        if (!InstanceFiles::validateDirName(candidate).isEmpty()) continue;
        if (InstanceFiles::isUnfinishedImport(candidate)) continue;
        if (InstanceFiles::isUnfinishedNamedInstall(candidate)) continue;
        if (QFile::exists(AppPaths::versionJsonPath(candidate))) continue;
        return candidate;
    }
    return QString();
}

bool isLoaderChannel(const QString &version) {
    return version == QLatin1String("latest") || version == QLatin1String("stable");
}

/// 审批卡上那一行 Fabric API 的写法，与安装页那一格一致：`Fabric API 0.119.3`。
QString fabricApiRowText(const ResourceCatalog::VersionEntry &version) {
    return QStringLiteral("%1 %2").arg(FabricApi::title(),
                                       FabricApi::displayVersion(version.versionNumber));
}

}  // namespace

AgentPlayHostImpl::AgentPlayHostImpl(MainWindow *owner) : m_owner(owner) {}

bool AgentPlayHostImpl::instances(QList<AgentPlayInstanceRow> *items, QString *problem) {
    if (items != nullptr) items->clear();
    if (m_owner == nullptr || m_owner->m_agentLauncherHost == nullptr) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentPlayHostImpl", "启动器尚未就绪，无法读取实例清单。");
        }
        return false;
    }
    QList<AgentDiagnosticProjection::InstanceFacts> facts;
    QString why;
    if (!m_owner->m_agentLauncherHost->instanceList(&facts, &why)) {
        if (problem != nullptr) {
            *problem = why.isEmpty()
                           ? QCoreApplication::translate("AgentPlayHostImpl", "无法读取实例清单。")
                           : why;
        }
        return false;
    }
    // 收藏与「最近启动」的排名只有主页那份挑实例的清单里有（和弹层同一个口径）。这里的
    // recentRank 用 1 起算（1 = 最近一次），0 = 没进最近列表。
    QComboBox *combo = m_owner->m_ui->getInstalledVersionCombo();
    const QString currentId = combo != nullptr ? combo->currentData().toString() : QString();
    struct Extra {
        bool favorite = false;
        int recentRank = 0;
    };
    QHash<QString, Extra> extras;
    for (const MainWindowUI::HomePickerInstance &row :
         m_owner->currentFolderInstancePickerRows(currentId)) {
        extras.insert(row.id, Extra{row.favorite, row.recentRank >= 0 ? row.recentRank + 1 : 0});
    }
    for (const AgentDiagnosticProjection::InstanceFacts &fact : facts) {
        AgentPlayInstanceRow row;
        row.instanceId = fact.instanceId;
        row.name = fact.instanceName.isEmpty() ? fact.instanceId : fact.instanceName;
        row.minecraftVersion = fact.minecraftVersion;
        row.loaderType = fact.loaderName.trimmed().toLower();
        row.loaderVersion = fact.loaderVersion;
        const Extra extra = extras.value(fact.instanceId);
        row.favorite = extra.favorite;
        row.recentRank = extra.recentRank;
        if (items != nullptr) items->append(row);
    }
    return true;
}

bool AgentPlayHostImpl::instanceAvailable(const QString &instanceId, QString *problem) const {
    const auto unavailable = [problem](const QString &why) {
        if (problem != nullptr) *problem = why;
        return false;
    };
    if (m_owner == nullptr || m_owner->m_versionManager == nullptr) {
        return unavailable(
            QCoreApplication::translate("AgentPlayHostImpl", "启动器尚未就绪，无法启动实例。"));
    }
    const QString id = instanceId.trimmed();
    if (id.isEmpty() || id != instanceId) {
        return unavailable(QCoreApplication::translate("AgentPlayHostImpl", "缺 instanceId。"));
    }
    // 现查：已安装清单是这个目录里真有一份能启动的实例的唯一判据（不认模型给的路径）。
    if (!m_owner->m_versionManager->installedVersions().contains(id)) {
        return unavailable(QCoreApplication::translate("AgentPlayHostImpl",
                                                        "当前游戏目录里没有实例「%1」。")
                               .arg(id));
    }
    if (m_owner->installingVersionIds().contains(id)) {
        return unavailable(QCoreApplication::translate(
                               "AgentPlayHostImpl", "「%1」正在安装、导入或移动文件，暂时无法操作。")
                               .arg(id));
    }
    if (InstanceFiles::isUnfinishedImport(id)) {
        return unavailable(QCoreApplication::translate(
                               "AgentPlayHostImpl", "「%1」的整合包尚未导入完成。")
                               .arg(id));
    }
    return true;
}

bool AgentPlayHostImpl::launch(const QString &instanceId, const LaunchCompletion &done,
                               QString *problem) {
    if (!instanceAvailable(instanceId, problem)) return false;
    if (m_owner->m_launcherManager == nullptr || m_owner->m_authManager == nullptr) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentPlayHostImpl", "启动器尚未就绪，无法启动实例。");
        }
        return false;
    }
    // §3.5：没有可用账号时先走 HUD 那张登录卡（B3 的接法），登录成功后那边接着启动这个实例。
    if (!m_owner->offlineIdentity() && !m_owner->m_authManager->loggedIn()) {
        m_owner->launchFromHud(instanceId);
        QTimer::singleShot(0, m_owner, [done] {
            if (done) {
                done(false, QCoreApplication::translate(
                                "AgentPlayHostImpl",
                                "尚无可用的登录账号，已在 HUD 中打开登录；登录成功后将自动启动。"));
            }
        });
        return true;
    }
    // HUD 的「启动 <实例>」在排队之前就摆出来（同 ▷ 的环形进度，§11）；进度、结果、早退都走
    // PlayAfterInstall 那一组信号（#453）。交给模型的结果仍按下面自己判断。
    if (m_afterInstall != nullptr) m_afterInstall->expectLaunch(instanceId);
    // 排到下一轮再启动：`onStartButtonClicked()` 是同步路径（会转嵌套事件循环、可能等几分钟），
    // 不能在工具调用的栈里直接进（方案 §11 第二条）。
    QTimer::singleShot(0, m_owner, [this, instanceId, done] {
        if (m_owner == nullptr) return;
        // 只认这一次启动建出来的那条任务：`launchInstance()` 早退时（没建任务）不能把
        // 以前某次失败的原因当成这一次的。
        const QDateTime since = QDateTime::currentDateTime();
        m_owner->launchInstance(instanceId);
        if (m_afterInstall != nullptr) m_afterInstall->launchReturned(instanceId);
        bool started = false;
        for (const LauncherManager::GameSession &session : m_owner->m_launcherManager->runningGames()) {
            if (session.versionId == instanceId) {
                started = true;
                break;
            }
        }
        if (started) {
            if (done) done(true, QString());
            return;
        }
        // 早退的原因在任务中心那一项上（界面上显示的也是它），这里照抄一句。
        QString failReason;
        Tasks::TaskManager *tasks =
            m_owner->m_activityCenter != nullptr ? m_owner->m_activityCenter->tasks() : nullptr;
        if (tasks != nullptr) {
            for (const Tasks::TaskSnapshot &task : tasks->finished()) {
                if (task.kind != Tasks::TaskKind::Launch || task.targetId != instanceId) continue;
                if (task.startedAt < since) continue;  // 这一个之前的旧任务，不是这次的原因
                failReason = task.errorSummary;
                break;
            }
        }
        if (failReason.isEmpty()) {
            failReason = QCoreApplication::translate("AgentPlayHostImpl",
                                                     "启动没有完成，原因见任务中心。");
        }
        if (done) done(false, failReason);
    });
    return true;
}

QList<AgentPlayGameVersion> AgentPlayHostImpl::gameVersionList(const QString &filter,
                                                               const QString &query) const {
    QList<AgentPlayGameVersion> out;
    if (m_owner == nullptr || m_owner->m_versionManager == nullptr ||
        m_owner->m_versionManager->downloads() == nullptr) {
        return out;
    }
    const bool releaseOnly = filter == QLatin1String("release");
    const bool snapshotOnly = filter == QLatin1String("snapshot");
    for (const MinecraftVersion &version :
         m_owner->m_versionManager->downloads()->getAvailableVersions()) {
        if (releaseOnly || snapshotOnly) {
            // 判据只有一处（含愚人节版那张名单），别按 type 自己拼。
            const VersionCategory::Channel channel =
                VersionCategory::channelFor(version.id, version.type);
            if (releaseOnly && channel != VersionCategory::Channel::Release) continue;
            if (snapshotOnly && channel != VersionCategory::Channel::Snapshot) continue;
        }
        if (!query.isEmpty() && !version.id.contains(query, Qt::CaseInsensitive)) continue;
        out.append(AgentPlayGameVersion{version.id, version.type});
    }
    return out;
}

bool AgentPlayHostImpl::gameVersions(const QString &query, const QString &type,
                                     const GameVersionsCompletion &done, QString *problem) {
    if (m_owner == nullptr || m_owner->m_versionManager == nullptr) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentPlayHostImpl", "版本管理尚未就绪。");
        }
        return false;
    }
    const QString filter = type.trimmed().isEmpty() ? QStringLiteral("release") : type.trimmed();
    const QString needle = query.trimmed();
    if (!m_owner->m_versionManager->availableVersions().isEmpty()) {
        QTimer::singleShot(0, m_owner, [this, filter, needle, done] {
            if (done) done(gameVersionList(filter, needle));
        });
        return true;
    }
    // 清单还没拉过：触发一次，回来再答（这一发在引擎那边一直是 Pending）。
    auto answered = std::make_shared<bool>(false);
    auto connection = std::make_shared<QMetaObject::Connection>();
    *connection = QObject::connect(m_owner->m_versionManager, &VersionManager::versionsFetched,
                                   m_owner,
                                   [this, filter, needle, done, answered, connection](const QStringList &) {
                                       if (*answered) return;
                                       *answered = true;
                                       QObject::disconnect(*connection);
                                       if (done) done(gameVersionList(filter, needle));
                                   });
    m_owner->m_versionManager->fetchAvailableVersions();
    return true;
}

bool AgentPlayHostImpl::loaderVersions(const QString &minecraftVersion, const QString &loader,
                                       const LoaderVersionsCompletion &done, QString *problem) {
    if (m_owner == nullptr || m_owner->m_versionManager == nullptr) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentPlayHostImpl", "版本管理尚未就绪。");
        }
        return false;
    }
    const QString game = minecraftVersion.trimmed();
    VersionManager::LoaderKind kind = VersionManager::LoaderKind::Fabric;
    if (game.isEmpty() || !loaderKindOf(loader, &kind)) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentPlayHostImpl",
                                                    "缺少 minecraftVersion，或无法识别加载器。");
        }
        return false;
    }
    // 走 `VersionManager` 的异步一回一答（`AgentLauncherHost::loaderVersions` 会开嵌套事件循环，
    // 这一层不许 —— 方案 §5.1）。
    const QString cacheKey = loaderKey(game, loader);
    auto answered = std::make_shared<bool>(false);
    auto connection = std::make_shared<QMetaObject::Connection>();
    *connection = QObject::connect(
        m_owner->m_versionManager, &VersionManager::loaderVersionsFetched, m_owner,
        [this, done, game, kind, cacheKey, answered, connection](
            const QString &gameVersion, VersionManager::LoaderKind fetched, bool success,
            const LoaderMeta::LoaderVersionList &list, const QString &error) {
            if (*answered || fetched != kind || gameVersion != game) return;
            *answered = true;
            QObject::disconnect(*connection);
            QStringList versions;
            QList<bool> stable;
            QString failure;
            if (success) {
                for (const LoaderMeta::LoaderVersionEntry &entry : list) {
                    versions.append(entry.version);
                    stable.append(entry.stable);
                }
                m_loaderVersionsCache.insert(cacheKey, versions);
            } else {
                // 没查到 ≠ 一个都没有：把原因交回去，由引擎按工具失败回模型。
                failure = error.isEmpty()
                              ? QCoreApplication::translate("AgentPlayHostImpl",
                                                            "加载器版本列表获取失败。")
                              : error;
            }
            if (done) done(versions, stable, failure);
        });
    m_owner->m_versionManager->requestLoaderVersions(game, kind);
    return true;
}

bool AgentPlayHostImpl::searchModpacks(const QString &query, const QString &minecraftVersion,
                                       const QString &loader, const QString &source, int limit,
                                       const HitsCompletion &done, QString *problem) {
    ResourceCatalog::Source src = ResourceCatalog::Source::Modrinth;
    if (!ResourceCatalog::sourceFromKey(source, &src)) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentPlayHostImpl", "无法识别来源「%1」。")
                           .arg(source);
        }
        return false;
    }
    if (m_owner == nullptr || m_owner->m_resourceStore == nullptr) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentPlayHostImpl", "资源搜索尚未就绪。");
        }
        return false;
    }
    // 钥匙自己起：`ResourceCatalog::searchRequestKey()` 那把是下载页的，撞上会互相取消。
    const QString requestKey =
        QStringLiteral("play-modpack-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
    auto connection = std::make_shared<QMetaObject::Connection>();
    *connection = QObject::connect(
        m_owner->m_resourceStore, &ResourceStore::searchFinished, m_owner,
        [this, done, requestKey, limit, connection](const QString &key,
                                                    const ResourceCatalog::SearchResult &result) {
            if (key != requestKey) return;
            QObject::disconnect(*connection);
            QList<AgentPlayHit> hits;
            for (const ResourceCatalog::Hit &hit : result.hits) {
                if (hits.size() >= limit) break;
                AgentPlayHit row;
                row.source = sourceKeyOf(hit.source);
                row.projectId = hit.projectId;
                row.title = hit.title;
                row.summary = hit.description;
                row.downloads = hit.downloads;
                row.gameVersions = hit.gameVersions;
                row.loaders = hit.loaders();
                row.iconId = hit.iconCacheId();
                hits.append(row);
                const QString hitKey = row.source + QLatin1Char('|') + hit.projectId;
                m_modpackTitles.insert(hitKey, hit.title);
                // 整条 hit 存一份（键是"这一条是哪个资源"），装整合包时实例图标就取它的
                // `iconCacheId()`（方案 §1 #13）。和下载页那条路同一个做法：命中之后先记进
                // `m_resourceHits`，再请求图标 —— logo 在下载整合包的同时就开始取，通常远早
                // 于导入结束；取不到时退回包内图标，再不行是默认方块。
                m_modpackHits.insert(hitKey, hit);
                if (m_owner != nullptr) {
                    m_owner->m_resourceHits.insert(hit.iconCacheId(), hit);
                    m_owner->m_resourceStore->requestIcon(hit);
                }
            }
            if (done) done(hits);
        });
    m_owner->m_resourceStore->search(requestKey, ResourceCatalog::Kind::Modpack, src, query,
                                     minecraftVersion.trimmed(), loader);
    return true;
}

bool AgentPlayHostImpl::modpackVersions(const QString &source, const QString &projectId,
                                        const QString &minecraftVersion,
                                        const VersionListCompletion &done, QString *problem) {
    ResourceCatalog::Source src = ResourceCatalog::Source::Modrinth;
    const QString project = projectId.trimmed();
    if (!ResourceCatalog::sourceFromKey(source, &src) || project.isEmpty()) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentPlayHostImpl",
                                                    "缺 source 或 projectId。");
        }
        return false;
    }
    if (m_owner == nullptr || m_owner->m_resourceStore == nullptr) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentPlayHostImpl", "资源搜索尚未就绪。");
        }
        return false;
    }
    const QString requestKey =
        QStringLiteral("play-versions-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
    const QString sourceKey = sourceKeyOf(src);
    auto connection = std::make_shared<QMetaObject::Connection>();
    *connection = QObject::connect(
        m_owner->m_resourceStore, &ResourceStore::versionsFinished, m_owner,
        [this, done, requestKey, sourceKey, project, connection](
            const QString &key, const QList<ResourceCatalog::VersionEntry> &versions,
            const QString &) {
            if (key != requestKey) return;
            QObject::disconnect(*connection);
            QList<AgentPlayVersionEntry> out;
            for (const ResourceCatalog::VersionEntry &version : versions) {
                // 完整的 VersionEntry（带下载地址）只留在这一层（方案 §5.3）。
                m_modpackVersionsCache.insert(modpackKey(sourceKey, project, version.id), version);
                AgentPlayVersionEntry row;
                row.versionId = version.id;
                row.name = version.name;
                row.versionNumber = version.versionNumber;
                row.gameVersions = version.gameVersions;
                row.loaders = version.loaders;
                const ResourceCatalog::FileEntry *file = version.primaryFile();
                row.fileSize = file != nullptr ? file->size : -1;
                row.published = version.datePublished;
                out.append(row);
            }
            if (done) done(out);
        });
    m_owner->m_resourceStore->fetchVersions(requestKey, project, src, minecraftVersion.trimmed());
    return true;
}

bool AgentPlayHostImpl::planInstall(const QJsonObject &args, InstallPlan *plan,
                                    QJsonObject *rows) const {
    const auto fail = [rows](const QString &message) {
        if (rows != nullptr) rows->insert(QStringLiteral("error"), message);
        return false;
    };
    if (m_owner == nullptr || m_owner->m_versionManager == nullptr) {
        return fail(QCoreApplication::translate("AgentPlayHostImpl", "启动器尚未就绪。"));
    }
    plan->kind = args.value(QStringLiteral("kind")).toString();
    plan->name = args.value(QStringLiteral("instanceName")).toString().trimmed();
    plan->gameVersion = args.value(QStringLiteral("minecraftVersion")).toString().trimmed();
    if (rows != nullptr) {
        rows->insert(QStringLiteral("instanceName"), plan->name);
        // 账号就绪与否与装什么无关，先写在这一行；不拦安装（方案 §1 #2）。
        const QString account = accountNotice();
        if (!account.isEmpty()) rows->insert(QStringLiteral("account"), account);
    }

    // ---- 名字：与安装页那条路同一份判据（`enqueueInstall()` 里也是这几道）----
    QString invalid = InstanceFiles::validateDirName(plan->name);
    if (invalid.isEmpty() && m_owner->m_downloadQueue != nullptr) {
        invalid = m_owner->m_downloadQueue->reservationProblem(plan->name);
    }
    if (!invalid.isEmpty()) return fail(invalid);
    const bool unfinishedNamed = InstanceFiles::isUnfinishedNamedInstall(plan->name);
    if (!unfinishedNamed && InstanceFiles::isUnfinishedImport(plan->name)) {
        return fail(QCoreApplication::translate(
                        "AgentPlayHostImpl",
                        "「%1」中有未完成的整合包导入记录，请更换名称，或重新导入原整合包。")
                        .arg(plan->name));
    }
    if (unfinishedNamed || QFile::exists(AppPaths::versionJsonPath(plan->name))) {
        // P11：不弹「校验并修复」，回错误并给一个候选名，由模型再问用户。
        const QString suggestion = suggestedNameFor(plan->name);
        if (rows != nullptr && !suggestion.isEmpty()) {
            rows->insert(QStringLiteral("suggestedName"), suggestion);
        }
        return fail(QCoreApplication::translate("AgentPlayHostImpl",
                                                 "实例「%1」已存在，请换一个名称。")
                        .arg(plan->name));
    }

    if (plan->kind == QLatin1String("modpack")) {
        const QJsonObject modpack = args.value(QStringLiteral("modpack")).toObject();
        const QString projectId = modpack.value(QStringLiteral("projectId")).toString().trimmed();
        const QString versionId = modpack.value(QStringLiteral("versionId")).toString().trimmed();
        if (!ResourceCatalog::sourceFromKey(modpack.value(QStringLiteral("source")).toString(),
                                             &plan->source) ||
            projectId.isEmpty() || versionId.isEmpty()) {
            return fail(QCoreApplication::translate(
                "AgentPlayHostImpl", "整合包参数不完整：需要 source、projectId 与 versionId。"));
        }
        const auto cached =
            m_modpackVersionsCache.constFind(modpackKey(sourceKeyOf(plan->source), projectId, versionId));
        if (cached == m_modpackVersionsCache.constEnd()) {
            // 下载地址不经过模型：不在缓存里就不装（方案 §5.3）。
            return fail(QCoreApplication::translate(
                "AgentPlayHostImpl",
                "该整合包版本不在本次会话的缓存中：请先查询版本列表，再从中选择。"));
        }
        plan->modpack = cached.value();
        const QString projectTitleKey =
            sourceKeyOf(plan->source) + QLatin1Char('|') + projectId;
        plan->modpackTitle = m_modpackTitles.value(projectTitleKey, projectId);
        // 实例图标用项目 logo：搜到的那条 hit 上记着图标身份（方案 §1 #13）。
        plan->modpackProject = m_modpackHits.value(projectTitleKey);
        plan->modpackProject.source = plan->source;
        plan->modpackProject.projectId = projectId;
        plan->iconId = plan->modpackProject.iconCacheId();
        const ResourceCatalog::FileEntry *file = plan->modpack.primaryFile();
        plan->downloadSize = file != nullptr ? file->size : 0;
        if (rows != nullptr) {
            // 卡片上的那几项：键与写法照方案 §1 #7 那张表（卡片整块交给引擎的 `play` 对象）。
            const QString gameVersionText = !plan->gameVersion.isEmpty()
                                                ? plan->gameVersion
                                                : (plan->modpack.gameVersions.isEmpty()
                                                       ? QString()
                                                       : plan->modpack.gameVersions.constFirst());
            if (!gameVersionText.isEmpty()) {
                rows->insert(QStringLiteral("minecraftVersion"), gameVersionText);
            }
            if (!plan->modpack.loaders.isEmpty()) {
                // 加载器用显示名（NeoForge / Forge / Fabric / Quilt）；整合包不知道具体的
                // 加载器版本，`version` 留空。
                rows->insert(QStringLiteral("loader"),
                             QJsonObject{{QStringLiteral("type"),
                                          loaderDisplayNameOf(plan->modpack.loaders.constFirst())},
                                         {QStringLiteral("version"), QString()}});
            }
            const QString versionName = plan->modpack.versionNumber.isEmpty()
                                            ? plan->modpack.name
                                            : plan->modpack.versionNumber;
            rows->insert(QStringLiteral("modpack"), plan->modpackTitle);
            const QString versionLabel = stripTitlePrefix(plan->modpackTitle, versionName);
            if (!versionLabel.isEmpty()) {
                rows->insert(QStringLiteral("modpackVersion"), versionLabel);
            }
            rows->insert(QStringLiteral("source"), sourceTitle(plan->source));
            // 字节数，不是「196.3 MB」这种串：卡片自己按宽度格式化，我们拿不到总下载量。
            if (plan->downloadSize > 0) {
                rows->insert(QStringLiteral("downloadSize"), double(plan->downloadSize));
            }
        }
        return true;
    }

    // ---- 原版 / 加载器：原版号必须在线清单认得出来（清单没拉过时按长相兜底）----
    if (plan->kind != QLatin1String("vanilla") && plan->kind != QLatin1String("loader")) {
        return fail(QCoreApplication::translate("AgentPlayHostImpl",
                                                 "kind 只能是 vanilla、loader 或 modpack。"));
    }
    if (plan->gameVersion.isEmpty()) {
        return fail(QCoreApplication::translate("AgentPlayHostImpl", "缺 minecraftVersion。"));
    }
    const QList<MinecraftVersion> known =
        m_owner->m_versionManager->downloads() != nullptr
            ? m_owner->m_versionManager->downloads()->getAvailableVersions()
            : QList<MinecraftVersion>();
    if (!VersionManager::isKnownGameVersion(plan->gameVersion, known)) {
        return fail(QCoreApplication::translate("AgentPlayHostImpl", "在线版本清单里没有「%1」。")
                        .arg(plan->gameVersion));
    }
    if (rows != nullptr) rows->insert(QStringLiteral("minecraftVersion"), plan->gameVersion);

    if (plan->kind == QLatin1String("loader")) {
        const QJsonObject loader = args.value(QStringLiteral("loader")).toObject();
        plan->loaderType = loader.value(QStringLiteral("type")).toString().trimmed().toLower();
        plan->loaderVersion = loader.value(QStringLiteral("version")).toString().trimmed();
        if (!loaderKindOf(plan->loaderType, &plan->loaderKind) || plan->loaderVersion.isEmpty()) {
            return fail(QCoreApplication::translate(
                "AgentPlayHostImpl", "加载器参数不完整：需要 type 与 version。"));
        }
        plan->withLoader = true;
        if (!isLoaderChannel(plan->loaderVersion)) {
            const QStringList knownVersions =
                m_loaderVersionsCache.value(loaderKey(plan->gameVersion, plan->loaderType));
            if (!knownVersions.contains(plan->loaderVersion)) {
                return fail(QCoreApplication::translate(
                                "AgentPlayHostImpl",
                                "「%1 %2」不在 %3 的加载器版本列表里：先查一次 play.loaderVersions。")
                                .arg(plan->loaderType, plan->loaderVersion, plan->gameVersion));
            }
        }
        // 装 Fabric 时与安装页的默认一致：带上当前游戏版本下的 Fabric API 默认版
        // （版本列表由 `validateInstall()` 那一发查回来记在这儿；查不到就不带）。
        if (plan->loaderKind == VersionManager::LoaderKind::Fabric) {
            const QList<ResourceCatalog::VersionEntry> fabricVersions =
                m_fabricApiVersions.value(plan->gameVersion);
            const int index = FabricApi::defaultVersionIndex(fabricVersions);
            if (index >= 0) {
                plan->fabricApi = fabricVersions.at(index);
                if (rows != nullptr) {
                    rows->insert(QStringLiteral("fabricApi"), fabricApiRowText(*plan->fabricApi));
                }
            }
        }
        if (rows != nullptr) {
            // 用户点名的那一版照原样写（`latest` / `stable` 也照写），`type` 用显示名。
            rows->insert(QStringLiteral("loader"),
                         QJsonObject{{QStringLiteral("type"),
                                      VersionManager::loaderDisplayName(plan->loaderKind)},
                                     {QStringLiteral("version"), plan->loaderVersion}});
        }
    }
    return true;
}

void AgentPlayHostImpl::deliverValidation(const InstallValidationCompletion &done, bool ok,
                                          const QJsonObject &rows) {
    if (!done) return;
    if (m_owner == nullptr) {
        done(ok, rows);
        return;
    }
    QTimer::singleShot(0, m_owner, [done, ok, rows] {
        if (done) done(ok, rows);
    });
}

void AgentPlayHostImpl::requestFabricApiVersions(const QString &gameVersion,
                                                 const FabricApiVersionsCompletion &done) {
    using Versions = QList<ResourceCatalog::VersionEntry>;
    if (m_owner == nullptr) {
        if (done) done(Versions());
        return;
    }
    if (m_fabricApiVersions.contains(gameVersion)) {
        const Versions cached = m_fabricApiVersions.value(gameVersion);
        QTimer::singleShot(0, m_owner, [done, cached] {
            if (done) done(cached);
        });
        return;
    }
    if (m_owner->m_resourceStore == nullptr) {
        if (done) done(Versions());
        return;
    }
    // 和安装页那条路同一个请求（`FabricApi::modrinthProjectId()`，按游戏版本过滤），只是钥匙
    // 分开：同一把钥匙的第二发会把页面那一发的回复顶掉。
    const QString requestKey = FabricApi::hudRequestKey(gameVersion);
    auto connection = std::make_shared<QMetaObject::Connection>();
    *connection = QObject::connect(
        m_owner->m_resourceStore, &ResourceStore::versionsFinished, m_owner,
        [this, gameVersion, requestKey, done, connection](
            const QString &key, const QList<ResourceCatalog::VersionEntry> &versions,
            const QString &problem) {
            if (key != requestKey) return;
            QObject::disconnect(*connection);
            // 失败与空表同一条路：不写这一行、照样装（与安装页「列表没回来就不带」一致）。
            // 只缓存成功的结果：失败这一发不记，下次同一游戏版本还会重新查；成功但列表为空
            // 照样缓存（= 这个版本确实没有 Fabric API，不用再问）。
            const Versions result = problem.isEmpty() ? versions : Versions();
            if (problem.isEmpty()) m_fabricApiVersions.insert(gameVersion, result);
            if (done) done(result);
        });
    m_owner->m_resourceStore->fetchVersions(requestKey, FabricApi::modrinthProjectId(),
                                            ResourceCatalog::Source::Modrinth, gameVersion,
                                            QStringLiteral("fabric"));
}

QString AgentPlayHostImpl::accountNotice() const {
    if (m_owner == nullptr) return QString();
    // 就绪的判据与启动那条路一致（`AgentPlayHostImpl::launch()` / `LaunchController`）：
    // 离线账号在场，或者登录着并且没有"需要重新登录"的标记。
    if (m_owner->offlineIdentity()) return QString();
    AuthManager *auth = m_owner->m_authManager;
    if (auth == nullptr) {
        return QCoreApplication::translate("AgentPlayHostImpl", "未登录，安装完成后需登录才能启动");
    }
    if (auth->loggedIn() && !auth->needsRelogin()) return QString();
    return auth->needsRelogin()
               ? QCoreApplication::translate("AgentPlayHostImpl", "登录已过期，安装完成后需重新登录才能启动")
               : QCoreApplication::translate("AgentPlayHostImpl", "未登录，安装完成后需登录才能启动");
}

void AgentPlayHostImpl::requestJavaRow(const QString &gameVersion, const QJsonObject &rows,
                                       const InstallRowsCompletion &done) {
    if (m_owner == nullptr || m_owner->m_versionManager == nullptr ||
        m_owner->m_javaSettings == nullptr || gameVersion.trimmed().isEmpty()) {
        if (done) done(rows);
        return;
    }
    VersionManager *versions = m_owner->m_versionManager;
    // 这一行要的只有版本 json 里的 `javaVersion.majorVersion`：手上已经有就直接算，不联网。
    const auto javaLine = [this](const QJsonObject &json) -> QString {
        if (json.isEmpty()) return QString();
        const int requiredMajor =
            qMax(8, json.value(QStringLiteral("javaVersion"))
                         .toObject()
                         .value(QStringLiteral("majorVersion"))
                         .toInt(8));
        if (requiredMajor <= 0 || m_owner == nullptr || m_owner->m_javaSettings == nullptr) {
            return QString();
        }
        // 判据与安装那条路同一个（`ImportController::resolveInstallerJavaForPack()`）：
        // 本机没有够新的 Java 时，装的时候会走自动下载，卡上提前说一句。
        QString installerJava;
        QString reason;
        if (GlobalJavaSettings::installerJavaFor(requiredMajor, m_owner->m_javaSettings->javaPath(),
                                                 &installerJava, &reason)) {
            return QString();
        }
        return QCoreApplication::translate("AgentPlayHostImpl", "将自动下载 Java %1").arg(requiredMajor);
    };
    const QJsonObject cachedJson = versions->getVersionJson(gameVersion);
    if (!cachedJson.isEmpty()) {
        QJsonObject out = rows;
        const QString line = javaLine(cachedJson);
        if (!line.isEmpty()) out.insert(QStringLiteral("java"), line);
        if (done) done(out);
        return;
    }
    // 在线清单里都没有这个版本时问也问不出来（`fetchVersionJson()` 只认清单里的 id），
    // 直接不写这一行 —— 卡片不该为了一个补充说明停在这里。
    if (!versions->availableVersions().contains(gameVersion)) {
        if (done) done(rows);
        return;
    }
    // 一次问一答：先把结果备住，超时与回调谁先到算谁（迟到的那个直接丢掉）。
    struct Probe {
        bool answered = false;
        QJsonObject rows;
    };
    auto probe = std::make_shared<Probe>();
    probe->rows = rows;
    // 15 秒上限：读不到版本信息就不写这一行，装的时候照样会自动处理（方案 §1 #3）。
    QTimer::singleShot(15000, m_owner, [probe, done] {
        if (probe->answered) return;
        probe->answered = true;
        if (done) done(probe->rows);
    });
    m_owner->m_versionManager->inspectVersionDetails(
        gameVersion.trimmed(), m_owner, [this, probe, done, javaLine](const QJsonObject &json) {
            if (probe->answered) return;
            probe->answered = true;
            QJsonObject out = probe->rows;
            // 拿不到版本信息就不写：那一行只是提前说一声，不参与判断。
            const QString line = javaLine(json);
            if (!line.isEmpty()) out.insert(QStringLiteral("java"), line);
            if (done) done(out);
        });
}

bool AgentPlayHostImpl::validateInstall(const QJsonObject &args,
                                        const InstallValidationCompletion &done, QString *problem) {
    Q_UNUSED(problem);  // 校验本身都开得起来；不合格走 `done(false, rows)`
    InstallPlan plan;
    QJsonObject rows;
    if (!planInstall(args, &plan, &rows)) {
        deliverValidation(done, false, rows);
        return true;
    }
    // 卡片上的「Java」那一行：整合包与带加载器的版本各按自己的游戏版本现读一次。
    // 读完（或等超时）之后才把卡交出去，所以这一发是异步的。
    const QString javaProbeVersion = [&plan] {
        if (!plan.gameVersion.isEmpty()) return plan.gameVersion;
        return plan.modpack.gameVersions.isEmpty() ? QString() : plan.modpack.gameVersions.constFirst();
    }();
    const bool needsJavaRow = plan.kind == QLatin1String("modpack") || plan.withLoader;
    const auto deliverWithJava = [this, done, needsJavaRow, javaProbeVersion](const QJsonObject &current) {
        if (!needsJavaRow) {
            deliverValidation(done, true, current);
            return;
        }
        requestJavaRow(javaProbeVersion, current,
                       [this, done](const QJsonObject &finished) { deliverValidation(done, true, finished); });
    };
    if (plan.withLoader && plan.loaderKind == VersionManager::LoaderKind::Fabric) {
        // 装 Fabric：先查一次 Fabric API 的版本列表，默认版填进审批卡（要联网，所以结果走
        // `done`；这一层不开嵌套事件循环）。
        requestFabricApiVersions(
            plan.gameVersion, [this, rows, deliverWithJava](const QList<ResourceCatalog::VersionEntry> &versions) {
                QJsonObject out = rows;
                const int index = FabricApi::defaultVersionIndex(versions);
                if (index >= 0) {
                    out.insert(QStringLiteral("fabricApi"), fabricApiRowText(versions.at(index)));
                }
                deliverWithJava(out);
            });
        return true;
    }
    deliverWithJava(rows);
    return true;
}

void AgentPlayHostImpl::deliverLater(const InstallCompletion &done, const QJsonObject &result) {
    if (!done) return;
    QTimer::singleShot(0, m_owner, [done, result] {
        if (done) done(result);
    });
}

bool AgentPlayHostImpl::install(const QJsonObject &args, const QString &iconId,
                                const InstallCompletion &done, QString *problem) {
    // 批准之后再核一遍：从弹卡到点「安装并启动」之间可能有人建了同名实例。
    InstallPlan plan;
    QJsonObject rows;
    if (!planInstall(args, &plan, &rows)) {
        if (problem != nullptr) *problem = rows.value(QStringLiteral("error")).toString();
        return false;
    }
    if (plan.kind == QLatin1String("modpack")) {
        if (m_owner->m_resourceInstall == nullptr) {
            if (problem != nullptr) {
                *problem = QCoreApplication::translate("AgentPlayHostImpl", "整合包安装尚未就绪。");
            }
            return false;
        }
        QString why;
        const QString title = plan.modpackTitle.isEmpty() ? plan.modpack.name : plan.modpackTitle;
        // 实例图标：引擎从搜到的那条 hit 带回来的图标身份优先，宿主自己记着的那条兜底
        // （方案 §1 #13 —— 以前这里传的是空串，所以智能体装的整合包没有图标）。
        const QString coverId = !iconId.isEmpty() ? iconId : plan.iconId;
        const Tasks::TaskId taskId = m_owner->m_resourceInstall->installModpackConfirmed(
            title, plan.modpack, plan.name, coverId, &why, plan.modpackProject);
        if (taskId == Tasks::invalidTaskId()) {
            if (problem != nullptr) *problem = why;
            return false;
        }
        if (m_afterInstall != nullptr) m_afterInstall->watch(taskId, plan.name);
        deliverLater(done, QJsonObject{{QStringLiteral("queued"), true},
                                       {QStringLiteral("taskId"), double(taskId)},
                                       {QStringLiteral("instanceName"), plan.name},
                                       {QStringLiteral("waiting"), false}});
        return true;
    }

    if (m_owner->m_installPage == nullptr) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentPlayHostImpl", "安装页尚未就绪。");
        }
        return false;
    }
    InstallPageController::InstallRequest request;
    request.name = plan.name;
    request.gameVersion = plan.gameVersion;
    if (plan.withLoader) {
        request.loaderIndex = VersionManager::loaderIndexForKind(plan.loaderKind);
        if (request.loaderIndex < 0) {
            if (problem != nullptr) {
                *problem = QCoreApplication::translate("AgentPlayHostImpl", "无法识别加载器「%1」。")
                               .arg(plan.loaderType);
            }
            return false;
        }
        // 频道键（latest / stable）交给数据层按稳定档挑；具体版本号原样钉住。
        request.pinnedLoaderVersion = isLoaderChannel(plan.loaderVersion) ? QString()
                                                                         : plan.loaderVersion;
        // Fabric API 的默认版：`validateInstall()` 查回来的那一版（没查到就不带）。
        // B4 的 `enqueueInstall()` 认「`fabricApi` 有值、`instanceFiles` 空」，自己算文件。
        request.fabricApi = plan.fabricApi;
    }
    QString why;
    bool waiting = false;
    const Tasks::TaskId taskId =
        m_owner->m_installPage->enqueueInstall(request, &why, &waiting, nullptr);
    if (taskId == Tasks::invalidTaskId()) {
        if (problem != nullptr) *problem = why;
        return false;
    }
    if (m_afterInstall != nullptr) m_afterInstall->watch(taskId, plan.name);
    deliverLater(done, QJsonObject{{QStringLiteral("queued"), true},
                                   {QStringLiteral("taskId"), double(taskId)},
                                   {QStringLiteral("instanceName"), plan.name},
                                   {QStringLiteral("waiting"), waiting}});
    return true;
}
