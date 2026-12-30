/**
 * @file AppPaths.hpp
 * @brief 集中定义启动器数据目录的路径，作为"我们用的是哪个 .minecraft"的唯一出处。
 * @note header-only：只有 inline 函数，不需要加 .cpp，也不用碰链接。
 *
 * 所有路径都从**两处**根目录推出来，调用方不许再自己拼：
 * - 游戏目录 `<exe 所在目录>/.minecraft`（可切换，见 setMinecraftDir()）：只放游戏本体
 *   需要的东西（versions / libraries / assets / servers / crash-reports / …）和跟着某个实例
 *   走的启动器元数据（`versions/<id>/wtfml.meta`、`icon.png`、导入标记、`.wtfml/pack-source`）；
 * - 启动器目录 `<exe 所在目录>/WTFML`：日志、下载的 Java、皮肤缓存、任务账本、下载恢复记录、
 *   跨游戏文件夹共用的启动器账本（实例分组与收藏、最近游玩、更新忽略/固定），以及按游戏
 *   目录区分的启动器数据（后者放在该游戏目录的 `versions/.wtfml/` 下，随游戏目录一起搬走，
 *   版本扫描会忽略它）。
 *
 * - "切换 .minecraft 文件夹"的落点就是本文件（setMinecraftDir() 一处切换），见 FolderManager；
 * - `--gameDir` 与 ensureInitialOptions 取的是**同一个表达式** AppPaths::versionDir(versionId)，
 *   不再有第二份值，也不靠调用顺序；
 * - 资源位置只有 AppPaths::assetsDir() 这一份，索引和 objects 必然同源，
 *   游戏按 `--assetsDir` 找 indexes/<id>.json 不会扑空。
 *
 * NOTE: 这里**只存一样东西** —— 用户选中的那个数据根目录（见 setMinecraftDir()），
 * 而且它是"被显式设定、要求所有调用方都看见"的状态，不是缓存。其余的一律现算：
 * applicationDirPath() 本身是 O(1)（Qt 缓存了结果），这些函数比起随后要做的
 * 扫盘/读文件便宜到可以忽略；反过来，一旦把算出来的路径也缓存下来，这个头文件
 * 就从"路径的唯一出处"变成"路径的唯一出处 + 一份可能过期的副本"。
 *
 * NOTE: 测试入口为了不改动旧夹具的隔离方式，会在 QCoreApplication 上设置
 * `wtfml.testLegacyLauncherPaths`。该属性为真、且没有用 setLauncherDataRootOverride() 注入新口径时，
 * 本文件把启动器目录退回旧的 `<当前游戏目录>` 布局，让既有断言仍能逐格核对；产品进程不设这个属性。
 * 完整路径表见 docs/dev/DATA_PATHS.md。
 */

#pragma once

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QLatin1Char>
#include <QStandardPaths>
#include <QString>
#include <QStringList>
#include <QVariant>

namespace AppPaths {

/// 启动器本地数据根。Windows 取 LOCALAPPDATA，Linux 取 XDG_DATA_HOME。
///
/// 之前智能体数据用 `QStandardPaths::AppLocalDataLocation`（= `<LOCALAPPDATA>/<组织>/<程序>`）
/// 再拼一层 `/WTFML`，而组织名和程序名都叫 WTFML —— 于是变成
/// `%LOCALAPPDATA%\WTFML\WTFML\WTFML\agent`。这里改成只认 `%LOCALAPPDATA%` 这一层：
/// `%LOCALAPPDATA%\WTFML\agent`、`%LOCALAPPDATA%\WTFML\cache`。
///
/// 测试用 `setLocalDataRootOverride()` 注入临时根；产品代码不许自己拼 `LOCALAPPDATA`。
inline QString &localDataRootOverride() {
    static QString dir;
    return dir;
}

inline void setLocalDataRootOverride(const QString &dir) {
    localDataRootOverride() = dir.isEmpty() ? QString() : QDir::cleanPath(dir);
}

inline QString localDataRoot() {
    const QString override = localDataRootOverride();
    if (!override.isEmpty()) return override;
    QString base;
#ifdef Q_OS_WIN
    base = qEnvironmentVariable("LOCALAPPDATA");
#endif
    if (base.isEmpty()) {
        base = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation);
    }
#ifdef Q_OS_LINUX
    if (base.isEmpty()) base = QDir::home().filePath(QStringLiteral(".local/share"));
#else
    if (base.isEmpty()) base = QCoreApplication::applicationDirPath();
#endif
    return QDir::cleanPath(base + QStringLiteral("/WTFML"));
}

/// 启动器缓存根。Linux 使用 XDG_CACHE_HOME，测试覆盖数据根时将缓存留在同一个沙盒。
inline QString localCacheRoot() {
#ifdef Q_OS_LINUX
    if (localDataRootOverride().isEmpty()) {
        const QString base = QStandardPaths::writableLocation(QStandardPaths::GenericCacheLocation);
        if (!base.isEmpty()) return QDir(base).filePath(QStringLiteral("WTFML"));
    }
#endif
    return localDataRoot() + QStringLiteral("/cache");
}

/// 默认游戏根目录。Windows 便携版使用程序同级的 .minecraft，Linux 使用 XDG 数据目录。
/// 这是游戏文件夹列表中固定保留的一项，测试可在构造任何控制器之前注入独立根目录。
inline QString defaultMinecraftDir() {
    // 测试入口在创建控制器之前注入独立根目录。
    const auto app = QCoreApplication::instance();
    const QString isolated = app ? app->property("wtfml.testDefaultMinecraftDir").toString() : QString();
    if (!isolated.isEmpty()) return isolated;
#ifdef Q_OS_LINUX
    return localDataRoot() + QStringLiteral("/.minecraft");
#else
    return QCoreApplication::applicationDirPath() + QStringLiteral("/.minecraft");
#endif
}

/// 旧版（三层 WTFML）里智能体数据与缓存的位置。**只给一次性迁移用**，别在新代码里用。
inline QString legacyLocalDataRoot() { return localDataRoot() + QStringLiteral("/WTFML"); }
inline QString legacyAgentDataDir() { return legacyLocalDataRoot() + QStringLiteral("/WTFML/agent"); }
inline QString legacyLocalCacheRoot() { return legacyLocalDataRoot() + QStringLiteral("/cache"); }

/// 数据根目录的可写覆盖。空串 = 用默认那份（defaultMinecraftDir()）。
///
/// NOTE: 写成函数局部 static 而不是文件级 static，免得引入静态初始化顺序的问题。
inline QString &minecraftDirOverride() {
    static QString dir;
    return dir;
}

/// 切换启动器使用的数据根目录（「游戏文件夹」列表里点一下就走这里）。
/// @param dir 目录路径；传空串 = 恢复成自带的那一份（<exe 所在目录>/.minecraft）。
///
/// NOTE: 只做 cleanPath（去掉多余的斜杠、`.`、`..`），**不**检查目录存不存在 ——
/// "它是不是个真目录"是 FolderManager 的事，这一层只管"路径长什么样"。
inline void setMinecraftDir(const QString &dir) {
    minecraftDirOverride() = dir.isEmpty() ? QString() : QDir::cleanPath(dir);
}

/// 启动器当前的数据根目录：用户选过就是那一份，否则是自带的那一份。
///
/// 版本、资源、库、服务端和游戏自己写的东西挂在它下面；启动器自己的输出不再挂在这里，
/// 见 launcherDataDir() / launcherGameDataDir()。
inline QString minecraftDir() {
    const QString &custom = minecraftDirOverride();
    return custom.isEmpty() ? defaultMinecraftDir() : custom;
}

/// 启动器目录：Windows 是 `<exe 所在目录>/WTFML`，Linux 是 XDG 数据根下的 `WTFML`。
/// 日志、下载的 Java、皮肤缓存、任务账本和下载恢复记录的唯一根。不带 override 时不跟随
/// 当前游戏目录切换。
///
/// NOTE: Linux 不能取 exe 所在目录 —— AppImage 的挂载点和发行版装的 `/usr/bin` 都只读。
inline QString defaultLauncherDataDir() {
#ifdef Q_OS_LINUX
    return localDataRoot();
#else
    return QCoreApplication::applicationDirPath() + QStringLiteral("/WTFML");
#endif
}

/// 测试用的启动器目录覆盖（空串 = 用默认）。测试里需要核对新的启动器目录布局时显式注入；
/// 产品代码不调用。若要模拟产品布局，先设置它，再 setMinecraftDir() 到任意临时游戏目录。
inline QString &launcherDataRootOverride() {
    static QString dir;
    return dir;
}

inline void setLauncherDataRootOverride(const QString &dir) {
    launcherDataRootOverride() = dir.isEmpty() ? QString() : QDir::cleanPath(dir);
}

/// 旧夹具兼容：既没有显式覆盖、又处于测试注入的默认游戏目录下时，启动器路径退回旧的
/// `<当前游戏目录>` 布局；见文件头最后一段 NOTE。
inline bool legacyTestPathLayout() {
    if (!launcherDataRootOverride().isEmpty()) {
        return false;
    }
    const auto app = QCoreApplication::instance();
    return app != nullptr && app->property("wtfml.testLegacyLauncherPaths").toBool();
}

/// 启动器级固定数据根（跨游戏目录共用）：产品是 `<exe>/WTFML`；旧夹具里是默认游戏目录。
inline QString launcherDataDir() {
    const QString override = launcherDataRootOverride();
    if (!override.isEmpty()) return override;
    if (legacyTestPathLayout()) return defaultMinecraftDir();
    return defaultLauncherDataDir();
}

/// 日志 / Java / 皮肤 / 跨游戏目录账本这几样的根：产品是 `<exe>/WTFML`；旧夹具里跟着当前游戏目录。
inline QString launcherRuntimeDir() {
    const QString override = launcherDataRootOverride();
    if (!override.isEmpty()) return override;
    if (legacyTestPathLayout()) return minecraftDir();
    return defaultLauncherDataDir();
}

/// 某一个游戏目录专用的启动器数据根：产品是 `<该游戏目录>/versions/.wtfml`（随游戏目录一起
/// 搬家，`installedVersions()` 不会把它当实例）；旧夹具里是 `<该游戏目录>` 本身。
inline QString launcherGameDataDirFor(const QString &gameDir) {
    const QString clean = QDir::cleanPath(gameDir);
    if (legacyTestPathLayout()) return clean;
    return clean + QStringLiteral("/versions/.wtfml");
}

/// 当前游戏目录专用的启动器数据根。
inline QString launcherGameDataDir() {
    return launcherGameDataDirFor(minecraftDir());
}

/// 某一个游戏目录专用的启动器缓存根：`<游戏目录>/versions/.wtfml/cache`（旧夹具 `<游戏目录>/cache`）。
inline QString launcherCacheDirFor(const QString &gameDir) {
    return launcherGameDataDirFor(gameDir) + QStringLiteral("/cache");
}

/// 当前游戏目录专用的启动器缓存根。
inline QString launcherCacheDir() {
    return launcherCacheDirFor(minecraftDir());
}

/// Mojang 版本总清单的本地副本：`<当前游戏目录>/versions/.wtfml/cache/version-manifest.json`。
/// 只缓存整份清单，不把它混进实例目录。启动时先读上一份可用清单，联网扫描成功后原子替换。
inline QString versionManifestCachePath() {
    return launcherCacheDir() + QStringLiteral("/version-manifest.json");
}

/// 启动器日志目录：`<exe>/WTFML/logs`（旧夹具 `<当前游戏目录>/logs`）。游戏自己的日志在
/// 实例目录的 `logs/` 下（游戏以 `--gameDir versions/<id>` 启动），不写到这里。
inline QString launcherLogDir() {
    return launcherRuntimeDir() + QStringLiteral("/logs");
}

/// 启动器本次启动的日志：`<启动器目录>/logs/wtfml.log`。
inline QString launcherLogPath() {
    return launcherLogDir() + QStringLiteral("/wtfml.log");
}

/// 运行中游戏会话的账：`<启动器目录>/wtfml.game-sessions`（旧夹具 `<当前游戏目录>/wtfml.game-sessions`）。
///
/// 启动器关掉之后游戏还在跑，这本账是重开时把那些进程接回来的唯一依据（进程号、进程创建
/// 时间、当初是哪个实例与身份）。跨游戏目录共用，所以每条记录自带它是在哪个游戏目录起的。
inline QString gameSessionRecordsPath() {
    return launcherRuntimeDir() + QStringLiteral("/wtfml.game-sessions");
}

/// 智能体测试启动的隔离工作区根：`<当前游戏目录>/versions/.wtfml/cache/agent-workspaces`
/// （旧夹具 `<当前游戏目录>/cache/agent-workspaces`）。
///
/// 物理副本放在游戏目录这一侧，和源实例同卷，复制不用跨盘。登记与日志在
/// `AgentPaths::workspaceRecordsDir()`（`%LOCALAPPDATA%/WTFML/agent/workspaces`）。
inline QString agentWorkspacesDir() {
    return launcherCacheDir() + QStringLiteral("/agent-workspaces");
}

/// 已安装版本的根目录：<数据目录>/versions
inline QString versionsDir() { return minecraftDir() + QStringLiteral("/versions"); }

/// 服务端工作区的根目录：<数据目录>/servers。**一个服务端一个子目录**。
///
/// 为什么**不**复用 `versions/`（这是最容易顺手做的一个选择，也是错的）：`versions/`
/// 底下每一个子目录都会被当成一个**客户端实例**（版本列表、图标、分组、`--version` 全按
/// 目录名认）。把一个服务端目录摆进去，症状不是报错，而是实例页上凭空多出一个点进去
/// 什么都启动不了的"实例"，而且用户删它的时候走的是删客户端那条路。
/// 反过来，服务端那一页也**不认** `versions/` —— 两边的条目表各扫各的根，谁也看不见谁。
///
/// NOTE: 和 `versions/` 平级，挂在数据根目录下：换一份 .minecraft 就是另一套服务端。
/// NOTE: 目录名小写 `servers`，和 `versions/` 对应；Windows 大小写不敏感，旧的 `Servers`
/// 照常读得到，不需要迁移。它底下那些子目录名由用户定（新建时默认 `Server<游戏版本>`）。
inline QString serversDir() { return minecraftDir() + QStringLiteral("/servers"); }

/// 单个服务端的目录：servers/<id>。@p serverId 就是目录名（和 versions 那边同一个约定：
/// 目录名即身份，可以是中文/空格）。
inline QString serverDir(const QString &serverId) {
    return serversDir() + QLatin1Char('/') + serverId;
}

/// 启动器给一个服务端记的那一份：servers/<id>/.wtfml-server（可选文件）。
///
/// NOTE: 点开头 + 不叫 .json，理由和 `wtfml.meta` / `wtfml.folders` 同源：它住在**服务端自己
/// 的目录里**，而那个目录是游戏进程的工作目录 —— 服务端自己会往里写一堆东西
/// （`server.properties`、`eula.txt`、`world/`、`logs/`…），插件/模组也可能扫根目录。
/// 点开头 + 我们自己的格式标记（见 `ServerModel::formatTag()`）能让两边互不打扰。
inline QString serverMetaFileName() { return QStringLiteral(".wtfml-server"); }

/// servers/<id>/.wtfml-server
inline QString serverMetaPath(const QString &serverId) {
    return serverDir(serverId) + QLatin1Char('/') + serverMetaFileName();
}

inline QString crashReportsDir() {
    return minecraftDir() + QStringLiteral("/crash-reports");
}

/// ReplayMod 的录像落点：<数据目录>/replay_recordings
///
/// NOTE: 目录名是**那个模组定的**（ReplayMod 从 1.x 起就叫这个），改不了；同样是
/// "游戏/模组自己写、我们只读"，所以跟 crashReportsDir() 摆在一起。不按实例分
/// （理由同上）。那排常用目录拿 `QDir(...).exists()` 当"这一路现在有没有东西"，
/// 「录像」那一路还多一条判据（这个实例装没装 ReplayMod，见 instanceCommonFolderKeys）。
inline QString replayRecordingsDir() {
    return minecraftDir() + QStringLiteral("/replay_recordings");
}

inline QString versionDir(const QString &versionId) {
    return versionsDir() + QLatin1Char('/') + versionId;
}

/// 实例专属 `crash-reports/` 优先，共享目录 `crashReportsDir()` 作为兜底（去重）。
inline QStringList crashReportDirsFor(const QString &instanceId) {
    QStringList dirs;
    if (!instanceId.isEmpty()) {
        dirs.append(versionDir(instanceId) + QStringLiteral("/crash-reports"));
    }
    const QString shared = crashReportsDir();
    if (!dirs.contains(shared)) {
        dirs.append(shared);
    }
    return dirs;
}

/// 客户端 jar：versions/<id>/<id>.jar。是"这个版本装好了没有"的判据。
inline QString versionJarPath(const QString &versionId) {
    return versionDir(versionId) + QLatin1Char('/') + versionId + QStringLiteral(".jar");
}

/// 版本 JSON：versions/<id>/<id>.json。javaVersion / assetIndex / libraries 都在里面。
inline QString versionJsonPath(const QString &versionId) {
    return versionDir(versionId) + QLatin1Char('/') + versionId + QStringLiteral(".json");
}

/// 版本元数据那个文件名本身（`wtfml.meta`）。
///
/// 加：**给"不在当前数据目录里"的那一份用**。上面那些 versionDir() /
/// versionMetaPath() 算的全是**当前这个 .minecraft** 底下的路径（那是它们存在的
/// 理由），而"复制实例"的目标在**另一个**游戏文件夹里 —— 那一份实例的 wtfml.meta
/// 只有文件名能问这一层，其余的由调用方自己拼（见 VersionManager::copyInstance）。
///
/// NOTE: **算路径**这一层，这个字面量只有这一处（versionMetaPath() 也从这儿取）—— 复制那条路
/// 要是自己再写一遍 "wtfml.meta"，改文件名时就必然漏掉一处，而漏掉的那一处**不报错**：
/// 拷过去的那份实例在启动器眼里就是"没有元数据"，分组、图标、加载器信息一起没了。
/// 核：`ModpackExport.cpp` 那份文件排除表里的那一项也走这个函数（`kFileRules[]` 是静态
/// 初始化的，所以那一项是表外一条现算的判据）—— 别再往表里抄一个字面量。
inline QString versionMetaFileName() { return QStringLiteral("wtfml.meta"); }

/// 启动器自己的版本元数据：versions/<id>/wtfml.meta（可选文件）。
/// NOTE: 扩展名不是 .json —— <id>.json 是版本 JSON 的既定名字，撞名会让"读元数据"
/// 和"读版本 JSON"落到同一个文件上。详见 VersionManager::displayParts()。
inline QString versionMetaPath(const QString &versionId) {
    return versionDir(versionId) + QLatin1Char('/') + versionMetaFileName();
}

/// 实例图标：versions/<id>/icon.png（可选文件，用户自己挑的那张图存在这儿）。
///
/// NOTE: 挑中的那张图要**拷进实例目录**、meta 里只记一句"用本地那张"（见
/// VersionManager::iconField()），而不是记原图的绝对路径 —— 后者在改名
/// （整个目录连带搬家）之后就失效了，而那正是这个项目里天天发生的事。
/// NOTE: 固定叫 icon.png、不跟着原图的扩展名走：读的一侧只认这一个名字，用户挑了 jpg
/// 也照样按 PNG 存（QImage 读进来再写出去，格式由我们定，写不出来就报错不落盘）。
inline QString versionIconPath(const QString &versionId) {
    return versionDir(versionId) + QStringLiteral("/icon.png");
}

/// 实例分组与收藏：`<exe 所在目录>/WTFML/wtfml.folders`（可选文件，没分过组就不存在；
/// 旧夹具仍是 `<当前游戏目录>/wtfml.folders`）。
///
/// NOTE: 启动器级账本，跨游戏文件夹共用：换游戏文件夹后分组与收藏保持，不会因为数据按目录
/// 各存一份而消失。挂在 `<exe>/WTFML` 下，不随游戏文件夹切换，也不写进游戏目录。
/// NOTE: 和 wtfml.meta 一样**不叫 .json**：它是给启动器读写的配置文件，扩展名跟别的
/// json 混在一起，早晚有人拿它当"某个版本的元数据"去读。
inline QString instanceGroupFilePath() {
    return launcherRuntimeDir() + QStringLiteral("/wtfml.folders");
}

/// 上一次启动账本：`<exe 所在目录>/WTFML/wtfml.history`（旧夹具 `<当前游戏目录>/wtfml.history`）。
/// 启动器级账本，跨游戏文件夹共用，最近游玩不会因为换游戏文件夹而丢失。
inline QString launchHistoryFilePath() {
    return launcherRuntimeDir() + QStringLiteral("/wtfml.history");
}

/// 忽略/固定更新的账本：`<exe 所在目录>/WTFML/wtfml.updates`（旧夹具 `<当前游戏目录>/wtfml.updates`）。
/// 启动器级账本，跨游戏文件夹共用。
inline QString updatePolicyFilePath() {
    return launcherRuntimeDir() + QStringLiteral("/wtfml.updates");
}

/// 实例预设根：`<当前游戏目录>/versions/.wtfml/presets`。
inline QString presetsDir() {
    return launcherGameDataDir() + QStringLiteral("/presets");
}

/// 旧格式（1.18.2 及以下）natives classifier jar 的解压目标：versions/<id>/natives
inline QString nativesDir(const QString &versionId) {
    return versionDir(versionId) + QStringLiteral("/natives");
}

/// 共享库根目录：<数据目录>/libraries。所有版本共用一份。
inline QString libraryDir() { return minecraftDir() + QStringLiteral("/libraries"); }

/// 资源根目录：<数据目录>/assets（objects 索引与哈希文件都在其下）。
inline QString assetsDir() { return minecraftDir() + QStringLiteral("/assets"); }

/// 玩家皮肤/披风贴图的缓存根目录：`<exe>/WTFML/skins`（旧夹具 `<当前游戏目录>/skins`，
/// 见 PlayerSkinStore）。
inline QString skinsDir() { return launcherRuntimeDir() + QStringLiteral("/skins"); }

/// 自管 Java 运行时的根目录：`<exe>/WTFML/java/<主版本>/…`（旧夹具
/// `<当前游戏目录>/java`）。从启动器下载的 Java 属于启动器文件，不放在游戏目录里。
inline QString javaDir() { return launcherRuntimeDir() + QStringLiteral("/java"); }

/// 某个主版本的 Java 运行时目录：`<启动器目录>/java/<majorVersion>`
inline QString javaVersionDir(int majorVersion) {
    return javaDir() + QLatin1Char('/') + QString::number(majorVersion);
}

/// 任务历史账本：`<启动器目录>/WTFML/wtfml.tasks`（旧夹具 `<默认游戏目录>/wtfml.tasks`）。
/// 启动器级账本，不跟随当前游戏文件夹切换。
inline QString taskHistoryPath() {
    return launcherDataDir() + QStringLiteral("/wtfml.tasks");
}

/// 旧布局的任务账本：升级前放在 `<默认游戏目录>/wtfml.tasks`，只用于首次读取迁移。
inline QString legacyTaskHistoryPath() {
    return defaultMinecraftDir() + QStringLiteral("/wtfml.tasks");
}

/// 直链下载恢复记录：`<启动器目录>/WTFML/wtfml.download-recovery`（和任务账本同目录）。
inline QString downloadRecoveryPath() {
    return launcherDataDir() + QStringLiteral("/wtfml.download-recovery");
}

/// 旧布局的直链下载恢复记录：升级前放在 `<默认游戏目录>/wtfml.download-recovery`。
inline QString legacyDownloadRecoveryPath() {
    return defaultMinecraftDir() + QStringLiteral("/wtfml.download-recovery");
}

/// 旧版自管 Java 在各游戏目录内。只补扫当前目录和默认目录，保留原文件。
inline QStringList legacyJavaDirs() {
    QStringList dirs;
    for (const QString &root : {defaultMinecraftDir(), minecraftDir()}) {
        const QString dir = QDir(root).filePath(QStringLiteral("java"));
        if (dir != javaDir() && !dirs.contains(dir)) dirs.append(dir);
    }
    return dirs;
}

/// 兼容旧数据时不沿链接跨出默认目录。目标可能尚未创建，检查所有已有父目录。
inline bool ordinaryMigrationPath(const QString &path) {
    if (!QDir::isAbsolutePath(path)) return false;
    for (QString current = QDir::cleanPath(path);;) {
        const QFileInfo info(current);
        if (info.isSymLink() || info.isJunction()) return false;
        const QString parent = info.absolutePath();
        if (parent == current) return true;
        current = parent;
    }
}

/// 下载下来的第三方安装器 jar 的落脚处：
/// `<当前游戏目录>/versions/.wtfml/cache/installers`。
///
/// Forge / NeoForge 的安装器是 6 MB 上下的 jar，而"装一次"和"这个版本上换个加载器版本
/// 再装一次"往往挨得很近。留在盘上，第二次装就直接命中"文件在就算好"那条判据，不用重下。
///
/// NOTE: 挂在当前游戏目录的启动器数据根下，换一份 .minecraft 就该是另一份工具；点开头的
/// `.wtfml` 不会被版本扫描当成实例。清不清由用户自己决定（重下一次而已）。
inline QString installerCacheDir() {
    return launcherCacheDir() + QStringLiteral("/installers");
}

/// 外部加载器安装器（Forge / NeoForge / OptiFine）的隔离工作区根目录：
/// `<当前游戏目录>/versions/.wtfml/cache/loader-work`。每次安装独立建一个 UUID 子目录。
inline QString loaderWorkRootDir() {
    return launcherCacheDir() + QStringLiteral("/loader-work");
}

/// 实例设置升级/换加载器/换版本时暂存目标核心的根目录：
/// `<当前游戏目录>/versions/.wtfml/cache/instance-upgrades/core-staging`。
inline QString upgradeCoreStagingRootDir() {
    return launcherCacheDir() + QStringLiteral("/instance-upgrades/core-staging");
}

/// 更新回滚点根目录：`<当前游戏目录>/versions/.wtfml/cache/update-rollback`。
inline QString updateRollbackDir() {
    return launcherCacheDir() + QStringLiteral("/update-rollback");
}

/// 纹饰预览资源缓存：`<当前游戏目录>/versions/.wtfml/cache/preview-resources`。
inline QString previewResourcesDir() {
    return launcherCacheDir() + QStringLiteral("/preview-resources");
}

/// 下载页那些资源的**图标**在本地留一份的目录：
/// `<当前游戏目录>/versions/.wtfml/cache/icons`。
///
/// NOTE: 挂在当前游戏目录的启动器数据根下，不挂 %APPDATA%：整份游戏目录拷走时缓存
/// 跟着走。设置页可清除这一目录；过期或损坏的条目由 ResourceStore 单独更新。
/// 下载内容的**内容寻址缓存**：`<cache>/objects/<sha1>`。下载前命中就直接落盘，
/// 装第二个实例时不重复下载；下载成功后写回（见 VersionManager 那一批的收尾）。
inline QString downloadObjectCacheDir() {
    return launcherCacheDir() + QStringLiteral("/objects");
}

/// `sha1` 小写 40 位时给出缓存文件路径；其它形式（空 / 不合法）回空串。
inline QString downloadObjectCachePath(const QString &sha1) {
    const QString key = sha1.trimmed().toLower();
    if (key.size() != 40) return QString();
    for (const QChar c : key) {
        if (!((c >= QLatin1Char('0') && c <= QLatin1Char('9')) ||
              (c >= QLatin1Char('a') && c <= QLatin1Char('f')))) {
            return QString();
        }
    }
    return downloadObjectCacheDir() + QLatin1Char('/') + key;
}

inline QString iconCacheDir() {
    return launcherCacheDir() + QStringLiteral("/icons");
}

/// 从下载页下回来的整合包（.mrpack）的落脚处：
/// `<当前游戏目录>/versions/.wtfml/cache/modpacks`。
///
/// 它只是个中转：下回来紧接着就走「导入整合包…」那条**同一条路**（解包、问实例名、下清单
/// 里那几百个文件）。留在这儿是为了"导入到一半用户反悔了"时不用重下那几十 MB。
inline QString modpackCacheDir() {
    return launcherCacheDir() + QStringLiteral("/modpacks");
}

/// 从下载页下回来的整合包**服务端包**（CurseForge 的 "Server Packs"，一个 .zip）的落脚处：
/// `<当前游戏目录>/versions/.wtfml/cache/server-packs`。
///
/// 和上面那份整合包缓存同一个道理：它只是个中转 —— 下回来紧接着就解压成
/// `<数据目录>/servers` 底下的一台服务端。留在这儿是为了“解压失败 / 想再装一台”时不用重下
/// 那几百 MB。
inline QString serverPackCacheDir() {
    return launcherCacheDir() + QStringLiteral("/server-packs");
}

/// 无界面资源安装的记录：
/// `<当前游戏目录>/versions/.wtfml/cache/resource-install-records/<记录 id>.json`。
///
/// 一条记录答两件事：这次装了哪个实例的哪些文件（路径、大小、SHA-1），以及这个安装
/// 由哪一次调用产生。无界面入口把 id 交给调用方，撤销时按 id 读回这份清单。
/// 跟着当前游戏目录走，换一份游戏目录就是另一本账。
inline QString resourceInstallRecordsDir() {
    return launcherCacheDir() + QStringLiteral("/resource-install-records");
}

/// 「服务器列表」那一页上一次测出来的样子（图标 / MOTD / 人数 / 延迟）：
/// `<当前游戏目录>/versions/.wtfml/cache/servers`，一台一个 json（见 ServerStatusCache）。
inline QString serverCacheDir() {
    return launcherCacheDir() + QStringLiteral("/servers");
}

/// 「配置文件」那一页**每存一次就留一份原来那份**的落脚处：
/// `<当前游戏目录>/versions/.wtfml/cache/config-backups/<实例id>/<时间戳>/<相对 config/ 的路径>`。
///
/// 为什么**不能**放在 `<实例>/config/.wtfml-backups/`：模组配置是按目录树认的，塞进去的
/// 备份会被当成活的配置再读一遍。放缓存根下、和 config/ 平级、游戏不认这个目录。
/// 清理只认我们自己生成的文件夹名（见 ConfigFileText::backupFoldersToRemove()），只删第 20 份往后。
inline QString configBackupDir() {
    return launcherCacheDir() + QStringLiteral("/config-backups");
}

/// 主题里那几张背景图存的地方：`<当前游戏目录>/versions/.wtfml/cache/theme`。
inline QString themeImageDir() {
    return launcherCacheDir() + QStringLiteral("/theme");
}

/// 给 Java 8 用的那套 ASCII 别名（每个实例一套，见 AsciiPathAlias）：
/// `<当前游戏目录>/versions/.wtfml/cache/ascii`。
///
/// 必须在当前游戏目录这一侧（和 versions/ 同卷）：别名里的 jar 是硬链接，跨卷建不出来。
/// 目录名（`ascii`）和里面每一套的名字（实例 id 的哈希）都必须是纯 ASCII。
inline QString asciiAliasRootDir() {
    return launcherCacheDir() + QStringLiteral("/ascii");
}

/// 资源包启用顺序保存前留的那一份：
/// `<当前游戏目录>/versions/.wtfml/cache/resource-pack-backups/<实例 id>/…`。
inline QString resourcePackBackupDir() {
    return launcherCacheDir() + QStringLiteral("/resource-pack-backups");
}

/// 存档写之前留的那一份：
/// `<当前游戏目录>/versions/.wtfml/cache/world-backups/<格子名>/<时间戳>/level.dat`。
///
/// 格子名在外面、按存档算代数；和配置备份分开两个目录，清理规则互不算串。
/// 格子名取自 `InstanceMaintenanceController.cpp` 的 `worldBackupSlot()`。
inline QString worldBackupDir() {
    return launcherCacheDir() + QStringLiteral("/world-backups");
}

/// 用户自己点出来的备份（存档 / 实例快照）落在哪儿：
/// `<当前游戏目录>/versions/.wtfml/cache/backups/{worlds,instances,files}`。
///
/// 这些是用户点出来、会自己要回去的东西；放在游戏目录的启动器数据根下，跟着游戏目录走，
/// 且不在实例目录里（不会把上一份备份打进下一份完整快照里）。
inline QString backupDir() {
    return launcherCacheDir() + QStringLiteral("/backups");
}

/// 「这个文件是哪个资源」那一趟反查（`InstanceIconLookup`）的结果留在本地：
/// `<当前游戏目录>/versions/.wtfml/cache/instance-icons`，一个实例一个 json。
inline QString instanceIconCacheDir() {
    return launcherCacheDir() + QStringLiteral("/instance-icons");
}

}  // namespace AppPaths
