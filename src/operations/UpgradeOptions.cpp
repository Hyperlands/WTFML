/**
 * @file UpgradeOptions.cpp
 * @brief 见头文件：三条合并规矩 + 资源包启用列表重建。
 */
#include "UpgradeOptions.hpp"
#include "manage/ResourcePackOptions.hpp"

#include <QJsonArray>
#include <QJsonDocument>
#include <QSet>
#include <utility>

namespace UpgradeOptions {

Parsed parse(const QString &text) {
    Parsed out;
    const QStringList lines = text.split(QLatin1Char('\n'));
    for (const QString &rawLine : lines) {
        const QString line = rawLine.trimmed();
        if (line.isEmpty() || line.startsWith(QLatin1Char('#'))) {
            continue;
        }
        const int colon = line.indexOf(QLatin1Char(':'));
        const QString key = colon < 0 ? line : line.left(colon);
        if (key.isEmpty() || out.values.contains(key)) {
            continue;
        }
        out.order.append(key);
        // 冒号后面那一段**原样**保留（值里可能有冒号，比如语言代码或字符串）。
        out.values.insert(key, colon < 0 ? QString() : line.mid(colon + 1));
    }
    return out;
}

bool isResourcePackKey(const QString &key) {
    return key == QStringLiteral("resourcePacks")
           || key == QStringLiteral("incompatibleResourcePacks");
}

Merge merge(const QString &sourceText, const QString &targetText) {
    Merge out;
    const Parsed source = parse(sourceText);
    const Parsed target = parse(targetText);
    // 以目标那份的顺序当骨架：新版本自己的键顺序保持原样；源里有、目标没有的键**不追加**。
    for (const QString &key : target.order) {
        if (isResourcePackKey(key)) {
            out.skippedKeys.append(key);
            continue;
        }
        if (source.values.contains(key)) {
            out.migratedKeys.append(key);
            out.text += key + QLatin1Char(':') + source.values.value(key) + QLatin1Char('\n');
        } else {
            out.keptTargetKeys.append(key);
            out.text += key + QLatin1Char(':') + target.values.value(key) + QLatin1Char('\n');
        }
    }
    for (const QString &key : source.order) {
        if (isResourcePackKey(key)) {
            if (!out.skippedKeys.contains(key)) {
                out.skippedKeys.append(key);
            }
            continue;
        }
        if (target.values.contains(key)) {
            continue;
        }
        out.unknownKeys.append(key);
    }
    return out;
}

namespace {

bool keepPack(const QString &id, const QSet<QString> &migrated) {
    if (id.isEmpty() || id != id.trimmed() || id.contains(QChar::Null)
        || id.contains(QStringLiteral(":/")) || id.contains(QLatin1Char('\\'))
        || id.startsWith(QLatin1Char('/'))) return false;
    if (id.startsWith(QStringLiteral("file/"), Qt::CaseInsensitive))
        return ResourcePackOptions::safeLocal(id) && migrated.contains(id);
    // 旧版本可能直接记 ZIP 文件名，仍须核对实际文件，保持标识原样。
    if (id.endsWith(QStringLiteral(".zip"), Qt::CaseInsensitive) && !id.contains(QLatin1Char(':'))) {
        const auto local = QStringLiteral("file/") + id;
        return ResourcePackOptions::safeLocal(local) && migrated.contains(local);
    }
    // 内置与模组注入包没有对应的磁盘文件，保留它们在启用列表中的相对顺序。
    return !id.startsWith(QStringLiteral("file:"), Qt::CaseInsensitive)
           && !id.split(QLatin1Char('/')).contains(QStringLiteral(".."));
}

QJsonArray filteredPacks(const QJsonArray &source, const QStringList &files) {
    const QSet<QString> migrated(files.cbegin(), files.cend());
    QSet<QString> seen{QStringLiteral("vanilla")};
    QJsonArray selected{QStringLiteral("vanilla")};
    for (const auto &value : source) {
        const auto id = value.toString();
        if (seen.contains(id) || !keepPack(id, migrated)) continue;
        selected.append(id);
        seen.insert(id);
    }
    return selected;
}

QString compact(const QJsonArray &array) {
    return QString::fromUtf8(QJsonDocument(array).toJson(QJsonDocument::Compact));
}

}  // namespace

QString resourcePacksLine(const QString &originalLine, const QStringList &migratedPackFiles) {
    const auto colon = originalLine.indexOf(QLatin1Char(':'));
    const auto document = QJsonDocument::fromJson(originalLine.mid(colon + 1).toUtf8());
    return QStringLiteral("resourcePacks:") + compact(filteredPacks(document.array(), migratedPackFiles));
}

QString rewriteKeepingAll(const QString &sourceText, const QStringList &migratedPackFiles, bool *ok) {
    if (ok) *ok = false;
    QStringList lines = sourceText.split(QLatin1Char('\n'));
    // 先处理启用列表，再按最终生效的启用项过滤已有标记。两行的先后顺序没有要求。
    QSet<QString> enabled;
    for (const bool flags : {false, true}) {
        const QString prefix = flags ? QStringLiteral("incompatibleResourcePacks:")
                                     : QStringLiteral("resourcePacks:");
        for (QString &line : lines) {
            const qsizetype bom = line.startsWith(QChar(0xfeff)) ? 1 : 0;
            if (!QStringView(line).sliced(bom).startsWith(prefix)) continue;
            const auto start = bom + prefix.size();
            const auto json = QJsonDocument::fromJson(line.mid(start).toUtf8());
            if (!json.isArray()) return sourceText;
            const auto original = json.array();
            QJsonArray kept;
            if (flags) {
                QSet<QString> seen;
                for (const auto &value : original) {
                    const auto id = value.toString();
                    if (!enabled.contains(id) || seen.contains(id)) continue;
                    kept.append(id);
                    seen.insert(id);
                }
            } else {
                kept = filteredPacks(original, migratedPackFiles);
                enabled.clear();
                for (const auto &value : std::as_const(kept)) enabled.insert(value.toString());
            }
            if (original != kept) {
                const auto end = line.size() - int(line.endsWith(QLatin1Char('\r')));
                line.replace(start, end - start, compact(kept));
            }
        }
    }
    if (ok) *ok = true;
    return lines.join(QLatin1Char('\n'));
}

}  // namespace UpgradeOptions

