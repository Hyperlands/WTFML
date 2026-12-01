/**
 * @file AgentContextBuilder.hpp
 * @brief 上下文预算、按回合裁剪历史和省略标记。
 */

#pragma once

#include "AgentTypes.hpp"

#include <QList>
#include <QString>

struct AgentContextReport {
    int estimatedTokens = 0;
    int budgetTokens = 0;
    qsizetype omittedMessages = 0;
    bool truncated = false;
    qsizetype messageCount = 0;
    int usedPercent = 0;
    bool overBudget = false;
};

class AgentContextBuilder {
public:
    static int estimateTokens(const QString &text);
    static int reservedOutputTokens(int maxOutput);
    /// 输入总预算（上下文窗口减去预留输出和 512 token 安全余量）。
    static int budgetFor(int contextWindow, int maxOutput);
    /// 输入总预算的占用百分比（0–100，向上取整）。
    static int usedPercent(int usedTokens, int contextWindow, int maxOutput);
    /// 运行期读取当前实际加载的界面语言名（不缓存，切换后下一轮生效）。
    static QString interfaceLanguageName();
    static QString runtimeContextLine();
    static QString withRuntimeContext(const QString &systemPrompt);

    /// 把历史原样组成发送给模型的消息（过滤掉本地 System 消息）。
    ///
    /// 这里**不再按轮裁剪**：裁剪会每轮移动请求开头，服务端前缀缓存几乎命中不了。
    /// 超预算只置 `overBudget`，由调用方交给摘要压缩（`AgentContextCompactor`）处理。
    /// @param tools 本次请求携带的工具 schema，用于计算输入预算占用。
    static QList<Agent::Message> build(const QList<Agent::Message> &history,
                                       const QString &systemPrompt, int contextWindow,
                                       int maxOutput, AgentContextReport *report = nullptr,
                                       const QJsonArray &tools = {},
                                       bool echoReasoning = false);
};
