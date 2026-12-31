/**
 * @file AgentGameAsk.hpp
 * @brief 游戏内提问（#204）：把模组报来的现场写成给模型看的固定英文。
 *
 * 只进用户消息的 `modelContext`（不进气泡、不进系统提示），写法照
 * `AgentController::lockedInstanceSummary()` 与 `AgentRepairState::attachResumeNotice()`：
 * 固定英文、不走翻译 —— 模型看的是同一份文字，界面语言换了它也不变。
 */

#pragma once

#include <QJsonObject>
#include <QString>

class AgentGameAsk {
public:
    /// 游戏里问一句时带上的现场：版本、加载器、维度、手持物品、是否多人，以及玩家正在看卡片的哪一步
    /// （`viewingStep: {number, title}`，由界面加进来，追问「这步没懂」时模型才知道是哪一步）。
    /// 只写有的字段（没有的整条不写）；一个字段都没有就回空串。没有这项现场就回空串。
    static QString contextLine(const QJsonObject &context);
};
