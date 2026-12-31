/**
 * @file AgentModGraph.cpp
 * @brief 依赖图的构建与子图查询（见 .hpp）。
 */

#include "AgentModGraph.hpp"

#include "../operations/ModVersionDeclaration.hpp"

#include <QCryptographicHash>
#include <QJsonDocument>
#include <QSet>

namespace {

/// 一条 `depends` 的约束原文（字符串 / 数组 → 第一条）。
QString rangeText(const QJsonValue &value) {
    if (value.isString()) return value.toString().trimmed();
    if (value.isArray() && !value.toArray().isEmpty()) {
        return value.toArray().at(0).toString().trimmed();
    }
    return QString();
}

QString judge(const QJsonValue &rule, const QString &target,
              ModVersionDeclaration::Syntax syntax = ModVersionDeclaration::Syntax::Semver) {
    if (rule.isUndefined() || rule.isNull()) return QString();
    const ModVersionDeclaration::Match match =
        ModVersionDeclaration::matches(rule, target, syntax);
    switch (match) {
    case ModVersionDeclaration::Match::Yes: return QStringLiteral("yes");
    case ModVersionDeclaration::Match::No: return QStringLiteral("no");
    case ModVersionDeclaration::Match::Unknown: return QStringLiteral("unknown");
    }
    return QStringLiteral("unknown");
}

/// 一条模组间 `depends` 边的判据来源：声明条目 + 点名的前置 id。
/// （`basis` 里记的是游戏/加载器字段，直接拿来当依赖边的来源会说错。）
QString dependencySource(const ModDeclarations::Declaration &declaration, const QString &id) {
    const QString entry = declaration.entryName.isEmpty() ? declaration.basis
                                                          : declaration.entryName;
    return entry + QStringLiteral(" / dependency ") + id;
}

/// 谁提供这个 id：一份声明里的 mod id / `provides` / 嵌套 JAR 里的 id，带各自版本号。
struct Provider {
    QString fileName;
    bool enabled = false;
    QString version;
};

/// `breaks` 边的 `satisfied`，与 `depends` 同一极性：`no` = 声明的冲突真的成立（目标在盘上、
/// 启用、版本落在区间内），进 `unsatisfiedConstraints`；`yes` = 不成立（目标没装、全停用或
/// 版本不在区间内）；`unknown` = 判不了（目标版本读不到或区间比不出来）。
QString breaksVerdict(const QHash<QString, QList<Provider>> &providers, const QString &id,
                      const QString &range, ModVersionDeclaration::Syntax syntax) {
    const auto found = providers.constFind(id);
    if (found == providers.constEnd()) return QStringLiteral("yes");
    bool anyUnknown = false;
    for (const Provider &provider : *found) {
        if (!provider.enabled) continue;
        if (range.isEmpty() || range == QStringLiteral("*")) return QStringLiteral("no");
        if (provider.version.isEmpty()) {
            anyUnknown = true;
            continue;
        }
        const QString verdict = judge(QJsonValue(range), provider.version, syntax);
        if (verdict == QStringLiteral("yes")) return QStringLiteral("no");
        if (verdict == QStringLiteral("unknown")) anyUnknown = true;
    }
    return anyUnknown ? QStringLiteral("unknown") : QStringLiteral("yes");
}

/// `breaks.minecraft` 那一格同理：实例版本落在区间里就是冲突成立。
QString breaksGameVerdict(const QJsonValue &rule, const QString &gameVersion,
                          ModVersionDeclaration::Syntax syntax) {
    const QString verdict = judge(rule, gameVersion, syntax);
    if (verdict == QStringLiteral("yes")) return QStringLiteral("no");
    if (verdict == QStringLiteral("no")) return QStringLiteral("yes");
    return QStringLiteral("unknown");
}

}  // namespace

namespace AgentModGraph {

QString fingerprint(const QList<AgentModCompat::InstalledFile> &files) {
    QStringList lines;
    lines.reserve(files.size());
    for (const AgentModCompat::InstalledFile &file : files) {
        lines.append(QStringLiteral("%1|%2|%3")
                         .arg(file.fileName, QString::number(file.bytes),
                              file.enabled ? QStringLiteral("1") : QStringLiteral("0")));
    }
    lines.sort();
    return QString::fromLatin1(
        QCryptographicHash::hash(lines.join(QChar(10)).toUtf8(), QCryptographicHash::Sha256)
            .toHex());
}

QString refFor(const QString &hash) {
    return QStringLiteral("graph-") + hash.left(12);
}

QJsonObject Graph::json() const {
    QJsonArray nodeArray;
    for (const Node &node : nodes) {
        nodeArray.append(QJsonObject{{QStringLiteral("id"), node.id},
                                     {QStringLiteral("fileName"), node.fileName},
                                     {QStringLiteral("version"), node.version},
                                     {QStringLiteral("enabled"), node.enabled},
                                     {QStringLiteral("provides"),
                                      QJsonArray::fromStringList(node.provides)},
                                     {QStringLiteral("nested"),
                                      QJsonArray::fromStringList(node.nested)}});
    }
    QJsonArray edgeArray;
    for (const Edge &edge : edges) {
        QJsonObject object{{QStringLiteral("to"), edge.to},
                           {QStringLiteral("relation"), edge.relation}};
        if (!edge.from.isEmpty()) object.insert(QStringLiteral("from"), edge.from);
        if (!edge.versionRange.isEmpty()) {
            object.insert(QStringLiteral("versionRange"), edge.versionRange);
        }
        if (!edge.satisfied.isEmpty()) object.insert(QStringLiteral("satisfied"), edge.satisfied);
        if (!edge.source.isEmpty()) object.insert(QStringLiteral("source"), edge.source);
        edgeArray.append(object);
    }
    return QJsonObject{{QStringLiteral("graphRef"), refFor(hash)},
                       {QStringLiteral("graphHash"), hash},
                       {QStringLiteral("nodeCount"), nodes.size()},
                       {QStringLiteral("edgeCount"), edges.size()},
                       {QStringLiteral("missing"), QJsonArray::fromStringList(missing)},
                       {QStringLiteral("nodes"), nodeArray},
                       {QStringLiteral("edges"), edgeArray}};
}

QJsonObject Graph::subgraph(const QStringList &roots, int depth) const {
    if (roots.isEmpty()) return json();
    QSet<QString> keep;
    QStringList frontier;
    for (const QString &raw : roots) {
        const QString id = raw.trimmed().toLower();
        if (id.isEmpty()) continue;
        keep.insert(id);
        frontier.append(id);
    }
    // 双向各走 depth 层：既看"它要什么"，也看"谁要它"——修一个模组时这两种都相关。
    for (int step = 0; step < qBound(1, depth, 6); ++step) {
        QStringList next;
        for (const Edge &edge : edges) {
            const QString from = edge.from.toLower();
            const QString to = edge.to.toLower();
            if (keep.contains(from) && !keep.contains(to) && !to.isEmpty()) next.append(to);
            if (keep.contains(to) && !from.isEmpty() && !keep.contains(from)) next.append(from);
        }
        if (next.isEmpty()) break;
        for (const QString &id : std::as_const(next)) {
            keep.insert(id);
            frontier.append(id);
        }
    }
    Graph sliced = *this;
    sliced.nodes.clear();
    sliced.edges.clear();
    for (const Node &node : nodes) {
        if (keep.contains(node.id.toLower())) sliced.nodes.append(node);
    }
    for (const Edge &edge : edges) {
        const bool fromIn = edge.from.isEmpty() || keep.contains(edge.from.toLower());
        const bool toIn = keep.contains(edge.to.toLower());
        if (fromIn && toIn) sliced.edges.append(edge);
    }
    QJsonObject object = sliced.json();
    object.insert(QStringLiteral("subgraphRoots"), QJsonArray::fromStringList(roots));
    object.insert(QStringLiteral("subgraphDepth"), depth);
    return object;
}

Graph build(const QList<AgentModCompat::InstalledFile> &files,
            const AgentModCompat::Target &target) {
    Graph graph;
    graph.hash = fingerprint(files);

    // 谁提供什么 id（自己的 + provides + 嵌套）：依赖是否满足按这一张表判。
    // 版本号取 `providedVersions`（与兼容性分析同一份），用来判声明里的版本区间。
    QHash<QString, QList<Provider>> providers;
    for (const AgentModCompat::InstalledFile &file : files) {
        Node node;
        node.id = AgentModCompat::modIdOf(file).toLower();
        node.fileName = file.fileName;
        node.version = file.declaration.version;
        node.enabled = file.enabled;
        for (const ModDeclarations::Declaration &declaration : file.declaration.declarations) {
            for (const QString &id : declaration.providedIds) {
                if (!node.provides.contains(id)) node.provides.append(id);
            }
        }
        for (const QString &id : file.declaration.embeddedIds) {
            if (!node.nested.contains(id)) node.nested.append(id);
        }
        if (!node.id.isEmpty()) graph.nodes.append(node);

        QStringList ids = file.declaration.providedIds;
        if (!node.id.isEmpty() && !ids.contains(node.id)) ids.append(node.id);
        for (const QString &raw : std::as_const(ids)) {
            const QString id = raw.toLower().trimmed();
            if (id.isEmpty()) continue;
            QString version = file.declaration.providedVersions.value(id);
            if (version.isEmpty() && id == node.id) version = file.declaration.version;
            providers[id].append({file.fileName, file.enabled, version.trimmed()});
        }
        // provides / nested 各记一条边：它们是"别名"，不是依赖。
        for (const QString &raw : std::as_const(node.provides)) {
            graph.edges.append(Edge{node.id, raw.toLower(), QStringLiteral("provides"),
                                    QString(), QStringLiteral("yes"), QStringLiteral("declaration")});
        }
        for (const QString &raw : std::as_const(node.nested)) {
            graph.edges.append(Edge{node.id, raw.toLower(), QStringLiteral("nested"), QString(),
                                    QStringLiteral("yes"), QStringLiteral("nested-jar")});
        }
    }

    // depends / breaks：只陈述声明，比较结果放 satisfied。
    for (const AgentModCompat::InstalledFile &file : std::as_const(files)) {
        const QString from = AgentModCompat::modIdOf(file).toLower();
        const ModDeclarations::Declaration *chosen = nullptr;
        for (const ModDeclarations::Declaration &declaration : file.declaration.declarations) {
            if (chosen == nullptr && declaration.problem.isEmpty()) chosen = &declaration;
            if (!target.loader.isEmpty() &&
                ModDeclarations::loaderKey(declaration.loader) == target.loader) {
                chosen = &declaration;
                break;
            }
        }
        if (chosen != nullptr) {
            const QString source = chosen->basis;
            const ModVersionDeclaration::Syntax syntax = ModVersionDeclaration::declarationSyntax(
                chosen->mavenRanges,
                chosen->loader == ModDeclarations::Loader::Fabric ||
                    chosen->loader == ModDeclarations::Loader::Quilt);
            // 模组间依赖：边带声明原文的区间与本地判定（存在 + 启用 + 版本区间）。
            const QList<ModDeclarations::RequiredDependency> dependencies =
                AgentModCompat::requiredDependenciesOf(file, chosen);
            for (const ModDeclarations::RequiredDependency &dependency : dependencies) {
                const QString id = dependency.id.toLower().trimmed();
                if (id.isEmpty()) continue;
                const QString range = dependency.range.trimmed();
                const auto found = providers.constFind(id);
                const bool present = found != providers.constEnd();
                if (!present && !graph.missing.contains(id)) graph.missing.append(id);
                QString satisfied = QStringLiteral("no");
                if (present) {
                    bool anyYes = false;
                    bool anyUnknown = false;
                    for (const Provider &provider : *found) {
                        if (!provider.enabled) continue;
                        if (range.isEmpty() || range == QStringLiteral("*")) {
                            anyYes = true;
                            break;
                        }
                        if (provider.version.isEmpty()) {
                            anyUnknown = true;   // 版本不知道：不冒充不满足
                            continue;
                        }
                        const QString verdict = judge(QJsonValue(range), provider.version, syntax);
                        if (verdict == QStringLiteral("yes")) {
                            anyYes = true;
                            break;
                        }
                        if (verdict == QStringLiteral("unknown")) anyUnknown = true;
                    }
                    satisfied = anyYes ? QStringLiteral("yes")
                                       : (anyUnknown ? QStringLiteral("unknown")
                                                     : QStringLiteral("no"));
                }
                graph.edges.append(Edge{from, id, QStringLiteral("depends"), range, satisfied,
                                        dependencySource(*chosen, id)});
            }
            // breaks：声明里写"我破坏谁"。`chosen->breaks` 是 Minecraft 那一格，`breaksById` 是
            // 模组之间的冲突 —— 两条都按目标判：Minecraft 比实例版本，模组比盘上已启用的那几份。
            // （以前这里判 `breaks.isObject()`，而声明解析出来的 `breaks` 永远不是对象，那条分支
            // 是死代码；落到 else 又只插一条 `to` 为空的边，随后被 `subgraph()` 静默过滤。）
            if (chosen->breaks.isString() || chosen->breaks.isArray()) {
                graph.edges.append(Edge{from, QStringLiteral("minecraft"), QStringLiteral("breaks"),
                                        rangeText(chosen->breaks),
                                        breaksGameVerdict(chosen->breaks, target.gameVersion, syntax),
                                        source});
            }
            for (auto it = chosen->breaksById.constBegin(); it != chosen->breaksById.constEnd(); ++it) {
                const QString id = it.key().toLower().trimmed();
                if (id.isEmpty()) continue;
                graph.edges.append(Edge{from, id, QStringLiteral("breaks"), it.value().trimmed(),
                                        breaksVerdict(providers, id, it.value().trimmed(), syntax),
                                        source});
            }
            // 游戏版本 / 加载器本身也进图：它们是最常见的"约束在哪一层"的答案。
            const QString gameRange = rangeText(chosen->game);
            if (!gameRange.isEmpty()) {
                graph.edges.append(Edge{from, QStringLiteral("minecraft"), QStringLiteral("depends"),
                                        gameRange,
                                        judge(chosen->game, target.gameVersion, syntax), source});
            }
            const QString loaderRange = rangeText(chosen->loaderRange);
            if (!loaderRange.isEmpty() && !target.loader.isEmpty()) {
                graph.edges.append(Edge{from, target.loader, QStringLiteral("depends"), loaderRange,
                                        judge(chosen->loaderRange, target.loaderVersion, syntax),
                                        source});
            }
        }
        // 嵌套 JAR（如包装器内层模组）的 depends / breaks / minecraft 边。
        for (const ModDeclarations::EmbeddedMod &embedded : std::as_const(file.declaration.embeddedMods)) {
            const QString embeddedFrom = embedded.id.trimmed().toLower();
            if (embeddedFrom.isEmpty()) continue;
            const auto embeddedSyntax = ModVersionDeclaration::Syntax::Fabric;
            for (const ModDeclarations::RequiredDependency &dependency :
                 embedded.requiredDependencies) {
                const QString id = dependency.id.toLower().trimmed();
                if (id.isEmpty()) continue;
                const QString depRange = dependency.range.trimmed();
                const auto found = providers.constFind(id);
                const bool present = found != providers.constEnd();
                if (!present && !graph.missing.contains(id)) graph.missing.append(id);
                QString satisfied = QStringLiteral("no");
                if (present) {
                    bool anyYes = false;
                    bool anyUnknown = false;
                    for (const Provider &provider : *found) {
                        if (!provider.enabled) continue;
                        if (depRange.isEmpty() || depRange == QStringLiteral("*")) {
                            anyYes = true;
                            break;
                        }
                        if (provider.version.isEmpty()) {
                            anyUnknown = true;
                            continue;
                        }
                        const QString verdict =
                            judge(QJsonValue(depRange), provider.version, embeddedSyntax);
                        if (verdict == QStringLiteral("yes")) {
                            anyYes = true;
                            break;
                        }
                        if (verdict == QStringLiteral("unknown")) anyUnknown = true;
                    }
                    satisfied = anyYes ? QStringLiteral("yes")
                                       : (anyUnknown ? QStringLiteral("unknown")
                                                     : QStringLiteral("no"));
                }
                graph.edges.append(Edge{embeddedFrom, id, QStringLiteral("depends"), depRange,
                                        satisfied, QStringLiteral("nested-jar / dependency ") + id});
            }
            for (auto it = embedded.breaks.constBegin(); it != embedded.breaks.constEnd(); ++it) {
                const QString id = it.key().trimmed().toLower();
                if (id.isEmpty()) continue;
                const QString range = it.value().trimmed();
                const QString verdict = id == QStringLiteral("minecraft")
                                            ? breaksGameVerdict(QJsonValue(range), target.gameVersion,
                                                                embeddedSyntax)
                                            : breaksVerdict(providers, id, range, embeddedSyntax);
                graph.edges.append(Edge{embeddedFrom, id, QStringLiteral("breaks"), range, verdict,
                                        QStringLiteral("nested-jar / breaks")});
            }
            const QString embeddedGame = rangeText(embedded.game);
            if (!embeddedGame.isEmpty()) {
                graph.edges.append(Edge{embeddedFrom, QStringLiteral("minecraft"),
                                        QStringLiteral("depends"), embeddedGame,
                                        judge(embedded.game, target.gameVersion, embeddedSyntax),
                                        QStringLiteral("nested-jar / depends.minecraft")});
            }
        }
    }
    return graph;
}

}  // namespace AgentModGraph
