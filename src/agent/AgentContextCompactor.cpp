/**
 * @file AgentContextCompactor.cpp
 * @brief 摘要压缩的提示词、记录拼装与压缩后历史（见 .hpp）。
 */

#include "AgentContextCompactor.hpp"

#include "AgentContextBuilder.hpp"
#include "AgentPromptLibrary.hpp"

#include <QCoreApplication>
#include <QDateTime>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

namespace {

constexpr int kTriggerPercent = 85;
constexpr int kRecentUserPercent = 10;
/// 压缩请求本身的输入上限占预算的比例：给摘要留出输出空间。
constexpr int kTranscriptPercent = 70;

QString messageText(const Agent::Message &message, int maxChars) {
    QString text;
    switch (message.role) {
    case Agent::Role::User:
        text = QCoreApplication::translate("AgentContextCompactor", "用户：") + message.content;
        break;
    case Agent::Role::Assistant: {
        text = QCoreApplication::translate("AgentContextCompactor", "助手：") + message.content;
        for (const Agent::ToolCall &call : message.toolCalls) {
            const QString args =
                QString::fromUtf8(QJsonDocument(call.arguments).toJson(QJsonDocument::Compact));
            text += QCoreApplication::translate("AgentContextCompactor", "\n[调用 %1 %2]").arg(call.name, args.left(200));
        }
        break;
    }
    case Agent::Role::Tool:
        text = QCoreApplication::translate("AgentContextCompactor", "结果（%1）：").arg(message.toolName) + message.content;
        break;
    case Agent::Role::System:
        text = QCoreApplication::translate("AgentContextCompactor", "说明：") + message.content;
        break;
    }
    if (maxChars > 0 && text.size() > maxChars) text = text.left(maxChars) + QStringLiteral("…");
    return text;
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

QString transcript(const QList<Agent::Message> &history, int maxChars) {
    // 从最新往回装，装到上限为止；顺序仍是旧到新。
    QStringList lines;
    int used = 0;
    for (int i = history.size() - 1; i >= 0; --i) {
        const Agent::Message &message = history.at(i);
        if (message.role == Agent::Role::System) continue;
        // 工具结果是原始输出，压缩时只要结论，不要整段日志。
        const int cap = message.role == Agent::Role::Tool ? 400 : 2000;
        const QString line = messageText(message, cap);
        used += line.size();
        if (maxChars > 0 && used > maxChars) break;
        lines.prepend(line);
    }
    return lines.join(QStringLiteral("\n\n"));
}

QString summaryFromReply(const QString &replyText) {
    QString text = replyText.trimmed();
    if (text.isEmpty()) return QString();
    // 模型偶尔会包一层 markdown 代码块；去掉最外层围栏。
    if (text.startsWith(QStringLiteral("```"))) {
        const qsizetype firstNewline = text.indexOf(QLatin1Char('\n'));
        if (firstNewline > 0) text = text.mid(firstNewline + 1);
        if (text.endsWith(QStringLiteral("```"))) text.chop(3);
        text = text.trimmed();
    }
    return text;
}

QList<Agent::Message> compactedHistory(const QList<Agent::Message> &history, const State &state,
                                       int budgetTokens, QString *problem) {
    const auto fail = [problem](const QString &message) {
        if (problem != nullptr) *problem = message;
        return QList<Agent::Message>{};
    };
    if (!state.valid()) return fail(QCoreApplication::translate("AgentContextCompactor", "没有可用的摘要"));

    // 从覆盖点之后取原始消息；覆盖点找不到（旧摘要/消息被裁过）就从头取。
    qsizetype start = 0;
    if (!state.coveredThroughId.isEmpty()) {
        for (qsizetype i = 0; i < history.size(); ++i) {
            if (history.at(i).id == state.coveredThroughId) {
                start = i + 1;
                break;
            }
        }
    }
    QList<Agent::Message> tail;
    for (qsizetype i = start; i < history.size(); ++i) {
        if (history.at(i).role == Agent::Role::System) continue;
        tail.append(history.at(i));
    }
    if (tail.isEmpty()) return fail(QCoreApplication::translate("AgentContextCompactor", "压缩点之后没有可发送的消息"));

    // 最近用户原话：从新到旧取，总量不超过预算的 10%。
    const int userBudget = qMax(1, budgetTokens * kRecentUserPercent / 100);
    QStringList recent;
    int used = 0;
    for (qsizetype i = tail.size() - 1; i >= 0; --i) {
        if (tail.at(i).role != Agent::Role::User) continue;
        const int cost = AgentContextBuilder::estimateTokens(tail.at(i).content);
        if (!recent.isEmpty() && used + cost > userBudget) break;
        recent.prepend(tail.at(i).content);
        used += cost;
    }

    // 最后一条消息必须是当前这一轮的用户消息：它在 tail 里，且必须是 tail 的最后一条。
    if (tail.constLast().role != Agent::Role::User) {
        return fail(QCoreApplication::translate("AgentContextCompactor", "当前轮的最后一条不是用户消息，压缩后无法成对发送"));
    }
    QString prefix = QCoreApplication::translate(
                         "AgentContextCompactor",
                         "以下为此前对话的摘要（早先的原始消息已压缩）：\n%1")
                         .arg(state.summary);
    if (!recent.isEmpty()) {
        prefix += QCoreApplication::translate("AgentContextCompactor", "\n\n最近的原话：\n%1")
                      .arg(recent.join(QStringLiteral("\n---\n")));
    }

    QList<Agent::Message> result;
    Agent::Message head = tail.constLast();
    head.content = prefix + QStringLiteral("\n\n") + head.content;
    // 摘要之后只跟最近一组完整的工具调用（assistant + 它的全部 tool 结果），
    // 且必须成对，不能留孤立的工具结果。
    qsizetype lastAssistant = -1;
    for (qsizetype i = tail.size() - 2; i >= 0; --i) {
        if (tail.at(i).role != Agent::Role::Assistant) continue;
        bool paired = true;
        for (const Agent::ToolCall &call : tail.at(i).toolCalls) {
            bool found = false;
            for (qsizetype j = i + 1; j < tail.size() - 1; ++j) {
                const Agent::Message &candidate = tail.at(j);
                if (candidate.role == Agent::Role::Tool && candidate.toolCallId == call.id) {
                    found = true;
                    break;
                }
            }
            if (!found) {
                paired = false;
                break;
            }
        }
        if (paired) {
            lastAssistant = i;
            break;
        }
    }
    if (lastAssistant >= 0) {
        for (qsizetype i = lastAssistant; i < tail.size() - 1; ++i) {
            result.append(tail.at(i));
        }
    }
    result.append(head);
    return result;
}

int estimateInputTokens(const QList<Agent::Message> &history, const QString &systemPrompt,
                        const QJsonArray &tools) {
    int total = AgentContextBuilder::estimateTokens(systemPrompt) + 4;
    if (!tools.isEmpty()) {
        total += AgentContextBuilder::estimateTokens(
            QString::fromUtf8(QJsonDocument(tools).toJson(QJsonDocument::Compact)));
    }
    for (const Agent::Message &message : history) {
        if (message.role == Agent::Role::System) continue;
        total += AgentContextBuilder::estimateTokens(message.content);
        total += AgentContextBuilder::estimateTokens(message.reasoning);
        total += AgentContextBuilder::estimateTokens(message.modelContext) + 4;
    }
    return total;
}

bool shouldCompact(int usedTokens, int budgetTokens, const QList<Agent::Message> &history,
                   const State &state) {
    if (budgetTokens <= 0) return false;
    if (usedTokens * 100 < budgetTokens * kTriggerPercent) return false;
    // 至少要有两条非 system 消息才值得压缩，否则没东西可压。
    int count = 0;
    for (const Agent::Message &message : history) {
        if (message.role != Agent::Role::System) ++count;
        if (count >= 2 && !message.toolCalls.isEmpty()) break;
    }
    if (count < 2) return false;
    Q_UNUSED(state);
    return true;
}

}  // namespace AgentContextCompactor
