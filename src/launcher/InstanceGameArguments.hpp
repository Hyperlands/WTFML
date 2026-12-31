#pragma once

#include "VersionArguments.hpp"

#include <QJsonArray>
#include <QJsonObject>
#include <QRegularExpression>
#include <QStringList>

/// 实例设置里由玩家追加的游戏选项。只在主类之后使用，不展开占位符，也不交给 shell 拆词。
namespace InstanceGameArguments {

inline QString field() { return QStringLiteral("gameArgs"); }

struct Parsed {
    QStringList lines;      // 写入实例元数据，保留每行的边界
    QStringList arguments;  // 交给 Java 的独立参数
    int invalidLine = 0;
    bool reserved = false;
};

inline bool managed(const QString &name) {
    static const auto reserved = [] {
        QSet<QString> result;
        for (const QString &arg : VersionArguments::vanillaGameArgumentNames()) {
            result.insert(arg.toLower());
        }
        for (const char *option : {"--fullscreen", "--server", "--port", "--session",
                                   "--proxyuser", "--proxypass", "--proxyhost", "--proxyport",
                                   "--launchtarget", "--tweakclass"}) {
            result.insert(QString::fromLatin1(option));
        }
        return result;
    }();
    return reserved.contains(name.toLower());
}

inline Parsed parse(const QStringList &rows) {
    // 一行是一个选项，选项名后的整段文字是一个值，路径里的空格无需额外转义。
    static const QRegularExpression option(
        QStringLiteral(R"(\A(--[a-zA-Z0-9][a-zA-Z0-9_.-]*)(?:(=|[ \t]+)(.*))?\z)"));
    Parsed result;
    for (qsizetype i = 0; i < rows.size(); ++i) {
        const QString line = rows.at(i).trimmed();
        if (line.isEmpty()) continue;
        const auto match = option.match(line);
        const QString name = match.captured(1);
        const bool assigned = match.captured(2) == QLatin1String("=");
        QString value = match.captured(3).trimmed();
        if (value.size() >= 2 && value.startsWith(QLatin1Char('"')) && value.endsWith(QLatin1Char('"'))) {
            value = value.mid(1, value.size() - 2);
        }
        const bool reserved = managed(name);
        if (!match.hasMatch() || reserved || line.contains(QLatin1String("${")) ||
            line.contains(QChar::Null) || line.contains(QLatin1Char('\r')) ||
            line.contains(QLatin1Char('\n')) || value.contains(QLatin1Char('"')) ||
            (!assigned && value.startsWith(QLatin1String("--")))) {
            return {{}, {}, int(i + 1), reserved};
        }
        result.lines.append(line);
        if (assigned) {
            result.arguments << name + QLatin1Char('=') + value;
        } else {
            result.arguments << name;
            if (match.hasCaptured(2)) result.arguments << value;
        }
    }
    return result;
}

inline Parsed fromMeta(const QJsonObject &meta) {
    QStringList rows;
    const QJsonArray entries = meta.value(field()).toArray();
    for (const auto &entry : entries) {
        if (!entry.isString()) return {};
        rows.append(entry.toString());
    }
    return parse(rows);
}

inline QJsonValue toMeta(const QStringList &lines) {
    return lines.isEmpty() ? QJsonValue(QJsonValue::Null)
                           : QJsonValue(QJsonArray::fromStringList(lines));
}

}  // namespace InstanceGameArguments
