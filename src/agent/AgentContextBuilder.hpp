/**
 * @file AgentContextBuilder.hpp
 * @brief 上下文预算与请求投影。压缩早先历史由 `AgentContextCompactor` 负责。
 */

#pragma once

#include "AgentTypes.hpp"

#include <QList>
#include <QString>

struct AgentContextReport {
    int estimatedTokens = 0;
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
    static int reservedOutputTokens(int maxOutput);
    /// 输入总预算（上下文窗口减去预留输出和 512 token 安全余量）。
    static int budgetFor(int contextWindow, int maxOutput);
    /// 输入总预算的占用百分比（0–100，向上取整）。
    static int usedPercent(int usedTokens, int contextWindow, int maxOutput);
    /// 运行期读取当前实际加载的界面语言名（不缓存，切换后下一轮生效）。
    static QString interfaceLanguageName();
    static QString runtimeContextLine();
    static QString withRuntimeContext(const QString &systemPrompt);

    /// 从完整历史取出发给模型的消息：只去掉本地 system 说明，不再按轮裁剪。
    /// @param tools 本次请求携带的工具 schema，计入固定开销。
    static QList<Agent::Message> build(const QList<Agent::Message> &history,
                                       const QString &systemPrompt, int contextWindow,
                                       int maxOutput, AgentContextReport *report = nullptr,
                                       const QJsonArray &tools = {}, bool echoReasoning = false);
};
