/**
 * @file AgentModCompat.cpp
 * @brief 兼容性判定（见 .hpp）。
 */

#include "AgentModCompat.hpp"

#include "../operations/ModVersionDeclaration.hpp"

#include <QCoreApplication>
#include <QHash>
#include <QSet>

#include <algorithm>

namespace {

QString tr(const char *text) {
    return QCoreApplication::translate("AgentModCompat", text);
}

bool platformLoaderCompatible(const QStringList &loaders, const QString &target) {
    if (loaders.isEmpty() || target.isEmpty()) return true;
    for (const QString &loader : loaders) {
        if (loader.compare(target, Qt::CaseInsensitive) == 0) return true;
        if (target == QStringLiteral("quilt") &&
            loader.compare(QStringLiteral("fabric"), Qt::CaseInsensitive) == 0) {
            return true;
        }
    }
    return false;
}

QString rangeText(const QJsonValue &value) {
    if (value.isString()) return value.toString();
    if (value.isArray()) {
        QStringList parts;
        for (const QJsonValue &item : value.toArray()) {
            if (item.isString()) parts.append(item.toString());
        }
        return parts.join(QStringLiteral(", "));
    }
    return QString();
}

/// 选一条与目标加载器匹配的声明：优先同名，其次 Fabric→Quilt 的回退。
const ModDeclarations::Declaration *chooseDeclaration(const ModDeclarations::Mod &mod,
                                                      const QString &target,
                                                      bool *fabricFallback) {
    if (fabricFallback != nullptr) *fabricFallback = false;
    for (const ModDeclarations::Declaration &declaration : mod.declarations) {
        if (ModDeclarations::loaderKey(declaration.loader) == target) return &declaration;
    }
    if (target == QStringLiteral("quilt")) {
        for (const ModDeclarations::Declaration &declaration : mod.declarations) {
            if (declaration.loader == ModDeclarations::Loader::Fabric) {
                if (fabricFallback != nullptr) *fabricFallback = true;
                return &declaration;
            }
        }
    }
    return nullptr;
}

QString declaredLoaders(const ModDeclarations::Mod &mod) {
    QStringList loaders;
    for (const ModDeclarations::Declaration &declaration : mod.declarations) {
        const QString key = ModDeclarations::loaderKey(declaration.loader);
        if (!loaders.contains(key)) loaders.append(key);
    }
    return loaders.join(QStringLiteral(", "));
}

void addIssue(AgentModCompat::Analysis *analysis, const QString &type, const QString &severity,
              const QString &modId, const QString &fileName, const QString &detail,
              const QStringList &evidence = {}) {
    AgentModCompat::Issue issue;
    issue.type = type;
    issue.severity = severity;
    issue.modId = modId;
    issue.fileName = fileName;
    issue.detail = detail;
    issue.evidence = evidence;
    analysis->issues.append(issue);
    if (type == QStringLiteral("unknown")) ++analysis->unknownCount;
}

}  // namespace

namespace AgentModCompat {

QStringList issueTypes() {
    return {QStringLiteral("missing_dependency"), QStringLiteral("incompatible_version"),
            QStringLiteral("loader_mismatch"), QStringLiteral("duplicate_mod"),
            QStringLiteral("corrupt_file"), QStringLiteral("unknown")};
}

QStringList projectIdentityCandidates(const QString &slug, const QString &title) {
    QStringList out;
    const auto add = [&out](const QString &value) {
        const QString trimmed = value.trimmed().toLower();
        if (!trimmed.isEmpty() && !out.contains(trimmed)) out.append(trimmed);
    };
    add(slug);
    // 标题归一化两档：「Placeholder API」→ `placeholder-api`（连字符）与 `placeholderapi`（只留字母数字）。
    // mod id 两种写法都有，只留一档会漏。
    const QString raw = title.trimmed().toLower();
    if (!raw.isEmpty()) {
        QString dashed;
        QString compact;
        bool pendingDash = false;
        for (const QChar ch : raw) {
            if (ch.isLetterOrNumber()) {
                if (pendingDash && !dashed.isEmpty()) dashed.append(QLatin1Char('-'));
                pendingDash = false;
                dashed.append(ch);
                compact.append(ch);
            } else {
                pendingDash = true;
            }
        }
        add(dashed);
        add(compact);
    }
    return out;
}

QString modIdOf(const InstalledFile &file) {
    return file.declaration.modId.trimmed();
}

QList<ModDeclarations::RequiredDependency> requiredDependenciesOf(
    const InstalledFile &file, const ModDeclarations::Declaration *chosen) {
    if (chosen != nullptr && file.declaration.declarations.size() > 1) {
        return chosen->requiredDependencies;
    }
    if (chosen != nullptr && !chosen->requiredDependencies.isEmpty()) {
        return chosen->requiredDependencies;
    }
    if (!file.declaration.requiredDependencies.isEmpty()) {
        return file.declaration.requiredDependencies;
    }
    QList<ModDeclarations::RequiredDependency> fallback;
    for (const QString &required : file.declaration.requiredModIds) {
        fallback.append({required, QString()});
    }
    return fallback;
}

QString matchText(const ModDeclarations::Declaration &declaration, const QJsonValue &rule,
                  const QString &target) {
    if (target.isEmpty()) return QStringLiteral("unknown");
    const ModVersionDeclaration::Syntax syntax = ModVersionDeclaration::declarationSyntax(
        declaration.mavenRanges,
        declaration.loader == ModDeclarations::Loader::Fabric ||
            declaration.loader == ModDeclarations::Loader::Quilt);
    const ModVersionDeclaration::Match match =
        ModVersionDeclaration::matches(rule, target, syntax);
    if (match == ModVersionDeclaration::Match::Yes) return QStringLiteral("yes");
    if (match == ModVersionDeclaration::Match::No) return QStringLiteral("no");
    return QStringLiteral("unknown");
}

Analysis analyzeLocal(const QList<InstalledFile> &files, const Target &target) {
    Analysis analysis;
    analysis.scanned = int(files.size());

    struct ProviderInfo {
        QString fileName;
        bool enabled = false;
        QString version;
    };
    // mod id → 提供它的文件（启用与停用都算，用来区分"没装"和"只有停用文件"）。
    // **按 `providedIds` 建**（自己的 id + 声明的 provides + 嵌套 JAR 的 id）：只看顶层
    // modId 会把 fabric-api 那些模块判成"缺前置"（真机上一片假问题）。
    // `topLevelProviders` 只登记每个文件自己的顶层 mod id，避免「顶层 + 嵌套库」共存被误报 duplicate_mod。
    QHash<QString, QList<ProviderInfo>> providers;
    QHash<QString, QList<ProviderInfo>> topLevelProviders;
    for (const InstalledFile &file : files) {
        QStringList ids = file.declaration.providedIds;
        const QString own = modIdOf(file).toLower();
        if (!own.isEmpty()) {
            topLevelProviders[own].append({file.fileName, file.enabled, file.declaration.version.trimmed()});
            if (!ids.contains(own)) ids.append(own);
        }
        for (const QString &raw : std::as_const(ids)) {
            const QString id = raw.toLower().trimmed();
            if (id.isEmpty()) continue;
            QString version = file.declaration.providedVersions.value(id);
            if (version.isEmpty() && id == own) version = file.declaration.version;
            providers[id].append({file.fileName, file.enabled, version.trimmed()});
        }
    }

    QSet<QString> duplicateReported;
    for (const InstalledFile &file : files) {
        if (!file.readProblem.isEmpty()) {
            addIssue(&analysis, QStringLiteral("corrupt_file"), QStringLiteral("problem"),
                     modIdOf(file), file.fileName, file.readProblem);
            continue;
        }
        if (file.bytes == 0) {
            addIssue(&analysis, QStringLiteral("corrupt_file"), QStringLiteral("problem"),
                     modIdOf(file), file.fileName, tr("文件大小为 0"));
            continue;
        }
        if (file.declaration.declarations.isEmpty()) {
            // 语言提供者/库类 JAR（如 kotlinforforge-all.jar）或仅打包嵌套 JAR 的容器不是坏文件。
            if (file.declaration.fmlModType.isEmpty() && file.declaration.embeddedIds.isEmpty()) {
                addIssue(&analysis, QStringLiteral("unknown"), QStringLiteral("info"), QString(),
                         file.fileName, tr("JAR 中没有可识别的模组声明"));
            }
            continue;
        }
        const ModDeclarations::Declaration *chosen = nullptr;
        if (!target.loader.isEmpty()) {
            bool fallback = false;
            chosen = chooseDeclaration(file.declaration, target.loader, &fallback);
            if (chosen == nullptr) {
                addIssue(&analysis, QStringLiteral("loader_mismatch"), QStringLiteral("problem"),
                         modIdOf(file), file.fileName,
                         tr("声明的加载器（%1）与实例（%2）不一致")
                             .arg(declaredLoaders(file.declaration), target.loader));
                continue;
            }
            if (!chosen->problem.isEmpty()) {
                addIssue(&analysis, QStringLiteral("unknown"), QStringLiteral("info"),
                         modIdOf(file), file.fileName, chosen->problem);
            } else {
                if (chosen->game.isNull() || chosen->game.isUndefined()) {
                    // 没有声明 game 范围**不是问题**：Fabric 依赖只有 `depends minecraft` 才写范围，
                    // 大多数模组干脆不写，而加载器会照常放行。以前这里报一条 warning，
                    // 真机上 87 个模组里能刷出几十条 "unknown"（r138 记录），全是噪音。
                } else {
                    // 实例的 Minecraft 版本认不出来时**不判**兼容性：拿实例 id 去比会报出
                    // 「声明不支持 Minecraft hyperlands」这种假问题（r138 真机事故）。
                    if (target.gameVersion.isEmpty()) {
                        addIssue(&analysis, QStringLiteral("unknown"), QStringLiteral("warning"),
                                 modIdOf(file), file.fileName,
                                 tr("无法识别实例的 Minecraft 版本，已跳过版本兼容性检查"
                                    "（模组声明要求 %1）")
                                     .arg(rangeText(chosen->game)));
                        continue;
                    }
                    const QString game = matchText(*chosen, chosen->game, target.gameVersion);
                    if (game == QStringLiteral("no")) {
                        addIssue(&analysis, QStringLiteral("incompatible_version"),
                                 QStringLiteral("problem"), modIdOf(file), file.fileName,
                                 tr("声明不支持 Minecraft %1（要求 %2）")
                                     .arg(target.gameVersion, rangeText(chosen->game)),
                                 {chosen->basis});
                    } else if (game == QStringLiteral("unknown")) {
                        addIssue(&analysis, QStringLiteral("unknown"), QStringLiteral("info"),
                                 modIdOf(file), file.fileName,
                                 tr("Minecraft 版本范围无法解析：%1").arg(rangeText(chosen->game)));
                    }
                }
                if (!fallback && !chosen->loaderRange.isNull() &&
                    !chosen->loaderRange.isUndefined() && !target.loaderVersion.isEmpty()) {
                    const QString loaderMatch =
                        matchText(*chosen, chosen->loaderRange, target.loaderVersion);
                    if (loaderMatch == QStringLiteral("no")) {
                        addIssue(&analysis, QStringLiteral("incompatible_version"),
                                 QStringLiteral("problem"), modIdOf(file), file.fileName,
                                 tr("需要加载器版本 %1（当前 %2）")
                                     .arg(rangeText(chosen->loaderRange), target.loaderVersion),
                                 {chosen->basis});
                    } else if (loaderMatch == QStringLiteral("unknown")) {
                        addIssue(&analysis, QStringLiteral("unknown"), QStringLiteral("info"),
                                 modIdOf(file), file.fileName,
                                 tr("加载器版本范围无法解析：%1")
                                     .arg(rangeText(chosen->loaderRange)));
                    }
                }
                if (!chosen->javaRange.isNull() && !chosen->javaRange.isUndefined() &&
                    target.javaMajor > 0) {
                    const QString javaMatch = matchText(*chosen, chosen->javaRange,
                                                        QString::number(target.javaMajor));
                    if (javaMatch == QStringLiteral("no")) {
                        addIssue(&analysis, QStringLiteral("incompatible_version"),
                                 QStringLiteral("problem"), modIdOf(file), file.fileName,
                                 tr("需要 Java %1（当前 %2）")
                                     .arg(rangeText(chosen->javaRange),
                                          QString::number(target.javaMajor)),
                                 {chosen->basis});
                    } else if (javaMatch == QStringLiteral("unknown")) {
                        addIssue(&analysis, QStringLiteral("unknown"), QStringLiteral("info"),
                                 modIdOf(file), file.fileName,
                                 tr("Java 范围无法解析：%1").arg(rangeText(chosen->javaRange)));
                    }
                }
            }
        }
        if (modIdOf(file).isEmpty()) {
            addIssue(&analysis, QStringLiteral("unknown"), QStringLiteral("warning"), QString(),
                     file.fileName, tr("无法读取 mod id，不能在依赖图中匹配"));
        } else {
            const QString id = modIdOf(file).toLower();
            const auto providerList = topLevelProviders.value(id);
            if (providerList.size() > 1 && !duplicateReported.contains(id)) {
                duplicateReported.insert(id);
                int enabledCount = 0;
                QStringList names;
                for (const auto &item : providerList) {
                    if (item.enabled) ++enabledCount;
                    names.append(item.fileName);
                }
                addIssue(&analysis, QStringLiteral("duplicate_mod"),
                         enabledCount > 1 ? QStringLiteral("problem") : QStringLiteral("warning"),
                         modIdOf(file), providerList.constFirst().fileName,
                         tr("同一个 mod id 出现在 %1 个文件里：%2")
                             .arg(providerList.size())
                             .arg(names.join(QStringLiteral(", "))));
            }
        }
        // 依赖：只对启用的文件算（停用的模组不加载，缺前置是正常的）。
        // 双加载器 JAR 只按当前加载器命中的声明检查依赖，避免把 Fabric 侧依赖漏到 Forge 实例。
        if (!file.enabled) continue;
        const QList<ModDeclarations::RequiredDependency> dependencies =
            requiredDependenciesOf(file, chosen);
        const ModDeclarations::Declaration rangeDecl =
            chosen != nullptr ? *chosen : file.declaration.declarations.constFirst();
        for (const ModDeclarations::RequiredDependency &dep : std::as_const(dependencies)) {
            const QString required = dep.id;
            const QString key = required.toLower();
            // 错误加载器（Fabric jar 放进 Forge 实例）带出来的内部依赖 id 不是真前置。
            if (key == QStringLiteral("fabric") || key == QStringLiteral("fabricloader") ||
                key == QStringLiteral("fabric-loader") || key == QStringLiteral("quilt") ||
                key == QStringLiteral("quilt_loader") || key == QStringLiteral("quilt-loader")) {
                continue;
            }
            const auto provided = providers.value(key);
            bool satisfied = false;
            QStringList disabledFiles;
            QStringList enabledVersions;
            for (const auto &item : provided) {
                if (item.enabled) {
                    satisfied = true;
                    if (!item.version.isEmpty() && !item.version.startsWith(QStringLiteral("${"))) {
                        enabledVersions.append(item.version);
                    }
                } else {
                    disabledFiles.append(item.fileName);
                }
            }
            if (!satisfied) {
                const QString detail = disabledFiles.isEmpty()
                                           ? tr("缺少前置 %1（未安装）").arg(required)
                                           : tr("缺少前置 %1（只有停用文件：%2）")
                                                 .arg(required, disabledFiles.join(QStringLiteral(", ")));
                addIssue(&analysis, QStringLiteral("missing_dependency"), QStringLiteral("problem"),
                         modIdOf(file), file.fileName, detail, {required});
                continue;
            }
            const QString range = dep.range.trimmed();
            if (range.isEmpty() || range == QStringLiteral("*") || enabledVersions.isEmpty()) {
                continue;
            }
            bool anyYesOrUnknown = false;
            bool anyNo = false;
            for (const QString &installedVer : std::as_const(enabledVersions)) {
                const QString match = matchText(rangeDecl, QJsonValue(range), installedVer);
                if (match == QStringLiteral("no")) {
                    anyNo = true;
                } else {
                    anyYesOrUnknown = true;
                    break;
                }
            }
            if (!anyYesOrUnknown && anyNo) {
                addIssue(&analysis, QStringLiteral("incompatible_version"), QStringLiteral("problem"),
                         modIdOf(file), file.fileName,
                         tr("需要前置 %1 %2（当前 %3）")
                             .arg(required, range, enabledVersions.join(QStringLiteral(", "))),
                         {required});
            }
        }
        // 嵌套 JAR（如包装器内层模组）声明的游戏版本范围、前置依赖与 breaks。
        for (const ModDeclarations::EmbeddedMod &embedded : std::as_const(file.declaration.embeddedMods)) {
            if (embedded.id.trimmed().isEmpty()) continue;
            ModDeclarations::Declaration embeddedDecl;
            embeddedDecl.loader = ModDeclarations::Loader::Fabric;
            embeddedDecl.mavenRanges = false;
            if (!embedded.game.isNull() && !embedded.game.isUndefined() &&
                !target.gameVersion.isEmpty() &&
                matchText(embeddedDecl, embedded.game, target.gameVersion) == QStringLiteral("no")) {
                addIssue(&analysis, QStringLiteral("incompatible_version"), QStringLiteral("problem"),
                         embedded.id, file.fileName,
                         tr("嵌套模组 %1 声明不支持 Minecraft %2（要求 %3）")
                             .arg(embedded.id, target.gameVersion, rangeText(embedded.game)),
                         {QStringLiteral("nested-jar / depends.minecraft")});
            }
            for (const ModDeclarations::RequiredDependency &dep : embedded.requiredDependencies) {
                const QString required = dep.id.trimmed();
                const QString key = required.toLower();
                if (key.isEmpty() || key == QStringLiteral("fabric") ||
                    key == QStringLiteral("fabricloader") || key == QStringLiteral("fabric-loader") ||
                    key == QStringLiteral("quilt") || key == QStringLiteral("quilt_loader") ||
                    key == QStringLiteral("quilt-loader")) {
                    continue;
                }
                const auto provided = providers.value(key);
                bool satisfied = false;
                QStringList disabledFiles;
                QStringList enabledVersions;
                for (const auto &item : provided) {
                    if (item.enabled) {
                        satisfied = true;
                        if (!item.version.isEmpty() && !item.version.startsWith(QStringLiteral("${"))) {
                            enabledVersions.append(item.version);
                        }
                    } else {
                        disabledFiles.append(item.fileName);
                    }
                }
                if (!satisfied) {
                    const QString detail =
                        disabledFiles.isEmpty()
                            ? tr("嵌套模组 %1 缺少前置 %2（未安装）").arg(embedded.id, required)
                            : tr("嵌套模组 %1 缺少前置 %2（只有停用文件：%3）")
                                  .arg(embedded.id, required,
                                       disabledFiles.join(QStringLiteral(", ")));
                    addIssue(&analysis, QStringLiteral("missing_dependency"),
                             QStringLiteral("problem"), embedded.id, file.fileName, detail,
                             {QStringLiteral("nested-jar / depends"), required});
                    continue;
                }
                const QString range = dep.range.trimmed();
                if (range.isEmpty() || range == QStringLiteral("*") || enabledVersions.isEmpty()) {
                    continue;
                }
                bool anyYesOrUnknown = false;
                bool anyNo = false;
                for (const QString &installedVer : std::as_const(enabledVersions)) {
                    if (matchText(embeddedDecl, QJsonValue(range), installedVer) ==
                        QStringLiteral("no")) {
                        anyNo = true;
                    } else {
                        anyYesOrUnknown = true;
                        break;
                    }
                }
                if (!anyYesOrUnknown && anyNo) {
                    addIssue(&analysis, QStringLiteral("incompatible_version"),
                             QStringLiteral("problem"), embedded.id, file.fileName,
                             tr("嵌套模组 %1 需要前置 %2 %3（当前 %4）")
                                 .arg(embedded.id, required, range,
                                      enabledVersions.join(QStringLiteral(", "))),
                             {QStringLiteral("nested-jar / depends"), required});
                }
            }
            for (auto it = embedded.breaks.constBegin(); it != embedded.breaks.constEnd(); ++it) {
                const QString key = it.key().trimmed().toLower();
                const QString range = it.value().trimmed();
                if (key.isEmpty()) continue;
                if (key == QStringLiteral("minecraft")) {
                    if (!target.gameVersion.isEmpty() && !range.isEmpty() &&
                        matchText(embeddedDecl, QJsonValue(range), target.gameVersion) ==
                            QStringLiteral("yes")) {
                        addIssue(&analysis, QStringLiteral("incompatible_version"),
                                 QStringLiteral("problem"), embedded.id, file.fileName,
                                 tr("嵌套模组 %1 与 Minecraft %2 冲突（breaks %3）")
                                     .arg(embedded.id, target.gameVersion, range),
                                 {QStringLiteral("nested-jar / breaks")});
                    }
                    continue;
                }
                const auto provided = providers.value(key);
                for (const auto &item : provided) {
                    if (!item.enabled) continue;
                    const bool hits =
                        range.isEmpty() || range == QStringLiteral("*") ||
                        (!item.version.isEmpty() &&
                         matchText(embeddedDecl, QJsonValue(range), item.version) ==
                             QStringLiteral("yes"));
                    if (hits) {
                        addIssue(&analysis, QStringLiteral("incompatible_version"),
                                 QStringLiteral("problem"), embedded.id, file.fileName,
                                 tr("嵌套模组 %1 与已启用的 %2 冲突（%3）")
                                     .arg(embedded.id, key,
                                          range.isEmpty() ? QStringLiteral("*") : range),
                                 {QStringLiteral("nested-jar / breaks"), key});
                        break;
                    }
                }
            }
        }
    }
    return analysis;
}

void applyPlatform(Analysis *analysis, const QList<InstalledFile> &files,
                   const QList<PlatformEntry> &platform, const Target &target,
                   bool platformComplete) {
    if (analysis == nullptr) return;
    QHash<QString, PlatformEntry> bySha1;
    QSet<QString> installedProjects;
    // 已启用文件提供的 mod id（小写）：自己的 + `provides` + 嵌套 JAR。停用文件不加载，不算。
    QSet<QString> providedIds;
    for (const InstalledFile &file : files) {
        if (!file.enabled) continue;
        const QString own = modIdOf(file).toLower();
        if (!own.isEmpty()) providedIds.insert(own);
        for (const QString &raw : file.declaration.providedIds) {
            const QString id = raw.toLower().trimmed();
            if (!id.isEmpty()) providedIds.insert(id);
        }
        for (const QString &raw : file.declaration.embeddedIds) {
            const QString id = raw.toLower().trimmed();
            if (!id.isEmpty()) providedIds.insert(id);
        }
    }
    for (const PlatformEntry &entry : platform) {
        const QString sha1 = entry.sha1.trimmed().toLower();
        if (!sha1.isEmpty()) bySha1.insert(sha1, entry);
    }
    for (const InstalledFile &file : files) {
        // 停用文件不加载：不算「已装」去满足别人的前置要求（与 `analyzeLocal()` 一致）。
        // 先收集全部已装项目号，再校验前置，避免目录字母序靠前的模组误报缺少排在后面的依赖。
        if (!file.enabled) continue;
        const QString sha1 = file.sha1.trimmed().toLower();
        if (sha1.isEmpty()) continue;
        const auto it = bySha1.constFind(sha1);
        if (it != bySha1.constEnd() && !it.value().projectId.isEmpty()) {
            installedProjects.insert(it.value().projectId);
        }
    }
    for (const InstalledFile &file : files) {
        // 停用文件不加载：既不报它自己的平台结论，也不算「已装」去满足别人的前置要求
        // （与 `analyzeLocal()` 一致）。
        if (!file.enabled) continue;
        const QString sha1 = file.sha1.trimmed().toLower();
        if (sha1.isEmpty()) continue;
        const auto it = bySha1.constFind(sha1);
        if (it == bySha1.constEnd()) {
            if (platformComplete) {
                addIssue(analysis, QStringLiteral("unknown"), QStringLiteral("info"), modIdOf(file),
                         file.fileName, tr("平台中没有该哈希的记录（可能是自行构建的版本）"));
            }
            continue;
        }
        const PlatformEntry &entry = it.value();
        if (!entry.problem.isEmpty()) {
            addIssue(analysis, QStringLiteral("unknown"), QStringLiteral("info"), modIdOf(file),
                     file.fileName, entry.problem);
            continue;
        }
        const QString versionNote = entry.versionNumber.isEmpty()
                                        ? entry.versionId
                                        : entry.versionNumber;
        if (!entry.gameVersions.isEmpty() && !target.gameVersion.isEmpty() &&
            !entry.gameVersions.contains(target.gameVersion)) {
            addIssue(analysis, QStringLiteral("incompatible_version"), QStringLiteral("warning"),
                     modIdOf(file), file.fileName,
                     tr("平台记录的这一版（%1）只支持 Minecraft %2，实例是 %3")
                         .arg(versionNote, entry.gameVersions.join(QStringLiteral(", ")),
                              target.gameVersion));
        }
        const bool loaderCompatible = platformLoaderCompatible(entry.loaders, target.loader);
        if (!loaderCompatible) {
            addIssue(analysis, QStringLiteral("loader_mismatch"), QStringLiteral("warning"),
                     modIdOf(file), file.fileName,
                     tr("平台记录的这一版（%1）的加载器是 %2，实例是 %3")
                         .arg(versionNote, entry.loaders.join(QStringLiteral(", ")),
                              target.loader));
        }
        // 平台版本元数据里的必需前置：按项目号对已装清单，补上"声明没写但平台要求"的那一类。
        // 项目号对不上时再按那个项目可能对应的 mod id 对一遍已启用文件提供的 id：
        // 嵌套在别的模组里的前置（modmenu 里的 placeholder-api）盘上就有，不该报缺。
        for (const QString &project : entry.requiredProjectIds) {
            if (installedProjects.contains(project)) continue;
            bool satisfied = false;
            for (const QString &identity : entry.requiredProjectIdentities.value(project)) {
                if (providedIds.contains(identity.toLower())) {
                    satisfied = true;
                    break;
                }
            }
            if (satisfied) continue;
            addIssue(analysis, QStringLiteral("missing_dependency"), QStringLiteral("warning"),
                     modIdOf(file), file.fileName,
                     tr("平台要求的前置项目 %1 不在已装清单里").arg(project), {project});
        }
    }
}

}  // namespace AgentModCompat
