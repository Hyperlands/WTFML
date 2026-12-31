/**
 * @file HudScale.hpp
 * @brief HUD 画多大：按所在屏幕算的系数、玩家给游戏里定的百分比、尺寸与字号的换算、屏幕范围。
 *
 * 桌面上的 HUD 用屏幕系数；游戏里（小方、卡片、对话框）用「游戏所在屏幕的系数 × 玩家定的百分比」。
 * 百分比由设置页的滑条和游戏里的 Ctrl + 滚轮改，两处都改 `setGamePercent()`，变了发
 * `Watch::gamePercentChanged`；读盘存盘归主窗口。坐标全是 Qt 逻辑像素。
 */

#pragma once

#include "Theme.hpp"

#include <QFont>
#include <QList>
#include <QObject>
#include <QRect>
#include <QString>

#include <initializer_list>

class QWheelEvent;
class QWidget;

namespace HudScale {

constexpr int kMinTextPx = 12;

/// 屏幕（整块，不减任务栏）的系数：2560×1440 是 1，4K 是 1.5，最小 0.85。横竖屏一样算。
qreal forScreen(const QSize &screen);

struct Screen {
    QRect geometry, available;
};
/// @p box 所在的屏幕：占得最多的那一块，一块都没沾上就取最近的。
Screen screenOf(const QRect &box);
/// @p box 那块屏幕能摆东西的范围：可用区；游戏 @p game 铺满整块屏幕时连任务栏那一条。
QRect roomFor(const QRect &box, const QRect &game);
/// 把 @p box 整块挪进 @p room，大小不变；放不下时靠左上。
QRect keepInside(const QRect &box, const QRect &room);
/// 测试和离屏样张用这几块屏幕，空 = 真屏幕。
void setScreensForTest(const QList<Screen> &screens);

/// 玩家给游戏里定的百分比（`GameHudPercent`）。
int gamePercent();
void setGamePercent(int percent);
/// 按着 Ctrl 滚轮：一格改一档，返回真（事件已经用掉）。没按 Ctrl 返回假。
bool zoomGame(QWheelEvent *event);
/// 鼠标现在看不看得见。玩家按 Esc 回到游戏时，游戏把鼠标收走，我们的窗口不一定收得到「离开」，要问系统。
bool mouseVisible();

class Watch : public QObject {
    Q_OBJECT
signals:
    void gamePercentChanged(int percent);
    /// 屏幕插拔、改分辨率或缩放。
    void screensChanged();
};
Watch *watch();

inline int px(qreal value, qreal scale) { return qRound(value * scale); }
/// 这一档字按系数换算，不小于 `kMinTextPx`。
QFont font(QFont font, Theme::TextRole role, qreal scale);
/// 正文字号的控件逐个设：它们挂着样式表，不跟父控件的字体走。
void setBodyFont(std::initializer_list<QWidget *> widgets, qreal scale);
/// 按系数缩放按钮的样式表，挂在浮层上，盖过应用样式表里那几条；系数是 1 时是空串。
QString buttons(qreal scale);

}  // namespace HudScale
