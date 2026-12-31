/**
 * @file AgentMixinOwnership.cpp
 * @brief mixin 配置归属（见 .hpp）。
 */

#include "AgentMixinOwnership.hpp"

#include "../util/ZipUtil.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QStringList>

namespace {

/// 单个外层 JAR 最多读多少个嵌套包（Fabric API 那类包有 50+ 个子模块）。
constexpr int kMaxNestedJars = 64;
/// 单个嵌套包的大小上限；超过就不读进内存。
constexpr qint64 kMaxNestedEntryBytes = 16LL * 1024 * 1024;

QString tr(const char *text) {
    return QCoreApplication::translate("AgentMixinOwnership", text);
}

QString findDeclaration(const QHash<QString, QByteArray> &declarations, const QString &name) {
    const auto direct = declarations.constFind(name);
    if (direct != declarations.constEnd()) return QString::fromUtf8(direct.value());
    for (auto it = declarations.constBegin(); it != declarations.constEnd(); ++it) {
        if (it.key().compare(name, Qt::CaseInsensitive) == 0) return QString::fromUtf8(it.value());
    }
    return QString();
}

/// `mixins` / `mixin` 数组：元素是字符串，或者是带 `config` 的对象。
void collectJsonMixins(const QJsonValue &value, QStringList *configs) {
    if (value.isString()) {
        configs->append(value.toString());
        return;
    }
    if (!value.isArray()) return;
    for (const QJsonValue &item : value.toArray()) {
        if (item.isString()) {
            configs->append(item.toString());
        } else if (item.isObject()) {
            const QString config = item.toObject().value(QStringLiteral("config")).toString();
            if (!config.isEmpty()) configs->append(config);
        }
    }
}

/// `mods.toml` 里 `[[mixins]]` 段下的 `config = "..."`；`modId = "..."` 只取 `[[mods]]` 段里的第一处
/// —— `[[dependencies.<id>]]` 段里也有 `modId`（被依赖的那个），排在前面时不能当成本模组的 id。
void collectTomlMixins(const QString &text, QString *modId, QStringList *configs) {
    static const QRegularExpression modIdPattern(
        QStringLiteral(R"(^\s*modId\s*=\s*["']([^"']+)["'])"));
    static const QRegularExpression sectionPattern(QStringLiteral(R"(^\s*\[\[?\s*([^\]]+?)\s*\]?\])"));
    static const QRegularExpression configPattern(
        QStringLiteral(R"(^\s*config\s*=\s*["']([^"']+)["'])"));
    bool inMixins = false;
    bool inMods = false;
    const QStringList lines = text.split(QLatin1Char('\n'));
    for (const QString &line : lines) {
        const auto section = sectionPattern.match(line);
        if (section.hasMatch()) {
            const QString name = section.captured(1).trimmed();
            inMixins = name.startsWith(QStringLiteral("mixins"));
            inMods = name == QStringLiteral("mods") || name.startsWith(QStringLiteral("mods."));
            continue;
        }
        if (inMods && modId->isEmpty()) {
            const auto id = modIdPattern.match(line);
            if (id.hasMatch()) *modId = id.captured(1);
        }
        if (!inMixins) continue;
        const auto config = configPattern.match(line);
        if (config.hasMatch()) configs->append(config.captured(1));
    }
}

/// `META-INF/MANIFEST.MF` 的 `MixinConfigs:`（折行以单个空格继续）。
QStringList manifestMixins(const QString &text) {
    QStringList configs;
    QStringList buffer;
    const QStringList lines = text.split(QLatin1Char('\n'));
    for (const QString &raw : lines) {
        QString line = raw;
        if (line.endsWith(QLatin1Char('\r'))) line.chop(1);
        if (line.startsWith(QLatin1Char(' ')) && !buffer.isEmpty()) {
            buffer.last() += line.mid(1);
            continue;
        }
        buffer.append(line);
    }
    for (const QString &line : buffer) {
        if (!line.startsWith(QStringLiteral("MixinConfigs:"), Qt::CaseInsensitive)) continue;
        const QString value = line.mid(line.indexOf(QLatin1Char(':')) + 1);
        for (const QString &part : value.split(QLatin1Char(','), Qt::SkipEmptyParts)) {
            const QString trimmed = part.trimmed();
            if (!trimmed.isEmpty()) configs.append(trimmed);
        }
    }
    return configs;
}

QList<AgentMixinOwnership::Entry> entriesFor(const QStringList &configs, const QString &modId,
                                             const QString &fileName) {
    QList<AgentMixinOwnership::Entry> result;
    for (const QString &config : configs) {
        const QString normalized = AgentMixinOwnership::normalizeConfig(config);
        if (normalized.isEmpty()) continue;
        AgentMixinOwnership::Entry entry;
        entry.config = normalized;
        entry.modId = modId;
        entry.fileName = fileName;
        result.append(entry);
    }
    return result;
}

}  // namespace

namespace AgentMixinOwnership {

QString normalizeConfig(const QString &name) {
    QString value = name.trimmed();
    const int slash = qMax(value.lastIndexOf(QLatin1Char('/')), value.lastIndexOf(QLatin1Char('\\')));
    if (slash >= 0) value = value.mid(slash + 1);
    if (value.endsWith(QStringLiteral(".json"), Qt::CaseInsensitive)) value.chop(5);
    return value.toLower();
}

QList<Entry> fromDeclarations(const QHash<QString, QByteArray> &declarations,
                              const QString &fileName) {
    QList<Entry> result;
    QString modId;
    QStringList configs;

    for (const QString &name : {QStringLiteral("fabric.mod.json"), QStringLiteral("quilt.mod.json")}) {
        const QString text = findDeclaration(declarations, name);
        if (text.isEmpty()) continue;
        const QJsonObject object = QJsonDocument::fromJson(text.toUtf8()).object();
        if (name == QStringLiteral("fabric.mod.json")) {
            const QString id = object.value(QStringLiteral("id")).toString();
            if (!id.isEmpty()) modId = id;
            collectJsonMixins(object.value(QStringLiteral("mixins")), &configs);
        } else {
            const QJsonObject loader = object.value(QStringLiteral("quilt_loader")).toObject();
            // Fabric + Quilt 双声明包里 quilt.mod.json 缺 `quilt_loader.id` 时，不能把已读到的 id 抹成空串。
            const QString id = loader.value(QStringLiteral("id")).toString();
            if (!id.isEmpty()) modId = id;
            collectJsonMixins(object.value(QStringLiteral("mixin")), &configs);
            collectJsonMixins(loader.value(QStringLiteral("mixin")), &configs);
        }
    }

    for (const QString &name :
         {QStringLiteral("META-INF/mods.toml"), QStringLiteral("META-INF/neoforge.mods.toml")}) {
        const QString text = findDeclaration(declarations, name);
        if (text.isEmpty()) continue;
        QString tomlModId;
        QStringList tomlConfigs;
        collectTomlMixins(text, &tomlModId, &tomlConfigs);
        if (modId.isEmpty()) modId = tomlModId;
        configs.append(tomlConfigs);
    }

    const QString manifest = findDeclaration(declarations, QStringLiteral("META-INF/MANIFEST.MF"));
    if (!manifest.isEmpty()) configs.append(manifestMixins(manifest));

    result.append(entriesFor(configs, modId, fileName));
    return result;
}

QList<Entry> scan(const QString &modsDir, int maxJars, int *skipped, QString *problem) {
    QList<Entry> result;
    if (skipped != nullptr) *skipped = 0;
    QDir dir(modsDir);
    if (!dir.exists()) {
        if (problem != nullptr) *problem = tr("mods 目录不存在。");
        return result;
    }
    const QFileInfoList files =
        dir.entryInfoList({QStringLiteral("*.jar")}, QDir::Files, QDir::Name);
    QStringList archives;
    for (const QFileInfo &file : files) {
        if (archives.size() >= qMax(0, maxJars)) break;
        archives.append(file.absoluteFilePath());
    }
    if (archives.isEmpty()) return result;
    const QStringList entries{QStringLiteral("fabric.mod.json"), QStringLiteral("quilt.mod.json"),
                              QStringLiteral("META-INF/mods.toml"),
                              QStringLiteral("META-INF/neoforge.mods.toml"),
                              QStringLiteral("META-INF/MANIFEST.MF")};
    QString batchProblem;
    const QHash<QString, ZipUtil::ArchiveMetadata> metadata =
        ZipUtil::readMetadataBatch(archives, entries, &batchProblem);
    // 嵌套 JAR（`META-INF/jars/` 下的 `.jar`、声明的 `jars[].file`、jarjar）里的子模组同样声明 mixin 配置：
    // Fabric API 的各个模块、Flywheel、Ponder、Architectury 都是这种包，只读顶层会永远给 unknown。
    QString nestedProblem;
    const QHash<QString, QList<ZipUtil::NestedArchiveMetadata>> nested =
        ZipUtil::readNestedMetadataBatch(archives, entries, kMaxNestedJars, kMaxNestedEntryBytes,
                                         &nestedProblem);
    for (const QString &archive : archives) {
        const auto it = metadata.constFind(archive);
        if (it == metadata.constEnd()) {
            if (skipped != nullptr) *skipped += 1;
            continue;
        }
        const QString fileName = QFileInfo(archive).fileName();
        QList<Entry> found = fromDeclarations(it->entries, fileName);
        // 嵌套包的归属记外层文件名：报告要指回用户能在 mods/ 里看到的那个文件。
        for (const ZipUtil::NestedArchiveMetadata &item : nested.value(archive)) {
            found.append(fromDeclarations(item.entries, fileName));
        }
        if (found.isEmpty() && skipped != nullptr) *skipped += 1;
        result.append(found);
    }
    if (result.isEmpty() && problem != nullptr) {
        *problem = batchProblem.isEmpty() ? tr("没有模组声明 mixin 配置。") : batchProblem;
    }
    return result;
}

}  // namespace AgentMixinOwnership
