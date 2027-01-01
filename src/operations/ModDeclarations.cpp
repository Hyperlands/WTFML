/**
 * @file ModDeclarations.cpp
 * @brief 模组声明解析（见 .hpp）。
 */

#include "ModDeclarations.hpp"

#include "util/ZipUtil.hpp"

#include <QFile>
#include <QFileInfo>

#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>

namespace {

QString tr(const char *text) {
    return QCoreApplication::translate("ModDeclarations", text);
}

const QStringList kLoaderIds{QStringLiteral("minecraft"), QStringLiteral("fabricloader"),
                             QStringLiteral("fabric-loader"), QStringLiteral("fabric"),
                             QStringLiteral("quilt_loader"), QStringLiteral("quilt-loader"),
                             QStringLiteral("quilt"), QStringLiteral("forge"),
                             QStringLiteral("neoforge"), QStringLiteral("java")};

bool isLoaderId(const QString &id) {
    return kLoaderIds.contains(id.toLower());
}

QString dependencyRangeText(const QJsonValue &value) {
    if (value.isString()) return value.toString().trimmed();
    if (value.isArray()) {
        QStringList parts;
        for (const QJsonValue &item : value.toArray()) {
            if (item.isString() && !item.toString().trimmed().isEmpty()) {
                parts.append(item.toString().trimmed());
            }
        }
        return parts.join(QStringLiteral(" || "));
    }
    return QString();
}

void appendRequiredDependency(QList<ModDeclarations::RequiredDependency> *dependencies,
                              const QString &id, const QString &range) {
    if (dependencies == nullptr || id.isEmpty()) return;
    for (const ModDeclarations::RequiredDependency &existing : *dependencies) {
        if (existing.id.compare(id, Qt::CaseInsensitive) == 0) return;
    }
    dependencies->append({id, range});
}

/// `depends` 对象里的键：加载器/游戏/java 归到各自的槽，其余是 required 模组前置。
void collectObjectDependencies(const QJsonObject &depends, QStringList *modIds,
                               QList<ModDeclarations::RequiredDependency> *dependencies) {
    for (auto it = depends.constBegin(); it != depends.constEnd(); ++it) {
        if (isLoaderId(it.key())) continue;
        if (modIds != nullptr && !modIds->contains(it.key())) modIds->append(it.key());
        appendRequiredDependency(dependencies, it.key(), dependencyRangeText(it.value()));
    }
}

/// Quilt 的依赖/冲突表是数组：`{"id":"minecraft","versions":"..."}`。
/// 取同一个 id 的所有范围；多个不同范围时返回空（调用方记 problem）。
QJsonValue quiltRange(const QJsonArray &list, const QString &id, QString *problem) {
    QStringList ranges;
    for (const QJsonValue &value : list) {
        const QJsonObject entry = value.toObject();
        if (entry.value(QStringLiteral("optional")).toBool() || entry.contains(QStringLiteral("unless"))) continue;
        if (entry.value(QStringLiteral("id")).toString() != id) continue;
        const QJsonValue versions = entry.value(QStringLiteral("versions"));
        if (versions.isString()) {
            ranges.append(versions.toString());
        } else if (versions.isArray()) {
            for (const QJsonValue &one : versions.toArray()) {
                if (one.isString()) ranges.append(one.toString());
            }
        } else if (problem != nullptr) {
            *problem = QCoreApplication::translate("ModDeclarations",
                                                   "Quilt 的 %1 依赖版本不是字符串或数组").arg(id);
        }
    }
    ranges.removeDuplicates();
    if (ranges.size() > 1) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("ModDeclarations",
                                                   "Quilt 的 %1 有多个不同的版本范围").arg(id);
        }
        return QJsonValue();
    }
    return ranges.isEmpty() ? QJsonValue() : QJsonValue(ranges.constFirst());
}

void collectQuiltDependencies(const QJsonArray &list, QStringList *modIds,
                              QList<ModDeclarations::RequiredDependency> *dependencies) {
    for (const QJsonValue &value : list) {
        const QJsonObject entry = value.toObject();
        if (entry.value(QStringLiteral("optional")).toBool() || entry.contains(QStringLiteral("unless"))) continue;
        const QString id = value.isString() ? value.toString() : entry.value(QStringLiteral("id")).toString();
        if (id.isEmpty() || isLoaderId(id)) continue;
        if (modIds != nullptr && !modIds->contains(id)) modIds->append(id);
        appendRequiredDependency(dependencies, id,
                                 dependencyRangeText(entry.value(QStringLiteral("versions"))));
    }
}

/// 从 `mods.toml` 里读三类依赖：minecraft / 加载器自己 / java，外加 required 的前置 mod id。
/// 同一个类别出现多个**不同**范围时记 problem（不替用户挑一个）。
struct TomlRequirements {
    QJsonValue game;
    QJsonValue loader;
    QJsonValue java;
    QStringList requiredModIds;
    QList<ModDeclarations::RequiredDependency> requiredDependencies;
    QHash<QString, QString> incompatible;
    QString problem;
};

TomlRequirements tomlRequirements(const QByteArray &bytes, const QString &loaderId,
                                  QStringList *loaderIds, ModDeclarations::RuntimeSide runtime) {
    TomlRequirements result;
    const QString text = QString::fromUtf8(bytes);
    auto blocks = QRegularExpression(QStringLiteral(
        "(?ms)^\\s*\\[\\[dependencies\\.[^\\]]+\\]\\]\\s*(.*?)(?=^\\s*\\[|\\z)"))
                      .globalMatch(text);
    QHash<QString, QString> ranges;
    while (blocks.hasNext()) {
        const QString block = blocks.next().captured(1);
        const auto id = QRegularExpression(QStringLiteral("(?m)^\\s*modId\\s*=\\s*[\"']([^\"']+)[\"']"))
                            .match(block);
        if (!id.hasMatch()) continue;
        const auto type = QRegularExpression(QStringLiteral("(?m)^\\s*type\\s*=\\s*[\"']([^\"']+)[\"']"))
                              .match(block);
        const bool incompatible = type.captured(1) == QStringLiteral("incompatible");
        if (type.hasMatch() && !incompatible && type.captured(1) != QStringLiteral("required")) continue;
        // side 限定的是这一条依赖，并非整个模组。
        if (runtime != ModDeclarations::RuntimeSide::Any) {
            static const QRegularExpression sideRe(QStringLiteral("(?m)^\\s*side\\s*=\\s*[\"']([^\"']+)[\"']"));
            const QString side = sideRe.match(block).captured(1).toUpper();
            if ((runtime == ModDeclarations::RuntimeSide::Client && side == QStringLiteral("SERVER")) ||
                (runtime == ModDeclarations::RuntimeSide::Server && side == QStringLiteral("CLIENT"))) continue;
        }
        const auto mandatory = QRegularExpression(
            QStringLiteral("(?m)^\\s*mandatory\\s*=\\s*(true|false)")).match(block);
        if (mandatory.hasMatch() && mandatory.captured(1) == QStringLiteral("false")) continue;
        const QString key = id.captured(1).trimmed();
        const auto range = QRegularExpression(
            QStringLiteral("(?m)^\\s*versionRange\\s*=\\s*[\"']([^\"']+)[\"']")).match(block);
        if (incompatible) {
            if (range.hasMatch()) result.incompatible.insert(key.toLower(), range.captured(1).trimmed());
            continue;
        }
        if (!range.hasMatch()) {
            result.problem = QCoreApplication::translate("ModDeclarations",
                                                          "依赖块缺少 versionRange");
            continue;
        }
        const QString value = range.captured(1).trimmed();
        if (key.toLower() == QStringLiteral("minecraft") || key == loaderId ||
            key.toLower() == QStringLiteral("java")) {
            if (!value.startsWith('[') && !value.startsWith('(')) {
                result.problem = QCoreApplication::translate("ModDeclarations",
                                                              "%1 的版本范围语法无效：%2").arg(key, value);
                continue;
            }
            if (ranges.contains(key) && ranges.value(key) != value) {
                result.problem = QCoreApplication::translate("ModDeclarations",
                                                              "%1 有多个不同的版本范围").arg(key);
                continue;
            }
            ranges.insert(key, value);
            continue;
        }
        if (isLoaderId(key)) {
            if (loaderIds != nullptr && !loaderIds->contains(key)) loaderIds->append(key);
            continue;
        }
        if (!result.requiredModIds.contains(key)) result.requiredModIds.append(key);
        appendRequiredDependency(&result.requiredDependencies, key, value);
    }
    if (ranges.contains(QStringLiteral("minecraft"))) {
        result.game = QJsonValue(ranges.value(QStringLiteral("minecraft")));
    }
    if (ranges.contains(loaderId)) result.loader = QJsonValue(ranges.value(loaderId));
    if (ranges.contains(QStringLiteral("java"))) {
        result.java = QJsonValue(ranges.value(QStringLiteral("java")));
    }
    return result;
}

ModDeclarations::Loader loaderForEntry(const QString &entryName) {
    if (entryName == QStringLiteral("fabric.mod.json")) return ModDeclarations::Loader::Fabric;
    if (entryName == QStringLiteral("quilt.mod.json")) return ModDeclarations::Loader::Quilt;
    if (entryName == QStringLiteral("META-INF/neoforge.mods.toml")) {
        return ModDeclarations::Loader::NeoForge;
    }
    if (entryName == QStringLiteral("META-INF/mods.toml")) return ModDeclarations::Loader::Forge;
    if (entryName == QStringLiteral("mcmod.info")) return ModDeclarations::Loader::Forge;
    return ModDeclarations::Loader::Unknown;
}

}  // namespace

namespace ModDeclarations {

QString loaderKey(Loader loader) {
    switch (loader) {
    case Loader::Fabric: return QStringLiteral("fabric");
    case Loader::Quilt: return QStringLiteral("quilt");
    case Loader::Forge: return QStringLiteral("forge");
    case Loader::NeoForge: return QStringLiteral("neoforge");
    case Loader::Unknown: break;
    }
    return QStringLiteral("unknown");
}

Loader loaderFromKey(const QString &key) {
    const QString lowered = key.trimmed().toLower();
    if (lowered == QStringLiteral("fabric")) return Loader::Fabric;
    if (lowered == QStringLiteral("quilt")) return Loader::Quilt;
    if (lowered == QStringLiteral("forge")) return Loader::Forge;
    if (lowered == QStringLiteral("neoforge")) return Loader::NeoForge;
    return Loader::Unknown;
}

QStringList metadataEntries() {
    return {QStringLiteral("fabric.mod.json"), QStringLiteral("quilt.mod.json"),
            QStringLiteral("META-INF/neoforge.mods.toml"), QStringLiteral("META-INF/mods.toml"),
            QStringLiteral("mcmod.info"), QStringLiteral("META-INF/jarjar/metadata.json"),
            QStringLiteral("META-INF/MANIFEST.MF")};
}

bool Mod::hasUsableDeclaration() const {
    for (const Declaration &declaration : declarations) {
        if (declaration.problem.isEmpty() && !declaration.game.isNull() &&
            !declaration.game.isUndefined()) {
            return true;
        }
    }
    return false;
}

bool parseEntry(const QString &entryName, const QByteArray &bytes, Declaration *declaration,
                QStringList *requiredModIds, QStringList *requiredLoaderIds, RuntimeSide side) {
    if (declaration == nullptr) return false;
    *declaration = Declaration{};
    declaration->loader = loaderForEntry(entryName);
    declaration->entryName = entryName;
    declaration->basis = entryName;
    declaration->mavenRanges = entryName.endsWith(QStringLiteral(".toml"));
    const Loader loader = declaration->loader;

    if (loader == Loader::Fabric) {
        QJsonParseError parse{};
        const QJsonDocument document = QJsonDocument::fromJson(bytes, &parse);
        if (parse.error != QJsonParseError::NoError || !document.isObject()) {
            declaration->problem = tr("Fabric 声明不是有效 JSON 对象");
            return false;
        }
        const QJsonObject object = document.object();
        const QString env = object.value(QStringLiteral("environment")).toString().trimmed().toLower();
        if (env == QStringLiteral("client") || env == QStringLiteral("server") ||
            env == QStringLiteral("*")) {
            declaration->environment = env;
        }
        const QJsonObject depends = object.value(QStringLiteral("depends")).toObject();
        declaration->game = depends.value(QStringLiteral("minecraft"));
        declaration->basis += QStringLiteral(" / depends.minecraft");
        declaration->loaderRange = depends.value(QStringLiteral("fabricloader"));
        declaration->loaderBasis = declaration->basis + QStringLiteral(" / fabricloader");
        declaration->javaRange = depends.value(QStringLiteral("java"));
        declaration->javaBasis = declaration->basis + QStringLiteral(" / java");
        declaration->breaks =
            object.value(QStringLiteral("breaks")).toObject().value(QStringLiteral("minecraft"));
        const QJsonObject breaksObject = object.value(QStringLiteral("breaks")).toObject();
        for (auto it = breaksObject.constBegin(); it != breaksObject.constEnd(); ++it) {
            const QString id = it.key().trimmed().toLower();
            if (id.isEmpty() || id == QStringLiteral("minecraft")) continue;
            declaration->breaksById.insert(id, dependencyRangeText(it.value()));
        }
        collectObjectDependencies(depends, requiredModIds, &declaration->requiredDependencies);
        if (requiredLoaderIds != nullptr) requiredLoaderIds->append(QStringLiteral("fabricloader"));
        // `provides`：别名 id，不是依赖。依赖判定要认它，否则"提供了但没装"会被误报成缺前置。
        for (const QJsonValue &value : object.value(QStringLiteral("provides")).toArray()) {
            const QString id = value.toString().trimmed();
            if (!id.isEmpty() && !declaration->providedIds.contains(id)) {
                declaration->providedIds.append(id);
            }
        }
        // `jars[].file`：嵌套 JAR 的**声明路径**（规范里就靠它，不扫全包）。
        for (const QJsonValue &value : object.value(QStringLiteral("jars")).toArray()) {
            const QString path = value.toObject().value(QStringLiteral("file")).toString().trimmed();
            if (!path.isEmpty() && !declaration->nestedJarEntries.contains(path)) {
                declaration->nestedJarEntries.append(path);
            }
        }
        return true;
    }

    if (loader == Loader::Quilt) {
        QJsonParseError parse{};
        const QJsonDocument document = QJsonDocument::fromJson(bytes, &parse);
        if (parse.error != QJsonParseError::NoError || !document.isObject()) {
            declaration->problem = tr("Quilt 声明不是有效 JSON 对象");
            return false;
        }
        const QJsonObject object = document.object();
        const QString env = object.value(QStringLiteral("minecraft")).toObject()
                                .value(QStringLiteral("environment")).toString().trimmed().toLower();
        if (env == QStringLiteral("client") || env == QStringLiteral("server") ||
            env == QStringLiteral("*")) {
            declaration->environment = env;
        }
        // 标准 Quilt 声明在 quilt_loader 下，旧包的根级字段只在对应键缺失时回退。
        const QJsonObject quilt = object.value(QStringLiteral("quilt_loader")).toObject();
        const auto list = [&](const QString &key) {
            return (quilt.contains(key) ? quilt : object).value(key).toArray();
        };
        const QJsonArray depends = list(QStringLiteral("depends"));
        const QJsonArray breaks = list(QStringLiteral("breaks"));
        for (const QJsonValue &value : list(QStringLiteral("provides"))) {
            const QString id = value.isString() ? value.toString() : value.toObject().value(QStringLiteral("id")).toString();
            if (!id.isEmpty() && !declaration->providedIds.contains(id)) declaration->providedIds.append(id);
        }
        for (const QJsonValue &value : list(QStringLiteral("jars"))) {
            const QString path = value.isString() ? value.toString() : value.toObject().value(QStringLiteral("file")).toString();
            if (!path.isEmpty() && !declaration->nestedJarEntries.contains(path)) declaration->nestedJarEntries.append(path);
        }
        QString problem;
        declaration->game = quiltRange(depends, QStringLiteral("minecraft"), &problem);
        declaration->basis += QStringLiteral(" / depends[minecraft]");
        declaration->loaderRange = quiltRange(depends, QStringLiteral("quilt_loader"), &problem);
        declaration->loaderBasis =
            declaration->basis + QStringLiteral(" / quilt_loader");
        declaration->javaRange = quiltRange(depends, QStringLiteral("java"), &problem);
        declaration->javaBasis = declaration->basis + QStringLiteral(" / java");
        declaration->breaks = quiltRange(breaks, QStringLiteral("minecraft"), &problem);
        for (const QJsonValue &value : breaks) {
            const QJsonObject entry = value.toObject();
            if (entry.contains(QStringLiteral("unless"))) continue;
            const QString id = (value.isString() ? value.toString() : entry.value(QStringLiteral("id")).toString()).trimmed().toLower();
            if (id.isEmpty() || id == QStringLiteral("minecraft")) continue;
            // 同一个 id 写了两条时只留第一条，不替用户挑哪一条是真的。
            if (declaration->breaksById.contains(id)) continue;
            declaration->breaksById.insert(id, entry.contains(QStringLiteral("versions"))
                ? dependencyRangeText(entry.value(QStringLiteral("versions"))) : QStringLiteral("*"));
        }
        declaration->problem = problem;
        collectQuiltDependencies(depends, requiredModIds, &declaration->requiredDependencies);
        if (requiredLoaderIds != nullptr) requiredLoaderIds->append(QStringLiteral("quilt_loader"));
        return true;
    }

    if (loader == Loader::Forge || loader == Loader::NeoForge) {
        if (entryName.endsWith(QStringLiteral(".toml"))) {
            // Forge 的 clientSideOnly 位于首个 TOML 表之前。依赖块的 side 和握手
            // displayTest 均不能证明整个模组仅用于客户端。遇到多行字符串不继续猜。
            if (loader == Loader::Forge) {
                static const QRegularExpression clientOnly(
                    QStringLiteral("^clientSideOnly\\s*=\\s*true\\s*(?:#.*)?$"));
                for (const auto &line : QString::fromUtf8(bytes).split(QLatin1Char('\n'))) {
                    const QString value = line.trimmed();
                    if (value.startsWith(QLatin1Char('#'))) continue;
                    if (value.startsWith(QLatin1Char('[')) || value.contains(QStringLiteral("\"\"\"")) ||
                        value.contains(QStringLiteral("'''"))) break;
                    if (clientOnly.match(value).hasMatch()) {
                        declaration->environment = QStringLiteral("client");
                        break;
                    }
                }
            }
            const QString loaderId = loader == Loader::NeoForge ? QStringLiteral("neoforge")
                                                                : QStringLiteral("forge");
            const TomlRequirements requirements =
                tomlRequirements(bytes, loaderId, requiredLoaderIds, side);
            declaration->breaksById = requirements.incompatible;
            declaration->game = requirements.game;
            declaration->basis += QStringLiteral(" / minecraft.versionRange");
            declaration->loaderRange = requirements.loader;
            declaration->loaderBasis = declaration->basis + QStringLiteral(" / ") + loaderId;
            declaration->javaRange = requirements.java;
            declaration->javaBasis = declaration->basis + QStringLiteral(" / java");
            declaration->problem = requirements.problem;
            if (requiredModIds != nullptr) requiredModIds->append(requirements.requiredModIds);
            declaration->requiredDependencies = requirements.requiredDependencies;
            return true;
        }
        // mcmod.info：数组 / {modList:[...]} / 单个对象都认。
        QJsonParseError parse{};
        const QJsonDocument document = QJsonDocument::fromJson(bytes, &parse);
        if (parse.error != QJsonParseError::NoError) {
            declaration->problem = tr("mcmod.info 无法解析（%1）").arg(parse.errorString());
            return false;
        }
        QList<QJsonObject> entries;
        if (document.isArray()) {
            for (const QJsonValue &value : document.array()) entries.append(value.toObject());
        } else if (document.isObject()) {
            const QJsonObject object = document.object();
            if (object.value(QStringLiteral("modList")).isArray()) {
                for (const QJsonValue &value : object.value(QStringLiteral("modList")).toArray()) {
                    entries.append(value.toObject());
                }
            } else {
                entries.append(object);
            }
        }
        QStringList ranges;
        for (const QJsonObject &entry : entries) {
            const QJsonValue accepted = entry.value(QStringLiteral("acceptedMinecraftVersions"));
            if (accepted.isString()) {
                ranges.append(accepted.toString());
            } else if (accepted.isArray()) {
                for (const QJsonValue &one : accepted.toArray()) {
                    if (one.isString()) ranges.append(one.toString());
                }
            }
            if (requiredModIds != nullptr) {
                for (const QJsonValue &required :
                     entry.value(QStringLiteral("requiredMods")).toArray()) {
                    QString id = required.toString().trimmed();
                    const int at = id.indexOf(QLatin1Char('@'));
                    if (at > 0) id = id.left(at);
                    if (!id.isEmpty() && !isLoaderId(id) && !requiredModIds->contains(id)) {
                        requiredModIds->append(id);
                    }
                    if (!id.isEmpty() && !isLoaderId(id)) {
                        const QString raw = required.toString().trimmed();
                        const int at = raw.indexOf(QLatin1Char('@'));
                        appendRequiredDependency(&declaration->requiredDependencies, id,
                                                 at > 0 ? raw.mid(at + 1).trimmed() : QString());
                    }
                }
            }
        }
        ranges.removeDuplicates();
        declaration->basis += QStringLiteral(" / acceptedMinecraftVersions");
        if (ranges.size() == 1) {
            declaration->game = ranges.constFirst();
        } else if (ranges.size() > 1) {
            declaration->problem = tr("mcmod.info 中多个 mod 的 acceptedMinecraftVersions 不一致");
        } else {
            declaration->problem = tr("mcmod.info 缺少 acceptedMinecraftVersions");
        }
        if (requiredLoaderIds != nullptr) requiredLoaderIds->append(QStringLiteral("forge"));
        return true;
    }

    declaration->problem = tr("不认识的声明文件：%1").arg(entryName);
    return false;
}

void parse(const QString &fileName, const QHash<QString, QByteArray> &entries,
           const QHash<QString, QString> &entryProblems, Mod *mod, RuntimeSide side) {
    if (mod == nullptr) return;
    *mod = Mod{};
    mod->fileName = fileName;
    const auto readProblem = [&](const QString &entry, Loader loader) {
        Declaration declaration;
        declaration.loader = loader;
        declaration.entryName = entry;
        declaration.basis = entry;
        declaration.problem = entryProblems.value(entry);
        mod->declarations.append(declaration);
    };
    const auto parseJson = [&](const QString &entry) {
        Declaration declaration;
        if (!parseEntry(entry, entries.value(entry), &declaration, &mod->requiredModIds,
                        &mod->requiredLoaderIds, side)) {
            mod->declarations.append(declaration);
            return;
        }
        mod->declarations.append(declaration);
        for (const RequiredDependency &dependency : declaration.requiredDependencies) {
            appendRequiredDependency(&mod->requiredDependencies, dependency.id, dependency.range);
        }
    };
    if (entryProblems.contains(QStringLiteral("fabric.mod.json"))) {
        readProblem(QStringLiteral("fabric.mod.json"), Loader::Fabric);
    } else if (entries.contains(QStringLiteral("fabric.mod.json"))) {
        parseJson(QStringLiteral("fabric.mod.json"));
        const QJsonObject object =
            QJsonDocument::fromJson(entries.value(QStringLiteral("fabric.mod.json"))).object();
        mod->modId = object.value(QStringLiteral("id")).toString();
        mod->name = object.value(QStringLiteral("name")).toString();
        mod->version = object.value(QStringLiteral("version")).toString();
    }
    if (entryProblems.contains(QStringLiteral("quilt.mod.json"))) {
        readProblem(QStringLiteral("quilt.mod.json"), Loader::Quilt);
    } else if (entries.contains(QStringLiteral("quilt.mod.json"))) {
        parseJson(QStringLiteral("quilt.mod.json"));
        const QJsonObject object =
            QJsonDocument::fromJson(entries.value(QStringLiteral("quilt.mod.json"))).object();
        const QJsonObject loader = object.value(QStringLiteral("quilt_loader")).toObject();
        mod->modId = loader.value(QStringLiteral("id")).toString();
        mod->version = loader.value(QStringLiteral("version")).toString();
        mod->name = loader.value(QStringLiteral("metadata")).toObject().value(QStringLiteral("name")).toString();
    }
    for (const QString &entry : {QStringLiteral("META-INF/neoforge.mods.toml"),
                                 QStringLiteral("META-INF/mods.toml")}) {
        const Loader loader = loaderForEntry(entry);
        if (entryProblems.contains(entry)) {
            readProblem(entry, loader);
            continue;
        }
        if (!entries.contains(entry)) continue;
        parseJson(entry);
        // 首项用来展示，其余 [[mods]] 同样可满足前置。
        const QString text = QString::fromUtf8(entries.value(entry));
        static const QRegularExpression modsBlock(
            QStringLiteral("(?ms)^\\s*\\[\\[mods\\]\\]\\s*(.*?)(?=^\\s*\\[\\[|\\z)"));
        auto mods = modsBlock.globalMatch(text);
        while (mods.hasNext()) {
            const QString block = mods.next().captured(1);
            const auto value = [&block](const QString &key) {
                const auto match = QRegularExpression(
                    QStringLiteral("(?m)^\\s*%1\\s*=\\s*[\"']([^\"']*)[\"']").arg(key))
                                       .match(block);
                return match.hasMatch() ? match.captured(1) : QString();
            };
            const QString id = value(QStringLiteral("modId"));
            if (mod->modId.isEmpty()) mod->modId = id;
            if (!id.isEmpty() && id != mod->modId && !mod->providedIds.contains(id)) {
                mod->providedIds.append(id);
                mod->providedVersions.insert(id.toLower(), value(QStringLiteral("version")));
            }
            if (mod->version.isEmpty()) mod->version = value(QStringLiteral("version"));
            if (mod->name.isEmpty()) mod->name = value(QStringLiteral("displayName"));
        }
    }
    if (entryProblems.contains(QStringLiteral("mcmod.info"))) {
        readProblem(QStringLiteral("mcmod.info"), Loader::Forge);
    } else if (entries.contains(QStringLiteral("mcmod.info"))) {
        parseJson(QStringLiteral("mcmod.info"));
        const QJsonDocument document =
            QJsonDocument::fromJson(entries.value(QStringLiteral("mcmod.info")));
        QList<QJsonObject> list;
        if (document.isArray()) {
            for (const QJsonValue &value : document.array()) list.append(value.toObject());
        } else if (document.object().value(QStringLiteral("modList")).isArray()) {
            for (const QJsonValue &value : document.object().value(QStringLiteral("modList")).toArray()) {
                list.append(value.toObject());
            }
        } else if (document.isObject()) {
            list.append(document.object());
        }
        for (const QJsonObject &entry : list) {
            if (mod->modId.isEmpty()) mod->modId = entry.value(QStringLiteral("modid")).toString();
            if (mod->name.isEmpty()) mod->name = entry.value(QStringLiteral("name")).toString();
            if (mod->version.isEmpty()) mod->version = entry.value(QStringLiteral("version")).toString();
        }
    }
    if (entries.contains(QStringLiteral("META-INF/jarjar/metadata.json"))) {
        QJsonParseError jarjarErr{};
        const QJsonDocument jarjarDoc =
            QJsonDocument::fromJson(entries.value(QStringLiteral("META-INF/jarjar/metadata.json")),
                                    &jarjarErr);
        if (jarjarErr.error == QJsonParseError::NoError && jarjarDoc.isObject()) {
            for (const QJsonValue &item :
                 jarjarDoc.object().value(QStringLiteral("jars")).toArray()) {
                const QString path = item.toObject().value(QStringLiteral("path")).toString().trimmed();
                if (!path.isEmpty() && !mod->nestedJarEntries.contains(path)) {
                    mod->nestedJarEntries.append(path);
                }
            }
        }
    }
    if (entries.contains(QStringLiteral("META-INF/MANIFEST.MF"))) {
        const QString manifest = QString::fromUtf8(entries.value(QStringLiteral("META-INF/MANIFEST.MF")));
        static const QRegularExpression fmlTypeRe(
            QStringLiteral("(?mi)^\\s*FMLModType\\s*:\\s*([A-Za-z0-9_\\-]+)\\s*$"));
        const auto match = fmlTypeRe.match(manifest);
        if (match.hasMatch()) mod->fmlModType = match.captured(1).trimmed().toUpper();
    }
    if (mod->declarations.isEmpty() && mod->nestedJarEntries.isEmpty() && mod->fmlModType.isEmpty()) {
        mod->problem = tr("JAR 中没有可识别的模组声明");
    }
    mod->requiredModIds.removeDuplicates();
    mod->requiredLoaderIds.removeDuplicates();
    // 这个文件**提供**哪些 id：自己的 id + 各条声明的 `provides`。
    // 嵌套 JAR 里的 id 由 `collectEmbeddedIds()` 另行补进来（它要解包，不在这里做）。
    if (!mod->modId.isEmpty()) {
        mod->providedIds.append(mod->modId);
        if (!mod->version.isEmpty()) {
            mod->providedVersions.insert(mod->modId.toLower(), mod->version);
        }
    }
    for (const Declaration &declaration : mod->declarations) {
        if (mod->environment.isEmpty() && !declaration.environment.isEmpty()) {
            mod->environment = declaration.environment;
        }
        for (const QString &id : declaration.providedIds) {
            if (!id.isEmpty() && !mod->providedIds.contains(id)) mod->providedIds.append(id);
            if (!id.isEmpty() && !mod->version.isEmpty() &&
                !mod->providedVersions.contains(id.toLower())) {
                mod->providedVersions.insert(id.toLower(), mod->version);
            }
        }
    }
}

QStringList nestedJarEntries(const Mod &mod) {
    QStringList entries;
    for (const QString &entry : mod.nestedJarEntries) {
        if (!entry.isEmpty() && !entries.contains(entry)) entries.append(entry);
    }
    for (const Declaration &declaration : mod.declarations) {
        for (const QString &entry : declaration.nestedJarEntries) {
            if (!entries.contains(entry)) entries.append(entry);
        }
    }
    return entries;
}

void collectEmbeddedIds(Mod *mod, const QString &archivePath, int maxDepth, int maxJars,
                        qint64 maxBytes, const QString &stagingDir) {
    if (mod == nullptr || archivePath.isEmpty() || stagingDir.isEmpty()) return;
    struct Level {
        QString archive;
        int depth = 0;
    };
    QList<Level> queue;
    for (const QString &entry : nestedJarEntries(*mod)) {
        queue.append({archivePath + QLatin1Char('#') + entry, 1});
    }
    int read = 0;
    qint64 bytes = 0;
    while (!queue.isEmpty() && read < maxJars) {
        const Level item = queue.takeFirst();
        if (item.depth > maxDepth) continue;
        const int hash = item.archive.indexOf(QLatin1Char('#'));
        const QString outer = item.archive.left(hash);
        const QString entry = item.archive.mid(hash + 1);
        // 只解声明过的那一个条目到一个临时文件；路径穿越由 ZipUtil 的条目名解析挡住
        // （`extractEntryToFile` 只写 targetPath，不会按条目名在盘上建路径）。
        const QString target = stagingDir + QStringLiteral("/nested-%1-%2.jar")
                                                .arg(read)
                                                .arg(QString::number(qHash(entry)));
        QString problem;
        if (ZipUtil::extractEntryToFile(outer, entry, target, &problem) != ZipUtil::EntryStatus::Ok) {
            continue;  // 读不出来就跳过：调用方按"认不出"处理，不据此报缺前置
        }
        const qint64 size = QFileInfo(target).size();
        bytes += size;
        if (bytes > maxBytes) {
            QFile::remove(target);
            break;
        }
        ++read;
        const QHash<QString, ZipUtil::ArchiveMetadata> batch =
            ZipUtil::readMetadataBatch({target}, metadataEntries(), &problem);
        const ZipUtil::ArchiveMetadata metadata = batch.value(target);
        if (!problem.isEmpty() || metadata.entries.isEmpty()) {
            QFile::remove(target);
            continue;
        }
        Mod nested;
        parse(QFileInfo(target).fileName(), metadata.entries, metadata.entryProblems, &nested);
        if (!nested.modId.isEmpty() && !mod->embeddedIds.contains(nested.modId)) {
            mod->embeddedIds.append(nested.modId);
        }
        if (!nested.modId.isEmpty() && !mod->providedIds.contains(nested.modId)) {
            mod->providedIds.append(nested.modId);
        }
        if (!nested.modId.isEmpty() && !nested.version.isEmpty() &&
            !mod->providedVersions.contains(nested.modId.toLower())) {
            mod->providedVersions.insert(nested.modId.toLower(), nested.version);
        }
        if (!nested.modId.isEmpty()) {
            bool exists = false;
            for (const EmbeddedMod &existing : std::as_const(mod->embeddedMods)) {
                if (existing.id.compare(nested.modId, Qt::CaseInsensitive) == 0) {
                    exists = true;
                    break;
                }
            }
            if (!exists) {
                EmbeddedMod embedded;
                embedded.id = nested.modId;
                embedded.version = nested.version;
                embedded.requiredDependencies = nested.requiredDependencies;
                for (const Declaration &decl : nested.declarations) {
                    if (embedded.game.isUndefined() || embedded.game.isNull()) {
                        embedded.game = decl.game;
                    }
                }
                if (metadata.entries.contains(QStringLiteral("fabric.mod.json"))) {
                    const QJsonObject obj =
                        QJsonDocument::fromJson(metadata.entries.value(QStringLiteral("fabric.mod.json")))
                            .object()
                            .value(QStringLiteral("breaks"))
                            .toObject();
                    for (auto it = obj.constBegin(); it != obj.constEnd(); ++it) {
                        const QString key = it.key().trimmed().toLower();
                        if (!key.isEmpty()) embedded.breaks.insert(key, dependencyRangeText(it.value()));
                    }
                } else if (metadata.entries.contains(QStringLiteral("quilt.mod.json"))) {
                    const QJsonArray arr =
                        QJsonDocument::fromJson(metadata.entries.value(QStringLiteral("quilt.mod.json")))
                            .object()
                            .value(QStringLiteral("quilt_loader"))
                            .toObject()
                            .value(QStringLiteral("breaks"))
                            .toArray();
                    for (const QJsonValue &val : arr) {
                        const QJsonObject item = val.toObject();
                        const QString key = item.value(QStringLiteral("id")).toString().trimmed().toLower();
                        if (!key.isEmpty()) {
                            embedded.breaks.insert(
                                key, dependencyRangeText(item.value(QStringLiteral("versions"))));
                        }
                    }
                }
                mod->embeddedMods.append(embedded);
            }
        }
        for (const QString &id : nested.providedIds) {
            if (!id.isEmpty() && !mod->providedIds.contains(id)) mod->providedIds.append(id);
            if (!id.isEmpty() && nested.providedVersions.contains(id.toLower()) &&
                !mod->providedVersions.contains(id.toLower())) {
                mod->providedVersions.insert(id.toLower(), nested.providedVersions.value(id.toLower()));
            }
        }
        // 嵌套 JAR 还可以再嵌套（官方规范允许）：继续排队，深度与条数都有上限。
        for (const QString &deeper : nestedJarEntries(nested)) {
            queue.append({target + QLatin1Char('#') + deeper, item.depth + 1});
        }
        QFile::remove(target);
    }
}

}  // namespace ModDeclarations
