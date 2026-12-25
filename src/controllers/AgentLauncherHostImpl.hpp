/**
 * @file AgentLauncherHostImpl.hpp
 * @brief `AgentLauncherHost` 的产品实现：把智能体工具接到现有的 VersionManager /
 * GlobalJavaSettings / BackupFiles / VersionIntegrity 上。
 *
 * 依赖规则：这一层在 `src/controllers/`，可以 include `MainWindow` 与业务层；`src/agent/`
 * 只认 `AgentLauncherHost` 那张纯虚表。
 *
 * 约束：所有方法同步执行、不弹嵌套事件循环。完整性体检按时间预算跑，超时回部分结果。
 */

#pragma once

#include "agent/AgentBackupIndex.hpp"
#include "agent/AgentLaunchHost.hpp"
#include "agent/AgentLauncherHost.hpp"
#include "agent/AgentModHost.hpp"
#include "agent/AgentRepairHost.hpp"
#include "ResourceInstallController.hpp"

#include <QDateTime>
#include <QHash>
#include <QJsonArray>
#include <QSharedPointer>
#include <atomic>
#include <memory>

class MainWindow;
class AgentTestLaunchRunner;
class AgentRepairRunner;
class DownloadManager;

class AgentLauncherHostImpl final : public AgentLauncherHost,
                                    public AgentLaunchHost,
                                    public AgentRepairHost,
                                    public AgentModHost {
public:
    explicit AgentLauncherHostImpl(MainWindow *owner);
    ~AgentLauncherHostImpl() override;

    bool instanceList(QList<AgentDiagnosticProjection::InstanceFacts> *items,
                      QString *problem) override;
    bool instanceFacts(const QString &instanceId,
                       AgentDiagnosticProjection::InstanceFacts *facts,
                       QString *problem) override;
    bool startupDiagnosis(const QString &instanceId, StartupDiagnosis::Report *report,
                          QString *problem) override;
    bool crashFacts(const QString &instanceId, GameExitDiagnosis::Facts *facts,
                    QStringList *hints, QString *problem) override;
    bool logTail(const QString &instanceId, int lines, QString *text, QString *relativeSource,
                 QString *problem) override;
    bool logSources(const QString &instanceId, QList<AgentHostLogSource> *items,
                    QString *problem) override;
    bool crashReports(const QString &instanceId, QList<AgentHostCrashReport> *items,
                      QString *problem) override;
    bool modsDirectory(const QString &instanceId, QString *path, QString *problem) override;
    bool integrity(const QString &instanceId, VersionIntegrity::Report *report,
                   QString *problem) override;
    bool classpathEntries(const QString &instanceId, QList<AgentHostClasspathEntry> *items,
                          QString *problem) override;
    bool mods(const QString &instanceId, QList<AgentHostModEntry> *items, QString *problem) override;
    bool setModEnabled(const QString &instanceId, const QString &fileName, bool enabled,
                       QString *previous, QString *problem, bool *noopOut = nullptr) override;
    bool settings(AgentHostSettings *settings, QString *problem) override;
    bool applySetting(const QString &key, const QJsonValue &value, QJsonObject *applied,
                      QString *problem) override;
    bool javaVersions(QList<int> *majors, QString *problem) override;
    bool javaListDetails(QJsonArray *details, QString *problem) override;
    bool selectJava(int major, QString *problem) override;
    bool backups(QList<AgentHostBackupRef> *items, QString *problem) override;
    bool planBackup(const QString &instanceId, const QStringList &scopes,
                    AgentHostBackupPlan *plan, QString *problem) override;
    bool createBackup(const QString &sessionId, const QString &instanceId,
                      const AgentHostBackupPlan &plan, QString *backupId, QString *problem,
                      QStringList *skipped = nullptr) override;
    bool restoreBackup(const QString &sessionId, const QString &backupId,
                       QString *preRestoreBackupId, QString *problem,
                       QStringList *skippedSettings = nullptr,
                       QStringList *keptModified = nullptr) override;
    bool upgradeInspect(const QString &instanceId, QJsonObject *data, QString *problem) override;
    bool loaderVersions(const QString &instanceId, const QString &loader,
                        const QString &minecraftVersion, QStringList *versionsOut,
                        QList<bool> *stableOut, QString *problem,
                        QString *errorCode = nullptr) override;
    bool loaderStatus(const QString &instanceId, QJsonObject *data, QString *problem) override;
    bool installLoaderVersion(const QString &minecraftVersion, const QString &loaderKind,
                              const QString &loaderVersion,
                              const LoaderInstallCompletion &done, QString *problem) override;
    void invalidateVersionCache(const QString &instanceId) override;
    bool searchResources(const QString &sessionId,
                         const AgentHostResourceSearchRequest &request,
                         const ResourceSearchCompletion &done, QString *problem,
                         QString *errorCode = nullptr) override;
    bool previewResourceInstall(const QString &sessionId,
                                const AgentHostResourceInstallRequest &request,
                                const ResourcePreviewCompletion &done, QString *problem,
                                QString *errorCode = nullptr) override;
    bool installResource(const QString &sessionId, const QString &token,
                         const ResourceInstallCompletion &done, QString *problem,
                         QString *errorCode = nullptr) override;
    void discardResourcePreview(const QString &token) override;
    bool openPage(const QString &page, const QString &instanceId, QString *problem) override;

    // ---------- 测试启动（异步） ----------
    bool startTestLaunch(const QString &instanceId, const QString &workspaceId,
                         const AgentTestLaunchOptions &options, const Completion &done,
                         QString *problem) override;
    void cancelTestLaunch() override;

    // ---------- 修复事务（异步） ----------
    bool beginTransaction(const QString &instanceId, const QStringList &scopes,
                          const AgentRepairBudgetRequest &budget,
                          const BeginCompletion &done, QString *problem) override;
    bool measureTransaction(const QString &instanceId, const QStringList &scopes,
                            qint64 *scopeBytes, QString *problem) override;
    bool finishTransaction(const QString &transactionId, bool commit,
                           const FinishCompletion &done, QString *problem) override;

    // ---------- 模组平台查询 / 下载 / 核心修复（S5.4，异步） ----------
    bool lookupModPlatform(const QString &instanceId, const QString &gameVersion,
                           const QString &loaderVersion, const QString &loader,
                           const QStringList &sha1s, const PlatformCompletion &done,
                           QString *problem) override;
    bool supportsCurseForgeFingerprintLookup() const override { return true; }
    bool lookupCurseForgeModFile(const QString &instanceId, const QString &filePath,
                                 const PlatformCompletion &done, QString *problem) override;
    bool resolveModTarget(const QString &instanceId, const QString &projectId,
                          const QString &versionId, const QString &expectedSha1,
                          const QString &source, const ResolveCompletion &done,
                          QString *problem) override;
    bool listModVersions(const QString &instanceId, const QString &projectId,
                         const QString &source, int limit,
                         const VersionListCompletion &done, QString *problem,
                         const QString &gameVersion = QString(),
                         const QString &loader = QString()) override;
    bool lookupModProjects(const QString &instanceId, const QString &source,
                           const QStringList &projectIds, const ProjectCompletion &done,
                           QString *problem) override;
    /// `upgrade.preflight`：只读预检（`AgentUpgradePreflight`，工作线程里跑）。
    bool upgradePreflight(const QString &instanceId, const QString &targetId,
                          const UpgradePreflightCompletion &done, QString *problem,
                          QString *errorCode = nullptr) override;
    bool downloadModFile(const AgentHostModTarget &target, const QString &stagingDir,
                         const DownloadCompletion &done, QString *problem) override;
    void cancelModDownload(const QString &stagingDir) override;
    bool repairCoreFiles(const QString &instanceId, const QStringList &flaggedPaths,
                         const RepairCompletion &done, QString *problem) override;

private:
    AgentDiagnosticProjection::InstanceFacts factsFor(const QString &instanceId) const;
    QString modsDir(const QString &instanceId) const;
    QString instanceDir(const QString &instanceId) const;

    struct ModDownloadJob {
        QString stagedPath;
        DownloadCompletion done;
        std::shared_ptr<std::atomic_bool> cancelled = std::make_shared<std::atomic_bool>(false);
    };

    /// 预览出来、还没批准的那一份安装计划（含下载地址）。token 换回它。
    struct ResourcePreview {
        QString sessionId;
        ResourceInstallController::HeadlessInstallPlan plan;
    };

    MainWindow *m_owner = nullptr;
    AgentBackupIndex m_maintenance;
    std::unique_ptr<AgentTestLaunchRunner> m_testLaunchRunner;
    std::unique_ptr<AgentRepairRunner> m_repairRunner;
    bool m_modPlatformBusy = false;
    bool m_modResolveBusy = false;
    std::unique_ptr<DownloadManager> m_modDownloader;
    std::unique_ptr<ModDownloadJob> m_modDownloadJob;
    QHash<QString, ResourcePreview> m_resourcePreviews;

    struct LoaderVersionCacheEntry {
        QDateTime fetchedAt;
        QStringList versions;
        QList<bool> stable;
    };
    struct LoaderVersionRequestState {
        bool finished = false;
        bool ok = false;
        QStringList versions;
        QList<bool> stable;
        QString failure;
        QString errorCode;
    };
    QHash<QString, LoaderVersionCacheEntry> m_loaderVersionCache;
    QHash<QString, QSharedPointer<LoaderVersionRequestState>> m_loaderVersionRequests;
};
