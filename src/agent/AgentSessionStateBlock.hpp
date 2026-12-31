/**
 * @file AgentSessionStateBlock.hpp
 * @brief 压缩摘要前缀里那段程序生成的固定状态块（#300）。
 *
 * 摘要正文由模型自由撰写，机器已经知道的东西（锁了哪台实例、事务与工作区、计划跑到第几步、
 * 本会话写过哪些文件、哪些调用已被封口）它写不准也写不全：压缩之后模型会把自己刚装进去的
 * 模组当成"原本就有的重复"。这段状态块由程序生成、在压缩那一刻定稿，不进模型摘要、不被截断，
 * 两次压缩之间也不变（保住前缀缓存）。
 *
 * 固定英文、不走翻译：它只发给模型，不进用户气泡，不跟界面语言走（同 `resumeBriefing`）。
 */

#pragma once

#include "AgentRepairState.hpp"

#include <QList>
#include <QString>
#include <QStringList>

namespace AgentSessionStateBlock {

struct Input {
    QString instanceId;
    QString instanceName;
    /// 本处置的活动事务与它的工作区（现查出来的；没有就都空）。
    QString transactionId;
    QString workspaceId;
    bool planApproved = false;
    int planSteps = 0;
    int planExecuted = 0;
    int planFailed = 0;
    QStringList evidenceIds;
    /// 已封口的调用签名（工具名 + 截断后的参数）。
    QStringList sealedCalls;
    QList<AgentRepairState::WriteRecord> writes;
    QList<AgentRepairState::ResolvedProject> resolvedProjects;
    /// 本会话已经加载过的内置 skill id（#317 E1）：正文由压缩投影原样捡回，这里只写清加载过哪些。
    QStringList loadedSkills;
};

/// 状态块正文。@p input 里什么都没有时也照出（各行写 `none`）：格式固定，前缀才稳定。
/// @param maxTokens > 0 时把各段条数对半砍到估算 token 不超它为止（#502-2）：状态块占满前缀
/// 预算会把交接摘要挤成一个省略号。0 = 不限，按各段默认条数出。
QString render(const Input &input, int maxTokens = 0);

}  // namespace AgentSessionStateBlock
