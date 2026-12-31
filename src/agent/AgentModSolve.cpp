/**
 * @file AgentModSolve.cpp
 * @brief 兼容版本集求解（见 .hpp）：回溯 + 前向检查 + 代价排序。
 */

#include "AgentModSolve.hpp"

#include "../operations/ModVersionDeclaration.hpp"

#include <QCoreApplication>
#include <QHash>
#include <QJsonValue>
#include <QSet>
#include <QStringList>

#include <algorithm>
#include <functional>

namespace AgentModSolve {

QString changeKindKey(ChangeKind kind) {
    switch (kind) {
    case ChangeKind::Keep: return QStringLiteral("keep");
    case ChangeKind::Enable: return QStringLiteral("enable");
    case ChangeKind::Disable: return QStringLiteral("disable");
    case ChangeKind::Upgrade: return QStringLiteral("upgrade");
    case ChangeKind::Downgrade: return QStringLiteral("downgrade");
    case ChangeKind::Install: return QStringLiteral("install");
    case ChangeKind::Replace: return QStringLiteral("replace");
    }
    return QStringLiteral("keep");
}

QJsonObject Change::toJson() const {
    QJsonObject object{{QStringLiteral("kind"), changeKindKey(kind)},
                       {QStringLiteral("modId"), modId},
                       {QStringLiteral("projectId"), projectId},
                       {QStringLiteral("reason"), reason}};
    if (!fromVersion.isEmpty()) object.insert(QStringLiteral("fromVersion"), fromVersion);
    if (!toVersion.isEmpty()) object.insert(QStringLiteral("toVersion"), toVersion);
    if (!versionId.isEmpty()) object.insert(QStringLiteral("versionId"), versionId);
    if (!source.isEmpty()) object.insert(QStringLiteral("source"), source);
    return object;
}

QJsonObject Violation::toJson() const {
    return QJsonObject{{QStringLiteral("constraint"), constraint},
                       {QStringLiteral("from"), from},
                       {QStringLiteral("to"), to},
                       {QStringLiteral("detail"), detail}};
}

QJsonObject Solution::toJson() const {
    QJsonArray changeArray;
    for (const Change &change : changes) changeArray.append(change.toJson());
    QJsonArray violationArray;
    for (const Violation &violation : unsatisfiedConstraints) violationArray.append(violation.toJson());
    QJsonArray ignoredArray;
    for (const Violation &violation : ignoredConstraints) ignoredArray.append(violation.toJson());
    QJsonArray disabled;
    for (const QString &modId : disabledMods) disabled.append(modId);
    return QJsonObject{{QStringLiteral("solved"), solved},
                       {QStringLiteral("exhausted"), exhausted},
                       {QStringLiteral("nodes"), nodes},
                       {QStringLiteral("changes"), changeArray},
                       {QStringLiteral("disabledMods"), disabled},
                       {QStringLiteral("unsatisfiedConstraints"), violationArray},
                       {QStringLiteral("ignoredConstraints"), ignoredArray},
                       {QStringLiteral("explanation"), explanation},
                       {QStringLiteral("verificationRequired"), verificationRequired},
                       {QStringLiteral("selectedVersions"), selectedVersions}};
}

QString rangeMatches(const QString &range, const QString &version) {
    const QString text = range.trimmed();
    if (text.isEmpty() || text == QLatin1String("*")) return QStringLiteral("yes");
    if (version.trimmed().isEmpty()) return QStringLiteral("unknown");
    switch (ModVersionDeclaration::matches(QJsonValue(text), version,
                                           ModVersionDeclaration::Syntax::Fabric)) {
    case ModVersionDeclaration::Match::Yes: return QStringLiteral("yes");
    case ModVersionDeclaration::Match::No: return QStringLiteral("no");
    case ModVersionDeclaration::Match::Unknown: break;
    }
    return QStringLiteral("unknown");
}

bool supportsGame(const Candidate &candidate, const QString &gameVersion) {
    if (candidate.gameVersions.isEmpty() || gameVersion.isEmpty()) return true;
    for (const QString &value : candidate.gameVersions) {
        if (value.compare(gameVersion, Qt::CaseInsensitive) == 0) return true;
    }
    return false;
}

bool supportsLoader(const Candidate &candidate, const QString &loader) {
    if (candidate.loaders.isEmpty() || loader.isEmpty()) return true;
    for (const QString &value : candidate.loaders) {
        if (value.compare(loader, Qt::CaseInsensitive) == 0) return true;
    }
    return false;
}

namespace {

/// 一个提供方登记的一条 (id, 版本)。换版本与禁用要按提供方**精确撤掉**它登记的那几条。
struct Contribution {
    QString owner;   ///< 提供方：已装模组的 mod id，或选中的变量键
    QString id;      ///< 它提供的 id（自己的 mod id 或 provides 别名）
    QString version; ///< 这个 id 的版本号；空 = 版本不知道
};

/// 搜索过程中的一个"已决定"。
struct World {
    /// id → 各提供方给出的版本号（含 provides 与嵌套 id）；同一 id 可能由多个已装文件提供。
    QHash<QString, QStringList> present;
    QSet<QString> presentIds;   ///< 只要存在就算满足（不比较版本）
    QStringList disabled;
    /// 每个提供方登记的那几条，按登记顺序留着。`present` / `presentIds` 是它的派生缓存：
    /// 只往缓存里追加撤不掉 —— 旧版本会继续命中区间判定，禁用也解不开冲突。
    QList<Contribution> contributions;
};

/// 按 `contributions` 重算派生缓存。撤掉某个提供方之后走这里，顺序与登记顺序一致。
void rebuild(World *world) {
    world->present.clear();
    world->presentIds.clear();
    for (const Contribution &entry : world->contributions) {
        world->presentIds.insert(entry.id);
        if (entry.version.isEmpty()) continue;
        QStringList &versions = world->present[entry.id];
        if (!versions.contains(entry.version)) versions.append(entry.version);
    }
}

void addProvider(World *world, const QString &owner, const QString &id, const QString &version) {
    if (id.isEmpty()) return;
    world->contributions.append(Contribution{owner, id, version});
    world->presentIds.insert(id);
    if (version.isEmpty()) return;
    QStringList &versions = world->present[id];
    if (!versions.contains(version)) versions.append(version);
}

/// 撤掉某个提供方登记的全部 id（它自己的 id 与 provides 别名）。换版本与禁用都走这里。
void removeProvider(World *world, const QString &owner) {
    bool removed = false;
    for (int i = world->contributions.size() - 1; i >= 0; --i) {
        if (world->contributions.at(i).owner == owner) {
            world->contributions.removeAt(i);
            removed = true;
        }
    }
    if (removed) rebuild(world);
}

bool idPresent(const World &world, const QString &id) {
    return world.presentIds.contains(id) || world.present.contains(id);
}

int compareVersionStrings(const QString &left, const QString &right) {
    const auto leftVersion = ModVersionDeclaration::parseVersion(left);
    const auto rightVersion = ModVersionDeclaration::parseVersion(right);
    if (leftVersion && rightVersion) {
        return ModVersionDeclaration::compareVersions(*leftVersion, *rightVersion);
    }
    if (leftVersion.has_value() != rightVersion.has_value()) {
        return leftVersion.has_value() ? 1 : -1;
    }
    return QString::compare(left, right, Qt::CaseInsensitive);
}

/// 一条已装约束的键（发起方 + 被依赖的 id），用来在最终核对里跳过被放过的那些。
QString constraintKey(const QString &from, const QString &to) {
    return from + QLatin1Char('\n') + to;
}

/// 一条依赖/冲突是否被满足。返回 no 的说明。
bool dependsSatisfied(const World &world, const QString &id, const QString &range,
                      ModVersionDeclaration::Syntax syntax, QString *why) {
    if (!idPresent(world, id)) {
        if (why != nullptr) *why = QCoreApplication::translate("AgentModSolve", "缺少 %1").arg(id);
        return false;
    }
    if (range.trimmed().isEmpty()) return true;
    const QStringList versions = world.present.value(id);
    if (versions.isEmpty()) return true;  // 版本不知道：不当成不满足
    bool unknown = false;
    for (const QString &version : versions) {
        switch (ModVersionDeclaration::matches(QJsonValue(range), version, syntax)) {
        case ModVersionDeclaration::Match::Yes: return true;
        case ModVersionDeclaration::Match::Unknown: unknown = true; break;
        case ModVersionDeclaration::Match::No: break;
        }
    }
    if (unknown) return true;
    if (why != nullptr) {
        *why = QCoreApplication::translate("AgentModSolve", "%1 %2 不满足 %3")
                   .arg(id, versions.join(QStringLiteral(", ")), range);
    }
    return false;
}

bool breaksViolated(const World &world, const QString &id, const QString &range, QString *why) {
    if (!idPresent(world, id)) return false;
    if (range.trimmed().isEmpty()) {
        if (why != nullptr) {
            *why = QCoreApplication::translate("AgentModSolve", "与 %1 冲突").arg(id);
        }
        return true;
    }
    const QStringList versions = world.present.value(id);
    if (versions.isEmpty()) return false;
    for (const QString &version : versions) {
        switch (ModVersionDeclaration::matches(QJsonValue(range), version,
                                               ModVersionDeclaration::Syntax::Fabric)) {
        case ModVersionDeclaration::Match::Yes:
            if (why != nullptr) {
                *why = QCoreApplication::translate("AgentModSolve", "与 %1 %2 冲突（%3）")
                           .arg(id, version, range);
            }
            return true;
        case ModVersionDeclaration::Match::No:
        case ModVersionDeclaration::Match::Unknown:
            break;
        }
    }
    return false;
}

struct Probe {
    AgentModSolve::Solution best;
    int bestCost = -1;
    int nodes = 0;
    int maxNodes = 20000;
    bool exhausted = false;
};

/// 把一个完整赋值翻成方案：谁保持、谁换版本、谁新装、谁被禁用。
void capture(Probe *probe, const AgentModSolve::Request &request, const QStringList &variables,
             const QHash<QString, int> &chosen, const QStringList &disables) {
    AgentModSolve::Solution solution;
    solution.solved = true;
    solution.verificationRequired = true;
    solution.disabledMods = disables;

    QHash<QString, const AgentModSolve::Installed *> installed;
    for (const AgentModSolve::Installed &mod : request.installed) {
        if (!mod.modId.isEmpty()) installed.insert(mod.modId, &mod);
    }

    for (const QString &key : variables) {
        if (disables.contains(key)) {
            AgentModSolve::Change change;
            change.kind = AgentModSolve::ChangeKind::Disable;
            change.modId = key;
            if (installed.contains(key)) change.fromVersion = installed.value(key)->version;
            change.reason = QCoreApplication::translate(
                "AgentModSolve", "与其余已选版本存在无法同时满足的依赖或冲突");
            solution.changes.append(change);
            continue;
        }
        const auto option = chosen.constFind(key);
        if (option == chosen.constEnd()) continue;
        const AgentModSolve::Candidate &candidate = request.candidates.at(option.value());
        AgentModSolve::Change change;
        change.modId = key;
        change.projectId = candidate.projectId;
        change.versionId = candidate.versionId;
        change.toVersion = candidate.versionNumber;
        change.source = candidate.source;
        if (installed.contains(key)) {
            const AgentModSolve::Installed *mod = installed.value(key);
            change.fromVersion = mod->version;
            if (!mod->enabled) {
                change.kind = AgentModSolve::ChangeKind::Enable;
                change.reason = QCoreApplication::translate("AgentModSolve", "重新启用并选定版本");
            } else if (mod->version == candidate.versionNumber) {
                change.kind = AgentModSolve::ChangeKind::Keep;
                change.reason = QCoreApplication::translate("AgentModSolve", "当前版本已满足全部约束");
            } else {
                change.kind = compareVersionStrings(candidate.versionNumber, mod->version) >= 0
                                  ? AgentModSolve::ChangeKind::Upgrade
                                  : AgentModSolve::ChangeKind::Downgrade;
                change.reason = QCoreApplication::translate(
                    "AgentModSolve", "为满足依赖/冲突约束而换版本");
            }
        } else {
            change.kind = AgentModSolve::ChangeKind::Install;
            change.reason = QCoreApplication::translate("AgentModSolve", "缺少该模组，需要安装");
        }
        solution.changes.append(change);
        if (!candidate.versionNumber.isEmpty()) {
            solution.selectedVersions.insert(key, candidate.versionNumber);
        }
    }

    // 保持不动的那些也写进 selectedVersions：报告复算要用全量。被禁用的不进：
    // 盘上已经没有那个文件了，报告里还留着它的版本会让复算以为它仍在启用集合里。
    for (const AgentModSolve::Installed &mod : request.installed) {
        if (!mod.enabled || mod.modId.isEmpty()) continue;
        if (disables.contains(mod.modId)) continue;
        if (solution.selectedVersions.contains(mod.modId)) continue;
        if (!mod.version.isEmpty()) solution.selectedVersions.insert(mod.modId, mod.version);
    }

    solution.explanation = QCoreApplication::translate(
                               "AgentModSolve", "方案：%1 项变更、%2 个模组被禁用；"
                                                "已核对候选与已装模组的声明约束，仍需启动验证。")
                               .arg(solution.changes.size())
                               .arg(solution.disabledMods.size());
    probe->best = solution;
}

}  // namespace

Solution solve(const Request &request) {
    Solution result;
    result.verificationRequired = true;

    Probe probe;
    probe.maxNodes = qMax(1, request.maxNodes);

    // ---------------------------------------------------------------- 候选按优先级排序
    QHash<QString, QList<int>> byComponent;
    QHash<QString, QString> componentProject;
    for (int i = 0; i < request.candidates.size(); ++i) {
        const Candidate &candidate = request.candidates.at(i);
        if (!supportsGame(candidate, request.gameVersion)) continue;
        if (!supportsLoader(candidate, request.loader)) continue;
        const QString key = !candidate.modId.isEmpty() ? candidate.modId : candidate.projectId;
        if (key.isEmpty()) continue;
        byComponent[key].append(i);
        if (!candidate.projectId.isEmpty()) componentProject.insert(key, candidate.projectId);
    }
    // 稳定版优先；同档按版本号从高到低。排序确定：同一输入同一顺序。
    for (auto it = byComponent.begin(); it != byComponent.end(); ++it) {
        std::stable_sort(it.value().begin(), it.value().end(), [&](int a, int b) {
            const Candidate &left = request.candidates.at(a);
            const Candidate &right = request.candidates.at(b);
            if (left.stable != right.stable) return left.stable;
            return compareVersionStrings(left.versionNumber, right.versionNumber) > 0;
        });
    }

    // ---------------------------------------------------------------- 固定部分（不参与选择）
    World fixed;
    QHash<QString, AgentModSolve::Change> changes;
    QStringList installedIds;
    for (const Installed &mod : request.installed) {
        if (!mod.enabled) {
            if (!mod.modId.isEmpty()) fixed.disabled.append(mod.modId);
            continue;
        }
        if (!mod.modId.isEmpty()) {
            installedIds.append(mod.modId);
            addProvider(&fixed, mod.modId, mod.modId, mod.version);
        }
        // 只靠 provides / 嵌套 JAR 提供 id 的文件（读不出顶层 mod id 的库 JAR）也要登记，
        // 否则已装模组声明的那个 id 会被当成缺口；别名带版本号时同样参与区间判定。
        for (const QString &alias : mod.provides) {
            addProvider(&fixed, mod.modId, alias, mod.providedVersions.value(alias.toLower()));
        }
    }

    // 已装模组声明的必需依赖：如果盘上已经提供就按版本区间判；没有提供但候选里有
    // 对应组件就拉进变量（会生成 Install）；候选也没有则记一条未满足约束。
    QSet<QString> installedRequiredKeys;
    QList<AgentModSolve::Violation> installedViolations;
    QSet<QString> ignoredConstraintKeys;
    const auto recordInstalledViolation = [&](const Installed &mod, const Constraint &constraint,
                                              const AgentModSolve::Violation &violation) {
        if (!request.ignoreInstalledViolations) {
            installedViolations.append(violation);
            return;
        }
        // 放过它，但如实列出：方案里没有修好这条约束，报告里要写明。
        result.ignoredConstraints.append(violation);
        ignoredConstraintKeys.insert(constraintKey(mod.modId, constraint.id));
    };
    for (const Installed &mod : request.installed) {
        if (!mod.enabled || mod.modId.isEmpty()) continue;
        for (const Constraint &constraint : mod.depends) {
            if (constraint.id.isEmpty()) continue;
            const bool present = idPresent(fixed, constraint.id);
            if (present) {
                QString why;
                if (!dependsSatisfied(fixed, constraint.id, constraint.range, constraint.syntax,
                                      &why)) {
                    // 如果这个 id 有候选，求解阶段仍可能通过换版本把它满足；否则就是死约束。
                    if (!byComponent.contains(constraint.id)) {
                        AgentModSolve::Violation violation;
                        violation.constraint = QStringLiteral("depends");
                        violation.from = mod.modId;
                        violation.to = constraint.id;
                        violation.detail = QCoreApplication::translate(
                            "AgentModSolve", "已装模组 %1 声明的前置 %2 不满足：%3")
                            .arg(mod.modId, constraint.id, why);
                        recordInstalledViolation(mod, constraint, violation);
                    } else {
                        installedRequiredKeys.insert(constraint.id);
                    }
                }
                continue;
            }
            if (byComponent.contains(constraint.id)) {
                installedRequiredKeys.insert(constraint.id);
                continue;
            }
            AgentModSolve::Violation violation;
            violation.constraint = QStringLiteral("depends");
            violation.from = mod.modId;
            violation.to = constraint.id;
            violation.detail = QCoreApplication::translate(
                "AgentModSolve", "已装模组 %1 声明的前置 %2 缺失（%3）")
                .arg(mod.modId, constraint.id,
                     constraint.range.isEmpty() ? QStringLiteral("*") : constraint.range);
            recordInstalledViolation(mod, constraint, violation);
        }
    }
    if (!installedViolations.isEmpty()) {
        // 有没有候选都补不上的已装约束：直接如实报无解，不拿一个违反已装声明的方案充数。
        result.solved = false;
        result.unsatisfiedConstraints = installedViolations;
        result.explanation = installedViolations.first().detail;
        return result;
    }

    // 变量：mustEnable 里没有候选就无解；有候选的按候选数升序（最受限的先定）。
    QStringList variables;
    for (const QString &id : request.mustEnable) {
        if (byComponent.contains(id)) variables.append(id);
        else if (idPresent(fixed, id)) continue;   // 已经有了，不用动
        else {
            AgentModSolve::Violation violation;
            violation.constraint = QStringLiteral("depends");
            violation.from = QStringLiteral("request");
            violation.to = id;
            violation.detail = QCoreApplication::translate(
                "AgentModSolve", "要求的模组 %1 在候选里没有可用版本（%2 / %3）")
                                   .arg(id, request.gameVersion, request.loader);
            result.unsatisfiedConstraints.append(violation);
        }
    }
    // 已装模组里有多个候选、且允许替换的，也进来（那是"要不要换版本"的自由度）。
    for (const Installed &mod : request.installed) {
        if (!mod.enabled || mod.modId.isEmpty()) continue;
        if (!byComponent.contains(mod.modId)) continue;
        if (variables.contains(mod.modId)) continue;
        if (!request.mayReplace.isEmpty() && !request.mayReplace.contains(mod.modId)) continue;
        variables.append(mod.modId);
    }
    // 已装模组缺的前置在候选里能补齐的：也作为变量，选中的候选就是 Install。
    for (const QString &id : installedRequiredKeys) {
        if (!byComponent.contains(id) || variables.contains(id) || idPresent(fixed, id)) continue;
        variables.append(id);
    }
    // 候选声明与之冲突、又没有候选可换的已装模组：也进变量，否则 `mayDisable` 形同虚设 ——
    // 候选的前向检查看到它还在世界里就把整条路拒掉，而它不在变量里就永远轮不到禁用。
    {
        QSet<QString> conflictIds;
        for (auto it = byComponent.constBegin(); it != byComponent.constEnd(); ++it) {
            for (const int index : it.value()) {
                for (const QString &target : request.candidates.at(index).breaks) {
                    if (!target.isEmpty()) conflictIds.insert(target);
                }
            }
        }
        if (!conflictIds.isEmpty()) {
            for (const Installed &mod : request.installed) {
                if (!mod.enabled || mod.modId.isEmpty()) continue;
                if (!request.mayDisable.contains(mod.modId)) continue;
                if (request.mustEnable.contains(mod.modId)) continue;
                if (variables.contains(mod.modId)) continue;
                bool conflicts = conflictIds.contains(mod.modId);
                for (const QString &alias : mod.provides) {
                    if (!conflictIds.contains(alias)) continue;
                    conflicts = true;
                    break;
                }
                if (conflicts) variables.append(mod.modId);
            }
        }
    }
    if (!result.unsatisfiedConstraints.isEmpty() && variables.isEmpty()) {
        result.explanation = QCoreApplication::translate(
            "AgentModSolve", "没有可用方案：要求的模组本身在当前 Minecraft 版本与加载器下没有候选版本。");
        return result;
    }
    std::stable_sort(variables.begin(), variables.end(), [&](const QString &a, const QString &b) {
        return byComponent.value(a).size() < byComponent.value(b).size();
    });

    // ---------------------------------------------------------------- 回溯
    struct Frame {
        World world;
        int cost = 0;
        QHash<QString, int> chosen;      // 变量 → 候选下标
        QStringList disables;
        QStringList decided;             // 已经定下来的变量键（选了候选 / 保留原样 / 被禁用）
    };
    QList<Frame> stack;
    stack.append(Frame{fixed, 0, {}, {}, {}});

    std::function<void(int)> step = [&](int index) {
        if (probe.nodes >= probe.maxNodes) {
            probe.exhausted = true;
            return;
        }
        ++probe.nodes;
        if (index >= variables.size()) {
            // 得到一个完整赋值：检查所有已选候选的 breaks 与 depends。
            const Frame &frame = stack.last();
            for (auto it = frame.chosen.constBegin(); it != frame.chosen.constEnd(); ++it) {
                const Candidate &candidate = request.candidates.at(it.value());
                QString why;
                for (const QString &target : candidate.breaks) {
                    if (breaksViolated(frame.world, target, QString(), &why)) return;
                }
                for (const QString &dep : candidate.depends) {
                    if (!dependsSatisfied(frame.world, dep, QString(),
                                          ModVersionDeclaration::Syntax::Semver, &why)) {
                        return;
                    }
                }
            }
            QString constraintWhy;
            for (const Installed &mod : request.installed) {
                if (!mod.enabled || mod.modId.isEmpty()) continue;
                // 被禁用的模组自己不再声明约束：盘上已经没有那个文件了。
                if (frame.disables.contains(mod.modId)) continue;
                for (const Constraint &constraint : mod.depends) {
                    // 原本就不满足、且被 `ignoreInstalledViolations` 放过的约束不参与最终核对：
                    // 方案不负责修它，但也不能因为它把整份方案顶掉。
                    if (ignoredConstraintKeys.contains(constraintKey(mod.modId, constraint.id))) {
                        continue;
                    }
                    if (!dependsSatisfied(frame.world, constraint.id, constraint.range,
                                          constraint.syntax, &constraintWhy)) {
                        return;
                    }
                }
            }
            if (probe.bestCost < 0 || frame.cost < probe.bestCost) {
                probe.bestCost = frame.cost;
                capture(&probe, request, variables, frame.chosen, frame.disables);
            }
            return;
        }

        const QString key = variables.at(index);
        // **拷贝**而不是引用：下面 `stack.append()` 会重分配，引用会悬空
        // （第一次写这段时就是拿引用用到底，ctest 里表现为 core-agent 段错误）。
        const Frame frame = stack.last();
        const QList<int> options = byComponent.value(key);
        // 还没定的变量：它后面可能换版本、也可能被禁用，现在拿世界里的旧状态判会把那条路堵死。
        const auto undecided = [&](const QString &id) {
            return variables.contains(id) && !frame.decided.contains(id);
        };
        const auto disableable = [&](const QString &id) {
            return request.mayDisable.contains(id) && !request.mustEnable.contains(id);
        };
        if (options.isEmpty()) {
            // 没有候选可挑的变量（冲突里被点名的已装模组）只能保留或禁用：保留不花代价。
            Frame child = frame;
            child.decided.append(key);
            stack.append(child);
            step(index + 1);
            stack.removeLast();
            if (probe.bestCost == 0) return;  // 已经最优（不可能更便宜）
            if (probe.nodes >= probe.maxNodes) return;
        }
        for (const int option : options) {
            const Candidate &candidate = request.candidates.at(option);
            // 前向检查：这个候选自己的 depends / breaks 现在能不能成立。
            World next = frame.world;
            bool ok = true;
            for (const QString &dep : candidate.depends) {
                // 依赖也是变量时先不判（它还没定）；已经定下来的才判。
                if (undecided(dep)) continue;
                if (!dependsSatisfied(next, dep, QString(),
                                      ModVersionDeclaration::Syntax::Semver, nullptr)) {
                    ok = false;
                    break;
                }
            }
            if (!ok) continue;
            const auto breakDeferrable = [&](const QString &target) {
                if (undecided(target) && disableable(target)) return true;
                bool sawContributor = false;
                for (const Contribution &entry : next.contributions) {
                    if (entry.id != target) continue;
                    sawContributor = true;
                    if (!undecided(entry.owner) || !disableable(entry.owner)) return false;
                }
                return sawContributor;
            };
            for (const QString &target : candidate.breaks) {
                // 冲突按 id 判，换版本解不开；只有所有提供方（本身或 provides 别名）都还没定且允许禁用时先放行。
                if (breakDeferrable(target)) continue;
                if (breaksViolated(next, target, QString(), nullptr)) {
                    ok = false;
                    break;
                }
            }
            if (!ok) continue;

            // 计算代价：新装 / 换版本 / 保持
            int cost = frame.cost;
            const int existing = request.installed.isEmpty() ? -1 : [&] {
                for (int i = 0; i < request.installed.size(); ++i) {
                    if (request.installed.at(i).modId == key) return i;
                }
                return -1;
            }();
            if (existing >= 0) {
                if (request.installed.at(existing).version != candidate.versionNumber &&
                    !candidate.versionNumber.isEmpty()) {
                    cost += 10;
                }
            } else {
                cost += 1;
            }
            // 换版本 = **替换**：先撤掉已装那份（它自己的 id 与 provides 别名）再登记这一版。
            // 只追加的话旧版本还留在区间判定里，过期的旧版本会继续命中约束。
            removeProvider(&next, key);
            addProvider(&next, key, key, candidate.versionNumber);
            for (const QString &alias : candidate.provides) {
                addProvider(&next, key, alias, QString());
            }

            Frame child = frame;
            child.world = next;
            child.cost = cost;
            child.chosen.insert(key, option);
            child.decided.append(key);
            stack.append(child);
            step(index + 1);
            stack.removeLast();
            if (probe.bestCost == 0) return;  // 已经最优（不可能更便宜）
            if (probe.nodes >= probe.maxNodes) return;
        }

        // 允许禁用：代价 100，只对 mayDisable 里的 id 开放，且每个变量最多禁一个。
        if (disableable(key) && !frame.disables.contains(key)) {
            Frame child = frame;
            child.cost = frame.cost + 100;
            child.disables.append(key);
            child.decided.append(key);
            // 禁用 = 从世界里拿掉它（它作为变量不再提供任何 id）。
            removeProvider(&child.world, key);
            stack.append(child);
            step(index + 1);
            stack.removeLast();
        }
    };

    step(0);

    if (probe.bestCost < 0) {
        result.exhausted = probe.exhausted;
        result.nodes = probe.nodes;
        // 无解时给"缺什么"：把 mustEnable 里没有候选的、以及已装清单里明显缺的报出来。
        for (const Installed &mod : request.installed) {
            if (!mod.enabled) continue;
            for (const QString &dep : mod.provides) {
                Q_UNUSED(dep);
            }
        }
        if (result.unsatisfiedConstraints.isEmpty()) {
            AgentModSolve::Violation violation;
            violation.constraint = QStringLiteral("breaks");
            violation.from = QStringLiteral("solver");
            violation.to = QString();
            violation.detail = probe.exhausted
                                   ? QCoreApplication::translate(
                                         "AgentModSolve",
                                         "搜索在 %1 个节点处被截断，没有算完；请减小范围（少指定几个目标）后重试。")
                                         .arg(probe.nodes)
                                   : QCoreApplication::translate(
                                         "AgentModSolve",
                                         "在当前候选集合里找不到同时满足全部依赖与冲突的版本组合。");
            result.unsatisfiedConstraints.append(violation);
        }
        result.explanation = result.unsatisfiedConstraints.first().detail;
        return result;
    }

    result.solved = true;
    result.exhausted = probe.exhausted;
    result.nodes = probe.nodes;
    result.changes = probe.best.changes;
    result.disabledMods = probe.best.disabledMods;
    result.selectedVersions = probe.best.selectedVersions;
    result.explanation = probe.best.explanation;
    return result;
}

}  // namespace AgentModSolve
