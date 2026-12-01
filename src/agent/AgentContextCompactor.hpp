/**
 * @file AgentContextCompactor.hpp
 * @brief 上下文「摘要压缩」：接近上限时先让模型把此前对话写成交接摘要，再用摘要替换早先历史。
 *
 * 【为什么不是滑动裁剪】
 *
 * 裁剪会让请求开头每轮都变，服务端前缀缓存几乎命中不了；而且当前这一轮不能裁 ——
 * 长工具链会在一轮中途报上下文超限。压缩的代价是一次额外请求，换来的是两次压缩之间
 * 请求开头**完全不变**。
 *
 * 【触发】
 *
 * - 发送前估算的输入达到输入预算的 85%：先压缩再发送。
 * - 一轮之中（两次工具调用之间）同样适用，压缩后继续这一轮，不终止。
 * - 端点返回上下文超长错误：压缩后重试一次；仍放不下就停止本轮并提示新建会话。
 *
 * 【失败兜底】
 *
 * 压缩请求失败，或压缩后仍放不下本轮内容时，本轮停止，调用方提示
 * 「上下文已超出模型上限，请新建会话。」并给「新建会话」按钮。不再自动另起一段。
 *
 * 【会话文件】
 *
 * 保留完整原始消息；压缩只影响**发给模型的内容**。摘要存进会话（`AgentSession::summary`），
 * 重启后继续使用，不重复压缩。
 */

#pragma once

#include "AgentTypes.hpp"

#include <QJsonObject>
#include <QString>
#include <QStringList>

namespace AgentContextCompactor {

/// 触发阈值：输入预算（扣掉输出预留）的 85%。
int triggerPercent();
/// 压缩时要保留的最近用户原话总量上限：输入预算的 10%。
int recentUserPercent();

/// 压缩后的会话状态。存进 `AgentSession::summary`。
struct State {
    QString summary;          ///< 交接摘要正文；空 = 还没压缩过
    /// 摘要覆盖到哪一条消息为止（按消息 id）。压缩只把这条之前的原始历史换掉。
    QString coveredThroughId;
    int compactCount = 0;     ///< 压缩过几次（界面提醒与诊断用）
    QString summarizedAt;     ///< 最近一次压缩的时间（ISO-8601）

    bool valid() const { return !summary.isEmpty(); }
    QJsonObject toJson() const;
    static State fromJson(const QJsonObject &object);
};

/// 压缩请求的系统提示（从 `assets/agent/prompts/compaction.md` 读，带缓存）。
QString systemPrompt(QString *problem = nullptr);

/// 拼出压缩请求要发的内容：此前对话的纯文本记录（不含工具原始输出里的路径）。
/// 只保留用户原话、助手结论与工具调用名/结果摘要，长正文按 @p maxChars 截断。
QString transcript(const QList<Agent::Message> &history, int maxChars);

/// 从压缩请求的回复里取摘要正文。
QString summaryFromReply(const QString &replyText);

/// 压缩后实际发给模型的消息：摘要 + 最近用户原话拼在当前用户消息前，再接最近一组工具调用。
///
/// 不变式（评审要求）：只有开头一条 system 消息由调用方另给；这里不产生 system 消息；
/// 不出现连续两条 user 消息；没有不配对的工具结果。
QList<Agent::Message> compactedHistory(const QList<Agent::Message> &history, const State &state,
                                       int budgetTokens, QString *problem = nullptr);

/// 估算当前请求的输入占用（系统提示 + 工具 + 历史），与 `AgentContextBuilder` 同一套估算。
int estimateInputTokens(const QList<Agent::Message> &history, const QString &systemPrompt,
                        const QJsonArray &tools);

/// 是否需要压缩：输入占用 ≥ 预算的 85%，且还有可压缩的历史。
bool shouldCompact(int usedTokens, int budgetTokens, const QList<Agent::Message> &history,
                   const State &state);

}  // namespace AgentContextCompactor
