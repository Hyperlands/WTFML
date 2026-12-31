/**
 * @file BridgeMod.hpp
 * @brief 游戏内提问（#204）的 WTFML Bridge 模组：清单的解析与存取、jar 在盘上的位置、启动参数的拼接。
 *
 * 约定（任务书 `模组独立仓库与上架.md` 的「发布件」「启动器（步 148）」与「改名 WTFML Bridge」）：
 * - 模组源码与发版在 https://github.com/Hyperlands/WTFML-Bridge ，启动器里**不含** jar。
 * - 清单 `index.json` 在 Release 的 `latest/download/` 下：`protocol` 必须是 1，键是
 *   `<加载器>-<Minecraft 版本>`，值里的 `name` / `sha256` / `size` 三样都要合格，不合格的
 *   整份不用。通过才写到 `<本地数据根>/bridge-mod/index.json`。
 * - jar 地址跟清单的版本走（`releases/download/v<version>/<name>`，不用 latest，避免两次请求
 *   之间换了版本），下载后大小与 SHA-256 都对上才落盘。
 * - 落点沿用 Maven 目录 `<根>/wtfml/<制品>/<哈希前 8 位>/<制品>-<哈希>.jar`，`<制品>` 是
 *   不带模组版本的 `wtfml-bridge-<加载器>-<Minecraft 版本>`。
 * - 参数：Fabric 加 JVM 参数 `-Dfabric.addMods=<jar>`、Quilt 加 `-Dloader.addMods=<jar>`
 *   （排在主类之前，同名参数并成一条用 `;` 分隔）；Forge 1.20.1、NeoForge 1.21.1 在末尾加
 *   游戏参数 `--fml.mavenRoots <根> --fml.mods wtfml:<制品>:<哈希>`（同名参数用逗号并进去）。
 * - 路径按 authlib-injector 那条 `-javaagent:` 的现有做法：native 分隔符、整条一个参数，
 *   走进程参数的 Unicode 通道，带空格或中文都不加引号。
 *
 * 除了 `loadManifest()` / `saveManifest()` 与那几个查盘、写盘的函数，其余都是纯函数，
 * 验证工程能直接喂参数表。联网在 `BridgeModFetcher.hpp`。
 *
 * NOTE: 这一层 `problem` 里的句子是**给日志看的细节**（英文、不翻译）；要给用户看的原因只有
 * `BridgeModFetcher` 里那五句短的。
 */

#pragma once

#include <QByteArray>
#include <QHash>
#include <QString>
#include <QStringList>

namespace BridgeMod {

/// 清单认的协议号。要做不兼容的改动先换它，旧启动器会整份不用新清单。
inline constexpr int kProtocol = 1;
/// 单个 jar 的大小上限：清单里 `size` 超出 1 字节到 1 MiB 之外算不合格。
inline constexpr qint64 kMaxJarBytes = 1024 * 1024;

/// 清单里一个文件。`name` 是 Release 上的文件名，带模组版本。
struct File {
    QString name;
    QString sha256;  ///< 64 位十六进制（小写化后比对）
    qint64 size = 0;

    /// 这一条能不能用：文件名、哈希、大小三样都要合格（理由见 parseManifest()）。
    bool isValid() const;
};

/// 一份清单。`files` 的键是 `<加载器>-<Minecraft 版本>`。
struct Manifest {
    int protocol = 0;
    QString version;  ///< 模组版本，jar 地址里的 `v<version>` 就是它
    QHash<QString, File> files;

    bool isValid() const { return protocol == kProtocol && !version.isEmpty() && !files.isEmpty(); }
    /// 这个加载器与 Minecraft 版本对应的那一份；清单里没有就回空值（`isValid()` 为假）。
    File fileFor(const QString &key) const { return files.value(key); }
};

/// 实例的加载器键（`VersionManager::instanceLoaderInfo()` 给的 `fabric-loader` /
/// `quilt-loader` / `forge` / `neoforge`）对应的档位：`fabric` / `forge` / `neoforge`
/// （Quilt 用 Fabric 的 jar）；其他（含纯原版、OptiFine）回空串。
QString jarLoader(const QString &loaderKey);

/// 清单里的键：`<加载器>-<Minecraft 版本>`。不支持的加载器、空版本或版本不像一个路径段
/// （带 `/`、`\`、`..`）时回空串。
QString manifestKey(const QString &loaderKey, const QString &minecraftVersion);

/// Maven 制品名：`wtfml-bridge-<加载器>-<Minecraft 版本>`（不带模组版本与扩展名）。
/// 条件与 @ref manifestKey 相同，取不到就回空串。
QString artifactName(const QString &loaderKey, const QString &minecraftVersion);

/// 解析清单（纯函数）。不合格的整份不用：回空 `Manifest` 并把原因写进 @p problem。
///
/// 判据：是 JSON 对象；`protocol` 是 1；`version` 是一个路径段（它要拼进 jar 地址）；`files`
/// 非空；每个键是 `<加载器>-<Minecraft 版本>`，`name` 匹配
/// `wtfml-bridge-<键>-<模组版本>.jar` 且不带路径，`sha256` 是 64 位十六进制，`size` 在
/// 1 字节到 `kMaxJarBytes` 之间。多出来的字段一律忽略（新模组可以往后加）。
Manifest parseManifest(const QByteArray &payload, QString *problem = nullptr);

/// 清单地址：`<Release 根>/latest/download/index.json`。
QString manifestUrl();
/// 某个 jar 的地址：`<Release 根>/download/v<模组版本>/<name>`（跟清单的版本走，不用 latest）。
QString jarUrl(const QString &modVersion, const QString &fileName);
/// 只给验证工程用：把 Release 根（`https://github.com/Hyperlands/WTFML-Bridge/releases`）
/// 换成一台本机假服务器，免得测试连外网。传空串还原成 GitHub。
void setReleaseBaseOverride(const QString &base);

/// 模组数据根：`<本地数据根>/bridge-mod`（清单与 Maven 目录都在它下面）。
QString mavenRoot();
/// 盘上那份清单的路径：`<模组数据根>/index.json`。
QString manifestPath();
/// 读盘上那份清单。没有、读不动、不合格都回空 `Manifest`，原因写进 @p problem。
Manifest loadManifest(QString *problem = nullptr);
/// 清单通过校验才写到 @ref manifestPath（`QSaveFile`）。不通过一个字都不写。
bool saveManifest(const QByteArray &payload, QString *problem = nullptr);

/// 实例的 `mods` 目录里有没有启用的 `wtfml-bridge-*.jar`（禁用形态是 `.jar.disabled`，
/// 不算）。自己装了一份就不再附带，端口与令牌照传。
bool installedInMods(const QString &modsDir);

/// 清单里这一份已经在盘上（大小与 SHA-256 都对上）时给出落点（native 分隔符），否则空串。
QString installedJar(const QString &artifact, const File &file);

/// Maven 目录里同一个制品最近写入的那一份 jar（下不动时拿它兜底），没有就回空串。
/// 每个候选必须同时匹配制品名和当前用户缓存的完整 SHA-256 校验记录。
QString latestJar(const QString &artifact);

/// 把已经校验过的 @p bytes 落到 `<根>/wtfml/<制品>/<哈希前 8 位>/<制品>-<哈希>.jar`。
/// 已存在、大小一致**且内容哈希相同**才不重写（加载器可能正读着那一份）；大小一样而内容
/// 变了的重写 —— 只比大小会让一份写坏的 jar 每次都"已在盘上"。
/// @return 落点绝对路径（native 分隔符）；失败回空串并把原因写进 @p problem。
QString placeJar(const QString &artifact, const QByteArray &bytes, const QString &sha256,
                 QString *problem = nullptr);

/// 把这一趟的模组接到启动参数上（纯函数）：@p arguments 是 `launchArguments()` 的结果，
/// @p jarPath 是 @ref installedJar / @ref placeJar / @ref latestJar 给的落点（名字与版本从
/// Maven 目录上读）。不认识的加载器原样返回。
QStringList applyArguments(const QStringList &arguments, const QString &loaderKey,
                           const QString &jarPath);

}  // namespace BridgeMod
