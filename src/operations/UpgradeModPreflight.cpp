/**
 * @file UpgradeModPreflight.cpp
 * @brief 见头文件：把只读预检的终态计划判成「哪些模组要改选」和可执行的下一步。
 */
#include "UpgradeModPreflight.hpp"
#include "ModDeclarations.hpp"
#include "ModVersionDeclaration.hpp"
#include "util/ZipUtil.hpp"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QSet>
#include <QUrl>

namespace UpgradeModPreflight {

QString fingerprint(const QString &instanceId, const QString &game, const QString &loader,
                    const QString &loaderVersion, const QStringList &replaceRows,
                    const QStringList &keptRows, const QVariantMap &replacements) {
    // 顺序无关：同一个方案在两次进页之间行序可能不同（分组、刷新），指纹不能跟着变。
    QStringList replace = replaceRows;
    QStringList kept = keptRows;
    replace.sort();
    kept.sort();
    QJsonArray selected;
    for (const QString &file : replace) {
        const auto info = replacements.value(file).toMap();
        selected.append(QJsonArray{file, info.value(QStringLiteral("projectKey")).toString(),
                                   info.value(QStringLiteral("versionId")).toString(),
                                   info.value(QStringLiteral("fileName")).toString(),
                                   info.value(QStringLiteral("size")).toString(),
                                   info.value(QStringLiteral("sha1")).toString().toLower(),
                                   info.value(QStringLiteral("lockVersion")).toBool() &&
                                       !info.value(QStringLiteral("planResolved")).toBool()});
    }
    const QJsonArray canonical{instanceId, game, loader, loaderVersion, selected,
                               QJsonArray::fromStringList(kept)};
    return QString::fromLatin1(
        QCryptographicHash::hash(QJsonDocument(canonical).toJson(QJsonDocument::Compact),
                                 QCryptographicHash::Sha1).toHex());
}

bool matchesRelease(const ResourceCatalog::VersionEntry &entry, const QString &game, const QString &loader) {
    if (game.isEmpty() || loader.isEmpty() || entry.id.trimmed().isEmpty() ||
        !entry.gameVersions.contains(game) || !entry.loaders.contains(loader, Qt::CaseInsensitive)) return false;
    const auto *file = entry.primaryFile();
    if (!file || !file->unavailableNote.isEmpty()) return false;
    const QUrl url(file->url);
    static const QRegularExpression sha1(QStringLiteral("\\A[0-9a-fA-F]{40}\\z"));
    return url.isValid() && !url.host().isEmpty() && url.userInfo().isEmpty() &&
           (url.scheme() == QStringLiteral("https") || url.scheme() == QStringLiteral("http")) &&
           file->filename == QFileInfo(file->filename).fileName() &&
           !file->filename.contains(QLatin1Char('\\')) && !file->filename.contains(QLatin1Char(':')) &&
           file->filename.endsWith(QStringLiteral(".jar"), Qt::CaseInsensitive) &&
           file->size >= 0 && sha1.match(file->sha1).hasMatch();
}

namespace {

// 多加载器 JAR 的 id、依赖甚至环境都可能不同，只认目标加载器实际采用的那份。
ModDeclarations::Mod parseForTarget(const QString &name, const QHash<QString, QByteArray> &entries,
                                    ModDeclarations::Loader target) {
    using ModDeclarations::Loader;
    QString entry;
    switch (target) {
    case Loader::Quilt:
        if (entries.contains(QStringLiteral("quilt.mod.json"))) {
            entry = QStringLiteral("quilt.mod.json");
            break;
        }
        [[fallthrough]];
    case Loader::Fabric: entry = QStringLiteral("fabric.mod.json"); break;
    case Loader::Forge:
        entry = entries.contains(QStringLiteral("META-INF/mods.toml"))
            ? QStringLiteral("META-INF/mods.toml") : QStringLiteral("mcmod.info");
        break;
    case Loader::NeoForge: entry = QStringLiteral("META-INF/neoforge.mods.toml"); break;
    case Loader::Unknown: return {};
    }
    QHash<QString, QByteArray> chosen;
    if (entries.contains(entry)) chosen.insert(entry, entries.value(entry));
    if (target == Loader::Forge || target == Loader::NeoForge) {
        for (const QString &key : {QStringLiteral("META-INF/jarjar/metadata.json"),
                                   QStringLiteral("META-INF/MANIFEST.MF")}) {
            if (entries.contains(key)) chosen.insert(key, entries.value(key));
        }
    }
    ModDeclarations::Mod mod;
    ModDeclarations::parse(name, chosen, {}, &mod, ModDeclarations::RuntimeSide::Client);
    return mod;
}

struct CandidateMods {
    QList<ModDeclarations::Mod> enabled;
    QHash<QString, QStringList> versions;
    bool complete = true;

    void addProvider(const ModDeclarations::Mod &mod) {
        if (mod.modId.isEmpty() && mod.fmlModType.isEmpty()) complete = false;
        for (const QString &id : mod.providedIds) {
            versions[id.toLower()].append(mod.providedVersions.value(id.toLower()));
        }
    }

    QString conflict() const {
        using namespace ModVersionDeclaration;
        for (const auto &mod : enabled) {
            for (const auto &decl : mod.declarations) {
                if (!decl.problem.isEmpty()) continue;
                const auto syntax = declarationSyntax(decl.mavenRanges,
                    decl.loader == ModDeclarations::Loader::Fabric || decl.loader == ModDeclarations::Loader::Quilt);
                for (const auto &dep : decl.requiredDependencies) {
                    const auto found = versions.constFind(dep.id.toLower());
                    if (found == versions.cend()) {
                        // 读不全的嵌套包或陌生的声明仍有可能提供这个 id。
                        if (!complete) continue;
                        return QCoreApplication::translate("UpgradeModPreflight",
                            "「%1」缺少必要前置「%2」。").arg(mod.fileName, dep.id);
                    }
                    if (dep.range.isEmpty()) continue;
                    bool mismatch = true;
                    for (const QString &version : found.value()) {
                        if (matches(dep.range, version, syntax) != Match::No) mismatch = false;
                    }
                    if (mismatch) return QCoreApplication::translate("UpgradeModPreflight",
                        "「%1」要求前置「%2」满足 %3，已安装版本不符。").arg(mod.fileName, dep.id, dep.range);
                }
                for (auto it = decl.breaksById.cbegin(); it != decl.breaksById.cend(); ++it) {
                    const auto found = versions.constFind(it.key());
                    if (found == versions.cend() || it.value().isEmpty()) continue;
                    bool incompatible = true;
                    for (const QString &version : found.value()) {
                        if (it.value() != QStringLiteral("*") &&
                            matches(it.value(), version, syntax) != Match::Yes) incompatible = false;
                    }
                    if (incompatible) return QCoreApplication::translate("UpgradeModPreflight",
                        "「%1」与已安装的「%2」冲突（%3）。").arg(mod.fileName, it.key(), it.value());
                }
            }
        }
        return {};
    }
};

}  // namespace

bool validateCandidate(const QString &candidate, const QString &loader, QString *problem) {
    if (problem) problem->clear();
    const auto target = ModDeclarations::loaderFromKey(loader);
    if (target == ModDeclarations::Loader::Unknown) return true;
    const QDir mods(QDir(candidate).filePath(QStringLiteral("mods")));
    const QFileInfo dirInfo(mods.absolutePath());
    if (!dirInfo.isDir() || dirInfo.isSymLink() || dirInfo.isJunction()) return true;
    QStringList paths;
    for (const auto &file : mods.entryInfoList({QStringLiteral("*.jar")}, QDir::Files | QDir::NoSymLinks)) {
        if (!file.isJunction()) paths.append(file.absoluteFilePath());
    }
    if (paths.isEmpty()) return true;
    CandidateMods catalog;
    QString issue;
    const auto entries = ModDeclarations::metadataEntries();
    const auto batch = ZipUtil::readMetadataBatch(paths, entries, &issue);
    catalog.complete = issue.isEmpty();
    QHash<QString, QString> primaryFiles;
    QHash<QString, QSet<QString>> nested;
    for (const QString &path : paths) {
        const auto record = batch.value(path);
        if (!record.problem.isEmpty() || !record.entryProblems.isEmpty()) catalog.complete = false;
        const auto mod = parseForTarget(QFileInfo(path).fileName(), record.entries, target);
        if (mod.environment == QStringLiteral("server")) continue;
        const QString id = mod.modId.toLower();
        if (!id.isEmpty()) {
            if (primaryFiles.contains(id)) {
                if (problem) *problem = QCoreApplication::translate("UpgradeModPreflight",
                    "「%1」和「%2」重复提供模组「%3」。").arg(primaryFiles.value(id), mod.fileName, id);
                return false;
            }
            primaryFiles.insert(id, mod.fileName);
        }
        catalog.addProvider(mod);
        catalog.enabled.append(mod);
        for (const auto &name : ModDeclarations::nestedJarEntries(mod)) nested[path].insert(name);
    }
    // 嵌套 JAR 可能被多个包共同携带，加载器会择一加载，不按顶层重复项处理。
    if (!nested.isEmpty()) {
        const auto archives = ZipUtil::readNestedMetadataBatch(nested.keys(), entries, 128, 8ll * 1024 * 1024, &issue);
        if (!issue.isEmpty()) catalog.complete = false;
        for (auto it = nested.begin(); it != nested.end(); ++it) {
            for (const auto &item : archives.value(it.key())) {
                if (!it.value().remove(item.entryName)) continue;
                const auto mod = parseForTarget(item.entryName, item.entries, target);
                if (mod.environment == QStringLiteral("server")) continue;
                catalog.addProvider(mod);
                if (!ModDeclarations::nestedJarEntries(mod).isEmpty()) catalog.complete = false;
            }
            if (!it.value().isEmpty()) catalog.complete = false;
        }
    }
    const QString failure = catalog.conflict();
    if (problem) *problem = failure;
    return failure.isEmpty();
}

Verdict judge(const Presets::ModInstallPlan &plan, const QStringList &replaceRows,
              const QVariantMap &replacements) {
    Verdict verdict;
    // 计划里的行按 `平台:项目号` 认，界面上按行键（文件名）认：先把这张对照表建好。
    QHash<QString, QString> rowKeyByProject;
    for (const QString &rowKey : replaceRows) {
        const QString projectKey =
            replacements.value(rowKey).toMap().value(QStringLiteral("projectKey")).toString();
        if (rowKeyByProject.contains(projectKey)) {
            verdict.ok = false;
            verdict.problem = QCoreApplication::translate("UpgradeModPreflight",
                "「%1」和「%2」属于同一项目，请只替换其中一个文件。")
                .arg(rowKeyByProject.value(projectKey), rowKey);
            return verdict;
        }
        if (!projectKey.isEmpty()) rowKeyByProject.insert(projectKey, rowKey);
    }
    // 计划器已经把「必要前置未解决」沿依赖边回传给父行，所以这里只看用户选中的那几行。
    auto remaining = rowKeyByProject;
    for (const Presets::ModInstallRow &row : plan.rows) {
        const QString rowKey = remaining.take(row.key);
        if (row.fromDependency && rowKey.isEmpty()) continue;
        const QVariantMap info = replacements.value(rowKey).toMap();
        QString reason = row.problem;
        if (!row.isFailure()) {
            // 仅精确前置和上一轮自动选版可触发改选。手动锁定的发行版不可替换，
            // 同一发行版也不能悄悄更换预览已提供的文件元数据。
            const auto id = info.value(QStringLiteral("versionId")).toString();
            if (id.isEmpty()) continue;
            const bool previousPlan = info.value(QStringLiteral("planResolved")).toBool();
            const bool manual = info.value(QStringLiteral("lockVersion")).toBool() && !previousPlan;
            const bool pinned = row.pinnedVersionId == row.version.id && !row.pinSources.isEmpty();
            if (row.isDownload() && !row.version.id.isEmpty() && !row.file.filename.isEmpty()) {
                if (row.version.id != id) {
                    if (!manual && (pinned || previousPlan)) continue;
                } else if ((!info.contains(QStringLiteral("fileName")) ||
                            row.file.filename == info.value(QStringLiteral("fileName")).toString()) &&
                           (!info.contains(QStringLiteral("size")) ||
                            row.file.size == info.value(QStringLiteral("size")).toLongLong()) &&
                           (!info.contains(QStringLiteral("sha1")) ||
                            row.file.sha1.compare(info.value(QStringLiteral("sha1")).toString(),
                                                  Qt::CaseInsensitive) == 0)) {
                    continue;
                }
            }
            reason = QCoreApplication::translate("UpgradeModPreflight",
                "计划中的发行版或文件与预览不一致，请重新检查。");
        }
        BlockedMod blocked;
        blocked.rowKey = rowKey;
        blocked.projectKey = row.key;
        blocked.title = row.title.trimmed().isEmpty()
                            ? info.value(QStringLiteral("title")).toString()
                            : row.title;
        blocked.problem = reason;
        blocked.details = row.details;
        // 新增行（实例里本来没有）没有 `oldFile`：它只能改成「不安装」。
        blocked.added = !rowKey.isEmpty() && info.value(QStringLiteral("oldFile")).toString().isEmpty();
        verdict.blocked.append(blocked);
    }
    // 计划给每一根行最终选中的发行版：预览层据此回写并锁定，下载阶段不再自己挑。
    // 用户 / 评估层自己钉死的那一行（带 `lockVersion` 且不是预检写回的）不回写 —— 锁与前置锁
    // 撞上时计划自己会拦下来，不会静默换掉用户挑的那一版。预检写回的那几行（`planResolved`）
    // 下一趟照样回写，否则第二趟预检会把锁定抹掉、预览又回到「平台最新版」。
    for (const Presets::ModInstallRow &row : plan.rows) {
        if (row.fromDependency || row.status != Presets::ModInstallStatus::Download) continue;
        if (row.version.id.isEmpty() || row.file.filename.isEmpty()) continue;
        const QString rowKey = rowKeyByProject.value(row.key);
        if (rowKey.isEmpty()) continue;
        const QVariantMap info = replacements.value(rowKey).toMap();
        if (info.value(QStringLiteral("lockVersion")).toBool()
            && !info.value(QStringLiteral("planResolved")).toBool()) continue;
        ResolvedMod resolved;
        resolved.rowKey = rowKey;
        resolved.projectKey = row.key;
        resolved.title = row.title.trimmed().isEmpty()
                             ? info.value(QStringLiteral("title")).toString()
                             : row.title;
        resolved.versionId = row.version.id;
        resolved.versionNumber = row.version.versionNumber.isEmpty() ? row.version.id
                                                                    : row.version.versionNumber;
        resolved.fileName = row.file.filename;
        resolved.sha1 = row.file.sha1;
        resolved.size = row.file.size;
        resolved.url = row.file.url;
        resolved.pinSources = row.pinSources;
        resolved.previewVersionId = info.value(QStringLiteral("versionId")).toString();
        verdict.resolved.append(resolved);
        if (resolved.previewVersionId.isEmpty() || resolved.previewVersionId == resolved.versionId) {
            continue;
        }
        verdict.notes.append(resolved.pinSources.isEmpty()
            ? QCoreApplication::translate("UpgradeModPreflight",
                                          "「%1」按依赖闭包改用发行版 %2（预览时是 %3）。")
                  .arg(resolved.title, resolved.versionId, resolved.previewVersionId)
            : QCoreApplication::translate("UpgradeModPreflight",
                                          "「%1」按「%2」的精确前置要求改用发行版 %3（预览时是 %4）。")
                  .arg(resolved.title,
                       resolved.pinSources.join(QCoreApplication::translate("UpgradeModPreflight", "、")),
                       resolved.versionId, resolved.previewVersionId));
    }
    if (plan.ok && verdict.blocked.isEmpty() && !remaining.isEmpty()) {
        verdict.ok = false;
        verdict.problem = QCoreApplication::translate("UpgradeModPreflight",
            "计划中缺少已选文件「%1」，请重新检查。").arg(remaining.cbegin().value());
        return verdict;
    }
    verdict.ok = plan.ok && verdict.blocked.isEmpty();
    if (!verdict.ok && verdict.blocked.isEmpty()) {
        verdict.problem = plan.conflicts.isEmpty()
            ? QCoreApplication::translate("UpgradeModPreflight",
                                          "模组方案的必要前置无法解析，且未能定位到具体模组。")
            : plan.conflicts.join(QCoreApplication::translate("UpgradeModPreflight", "；"));
    }
    return verdict;
}

namespace {

bool validCatalogId(const QString &platform, const QString &id) {
    if (platform == QStringLiteral("modrinth")) {
        static const QRegularExpression base62(QStringLiteral("\\A[A-Za-z0-9]{1,64}\\z"));
        return base62.match(id).hasMatch();
    }
    if (platform != QStringLiteral("curseforge")) return false;
    bool ok = false;
    const qint64 value = id.toLongLong(&ok);
    return ok && value > 0 && value <= 9007199254740991LL && QString::number(value) == id;
}

}  // namespace

QList<VersionConflict> versionConflicts(const Presets::ModInstallPlan &plan,
                                       const QStringList &replaceRows, const QVariantMap &replacements) {
    if (plan.ok) return {};
    QHash<QString, QString> selected;
    QSet<QString> ambiguous;
    for (const auto &rowKey : replaceRows) {
        const auto info = replacements.value(rowKey).toMap();
        const auto key = info.value(QStringLiteral("projectKey")).toString();
        const auto platform = info.value(QStringLiteral("platform")).toString();
        const auto project = info.value(QStringLiteral("projectId")).toString();
        if (rowKey.isEmpty() || selected.contains(key) || !validCatalogId(platform, project) ||
            key != platform + QLatin1Char(':') + project) {
            ambiguous.insert(key);
            continue;
        }
        selected.insert(key, rowKey);
    }

    QSet<QString> seen;
    QSet<QString> confirmed;
    QHash<QString, QString> ownerByRelease;
    const auto registerRelease = [&](const QString &platform, const QString &id, const QString &key) {
        const QString release = platform + QLatin1Char(':') + id;
        const auto owner = ownerByRelease.constFind(release);
        if (owner == ownerByRelease.cend()) {
            ownerByRelease.insert(release, key);
        } else if (*owner != key) {
            ambiguous.insert(*owner);
            ambiguous.insert(key);
        }
    };
    for (const auto &row : plan.rows) {
        const auto &ref = row.reference;
        if (seen.contains(row.key) || !validCatalogId(ref.platform, ref.projectId) ||
            row.key != ref.key() || row.substituted || !validCatalogId(ref.platform, row.version.id) ||
            (!row.version.projectId.isEmpty() && row.version.projectId != ref.projectId)) {
            ambiguous.insert(row.key);
        }
        seen.insert(row.key);
        if (!row.version.id.isEmpty()) registerRelease(ref.platform, row.version.id, row.key);
        for (const auto &dep : row.version.dependencies) {
            if (dep.required() && !dep.projectId.isEmpty() && !dep.versionId.isEmpty())
                registerRelease(ref.platform, dep.versionId, ref.platform + QLatin1Char(':') + dep.projectId);
        }
        if (!selected.contains(row.key)) continue;
        const auto info = replacements.value(selected.value(row.key)).toMap();
        const auto version = info.value(QStringLiteral("versionId")).toString();
        if (!row.fromDependency && row.required && row.status != Presets::ModInstallStatus::AlreadyInstalled &&
            (ref.versionId.isEmpty() || ref.versionId == version) && row.version.id == version)
            confirmed.insert(row.key);
        else
            ambiguous.insert(row.key);
    }

    // 冲突行虽然已标为 Incompatible，仍保留原发行版及按加载器筛选后的依赖。
    // 版本反查已补齐的项目号也从这里读。没有项目号时不通过名字或错误文本推断。
    QHash<QString, VersionConflict> wanted;
    QSet<QString> conflictingRequirements;
    for (const auto &parent : plan.rows) {
        if (!parent.required) continue;
        const auto &platform = parent.reference.platform;
        for (const auto &dep : parent.version.dependencies) {
            if (!dep.required() || dep.projectId.isEmpty() || dep.versionId.isEmpty()) continue;
            const auto key = platform + QLatin1Char(':') + dep.projectId;
            if (!confirmed.contains(key)) continue;
            if (parent.key == key || ambiguous.contains(parent.key) ||
                (!parent.fromDependency && !confirmed.contains(parent.key)) ||
                !validCatalogId(platform, dep.versionId)) {
                conflictingRequirements.insert(key);
                continue;
            }
            auto &pin = wanted[key];
            if (!pin.versionId.isEmpty() && pin.versionId != dep.versionId) conflictingRequirements.insert(key);
            pin.rowKey = selected.value(key);
            pin.projectKey = key;
            pin.versionId = dep.versionId;
            const auto title = parent.title.trimmed().isEmpty() ? parent.key : parent.title.trimmed();
            if (!pin.requiredBy.contains(title)) pin.requiredBy.append(title);
        }
    }
    QList<VersionConflict> suggestions;
    for (const auto &row : plan.rows) {
        const auto pin = wanted.constFind(row.key);
        if (pin != wanted.cend() && !ambiguous.contains(row.key) && !conflictingRequirements.contains(row.key) &&
            pin->versionId != row.version.id)
            suggestions.append(*pin);
    }
    return suggestions;
}

QString nextStepText(const QList<BlockedMod> &blocked) {
    if (blocked.isEmpty()) return {};
    QStringList names;
    bool added = false;
    bool replaced = false;
    for (const BlockedMod &mod : blocked) {
        const QString name = mod.title.trimmed().isEmpty() ? mod.rowKey.trimmed() : mod.title.trimmed();
        if (!name.isEmpty()) {
            names.append(QCoreApplication::translate("UpgradeModPreflight", "「%1」").arg(name));
        }
        added |= mod.added;
        replaced |= !mod.added;
    }
    if (names.isEmpty()) return {};
    QString choice;
    if (replaced && added) {
        choice = QCoreApplication::translate(
            "UpgradeModPreflight", "「保留启用」或「禁用，保留文件」（新增的那一行改为「不安装」）");
    } else if (replaced) {
        choice = QCoreApplication::translate("UpgradeModPreflight", "「保留启用」或「禁用，保留文件」");
    } else {
        choice = QCoreApplication::translate("UpgradeModPreflight", "「不安装」");
    }
    return QCoreApplication::translate("UpgradeModPreflight",
                                      "下一步：把 %1 在模组表里改成 %2，重新检查后再执行更新。")
        .arg(names.join(QCoreApplication::translate("UpgradeModPreflight", "、")), choice);
}

}  // namespace UpgradeModPreflight
