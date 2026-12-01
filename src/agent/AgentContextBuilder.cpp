/**
 * @file AgentContextBuilder.cpp
 * @brief 预算估算与请求投影（摘要压缩见 AgentContextCompactor）。
 */

#include "AgentContextBuilder.hpp"

#include "../../ui/UiLanguage.hpp"

#include <QJsonDocument>

#include <cmath>
#include <limits>

namespace {

constexpr int kMessageOverhead = 4;

bool isCjk(uint ucs4) {
    return (ucs4 >= 0x3040 && ucs4 <= 0x30ff) ||   // 日文假名
           (ucs4 >= 0x3400 && ucs4 <= 0x9fff) ||   // CJK 扩展/基本区
           (ucs4 >= 0xf900 && ucs4 <= 0xfaff) ||   // 兼容表意
           (ucs4 >= 0xac00 && ucs4 <= 0xd7af);     // 韩文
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

int AgentContextBuilder::estimateMessage(const Agent::Message &message, bool echoReasoning) {
    const auto estimateTokens = AgentContextBuilder::estimateTokens;
    if (message.role == Agent::Role::System) return 0;
    int cost = estimateTokens(message.content) + kMessageOverhead;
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

int AgentContextBuilder::estimateMessages(const QList<Agent::Message> &messages,
                                          bool echoReasoning) {
    int total = 0;
    for (const Agent::Message &message : messages) {
        total += estimateMessage(message, echoReasoning);
    }
    return total;
}

int AgentContextBuilder::estimateSystemPrompt(const QString &systemPrompt) {
    if (systemPrompt.trimmed().isEmpty()) return 0;
    return estimateTokens(systemPrompt) + kMessageOverhead;
}

int AgentContextBuilder::estimateTools(const QJsonArray &tools) {
    if (tools.isEmpty()) return 0;
    const QByteArray schemaJson = QJsonDocument(tools).toJson(QJsonDocument::Compact);
    return estimateTokens(QString::fromUtf8(schemaJson));
}

int AgentContextBuilder::estimateRequest(const QList<Agent::Message> &messages,
                                         const QString &systemPrompt, const QJsonArray &tools,
                                         bool echoReasoning) {
    return estimateSystemPrompt(systemPrompt) + estimateTools(tools) +
           estimateMessages(messages, echoReasoning);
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
                                                 const QJsonArray &tools, bool echoReasoning) {
    AgentContextReport result;
    result.budgetTokens = budgetFor(contextWindow, maxOutput);
    qint64 fixedTokens = estimateSystemPrompt(systemPrompt) + estimateTools(tools);

    QList<Agent::Message> picked;
    picked.reserve(history.size());
    for (const Agent::Message &message : history) {
        if (message.role == Agent::Role::System) continue;  // 只在本地显示
        picked.append(message);
        fixedTokens += estimateMessage(message, echoReasoning);
    }

    result.messageCount = picked.size();
    result.overBudget = fixedTokens > result.budgetTokens;
    result.estimatedTokens = int(qMin<qint64>(fixedTokens, std::numeric_limits<int>::max()));
    result.usedPercent = usedPercent(result.estimatedTokens, contextWindow, maxOutput);
    if (report != nullptr) *report = result;
    return picked;
}
