/**
 * @file AgentModGraph.hpp
 * @brief 模组依赖图：节点是"谁提供什么"，边带**语义**（depends / breaks / provides / nested）。
 *
 * 【为什么单独一层】
 *
 * `mods.analyzeCompatibility` 回的是"有没有问题"的结论，几十 KB 的边表塞进去会把每次
 * 兼容分析的上下文都撑大、还会打掉提示词缓存。所以图单独算、按需取：分析结果里只留
 * `graphRef` + `graphHash`，要细节再调 `mods.dependencyGraph`（可指定 mod 与深度取子图）。
 *
 * 【指纹】
 *
 * `graphHash` 绑定**这份模组清单**（文件名 + 大小 + 启用状态），清单变了图就作废：
 * 拿旧图制定修复方案会把"已经改过的盘面"当成现状。`graphRef` = `graph-<hash 前 12 位>`。
 *
 * 【边只陈述声明，不猜】
 *
 * `depends` / `breaks` 的 `versionRange` 是声明里的原文；`satisfied` 是本地判定的三态
 * （yes / no / unknown）。`unknown` 不等于"不满足"，报告里要分开说。
 *
 * 模组间 `depends` 边的 `satisfied` 判三件事：盘上有没有这个 id、有没有启用、版本区间是否满足；
 * `source` 写的是声明条目加点名的前置（`<条目> / dependency <id>`）。区间按声明条目的语法判：
 * `mods.toml` 走 Maven（裸版本号是「推荐版本」，不限制版本），其余走 semver 习惯。
 *
 * `breaks` 边与 `depends` 同一极性：`satisfied=no` 表示声明的冲突真的成立（目标在盘上、启用且
 * 版本落在区间内；Minecraft 那一格比实例版本），`yes` = 不成立（目标没装、全停用或版本不在区间
 * 内），`unknown` = 判不了（目标版本读不到或区间比不出来）。
 */

#pragma once

#include "AgentModCompat.hpp"

#include <QJsonArray>
#include <QJsonObject>
#include <QString>
#include <QStringList>

namespace AgentModGraph {

struct Node {
    QString id;              ///< mod id（小写）
    QString fileName;        ///< 哪个文件提供的（多个用第一份）
    QString version;
    bool enabled = true;
    QStringList provides;    ///< 这个文件声明的别名（不含自己）
    QStringList nested;      ///< 嵌套 JAR 里认出来的 id
};

struct Edge {
    QString from;            ///< 依赖方 mod id；空 = "缺这个前置"（没有 from 时用 to 表示缺口）
    QString to;              ///< 被依赖 / 被破坏的那个 id
    QString relation;        ///< depends / breaks / provides / nested
    QString versionRange;    ///< 声明原文（`[26.2,)` / `*` / 空）
    QString satisfied;       ///< yes / no / unknown（provides 与 nested 恒为 yes）
    QString source;          ///< 判据来源（`fabric.mod.json` / `META-INF/mods.toml / dependency x` …）
};

struct Graph {
    QJsonObject json() const;
    /// 以 @p roots 为起点、向内/向外各走 @p depth 层的子图（roots 空 = 全图）。
    QJsonObject subgraph(const QStringList &roots, int depth) const;

    QString hash;            ///< 模组清单指纹（决定 graphRef）
    QList<Node> nodes;
    QList<Edge> edges;
    QStringList missing;     ///< 声明了依赖但盘上没有的 id（去重）
};

/// 建图。只读声明，不碰网络。
Graph build(const QList<AgentModCompat::InstalledFile> &files,
            const AgentModCompat::Target &target);

/// 清单指纹：文件名 + 大小 + 启用状态（排序后哈希），与 `AgentModCompat` 的扫描结果同源。
QString fingerprint(const QList<AgentModCompat::InstalledFile> &files);

/// `graph-<hash 前 12>`
QString refFor(const QString &hash);

}  // namespace AgentModGraph
