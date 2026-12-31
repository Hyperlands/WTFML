#include "GameAskOverlay.hpp"

#include "AgentMarkdown.hpp"
#include "Animations.hpp"
#include "Glass.hpp"
#include "HudMascot.hpp"
#include "HudScale.hpp"
#include "HudWindow.hpp"
#include "Theme.hpp"

#include <QAbstractTextDocumentLayout>
#include <QApplication>
#include <QCursor>
#include <QGuiApplication>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPropertyAnimation>
#include <QScreen>
#include <QTextBlock>
#include <QTextDocument>
#include <QTextLayout>
#include <QTimer>
#include <QVariantAnimation>
#include <QWheelEvent>

#include <algorithm>
#include <cmath>

namespace {

// 尺寸都是系数为 1 时的（2560×1440 的屏幕、玩家没调过）。
constexpr qreal kMinPx = HudScale::kMinTextPx;
constexpr qreal kBodyPx = 16.0;
constexpr qreal kBodyLine = 1.22;
constexpr qreal kSummaryPx = 15.0;
constexpr qreal kTitlePx = 20.0;
constexpr qreal kSmallPx = 13.0;       // 页码、来源、工作站、按钮
constexpr qreal kLinePx = 15.0;        // 小方旁那一行
constexpr qreal kTile = 48.0;
constexpr qreal kHalo = 6.0;           // 小方窗口四周的余量，留给跳起和角标
constexpr qreal kCardWidth = 500.0;
constexpr qreal kMinCardWidth = 260.0;  // 收窄到这里还放不下，就换一侧或摆到小方上下
constexpr qreal kMaxWidthShare = 0.45;
constexpr qreal kMaxBottomShare = 0.62;
constexpr qreal kIdleOpacity = 0.90;
constexpr QColor kSummaryInk(228, 223, 255);  // 比主题的强调字浅一档：没有底，亮云前要和正文一样看得清
constexpr qreal kPictureHeight = 300.0;       // 教程图片最高多少；宽占满正文
constexpr qreal kPictureLeast = 0.70;         // 为了不挪动上面的字、不用滚，图最多缩到原定大小的几成
constexpr qreal kPictureRadius = 8.0;
constexpr qreal kZoomShare = 0.70;            // 大图最多占画面的几成
constexpr qreal kZoomWorth = 1.25;            // 放大后至少是小图的几倍才能点
constexpr int kZoomWatchMs = 100;
constexpr QColor kPlate(28, 30, 40);    // 格子和键帽的底：没有边线，纯黑在夜里看不出格子在哪
// 卡片和那一行的底。平时看不见，但不能写 0：分层窗口上全透明的像素鼠标会穿过去，悬停在字缝里抖、按钮要点中笔画。
constexpr qreal kCardBack = 2.0 / 255;
constexpr qreal kCardBackHover = 0.60;  // 鼠标在上面时
constexpr int kHoverMs = 180;
constexpr int kFlipMs = 240;
constexpr int kMorphMs = 420;
constexpr int kChoiceMs = 1200;        // 一格多种可选：每种停多久

const Qt::WindowFlags kPassive = Qt::Tool | Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint |
                                 Qt::WindowDoesNotAcceptFocus | Qt::NoDropShadowWindowHint;

void makePassive(QWidget *window) {
    window->setWindowFlags(kPassive);
    window->setAttribute(Qt::WA_TranslucentBackground, true);
    window->setAttribute(Qt::WA_ShowWithoutActivating, true);
    window->setFocusPolicy(Qt::NoFocus);
}

qreal mix(qreal a, qreal b, qreal t) { return a + (b - a) * t; }
QRectF mix(const QRectF &a, const QRectF &b, qreal t) {
    return {QPointF(mix(a.left(), b.left(), t), mix(a.top(), b.top(), t)),
            QPointF(mix(a.right(), b.right(), t), mix(a.bottom(), b.bottom(), t))};
}
qreal eased(qreal t, QEasingCurve::Type type = QEasingCurve::OutCubic) {
    return QEasingCurve(type).valueForProgress(std::clamp(t, 0.0, 1.0));
}
QColor alpha(QColor color, qreal a) {
    color.setAlphaF(float(a));
    return color;
}

/// 卡片内容底下的黑投影：一层宽的，两层贴着字的（其中一层往下 1）。没有描边，亮云、雪地上全靠它。照 @p ink 的透明度整张生成。
/// 按逻辑像素 @p size 算：放大到 150%、200% 的屏幕上不多花时间。
QImage shadowOf(const QImage &ink, const QSize &size) {
    QImage mask = ink.convertToFormat(QImage::Format_Alpha8);
    mask.reinterpretAsFormat(QImage::Format_Grayscale8);  // 透明度当灰度，交给现成的盒式模糊
    if (mask.size() != size) mask = mask.scaled(size, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
    QImage out(size, QImage::Format_ARGB32_Premultiplied);
    out.fill(Qt::transparent);
    QPainter p(&out);
    const auto layer = [&](int radius, int dy, qreal strength) {
        QImage black(size, QImage::Format_ARGB32_Premultiplied);
        black.fill(Qt::black);
        black.setAlphaChannel(Glass::boxBlur(mask, radius));  // 彩图按 qGray 当透明度，灰的就是原值
        p.setOpacity(strength);
        p.drawImage(0, dy, black);
    };
    layer(3, 0, 0.80);
    layer(1, 0, 0.60);
    layer(1, 1, 0.90);
    p.end();  // 画笔还指着 out：先收笔再交出去
    return out;
}

qreal ratioAt(const QPoint &at) {
    const QScreen *screen = QGuiApplication::screenAt(at);
    return screen != nullptr ? screen->devicePixelRatio() : qGuiApp->devicePixelRatio();
}

/// 缩到 @p pixels 个物理像素、切好圆角的图。透明的地方垫白：网页上的图多是照白底画的。
QImage rounded(const QImage &picture, const QSize &pixels, qreal radius) {
    QImage flat(pixels, QImage::Format_RGB32);
    flat.fill(Qt::white);
    QPainter(&flat).drawImage(flat.rect(), picture.scaled(pixels, Qt::IgnoreAspectRatio, Qt::SmoothTransformation));
    QImage out(pixels, QImage::Format_ARGB32_Premultiplied);
    out.fill(Qt::transparent);
    QPainter p(&out);
    p.setRenderHint(QPainter::Antialiasing, true);
    p.setPen(Qt::NoPen);
    p.setBrush(QBrush(flat));
    p.drawRoundedRect(out.rect(), radius, radius);
    p.end();
    return out;
}

}  // namespace

QStringList GameAskView::itemIds() const {
    QStringList ids;
    const auto add = [&ids](const GameAskItem &item) {
        if (!item.id.isEmpty() && !ids.contains(item.id)) ids.append(item.id);
    };
    for (const GameAskRecipe &recipe : recipes) {
        for (const QList<GameAskItem> &cell : recipe.cells) {
            for (const GameAskItem &item : cell) add(item);
        }
        add(recipe.result);
    }
    return ids;
}

// ---------------------------------------------------------------------------
// 小方
// ---------------------------------------------------------------------------

class GameAskTile final : public QWidget {
public:
    explicit GameAskTile(GameAskOverlay *owner) : m_owner(owner) {
        setObjectName(QStringLiteral("gameAskTile"));
        makePassive(this);
        setCursor(Qt::PointingHandCursor);
        setAttribute(Qt::WA_Hover, true);
        m_think.setObjectName(QStringLiteral("gameAskThink"));
        m_think.setStartValue(0.0);
        m_think.setEndValue(qreal(HudMascot::kCycleMs));
        m_think.setDuration(HudMascot::kCycleMs);
        m_think.setLoopCount(-1);
        m_pulse.setStartValue(0.0);
        m_pulse.setKeyValueAt(0.5, 1.0);
        m_pulse.setEndValue(0.0);
        m_pulse.setDuration(1600);
        m_pulse.setLoopCount(-1);
        for (QVariantAnimation *run : {&m_think, &m_pulse})
            connect(run, &QVariantAnimation::valueChanged, this, [this] { update(); });
        connect(&m_think, &QVariantAnimation::valueChanged, this, [this] { settle(); });
        m_fade.setTargetObject(this);
        m_fade.setPropertyName("windowOpacity");
        m_fade.setDuration(180);
        Theme::follow(this, [this] { update(); });
    }

    void setMood(GameAskView::Mood mood) {
        if (m_mood != mood) {
            m_mood = mood;
            syncMotion();
            update();
        }
        syncOpacity(true);
    }
    void place(const QRect &tile, qreal u) {
        m_unit = u;
        const int halo = qRound(kHalo * u);
        setGeometry(tile.adjusted(-halo, -halo, halo, halo));
    }
    QRect tileRect() const {
        const int halo = qRound(kHalo * m_unit);
        return geometry().adjusted(halo, halo, -halo, -halo);
    }
    void syncOpacity(bool animated) {
        const GameAskView &view = m_owner->m_view;
        const bool busy = m_mood != GameAskView::Mood::Idle || view.card || !view.line.isEmpty();
        const qreal to = busy || underMouse() || m_pressed ? 1.0 : kIdleOpacity;
        if (m_fade.state() == QAbstractAnimation::Running ? m_fade.endValue().toReal() == to
                                                          : qAbs(windowOpacity() - to) < 0.01) return;
        m_fade.stop();
        if (!animated || !isVisible() || !Anim::enabled()) {
            setWindowOpacity(to);
            return;
        }
        m_fade.setStartValue(windowOpacity());
        m_fade.setEndValue(to);
        m_fade.start();
    }

protected:
    void paintEvent(QPaintEvent *) override {
        using Mood = GameAskView::Mood;
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);
        const qreal halo = qRound(kHalo * m_unit);
        const QRectF r = QRectF(rect()).adjusted(halo, halo, -halo, -halo);
        p.fillRect(r, QColor(0, 0, 0, 1));  // 整块方形都点得中：全透明的像素会漏给游戏
        const bool failed = m_mood == Mood::Failed, confirm = m_mood == Mood::Confirm;
        HudMascot::paintInGame(p, r, m_mood == Mood::Thinking || m_settling ? m_think.currentValue().toReal() : 0.0,
                               failed    ? HudMascot::Face::Sad
                               : confirm ? HudMascot::Face::Alert
                                         : HudMascot::Face::Plain);
        if (!failed && !confirm) return;
        // 角标：等确认时一胀一缩
        const Theme::Tokens t = Theme::tokens(QStringLiteral("dark"));
        const qreal dot = std::max(4.0, 5.5 * m_unit) * (confirm ? 1.0 + 0.22 * m_pulse.currentValue().toReal() : 1.0);
        const QRectF body = HudMascot::inGameBody(r, devicePixelRatioF());
        p.setPen(Qt::NoPen);
        p.setBrush(failed ? t.danger : t.warn);
        p.drawEllipse(body.topRight() + QPointF(-1.0, 1.0) * m_unit, dot, dot);
    }
    void showEvent(QShowEvent *event) override {
        QWidget::showEvent(event);
        syncMotion();
    }
    void hideEvent(QHideEvent *event) override {
        QWidget::hideEvent(event);
        syncMotion();
    }
    void enterEvent(QEnterEvent *) override { syncOpacity(true); }
    void leaveEvent(QEvent *) override { syncOpacity(true); }
    void wheelEvent(QWheelEvent *event) override {
        if (!HudScale::zoomGame(event)) event->ignore();
    }
    void mousePressEvent(QMouseEvent *event) override {
        if (event->button() != Qt::LeftButton) return;
        m_pressed = true;
        m_dragged = false;
        m_pressAt = event->globalPosition().toPoint();
        m_grab = m_pressAt - tileRect().center();
    }
    void mouseMoveEvent(QMouseEvent *event) override {
        if (!m_pressed) return;
        const QPoint at = event->globalPosition().toPoint();
        if (!m_dragged && (at - m_pressAt).manhattanLength() < QApplication::startDragDistance()) return;
        m_dragged = true;
        m_owner->setTileCenter(at - m_grab);
    }
    void mouseReleaseEvent(QMouseEvent *event) override {
        if (event->button() != Qt::LeftButton || !m_pressed) return;
        m_pressed = false;
        syncOpacity(true);
        if (m_dragged) emit m_owner->tileMoved(m_owner->tileRatio());
        else emit m_owner->tileClicked();
    }

private:
    /// 动画只在看得见、又用得上的时候跑。想完了先把这一下动作做稳（`settle()`）再停。
    void syncMotion() {
        const auto run = [](QVariantAnimation &animation, bool on) {
            if (on && animation.state() != QAbstractAnimation::Running) animation.start();
            else if (!on) animation.stop();
        };
        const bool live = isVisible() && Anim::enabled();
        const bool thinking = m_mood == GameAskView::Mood::Thinking;
        m_settling = live && !thinking && m_think.state() == QAbstractAnimation::Running;
        // 收尾时这一圈走完就停；不然一直转。
        m_think.setLoopCount(m_settling ? m_think.currentLoop() + 1 : -1);
        run(m_think, live && (thinking || m_settling));
        run(m_pulse, live && m_mood == GameAskView::Mood::Confirm);
        settle();
    }
    /// 收尾：跳着的落地站稳就停；眼睛往上看着的不再等，直接收回来。
    void settle() {
        if (!m_settling) return;
        const int t = m_think.currentLoopTime();
        const int loop = m_think.currentTime() - t;
        if (t >= HudMascot::kLandedMs && t < HudMascot::kGazeUpMs) m_think.stop();
        else if (t >= HudMascot::kGazeUpMs && t < HudMascot::kGazeHeldMs)  // 才抬到一半：从收回途中同样高的那一刻接着走
            m_think.setCurrentTime(loop + HudMascot::kGazeBackMs + HudMascot::kGazeHeldMs - t);
        else if (t > HudMascot::kGazeHeldMs && t < HudMascot::kGazeBackMs && !HudMascot::blinking(t))
            m_think.setCurrentTime(loop + HudMascot::kGazeBackMs);
        if (m_think.state() != QAbstractAnimation::Running) m_settling = false;
    }

    GameAskOverlay *m_owner;
    QVariantAnimation m_think{this};
    QVariantAnimation m_pulse{this};
    QPropertyAnimation m_fade;
    GameAskView::Mood m_mood = GameAskView::Mood::Idle;
    qreal m_unit = 1.0;
    bool m_settling = false;
    bool m_pressed = false;
    bool m_dragged = false;
    QPoint m_pressAt;
    QPoint m_grab;
};

// ---------------------------------------------------------------------------
// 点开的大图
// ---------------------------------------------------------------------------

class GameAskPicture final : public QWidget {
public:
    GameAskPicture() {
        setObjectName(QStringLiteral("gameAskPicture"));
        makePassive(this);
        setWindowFlag(Qt::WindowTransparentForInput);  // 盖在小图上时鼠标也不算离开小图
        m_fade.setTargetObject(this);
        m_fade.setPropertyName("windowOpacity");
        m_fade.setDuration(kHoverMs);
        connect(&m_fade, &QPropertyAnimation::finished, this, [this] {
            if (!m_open) vanish();
        });
    }
    bool isOpen() const { return m_open; }
    void open(const QRect &at, const QImage &shot) {
        m_open = true;
        m_shot = shot;
        setGeometry(at);
        update();
        if (!isVisible()) {
            setWindowOpacity(0.0);
            show();
        }
        fade(1.0);
    }
    void dismiss(bool animated) {
        const bool closing = !std::exchange(m_open, false);
        if (!animated || !Anim::enabled()) vanish();
        else if (!closing) fade(0.0);
    }

protected:
    void paintEvent(QPaintEvent *) override { QPainter(this).drawImage(QPointF(), m_shot); }

private:
    void fade(qreal to) {
        m_fade.stop();
        if (!Anim::enabled()) {
            setWindowOpacity(to);
            return;
        }
        m_fade.setStartValue(windowOpacity());
        m_fade.setEndValue(to);
        m_fade.start();
    }
    void vanish() {
        m_fade.stop();
        hide();
        m_shot = QImage();
    }

    QPropertyAnimation m_fade;
    QImage m_shot;
    bool m_open = false;
};

// ---------------------------------------------------------------------------
// 卡片（和收成的一行）
// ---------------------------------------------------------------------------

class GameAskCard final : public QWidget {
public:
    using Button = GameAskOverlay::Button;

    explicit GameAskCard(GameAskOverlay *owner) : m_owner(owner), m_t(Theme::tokens(QStringLiteral("dark"))) {
        setObjectName(QStringLiteral("gameAskCard"));
        makePassive(this);
        setMouseTracking(true);
        m_flip.setObjectName(QStringLiteral("gameAskFlip"));
        m_flip.setStartValue(0.0);
        m_flip.setEndValue(1.0);
        connect(&m_flip, &QVariantAnimation::valueChanged, this, [this] { update(); });
        m_back.setDuration(kHoverMs);
        connect(&m_back, &QVariantAnimation::valueChanged, this, [this] { update(); });
        connect(&m_flip, &QVariantAnimation::finished, this, [this] {
            m_oldInk = QPixmap();
            if (m_to.isEmpty()) hide();
        });
        m_choices.setInterval(kChoiceMs);
        connect(&m_choices, &QTimer::timeout, this, [this] {
            ++m_choice;
            repaintInk();
        });
        m_watch.setObjectName(QStringLiteral("gameAskPictureWatch"));
        m_watch.setInterval(kZoomWatchMs);
        connect(&m_watch, &QTimer::timeout, this, [this] {
            if (m_owner->m_picture->isOpen() && HudScale::mouseVisible() &&
                hit(Button::Picture).contains(mapFromGlobal(QPointF(QCursor::pos())))) return;
            m_watch.stop();
            m_owner->zoom(false);
        });
    }

    /// 按现在的 view 与画面重排。@p animated 为假（刚出现在游戏上、窗口挪动）直接到位。
    void refresh(bool animated) {
        const GameAskView &view = m_owner->m_view;
        const bool wanted = m_owner->m_shown && (view.card || !view.line.isEmpty());
        const QString key = !wanted     ? QString()
                            : view.card ? QStringLiteral("card/%1/%2/%3").arg(view.answer).arg(view.page).arg(view.title)
                                        : QStringLiteral("line/") + view.line;
        const bool turned = key != m_key;
        if (turned) {
            m_scroll = 0;
            m_choice = 0;
            m_owner->zoom(false);
        }
        const std::pair<int, int> place(view.answer, view.page);
        const int direction = view.card && m_place > place ? -1 : 1;
        if (view.card) m_place = place;
        m_key = key;

        const QRectF shownNow = isVisible() && !m_to.isEmpty() ? face() : QRectF();
        const QPointF inkNow = inkAt();
        if (!wanted) {
            m_choices.stop();
            m_hits.clear();
            if (!isVisible()) return;
            m_oldInk = m_ink;
            m_oldAt = inkNow;
            m_ink = QPixmap();
            m_from = shownNow;
            m_to = QRectF();
            run(animated, 160);
            if (!animated) hide();
            return;
        }

        const QRect stage = lane();
        if (stage != geometry()) {
            setGeometry(stage);
            animated = animated && shownNow.isEmpty();  // 换了位置：不从旧坐标变过来
        }
        const QSizeF size = compose();
        const qreal x = m_right ? 0 : stage.width() - size.width();
        const qreal anchor = m_owner->tileRect().top() - stage.top();
        const qreal y = std::clamp(anchor, 0.0, std::max(0.0, stage.height() - size.height()));
        const QRectF to(QPointF(x, y), size);
        const QPixmap previous = m_ink;
        paintInk();
        if (shownNow.isEmpty()) {  // 从小方那一侧长出来
            const qreal shift = m_right ? -10 * unit() : 10 * unit();
            m_from = to.translated(shift, 0);
            m_oldInk = QPixmap();
            m_appearing = true;
        } else {
            m_from = shownNow;
            // 同一步里内容变多（合成表到了、写完了）原地淡过去；一个字一个字写的时候不淡，免得字跟着闪。
            m_oldInk = turned || (to != m_to && !view.writing) ? previous : QPixmap();
            m_oldAt = inkNow;
            m_appearing = false;
        }
        const bool moved = to != m_to;
        m_to = to;
        m_shift = turned && !m_appearing ? direction * 14 * unit() : 0;
        // 同一步里下面多了东西、整张得往上让：字跟着滑过去，不在两处各画一遍。
        m_slide = m_appearing ? m_from.topLeft() - to.topLeft() : turned ? QPointF(m_shift, 0) : inkNow - to.topLeft();
        if (!rotates()) m_choices.stop();
        else if (!m_choices.isActive()) m_choices.start();
        if (!isVisible()) show();
        if (turned || moved || m_appearing) run(animated, kFlipMs);
        else update();
        if (m_hot == Button::Picture && hit(Button::Picture).isEmpty()) setHot(Button::None);  // 图没了，手形收回
    }

    /// 滚到离 @p delta 最近的一行开头，至少挪一行；已经到头回 false。
    bool scrollBy(qreal delta) {
        const auto after = std::upper_bound(m_stops.cbegin(), m_stops.cend(), m_scroll);
        if (delta > 0) {
            if (after == m_stops.cend()) return false;
            const auto past = std::upper_bound(after, m_stops.cend(), m_scroll + delta);
            m_scroll = past == after ? *after : *std::prev(past);
        } else {
            if (std::prev(after) == m_stops.cbegin()) return false;
            m_scroll = *std::lower_bound(m_stops.cbegin(), std::prev(after, 2), m_scroll + delta);
        }
        m_owner->zoom(false);
        repaintInk();
        return true;
    }
    /// 翻一屏：留三行和上一屏接得上。
    bool scrollPage(int direction) { return scrollBy(direction * std::max(1.0, m_viewHeight - 3 * bodyLine())); }
    const QHash<QString, QImage> &icons() const { return m_icons; }
    QRectF target() const { return m_to; }
    QRectF hit(Button button) const {
        for (const Hit &h : m_hits) {
            if (h.button == button) return h.box.translated(m_to.topLeft());
        }
        return {};
    }
    void setIcons(const QHash<QString, QImage> &icons) {
        m_icons = icons;
        if (isVisible() && !m_to.isEmpty()) refresh(true);
    }

protected:
    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        p.setRenderHints(QPainter::Antialiasing | QPainter::SmoothPixmapTransform, true);
        const qreal t = progress();
        const bool leaving = m_to.isEmpty();
        const QRectF r = leaving ? m_from : face();
        const qreal shown = leaving ? 1.0 - t : m_appearing ? t : 1.0;
        const qreal radius = std::min(14 * unit(), r.height() / 2);
        QPainterPath shape;
        shape.addRoundedRect(r.adjusted(0.5, 0.5, -0.5, -0.5), radius, radius);
        p.setOpacity(shown);
        p.fillPath(shape, alpha(QColor(12, 14, 18), backing()));
        // 平时没有底，看不见边：字不跟着面一起裁，只淡入淡出、挪一小段。
        const bool still = m_shift == 0;  // 原地淡过去：一边退多少另一边就进多少，没变的字看不出动
        if (!m_oldInk.isNull()) {
            p.setOpacity(leaving ? shown : std::clamp(still ? 1.0 - t : 1.0 - 2.4 * t, 0.0, 1.0));
            p.drawPixmap(still && !leaving ? inkAt() : m_oldAt - QPointF(m_shift * t, 0), m_oldInk);
        }
        if (!m_ink.isNull()) {
            p.setOpacity(m_oldInk.isNull() ? shown : std::clamp(still ? t : (t - 0.25) / 0.6, 0.0, 1.0));
            p.drawPixmap(inkAt(), m_ink);
        }
    }
    void mouseMoveEvent(QMouseEvent *event) override { setHot(buttonAt(event->position())); }
    void enterEvent(QEnterEvent *) override { setOver(true); }
    void leaveEvent(QEvent *) override {
        setOver(false);
        setHot(Button::None);
    }
    void hideEvent(QHideEvent *event) override {  // 藏起来时收不到离开：下次出现从平时那一档起
        QWidget::hideEvent(event);
        m_back.stop();
        m_over = false;
    }
    void mousePressEvent(QMouseEvent *event) override {
        m_down = event->button() == Qt::LeftButton ? buttonAt(event->position()) : Button::None;
    }
    void mouseReleaseEvent(QMouseEvent *event) override {
        const Button down = std::exchange(m_down, Button::None);
        if (down == Button::None || down != buttonAt(event->position())) return;
        if (down != Button::Picture) {
            emit m_owner->buttonClicked(down);
            return;
        }
        m_owner->zoom(!m_owner->m_picture->isOpen());
        m_watch.start();
    }
    void wheelEvent(QWheelEvent *event) override {
        if (HudScale::zoomGame(event)) return;
        scrollBy(-event->angleDelta().y() / 120.0 * 2 * bodyLine());
        event->accept();
    }

private:
    struct Hit {
        Button button;
        QRectF box;
    };

    qreal unit() const { return m_owner->scale(); }
    qreal bodyLine() const { return QFontMetricsF(font(kBodyPx)).height() * kBodyLine; }
    qreal progress() const {
        return m_flip.state() == QAbstractAnimation::Stopped ? 1.0 : eased(m_flip.currentValue().toReal());
    }
    QRectF face() const { return m_to.isEmpty() ? m_from : mix(m_from, m_to, progress()); }
    /// 字现在画在哪：一开始就在落点上，只差那一小段位移。
    QPointF inkAt() const {
        return m_to.topLeft() + m_slide * (1 - progress());
    }
    qreal backing() const {
        if (m_back.state() == QAbstractAnimation::Running) return m_back.currentValue().toReal();
        return m_over ? kCardBackHover : kCardBack;
    }
    void setOver(bool over) {
        const qreal from = backing();
        m_over = over;
        m_back.stop();
        if (Anim::enabled()) {
            m_back.setStartValue(from);
            m_back.setEndValue(over ? kCardBackHover : kCardBack);
            m_back.start();
        }
        update();
    }
    /// 格子、悬停高亮这类底片画在投影下面那一层（`m_under`），自己不投影。变换和裁剪照 @p p。
    void plate(const QPainter &p, const QRectF &box, qreal radius, const QColor &fill) {
        beginUnder(p);
        m_under->setPen(Qt::NoPen);
        m_under->setBrush(fill);
        m_under->drawRoundedRect(box, radius, radius);
        m_under->restore();
    }
    void beginUnder(const QPainter &p) {
        m_under->save();
        m_under->setTransform(p.transform());
        if (p.hasClipping()) m_under->setClipRect(p.clipBoundingRect());
    }
    /// 教程图片也在那一层。缩一次存着，换图、换大小才重缩。
    void picture(const QPainter &p, const QRectF &box) {
        const QImage &from = m_owner->m_view.picture;
        const QSize pixels = (box.size() * m_dpr).toSize();
        if (m_fittedFrom != from.cacheKey() || m_fitted.size() != pixels) {
            m_fittedFrom = from.cacheKey();
            m_fitted = rounded(from, pixels, kPictureRadius * unit() * m_dpr);
            m_fitted.setDevicePixelRatio(m_dpr);
        }
        beginUnder(p);
        const QTransform device = m_under->deviceTransform();
        m_under->drawImage(device.inverted().map(QPointF(device.map(box.topLeft()).toPoint())), m_fitted);
        m_under->restore();
        const QRectF seen = box & p.clipBoundingRect();
        if (!seen.isEmpty() && m_owner->zoomSize().width() >= kZoomWorth * box.width())
            m_hits.append({Button::Picture, p.transform().mapRect(seen)});
    }
    void run(bool animated, int ms) {
        m_flip.stop();
        if (animated && Anim::enabled()) {
            m_flip.setDuration(ms);
            m_flip.start();
        } else {
            m_oldInk = QPixmap();
            m_appearing = false;
        }
        update();
    }
    Button buttonAt(const QPointF &at) const {
        for (const Hit &h : m_hits) {
            if (h.box.translated(m_to.topLeft()).contains(at)) return h.button;
        }
        return Button::None;
    }
    void setHot(Button button) {
        if (m_hot == button) return;
        if (m_hot == Button::Picture) m_owner->zoom(false);
        m_hot = button;
        setCursor(button == Button::None ? Qt::ArrowCursor : Qt::PointingHandCursor);
        repaintInk();
    }
    void repaintInk() {
        if (m_to.isEmpty()) return;
        paintInk();
        update();
    }

    /// 卡片可以占的那一条：小方朝画面中间的一侧优先，放不下（会盖住正中）换另一侧，两侧都放不下就收窄；
    /// 收到头还不行就贴同侧窗口边、摆在小方上方或下方。底边不过画面的 62%。
    /// 小方放在游戏画面外面时按它所在的屏幕排，正中和 62% 两条不管。
    QRect lane() {
        const qreal u = unit();
        const QRect game = m_owner->m_bounds;
        const QRect tile = m_owner->tileRect();
        const QRect screen = HudScale::roomFor(tile, game);
        const bool inside = game.contains(tile);
        const QRect area = inside ? game & screen : screen;
        const int margin = qRound(20 * u);
        const int gap = qRound(8 * u);
        const int wish = qRound(std::min(kCardWidth * u, area.width() * kMaxWidthShare));
        const int least = std::min(wish, qRound(kMinCardWidth * u));
        int top = area.top() + qRound(12 * u);
        int bottom = area.bottom() - qRound(12 * u);
        if (inside) bottom = std::min(bottom, game.top() + qRound(game.height() * kMaxBottomShare));
        const int middle = inside ? game.center().x() : area.center().x();
        const bool preferRight = tile.center().x() <= middle;
        // 那一侧最多多宽。小方在画面里时，朝中间的那一侧到正中为止。
        const auto space = [&](bool right) {
            const int limit = right ? (inside && preferRight ? middle : area.right()) - margin - tile.right() - gap
                                    : tile.left() - gap - (inside && !preferRight ? middle : area.left()) - margin;
            return std::min(limit, wish);
        };
        const int near = space(preferRight), far = space(!preferRight);
        if (std::max(near, far) >= least) {
            m_right = near >= wish || near >= far ? preferRight : !preferRight;
            const int width = m_right == preferRight ? near : far;
            return QRect(m_right ? tile.right() + 1 + gap : tile.left() - gap - width, top, width, std::max(1, bottom - top));
        }
        m_right = preferRight;
        if (tile.top() - top > bottom - tile.bottom()) bottom = std::min(bottom, tile.top() - gap);
        else top = tile.bottom() + gap;
        return QRect(preferRight ? area.left() + margin : area.right() - margin - wish, top, wish, std::max(1, bottom - top));
    }

    QFont font(qreal px, bool bold = false, qreal least = kMinPx) const {
        QFont f = QApplication::font();
        f.setPixelSize(qRound(std::max(least, px * unit())));
        if (bold) f.setWeight(QFont::DemiBold);
        return f;
    }

    /// 折行文字，最多 @p lines 行（0 = 不限），超出省略。@p p 为空只量高。
    static qreal text(QPainter *p, const QString &content, const QFont &f, const QColor &color, const QPointF &at,
                      qreal width, int lines = 0, qreal spacing = 1.35, qreal *widest = nullptr) {
        QTextLayout layout(content, f);
        QTextOption option;
        option.setWrapMode(QTextOption::WrapAtWordBoundaryOrAnywhere);
        layout.setTextOption(option);
        const QFontMetricsF fm(f);
        const qreal step = fm.height() * spacing;
        qreal y = 0;
        layout.beginLayout();
        for (int n = 1;; ++n) {
            QTextLine line = layout.createLine();
            if (!line.isValid()) break;
            line.setLineWidth(width);
            const QPointF baseline = at + QPointF(0, y + (step - fm.height()) / 2 + fm.ascent());
            y += step;
            const bool last = n == lines;
            const QString rest = content.mid(line.textStart());
            const QString shown = last ? fm.elidedText(rest, Qt::ElideRight, width)
                                       : rest.left(line.textLength());
            if (widest != nullptr) *widest = std::max(*widest, fm.horizontalAdvance(shown.trimmed()));
            if (p != nullptr) {
                p->setFont(f);
                p->setPen(color);
                p->drawText(baseline, shown);
            }
            if (last) break;
        }
        layout.endLayout();
        return y;
    }

    /// 收成一行时最多几行：出错原因和等确认那句宁可折行。
    static int lineLimit(GameAskView::Mood mood) {
        return mood == GameAskView::Mood::Failed ? 3 : mood == GameAskView::Mood::Confirm ? 2 : 1;
    }

    bool rotates() const {
        const GameAskView &view = m_owner->m_view;
        return view.card && std::any_of(view.recipes.cbegin(), view.recipes.cend(), [](const GameAskRecipe &r) {
                   return std::any_of(r.cells.cbegin(), r.cells.cend(), [](const auto &cell) { return cell.size() > 1; });
               });
    }

    void paintItem(QPainter &p, const QRectF &box, const GameAskItem &item) {
        const QImage icon = m_icons.value(item.id);
        if (!icon.isNull()) {
            const qreal inset = box.width() * 0.13;
            const int side = std::max(1, qRound((box.width() - 2 * inset) * m_dpr));
            QImage fitted = icon.scaled(side, side, Qt::KeepAspectRatio, Qt::SmoothTransformation);
            fitted.setDevicePixelRatio(m_dpr);
            // 对齐到整像素，一个像素对一个像素地画，不再糊一遍。
            const QTransform device = p.deviceTransform();
            const QPointF corner = device.map(box.center()) - QPointF(side, side) / 2;
            p.drawImage(device.inverted().map(QPointF(corner.toPoint())), fitted);
        } else {
            // 没有图标：写物品名，字号从大往小试，到最小一档还放不下就省略。
            const QRectF room = box.adjusted(3, 2, -3, -2);
            int px = qRound(std::max(kMinPx, 14 * unit()));
            const auto lineCount = [&](const QFont &f) { return int(room.height() / (QFontMetricsF(f).height() * 1.02)); };
            QFont f = font(1);
            for (;; --px) {
                f.setPixelSize(px);
                const qreal h = text(nullptr, item.name, f, {}, {}, room.width(), 0, 1.02);
                if (h <= room.height() || px <= kMinPx) break;
            }
            const int lines = std::max(1, lineCount(f));
            const qreal h = text(nullptr, item.name, f, {}, {}, room.width(), lines, 1.02);
            qreal widest = 0;
            text(nullptr, item.name, f, {}, {}, room.width(), lines, 1.02, &widest);
            text(&p, item.name, f, m_t.text,
                 QPointF(room.center().x() - widest / 2, room.center().y() - h / 2), room.width(), lines, 1.02);
        }
        if (item.count > 1) {
            const QFont f = font(14, true);
            const QString n = QString::number(item.count);
            const QFontMetricsF fm(f);
            const QPointF at(box.right() - fm.horizontalAdvance(n) - 2, box.bottom() - fm.descent());
            // 数字压在图标上，整张内容的投影垫不到它下面：照游戏里的样子自己带一个。
            p.setFont(f);
            p.setPen(QColor(0, 0, 0, 200));
            p.drawText(at + QPointF(1, 1), n);
            p.setPen(Qt::white);
            p.drawText(at, n);
        }
    }

    qreal recipe(QPainter *p, const GameAskRecipe &r, const QPointF &at, qreal width) {
        const qreal u = unit();
        const int columns = std::max(1, r.columns);
        const int rows = std::max(1, int((r.cells.size() + columns - 1) / columns));
        const bool pictured = std::any_of(r.cells.cbegin(), r.cells.cend(), [this](const QList<GameAskItem> &cell) {
            return !cell.isEmpty() && !m_icons.value(cell.constFirst().id).isNull();
        });
        const qreal gap = 3 * u, arrow = 37 * u;
        const qreal wish = (pictured ? 42 : 54) * u;
        const qreal room = width - arrow - (columns - 1) * gap;
        const qreal slot = std::floor(std::min(wish, room / (columns + 1.2)));
        const qreal out = std::floor(slot * 1.2);
        const QFont small = font(kSmallPx);
        const qreal caption = QFontMetricsF(small).height();
        const qreal gridHeight = rows * slot + (rows - 1) * gap;
        const qreal outHeight = out + 4 * u + caption;
        const qreal inner = std::max(gridHeight, outHeight);
        const qreal top = r.station.isEmpty() ? 0 : caption + 4 * u;
        const qreal height = top + inner;
        if (p == nullptr) return height;

        p->save();
        p->translate(at);
        if (!r.station.isEmpty()) {
            p->setFont(small);
            p->setPen(m_t.text);
            p->drawText(QRectF(0, 0, width, caption), Qt::AlignLeft | Qt::AlignVCenter, r.station);
        }
        const auto well = [&](const QRectF &box) { plate(*p, box, 5 * u, alpha(kPlate, 0.50)); };
        const qreal gridWidth = columns * slot + (columns - 1) * gap;
        const qreal left = std::floor((width - gridWidth - arrow - out) / 2);
        const qreal gridTop = top + std::floor((inner - gridHeight) / 2);
        for (int i = 0; i < r.cells.size(); ++i) {
            const QList<GameAskItem> &cell = r.cells.at(i);
            const QRectF box(left + (i % columns) * (slot + gap), gridTop + (i / columns) * (slot + gap), slot, slot);
            well(box);
            if (!cell.isEmpty()) paintItem(*p, box, cell.at(m_choice % cell.size()));
        }
        const qreal mid = gridTop + gridHeight / 2;
        const qreal ax = left + gridWidth + arrow / 2;
        QPen pen(m_t.text, std::max(1.6, 1.9 * u), Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
        p->setPen(pen);
        p->drawLine(QPointF(ax - 9 * u, mid), QPointF(ax + 9 * u, mid));
        p->drawPolyline(QPolygonF{QPointF(ax + 3 * u, mid - 6 * u), QPointF(ax + 9 * u, mid),
                                  QPointF(ax + 3 * u, mid + 6 * u)});
        const QRectF result(left + gridWidth + arrow, mid - out / 2, out, out);
        well(result);
        paintItem(*p, result, r.result);
        if (!m_icons.value(r.result.id).isNull()) {
            const QFontMetricsF fm(small);
            // 名字可以比成品那一格宽：左边不碰到材料格，右边不出这块面。
            const qreal w = std::min(out + 1.7 * arrow, 2 * (width - 6 * u - result.center().x()));
            p->setFont(small);
            p->setPen(m_t.text);
            p->drawText(QRectF(result.center().x() - w / 2, result.bottom() + 4 * u, w, caption),
                        Qt::AlignHCenter | Qt::AlignVCenter, fm.elidedText(r.result.name, Qt::ElideRight, w));
        }
        p->restore();
        return height;
    }

    /// 页码与按钮之间那一段：结论、标题、正文、合成表、图片、来源。@p p 为空只量高，并记下每一行在哪（`m_rows`）：
    /// 放不下时按行滚、按行收尾。一张合成表、一张图片各算一行。
    qreal flow(QPainter *p, qreal width) {
        const GameAskView &view = m_owner->m_view;
        const qreal u = unit();
        qreal y = 0;
        if (p == nullptr) m_rows.clear();
        const auto row = [&](qreal top, qreal height) {
            if (p == nullptr && height > 0) m_rows.append({top, top + height});
        };
        const auto lines = [&](const QString &content, const QFont &f, const QColor &color, int limit, qreal spacing) {
            const qreal h = text(p, content, f, color, QPointF(0, y), width, limit, spacing);
            const int count = qRound(h / (QFontMetricsF(f).height() * spacing));
            for (int i = 0; i < count; ++i) row(y + h * i / count, h / count);
            y += h;
        };
        if (!view.summary.isEmpty()) {
            // 结论和来源不限行：放不下时整段能滚。QTextLayout 只认 U+2028 换行。
            const QString summary = QString(view.summary).replace(QLatin1Char('\n'), QChar(QChar::LineSeparator));
            lines(summary, font(kSummaryPx), kSummaryInk, 0, 1.2);
            y += 8 * u;
        }
        if (!view.title.isEmpty()) {
            QFont f = Theme::handFont(font(kTitlePx, false, 15), Theme::HandFont::Kai);
            f.setLetterSpacing(QFont::PercentageSpacing, 103);
            lines(view.title, f, m_t.text, 2, 1.2);
            y += 4 * u;
        }
        if (!view.body.trimmed().isEmpty()) {
            QTextDocument doc;
            doc.setDocumentMargin(0);
            doc.setDefaultFont(font(kBodyPx));
            // 圆点和编号画在正文左边：缩进要放得下两位数的编号。
            doc.setIndentWidth(QFontMetricsF(doc.defaultFont()).horizontalAdvance(QStringLiteral("00. ")));
            doc.setDefaultStyleSheet(QStringLiteral("a{color:%1;text-decoration:none} p{margin:0 0 %2px 0} "
                                                    "ol,ul{margin:0 0 %3px 0;-qt-list-indent:1} li{margin:0 0 %3px 0}")
                                         .arg(m_t.accentInk.name())
                                         .arg(qRound(4 * u))
                                         .arg(qRound(3 * u)));
            doc.setHtml(AgentMarkdown::toHtml(view.body));
            for (QTextBlock block = doc.begin(); block.isValid(); block = block.next()) {
                QTextCursor cursor(block);
                QTextBlockFormat format;
                format.setLineHeight(kBodyLine * 100, QTextBlockFormat::ProportionalHeight);
                cursor.mergeBlockFormat(format);
            }
            doc.setTextWidth(width);
            if (p != nullptr) {
                QAbstractTextDocumentLayout::PaintContext context;
                context.palette.setColor(QPalette::Text, m_t.text);
                p->save();
                p->translate(0, y);
                doc.documentLayout()->draw(p, context);
                p->restore();
            }
            const qreal height = doc.size().height();  // 先让它排完
            for (QTextBlock block = doc.begin(); p == nullptr && block.isValid(); block = block.next()) {
                const qreal top = y + doc.documentLayout()->blockBoundingRect(block).top();
                for (int i = 0; i < block.layout()->lineCount(); ++i) {
                    const QTextLine line = block.layout()->lineAt(i);
                    row(top + line.y(), line.height());
                }
            }
            y += height + 3 * u;
        }
        for (const GameAskRecipe &r : view.recipes) {
            y += 7 * u;
            const qreal h = recipe(p, r, QPointF(0, y), width);
            row(y, h);
            y += h + 3 * u;
        }
        if (!view.picture.isNull()) {
            y += 7 * u;
            row(y, m_pictureSize.height());
            if (p != nullptr) picture(*p, QRectF(QPointF(0, y), m_pictureSize));
            y += m_pictureSize.height() + 3 * u;
            if (!view.pictureSite.isEmpty())
                lines(QCoreApplication::translate("GameAskOverlay", "图片来源：%1").arg(view.pictureSite), font(kSmallPx),
                      m_t.text, 1, 1.25);
            y += 3 * u;
        }
        if (!view.source.isEmpty()) {
            y += 5 * u;
            lines(QCoreApplication::translate("GameAskOverlay", "来源：%1").arg(view.source), font(kSmallPx), m_t.text, 0, 1.25);
        }
        return y;
    }

    /// 量出这一面多大，并记下各段高度。
    QSizeF compose() {
        m_dpr = ratioAt(geometry().center());
        const GameAskView &view = m_owner->m_view;
        const qreal u = unit();
        const qreal width = this->width();
        if (!view.card) {
            const qreal padX = 12 * u, padY = 7 * u;
            qreal widest = 0;
            const qreal h = text(nullptr, view.line, font(kLinePx), {}, {}, width - 2 * padX, lineLimit(view.mood), 1.25,
                                 &widest);
            return {std::ceil(widest + 2 * padX + 1), std::ceil(h + 2 * padY)};
        }
        const qreal inner = width - 2 * kPadX * u;
        const QSizeF picture = QSizeF(view.picture.size()) / m_dpr;  // 一个像素最多画成屏幕上的一个像素
        m_pictureSize = picture * std::min({1.0, inner / std::max(1.0, picture.width()),
                                            kPictureHeight * u / std::max(1.0, picture.height())});
        m_flowHeight = flow(nullptr, inner);
        const qreal small = QFontMetricsF(font(kSmallPx)).height();
        m_headHeight = small + 6 * u;
        m_noteHeight = view.note.isEmpty() ? 0 : text(nullptr, view.note, font(kSmallPx), {}, {}, inner, 2, 1.25) + 7 * u;
        m_footHeight = small + 13 * u;
        const qreal chrome = 12 * u + m_headHeight + m_noteHeight + m_footHeight + 8 * u;
        if (!view.picture.isNull()) fitPicture(chrome, inner);
        m_viewHeight = std::min(m_flowHeight, std::max(40.0, height() - chrome));
        placeRows();
        return {width, std::ceil(chrome + m_viewHeight)};
    }

    /// 图比文字晚到，到了以后上面的字不该挪：先看缩小一点能不能就在原处放下，再看往上让、不滚能不能放下；都不行就照原大小滚。
    void fitPicture(qreal chrome, qreal inner) {
        const qreal full = m_pictureSize.height();
        const qreal anchor = std::max(0, m_owner->tileRect().top() - y());
        for (const qreal room : {height() - anchor, qreal(height())}) {
            const qreal fits = std::floor(full - (chrome + m_flowHeight - room) - 0.01);
            if (fits < kPictureLeast * full) continue;
            if (fits < full) {
                m_pictureSize *= fits / full;
                m_flowHeight = flow(nullptr, inner);
            }
            return;
        }
    }

    /// 停得下来的位置（每一行的开头，直到剩下的放得下）、现在停在哪一个、画到哪一行为止。
    void placeRows() {
        m_stops = {0.0};
        for (const auto &[top, bottom] : std::as_const(m_rows)) {
            // 比整个可见区还高的一行（很矮的窗口里的合成表、图片）分几段滚。
            for (qreal y = top; m_flowHeight - m_stops.constLast() > m_viewHeight; y += 0.8 * m_viewHeight) {
                if (y > m_stops.constLast()) m_stops.append(y);
                if (bottom - y <= m_viewHeight) break;
            }
        }
        m_scroll = *std::prev(std::upper_bound(m_stops.cbegin(), m_stops.cend(), m_scroll));
        m_below = m_scroll < m_stops.constLast();
        m_shownHeight = m_viewHeight;
        if (!m_below) return;
        qreal end = 0;
        for (const auto &[top, bottom] : std::as_const(m_rows)) {
            const qreal edge = m_scroll + m_viewHeight;
            if (bottom <= edge) end = bottom;
            else if (top < edge && bottom - top > m_viewHeight) end = edge;  // 怎么停都放不下整行：露多少画多少，才看得全
        }
        if (end > m_scroll) m_shownHeight = end - m_scroll;
    }

    /// 从下到上：底片（格子、键帽、高亮）、内容的投影、内容。投影只在内容变了才重算（合成表换材料、写字中）。
    void paintInk() {
        const QSizeF size = compose();
        const auto blank = [&] {
            QImage image((size * m_dpr).toSize(), QImage::Format_ARGB32_Premultiplied);
            image.setDevicePixelRatio(m_dpr);
            image.fill(Qt::transparent);
            return image;
        };
        QImage sheet = blank(), ink = blank();
        QPainter under(&sheet);
        under.setRenderHints(QPainter::Antialiasing | QPainter::SmoothPixmapTransform, true);
        m_under = &under;
        {
            QPainter p(&ink);
            p.setRenderHints(QPainter::Antialiasing | QPainter::SmoothPixmapTransform, true);
            m_hits.clear();
            drawContent(p, size);
        }
        m_under = nullptr;
        if (ink != m_shaded) {
            m_shaded = ink;
            m_shade = shadowOf(ink, size.toSize());
        }
        under.drawImage(0, 0, m_shade);
        under.drawImage(0, 0, ink);
        under.end();
        m_ink = QPixmap::fromImage(sheet);
    }

    void drawContent(QPainter &p, const QSizeF &size) {
        const GameAskView &view = m_owner->m_view;
        const qreal u = unit();
        if (!view.card) {
            if (m_hot == Button::Line) plate(p, QRectF(QPointF(), size), 0, alpha(Qt::white, 0.06));
            text(&p, view.line, font(kLinePx), m_t.text, QPointF(12 * u, 7 * u), size.width() - 24 * u, lineLimit(view.mood),
                 1.25);
            m_hits.append({Button::Line, QRectF(QPointF(), size)});
            return;
        }
        const qreal left = kPadX * u, inner = size.width() - 2 * left;
        qreal y = 12 * u;
        const QFont small = font(kSmallPx);
        const QFontMetricsF fm(small);
        // ---- 页码 ----
        p.setFont(small);
        p.setPen(m_t.text);
        const QString page = view.pages > 0
                                 ? QStringLiteral("%1 / %2").arg(view.page + 1).arg(view.pages)
                                 : QCoreApplication::translate("GameAskOverlay", "第 %1 步").arg(view.page + 1);
        p.drawText(QPointF(left, y + fm.ascent()), page);
        if (view.writing) {
            const QString writing = QCoreApplication::translate("GameAskOverlay", "正在写…");
            p.setPen(m_t.accentInk);
            p.drawText(QPointF(left + inner - fm.horizontalAdvance(writing), y + fm.ascent()), writing);
        }
        y += m_headHeight;
        // ---- 正文 ----
        const QRectF viewBox(left, y, inner, m_viewHeight);
        p.save();
        p.setClipRect(viewBox.adjusted(-1, 0, 1, m_shownHeight - m_viewHeight));  // 只画到整行为止
        p.translate(left, y - m_scroll);
        flow(&p, inner);
        p.restore();
        // 上面、下面还有：靠边那一行往外淡下去。
        const auto fade = [&](qreal edge, qreal inward) {
            QLinearGradient g(0, edge, 0, edge + inward);
            g.setColorAt(0, alpha(Qt::black, 0.35));
            g.setColorAt(1, Qt::black);
            for (QPainter *layer : {&p, m_under}) {
                layer->save();
                layer->setCompositionMode(QPainter::CompositionMode_DestinationIn);
                layer->fillRect(QRectF(0, std::min(edge, edge + inward), size.width(), qAbs(inward)), g);
                layer->restore();
            }
        };
        if (m_scroll > 0) fade(y, bodyLine());
        if (m_below) fade(y + m_shownHeight, -bodyLine());
        if (m_stops.size() > 1) {  // 放不下：右缘一条细滑块，说明下面还有
            const qreal bar = std::max(18.0, m_viewHeight * m_viewHeight / m_flowHeight);
            const qreal at = (m_viewHeight - bar) * m_scroll / m_stops.constLast();
            p.setPen(Qt::NoPen);
            p.setBrush(alpha(Qt::white, 0.6));
            p.drawRoundedRect(QRectF(size.width() - 7 * u, y + at, 3, bar), 1.5, 1.5);
        }
        y += m_viewHeight;
        if (m_noteHeight > 0) {
            text(&p, view.note, small, view.noteWarns ? m_t.text : m_t.accentInk, QPointF(left, y + 7 * u), inner, 2, 1.25);
            y += m_noteHeight;
        }
        // ---- 两颗按钮 ----
        y += 5 * u;
        const auto label = [](GameAskView::Turn turn, const QString &step, const QString &answer) {
            return turn == GameAskView::Turn::Step     ? step
                   : turn == GameAskView::Turn::Answer ? answer
                                                       : QCoreApplication::translate("GameAskOverlay", "收起");
        };
        struct Spec { Button id; QString label, key; bool enabled; };
        // 按下去先滚、到头才翻：还能滚的那一头照实写。
        const bool above = m_scroll > 0, below = m_below;
        const Spec specs[] = {
            {Button::Prev, above ? QCoreApplication::translate("GameAskOverlay", "向上滚动")
                                 : label(view.prevTurn, QCoreApplication::translate("GameAskOverlay", "上一步"),
                                         QCoreApplication::translate("GameAskOverlay", "上一个回答")),
             view.prevKey, true},
            {Button::Next, below ? QCoreApplication::translate("GameAskOverlay", "向下滚动")
                                 : label(view.nextTurn, QCoreApplication::translate("GameAskOverlay", "下一步"),
                                         QCoreApplication::translate("GameAskOverlay", "下一个回答")),
             view.nextKey, below || view.nextEnabled}};
        const qreal capHeight = fm.height() + 3 * u, padX = 6 * u, gap = 6 * u;
        const auto capText = [&](const QString &key) { return fm.elidedText(key, Qt::ElideRight, 54 * u + 12); };
        const auto capWidth = [&](const QString &key) {
            return key.isEmpty() ? 0.0 : std::max(capHeight, fm.horizontalAdvance(capText(key)) + 10 * u);
        };
        for (const Spec &s : specs) {
            const qreal cap = capWidth(s.key);
            const qreal w = 2 * padX + cap + (cap > 0 ? gap : 0) + fm.horizontalAdvance(s.label);
            const qreal x = s.id == Button::Prev ? left - padX : left + inner + padX - w;
            const QRectF box(x, y, w, m_footHeight - 5 * u);
            if (s.enabled) m_hits.append({s.id, box});
            p.setOpacity(s.enabled ? 1.0 : 0.4);
            if (s.enabled && m_hot == s.id) plate(p, box, 6 * u, alpha(Qt::white, 0.10));
            const qreal baseline = box.center().y() + (fm.ascent() - fm.descent()) / 2;
            if (cap > 0) {
                const QRectF key(box.left() + padX, box.center().y() - capHeight / 2, cap, capHeight);
                plate(p, key, 4 * u, alpha(kPlate, s.enabled ? 0.50 : 0.20));  // 底片不吃这支笔的不透明度
                p.setPen(m_t.text);
                p.setFont(small);
                p.drawText(key, Qt::AlignCenter, capText(s.key));
            }
            p.setFont(small);
            p.setPen(s.id == Button::Next ? m_t.accentInk : m_t.text);
            p.drawText(QPointF(box.right() - padX - fm.horizontalAdvance(s.label), baseline), s.label);
            p.setOpacity(1.0);
        }
    }

    GameAskOverlay *m_owner;
    const Theme::Tokens m_t;
    QHash<QString, QImage> m_icons;
    QVariantAnimation m_flip{this};
    QVariantAnimation m_back;  ///< 底的深浅
    bool m_over = false;       ///< 鼠标在卡片上
    QPainter *m_under = nullptr;  ///< 只在 `paintInk()` 里有效
    QImage m_shaded, m_shade;  ///< 上一次算投影用的内容、算出的投影
    QImage m_fitted;           ///< 缩到卡片里那么大的教程图片
    qint64 m_fittedFrom = 0;   ///< 它是从哪张缩来的
    QSizeF m_pictureSize;
    QTimer m_watch{this};      ///< 大图开着时看鼠标还在不在小图上
    QTimer m_choices;
    int m_choice = 0;
    QString m_key;
    std::pair<int, int> m_place;  ///< 上一次摊开的是第几份答案的第几步
    bool m_right = true;      ///< 卡片在小方右边（面贴这一条区域的左缘）
    bool m_appearing = false;
    QRectF m_from, m_to;      ///< 面在窗口里的位置；`m_to` 空 = 正在消失
    qreal m_shift = 0;
    QPointF m_slide;          ///< 动画开头字离落点多远
    QPixmap m_ink, m_oldInk;
    QPointF m_oldAt;          ///< 换下来的那一面停在哪
    qreal m_dpr = 1.0;
    static constexpr qreal kPadX = 17.0;
    QList<std::pair<qreal, qreal>> m_rows;  ///< 每一行的上下边（不算滚动）
    QList<qreal> m_stops{0.0};  ///< 滚动能停的位置，从小到大
    bool m_below = false;       ///< 下面还有
    qreal m_shownHeight = 0;    ///< 可见区里实际画到哪，停在整行上
    qreal m_scroll = 0, m_flowHeight = 0, m_viewHeight = 0, m_headHeight = 0, m_noteHeight = 0, m_footHeight = 0;
    QList<Hit> m_hits;
    Button m_hot = Button::None;
    Button m_down = Button::None;
};

// ---------------------------------------------------------------------------
// 胶囊 ↔ 小方
// ---------------------------------------------------------------------------

namespace {

class Morph final : public QWidget {
public:
    Morph(const QRect &capsule, const QRect &mark, const QRect &tile, const QPixmap &shot, bool toTile,
          std::function<void()> done)
        : m_capsule(capsule), m_markBox(mark), m_tile(tile), m_shot(shot), m_done(std::move(done)) {
        setObjectName(QStringLiteral("gameAskMorph"));
        makePassive(this);
        setAttribute(Qt::WA_TransparentForMouseEvents, true);
        setGeometry(capsule.united(tile).adjusted(-4, -4, 4, 4));
        m_run.setStartValue(toTile ? 0.0 : 1.0);
        m_run.setEndValue(toTile ? 1.0 : 0.0);
        m_run.setDuration(kMorphMs);
        connect(&m_run, &QVariantAnimation::valueChanged, this, [this] { update(); });
        connect(&m_run, &QVariantAnimation::finished, this, [this] { m_done(); });
    }
    void start() {
        show();
        m_run.start();
    }

protected:
    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        const QPoint origin = -geometry().topLeft();
        GameAskOverlay::paintMorph(p, m_capsule.translated(origin), m_markBox.translated(origin), m_tile.translated(origin),
                                   m_shot, m_run.currentValue().toReal());
    }

private:
    QRectF m_capsule, m_markBox, m_tile;
    QPixmap m_shot;
    std::function<void()> m_done;
    QVariantAnimation m_run;
};

}  // namespace

void GameAskOverlay::paintMorph(QPainter &p, const QRectF &capsule, const QRectF &mark, const QRectF &tile,
                                const QPixmap &shot, qreal t) {
    p.setRenderHints(QPainter::Antialiasing | QPainter::SmoothPixmapTransform, true);
    // 先往 W 那一端收拢，再走到小方的位置（重叠一段，不停顿）；路上换成小方的身体，到了再睁眼。
    const qreal shrink = eased(t / 0.62, QEasingCurve::InOutCubic);
    const qreal travel = eased((t - 0.18) / 0.82, QEasingCurve::InOutCubic);
    const QRectF body = HudMascot::inGameBody(tile, p.device()->devicePixelRatioF());
    const QPointF center(mix(mark.center().x(), body.center().x(), travel),
                         mix(mark.center().y(), body.center().y(), travel));
    const QRectF face(QPointF(center.x() - mix(mark.center().x() - capsule.left(), body.width() / 2, shrink),
                              center.y() - mix(capsule.height(), body.height(), shrink) / 2),
                      QPointF(center.x() + mix(capsule.right() - mark.center().x(), body.width() / 2, shrink),
                              center.y() + mix(capsule.height(), body.height(), shrink) / 2));
    const qreal radius = mix(capsule.height() / 2, HudMascot::kRadius * body.width() / HudMascot::bodyRect().width(), shrink);
    const qreal turned = eased((t - 0.28) / 0.34, QEasingCurve::InOutCubic);
    if (turned < 1.0) HudWindow::paintGlass(p, face.adjusted(0.5, 0.5, -0.5, -0.5), radius);
    const qreal content = std::clamp(1.0 - t / 0.34, 0.0, 1.0);
    if (content > 0 && !shot.isNull()) {  // 胶囊里的东西（连同 W）先淡掉
        QPainterPath clip;
        clip.addRoundedRect(face, radius, radius);
        p.save();
        p.setClipPath(clip);
        p.setOpacity(content);
        p.drawPixmap(QPointF(center.x() - (mark.center().x() - capsule.left()), center.y() - capsule.height() / 2), shot);
        p.restore();
    }
    if (turned <= 0.0) return;
    p.setOpacity(turned);
    HudMascot::paintInGameBody(p, face, radius);
    p.setOpacity(1.0);
    if (t > 0.62) HudMascot::paintInGameEyes(p, body.translated(face.center() - body.center()), eased((t - 0.80) / 0.20));
}

// ---------------------------------------------------------------------------

GameAskOverlay::GameAskOverlay(QObject *parent)
    : QObject(parent), m_picture(std::make_unique<GameAskPicture>()), m_tile(std::make_unique<GameAskTile>(this)),
      m_card(std::make_unique<GameAskCard>(this)) {
    connect(HudScale::watch(), &HudScale::Watch::gamePercentChanged, this, [this] {
        const QPoint center = tileRect().center();
        if (rescale() && !m_bounds.isEmpty()) setTileCenter(center);  // 小方中心不动
    });
    connect(HudScale::watch(), &HudScale::Watch::screensChanged, this, [this] {
        rescale();
        relayout();
    });
}

GameAskOverlay::~GameAskOverlay() = default;

bool GameAskOverlay::rescale() {
    const qreal scale = HudScale::forScreen(HudScale::screenOf(m_bounds).geometry.size()) * HudScale::gamePercent() / 100;
    return std::exchange(m_scale, scale) != scale;
}

QRect GameAskOverlay::tileRect() const {
    const int side = qRound(kTile * m_scale);
    const int margin = qRound(20 * m_scale);
    const QRect room = m_bounds.adjusted(margin, margin, -margin - side, -margin - side);
    const QRect tile(room.left() + qRound(room.width() * m_ratio.x()), room.top() + qRound(room.height() * m_ratio.y()),
                     side, side);
    return HudScale::keepInside(tile, HudScale::roomFor(tile, m_bounds));
}

void GameAskOverlay::setBounds(const QRect &client) {
    if (m_bounds == client) return;
    m_bounds = client;
    rescale();
    relayout();
}

void GameAskOverlay::setTileRatio(const QPointF &ratio) {
    m_ratio = ratio;
    relayout();
}

void GameAskOverlay::setTileCenter(const QPoint &center) {
    const QRect tile = tileRect();
    const int margin = qRound(20 * m_scale);
    const QRectF room = m_bounds.adjusted(margin, margin, -margin - tile.width(), -margin - tile.height());
    if (room.width() < 1 || room.height() < 1) return;
    const QRect to = tile.translated(center - tile.center());
    const QPointF corner = HudScale::keepInside(to, HudScale::roomFor(to, m_bounds)).topLeft();
    setTileRatio({(corner.x() - room.left()) / room.width(), (corner.y() - room.top()) / room.height()});
}

void GameAskOverlay::relayout() {
    if (m_bounds.isEmpty()) return;
    zoom(false);
    m_tile->place(tileRect(), m_scale);
    if (m_shown) m_card->refresh(false);
}

QSize GameAskOverlay::zoomSize() const {
    QSizeF size = QSizeF(m_view.picture.size()) / ratioAt(m_bounds.center());
    const QSizeF most = QSizeF(m_bounds.size()) * kZoomShare;
    if (size.width() > most.width() || size.height() > most.height()) size.scale(most, Qt::KeepAspectRatio);
    return {int(size.width()), int(size.height())};
}

void GameAskOverlay::zoom(bool open) {
    const QSize size = open ? zoomSize() : QSize();
    if (size.isEmpty()) {
        m_picture->dismiss(true);
        return;
    }
    const qreal dpr = ratioAt(m_bounds.center());
    QRect at(QPoint(), size);
    at.moveCenter(m_bounds.center());
    QImage shot = rounded(m_view.picture, (QSizeF(size) * dpr).toSize(), kPictureRadius * m_scale * dpr);
    shot.setDevicePixelRatio(dpr);
    m_picture->open(at, shot);
}

void GameAskOverlay::setView(const GameAskView &view) {
    if (view.picture.cacheKey() != m_view.picture.cacheKey()) zoom(false);
    m_view = view;
    m_tile->setMood(view.mood);
    if (m_shown) m_card->refresh(true);
}

void GameAskOverlay::setIcons(const QHash<QString, QImage> &icons) { m_card->setIcons(icons); }
const QHash<QString, QImage> &GameAskOverlay::icons() const { return m_card->icons(); }

void GameAskOverlay::setShown(bool shown) {
    if (!shown) m_morph.reset();  // 变到一半也停下
    if (m_shown == shown) return;
    m_shown = shown;
    if (!shown) {
        m_picture->dismiss(false);
        m_tile->hide();
        m_card->refresh(false);
        return;
    }
    relayout();
    m_tile->setWindowOpacity(0.0);
    m_tile->show();
    m_tile->syncOpacity(true);
}

void GameAskOverlay::morph(const QRect &capsule, const QRect &mark, const QPixmap &shot, bool toTile,
                           std::function<void()> done) {
    const QRect tile = tileRect();
    setShown(false);
    const auto finish = [this, toTile, done = std::move(done)] {
        // 排到下一轮再拆：这里还在它自己动画的信号里。真窗口先出来，再撤变形层，中间不空一帧。
        QTimer::singleShot(0, this, [this, toTile, done] {
            if (m_morph == nullptr) return;  // 这一拍里游戏离开了前台，已经收掉
            std::unique_ptr<QWidget> layer = std::move(m_morph);
            if (toTile) {
                setShown(true);
                m_tile->setWindowOpacity(1.0);
                m_tile->syncOpacity(true);
            }
            if (done) done();
        });
    };
    auto layer = std::make_unique<Morph>(capsule, mark, tile, shot, toTile, finish);
    Morph *running = layer.get();
    m_morph = std::move(layer);
    if (!Anim::enabled()) {  // 只有验证工程会关动效
        finish();
        return;
    }
    running->start();
}

bool GameAskOverlay::scrollBody(int direction) {
    return m_shown && m_view.card && m_card->scrollPage(direction);
}

QRect GameAskOverlay::cardRect() const {
    if (!m_card->isVisible()) return {};
    return m_card->target().translated(m_card->pos()).toAlignedRect();
}

QRect GameAskOverlay::buttonRect(Button button) const {
    const QRectF box = m_card->isVisible() ? m_card->hit(button) : QRectF();
    return box.isEmpty() ? QRect() : box.translated(m_card->pos()).toAlignedRect();
}

QWidget *GameAskOverlay::tileWindow() const { return m_tile.get(); }
QWidget *GameAskOverlay::cardWindow() const { return m_card.get(); }
QWidget *GameAskOverlay::pictureWindow() const { return m_picture.get(); }

QList<QWidget *> GameAskOverlay::windows() const {
    QList<QWidget *> out;
    for (QWidget *w : {static_cast<QWidget *>(m_card.get()), static_cast<QWidget *>(m_tile.get()),
                       static_cast<QWidget *>(m_picture.get()), m_morph.get()}) {
        if (w != nullptr && w->isVisible()) out.append(w);
    }
    return out;
}
