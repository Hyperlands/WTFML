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

struct AgentContextWindow {
    qsizetype firstKept = 0;
    QString firstKeptId;
};

class AgentContextBuilder {
public:
    static int estimateTokens(const QString &text);
    static QString omissionMarker(qsizetype omittedCount);
    /// 供应商适配器用这个标记识别请求专用的 Role::System 消息。
    static bool isOmissionMarker(const Agent::Message &message);
    static int reservedOutputTokens(int maxOutput);
    /// 输入总预算（上下文窗口减去预留输出和 512 token 安全余量）。
    static int budgetFor(int contextWindow, int maxOutput);
    /// 输入总预算的占用百分比（0–100，向上取整）。
    static int usedPercent(int usedTokens, int contextWindow, int maxOutput);
    /// 运行期读取当前实际加载的界面语言名（不缓存，切换后下一轮生效）。
    static QString interfaceLanguageName();
    static QString runtimeContextLine();
    static QString withRuntimeContext(const QString &systemPrompt);

    /// 从完整历史取出发送给模型的消息。超预算时返回必要消息，并置 overBudget。
    /// @param tools 本次请求携带的工具 schema，用于计算剩余历史预算。
    /// @param window 按会话保存的完整历史下标。成功构建后更新，空指针表示单次构建。
    /// @param keepWholeHistory 不裁剪，原样带上传进来的全部消息。摘要压缩生效后用它：
    ///        压缩已经把历史收成「摘要 + 最近一组工具调用」，再按轮滑动会让请求开头又变。
    static QList<Agent::Message> build(const QList<Agent::Message> &history,
                                       const QString &systemPrompt, int contextWindow,
                                       int maxOutput, AgentContextReport *report = nullptr,
                                       const QJsonArray &tools = {}, bool echoReasoning = false,
                                       AgentContextWindow *window = nullptr,
                                       bool keepWholeHistory = false);
};
