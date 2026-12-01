/**
 * @file AgentContextCompactor.cpp
 * @brief 摘要压缩的提示词、压缩请求与压缩后的请求投影（见 .hpp）。
 */

#include "AgentContextCompactor.hpp"

#include "AgentContextBuilder.hpp"
#include "AgentPromptLibrary.hpp"

#include <QCoreApplication>
#include <QDateTime>
#include <QHash>

#include <algorithm>
#include <utility>
#include <QJsonDocument>
#include <QUuid>

namespace {

constexpr int kTriggerPercent = 85;
constexpr int kRecentUserPercent = 10;
/// 压缩请求的对话记录最多占输入预算的多少：其余留给输出与摘要。
constexpr int kTranscriptPercent = 90;

/// 压缩请求里各类消息保留多少字符：只要结论与证据 id，不要整段日志原文。
constexpr int kUserChars = 1500;
constexpr int kAssistantChars = 1500;
constexpr int kToolChars = 800;
constexpr int kArgumentChars = 200;

QString capped(const QString &text, int maxChars) {
    if (maxChars <= 0 || text.size() <= maxChars) return text;
    return text.left(maxChars) + QStringLiteral("…");
}

/// 压到 @p budgetTokens 以内，超出部分用省略号收尾。预算极小时也至少留一个省略号。
QString clampToTokens(const QString &text, int budgetTokens) {
    if (budgetTokens <= 0 || text.isEmpty()) return {};
    if (AgentContextBuilder::estimateTokens(text) <= budgetTokens) return text;
    qsizetype low = 0;
    qsizetype high = text.size();
    while (low < high) {
        const qsizetype mid = (low + high + 1) / 2;
        if (AgentContextBuilder::estimateTokens(text.left(mid)) + 1 <= budgetTokens) {
            low = mid;
        } else {
            high = mid - 1;
        }
    }
    return text.left(low) + QStringLiteral("…");
}

qsizetype coverageIndex(const QList<Agent::Message> &history,
                        const AgentContextCompactor::State &state) {
    if (state.coveredThroughId.isEmpty()) return -1;
    for (qsizetype i = history.size() - 1; i >= 0; --i) {
        if (history.at(i).id == state.coveredThroughId) return i;
    }
    return -1;
}

QString messageLine(const Agent::Message &message) {
    switch (message.role) {
    case Agent::Role::User:
        return QStringLiteral("User: ") + capped(message.content, kUserChars);
    case Agent::Role::Assistant: {
        QString line = QStringLiteral("Assistant: ") + capped(message.content, kAssistantChars);
        for (const Agent::ToolCall &call : message.toolCalls) {
            const QString arguments =
                QString::fromUtf8(QJsonDocument(call.arguments).toJson(QJsonDocument::Compact));
            line += QStringLiteral("\nTool call %1: %2")
                        .arg(call.name, capped(arguments, kArgumentChars));
        }
        return line;
    }
    case Agent::Role::Tool:
        return QStringLiteral("Tool result (%1): ").arg(message.toolName) +
               capped(message.content, kToolChars);
    case Agent::Role::System:
        break;
    }
    return {};
}

/// 最近一组「assistant 带 tool_calls 且每个调用都有结果」的起点；没有则 -1。
qsizetype lastCompleteGroupStart(const QList<Agent::Message> &history, qsizetype from) {
    QHash<QString, qsizetype> resultAt;
    for (qsizetype i = from; i < history.size(); ++i) {
        const Agent::Message &message = history.at(i);
        if (message.role == Agent::Role::Tool) resultAt.insert(message.toolCallId, i);
    }
    qsizetype found = -1;
    for (qsizetype i = from; i < history.size(); ++i) {
        const Agent::Message &message = history.at(i);
        if (message.role != Agent::Role::Assistant || message.toolCalls.isEmpty()) continue;
        bool complete = true;
        for (const Agent::ToolCall &call : message.toolCalls) {
            const auto at = resultAt.constFind(call.id);
            if (call.id.isEmpty() || at == resultAt.constEnd() || *at <= i) {
                complete = false;
                break;
            }
        }
        if (complete) found = i;
    }
    return found;
}

qsizetype lastUserAt(const QList<Agent::Message> &history, qsizetype from) {
    for (qsizetype i = history.size() - 1; i >= from; --i) {
        if (history.at(i).role == Agent::Role::User) return i;
    }
    return -1;
}

}  // namespace

namespace AgentContextCompactor {

int triggerPercent() { return kTriggerPercent; }

int recentUserPercent() { return kRecentUserPercent; }

QJsonObject State::toJson() const {
    QJsonObject object{{QStringLiteral("schema"), 1},
                       {QStringLiteral("summary"), summary},
                       {QStringLiteral("coveredThroughId"), coveredThroughId},
                       {QStringLiteral("compactCount"), compactCount}};
    if (!summarizedAt.isEmpty()) object.insert(QStringLiteral("summarizedAt"), summarizedAt);
    return object;
}

State State::fromJson(const QJsonObject &object) {
    State state;
    state.summary = object.value(QStringLiteral("summary")).toString();
    state.coveredThroughId = object.value(QStringLiteral("coveredThroughId")).toString();
    state.compactCount = object.value(QStringLiteral("compactCount")).toInt();
    state.summarizedAt = object.value(QStringLiteral("summarizedAt")).toString();
    return state;
}

QString systemPrompt(QString *problem) {
    const AgentPrompt prompt = AgentPromptLibrary::load(QStringLiteral("compaction"), problem);
    return prompt.text;
}

bool coverageFound(const QList<Agent::Message> &history, const State &state) {
    if (state.coveredThroughId.isEmpty()) return false;
    return coverageIndex(history, state) >= 0;
}

qsizetype retainedStart(const QList<Agent::Message> &history, const State &state) {
    if (state.coveredThroughId.isEmpty()) return 0;
    const qsizetype at = coverageIndex(history, state);
    return at < 0 ? 0 : at + 1;
}

qsizetype compactionStart(const QList<Agent::Message> &history) {
    const qsizetype userAt = lastUserAt(history, 0);
    if (userAt < 0) return 0;
    const qsizetype group = lastCompleteGroupStart(history, userAt);
    if (group > userAt) return group;
    return userAt;
}

QList<Agent::Message> requestMessages(const QList<Agent::Message> &history, const State &state,
                                      qsizetype startIndex, int budgetTokens, QString *problem) {
    if (problem != nullptr) problem->clear();
    const auto fail = [problem](const QString &text) {
        if (problem != nullptr) *problem = text;
        return QList<Agent::Message>{};
    };
    const qsizetype from = retainedStart(history, state);
    if (startIndex <= from) return fail(QStringLiteral("没有可压缩的早期消息"));  // i18n-ignore
    if (startIndex > history.size()) return fail(QStringLiteral("压缩边界超出历史"));  // i18n-ignore

    QStringList lines;
    if (state.valid()) {
        lines.append(QStringLiteral("Previous hand-off summary:\n") + state.summary);
    }
    for (qsizetype i = from; i < startIndex; ++i) {
        const QString line = messageLine(history.at(i));
        if (!line.isEmpty()) lines.append(line);
    }
    if (lines.isEmpty()) return fail(QStringLiteral("没有可压缩的早期消息"));  // i18n-ignore

    const QString record = lines.join(QStringLiteral("\n\n"));
    const int limit = qMax(1, budgetTokens * kTranscriptPercent / 100);
    if (AgentContextBuilder::estimateTokens(record) > limit) {
        return fail(QStringLiteral("早期对话记录放不进压缩请求的输入预算"));  // i18n-ignore
    }

    Agent::Message ask;
    ask.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    ask.role = Agent::Role::User;
    ask.status = Agent::MessageStatus::Complete;
    ask.createdAt = QDateTime::currentDateTimeUtc();
    ask.content = record;
    return {ask};
}

QString summaryFromReply(const QString &replyText) {
    QString text = replyText.trimmed();
    if (text.isEmpty()) return {};
    if (text.startsWith(QStringLiteral("```"))) {
        const qsizetype firstNewline = text.indexOf(QLatin1Char('\n'));
        if (firstNewline > 0) text = text.mid(firstNewline + 1);
        if (text.endsWith(QStringLiteral("```"))) text.chop(3);
        text = text.trimmed();
    }
    return text;
}

Projection project(const QList<Agent::Message> &history, const State &state, int budgetTokens) {
    Projection result;
    if (!state.valid()) {
        result.problem = QStringLiteral("没有可用的摘要");  // i18n-ignore
        return result;
    }
    if (!state.coveredThroughId.isEmpty() && !coverageFound(history, state)) {
        result.problem = QStringLiteral("摘要覆盖点不在历史里");  // i18n-ignore
        return result;
    }
    const qsizetype start = retainedStart(history, state);
    if (start >= history.size()) {
        result.problem = QStringLiteral("摘要覆盖点之后没有可发送的消息");  // i18n-ignore
        return result;
    }

    QList<Agent::Message> window;
    for (qsizetype i = start; i < history.size(); ++i) {
        if (history.at(i).role != Agent::Role::System) window.append(history.at(i));
    }
    if (window.isEmpty()) {
        result.problem = QStringLiteral("摘要覆盖点之后没有可发送的消息");  // i18n-ignore
        return result;
    }

    // 摘要与最近用户原话合计不超过输入预算的 10%；先保证摘要，再按从新到旧补原话。
    const int prefixBudget = qMax(1, budgetTokens * kRecentUserPercent / 100);
    const QString summaryTemplate = QCoreApplication::translate(
        "AgentContextCompactor", "以下为此前对话的摘要，早先的原始消息已压缩：\n%1");
    // 标签和正文之间的空行也算前缀的 token，先扣掉再压摘要。
    const int labelTokens = AgentContextBuilder::estimateTokens(summaryTemplate.arg(QString()));
    QString prefixText = summaryTemplate.arg(
        clampToTokens(state.summary, qMax(1, prefixBudget - labelTokens - 2)));
    int used = AgentContextBuilder::estimateTokens(prefixText);

    // 窗口从 assistant 开始时，摘要后要补一条用户消息，里面会带当前轮的用户原话；
    // 这份原话不再重复进「最近的原话」。
    const bool windowHasUser =
        std::any_of(window.cbegin(), window.cend(), [](const Agent::Message &message) {
            return message.role == Agent::Role::User;
        });
    const qsizetype currentUserAt = windowHasUser ? -1 : lastUserAt(history, 0);

    QStringList recent;
    for (qsizetype i = start - 1; i >= 0; --i) {
        if (i == currentUserAt) continue;
        const Agent::Message &message = history.at(i);
        if (message.role != Agent::Role::User) continue;
        const QString text = message.content.trimmed();
        if (text.isEmpty()) continue;
        const int cost = AgentContextBuilder::estimateTokens(text);
        if (used + cost > prefixBudget) break;
        recent.prepend(text);
        used += cost;
    }
    if (!recent.isEmpty()) {
        prefixText += QCoreApplication::translate("AgentContextCompactor",
                                                  "\n\n最近的原话（从新到旧）：\n%1")
                          .arg(recent.join(QStringLiteral("\n---\n")));
    }

    QList<Agent::Message> kept = window;
    if (kept.constFirst().role == Agent::Role::User) {
        // 窗口从用户消息开始（一轮开头压缩）：摘要拼在它前面。
        Agent::Message &head = kept.first();
        head.content = prefixText + QStringLiteral("\n\n") + head.content;
    } else {
        // 压缩发生在两次工具调用之间：窗口从 assistant 开始，摘要前补一条用户消息。
        // 窗口里已有用户消息（压缩后又聊了一轮）时只放摘要：同一句话不重复，新的请求
        // 也不会排到旧工具结果前面。
        Agent::Message head;
        head.id = QStringLiteral("agent-compaction-summary");
        head.role = Agent::Role::User;
        head.status = Agent::MessageStatus::Complete;
        head.content = prefixText;
        if (currentUserAt >= 0) {
            head.content += QStringLiteral("\n\n") + history.at(currentUserAt).content;
        }
        kept.prepend(head);
    }

    // 不配对收尾：没有结果的 tool_calls 去掉调用（保留正文），没有声明的 tool 结果丢掉。
    QHash<QString, bool> resultSeen;
    for (const Agent::Message &message : std::as_const(kept)) {
        if (message.role == Agent::Role::Tool) resultSeen.insert(message.toolCallId, true);
    }
    QList<Agent::Message> sanitized;
    QHash<QString, bool> declared;
    for (Agent::Message message : std::as_const(kept)) {
        if (message.role == Agent::Role::Tool) {
            if (!declared.value(message.toolCallId)) continue;
            sanitized.append(message);
            continue;
        }
        if (message.role == Agent::Role::Assistant && !message.toolCalls.isEmpty()) {
            QList<Agent::ToolCall> paired;
            for (const Agent::ToolCall &call : message.toolCalls) {
                if (resultSeen.value(call.id) && !declared.value(call.id)) {
                    paired.append(call);
                    declared.insert(call.id, true);
                }
            }
            message.toolCalls = paired;
        }
        sanitized.append(message);
    }
    result.messages = sanitized;
    return result;
}

}  // namespace AgentContextCompactor
