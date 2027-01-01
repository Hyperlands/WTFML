/**
 * @file PresetModInstaller.cpp
 * @brief 编排模组预设的身份反查、计划确认、下载和部署。
 */

#include "PresetModInstaller.hpp"
#include <QCoreApplication>
#include "PresetWriteLock.hpp"
#include "PresetCompatibility.hpp"
#include "download/DownloadManager.hpp"
#include "download/ModDependencies.hpp"
#include "download/ResourceStore.hpp"
#include "operations/UpgradeModPreflight.hpp"
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSaveFile>
#include <QTimer>
#include <QRegularExpression>
#include <QJsonDocument>
#include <QFutureWatcher>
#include <QtConcurrent/QtConcurrentRun>
#include "manage/InstanceIconLookup.hpp"
#include "util/AppPaths.hpp"
#include "util/DirectorySessionLock.hpp"
#include "controllers/DownloadBatchController.hpp"
#include "controllers/ActivityCenterController.hpp"
#include "download/DownloadCheckpoint.hpp"
#include "PresetModTargets.hpp"
#include <algorithm>

namespace Presets {
namespace {
bool redirected(const QString &path) {
    const QFileInfo info(path);
    return info.isSymLink() || info.isJunction();
}
QSet<QString> failingParents(const QList<ModInstallRow> &rows, QSet<QString> failed) {
    for (int pass = 0; pass < rows.size(); ++pass) {
        bool changed = false;
        for (const auto &row : rows) {
            if (failed.contains(row.key)) continue;
            for (const auto &dependency : row.version.dependencies)
                if (dependency.required() && failed.contains(row.reference.platform + QLatin1Char(':') + dependency.projectId)) {
                    failed.insert(row.key); changed = true; break;
                }
        }
        if (!changed) break;
    }
    return failed;
}
}
PresetModInstaller::PresetModInstaller(QObject *parent, ResourceStore *store) : QObject(parent), m_store(store) {}
PresetModInstaller::~PresetModInstaller() {
    if (m_recovery) m_recovery->shutdown();
    m_scanCancel->store(true, std::memory_order_relaxed);
}

void PresetModInstaller::setRecovery(ActivityCenterController *activity, Tasks::TaskId id, const QJsonObject &intent) {
    m_activity = activity; m_taskId = id; m_continuation = intent;
}
bool PresetModInstaller::pauseDownload() {
    if (m_done || !m_recovery || m_phase != "download" || !m_recovery->pause(m_taskId)) return false;
    if (m_deadline) { m_remainingMs = qMax(1, m_deadline->remainingTime()); m_deadline->stop(); }
    return true;
}
bool PresetModInstaller::resumeDownload() {
    if (m_done || !m_recovery || m_phase != "download" || m_resumeScanActive ||
        !m_download || !m_download->batchPaused()) return false;
    const auto root = m_root;
    const auto expected = m_continuation.value("modTargets").toObject();
    if (expected.isEmpty()) return false;
    m_resumeScanActive = true;
    const auto token = m_activity ? m_activity->tasks()->snapshot(m_taskId).recoveryToken : QString();
    if (m_activity) {
        m_activity->tasks()->setDetail(m_taskId, tr("正在后台检查模组目录，完成后恢复文件下载。"));
        m_activity->tasks()->setRecovery(m_taskId, token, false, tr("正在检查模组目录。"));
    }
    auto *watcher = new QFutureWatcher<QJsonObject>(this);
    connect(watcher, &QFutureWatcher<QJsonObject>::finished, this, [this, watcher, root, expected, token] {
        const auto current = watcher->result();
        watcher->deleteLater();
        m_resumeScanActive = false;
        if (m_done || m_scanCancel->load(std::memory_order_relaxed)) return;
        if (root != m_root || m_phase != "download" || current.isEmpty() || current != expected ||
            (m_running && m_running()) || (m_planCurrent && !m_planCurrent())) {
            if (m_activity) {
                m_activity->tasks()->setDetail(m_taskId, tr("模组目录或实例状态已被外部修改，请取消并重新预览。"));
                m_activity->tasks()->setRecovery(m_taskId, token, false, tr("请取消并重新预览。"));
            }
            return;
        }
        if (m_activity) m_activity->tasks()->setRecovery(m_taskId, token, true);
        if (m_recovery->resume(m_taskId) && m_deadline) m_deadline->start(m_remainingMs);
    });
    watcher->setFuture(QtConcurrent::run([root, cancel = m_scanCancel] {
        return Presets::snapshotModTargets(root, cancel.get());
    }));
    return true;
}
QString PresetModInstaller::stagedPath(int index) const {
    const auto &file = m_downloadRows.at(index).file;
    const auto hash = file.sha1.toLower();
    static const QRegularExpression sha1Pattern(QStringLiteral("\\A[0-9a-f]{40}\\z"));
    // 按 SHA-1 共用暂存文件，每一行仍须独立通过文件名和地址校验。
    if (!sha1Pattern.match(hash).hasMatch() || !DownloadCheckpoint::validUrl(file.url) ||
        file.filename != QFileInfo(file.filename).fileName() || file.filename.contains(QLatin1Char('\\')) ||
        file.filename.contains(QLatin1Char(':')) || !file.filename.endsWith(QStringLiteral(".jar"), Qt::CaseInsensitive)) {
        return {};
    }
    return m_stage->filePath(hash + QStringLiteral(".jar"));
}

void PresetModInstaller::start(const QList<ModReference> &references, const QString &root,
    const QString &gameVersion, const QString &loader, const QString &apiKey,
    std::function<bool()> running, std::function<void(Result)> completed) {
    m_root = root;
    m_running = std::move(running);
    m_completed = std::move(completed);
    if (!QDir::isAbsolutePath(root) || !QFileInfo(root).isDir() || redirected(root)) {
        finish(tr("目标实例目录不可用，未开始应用。")); return;
    }
    if (!m_planOnly) {
        QString writeProblem;
        m_writeLock = acquirePresetWrite(root, &writeProblem);
        if (!m_writeLock) {
            // The owning run's report must not be overwritten by a rejected contender.
            m_root.clear(); finish(writeProblem); return;
        }
    }
    m_request.gameVersion = gameVersion;
    m_request.loader = normalizeCompatibilityLoader(loader);
    for (const auto &ref : references) {
        ModResolveInput input;
        input.reference = ref;
        input.reference.loader = normalizeCompatibilityLoader(ref.loader);
        if ((!ref.gameVersion.isEmpty() && ref.gameVersion != gameVersion) ||
            (!ref.loader.isEmpty() && input.reference.loader != m_request.loader)) {
            input.queried = true;
            input.queryFailed = true;
            input.queryProblem = tr("预设限定的游戏版本或加载器与目标实例不符，未查询其他版本替代。");
            m_answers.insert(ref.key(), input);
        } else if ((!ref.versionId.isEmpty() || (m_planOnly && m_allowUnlockedPreview)) &&
                   !ref.key().isEmpty() && !m_answers.contains(ref.key())) {
            // 没有依赖数组的答复不能当作「没有前置」。实际安装只复用指定的那一版。
            const auto version = m_previewVersions.constFind(ref.key());
            if (version != m_previewVersions.cend() && version->projectId == ref.projectId &&
                (ref.versionId.isEmpty() || version->id == ref.versionId) && version->dependencyMetadataKnown &&
                UpgradeModPreflight::matchesRelease(*version, gameVersion, m_request.loader)) {
                if (m_answers.size() >= 256) {
                    finish(tr("模组前置超过本次安全检查上限（256 项）。"));
                    return;
                }
                input.queried = true;
                input.versions.append(*version);
                m_answers.insert(ref.key(), input);
                if (ref.versionId.isEmpty()) m_tentativePreviews.insert(ref.key());
            }
        }
        m_request.references.append(input);
    }
    m_previewVersions.clear();
    if (references.isEmpty()) { m_result.ok = true; finish(); return; }
    if (gameVersion.isEmpty() || m_request.loader.isEmpty()) {
        finish(tr("无可确认的游戏版本或模组加载器，未下载模组。")); return;
    }
    if (!m_store) m_store = new ResourceStore(this);
    m_store->setCurseForgeApiKey(apiKey);
    connect(m_store, &ResourceStore::modrinthFilesFinished, this,
        [this](const QString &key, const QHash<QString, QString> &projects,
               const QHash<QString, ResourceCatalog::VersionEntry> &versions, const QString &problem) {
            if (m_done || key != requestKey()) return;
            m_waiting.clear();
            if (!problem.isEmpty()) note(tr("部分已安装模组身份未确认：%1").arg(problem));
            for (auto &file : m_inventory.files) {
                const QString sha = file.sha1.toLower();
                if (!projects.contains(sha) || !versions.contains(sha)) continue;
                if (!file.projectKey.isEmpty() && !file.projectKey.startsWith(QStringLiteral("modrinth:"))) continue;
                const QString projectKey = QStringLiteral("modrinth:") + projects.value(sha);
                const auto version = versions.value(sha);
                if (!file.projectKey.isEmpty() && (file.projectKey != projectKey
                    || (!file.versionId.isEmpty() && file.versionId != version.id))) {
                    m_hashIdentityConflicts.insert(file.projectKey);
                    m_hashIdentityConflicts.insert(projectKey);
                    note(tr("文件身份反查与已有记录不一致，未自动改写：%1").arg(QFileInfo(file.path).fileName()));
                    continue;
                }
                file.projectKey = projectKey;
                file.versionId = version.id;
                file.version = version;
            }
            QTimer::singleShot(0, this, [this] { resolveNext(); });
        });
    const auto exactVersionFinished = [this](const QString &key, const QString &project, const ResourceCatalog::VersionEntry &version,
               const QString &problem) {
            if (m_done || key != requestKey()) return;
            const QString platform = m_waiting.section(QLatin1Char(':'), 1, 1);
            const QString releaseId = m_waiting.section(QLatin1Char(':'), 2);
            m_waiting.clear();
            if (!problem.isEmpty()) {
                note(tr("无法确认前置发行版 %1：%2").arg(releaseId, problem));
            } else {
                const QString projectKey = platform + QLatin1Char(':') + project;
                if (!m_answers.contains(projectKey) && m_answers.size() >= 256) {
                    finish(tr("模组前置超过本次安全检查上限（256 项）。")); return;
                }
                // Enrich only identities backed by this exact release response.
                // Keep all release alternatives; the planner still merges exact pins.
                for (auto &answer : m_answers) {
                    for (auto &entry : answer.versions) {
                        for (auto &dependency : entry.dependencies) {
                            if (answer.reference.platform == platform
                                && dependency.projectId.isEmpty() && dependency.versionId == releaseId)
                                dependency.projectId = project;
                        }
                    }
                }
                for (auto &file : m_inventory.files) {
                    if (!file.projectKey.startsWith(platform + QLatin1Char(':'))) continue;
                    for (auto &dependency : file.version.dependencies)
                        if (dependency.projectId.isEmpty() && dependency.versionId == releaseId) dependency.projectId = project;
                }
                auto &resolved = m_answers[projectKey];
                resolved.reference.platform = platform;
                resolved.reference.projectId = project;
                resolved.queried = true;
                resolved.queryFailed = false;
                resolved.queryProblem.clear();
                bool found = false;
                for (const auto &entry : resolved.versions) if (entry.id == version.id) found = true;
                if (!found) resolved.versions.append(version);
            }
            QTimer::singleShot(0, this, [this] { resolveNext(); });
        };
    connect(m_store, &ResourceStore::modrinthVersionFinished, this, exactVersionFinished);
    connect(m_store, &ResourceStore::curseForgeVersionFinished, this, exactVersionFinished);
    connect(m_store, &ResourceStore::versionsFinished, this,
        [this](const QString &key, const QList<ResourceCatalog::VersionEntry> &versions, const QString &problem) {
            if (m_done) return;
            const auto project = m_pendingVersions.take(key);
            if (project.isEmpty()) return;
            auto &answer = m_answers[project];
            answer.queried = true;
            answer.queryFailed = !problem.isEmpty();
            answer.queryProblem = problem;
            answer.versions = versions;
            if (m_pendingVersions.isEmpty())
                QTimer::singleShot(0, this, [this] { resolveNext(); });
            else
                reportPlanProgress();
        });
    // 名字与加载器声明共用一个回调，避免首个槽提前清掉另一个槽正在等的请求。
    connect(m_store, &ResourceStore::projectsFinished, this,
        [this](const QString &key, const QList<ResourceCatalog::Hit> &hits, const QString &problem) {
            if (m_done || key != requestKey()) return;
            const bool forLoaders = m_waiting.startsWith(QStringLiteral("preset-projects:"));
            const QString platform = forLoaders ? m_waiting.mid(QStringLiteral("preset-projects:").size())
                                                : m_titlePlatform;
            m_waiting.clear();
            if (forLoaders && !problem.isEmpty()) {
                note(tr("部分前置项目的加载器声明未确认：%1").arg(problem));
            }
            for (const ResourceCatalog::Hit &hit : hits) {
                if (hit.projectId.isEmpty()) continue;
                const QString projectKey = platform + QLatin1Char(':') + hit.projectId;
                if (forLoaders) m_projectLoaders.insert(projectKey, hit.loaders());
                const QString title = hit.title.trimmed();
                // 名字写进 `m_titles`（#470 那张表）：`resolveNext()` 每趟都会重填
                // `m_request.dependencyTitles`，直接写请求里会被下一次重填抹掉。
                if (!title.isEmpty() && !m_titles.contains(projectKey)) m_titles.insert(projectKey, title);
            }
            QTimer::singleShot(0, this, [this] { resolveNext(); });
        });
    m_deadline = new QTimer(this); m_deadline->setSingleShot(true);
    connect(m_deadline, &QTimer::timeout, this, [this] { if (!m_done) cancel(); });
    m_deadline->start(m_remainingMs);
    if (m_activity && !m_continuation.isEmpty()) {
        m_activity->tasks()->setDetail(m_taskId, tr("正在后台建立模组目录快照…"));
        const auto expected = m_continuation.value("modTargets").toObject();
        auto *watcher = new QFutureWatcher<QJsonObject>(this);
        connect(watcher, &QFutureWatcher<QJsonObject>::finished, this, [this, watcher, expected] {
            const auto targets = watcher->result();
            watcher->deleteLater();
            if (m_done || m_scanCancel->load(std::memory_order_relaxed)) return;
            if (targets.isEmpty() || (!expected.isEmpty() && targets != expected) ||
                (m_running && m_running()) || (m_planCurrent && !m_planCurrent())) {
                finish(tr("无法确认模组目录或预设状态，请重新预览；未继续下载或部署。"));
                return;
            }
            m_continuation.insert("modTargets", targets);
            m_activity->tasks()->setDetail(m_taskId, tr("正在检查已安装模组与预设的前置…"));
            readInventory();
        });
        watcher->setFuture(QtConcurrent::run([root = m_root, cancel = m_scanCancel] {
            return Presets::snapshotModTargets(root, cancel.get());
        }));
    } else readInventory();
}

void PresetModInstaller::readInventory(bool beforeCommit) {
    auto *watcher = new QFutureWatcher<InstalledModInventory>(this);
    connect(watcher, &QFutureWatcher<InstalledModInventory>::finished, this, [this, watcher, beforeCommit] {
        auto inventory = watcher->result();
        watcher->deleteLater();
        if (m_done) return;
        if (!inventory.problem.isEmpty()) { finish(inventory.problem); return; }
        if (beforeCommit) {
            if (!sameInstalledMods(m_inventory, inventory)) {
                finish(tr("已安装模组在检查期间发生变化，未写入；请刷新后重试。")); return;
            }
            commit();
        } else {
            m_inventory = std::move(inventory);
            resolveNext();
        }
    });
    InstanceIconLookup::Options options;
    options.cacheOnly = true;
    options.cacheDir = AppPaths::instanceIconCacheDir();
    options.cacheKey = m_identityKey;
    watcher->setFuture(QtConcurrent::run([root = m_root, cancel = m_scanCancel, options, beforeCommit] {
        auto inventory = scanInstalledMods(root, cancel.get());
        if (beforeCommit || !inventory.problem.isEmpty() || options.cacheKey.isEmpty()) return inventory;
        QStringList paths;
        for (const auto &file : inventory.files) paths.append(file.path);
        const auto cached = InstanceIconLookup::lookup(paths, options);
        // 一个文件可能有**两条**身份（两家都认得它，见 `InstanceIconLookup::Result::found`
        // 那段）。安装记录里写的是哪一家就认哪一家；记录里没写才按来源优先级挑（Modrinth
        // 优先，`dedupeByPriority()`）。只认主身份的话，从 CurseForge 装进来的那一条会被
        // 判成"缓存与安装记录冲突"，而那本来只是两家各有一份。
        QHash<QString, QList<InstanceIconLookup::Found>> identitiesByPath;
        for (const auto &found : cached.found) identitiesByPath[found.path].append(found);
        QHash<QString, InstanceIconLookup::Found> preferred;
        for (const auto &found : InstanceIconLookup::dedupeByPriority(cached.found))
            preferred.insert(found.path, found);
        for (auto &file : inventory.files) {
            // 这一条身份对不对得上盘上那个文件、以及安装记录里那个项目号。
            const auto matchesRecord = [&file](const InstanceIconLookup::Found &candidate) {
                if (candidate.sha1.isEmpty() ||
                    candidate.sha1.compare(file.sha1, Qt::CaseInsensitive) != 0 ||
                    candidate.hit.projectId.isEmpty() || file.projectKey.isEmpty()) {
                    return false;
                }
                return ResourceCatalog::sourceKey(candidate.hit.source) + QLatin1Char(':') +
                           candidate.hit.projectId == file.projectKey;
            };
            InstanceIconLookup::Found found;
            bool picked = false;
            for (const auto &candidate : identitiesByPath.value(file.path)) {
                if (!matchesRecord(candidate)) continue;
                found = candidate;
                picked = true;
                break;
            }
            if (!picked) {
                found = preferred.value(file.path);
                if (found.sha1.isEmpty() ||
                    found.sha1.compare(file.sha1, Qt::CaseInsensitive) != 0 ||
                    found.hit.projectId.isEmpty()) {
                    continue;
                }
            }
            const QString key = ResourceCatalog::sourceKey(found.hit.source) + QLatin1Char(':') + found.hit.projectId;
            if (!file.projectKey.isEmpty() && (file.projectKey != key
                || (!file.versionId.isEmpty() && !found.currentVersion.id.isEmpty() && file.versionId != found.currentVersion.id))) {
                inventory.problem = QCoreApplication::translate("PresetModInstaller", "已安装模组的识别缓存与安装记录冲突，未允许安装。");
                return inventory;
            }
            file.projectKey = key;
            if (!found.currentVersion.id.isEmpty()) file.versionId = found.currentVersion.id;
            file.version = found.currentVersion;
        }
        return inventory;
    }));
}

void PresetModInstaller::updateInstalledIdentities() {
    m_request.installedKeys.clear();
    m_request.installedVersionIds.clear();
    m_request.installedVersions.clear();
    m_duplicateInstalled.clear();
    m_identifiedFiles.clear();
    m_ambiguousInstalledProjects = m_hashIdentityConflicts;
    QHash<QString, QList<QPair<QString, ResourceCatalog::VersionEntry>>> byHash;
    for (auto answer = m_answers.cbegin(); answer != m_answers.cend(); ++answer)
        for (const auto &version : answer->versions)
            for (const auto &file : version.files)
                if (!file.sha1.isEmpty()) byHash[file.sha1.toLower()].append({answer.key(), version});
    for (const auto &observed : m_inventory.files) {
        auto file = observed; // Re-evaluate against all answers; don't pin an early partial match.
        QString key = file.projectKey;
        QString release = file.versionId;
        auto metadata = file.version;
        QHash<QString, ResourceCatalog::VersionEntry> candidates;
        for (const auto &candidate : byHash.value(file.sha1.toLower())) {
            if (!key.isEmpty() && candidate.first != key) continue;
            if (!release.isEmpty() && candidate.second.id != release) continue;
            candidates.insert(candidate.first + QLatin1Char('\n') + candidate.second.id, candidate.second);
        }
        if (candidates.size() == 1) {
            const auto identity = candidates.constBegin();
            key = identity.key().section(QLatin1Char('\n'), 0, 0);
            release = identity.value().id;
            metadata = identity.value();
        } else if (key.isEmpty() && candidates.size() > 1) {
            for (auto candidate = candidates.cbegin(); candidate != candidates.cend(); ++candidate)
                m_ambiguousInstalledProjects.insert(candidate.key().section(QLatin1Char('\n'), 0, 0));
        }
        if (key.isEmpty()) continue; // Unknown is not proof of project absence.
        file.projectKey = key;
        file.versionId = release;
        file.version = metadata;
        m_identifiedFiles.append(file);
        if (m_request.installedKeys.contains(key)) m_duplicateInstalled.insert(key);
        m_request.installedKeys.insert(key);
        if (!release.isEmpty()) m_request.installedVersionIds[key] = release;
        if (metadata.dependencyMetadataKnown) m_request.installedVersions[key] = metadata;
    }
    for (const auto &key : m_duplicateInstalled) {
        m_request.installedVersionIds.remove(key);
        m_request.installedVersions.remove(key);
    }
}

bool PresetModInstaller::queryMissingVersions() {
    // 预览只含单一候选。若某个父项要求另一版，只补查受影响的项目，各项目至多一次。
    // 仅给发行版号的前置经身份反查后可能已在候选中，无需重复查询。
    for (const auto &row : std::as_const(m_plan.rows)) {
        if (m_tentativePreviews.isEmpty()) break;
        for (const auto &dep : row.version.dependencies) {
            if (!dep.required() || dep.projectId.isEmpty() || dep.versionId.isEmpty()) continue;
            const QString key = row.reference.platform + QLatin1Char(':') + dep.projectId;
            if (!m_tentativePreviews.contains(key)) continue;
            const auto answer = m_answers.constFind(key);
            if (answer != m_answers.cend() &&
                std::any_of(answer->versions.cbegin(), answer->versions.cend(),
                            [&](const auto &version) { return version.id == dep.versionId; })) continue;
            m_tentativePreviews.remove(key);
            m_answers.remove(key);
        }
    }
    // 独立项目按控制请求的并发上限分批。先登记整批再发送，避免同步失败时提前重算计划。
    constexpr int batchLimit = 4;
    struct Lookup { QString key; ModReference ref; ResourceCatalog::Source source; };
    QList<Lookup> batch;
    bool changed = false;
    for (const auto &row : std::as_const(m_plan.rows)) {
        if (row.key.isEmpty() || m_answers.contains(row.key)) continue;
        if (m_answers.size() >= 256) {
            finish(tr("模组前置超过本次安全检查上限（256 项）。"));
            return true;
        }
        auto &answer = m_answers[row.key];
        answer.reference = row.reference;
        ResourceCatalog::Source source;
        if (!ResourceCatalog::sourceFromKey(row.reference.platform, &source)) {
            answer.queried = true;
            answer.queryFailed = true;
            answer.queryProblem = tr("无法识别的模组平台。");
            changed = true;
            continue;
        }
        m_pendingVersions.insert(m_requestPrefix + row.key, row.key);
        batch.append({m_requestPrefix + row.key, row.reference, source});
        if (batch.size() >= batchLimit) break;
    }
    if (batch.isEmpty()) {
        if (changed) QTimer::singleShot(0, this, [this] { resolveNext(); });
        return changed;
    }
    const QPointer<PresetModInstaller> guard(this);
    for (const auto &[key, ref, source] : std::as_const(batch)) {
        m_store->fetchVersions(key, ref.projectId, source,
            ref.gameVersion.isEmpty() ? m_request.gameVersion : ref.gameVersion,
            normalizeCompatibilityLoader(ref.loader.isEmpty() ? m_request.loader : ref.loader));
        if (!guard || m_done) break;
    }
    return true;
}

bool PresetModInstaller::reportPlanProgress() {
    if (!m_planProgress) return true;
    int processed = 0;
    for (const auto &row : std::as_const(m_plan.rows)) {
        const auto answer = m_answers.constFind(row.key);
        if (answer != m_answers.cend() && answer->queried) ++processed;
    }
    const QPointer<PresetModInstaller> guard(this);
    m_planProgress(processed, static_cast<int>(m_plan.rows.size()));
    return guard && !m_done;
}

void PresetModInstaller::resolveNext() {
    if (m_done || m_reviewPending || !m_pendingVersions.isEmpty() || !m_waiting.isEmpty()) return;
    if (m_planCurrent && !m_planCurrent()) { finish(tr("所选预设内容已变化，请重新预览和确认；未继续应用。")); return; }
    if (m_running && m_running()) { finish(tr("游戏正在运行，已停止应用模组预设。")); return; }
    // 平台给的名字先落进答复里：根引用和展开出来的前置都靠它显示标题（取不到才退项目号）。
    for (auto it = m_answers.begin(); it != m_answers.end(); ++it)
        if (it->title.trimmed().isEmpty() && m_titles.contains(it.key())) it->title = m_titles.value(it.key());
    // 同一批版本答复全部收齐后再按原始引用顺序计算依赖闭包。
    for (auto &input : m_request.references) {
        const auto reference = input.reference;
        input = m_answers.value(reference.key());
        input.reference = reference; // A dependency lookup must not demote an explicit required root.
    }
    m_request.dependencyAnswers.clear();
    for (auto it = m_answers.cbegin(); it != m_answers.cend(); ++it) {
        if (it->queried && !it->queryFailed) m_request.dependencyAnswers[it.key()] = it->versions;
    }
    // 前置的名字（`ModInstallRequest::dependencyTitles`）—— 计划器展开依赖时拿它给前置行起名。
    m_request.dependencyTitles = m_titles;
    for (auto it = m_answers.cbegin(); it != m_answers.cend(); ++it) {
        if (!it->title.trimmed().isEmpty()) m_request.dependencyTitles.insert(it.key(), it->title.trimmed());
    }
    m_request.dependencyProjectLoaders = m_projectLoaders;
    updateInstalledIdentities();
    m_plan = planModInstall(m_request);
    if (!reportPlanProgress()) return;
    // Version-only dependencies are valid Modrinth metadata. Resolve the identity
    // before treating the planner's provisional Unknown as a final failure.
    for (const auto &row : m_plan.rows) {
        const QString platform = row.reference.platform;
        if (platform != QStringLiteral("modrinth") && platform != QStringLiteral("curseforge")) continue;
        for (const auto &dependency : row.version.dependencies) {
            if (!dependency.required() || !dependency.projectId.isEmpty() || dependency.versionId.isEmpty()
                || m_versionLookups.contains(platform + QLatin1Char(':') + dependency.versionId)) continue;
            if (m_versionLookups.size() >= 256) {
                finish(tr("精确前置身份查询超过安全上限（256 项），未安装模组。")); return;
            }
            m_versionLookups.insert(platform + QLatin1Char(':') + dependency.versionId);
            m_waiting = QStringLiteral("preset-version:") + platform + QLatin1Char(':') + dependency.versionId;
            if (platform == QStringLiteral("curseforge")) m_store->fetchCurseForgeVersion(requestKey(), dependency.versionId);
            else m_store->fetchModrinthVersion(requestKey(), dependency.versionId);
            return;
        }
    }
    // 先核对多加载器发行版里的前置项目，避免逐个查询已知只支持另一加载器的项目。
    if (queryProjectLoaders()) return;
    if (queryMissingVersions()) return;
    if (queryUnidentifiedFiles()) return;
    if (queryProjectTitles()) return;
    // 身份反查结束后再将未确认的项目交给计划器，预览和实际下载使用同一份计划。
    auto finalRequest = m_request;
    finalRequest.ambiguousInstalledKeys = m_ambiguousInstalledProjects | m_duplicateInstalled;
    finalRequest.requireInstalledDependencyMetadata = true;
    m_plan = planModInstall(finalRequest);
    if (m_planOnly) {
        // 只读预检到此为止：不问用户、不下载、不落盘。
        finishPlanOnly();
        return;
    }
    if (m_review && !m_reviewApproved) {
        reviewPlan();
    } else {
        prepareDownloads();
    }
}

void PresetModInstaller::finishPlanOnly() {
    m_result.ok = m_plan.ok;
    m_result.optionalFailures = m_plan.optionalFailures();
    for (const ModInstallRow &row : m_plan.rows) {
        if (row.isFailure()) {
            m_result.lines.append(row.title + QCoreApplication::translate("PresetModInstaller", "：") + row.problem);
        }
    }
    finish(m_plan.ok ? QString()
                     : tr("必要模组或前置缺失、未知或冲突；未下载任何文件。"));
}

void PresetModInstaller::reviewPlan() {
    m_reviewPending = true;
    const QPointer<PresetModInstaller> guard(this);
    m_review(m_plan, [guard](ReviewDecision decision) {
        if (!guard || guard->m_done || !guard->m_reviewPending) return;
        auto *self = guard.data();
        self->m_reviewPending = false;
        if (!decision.accepted) {
            self->cancel();
            return;
        }
        for (auto it = decision.alternatives.cbegin(); it != decision.alternatives.cend(); ++it) {
            auto candidate = it.value();
            bool eligible = false;
            for (const auto &row : self->m_plan.rows) {
                if (row.key == it.key() &&
                    (row.status == ModInstallStatus::Missing || row.status == ModInstallStatus::AlternativeNeedsConfirm)) {
                    candidate.required = row.required;
                    eligible = true;
                }
            }
            const auto key = candidate.key();
            if (!eligible || key.isEmpty() || key == it.key()) {
                self->finish(tr("替代项目无效或原项状态不允许替代，未继续应用。"));
                return;
            }
            self->m_request.alternativesByKey[it.key()] = {candidate};
            self->m_request.confirmedAlternatives.insert(key);
            const auto &references = self->m_request.references;
            const bool exists = std::any_of(references.cbegin(), references.cend(),
                [&key](const ModResolveInput &input) { return input.reference.key() == key; });
            if (!exists) {
                ModResolveInput input;
                input.reference = candidate;
                self->m_request.references.append(input);
            }
        }
        self->m_reviewApproved = decision.alternatives.isEmpty() && self->m_plan.ok;
        if (!self->m_reviewApproved && decision.alternatives.isEmpty()) {
            self->finish(tr("必要模组或前置尚未解决，未允许下载。"));
            return;
        }
        QTimer::singleShot(0, self, [self] { self->resolveNext(); });
    });
}

void PresetModInstaller::prepareDownloads() {
    for (const auto &row : m_plan.rows)
        if (row.isFailure()) m_result.lines.append(row.title + QCoreApplication::translate("PresetModInstaller", "：") + row.problem);
    const int unidentified = static_cast<int>(m_inventory.files.size() - m_identifiedFiles.size());
    if (unidentified > 0) note(tr("%1 个启用模组的项目身份尚未确认，未将其视为前置已满足。") .arg(unidentified));
    m_result.optionalFailures = m_plan.optionalFailures();
    if (!m_plan.ok) { finish(tr("必要模组或前置缺失、未知或冲突；未写入模组文件。")); return; }
    const auto selected = m_plan.downloads();
    QHash<QString, int> byKey;
    for (int i = 0; i < selected.size(); ++i) byKey.insert(selected[i].key, i);
    for (const auto &row : selected) {
        for (const auto &dependency : row.version.dependencies) {
            if (dependency.required() && !dependency.versionId.isEmpty()) {
                const QString dependencyKey = row.reference.platform + QLatin1Char(':') + dependency.projectId;
                const int index = byKey.value(dependencyKey, -1);
                const bool pinnedMatch = m_request.installedVersionIds.value(dependencyKey) == dependency.versionId ||
                    (index >= 0 && selected.at(index).version.id == dependency.versionId);
                if (!pinnedMatch) {
                    addStageFailure(row, tr("要求精确前置版本，当前解析结果不满足，未写入模组。"));
                    finish(tr("模组「%1」要求精确前置版本，当前解析结果不满足，未写入模组。") .arg(row.title)); return;
                }
            }
        }
    }
    // Deploy dependencies before their parents, so cancelling between complete
    // files does not normally leave a parent installed without its necessary child.
    QSet<QString> visited;
    QList<ModInstallRow> ordered;
    std::function<void(int)> visit = [&](int index) {
        const auto &row = selected.at(index);
        if (visited.contains(row.key)) return;
        visited.insert(row.key);
        for (const auto &dependency : row.version.dependencies) {
            const QString key = row.reference.platform + QLatin1Char(':') + dependency.projectId;
            if (dependency.required() && byKey.contains(key)) visit(byKey.value(key));
        }
        ordered.append(row);
    };
    for (int i = 0; i < selected.size(); ++i) visit(i);
    m_downloadRows = ordered;
    download();
}

void PresetModInstaller::note(const QString &text) {
    m_result.lines.append(text);
    m_result.notes.append(text);
}

bool PresetModInstaller::queryProjectTitles() {
    if (!m_store) return false;
    // 只问「现在只拿得到项目号」的那些：已经有名字（平台给过、预设里带过）的行不必再发一发。
    QHash<QString, QStringList> idsBySource;
    for (const auto &row : m_plan.rows) {
        if (row.key.isEmpty() || m_titleAsked.contains(row.key) || m_titles.contains(row.key)) continue;
        const QString projectId = row.key.section(QLatin1Char(':'), 1);
        if (projectId.isEmpty() || (!row.title.trimmed().isEmpty() && row.title != projectId)) continue;
        ResourceCatalog::Source source;
        if (!ResourceCatalog::sourceFromKey(row.key.section(QLatin1Char(':'), 0, 0), &source)) continue;
        idsBySource[ResourceCatalog::sourceKey(source)].append(projectId);
    }
    for (auto it = idsBySource.cbegin(); it != idsBySource.cend(); ++it) {
        QStringList ids = it.value();
        ids.removeDuplicates();
        ResourceCatalog::Source source;
        // 名字只是报告与预览里的显示层：超上限就少问几条，不因此把这一趟拦下来。
        if (ids.isEmpty() || m_titleAsked.size() + ids.size() > 256
            || !ResourceCatalog::sourceFromKey(it.key(), &source)) {
            continue;
        }
        for (const QString &id : ids) m_titleAsked.insert(it.key() + QLatin1Char(':') + id);
        m_titlePlatform = it.key();
        m_waiting = ModDependencies::projectsKeyFor(QStringLiteral("preset-mods"), ids, source);
        m_store->fetchProjects(requestKey(), ids, source);
        return true;
    }
    return false;
}

bool PresetModInstaller::queryProjectLoaders() {
    // 「不知道」和「不含目标加载器」是两件事：问不回来（项目被删、限流、网络没通）时
    // 记成"已问过"，按不知道处理（一条都不筛），不能把这一趟卡在这里。
    QHash<QString, QStringList> wanted;   // 平台 → 项目号
    for (const auto &row : std::as_const(m_plan.rows)) {
        if (row.version.loaders.size() < 2) continue;
        const QString platform = row.key.section(QLatin1Char(':'), 0, 0);
        if (platform.isEmpty()) continue;
        for (const auto &dependency : row.version.dependencies) {
            const QString projectId = dependency.projectId.trimmed();
            // 锁了 versionId 的那一条不筛（判据在 ModDependencies 里），不必为它问。
            if (!dependency.required() || projectId.isEmpty() ||
                !dependency.versionId.trimmed().isEmpty()) continue;
            const QString projectKey = platform + QLatin1Char(':') + projectId;
            if (m_projectLoaders.contains(projectKey) || m_projectLoaderLookups.contains(projectKey)) continue;
            wanted[platform].append(projectId);
        }
    }
    for (auto it = wanted.cbegin(); it != wanted.cend(); ++it) {
        QStringList ids = it.value();
        ids.removeDuplicates();
        ResourceCatalog::Source source;
        if (!ResourceCatalog::sourceFromKey(it.key(), &source)) continue;
        if (m_projectLoaderLookups.size() + ids.size() > 256) {
            finish(tr("前置项目超过本次安全检查上限（256 项）。"));
            return true;
        }
        for (const QString &id : ids) m_projectLoaderLookups.insert(it.key() + QLatin1Char(':') + id);
        m_waiting = QStringLiteral("preset-projects:") + it.key();
        m_store->fetchProjects(requestKey(), ids, source);
        return true;
    }
    return false;
}

QStringList PresetModInstaller::supportedLoaders(const QString &key) const {
    QStringList out;
    const auto answer = m_answers.constFind(key);
    if (answer == m_answers.cend()) return out;
    for (const auto &version : answer->versions)
        for (const QString &loader : version.loaders) {
            const QString trimmed = loader.trimmed();
            if (trimmed.isEmpty() || out.contains(trimmed, Qt::CaseInsensitive)) continue;
            out.append(trimmed);
        }
    return out;
}

QString PresetModInstaller::knownTitle(const QString &key, const QString &fallback) const {
    const auto answer = m_answers.constFind(key);
    if (answer != m_answers.cend() && !answer->title.trimmed().isEmpty()) return answer->title.trimmed();
    const auto title = m_titles.constFind(key);
    if (title != m_titles.cend() && !title->isEmpty()) return *title;
    return fallback;
}

PresetModInstaller::FailureItem PresetModInstaller::describeFailure(
    const ModInstallRow &row, const QSet<QString> &resolved) const {
    FailureItem item;
    item.projectKey = row.key;
    const QString projectId = row.key.section(QLatin1Char(':'), 1);
    item.title = row.title.trimmed().isEmpty() ? projectId : row.title.trimmed();
    item.filename = row.file.filename;
    item.versionId = row.version.id;
    item.versionNumber = row.version.versionNumber;
    item.statusText = modInstallStatusText(row.status);
    item.problem = row.problem;
    item.details = row.details;
    item.fromDependency = row.fromDependency;
    item.loaders = supportedLoaders(row.key);
    const QString platform = row.key.section(QLatin1Char(':'), 0, 0);
    int omitted = 0;
    for (const auto &dependency : row.version.dependencies) {
        if (!dependency.required() || dependency.projectId.trimmed().isEmpty()) continue;
        if (item.dependencies.size() >= 32) { ++omitted; continue; }
        DependencyNote one;
        one.projectKey = platform + QLatin1Char(':') + dependency.projectId.trimmed();
        one.title = knownTitle(one.projectKey, dependency.projectId.trimmed());
        one.loaders = supportedLoaders(one.projectKey);
        one.resolved = resolved.contains(one.projectKey);
        item.dependencies.append(one);
    }
    if (omitted > 0) item.details.append(tr("…（还有 %1 个必要前置未列出）").arg(omitted));
    return item;
}

void PresetModInstaller::addStageFailure(const ModInstallRow &row, const QString &problem) {
    QSet<QString> resolved;
    for (const auto &one : m_plan.rows)
        if (!one.isFailure() && !one.key.isEmpty()) resolved.insert(one.key);
    FailureItem item = describeFailure(row, resolved);
    item.statusText = tr("下载或部署失败");
    item.problem = problem;
    m_stageFailures.append(item);
}

void PresetModInstaller::collectFailures() {
    QSet<QString> resolved;
    for (const auto &row : m_plan.rows)
        if (!row.isFailure() && !row.key.isEmpty()) resolved.insert(row.key);
    m_result.failures.clear();
    for (const auto &row : m_plan.rows)
        if (row.isFailure()) m_result.failures.append(describeFailure(row, resolved));
    m_result.failures.append(m_stageFailures);
}

bool PresetModInstaller::queryUnidentifiedFiles() {
    QSet<QString> confirmed;
    for (const auto &file : m_identifiedFiles)
        if (file.version.dependencyMetadataKnown && !file.versionId.isEmpty()) confirmed.insert(file.path);
    QSet<QString> pending;
    for (const auto &file : m_inventory.files) {
        const QString sha = file.sha1.toLower();
        if (confirmed.contains(file.path) || m_hashLookups.contains(sha)) continue;
        if (!file.projectKey.isEmpty() && !file.projectKey.startsWith(QStringLiteral("modrinth:"))) continue;
        pending.insert(sha);
        if (pending.size() >= 100) break;
    }
    if (pending.isEmpty()) return false;
    m_hashLookups.unite(pending);
    m_waiting = QStringLiteral("preset-file-identities");
    m_store->fetchModrinthFiles(requestKey(), pending.values());
    return true;
}

void PresetModInstaller::download() {
    m_phase = QStringLiteral("download");
    if (!saveExecutionRecord()) { finish(tr("无法保存下载前执行报告，未开始下载。")); return; }
    if (!QDir::isAbsolutePath(m_root) || !QFileInfo(m_root).isDir() || redirected(m_root) ||
        redirected(QDir(m_root).filePath(QStringLiteral("mods")))) {
        finish(tr("实例或模组目录不安全，未写入文件。")); return;
    }
    const auto stage = QDir(m_root).filePath(".wtfml-preset-downloads");
    if (!DownloadCheckpoint::safePath(stage) || !QDir().mkpath(stage)) { finish(tr("无法创建安全的模组下载暂存目录。")); return; }
    m_stage = std::make_unique<QDir>(stage);
    m_download = new DownloadManager(this);
    m_download->setUseMirror(false);
    m_download->setMaxConcurrentDownloads(4);
    if (m_activity && m_taskId != Tasks::invalidTaskId() && !m_continuation.isEmpty()) {
        m_recovery = new DownloadBatchController(m_activity, m_download, [this] { return m_taskId; }, this);
        m_recovery->setContinuation([this] { return m_continuation; }, {});
    }
    connect(m_download, &DownloadManager::allDownloadsFinished, this, [this](bool) {
        if (!m_done) QTimer::singleShot(0, this, [this] { if (!m_done) readInventory(true); });
    });
    m_download->beginBatch();
    const auto &rows = m_downloadRows;
    QSet<QString> staged;
    for (int i = 0; i < rows.size(); ++i) {
        const auto path = stagedPath(i);
        if (path.isEmpty()) continue;
        if (!DownloadCheckpoint::safePath(path)) { finish(tr("暂存文件路径已变为链接，未下载或部署。")); return; }
        if (staged.contains(path)) continue;
        staged.insert(path);
        const auto &file = rows[i].file;
        m_download->downloadFile(file.url, path, file.sha1, file.size);
    }
    m_download->endBatch();
}

void PresetModInstaller::commit() {
    if (m_planCurrent && !m_planCurrent()) { finish(tr("所选预设内容已变化，未部署下载文件。")); return; }
    m_phase = QStringLiteral("verify");
    const auto &rows = m_downloadRows;
    QSet<QString> skipOptional;
    // Necessary downloads must all verify before any staged file is installed.
    for (int i = 0; i < rows.size(); ++i) {
        const auto &row = rows[i];
        const auto path = stagedPath(i);
        const auto verified = !path.isEmpty() && DownloadCheckpoint::safePath(path)
            ? verifyDownloadedFile(path, row.file.size, row.file.sha1) : DownloadVerification{};
        if (verified.ok && !verified.unverified) {
            m_fileStates[row.key] = QStringLiteral("downloaded");
        } else if (row.required) {
            addStageFailure(row, verified.problem.isEmpty()
                ? tr("未通过下载校验（大小或 SHA-1 对不上），未写入模组文件。")
                : tr("未通过下载校验：%1").arg(verified.problem));
            finish(tr("必要模组「%1」未通过下载校验，未写入模组文件。保存文件名或校验信息也可能无效。").arg(row.title)); return;
        } else {
            skipOptional.insert(row.key);
        }
    }
    skipOptional = failingParents(rows, skipOptional);
    if (!skipOptional.isEmpty()) {
        m_result.optionalFailures += skipOptional.size();
        note(tr("可选文件下载失败，跳过对应模组及依赖它的父项：%1；其他独立项继续。")
            .arg(QStringList(skipOptional.values()).join(QCoreApplication::translate("PresetModInstaller", "、"))));
    }
    if ((m_running && m_running()) || redirected(m_root) ||
        redirected(QDir(m_root).filePath(QStringLiteral("mods")))) {
        finish(tr("实例状态已变化，未写入模组。")); return;
    }
    QString lockProblem;
    if (!DirectorySessionLock::acquire(AppPaths::minecraftDir(), &lockProblem)) {
        finish(lockProblem); return;
    }
    QDir mods(QDir(m_root).filePath(QStringLiteral("mods")));
    if (!QDir().mkpath(mods.path())) { finish(tr("无法创建模组目录。")); return; }
    QHash<QString, int> firstRowByName;
    for (int i = 0; i < rows.size(); ++i) {
        const auto &row = rows.at(i);
        if (skipOptional.contains(row.key)) continue;
        const QString name = row.file.filename.toCaseFolded();
        if (firstRowByName.contains(name)) {
            const auto &first = rows.at(firstRowByName.value(name));
            if (first.file.sha1.toLower() != row.file.sha1.toLower()) {
                const QString detail =
                    tr("文件名「%1」与「%2」（%3）冲突且内容不同，未写入。")
                        .arg(row.file.filename, first.title, first.key);
                addStageFailure(row, detail);
                finish(detail);
                return;
            }
        } else {
            firstRowByName.insert(name, i);
        }
        const auto target = mods.filePath(row.file.filename);
        if (QFileInfo(target).isSymLink() ||
            (QFileInfo::exists(target) && !verifyDownloadedFile(target, row.file.size, row.file.sha1).ok)) {
            addStageFailure(row, tr("目标里已有同名模组且内容不同，未覆盖。"));
            finish(tr("同名模组已存在且内容不同，未覆盖：%1").arg(row.file.filename)); return;
        }
    }
    m_phase = QStringLiteral("deploy");
    if (!saveExecutionRecord()) { finish(tr("无法保存部署阶段报告，未写入模组。")); return; }
    m_skippedDownloads = skipOptional;
    QTimer::singleShot(0, this, [this] { deployOne(0); });
}

void PresetModInstaller::cancel() {
    if (m_done) return;
    m_result.cancelled = true;
    finish(tr("模组预设应用已取消或超时；基础实例保留。"));
}
bool PresetModInstaller::saveExecutionRecord() {
    // 只读预检不写任何东西（连执行记录也不写）。
    if (m_planOnly) return true;
    // Local audit record only: no launch-time enforcement or automatic reapplication.
    if (QDir::isAbsolutePath(m_root) && QDir(m_root).exists() && !redirected(m_root)) {
        const QString path = QDir(m_root).filePath(QStringLiteral("wtfml.preset-mod-install.json"));
        QJsonArray references, files, lines, execution, filtered;
        for (const ModInstallFilteredDependency &entry : m_plan.filteredDependencies) filtered.append(QJsonObject{
            {"parent", entry.parentKey}, {"project", entry.key}, {"title", entry.title}, {"reason", entry.reason}});
        for (const auto &row : m_plan.rows) execution.append(QJsonObject{
            {"project", row.key}, {"versionId", row.version.id}, {"filename", row.file.filename},
            {"state", row.status == ModInstallStatus::AlreadyInstalled ? QStringLiteral("enabled")
                : m_fileStates.value(row.key, row.isFailure() ? QStringLiteral("blocked") : QStringLiteral("planned"))},
            {"required", row.required}, {"reason", row.problem}, {"sha1", row.file.sha1},
            {"replacesProjects", QJsonArray::fromStringList(row.replacesKeys)},
            {"details", QJsonArray::fromStringList(row.details)}});
        for (const auto &input : m_request.references) references.append(modReferenceToJson(input.reference));
        for (const auto &row : m_downloadRows) files.append(QJsonObject{
            {"project", row.key}, {"versionId", row.version.id}, {"filename", row.file.filename}, {"sha1", row.file.sha1}});
        for (const auto &file : m_identifiedFiles) if (!file.projectKey.isEmpty()) files.append(QJsonObject{
            {"project", file.projectKey}, {"versionId", file.versionId},
            {"filename", QFileInfo(file.path).fileName()}, {"sha1", file.sha1}});
        // A failed/cancelled operation must not erase identities from a previous
        // successful operation. These claims are always rehashed before reuse.
        QFile previous(path);
        if (!QFileInfo(path).isSymLink() && previous.open(QIODevice::ReadOnly) && previous.size() <= 8 * 1024 * 1024) {
            const auto object = QJsonDocument::fromJson(previous.readAll()).object();
            if (object.value(QStringLiteral("format")).toString() == QStringLiteral("wtfml-preset-mod-result/1")) {
                const auto oldFiles = object.value(QStringLiteral("plannedFiles")).toArray();
                QSet<QByteArray> retained;
                for (const auto &file : files) retained.insert(QJsonDocument(file.toObject()).toJson(QJsonDocument::Compact));
                for (const auto &old : oldFiles) {
                    if (files.size() >= 20000) break;
                    const auto identity = QJsonDocument(old.toObject()).toJson(QJsonDocument::Compact);
                    if (!retained.contains(identity)) { files.append(old); retained.insert(identity); }
                }
            }
        }
        previous.close();
        for (const auto &line : m_result.lines) lines.append(line);
        const QByteArray bytes = QJsonDocument(QJsonObject{{"format", "wtfml-preset-mod-result/1"},
            {"updatedAt", QDateTime::currentDateTimeUtc().toString(Qt::ISODate)},
            {"finishedAt", m_done ? QDateTime::currentDateTimeUtc().toString(Qt::ISODate) : QString()}, {"gameVersion", m_request.gameVersion},
            {"loader", m_request.loader}, {"selection", m_selectionSnapshot}, {"references", references},
            {"plannedFiles", files}, {"execution", execution}, {"filteredDependencies", filtered},
            {"phase", m_result.ok ? QStringLiteral("complete") : m_phase},
            {"success", m_done && m_result.ok}, {"cancelled", m_result.cancelled},
            {"installed", m_result.installed}, {"optionalFailures", m_result.optionalFailures}, {"lines", lines}}).toJson();
        QSaveFile record(path);
        if (bytes.size() > 8 * 1024 * 1024 || QFileInfo(path).isSymLink() || !record.open(QIODevice::WriteOnly) ||
            record.write(bytes) != bytes.size() || !record.commit()) {
            m_result.ok = false;
            note(tr("预设执行记录保存失败；请保留本次任务报告。"));
            return false;
        }
    }
    return true;
}

void PresetModInstaller::finish(const QString &problem) {
    if (m_done) return;
    m_done = true;
    m_pendingVersions.clear();
    if (m_result.cancelled && m_store && m_store->parent() == this) m_store->abortAll();
    // 失败诊断与只读预检都读这一份终态计划（调用方据此点名"哪个模组要改选"）。
    m_result.plan = m_plan;
    m_result.planOnly = m_planOnly;
    for (const ModInstallRow &row : m_plan.rows) {
        if (row.status == ModInstallStatus::AlreadyInstalled) {
            m_result.alreadyInstalledKeys.insert(row.key);
        }
    }
    if (m_deadline) m_deadline->stop();
    m_scanCancel->store(true, std::memory_order_relaxed);
    // 被按目标加载器筛掉的前置**不许静默消失**：哪一条、为什么筛，原样进报告。
    for (const ModInstallFilteredDependency &filtered : m_plan.filteredDependencies) {
        const QString line = tr("%1：已按目标加载器筛掉必要前置「%2」（%3）")
                                 .arg(filtered.parentTitle.isEmpty() ? filtered.parentKey : filtered.parentTitle,
                                      filtered.title, filtered.reason);
        if (!m_result.lines.contains(line)) m_result.lines.append(line);
    }
    if (!problem.isEmpty()) { m_result.ok = false; m_result.lines.prepend(problem); m_result.problem = problem; }
    if (!problem.isEmpty() && m_result.installed > 0)
        note(tr("失败前已写入 %1 个模组；基础实例和已写入文件保留。").arg(m_result.installed));
    // 总括句留在 `problem` 里，不占失败项那几格；逐条失败项在这里按计划行与阶段点名收齐。
    collectFailures();
    if (m_download && (m_result.cancelled || m_download->isBusy())) m_download->cancelBatch();
    saveExecutionRecord();
    m_writeLock.reset();
    if (m_completed) m_completed(m_result);
    deleteLater();
}
}
