/**
 * @file AgentModToolEngine.hpp
 * @brief S5.4 的四个工具：`mods.analyzeCompatibility`、`mods.verifyFiles`、
 *        `mods.installFix`、`instance.repairCore`。
 *
 * 实现按职责分在五个 .cpp（主文件、扫描与兼容分析、安装修复、二分、版本与求解），
 * 共用的小工具在 `AgentModToolEngineInternals.hpp`。
 *
 * 分工：参数/审批/证据/异步交付在这一层；纯判断在 `AgentModCompat`，本地声明解析在
 * `ModDeclarations`；联网、下载、核心文件修复经 `AgentModHost`（controllers 层实现）。
 *
 * 平台查询（把 SHA-1 发给 Modrinth）**必须**先拿到确认：非严格模式下同一会话同一实例只确认一次，
 * 严格模式下每次；`offline=true` 完全不发。`mods.installFix` 只在活动事务的工作区里写文件，
 * 没有事务就拒绝，原实例一个字节不改。
 */

#pragma once

#include "AgentEgressPolicy.hpp"
#include "AgentLaunchHost.hpp"
#include "AgentLauncherHost.hpp"
#include "AgentModBisect.hpp"
#include "AgentModGraph.hpp"
#include "AgentModHost.hpp"
#include "AgentModSolve.hpp"
#include "AgentTool.hpp"
#include "AgentWorkspaceStore.hpp"

#include <QCache>
#include <QElapsedTimer>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QPointer>
#include <QSet>
#include <QString>

#include <atomic>
#include <functional>
#include <memory>

class AgentArtifactStore;

class AgentModToolEngine : public AgentToolEngine {
public:
    using ContextProvider = std::function<AgentToolContext(QString *problem)>;

    /// @param dispatcher 回到主线程用的上下文对象（`AgentController`）；测试可传 `nullptr`，
    ///        那时回调在调用线程上直接执行。
    AgentModToolEngine(AgentLauncherHost *launcherHost, AgentModHost *modHost,
                       ContextProvider provider, QObject *dispatcher = nullptr,
                       AgentLaunchHost *launchHost = nullptr);
    ~AgentModToolEngine() override;

    static QList<AgentToolSpec> specs();
    void setArtifactStore(AgentArtifactStore *store) { m_artifacts = store; }

    QJsonArray schemas() const override;
    AgentToolResult invoke(const Agent::ToolCall &call) override;
    AgentToolResult resolveApproval(const QString &approvalId, bool approved) override;
    /// 用户点「本会话允许」：这一发照常执行，同一会话同一实例里的平台查询不再逐次确认
    /// （严格外发下不记）。平台查询档（`mods.listVersions` / `mods.resolveProject` /
    /// `mods.resolveCompatibleSet` / 走平台的兼容性分析与校验）由 `isPlatformJob()` 认。
    AgentToolResult resolveSessionApproval(const QString &approvalId) override;
    void cancelPending() override;
    bool handles(const QString &internalName) const override;
    void setCompletionSink(AgentToolSink sink) override { m_sink = std::move(sink); }
    /// 只读联网查询按 call.id 记账，可以同批并发；写任务与二分不在其中（#499 第 2 项）。
    bool allowsConcurrentRead(const Agent::ToolCall &call) const override;

    void setHosts(AgentLauncherHost *launcherHost, AgentModHost *modHost,
                  AgentLaunchHost *launchHost = nullptr) {
        m_launcherHost = launcherHost;
        m_modHost = modHost;
        m_launchHost = launchHost;
    }

    /// 本地扫描结果：测试直接喂临时 `mods/` 目录。
    struct LocalScan {
        QList<AgentModCompat::InstalledFile> files;
        AgentModCompat::Analysis analysis;
        QString problem;
        int hashed = 0;
        bool truncated = false;
    };
    /// 真有依赖解不开时，才去读"声明了 `jars` 的模组"的嵌套 JAR（整批一个进程 + 按外层 SHA-1 缓存）。
    /// 没有缺口就一个进程都不起 —— 这是把兼容分析从"分钟级"拉回"秒级"的关键。
    /// @p forceExpand 为真时无视「有没有缺失依赖」，直接展开所有声明了 `jars` 的模组
    /// （`mods.resolveProject` 按嵌套 mod id 如 `gca` 反查外层 JAR 时用）。
    static void expandNestedIfNeeded(LocalScan *scan, const AgentModCompat::Target &target,
                                     bool forceExpand = false,
                                     const QString &sessionId = QString());
    /// @param hashBudgetMs 算 SHA-1 的时间上限；超过后剩下的文件不带哈希（平台查询跳过它们）。
    /// @param expandNested 是否读声明里的嵌套 JAR（会起一个 PowerShell 进程，命中缓存后不再起）。
    /// @param sessionId 归属会话 ID；非空且合法时按会话写入 `agent/cache/<sessionId>/nested/`。
    static LocalScan scanMods(const QString &modsDir, const QList<AgentHostModFile> &mods,
                              const AgentModCompat::Target &target, int hashBudgetMs = 60000,
                              bool expandNested = false,
                              const QString &sessionId = QString());

    /// 平台查询一次最多多少个哈希（和 `Modrinth` 的分批上限一致）。
    static int platformHashLimit();

    /// `mods.listVersions` 的过滤 + 排序 + 分页（纯函数，给测试单独钉）。
    ///
    /// 排序是"精确匹配当前 Minecraft 版本 → 加载器匹配 → 稳定版 → 版本号降序"：
    /// 模型看到的第一条就是最该试的那一个，不必再靠抬 `limit` 拿全量自己挑。
    /// @param cursor 上一页回的 `nextCursor`；空 = 第一页。游标是偏移量的十进制串。
    static QJsonObject pageVersions(const QJsonArray &versions, const QString &versionType,
                                    const QString &gameVersion, const QString &loader,
                                    int limit, const QString &cursor, int *totalOut = nullptr,
                                    bool includeDependencies = false);

    /// 问题列表的稳定排序 + 去重（纯函数，给测试单独钉）。
    ///
    /// 先按严重度排（problem → warning → info，同档保持原顺序）；去重键是
    /// (type, severity, modId, detail)。合并后保留第一条的字段，多于一个文件时追加
    /// `fileNames`（去重，最多 5 个）与 `occurrences`（合并了多少条）；`evidenceBasis` 取并集、
    /// 保持先后顺序 —— 合并不能丢证据。
    static QJsonArray mergeIssues(const QList<AgentModCompat::Issue> &issues);

private:
    enum class Job {
        Analyze,
        Verify,
        Install,
        RepairCore,
        Bisect,
        VersionList,
        ProjectInfo,
        Graph,
        ResolveProject,
        ResolveSet,
        ReadDeliver
    };

    struct Pending {
        Job job = Job::Analyze;
        Agent::ToolCall call;
        AgentToolContext context;
        AgentModCompat::Target target;
        /// `mods.dependencyGraph` 的参数。
        QStringList graphRoots;
        int graphDepth = 2;
        /// 顶层清单指纹，分析开始时算一次，`finishAnalyze` 存进 `m_issuesListing`。
        QString listingHash;
        QStringList sha1s;
        bool platform = false;
        bool installDependencies = true;
        AgentWorkspaceRecord workspace;
        QString workspaceId;
        QString transactionId;
        QList<AgentHostModFile> mods;
        /// 最近一次分析算出来的图（`mods.dependencyGraph` 直接复用，不再重新扫盘）。
        AgentModGraph::Graph graph;
        QString modsDir;
        bool modsTruncated = false;
        QString projectId;
        /// `mods.projectInfo` 要问的项目号（去重后）。
        QStringList projectIds;
        /// `mods.projectInfo` 是否一并返回脱敏截断后的项目正文。
        bool includeBody = false;
        /// `mods.listVersions` 是否一并返回 `fileName` 与 `requiredDependencies`。
        bool includeDependencies = false;
        /// 平台来源：modrinth（默认）/ curseforge。
        QString source = QStringLiteral("modrinth");
        int limit = 10;
        QJsonObject egress;
        QJsonObject readData;
        QString readSummary;
        QString versionId;
        QString expectedSha1;
        QStringList flaggedPaths;
        QString versionCacheKey;
        // mods.listVersions 的过滤/分页
        QString versionType;      ///< release / beta / alpha；空 = 不过滤
        QString cursor;           ///< 分页游标（上一页回的 `nextCursor`）
        // mods.resolveProject
        QString wantModId;        ///< 按 mod id 认（从本地 jar 的 fabric.mod.json）
        QString wantFileName;     ///< 按 mods/ 下的文件名认
        QString resolvedSha1;     ///< invoke 时本地算好的哈希（审批之后直接用它，不再重扫）
        QString resolvedFilePath; ///< 本机文件路径（CurseForge Murmur2 指纹反查用，不外发）
        bool resolvedEnabled = true;  ///< 认领到的那个文件是否启用（点名 fileName 时可能是禁用的）
        /// 这次是按哪一格认上的：`declared`（顶层 modId）/ `embedded`（嵌套 JAR）/ `provided`。
        QString matchedVia;
        /// 同 mod id 的另外几个启用文件（重复副本）：`[{fileName, declaredVersion}]`。
        QJsonArray duplicateFiles;
        /// `mods.installFix` 的 `replace`：装完新版本后从工作区里删掉的旧文件名。
        QStringList replaceFiles;
        // mods.resolveCompatibleSet
        struct SetTarget {
            QString projectId;
            QString modId;
            QString source;
        };
        QList<SetTarget> targets;
        QStringList keep;         ///< 必须保留启用的 mod id
        bool allowDisable = true;
        /// 放过已装模组之间原本就不满足、且候选里补不上的约束（仍如实列进 `ignoredConstraints`）。
        bool ignoreInstalledViolations = false;
        // mods.bisect
        QStringList prioritizedCandidates;
        int maxLaunches = 8;
        int repeatPerCandidate = 2;
        int timeoutSeconds = 120;
        bool respectDependencies = true;
    };

    /// 二分的现场：工作区路径、快照、初始启停状态与每一步的证据。
    struct BisectState {
        QString versionDir;
        QString modsDir;
        QString configDir;
        QString optionsPath;
        QString stagingDir;
        bool optionsExisted = false;
        QHash<QString, bool> initialEnabled;  ///< 文件基名 → 初始是否启用
        QStringList installedBaseNames;
        QElapsedTimer timer;
        QJsonArray evidence;
        int launchIndex = 0;
        QString problem;
    };

    /// 一次已开始的作业。写任务（安装、二分、核心修复）同时最多一个；只读联网任务按
    /// `call.id` 记账，同批里可以并发（#499 第 2 项）。
    struct Run {
        Pending pending;
        QString stagingDir;
        QList<AgentHostModTarget> targets;   ///< 根模组 + 前置
        QList<QPair<AgentHostModTarget, QString>> staged;  ///< 已下载并校验过的目标与暂存文件
        QStringList copied;                  ///< 已写进工作区的相对文件名
        int resolveIndex = 0;
        int downloadIndex = 0;
        bool platformComplete = false;
        QString platformProblem;
        int generation = 0;
        /// `mods.resolveCompatibleSet` 收上来的候选。回调按值捕获 `Run` 时一并带走这个指针，
        /// 列表就不会随调用方的栈帧一起析构（`listModVersions` 是异步投递的）。
        std::shared_ptr<QList<AgentModSolve::Candidate>> setCandidates;
        bool workspaceSha1Indexed = false;
        QHash<QString, QString> workspaceSha1ToFile;
        QHash<QString, QString> keptBySameSha1;
        QJsonArray preSkippedDependencies;
        /// 只读联网任务：存活与否按 `m_readRuns` 里的 call.id 记，不占 `m_active` 那个单槽。
        bool concurrent = false;
    };

    /// 这一发会不会把标识（SHA-1 / 项目号）发给平台：会话放行只记这几类。
    static bool isPlatformJob(const Pending &pending);

    /// 把实例的模组清单填进 `pending`（保留文件路径、跳过上限以外的）。
    bool fillInstanceMods(const QString &instanceId, Pending *pending, QString *problem);
    /// 校验工作区归属并列出其 `mods/` 下的 `.jar` / `.jar.disabled`。
    bool loadWorkspaceModEntries(const QString &workspaceId, const AgentToolContext &context,
                                 QList<AgentHostModEntry> *entries, QString *modsDir,
                                 AgentToolResult *errorOut) const;
    /// `mods.resolveProject` 的执行：本地找文件 → 算 SHA-1 → 平台按哈希认领。
    AgentToolResult startResolveProject(const Pending &pending);
    /// `mods.resolveCompatibleSet` 的执行：逐个项目拉候选，再交给 `AgentModSolve`。
    AgentToolResult startResolveSet(const Pending &pending);
    void querySetTargets(const Run &run, int index);
    /// 候选收齐：把项目号换成 mod id，再交给纯函数求解。
    void solveSet(const Run &run);
    /// 候选收不齐：按错误码交付（平台没接入、查询没能开始都不是可重试的网络错）。
    void finishSetProblem(const Run &run, const QString &problem, Agent::ErrorKind kind,
                          const QString &errorCode, bool retryable);

    /// @p errorCode 不为空时写进 `data.errorCode`：控制器按码判可重试/封口，不给就一律落回
    /// `unknown`（终止类），模型连「改完参数再来」都读不出来。
    AgentToolResult errorResult(Agent::ErrorKind kind, const QString &message,
                                const QString &errorCode = QString()) const;
    AgentToolResult approvalRequired(const Pending &pending, const QString &displayName,
                                     const QString &summary, const QString &preview,
                                     const QString &backupHint, const QJsonObject &egress);
    AgentToolResult deliverRead(const AgentToolContext &context, const Agent::ToolCall &call,
                                AgentEgressPolicy::Kind kind, const QString &displayName,
                                const QString &summary, const QString &preview, QJsonObject data);
    QJsonObject externalSendEgress(const QString &reason, int fileCount) const;

    AgentToolResult startAnalyzeOrVerify(const Pending &pending);
    /// `invoke()` 里两段只读大分支（实现在 `AgentModToolEngineScan.cpp`）。
    AgentToolResult handleDependencyGraph(const Agent::ToolCall &call,
                                          const AgentToolContext &context);
    AgentToolResult handleListIssues(const Agent::ToolCall &call, const AgentToolContext &context);
    /// 放行之后真正开工的三条路（#498）：返回 Pending 或当场就有的终态 —— 已有作业在跑时
    /// 直接回 `transaction_conflict`，不再假挂起等一个永远不会来的回调。
    AgentToolResult startInstall(const Pending &pending);
    AgentToolResult versionPage(const Pending &pending, const QJsonArray &versions) const;
    /// `mods.listVersions`：异步拉平台版本列表（不含下载地址）。
    AgentToolResult startVersionList(const Pending &pending);
    /// `mods.projectInfo`：异步按项目号问平台的项目身份（标题、slug、支持的加载器与游戏版本）。
    AgentToolResult startProjectInfo(const Pending &pending);
    AgentToolResult startRepairCore(const Pending &pending);
    /// `instance.repairCore` 的审批请求（实现在 `AgentModToolEngineInstall.cpp`）。
    AgentToolResult requestRepairCore(const Agent::ToolCall &call, const AgentToolContext &context);
    AgentToolResult startBisect(const Pending &pending);
    void bisectNext();
    void onBisectLaunchDone(const AgentTestLaunchSummary &summary, const QString &problem);
    void finishBisect();
    bool applyBisectEnabledSet(const QStringList &enabledFiles);
    bool resetBisectWorkspace();
    void restoreBisectBaseline();
    void clearBisectLogs();

    void beginPlatformLookup(Run run, const LocalScan &scan);
    void finishAnalyze(Run run, const LocalScan &scan,
                       const QList<AgentModCompat::PlatformEntry> &entries, bool platformComplete,
                       const QString &platformProblem);
    void finishVerify(Run run, const LocalScan &scan,
                      const QList<AgentModCompat::PlatformEntry> &entries, bool platformComplete,
                      const QString &platformProblem);

    void resolveNext(Run run);
    void onResolved(Run run, const AgentHostModTarget &target, const QString &problem);
    void downloadNext(Run run);
    void onDownloaded(Run run, const AgentModHost::DownloadOutcome &outcome);
    void copyStagedIntoWorkspace(Run run);

    /// 顶层清单指纹（`mods/` 下一层文件：文件名 + 大小 + 启用状态，受 `kMaxModFiles` 限制）。
    /// `mods.listIssues` 翻页前按同一口径现算一遍，用来发现"分析之后模组增删或启停变了"。
    static QString listingFingerprint(const QList<AgentHostModEntry> &entries);

    void deliver(const Agent::ToolCall &call, const AgentToolResult &result);
    /// 挂起结果里那句「正在…」；@p summary 为空时用默认那句。
    static AgentToolResult pendingResult(const QString &summary);
    void finishWithError(Run run, Agent::ErrorKind kind, const QString &message,
                         const QString &errorCode = QString(),
                         const QJsonObject &extra = QJsonObject());
    void finishWithData(Run run, const QJsonObject &data, const QString &summary);
    static void postGuarded(const QPointer<QObject> &dispatcher,
                            const std::shared_ptr<std::atomic_bool> &alive,
                            const std::function<void()> &work);
    void post(const std::function<void()> &work);
    bool runAlive(const Run &run) const;
    /// 起一个并发的只读任务：按 call.id 记账，别的只读任务照样能起；写任务在跑时由调用方先拒。
    Run beginReadRun(const Pending &pending);
    /// 结束在飞的任务：并发的那一发按 call.id 销账，写任务才动 `m_active`。
    void endRun(const Run &run);
    void cleanupStaging(const QString &stagingDir);
    QString workspaceModsDir(const AgentWorkspaceRecord &workspace) const;

    AgentLauncherHost *m_launcherHost = nullptr;
    AgentModHost *m_modHost = nullptr;
    AgentLaunchHost *m_launchHost = nullptr;
    std::unique_ptr<AgentModBisect::Bisect> m_bisect;
    BisectState m_bisectState;
    /// `mods.analyzeCompatibility` 从开始到出结果的时间（进会话日志，用来量化"卡住"）。
    QElapsedTimer m_analysisClock;
    /// 最近一次依赖图解析的结果，按同一清单和环境复用子图。
    AgentModGraph::Graph m_graph;
    /// 同一分析按严重度排好、去重后的**完整**问题列表（`mods.analyzeCompatibility` 只交前 20 条，
    /// 其余由 `mods.listIssues` 分页取）。`m_issuesRef` 为空 = 还没分析过；非空时恒等于
    /// `AgentModGraph::refFor(m_graph.hash)`，`m_issues` / `m_issuesRef` / `m_issuesListing`
    /// 三份一起写、一起作废。
    QJsonArray m_issues;
    QString m_issuesRef;
    /// 分析开始时那份顶层清单的指纹（与 `m_issues` 一起写）。`mods.listIssues` 现算一遍比对：
    /// 分析之后用户或智能体增删了模组，光靠 `m_issuesRef`（来自依赖图哈希）发现不了翻页请求。
    QString m_issuesListing;
    /// 分析时锁定的实例：实例不同，同一个 graphRef 也不作数。
    QString m_issuesInstanceId;
    /// 分析时指定的工作区 id（空 = 源实例）。`mods.listIssues` 翻页时按同一目录重算清单指纹。
    QString m_issuesWorkspaceId;
    ContextProvider m_provider;
    QPointer<QObject> m_dispatcher;
    AgentToolSink m_sink;
    AgentArtifactStore *m_artifacts = nullptr;
    QString m_cacheSession;
    QCache<QString, QJsonArray> m_versions{32};
    QString m_graphCacheKey;
    bool m_graphTruncated = false;
    QHash<QString, Pending> m_pending;
    QSet<QString> m_platformApproved;  ///< 非严格模式：已经确认过"把哈希发给 Modrinth"的（会话 + 实例）键
    /// 非严格模式：用户点过「本会话允许」的（会话 + 实例）键，整个平台查询档都认。
    QSet<QString> m_platformSessionApproved;
    bool m_active = false;
    Run m_run;
    int m_generation = 0;
    /// 并发的只读联网任务：call.id → generation。取消时整张清空，迟到的回调按 `runAlive` 丢弃。
    QHash<QString, int> m_readRuns;
    int m_readGeneration = 0;
    /// 存活令牌（#498）：宿主回调是异步的，引擎在 `AgentController::shutdown()` 里被删掉之后
    /// 晚到的回调靠它直接返回，不去碰已销毁的成员。
    std::shared_ptr<std::atomic_bool> m_alive = std::make_shared<std::atomic_bool>(true);
};
