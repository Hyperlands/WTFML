#pragma once
#include <QHash>
#include <QObject>
#include <QSet>
#include <atomic>
#include <functional>
#include <memory>
#include "download/ResourceCatalog.hpp"
#include "manage/ModpackImport.hpp"
#include "operations/OperationReport.hpp"
#include "tasks/TaskSnapshot.hpp"
class MainWindow;
class QWidget;
class ImportController final : public QObject {
    Q_OBJECT
public:
    explicit ImportController(MainWindow *owner);
    void onImportModpackClicked();
    void openImportReport(const QString &instanceId);
    void importModpackFromFile(const QString &zipPath, const QString &namePrefill);
    void importModpackOneClick(const QString &zipPath, const QString &confirmedInstanceName,
                               Tasks::TaskId taskId, bool allowRename = true, const QString &coverCacheId = {},
                               const QString &packTitle = {}, const ModpackImport::Origin &origin = {});
    bool applyModpackImport(const QString &zipPath, const QString &instanceName, const QByteArray &manifestJson, ModpackImport::Format format);
    bool installLocalResourceFile(const QString &versionId, ResourceCatalog::Kind kind, const QString &path, QString *problemOut);
    /// 这一批同类文件里用户按了「取消」：剩下的不再逐个问，直接停。
    bool batchCancelled() const { return m_batchCancelled; }
    /// 上一份没做成的单文件复制报告（`<报告>.failure.txt`）；空 = 没有。
    QString lastFileCopyFailureReport() const { return m_lastFileCopyFailureReport; }
    void handleInstanceSettingsDrop(QWidget *page, const QString &versionId, const QStringList &paths);
    void importDroppedModpack(const QString &zipPath, const QString &namePrefill);
    void importWorldSource(const QString &path, const QString &archiveEntry,
                           const QString &instanceId = {}, QWidget *page = nullptr);
    void handleWindowDrop(const QStringList &paths);
    /// 导入流程（预览 / 问名字 / 提示排队）是否已起：下载队列判忙要问（`sharedDownloaderIdle()`）。
    bool importFlowActive() const { return m_importFlow || m_importPromptQueued; }
    QString downloadBlockReason() const;

    /// **给验证工程用**：注入假的 Java 下载动作，在不碰网络/盘上扫描的前提下验步骤说明与进度回调。
    /// NOTE: 产品代码里**不要**调它。
    using EnsureJavaForTest = std::function<bool(
        int majorVersion, QString *errorOut,
        const std::function<void(qint64 done, qint64 total)> &progress,
        const std::atomic_bool *cancel)>;
    void setEnsureJavaOverrideForTest(EnsureJavaForTest fn) {
        m_ensureJavaOverrideForTest = std::move(fn);
    }
    /// **给验证工程用**：直接走 `downloadInstallerJava()`。NOTE: 产品代码里**不要**调它。
    bool downloadInstallerJavaForTest(int requiredJavaMajor, Tasks::TaskId taskId,
                                      QString *installerJavaOut = nullptr,
                                      bool *cancelledOut = nullptr, QString *reasonOut = nullptr) {
        return downloadInstallerJava(requiredJavaMajor, taskId, installerJavaOut, cancelledOut,
                                     reasonOut);
    }
    /// **给验证工程用**：直接走 `resolveInstallerJavaForPack()`。NOTE: 产品代码里**不要**调它。
    bool resolveInstallerJavaForPackForTest(const ModpackImport::Pack &pack,
                                            bool allowInteractivePrompt,
                                            QString *installerJavaOut = nullptr,
                                            bool *cancelledOut = nullptr,
                                            QString *reasonOut = nullptr,
                                            Tasks::TaskId taskId = Tasks::invalidTaskId()) {
        return resolveInstallerJavaForPack(pack, allowInteractivePrompt, installerJavaOut,
                                           cancelledOut, reasonOut, taskId);
    }
private:
    friend class ResourceInstallController;
    bool queueImportPrompt(Tasks::TaskId taskId, std::function<void()> resume);
    bool importTaskPending(Tasks::TaskId taskId) const;
    bool copyLocalResourceFile(const QString &versionId, const QString &lockRoot,
                               const QString &dir, const QString &path, QString *problemOut);
    struct PreparedModpack;
    void continueOneClickImport(PreparedModpack &prepared, const QString &confirmedInstanceName,
                                Tasks::TaskId taskId, bool allowRename, const QString &coverCacheId);
    void nameLocalImport(const std::shared_ptr<PreparedModpack> &prepared, const QString &namePrefill);
    void confirmLocalImport(PreparedModpack &prepared, const QString &name);
    bool prepareModpackPackage(const QString &zipPath, PreparedModpack *out);
    bool resolveCurseForgeManifestIfNeeded(ModpackImport::Pack *pack, ModpackImport::Format format,
                                           const QString &sourceName, QString *problemOut);
    bool promptCurseForgeFileIssuesIfNeeded(const ModpackImport::Pack &pack, const QString &instanceName);
    /// 定下这次安装加载器要用的 Java。@p taskId 是这条安装任务（本地导入还没有任务时是
    /// `invalidTaskId()`），下载 Java 的那一句要写进它当前那一步。
    bool resolveInstallerJavaForPack(const ModpackImport::Pack &pack, bool allowInteractivePrompt,
                                     QString *installerJavaOut, bool *cancelledOut, QString *reasonOut,
                                     Tasks::TaskId taskId = Tasks::invalidTaskId());
    /// 自动下载 @p requiredJavaMajor 运行时，并把进度写进 @p taskId 当前那一步。
    /// 调用方已经确认过本机没有合适的 Java（本函数开头还会再核一次）。
    bool downloadInstallerJava(int requiredJavaMajor, Tasks::TaskId taskId,
                               QString *installerJavaOut, bool *cancelledOut, QString *reasonOut);
    void finishAbortedImportTask(Tasks::TaskId taskId, bool cancelled, const QString &reason);
    void repairFromReport(const QString &reportPath);
    /// 把 MultiMC 包的原启动补丁留在实例目录（导出时原样带回）。失败只写日志，不影响导入。
    /// 单文件复制也走统一的 `OperationReport`：逐项结果 + 不可覆盖时的原因报告。
    void recordFileCopyReport(const QString &versionId, const QString &sourcePath,
                              const QString &targetPath,
                              OperationReport::ConflictPolicy policy, bool skipped, bool done,
                              const QString &problem);
    /// 「已经解析好的包」那半截：加载器检查、CurseForge 换地址、重名复查、挑安装器 Java、
    /// 置忙态、交给数据层。界面上那一半（问名字、确认框）和验证工程那一半都落到这里。
    bool applyResolvedModpackImport(const QString &zipPath, const QString &instanceName,
                                    ModpackImport::Pack pack,
                                    const QString &manifestFingerprint,
                                    const QString &preselectedInstallerJava = QString());
    /// 上面那半截的交互部分（加载器检查、换地址、重名、挑安装器 Java）：入队之前做完。
    bool prepareResolvedModpackImport(ModpackImport::Pack *packInOut, const QString &instanceName,
                                      const QString &manifestFingerprint,
                                      const QString &preselectedInstallerJava,
                                      QString *installerJavaOut, bool *resumingOut);
    /// 执行部分：置占用与忙态、交给数据层。排队任务开始时只走这一段，不弹框。
    void startResolvedModpackImport(const QString &zipPath, const QString &instanceName,
                                    const ModpackImport::Pack &pack, const QString &manifestFingerprint,
                                    const QString &installerJava, bool resumingImport);
    MainWindow *m_owner = nullptr;
    /// 一条导入流程正在走（从读清单到 `applyModpackImport` 返回）。
    ///
    /// NOTE: 这不是"在下载"（`m_downloadInFlight`），而是"还在问名字/换清单"那一小段：
    /// CurseForge 预览现在已经让出 UI 线程（嵌套事件循环），那期间「导入整合包…」
    /// 和拖放**仍然点得动**。没有这道闸的话第二趟会从问名字一路走到
    /// 「导入」那一档占用 = B，两趟同时往 versions 下面写。
    bool m_importFlow = false;
    bool m_importPromptQueued = false;
    /// PCL 那种"压缩包里套一份 .mrpack"解出来的临时包：实例名 → 临时文件。
    /// 导入真的开始了才登记（提前退出那些路当场就删），结束（`versionDownloadFinished`，
    /// 成功失败都算）时删掉 —— 数据层在整段导入里还要读它。
    QSet<QString> m_tempArchives;
    /// 带自定义启动补丁的 MultiMC 包：实例名 → 原包路径。导入成功后把原包的
    /// `mmc-pack.json` / `patches/` / `instance.cfg` 留在实例的 `.wtfml/pack-source/`，
    /// 导出时才能把"特殊格式"原样带回去。
    QHash<QString, QString> m_specialPackSources;
    void preservePackSource(const QString &instanceId, const QString &zipPath);
    bool m_batchCancelled = false;
    QString m_lastFileCopyFailureReport;
    EnsureJavaForTest m_ensureJavaOverrideForTest;
};



