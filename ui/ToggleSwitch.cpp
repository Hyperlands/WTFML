#include "ToggleSwitch.hpp"

#include <QEasingCurve>
#include <QEvent>
#include <QPainter>
#include <QVariantAnimation>

#include "Animations.hpp"
#include "MainWindowUI.hpp"
#include "Theme.hpp"

// ============================================================================
// SwitchMotion
// ============================================================================

SwitchMotion::SwitchMotion(bool on, std::function<void()> repaint, QObject *parent)
    : QObject(parent), m_repaint(std::move(repaint)), m_position(on ? 1.0 : 0.0), m_on(on) {
    m_slide = new QVariantAnimation(this);
    m_slide->setDuration(slideMs());
    // 起步稍缓、收尾长：圆点有一点重量，又不拖。
    QEasingCurve curve(QEasingCurve::BezierSpline);
    curve.addCubicBezierSegment(QPointF(0.30, 0.0), QPointF(0.20, 1.0), QPointF(1.0, 1.0));
    m_slide->setEasingCurve(curve);
    connect(m_slide, &QVariantAnimation::valueChanged, this, [this](const QVariant &v) {
        m_position = v.toReal();
        m_repaint();
    });
    m_squeeze = new QVariantAnimation(this);
    m_squeeze->setDuration(120);
    m_squeeze->setEasingCurve(QEasingCurve::OutCubic);
    connect(m_squeeze, &QVariantAnimation::valueChanged, this, [this](const QVariant &v) {
        m_press = v.toReal();
        m_repaint();
    });
}

bool SwitchMotion::sliding() const {
    return m_slide->state() == QAbstractAnimation::Running;
}

void SwitchMotion::slideTo(bool on) {
    if (!Anim::enabled()) {
        snapTo(on);
        return;
    }
    m_on = on;
    m_slide->stop();
    m_slide->setStartValue(m_position);
    m_slide->setEndValue(on ? 1.0 : 0.0);
    m_slide->start();
}

void SwitchMotion::snapTo(bool on) {
    m_slide->stop();
    m_on = on;
    m_position = on ? 1.0 : 0.0;
    m_repaint();
}

void SwitchMotion::setDown(bool down) {
    if (down == m_down) return;
    m_down = down;
    m_squeeze->stop();
    if (!Anim::enabled()) {
        m_press = down ? 1.0 : 0.0;
        m_repaint();
        return;
    }
    m_squeeze->setStartValue(m_press);
    m_squeeze->setEndValue(down ? 1.0 : 0.0);
    m_squeeze->start();
}

// ============================================================================
// 开关的脸
// ============================================================================

namespace {
class SwitchFace final : public QObject {
public:
    explicit SwitchFace(QAbstractButton *button)
        : QObject(button), m_button(button), m_motion(new SwitchMotion(button->isChecked(), [button] { button->update(); }, this)) {
        button->installEventFilter(this);
        // 同一次点击里 `toggled` 先于 `clicked`，两者之间没有绘制，所以从 `clicked` 起步看不到跳变。
        connect(button, &QAbstractButton::clicked, this, [this] {
            if (m_button->isChecked() == m_motion->on()) return;
            if (m_button->isVisible()) m_motion->slideTo(m_button->isChecked());
            else m_motion->snapTo(m_button->isChecked());
        });
    }

protected:
    bool eventFilter(QObject *, QEvent *event) override {
        if (event->type() == QEvent::Enter || event->type() == QEvent::Leave) m_button->update();
        if (event->type() != QEvent::Paint) return false;
        // 状态以控件为准，绘制时对一次账：程序摆的值（常挡着信号，收不到 toggled）直接到位；
        // 滑到一半被改回去（没改成、确认框点了取消）就从当前位置折返。
        if (m_button->isChecked() != m_motion->on()) {
            if (m_motion->sliding()) m_motion->slideTo(m_button->isChecked());
            else m_motion->snapTo(m_button->isChecked());
        }
        m_motion->setDown(m_button->isDown());
        QPainter painter(m_button);
        const QRect box = m_button->rect();
        ToggleSwitch::paintSwitch(&painter, box, m_motion->position(), m_motion->press(), m_button->underMouse(),
                                  m_button->isEnabled());
        // 键盘焦点环：只在键盘到达时画（`wtfmlKeyboardFocus` 由 Theme 的焦点过滤器按「最后一次输入是键盘」挂，
        // 不看 QFocusEvent::reason()）。
        if (m_button->hasFocus() && m_button->property("wtfmlKeyboardFocus").toBool()) {
            const qreal inset = Theme::focusRingInset();
            const QRectF track = QRectF(box).adjusted(inset, inset, -inset, -inset);
            painter.setRenderHint(QPainter::Antialiasing, true);
            painter.setPen(QPen(Theme::focusRingColor(m_button->palette()), Theme::focusRingWidth()));
            painter.setBrush(Qt::NoBrush);
            painter.drawRoundedRect(track, track.height() / 2.0, track.height() / 2.0);
        }
        return true;
    }

private:
    QAbstractButton *m_button;
    SwitchMotion *m_motion;
};

/// 两色按预乘 alpha 混：关着的轨道是一层很淡的底，直接混 RGB 途中会发脏。
QColor mixed(const QColor &a, const QColor &b, qreal t) {
    const qreal alpha = a.alphaF() * (1 - t) + b.alphaF() * t;
    if (alpha <= 0) return Qt::transparent;
    const auto channel = [&](qreal x, qreal y) {
        return float(qBound(0.0, (x * a.alphaF() * (1 - t) + y * b.alphaF() * t) / alpha, 1.0));
    };
    return QColor::fromRgbF(channel(a.redF(), b.redF()), channel(a.greenF(), b.greenF()), channel(a.blueF(), b.blueF()),
                            float(alpha));
}
}  // namespace

void installSwitchFace(QAbstractButton *button) {
    new SwitchFace(button);
}

// ============================================================================
// ToggleSwitch
// ============================================================================

ToggleSwitch::ToggleSwitch(QWidget *parent) : QAbstractButton(parent) {
    setCheckable(true);
    // 能用 Tab 走到，空格切换（QAbstractButton 自带）。只给 Tab 焦点：鼠标点它不抢输入框的焦点。
    setFocusPolicy(Qt::TabFocus);
    installSwitchFace(this);
}

int ToggleSwitch::switchWidth() {
    return MainWindowUI::toggleSwitchWidth();
}

int ToggleSwitch::switchHeight() {
    return MainWindowUI::toggleSwitchHeight();
}

QSize ToggleSwitch::sizeHint() const {
    return QSize(switchWidth(), switchHeight());
}

void ToggleSwitch::paintSwitch(QPainter *painter, const QRect &box, qreal position, qreal press, bool hovered, bool enabled) {
    // 关 = fill-press 轨道 + ink-2 圆点；开 = 强调色轨道 + on-accent 圆点；悬停只加深轨道；禁用整枚 .45。
    // 圆点 16，四周留 3；途中拉长、到位收圆，按下也拉长一点。
    const Theme::Tokens t = Theme::tokens();
    QColor off = t.fillPress;
    QColor on = t.primary;
    if (hovered && enabled) {
        off.setAlphaF(float(qMin(1.0, off.alphaF() * 1.6)));
        on = t.primaryHover;
    }
    painter->save();
    painter->setRenderHint(QPainter::Antialiasing, true);
    if (!enabled) painter->setOpacity(painter->opacity() * 0.45);
    painter->setPen(Qt::NoPen);
    painter->setBrush(mixed(off, on, position));
    painter->drawRoundedRect(QRectF(box), box.height() / 2.0, box.height() / 2.0);

    const qreal margin = MainWindowUI::toggleSwitchKnobMargin();
    const qreal knob = box.height() - 2 * margin;
    const qreal width = knob + 4 * 5 * position * (1 - position) + 3 * press;
    const qreal left = box.x() + margin + (box.width() - 2 * margin - width) * position;
    // 圆点和轨道明暗相反，换色途中必有一刻同深浅：圆点的换色集中在中段（走得最快的那几帧），免得看着像消失了。
    const qreal k = qBound(0.0, (position - 0.25) * 2, 1.0);
    painter->setBrush(mixed(t.secondary, t.onPrimary, k * k * (3 - 2 * k)));
    painter->drawRoundedRect(QRectF(left, box.y() + margin, width, knob), knob / 2.0, knob / 2.0);
    painter->restore();
}
