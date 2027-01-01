/**
 * @file ResourceInstallController.hpp
 * @brief "把某一份资源装进某个实例"这一整条路：前置检查、落点、谁在动盘、开起来之后算谁的主人。
 *
 * 【为什么这一层值得单独站着】
 *
 * 这一段原来是 `MainWindow` 里的五个函数（`installResourceVersion`、`startDependencyCheck`、
 * `onDependencyProjectsFinished`、`onDependencyVersionsFinished`、`finishDependencyCheck`）
 * 加二百来行 `installResourceVersionNow()`。它们共享**一份状态**（`DependencyCheck`：
 * 正在问哪几个前置、还差几发回信、算的是哪个实例），而那份状态只在这一趟点击到"下好了"
 * 之间有 意义 —— 和主窗口上其余几百个成员摆在一起时，"这一趟结束了没有"要满地找。
 *
 * 【这一趟的形状（顺序不能换）】
 *
 * ① 点下载 → `install()` 确定落点，再看目标实例还缺哪些必装前置；
 * ② 一条不缺 → 连一个请求都不多发；
 * ③ 有缺的 → 问一次"这几个号叫什么"，再逐条问"它有哪些版本"（筛的是**目标实例**的
 *    游戏版本 + 加载器）；
 * ④ 全问完 → 弹一个框，把缺的那几个列出来，两颗按钮：「全部下载」/「仅下载此项」；
 * ⑤ 一起下载 → 把 `Plan::downloads` 和主模组**并成一批**下。
 *
 * 判断那一半（缺哪些 / 去哪问 / 挑哪一版 / 挑不出来怎么说）全在 `ModDependencies` 里
 * （纯函数，离线可测），这一层只接线。
 *
 * 【`installNow()` 那段的价值（每一条都带着"为什么不能反过来写"）】
 *
 * · **落点**：实例里那四类子目录，还是整合包的缓存目录（整合包不能进 `versions/` ——
 *   那底下每一个子目录都会被当成一个实例）；
 * · **前置的落点按模组算**：前置永远是模组（光影的前置是 iris 之类），不能跟着主文件的
 *   目录走 —— 跟着进 `shaderpacks/` 的话游戏不加载它，光影仍不可用而界面说装好了；
 * · **选目标**：内置实例选择器或系统文件夹选择，整合包仍走原有的缓存和新建实例流程；
 * · **谁在动盘**：只有已确定的实例目标才记实例占用、检查加载器和前置；
 * · **加载器对不上**：只管模组，判据刻意做得窄（见实现里那五条）；
 * · **任务号必须在 `downloadResourceFiles()` 之前建**：盘上都已经有的时候那一批会
 *   **同步**收尾，先建号才认领得到那一条终态。
 *
 * 【边界】
 *
 * · 在：选择落点、那几次网络问话、`downloadResourceFiles()`
 *   那一发、整合包待导入表的登记与作废。
 * · 不在：下载本身（`VersionManager`）、下载收尾（`DownloadCompletionController`）。
 */

#pragma once

#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QList>
#include <QObject>
#include <QSet>
#include <QString>
#include <functional>
#include <optional>

#include "download/ModDependencies.hpp"
#include "download/ResourceCatalog.hpp"
#include "manage/VersionManager.hpp"
#include "tasks/TaskId.hpp"
#include "tasks/TaskSnapshot.hpp"

class MainWindow;
class QThread;
namespace Presets { struct InstalledModInventory; }

class ResourceInstallController final : public QObject {
public:
    explicit ResourceInstallController(MainWindow *owner);
    ~ResourceInstallController() override;

    /// 标题和版本按值收，选目标时的嵌套事件循环可能关闭详情页或刷新版本清单。
    void install(ResourceCatalog::Kind kind, QString displayTitle,
                 ResourceCatalog::VersionEntry version, ResourceCatalog::Source source,
                 const QString &projectIconId = {});

    /// 验证用（#355）：跳过选落点、前置检查与加载器提示，把这一批文件直接按资源下载排进
    /// 共享下载器队列。开始时走的是和正式入口同一条 `startQueuedDownload()`。
    /// @p modpackName 非空时按整合包一键安装那一单排队（第一个文件就是 .mrpack，下完接着导入）。
    bool enqueueFilesForTest(const QString &directory, const QString &label,
                             const QList<VersionManager::ResourceFile> &files,
                             const QString &modpackName = QString());

    /// 验证用（#168）：跳过前置检查与询问，按实例直接走 `installDependenciesNow()`。
    bool installDependenciesForTest(const QString &instanceId, const QList<ModDependencies::Resolved> &extras);

    /// 不弹任何框的整合包一键安装：`installNow()` 走 `kind == Modpack` 那一支、去掉所有
    /// 交互之后剩下的那些步骤（落点、文件与名字校验、label 冲突、入队）。
    ///
    /// 完整界面的「安装」按钮和 HUD 的 `play.install` 共用它：前者在 `installNow()` 里先问完
    /// 实例名（还要排队等提示关掉、举着"先别换文件夹"的牌子），再来这里。
    ///
    /// @param displayTitle 项目标题（和详情页那一行同一个）。
    /// @param version 详情页选中的那一版（含下载地址；地址不经过模型）。
    /// @param confirmedName 调用方已经确认过的实例名（**不再问**）。
    /// @param iconId 图标缓存键（`m_resourceHits` 的键；空 = 不收那一页）。
    /// @param project 选中版本所属的真实平台条目。图标是独立的显示选项，不当作来源。
    /// @param problem 失败时写一句给用户看的中文原因（沿用原句），成功时清空。
    /// @return 任务号；失败回 `Tasks::invalidTaskId()`。
    Tasks::TaskId installModpackConfirmed(const QString &displayTitle,
                                          const ResourceCatalog::VersionEntry &version,
                                          const QString &confirmedName, const QString &iconId,
                                          QString *problem, const ResourceCatalog::Hit &project = {});

    /// 下载页「整合包」详情页上某一版的**服务端包**（CurseForge 的 "Server Packs"）。
    ///
    /// 形状和整合包那一单一样（问名字 → 入队 → 下完接着干），只是下完不是导入成实例、
    /// 而是解压成 `<数据目录>/servers` 底下的一台服务端（`MainWindow::installServerPackArchive()`）。
    ///
    /// @param file 服务端包那个文件。地址为空时（平台明确标记不可用）**当场弹那句话**、什么都不排。
    void installServerPack(const QString &displayTitle, const ResourceCatalog::VersionEntry &version,
                           const ResourceCatalog::FileEntry &file);

    /// 上面那一条问完名字之后的那一半（不弹任何框）。失败时 @p problem 写一句给用户看的原因。
    Tasks::TaskId installServerPackConfirmed(const QString &displayTitle,
                                             const ResourceCatalog::VersionEntry &version,
                                             const ResourceCatalog::FileEntry &file,
                                             const QString &confirmedServerName, QString *problem);


    // 无界面安装（#209 D1）：界面上走的是 `install()`（先问落点、前置、加载器），这里没有
    // 一处询问，只装调用方点名的实例；失败只写原因，由调用方（智能体工具）决定怎么说。

    /// @p projectId 与 @p query 至少填一个：填了 `projectId` 就直接问版本；只填 `query`
    /// 就先搜一次，取第一条（搜索结果的顺序是平台给的）。
    struct HeadlessInstallRequest {
        QString instanceId;
        ResourceCatalog::Kind kind = ResourceCatalog::Kind::Mod;
        ResourceCatalog::Source source = ResourceCatalog::Source::Modrinth;
        QString projectId;
        QString query;
        /// 空 = 按实例的游戏版本与加载器挑最新正式版（没有正式版才退到第一条）。
        QString versionId;
        /// 标签用的名字；空 = 搜索结果里的标题，再空就退成项目号。
        QString title;
        /// 是否解析并一起装必装前置（模组 / 光影）。资源包、数据包没有这一步。
        bool installDependencies = true;
        /// 这单是智能体会话发起的：断点续传完成后仍能补写对应会话的撤销备份。
        /// 普通无界面安装（非智能体）留空。
        QString ownerSessionId;
        QString ownerSessionTitle;
    };

    /// 本次安装新增的一个文件（落盘后重算的大小与 SHA-1）。
    struct HeadlessInstalledFile {
        QString path;
        qint64 size = -1;
        QString sha1;
    };

    /// 解析结果里的一行文件（主文件或一条前置）。
    struct HeadlessPlanFile {
        /// 前置的名字（主文件那一行为空 —— 名字是 plan 自己的 `title`）。
        QString title;
        /// 前置的版本号（主文件那一行为空 —— 版本号是 plan 自己的 `versionNumber`）。
        QString versionNumber;
        QString filename;
        /// 落点（绝对路径）。前置一律在 `mods/`，主文件按类别落在那几类目录之一。
        QString path;
        qint64 size = -1;
    };

    /// 「解析」那一段的产出（#283 D2-2）：要下哪些文件、哪些同名文件盘上已经有了、一共多大。
    ///
    /// 预览交回它，玩家批准后 `installHeadlessPlanned()` 按它排队下载 —— 那一段不再联网挑版本
    /// 或前置，卡片上写的和真要下的就是同一份。只在内存里活一趟：审批请求本身不跨重启，
    /// plan 也跟着一起作废。
    struct HeadlessInstallPlan {
        /// 原样带走：实例、类别、来源、项目号（只填 `query` 的请求，项目号是搜出来的那一版）、
        /// 标题（空的话这里已经补成解析出来的那个名字）。
        HeadlessInstallRequest request;
        /// 解析出来的那一版（下载地址在里面，不经过模型）。
        ResourceCatalog::VersionEntry version;
        /// 要一起装的必装前置（带下载地址与校验值）。
        QList<ModDependencies::Resolved> dependencies;
        HeadlessPlanFile mainFile;
        /// 与 `dependencies` 同序。
        QList<HeadlessPlanFile> dependencyFiles;
        /// 预计会跳过的同名文件（绝对路径）。开始下载时按**那时的**盘面重算，这一份只是预估。
        QStringList skippedFiles;
        /// 要下的这些文件的大小之和（跳过的不算）。
        qint64 totalSize = 0;
    };

    /// 一次无界面安装的结果。
    struct HeadlessInstallResult {
        bool ok = false;
        bool cancelled = false;
        /// 安装记录 id（空 = 没写记录）。供 D2 撤销时按 id 读回文件清单。
        QString installId;
        QString projectId;
        QString versionId;
        QString versionNumber;
        QString title;
        /// 本次新增的文件（**不含**盘上本来就有的同名文件；那是覆盖，不是新增）。
        QList<HeadlessInstalledFile> files;
        /// 开始下载前就存在、因此没有下载的同名文件（绝对路径）。
        QStringList skippedFiles;
        QStringList unresolved;  ///< 解不开的必装前置，一条一句。
        QStringList unverified;  ///< 无法确认是否已装的前置（dependency_unverified）。
        QString suggestion;      ///< 失败时的降级建议（dependency_unverified）。
        QString errorCode;       ///< 失败代码（成功时为空）。
        QString error;           ///< 给调用方看的原因。
        QString recordProblem;   ///< 记录没写成时的那一句（文件已经落盘）。
        /// `already_installed` 时盘上那一份的文件名（其余情况为空）。模型据此告诉玩家
        /// 「已经装的是哪个文件」，不用自己去猜名字。
        QString installedFile;
        /// 预览交回的解析结果（只有 `previewHeadless()` 成功时才有值；`installHeadless()`
        /// 自己走完两段，不交 plan）。
        std::optional<HeadlessInstallPlan> plan;
    };

    using HeadlessCompletion = std::function<void(const HeadlessInstallResult &)>;

    /// 只装进 @p request.instanceId 这一个实例；不弹框、不选落点、不问前置。
    /// 返回 true = 这一趟开起来了（结果走 @p done）；false = 连开都开不了，@p problem 写原因。
    // 下载走共享下载器队列；排队中被取消会以 `cancelled = true` 回调。
    ///
    /// NOTE: `ResourceStore` 有些早退路径会**同步**发信号，所以 @p done 可能在
    /// `installHeadless()` 返回之前就被调用。D2 按「先返回、后回调」写会漏掉那些结果。
    bool installHeadless(HeadlessInstallRequest request, HeadlessCompletion done,
                         QString *problem = nullptr);

    /// 第一段（#283 D2-2）：**只解析、不下载**。成功时 @p done 收到的结果里 `plan` 有值，
    /// 盘上一个字节没动、下载队列里也没有这一单。
    ///
    /// 实例被占用 / 有活动修复事务 / 同项目已装，都在这段里就拒绝（`errorCode` 见 d-plan §2.5）。
    bool previewHeadless(HeadlessInstallRequest request, HeadlessCompletion done,
                         QString *problem = nullptr);

    /// 第二段：按 @p plan 排队下载 —— 不再联网挑版本或前置。
    ///
    /// 真正开始下载时照旧复查实例目录、游戏目录，外加**实例占用与活动修复事务**：批准之后、
    /// 落盘之前玩家完全可能开了修复，那时一个文件都不写（d-plan §8 说的那一处）。
    bool installHeadlessPlanned(const HeadlessInstallPlan &plan, HeadlessCompletion done,
                                QString *problem = nullptr);

    /// 下载页那一条终态信号先到这里。返回 true = 这一发是无界面安装自己的，界面那边不许再
    /// 收尾、不许弹「下载完成」。
    bool handleHeadlessDownloadFinished(const QString &label, bool success, const QString &message);

    /// 安装记录落在哪（`<当前游戏目录>/versions/.wtfml/cache/resource-install-records/<id>.json`）。
    static QString installRecordPath(const QString &installId);

    /// 重启后的资源安装续传收尾：文件已由下载检查点补齐，补写安装记录与（有 owner 会话时的）
    /// `resources.install` 撤销备份。不重新联网、不改文件。
    bool continueHeadlessInstall(const QJsonObject &intent, QString *problem = nullptr);

    /// 检查批量更新后的模组新增了哪些缺失的必装前置，缺的话复用既有前置查询与下载流程补装。
    /// 「前置与冲突」弹窗里的「补全前置」：把这一批缺失的必装前置装进实例。
    ///
    /// 复用实例下载的前置流程（`reviewInstalled`）：问名字、问版本、让用户勾选、
    /// 只装前置，不碰主模组。@p missing 由 `ModDependencies::missingRequiredDependenciesForSelected()`
    /// 离线算出来，@p source 是那一批所属的平台。
    void completeInstanceDependencies(const QString &instanceId,
                                      const QList<ModDependencies::Lookup> &missing,
                                      ResourceCatalog::Source source);

    /// 单批前置补全下载结束时继续处理混合来源批次里剩余来源的前置检查。
    void onDependencyDownloadFinished();

    /// 名字那一发回来了（`ResourceStore::projectsFinished`）。
    void onProjectsFinished(const QString &requestKey, const QList<ResourceCatalog::Hit> &hits,
                            const QString &problem);
    /// 某一条前置的版本列表回来了（`ResourceStore::versionsFinished`）。
    void onVersionsFinished(const QString &requestKey,
                            const QList<ResourceCatalog::VersionEntry> &versions,
                            const QString &problem, int httpStatus);

private:
    struct InstallTarget {
        QString directory;
        QString instanceId;
        QString instanceDirectory;
    };

    std::optional<InstallTarget> selectTarget(ResourceCatalog::Kind kind,
                                             const ResourceCatalog::VersionEntry &version);
    bool targetStillAvailable(const InstallTarget &target);
    void installNow(ResourceCatalog::Kind kind, const QString &displayTitle,
                    const ResourceCatalog::VersionEntry &version,
                    const QList<ModDependencies::Resolved> &extras, const InstallTarget &target,
                    const QString &projectIconId = {}, bool preserveExisting = false);
    bool installDependenciesNow(const QList<ModDependencies::Resolved> &extras,
                                const InstallTarget &target);
    /// 排队任务的参数（按值存进入队闭包，定义在 .cpp）。
    struct QueuedDownload;
    /// 入队，失败时弹一句原因（这是对用户点击的响应）。
    ///
    /// @param taskId 非空时写入任务号（失败时是 `Tasks::invalidTaskId()`）。
    /// @param problem 非空时**只写原因、不弹窗** —— 无界面入口（`installModpackConfirmed()`）
    ///        用它把话带回去给调用方；空着就照旧弹「无法加入任务队列」。现有调用方都不传，
    ///        行为一个字不变。
    bool enqueueDownload(Tasks::TaskKind kind, const QString &title, const QString &target,
                         const QList<Tasks::TaskStep> &steps, QueuedDownload request,
                         Tasks::TaskId *taskId = nullptr, QString *problem = nullptr);
    /// 排到这一项时执行：静默复核目标，再登记账本 / 整合包那一单并开始下载。不弹框。
    void startQueuedDownload(Tasks::TaskId task, const QueuedDownload &request);

    /// 正在跑的这一趟前置检查（**只有一趟**：用户连点两下"下载"时第二下不该再起一趟 ——
    /// 两趟会各问一遍、各弹一个框，而第一趟已经弹着的那个框正转着嵌套事件循环）。
    struct DependencyCheck {
        bool active = false;
        bool dependenciesOnly = false;
        bool reviewInstalled = false;
        ResourceCatalog::Kind kind = ResourceCatalog::Kind::Mod;
        QString title;
        QString projectIconId;
        ResourceCatalog::VersionEntry version;
        InstallTarget destination;
        ModDependencies::Target target;
        /// 还缺的那些（`missingRequiredDependencies()` 的结果，顺序原样）。
        QList<ModDependencies::Lookup> missing;
        /// 名字那一发的钥匙（回来的不是这一把就丢 —— 用户完全可能中途又点了别的）。
        QString titleRequestKey;
        // NOTE: 这一趟**自己没有一份"项目号 → 名字"**：名字从主窗口那个会话级缓存
        // （`m_projectTitles`）里查（详情页那一行和这一趟共用它）。
        // 在这儿再存一份的症状是"同一个号在详情页上已经叫 Sodium 了、弹框里还是
        // 一串数字"—— 两份名字各写各的，谁也不报错。
        // / 钥匙 → 那一发的版本列表。**缺席 ≠ 空表**：前者是"没问到"（网络），后者是
        // / "它就是没有版本"（`ModDependencies::buildPlan` 那两句话分得清清楚楚）。
        QHash<QString, QList<ResourceCatalog::VersionEntry>> answers;
        /// 还差哪几发没回来（空 → 到齐了，见 `finishDependencyCheck()`）。
        ///
        /// **存钥匙，不是一个计数**（R7）：同一版的前置清单里同一个项目出现两次时，
        /// 两把钥匙拼出来是同一个串（`ResourceStore` 那边第二发会把第一发掐掉、而且
        /// 不回调），而计数会先加两下 —— 只回来一发，计数停在 1，这一趟永远不往下走。
        /// 之后所有模组/光影安装都被 `active` 挡着，直到重启。钥匙集合天然幂等：
        /// 同一把只等一发，回一发就移掉一格。
        QSet<QString> pendingKeys;
        /// 这个实例的 mods **认过没有**（见 `MainWindow::installedModKeys()` 的 `known`
        /// 出参）。只决定弹框那句话："这几个还没装" ↔ "无法确认你装了没有" ——
        /// **空表和"确实一个都没装"是两件事**，混成一句等于替用户认下一件我们不知道的事。
        bool installedKnown = false;
    };

    /// 按主体发行版和前置项目的加载器声明复核，保留锁版和未知项。
    void filterDependencies(ModDependencies::Target &target, QList<ModDependencies::Lookup> &missing,
                            const QList<ResourceCatalog::Hit> &hits);
    void startDependencyCheck(ResourceCatalog::Kind kind, const QString &displayTitle,
                              const ResourceCatalog::VersionEntry &version,
                              const InstallTarget &destination,
                              const ModDependencies::Target &target,
                              const QList<ModDependencies::Lookup> &missing, bool installedKnown,
                              bool dependenciesOnly = false, bool reviewInstalled = false,
                              const QString &projectIconId = {});
    /// 全问完了：算 Plan、弹框、按用户那一按继续装（或者只装主模组）。
    void finishDependencyCheck();
    void presentDependencyPlan(DependencyCheck check, ModDependencies::Plan plan,
                               QStringList names, QString note);
    void reviewInstanceDependencies(DependencyCheck check, ModDependencies::Plan plan,
                                    QStringList names);
    void presentInstanceDependencies(const DependencyCheck &check, const ModDependencies::Plan &plan,
                                     const QStringList &names,
                                     const Presets::InstalledModInventory &inventory);
    bool reviewDownloadSelection(const DependencyCheck &check, const QList<ModDependencies::Resolved> &extras,
                                 const Presets::InstalledModInventory *inventory = nullptr);
    void drainPendingUpdateChecks();

    struct PendingUpdateDepCheck {
        InstallTarget destination;
        ModDependencies::Target target;
        QList<ModDependencies::Lookup> missing;
        bool installedKnown = false;
        bool reviewInstalled = false;
    };

    /// 一趟无界面安装（见 `installHeadless()`）。阶段顺序不能换：搜索（只在没给项目号时）
    /// → 问主版本 → 问缺的前置 → 入队下载。每一阶段都按请求钥匙认回自己那一发，消费方名字
    /// 各用各的（`ResourceStore` 同一把钥匙的第二发会掐掉第一发且不回调）。
    struct HeadlessJob {
        quint64 id = 0;
        enum class Stage { Search, Versions, Dependencies, Queued, Downloading } stage = Stage::Search;
        HeadlessInstallRequest request;
        HeadlessCompletion done;
        /// 只解析不下载（#283 D2-2）：解析走到原本排下载队的那一处就带着 plan 结束。
        bool previewOnly = false;
        QString consumer;
        QString searchKey;
        QString mainKey;
        QString projectId;
        QString title;
        QString gameVersion;
        QString loader;
        ModDependencies::Target dependencyTarget;
        QList<ModDependencies::Lookup> missing;
        /// 前置名字那一发的钥匙（空 = 没在等名字：缓存里都有，或者回信已经到了）。
        QString titleRequestKey;
        QSet<QString> pendingDependencyKeys;
        QHash<QString, QList<ResourceCatalog::VersionEntry>> answers;
        /// 无界面依赖检查前的按需 mods 反查是否已经起过（每单只补一次）。
        bool dependencyRecognitionAttempted = false;
        ResourceCatalog::VersionEntry version;
        QList<VersionManager::ResourceFile> files;
        QString targetDir;
        /// 第一次真正开始下载时才算：下载前不存在的文件（绝对路径）。
        /// 续跑（暂停让位后重跑）时不重算，避免把已经下好的文件当成用户原有的文件；
        /// 让位之后才出现在盘上的路径在续跑时移到 `skippedFiles`。
        QStringList newFilePaths;
        /// 续传检查点里记下的本单新增文件（相对实例目录 + 起始 SHA-1 / 大小），
        /// 跨重启补写安装记录时按它复核；只活在内存的 job 里，不写普通安装记录。
        QJsonArray continuationFiles;
        /// 开始下载前就存在的同名文件，以及让位期间被别人写进盘里的同名文件；不下载、不删除、不写进记录。
        QStringList skippedFiles;
        /// 最近一次让位时 `newFilePaths` 中已经落盘的路径（折过大小写的规范路径），
        /// 续跑时用来区分自己让位前下出来的和让位之后别人装进去的文件。
        QSet<QString> occupiedAtYield;
        bool prepared = false;
        QString installId;
        QString label;
        QString gameRoot;
        Tasks::TaskId task = Tasks::invalidTaskId();
    };

    HeadlessJob *headlessJob(quint64 id);
    /// `installHeadless()` / `previewHeadless()` 共用的前半段：校验、建 job、起搜索或问版本。
    /// @p previewOnly 只决定解析到最后是交回 plan 还是接着排队下载。
    bool beginHeadless(HeadlessInstallRequest request, bool previewOnly, HeadlessCompletion done,
                       QString *problem);
    void requestHeadlessVersions(quint64 id);
    void startHeadlessDependencyCheck(quint64 id);
    /// 缺的前置的版本和名字都回来了：算 plan，失败收尾，成了开始下载。
    void maybeStartHeadlessDependencyPlan(quint64 id);
    /// 前置名字那一发回来了（`ResourceStore::projectsFinished`）。按钥匙认自己那一单。
    bool onHeadlessProjectsFinished(const QString &requestKey,
                                    const QList<ResourceCatalog::Hit> &hits,
                                    const QString &problem);
    /// 主文件 + 前置 → 下载清单（文件名校验、去重）。失败写 @p problem（能直接给用户看）。
    bool buildHeadlessFiles(const HeadlessJob &job,
                            const QList<ModDependencies::Resolved> &extras,
                            QList<VersionManager::ResourceFile> *files, QString *problem) const;
    /// 解析完了：交回 plan（盘上什么都不写、队列里什么都不排）。
    HeadlessInstallResult headlessPlanResult(const HeadlessJob &job,
                                            const QList<ModDependencies::Resolved> &extras) const;
    /// 同项目已装那一道闸的第二段（#283 D2-2 R1）：`mods/` 里缓存没有的 jar 现场反查一次
    /// 「这个文件是哪个资源」，回来再判。后台线程，结果按 job id 认回自己那一单
    /// （那一单已经取消 / 收尾就把结果丢掉）。
    void startHeadlessInstalledLookup(quint64 id, const QString &modsDir);
    void finishHeadlessInstalledLookup(quint64 id, const QString &installedFile);
    void startHeadlessDownload(quint64 id, const QList<ModDependencies::Resolved> &extras);
    void startHeadlessQueuedDownload(quint64 id, Tasks::TaskId task);
    void concludeHeadless(quint64 id, HeadlessInstallResult result);
    bool writeHeadlessRecord(const HeadlessJob &job,
                             const QList<HeadlessInstalledFile> &files, bool ok,
                             const QString &error, QString *problem);
    bool onHeadlessVersionsFinished(const QString &requestKey,
                                    const QList<ResourceCatalog::VersionEntry> &versions,
                                    const QString &problem, int httpStatus);
    void onHeadlessSearchFinished(const QString &requestKey,
                                  const ResourceCatalog::SearchResult &result);

    MainWindow &m_owner;
    bool m_installing = false;
    DependencyCheck m_check;
    QList<PendingUpdateDepCheck> m_pendingUpdateChecks;
    QHash<quint64, HeadlessJob> m_headlessJobs;
    quint64 m_nextHeadlessId = 1;
    /// 正在跑的反查线程（跑完 deleteLater，析构时等它们跑完 —— 同
    /// `InstanceIconController::waitForLookup()` 那一条：线程还在跑时析构 `QThread` 会崩）。
    QList<QThread *> m_installedLookups;
};
