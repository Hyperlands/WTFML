/**
 * @file AgentWebCard.cpp
 * @brief 联网卡的拼装（见 .hpp）。
 */

#include "AgentWebCard.hpp"

#include "AgentControllerInternals.hpp"

#include "agent/AgentRedaction.hpp"
#include "agent/AgentToolDetailText.hpp"
#include "agent/AgentWebTools.hpp"

#include <QCoreApplication>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QUrl>

#include <algorithm>

namespace {

using AgentView::WebStep;

constexpr int kStatusQueryChars = 40;

QString siteOf(const QString &url) {
    const QString host = QUrl(url).host();
    return host.startsWith(QLatin1String("www.")) ? host.mid(4) : host;
}

/// 只有 http/https 能点；落盘裁短过的长网址（末尾「…」）打不开，也不给点。
QString openable(const QString &url) {
    const QString scheme = QUrl(url).scheme();
    const bool web = scheme == QLatin1String("http") || scheme == QLatin1String("https");
    return web && !url.endsWith(QChar(0x2026)) ? url : QString();
}

WebStep pageStep(const QString &url, const QString &title, const QString &note = QString()) {
    const QString site = siteOf(url);
    const QString name = title.isEmpty() ? QUrl(url).path().mid(1) : title;
    WebStep step;
    step.text = site.isEmpty() ? url : name.isEmpty() ? site : site + QStringLiteral(" · ") + name;
    step.url = openable(url);
    step.note = note;
    return step;
}

/// 搜索词和发出去的一样遮过凭据；网址去掉片段。
QStringList inputsOf(const Agent::ToolCall &call, bool search) {
    QStringList list;
    const QString key = search ? QStringLiteral("queries") : QStringLiteral("urls");
    for (const QJsonValue &value : call.arguments.value(key).toArray()) {
        const QString raw = value.toString().trimmed();
        const QString input = search ? AgentRedaction::redact(raw).text : raw.section(QLatin1Char('#'), 0, 0);
        if (!input.isEmpty() && !list.contains(input)) list.append(input);
    }
    return list;
}

/// 结果里的一列网页。整份结果落成 artifact 时，会话里只剩 `keyFields`。
QList<QJsonObject> rowsOf(const QJsonObject &data, const QString &list) {
    QList<QJsonObject> rows;
    for (const QJsonValue &value : data.value(list).toArray()) rows.append(value.toObject());
    if (!rows.isEmpty()) return rows;
    const QJsonObject fields = data.value(QStringLiteral("keyFields")).toObject();
    const auto column = [&](const char *name) {
        return fields.value(list + QStringLiteral("[].") + QLatin1String(name)).toArray();
    };
    const QJsonArray urls = column("url");
    for (const char *name : {"url", "title", "reason"}) {
        const QJsonArray values = column(name);
        if (values.size() != urls.size()) continue;  // 有的网页没有标题，对不上号就不写
        rows.resize(urls.size());
        for (qsizetype i = 0; i < values.size(); ++i) rows[i].insert(QLatin1String(name), values.at(i));
    }
    return rows;
}

}  // namespace

namespace AgentWebCard {

bool isWebTool(const QString &wireName) {
    return AgentWebTools::isWebTool(AgentToolRegistry::internalName(wireName));
}

AgentView::ToolCard build(const QList<Agent::Message> &messages, const QString &callId, bool busy, bool awaiting) {
    AgentView::ToolCard card;
    const auto hasCall = [&callId](const Agent::Message &message) {
        return std::any_of(message.toolCalls.cbegin(), message.toolCalls.cend(),
                           [&callId](const Agent::ToolCall &call) { return call.id == callId; });
    };
    qsizetype begin = messages.size() - 1;
    while (begin >= 0 && !hasCall(messages.at(begin))) --begin;  // 有的服务每轮从头编号，认最近的那次
    if (begin < 0) return card;
    qsizetype end = begin;
    while (end < messages.size() && messages.at(end).role != Agent::Role::User) ++end;
    while (begin > 0 && messages.at(begin - 1).role != Agent::Role::User) --begin;

    QHash<QString, QJsonObject> results;
    for (qsizetype i = begin; i < end; ++i) {
        const Agent::Message &message = messages.at(i);
        if (message.role != Agent::Role::Tool || !isWebTool(message.toolName)) continue;
        results.insert(message.toolCallId, QJsonDocument::fromJson(message.content.toUtf8()).object());
    }

    QString running;
    QString lastTool;
    int searches = 0;
    int failedSearches = 0;
    QList<Agent::ToolCall> done;
    QJsonArray raw;
    QHash<QString, qsizetype> pages;
    const auto addPage = [&card, &pages](const QString &url, const WebStep &step) {
        // 同一个网页只占一行：先前没读到、后来读到了，换成读到的那次。
        if (!pages.contains(url)) {
            pages.insert(url, card.web.size());
            card.web.append(step);
        } else if (step.note.isEmpty()) {
            card.web[pages.value(url)] = step;
        }
    };
    for (qsizetype i = begin; i < end; ++i) {
        const Agent::Message &message = messages.at(i);
        for (const Agent::ToolCall &call : message.toolCalls) {
            if (!isWebTool(call.name)) continue;
            const bool search = AgentToolRegistry::internalName(call.name) == QLatin1String("web.search");
            const QStringList inputs = inputsOf(call, search);
            if (card.id.isEmpty()) {
                card.id = QStringLiteral("web:") + message.id;
                card.afterMessageId = message.id;
            }
            const auto found = results.constFind(call.id);
            if (found == results.constEnd()) {
                if (!busy) continue;
                QStringList names;
                for (const QString &input : inputs) {
                    const QString name =
                        search ? QCoreApplication::translate("AgentWebCard", "「%1」")
                                     .arg(input.size() > kStatusQueryChars
                                              ? input.left(kStatusQueryChars) + QChar(0x2026)
                                              : input)
                               : siteOf(input);
                    if (!name.isEmpty() && !names.contains(name)) names.append(name);
                }
                const QString joined = names.join(QCoreApplication::translate("AgentWebCard", "、"));
                running = search ? QCoreApplication::translate("AgentWebCard", "正在搜索%1").arg(joined)
                                 : QCoreApplication::translate("AgentWebCard", "正在读取 %1").arg(joined);
                continue;
            }
            const QJsonObject data = found->value(QStringLiteral("data")).toObject();
            raw.append(QJsonObject{{QStringLiteral("tool"), AgentToolRegistry::internalName(call.name)},
                                   {QStringLiteral("arguments"), call.arguments},
                                   {QStringLiteral("result"), *found}});
            const bool ok = found->value(QStringLiteral("ok")).toBool();
            // 参数一样的重复调用直接复用上次的结果，没有再联网。
            const bool repeated = std::any_of(done.cbegin(), done.cend(), [&call](const Agent::ToolCall &earlier) {
                return earlier.name == call.name && earlier.arguments == call.arguments;
            });
            if (repeated) continue;
            if (ok) done.append(call);
            const Agent::ErrorKind kind = Agent::errorFromKey(
                found->value(QStringLiteral("error")).toObject().value(QStringLiteral("kind")).toString());
            const AgentToolDetailText::CardText outcome = AgentToolDetailText::cardText(
                call.name, ok, kind, found->value(QStringLiteral("summary")).toString(), data);
            if (outcome.outcome == AgentToolDetailText::Outcome::Cancelled || kind == Agent::ErrorKind::Cancelled ||
                data.contains(QStringLiteral("interrupted")) || data.contains(QStringLiteral("notExecuted"))) {
                lastTool = AgentControllerInternals::toolCardTitle(call.name);  // 没做成的不进明细、不计数
                continue;
            }
            if (search) {
                for (const QString &input : inputs) {
                    WebStep step;
                    step.search = true;
                    step.text = input;
                    card.web.append(step);
                }
                searches += int(inputs.size());
                if (!ok) failedSearches += int(inputs.size());
                const bool nothing = data.contains(QStringLiteral("items")) &&
                                     data.value(QStringLiteral("items")).toArray().isEmpty();
                if (!inputs.isEmpty() && (!ok || nothing)) card.web.last().note = outcome.summary;
                continue;
            }
            const QList<QJsonObject> failed = rowsOf(data, QStringLiteral("failed"));
            for (const QJsonObject &row : rowsOf(data, QStringLiteral("pages"))) {
                const QString url = row.value(QStringLiteral("url")).toString();
                addPage(url, pageStep(url, row.value(QStringLiteral("title")).toString()));
            }
            for (const QJsonObject &row : failed) {
                const QString url = row.value(QStringLiteral("url")).toString();
                addPage(url, pageStep(url, {}, row.value(QStringLiteral("reason")).toString()));
            }
            if (!ok && failed.isEmpty()) {
                for (const QString &url : inputs) addPage(url, pageStep(url, {}, outcome.summary));
            }
        }
    }

    const auto count = [&card](bool read) {
        return int(std::count_if(card.web.cbegin(), card.web.cend(), [read](const WebStep &step) {
            return !step.search && step.note.isEmpty() == read;
        }));
    };
    const int read = count(true);
    const int unread = count(false);
    QStringList parts;
    if (searches > 0) parts.append(QCoreApplication::translate("AgentWebCard", "搜索 %1 次").arg(searches));
    if (read > 0) {
        parts.append(QCoreApplication::translate("AgentWebCard", "读取 %1 个网页").arg(read));
    } else if (unread > 0) {
        parts.append(QCoreApplication::translate("AgentWebCard", "%1 个网页读取失败").arg(unread));
    }
    card.status = AgentView::ToolCardStatus::Done;
    if (!running.isEmpty()) {
        card.status = awaiting ? AgentView::ToolCardStatus::Pending : AgentView::ToolCardStatus::Running;
        card.title = awaiting ? QCoreApplication::translate("AgentWebCard", "等待确认") : running;
    } else if (parts.isEmpty()) {
        card.status = AgentView::ToolCardStatus::Cancelled;
        card.title = lastTool;
    } else {
        card.title = parts.join(QCoreApplication::translate("AgentWebCard", "，"));
        // 「N 个网页读取失败」自己已经说清了；搜索那半句没有，全没搜成时靠状态补上「失败」。
        if (read == 0 && searches > 0 && searches == failedSearches) card.status = AgentView::ToolCardStatus::Error;
    }
    if (!raw.isEmpty()) card.rawDetail = QString::fromUtf8(QJsonDocument(raw).toJson(QJsonDocument::Indented));
    return card;
}

}  // namespace AgentWebCard
