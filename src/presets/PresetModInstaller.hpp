#pragma once

#include "ModInstallPlan.hpp"
#include "InstalledModInventory.hpp"
#include <QHash>
#include <QSet>
#include <QStringList>
#include <QObject>
#include <QJsonArray>
#include <QDir>
#include "tasks/TaskId.hpp"
#include <functional>
#include <memory>

class DownloadManager;
class ResourceStore;
class QLockFile;
class ActivityCenterController;
class DownloadBatchController;
class QTimer;

namespace Presets {
// One installation operation owns its requests and staging files. No nested event loop.
class PresetModInstaller : public QObject {
public:
    struct Result {
        bool ok = false;
        bool cancelled = false;
        int installed = 0;
        int optionalFailures = 0;
        QStringList lines;
        /// 这一趟真正落进目标 `mods/` 的模组：项目键（`平台:项目号`）→ 文件名。
        ///
        /// 只记**下载并提交成功**（含目标里已有内容相同的那一份）的行，不记
        /// `AlreadyInstalled`（那一项没有新文件），也不记依赖之外的猜测。调用方按它
        /// 决定"哪些来源文件可以删"——移动语义不能只看 `ok`：整趟可能只成功了一部分。
        QHash<QString, QString> installedFiles;
        /// 计划里判为「目标实例已经装着」的项目键。它们没有新文件落盘，但也不算"没找到"：
        /// 调用方要能区分「已有」和「没有兼容版本」。
        QSet<QString> alreadyInstalledKeys;
        /// 终态计划：只读预检（`planOnly`）与失败诊断都读它。
        ModInstallPlan plan;
        /// 这一趟只算了计划，没有下载、没有落盘（见 `setPlanOnly()`）。
        bool planOnly = false;
    };
    explicit PresetModInstaller(QObject *parent = nullptr, ResourceStore *store = nullptr);
    ~PresetModInstaller() override;
    void start(const QList<ModReference> &references, const QString &root,
               const QString &gameVersion, const QString &loader, const QString &apiKey,
               std::function<bool()> running, std::function<void(Result)> completed);
    void cancel();
    void setRecovery(ActivityCenterController *activity, Tasks::TaskId id, const QJsonObject &intent);
    bool pauseDownload();
    bool resumeDownload();
    void setSelectionSnapshot(const QJsonArray &snapshot) { m_selectionSnapshot = snapshot; }
    void setInstanceIdentityKey(const QString &key) { m_identityKey = key; }
    /// 只读预检：只把依赖闭包算出来（`Result::plan`），不下载、不落盘、不写执行记录、
    /// 不拿目标目录的写锁。实例更新在准备目标核心**之前**用它确认方案解得开（#469）。
    void setPlanOnly(bool on) { m_planOnly = on; }
    struct ReviewDecision { bool accepted = false; QHash<QString, ModReference> alternatives; };
    using Review = std::function<void(const ModInstallPlan &, std::function<void(ReviewDecision)>)>;
    void setReviewHandler(Review review) { m_review = std::move(review); }
    void setPlanCurrent(std::function<bool()> current) { m_planCurrent = std::move(current); }
private:
    void readInventory(bool beforeCommit = false);
    void updateInstalledIdentities();
    bool queryUnidentifiedFiles();
    bool queryProjectLoaders();
    void resolveNext();
    void reviewPlan();
    void finishPlanOnly();
    void prepareDownloads();
    void download();
    void commit();
    void deployOne(int index);
    void finish(const QString &problem = {});
    bool saveExecutionRecord();
    QString stagedPath(int index) const;
    ResourceStore *m_store = nullptr;
    DownloadManager *m_download = nullptr;
    ModInstallRequest m_request;
    ModInstallPlan m_plan;
    QList<ModInstallRow> m_downloadRows;
    QHash<QString, ModResolveInput> m_answers;
    /// 前置项目自己声明的加载器（键 = `平台:项目号`）与已经问过的那批。
    QHash<QString, QStringList> m_projectLoaders;
    QSet<QString> m_projectLoaderLookups;
    QSet<QString> m_versionLookups;
    QString m_root, m_waiting;
    std::unique_ptr<QDir> m_stage;
    DownloadBatchController *m_recovery = nullptr;
    ActivityCenterController *m_activity = nullptr;
    Tasks::TaskId m_taskId = Tasks::invalidTaskId();
    QJsonObject m_continuation;
    QTimer *m_deadline = nullptr;
    int m_remainingMs = 600000;
    std::unique_ptr<QLockFile> m_writeLock;
    std::function<bool()> m_running;
    std::function<void(Result)> m_completed;
    Result m_result;
    QJsonArray m_selectionSnapshot;
    bool m_done = false;
    bool m_resumeScanActive = false;
    bool m_reviewApproved = false, m_reviewPending = false;
    bool m_planOnly = false;
    Review m_review;
    std::function<bool()> m_planCurrent;
    QString m_phase = QStringLiteral("plan");
    QHash<QString, QString> m_fileStates;
    QSet<QString> m_skippedDownloads;
    QString m_identityKey;
    InstalledModInventory m_inventory;
    QList<InstalledModFile> m_identifiedFiles;
    QSet<QString> m_duplicateInstalled;
    QSet<QString> m_ambiguousInstalledProjects;
    QSet<QString> m_hashLookups;
    QSet<QString> m_hashIdentityConflicts;
    std::shared_ptr<std::atomic_bool> m_scanCancel = std::make_shared<std::atomic_bool>(false);
};
}
