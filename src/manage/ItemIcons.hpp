/**
 * @file ItemIcons.hpp
 * @brief 离线画物品图标：从游戏 jar 与模组 jar 里读模型与贴图，画出物品在物品栏里的样子。
 *
 * 给 #204「游戏内提问」的合成表用，界面那一侧只按 ID 取图。这一层不碰界面、不联网、
 * 不缓存盘上的结果：一次调用把该读的都读完，画不出来的 ID 不进结果（不画占位图）。
 *
 * 三条路各画一种模型：
 * - 父级到 `item/generated` / `builtin/generated` 的平面物品：`layer0`、`layer1`… 依次叠上去。
 * - 带 `elements` 的方块模型（`composite` 会把几条子模型连同各自的 `transformation` 一起
 *   画上）：正交投影，按视图深度**逐像素**比远近，背对观察者的面剔掉。明暗按转完之后的面
 *   法线取（三个系数照真截图标的，见 docs/dev/perf-notes/ITEM_ICONS.md，「明暗系数」一节）。
 * - 箱子（1.20.1 的 `builtin/entity` 与 1.21.4 的 `minecraft:special` 两条路）：盒式 UV 的
 *   元素表写在本文件对应的 .cpp 里，贴图取 `entity/chest/` 下的 `normal`、`trapped`、`ender`。
 *
 * 贴图高大于宽的是动画，只取最上面一帧；旗帜、盾、头颅、1.20.1 的床这些
 * `builtin/entity` / `minecraft:special` 画不出来，直接跳过（`composite` 里有一条画不出来，
 * 整件物品就不画，不画一半）。
 *
 * 已知的画法取舍（对着真素材看得出来，不影响合成表）：`display.gui` 缺省时按
 * `[30,225,0]` 与 `0.625` 变换（方块模型的常规值），面的 `rotation` 按顺时针转贴图，
 * 正对观察者的面落到三个标定方向里最接近的那一档。
 */
#pragma once

#include <QHash>
#include <QImage>
#include <QObject>
#include <QString>
#include <QStringList>

#include <functional>

namespace ItemIcons {

/// 同步、线程安全、不碰界面：按顺序在这些 jar 里找，画出 size×size 的图标。
///
/// @param jarPaths 优先顺序（靠前的先命中）：游戏本体 jar 在前，模组 jar 在后。
/// @param itemIds 物品 ID，`mymod:thing` 或 `stone`（不写命名空间时是 `minecraft`）。
/// @param size 目标边长（像素），超过 512 直接返回空表。
/// @return ID → 图标。画不出来的 ID（模型缺失、贴图缺失、`builtin/entity` 里箱子以外的、
///         没东西画得出来、JSON 坏了、jar 打不开）不在结果里；一个 jar 在一次调用里只打开一次。
QHash<QString, QImage> render(const QStringList &jarPaths, const QStringList &itemIds, int size);

/// 这个实例该找哪些 jar：游戏本体 jar，加上实例 mods 目录里启用的 jar。
///
/// 游戏本体 jar 的位置走 InstanceFiles::jarPath()（含继承自别的版本的情况）；
/// 禁用的模组在盘上是 `X.jar.disabled`，不算启用。顺序：本体 jar 在最前，模组按文件名排。
QStringList jarsFor(const QString &versionId);

/// 后台线程跑 render()，在 @p context 所在线程回调一次；context 先没了就不回调。
///
/// 回调只发一次。线程取全局线程池，和 StartupAcceptance 那条验收截图同一个做法。
void load(const QStringList &jarPaths, const QStringList &itemIds, int size, QObject *context,
          std::function<void(const QHash<QString, QImage> &)> done);

}  // namespace ItemIcons
