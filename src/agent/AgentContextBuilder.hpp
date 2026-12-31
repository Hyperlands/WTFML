/**
 * @file AgentContextBuilder.hpp
 * @brief 上下文预算与请求投影。压缩早先历史由 `AgentContextCompactor` 负责。
 */

#pragma once

#include "AgentTypes.hpp"

#include <QList>
#include <QString>

struct AgentContextReport {
    /// 已乘上校正系数的估算；预算判断（压缩阈值、是否放得下）用这个。
    int estimatedTokens = 0;
    /// 未校正的字符启发式估算；在线校准拿它跟服务端回报的 prompt token 比。
    int rawEstimatedTokens = 0;
    int budgetTokens = 0;
    qsizetype messageCount = 0;
    int usedPercent = 0;
    bool overBudget = false;
};

class AgentContextBuilder {
public:
    static int estimateTokens(const QString &text);
    static int estimateMessage(const Agent::Message &message, bool echoReasoning = false);
    static int estimateMessages(const QList<Agent::Message> &messages,
                                bool echoReasoning = false);
    static int estimateSystemPrompt(const QString &systemPrompt);
    static int estimateTools(const QJsonArray &tools);
    /// 一次请求的输入占用（系统提示 + 工具 + 消息），与 `build()` 同一套估算。
    static int estimateRequest(const QList<Agent::Message> &messages,
                               const QString &systemPrompt, const QJsonArray &tools,
                               bool echoReasoning = false);
    static int reservedOutputTokens(int contextWindow, int maxOutput);
    /// 输入预算安全余量：max(512, ceil(W/100), ceil(E/20))，随窗口与估算输入增长。
    /// 预算与输入有效性共用这一公式（#311 / #291-4）。
    static int safetyMargin(int contextWindow, int estimatedInput);
    /// 配对清洗：按「一条 Assistant(tool_calls) + 紧跟的连续 Tool 段」逐批匹配。
    /// 丢掉位置不对的 tool 结果、空 id 和同一个 id 的重复结果，去掉没有结果的 `tool_calls`；
    /// 调用被剥光且没有正文的 assistant 整条不发。发给模型前的最后一道闸 —— 端点要求
    /// 每个 `tool_call_id` 都有结果、每个结果都紧跟在它的调用后面。
    /// @param echoReasoning 这次请求会不会把 `reasoning` 发出去（send-back）。不会发时，只有推理、
    ///                      没有正文也没有调用的 assistant 整条丢掉（#502-6）：留着只会序列化成
    ///                      一条空 `{"role":"assistant","content":""}`。
    static QList<Agent::Message> pairToolMessages(const QList<Agent::Message> &messages,
                                                  bool echoReasoning = true);
    /// 输入总预算 = 最大合法输入：满足
    /// E + safetyMargin(W, E) <= W - reservedOutputTokens(W, O) 的最大 E，整数闭式求解。
    static int budgetFor(int contextWindow, int maxOutput);
    /// 输入总预算的占用百分比（0–100，向上取整）。
    static int usedPercent(int usedTokens, int contextWindow, int maxOutput);
    /// 运行期读取当前实际加载的界面语言名（不缓存，切换后下一轮生效）。
    static QString interfaceLanguageName();
    static QString runtimeContextLine();
    static QString withRuntimeContext(const QString &systemPrompt);

    /// 从完整历史取出发给模型的消息：只去掉本地 system 说明，不再按轮裁剪；
    /// tool_calls 与 tool 结果在这里做一次配对清洗。
    /// @param tools 本次请求携带的工具 schema，计入固定开销。
    /// @param calibration 本机估算与服务端实际输入 token 的比值（`AgentLoop` 的在线校准）；
    ///                    1.0 = 不校正，小于 1 的值按 1.0 算（只放大不缩小）。
    static QList<Agent::Message> build(const QList<Agent::Message> &history,
                                       const QString &systemPrompt, int contextWindow,
                                       int maxOutput, AgentContextReport *report = nullptr,
                                       const QJsonArray &tools = {}, bool echoReasoning = false,
                                       double calibration = 1.0);
};
