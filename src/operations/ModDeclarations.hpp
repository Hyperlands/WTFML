/**
 * @file ModDeclarations.hpp
 * @brief 模组 JAR 里的**本地声明**：加载器、游戏/加载器/Java 版本范围、前置依赖、mod id。
 *
 * 从 `UpgradeAssessment.cpp` 抽出来（docs/dev/AGENT_AUTONOMY.md S5.4）：升级评估和智能体的
 * 兼容性分析读的是同一份声明，两份实现的下场是"升级说支持、体检说缺前置"。这里不碰界面、
 * 不读盘 —— 调用方把 JAR 里那几个条目的字节递进来，这一层只解析。
 *
 * 支持：`fabric.mod.json`、`quilt.mod.json`、`META-INF/mods.toml`、
 * `META-INF/neoforge.mods.toml`、`mcmod.info`。读不懂时给 `problem`，**不猜**。
 *
 * 限制：这是包声明，不是运行时保证；范围无法解析时按 `unknown` 处理。
 */

#pragma once

#include <QByteArray>
#include <QHash>
#include <QJsonValue>
#include <QList>
#include <QString>
#include <QStringList>

namespace ModDeclarations {

enum class Loader { Unknown, Fabric, Quilt, Forge, NeoForge };
enum class RuntimeSide { Any, Client, Server };

QString loaderKey(Loader loader);
Loader loaderFromKey(const QString &key);

/// 要读的 JAR 条目（唯一出处：升级评估和智能体工具都从这里取）。
QStringList metadataEntries();

/// 一条必需依赖（mod id + 声明的版本区间原文）。区间可能是空串（`*` 或没写）。
struct RequiredDependency {
    QString id;
    QString range;
};

/// 一条声明。`game` / `loaderRange` / `javaRange` / `breaks` 是声明里的**原样值**
/// （字符串、字符串数组或空），怎么比交给 `ModVersionDeclaration`。
struct Declaration {
    Loader loader = Loader::Unknown;
    QString entryName;    ///< 声明条目名（`META-INF/mods.toml` / `fabric.mod.json` / `mcmod.info`）
    QString basis;        ///< 来自哪个条目、哪个字段
    /// 版本区间按 Maven 语法判（`mods.toml` / `neoforge.mods.toml`）：裸版本号是「推荐版本」，
    /// 不限制版本。其余条目按 semver 习惯判。
    bool mavenRanges = false;
    QJsonValue game;
    QString loaderBasis;  ///< `loaderRange` 是从哪个字段读的（报告里写依据）
    QJsonValue loaderRange;
    QString javaBasis;
    QJsonValue javaRange;
    QJsonValue breaks;
    /// `breaks` 里的**全部**条目（id 小写 → 区间原文，空 = 没声明或只针对 Minecraft）。
    /// `breaks` 那一格只留 Minecraft 的范围；模组之间的冲突（`{"sodium":"<=0.9.3"}`）在这里，
    /// 依赖图要按已装模组逐条判，不该在声明解析这一层就丢掉。
    QHash<QString, QString> breaksById;
    /// Fabric 的 `provides`：这个模组还**声明提供**哪些 id（别名，不等于依赖）。
    QStringList providedIds;
    /// Fabric 的 `jars[].file`：声明的嵌套 JAR 条目名（`META-INF/jars/x.jar` 这种）。
    /// 按声明读，不扫整个包 —— 官方规范里嵌套 JAR 的位置由这个字段决定。
    QStringList nestedJarEntries;
    /// 这一条声明里的必需模组依赖与版本区间（不含游戏/加载器/Java）。
    QList<RequiredDependency> requiredDependencies;
    /// 运行环境声明（Fabric/Quilt 的 environment 或 Forge 顶层 clientSideOnly）。
    QString environment;
    QString problem;      ///< 非空 = 这条声明不可用
};

/// 嵌套 JAR（Jar-in-Jar）的元数据摘要：除了提供 id 之外，也保留版本、游戏范围、前置与冲突。
struct EmbeddedMod {
    QString id;
    QString version;
    QJsonValue game;
    QList<RequiredDependency> requiredDependencies;
    QHash<QString, QString> breaks;
};

struct Mod {
    QString fileName;
    QString modId;              ///< 第一个读到的 mod id（空 = 不知道）
    QString name;               ///< 显示名（空 = 用文件名）
    QString version;            ///< 本地版本（空 = 不知道）
    QList<Declaration> declarations;
    QStringList requiredModIds; ///< required 的模组前置（已去掉游戏/加载器/java）
    /// 与 `requiredModIds` 同源，带声明里的版本区间；求解器用它检查已装模组约束。
    QList<RequiredDependency> requiredDependencies;
    QStringList requiredLoaderIds;
    /// 这个文件**提供**哪些 mod id：自己的 id + 声明里的 `provides` + 嵌套 JAR 里的 id。
    /// 依赖判定按这一份算 —— 只看顶层 id 会把 fabric-api 那些模块判成"缺前置"。
    QStringList providedIds;
    /// 每个提供的 id（小写）对应的版本号（用于模组间依赖版本范围核对）。
    QHash<QString, QString> providedVersions;
    /// 嵌套 JAR 里认出来的 id（`providedIds` 已包含，单独留一份给依赖图标注 `nested`）。
    QStringList embeddedIds;
    /// 嵌套 JAR 的声明明细（游戏版本范围、前置依赖与 breaks），供兼容分析与依赖图建边。
    QList<EmbeddedMod> embeddedMods;
    /// 运行环境声明（`client` / `server` / `*`；未声明为空）。
    QString environment;
    /// Forge/NeoForge `META-INF/jarjar/metadata.json` 声明的嵌套 JAR 条目路径。
    QStringList nestedJarEntries;
    /// `META-INF/MANIFEST.MF` 的 `FMLModType`（如 `LANGPROVIDER`、`LIBRARY`、`GAMELIBRARY`）。
    QString fmlModType;
    QString problem;            ///< 读不到/读不懂声明

    bool hasUsableDeclaration() const;
};

/// 解析一个 JAR 的声明。
/// @param entryProblems `ZipUtil::readMetadataBatch()` 回读不动的条目（条目名 → 原因）。
void parse(const QString &fileName, const QHash<QString, QByteArray> &entries,
           const QHash<QString, QString> &entryProblems, Mod *mod, RuntimeSide side = RuntimeSide::Any);

/// 这份声明里点名的嵌套 JAR 条目（去重，按声明顺序）。
QStringList nestedJarEntries(const Mod &mod);

/**
 * @brief 读**声明的**嵌套 JAR，把它们自带的 id / provides 并进 @p mod->providedIds。
 *
 * 只按 `fabric.mod.json` 的 `jars[].file` 走，不扫整个包 —— 规范里位置由这个字段决定。
 * 有界：最多 @p maxJars 个文件、@p maxDepth 层递归、累计 @p maxBytes 字节；读不出来就跳过
 * （调用方按"认不出"处理，**不能**据此报缺前置）。
 * @param stagingDir 解包用的临时目录（调用方建/清）。
 */
void collectEmbeddedIds(Mod *mod, const QString &archivePath, int maxDepth, int maxJars,
                        qint64 maxBytes, const QString &stagingDir);

/// 解析单个声明条目（嵌套 JAR 与旧版注解那两条路也用它）。
/// @param requiredModIds 可选：这一条声明里的 required 前置。
bool parseEntry(const QString &entryName, const QByteArray &bytes, Declaration *declaration,
                QStringList *requiredModIds = nullptr, QStringList *requiredLoaderIds = nullptr,
                RuntimeSide side = RuntimeSide::Any);

}  // namespace ModDeclarations
