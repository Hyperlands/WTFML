#pragma once

#include "ModInstallPlan.hpp"
#include "InstalledModInventory.hpp"
#include <QCoreApplication>
#include <QHash>
#include <QSet>
#include <QStringList>
#include <QObject>
#include <QJsonArray>
#include <QDir>
#include <QUuid>
#include "tasks/TaskId.hpp"
#include <functional>
#include <memory>
#include <utility>

class DownloadManager;
class ResourceStore;
class QLockFile;
class ActivityCenterController;
class DownloadBatchController;
class QTimer;

namespace Presets {
// One installation operation owns its requests and staging files. No nested event loop.
class PresetModInstaller : public QObject {
    Q_DECLARE_TR_FUNCTIONS(Presets::PresetModInstaller)
public:
    /// 一条失败项的「前置」那一格：报告要能直接回答「缺哪个前置、这个前置支持哪些加载器」。
    struct DependencyNote {
        QString projectKey;   ///< `平台:项目号`
        QString title;        ///< 前置标题；平台没给名字时退成项目号
        QStringList loaders;  ///< 这个前置在平台上支持哪些加载器（答复里所有发行版的并集）
        bool resolved = false; ///< 这一趟里是否已经解决
    };
    /// 一条失败项（给调用方写报告条目用）：哪个模组、哪一版、缺哪个前置。
    struct FailureItem {
        QString projectKey;     ///< `平台:项目号`
        QString title;          ///< 模组标题
        QString filename;       ///< 计划里的文件名（没选中发行版时为空）
        QString versionId;      ///< 选中的发行版 ID
        QString versionNumber;  ///< 选中的发行版版本号
        QString statusText;     ///< 状态一句（缺失 / 暂无法确认 / 不兼容 …）
        QString problem;        ///< 一句人话（原样能显示）
        QStringList details;    ///< 逐条补充
        QStringList loaders;    ///< 这一项自己在平台上支持哪些加载器
        QList<DependencyNote> dependencies; ///< 这一版声明的必要前置
        bool fromDependency = false;         ///< 这一行是不是从别处的前置展开出来的
    };
    struct Result {
        bool ok = false;
        bool cancelled = false;
        int installed = 0;
        int optionalFailures = 0;
        QStringList lines;
        /// 这一趟为什么没成（**总括句**）。调用方写报告时放 `failureReason`；它不对应任何一条
        /// 模组，不占失败项那几格。
        QString problem;
        /// 逐条失败项（结构化）。`lines` 里那几行文字照旧给界面看，这一份给报告。
        QList<FailureItem> failures;
        /// 不属于某一条模组的备注（身份反查、记录保存之类），同总括句一起进 `failureReason`。
        QStringList notes;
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
    /// 只接受本次兼容性检查选定的根项目发行版，键为「平台:项目号」。缺失项照常查询。
    /// 升级预检可暂用未锁定的预览版本，出现不匹配的精确前置时再补查对应项目。
    void setPreviewVersions(const QHash<QString, ResourceCatalog::VersionEntry> &versions,
                            bool allowUnlockedPreview = false) {
        m_previewVersions = versions;
        m_allowUnlockedPreview = allowUnlockedPreview;
    }
    /// 已处理项目数与当前已发现项目数。展开必要前置后分母可能增加。
    void setPlanProgress(std::function<void(int, int)> callback) { m_planProgress = std::move(callback); }
    struct ReviewDecision { bool accepted = false; QHash<QString, ModReference> alternatives; };
    using Review = std::function<void(const ModInstallPlan &, std::function<void(ReviewDecision)>)>;
    void setReviewHandler(Review review) { m_review = std::move(review); }
    void setPlanCurrent(std::function<bool()> current) { m_planCurrent = std::move(current); }
private:
    void readInventory(bool beforeCommit = false);
    void updateInstalledIdentities();
    bool queryUnidentifiedFiles();
    /// 计划里还有哪些项目只有项目号、没有名字；发一发 `fetchProjects` 问名字。发出去回 true。
    bool queryProjectTitles();
    void note(const QString &text);
    void collectFailures();
    void addStageFailure(const ModInstallRow &row, const QString &problem);
    FailureItem describeFailure(const ModInstallRow &row, const QSet<QString> &unresolved) const;
    QStringList supportedLoaders(const QString &key) const;
    QString knownTitle(const QString &key, const QString &fallback) const;
    bool queryProjectLoaders();
    bool queryMissingVersions();
    bool reportPlanProgress();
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
    QString requestKey() const { return m_requestPrefix + m_waiting; }
    ResourceStore *m_store = nullptr;
    DownloadManager *m_download = nullptr;
    ModInstallRequest m_request;
    ModInstallPlan m_plan;
    QList<ModInstallRow> m_downloadRows;
    QHash<QString, ModResolveInput> m_answers;
    QHash<QString, QString> m_pendingVersions;  ///< 本轮请求键 → 项目键，回包顺序不影响选版。
    QHash<QString, ResourceCatalog::VersionEntry> m_previewVersions;
    bool m_allowUnlockedPreview = false;
    QSet<QString> m_tentativePreviews;
    std::function<void(int, int)> m_planProgress;
    /// 平台给的项目名（键 = `平台:项目号`）。`ModInstallRequest::dependencyTitles` 从这里填。
    QHash<QString, QString> m_titles;
    /// 已经问过名字的项目键（问不到就不再问，免得同一趟里来回转）。
    QSet<QString> m_titleAsked;
    /// 正在等的那一发名字问的是哪个平台（回包按它拼项目键）。
    QString m_titlePlatform;
    /// 下载 / 部署阶段单独点名的失败（计划里那些行当时还没失败）。
    QList<FailureItem> m_stageFailures;
    /// 前置项目自己声明的加载器（键 = `平台:项目号`）与已经问过的那批。
    QHash<QString, QStringList> m_projectLoaders;
    QSet<QString> m_projectLoaderLookups;
    QSet<QString> m_versionLookups;
    // 共用 ResourceStore 会按请求键取消旧请求。两个安装器查询同一项目时不能相互顶掉或串用答复。
    const QString m_requestPrefix = QUuid::createUuid().toString(QUuid::WithoutBraces) + QLatin1Char(':');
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
