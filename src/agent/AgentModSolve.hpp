/**
 * @file AgentModSolve.hpp
 * @brief 兼容版本集求解：算出一组**满足全部已声明约束**的版本，而不是让模型逐个试。
 *
 * 【为什么不在提示词里做】
 *
 * 现在的出路是"逐个 `mods.listVersions` 查，再由模型人工判断"。这件事有两个问题：
 * 判断依据是模型对版本号语义的直觉（不可复算），而搜索空间是"每个模组各一版"的笛卡尔积，
 * 查到第五个模组时前面的结论已经在脑子里变形了。所以把它下成确定性的回溯搜索：
 * 每一条约束都能在结果里被复算，模型只负责挑方案、执行与验证。
 *
 * 【输入】
 *
 * - 盘上现有的模组（id、版本、启用状态、provides、嵌套 id）；
 * - 每个候选版本（`projectId` / `versionId` / 版本号 / 支持的 MC 与加载器 / 必需的前置 / 声明区间）；
 * - 目标：要达到的 Minecraft 版本与加载器、必须启用的模组、用户要求保留的模组。
 *
 * 【目标函数】
 *
 * `代价 = 100 × 禁用数 + 10 × 版本变更数 + 安装数`。也就是"少禁用 > 少改 > 不升游戏版本"：
 * 升 Minecraft 不是求解器能决定的（那是 `upgrade` 技能的事），这里只在候选里筛掉不支持
 * 目标版本的版本。同等代价下取搜索顺序里先到的那一个，保证同一输入同一输出。
 *
 * 【搜索边界】
 *
 * 变量是"需要挑版本的组件"（目标模组 + 有多个候选的已装模组）。逐变量按候选顺序试，
 * 每步做前向检查（与该组件相连的 depends / breaks 是否已经不可能满足），失败就回溯。
 * 节点数与耗时都有硬上限；超限时返回 `exhausted=true` 并给出当前最接近的方案，
 * **不谎报有解**。
 *
 * 【它不做什么】
 *
 * 不读盘、不联网、不下载、不做版本号之外的任何推断。没有声明的依赖不猜；`unknown` 范围
 * 不当作不兼容。
 */

#pragma once

#include "AgentModCompat.hpp"

#include "../operations/ModVersionDeclaration.hpp"

#include <QJsonArray>
#include <QJsonObject>
#include <QList>
#include <QString>
#include <QStringList>

namespace AgentModSolve {

/// 一条必需依赖（被依赖的 id + 声明的版本区间）。
struct Constraint {
    QString id;
    QString range;
    /// 区间语法：`mods.toml` 走 Maven（裸版本号不限制版本），Fabric/Quilt 走 Fabric，其余走 Semver。
    ModVersionDeclaration::Syntax syntax = ModVersionDeclaration::Syntax::Semver;
};

/// 盘上现在已经有的一个模组。
struct Installed {
    QString modId;
    QString projectId;      ///< 平台项目号（知道时填，用来跨源识别）
    QString fileName;
    QString version;        ///< 声明里的版本号；空 = 不知道
    bool enabled = true;
    QStringList provides;   ///< 自己声明的别名 + 嵌套 id（不含自己）
    /// `provides` 里每个 id（小写）的版本号；没有的 id 视为「版本不知道」。
    QHash<QString, QString> providedVersions;
    QList<Constraint> depends;  ///< 这个文件声明的必需前置与区间
};

/// 一个可选的版本（来自 `mods.listVersions`）。
struct Candidate {
    QString projectId;      ///< Modrinth 项目号（用于 installFix）
    QString modId;          ///< 这个版本提供的 mod id；空 = 只能按 projectId 认
    QString versionId;
    QString versionNumber;
    QStringList gameVersions;   ///< 声明支持的游戏版本（`26.2` / `1.21.x`）
    QStringList loaders;
    QStringList depends;        ///< 必需前置的 mod id / projectId
    QStringList breaks;         ///< 明确声明与之冲突的 id
    QStringList provides;       ///< 这个版本提供的别名
    QString source;             ///< 候选来自哪个平台（modrinth / curseforge）
    bool stable = true;
};

/// 一个"需要挑版本"的组件。
struct Component {
    QString key;            ///< 内部键：优先 modId，没有就 projectId
    QString projectId;
    QStringList candidates; ///< 候选下标（指向 `Request::candidates`），已经排好序
};

struct Request {
    QString gameVersion;
    QString loader;
    QString loaderVersion;
    QList<Installed> installed;
    QList<Candidate> candidates;
    /// 必须处于启用状态的 mod id（目标模组 / 用户要求）。
    QStringList mustEnable;
    /// 允许禁用但会记代价的 mod id；不在这个表里的已装模组**不能**被禁用。
    QStringList mayDisable;
    /// 允许被版本替换的 mod id；空 = 所有已装模组都允许（需要候选）。
    QStringList mayReplace;
    /// 为 true 时，已装模组之间**原本就不满足**且候选里补不上的约束不参与判定：
    /// 它们进 `Solution::ignoredConstraints` 如实列出，不让一条与本次目标无关的旧声明把整次求解顶成无解。
    /// 原本满足的约束仍然逐条核对——方案不能把已经成立的声明改坏。
    bool ignoreInstalledViolations = false;
    int maxNodes = 20000;
};

enum class ChangeKind { Keep, Enable, Disable, Upgrade, Downgrade, Install, Replace };

QString changeKindKey(ChangeKind kind);

struct Change {
    ChangeKind kind = ChangeKind::Keep;
    QString modId;
    QString projectId;
    QString fromVersion;    ///< 空 = 原来没有
    QString toVersion;
    QString versionId;      ///< 要装的那个
    QString source;         ///< 这个候选来自哪个平台
    QString reason;

    QJsonObject toJson() const;
};

struct Violation {
    QString constraint;     ///< depends / breaks / gameVersion / loader / notFound
    QString from;           ///< 发起方 mod id
    QString to;             ///< 被约束的 id
    QString detail;

    QJsonObject toJson() const;
};

struct Solution {
    bool solved = false;
    bool exhausted = false;     ///< 搜索被上限截断（结论是"没算完"，不是"无解"）
    int nodes = 0;
    QList<Change> changes;
    QStringList disabledMods;
    QList<Violation> unsatisfiedConstraints;
    /// `Request::ignoreInstalledViolations` 为 true 时被放过的已装约束（原样列出，不当作已修好）。
    QList<Violation> ignoredConstraints;
    QString explanation;
    /// 有方案也要验证：静态求解不等于游戏能起来。
    bool verificationRequired = true;
    /// 方案里每个模组的最终版本（modId → versionNumber），给报告复算用。
    QJsonObject selectedVersions;

    QJsonObject toJson() const;
};

/// 版本区间是否匹配（Fabric 扩展 semver：裸版本号是精确值，构建元数据不参与优先级，尾部 `-`
/// 是空预发布下界）。支持 `*`、精确、`>=`/`>`/`<=`/`<`、`[a,b]`/`(a,b]`、`a || b`、逗号与空格分隔、
/// `~x.y` / `^x.y`。读不懂时返回 `Unknown`（不当作不兼容）。
/// 与兼容性分析、依赖图共用 `ModVersionDeclaration::matches`：Maven 与 Semver 区间由
/// `Constraint::syntax` 指定，不再另写一份比较器。
QString rangeMatches(const QString &range, const QString &version);

/// 候选是否支持这个游戏版本与加载器（声明为空 = 不判）。
bool supportsGame(const Candidate &candidate, const QString &gameVersion);
bool supportsLoader(const Candidate &candidate, const QString &loader);

/// 求解。
Solution solve(const Request &request);

}  // namespace AgentModSolve
