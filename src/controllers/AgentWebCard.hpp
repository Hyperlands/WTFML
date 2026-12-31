/**
 * @file AgentWebCard.hpp
 * @brief 一轮里的联网调用（`web.search` / `web.fetch`）合成的那张卡：数目、进行中的那句话、展开后的明细。
 *
 * 只看会话消息，不另存状态：进行中刷新与重开会话走同一份算法，两边的数目必然一致。
 */

#pragma once

#include "agent/AgentTypes.hpp"

#include "AgentViewTypes.hpp"

#include <QList>
#include <QString>

namespace AgentWebCard {

bool isWebTool(const QString &wireName);

/// @p callId 所在那一轮（两条用户消息之间）的联网卡。@p busy：循环还在跑，没有结果的调用算进行中；
/// @p awaiting：正停在审批上。找不到这次调用时返回 id 为空的卡，由调用方按普通工具卡显示。
AgentView::ToolCard build(const QList<Agent::Message> &messages, const QString &callId, bool busy, bool awaiting);

}  // namespace AgentWebCard
