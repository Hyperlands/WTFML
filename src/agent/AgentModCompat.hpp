/**
 * @file AgentModCompat.hpp
 * @brief 模组兼容性分析（docs/dev/AGENT_AUTONOMY.md S5.4）：本地声明 + 已装依赖图，可选平台结果。
 *
 * 纯函数：不读盘、不联网。调用方把每个 JAR 的声明、大小、SHA-1 和实例的游戏版本/加载器递进来，
 * 这里只按声明判 `loader_mismatch` / `incompatible_version` / `missing_dependency` /
 * `duplicate_mod` / `corrupt_file` / `unknown`，并说明判据来自哪一条声明。
 *
 * 责任边界：声明是包作者的声明，不是运行时保证；范围读不懂时记 `unknown`，不当成"不兼容"。
 */

#pragma once

#include "../operations/ModDeclarations.hpp"

#include <QHash>
#include <QJsonValue>
#include <QList>
#include <QString>
#include <QStringList>

namespace AgentModCompat {

struct InstalledFile {
    QString fileName;   ///< `mods/` 下的文件名（含 `.jar.disabled`）
    bool enabled = true;
    qint64 bytes = 0;
    QString sha1;               ///< 小写；空 = 没算出来
    QString path;               ///< 本机路径，只在本地用
    ModDeclarations::Mod declaration;
    QString readProblem;        ///< 读不到条目表 / zip 坏了 / 文件为空
};

struct Target {
    QString gameVersion;
    QString loader;         ///< fabric / forge / neoforge / quilt；空 = 实例没有加载器
    QString loaderVersion;
    int javaMajor = 0;      ///< 0 = 不知道
};

struct PlatformEntry {
    QString sha1;
    QString projectId;
    QString versionId;
    QString versionNumber;
    QStringList gameVersions;
    QStringList loaders;
    QStringList requiredProjectIds;
    /// `requiredProjectIds` 里那些项目**可能对应的 mod id**（项目 slug 与标题归一化后的小写串）。
    /// 平台只给项目号，已装清单按 mod id 登记；没有这一格就永远判不出"嵌套 JAR 已经提供了它"。
    /// 取不到（平台没回 / 查询失败）时这一格空 —— 那时照旧按"不在已装清单里"报。
    QHash<QString, QStringList> requiredProjectIdentities;
    QString problem;        ///< 平台没认出这个文件
};

/// 一个平台项目的身份（`mods.projectInfo` 与依赖判定共用）。
struct ProjectInfo {
    QString projectId;
    QString title;
    QString slug;
    QString description;
    QStringList loaders;
    QStringList gameVersions;
    QString clientSide;     ///< required / optional / unsupported / unknown（空 = 平台未给）
    QString serverSide;
    QString body;           ///< 平台项目正文 Markdown（只有 includeBody=true 时返回给模型）
    QString source;         ///< modrinth / curseforge
    QString problem;        ///< 取不到时的一句人话；空 = 取到了
};

struct Issue {
    QString type;       ///< missing_dependency / incompatible_version / loader_mismatch / duplicate_mod / corrupt_file / unknown
    QString severity;   ///< problem / warning / info
    QString modId;
    QString fileName;
    QString detail;
    QStringList evidence;   ///< 判据字段（给人看，不含路径）
};

struct Analysis {
    QList<Issue> issues;
    int scanned = 0;
    int unknownCount = 0;
    bool truncated = false;
    QStringList notes;
};

/// 本地分析（只用盘上的声明）。
Analysis analyzeLocal(const QList<InstalledFile> &files, const Target &target);

/// 合并平台结果。@p platformComplete 为 false（平台查询失败/被拒绝）时**不**逐文件报
/// "平台没有记录" —— 那会把"没问成"说成"平台不认识"。
///
/// 平台要求的必需前置按项目号对已装清单；项目号对不上时再拿 `requiredProjectIdentities`
/// 里那个项目可能对应的 mod id 对一遍**已启用文件提供的 id**（自己的 + `provides` +
/// 嵌套 JAR），对得上就算已满足 —— 嵌套在别的模组里的前置（modmenu 里的 placeholder-api）
/// 否则会被报成"缺前置"。
void applyPlatform(Analysis *analysis, const QList<InstalledFile> &files,
                   const QList<PlatformEntry> &platform, const Target &target,
                   bool platformComplete);

/// 一个项目号可能对应的 mod id（slug 与标题归一化后的小写串，去重）。
/// @p slug 网址里那一段；@p title 项目名。两者都空时回空表。
QStringList projectIdentityCandidates(const QString &slug, const QString &title);

/// 声明范围与目标值的比较（`Yes` / `No` / `Unknown`）。公开出来给工具复用。
QString matchText(const ModDeclarations::Declaration &declaration, const QJsonValue &rule,
                  const QString &target);

/// 文件里能用于依赖图的 mod id（空 = 读不到）。
QString modIdOf(const InstalledFile &file);

/// 这个文件按当前加载器该检查哪些必需前置（带声明区间）。
/// 依赖图、兼容性分析与求解器共用这一份选法，三处不会各选各的。
/// @param chosen 当前加载器命中的声明；没有时（读不出 / 加载器不匹配）传 `nullptr`。
QList<ModDeclarations::RequiredDependency> requiredDependenciesOf(
    const InstalledFile &file, const ModDeclarations::Declaration *chosen);

QStringList issueTypes();

}  // namespace AgentModCompat
