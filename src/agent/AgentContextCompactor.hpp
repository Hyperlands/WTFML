/**
 * @file AgentContextCompactor.hpp
 * @brief 上下文「摘要压缩」：接近上限时让模型把此前对话写成交接摘要，再用摘要替换早先历史。
 *
 * 为什么不用按轮裁剪：裁剪让请求开头每轮都变，服务端前缀缓存几乎命中不了；当前这一轮
 * 也不能裁 —— 长工具链会在一轮中途报上下文超限。压缩的代价是一次额外请求，换来的是
 * 两次压缩之间请求开头保持不变。
 *
 * 触发（见 docs/features/AGENT.md §7.3）：
 * - 发送前估算的输入达到输入预算的 85%：先压缩再发送；
 * - 一轮之中（两次工具调用之间）同样适用，压缩后继续这一轮；
 * - 端点返回上下文超长错误时压缩后重试一次。
 *
 * 失败兜底：压缩请求失败，或压缩后仍放不下本轮内容时，本轮停止并提示新建会话。
 *
 * 会话文件保留完整原始消息，压缩只影响发给模型的内容；摘要存进 `AgentSession::summary`，
 * 重启后继续使用，不重复压缩。
 */

#pragma once

#include "AgentTypes.hpp"

#include <QJsonObject>
#include <QString>
#include <QStringList>

namespace AgentContextCompactor {

/// 触发阈值：输入预算的 85%。
int triggerPercent();
/// 摘要加最近用户原话的上限：输入预算的 10%。
int recentUserPercent();

/// 压缩后的会话状态，存在 `AgentSession::summary` 里。
struct State {
    QString summary;           ///< 交接摘要正文；空 = 还没压缩过
    QString coveredThroughId;  ///< 摘要覆盖到哪一条消息（含）；之后的原始消息仍照常发送
    int compactCount = 0;      ///< 压缩过几次（界面提醒与会话日志用）
    QString summarizedAt;      ///< 最近一次压缩时间（ISO-8601）
    /// 程序生成的固定状态块（#300）：压缩那一刻定稿，拼在摘要前面，不被截断、不进模型摘要。
    QString stateBlock;
    /// 压缩那一刻定下的前缀预算（token，摘要 + 最近原话 + 状态块共用）。0 = 旧会话没存过，
    /// 按本次输入预算的 10% 现算。定下来就不再跟着在线校准系数变（#502-4）：系数一变前缀就
    /// 重新裁一次，两次压缩之间整段 KV 前缀缓存作废。
    int prefixBudget = 0;

    /// 没有覆盖点的摘要不可用：落盘损坏或旧版本残留时按没压缩过处理。
    bool valid() const { return !summary.isEmpty() && !coveredThroughId.isEmpty(); }
    QJsonObject toJson() const;
    static State fromJson(const QJsonObject &object);
};

/// 压缩请求的系统提示（`assets/agent/prompts/compaction.md`，带缓存）。
QString systemPrompt(QString *problem = nullptr);

/// 压缩请求的输出额度：摘要撞上单次输出上限就是整段截断（#300 第 3 项），给够。

/// 摘要覆盖点是否还在历史里。旧版本裁过历史、或换了会话时可能对不上。
bool coverageFound(const QList<Agent::Message> &history, const State &state);

/// 压缩后仍要原样发送的起点：覆盖点之后的第一条消息。没有摘要时为 0。
qsizetype retainedStart(const QList<Agent::Message> &history, const State &state);

/// 下一次压缩的保留边界：当前轮的用户消息；本轮已有完整工具组时取最近一组的起点。
/// 返回 0 表示没有可压缩的历史。
qsizetype compactionStart(const QList<Agent::Message> &history);

/// 压缩请求要发的那一条 user 消息：上一份摘要（如有）+ `[retainedStart, startIndex)`
/// 的对话文本记录。@param budgetTokens 本次请求可用的输入 token；放不进时返回空并写
/// @p problem。@param stateBlock 本次压缩时刻的程序状态块：原样带在记录最前面，模型照抄不了
/// 机器状态，也不用自己重推。
QList<Agent::Message> requestMessages(const QList<Agent::Message> &history, const State &state,
                                       qsizetype startIndex, int budgetTokens,
                                       QString *problem = nullptr,
                                       const QString &stateBlock = QString());

/// 从压缩请求的回复里取摘要正文（去掉代码块围栏与首尾空白）。
QString summaryFromReply(const QString &replyText);

struct Projection {
    QList<Agent::Message> messages;
    QString problem;  ///< 非空 = 无法按摘要投影（调用方停止本轮）
};

/// 摘要生效后发给模型的内容：从覆盖点之后原样发送；摘要与最近原话拼进窗口第一条消息
/// （窗口从 assistant 开始时另起一条用户消息）。其余历史由摘要代替。
///
/// 不变式：不产生 system 消息；不出现连续两条 user 消息；没有不配对的工具结果。
///
/// #317：被摘要掉的那段历史里附上 / 加载过的 skill 正文（`Attached skill:` 块）原样捡回，
/// 按 id 去重接到窗口第一条用户消息的 `modelContext` 末尾；只由被覆盖的历史决定，两次压缩
/// 之间不变（前缀缓存放得住）。一轮中途补出的那条用户消息继承本轮首条用户消息的 `modelContext`。
Projection project(const QList<Agent::Message> &history, const State &state, int budgetTokens);

/// #317：`history` 里所有带正文的 skill id（用户消息 `modelContext` 与工具结果 `attachedSkills`
/// 里附上的、`skill.load` 回了全文的），按出现顺序。压缩之后它们仍在模型上下文里：窗口里的原样
/// 发送，覆盖点之前的由 `project()` 捡回。执行控制器据此决定 `skill.load` 回短句还是全文。
QStringList skillIdsInContext(const QList<Agent::Message> &history);

}  // namespace AgentContextCompactor
