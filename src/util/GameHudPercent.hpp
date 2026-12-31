/**
 * @file GameHudPercent.hpp
 * @brief 玩家给游戏里的 HUD 定的大小（百分比）：几档、越界怎么归一。设置落盘与界面共用。
 */

#pragma once

#include <algorithm>

namespace GameHudPercent {

constexpr int kDefault = 100;
constexpr int kMin = 80;
constexpr int kMax = 150;
constexpr int kStep = 5;

/// 取最近的一档，越界夹到边上。
constexpr int normalize(int percent) {
    return std::clamp((percent + kStep / 2) / kStep * kStep, kMin, kMax);
}

}  // namespace GameHudPercent
