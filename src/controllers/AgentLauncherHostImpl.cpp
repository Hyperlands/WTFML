/**
 * @file AgentLauncherHostImpl.cpp
 * @brief 智能体启动器工具的产品实现（见 .hpp）。
 */

#include "AgentLauncherHostImpl.hpp"

#include "AgentModPlatform.hpp"
#include "AgentRepairRunner.hpp"
#include "AgentTestLaunchRunner.hpp"
#include "AgentUpgradePreflight.hpp"

#include "MainWindow.hpp"
#include "InlineMessage.hpp"

#include "BackupController.hpp"
#include "DownloadQueueController.hpp"
#include "ImportController.hpp"

#include "InstancePagesController.hpp"
#include "InstanceFileController.hpp"
#include "agent/AgentInstancePaths.hpp"
#include "agent/AgentPaths.hpp"
#include "agent/AgentRepairTransaction.hpp"
#include "agent/AgentRedaction.hpp"
#include "manage/BackupFiles.hpp"
#include "manage/InstanceFiles.hpp"
#include "manage/LaunchHistory.hpp"
#include "manage/ModpackExport.hpp"
#include "download/DownloadManager.hpp"
#include "download/ResourceCatalog.hpp"
#include "launcher/LauncherManager.hpp"
#include "manage/VersionManager.hpp"
#include "settings/EffectiveJavaSettings.hpp"
#include "settings/GlobalJavaSettings.hpp"
#include "operations/TransferPlanner.hpp"
#include "operations/UpgradeAttemptMemory.hpp"
#include "server/ServerRegistry.hpp"
#include "settings/LauncherSettings.hpp"
#include "tools/FileHash.hpp"
#include "util/AppPaths.hpp"
#include "util/FileRename.hpp"
#include "util/SystemMemory.hpp"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonObject>
#include <QSaveFile>
#include <QStandardPaths>
#include <QFutureWatcher>
#include <QEventLoop>
#include <QTimer>
#include <QUuid>
#include <QtConcurrent/QtConcurrentRun>

namespace {

constexpr qint64 kLogTailBytes = 256 * 1024;
constexpr qint64 kCrashHeadBytes = 8 * 1024;
constexpr int kIntegrityBudgetMs = 8000;
constexpr int kLoaderVersionsWaitMs = 35000;
constexpr int kLoaderVersionCacheSeconds = 60;

/// 「要备份的文件太大」那一句：`backup.create` 的计划阶段和执行阶段共用，措辞只有一份。
QString backupTooLargeProblem() {
    return QCoreApplication::translate(
        "AgentLauncherHostImpl",
        "要备份的文件超过 512 MB，未创建备份。请缩小范围（例如只备份 config）。");
}

QString readHead(const QString &path, qint64 bytes) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return QString();
    return QString::fromUtf8(file.read(bytes));
}

QString readTail(const QString &path, qint64 bytes) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return QString();
    const qint64 size = file.size();
    if (size > bytes) file.seek(size - bytes);
    return QString::fromUtf8(file.readAll());
}

QStringList lastLines(const QString &text, int lines) {
    QStringList all = text.split(QLatin1Char('\n'), Qt::SkipEmptyParts);
    const int from = qMax(0, all.size() - lines);
    return all.mid(from);
}

QString relativeToMinecraft(const QString &path) {
    QString relative = QDir(AppPaths::minecraftDir()).relativeFilePath(path);
    if (relative.isEmpty() || relative.startsWith(QStringLiteral("../")) ||
        QDir::isAbsolutePath(relative)) {
        relative = QFileInfo(path).fileName();
    }
    relative.replace(QLatin1Char('\\'), QLatin1Char('/'));
    return relative;
}

/// 这一趟实际用的 Java 主版本：只读 `<javaHome>/release`，绝不起进程（D9 才允许起命令）。
int javaMajorForPath(const QString &javaPath) {
    if (javaPath.isEmpty()) return -1;
    QFileInfo info(javaPath);
    QString home = info.isDir() ? info.absoluteFilePath() : info.absolutePath();
    if (QFileInfo(home).fileName().compare(QStringLiteral("bin"), Qt::CaseInsensitive) == 0) {
        home = QFileInfo(home).absolutePath();
    }
    const QString release = home + QStringLiteral("/release");
    const QString text = readHead(release, 64 * 1024);
    if (text.isEmpty()) return -1;
    return GlobalJavaSettings::majorVersionFromReleaseFile(text);
}

bool loaderKindFromText(const QString &text, VersionManager::LoaderKind *out) {
    const QString key = text.trimmed().toLower();
    if (key.isEmpty()) return false;
    if (out != nullptr) {
        if (key.contains(QLatin1String("neoforge"))) {
            *out = VersionManager::LoaderKind::NeoForge;
        } else if (key.contains(QLatin1String("quilt"))) {
            *out = VersionManager::LoaderKind::Quilt;
        } else if (key.contains(QLatin1String("forge"))) {
            *out = VersionManager::LoaderKind::Forge;
        } else if (key.contains(QLatin1String("fabric"))) {
            *out = VersionManager::LoaderKind::Fabric;
        } else {
            return false;
        }
    }
    return true;
}

QString loaderKindName(VersionManager::LoaderKind kind) {
    switch (kind) {
    case VersionManager::LoaderKind::Fabric: return QStringLiteral("fabric");
    case VersionManager::LoaderKind::Quilt: return QStringLiteral("quilt");
    case VersionManager::LoaderKind::Forge: return QStringLiteral("forge");
    case VersionManager::LoaderKind::NeoForge: return QStringLiteral("neoforge");
    case VersionManager::LoaderKind::OptiFine: return QStringLiteral("optifine");
    }
    return QStringLiteral("fabric");
}

int requiredInstallerJavaMajor(VersionManager *versions, const QString &minecraftVersion) {
    if (versions != nullptr) {
        const QJsonObject json = versions->getVersionJson(minecraftVersion);
        const int declared = json.value(QStringLiteral("javaVersion"))
                                 .toObject()
                                 .value(QStringLiteral("majorVersion"))
                                 .toInt(0);
        if (declared > 0) return declared;
    }
    const QStringList parts = minecraftVersion.trimmed().split(QLatin1Char('.'));
    if (parts.size() >= 2 && parts.at(0) == QStringLiteral("1")) {
        const int minor = parts.at(1).toInt();
        const int patch = parts.size() >= 3 ? parts.at(2).toInt() : 0;
        if (minor > 20 || (minor == 20 && patch >= 5)) return 21;
        if (minor >= 18) return 17;
        if (minor == 17) return 16;
        return 8;
    }
    return 17;
}

}  // namespace

AgentLauncherHostImpl::AgentLauncherHostImpl(MainWindow *owner)
    : m_owner(owner),
      m_maintenance(AgentPaths::maintenanceBackupDir()),
      m_testLaunchRunner(owner != nullptr ? std::make_unique<AgentTestLaunchRunner>(owner)
                                          : nullptr),
      m_repairRunner(owner != nullptr ? std::make_unique<AgentRepairRunner>(
                                           owner,
                                           [this](const QString &key, const QJsonValue &value,
                                                  QString *problem) {
                                               QJsonObject applied;
                                               return applySetting(key, value, &applied, problem);
                                           },
                                           [this](const QString &key) {
                                               AgentHostSettings settings;
                                               QString problem;
                                               if (!this->settings(&settings, &problem)) return QJsonValue();
                                               return settings.values.value(key);
                                           })
                                      : nullptr) {}

AgentLauncherHostImpl::~AgentLauncherHostImpl() {
    m_alive->store(false);
    cancelUpgradePreflights();
    if (m_modDownloadJob) m_modDownloadJob->cancelled->store(true);
}

quint64 AgentLauncherHostImpl::beginPlatformQuery() {
    const quint64 jobId = m_nextPlatformJobId++;
    m_activePlatformJobs.insert(jobId);
    return jobId;
}

bool AgentLauncherHostImpl::claimPlatformJob(PlatformJob *job, quint64 *idOut, QString *problem) {
    if (job == nullptr) return false;
    // 上一发还在飞且没被取消 → 拒绝；取消过的那一趟接着跑它的，但不再占位（#498）。
    if (job->id != 0 && !job->cancelled->load()) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentLauncherHostImpl", "上一次平台查询尚未结束。");
        }
        return false;
    }
    job->id = m_nextPlatformJobId++;
    job->cancelled = std::make_shared<std::atomic_bool>(false);
    if (idOut != nullptr) *idOut = job->id;
    return true;
}

void AgentLauncherHostImpl::cancelModPlatformQueries() {
    cancelUpgradePreflights();
    m_activePlatformJobs.clear();
    if (m_modResolveJob.id != 0) {
        m_modResolveJob.cancelled->store(true);
        m_modResolveJob.id = 0;
    }
}

void AgentLauncherHostImpl::cancelUpgradePreflights() {
    for (auto it = m_preflightCancels.constBegin(); it != m_preflightCancels.constEnd(); ++it) {
        if (it.value()) it.value()->store(true, std::memory_order_relaxed);
        m_activePlatformJobs.remove(it.key());
    }
    m_preflightCancels.clear();
}

void AgentLauncherHostImpl::cancelBegin() {
    if (m_repairRunner != nullptr) m_repairRunner->cancelBegin();
}

// ---------------------------------------------------------------- 模组（S5.4）

bool AgentLauncherHostImpl::lookupModPlatform(const QString &instanceId,
                                              const QString &gameVersion,
                                              const QString &loaderVersion,
                                              const QString &loader, const QStringList &sha1s,
                                              const PlatformCompletion &done, QString *problem) {
    Q_UNUSED(instanceId);
    Q_UNUSED(loaderVersion);
    if (m_owner == nullptr) {
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentLauncherHostImpl", "主窗口未接入。");
        return false;
    }
    const quint64 jobId = beginPlatformQuery();
    AgentModPlatform::LookupQuery query;
    query.sha1s = sha1s;
    query.gameVersion = gameVersion;
    query.loader = loader;
    query.apiBase = m_owner->m_settings->modrinthApiBaseOverride();
    QPointer<MainWindow> owner(m_owner);
    const auto alive = m_alive;
    (void)QtConcurrent::run([this, owner, query, done, jobId, alive]() {
        const AgentModPlatform::LookupResult result = AgentModPlatform::lookupModrinth(query);
        MainWindow *window = owner.data();
        if (window == nullptr) return;
        QMetaObject::invokeMethod(
            window,
            [this, result, done, jobId, alive]() {
                if (!alive->load() || !m_activePlatformJobs.remove(jobId)) return;
                m_preflightCancels.remove(jobId);
                if (done) done(result.entries, result.problem);
            },
            Qt::QueuedConnection);
    });
    return true;
}

bool AgentLauncherHostImpl::lookupCurseForgeModFile(const QString &instanceId,
                                                    const QString &filePath,
                                                    const PlatformCompletion &done,
                                                    QString *problem) {
    Q_UNUSED(instanceId);
    if (m_owner == nullptr) {
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentLauncherHostImpl", "主窗口未接入。");
        return false;
    }
    if (filePath.trimmed().isEmpty()) {
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentLauncherHostImpl", "缺少模组文件路径。");
        return false;
    }
    const quint64 jobId = beginPlatformQuery();
    const QString apiBase = m_owner->m_settings->curseForgeApiBaseOverride();
    const QString apiKey = m_owner->m_settings->curseForgeApiKey();
    QPointer<MainWindow> owner(m_owner);
    const auto alive = m_alive;
    (void)QtConcurrent::run([this, owner, filePath, apiBase, apiKey, done, jobId, alive]() {
        AgentModPlatform::LookupResult result;
        quint32 fingerprint = 0;
        QString fpError;
        if (!ModpackExport::curseForgeFingerprint(filePath, &fingerprint, &fpError)) {
            result.problem = fpError;
        } else {
            AgentModPlatform::CurseForgeFingerprintQuery query;
            query.fingerprints = {fingerprint};
            query.apiBase = apiBase;
            query.apiKey = apiKey;
            result = AgentModPlatform::lookupCurseForgeFingerprints(query);
        }
        MainWindow *window = owner.data();
        if (window == nullptr) return;
        QMetaObject::invokeMethod(
            window,
            [this, result, done, jobId, alive]() {
                if (!alive->load() || !m_activePlatformJobs.remove(jobId)) return;
                m_preflightCancels.remove(jobId);
                if (done) done(result.entries, result.problem);
            },
            Qt::QueuedConnection);
    });
    return true;
}

bool AgentLauncherHostImpl::resolveModTarget(const QString &instanceId, const QString &projectId,
                                             const QString &versionId,
                                             const QString &expectedSha1,
                                             const QString &source,
                                             const ResolveCompletion &done, QString *problem) {
    Q_UNUSED(instanceId);
    if (m_owner == nullptr) {
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentLauncherHostImpl", "主窗口未接入。");
        return false;
    }
    const QString sourceKey = source.trimmed().isEmpty() ? QStringLiteral("modrinth")
                                                         : source.trimmed().toLower();
    ResourceCatalog::Source platformSource = ResourceCatalog::Source::Modrinth;
    if (!ResourceCatalog::sourceFromKey(sourceKey, &platformSource)) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentLauncherHostImpl", "无法识别来源「%1」。")
                           .arg(source);
        }
        return false;
    }
    const AgentDiagnosticProjection::InstanceFacts facts = factsFor(instanceId);
    // 版本认不出来或三个来源互相矛盾时，不带着推错的版本去问平台：那一步会给出
    // 「这个版本没有可用版本」的假结论，模型接着就会去猜版本号。
    if (facts.minecraftVersion.isEmpty() || facts.versionConflicted()) {
        if (problem != nullptr) {
            *problem = facts.versionConflicted()
                           ? QCoreApplication::translate(
                                 "AgentLauncherHostImpl",
                                 "实例的 Minecraft 版本来源互相矛盾，已停止解析下载地址。")
                           : QCoreApplication::translate(
                                 "AgentLauncherHostImpl",
                                 "无法识别此实例的 Minecraft 版本，已停止解析下载地址。");
        }
        return false;
    }
    quint64 jobId = 0;
    if (!claimPlatformJob(&m_modResolveJob, &jobId, problem)) return false;
    AgentModPlatform::TargetQuery query;
    query.projectId = projectId;
    query.versionId = versionId;
    query.expectedSha1 = expectedSha1;
    query.gameVersion = facts.minecraftVersion;
    query.loader = facts.loaderName.toLower();
    query.source = sourceKey;
    query.apiBase = platformSource == ResourceCatalog::Source::CurseForge
                        ? m_owner->m_settings->curseForgeApiBaseOverride()
                        : m_owner->m_settings->modrinthApiBaseOverride();
    query.apiKey = platformSource == ResourceCatalog::Source::CurseForge
                       ? m_owner->m_settings->curseForgeApiKey()
                       : QString();
    QPointer<MainWindow> owner(m_owner);
    const auto alive = m_alive;
    (void)QtConcurrent::run([this, owner, query, done, jobId, alive]() {
        const AgentModPlatform::TargetResult result = AgentModPlatform::resolveTarget(query);
        MainWindow *window = owner.data();
        if (window == nullptr) return;
        QMetaObject::invokeMethod(
            window,
            [this, result, done, jobId, alive]() {
                if (!alive->load()) return;
                if (m_modResolveJob.id != jobId) return;  // 已取消 / 已被新的一发顶掉
                m_modResolveJob.id = 0;
                if (done) done(result.target, result.problem);
            },
            Qt::QueuedConnection);
    });
    return true;
}

bool AgentLauncherHostImpl::listModVersions(const QString &instanceId, const QString &projectId,
                                            const QString &source, int limit,
                                            const VersionListCompletion &done,
                                            QString *problem, const QString &gameVersion,
                                            const QString &loader) {
    if (m_owner == nullptr) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentLauncherHostImpl", "主窗口未接入。");
        }
        return false;
    }
    const QString sourceKey = source.trimmed().isEmpty() ? QStringLiteral("modrinth")
                                                         : source.trimmed().toLower();
    ResourceCatalog::Source platformSource = ResourceCatalog::Source::Modrinth;
    if (!ResourceCatalog::sourceFromKey(sourceKey, &platformSource)) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentLauncherHostImpl", "无法识别来源「%1」。")
                           .arg(source);
        }
        return false;
    }
    if (projectId.trimmed().isEmpty()) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentLauncherHostImpl", "缺少项目号。");
        }
        return false;
    }
    const AgentDiagnosticProjection::InstanceFacts facts = factsFor(instanceId);
    // 目标版本 / 加载器：调用方给了就按给的值问平台（升级、预检）；缺省才用实例当前那一套，
    // 那时版本认不出来或来源矛盾就停手 —— 不带着推错的版本去问平台。
    const QString wantedGame = gameVersion.trimmed();
    const QString wantedLoader = loader.trimmed().toLower();
    if (wantedGame.isEmpty() &&
        (facts.minecraftVersion.isEmpty() || facts.versionConflicted())) {
        if (problem != nullptr) {
            *problem = facts.versionConflicted()
                           ? QCoreApplication::translate(
                                 "AgentLauncherHostImpl",
                                 "实例的 Minecraft 版本来源互相矛盾，已停止查询版本列表。")
                           : QCoreApplication::translate(
                                 "AgentLauncherHostImpl",
                                 "无法识别此实例的 Minecraft 版本，已停止查询版本列表。");
        }
        return false;
    }
    AgentModPlatform::VersionQuery query;
    query.projectId = projectId;
    query.gameVersion = wantedGame.isEmpty() ? facts.minecraftVersion : wantedGame;
    query.loader = wantedLoader.isEmpty() ? facts.loaderName.toLower() : wantedLoader;
    query.source = sourceKey;
    query.apiBase = platformSource == ResourceCatalog::Source::CurseForge
                        ? m_owner->m_settings->curseForgeApiBaseOverride()
                        : m_owner->m_settings->modrinthApiBaseOverride();
    query.apiKey = platformSource == ResourceCatalog::Source::CurseForge
                       ? m_owner->m_settings->curseForgeApiKey()
                       : QString();
    query.limit = qBound(1, limit, 100);
    QPointer<MainWindow> owner(m_owner);
    (void)QtConcurrent::run([this, owner, query, done]() {
        const AgentModPlatform::VersionListResult result =
            AgentModPlatform::listVersions(query);
        MainWindow *window = owner.data();
        if (window == nullptr) return;
        QMetaObject::invokeMethod(
            window,
            [this, result, done]() {
                QJsonArray versions;
                for (const ResourceCatalog::VersionEntry &entry : result.versions) {
                    const bool hasPrimary = entry.primaryFile() != nullptr;
                    QJsonArray files;
                    for (const ResourceCatalog::FileEntry &file : entry.files) {
                        const QString lowerName = file.filename.trimmed().toLower();
                        const bool nonRunnableAttachment =
                            !file.primary && hasPrimary &&
                            (lowerName.endsWith(QStringLiteral("-sources.jar")) ||
                             lowerName.endsWith(QStringLiteral("-javadoc.jar")) ||
                             lowerName.endsWith(QStringLiteral("-javadocs.jar")) ||
                             lowerName.endsWith(QStringLiteral("-sources-dev.jar")));
                        if (nonRunnableAttachment) continue;
                        // 地址**不进结果**：模型只挑版本，下载地址由工具侧本地解析。
                        files.append(QJsonObject{
                            {QStringLiteral("fileName"), file.filename},
                            {QStringLiteral("primary"), file.primary},
                            {QStringLiteral("sha1"), file.sha1},
                            {QStringLiteral("size"), double(file.size)},
                            {QStringLiteral("available"), file.unavailableNote.isEmpty()}});
                    }
                    QJsonArray dependencies;
                    for (const ResourceCatalog::Dependency &dependency : entry.dependencies) {
                        dependencies.append(QJsonObject{
                            {QStringLiteral("projectId"), dependency.projectId},
                            {QStringLiteral("versionId"), dependency.versionId},
                            {QStringLiteral("dependencyType"), dependency.type}});
                    }
                    versions.append(QJsonObject{
                        {QStringLiteral("versionId"), entry.id},
                        {QStringLiteral("versionNumber"), entry.versionNumber},
                        {QStringLiteral("name"), entry.name},
                        {QStringLiteral("versionType"), entry.versionType},
                        {QStringLiteral("publishedAt"), entry.datePublished},
                        {QStringLiteral("gameVersions"),
                         QJsonArray::fromStringList(entry.gameVersions)},
                        {QStringLiteral("loaders"), QJsonArray::fromStringList(entry.loaders)},
                        {QStringLiteral("files"), files},
                        {QStringLiteral("dependencies"), dependencies}});
                }
                if (done) done(versions, result.problem, result.httpStatus);
            },
            Qt::QueuedConnection);
    });
    return true;
}

bool AgentLauncherHostImpl::lookupModProjects(const QString &instanceId, const QString &source,
                                              const QStringList &projectIds,
                                              const ProjectCompletion &done, QString *problem) {
    Q_UNUSED(instanceId);
    if (m_owner == nullptr) {
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentLauncherHostImpl", "主窗口未接入。");
        return false;
    }
    const QString sourceKey = source.trimmed().isEmpty() ? QStringLiteral("modrinth")
                                                         : source.trimmed().toLower();
    ResourceCatalog::Source platformSource = ResourceCatalog::Source::Modrinth;
    if (!ResourceCatalog::sourceFromKey(sourceKey, &platformSource)) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentLauncherHostImpl", "无法识别来源「%1」。")
                           .arg(source);
        }
        return false;
    }
    if (projectIds.isEmpty()) {
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentLauncherHostImpl", "缺少项目号。");
        return false;
    }
    const quint64 jobId = beginPlatformQuery();
    AgentModPlatform::ProjectQuery query;
    query.projectIds = projectIds;
    query.source = sourceKey;
    query.apiBase = platformSource == ResourceCatalog::Source::CurseForge
                        ? m_owner->m_settings->curseForgeApiBaseOverride()
                        : m_owner->m_settings->modrinthApiBaseOverride();
    query.apiKey = platformSource == ResourceCatalog::Source::CurseForge
                       ? m_owner->m_settings->curseForgeApiKey()
                       : QString();
    QPointer<MainWindow> owner(m_owner);
    const auto alive = m_alive;
    (void)QtConcurrent::run([this, owner, query, done, jobId, alive]() {
        const AgentModPlatform::ProjectListResult result = AgentModPlatform::lookupProjects(query);
        MainWindow *window = owner.data();
        if (window == nullptr) return;
        QMetaObject::invokeMethod(
            window,
            [this, result, done, jobId, alive]() {
                if (!alive->load() || !m_activePlatformJobs.remove(jobId)) return;
                m_preflightCancels.remove(jobId);
                if (done) done(result.projects, result.problem);
            },
            Qt::QueuedConnection);
    });
    return true;
}

bool AgentLauncherHostImpl::upgradePreflight(const QString &instanceId, const QString &targetId,
                                             const UpgradePreflightCompletion &done,
                                             QString *problem, QString *errorCode) {
    const auto fail = [problem, errorCode](const QString &text, const QString &code) {
        if (problem != nullptr) *problem = text;
        if (errorCode != nullptr) *errorCode = code;
        return false;
    };
    if (m_owner == nullptr) {
        return fail(QCoreApplication::translate("AgentLauncherHostImpl", "主窗口未接入。"),
                    QStringLiteral("missing_required_context"));
    }
    const QString target = targetId.trimmed();
    if (target.isEmpty() || target == instanceId) {
        return fail(QCoreApplication::translate("AgentLauncherHostImpl",
                                                "targetId 必须是 upgrade.inspect 列出的另一个目标。"),
                    QStringLiteral("invalid_arguments"));
    }
    if (!m_owner->m_versionManager->installedVersions().contains(target)) {
        return fail(QCoreApplication::translate("AgentLauncherHostImpl",
                                                "找不到目标版本「%1」；先用 upgrade.inspect 看候选目标，"
                                                "或直接传 gameVersion 与 loader 预检原地升级。")
                        .arg(target),
                    QStringLiteral("not_found"));
    }
    const VersionDisplayParts parts = m_owner->m_versionManager->displayParts(target);
    const QString targetGame = parts.realVersion.isEmpty() ? parts.id : parts.realVersion;
    QString targetLoaderVersion;
    const QString targetLoader = InstancePagesController::loaderName(
        parts, m_owner->m_versionManager, &targetLoaderVersion);
    if (targetGame.isEmpty()) {
        return fail(QCoreApplication::translate("AgentLauncherHostImpl",
                                                "无法识别目标版本对应的 Minecraft 版本，不能预检。"),
                    QStringLiteral("missing_required_context"));
    }
    return startUpgradePreflightJob(instanceId, target, targetGame, targetLoader,
                                    targetLoaderVersion, done, problem, errorCode);
}

bool AgentLauncherHostImpl::upgradePreflightTarget(const QString &instanceId,
                                                   const QString &gameVersion,
                                                   const QString &loader,
                                                   const QString &loaderVersion,
                                                   const UpgradePreflightCompletion &done,
                                                   QString *problem, QString *errorCode) {
    const auto fail = [problem, errorCode](const QString &text, const QString &code) {
        if (problem != nullptr) *problem = text;
        if (errorCode != nullptr) *errorCode = code;
        return false;
    };
    if (m_owner == nullptr) {
        return fail(QCoreApplication::translate("AgentLauncherHostImpl", "主窗口未接入。"),
                    QStringLiteral("missing_required_context"));
    }
    const QString targetGame = gameVersion.trimmed();
    if (targetGame.isEmpty()) {
        return fail(QCoreApplication::translate("AgentLauncherHostImpl",
                                                "需要 targetId 或 gameVersion。"),
                    QStringLiteral("invalid_arguments"));
    }
    return startUpgradePreflightJob(instanceId, QString(), targetGame, loader.trimmed(),
                                    loaderVersion.trimmed(), done, problem, errorCode);
}

bool AgentLauncherHostImpl::startUpgradePreflightJob(const QString &instanceId,
                                                     const QString &targetId,
                                                     const QString &targetGame,
                                                     const QString &targetLoader,
                                                     const QString &targetLoaderVersion,
                                                     const UpgradePreflightCompletion &done,
                                                     QString *problem, QString *errorCode) {
    Q_UNUSED(problem);
    Q_UNUSED(errorCode);
    const QString target = targetId.trimmed();
    const quint64 jobId = beginPlatformQuery();
    const auto cancelFlag = std::make_shared<std::atomic_bool>(false);
    m_preflightCancels.insert(jobId, cancelFlag);
    const QString modsPath = modsDir(instanceId);

    const QString modrinthBase = m_owner->m_settings->modrinthApiBaseOverride();
    const QString curseForgeBase = m_owner->m_settings->curseForgeApiBaseOverride();
    const QString curseForgeKey = m_owner->m_settings->curseForgeApiKey();
    const QString loaderKey = targetLoader.toLower();
    AgentUpgradePreflight::Request request;
    request.modsDir = modsPath;
    request.gameVersion = targetGame;
    request.loader = loaderKey;
    request.totalBudgetMs = 45000;
    request.maxConcurrency = 4;
    request.cancelled = cancelFlag;
    AgentUpgradePreflight::Platform platform;
    platform.lookupModrinth = [modrinthBase, cancelFlag](const QStringList &sha1s, QString *why) {
        AgentModPlatform::LookupQuery query;
        query.sha1s = sha1s;
        query.apiBase = modrinthBase;
        query.timeoutMs = 10000;
        query.cancelled = cancelFlag;
        const AgentModPlatform::LookupResult result = AgentModPlatform::lookupModrinth(query);
        if (why != nullptr) *why = result.problem;
        return result.entries;
    };
    platform.lookupCurseForge = [curseForgeBase, curseForgeKey, cancelFlag](
                                    const QStringList &paths, QString *why) {
        QList<quint32> fingerprints;
        for (const QString &path : paths) {
            quint32 fingerprint = 0;
            QString error;
            if (ModpackExport::curseForgeFingerprint(path, &fingerprint, &error)) {
                fingerprints.append(fingerprint);
            }
        }
        if (fingerprints.isEmpty()) {
            if (why != nullptr) {
                *why = QCoreApplication::translate("AgentLauncherHostImpl",
                                                   "没有算得出 CurseForge 指纹的模组文件。");
            }
            return QList<AgentModCompat::PlatformEntry>{};
        }
        AgentModPlatform::CurseForgeFingerprintQuery query;
        query.fingerprints = fingerprints;
        query.apiBase = curseForgeBase;
        query.apiKey = curseForgeKey;
        query.timeoutMs = 10000;
        query.cancelled = cancelFlag;
        const AgentModPlatform::LookupResult result =
            AgentModPlatform::lookupCurseForgeFingerprints(query);
        if (why != nullptr) *why = result.problem;
        return result.entries;
    };
    platform.versions = [modrinthBase, curseForgeBase, curseForgeKey, targetGame,
                         loaderKey, cancelFlag](const QString &projectId, const QString &source) {
        AgentModPlatform::VersionQuery query;
        query.projectId = projectId;
        query.gameVersion = targetGame;
        query.loader = loaderKey;
        query.source = source;
        query.apiBase = source == QStringLiteral("curseforge") ? curseForgeBase : modrinthBase;
        query.apiKey = source == QStringLiteral("curseforge") ? curseForgeKey : QString();
        query.limit = 0;  // 全量：闭包要按整张候选表挑
        query.timeoutMs = 10000;
        query.maxAttempts = 2;
        query.cancelled = cancelFlag;
        const AgentModPlatform::VersionListResult result = AgentModPlatform::listVersions(query);
        AgentUpgradePreflight::VersionAnswer answer;
        answer.versions = result.versions;
        // 平台明确说「这个版本下没有可用版本」时 HTTP 是 200：那是"没有"，不是"没问成"。
        answer.queryFailed = !result.problem.isEmpty() &&
                             !(result.httpStatus == 200 && result.versions.isEmpty());
        answer.problem = result.problem;
        return answer;
    };

    const bool hasMods = !modsPath.isEmpty() && QDir(modsPath).exists();
    QPointer<MainWindow> owner(m_owner);
    const auto alive = m_alive;
    (void)QtConcurrent::run([this, owner, request, platform, done, hasMods, target, targetGame,
                             loaderKey, targetLoaderVersion, jobId, alive]() {
        AgentUpgradePreflight::Result result;
        if (hasMods) {
            result = AgentUpgradePreflight::run(request, platform);
        } else {
            result.data = QJsonObject{
                {QStringLiteral("solvable"), true},
                {QStringLiteral("summary"),
                 QCoreApplication::translate("AgentLauncherHostImpl",
                                             "实例没有 mods 目录，没有模组需要预检。")},
                {QStringLiteral("counts"), QJsonObject{}},
                {QStringLiteral("mods"), QJsonArray{}},
                {QStringLiteral("dependencies"), QJsonArray{}},
                {QStringLiteral("unresolved"), QJsonArray{}},
                {QStringLiteral("unidentified"), QJsonArray{}},
                {QStringLiteral("disabled"), QJsonArray{}},
                {QStringLiteral("conflicts"), QJsonArray{}},
                {QStringLiteral("notes"), QJsonArray{}},
                {QStringLiteral("truncated"), false},
                {QStringLiteral("readOnly"), true}};
        }
        MainWindow *window = owner.data();
        if (window == nullptr) return;
        QMetaObject::invokeMethod(
            window,
            [this, result, done, target, targetGame, loaderKey, targetLoaderVersion, jobId,
             alive]() {
                if (!alive->load() || !m_activePlatformJobs.remove(jobId)) return;
                m_preflightCancels.remove(jobId);
                if (!result.problem.isEmpty()) {
                    if (done) {
                        done(QJsonObject{{QStringLiteral("errorCode"),
                                          QStringLiteral("missing_required_context")}},
                             result.problem);
                    }
                    return;
                }
                QJsonObject data = result.data;
                if (!target.isEmpty()) data.insert(QStringLiteral("targetId"), target);
                data.insert(QStringLiteral("target"),
                            QJsonObject{{QStringLiteral("gameVersion"), targetGame},
                                        {QStringLiteral("loader"), loaderKey},
                                        {QStringLiteral("loaderVersion"), targetLoaderVersion}});
                if (done) done(data, QString());
            },
            Qt::QueuedConnection);
    });
    return true;
}

bool AgentLauncherHostImpl::downloadModFile(const AgentHostModTarget &target,
                                            const QString &stagingDir,
                                            const DownloadCompletion &done, QString *problem) {
    if (m_owner == nullptr) {
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentLauncherHostImpl", "主窗口未接入。");
        return false;
    }
    if (m_modDownloadJob) {
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentLauncherHostImpl", "上一次下载尚未结束。");
        return false;
    }
    if (target.url.isEmpty() || target.fileName.isEmpty()) {
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentLauncherHostImpl", "下载目标不完整。");
        return false;
    }
    if (!QDir().mkpath(stagingDir)) {
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentLauncherHostImpl", "无法创建暂存目录。");
        return false;
    }
    if (m_modDownloader == nullptr) {
        m_modDownloader = std::make_unique<DownloadManager>();
        m_modDownloader->setAllowOverwrite(false);
        QObject::connect(
            m_modDownloader.get(), &DownloadManager::downloadFinished, m_modDownloader.get(),
            [this](const QString &fileName, bool success, const QString &errorMessage) {
                if (!m_modDownloadJob ||
                    QFileInfo(m_modDownloadJob->stagedPath).fileName() != fileName) return;
                if (!success) {
                    auto job = std::move(m_modDownloadJob);
                    DownloadOutcome outcome;
                    outcome.problem = errorMessage;
                    if (job->done) job->done(outcome);
                    return;
                }
                // 后台只持有路径和取消标记。校验结束之前保持占用，取消后旧结果不能取走下一份作业。
                const auto cancelled = m_modDownloadJob->cancelled;
                const QString path = m_modDownloadJob->stagedPath;
                auto *watcher = new QFutureWatcher<FileHash::Result>(m_modDownloader.get());
                QObject::connect(watcher, &QFutureWatcher<FileHash::Result>::finished, watcher,
                                 [this, watcher, cancelled] {
                    watcher->deleteLater();
                    if (!m_modDownloadJob || m_modDownloadJob->cancelled != cancelled) return;
                    auto job = std::move(m_modDownloadJob);
                    const auto digest = watcher->result();
                    DownloadOutcome outcome;
                    outcome.ok = digest.ok;
                    outcome.problem = digest.error;
                    outcome.stagedPath = job->stagedPath;
                    outcome.bytes = digest.bytes;
                    outcome.sha1 = digest.hex;
                    if (job->done) job->done(outcome);
                });
                watcher->setFuture(QtConcurrent::run([path, cancelled] {
                    return FileHash::digestOfFile(path, FileHash::Algorithm::Sha1, {},
                                                  [cancelled] { return cancelled->load(); });
                }));
            });
    }
    const QString stagedPath =
        stagingDir + QLatin1Char('/') + QLatin1String("mod-") +
        QUuid::createUuid().toString(QUuid::WithoutBraces) + QStringLiteral(".jar");
    m_modDownloadJob = std::make_unique<ModDownloadJob>();
    m_modDownloadJob->stagedPath = stagedPath;
    m_modDownloadJob->done = done;
    m_modDownloader->downloadFile(target.url, stagedPath, target.sha1, target.size);
    return true;
}

void AgentLauncherHostImpl::cancelModDownload(const QString &stagingDir) {
    if (!m_modDownloadJob || QFileInfo(m_modDownloadJob->stagedPath).absolutePath() !=
                                 QDir(stagingDir).absolutePath()) return;
    m_modDownloadJob->cancelled->store(true);
    m_modDownloadJob.reset();
    m_modDownloader->cancelBatch();
}

bool AgentLauncherHostImpl::repairCoreFiles(const QString &instanceId,
                                            const QStringList &flaggedPaths,
                                            const RepairCompletion &done, QString *problem) {
    if (m_owner == nullptr || m_owner->m_versionManager == nullptr) {
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentLauncherHostImpl", "主窗口未接入。");
        return false;
    }
    if (const QString reason = m_owner->m_importController->downloadBlockReason(); !reason.isEmpty()) {
        if (problem != nullptr) *problem = reason;
        return false;
    }
    // 暂停着的下载任务先让位（#355）；仍有任务在下就照旧拒绝，原因里说明是下载队列。
    if (m_owner->m_downloadQueue != nullptr) m_owner->m_downloadQueue->yieldPaused();
    if (m_owner->m_versionManager->downloads()->isBusy() || m_owner->m_downloadInFlight ||
        m_owner->m_versionManager->isDownloading() || m_owner->m_installOccupancy.modifying(instanceId)) {
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentLauncherHostImpl", "下载队列中还有任务正在进行，请待其完成后再修复。");
        return false;
    }
    const VersionIntegrity::ProfileReport profile = VersionIntegrity::checkLoaderProfile(
        m_owner->m_versionManager->runtimeVersionJson(instanceId), instanceId,
        AppPaths::versionDir(instanceId), AppPaths::libraryDir());
    QList<VersionIntegrity::ExpectedFile> expectedFiles;
    if (!flaggedPaths.isEmpty()) {
        for (const QString &path : flaggedPaths) {
            VersionIntegrity::ExpectedFile file;
            file.label = QFileInfo(path).fileName();
            file.path = path;
            expectedFiles.append(file);
        }
    } else {
        QString planError;
        const QList<VersionIntegrity::ExpectedFile> plan =
            m_owner->m_versionManager->integrityPlan(instanceId, &planError);
        for (const VersionIntegrity::ExpectedFile &file : plan) {
            if (!VersionIntegrity::check(file).ok()) expectedFiles.append(file);
        }
    }
    struct State {
        bool finished = false;
        RepairCompletion completion;
    };
    auto state = std::make_shared<State>();
    state->completion = done;
    auto *guard = new QObject(m_owner);
    QObject::connect(
        m_owner->m_versionManager, &VersionManager::versionDownloadFinished, guard,
        [state, guard, instanceId, profile, expectedFiles](const QString &id, bool ok,
                                                           const QString &message) {
            if (state->finished || id != instanceId) return;
            state->finished = true;
            guard->deleteLater();
            if (state->completion) {
                AgentModHost::RepairOutcome outcome;
                outcome.ok = ok;
                outcome.problem = message;
                outcome.profile = profile;
                if (ok) {
                    for (const VersionIntegrity::ExpectedFile &file : expectedFiles) {
                        if (!VersionIntegrity::check(file).ok()) continue;
                        const QString relative = relativeToMinecraft(file.path);
                        if (!relative.isEmpty() && !outcome.changedFiles.contains(relative)) {
                            outcome.changedFiles.append(relative);
                        }
                    }
                }
                state->completion(outcome);
            }
        });
    // #130：和实例页「补全文件」走同一条忙态（MainWindowRepair）：进任务中心记「校验并补全」、
    // 实例被标成占用；结束提示由工具卡给，不再弹「检查完成」框（见 DownloadCompletionController）。
    m_owner->m_agentRepairQuietId = instanceId;
    m_owner->m_installOccupancy.setBatch(InstallOccupancy::Batch::Repair, instanceId);
    m_owner->setDownloadUiBusy(true);
    m_owner->m_versionManager->repairVersionFiles(instanceId, flaggedPaths);
    return true;
}

QString AgentLauncherHostImpl::instanceDir(const QString &instanceId) const {
    return AppPaths::versionDir(instanceId);
}

QString AgentLauncherHostImpl::modsDir(const QString &instanceId) const {
    return InstancePagesController::fileDirs(instanceId).value(QStringLiteral("mod"));
}

AgentDiagnosticProjection::InstanceFacts AgentLauncherHostImpl::factsFor(
    const QString &instanceId) const {
    AgentDiagnosticProjection::InstanceFacts facts;
    facts.instanceId = instanceId;
    if (instanceId.isEmpty() || m_owner == nullptr) return facts;
    facts.instanceName = m_owner->instanceDisplayName(instanceId);
    const VersionDisplayParts parts = m_owner->m_versionManager->displayParts(instanceId);
    // 这一格**只**放 Minecraft 版本，而且认不出来就留空 —— 绝不能拿 instanceId 兜底
    // （r138：实例 `hyperlands` 的 id 被当成 Minecraft 版本，兼容性分析器报出成片的
    // 「声明不支持 Minecraft hyperlands」）。见 `VersionManager::instanceMinecraftVersion()`。
    facts.minecraftVersion = m_owner->m_versionManager->instanceMinecraftVersion(instanceId);
    // 来源与冲突分开记：三个来源以前不一致时静默取前一档，模型只看到一个数字，
    // 分不清是用户确认过的还是从目录名猜的。
    const QString metaVersion = parts.realVersion.trimmed();
    const QString chainVersion = InstanceFiles::minecraftVersionOf(instanceId);
    const QString clientVersion = m_owner->m_versionManager->instanceClientVersion(instanceId);
    if (!metaVersion.isEmpty()) {
        facts.minecraftVersionSource = QStringLiteral("meta");
    } else if (!chainVersion.isEmpty() && facts.minecraftVersion == chainVersion) {
        // 链上真的给出了这个值才算 `inheritsfrom`：链底认不出来（`1.21.1-neoforge-*` 那类
        // 合并型实例）时链那一路是空的，值其实来自 `clientVersion`（#294-2）。
        facts.minecraftVersionSource = QStringLiteral("inheritsfrom");
    } else if (!facts.minecraftVersion.isEmpty()) {
        // 走到这里说明前两档都没给值：要么是 `instanceMinecraftVersion()` 的最后一档
        // （目录名像版本号且清单认账），要么是版本 json 自己写的 `clientVersion`
        // （PCL / HMCL 那类合并过的实例只有这一格说得出基于哪个原版）。
        facts.minecraftVersionSource = clientVersion.isEmpty() ? QStringLiteral("manifest")
                                                               : QStringLiteral("clientversion");
    } else {
        facts.minecraftVersionSource = QStringLiteral("empty");
    }
    QJsonObject conflicts;
    if (!metaVersion.isEmpty() && !chainVersion.isEmpty() && metaVersion != chainVersion) {
        conflicts.insert(QStringLiteral("meta"), metaVersion);
        conflicts.insert(QStringLiteral("inheritsfrom"), chainVersion);
    }
    if (!conflicts.isEmpty()) facts.versionConflicts = conflicts;
    QString loaderVersion;
    facts.loaderName = InstancePagesController::loaderName(parts, m_owner->m_versionManager,
                                                          &loaderVersion);
    facts.loaderVersion = loaderVersion;
    facts.requiredJavaMajor = MainWindow::requiredJavaMajor(
        instanceId, m_owner->m_versionManager->runtimeVersionJson(instanceId));
    const auto overrides = m_owner->javaOverrideForLaunch(instanceId);
    auto java = resolveJavaSettings(m_owner->m_javaSettings->effective(), overrides);
    const auto plan = m_owner->resolveMemoryForLaunch(instanceId, java, overrides);
    facts.usedJavaMajor = java.autoJava ? -1 : javaMajorForPath(java.javaPath);
    facts.xmxMb = java.xmx;
    facts.xmsMb = java.xms;
    facts.autoMemory = java.autoMemory;
    facts.suggestedXmxMb = plan.suggestedMb;

    const QDir mods(modsDir(instanceId));
    if (mods.exists()) {
        const QStringList names =
            mods.entryList({QStringLiteral("*.jar"), QStringLiteral("*.jar.disabled")},
                           QDir::Files, QDir::Name);
        for (const QString &name : names) {
            if (name.endsWith(QStringLiteral(".jar.disabled"))) {
                ++facts.disabledModCount;
            } else {
                ++facts.modCount;
            }
        }
    }
    facts.running = m_owner->m_launcherManager != nullptr &&
                     m_owner->m_launcherManager->isVersionRunning(instanceId);
    // #498：游戏真在跑（`running`）与正被复制/安装（`installing`）是两回事。以前 `running`
    // 填的是后者，于是游戏运行中误报 `running: false`，模型接着就敢发起 repair.begin /
    // testLaunch / backup.restore。
    facts.installing = m_owner->installingVersionIds().contains(instanceId);
    return facts;
}

bool AgentLauncherHostImpl::instanceList(
    QList<AgentDiagnosticProjection::InstanceFacts> *items, QString *problem) {
    if (m_owner == nullptr) {
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentLauncherHostImpl", "主窗口未接入。");
        return false;
    }
    if (items == nullptr) return false;
    items->clear();
    const QStringList ids = m_owner->m_versionManager->installedVersions();
    for (const QString &id : ids) items->append(factsFor(id));
    return true;
}

bool AgentLauncherHostImpl::instanceFacts(const QString &instanceId,
                                          AgentDiagnosticProjection::InstanceFacts *facts,
                                          QString *problem) {
    if (instanceId.isEmpty() || !QFileInfo(instanceDir(instanceId)).isDir()) {
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentLauncherHostImpl", "实例不存在。");
        return false;
    }
    if (facts != nullptr) *facts = factsFor(instanceId);
    return true;
}

bool AgentLauncherHostImpl::startupDiagnosis(const QString &instanceId,
                                             StartupDiagnosis::Report *report, QString *problem) {
    if (instanceId.isEmpty() || m_owner == nullptr) {
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentLauncherHostImpl", "实例不存在。");
        return false;
    }
    const StartupDiagnosis::Inputs inputs = m_owner->startupDiagnosisInputs(instanceId);
    if (report != nullptr) *report = StartupDiagnosis::analyze(inputs);
    return true;
}

bool AgentLauncherHostImpl::crashFacts(const QString &instanceId,
                                       GameExitDiagnosis::Facts *facts, QStringList *hints,
                                       QString *problem) {
    if (instanceId.isEmpty()) {
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentLauncherHostImpl", "实例不存在。");
        return false;
    }
    const QList<LaunchHistory::Record> records = LaunchHistory::load(LaunchHistory::historyPath());
    LaunchHistory::Record latest;
    for (const LaunchHistory::Record &record : records) {
        if (record.instanceId != instanceId) continue;
        if (!latest.isValid() || record.startedAt > latest.startedAt) latest = record;
    }
    if (!latest.isValid()) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentLauncherHostImpl", "该实例没有启动记录，可能尚未启动过。");
        }
        return false;
    }
    GameExitDiagnosis::Facts built;
    built.instanceId = instanceId;
    built.instanceName = latest.instanceName;
    built.crashed = latest.result == LaunchHistory::Result::Crash;
    // 新记录带真实退出码（崩溃码是负的 NTSTATUS，同样算已知）；旧记录 exitCode = -1（未知），
    // 不能编成「退出码 0」。
    built.exitCodeKnown = latest.exitCode != -1;
    built.exitCode = built.exitCodeKnown ? latest.exitCode : 0;
    const AgentDiagnosticProjection::InstanceFacts info = factsFor(instanceId);
    built.loaderName = info.loaderName;
    built.loaderVersion = info.loaderVersion;
    built.requiredJavaMajor = info.requiredJavaMajor > 0 ? info.requiredJavaMajor : 0;
    built.usedJavaMajor = info.usedJavaMajor > 0 ? info.usedJavaMajor : 0;
    built.xmxMb = info.xmxMb;
    built.xmsMb = info.xmsMb;
    const SystemMemory::Usage usage = SystemMemory::read();
    built.totalMemoryMb = usage.totalMb;
    // 游戏日志在实例目录里（`--gameDir versions/<id>`）；数据根那一份只作为兜底。
    const QList<AgentInstancePaths::Source> logs = AgentInstancePaths::logSources(instanceId);
    const QString logText = logs.isEmpty() ? QString() : readTail(logs.constFirst().path, kLogTailBytes);
    built.logCaptured = !logText.isEmpty();
    built.sawOutOfMemory = GameExitDiagnosis::logShowsOutOfMemory(logText);
    built.sawMissingDependency = GameExitDiagnosis::logShowsMissingDependency(logText);
    built.sawModLoadingFailure = GameExitDiagnosis::logShowsModLoadingFailure(logText);
    built.sawManualDebugCrash = GameExitDiagnosis::logShowsManualDebugCrash(logText);
    QStringList crashDirs;
    for (const AgentInstancePaths::Source &src : AgentInstancePaths::crashReportDirs(instanceId)) {
        crashDirs.append(src.path);
    }
    built.sawCrashReport =
        GameExitDiagnosis::logShowsCrashReport(logText)
        || (latest.startedAt.isValid()
            && GameExitDiagnosis::hasNewCrashReport(crashDirs, latest.startedAt.toMSecsSinceEpoch()));
    int errors = 0;
    for (const QString &line : logText.split(QLatin1Char('\n'))) {
        if (line.contains(QStringLiteral("ERROR")) || line.contains(QStringLiteral("FATAL"))) {
            ++errors;
        }
    }
    built.errorLineCount = qMin(errors, GameExitDiagnosis::kExcerptLineLimit);
    if (facts != nullptr) *facts = built;
    if (hints != nullptr) *hints = GameExitDiagnosis::hints(built);
    return true;
}

bool AgentLauncherHostImpl::logTail(const QString &instanceId, int lines, QString *text,
                                    QString *relativeSource, QString *problem) {
    // 顺序：实例目录的 latest.log → 数据根的 latest.log → 启动器目录的 logs/wtfml.log。
    QString source;
    QString raw;
    for (const AgentInstancePaths::Source &candidate :
         AgentInstancePaths::logSources(instanceId)) {
        raw = readTail(candidate.path, kLogTailBytes);
        if (raw.isEmpty()) continue;
        source = candidate.label;
        break;
    }
    if (raw.isEmpty()) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate(
                "AgentLauncherHostImpl",
                "未找到日志文件（实例目录的 logs/latest.log 或启动器目录的 logs/wtfml.log）。");
        }
        return false;
    }
    const QStringList tail = lastLines(raw, qBound(1, lines, 500));
    // 路径/账户字段不外发（§9.4.1）：本机路径、启动参数、MAC/SID、用户名的位置一律替换。
    QString joined = tail.join(QLatin1Char('\n'));
    joined = AgentDiagnosticProjection::scrubLogText(joined);
    if (text != nullptr) *text = joined;
    if (relativeSource != nullptr) *relativeSource = source;
    return true;
}

bool AgentLauncherHostImpl::logSources(const QString &instanceId,
                                       QList<AgentHostLogSource> *items, QString *problem) {
    Q_UNUSED(problem);
    if (items == nullptr) return false;
    items->clear();
    for (const AgentInstancePaths::Source &candidate :
         AgentInstancePaths::logSources(instanceId)) {
        AgentHostLogSource item;
        item.key = candidate.key;
        item.label = candidate.label;
        item.path = candidate.path;
        const QFileInfo info(candidate.path);
        item.bytes = info.size();
        item.modifiedAt = info.lastModified();
        items->append(item);
    }
    return true;
}

bool AgentLauncherHostImpl::crashReports(const QString &instanceId,
                                         QList<AgentHostCrashReport> *items, QString *problem) {
    Q_UNUSED(problem);
    if (items == nullptr) return false;
    items->clear();
    // 崩溃报告在实例目录的 `crash-reports/` 里（游戏以 `--gameDir versions/<id>` 启动）；
    // 数据根那一份是别的启动器/旧启动留下的，两处合并、同名以实例目录为准。
    for (const AgentInstancePaths::CrashReportFile &file :
         AgentInstancePaths::collectCrashReports(instanceId, 20)) {
        AgentHostCrashReport report;
        report.fileName = file.fileName;
        report.path = file.path;
        report.label = file.label;
        report.modifiedAt = file.modifiedAt;
        report.bytes = file.bytes;
        report.headText =
            AgentDiagnosticProjection::scrubLogText(readHead(file.path, kCrashHeadBytes));
        items->append(report);
    }
    return true;
}

bool AgentLauncherHostImpl::modsDirectory(const QString &instanceId, QString *path,
                                          QString *problem) {
    const QString dir = modsDir(instanceId);
    if (dir.isEmpty() || !QFileInfo(dir).isDir()) {
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentLauncherHostImpl", "mods 目录不存在。");
        return false;
    }
    if (path != nullptr) *path = dir;
    return true;
}

bool AgentLauncherHostImpl::integrity(const QString &instanceId, VersionIntegrity::Report *report,
                                      QString *problem) {
    if (m_owner == nullptr) {
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentLauncherHostImpl", "主窗口未接入。");
        return false;
    }
    QString planError;
    const QList<VersionIntegrity::ExpectedFile> files =
        m_owner->m_versionManager->integrityPlan(instanceId, &planError);
    VersionIntegrity::Report result;
    result.profile = VersionIntegrity::checkLoaderProfile(
        m_owner->m_versionManager->runtimeVersionJson(instanceId), instanceId,
        instanceDir(instanceId), AppPaths::libraryDir());
    if (!planError.isEmpty()) {
        result.error = planError;
        if (report != nullptr) *report = result;
        return true;
    }
    result.checked = 0;
    // 时间预算：这一层跑在 UI 线程上，几千个文件逐个比不能无界（超了就给部分结果）。
    // #498：`checked` 只数真正比过的那些，超时截断时如实标出来 —— 以前先赋成清单总数，
    // 8 秒预算用完提前 break 之后仍然谎报「全部核对过」，后面的问题被静默漏掉。
    QElapsedTimer timer;
    timer.start();
    for (const VersionIntegrity::ExpectedFile &file : files) {
        if (timer.elapsed() > kIntegrityBudgetMs) {
            result.truncated = true;
            break;
        }
        const VersionIntegrity::Verdict verdict = VersionIntegrity::check(file);
        ++result.checked;
        if (!verdict.ok()) result.problems.append(verdict);
    }
    if (report != nullptr) *report = result;
    return true;
}

bool AgentLauncherHostImpl::classpathEntries(const QString &instanceId,
                                            QList<AgentHostClasspathEntry> *items,
                                            QString *problem) {
    if (items == nullptr) return false;
    items->clear();
    if (m_owner == nullptr || m_owner->m_versionManager == nullptr ||
        m_owner->m_launcherManager == nullptr) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentLauncherHostImpl", "主窗口未接入。");
        }
        return false;
    }
    const QJsonObject json = m_owner->m_versionManager->runtimeVersionJson(instanceId);
    if (json.isEmpty()) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentLauncherHostImpl",
                                                  "无法读取实例的版本 json，不能列出类路径。");
        }
        return false;
    }
    // 判据与真正发出去的那条命令行**同源**（LauncherManager::classpathEntries），这里只搬结果。
    const QList<ClasspathEntry> entries =
        m_owner->m_launcherManager->classpathEntries(instanceId, json);
    for (const ClasspathEntry &entry : entries) {
        AgentHostClasspathEntry item;
        item.relativePath = relativeToMinecraft(entry.path);
        item.kind = entry.kind;
        item.label = entry.label;
        item.exists = QFileInfo::exists(entry.path);
        items->append(item);
    }
    return true;
}

bool AgentLauncherHostImpl::mods(const QString &instanceId, QList<AgentHostModEntry> *items,
                                 QString *problem) {
    Q_UNUSED(problem);
    if (items == nullptr) return false;
    items->clear();
    QDir dir(modsDir(instanceId));
    if (!dir.exists()) return true;
    const QFileInfoList files =
        dir.entryInfoList({QStringLiteral("*.jar"), QStringLiteral("*.jar.disabled")},
                          QDir::Files, QDir::Name);
    for (const QFileInfo &file : files) {
        AgentHostModEntry entry;
        entry.fileName = file.fileName();
        entry.enabled = file.fileName().endsWith(QStringLiteral(".jar"));
        entry.bytes = file.size();
        entry.path = file.absoluteFilePath();
        items->append(entry);
    }
    return true;
}

bool AgentLauncherHostImpl::setModEnabled(const QString &instanceId, const QString &fileName,
                                          bool enabled, QString *previous, QString *problem,
                                          bool *noopOut) {
    if (noopOut != nullptr) *noopOut = false;
    QDir dir(modsDir(instanceId));
    if (!dir.exists()) {
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentLauncherHostImpl", "该实例没有 mods 目录。");
        return false;
    }
    // 统一按“启用形态”（`x.jar`）算：两种输入都先归一化，再决定要不要改。
    // 以前分两条路判（`.jar.disabled` / `.jar`），目标名已存在时直接失败，也不说
    // “本来就是我们要的状态”——重复启用于是变成一条看起来像故障的错误。
    if (!fileName.endsWith(QStringLiteral(".jar")) &&
        !fileName.endsWith(QStringLiteral(".jar.disabled"))) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentLauncherHostImpl",
                                                   "只能处理 .jar 和 .jar.disabled 文件。");
        }
        return false;
    }
    const bool currentlyEnabled = fileName.endsWith(QStringLiteral(".jar"));
    QString base = fileName;
    if (!currentlyEnabled) base.chop(int(qstrlen(".disabled")));
    // 最后一道闸：归一化之后必须还是个 `.jar`。
    if (!base.endsWith(QStringLiteral(".jar"))) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate(
                "AgentLauncherHostImpl", "模组文件名异常（%1），未修改任何文件。").arg(base);
        }
        return false;
    }
    const QString sourcePath = dir.filePath(fileName);
    if (!QFileInfo(sourcePath).isFile()) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentLauncherHostImpl", "mods 目录中没有该文件。");
        }
        return false;
    }
    if (previous != nullptr) *previous = fileName;
    if (currentlyEnabled == enabled) {
        // 已经是目标状态：不算失败，也不算“改了一个文件”。
        if (noopOut != nullptr) *noopOut = true;
        return true;
    }
    const QString target = enabled ? base : base + QStringLiteral(".disabled");
    const QString targetPath = dir.filePath(target);
    if (QFileInfo::exists(targetPath)) {
        // 两个形态同时存在：不覆盖、不删任何一份，把两条出路说清楚。
        if (problem != nullptr) {
            *problem = QCoreApplication::translate(
                           "AgentLauncherHostImpl",
                           "目标文件名已存在（%1），未修改任何文件。"
                           "请先确认保留哪一份，再重试。")
                           .arg(target);
        }
        return false;
    }
    if (!FileRename::moveNoReplace(sourcePath, targetPath, QDeadlineTimer(FileRename::toggleTimeoutMs))) {
        // 改名失败时原文件还在原处：这里只报原因，不谎称改过。
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentLauncherHostImpl", "重命名失败，文件可能被占用。");
        return false;
    }
    return true;
}

void AgentLauncherHostImpl::setModEnabledAsync(const QString &instanceId, const QString &fileName,
                                               bool enabled, const std::function<bool()> &current,
                                               const ModToggleDone &done) {
    const auto invalid = InstanceFiles::validateFileName(fileName);
    if (!invalid.isEmpty()) return done(false, {}, invalid, false);
    if (!m_owner || !m_owner->m_instanceFileController || fileName.endsWith(QStringLiteral(".jar")) == enabled ||
        (!fileName.endsWith(QStringLiteral(".jar")) && !fileName.endsWith(QStringLiteral(".jar.disabled")))) {
        return AgentLauncherHost::setModEnabledAsync(instanceId, fileName, enabled, current, done);
    }
    const auto folder = modsDir(instanceId);
    if (folder.isEmpty() || !QDir(folder).exists())
        return done(false, {}, QCoreApplication::translate("AgentLauncherHostImpl", "该实例没有 mods 目录。"), false);
    const auto active = [this, alive = m_alive, instanceId, current, folder] {
        return alive->load() && current() && folder == modsDir(instanceId) &&
               (!m_owner->m_launcherManager || !m_owner->m_launcherManager->isVersionRunning(instanceId));
    };
    m_owner->m_instanceFileController->toggleForAgent(QDir(folder).filePath(fileName), active,
        [done, fileName](const QString &problem) { done(problem.isEmpty(), fileName, problem, false); });
}

bool AgentLauncherHostImpl::settings(AgentHostSettings *settings, QString *problem) {
    if (m_owner == nullptr) {
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentLauncherHostImpl", "主窗口未接入。");
        return false;
    }
    if (settings == nullptr) return false;
    QJsonObject values;
    values.insert(QStringLiteral("memory.auto"), m_owner->m_javaSettings->autoMemory());
    values.insert(QStringLiteral("memory.xmx"), m_owner->m_javaSettings->xmx());
    values.insert(QStringLiteral("memory.xms"), m_owner->m_javaSettings->xms());
    values.insert(QStringLiteral("java.autoSelect"), m_owner->m_javaSettings->autoSelectJava());
    values.insert(QStringLiteral("args.extraJvm"), m_owner->m_javaSettings->extraJvmArgs());
    values.insert(QStringLiteral("launch.wrapper"), m_owner->m_settings->launchWrapper());
    values.insert(QStringLiteral("launch.afterLaunch"),
                  LauncherSettings::behaviourKey(m_owner->m_settings->launcherBehaviour()));
    values.insert(QStringLiteral("launch.showGameLog"), m_owner->m_settings->showGameLog());
    values.insert(QStringLiteral("launch.processPriority"),
                  LauncherSettings::processPriorityKey(m_owner->m_settings->processPriority()));
    settings->values = values;
    // `java.path` 只写不读（路径不外发）。
    settings->writableKeys = {QStringLiteral("memory.auto"),
                              QStringLiteral("memory.xmx"),
                              QStringLiteral("memory.xms"),
                              QStringLiteral("java.autoSelect"),
                              QStringLiteral("java.path"),
                              QStringLiteral("args.extraJvm"),
                              QStringLiteral("launch.wrapper"),
                              QStringLiteral("launch.afterLaunch"),
                              QStringLiteral("launch.showGameLog"),
                              QStringLiteral("launch.processPriority")};
    return true;
}

bool AgentLauncherHostImpl::applySetting(const QString &key, const QJsonValue &value,
                                         QJsonObject *applied, QString *problem) {
    if (m_owner == nullptr) {
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentLauncherHostImpl", "主窗口未接入。");
        return false;
    }
    if (key == QStringLiteral("memory.auto")) {
        m_owner->m_javaSettings->setAutoMemory(value.toBool());
    } else if (key == QStringLiteral("memory.xmx")) {
        m_owner->m_javaSettings->setXmx(value.toInt());
        // setXmx()/setXms()/setExtraJvmArgs() 只改内存成员，不落盘；这里不补一句 save()，
        // 智能体调过的内存与 JVM 参数重启启动器后就静默丢回去了。
        m_owner->m_javaSettings->save();
    } else if (key == QStringLiteral("memory.xms")) {
        m_owner->m_javaSettings->setXms(value.toInt());
        m_owner->m_javaSettings->save();
    } else if (key == QStringLiteral("java.autoSelect")) {
        m_owner->m_javaSettings->setAutoSelectJava(value.toBool());
        m_owner->m_javaSettings->save();
    } else if (key == QStringLiteral("java.path")) {
        m_owner->m_javaSettings->setJavaPath(value.toString());
        m_owner->m_javaSettings->save();
    } else if (key == QStringLiteral("args.extraJvm")) {
        m_owner->m_javaSettings->setExtraJvmArgs(value.toString());
        m_owner->m_javaSettings->save();
    } else if (key == QStringLiteral("launch.wrapper")) {
        m_owner->m_settings->setLaunchWrapper(value.toString());
    } else if (key == QStringLiteral("launch.afterLaunch")) {
        m_owner->m_settings->setLauncherBehaviour(
            LauncherSettings::behaviourFromKey(value.toString()));
    } else if (key == QStringLiteral("launch.showGameLog")) {
        m_owner->m_settings->setShowGameLog(value.toBool());
    } else if (key == QStringLiteral("launch.processPriority")) {
        m_owner->m_settings->setProcessPriority(
            LauncherSettings::processPriorityFromKey(value.toString()));
    } else {
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentLauncherHostImpl", "该设置键不在白名单中。");
        return false;
    }
    if (applied != nullptr) *applied = QJsonObject{{QStringLiteral("key"), key}};
    return true;
}

bool AgentLauncherHostImpl::javaVersions(QList<int> *majors, QString *problem) {
    if (majors == nullptr) return false;
    majors->clear();
    const QMap<int, QString> scanned = GlobalJavaSettings::scanLocalJavaVersions();
    for (auto it = scanned.begin(); it != scanned.end(); ++it) majors->append(it.key());
    Q_UNUSED(problem);
    return true;
}

bool AgentLauncherHostImpl::javaListDetails(QJsonArray *details, QString *problem) {
    if (details == nullptr) return false;
    *details = QJsonArray{};
    const QMap<int, QString> scanned = GlobalJavaSettings::scanLocalJavaVersions();
    const int activeMajor =
        m_owner != nullptr && m_owner->m_javaSettings != nullptr
            ? javaMajorForPath(m_owner->m_javaSettings->javaPath())
            : -1;
    const bool autoSelect = m_owner != nullptr && m_owner->m_javaSettings != nullptr &&
                            m_owner->m_javaSettings->autoSelectJava();
    for (auto it = scanned.cbegin(); it != scanned.cend(); ++it) {
        details->append(QJsonObject{{QStringLiteral("major"), it.key()},
                                    {QStringLiteral("available"), true},
                                    {QStringLiteral("autoSelected"),
                                     autoSelect && it.key() == activeMajor}});
    }
    Q_UNUSED(problem);
    return true;
}

bool AgentLauncherHostImpl::selectJava(int major, QString *problem) {
    if (m_owner == nullptr || m_owner->m_javaSettings == nullptr) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentLauncherHostImpl", "主窗口未接入。");
        }
        return false;
    }
    const QMap<int, QString> scanned = GlobalJavaSettings::scanLocalJavaVersions();
    const QString path = scanned.value(major);
    if (major <= 0 || path.isEmpty()) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentLauncherHostImpl",
                                                   "本机没有发现 Java %1。")
                           .arg(major);
        }
        return false;
    }
    m_owner->m_javaSettings->setJavaPath(path);
    m_owner->m_javaSettings->save();
    return true;
}

bool AgentLauncherHostImpl::backups(QList<AgentHostBackupRef> *items, QString *problem) {
    if (items == nullptr) return false;
    items->clear();
    Q_UNUSED(problem);
    // 新格式（启动器备份目录）与冻结的旧库一起列；旧库只读，恢复前快照一律进新格式。
    for (const AgentBackups::Item &item : AgentBackups::list(QString(), &m_maintenance)) {
        AgentHostBackupRef ref;
        ref.backupId = item.backupId;
        ref.owner = QStringLiteral("agent");
        ref.source = item.legacy() ? QStringLiteral("agent-session") : QStringLiteral("launcher-files");
        ref.label = AgentBackups::label(item);
        ref.sourceSessionId = item.sessionId;
        ref.instanceId = item.instanceId;
        ref.createdAt = item.createdAt;
        ref.bytes = item.bytes;
        ref.restorable = true;
        items->append(ref);
    }
    // 启动器自己的实例/世界备份只列文件（读清单要起一次外部进程，太贵）：只引用不改写。
    const QStringList launcherDirs{BackupFiles::backupDir(BackupFiles::Kind::Instance),
                                   BackupFiles::backupDir(BackupFiles::Kind::World)};
    for (const QString &dirPath : launcherDirs) {
        QDir dir(dirPath);
        if (!dir.exists()) continue;
        const QFileInfoList files = dir.entryInfoList({QStringLiteral("*.zip")}, QDir::Files,
                                                      QDir::Time);
        for (const QFileInfo &file : files) {
            AgentHostBackupRef ref;
            ref.backupId = file.completeBaseName();
            ref.owner = QStringLiteral("launcher");
            ref.source = QStringLiteral("launcher-backup");
            ref.label = file.fileName();
            ref.createdAt = file.lastModified();
            ref.bytes = file.size();
            ref.restorable = false;
            items->append(ref);
            if (items->size() >= 200) break;
        }
    }
    return true;
}

bool AgentLauncherHostImpl::planBackup(const QString &instanceId, const QStringList &scopes,
                                       AgentHostBackupPlan *plan, QString *problem) {
    if (plan == nullptr) return false;
    const QString root = instanceDir(instanceId);
    if (!QFileInfo(root).isDir()) {
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentLauncherHostImpl", "实例目录不存在。");
        return false;
    }
    QStringList relativePaths;
    qint64 bytes = 0;
    const auto addFile = [&](const QString &relative) {
        const QFileInfo info(root + QLatin1Char('/') + relative);
        if (!info.isFile()) return;
        // 数量和大小都不在这里静默截断：范围内的文件全部列入，超过 512 MB 在计划阶段就报错
        // （以前超过 400 个 / 8 MB / 合计 32 MB 的被静默漏掉，备份却报成功）。
        relativePaths.append(relative);
        bytes += info.size();
    };
    for (const QString &scope : scopes) {
        if (scope == QStringLiteral("config")) {
            QDirIterator it(root + QStringLiteral("/config"), QDir::Files, QDirIterator::Subdirectories);
            while (it.hasNext()) {
                it.next();
                addFile(QDir(root).relativeFilePath(it.filePath()));
            }
        } else if (scope == QStringLiteral("mods")) {
            QDirIterator it(modsDir(instanceId), QDir::Files);
            while (it.hasNext()) {
                it.next();
                addFile(QDir(root).relativeFilePath(it.filePath()));
            }
        } else if (scope == QStringLiteral("options")) {
            addFile(QStringLiteral("options.txt"));
        } else if (scope == QStringLiteral("servers")) {
            addFile(QStringLiteral("servers.dat"));
        }
    }
    if (bytes > BackupFiles::kMaxFilesBackupBytes) {
        // 计划和执行之间文件还会变大，`createBackup` 里同一个上限照旧再判一次。
        if (problem != nullptr) *problem = backupTooLargeProblem();
        return false;
    }
    plan->scope = scopes.join(QStringLiteral("+"));
    plan->relativePaths = relativePaths;
    plan->bytes = bytes;
    plan->saveLocation = BackupFiles::backupDir(BackupFiles::Kind::Files);
    return true;
}

bool AgentLauncherHostImpl::createBackup(const QString &sessionId, const QString &instanceId,
                                         const AgentHostBackupPlan &plan, QString *backupId,
                                         QString *problem, QStringList *skipped) {
    const QString root = instanceDir(instanceId);
    // 流式拷贝，单次 512 MB 上限加空间预检；超出整次失败（不做半份备份）。
    // 读不到的文件不再静默略过：列进 `skipped`，由调用方的 summary 说明。
    BackupFiles::Manifest manifest;
    manifest.kind = BackupFiles::Kind::Files;
    manifest.root = QStringLiteral("files");
    manifest.label = instanceId;
    manifest.sourceInstanceId = instanceId;
    manifest.createdAt = QDateTime::currentDateTime();
    manifest.trigger = QString(AgentBackups::kTriggerCreate);
    manifest.sessionId = sessionId;
    if (!plan.scope.isEmpty()) manifest.scope = QStringList{plan.scope};
    const QString filesRoot = BackupFiles::backupDir(BackupFiles::Kind::Files);
    QDir().mkpath(filesRoot);
    const QString id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    const QString dir = QDir(filesRoot).filePath(id);
    // 同步入口（#498）：直接在调用线程上拷，不起后台线程、**不弹嵌套事件循环** ——
    // 工具层一律走 `createBackupAsync()`；留在这里的只有不依赖事件循环的调用方。
    const BackupFiles::WriteResult written = BackupFiles::writeFilesBackupFromDisk(
        manifest, root, plan.relativePaths, dir, {}, true);
    if (!written.ok) {
        if (problem != nullptr) {
            *problem = written.tooLarge ? backupTooLargeProblem() : written.problem;
        }
        return false;
    }
    if (skipped != nullptr) *skipped = written.skipped;
    BackupFiles::pruneFilesBackups(instanceId, sessionId);
    if (backupId != nullptr) *backupId = id;
    return true;
}

bool AgentLauncherHostImpl::createBackupAsync(const QString &sessionId, const QString &instanceId,
                                              const AgentHostBackupPlan &plan,
                                              const BackupCreateCompletion &done,
                                              QString *problem) {
    if (m_owner == nullptr) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentLauncherHostImpl", "主窗口未接入。");
        }
        return false;
    }
    const QString root = instanceDir(instanceId);
    BackupFiles::Manifest manifest;
    manifest.kind = BackupFiles::Kind::Files;
    manifest.root = QStringLiteral("files");
    manifest.label = instanceId;
    manifest.sourceInstanceId = instanceId;
    manifest.createdAt = QDateTime::currentDateTime();
    manifest.trigger = QString(AgentBackups::kTriggerCreate);
    manifest.sessionId = sessionId;
    if (!plan.scope.isEmpty()) manifest.scope = QStringList{plan.scope};
    const QString filesRoot = BackupFiles::backupDir(BackupFiles::Kind::Files);
    QDir().mkpath(filesRoot);
    const QString id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    const QString dir = QDir(filesRoot).filePath(id);
    // #498：单次最多 512 MB 的流式拷贝放后台线程，结果经回调回主线程；工具回调里不再
    // 开嵌套事件循环（等待期间界面照常收点击与关窗，退栈后回到已销毁的调用栈）。
    const QStringList relativePaths = plan.relativePaths;
    auto *watcher = new QFutureWatcher<BackupFiles::WriteResult>(m_owner);
    const auto alive = m_alive;
    QObject::connect(watcher, &QFutureWatcherBase::finished, m_owner,
                     [this, watcher, alive, done, id, instanceId, sessionId] {
                         watcher->deleteLater();
                         if (!alive->load()) return;  // 宿主已随主窗口销毁
                         const BackupFiles::WriteResult written = watcher->result();
                         BackupCreateResult result;
                         if (!written.ok) {
                             result.problem =
                                 written.tooLarge ? backupTooLargeProblem() : written.problem;
                             if (done) done(result);
                             return;
                         }
                         result.skipped = written.skipped;
                         BackupFiles::pruneFilesBackups(instanceId, sessionId);
                         result.ok = true;
                         result.backupId = id;
                         if (done) done(result);
                     });
    watcher->setFuture(QtConcurrent::run([manifest, root, relativePaths, dir] {
        return BackupFiles::writeFilesBackupFromDisk(manifest, root, relativePaths, dir, {}, true);
    }));
    return true;
}

bool AgentLauncherHostImpl::prepareRestore(const QString &backupId, AgentBackups::Item *item,
                                           QString *problem) {
    const auto failWith = [problem](const QString &text) {
        if (problem != nullptr) *problem = text;
        return false;
    };
    AgentBackups::Item found;
    for (const AgentBackups::Item &candidate : AgentBackups::list(QString(), &m_maintenance)) {
        if (candidate.backupId == backupId) found = candidate;
    }
    if (found.backupId.isEmpty()) {
        return failWith(QCoreApplication::translate("AgentLauncherHostImpl", "找不到该备份。"));
    }
    const QString instanceId = found.instanceId;
    if (instanceId.isEmpty()) {
        return failWith(QCoreApplication::translate("AgentLauncherHostImpl", "备份元数据缺少实例 ID，已拒绝还原。"));
    }
    if (!QFileInfo(instanceDir(instanceId)).isDir()) {
        return failWith(QCoreApplication::translate("AgentLauncherHostImpl", "实例目录已不存在。"));
    }
    // 和备份页「从快照恢复…」同三道闸：运行中、正被复制/安装/还原、备份任务进行中。
    if (m_owner != nullptr &&
        ((m_owner->m_launcherManager != nullptr && m_owner->m_launcherManager->isVersionRunning(instanceId)) ||
         m_owner->installingVersionIds().contains(instanceId) ||
         (m_owner->m_backupController != nullptr && m_owner->m_backupController->busy()))) {
        return failWith(QCoreApplication::translate("AgentLauncherHostImpl", "实例正在运行或正被其他操作占用，已拒绝还原。请等待结束后再试。"));
    }
    // 新增的一道闸：这个实例有活动修复事务时不还原（智能体正在改它，两边会互相踩）。
    {
        AgentRepairTransactionStore transactions;
        AgentRepairTransactionRecord active;
        if (transactions.activeForInstance(instanceId, &active, nullptr)) {
            return failWith(QCoreApplication::translate(
                "AgentLauncherHostImpl", "智能体正在修复此实例，请等修复结束后再还原。"));
        }
    }
    if (item != nullptr) *item = found;
    return true;
}

AgentLauncherHostImpl::RestoreWork AgentLauncherHostImpl::runRestoreWork(
    const AgentBackups::Item &item, const QString &root, const QString &sessionId,
    AgentBackupIndex maintenance) {
    RestoreWork result;
    BackupFiles::Manifest safety;
    safety.root = QStringLiteral("files");
    safety.label = item.instanceId;
    safety.sourceInstanceId = item.instanceId;
    safety.sessionId = sessionId;
    // 修复备份：放回原文件、删掉修复新增的文件（`item.added`）；先给被删的那些做安全备份。
    if (!AgentBackups::readFiles(item, &maintenance, &result.files, &result.readProblem)) {
        return result;
    }
    const auto budget = AgentBackups::safetyBudget(item, AgentRepairTransactionStore{});
    QSet<QString> unverified;
    for (const QString &path : item.added) {
        if (!item.addedHashes.contains(path)) unverified.insert(path.toLower());
    }
    result.restored = BackupFiles::restoreFiles(root, result.files, safety, item.added,
                                                item.addedHashes, {}, budget, item.settings,
                                                unverified);
    return result;
}

AgentLauncherHostImpl::BackupRestoreResult AgentLauncherHostImpl::finishRestore(
    const QString &sessionId, const AgentBackups::Item &item, const RestoreWork &work) {
    BackupRestoreResult result;
    BackupFiles::pruneFilesBackups(item.instanceId, sessionId);
    if (!work.readProblem.isEmpty()) {
        result.problem = work.readProblem;
        return result;
    }
    if (!work.restored.ok) {
        result.problem = work.restored.problem;
        return result;
    }
    // 文件都回去了才动设置：当前值等于修复写入的 new 才改回 old；
    // 修复后被玩家改过的那几项列进 `skippedSettings`，不覆盖。
    QStringList skipped;
    const QString settingsProblem = AgentBackups::restoreManifestSettings(
        item.settings,
        [this](const QString &key) {
            AgentHostSettings current;
            QString readProblem;
            if (!settings(&current, &readProblem)) return QJsonValue();
            return current.values.value(key);
        },
        [this](const QString &key, const QJsonValue &value, QString *applyProblem) {
            return applySetting(key, value, nullptr, applyProblem);
        },
        &skipped);
    result.skippedSettings = skipped;
    result.keptModified = work.restored.keptModified;
    if (!settingsProblem.isEmpty()) {
        result.problem = settingsProblem;
        return result;
    }
    result.preRestoreBackupId =
        work.restored.safetyZip.isEmpty() ? QString() : QFileInfo(work.restored.safetyZip).fileName();
    result.ok = true;
    return result;
}

bool AgentLauncherHostImpl::restoreBackup(const QString &sessionId, const QString &backupId,
                                          QString *preRestoreBackupId, QString *problem,
                                          QStringList *skippedSettings,
                                          QStringList *keptModified) {
    AgentBackups::Item item;
    if (!prepareRestore(backupId, &item, problem)) return false;
    const QString root = instanceDir(item.instanceId);
    // 同步入口（#498）：直接在调用线程上读清单与写回，不起后台线程、不弹嵌套事件循环；
    // 工具层一律走 `restoreBackupAsync()`。
    if (m_owner != nullptr) m_owner->markFileOperationBusy(item.instanceId);
    const RestoreWork work = runRestoreWork(item, root, sessionId, m_maintenance);
    if (m_owner != nullptr) m_owner->releaseFileOperationBusy(item.instanceId);
    const BackupRestoreResult result = finishRestore(sessionId, item, work);
    if (skippedSettings != nullptr) *skippedSettings = result.skippedSettings;
    if (keptModified != nullptr) *keptModified = result.keptModified;
    if (!result.ok) {
        if (problem != nullptr) *problem = result.problem;
        return false;
    }
    if (preRestoreBackupId != nullptr) *preRestoreBackupId = result.preRestoreBackupId;
    return true;
}

bool AgentLauncherHostImpl::restoreBackupAsync(const QString &sessionId, const QString &backupId,
                                               const BackupRestoreCompletion &done,
                                               QString *problem) {
    if (m_owner == nullptr) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentLauncherHostImpl", "主窗口未接入。");
        }
        return false;
    }
    AgentBackups::Item item;
    if (!prepareRestore(backupId, &item, problem)) return false;
    const QString root = instanceDir(item.instanceId);
    // #498：读清单（流式核 sha1）和写回放后台线程，结果经回调回主线程；忙碌标记在开工前打、
    // 收尾时撤，都在主线程。
    m_owner->markFileOperationBusy(item.instanceId);
    const AgentBackupIndex maintenance = m_maintenance;
    auto *watcher = new QFutureWatcher<RestoreWork>(m_owner);
    const auto alive = m_alive;
    QObject::connect(watcher, &QFutureWatcherBase::finished, m_owner,
                     [this, watcher, alive, done, item, sessionId] {
                         watcher->deleteLater();
                         if (!alive->load()) return;  // 宿主已随主窗口销毁
                         if (m_owner != nullptr) m_owner->releaseFileOperationBusy(item.instanceId);
                         const RestoreWork work = watcher->result();
                         const BackupRestoreResult result = finishRestore(sessionId, item, work);
                         if (done) done(result);
                     });
    watcher->setFuture(QtConcurrent::run([item, root, sessionId, maintenance] {
        return runRestoreWork(item, root, sessionId, maintenance);
    }));
    return true;
}


bool AgentLauncherHostImpl::loaderStatus(const QString &instanceId, QJsonObject *data,
                                         QString *problem) {
    if (data == nullptr || m_owner == nullptr || m_owner->m_versionManager == nullptr) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentLauncherHostImpl", "版本管理未接入。");
        }
        return false;
    }
    // 实例 json 的 `inheritsFrom` 就是它挂在哪一个加载器目录上（自立的原版实例为空）。
    // 路径走 `InstanceFiles::jsonPath()`，与 `VersionManager::rawVersionJson()` 同一处解析：
    // 目录被外部改名之后里面的 json 还叫老名字，不能按 `<instanceId>.json` 硬拼。
    const QString jsonPath = InstanceFiles::jsonPath(instanceId);
    const QString relative = relativeToMinecraft(jsonPath);
    QString loaderId;
    QFile json(jsonPath);
    const bool jsonExists = json.open(QIODevice::ReadOnly);
    if (jsonExists) {
        const QJsonObject object = QJsonDocument::fromJson(json.readAll()).object();
        loaderId = object.value(QStringLiteral("inheritsFrom")).toString();
    }
    // 加载器类型与版本走 `factsFor()`：它能直接从版本 json 的 `libraries` 里认出
    // `net.fabricmc:fabric-loader:<ver>`（扁平实例就靠这一条），而 `displayParts()` 只读
    // `wtfml.meta` —— meta 里缺 `loaderVersion` 时它是空串，于是扁平实例会被报成“没装加载器”。
    const AgentDiagnosticProjection::InstanceFacts facts = factsFor(instanceId);
    const VersionDisplayParts parts = m_owner->m_versionManager->displayParts(instanceId);
    const QString loaderType = !facts.loaderName.isEmpty() ? facts.loaderName.toLower()
                                                          : parts.loaderName.toLower();
    const QString loaderVersion =
        !facts.loaderVersion.isEmpty() ? facts.loaderVersion : parts.loaderVersion;
    const QString minecraftVersion =
        !facts.minecraftVersion.isEmpty()
            ? facts.minecraftVersion
            : m_owner->m_versionManager->instanceMinecraftVersion(instanceId);
    // 三种形状：挂在外部加载器目录上（inherited）、自己就是扁平自包含目录（flat）、原版。
    // json 不在时不能凭 `wtfml.meta` 里的加载器字段把它报成 flat/inherited：
    // 档案本身缺失，型号与版本都无从核对。
    const QString layout = !jsonExists              ? QStringLiteral("vanilla")
                          : !loaderId.isEmpty()     ? QStringLiteral("inherited")
                          : !loaderType.isEmpty()   ? QStringLiteral("flat")
                                                    : QStringLiteral("vanilla");
    const bool loaderDirExists =
        !loaderId.isEmpty() && QFileInfo::exists(AppPaths::versionDir(loaderId));
    const bool loaderAvailable =
        jsonExists && (layout == QStringLiteral("flat")       ? !loaderType.isEmpty()
                       : layout == QStringLiteral("inherited") ? loaderDirExists
                                                              : false);
    *data = QJsonObject{{QStringLiteral("instanceId"), instanceId},
                        {QStringLiteral("loaderId"), loaderId},
                        {QStringLiteral("loaderType"), loaderType},
                        {QStringLiteral("loaderVersion"), loaderVersion},
                        {QStringLiteral("minecraftVersion"), minecraftVersion},
                        {QStringLiteral("relativeJsonPath"), relative},
                        {QStringLiteral("jsonExists"), jsonExists},
                        {QStringLiteral("loaderDirExists"), loaderDirExists},
                        {QStringLiteral("layout"), layout},
                        // 扁平实例没有外部目录可查：json 在、加载器认得出来就是可用。
                        {QStringLiteral("loaderAvailable"), loaderAvailable}};
    return true;
}

void AgentLauncherHostImpl::invalidateVersionCache(const QString &instanceId) {
    if (m_owner == nullptr || m_owner->m_versionManager == nullptr) return;
    m_owner->m_versionManager->invalidateVersionCache(instanceId);
}

bool AgentLauncherHostImpl::installLoaderVersion(const QString &minecraftVersion,
                                                 const QString &loaderKind,
                                                 const QString &loaderVersion,
                                                 const LoaderInstallCompletion &done,
                                                 QString *problem) {
    if (m_owner == nullptr || m_owner->m_versionManager == nullptr) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentLauncherHostImpl", "版本管理未接入。");
        }
        return false;
    }
    VersionManager *versions = m_owner->m_versionManager;
    VersionManager::LoaderKind kind = VersionManager::LoaderKind::Fabric;
    if (!loaderKindFromText(loaderKind, &kind)) kind = VersionManager::LoaderKind::Fabric;
    if (minecraftVersion.trimmed().isEmpty() || loaderVersion.trimmed().isEmpty()) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentLauncherHostImpl",
                                                   "Minecraft 版本或加载器版本为空。");
        }
        return false;
    }
    // 目录名先算出来：`installLoaderVersion` 装的就是这个 id（Fabric/Quilt 由 profile 决定，
    // Forge/NeoForge 是 `1.20.1-forge-47.x` / `neoforge-21.1.215` 那种形状）。这里只用于
    // Fabric/Quilt 的框架 id。
    QString expectedId;
    if (kind == VersionManager::LoaderKind::Fabric) {
        expectedId = LoaderMeta::fabricLoaderId(minecraftVersion, loaderVersion);
    } else if (kind == VersionManager::LoaderKind::Quilt) {
        expectedId = LoaderMeta::quiltLoaderId(minecraftVersion, loaderVersion);
    }
    if (!expectedId.isEmpty() && QFileInfo::exists(AppPaths::versionDir(expectedId))) {
        // 已经装过同一版本：直接算成功（幂等，不重复下载）。
        if (done) done(true, expectedId, QString());
        return true;
    }
    // #498：版本管理器正忙时当场拒绝。它只会发一句提示、**不发终态信号**，照旧等下去就是
    // 白等 15 分钟再报「没有回报终态」。
    if (versions->isLoaderInstalling() || versions->isNamedInstanceInstalling() ||
        versions->isModpackImporting() || versions->isDownloading() ||
        !versions->busyVersionId().isEmpty()) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate(
                "AgentLauncherHostImpl", "已有安装或下载正在进行，请等结束后再试。");
        }
        return false;
    }
    if (m_loaderInstall.active) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentLauncherHostImpl",
                                                   "已有一次加载器安装正在进行。");
        }
        return false;
    }

    // 安装器要跑在一个够新的 Java 上：不再传空串让子进程去 PATH 里碰运气。
    const int requiredMajor = requiredInstallerJavaMajor(versions, minecraftVersion);
    const QString configuredJava = m_owner->m_javaSettings != nullptr
                                       ? m_owner->m_javaSettings->javaPath()
                                       : QString();
    QString installerJava = configuredJava;
    QString javaReason;
    if (!GlobalJavaSettings::installerJavaFor(requiredMajor, configuredJava, &installerJava,
                                              &javaReason)) {
        const bool needsInstaller = kind == VersionManager::LoaderKind::Forge ||
                                    kind == VersionManager::LoaderKind::NeoForge ||
                                    kind == VersionManager::LoaderKind::OptiFine;
        if (needsInstaller) {
            if (problem != nullptr) {
                const QString safeReason =
                    AgentDiagnosticProjection::scrubLogText(javaReason);
                *problem = QCoreApplication::translate(
                               "AgentLauncherHostImpl",
                               "已尝试本机检测到的 Java 与启动器管理的 Java %1 运行时，但未能启动安装器：%2")
                               .arg(requiredMajor)
                               .arg(safeReason);
            }
            return false;
        }
        installerJava = configuredJava;
    }

    // #498：真正异步 —— 接上终态信号、起一次看门狗就返回。`versionDownloadFinished` 是公共收尾
    // 信号（补全、导入、安装都发），所以按这一发要装的目录名认：算得出来就精确匹配，算不出来
    // （OptiFine 由安装器自己拼）时退到「版本管理器已经不在装加载器」。
    m_loaderInstall.active = true;
    m_loaderInstall.gameVersion = minecraftVersion;
    m_loaderInstall.wantedId = expectedId;
    switch (kind) {
    case VersionManager::LoaderKind::Forge:
        m_loaderInstall.wantedId = LoaderMeta::forgeLoaderId(minecraftVersion, loaderVersion);
        break;
    case VersionManager::LoaderKind::NeoForge:
        m_loaderInstall.wantedId = LoaderMeta::neoforgeLoaderId(loaderVersion);
        break;
    default:
        break;
    }
    m_loaderInstall.done = done;
    const auto alive = m_alive;
    m_loaderInstall.connection = QObject::connect(
        versions, &VersionManager::versionDownloadFinished, m_owner,
        [this, alive](const QString &id, bool ok, const QString &message) {
            if (!alive->load() || !m_loaderInstall.active) return;
            const QString wanted = m_loaderInstall.wantedId;
            const QString game = m_loaderInstall.gameVersion;
            const bool idMatches = !wanted.isEmpty()
                                       ? (id == wanted || id == game)
                                       : (id == game || id.startsWith(game + QLatin1Char('-')));
            // 版本管理器还在装我们这一发 → 这条终态是别人的下载，忽略。
            if (!idMatches && m_owner != nullptr && m_owner->m_versionManager != nullptr &&
                m_owner->m_versionManager->isLoaderInstalling()) {
                return;
            }
            finishLoaderInstall(ok, id, ok ? QString() : message);
        },
        Qt::DirectConnection);
    if (m_loaderInstall.watchdog == nullptr) {
        m_loaderInstall.watchdog = new QTimer(m_owner);
        m_loaderInstall.watchdog->setSingleShot(true);
        QObject::connect(m_loaderInstall.watchdog, &QTimer::timeout, m_owner, [this, alive] {
            if (!alive->load() || !m_loaderInstall.active) return;
            finishLoaderInstall(false, QString(),
                                QCoreApplication::translate("AgentLauncherHostImpl",
                                                            "加载器安装没有回报终态（可能已中断）。"));
        });
    }
    m_loaderInstall.watchdog->start(15 * 60 * 1000);  // 装加载器要下库和资源，给足 15 分钟
    versions->installLoaderVersion(minecraftVersion, kind, installerJava, loaderVersion);
    if (m_loaderInstall.active && !versions->isLoaderInstalling()) {
        // 起手就被拒（版本管理器刚被别人占上、或这种加载器还没接通）：当场收尾，不等看门狗。
        finishLoaderInstall(false, QString(),
                            QCoreApplication::translate(
                                "AgentLauncherHostImpl",
                                "加载器安装未能开始（版本管理器正忙，或暂不支持该加载器）。"));
    }
    return true;
}

void AgentLauncherHostImpl::finishLoaderInstall(bool ok, const QString &loaderId,
                                                const QString &problem) {
    if (!m_loaderInstall.active) return;
    m_loaderInstall.active = false;
    if (m_loaderInstall.connection) {
        QObject::disconnect(m_loaderInstall.connection);
        m_loaderInstall.connection = {};
    }
    if (m_loaderInstall.watchdog != nullptr) m_loaderInstall.watchdog->stop();
    const LoaderInstallCompletion callback = std::move(m_loaderInstall.done);
    m_loaderInstall.done = nullptr;
    m_loaderInstall.wantedId.clear();
    m_loaderInstall.gameVersion.clear();
    if (callback) callback(ok, loaderId, problem);
}

bool AgentLauncherHostImpl::loaderVersions(const QString &instanceId, const QString &loader,
                                           const QString &minecraftVersion,
                                           QStringList *versionsOut, QList<bool> *stableOut,
                                           QString *problem, QString *errorCode) {
    // #498：等版本管理器的回复要网络与事件循环，同步入口只能开嵌套事件循环 —— 工具回调里那样
    // 做，等待期间界面照常收点击与关窗，退栈后直接回到已销毁的调用栈。产品宿主只在异步入口
    // （`loaderVersionsAsync()`）里等；工具层一律走异步入口。
    Q_UNUSED(instanceId);
    Q_UNUSED(loader);
    Q_UNUSED(minecraftVersion);
    if (versionsOut != nullptr) versionsOut->clear();
    if (stableOut != nullptr) stableOut->clear();
    if (problem != nullptr) {
        *problem = QCoreApplication::translate("AgentLauncherHostImpl",
                                               "此宿主只提供异步的加载器版本列表入口。");
    }
    if (errorCode != nullptr) *errorCode = QStringLiteral("unsupported_operation");
    return false;
}

bool AgentLauncherHostImpl::loaderVersionsAsync(const QString &instanceId, const QString &loader,
                                                const QString &minecraftVersion,
                                                const LoaderVersionsCompletion &done,
                                                QString *problem) {
    const auto fail = [problem](const QString &message) {
        if (problem != nullptr) *problem = message;
        return false;
    };
    if (m_owner == nullptr || m_owner->m_versionManager == nullptr) {
        return fail(QCoreApplication::translate("AgentLauncherHostImpl", "版本管理未接入。"));
    }

    // 加载器没指定就用实例当前那个；识别得出 Forge 就不会拿 Fabric 列表冒充。
    const AgentDiagnosticProjection::InstanceFacts facts = factsFor(instanceId);
    const VersionDisplayParts parts = m_owner->m_versionManager->displayParts(instanceId);
    VersionManager::LoaderKind kind = VersionManager::LoaderKind::Fabric;
    const QString explicitLoader = loader.trimmed();
    if (!explicitLoader.isEmpty()) {
        if (!loaderKindFromText(explicitLoader, &kind)) {
            return fail(QCoreApplication::translate(
                            "AgentLauncherHostImpl", "无法识别加载器类型：%1。")
                            .arg(explicitLoader));
        }
    } else {
        QString inferred = facts.loaderName.trimmed();
        if (inferred.isEmpty()) inferred = parts.loaderName.trimmed();
        if (inferred.isEmpty() || !loaderKindFromText(inferred, &kind)) {
            return fail(QCoreApplication::translate(
                "AgentLauncherHostImpl",
                "无法识别此实例的加载器类型，未能获取加载器版本列表。"));
        }
    }
    QString targetGame = minecraftVersion.trimmed();
    if (targetGame.isEmpty()) targetGame = facts.minecraftVersion.trimmed();
    if (targetGame.isEmpty()) {
        targetGame = m_owner->m_versionManager->instanceMinecraftVersion(instanceId);
    }
    if (targetGame.isEmpty()) {
        return fail(QCoreApplication::translate(
            "AgentLauncherHostImpl",
            "无法识别此实例的 Minecraft 版本，未能获取加载器版本列表。"));
    }

    const QString cacheKey = loaderKindName(kind) + QLatin1Char('\n') + targetGame;
    const QDateTime now = QDateTime::currentDateTimeUtc();
    const auto cached = m_loaderVersionCache.constFind(cacheKey);
    if (cached != m_loaderVersionCache.constEnd() && cached->fetchedAt.isValid() &&
        cached->fetchedAt.secsTo(now) <= kLoaderVersionCacheSeconds) {
        LoaderVersionsResult result;
        result.ok = true;
        result.versions = cached->versions;
        result.stable = cached->stable;
        if (done) done(result);
        return true;
    }

    QSharedPointer<LoaderVersionRequestState> state = m_loaderVersionRequests.value(cacheKey);
    const bool isNew = !state;
    if (isNew) {
        state = QSharedPointer<LoaderVersionRequestState>::create();
        m_loaderVersionRequests.insert(cacheKey, state);
    }
    if (done) state->waiters.append(done);
    if (isNew) {
        // 先登记等待者并起看门狗，再发起请求：若 requestLoaderVersions() 同步发出
        // loaderVersionsFetched（Qt::DirectConnection），finishLoaderVersionRequest() 也能
        // 当场收尾并把结果交给 done，不会丢通知或漏停定时器。
        const auto alive = m_alive;
        state->timer = new QTimer(m_owner);
        state->timer->setSingleShot(true);
        QObject::connect(state->timer, &QTimer::timeout, m_owner,
                         [this, state, cacheKey, alive] {
                             if (!alive->load() || state->finished) return;
                             state->ok = false;
                             state->failure = QCoreApplication::translate(
                                 "AgentLauncherHostImpl", "获取加载器版本列表超时（35 秒）。");
                             state->errorCode = QStringLiteral("timeout");
                             finishLoaderVersionRequest(cacheKey, state);
                         });
        state->connection = QObject::connect(
            m_owner->m_versionManager, &VersionManager::loaderVersionsFetched, m_owner,
            [this, state, cacheKey, kind, targetGame, alive](
                const QString &gameVersion, VersionManager::LoaderKind fetched, bool ok,
                const LoaderMeta::LoaderVersionList &list, const QString &errorMessage) {
                if (!alive->load() || state->finished || fetched != kind ||
                    gameVersion != targetGame) {
                    return;
                }
                state->ok = ok;
                if (!ok) {
                    state->failure = errorMessage;
                    state->errorCode = VersionManager::loaderInstallSupported(kind)
                                           ? QStringLiteral("network_error")
                                           : QStringLiteral("unsupported_operation");
                } else {
                    for (const LoaderMeta::LoaderVersionEntry &entry : list) {
                        state->versions.append(entry.version);
                        state->stable.append(entry.stable);
                    }
                    m_loaderVersionCache.insert(cacheKey, {QDateTime::currentDateTimeUtc(),
                                                           state->versions, state->stable});
                }
                finishLoaderVersionRequest(cacheKey, state);
            },
            Qt::DirectConnection);
        state->timer->start(kLoaderVersionsWaitMs);
        m_owner->m_versionManager->requestLoaderVersions(targetGame, kind);
    }
    return true;
}

void AgentLauncherHostImpl::finishLoaderVersionRequest(
    const QString &cacheKey, const QSharedPointer<LoaderVersionRequestState> &state) {
    if (state.isNull() || state->finished) return;
    state->finished = true;
    if (state->connection) {
        QObject::disconnect(state->connection);
        state->connection = {};
    }
    if (state->timer != nullptr) {
        state->timer->stop();
        state->timer->deleteLater();
        state->timer = nullptr;
    }
    if (m_loaderVersionRequests.value(cacheKey) == state) m_loaderVersionRequests.remove(cacheKey);
    LoaderVersionsResult result;
    result.ok = state->ok;
    result.versions = state->versions;
    result.stable = state->stable;
    result.problem = state->failure;
    result.errorCode = state->errorCode;
    const QList<LoaderVersionsCompletion> waiters = std::move(state->waiters);
    state->waiters.clear();
    for (const LoaderVersionsCompletion &waiter : waiters) {
        if (waiter) waiter(result);
    }
}

bool AgentLauncherHostImpl::upgradeInspect(const QString &instanceId, const QString &targetId,
                                           QJsonObject *data, QString *problem) {
    Q_UNUSED(problem);
    if (m_owner == nullptr || data == nullptr) return false;
    const VersionDisplayParts source = m_owner->m_versionManager->displayParts(instanceId);
    const QString sourceGame = source.realVersion.isEmpty() ? source.id : source.realVersion;
    QString sourceLoaderVersion;
    const QString sourceLoader = InstancePagesController::loaderName(
        source, m_owner->m_versionManager, &sourceLoaderVersion);
    QJsonArray targets;
    qsizetype total = 0;
    const QStringList ids = selectUpgradeTargetIds(m_owner->m_versionManager->installedVersions(),
                                                   instanceId, targetId, total);
    for (const QString &id : ids) {
        const VersionDisplayParts target = m_owner->m_versionManager->displayParts(id);
        const QString targetGame = target.realVersion.isEmpty() ? target.id : target.realVersion;
        QString targetLoaderVersion;
        const QString targetLoader = InstancePagesController::loaderName(
            target, m_owner->m_versionManager, &targetLoaderVersion);
        const TransferPlanner::Compatibility compatibility = TransferPlanner::compatibility(
            sourceGame, sourceLoader, targetGame, targetLoader);
        targets.append(QJsonObject{
            {QStringLiteral("id"), id},
            {QStringLiteral("name"), m_owner->instanceDisplayName(id)},
            {QStringLiteral("gameVersion"), targetGame},
            {QStringLiteral("loaderName"), targetLoader},
            {QStringLiteral("loaderVersion"), targetLoaderVersion},
            {QStringLiteral("compatibility"), TransferPlanner::compatibilityName(compatibility)},
            // 智能体看到的这一句必须和向导的默认行为一致（向导默认替换为平台适配版），
            // 不能用迁移那份「默认不迁移模组」的说法。
            {QStringLiteral("compatibilityText"),
             TransferPlanner::upgradeWizardText(compatibility, sourceGame, sourceLoader, targetGame,
                                                targetLoader)}});
    }
    QJsonArray recentAttempts;
    for (const UpgradeAttemptMemory::Entry &entry :
         UpgradeAttemptMemory::read(AppPaths::launcherGameDataDir())) {
        if (entry.instanceId != instanceId) continue;
        recentAttempts.append(QJsonObject{
            {QStringLiteral("gameVersion"), entry.game},
            {QStringLiteral("loader"), entry.loader},
            {QStringLiteral("loaderVersion"), entry.loaderVersion},
            {QStringLiteral("reportId"), entry.reportId},
            {QStringLiteral("at"), entry.at}});
        if (recentAttempts.size() >= 5) break;
    }
    *data = QJsonObject{{QStringLiteral("instance"), factsFor(instanceId).toJson()},
                        {QStringLiteral("targets"), targets},
                        {QStringLiteral("total"), qint64(total)},
                        {QStringLiteral("recentAttempts"), recentAttempts}};
    return true;
}

bool AgentLauncherHostImpl::openPage(const QString &page, const QString &instanceId,
                                     QString *problem) {
    if (m_owner == nullptr) return false;
    QString pageKey;
    if (page == QStringLiteral("instance-settings")) {
        pageKey = QStringLiteral("overview");
    } else if (page == QStringLiteral("logs")) {
        pageKey = QStringLiteral("logs");
    } else if (page == QStringLiteral("backups")) {
        pageKey = QStringLiteral("worldbackup");
    } else if (page == QStringLiteral("integrity")) {
        pageKey = QStringLiteral("integrity");
    } else if (page == QStringLiteral("upgrade")) {
        pageKey = QStringLiteral("upgrade");
    } else {
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentLauncherHostImpl", "未知页面。");
        return false;
    }
    if (instanceId.isEmpty()) {
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentLauncherHostImpl", "会话尚未锁定实例。");
        return false;
    }
    m_owner->openInstanceSettings(instanceId, pageKey);
    if (page == QStringLiteral("upgrade")) {
        m_owner->appendLog(QCoreApplication::translate(
            "AgentLauncherHostImpl",
            "智能体已打开实例升级页面；目标版本和加载器仍需由用户确认。"));
        // 工具调用可能正处在智能体自己的事件循环里。把提示排到下一轮，
        // 避免在工具回调中同步打开嵌套弹窗，阻塞页面切换和工具收尾。
        const QPointer<MainWindow> ownerGuard(m_owner);
        QTimer::singleShot(0, m_owner, [ownerGuard] {
            if (ownerGuard == nullptr || ownerGuard->m_ui == nullptr) return;
            InlineMessage::information(
                ownerGuard->m_ui->overlay(),
                QCoreApplication::translate("AgentLauncherHostImpl", "智能体已打开升级页面"),
                QCoreApplication::translate(
                    "AgentLauncherHostImpl",
                    "智能体只能打开升级入口，不能替你确认目标版本。请在页面中选择对应的 Minecraft、加载器和版本后继续。"));
        });
    }
    return true;
}

bool AgentLauncherHostImpl::startTestLaunch(const QString &instanceId, const QString &workspaceId,
                                            const AgentTestLaunchOptions &options,
                                            const Completion &done, QString *problem) {
    if (m_testLaunchRunner == nullptr) {
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentLauncherHostImpl", "测试启动未接入。");
        return false;
    }
    return m_testLaunchRunner->start(instanceId, workspaceId, options, done, problem);
}

void AgentLauncherHostImpl::cancelTestLaunch() {
    if (m_testLaunchRunner != nullptr) m_testLaunchRunner->cancel();
}

bool AgentLauncherHostImpl::beginTransaction(const QString &instanceId,
                                              const QStringList &scopes,
                                              const AgentRepairBudgetRequest &budget,
                                              const BeginCompletion &done, QString *problem) {
    if (m_repairRunner == nullptr) {
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentLauncherHostImpl", "修复事务未接入。");
        return false;
    }
    return m_repairRunner->begin(instanceId, scopes, budget, done, problem);
}

bool AgentLauncherHostImpl::measureTransaction(const QString &instanceId,
                                               const QStringList &scopes, qint64 *scopeBytes,
                                               QString *problem) {
    if (m_repairRunner == nullptr) {
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentLauncherHostImpl", "修复事务未接入。");
        return false;
    }
    return m_repairRunner->measureScopeBytes(instanceId, scopes, scopeBytes, problem);
}

bool AgentLauncherHostImpl::finishTransaction(const QString &transactionId, bool commit,
                                              const FinishCompletion &done, QString *problem) {
    if (m_repairRunner == nullptr) {
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentLauncherHostImpl", "修复事务未接入。");
        return false;
    }
    return m_repairRunner->finish(transactionId, commit, done, problem);
}

bool AgentLauncherHostImpl::runningGameProcess(const QString &instanceId, qint64 *processId,
                                               QString *problem) {
    if (m_owner == nullptr || m_owner->m_launcherManager == nullptr) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentLauncherHostImpl",
                                                   "启动器还没准备好，读不到运行中的游戏进程。");
        }
        return false;
    }
    // 同一个实例多开时取最近启动的那一份：那一趟最可能是玩家正在玩的那一趟。
    const LauncherManager::GameSession *newest = nullptr;
    const QList<LauncherManager::GameSession> games = m_owner->m_launcherManager->runningGames();
    for (const LauncherManager::GameSession &game : games) {
        if (game.versionId != instanceId || game.processId <= 0) continue;
        if (newest == nullptr || game.startedAtMs > newest->startedAtMs) newest = &game;
    }
    if (newest == nullptr) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate(
                "AgentLauncherHostImpl",
                "这个实例现在没有正在运行的游戏进程；先启动游戏再采样。");
        }
        return false;
    }
    if (processId != nullptr) *processId = newest->processId;
    return true;
}

bool AgentLauncherHostImpl::serverFacts(const QString &serverId, QJsonObject *data, QString *problem,
                                        QString *errorCode) {
    if (data == nullptr) return false;
    if (!ServerRegistry::serverExists(serverId)) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentLauncherHostImpl",
                                                   "这台服务端已不在当前游戏目录。");
        }
        if (errorCode != nullptr) *errorCode = QStringLiteral("not_found");
        return false;
    }
    QString describeProblem;
    const ServerRegistry::Entry entry = ServerRegistry::describe(serverId, &describeProblem);
    QString metaProblem;
    const ServerModel::Info info = ServerRegistry::readMeta(serverId, &metaProblem);

    // 白名单：只搬事实，不搬任何路径（`dirPath` / `javaPath` 都不进模型输出）。
    QJsonObject out{{QStringLiteral("name"), entry.name},
                    {QStringLiteral("flavor"), ServerInstall::flavorToken(entry.flavor)},
                    {QStringLiteral("flavorKnown"), entry.flavorKnown},
                    {QStringLiteral("installed"), entry.installed},
                    {QStringLiteral("gameVersion"), entry.gameVersion},
                    {QStringLiteral("loaderVersion"), entry.loaderVersion},
                    {QStringLiteral("buildId"), entry.buildId},
                    {QStringLiteral("eulaAccepted"), entry.eulaAccepted},
                    {QStringLiteral("java"),
                     QJsonObject{{QStringLiteral("configured"), !info.javaPath.isEmpty()},
                                 {QStringLiteral("auto"), info.autoJava}}},
                    {QStringLiteral("memory"),
                     QJsonObject{{QStringLiteral("memoryMb"), info.memoryMb},
                                 {QStringLiteral("auto"), info.autoMemory},
                                 {QStringLiteral("followGlobal"), info.followGlobalMemory}}},
                    {QStringLiteral("restartOnCrash"), info.restartOnCrash},
                    {QStringLiteral("restartMaxAttempts"), info.restartMaxAttempts}};
    if (entry.port >= 0) out.insert(QStringLiteral("port"), entry.port);
    if (!entry.note.isEmpty()) out.insert(QStringLiteral("note"), entry.note);
    if (!info.jvmArguments.isEmpty()) {
        out.insert(QStringLiteral("jvmArguments"), info.jvmArguments);
    }
    *data = out;
    return true;
}

bool AgentLauncherHostImpl::jfrTools(const QString &instanceId, QString *jcmdPath, QString *jfrPath,
                                     QString *problem) {
    if (m_owner == nullptr) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentLauncherHostImpl",
                                                   "启动器还没准备好，找不到 JFR 工具。");
        }
        return false;
    }
    // 先看这一趟游戏用的 Java 旁边有没有（会话事实里记着当初挑的那条路径）。
    QString javaPath;
    if (m_owner->m_launcherManager != nullptr) {
        const QList<LauncherManager::GameSession> games = m_owner->m_launcherManager->runningGames();
        for (const LauncherManager::GameSession &game : games) {
            if (game.versionId != instanceId || game.processId <= 0) continue;
            if (m_owner->m_gameSessionController != nullptr) {
                javaPath = m_owner->m_gameSessionController->sessionFacts(game.sessionId).javaPath;
            }
            break;
        }
    }
    QString jcmd;
    QString jfr;
    if (!javaPath.isEmpty()) {
        const QDir bin(QFileInfo(javaPath).absoluteDir());
        const QString jcmdCandidate = bin.filePath(QStringLiteral("jcmd.exe"));
        if (QFileInfo::exists(jcmdCandidate)) jcmd = jcmdCandidate;
        const QString jfrCandidate = bin.filePath(QStringLiteral("jfr.exe"));
        if (QFileInfo::exists(jfrCandidate)) jfr = jfrCandidate;
    }
    if (jcmd.isEmpty()) jcmd = QStandardPaths::findExecutable(QStringLiteral("jcmd"));
    if (jfr.isEmpty()) jfr = QStandardPaths::findExecutable(QStringLiteral("jfr"));
    if (jcmd.isEmpty() || jfr.isEmpty()) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate(
                "AgentLauncherHostImpl",
                "找不到 jcmd 与 jfr：这一趟用的 Java 旁边没有，PATH 上也没有。"
                "JRE 不带这两个工具，需要用 JDK 启动游戏，或把 JDK 的 bin 放进 PATH。");
        }
        return false;
    }
    if (jcmdPath != nullptr) *jcmdPath = jcmd;
    if (jfrPath != nullptr) *jfrPath = jfr;
    return true;
}
