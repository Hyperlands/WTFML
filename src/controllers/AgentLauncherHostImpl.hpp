/**
 * @file AgentLauncherHostImpl.hpp
 * @brief `AgentLauncherHost` 的产品实现：把智能体工具接到现有的 VersionManager /
 * GlobalJavaSettings / BackupFiles / VersionIntegrity 上。
 *
 * 依赖规则：这一层在 `src/controllers/`，可以 include `MainWindow` 与业务层；`src/agent/`
 * 只认 `AgentLauncherHost` 那张纯虚表。
 *
 * 约束：异步入口（`createBackupAsync` / `restoreBackupAsync` / `loaderVersionsAsync` /
 * `installLoaderVersion` / 修复事务 / 模组平台查询）立即返回，结果经回调回主线程，**不弹嵌套
 * 事件循环**。同步入口只留给不依赖事件循环的调用方；完整性体检按时间预算跑，超时回部分结果
 * 并标注截断。
 */

#pragma once

#include "agent/AgentBackupIndex.hpp"
#include "agent/AgentLaunchHost.hpp"
#include "agent/AgentLauncherHost.hpp"
#include "agent/AgentModHost.hpp"
#include "agent/AgentRepairHost.hpp"
#include "manage/BackupFiles.hpp"
#include "ResourceInstallController.hpp"

#include <QDateTime>
#include <QHash>
#include <QJsonArray>
#include <QMetaObject>
#include <QSet>
#include <QSharedPointer>
#include <QTimer>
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
    void setModEnabledAsync(const QString &instanceId, const QString &fileName, bool enabled,
                            const std::function<bool()> &current, const ModToggleDone &done) override;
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
    /// #498：异步建备份 / 还原（工具层走这两个，不再在工具回调里等后台任务）。
    bool createBackupAsync(const QString &sessionId, const QString &instanceId,
                           const AgentHostBackupPlan &plan, const BackupCreateCompletion &done,
                           QString *problem) override;
    bool restoreBackupAsync(const QString &sessionId, const QString &backupId,
                            const BackupRestoreCompletion &done, QString *problem) override;
    bool upgradeInspect(const QString &instanceId, const QString &targetId,
                        QJsonObject *data, QString *problem) override;
    bool loaderVersions(const QString &instanceId, const QString &loader,
                        const QString &minecraftVersion, QStringList *versionsOut,
                        QList<bool> *stableOut, QString *problem,
                        QString *errorCode = nullptr) override;
    /// #498：异步版（工具层走它）。产品宿主只在异步入口里等版本管理器的回复。
    bool loaderVersionsAsync(const QString &instanceId, const QString &loader,
                             const QString &minecraftVersion,
                             const LoaderVersionsCompletion &done, QString *problem) override;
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

    // ---------- 运行中的进程 / 服务端（只读） ----------
    /// `perf.sample`：会话锁定实例现在正在跑的游戏进程（多开时取最近启动的那一趟）。
    bool runningGameProcess(const QString &instanceId, qint64 *processId,
                            QString *problem) override;
    /// `server.overview`：启动器记的那一份服务端事实；白名单字段，不含任何本机路径。
    bool serverFacts(const QString &serverId, QJsonObject *data, QString *problem,
                     QString *errorCode = nullptr) override;
    /// `perf.jfr`：这一趟用的 Java 旁边的 `jcmd.exe` / `jfr.exe`，找不到就退回 PATH。
    bool jfrTools(const QString &instanceId, QString *jcmdPath, QString *jfrPath,
                  QString *problem) override;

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
    /// #498：取消在飞的那一次 `beginTransaction()`（只置取消位，提交那一趟不受影响）。
    void cancelBegin() override;

    // ---------- 模组平台查询 / 下载 / 核心修复（S5.4，异步） ----------
    bool lookupModPlatform(const QString &instanceId, const QString &gameVersion,
                           const QString &loaderVersion, const QString &loader,
                           const QStringList &sha1s, const PlatformCompletion &done,
                           QString *problem) override;
    /// #498：取消在飞的平台查询与地址解析：后台请求接着跑完，但它的结果作废、不再占位，
    /// 下一发查询可以立即开始。
    void cancelModPlatformQueries() override;
    void cancelUpgradePreflights() override;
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
    bool upgradePreflightTarget(const QString &instanceId, const QString &gameVersion,
                                const QString &loader, const QString &loaderVersion,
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

    /// 还原备份那趟活的中间结果（#498）：后台线程算，主线程收尾。
    struct RestoreWork {
        QList<BackupFiles::FilePayload> files;
        BackupFiles::RestoreResult restored;
        QString readProblem;
    };
    /// 还原前的几道闸（找不到备份、实例目录没了、正在运行/被占用、有活动修复事务）。
    bool prepareRestore(const QString &backupId, AgentBackups::Item *item, QString *problem);
    /// 读清单 + 写回（可以在工作线程里跑；不碰主线程状态，所以不拿 this）。
    static RestoreWork runRestoreWork(const AgentBackups::Item &item, const QString &root,
                                      const QString &sessionId, AgentBackupIndex maintenance);
    /// 收尾：清旧备份、按结果回放设置、拼结果（主线程）。
    BackupRestoreResult finishRestore(const QString &sessionId, const AgentBackups::Item &item,
                                      const RestoreWork &work);

    struct ModDownloadJob {
        QString stagedPath;
        DownloadCompletion done;
        std::shared_ptr<std::atomic_bool> cancelled = std::make_shared<std::atomic_bool>(false);
    };

    /// 在飞的一次平台查询 / 地址解析（#498）：按编号认。取消后编号清零、新的一发可以立即
    /// 开始；旧的那一趟跑完时编号对不上，结果直接作废，不再占着「上一次平台查询尚未结束」。
    struct PlatformJob {
        quint64 id = 0;  ///< 0 = 没有在飞
        std::shared_ptr<std::atomic_bool> cancelled = std::make_shared<std::atomic_bool>(false);
    };
    /// 认领一格只读平台查询（#498/#499）：每发分配独立编号，允许并发；取消时整表清空。
    quint64 beginPlatformQuery();
    bool startUpgradePreflightJob(const QString &instanceId, const QString &targetId,
                                  const QString &targetGame, const QString &targetLoader,
                                  const QString &targetLoaderVersion,
                                  const UpgradePreflightCompletion &done, QString *problem,
                                  QString *errorCode);
    /// 认领单槽地址解析：上一发还在飞且没被取消 → 拒绝（回 false）；否则换新编号。
    bool claimPlatformJob(PlatformJob *job, quint64 *idOut, QString *problem);

    /// 在飞的那一次加载器安装（#498）：同一时间只允许一发；终态信号按 id 认。
    struct LoaderInstallJob {
        bool active = false;
        QString wantedId;      ///< 这次要装的版本目录名（算不出来时为空）
        QString gameVersion;   ///< 失败早收尾时信号里带的是游戏版本号
        QMetaObject::Connection connection;
        QTimer *watchdog = nullptr;
        LoaderInstallCompletion done;
    };
    /// 加载器安装收尾：拆连接、停看门狗、放占用，再把终态交回调用方。
    void finishLoaderInstall(bool ok, const QString &loaderId, const QString &problem);

    /// 预览出来、还没批准的那一份安装计划（含下载地址）。token 换回它。
    struct ResourcePreview {
        QString sessionId;
        ResourceInstallController::HeadlessInstallPlan plan;
    };

    MainWindow *m_owner = nullptr;
    AgentBackupIndex m_maintenance;
    std::unique_ptr<AgentTestLaunchRunner> m_testLaunchRunner;
    std::unique_ptr<AgentRepairRunner> m_repairRunner;
    quint64 m_nextPlatformJobId = 1;
    QSet<quint64> m_activePlatformJobs;
    QHash<quint64, std::shared_ptr<std::atomic_bool>> m_preflightCancels;
    PlatformJob m_modResolveJob;
    LoaderInstallJob m_loaderInstall;
    /// 宿主回调是异步的：宿主随主窗口销毁之后晚到的回调靠这个令牌直接返回（#498）。
    std::shared_ptr<std::atomic_bool> m_alive = std::make_shared<std::atomic_bool>(true);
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
        /// #498：异步之后等这一发的调用方（一起收尾，一起超时）。
        QList<LoaderVersionsCompletion> waiters;
        QMetaObject::Connection connection;
        QTimer *timer = nullptr;
    };
    QHash<QString, LoaderVersionCacheEntry> m_loaderVersionCache;
    QHash<QString, QSharedPointer<LoaderVersionRequestState>> m_loaderVersionRequests;
    /// 一发加载器版本列表请求收尾：拆连接、停定时器、通知全部等待者。
    void finishLoaderVersionRequest(const QString &cacheKey,
                                    const QSharedPointer<LoaderVersionRequestState> &state);
};
