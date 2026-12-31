#include "HudWindow.hpp"

#include "AgentApprovalCard.hpp"
#include "Animations.hpp"
#include "GlassPopover.hpp"
#include "HudConversation.hpp"
#include "OverlayHost.hpp"
#include "PopupPlacement.hpp"
#include "Popups.hpp"
#include "Theme.hpp"
#include "TitleBar.hpp"
#include "VersionIcons.hpp"

#include <QAbstractButton>
#include <QApplication>
#include <QCloseEvent>
#include <QCoreApplication>
#include <QFrame>
#include <QGraphicsOpacityEffect>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QParallelAnimationGroup>
#include <QPropertyAnimation>
#include <QPushButton>
#include <QScrollArea>
#include <QScrollBar>
#include <QRegularExpression>
#include <QTimer>
#include <QVBoxLayout>
#include <QVariantAnimation>
#include <QWheelEvent>
#include <QWindow>

#include <algorithm>

#include "util/SearchText.hpp"


namespace HudParts {
namespace {
constexpr int kRowH = 40;           // 这几个都是系数为 1 时的尺寸
constexpr int kFailH = 32;
constexpr int kPopupPadding = 6;   // 和下拉弹层同一个内边距
constexpr int kPopupSlide = 4;     // 和下拉弹层同一段滑入
constexpr int kPanelPadding = 8;
constexpr int kOpenRise = 12;      // 开窗：从下方 12 px 浮上
constexpr int kOpenMs = 220;
constexpr int kExitFadeMs = 120;
constexpr int kNoticeFadeMs = 200;

bool keyboardReason(Qt::FocusReason reason) {
    return reason == Qt::TabFocusReason || reason == Qt::BacktabFocusReason;
}
}  // namespace

/// 圆形小按钮的公共部分：悬停 / 按下重画、键盘焦点才画焦点圈。
class RoundButton : public QAbstractButton {
public:
    explicit RoundButton(int side, QWidget *parent) : QAbstractButton(parent), m_side(side) {
        setFixedSize(side, side);
        setAttribute(Qt::WA_Hover, true);
        setFocusPolicy(Qt::TabFocus);
    }
    void setScale(qreal scale) { setFixedSize(HudScale::px(m_side, scale), HudScale::px(m_side, scale)); }

protected:
    /// 画的时候都按原来的边长画，缩放交给画笔。
    QRect face() const { return QRect(0, 0, m_side, m_side); }
    void fit(QPainter &p) const { p.scale(qreal(width()) / m_side, qreal(height()) / m_side); }
    bool event(QEvent *event) override {
        if (event->type() == QEvent::HoverEnter || event->type() == QEvent::HoverLeave) update();
        return QAbstractButton::event(event);
    }
    void focusInEvent(QFocusEvent *event) override {
        m_keyboardFocus = keyboardReason(event->reason());
        QAbstractButton::focusInEvent(event);
        update();
    }
    void focusOutEvent(QFocusEvent *event) override {
        m_keyboardFocus = false;
        QAbstractButton::focusOutEvent(event);
        update();
    }
    void paintFocus(QPainter &p) const {
        if (!m_keyboardFocus || !hasFocus()) return;
        p.setPen(QPen(Theme::tokens().focus, 2));
        p.setBrush(Qt::NoBrush);
        p.drawEllipse(QRectF(face()).adjusted(1, 1, -1, -1));
    }
    bool hot() const { return isEnabled() && (underMouse() || isDown()); }

private:
    int m_side;
    bool m_keyboardFocus = false;
};

/// 当前实例的图标（条上只有图标，名字在悬停提示里）：点它开实例列表。
class InstanceChip final : public RoundButton {
public:
    explicit InstanceChip(QWidget *parent) : RoundButton(36, parent) {}
    void setInstance(const HudWindow::Instance *item) {
        m_has = item != nullptr;
        m_icon = m_has ? item->icon : QIcon();
        m_title = m_has ? item->title : QString();
        update();
    }
    void setOpen(bool open) { m_open = open; update(); }

protected:
    void paintEvent(QPaintEvent *) override {
        const Theme::Tokens t = Theme::tokens();
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);
        if (m_open || hot()) {
            const qreal radius = 10.0 * width() / face().width();
            p.setPen(Qt::NoPen);
            p.setBrush(m_open ? t.selected : t.fillPress);
            p.drawRoundedRect(QRectF(rect()), radius, radius);
        }
        const int side = 24 * width() / face().width();  // 图标按实际大小取，不靠画笔放大
        const QRect box(width() / 2 - side / 2, height() / 2 - side / 2, side, side);
        if (!m_has) p.setOpacity(0.4);  // 没有实例：灰着的方块
        if (m_has && !m_icon.isNull()) {
            m_icon.paint(&p, box);
        } else {
            p.drawPixmap(box, VersionIcons::isoBlock(VersionIcons::isoBlockKindFor(m_title), side));
        }
        p.setOpacity(1.0);
        fit(p);
        paintFocus(p);
    }

private:
    QIcon m_icon;
    QString m_title;
    bool m_has = false;
    bool m_open = false;
};

/// 实例一行：26 封面 + 名字 + 右边加载器和版本小字（画法同主页「切换实例」弹层）。
class InstanceRow final : public QAbstractButton {
public:
    explicit InstanceRow(QWidget *parent) : QAbstractButton(parent) {
        setScale(1.0);
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
        setAttribute(Qt::WA_Hover, true);
        setFocusPolicy(Qt::NoFocus);
    }
    void setScale(qreal scale) {
        m_scale = scale;
        setFixedHeight(px(kRowH));
        update();
    }
    void setInstance(const HudWindow::Instance &item) {
        m_item = item;
        setText(item.title);
        setAccessibleName(item.title);
        setAccessibleDescription(item.subtitle);
        setProperty("hudInstanceId", item.id);
        update();
    }
    QString id() const { return m_item.id; }
    void setCurrent(bool on) { m_current = on; update(); }
    bool isCurrent() const { return m_current; }
    void setKeyHot(bool on) { m_keyHot = on; update(); }
    QSize sizeHint() const override { return QSize(px(200), px(kRowH)); }

protected:
    bool event(QEvent *event) override {
        if (event->type() == QEvent::HoverEnter || event->type() == QEvent::HoverLeave) update();
        return QAbstractButton::event(event);
    }
    void paintEvent(QPaintEvent *) override {
        const Theme::Tokens t = Theme::tokens();
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);
        const QRect r = rect();
        const bool hot = underMouse() || isDown() || m_keyHot;
        if (m_current || hot) {
            p.setPen(Qt::NoPen);
            p.setBrush(m_current ? t.selected : t.fillPress);
            p.drawRoundedRect(QRectF(r), 8 * m_scale, 8 * m_scale);
        }
        const int side = px(26);
        const QRect cover(r.left() + px(10), r.center().y() - side / 2 + 1, side, side);
        if (!m_item.icon.isNull()) {
            m_item.icon.paint(&p, cover);
        } else {
            p.drawPixmap(cover, VersionIcons::isoBlock(VersionIcons::isoBlockKindFor(m_item.title), side));
        }
        const int right = r.right() - px(10);
        const QColor ink = m_current ? Theme::textTone(t.accentInk, t.deep) : t.text;
        const QFont name = HudScale::font(font(), Theme::TextRole::Body, m_scale);
        const QFont small = HudScale::font(font(), Theme::TextRole::Caption, m_scale);
        const int subWidth = m_item.subtitle.isEmpty() ? 0 : QFontMetrics(small).horizontalAdvance(m_item.subtitle);
        const int textLeft = r.left() + px(46);
        const QRect nameBox(textLeft, r.top(), qMax(0, right - textLeft - (subWidth > 0 ? subWidth + px(12) : 0)), r.height());
        p.setFont(name);
        p.setPen(ink);
        p.drawText(nameBox, Qt::AlignLeft | Qt::AlignVCenter,
                   QFontMetrics(name).elidedText(m_item.title, Qt::ElideRight, nameBox.width()));
        if (subWidth > 0) {
            QColor subInk = m_current ? ink : t.secondary;
            if (m_current) subInk.setAlphaF(0.8);
            p.setFont(small);
            p.setPen(subInk);
            p.drawText(QRect(right - subWidth, r.top(), subWidth, r.height()), Qt::AlignRight | Qt::AlignVCenter,
                       m_item.subtitle);
        }
    }

private:
    int px(qreal value) const { return HudScale::px(value, m_scale); }

    HudWindow::Instance m_item;
    qreal m_scale = 1.0;
    bool m_current = false;
    bool m_keyHot = false;
};

/// ▷：主题色实心圆 + 实心三角；启动中换成环形进度；智能体在想 / 等确认时换成「停止」（圆里一个圆角方块）。
class PlayButton final : public RoundButton {
public:
    explicit PlayButton(QWidget *parent) : RoundButton(36, parent) {
        m_spin = new QVariantAnimation(this);
        m_spin->setStartValue(0.0);
        m_spin->setEndValue(360.0);
        m_spin->setDuration(900);
        m_spin->setLoopCount(-1);
        connect(m_spin, &QVariantAnimation::valueChanged, this, [this](const QVariant &value) {
            m_angle = value.toReal();
            update();
        });
    }
    void setStarting(bool on) {
        m_starting = on;
        on ? m_spin->start() : m_spin->stop();
        update();
    }
    void setStop(bool on) {
        m_stop = on;
        update();
    }
    bool isStop() const { return m_stop; }

protected:
    void paintEvent(QPaintEvent *) override {
        const Theme::Tokens t = Theme::tokens();
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);
        fit(p);
        const QRectF r = QRectF(face()).adjusted(1, 1, -1, -1);
        if (m_starting && !m_stop) {
            const QRectF ring = r.adjusted(4, 4, -4, -4);
            p.setBrush(Qt::NoBrush);
            p.setPen(QPen(t.fillPress, 3));
            p.drawEllipse(ring);
            QPen arc(t.primary, 3);
            arc.setCapStyle(Qt::RoundCap);
            p.setPen(arc);
            p.drawArc(ring, qRound((90.0 - m_angle) * 16), -100 * 16);
            paintFocus(p);
            return;
        }
        const QColor fill = !isEnabled() ? t.fillPress
                            : isDown()   ? Theme::primaryPressedFill()
                            : hot()      ? Theme::primaryHoverFill()
                                         : t.primary;
        p.setPen(Qt::NoPen);
        p.setBrush(fill);
        p.drawEllipse(r);
        if (m_stop) {
            p.setBrush(t.onPrimary);
            p.drawRoundedRect(QRectF(0, 0, 11, 11).translated(r.center() - QPointF(5.5, 5.5)), 2.5, 2.5);
            paintFocus(p);
            return;
        }
        // 三角形视觉重心偏左，往右挪 1.5 px 才看着居中。
        const QPointF c = r.center() + QPointF(1.5, 0);
        QPainterPath tri;
        tri.moveTo(c + QPointF(-4.5, -6.5));
        tri.lineTo(c + QPointF(6.5, 0));
        tri.lineTo(c + QPointF(-4.5, 6.5));
        tri.closeSubpath();
        p.setPen(QPen(isEnabled() ? t.onPrimary : t.disabled, 1.6, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        p.setBrush(isEnabled() ? t.onPrimary : t.disabled);
        p.drawPath(tri);
        paintFocus(p);
    }

private:
    QVariantAnimation *m_spin = nullptr;
    qreal m_angle = 0.0;
    bool m_starting = false;
    bool m_stop = false;
};

/// 输入条右端的小圆钮（最小化）：无底，悬停 / 按下走中性灰。
class IconButton final : public RoundButton {
public:
    IconButton(const QString &icon, QWidget *parent) : RoundButton(28, parent), m_icon(icon) {}

protected:
    void paintEvent(QPaintEvent *) override {
        const Theme::Tokens t = Theme::tokens();
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);
        fit(p);
        if (hot()) {
            p.setPen(Qt::NoPen);
            p.setBrush(t.fillPress);
            p.drawEllipse(QRectF(face()));
        }
        const QRectF box(face().width() / 2.0 - 7, face().height() / 2.0 - 7, 14, 14);
        VersionIcons::paintLine(p, m_icon, box, hot() ? t.text : t.secondary, 1.6);
        paintFocus(p);
    }

private:
    QString m_icon;
};

/// 实例列表弹层：`Qt::Popup` 顶层窗，建窗、底面、动效都照启动器的下拉弹层。
class InstancePopup final : public QFrame {
public:
    explicit InstancePopup(QWidget *owner) : QFrame(owner, Qt::Popup) {
        setObjectName(QStringLiteral("hudInstancePopup"));
        Popups::preparePopup(this);
        setFrameShape(QFrame::NoFrame);
    }
    bool above = true;
    qreal radius = GlassPopover::kRadius;

protected:
    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);
        Popups::paintSurface(p, QRectF(rect()), radius);
    }
    void showEvent(QShowEvent *event) override {
        QFrame::showEvent(event);
        Popups::preparePopup(this);  // 上屏了才挂得上 DWM 背板
    }
};

/// 下方那块浮层：无边框工具窗，面和下拉弹层同一种；点外面不关。
class BelowPanel final : public QWidget {
public:
    explicit BelowPanel(QWidget *owner) : QWidget(owner, Qt::Tool | Qt::FramelessWindowHint) {
        setObjectName(QStringLiteral("hudBelowPanel"));
        setAttribute(Qt::WA_ShowWithoutActivating, true);  // 出现时不抢输入框的焦点
        Popups::preparePopup(this);
    }
    bool above = false;
    qreal radius = GlassPopover::kRadius;

protected:
    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);
        Popups::paintSurface(p, QRectF(rect()), radius);
    }
    void showEvent(QShowEvent *event) override {
        QWidget::showEvent(event);
        Popups::preparePopup(this);
    }
};

/// 一行失败原因 + 「展开」。6 秒后淡出，淡完调 onGone。
class NoticeRow final : public QWidget {
public:
    explicit NoticeRow(QWidget *parent) : QWidget(parent) {
        setObjectName(QStringLiteral("hudFailRow"));
        auto *row = new QHBoxLayout(this);
        m_text = new QLabel(this);
        m_text->setObjectName(QStringLiteral("hudFailText"));
        m_text->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
        row->addWidget(m_text, 1);
        expand = new QPushButton(HudWindow::tr("打开完整界面"), this);
        expand->setObjectName(QStringLiteral("hudFailExpand"));
        Theme::markButton(expand, Theme::ButtonKind::Ghost);
        row->addWidget(expand);
        m_timer = new QTimer(this);
        m_timer->setSingleShot(true);
        connect(m_timer, &QTimer::timeout, this, [this]() { vanish(); });
        setScale(1.0);
    }
    void setScale(qreal scale) {
        m_scale = scale;
        setFixedHeight(HudScale::px(kFailH, scale));
        layout()->setContentsMargins(HudScale::px(12, scale), 0, HudScale::px(4, scale), 0);
        layout()->setSpacing(HudScale::px(8, scale));
        m_text->setFont(HudScale::font(m_text->font(), Theme::TextRole::Caption, scale));
        HudScale::setBodyFont({expand}, scale);
    }
    void showReason(const QString &reason) {
        m_reason = reason;
        setToolTip(reason);
        setGraphicsEffect(nullptr);
        elide();
        show();
        m_timer->start(HudWindow::failureVisibleMs());
    }
    void restyle() {
        const Theme::Tokens t = Theme::tokens();
        QPalette pal = m_text->palette();
        pal.setColor(QPalette::WindowText, Theme::textTone(t.dangerInk, t.danger));
        m_text->setPalette(pal);
        update();
    }

    QPushButton *expand = nullptr;
    std::function<void()> onGone;

protected:
    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);
        p.setPen(Qt::NoPen);
        p.setBrush(Theme::tokens().dangerSoft);
        p.drawRoundedRect(QRectF(rect()), 8 * m_scale, 8 * m_scale);
    }
    void resizeEvent(QResizeEvent *event) override {
        QWidget::resizeEvent(event);
        elide();
    }

private:
    void elide() {
        m_text->setText(m_text->fontMetrics().elidedText(m_reason, Qt::ElideRight, qMax(0, m_text->width())));
    }
    void vanish() {
        const auto gone = [this]() {
            hide();
            setGraphicsEffect(nullptr);
            if (onGone) onGone();
        };
        if (!Anim::enabled()) {  // 只有验证工程会关动效
            gone();
            return;
        }
        auto *effect = new QGraphicsOpacityEffect(this);
        setGraphicsEffect(effect);
        auto *fade = new QPropertyAnimation(effect, "opacity", this);
        fade->setDuration(kNoticeFadeMs);
        fade->setStartValue(1.0);
        fade->setEndValue(0.0);
        connect(fade, &QPropertyAnimation::finished, this, [this, gone]() { QTimer::singleShot(0, this, gone); });
        fade->start(QAbstractAnimation::DeleteWhenStopped);
    }

    QLabel *m_text = nullptr;
    QTimer *m_timer = nullptr;
    QString m_reason;
    qreal m_scale = 1.0;
};
}  // namespace HudParts

using namespace HudParts;

namespace {
/// 桌面上底边中点在 @p anchor 的输入条按几倍画。
qreal scaleAt(const QPoint &anchor) {
    return HudScale::forScreen(HudScale::screenOf(QRect(anchor - QPoint(0, HudWindow::kHeight / 2), QSize(1, 1))).geometry.size());
}
}  // namespace

HudWindow::HudWindow(QWidget *parent) : QWidget(parent, Qt::Window) {
    setObjectName(QStringLiteral("hudWindow"));
    setWindowTitle(QStringLiteral("WTFML"));
    // 窗口就是那条胶囊：无边框、透明底，胶囊外什么都不画（不挂 DWM 背板、不铺风景）。
    // 无边框 + 透明底在 Windows 上是分层窗口，alpha 为 0 的像素不接鼠标，胶囊外的四角点得穿，边缘也不会有锯齿。
    // 工具窗：不占任务栏按钮（最小化收进托盘，§12.1）；默认置顶，游戏运行期间由 MainWindow 临时取消。
    setWindowFlags(Qt::Tool | Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint);
    setAttribute(Qt::WA_TranslucentBackground, true);

    // ---- 胶囊条：尺寸、内边距、间距（在 setScale() 里）照第一版（ff1a4230）那条 ----
    auto *bar = new QHBoxLayout(this);
    m_brand = new TitleBarButton(TitleBarButton::Glyph::Logo, QColor(), QColor(), this);
    m_brand->setObjectName(QStringLiteral("hudBrand"));
    m_brand->setToolTip(tr("打开完整界面"));
    m_brand->setAccessibleName(tr("打开完整界面"));
    m_brand->installEventFilter(this);
    m_brandSide = m_brand->minimumWidth();
    connect(m_brand, &QAbstractButton::clicked, this,
            [this]() { m_inGame ? emit tileRequested() : emit brandExpandRequested(); });
    bar->addWidget(m_brand);
    // 当前实例图标在 ▷ 左边（用户 11-30 看 d9cf2cdd 样张后定）；先建先进 Tab 序：W → 图标 → ▷ → 输入框 → 最小化。
    m_chip = new InstanceChip(this);
    m_chip->setObjectName(QStringLiteral("hudInstanceChip"));
    connect(m_chip, &QAbstractButton::clicked, this, [this]() { isListExpanded() ? collapseList() : expandList(); });
    bar->addWidget(m_chip);
    m_play = new PlayButton(this);
    m_play->setObjectName(QStringLiteral("hudPlay"));
    connect(m_play, &QAbstractButton::clicked, this, &HudWindow::triggerLaunch);
    bar->addWidget(m_play);
    m_input = new QLineEdit(this);
    m_input->setObjectName(QStringLiteral("hudInput"));
    m_input->setFrame(false);
    m_input->setStyleSheet(QStringLiteral("QLineEdit { background: transparent; border: none; padding: 0; }"));
    m_input->installEventFilter(this);
    connect(m_input, &QLineEdit::textChanged, this, [this](const QString &) {
        if (!m_configured) refreshSearchResults();
    });
    bar->addWidget(m_input, 1);
    m_hint = new QLabel(tr("Enter 发送"), this);
    m_hint->setObjectName(QStringLiteral("hudEnterHint"));
    m_hint->setForegroundRole(QPalette::PlaceholderText);
    bar->addWidget(m_hint);
    m_minimize = new IconButton(QStringLiteral("min"), this);
    m_minimize->setObjectName(QStringLiteral("hudMinimize"));
    m_minimize->setToolTip(QCoreApplication::translate("TitleBar", "最小化"));
    m_minimize->setAccessibleName(QCoreApplication::translate("TitleBar", "最小化"));
    // 最小化后去哪（托盘）由 B3 接线定，这里只交出去。
    connect(m_minimize, &QAbstractButton::clicked, this,
            [this]() { m_inGame ? emit tileRequested() : emit minimizeRequested(); });
    bar->addWidget(m_minimize);

    // ---- 实例列表弹层 ----
    m_popup = new InstancePopup(this);
    Popups::suppressAnchorReplay(m_popup, m_chip);
    m_popup->installEventFilter(this);
    auto *popupLayout = new QVBoxLayout(m_popup);
    popupLayout->setSpacing(0);
    m_scroll = new QScrollArea(m_popup);
    m_scroll->setObjectName(QStringLiteral("hudInstanceList"));
    m_scroll->setFrameShape(QFrame::NoFrame);
    m_scroll->setWidgetResizable(true);
    m_scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_scroll->setAutoFillBackground(false);
    m_scroll->viewport()->setAutoFillBackground(false);
    m_scroll->setFocusPolicy(Qt::NoFocus);  // 键盘留给弹层本身（eventFilter）
    m_rowsHost = new QWidget;
    m_rowsHost->setObjectName(QStringLiteral("hudInstanceRows"));
    m_rowsHost->setAutoFillBackground(false);
    m_rowsLayout = new QVBoxLayout(m_rowsHost);
    m_rowsLayout->setContentsMargins(0, 0, 0, 0);
    m_rowsLayout->setSpacing(0);
    m_scroll->setWidget(m_rowsHost);
    Anim::installSmoothWheel(m_scroll, kRowH);
    popupLayout->addWidget(m_scroll);
    m_empty = new QWidget(m_popup);
    m_empty->setObjectName(QStringLiteral("hudEmpty"));
    {
        auto *row = new QHBoxLayout(m_empty);
        auto *text = new QLabel(QCoreApplication::translate("MainWindowUI", "暂无实例"), m_empty);
        text->setObjectName(QStringLiteral("hudEmptyText"));
        row->addWidget(text);
        row->addStretch(1);
        auto *download = new QPushButton(QCoreApplication::translate("MainWindowUI", "下载游戏"), m_empty);
        download->setObjectName(QStringLiteral("hudDownload"));
        Theme::markButton(download, Theme::ButtonKind::Ghost);
        connect(download, &QPushButton::clicked, this, [this]() {
            collapseList();
            emit downloadRequested();
        });
        row->addWidget(download);
    }
    popupLayout->addWidget(m_empty);

    // ---- 下方浮层：对话（进度条在最上）、失败原因、登录卡 ----
    m_panel = new BelowPanel(this);
    m_panel->installEventFilter(this);
    m_autoCollapse = new QTimer(this);
    m_autoCollapse->setSingleShot(true);
    connect(m_autoCollapse, &QTimer::timeout, this, [this]() {
        if (m_panelHovered || autoCollapseDelayMs() < 0) return;
        m_convCollapsed = true;
        fitPanel();
    });
    auto *panelLayout = new QVBoxLayout(m_panel);
    panelLayout->setSizeConstraint(QLayout::SetNoConstraint);
    // 未配置 API 时的本地搜索：输入框里打版本名 / 版本号，命中的实例摆在这里。
    m_searchResults = new QWidget(m_panel);
    m_searchResults->setObjectName(QStringLiteral("hudLocalSearch"));
    auto *searchLayout = new QVBoxLayout(m_searchResults);
    searchLayout->setContentsMargins(0, 0, 0, 0);
    searchLayout->setSpacing(0);
    m_searchScroll = new QScrollArea(m_searchResults);
    m_searchScroll->setObjectName(QStringLiteral("hudLocalSearchList"));
    m_searchScroll->setFrameShape(QFrame::NoFrame);
    m_searchScroll->setWidgetResizable(true);
    m_searchScroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_searchScroll->setAutoFillBackground(false);
    m_searchScroll->viewport()->setAutoFillBackground(false);
    m_searchScroll->setFocusPolicy(Qt::NoFocus);
    m_searchRowsHost = new QWidget;
    m_searchRowsHost->setObjectName(QStringLiteral("hudLocalSearchRows"));
    m_searchRowsHost->setAutoFillBackground(false);
    m_searchRowsLayout = new QVBoxLayout(m_searchRowsHost);
    m_searchRowsLayout->setContentsMargins(0, 0, 0, 0);
    m_searchRowsLayout->setSpacing(0);
    m_searchScroll->setWidget(m_searchRowsHost);
    Anim::installSmoothWheel(m_searchScroll, kRowH);
    searchLayout->addWidget(m_searchScroll);
    m_searchEmpty = new QLabel(m_searchResults);
    m_searchEmpty->setObjectName(QStringLiteral("hudLocalSearchEmpty"));
    m_searchEmpty->setAlignment(Qt::AlignCenter);
    m_searchEmpty->setForegroundRole(QPalette::PlaceholderText);
    m_searchEmpty->hide();
    searchLayout->addWidget(m_searchEmpty);
    m_searchResults->hide();
    panelLayout->addWidget(m_searchResults);
    m_conv = new HudConversation(m_panel);
    m_conv->hide();
    // 后装的先收到：游戏里 Ctrl + 滚轮是调大小，不滚对话。
    m_conv->scrollArea()->viewport()->installEventFilter(this);
    m_conv->scrollArea()->verticalScrollBar()->installEventFilter(this);
    m_conv->approvalCard()->installEventFilter(this);
    connect(m_conv, &HudConversation::contentChanged, this, [this]() {
        m_convCollapsed = false;
        queueFitPanel();
        refreshAutoCollapse();
    });
    connect(m_conv, &HudConversation::stateChanged, this, [this]() {
        syncState();
        refreshAutoCollapse();
    });
    connect(m_conv, &HudConversation::approvalAnswered, this, &HudWindow::approvalAnswered);
    connect(m_conv, &HudConversation::approvalSessionAllowed, this, &HudWindow::approvalSessionAllowed);
    connect(m_conv, &HudConversation::expandRequested, this, &HudWindow::expandRequested);
    connect(m_conv, &HudConversation::loginRequested, this, &HudWindow::loginRequested);
    panelLayout->addWidget(m_conv);
    m_failRow = new NoticeRow(m_panel);
    m_failRow->hide();
    m_failRow->onGone = [this]() { fitPanel(); };
    connect(m_failRow->expand, &QPushButton::clicked, this, &HudWindow::expandRequested);
    panelLayout->addWidget(m_failRow);
    m_overlayArea = new QWidget(m_panel);
    m_overlayArea->setObjectName(QStringLiteral("hudOverlayArea"));
    m_overlayArea->hide();
    panelLayout->addWidget(m_overlayArea);
    // 素提示：卡片铺满这块浮层，面由浮层自己画（不压暗、不叠第二张卡面）。
    m_overlay = new OverlayHost(m_overlayArea, m_panel);
    m_overlay->setObjectName(QStringLiteral("hudOverlay"));
    m_overlay->setBarePrompts(true);
    m_overlay->installEventFilter(this);

    setScale(1.0);
    connect(HudScale::watch(), &HudScale::Watch::screensChanged, this, [this]() {
        if (!m_inGame) setAnchor(anchor());  // 游戏里由 GameAskController 重摆
    });
    Theme::follow(this, [this]() { restyle(); });
    restyle();
    refreshInput();
    syncState();
}

HudWindow::~HudWindow() = default;

QString HudWindow::configuredPlaceholder() { return tr("描述想玩的版本或整合包…"); }

QString HudWindow::localSearchPlaceholder() { return tr("输入版本名或版本号"); }

QWidget *HudWindow::instancePopup() const { return m_popup; }

QWidget *HudWindow::belowPanel() const { return m_panel; }

bool HudWindow::isListExpanded() const { return m_popup->isVisible(); }

void HudWindow::restyle() {
    const Theme::Tokens t = Theme::tokens();
    m_brand->setInkColor(t.text);
    if (auto *text = m_empty->findChild<QLabel *>(QStringLiteral("hudEmptyText"))) {
        QPalette pal = text->palette();
        pal.setColor(QPalette::WindowText, t.secondary);
        text->setPalette(pal);
    }
    m_failRow->restyle();
    for (QWidget *w : findChildren<QWidget *>()) w->update();
    update();
}

void HudWindow::setInstances(const QList<Instance> &instances, const QString &currentId) {
    m_instances = instances;
    m_currentId = currentId;
    const auto found = std::find_if(m_instances.cbegin(), m_instances.cend(),
                                    [&](const Instance &item) { return item.id == currentId; });
    if (found == m_instances.cend()) m_currentId = m_instances.isEmpty() ? QString() : m_instances.first().id;
    rebuildRows();
    syncState();
    if (!m_configured && m_searchActive) refreshSearchResults(true);
    if (isListExpanded()) placePopup();
}

void HudWindow::rebuildRows() {
    // 行可能正处在自己的 clicked 里（选中 → 调用方立刻重灌列表），不能当场删。
    for (InstanceRow *row : std::as_const(m_rows)) {
        m_rowsLayout->removeWidget(row);
        row->hide();
        row->deleteLater();
    }
    m_rows.clear();
    for (const Instance &item : std::as_const(m_instances)) {
        auto *row = new InstanceRow(m_rowsHost);
        row->setScale(m_scale);
        row->setObjectName(QStringLiteral("hudInstanceRow"));
        row->setInstance(item);
        connect(row, &QAbstractButton::clicked, this, [this, row]() { pick(int(m_rows.indexOf(row))); });
        m_rows.append(row);
    }
    // 摆放顺序在 placePopup() 里定（列表在上方时第 0 行贴着输入条，所以倒着摆）。
    for (InstanceRow *row : std::as_const(m_rows)) m_rowsLayout->addWidget(row);
}

void HudWindow::syncState() {
    const auto it = std::find_if(m_instances.cbegin(), m_instances.cend(),
                                 [this](const Instance &item) { return item.id == m_currentId; });
    const Instance *current = it != m_instances.cend() ? &*it : nullptr;
    m_chip->setInstance(current);
    const QString chipTip = current != nullptr ? current->title : QCoreApplication::translate("MainWindowUI", "暂无实例");
    m_chip->setToolTip(chipTip);
    m_chip->setAccessibleName(chipTip);
    for (InstanceRow *row : std::as_const(m_rows)) row->setCurrent(row->id() == m_currentId);
    const bool empty = m_instances.isEmpty();
    const bool stop = stopMode();
    m_play->setStop(stop);
    m_play->setEnabled(!empty || stop);
    m_play->setToolTip(stop         ? tr("停止")
                       : m_starting ? tr("正在启动")
                       : empty    ? QCoreApplication::translate("MainWindowUI", "暂无实例")
                                  : QCoreApplication::translate("MainWindowUI", "启动游戏"));
    m_play->setAccessibleName(m_play->toolTip());
    // 游戏里不换实例、不启动：图标收起，▷ 只在能停的时候出来。
    m_chip->setVisible(!m_inGame);
    m_play->setVisible(!m_inGame || stop);
    const QString brand = m_inGame ? tr("收回小方") : tr("打开完整界面");
    m_brand->setToolTip(brand);
    m_brand->setAccessibleName(brand);
    const QString last = m_inGame ? tr("收回小方") : QCoreApplication::translate("TitleBar", "最小化");
    m_minimize->setToolTip(last);
    m_minimize->setAccessibleName(last);
}

QPoint HudWindow::anchor() const {
    const QRect g = geometry();
    return QPoint(g.x() + width() / 2, g.y() + height());
}

void HudWindow::setAnchor(const QPoint &point) {
    // 按客户区摆（move() 摆的是外框，差一圈边框）。
    m_nudged = false;  // 新位置就是新的原处
    if (!m_inGame) {
        setScale(scaleAt(point));
        setGeometry(capsuleAt(point));
        return;
    }
    setGeometry(point.x() - width() / 2, point.y() - height(), width(), height());
}

QRect HudWindow::capsuleAt(const QPoint &anchor) {
    const qreal scale = scaleAt(anchor);
    const QSize size(HudScale::px(kWidth, scale), HudScale::px(kHeight, scale));
    return QRect(QPoint(anchor.x() - size.width() / 2, anchor.y() - size.height()), size);
}

QPoint HudWindow::defaultAnchor(const QRect &available) {
    const QPoint middle(available.left() + available.width() / 2, available.top() + available.height() / 3);
    return middle + QPoint(0, HudScale::px(kHeight, scaleAt(middle)) / 2);
}

void HudWindow::setPinned(bool pinned) {
    m_pinned = pinned;
    applyFlags();
}

void HudWindow::applyFlags() {
    const bool top = m_pinned || m_inGame;
    if (isPinned() == top && windowFlags().testFlag(Qt::WindowDoesNotAcceptFocus) == m_inGame) return;
    for (QWidget *w : {static_cast<QWidget *>(this), static_cast<QWidget *>(m_panel)}) {
        Qt::WindowFlags flags = w->windowFlags();
        flags.setFlag(Qt::WindowStaysOnTopHint, top);
        flags.setFlag(Qt::WindowDoesNotAcceptFocus, m_inGame);
        // QWidget::setWindowFlag 会重建原生窗口、把它藏起来；只改标志再交给 QWindow，窗口原地换层。
        w->overrideWindowFlags(flags);
        if (QWindow *window = w->windowHandle()) window->setFlags(flags);
        // Windows 上换标志会把分层窗口的 WS_EX_LAYERED 先抹掉再加回，系统里那份画面就清空了；之后 Qt 只按脏区补图，
        // 胶囊只回来重画过的那几块。所以换完必须整窗重画。以后别处要在运行中给透明窗换标志，也照这样做。
        w->update();
    }
}

QRect HudWindow::room() const {
    return m_inGame ? HudScale::roomFor(geometry(), m_gameBounds) : HudScale::screenOf(geometry()).available;
}

void HudWindow::setScale(qreal scale) {
    if (m_scale == scale) return;
    m_scale = scale;
    setFixedSize(px(kWidth), px(kHeight));
    layout()->setContentsMargins(px(14), px(8), px(10), px(8));
    layout()->setSpacing(px(10));
    m_brand->setFixedSize(px(m_brandSide), px(m_brandSide));
    m_chip->setScale(scale);
    m_play->setScale(scale);
    m_minimize->setScale(scale);
    HudScale::setBodyFont({m_input, m_searchEmpty}, scale);
    for (QWidget *child : m_empty->findChildren<QWidget *>()) HudScale::setBodyFont({child}, scale);
    m_hint->setFont(HudScale::font(m_hint->font(), Theme::TextRole::Caption, scale));
    for (QWidget *layer : {static_cast<QWidget *>(m_popup), static_cast<QWidget *>(m_panel)})
        layer->setStyleSheet(HudScale::buttons(scale));
    m_popup->radius = m_panel->radius = GlassPopover::kRadius * scale;
    m_popup->layout()->setContentsMargins(px(kPopupPadding), px(kPopupPadding), px(kPopupPadding), px(kPopupPadding));
    m_empty->setFixedHeight(px(kRowH));
    m_empty->layout()->setContentsMargins(px(10), 0, px(2), 0);
    m_empty->layout()->setSpacing(px(8));
    m_searchEmpty->setFixedHeight(px(kRowH));
    m_searchScroll->setFixedHeight(qMin(int(m_searchRows.size()), kMaxVisibleRows) * px(kRowH));
    for (InstanceRow *row : m_rows + m_searchRows) row->setScale(scale);
    m_panel->setFixedWidth(px(kWidth));
    m_panel->layout()->setContentsMargins(px(kPanelPadding), px(kPanelPadding), px(kPanelPadding), px(kPanelPadding));
    m_panel->layout()->setSpacing(px(kPanelPadding));
    m_failRow->setScale(scale);
    m_conv->setScale(scale);
    if (m_panel->isVisible()) fitPanel();
}

void HudWindow::enterGame(const QRect &bounds, const QString &askKey, qreal scale) {
    const bool same = m_inGame && askKey == m_askKey;
    m_gameBounds = bounds;
    setScale(scale);
    if (same) return;
    collapseList();
    if (!m_inGame) m_input->clear();
    m_inGame = true;
    m_askKey = askKey;
    m_nudged = false;
    m_autoCollapse->stop();
    setAttribute(Qt::WA_ShowWithoutActivating, true);
    applyFlags();
    refreshInput();
    syncState();
}

void HudWindow::leaveGame() {
    if (!m_inGame) return;
    m_inGame = false;
    m_nudged = false;
    m_askKey.clear();
    m_input->clear();
    setAttribute(Qt::WA_ShowWithoutActivating, false);
    applyFlags();
    refreshInput();
    syncState();
}

QRect HudWindow::brandRect() const {
    layout()->activate();  // 从没显示过的窗口还没排版，W 停在 (0, 0)：量出来少一个左内边距
    return QRect(mapToGlobal(m_brand->pos()), m_brand->size());
}

void HudWindow::nudgeInside(int extra) {
    const QRect avail = room().adjusted(8, 8, -8, -8);  // 和 PopupPlacement 留一样的边
    const QRect bar = geometry();
    QPoint to = bar.topLeft();
    to.setX(std::clamp(bar.left(), avail.left(), qMax(avail.left(), avail.right() - width() + 1)));
    const int gap = px(6) + 1;
    const bool fitsAbove = bar.top() - gap - extra >= avail.top();
    const bool fitsBelow = bar.bottom() + gap + extra <= avail.bottom();
    if (!fitsAbove && !fitsBelow) to.setY(avail.top() + extra + gap);  // 上下都放不下：挪到上方刚好放得下
    to.setY(std::clamp(to.y(), avail.top(), qMax(avail.top(), avail.bottom() - height() + 1)));
    if (to == bar.topLeft()) return;
    if (!m_nudged) {
        m_home = pos();
        m_nudged = true;
    }
    move(to);
}

void HudWindow::settleBack() {
    if (!m_nudged || isListExpanded() || m_panel->isVisible()) return;
    m_nudged = false;
    move(m_home);
}

void HudWindow::placePopup() {
    const bool empty = m_instances.isEmpty();
    m_scroll->setVisible(!empty);
    m_empty->setVisible(empty);
    const int rows = empty ? 1 : qMin(int(m_rows.size()), kMaxVisibleRows);
    m_scroll->setFixedHeight(empty ? 0 : rows * px(kRowH));
    const QSize size(width(), rows * px(kRowH) + 2 * px(kPopupPadding));  // 和胶囊同宽、左右对齐
    m_popup->setFixedSize(size);
    nudgeInside(size.height());
    const QRect bar = geometry();
    const QRect placed = PopupPlacement::around(bar, size, room(), false, px(6));
    m_popup->above = placed.top() < bar.top();
    m_popup->move(placed.topLeft());
    // 第 0 行（当前实例）贴着输入条：列表在上方时倒着摆，在下方时正着摆。
    for (InstanceRow *row : std::as_const(m_rows)) m_rowsLayout->removeWidget(row);
    for (int i = 0; i < m_rows.size(); ++i) {
        InstanceRow *row = m_rows.at(m_popup->above ? int(m_rows.size()) - 1 - i : i);
        m_rowsLayout->addWidget(row);
    }
    m_rowsLayout->activate();
}

void HudWindow::expandList() {
    if (isListExpanded() || !isVisible() || m_inGame) return;
    hideSearchResults();
    placePopup();
    int highlight = 0;
    for (int i = 0; i < m_rows.size(); ++i) {
        if (m_rows.at(i)->isCurrent()) highlight = i;
    }
    for (int i = 0; i < m_rows.size(); ++i) m_rows.at(i)->setKeyHot(i == highlight);
    m_popup->setProperty("hudHighlight", highlight);
    Popups::setSlideOffset(m_popup, m_popup->above ? kPopupSlide : -kPopupSlide);
    m_popup->show();
    m_popup->raise();
    m_popup->activateWindow();
    m_chip->setOpen(true);
    const auto reveal = [this, highlight]() {
        if (!isListExpanded() || highlight >= m_rows.size()) return;
        m_scroll->widget()->adjustSize();
        m_scroll->ensureWidgetVisible(m_rows.at(highlight), 0, 0);
    };
    reveal();
    QTimer::singleShot(0, this, reveal);
}

void HudWindow::collapseList() {
    if (isListExpanded()) m_popup->close();
}

void HudWindow::pick(int index) {
    if (index < 0 || index >= m_rows.size()) return;
    const QString id = m_rows.at(index)->id();
    m_currentId = id;
    m_input->clear();
    hideSearchResults();
    collapseList();
    syncState();
    emit instanceSelected(id);
}

void HudWindow::setStarting(bool starting) {
    m_starting = starting;
    m_play->setStarting(starting);
    syncState();
}

bool HudWindow::stopMode() const {
    const HudAgentState state = m_conv->state();
    return state == HudAgentState::Thinking || state == HudAgentState::Confirming;
}

HudAgentState HudWindow::agentState() const { return m_conv->state(); }

void HudWindow::setAutoCollapseMs(int launchMs, int taskMs) {
    m_launchCollapseMs = qMax(0, launchMs);
    m_taskCollapseMs = qMax(0, taskMs);
    if (m_autoCollapse->isActive()) refreshAutoCollapse();
}

int HudWindow::autoCollapseDelayMs() const {
    if (m_conv == nullptr || !m_conv->hasContent() || m_convCollapsed || m_inGame) return -1;
    // 流式回话还没收尾（如 play.launch 启动先成、智能体收尾句随后到）或待登录行在场时不计时，避免先收起又顶开。
    if (m_conv->isStreaming() || m_conv->needsLogin()) return -1;
    switch (m_conv->state()) {
    case HudAgentState::Done:
        return m_conv->launchSucceeded() ? m_launchCollapseMs : -1;
    case HudAgentState::Asking:
        return m_conv->usedTool() ? m_taskCollapseMs : -1;
    case HudAgentState::Cancelled:
        return m_taskCollapseMs;
    case HudAgentState::Idle:
    case HudAgentState::Thinking:
    case HudAgentState::Confirming:
    case HudAgentState::Installing:
    case HudAgentState::Launching:
    case HudAgentState::Failed:
        return -1;
    }
    return -1;
}

void HudWindow::refreshAutoCollapse() {
    const int delay = autoCollapseDelayMs();
    if (delay < 0 || m_panelHovered) {
        m_autoCollapse->stop();
        return;
    }
    m_autoCollapse->start(delay);
}

void HudWindow::triggerLaunch() {
    m_input->clear();
    hideSearchResults();
    if (stopMode()) {
        if (m_conv->state() == HudAgentState::Confirming) {
            m_conv->answerApproval(false);  // 等确认时「停止」= 取消
        } else {
            m_conv->markStopRequested();
            emit stopRequested();
        }
        return;
    }
    if (m_starting || m_currentId.isEmpty()) return;
    emit launchRequested(m_currentId);
}

void HudWindow::showLaunchFailure(const QString &reason) {
    m_failRow->showReason(reason);
    fitPanel();
}

void HudWindow::setAgentConfigured(bool configured) {
    m_configured = configured;
    refreshInput();
    if (!m_configured) refreshSearchResults();
}

void HudWindow::refreshInput() {
    // 游戏里在聊天栏提问，这里只写按哪个键。
    m_input->setReadOnly(m_inGame);
    m_input->setAttribute(Qt::WA_TransparentForMouseEvents, m_inGame);
    m_input->setFocusPolicy(m_inGame ? Qt::NoFocus : Qt::StrongFocus);
    m_input->setPlaceholderText(m_inGame       ? tr("按「%1」键提问").arg(m_askKey)
                                : m_configured ? configuredPlaceholder()
                                               : localSearchPlaceholder());
    m_input->setCursor(Qt::IBeamCursor);
    m_hint->setText(tr("Enter 发送"));
    m_hint->setVisible(m_configured && !m_inGame);
    if (m_configured) hideSearchResults();
}

bool HudWindow::instanceMatches(const Instance &instance, const QStringList &terms) {
    if (terms.isEmpty()) return false;
    const QStringList fields{instance.title, instance.subtitle, instance.id, instance.searchKeywords};
    return SearchText::matchesAll(fields, terms);
}

void HudWindow::hideSearchResults() {
    if (!m_searchActive && m_searchResults->isHidden()) return;
    m_searchActive = false;
    fitPanel();
}

void HudWindow::refreshSearchResults(bool forceRebuild) {
    if (m_configured) {
        hideSearchResults();
        return;
    }
    const QString query = m_input->text().trimmed();
    if (query.isEmpty()) {
        m_searchMatches.clear();
        m_searchHighlight = -1;
        hideSearchResults();
        return;
    }
    const QStringList terms = query.split(QRegularExpression(QStringLiteral("\\s+")),
                                          Qt::SkipEmptyParts);
    QList<int> matches;
    for (int i = 0; i < m_instances.size(); ++i) {
        if (instanceMatches(m_instances.at(i), terms)) matches.append(i);
    }
    if (!forceRebuild && m_searchActive && matches == m_searchMatches &&
        (matches.isEmpty() ? !m_searchEmpty->isHidden() : !m_searchRows.isEmpty())) {
        return;
    }
    const bool freezeUpdates = m_panel->isVisible();
    if (freezeUpdates) m_panel->setUpdatesEnabled(false);
    // 行可能正处在自己的 clicked 里，不能当场删。
    for (InstanceRow *row : std::as_const(m_searchRows)) {
        m_searchRowsLayout->removeWidget(row);
        row->hide();
        row->deleteLater();
    }
    m_searchRows.clear();
    m_searchMatches = matches;
    for (int i = 0; i < matches.size(); ++i) {
        const Instance &item = m_instances.at(matches.at(i));
        auto *row = new InstanceRow(m_searchRowsHost);
        row->setScale(m_scale);
        row->setObjectName(QStringLiteral("hudLocalSearchRow"));
        row->setInstance(item);
        row->setCurrent(item.id == m_currentId);
        connect(row, &QAbstractButton::clicked, this, [this, id = item.id]() {
            for (int m = 0; m < m_searchMatches.size(); ++m) {
                if (m_instances.at(m_searchMatches.at(m)).id == id) {
                    setSearchHighlight(m);
                    selectSearchResult();
                    return;
                }
            }
        });
        m_searchRowsLayout->addWidget(row);
        m_searchRows.append(row);
    }
    m_searchScroll->setVisible(!matches.isEmpty());
    m_searchScroll->setFixedHeight(qMin(int(matches.size()), kMaxVisibleRows) * px(kRowH));
    if (m_instances.isEmpty()) {
        m_searchEmpty->setText(QCoreApplication::translate("MainWindowUI", "暂无实例"));
    } else {
        m_searchEmpty->setText(tr("没有匹配的实例"));
    }
    m_searchEmpty->setVisible(matches.isEmpty());
    m_searchActive = true;
    setSearchHighlight(matches.isEmpty() ? -1 : 0);
    fitPanel();
    if (freezeUpdates) m_panel->setUpdatesEnabled(true);
}

void HudWindow::setSearchHighlight(int index) {
    m_searchHighlight = index >= 0 && index < m_searchRows.size() ? index : -1;
    for (int i = 0; i < m_searchRows.size(); ++i) {
        m_searchRows.at(i)->setKeyHot(i == m_searchHighlight);
    }
    if (m_searchHighlight >= 0) {
        m_searchScroll->ensureWidgetVisible(m_searchRows.at(m_searchHighlight), 0, 0);
    }
}

void HudWindow::moveSearchHighlight(int delta) {
    if (m_searchRows.isEmpty()) return;
    const int next = m_searchHighlight < 0
                         ? (delta > 0 ? 0 : int(m_searchRows.size()) - 1)
                         : qBound(0, m_searchHighlight + delta, int(m_searchRows.size()) - 1);
    setSearchHighlight(next);
}

void HudWindow::selectSearchResult() {
    if (m_searchHighlight < 0 || m_searchHighlight >= m_searchMatches.size()) return;
    const QString id = m_instances.at(m_searchMatches.at(m_searchHighlight)).id;
    if (id.isEmpty()) return;
    m_currentId = id;
    m_input->clear();  // 清空输入并收起结果，下一次输入重新开始
    hideSearchResults();
    syncState();
    emit instanceSelected(id);
}

void HudWindow::fitPanel() {
    bool prompt = false;
    // 浮层藏着时覆盖层的 isVisible() 恒为假，只能看它自己有没有被藏。
    if (!m_overlay->isHidden() && m_overlay->promptOpen()) {
        if (QWidget *card = m_overlay->promptCardWidget()) {
            prompt = true;
            if (m_watchedCard != card) {
                m_watchedCard = card;
                card->installEventFilter(this);
            }
            const int areaWidth = width() - 2 * px(kPanelPadding);
            const int hfw = (areaWidth > 0 && card->hasHeightForWidth())
                                ? card->heightForWidth(areaWidth)
                                : -1;
            m_overlayArea->setFixedHeight(hfw >= 0 ? hfw : card->sizeHint().height());
        }
    }
    const bool searching = m_searchActive;
    const bool conv = m_conv->hasContent() && !m_convCollapsed;
    const bool content = searching || conv || prompt || !m_failRow->isHidden();
    if (!content || !isVisible() || isMinimized()) {
        if (m_panel->isVisible() && isVisible() && !isMinimized()) {
            // 先趁子内容仍在场截取收起残影，再藏面板与子区域，避免先闪出一帧空面板。
            Popups::animateClose(m_panel, m_panel->above ? kPopupSlide : -kPopupSlide);
        }
        m_panel->hide();
        m_searchResults->hide();
        m_overlayArea->hide();
        m_conv->hide();
        settleBack();
        return;
    }
    m_overlayArea->setVisible(prompt);
    m_searchResults->setVisible(searching);
    m_conv->setVisible(conv);
    if (searching) {
        if (QLayout *searchLayout = m_searchResults->layout()) {
            searchLayout->invalidate();
            searchLayout->activate();
        }
        m_searchResults->updateGeometry();
    }
    if (conv) {
        // 浮层整块不超过 kPanelMaxHeight：先扣掉内边距和别的行，剩下的给对话（超出它自己滚）。
        int others = 0;
        const int padding = px(kPanelPadding);
        if (!m_failRow->isHidden()) others += m_failRow->sizeHint().height() + padding;
        if (prompt) others += m_overlayArea->height() + padding;
        m_conv->fitHeight(width() - 2 * padding, px(kPanelMaxHeight) - 2 * padding - others);
    }
    m_panel->layout()->invalidate();
    m_panel->layout()->activate();
    const int height = m_panel->layout()->sizeHint().height();
    nudgeInside(height);
    // 挂在输入条下方、隔一道缝；下方放不下才翻到上方。
    const QRect placed = PopupPlacement::around(geometry(), QSize(m_panel->width(), height), room(), true, px(6));
    m_panel->above = placed.top() < geometry().top();
    const bool appearing = !m_panel->isVisible();
    // 位置和大小一次落定：翻到上方时若先长高再挪，每次折行都会先往下长一帧再顶回去。
    // 固定高度要放到 setGeometry 之后设（先设会立刻 resize 一次）；这里先放开旧的高度限制，免得 setGeometry 被夹回旧高度。
    m_panel->setMinimumHeight(0);
    m_panel->setMaximumHeight(QWIDGETSIZE_MAX);
    m_panel->setGeometry(placed);
    m_panel->setFixedHeight(height);
    m_panel->show();
    m_panel->raise();
    if (appearing) Popups::animateOpen(m_panel, m_panel->above ? kPopupSlide : -kPopupSlide);
}

void HudWindow::queueFitPanel() {
    if (m_fitQueued) return;
    m_fitQueued = true;
    QTimer::singleShot(0, this, [this]() {
        m_fitQueued = false;
        fitPanel();
    });
}

void HudWindow::showAgentMessage(const AgentView::Message &message) { m_conv->upsertMessage(message); }

void HudWindow::showToolStatus(const QString &displayName, bool mutating, bool spelledOut) {
    m_conv->setToolStatus(displayName, mutating, spelledOut);
}

void HudWindow::showApproval(const QJsonObject &request) { m_conv->showApproval(request); }

void HudWindow::hideApproval() { m_conv->hideApproval(); }

void HudWindow::setAgentStreaming(bool streaming) { m_conv->setStreaming(streaming); }

void HudWindow::setInstallProgress(const QString &instanceName, const QString &step, int percent, bool waiting) {
    m_conv->setInstallProgress(instanceName, step, percent, waiting);
}

void HudWindow::setLaunchProgress(const QString &instanceName, const QString &step, int percent) {
    m_conv->setLaunchProgress(instanceName, step, percent);
}

void HudWindow::setLaunchResult(bool started, const QString &reason) { m_conv->setLaunchResult(started, reason); }

void HudWindow::showAgentFailure(const QString &reason) { m_conv->setFailed(reason); }

void HudWindow::setInstallCancelled() { m_conv->setInstallCancelled(); }

void HudWindow::setLaunchNeedsLogin(const QString &name) { m_conv->setLaunchNeedsLogin(name); }

void HudWindow::clearLaunchNeedsLogin() { m_conv->clearLaunchNeedsLogin(); }

void HudWindow::showNotice(const QString &text) { m_conv->showNotice(text); }

void HudWindow::resetConversation() {
    m_autoCollapse->stop();
    m_convCollapsed = false;
    m_conv->reset();
    fitPanel();
}

void HudWindow::showAnimated() {
    show();
    raise();
    activateWindow();
    if (!Anim::enabled()) return;
    const QPoint target = pos();
    auto *group = new QParallelAnimationGroup(this);
    auto *fade = new QPropertyAnimation(this, "windowOpacity", group);
    fade->setDuration(kOpenMs);
    fade->setStartValue(0.0);
    fade->setEndValue(1.0);
    fade->setEasingCurve(QEasingCurve::OutCubic);
    auto *rise = new QPropertyAnimation(this, "pos", group);
    rise->setDuration(kOpenMs);
    rise->setStartValue(target + QPoint(0, kOpenRise));
    rise->setEndValue(target);
    rise->setEasingCurve(QEasingCurve::OutCubic);
    group->addAnimation(fade);
    group->addAnimation(rise);
    setWindowOpacity(0.0);
    move(target + QPoint(0, kOpenRise));
    group->start(QAbstractAnimation::DeleteWhenStopped);
}

void HudWindow::fadeOut(const std::function<void()> &done) {
    collapseList();
    m_panel->hide();
    if (!Anim::enabled() || !isVisible()) {  // 关动效只在验证工程里
        if (done) done();
        return;
    }
    auto *fade = new QPropertyAnimation(this, "windowOpacity", this);
    fade->setDuration(kExitFadeMs);
    fade->setStartValue(windowOpacity());
    fade->setEndValue(0.0);
    connect(fade, &QPropertyAnimation::finished, this, [done]() {
        if (done) done();
    });
    fade->start(QAbstractAnimation::DeleteWhenStopped);
}

void HudWindow::paintEvent(QPaintEvent *) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);
    const QRectF r = QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5);
    paintGlass(p, r, r.height() / 2);
}

void HudWindow::paintGlass(QPainter &p, const QRectF &r, qreal radius) {
    // 全圆角胶囊，半透明玻璃面（#451 定的 c-translucent）：透得出桌面，不垫实底、不贴风景、不模糊。
    // 玻璃色原样（深色 α .74）放在浅色桌面上会发白、条上的浅色字发虚，所以底色压暗、透明度提到至少 .84。
    const Theme::Tokens t = Theme::tokens();
    QPainterPath capsule;
    capsule.addRoundedRect(r, radius, radius);
    QColor fill = t.glass.darker(Theme::isDark() ? 150 : 107);
    fill.setAlphaF(qMax(t.glass.alphaF(), 0.84f));
    p.fillPath(capsule, fill);
    QPainterPath inner;  // 内侧 1px 高光，玻璃的边
    inner.addRoundedRect(r.adjusted(1, 1, -1, -1), radius - 1, radius - 1);
    p.setPen(QPen(t.glassEdge, 1));
    p.setBrush(Qt::NoBrush);
    p.drawPath(inner);
    p.setPen(QPen(t.stroke, 1));
    p.drawPath(capsule);
}

void HudWindow::mousePressEvent(QMouseEvent *event) {
    // 空白处（布局缝、「Enter 发送」）按住拖窗。自己搬，不进系统移动过程，没有贴靠。
    if (event->button() == Qt::LeftButton) {
        m_dragging = true;
        m_dragMoved = false;
        m_dragOffset = event->globalPosition().toPoint() - pos();
        event->accept();
        return;
    }
    QWidget::mousePressEvent(event);
}

void HudWindow::mouseMoveEvent(QMouseEvent *event) {
    if (m_dragging && (event->buttons() & Qt::LeftButton)) {
        const QPoint to = event->globalPosition().toPoint() - m_dragOffset;
        if (to != pos()) {
            m_dragMoved = true;
            dragTo(to);
        }
        return;
    }
    QWidget::mouseMoveEvent(event);
}

void HudWindow::mouseReleaseEvent(QMouseEvent *event) {
    if (m_dragging && m_dragMoved) finishDrag();
    m_dragging = false;
    m_dragMoved = false;
    QWidget::mouseReleaseEvent(event);
}

void HudWindow::dragTo(QPoint to) {
    m_nudged = false;  // 用户自己摆的位置就是新的原处
    if (m_inGame) {
        const QRect box(to, size());
        to = HudScale::keepInside(box, HudScale::roomFor(box, m_gameBounds)).topLeft();
    }
    move(to);
}

void HudWindow::finishDrag() {
    if (m_inGame) {
        emit gameDragFinished();
        return;
    }
    const QRect sized = capsuleAt(anchor());
    if (sized.size() != size()) {  // 换了一块屏幕：换成它的大小，放大后别伸出去
        const QRect box = HudScale::keepInside(sized, HudScale::screenOf(sized).available);
        setAnchor(QPoint(box.left() + box.width() / 2, box.top() + box.height()));
    }
    emit dragFinished();
}

void HudWindow::closeEvent(QCloseEvent *event) {
    // 任务栏右键「关闭窗口」/ Alt+F4：窗口自己不关，交给 MainWindow 那条 close()（需要确认时它会展开）。
    event->ignore();
    emit closeRequested();
}

void HudWindow::keyPressEvent(QKeyEvent *event) {
    if (event->key() == Qt::Key_Down && event->modifiers() == Qt::AltModifier) {
        expandList();
        return;
    }
    QWidget::keyPressEvent(event);
}

void HudWindow::wheelEvent(QWheelEvent *event) {
    if (!m_inGame || !HudScale::zoomGame(event)) QWidget::wheelEvent(event);
}

void HudWindow::moveEvent(QMoveEvent *event) {
    QWidget::moveEvent(event);
    if (m_panel->isVisible()) fitPanel();  // 拖窗时浮层跟着走
}

void HudWindow::showEvent(QShowEvent *event) {
    QWidget::showEvent(event);
    QTimer::singleShot(0, this, [this]() { fitPanel(); });
}

void HudWindow::hideEvent(QHideEvent *event) {
    QWidget::hideEvent(event);
    collapseList();
    m_panel->hide();
}

void HudWindow::changeEvent(QEvent *event) {
    QWidget::changeEvent(event);
    if (event->type() == QEvent::WindowStateChange) {
        if (isMinimized()) collapseList();
        fitPanel();
    }
}

bool HudWindow::eventFilter(QObject *watched, QEvent *event) {
    const QEvent::Type type = event->type();
    if (type == QEvent::Wheel && m_inGame && watched != m_input && HudScale::zoomGame(static_cast<QWheelEvent *>(event))) return true;
    if (watched == m_brand) {
        // 品牌标：单击 = 打开完整界面；按住拖过一小段 = 拖窗。
        auto *me = static_cast<QMouseEvent *>(event);
        if (type == QEvent::MouseButtonPress && me->button() == Qt::LeftButton) {
            m_brandPressAt = me->globalPosition().toPoint();
            m_brandDragging = false;
        } else if (type == QEvent::MouseMove && (me->buttons() & Qt::LeftButton)) {
            const QPoint at = me->globalPosition().toPoint();
            if (!m_brandDragging && (at - m_brandPressAt).manhattanLength() >= QApplication::startDragDistance()) {
                m_brandDragging = true;
                m_brand->setDown(false);  // 这一下不再算单击
                m_dragOffset = m_brandPressAt - pos();
            }
            if (m_brandDragging) {
                dragTo(at - m_dragOffset);
                return true;
            }
        } else if (type == QEvent::MouseButtonRelease && m_brandDragging) {
            m_brandDragging = false;
            finishDrag();
            return true;
        }
        return false;
    }
    if (watched == m_input) {
        if (!m_configured) {
            // 未配置 API：输入框是本地实例搜索框。↑↓ 在命中项里挪，回车只设为当前实例（不启动，启动点 ▷）。
            if (type == QEvent::KeyPress) {
                const auto *key = static_cast<QKeyEvent *>(event);
                if (key->modifiers() == Qt::NoModifier || key->modifiers() == Qt::KeypadModifier) {
                    if (key->key() == Qt::Key_Up) {
                        moveSearchHighlight(-1);
                        return true;
                    }
                    if (key->key() == Qt::Key_Down) {
                        moveSearchHighlight(1);
                        return true;
                    }
                    if (key->key() == Qt::Key_Return || key->key() == Qt::Key_Enter) {
                        selectSearchResult();
                        return true;
                    }
                    if (key->key() == Qt::Key_Escape) {
                        if (m_input->text().isEmpty()) hideSearchResults();
                        else m_input->clear();
                        return true;
                    }
                }
            }
            return false;
        }
        if (type == QEvent::KeyPress) {
            const int key = static_cast<QKeyEvent *>(event)->key();
            if (key == Qt::Key_Return || key == Qt::Key_Enter) {
                const QString text = m_input->text().trimmed();
                if (text.isEmpty()) return true;
                if (stopMode()) return true;  // 正在想或等确认：不发送，输入框里的字原样留着
                m_conv->beginTurn();
                m_convCollapsed = false;
                refreshAutoCollapse();
                m_input->clear();
                queueFitPanel();  // 上一段走完时 beginTurn 清了浮层
                emit submitted(text);
                return true;
            }
            if (key == Qt::Key_Escape && m_input->text().isEmpty()) {
                if (m_conv->state() == HudAgentState::Confirming) {
                    m_conv->answerApproval(false);  // 等确认时 Esc = 取消
                } else if (!m_convCollapsed && m_conv->hasContent()) {
                    m_convCollapsed = true;  // 只收起浮层，正在跑的请求不动
                    m_autoCollapse->stop();
                    fitPanel();
                }
                return true;
            }
        }
        return false;
    }
    if (watched == m_popup) {
        if (type == QEvent::Hide) {
            m_chip->setOpen(false);
            QTimer::singleShot(0, this, [this]() { settleBack(); });
        } else if (type == QEvent::KeyPress) {
            const int highlight = m_popup->property("hudHighlight").toInt();
            const auto move = [this, highlight](int step) {
                if (m_rows.isEmpty()) return;
                const int next = qBound(0, highlight + step, int(m_rows.size()) - 1);
                m_popup->setProperty("hudHighlight", next);
                for (int i = 0; i < m_rows.size(); ++i) m_rows.at(i)->setKeyHot(i == next);
                m_scroll->ensureWidgetVisible(m_rows.at(next), 0, 0);
            };
            // 第 0 行贴着输入条：列表在上方时往上 = 序号加一，在下方时往下 = 序号加一。
            const int up = m_popup->above ? 1 : -1;
            switch (static_cast<QKeyEvent *>(event)->key()) {
            case Qt::Key_Up: move(up); return true;
            case Qt::Key_Down: move(-up); return true;
            case Qt::Key_Return:
            case Qt::Key_Enter:
            case Qt::Key_Space: pick(highlight); return true;
            case Qt::Key_Escape: collapseList(); return true;
            default: return false;
            }
        }
        return false;
    }
    if (watched == m_panel) {
        if (type == QEvent::Enter) {
            m_panelHovered = true;
            m_autoCollapse->stop();
        } else if (type == QEvent::Leave) {
            m_panelHovered = false;
            refreshAutoCollapse();
        } else if (type == QEvent::Hide) {
            m_panelHovered = false;
        }
        return false;
    }
    // 浮层藏着时覆盖层露面只收到 ShowToParent（收不到 Show）。
    if ((watched == m_overlay && (type == QEvent::ShowToParent || type == QEvent::HideToParent)) ||
        (watched == m_watchedCard && type == QEvent::LayoutRequest)) {
        // 调用方 openPrompt() 之后才往卡片里填内容：下一拍再量。
        QTimer::singleShot(0, this, [this]() { fitPanel(); });
    }
    // 确认卡的预览框晚一拍才定下高度：跟着重量一次，不然多出来的高度会把上面那句话撑高。
    if (watched == m_conv->approvalCard() && type == QEvent::LayoutRequest) queueFitPanel();
    return QWidget::eventFilter(watched, event);
}
