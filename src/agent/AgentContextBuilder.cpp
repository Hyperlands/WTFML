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
    qint64 fixedTokens = 0;
    if (!systemPrompt.trimmed().isEmpty()) {
        fixedTokens += estimateTokens(systemPrompt) + kMessageOverhead;
    }
    if (!tools.isEmpty()) {
        const QByteArray schemaJson = QJsonDocument(tools).toJson(QJsonDocument::Compact);
        fixedTokens += estimateTokens(QString::fromUtf8(schemaJson));
    }
    const qint64 historyBudget = result.budgetTokens - fixedTokens;

    // 不按轮裁剪：分段裁剪会每轮移动请求开头，服务端前缀缓存几乎命中不了。
    // 超预算交给摘要压缩（`AgentContextCompactor`）；压缩也解不了时调用方按
    // `overBudget` 报上下文超限。这里只把传进来的历史原样带上。
    QList<Agent::Message> whole;
    qint64 used = fixedTokens;
    for (const Agent::Message &message : history) {
        if (message.role == Agent::Role::System) continue;
        whole.append(message);
        used += messageTokens(message, echoReasoning);
    }
    Q_UNUSED(historyBudget);
    Q_UNUSED(echoReasoning);
    result.messageCount = whole.size();
    result.estimatedTokens = int(qMin<qint64>(used, std::numeric_limits<int>::max()));
    result.usedPercent = usedPercent(result.estimatedTokens, contextWindow, maxOutput);
    result.overBudget = used > result.budgetTokens;
    if (report != nullptr) *report = result;
    return whole;
}
