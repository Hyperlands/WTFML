/**
 * @file AgentPlayHost.hpp
 * @brief play 技能（「启动游戏」）的宿主接口：列实例、启动、查版本与整合包、确认一次后安装。
 *
 * 写法照 `AgentLaunchHost`：核心层的 `AgentPlayToolEngine` 只认这张纯虚表，`verify_agent`
 * 用假宿主逐格验；实现放在 `src/controllers/AgentPlayHostImpl`（B6）。
 *
 * 两条硬约定（方案 §5.2）：
 * - 模型可以传 `instanceId`，宿主**每次都对照当前游戏目录的已安装实例现查**，不把它当路径；
 * - 下载地址不进模型：`AgentPlayVersionEntry` 里没有 url 字段，完整的 `VersionEntry`
 *   由宿主按 `(source, projectId, versionId)` 存在自己的会话缓存里。
 *
 * 异步方法一律先返回 bool（能否开始）+ 同步失败原因，结果走回调；不跑嵌套事件循环。
 */

#pragma once

#include <QJsonObject>
#include <QList>
#include <QString>
#include <QStringList>

#include <functional>

/// `play.instances` 的一行：只有名字与版本信息，没有路径。
struct AgentPlayInstanceRow {
    QString instanceId;
    QString name;
    QString minecraftVersion;
    QString loaderType;  ///< fabric / forge / neoforge / quilt；空 = 原版或认不出
    QString loaderVersion;
    bool favorite = false;
    int recentRank = 0;  ///< 最近启动的排名，0 = 不在最近列表里
};

/// `play.gameVersions` 的一条：id 与分类（release / snapshot / …），不带 json 地址。
struct AgentPlayGameVersion {
    QString id;
    QString type;
};

/// `play.searchModpacks` 的一条。不含 URL。
struct AgentPlayHit {
    QString source;  ///< modrinth / curseforge
    QString projectId;
    QString title;
    QString summary;
    qint64 downloads = 0;
    QStringList gameVersions;
    QStringList loaders;
    /// 图标在缓存里的身份（宿主取 `ResourceCatalog::Hit::iconCacheId()`）。装这个整合包时
    /// 引擎把它原样带回 `install()`，实例图标就用这张图（方案 §1 #13）。空 = 没有图标。
    QString iconId;
};

/// `play.modpackVersions` 的一条。不含下载地址。
struct AgentPlayVersionEntry {
    QString versionId;
    QString name;
    QString versionNumber;
    QStringList gameVersions;
    QStringList loaders;
    qint64 fileSize = -1;  ///< 主文件字节数；-1 = 不知道
    QString published;     ///< ISO 8601 日期串；空 = 不知道
};

class AgentPlayHost {
public:
    virtual ~AgentPlayHost() = default;

    // play.instances —— B6 用 `AgentLauncherHost::instanceList()`（即 `InstanceFacts` 投影），
    // favorite / recentRank 取自 `currentFolderInstancePickerRows`。
    virtual bool instances(QList<AgentPlayInstanceRow> *items, QString *problem) = 0;

    using LaunchCompletion = std::function<void(bool started, const QString &failReason)>;
    // play.launch —— B6 用 `MainWindow::launchInstance(id)`（方案 §3.3），`QTimer::singleShot`
    // 排到下一轮；启动前先做 §3.5 的登录判断。
    virtual bool launch(const QString &instanceId, const LaunchCompletion &done,
                        QString *problem) = 0;

    using GameVersionsCompletion =
        std::function<void(const QList<AgentPlayGameVersion> &versions)>;
    // play.gameVersions —— B6 用 `VersionManager::availableVersions()`（在线清单缓存）；
    // 没取到时触发一次拉取，类型筛选按 `VersionCategory::channelFor()`。
    virtual bool gameVersions(const QString &query, const QString &type,
                              const GameVersionsCompletion &done, QString *problem) = 0;

    /// `error` 为空 = 查到了（`versions` 可以是空表：这个游戏版本确实没有）；非空 = 没查到，
    /// 此时 `versions` 无意义。引擎按失败回模型，别让模型把「没查到」读成「一个都没有」。
    using LoaderVersionsCompletion =
        std::function<void(const QStringList &versions, const QList<bool> &stable,
                           const QString &error)>;
    // play.loaderVersions —— B6 用 `AgentLauncherHost::loaderVersions("", loader, mc, …)`，
    // 与 `loader.listVersions` 同一份列表；空 `instanceId` 不被接受时补一个不带实例的重载。
    virtual bool loaderVersions(const QString &minecraftVersion, const QString &loader,
                                const LoaderVersionsCompletion &done, QString *problem) = 0;

    using HitsCompletion = std::function<void(const QList<AgentPlayHit> &hits)>;
    // play.searchModpacks —— B6 用 `ResourceStore::search(key, Kind::Modpack, source, …)`，
    // 排序沿用 #186。`source` 一定是具体的一家（引擎不带来源时自己分两发，见
    // `AgentPlayToolEngine::handleSearchModpacks()`）；`done` 只报这一家的结果，
    // 失败的源由引擎那边计数，宿主仍照契约回一张（可能空的）表。
    virtual bool searchModpacks(const QString &query, const QString &minecraftVersion,
                                const QString &loader, const QString &source, int limit,
                                const HitsCompletion &done, QString *problem) = 0;

    using VersionListCompletion = std::function<void(const QList<AgentPlayVersionEntry> &versions)>;
    // play.modpackVersions —— B6 用 `ResourceStore::fetchVersions(...)`；完整的 `VersionEntry`
    // （含下载地址）留在宿主的会话缓存里，按 `(source, projectId, versionId)` 存。
    virtual bool modpackVersions(const QString &source, const QString &projectId,
                                 const QString &minecraftVersion, const VersionListCompletion &done,
                                 QString *problem) = 0;

    using InstallCompletion = std::function<void(const QJsonObject &result)>;
    // play.install —— 批准后 B6 用 `InstallPageController::enqueueInstall()`（原版/加载器）或
    // `ResourceInstallController::installModpackConfirmed()`（整合包），再把
    // `(taskId, instanceName)` 交给 `PlayAfterInstall`。
    // 回调交回 `{queued, taskId, instanceName, waiting}`。
    //
    // `iconId` 是引擎从搜到的那条 hit 上带回来的图标身份（见 `AgentPlayHit::iconId`）；
    // 整合包装成实例时用它当实例图标（方案 §1 #13）。宿主自己记着的 hit 可以兜底，所以
    // 空串不等于没有图标（引擎没搜过、或会话恢复后重装都走这一格）。
    virtual bool install(const QJsonObject &args, const QString &iconId,
                         const InstallCompletion &done, QString *problem) = 0;

    using InstallValidationCompletion = std::function<void(bool ok, const QJsonObject &rows)>;
    // play.install 审批前的校验 —— B6 用 `InstanceFiles::validateDirName()`、
    // `DownloadQueueController::reservationProblem()`、在线清单 / `play.loaderVersions` 的结果，
    // 以及自己的整合包版本缓存。
    //
    // 结果一律走 `done`（宿主排到下一轮再回，别在 `invoke()` 的栈里回调）：装 Fabric 时
    // 要先查一次 Fabric API 的版本列表，那一发是网络的。不合格时 `ok` 为假、`rows` 写
    // `{error, suggestedName?}`；合格时 `ok` 为真、`rows` 写审批卡要显示的那几项，键照
    // 方案 §1 #7 那张表（卡片整块由引擎搬进审批请求的 `play` 对象）：
    // - `instanceName`：实例名；
    // - `minecraftVersion`：游戏版本；
    // - `loader`：`{type, version}`，`type` 用显示名（NeoForge / Forge / Fabric / Quilt），
    //   不知道版本时 `version` 是空串；
    // - `modpack`：只有项目标题，不带版本号；
    // - `modpackVersion`：版本名去掉与标题重复的前缀之后剩下的那一段；
    // - `source`：来源的显示名；
    // - `downloadSize`：压缩包字节数（数字，不是「196.3 MB」这种串）；
    // - `java`：需要下载 Java 时那一句，不需要时不写；
    // - `account`：账号没就绪时那一句（未登录 / 登录已过期），就绪时不写。
    //
    // `fabricApi` 不在表里：装 Fabric 时那一行留给安装页的默认版对照（见 T47.11）。
    // 没有的行不写。返回假 = 连校验都开不了（`problem` 写一句给模型的原因）。
    virtual bool validateInstall(const QJsonObject &args, const InstallValidationCompletion &done,
                                 QString *problem) = 0;
};
