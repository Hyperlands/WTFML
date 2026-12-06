/**
 * @file AgentToolDetailText.cpp
 * @brief 工具卡详情的摘要规则（见 .hpp）。
 *
 * 认得的工具按各自的形状写摘要，其余只展开顶层字段。内部字段（egress、autoReadNotice、
 * approvalId、modelContext）一律不摆到卡上：它们要么是给审批层看的，要么是协议记账。
 */

#include "AgentToolDetailText.hpp"

#include <QCoreApplication>
#include <QDateTime>
#include <QJsonArray>
#include <QJsonValue>
#include <QLocale>
#include <QPair>
#include <QStringList>

namespace AgentToolDetailText {
namespace {

constexpr int kMaxListedNames = 5;   ///< 兜底里的数组：最多列几个名字
constexpr int kMaxInlineChars = 200; ///< 兜底里一行字符串的上限

QString tr(const char *text) { return QCoreApplication::translate("AgentToolDetailText", text); }

QString decimal(double value) { return QLocale().toString(value, 'f', 1); }

QString dataSizeText(qint64 bytes) {
    if (bytes >= 1024LL * 1024LL) {
        return QStringLiteral("%1 MB").arg(decimal(double(bytes) / (1024.0 * 1024.0)));
    }
    return QStringLiteral("%1 KB").arg(decimal(double(bytes) / 1024.0));
}

/// 内部名与 wire 名（`.` 换 `_`）都认。
bool isTool(const QString &name, const char *internal) {
    const QString key = QString::fromLatin1(internal);
    return name == key || name == QString(key).replace(QLatin1Char('.'), QLatin1Char('_'));
}

QString joinedNonEmpty(const QStringList &parts, const QString &separator) {
    QStringList kept = parts;
    kept.removeAll(QString());
    return kept.join(separator);
}

QString loaderText(const QJsonObject &loader) {
    return joinedNonEmpty({loader.value(QStringLiteral("type")).toString(),
                           loader.value(QStringLiteral("version")).toString()},
                          QStringLiteral(" "));
}

QString dateOf(const QJsonValue &value, const QString &format) {
    const QString text = value.toString();
    if (text.isEmpty()) return {};
    const QDateTime time = QDateTime::fromString(text, Qt::ISODate);
    if (!time.isValid()) return text.left(10);
    return time.toString(format);
}

QString downloadsText(double count) {
    return QCoreApplication::translate("AgentToolDetailText", "%1 次下载")
        .arg(QLocale().toString(qint64(count)));
}

QString versionIdOf(const QJsonValue &value) {
    if (value.isString()) return value.toString();
    return value.toObject().value(QStringLiteral("id")).toString();
}

/// 版本总数：引擎在截断前把它写进 `total`；旧会话里的结果没有这个键，退回数组长度。
int versionTotal(const QJsonObject &data, const QJsonArray &rows) {
    const QJsonValue total = data.value(QStringLiteral("total"));
    if (total.isDouble()) return total.toInt();
    return int(rows.size());
}

/// play.instances：每个实例一行「名称 · 游戏版本 · 加载器」。
QString instancesDetail(const QJsonObject &data) {
    const QJsonArray rows = data.value(QStringLiteral("instances")).toArray();
    if (rows.isEmpty()) return {};
    QStringList lines;
    for (const QJsonValue &value : rows) {
        const QJsonObject row = value.toObject();
        const QString line = joinedNonEmpty(
            {row.value(QStringLiteral("name")).toString(),
             row.value(QStringLiteral("minecraftVersion")).toString(),
             loaderText(row.value(QStringLiteral("loader")).toObject())},
            QStringLiteral(" · "));
        if (!line.isEmpty()) lines << line;
    }
    return lines.join(QLatin1Char('\n'));
}

/// play.searchModpacks / resources.search：每条一行「标题 · 来源 · 下载量」。
QString searchDetail(const QJsonObject &data) {
    const QJsonArray rows = data.contains(QStringLiteral("hits"))
                                ? data.value(QStringLiteral("hits")).toArray()
                                : data.value(QStringLiteral("results")).toArray();
    if (rows.isEmpty()) return {};
    QStringList lines;
    for (const QJsonValue &value : rows) {
        const QJsonObject row = value.toObject();
        const QString title = row.value(QStringLiteral("title")).toString();
        const QString source = row.value(QStringLiteral("source")).toString();
        const double downloads = row.value(QStringLiteral("downloads")).toDouble();
        const QString line = joinedNonEmpty(
            {title, source, downloads > 0 ? downloadsText(downloads) : QString()},
            QStringLiteral(" · "));
        if (!line.isEmpty()) lines << line;
    }
    return lines.join(QLatin1Char('\n'));
}

/// play.modpackVersions：每条一行「版本 · 发布日期 · 大小」。工具那边已经限过条数，
/// 这里不再截断：卡上列的条目要和工具给模型、头一行写的「列出前 N 个」对得上。
QString modpackVersionsDetail(const QJsonObject &data) {
    const QJsonArray rows = data.value(QStringLiteral("versions")).toArray();
    if (rows.isEmpty()) return {};
    QStringList lines;
    for (const QJsonValue &value : rows) {
        const QJsonObject row = value.toObject();
        const QString name = row.value(QStringLiteral("versionNumber")).toString().isEmpty()
                                 ? row.value(QStringLiteral("name")).toString()
                                 : row.value(QStringLiteral("versionNumber")).toString();
        QJsonValue published = row.value(QStringLiteral("published"));
        if (published.isUndefined()) published = row.value(QStringLiteral("datePublished"));
        const double size = row.value(QStringLiteral("fileSize")).toDouble();
        const QString line = joinedNonEmpty(
            {name, dateOf(published, QStringLiteral("yyyy-MM-dd")),
             size > 0 ? dataSizeText(qint64(size)) : QString()},
            QStringLiteral(" · "));
        if (!line.isEmpty()) lines << line;
    }
    lines << tr("共 %1 个版本").arg(versionTotal(data, rows));
    return lines.join(QLatin1Char('\n'));
}

/// play.gameVersions / play.loaderVersions：返回的版本号全用顿号连起来，再加「共 N 个」。
QString versionListDetail(const QJsonObject &data) {
    const QJsonArray rows = data.value(QStringLiteral("versions")).toArray();
    if (rows.isEmpty()) return {};
    QStringList ids;
    for (const QJsonValue &value : rows) {
        const QString id = versionIdOf(value);
        if (!id.isEmpty()) ids << id;
    }
    const QString total = tr("共 %1 个").arg(versionTotal(data, rows));  // i18n-ignore
    return ids.join(QStringLiteral("、")) + QLatin1Char('\n') + total;  // i18n-ignore
}

QString instanceNameOf(const QJsonObject &data) {
    const QString name = data.value(QStringLiteral("instanceName")).toString();
    return name.isEmpty() ? data.value(QStringLiteral("name")).toString() : name;
}

QString fallbackLabel(const QString &key) {
    // 表里的标签在这里就翻译好：`tr()` 只认字面量，lupdate 才抽得到。
    static const QList<QPair<QString, QString>> table = {
        {QStringLiteral("count"), tr("数量")},
        {QStringLiteral("instanceName"), tr("实例")},
        {QStringLiteral("instanceId"), tr("实例")},
        {QStringLiteral("version"), tr("版本")},
        {QStringLiteral("versions"), tr("版本")},
        {QStringLiteral("path"), tr("路径")},
        {QStringLiteral("status"), tr("状态")},
        {QStringLiteral("mods"), tr("模组")},
        {QStringLiteral("enabled"), tr("已启用")},
        {QStringLiteral("disabled"), tr("已禁用")},
        {QStringLiteral("names"), tr("文件名")},
        {QStringLiteral("content"), tr("内容")},
        {QStringLiteral("summary"), tr("说明")},
        {QStringLiteral("hits"), tr("结果")},
        {QStringLiteral("results"), tr("结果")},
        {QStringLiteral("source"), tr("来源")},
    };
    for (const QPair<QString, QString> &row : table) {
        if (row.first == key) return row.second;
    }
    return key;
}

QString inlineText(const QString &text) {
    QString single = text.simplified();
    if (single.size() > kMaxInlineChars) single = single.left(kMaxInlineChars) + QChar(0x2026);
    return single;
}

QString fallbackValue(const QString &key, const QJsonValue &value) {
    if (value.isBool()) return value.toBool() ? tr("是") : tr("否");
    if (value.isDouble()) {
        const double number = value.toDouble();
        if ((key.contains(QStringLiteral("size")) || key.contains(QStringLiteral("bytes"))) &&
            number > 0) {
            return dataSizeText(qint64(number));
        }
        if (number == double(qint64(number))) return QString::number(qint64(number));
        return QLocale().toString(number, 'f', 1);
    }
    if (value.isString()) {
        const QString text = value.toString();
        if (QDateTime::fromString(text, Qt::ISODate).isValid()) {
            return dateOf(value, QStringLiteral("yyyy-MM-dd HH:mm"));
        }
        return inlineText(text);
    }
    if (value.isArray()) {
        const QJsonArray array = value.toArray();
        QStringList names;
        for (const QJsonValue &item : array) {
            if (names.size() >= kMaxListedNames) break;
            const QJsonObject row = item.toObject();
            QString name = row.value(QStringLiteral("title")).toString();
            if (name.isEmpty()) name = row.value(QStringLiteral("name")).toString();
            if (name.isEmpty()) name = row.value(QStringLiteral("id")).toString();
            if (name.isEmpty()) name = item.toString();
            if (!name.isEmpty()) names << name;
        }
        const QString count = tr("%1 项").arg(array.size());
        if (names.isEmpty()) return count;
        return count + QStringLiteral("（") + names.join(QStringLiteral("、")) + QStringLiteral("）");  // i18n-ignore
    }
    if (value.isObject()) return QStringLiteral("…");  // i18n-ignore
    if (value.isNull() || value.isUndefined()) return QStringLiteral("—");  // i18n-ignore
    return {};
}

/// 通用兜底：只展开顶层字段，一个字段一行。
QString fallbackDetail(const QJsonObject &data) {
    static const QStringList skipped = {
        QStringLiteral("egress"),     QStringLiteral("autoReadNotice"),
        QStringLiteral("approvalId"), QStringLiteral("modelContext"),
        QStringLiteral("truncated"),  QStringLiteral("evidence"),
        // 失败结果的分类记账（AgentToolError::annotate）：给模型和「原始数据」看，玩家看不懂。
        QStringLiteral("cardReason"), QStringLiteral("errorCode"),  QStringLiteral("retryable"),
        QStringLiteral("maxRetries"), QStringLiteral("needsEvidence"),
        QStringLiteral("needsApproval"), QStringLiteral("terminal"),
        QStringLiteral("denied"),
        // 谁拒的：给模型看的记账，玩家在卡上看到的是 `cardReason`。
        QStringLiteral("rejectedBy"), QStringLiteral("hint"),
        QStringLiteral("hardFailure"), QStringLiteral("autoSafeDenied"),
        QStringLiteral("autoSafeReason"),
    };
    QStringList lines;
    for (auto it = data.constBegin(); it != data.constEnd(); ++it) {
        if (skipped.contains(it.key())) continue;
        const QString value = fallbackValue(it.key(), it.value());
        if (value.isEmpty()) continue;
        lines << tr("%1：%2").arg(fallbackLabel(it.key()), value);
    }
    if (data.value(QStringLiteral("truncated")).toBool(false)) lines << tr("（只列出了一部分）");
    return lines.join(QLatin1Char('\n'));
}

}  // namespace

QString format(const QString &toolName, const QJsonObject &data) {
    QString summary;
    if (isTool(toolName, "play.instances")) {
        summary = instancesDetail(data);
    } else if (isTool(toolName, "play.searchModpacks") || isTool(toolName, "resources.search")) {
        summary = searchDetail(data);
    } else if (isTool(toolName, "play.modpackVersions")) {
        summary = modpackVersionsDetail(data);
    } else if (isTool(toolName, "play.gameVersions") || isTool(toolName, "play.loaderVersions")) {
        summary = versionListDetail(data);
    } else if (isTool(toolName, "play.install")) {
        const QString instance = instanceNameOf(data);
        if (!instance.isEmpty()) summary = instance + QStringLiteral(" · ") + tr("任务已排队");
    } else if (isTool(toolName, "play.launch")) {
        const QString instance = data.value(QStringLiteral("instanceId")).toString();
        if (!instance.isEmpty()) summary = instance + QStringLiteral(" · ") + tr("已开始启动");
    }
    // 形状对不上（比如还在跑、数据是参数不是结果）时走兜底，卡片上不留半句话。
    return summary.isEmpty() ? fallbackDetail(data) : summary;
}

CardText cardText(const QString &toolName, bool ok, Agent::ErrorKind errorKind,
                  const QString &summary, const QJsonObject &data) {
    CardText text;
    if (ok) {
        text.summary = summary;
        text.detail = format(toolName, data);
        return text;
    }
    if (errorKind == Agent::ErrorKind::ApprovalDenied) {
        text.outcome = Outcome::Cancelled;
        text.summary = tr("未做任何改动。");
        return text;
    }
    text.outcome = Outcome::Failed;
    // 规则拒绝：摘要用写进结果的玩家文案（`cardReason`），给模型的原句留在原始数据里。
    const QString shown = data.value(QStringLiteral("cardReason")).toString();
    text.summary = shown.isEmpty() ? summary : shown;
    text.detail = format(toolName, data);
    return text;
}

}  // namespace AgentToolDetailText
