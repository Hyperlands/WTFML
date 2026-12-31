/**
 * @file AgentContextBuilder.cpp
 * @brief 预算估算与请求投影（摘要压缩见 AgentContextCompactor）。
 */

#include "AgentContextBuilder.hpp"

#include "../../ui/UiLanguage.hpp"

#include <QHash>
#include <QJsonDocument>
#include <QSet>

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
    // #389：附件按元数据加，不读盘。文本按 UTF-8 字节 / 3（ASCII 与 CJK 都偏保守）；
    // 图片按 512×512 的块数算，上限 1600。
    for (const Agent::Attachment &attachment : message.attachments) {
        if (attachment.isText()) {
            cost += int(attachment.bytes / 3) + 16;
            continue;
        }
        const int cols = qMax(1, (attachment.width + 511) / 512);
        const int rows = qMax(1, (attachment.height + 511) / 512);
        cost += qMin(1600, 85 + 170 * cols * rows);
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

QList<Agent::Message> AgentContextBuilder::pairToolMessages(const QList<Agent::Message> &messages,
                                                          bool echoReasoning) {
    // 端点只认「一条 Assistant(tool_calls) + 紧跟其后的连续 Tool 段」这一种形状：结果在调用之前、
    // 中间夹一条别的消息、同一个 id 两条结果、空 id，都会被整轮拒（#293-1）。所以按批匹配，
    // 不做全局集合配对。
    QList<Agent::Message> paired;
    paired.reserve(messages.size());
    for (qsizetype i = 0; i < messages.size(); ++i) {
        Agent::Message message = messages.at(i);
        if (message.role == Agent::Role::Tool) {
            // 不是任何一条 assistant 的紧邻下一段：丢掉。
            continue;
        }
        if (message.role != Agent::Role::Assistant) {
            paired.append(message);
            continue;
        }
        // 收下紧跟着的连续 Tool 段，按 id 认领：只认这一批里声明过、且只认第一次出现的。
        QList<qsizetype> batch;  // 这一批 Tool 在 messages 里的下标
        qsizetype scan = i + 1;
        while (scan < messages.size() && messages.at(scan).role == Agent::Role::Tool) {
            batch.append(scan);
            ++scan;
        }
        QSet<QString> declaredIds;
        for (const Agent::ToolCall &call : std::as_const(message.toolCalls)) {
            if (!call.id.isEmpty()) declaredIds.insert(call.id);
        }
        QSet<QString> answered;
        QSet<qsizetype> keptToolIndexes;
        for (const qsizetype index : std::as_const(batch)) {
            const QString id = messages.at(index).toolCallId;
            if (id.isEmpty() || !declaredIds.contains(id) || answered.contains(id)) continue;
            answered.insert(id);
            keptToolIndexes.insert(index);
        }
        // 没拿到结果的调用去掉（正文留着）：短一截的 tool_calls 比整轮 400 强。
        QList<Agent::ToolCall> kept;
        for (const Agent::ToolCall &call : std::as_const(message.toolCalls)) {
            if (answered.remove(call.id)) kept.append(call);
        }
        message.toolCalls = kept;
        // 调用全被剥光的 assistant 只剩正文：没有正文就整条不发 —— 严格的网关会拒空 assistant，
        // 也会拒连续两条 assistant（#293-2）。不把推理发回去时，只有推理的 assistant 同样整条
        // 丢掉：它序列化出去就是一条空 assistant（#502-6）。
        if (!message.toolCalls.isEmpty() || !message.content.trimmed().isEmpty() ||
            (echoReasoning && !message.reasoning.trimmed().isEmpty())) {
            paired.append(message);
        }
        for (const qsizetype index : std::as_const(batch)) {
            if (keptToolIndexes.contains(index)) paired.append(messages.at(index));
        }
        i = scan - 1;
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
    picked = pairToolMessages(picked, echoReasoning);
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
