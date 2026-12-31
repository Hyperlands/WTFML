/**
 * @file ToggleSwitch.hpp
 * @brief 一个**拨动开关**（药丸形轨道 + 一个圆钮）：左边关、右边开。
 * @note 开关说的是"现在是什么状态"（两颗文字按钮说的是"点下去会发生什么"）——
 * 一列下来扫一眼就知道哪几个是关着的，不用逐个读字。
 *
 * 【为什么是画的，不是一个 QCheckBox】
 *
 * QCheckBox 在 Fusion 下就是一个小方框（勾上多一笔），那不是"开关"的形状。自绘之后，
 * 这个控件在仓库里和「底栏左下角那枚运行图标」是同一类东西：**画出来的**，不是某个
 * 现成控件换了一层皮。
 *
 * 【状态归谁】
 *
 * 这个控件**只表示"现在是什么状态"**，一件事都不做：点它只发 `toggled`（QAbstractButton
 * 自带），由接的人去改盘上的名字、改完再回头摆状态。这一点和 `InstanceFilesPage` 那条
 * 「这一层只显示，不碰盘」是同一条规矩 —— 所以**读状态的唯一入口是 `isChecked()`**，
 * 而"开关拨过去之后真生效了吗"要看下一轮刷新。
 *
 * NOTE: 它是 `QAbstractButton`（不是 QWidget + 自己处理鼠标）：悬停、按下、禁用、
 * `click()`、键盘（空格）这些事全由基类管，这里只管画。
 */

#pragma once

#include <QAbstractButton>
#include <QObject>

#include <functional>

class QPainter;
class QVariantAnimation;

/// 一枚开关的动效：圆点位置（0 = 关在左，1 = 开在右）和按下的拉长量（0..1）。
/// 途中再改方向从当前位置折返。控件（`installSwitchFace()`）和文件列表里画出来的开关共用这一份。
class SwitchMotion final : public QObject {
public:
    SwitchMotion(bool on, std::function<void()> repaint, QObject *parent);

    void setRepaint(std::function<void()> repaint) { m_repaint = std::move(repaint); }

    /// 目标状态（圆点可能还在路上）。
    bool on() const { return m_on; }
    qreal position() const { return m_position; }
    qreal press() const { return m_press; }
    bool sliding() const;

    /// 滑到 @p on；动效关着（`Anim::enabled()`）直接到位。
    void slideTo(bool on);
    /// 不播，直接摆到位。
    void snapTo(bool on);
    /// 按下 / 松开：圆点拉长 / 收回。
    void setDown(bool down);
    /// 圆点滑过去要多久（毫秒）。
    static constexpr int slideMs() { return 240; }

private:
    std::function<void()> m_repaint;
    QVariantAnimation *m_slide = nullptr;
    QVariantAnimation *m_squeeze = nullptr;
    qreal m_position = 0.0;
    qreal m_press = 0.0;
    bool m_on = false;
    bool m_down = false;
};

/// 把一颗可勾选的按钮画成开关，并接上动效：`ToggleSwitch` 和 `Theme::markSwitch()` 的 QCheckBox 都走这里。
/// 用户点出来的变化（`clicked`：鼠标、空格、读屏）滑过去；程序 `setChecked()` 摆的值、控件没显示时直接到位。
void installSwitchFace(QAbstractButton *button);

class ToggleSwitch : public QAbstractButton {
    Q_OBJECT

public:
    explicit ToggleSwitch(QWidget *parent = nullptr);

    /// 这个开关要占多大。**唯一出处** —— sizeHint() 和布局都读它，写死两份的话
    /// "画出来的"和"留出来的地方"会各算各的（症状是圆钮被裁掉半个）。
    static int switchWidth();
    static int switchHeight();

    QSize sizeHint() const override;

    /// 在 @p box（整枚开关的矩形）里画一枚开关，全仓只有这一份画法。
    /// @p position 圆点位置（0 关、1 开，途中是中间值，颜色跟着混）；@p press 按下的拉长量（0..1）。
    static void paintSwitch(QPainter *painter, const QRect &box, qreal position, qreal press, bool hovered, bool enabled);

protected:
    /// 画在 `installSwitchFace()` 的绘制过滤器里（和 QCheckBox 开关同一处），这里只为满足基类的纯虚函数。
    void paintEvent(QPaintEvent *) override {}
};
