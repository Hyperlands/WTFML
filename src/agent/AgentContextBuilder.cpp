/**
 * @file AgentContextBuilder.cpp
 * @brief 确定性裁剪（没有 LLM 摘要，见 docs/features/AGENT.md §7.3）。
 */

#include "AgentContextBuilder.hpp"

#include "../../ui/UiLanguage.hpp"

#include <QHash>

#include <cmath>
#include <limits>

namespace {

constexpr auto kOmissionMarkerId = "agent-context-omitted";
constexpr int kMessageOverhead = 4;

bool isCjk(uint ucs4) {
    return (ucs4 >= 0x3040 && ucs4 <= 0x30ff) ||   // 日文假名
           (ucs4 >= 0x3400 && ucs4 <= 0x9fff) ||   // CJK 扩展/基本区
           (ucs4 >= 0xf900 && ucs4 <= 0xfaff) ||   // 兼容表意
           (ucs4 >= 0xac00 && ucs4 <= 0xd7af);     // 韩文
}

qint64 messageTokens(const Agent::Message &message, bool echoReasoning) {
    const auto estimateTokens = AgentContextBuilder::estimateTokens;
    if (message.role == Agent::Role::System) return 0;
    qint64 cost = estimateTokens(message.content) + kMessageOverhead;
    if (message.role == Agent::Role::User && !message.modelContext.isEmpty()) {
        cost += estimateTokens(message.modelContext) + 1;  // 正文与快照间的换行
    } else if (message.role == Agent::Role::Tool) {
        cost += estimateTokens(message.toolCallId) + estimateTokens(message.toolName);
    } else if (message.role == Agent::Role::Assistant) {
        if (echoReasoning) cost += estimateTokens(message.reasoning);
        for (const Agent::ToolCall &call : message.toolCalls) {
            const auto arguments = QJsonDocument(call.arguments).toJson(QJsonDocument::Compact);
            cost += estimateTokens(call.id) + estimateTokens(call.name) +
                    estimateTokens(QString::fromUtf8(arguments)) + 16;
        }
    }
    return cost;
}

int markerTokens(qsizetype omittedCount) {
    if (omittedCount == 0) return 0;
    return AgentContextBuilder::estimateTokens(AgentContextBuilder::omissionMarker(omittedCount)) +
           kMessageOverhead;
}

}  // namespace

int AgentContextBuilder::estimateTokens(const QString &text) {
    // 保守启发式：CJK 一个字 1 token，其余字符 0.3 token（略高于常见 BPE 的英文比例）。
    double ascii = 0.0;
    double cjk = 0.0;
    for (const QChar ch : text) {
        if (isCjk(ch.unicode())) {
            cjk += 1.0;
        } else if (ch.unicode() < 0x80) {
            ascii += 0.3;
        } else {
            // emoji / 其他非 ASCII：保守按 1 token 算。
            cjk += 1.0;
        }
    }
    return int(ascii + cjk + 0.999);
}

int AgentContextBuilder::reservedOutputTokens(int maxOutput) {
    return qMax(1, maxOutput);
}

int AgentContextBuilder::budgetFor(int contextWindow, int maxOutput) {
    return int(qMax<qint64>(0, qint64(contextWindow) - reservedOutputTokens(maxOutput) - 512));
}

int AgentContextBuilder::usedPercent(int usedTokens, int contextWindow, int maxOutput) {
    const int budget = budgetFor(contextWindow, maxOutput);
    if (budget <= 0 || usedTokens >= budget) return 100;
    return qMax(0, int(std::ceil(usedTokens * 100.0 / budget)));
}

QString AgentContextBuilder::omissionMarker(qsizetype omittedCount) {
    return QStringLiteral("(Earlier %1 message(s) omitted)")
        .arg(qMax<qsizetype>(0, omittedCount));  // i18n-ignore
}

bool AgentContextBuilder::isOmissionMarker(const Agent::Message &message) {
    return message.role == Agent::Role::System && message.id == QLatin1String(kOmissionMarkerId);
}

QString AgentContextBuilder::interfaceLanguageName() {
    return UiLanguage::isEnglish() ? QStringLiteral("English") : QStringLiteral("Simplified Chinese");
}

QString AgentContextBuilder::runtimeContextLine() {
    return QStringLiteral("Interface language: %1").arg(interfaceLanguageName());
}

QString AgentContextBuilder::withRuntimeContext(const QString &systemPrompt) {
    const QString contextLine = runtimeContextLine();
    if (systemPrompt.isEmpty()) return contextLine;
    return systemPrompt + QStringLiteral("\n\n") + contextLine;
}

QList<Agent::Message> AgentContextBuilder::build(const QList<Agent::Message> &history,
                                                 const QString &systemPrompt, int contextWindow,
                                                 int maxOutput, AgentContextReport *report,
                                                 const QJsonArray &tools, bool echoReasoning,
                                                 AgentContextWindow *window,
                                                 bool keepWholeHistory) {
    AgentContextReport result;
    result.budgetTokens = budgetFor(contextWindow, maxOutput);
    qint64 fixedTokens = 0;
    if (!systemPrompt.trimmed().isEmpty()) {
        fixedTokens += estimateTokens(systemPrompt) + kMessageOverhead;
    }
    if (!tools.isEmpty()) {
        const QByteArray schemaJson = QJsonDocument(tools).toJson(QJsonDocument::Compact);
        fixedTokens += estimateTokens(QString::fromUtf8(schemaJson));
    }
    const qint64 historyBudget = result.budgetTokens - fixedTokens;

    // 摘要压缩生效后不再按轮裁剪：把传进来的历史原样带上，请求开头保持不变。
    if (keepWholeHistory) {
        QList<Agent::Message> whole;
        qint64 used = fixedTokens;
        for (const Agent::Message &message : history) {
            if (message.role == Agent::Role::System) continue;
            whole.append(message);
            used += messageTokens(message, echoReasoning);
        }
        result.messageCount = whole.size();
        result.estimatedTokens = int(qMin<qint64>(used, std::numeric_limits<int>::max()));
        result.usedPercent = usedPercent(result.estimatedTokens, contextWindow, maxOutput);
        result.overBudget = used > result.budgetTokens;
        if (report != nullptr) *report = result;
        return whole;
    }

    // 同一 id 再次出现时，结果属于最近一次声明该 id 的调用。
    qsizetype lastUser = -1;
    qsizetype lastMessage = -1;
    QHash<QString, qsizetype> callOwners;
    QList<qsizetype> groupEnds(history.size(), -1);
    for (qsizetype i = 0; i < history.size(); ++i) {
        const Agent::Message &message = history.at(i);
        if (message.role == Agent::Role::System) continue;
        lastMessage = i;
        if (message.role == Agent::Role::User) {
            lastUser = i;
        } else if (message.role == Agent::Role::Assistant) {
            for (const Agent::ToolCall &call : message.toolCalls) {
                if (!call.id.isEmpty()) callOwners.insert(call.id, i);
            }
        } else if (message.role == Agent::Role::Tool) {
            const auto owner = callOwners.constFind(message.toolCallId);
            if (owner != callOwners.constEnd()) groupEnds[*owner] = i;
        }
    }

    // 裁剪边界最多移到当前用户回合的开头，且要避开工具调用与对应结果之间的位置。
    QList<qsizetype> cuts{0};
    const qsizetype essentialStart = lastUser >= 0 ? lastUser : lastMessage;
    qsizetype lastGroupEnd = -1;
    for (qsizetype i = 0; i <= essentialStart; ++i) {
        const Agent::Role role = history.at(i).role;
        const bool canStart = lastUser >= 0 ? role == Agent::Role::User : role == Agent::Role::Assistant;
        if (i > 0 && i > lastGroupEnd && canStart) cuts.append(i);
        lastGroupEnd = qMax(lastGroupEnd, groupEnds.at(i));
    }

    qsizetype firstKept = 0;
    if (window != nullptr && window->firstKept > 0 && cuts.contains(window->firstKept) &&
        history.at(window->firstKept).id == window->firstKeptId) {
        firstKept = window->firstKept;
    }
    for (qsizetype i = 0; i < firstKept; ++i) {
        if (history.at(i).role != Agent::Role::System) ++result.omittedMessages;
    }
    qint64 retainedTokens = 0;
    QList<qint64> costs(history.size(), 0);
    for (qsizetype i = firstKept; i < history.size(); ++i) {
        costs[i] = messageTokens(history.at(i), echoReasoning);
        retainedTokens += costs.at(i);
    }

    // 到 80% 才移动边界，一次裁到 50% 或最后一个可用边界。
    if ((retainedTokens + markerTokens(result.omittedMessages)) * 5 >= historyBudget * 4) {
        for (const qsizetype cut : cuts) {
            if (cut <= firstKept) continue;
            for (; firstKept < cut; ++firstKept) {
                if (costs.at(firstKept) == 0) continue;
                retainedTokens -= costs.at(firstKept);
                ++result.omittedMessages;
            }
            if ((retainedTokens + markerTokens(result.omittedMessages)) * 2 <= historyBudget) break;
        }
    }

    QList<Agent::Message> picked;
    result.truncated = result.omittedMessages > 0;
    result.overBudget = retainedTokens > historyBudget;
    const int omissionTokens = markerTokens(result.omittedMessages);
    // 预算刚好容纳当前回合时，给正文和工具结果让出标记所占的空间。
    if (result.truncated && retainedTokens + omissionTokens <= historyBudget) {
        Agent::Message marker;
        marker.id = QString::fromLatin1(kOmissionMarkerId);
        marker.role = Agent::Role::System;
        marker.content = omissionMarker(result.omittedMessages);
        picked.append(marker);
        retainedTokens += omissionTokens;
    }
    for (qsizetype i = firstKept; i < history.size(); ++i) {
        if (history.at(i).role != Agent::Role::System) picked.append(history.at(i));
    }
    if (window != nullptr && !result.overBudget) {
        window->firstKept = firstKept;
        window->firstKeptId = firstKept > 0 ? history.at(firstKept).id : QString();
    }
    result.messageCount = picked.size();
    result.estimatedTokens = int(qMin<qint64>(fixedTokens + retainedTokens,
                                            std::numeric_limits<int>::max()));
    result.usedPercent = usedPercent(result.estimatedTokens, contextWindow, maxOutput);
    if (report != nullptr) *report = result;
    return picked;
}
