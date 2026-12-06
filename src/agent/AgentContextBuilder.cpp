/**
 * @file AgentContextBuilder.cpp
 * @brief 预算估算与请求投影（摘要压缩见 AgentContextCompactor）。
 */

#include "AgentContextBuilder.hpp"

#include "../../ui/UiLanguage.hpp"

#include <QHash>
#include <QJsonDocument>

#include <cmath>
#include <limits>
#include <utility>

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

int AgentContextBuilder::reservedOutputTokens(int contextWindow, int maxOutput) {
    return qMax(1, qMin(maxOutput, contextWindow / 4));
}

int AgentContextBuilder::safetyMargin(int contextWindow, int estimatedInput) {
    // #311/#291-4 输入预算安全余量：max(512, ceil(W/100), ceil(E/20))。
    // 全部用 qint64 中间量，避免大窗口或大估算输入下的 int 溢出。
    const qint64 w = qMax<qint64>(0, contextWindow);
    const qint64 e = qMax<qint64>(0, estimatedInput);
    const qint64 windowPortion = (w + 99) / 100;  // ceil(W/100)
    const qint64 inputPortion = (e + 19) / 20;    // ceil(E/20)
    const qint64 margin = qMax<qint64>(512, qMax(windowPortion, inputPortion));
    return int(qMin<qint64>(margin, std::numeric_limits<int>::max()));
}

QList<Agent::Message> AgentContextBuilder::pairToolMessages(const QList<Agent::Message> &messages) {
    QHash<QString, bool> resultSeen;
    for (const Agent::Message &message : messages) {
        if (message.role == Agent::Role::Tool) resultSeen.insert(message.toolCallId, true);
    }
    QList<Agent::Message> paired;
    paired.reserve(messages.size());
    QHash<QString, bool> declared;
    for (Agent::Message message : messages) {
        if (message.role == Agent::Role::Tool) {
            // 没有声明过这个 tool_call_id 的结果：端点会整轮拒，丢掉。
            if (!declared.value(message.toolCallId)) continue;
            paired.append(message);
            continue;
        }
        if (message.role == Agent::Role::Assistant && !message.toolCalls.isEmpty()) {
            QList<Agent::ToolCall> calls;
            for (const Agent::ToolCall &call : message.toolCalls) {
                if (resultSeen.value(call.id) && !declared.value(call.id)) {
                    calls.append(call);
                    declared.insert(call.id, true);
                }
            }
            message.toolCalls = calls;  // 没拿到结果的调用去掉，正文留着
        }
        paired.append(message);
    }
    return paired;
}

int AgentContextBuilder::budgetFor(int contextWindow, int maxOutput) {
    const qint64 room = qint64(contextWindow) - reservedOutputTokens(contextWindow, maxOutput);
    if (room <= 0) return 0;
    // 输入加 5% 余量等于 ceil(input * 21 / 20)，同时还要满足固定与窗口余量。
    const qint64 byInput = room * 20 / 21;
    const qint64 byWindow = room - safetyMargin(contextWindow, 0);
    return int(qMax<qint64>(0, qMin(byInput, byWindow)));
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
                                                 const QJsonArray &tools, bool echoReasoning,
                                                 double calibration) {
    AgentContextReport result;
    result.budgetTokens = budgetFor(contextWindow, maxOutput);

    QList<Agent::Message> picked;
    picked.reserve(history.size());
    for (const Agent::Message &message : history) {
        if (message.role == Agent::Role::System) continue;  // 只在本地显示
        picked.append(message);
    }
    picked = pairToolMessages(picked);
    qint64 fixedTokens = estimateSystemPrompt(systemPrompt) + estimateTools(tools);
    for (const Agent::Message &message : std::as_const(picked)) {
        fixedTokens += estimateMessage(message, echoReasoning);
    }

    result.messageCount = picked.size();
    result.rawEstimatedTokens = int(qMin<qint64>(fixedTokens, std::numeric_limits<int>::max()));
    // 校正只放大：估算偏低时把占用算大一点，预算判断才拦得住；偏高时不缩小，免得放出去被端点拒。
    // 校正后向上取整，估算宁多勿少。
    const double scaled = double(fixedTokens) * qMax(1.0, calibration);
    result.estimatedTokens =
        int(qMin<double>(std::ceil(scaled), double(std::numeric_limits<int>::max())));
    result.overBudget = result.estimatedTokens > result.budgetTokens;
    result.usedPercent = usedPercent(result.estimatedTokens, contextWindow, maxOutput);
    if (report != nullptr) *report = result;
    return picked;
}
