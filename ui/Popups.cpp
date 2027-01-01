/**
 * @file Popups.cpp
 * @brief 浮层那一套（tooltip / 下拉弹层 / 菜单）的实现在这里，对外只有 `Popups.hpp` 那几个口子。
 *
 * 这一层**不碰窗口**：`Glass` 那一份失焦磨砂、`WindowChrome` 的边框 / 圆角都不归这里管。
 * 浮层自己的圆角由 `paintSurface()` 画；DWM 只用来关掉系统边框和系统圆角，免得
 * 两套圆角半径叠在一起，在圆角外侧露出一圈没画过的系统背板。
 */

#include "Popups.hpp"
#include "MainWindowPageLayout.hpp"

#include "Animations.hpp"
#include "ElidedLabel.hpp"
#include "GlassPopover.hpp"
#include "Theme.hpp"
#include "VersionIcons.hpp"
#include "WindowEdge.hpp"

#include <QAbstractButton>
#include <QAbstractItemView>
#include <QAction>
#include <QApplication>
#include <QBoxLayout>
#include <QComboBox>
#include <QCursor>
#include <QDateTime>
#include <QEasingCurve>
#include <QFrame>
#include <QGraphicsOpacityEffect>
#include <QGuiApplication>
#include <QHelpEvent>
#include <QHoverEvent>
#include <QKeyEvent>
#include <QLineEdit>
#include <QListView>
#include <QLinearGradient>
#include <QMenu>
#include <QMouseEvent>
#include <QPainter>
#include <QParallelAnimationGroup>
#include <QPersistentModelIndex>
#include <QPixmap>
#include <QPointer>
#include <QPropertyAnimation>
#include <QScreen>
#include <QScrollBar>
#include <QStyledItemDelegate>
#include <QStyleOptionViewItem>
#include <QTextLayout>
#include <QTextOption>
#include <QTimer>
#include <QToolButton>
#include <QVariantAnimation>
#include <QWindow>
#include <QtMath>

#include <cstring>

// Linux 移植：此分支只在 Windows 目标或指定的 Windows 工具链启用。
#ifdef Q_OS_WIN
#  include <windows.h>
#endif

namespace {

// 规格（`.tongxi/设计稿/r2`，tokens-r2 §3 / §6）
constexpr qreal kTooltipRadius = 8;                       // 提示比弹层小一号
constexpr qreal kPopupRadius = GlassPopover::kRadius;     // 14：和窗口里那些浮层卡片同一个圆角
constexpr int kPopupFadeMs = Popups::openDurationMs();    // 150ms：统一弹层打开淡入时长
constexpr int kPopupCloseMs = Popups::closeDurationMs();  // 120ms：统一弹层收起淡出时长
constexpr int kPopupSlidePx = Popups::slideDistancePx();  // 6px：统一弹层轻滑距
constexpr int kPopupPadding = 6;        // 弹层内边距
constexpr int kTooltipDelayMs = 500;    // 停 500ms 才出
constexpr int kTooltipFadeMs = 120;     // 淡入时长（只动透明度）
constexpr int kTooltipWakeMs = 1000;    // 收起后 1 秒内换到相邻控件：不等，立刻出
constexpr int kTooltipSwapMs = 120;     // 离开后延这么久才真收：紧挨着的两格之间挪过去时提示原地换字、不闪
constexpr int kTooltipMaxTextWidth = 420;  // 正文最宽 420：到了就换行，字少时框跟着变窄（框高只随行数走）
constexpr QPoint kTooltipCursorOffset(14, 22);  // 落在鼠标右下方，错开指针本身
constexpr int kRowHeight = 30;          // 下拉项高：照 PCL 那种紧凑（它 26），本仓正文 14px 留够点中的余地
constexpr int kPopupGap = 4;            // 弹层顶边离框底边多远（挂在框正下方，不盖框）
constexpr int kItemTextInset = 12;      // 项里文字左右各让出多少（paint 里 box 缩 4 + 文字缩 8）
constexpr int kMaxVisibleItems = 8;     // 最多露 8 项，超出在弹层里滚
constexpr int kSearchAfterItems = 15;   // 超过这么多项，顶部加搜索框
constexpr int kThumbFadeMs = 600;       // 细条停 600ms 淡出
constexpr int kFadeEdgePx = 16;         // 上下渐隐那一条的高度
constexpr int kShadowSpread = 18;       // 浮层阴影向四周铺开的宽度
constexpr int kShadowDropY = 4;         // 阴影整体下移

// ---------------------------------------------------------------------------
// 浮层自己的 DWM 窗口样式：去掉系统边框，关掉系统圆角（圆角由 paintSurface 自绘）
// ---------------------------------------------------------------------------

void applyPopupDwmStyle(QWidget *popup) {
#ifdef Q_OS_WIN
    if (QGuiApplication::platformName() != QLatin1String("windows")) {
        return;  // offscreen 那类平台给的 winId 不是真 HWND
    }
    // 不直接链 dwmapi：这个文件也被验证工程编，它们各自只链了 Qt。取一次函数指针就够，
    // 系统没有这幅 API（Win10 以前）就静默跳过，只留下自绘那层玻璃。
    static HMODULE dwm = LoadLibraryW(L"dwmapi.dll");
    if (dwm == nullptr) {
        return;
    }
    using SetAttribute = HRESULT(WINAPI *)(HWND, DWORD, LPCVOID, DWORD);
    // `reinterpret_cast` 直接从 FARPROC 转函数指针会被 `-Wcast-function-type` 拦下（产品那份
    // 把警告当错误），走一趟 memcpy 把函数指针的位原样搬过来。
    static SetAttribute setAttribute = [](HMODULE module) -> SetAttribute {
        SetAttribute fn = nullptr;
        if (module != nullptr) {
            FARPROC raw = GetProcAddress(module, "DwmSetWindowAttribute");
            std::memcpy(&fn, &raw, sizeof(fn));
        }
        return fn;
    }(dwm);
    if (setAttribute == nullptr) {
        return;
    }
    const HWND hwnd = reinterpret_cast<HWND>(popup->winId());
    if (hwnd == nullptr) {
        return;
    }
    // 浮层自己画 14px 圆角；DWM 再套一层 8px 圆角并铺系统背板时，两套圆角之间会露出
    // 一条月牙形系统背板/边框，深色主题叠在浅色系统上就是白弧。这里不让 DWM 管圆角，
    // 也不给浮层挂系统背板；面全部由 paintSurface() 自绘（本来就是不透明的页底色 + 玻璃）。
    const BOOL dark = Theme::tokens().page.lightness() < 128 ? TRUE : FALSE;
    setAttribute(hwnd, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dark, sizeof(dark));
    const int noRound = 1;  // DWMWCP_DONOTROUND
    setAttribute(hwnd, 33 /* DWMWA_WINDOW_CORNER_PREFERENCE */, &noRound, sizeof(noRound));
    if (WindowEdge::enabled()) {
        const COLORREF none = 0xFFFFFFFEu;  // DWMWA_COLOR_NONE
        setAttribute(hwnd, 34 /* DWMWA_BORDER_COLOR */, &none, sizeof(none));
    }
#else
    Q_UNUSED(popup);
#endif
}

// ---------------------------------------------------------------------------
// 淡入（+ 位移）：`Anim::enabled()` 关着时直接落到位
// ---------------------------------------------------------------------------

/// @return 位移那一条动画（没有位移 / 动效关着时为空），调用方要知道"还在滑"时用。
QPropertyAnimation *fadeIn(QWidget *widget, int ms, int risePixels) {
    if (widget == nullptr) {
        return nullptr;
    }
    if (!Anim::enabled()) {
        widget->setWindowOpacity(1.0);
        return nullptr;
    }
    const QPoint target = widget->pos();
    widget->setWindowOpacity(0.0);
    auto *fade = new QPropertyAnimation(widget, "windowOpacity", widget);
    fade->setDuration(ms);
    fade->setStartValue(0.0);
    fade->setEndValue(1.0);
    fade->setEasingCurve(QEasingCurve::OutCubic);
    fade->start(QAbstractAnimation::DeleteWhenStopped);
    if (risePixels == 0) {
        return nullptr;
    }
    widget->move(target + QPoint(0, risePixels));
    auto *slide = new QPropertyAnimation(widget, "pos", widget);
    slide->setDuration(ms);
    slide->setStartValue(widget->pos());
    slide->setEndValue(target);
    slide->setEasingCurve(QEasingCurve::OutCubic);
    slide->start(QAbstractAnimation::DeleteWhenStopped);
    return slide;
}

// ---------------------------------------------------------------------------
// 浮层阴影：Windows 给 `Qt::Popup` 顶层窗画的原生阴影（`CS_DROPSHADOW`）只会按矩形铺，
// 圆角外面露出一圈方的。原生那条在 `preparePopup()` 里关掉，换成这里一块跟圆角同形的柔和阴影：
// 一个点击穿透的透明顶层窗，叠在浮层正后方，跟着它走（位置 / 大小 / 显示 / 隐藏）。
// ---------------------------------------------------------------------------

class PopupShadow : public QWidget {
public:
    PopupShadow()
        : QWidget(nullptr, Qt::Tool | Qt::FramelessWindowHint | Qt::NoDropShadowWindowHint |
                               Qt::WindowTransparentForInput | Qt::WindowDoesNotAcceptFocus) {
        setObjectName(QStringLiteral("wtfmlPopupShadow"));
        setAttribute(Qt::WA_TranslucentBackground, true);
        setAttribute(Qt::WA_ShowWithoutActivating, true);
        setAttribute(Qt::WA_TransparentForMouseEvents, true);
        setFocusPolicy(Qt::NoFocus);
    }

protected:
    void paintEvent(QPaintEvent *) override {
        // 深色页上阴影要更浓才看得出来。
        const int peak = Theme::tokens().page.lightness() < 128 ? 120 : 52;
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing, true);
        painter.setCompositionMode(QPainter::CompositionMode_Source);
        // 阴影本体 = 浮层的矩形整体下移 kShadowDropY；贴边处最浓（大半被浮层盖住），向外按三次方淡出。
        const QRectF core = QRectF(rect()).adjusted(kShadowSpread, kShadowSpread + kShadowDropY, -kShadowSpread,
                                                    -kShadowSpread + kShadowDropY);
        for (int i = kShadowSpread; i >= 0; --i) {
            const qreal fall = 1.0 - qreal(i) / kShadowSpread;
            painter.setPen(Qt::NoPen);
            painter.setBrush(QColor(0, 0, 0, qRound(peak * fall * fall * fall)));
            const QRectF ring = core.adjusted(-i, -i, i, i);
            painter.drawRoundedRect(ring, kPopupRadius + i, kPopupRadius + i);
        }
    }
};

/// 挂在浮层上：浮层上屏就把阴影窗叠到它后面，之后跟着挪、跟着缩，藏起来就一起藏。
class PopupShadowFollower : public QObject {
public:
    explicit PopupShadowFollower(QWidget *popup) : QObject(popup), m_popup(popup) {
        setObjectName(QStringLiteral("wtfmlPopupShadowFollower"));
        popup->installEventFilter(this);
    }

    ~PopupShadowFollower() override { delete m_shadow; }

protected:
    bool eventFilter(QObject *watched, QEvent *event) override {
        if (watched != m_popup) {
            return false;
        }
        switch (event->type()) {
        case QEvent::Show:
            sync();
            // Qt 在 Show 之后才把浮层摆到最上面：再排一拍把阴影压回它后面。
            QTimer::singleShot(0, this, [this] { sync(); });
            break;
        case QEvent::Move:
        case QEvent::Resize:
            if (m_popup->isVisible()) {
                sync();
            }
            break;
        case QEvent::Hide:
        case QEvent::Close:
            hideShadow();
            break;
        default:
            break;
        }
        return false;
    }

private:
    void hideShadow() {
        if (m_shadow == nullptr || !m_shadow->isVisible()) {
            return;
        }
        if (!Anim::enabled()) {
            m_shadow->hide();
            return;
        }
        if (!m_hideAnim.isNull()) {
            m_hideAnim->stop();
            m_hideAnim->deleteLater();
        }
        auto *fade = new QPropertyAnimation(m_shadow, "windowOpacity", m_shadow);
        fade->setDuration(kPopupCloseMs);
        fade->setStartValue(m_shadow->windowOpacity());
        fade->setEndValue(0.0);
        fade->setEasingCurve(QEasingCurve::OutCubic);
        QObject::connect(fade, &QPropertyAnimation::finished, m_shadow, [shadow = QPointer<PopupShadow>(m_shadow)] {
            if (!shadow.isNull()) {
                shadow->hide();
                shadow->setWindowOpacity(1.0);
            }
        });
        m_hideAnim = fade;
        fade->start(QAbstractAnimation::DeleteWhenStopped);
    }

    void sync() {
        if (m_popup.isNull() || !m_popup->isVisible()) {
            return;
        }
        if (m_shadow == nullptr) {
            m_shadow = new PopupShadow;
        }
        if (!m_hideAnim.isNull()) {
            m_hideAnim->stop();
            m_hideAnim->deleteLater();
            m_shadow->setWindowOpacity(1.0);
        }
        const QRect target = m_popup->geometry().adjusted(-kShadowSpread, -kShadowSpread, kShadowSpread, kShadowSpread);
        if (m_shadow->geometry() != target) {
            m_shadow->setGeometry(target);
        }
        const bool fresh = !m_shadow->isVisible();
        if (fresh) {
            m_shadow->show();
            fadeIn(m_shadow, kPopupFadeMs, 0);  // 和浮层同一个淡入时长
        }
// Linux 移植：此分支只在 Windows 目标或指定的 Windows 工具链启用。
#ifdef Q_OS_WIN
        // 叠在浮层正后方：插在它后面，不抢焦点、不动位置。
        const HWND top = reinterpret_cast<HWND>(m_popup->winId());
        const HWND under = reinterpret_cast<HWND>(m_shadow->winId());
        if (top != nullptr && under != nullptr) {
            SetWindowPos(under, top, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        }
#endif
    }

    QPointer<QWidget> m_popup;
    PopupShadow *m_shadow = nullptr;
    QPointer<QPropertyAnimation> m_hideAnim;
};

// ---------------------------------------------------------------------------
// tooltip：自己画的一条（系统那个黄底方角气泡不再出现）
// ---------------------------------------------------------------------------

class TooltipBubble : public QWidget {
public:
    TooltipBubble()
        : QWidget(nullptr, Qt::ToolTip | Qt::FramelessWindowHint | Qt::NoDropShadowWindowHint |
                               Qt::WindowTransparentForInput) {
        setObjectName(QStringLiteral("wtfmlTooltip"));
        Popups::preparePopup(this);
        setAttribute(Qt::WA_ShowWithoutActivating);
        setAttribute(Qt::WA_TransparentForMouseEvents);
        setFocusPolicy(Qt::NoFocus);
        setFont(Theme::textFont(font(), Theme::TextRole::Caption));
    }

    /// @p maxWidth 正文最宽多少（已按屏幕可用区收过）；一行放不下就按词换行，仅单个超宽词/路径在词内断开。
    void setBody(const QString &text, int maxWidth) {
        m_text = text;
        QString normalized = text;
        normalized.replace(QLatin1String("\r\n"), QLatin1String("\n"));
        normalized.replace(QLatin1Char('\n'), QChar::LineSeparator);

        m_layout.setText(normalized);
        m_layout.setFont(font());
        QTextOption option(Qt::AlignLeft);
        option.setWrapMode(QTextOption::WrapAtWordBoundaryOrAnywhere);
        m_layout.setTextOption(option);

        const qreal leading = qMax<qreal>(0.0, QFontMetricsF(font()).leading());
        qreal maxLineWidth = 0.0;
        qreal y = 0.0;
        QStringList wrappedLines;
        m_layout.beginLayout();
        for (int lineIndex = 0;; ++lineIndex) {
            QTextLine line = m_layout.createLine();
            if (!line.isValid()) {
                break;
            }
            line.setLineWidth(maxWidth);
            if (lineIndex > 0) {
                y += leading;
            }
            line.setPosition(QPointF(0.0, y));
            maxLineWidth = qMax(maxLineWidth, line.naturalTextWidth());
            y += line.height();
            wrappedLines.append(normalized.mid(line.textStart(), line.textLength()).trimmed());
        }
        m_layout.endLayout();

        m_contentHeight = y;
        setProperty("wrappedLines", wrappedLines);
        const int boxWidth = qBound(1, qCeil(maxLineWidth) + 1, maxWidth);
        const int boxHeight = qMax(1, qCeil(y));
        resize(boxWidth + 20, boxHeight + 12);  // 内边距 10 / 6
        // 等尺寸换字时（例如连续两条折成 2 行、同尺寸的简介）resize() 是空操作，
        // 不会自动发 PaintEvent；必须显式 update()，否则屏幕仍停留在上一项的旧位图。
        update();
    }

    QString body() const { return m_text; }

    /// 淡入。**只动透明度，不动位置**：提示的位置由鼠标说了算（`moveTooltipTo()` 鼠标一动就挪），
    /// 再叠一段位移动画就是两处抢同一个坐标 —— 屏幕上就是提示在抖。
    void fadeIn(int ms) {
        stopFade();
        if (!Anim::enabled()) {
            return;
        }
        setWindowOpacity(0.0);
        auto *fade = new QPropertyAnimation(this, "windowOpacity", this);
        fade->setDuration(ms);
        fade->setStartValue(0.0);
        fade->setEndValue(1.0);
        fade->setEasingCurve(QEasingCurve::OutCubic);
        m_fade = fade;
        fade->start(QAbstractAnimation::DeleteWhenStopped);
    }

    /// 把还在跑的那段淡入停掉、透明度落回 1。
    ///
    /// 收起来又立刻弹出来（相邻控件之间来回）的时候，不停上一段就是两段动画同时写
    /// `windowOpacity`，透明度来回跳。
    void stopFade() {
        if (!m_fade.isNull()) {
            m_fade->stop();
            m_fade.clear();
        }
        setWindowOpacity(1.0);
    }

protected:
    void paintEvent(QPaintEvent *) override {
        QPainter painter(this);
        Popups::paintSurface(painter, QRectF(rect()), kTooltipRadius);
        painter.setPen(Theme::tokens().text);
        const qreal topOffset = qMax<qreal>(6.0, (height() - m_contentHeight) / 2.0);
        m_layout.draw(&painter, QPointF(10.0, topOffset));
    }

private:
    QString m_text;
    QTextLayout m_layout;
    qreal m_contentHeight = 0.0;
    QPointer<QPropertyAnimation> m_fade;
};

TooltipBubble *bubble() {
    // 应用活多久它活多久（`Qt::ToolTip` 顶层窗口，没有父级）。
    static TooltipBubble *instance = new TooltipBubble;
    return instance;
}

/// 屏幕可用区：鼠标所在那块屏（没有就主屏）。
QRect tooltipScreenArea(const QPoint &cursor) {
    QScreen *screen = QGuiApplication::screenAt(cursor);
    if (screen == nullptr) {
        screen = QGuiApplication::primaryScreen();
    }
    return screen != nullptr ? screen->availableGeometry() : QRect(0, 0, 1920, 1080);
}

/// 落在鼠标右下方；右边放不下翻到鼠标左边，下边放不下翻到鼠标上边，最后收进可用区。
QPoint placeNearCursor(const QSize &size, const QPoint &cursor) {
    const QRect available = tooltipScreenArea(cursor);
    QPoint target = cursor + kTooltipCursorOffset;
    if (target.x() + size.width() > available.right() - 4) {
        target.setX(cursor.x() - kTooltipCursorOffset.x() - size.width());
    }
    if (target.y() + size.height() > available.bottom() - 4) {
        target.setY(cursor.y() - 8 - size.height());
    }
    target.setX(qBound(available.left() + 4, target.x(), qMax(available.left() + 4, available.right() - size.width() - 4)));
    target.setY(qBound(available.top() + 4, target.y(), qMax(available.top() + 4, available.bottom() - size.height() - 4)));
    return target;
}

/// 这一格是不是“只认画出来的那截字”。`ElidedLabel` 常比文字宽得多（页头那行路径就吃满
/// 整行），提示挂在整个控件上的话，鼠标落在右边空白处也会弹全文。
///
/// NOTE: 用 `dynamic_cast` 而不是 `qobject_cast`：`ElidedLabel` 是纯头文件里的类，没有
/// `Q_OBJECT`（给头文件里的类挂它就得把 moc 产物拖进每一个包含者）。
bool isTextHitWidget(const QWidget *widget) {
    return dynamic_cast<const ElidedLabel *>(widget) != nullptr;
}

/// @p globalPos（鼠标 / 事件给的那个全局坐标）落的地方该不该出提示。
bool hitsTip(const QWidget *widget, const QPoint &globalPos) {
    const auto *label = dynamic_cast<const ElidedLabel *>(widget);
    if (label == nullptr) {
        return true;
    }
    return label->textRect().contains(label->mapFromGlobal(globalPos));
}

// ---------------------------------------------------------------------------
// tooltip 的调度：进控件 500ms 才出、离开后延一拍收、1 秒内换到相邻控件不等
// ---------------------------------------------------------------------------

class TooltipDriver;
QPointer<TooltipDriver> g_tooltipDriver;

class TooltipDriver : public QObject {
public:
    explicit TooltipDriver(QApplication &app) : QObject(&app) {
        setObjectName(QStringLiteral("wtfmlTooltipDriver"));
        g_tooltipDriver = this;
        app.installEventFilter(this);
        m_delay.setSingleShot(true);
        m_delay.setInterval(kTooltipDelayMs);
        QObject::connect(&m_delay, &QTimer::timeout, this, [this] {
            if (m_pending.isNull()) {
                return;
            }
            if (!m_pendingView.isNull()) {
                if (!m_pendingView->isVisible() || !m_pendingView->viewport()->isVisible()) {
                    return;
                }
                const QModelIndex current = m_hasPendingPos
                    ? m_pendingView->indexAt(m_pendingViewportPos)
                    : QModelIndex(m_pendingIndex);
                if (!current.isValid()) {
                    return;
                }
                const QString text = current.data(Qt::ToolTipRole).toString();
                if (text.isEmpty()) {
                    return;
                }
                const QPoint globalPos = m_hasPendingPos ? m_pendingGlobalPos : QCursor::pos();
                showItemTip(m_pendingView.data(), current, text, globalPos);
                return;
            }
            // 等的这 500ms 里鼠标可能已经挪开了（挪到文字之外）：那一刻再量一次。
            if (!hitsTip(m_pending.data(), QCursor::pos())) {
                return;
            }
            Popups::showTooltip(m_pending->toolTip(), QCursor::pos(), m_pending.data());
        });
        m_hideGuard.setSingleShot(true);
        m_hideGuard.setInterval(kTooltipSwapMs);
        QObject::connect(&m_hideGuard, &QTimer::timeout, this, [this] { hideNow(); });
    }

    /// 供 `Popups::showTooltip()` 登记当前气泡归属的视图条目（包括代理在 helpEvent 里直接弹出的）。
    void noteShown(const QWidget *anchor, const QPoint &globalPos) {
        QAbstractItemView *view = itemViewFor(const_cast<QWidget *>(anchor));
        if (view != nullptr && view->viewport() != nullptr) {
            m_activeView = view;
            m_activeIndex = view->indexAt(view->viewport()->mapFromGlobal(globalPos));
            watchActiveView(view);
        } else {
            noteHidden();
        }
    }

    void noteHidden() {
        watchActiveView(nullptr);
        m_activeView.clear();
        m_activeIndex = QPersistentModelIndex();
    }

protected:
    bool eventFilter(QObject *watched, QEvent *event) override {
        switch (event->type()) {
        case QEvent::HoverMove: {
            auto *widget = qobject_cast<QWidget *>(watched);
            if (widget == nullptr || !widget->isVisible() || widget == bubble()) {
                return false;
            }
            if (QAbstractItemView *view = itemViewFor(widget)) {
                auto *hover = static_cast<QHoverEvent *>(event);
                const QPoint localPos = hover->position().toPoint();
                handleItemViewHover(view, widget, localPos, widget->mapToGlobal(localPos));
            }
            return false;
        }
        case QEvent::Enter:
        case QEvent::MouseMove: {
            auto *widget = qobject_cast<QWidget *>(watched);
            if (widget == nullptr || !widget->isVisible() || widget == bubble()) {
                return false;
            }
            if (QAbstractItemView *view = itemViewFor(widget)) {
                if (event->type() == QEvent::MouseMove) {
                    auto *mouse = static_cast<QMouseEvent *>(event);
                    handleItemViewHover(view, widget, mouse->position().toPoint(),
                                        mouse->globalPosition().toPoint());
                } else if (view->viewport() != nullptr) {
                    const QPoint globalPos = QCursor::pos();
                    const QPoint vpPos = view->viewport()->mapFromGlobal(globalPos);
                    if (view->viewport()->rect().contains(vpPos)) {
                        handleItemViewHover(view, view->viewport(), vpPos, globalPos);
                    }
                }
                return false;
            }
            // 提示亮着时跟着鼠标走（只挪位置，文字不变）：停在哪就出现在哪。
            if (bubble()->isVisible()) {
                Popups::moveTooltipTo(QCursor::pos());
            }
            if (event->type() == QEvent::MouseMove && !isTextHitWidget(widget)) {
                return false;  // 普通控件：进 / 出由 Enter / Leave 说，鼠标动不该另起一次计时
            }
            const QString text = widget->toolTip();
            if (text.isEmpty() || Popups::isTextButton(widget)) {
                return false;  // 文字按钮不出提示（按 text() 判，见 `isTextButton`）
            }
            if (!hitsTip(widget, QCursor::pos())) {
                // 落在画出来的那截字之外：这一格现在不算悬停（等着的计时也作废）。
                clearPending();
                hideSoon();
                return false;
            }
            if (event->type() == QEvent::MouseMove && m_pending == widget) {
                return false;  // 已经在这颗上等着了：别把 500ms 从头再数一遍
            }
            clearPending();
            m_pending = widget;
            m_hideGuard.stop();
            if (bubble()->isVisible() ||
                QDateTime::currentMSecsSinceEpoch() - m_lastHideMs < kTooltipWakeMs) {
                Popups::showTooltip(text, QCursor::pos(), widget);  // 换到相邻控件：不等，原地换字
            } else {
                m_delay.start();
            }
            return false;
        }
        case QEvent::ToolTip: {
            // 系统那条气泡**一律不出**：文字按钮没有提示，别的一律换成自绘那一条。
            auto *widget = qobject_cast<QWidget *>(watched);
            if (widget == nullptr) {
                return false;
            }
            if (Popups::isTextButton(widget)) {
                return true;
            }
            auto *help = static_cast<QHelpEvent *>(event);
            QAbstractItemView *view = itemViewFor(widget);
            const QModelIndex itemIndex = view != nullptr
                ? view->indexAt(viewportPosFor(view, widget, help->pos()))
                : QModelIndex();
            const QString text = view != nullptr
                ? (itemIndex.isValid() ? itemIndex.data(Qt::ToolTipRole).toString() : QString())
                : widget->toolTip();
            if (text.isEmpty()) {
                if (view != nullptr && bubble()->isVisible() && m_activeView == view &&
                    itemIndex != m_activeIndex) {
                    clearPending();
                    hideNow();
                }
                return false;  // 条目自带的提示由代理自己叫 `showTooltip()`，这里别抢
            }
            if (!hitsTip(widget, help->globalPos())) {
                return true;  // 落在文字之外：吃掉，不出
            }
            m_delay.stop();
            m_hideGuard.stop();
            m_pending = view != nullptr ? view->viewport() : widget;
            // 位置只看鼠标：`help->globalPos()` 是 Qt 起计时那一刻的坐标，鼠标早挪走了，
            // 照它摆就是提示往回跳一下。
            if (view != nullptr) {
                m_pendingView = view;
                m_pendingIndex = itemIndex;
                m_pendingViewportPos = viewportPosFor(view, widget, help->pos());
                m_pendingGlobalPos = help->globalPos();
                m_hasPendingPos = true;
                showItemTip(view, itemIndex, text, QCursor::pos());
            } else {
                m_pendingView.clear();
                m_pendingIndex = QPersistentModelIndex();
                m_hasPendingPos = false;
                Popups::showTooltip(text, QCursor::pos(), widget);
            }
            return true;
        }
        case QEvent::Leave:
        case QEvent::HoverLeave: {
            clearPending();
            auto *widget = qobject_cast<QWidget *>(watched);
            if (QAbstractItemView *view = itemViewFor(widget);
                view != nullptr && m_activeView == view) {
                hideNow();  // 移出列表视口立刻清空条目描述，不留残影
            } else {
                hideSoon();  // 延一拍：从这一格挪到紧挨着的那一格时，提示原地换字、不收起重弹
            }
            return false;
        }
        case QEvent::Hide:
            if (watched == bubble()) {
                return false;
            }
            clearPending();
            hideNow();
            return false;
        case QEvent::Wheel:
            clearPending();
            // 滚轮滚动时不留 1 秒唤醒窗，避免滚动过程中划过的中间行闪现气泡或滞留在新行上。
            hideNow(/*allowWake=*/false);
            return false;
        case QEvent::MouseButtonPress:
        case QEvent::MouseButtonDblClick:
        case QEvent::KeyPress:
            clearPending();
            hideNow();
            return false;
        default:
            return false;
        }
    }

private:
    static QAbstractItemView *itemViewFor(QWidget *widget) {
        if (auto *view = qobject_cast<QAbstractItemView *>(widget)) {
            return view;
        }
        if (widget != nullptr && widget->parentWidget() != nullptr) {
            if (auto *view = qobject_cast<QAbstractItemView *>(widget->parentWidget())) {
                if (widget == view->viewport()) {
                    return view;
                }
            }
        }
        return nullptr;
    }

    static QPoint viewportPosFor(QAbstractItemView *view, QWidget *widget, const QPoint &widgetPos) {
        return widget == view->viewport() ? widgetPos : view->viewport()->mapFrom(widget, widgetPos);
    }

    void showItemTip(QAbstractItemView *view, const QModelIndex &index, const QString &text,
                     const QPoint &globalPos) {
        Popups::showTooltip(text, globalPos, view->viewport());
        // 以命中时的精确 index 覆盖 noteShown 里的坐标反查，兼容离屏合成事件（真鼠标不在控件上）。
        m_activeView = view;
        m_activeIndex = index;
        watchActiveView(view);
    }

    void watchActiveView(QAbstractItemView *view) {
        if (m_watchedView == view) {
            return;
        }
        QObject::disconnect(m_vScrollConn);
        QObject::disconnect(m_hScrollConn);
        QObject::disconnect(m_modelResetConn);
        QObject::disconnect(m_rowsRemovedConn);
        QObject::disconnect(m_rowsInsertedConn);
        QObject::disconnect(m_layoutChangedConn);
        m_watchedView = view;
        if (view == nullptr) {
            return;
        }
        const auto onScroll = [this, guard = QPointer<QAbstractItemView>(view)] {
            if (m_activeView == guard) {
                clearPending();
                hideNow(/*allowWake=*/false);
            }
        };
        if (QScrollBar *vsb = view->verticalScrollBar()) {
            m_vScrollConn = QObject::connect(vsb, &QScrollBar::valueChanged, this, onScroll);
        }
        if (QScrollBar *hsb = view->horizontalScrollBar()) {
            m_hScrollConn = QObject::connect(hsb, &QScrollBar::valueChanged, this, onScroll);
        }
        if (QAbstractItemModel *model = view->model()) {
            const auto onModelReset = [this, guard = QPointer<QAbstractItemView>(view)] {
                if (m_activeView == guard) {
                    clearPending();
                    hideNow(/*allowWake=*/false);
                }
            };
            const auto onModelMutated = [this, guard = QPointer<QAbstractItemView>(view)] {
                if (m_activeView != guard || guard.isNull()) {
                    return;
                }
                if (!m_activeIndex.isValid()) {
                    clearPending();
                    hideNow(/*allowWake=*/false);
                    return;
                }
                if (QWidget *vp = guard->viewport()) {
                    const QPoint vpPos = vp->mapFromGlobal(QCursor::pos());
                    if (vp->rect().contains(vpPos) && guard->indexAt(vpPos) != m_activeIndex) {
                        clearPending();
                        hideNow(/*allowWake=*/false);
                    }
                }
            };
            m_modelResetConn = QObject::connect(model, &QAbstractItemModel::modelReset, this, onModelReset);
            m_rowsRemovedConn = QObject::connect(model, &QAbstractItemModel::rowsRemoved, this, onModelMutated);
            m_rowsInsertedConn = QObject::connect(model, &QAbstractItemModel::rowsInserted, this, onModelMutated);
            m_layoutChangedConn = QObject::connect(model, &QAbstractItemModel::layoutChanged, this, onModelMutated);
        }
    }

    /// 列表/树视口内的悬停调度：同视口内换项不触发 Leave/Enter，必须按当前命中的 index 实时切字或清空。
    void handleItemViewHover(QAbstractItemView *view, QWidget *widget,
                             const QPoint &localPos, const QPoint &globalPos) {
        if (view->viewport() == nullptr) {
            return;
        }
        const QPoint vpPos = viewportPosFor(view, widget, localPos);
        const QModelIndex index = view->indexAt(vpPos);
        const QString text = index.isValid() ? index.data(Qt::ToolTipRole).toString() : QString();

        if (bubble()->isVisible() && m_activeView == view) {
            if (!index.isValid() || index != m_activeIndex) {
                if (text.isEmpty()) {
                    clearPending();
                    hideNow();
                    return;
                }
                m_delay.stop();
                m_hideGuard.stop();
                m_pending = view->viewport();
                m_pendingView = view;
                m_pendingIndex = index;
                m_pendingViewportPos = vpPos;
                m_pendingGlobalPos = globalPos;
                m_hasPendingPos = true;
                showItemTip(view, index, text, globalPos);
                return;
            }
            if (!text.isEmpty() && bubble()->body() != text) {
                showItemTip(view, index, text, globalPos);
            } else {
                Popups::moveTooltipTo(globalPos);
            }
            m_hideGuard.stop();
            return;
        }

        if (text.isEmpty()) {
            if (m_pendingView == view) {
                clearPending();
            }
            return;
        }

        if (m_pendingView == view && m_pendingIndex == index) {
            m_pendingViewportPos = vpPos;
            m_pendingGlobalPos = globalPos;
            m_hasPendingPos = true;
            return;
        }

        m_pending = view->viewport();
        m_pendingView = view;
        m_pendingIndex = index;
        m_pendingViewportPos = vpPos;
        m_pendingGlobalPos = globalPos;
        m_hasPendingPos = true;
        m_hideGuard.stop();
        if (bubble()->isVisible() ||
            QDateTime::currentMSecsSinceEpoch() - m_lastHideMs < kTooltipWakeMs) {
            m_delay.stop();
            showItemTip(view, index, text, globalPos);
        } else {
            m_delay.start();
        }
    }

    void clearPending() {
        m_delay.stop();
        m_pending.clear();
        m_pendingView.clear();
        m_pendingIndex = QPersistentModelIndex();
        m_hasPendingPos = false;
    }

    /// 延一拍再收（见 `kTooltipSwapMs`）。下一格马上出提示的话会把它取消。
    void hideSoon() {
        if (bubble()->isVisible()) {
            m_hideGuard.start();
        }
    }

    void hideNow(bool allowWake = true) {
        m_hideGuard.stop();
        noteHidden();
        TooltipBubble *tip = bubble();
        if (tip->isVisible()) {
            tip->stopFade();
            tip->hide();
            m_lastHideMs = allowWake ? QDateTime::currentMSecsSinceEpoch() : 0;
        } else if (!allowWake) {
            m_lastHideMs = 0;
        }
    }

    QTimer m_delay;
    QTimer m_hideGuard;
    QPointer<QWidget> m_pending;
    QPointer<QAbstractItemView> m_pendingView;
    QPersistentModelIndex m_pendingIndex;
    QPoint m_pendingViewportPos;
    QPoint m_pendingGlobalPos;
    bool m_hasPendingPos = false;
    QPointer<QAbstractItemView> m_activeView;
    QPersistentModelIndex m_activeIndex;
    QPointer<QAbstractItemView> m_watchedView;
    QMetaObject::Connection m_vScrollConn;
    QMetaObject::Connection m_hScrollConn;
    QMetaObject::Connection m_modelResetConn;
    QMetaObject::Connection m_rowsRemovedConn;
    QMetaObject::Connection m_rowsInsertedConn;
    QMetaObject::Connection m_layoutChangedConn;
    qint64 m_lastHideMs = 0;
};

// ---------------------------------------------------------------------------
// 下拉弹层的项：30 高；当前值 = 强调淡底 + 强调字，悬停 / 键盘停在的那一项 = 更淡一档的强调底
// （PCL 同款两档：当前项和"手指着的"那一项一眼分得开）。不画勾不画条。
// ---------------------------------------------------------------------------

class PopupItemDelegate : public QStyledItemDelegate {
public:
    /// @p combo 给了就按它的 currentIndex 认"当前值"；补全列表那种没有当前值的不给，选中那一行就是当前。
    explicit PopupItemDelegate(QObject *parent, QComboBox *combo = nullptr)
        : QStyledItemDelegate(parent), m_combo(combo) {}

    QSize sizeHint(const QStyleOptionViewItem &option, const QModelIndex &index) const override {
        // 量宽用画字那块设备的度量（paint 里按 painter 的度量省略），两边不各算各的。
        const QFontMetrics metrics(Theme::textFont(option.font, Theme::TextRole::Body), option.widget);
        const int textWidth = metrics.horizontalAdvance(index.data(Qt::DisplayRole).toString());
        return QSize(textWidth + 2 * kItemTextInset, kRowHeight);
    }

    void paint(QPainter *painter, const QStyleOptionViewItem &option,
               const QModelIndex &index) const override {
        const Theme::Tokens tokens = Theme::tokens();
        painter->save();
        painter->setRenderHint(QPainter::Antialiasing, true);
        // #166：QListView 不把项压得比它要的窄 —— 屏幕放不下、弹层收窄时项会伸出视口。
        // 按看得见的那一截画（高亮底收在视口里、字带省略号），不让视口边把字硬切掉。
        QRect row = option.rect;
        if (const auto *view = qobject_cast<const QAbstractItemView *>(option.widget)) {
            row.setRight(qMin(row.right(), view->viewport()->rect().right()));
        }
        const QRect box = row.adjusted(4, 1, -4, -1);  // 项之间留 2px：紧凑，但两块高亮不粘成一条
        const bool selected = (option.state & QStyle::State_Selected) != 0;
        const bool hover = (option.state & QStyle::State_MouseOver) != 0;
        // ★ 下拉弹层里只给两种底色：与框里当前值相同的那一行（current），以及鼠标悬停/键盘指着的那一行（pointed）。
        // Qt 会让 State_Selected 跟着鼠标 / ↑↓ 走，所以当前值要问下拉框自己；可编辑框空着时任何一行都不是 current。
        const bool current = m_combo.isNull()
            ? selected
            : (m_combo->isEditable()
                   ? (!m_combo->currentText().trimmed().isEmpty() &&
                      index.data(Qt::DisplayRole).toString() == m_combo->currentText().trimmed())
                   : index.row() == m_combo->currentIndex());
        const bool pointed = m_combo.isNull() ? hover : (selected || hover);
        painter->setPen(Qt::NoPen);
        if (current) {
            painter->setBrush(tokens.selected);
            painter->drawRoundedRect(box, 6, 6);
        } else if (pointed) {
            painter->setBrush(tokens.accentSoft2);
            painter->drawRoundedRect(box, 6, 6);
        }
        painter->setFont(Theme::textFont(option.font, Theme::TextRole::Body));
        painter->setPen(current ? option.palette.color(QPalette::Link) : tokens.text);
        const QRect textRect = box.adjusted(8, 0, -8, 0);
        painter->drawText(textRect, Qt::AlignLeft | Qt::AlignVCenter,
                          painter->fontMetrics().elidedText(index.data(Qt::DisplayRole).toString(),
                                                            Qt::ElideRight, textRect.width()));
        painter->restore();
    }

private:
    QPointer<QComboBox> m_combo;
};

/// 弹层上下那 16px 的渐隐：项滚到边上时淡进那层玻璃，不硬切。只在那个方向还能滚时显示。
class EdgeFade : public QWidget {
public:
    EdgeFade(QWidget *parent, bool top) : QWidget(parent), m_top(top) {
        setAttribute(Qt::WA_TransparentForMouseEvents);
        setAttribute(Qt::WA_NoSystemBackground);
        setAttribute(Qt::WA_TranslucentBackground);
    }

protected:
    void paintEvent(QPaintEvent *) override {
        QColor solid = Theme::tokens().glass;
        solid.setAlpha(255);  // 渐隐到"这一层的底"，不是渐隐到黑
        QColor clear = solid;
        clear.setAlpha(0);
        QLinearGradient gradient(0, 0, 0, height());
        gradient.setColorAt(m_top ? 1.0 : 0.0, clear);
        gradient.setColorAt(m_top ? 0.0 : 1.0, solid);
        QPainter painter(this);
        painter.fillRect(rect(), gradient);
    }

private:
    bool m_top = true;
};

// ---------------------------------------------------------------------------
// 下拉弹层的外壳：磨砂底、圆角 14、3px 细条（滚动时露 / 停 600ms 淡出）、
// 超过 15 项时顶上一条搜索框
// ---------------------------------------------------------------------------

class ComboDecorator : public QObject {
public:
    ComboDecorator(QComboBox *combo, QAbstractItemView *view)
        : QObject(combo), m_combo(combo), m_view(view) {
        m_thumbIdle.setSingleShot(true);
        m_thumbIdle.setInterval(kThumbFadeMs);
        QObject::connect(&m_thumbIdle, &QTimer::timeout, this, [this] { fadeThumb(false); });
    }

    bool eventFilter(QObject *watched, QEvent *event) override {
        if (watched == m_view) {
            if (event->type() == QEvent::Show) {
                decoratePopup();
            } else if (event->type() == QEvent::Resize || event->type() == QEvent::Move) {
                layoutFades();  // 跟视图走：弹层 Resize 那一刻布局还没把视图摆到新位置
            }
            return false;
        }
        if (watched == m_search) {
            return filterSearchKey(event);
        }
        if (m_popup.isNull() || watched != m_popup.data()) {
            return false;
        }
        if (event->type() == QEvent::Show) {
            // Qt 每次弹出都会把那两块重新摆出来，而且在 show 之后还要再跑一趟
            // `updateScrollers()`：当场藏一次不够，排到下一拍再藏一次。
            hideScrollers();
            syncInitialSelection();
            if (Anim::enabled()) {
                m_popup->setWindowOpacity(0.0);  // 摆到位、起动效之前别在 Qt 摆的位置上闪一帧
            }
            m_combo->update();  // 框换展开态（底色切为强调淡底）
            QTimer::singleShot(0, this, [this] {
                if (m_popup.isNull() || !m_popup->isVisible()) return;
                hideScrollers();
                syncInitialSelection();
                fitPopup();
                if (m_search && m_search->isVisible()) m_search->setFocus(Qt::PopupFocusReason);
                // 从框下沿往下滑出来（翻到上方时从框上沿往上），同时淡入。
                Popups::setSlideOffset(m_popup.data(), m_above ? kPopupGap : -kPopupGap);
                m_slide = fadeIn(m_popup.data(), kPopupFadeMs, m_above ? kPopupGap : -kPopupGap);
            });
        } else if (event->type() == QEvent::Hide) {
            m_combo->update();
        } else if (event->type() == QEvent::Paint) {
            // 先铺那一层磨砂玻璃，再让弹层自己把项画上去（容器自身被样式表清成透明）。
            QPainter painter(m_popup.data());
            painter.setRenderHint(QPainter::Antialiasing, true);
            Popups::paintSurface(painter, QRectF(m_popup->rect()), kPopupRadius);
        } else if (event->type() == QEvent::Resize) {
            hideScrollers();
            // Qt 自己再摆一次（它按"整张表"算）时会把视图压回去 —— 再收紧成按项数算的那一版。
            fitPopup();
        }
        return false;
    }

private:
    void decoratePopup() {
        QWidget *popup = m_view->window();
        if (popup == nullptr) {
            return;
        }
        if (m_popup.data() != popup) {
            m_popup = popup;
            popup->installEventFilter(this);
            Popups::preparePopup(popup);  // 上屏了才挂得上 DWM 背板：每次换容器补一趟
            Popups::setCustomOpenAnimation(popup, true);  // ComboDecorator 在 fitPopup() 后自己播滑入淡入
            popup->setAutoFillBackground(false);
            m_view->setFrameShape(QFrame::NoFrame);
            // 这一份只给弹层里那张表：底归玻璃给，别自己铺一块不透明的。
            m_view->setStyleSheet(QStringLiteral("QListView { background: transparent; border: none; }"));
            if (auto *layout = qobject_cast<QBoxLayout *>(popup->layout())) {
                layout->setContentsMargins(kPopupPadding, kPopupPadding, kPopupPadding, kPopupPadding);
                layout->setSpacing(0);
            }
            // ★ 限高钉在**视图**上：Fusion 原来那种"当前项盖在框上"的弹法下 `setMaxVisibleItems()`
            // 不管用（45 项就是整屏）。#337 起样式已改成挂在框下方，这里照旧钉死，不依赖 Qt 那一支。
            // 弹层容器按视图的尺寸算，所以把视图按住就等于弹层按住。
            m_view->setMaximumHeight(kMaxVisibleItems * kRowHeight + 2);
            // #352：逐像素滚 + 滚轮缓动（Qt 默认按整行跳，一格滚轮看着像"切换"不像"滚"）。
            m_view->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
            Anim::installSmoothWheel(m_view, kRowHeight);
            ensureThumb();
            ensureFades();
            hideScrollers();
        }
        ensureSearch();
        layoutFades();
        if (!m_search || m_search->isHidden()) m_view->setFocus(Qt::PopupFocusReason);
    }

    /// 右缘那条 3px 细条：常态透明，滚动时淡入、停 600ms 淡出（S2）。
    void ensureThumb() {
        QScrollBar *bar = m_view->verticalScrollBar();
        if (bar == nullptr || m_thumbBar == bar) {
            return;
        }
        m_thumbBar = bar;
        // 形状（3px 宽、圆角 1px）在应用级样式表的 `QComboBox QAbstractItemView QScrollBar`
        // 那几条里；这里只管"什么时候露"：常态透明度 0，滚动时 120ms 淡入、停 600ms 淡出。
        m_thumbEffect = new QGraphicsOpacityEffect(bar);
        m_thumbEffect->setOpacity(0.0);
        bar->setGraphicsEffect(m_thumbEffect);
        QObject::connect(bar, &QScrollBar::valueChanged, this, [this] {
            fadeThumb(true);
            updateFades();
        });
        // 打开、增删项、筛选改的是范围，滚动值可能不动。
        QObject::connect(bar, &QScrollBar::rangeChanged, this, [this] { updateFades(); });
    }

    void fadeThumb(bool visible) {
        if (m_thumbEffect == nullptr) {
            return;
        }
        if (visible) {
            m_thumbIdle.start();  // 滚轮缓动每一帧都进来：一直露着，最后一帧之后再计 600ms
        }
        const qreal goal = visible ? 1.0 : 0.0;
        if (!m_thumbFade.isNull()) {
            if (qFuzzyCompare(m_thumbFade->endValue().toReal() + 1.0, goal + 1.0)) {
                return;  // 正朝这一头淡着：别每帧另起一段
            }
            m_thumbFade->stop();  // 淡出途中又滚了：从当前透明度掉头
        }
        if (!Anim::enabled()) {
            m_thumbEffect->setOpacity(goal);
            return;
        }
        if (qFuzzyCompare(m_thumbEffect->opacity() + 1.0, goal + 1.0)) {
            return;
        }
        auto *fade = new QPropertyAnimation(m_thumbEffect, "opacity", m_thumbEffect);
        fade->setDuration(visible ? 120 : 300);
        fade->setStartValue(m_thumbEffect->opacity());
        fade->setEndValue(goal);
        m_thumbFade = fade;
        fade->start(QAbstractAnimation::DeleteWhenStopped);
    }

    /// Qt 给装不下的弹层在上下加了两块"翻一屏"的箭头（`QComboBoxPrivateScroller`，
    /// 私有类，认不了类型就按类名认）。这种小箭头一个都不要：滚轮 / 拖动 / ↑↓ 已经够了。
    void hideScrollers() {
        if (m_popup.isNull()) {
            return;
        }
        const auto children = m_popup->findChildren<QWidget *>();
        for (QWidget *child : children) {
            if (QString::fromLatin1(child->metaObject()->className())
                    .contains(QLatin1String("QComboBoxPrivateScroller"))) {
                child->setVisible(false);
            }
        }
    }

    /// Qt 把弹层撑到"装得下全部项"（45 项就是整屏）。这里按 8 项收回，并且**高度按项数算准**。
    ///
    /// ★ 不能只缩不涨：容器的高度是 Qt 按"视图要多大"摆的，而 `decoratePopup()` 给容器加了
    /// 一圈内边距 —— 那几像素是从视图身上扣掉的，Qt 算的时候并不知道。于是 4 项就少露半行
    /// （用户那台 125% 下量到末项被裁 15 物理像素）。所以这里钉**视图**：视图拿到
    /// rows × kRowHeight，容器高度再由布局自己算（内边距、顶上那条搜索框都在 sizeHint 里），
    /// 不再拿魔数补。屏幕装不下才往下收，收的是视图那一截（剩下的靠弹层里滚动）。
    void fitPopup() {
        if (m_popup.isNull() || m_view.isNull() || m_fitting) {
            return;
        }
        m_fitting = true;
        int visible = 0;
        auto *list = qobject_cast<QListView *>(m_view.data());
        for (int row = 0; row < m_combo->count(); ++row) {
            if (list == nullptr || !list->isRowHidden(row)) {
                ++visible;
            }
        }
        const int rows = qBound(1, qMin(visible, kMaxVisibleItems), kMaxVisibleItems);
        const QScreen *screen = m_combo->screen();
        const QRect available = screen != nullptr ? screen->availableGeometry() : QRect();
        m_view->setFixedHeight(rows * kRowHeight);
        auto *layout = qobject_cast<QBoxLayout *>(m_popup->layout());
        const auto totalHeight = [this, layout] {
            if (layout == nullptr) {
                return m_view->height() + 2 * kPopupPadding;
            }
            layout->activate();
            auto *frame = qobject_cast<QFrame *>(m_popup.data());
            return layout->sizeHint().height() + 2 * (frame != nullptr ? frame->frameWidth() : 0);
        };
        int height = totalHeight();
        // 挂在框正下方（PCL / HMCL / XMCL 都是这样）：顶边 = 框底 + kPopupGap，左缘对齐框左缘。
        // 下面放不下、上面更宽裕才翻到框上方；两边都放不下就挑大的那边、收视图那一截。
        const QRect anchor(m_combo->mapToGlobal(QPoint(0, 0)), m_combo->size());
        m_above = false;
        if (available.isValid()) {
            const int roomBelow = available.bottom() - anchor.bottom() - kPopupGap;
            const int roomAbove = anchor.top() - available.top() - kPopupGap;
            m_above = height > roomBelow && roomAbove > roomBelow;
            const int allowed = qMax(kRowHeight, m_above ? roomAbove : roomBelow);
            if (height > allowed && rows > 1) {
                const int viewHeight = qMax(kRowHeight, m_view->height() - (height - allowed));
                m_view->setFixedHeight(viewHeight);
                height = totalHeight();
            }
        }
        // 宽度：弹层是 Qt 按**外面那个下拉框**的宽摆的（它不看项有多宽），而项的文字左右
        // 各让出 12px、弹层自己还有 6px 内边距 —— 一行放不下的时候就切字。
        // 这里按最宽那一项把弹层撑开，屏幕放不下才收（收窄后由 PopupItemDelegate 画省略号）。
        //
        // #166：视口两侧让出去的宽度（视图边框、竖条）不能靠猜。原来只在"项数多于可见行"时才
        // 补竖条宽，可竖条按 AsNeeded 由 Qt 排队显隐（滚动范围一变隔一拍才露 / 藏），露着的时候
        // 宽度里没算它；视图边框也没算。现在先把竖条去留钉死，再按视图实际让出来的宽补上。
        const bool scrolls = visible > m_view->height() / kRowHeight;
        m_view->setVerticalScrollBarPolicy(scrolls ? Qt::ScrollBarAlwaysOn : Qt::ScrollBarAlwaysOff);
        int width = qMax(m_popup->width(), anchor.width());  // 至少和框一样宽
        const int widestItem = m_view->sizeHintForColumn(0);
        if (widestItem > 0) {
            const int outside = m_popup->width() - m_view->width();  // 容器边框 + 内边距
            // 竖条的样式表宽度要等它头一回露面才挂上（Theme 的 ScrollBarStyler），按规格的粗细兜底。
            const int barWidth = scrolls ? qMax(m_view->verticalScrollBar()->sizeHint().width(),
                                                Theme::scrollBarThickness())
                                         : 0;
            const int inside = qMax(m_view->width() - m_view->viewport()->width(),
                                    2 * m_view->frameWidth() + barWidth);
            width = qMax(width, widestItem + outside + inside);
        }
        if (available.isValid()) width = qMin(width, available.width());
        if (m_popup->height() != height || m_popup->width() != width) {
            m_popup->resize(width, height);
        }
        // 滑入那 150ms 里别把它拽回终点（动画自己会落到这里算的那个位置）。
        const bool sliding = !m_slide.isNull() && m_slide->state() == QAbstractAnimation::Running;
        if (available.isValid() && !sliding) {
            // 比框宽的部分向右撑；右边出屏才整块往左让。
            const int left = qBound(available.left(), anchor.left(),
                                    qMax(available.left(), available.right() - width + 1));
            const int wantTop = m_above ? anchor.top() - kPopupGap - height : anchor.bottom() + 1 + kPopupGap;
            const int top = qBound(available.top(), wantTop, qMax(available.top(), available.bottom() - height + 1));
            if (m_popup->frameGeometry().topLeft() != QPoint(left, top)) m_popup->move(left, top);
        }
        m_fitting = false;
    }

    void ensureFades() {
        if (m_fadeTop == nullptr) {
            m_fadeTop = new EdgeFade(m_popup.data(), true);
            m_fadeBottom = new EdgeFade(m_popup.data(), false);
            m_fadeTop->setObjectName(QStringLiteral("wtfmlPopupFadeTop"));
            m_fadeBottom->setObjectName(QStringLiteral("wtfmlPopupFadeBottom"));
        }
        m_fadeTop->raise();
        m_fadeBottom->raise();
        updateFades();
    }

    /// 直接切显隐：切换只发生在到顶 / 离顶那一刻，不做淡入淡出。
    void updateFades() {
        if (m_fadeTop == nullptr || m_fadeBottom == nullptr || m_view.isNull()) {
            return;
        }
        const QScrollBar *bar = m_view->verticalScrollBar();
        m_fadeTop->setVisible(bar->value() > bar->minimum());
        m_fadeBottom->setVisible(bar->value() < bar->maximum());
    }

    void layoutFades() {
        if (m_fadeTop == nullptr || m_popup.isNull()) {
            return;
        }
        QWidget *list = m_view;
        const QRect area = list->geometry();
        const int height = qMin(kFadeEdgePx, qMax(0, area.height() / 3));
        m_fadeTop->setGeometry(area.left(), area.top(), area.width(), height);
        m_fadeBottom->setGeometry(area.left(), area.bottom() - height + 1, area.width(), height);
    }

    void ensureSearch() {
        if (m_combo->isEditable() || m_combo->count() <= kSearchAfterItems) {
            if (m_search) {
                m_search->clear();
                m_search->hide();
            }
            return;  // 可编辑框自己就能打字，短列表也不需要弹层搜索框
        }
        if (m_search.isNull()) {
            auto *popup = m_popup.data();
            m_search = MainWindowPageLayout::makeSearchEdit(popup, QStringLiteral("wtfmlPopupSearch"), QObject::tr("搜索…"));
            m_search->installEventFilter(this);
            if (auto *layout = qobject_cast<QBoxLayout *>(popup->layout())) {
                layout->insertWidget(0, m_search);
            }
            QObject::connect(m_search, &QLineEdit::textChanged, this,
                             [this](const QString &query) { applyFilter(query); });
        }
        m_search->show();
        m_search->setFocus(Qt::PopupFocusReason);
        if (m_search->text().isEmpty()) {
            applyFilter(QString());
        } else {
            m_search->clear();
        }
    }

    /// 搜索框拿着焦点时，↑↓ / 回车还得能当列表用。
    bool filterSearchKey(QEvent *event) {
        if (event->type() != QEvent::KeyPress) {
            return false;
        }
        const int key = static_cast<QKeyEvent *>(event)->key();
        if (key == Qt::Key_Escape || key == Qt::Key_Return || key == Qt::Key_Enter) {
            m_combo->hidePopup();
            return true;
        }
        if (key == Qt::Key_Down || key == Qt::Key_Up || key == Qt::Key_PageDown ||
            key == Qt::Key_PageUp) {
            QApplication::sendEvent(m_view, event);
            return true;
        }
        return false;
    }

    /// 框里没有值（currentIndex == -1 或可编辑框为空）时，打开弹层不预先选中任何一行，
    /// 避免第一项在没有悬停时就亮着底色。
    void syncInitialSelection() {
        if (m_combo.isNull() || m_view.isNull()) return;
        int activeRow = m_combo->currentIndex();
        if (m_combo->isEditable()) {
            const QString text = m_combo->currentText().trimmed();
            activeRow = text.isEmpty() ? -1 : m_combo->findText(text);
        }
        if (activeRow < 0) {
            m_view->clearSelection();
            m_view->setCurrentIndex(QModelIndex());
        } else {
            m_view->setCurrentIndex(m_combo->model()->index(activeRow, m_combo->modelColumn()));
        }
    }

    void applyFilter(const QString &query) {
        auto *list = qobject_cast<QListView *>(m_view.data());
        if (list == nullptr) {
            return;  // 换了别的视图（树）就不做过滤，搜索框也不该出现
        }
        const QString needle = query.trimmed();
        int firstVisible = -1;
        for (int row = 0; row < m_combo->count(); ++row) {
            const bool match =
                needle.isEmpty() || m_combo->itemText(row).contains(needle, Qt::CaseInsensitive);
            list->setRowHidden(row, !match);
            if (match && firstVisible < 0) {
                firstVisible = row;
            }
        }
        if (!needle.isEmpty() && firstVisible >= 0) {
            m_view->setCurrentIndex(m_combo->model()->index(firstVisible, m_combo->modelColumn()));
        } else {
            syncInitialSelection();
        }
        fitPopup();
        hideScrollers();
    }

    QPointer<QComboBox> m_combo;
    QPointer<QAbstractItemView> m_view;
    QPointer<QWidget> m_popup;
    bool m_fitting = false;  ///< 正在按项数摆高：`resize()` 会回灌 Resize 事件，别自己套自己
    bool m_above = false;    ///< 这一次翻到了框上方（下方放不下）
    QPointer<QPropertyAnimation> m_slide;
    QPointer<QScrollBar> m_thumbBar;
    QPointer<QGraphicsOpacityEffect> m_thumbEffect;
    QPointer<QPropertyAnimation> m_thumbFade;
    QPointer<QLineEdit> m_search;
    QPointer<QWidget> m_fadeTop;
    QPointer<QWidget> m_fadeBottom;
    QTimer m_thumbIdle;
};

// ---------------------------------------------------------------------------
// 全仓 QComboBox：一只一次，挂在 Polish 上（以后新加的下拉框自动跟上）
// ---------------------------------------------------------------------------

class ComboWatcher : public QObject {
public:
    explicit ComboWatcher(QApplication &app) : QObject(&app) {
        setObjectName(QStringLiteral("wtfmlComboWatcher"));
        app.installEventFilter(this);
    }

protected:
    bool eventFilter(QObject *watched, QEvent *event) override {
        if (event->type() != QEvent::Polish) {
            return false;
        }
        auto *combo = qobject_cast<QComboBox *>(watched);
        if (combo == nullptr || combo->property("wtfmlPopupStyled").toBool()) {
            return false;
        }
        combo->setProperty("wtfmlPopupStyled", true);
        combo->setMaxVisibleItems(kMaxVisibleItems);
        QAbstractItemView *view = combo->view();
        if (view == nullptr) {
            return false;
        }
        // 这个代理类在匿名命名空间里（没有 Q_OBJECT，moc 认不到），认它靠挂在身上的属性。
        auto *delegate = view->itemDelegate();
        if (delegate == nullptr || !delegate->property("wtfmlPopupDelegate").toBool()) {
            auto *popupDelegate = new PopupItemDelegate(view, combo);
            popupDelegate->setProperty("wtfmlPopupDelegate", true);
            view->setItemDelegate(popupDelegate);
        }
        view->setMouseTracking(true);
        view->viewport()->setMouseTracking(true);
        view->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        // ★ 两件事都得赶在弹层自己的 HWND 建出来之前说（`QWidget` 只在**首次**上屏时
        // 按当时的属性、旗标造平台窗口）。这里还是 Polish：`combo->view()` 已经把
        // `QComboBoxPrivateContainer` 造就了、但还没 show 过。
        //   · 无边框：Windows 上 Qt 只给「无边框**且**半透明」的窗口建 WS_EX_LAYERED
        //     （逐像素 alpha），而这个容器只有 Qt::Popup、没有 FramelessWindowHint；
        //   · 半透明：属性要是等到 `ComboDecorator` 收到 Show 才挂，窗口早按不透明造成。
        // 少了这两件，四角那块没人画过的像素就是黑（96 把出厂材质从亚克力
        // 改成风景底之后，新装用户一打开就能看见）。
        if (QWidget *popup = view->window(); popup != nullptr && popup != combo) {
            Popups::preparePopup(popup);
        }
        auto *decorator = new ComboDecorator(combo, view);
        view->installEventFilter(decorator);
        return false;
    }
};

// ---------------------------------------------------------------------------
// 菜单与补全列表：同一个外壳（底由这里画，项由它们自己画）
// ---------------------------------------------------------------------------

class MenuGlass : public QObject {
public:
    explicit MenuGlass(QApplication &app) : QObject(&app) {
        setObjectName(QStringLiteral("wtfmlMenuGlass"));
        app.installEventFilter(this);
    }

protected:
    bool eventFilter(QObject *watched, QEvent *event) override {
        const QEvent::Type type = event->type();
        if (type == QEvent::Resize) {
            // 补全列表每次过滤 Qt 都会按输入框的宽重设一遍几何：跟着再撑一次。
            if (auto *list = qobject_cast<QAbstractItemView *>(watched);
                list != nullptr && list->property("wtfmlPopupList").toBool()) {
                fitListWidthLater(list);
            }
            return false;
        }
        if (type != QEvent::Polish && type != QEvent::Show && type != QEvent::Paint) {
            return false;
        }
        QWidget *popup = qobject_cast<QMenu *>(watched);
        if (popup == nullptr) {
            // 可编辑下拉框的补全列表（`QCompleter` 自建的 QListView）：它自己就是 `Qt::Popup` 顶层窗。
            auto *list = qobject_cast<QAbstractItemView *>(watched);
            if (list == nullptr || list->windowType() != Qt::Popup) {
                return false;
            }
            popup = list;
            if (type == QEvent::Polish && !list->property("wtfmlPopupList").toBool()) {
                list->setProperty("wtfmlPopupList", true);
                list->setFrameShape(QFrame::NoFrame);
                list->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
                // 内边距 3：QCompleter 算弹层高时只多给 6px（上下各 3），再大就冒滚动条。
                list->setStyleSheet(QStringLiteral(
                    "QAbstractItemView { background: transparent; border: none; padding: 3px; }"));
                list->viewport()->setAutoFillBackground(false);
                auto *delegate = new PopupItemDelegate(list);
                delegate->setProperty("wtfmlPopupDelegate", true);
                list->setItemDelegate(delegate);
            }
        }
        if (type == QEvent::Polish) {
            // Polish 先于 HWND：旗标和半透明这时挂才算数（`preparePopup()` 的注释）。
            Popups::preparePopup(popup);
        } else if (type == QEvent::Show) {
            // 打开 / 收起动效由 preparePopup() 挂上的 PopupMotion 统一接管，这里只负责补全列表宽。
            if (qobject_cast<QMenu *>(watched) == nullptr) {
                fitListWidthLater(static_cast<QAbstractItemView *>(popup));
            }
        } else {
            QPainter painter(popup);
            painter.setRenderHint(QPainter::Antialiasing, true);
            Popups::paintSurface(painter, QRectF(popup->rect()), kPopupRadius);
        }
        return false;
    }

private:
    /// #166：补全列表和下拉弹层同一个毛病 —— QCompleter 按输入框的宽摆列表，项里文字又左右
    /// 各让 12px，长项就被切。按最长那一项撑开，屏幕放不下才收（收了由代理画省略号），
    /// 右缘出屏就整块往左让。排到下一拍做：Resize 送到这里时视口还没跟着摆好，量不准。
    static void fitListWidthLater(QAbstractItemView *list) {
        QTimer::singleShot(0, list, [list] {
            const int widest = list->sizeHintForColumn(0);
            if (!list->isVisible() || widest <= 0) return;
            // 竖条是排队显隐的：还没露的先把它的宽留出来，宁可宽几像素也不切字。
            const QScrollBar *bar = list->verticalScrollBar();
            const int barWidth = bar != nullptr && !bar->isVisible() ? bar->sizeHint().width() : 0;
            QRect geometry = list->geometry();
            geometry.setWidth(qMax(geometry.width(),
                                   widest + list->width() - list->viewport()->width() + barWidth));
            if (const QScreen *screen = list->screen()) {
                const QRect available = screen->availableGeometry();
                geometry.setWidth(qMin(geometry.width(), available.width()));
                if (geometry.right() > available.right()) geometry.moveRight(available.right());
            }
            if (geometry != list->geometry()) list->setGeometry(geometry);
        });
    }
};

/// 收起动画期间护住触发控件 / 锚点矩形：动画还没播完时再点同一锚点只吞事件、不重开也不闪。
/// 随 @p guardOwner（残影窗）一起析构，动画结束即自动撤掉。
class ClosingAnchorGuard final : public QObject {
public:
    ClosingAnchorGuard(QWidget *anchor, QRect anchorGlobal, QWidget *replayHost, QObject *guardOwner)
        : QObject(guardOwner), m_anchor(anchor), m_anchorGlobal(anchorGlobal), m_replayHost(replayHost) {
        setObjectName(QStringLiteral("wtfmlClosingAnchorGuard"));
        if (qApp != nullptr) qApp->installEventFilter(this);
    }

    ~ClosingAnchorGuard() override {
        if (qApp != nullptr) qApp->removeEventFilter(this);
    }

protected:
    bool eventFilter(QObject *watched, QEvent *event) override {
        const QEvent::Type type = event->type();
        if (type != QEvent::MouseButtonPress && type != QEvent::MouseButtonRelease &&
            type != QEvent::MouseButtonDblClick) {
            return false;
        }
        auto *widget = qobject_cast<QWidget *>(watched);
        if (widget == nullptr) return false;
        auto *mouse = static_cast<QMouseEvent *>(event);
        if (!m_anchor.isNull()) {
            if (widget == m_anchor.data() || m_anchor->isAncestorOf(widget)) {
                mouse->accept();
                return true;
            }
            return false;
        }
        if (m_anchorGlobal.isValid() && m_anchorGlobal.contains(mouse->globalPosition().toPoint())) {
            if (m_replayHost.isNull() || widget == m_replayHost.data() || m_replayHost->isAncestorOf(widget)) {
                mouse->accept();
                return true;
            }
        }
        return false;
    }

private:
    QPointer<QWidget> m_anchor;
    QRect m_anchorGlobal;
    QPointer<QWidget> m_replayHost;
};

/// 弹层收起时的点击穿透残影窗：真 `Qt::Popup` / `QMenu` 立刻隐藏并释放抓取（不阻塞 `exec()` 或模态窗），
/// 残影窗在原位承接 120ms 淡出 + 轻滑回，完成后自删。
class PopupCloseGhost final : public QWidget {
public:
    static PopupCloseGhost *spawn(QWidget *source, int slideToY) {
        if (source == nullptr || !Anim::enabled() || QCoreApplication::closingDown()) return nullptr;
        if (source->width() <= 0 || source->height() <= 0) return nullptr;
        if (source->windowOpacity() <= 0.05) return nullptr;
        if (QWidget *parent = source->parentWidget();
            parent != nullptr && parent->window() != nullptr && !parent->window()->isVisible()) {
            return nullptr;
        }
        const qreal dpr = qMax(1.0, source->devicePixelRatioF());
        QPixmap snap(qMax(1, qRound(source->width() * dpr)), qMax(1, qRound(source->height() * dpr)));
        snap.setDevicePixelRatio(dpr);
        snap.fill(Qt::transparent);
        source->render(&snap, QPoint(), QRegion(),
                       QWidget::DrawWindowBackground | QWidget::DrawChildren);
        auto *ghost = new PopupCloseGhost(std::move(snap));
        const QPoint startPos = source->pos();
        const qreal startOpacity = qBound(0.0, source->windowOpacity(), 1.0);
        ghost->setGeometry(QRect(startPos, source->size()));
        ghost->setWindowOpacity(startOpacity);
        ghost->show();
        auto *group = new QParallelAnimationGroup(ghost);
        auto *fade = new QPropertyAnimation(ghost, "windowOpacity", group);
        fade->setDuration(kPopupCloseMs);
        fade->setStartValue(startOpacity);
        fade->setEndValue(0.0);
        fade->setEasingCurve(QEasingCurve::OutCubic);
        group->addAnimation(fade);
        if (slideToY != 0) {
            auto *slide = new QPropertyAnimation(ghost, "pos", group);
            slide->setDuration(kPopupCloseMs);
            slide->setStartValue(startPos);
            slide->setEndValue(startPos + QPoint(0, slideToY));
            slide->setEasingCurve(QEasingCurve::OutCubic);
            group->addAnimation(slide);
        }
        QObject::connect(group, &QParallelAnimationGroup::finished, ghost, [ghost] {
            ghost->hide();
            ghost->deleteLater();
        });
        if (qApp != nullptr) {
            QObject::connect(qApp, &QCoreApplication::aboutToQuit, ghost, &QObject::deleteLater);
        }
        group->start(QAbstractAnimation::DeleteWhenStopped);
        return ghost;
    }

protected:
    void paintEvent(QPaintEvent *) override {
        QPainter painter(this);
        painter.drawPixmap(0, 0, m_pixmap);
    }

private:
    explicit PopupCloseGhost(QPixmap pixmap)
        : QWidget(nullptr, Qt::Tool | Qt::FramelessWindowHint | Qt::NoDropShadowWindowHint |
                               Qt::WindowTransparentForInput | Qt::WindowDoesNotAcceptFocus),
          m_pixmap(std::move(pixmap)) {
        setObjectName(QStringLiteral("wtfmlPopupCloseGhost"));
        setAttribute(Qt::WA_TranslucentBackground, true);
        setAttribute(Qt::WA_ShowWithoutActivating, true);
        setAttribute(Qt::WA_TransparentForMouseEvents, true);
        setAttribute(Qt::WA_DeleteOnClose, true);
        setFocusPolicy(Qt::NoFocus);
    }

    QPixmap m_pixmap;
};

class OutsidePressGuard final : public QObject {
public:
    OutsidePressGuard(QWidget *popup, Popups::OutsidePressPolicy policy)
        : QObject(popup), m_popup(popup), m_policy(std::move(policy)) {
        setObjectName(QStringLiteral("wtfmlPopupOutsidePressGuard"));
        popup->installEventFilter(this);
    }

    void setPolicy(Popups::OutsidePressPolicy policy) { m_policy = std::move(policy); }
    void setAnchorMeta(QWidget *anchor, const QRect &anchorGlobal, QWidget *replayHost) {
        m_anchorWidget = anchor;
        m_anchorGlobal = anchorGlobal;
        m_anchorReplayHost = replayHost;
    }
    QWidget *anchorWidget() const { return m_anchorWidget.data(); }
    QRect anchorGlobalRect() const {
        if (!m_anchorWidget.isNull() && m_anchorWidget->isVisible()) {
            return QRect(m_anchorWidget->mapToGlobal(QPoint(0, 0)), m_anchorWidget->size());
        }
        return m_anchorGlobal;
    }
    QWidget *anchorReplayHost() const { return m_anchorReplayHost.data(); }

protected:
    bool eventFilter(QObject *watched, QEvent *event) override {
        if (m_popup.isNull() || watched != m_popup.data()) return false;
        const QEvent::Type type = event->type();
        if (type != QEvent::MouseButtonPress && type != QEvent::MouseButtonDblClick) return false;
        auto *mouse = static_cast<QMouseEvent *>(event);
        if (m_popup->rect().contains(mouse->position().toPoint())) return false;
        const QPoint global = mouse->globalPosition().toPoint();
        const bool suppress =
            m_policy.shouldSuppressReplay && m_policy.shouldSuppressReplay(global);
        if (!suppress && !m_policy.closeOnUnclaimed) return false;
        // 拷贝回调与宿主：WA_DeleteOnClose 弹层在 close() 后若立刻处理事件可能析构本对象。
        auto afterDismiss = m_policy.afterDismiss;
        const QPointer<QWidget> replayHost = m_policy.replayHost;
        if (suppress) {
            // **必须赶在 close() 之前**：Qt 是在关窗（hide_helper / closePopup）那一刻读这个属性的。
            m_popup->setAttribute(Qt::WA_NoMouseReplay, true);
            if (!replayHost.isNull()) {
                replayHost->setAttribute(Qt::WA_NoMouseReplay, true);
            }
        }
        m_popup->close();
        if (suppress && afterDismiss) {
            afterDismiss(global);
        }
        mouse->accept();
        return true;
    }

private:
    QPointer<QWidget> m_popup;
    Popups::OutsidePressPolicy m_policy;
    QPointer<QWidget> m_anchorWidget;
    QRect m_anchorGlobal;
    QPointer<QWidget> m_anchorReplayHost;
};

/// 挂在所有 `Qt::Popup`（含 `QMenu`）上的统一开合动效：打开 150ms 淡入+轻滑，收起 120ms 残影淡出+轻滑回，
/// 并在收起动画期间挂 `ClosingAnchorGuard` 护住触发按钮。
class PopupMotion final : public QObject {
public:
    explicit PopupMotion(QWidget *popup) : QObject(popup), m_popup(popup), m_canClose(popup->isVisible()) {
        setObjectName(QStringLiteral("wtfmlPopupMotion"));
        popup->installEventFilter(this);
    }

protected:
    bool eventFilter(QObject *watched, QEvent *event) override {
        if (m_popup.isNull() || watched != m_popup.data()) return false;
        switch (event->type()) {
        case QEvent::Show:
            onShow();
            return false;
        case QEvent::Close:
        case QEvent::Hide:
            onCloseOrHide();
            return false;
        default:
            return false;
        }
    }

private:
    OutsidePressGuard *anchorGuard() const {
        return dynamic_cast<OutsidePressGuard *>(
            m_popup->findChild<QObject *>(QStringLiteral("wtfmlPopupOutsidePressGuard"),
                                          Qt::FindDirectChildrenOnly));
    }

    int resolveSlideOffset() const {
        const QVariant explicitDy = m_popup->property("wtfmlPopupSlideOffset");
        if (explicitDy.isValid()) return explicitDy.toInt();
        if (const auto *guard = anchorGuard()) {
            const QRect anchorRect = guard->anchorGlobalRect();
            if (anchorRect.isValid()) {
                // 弹层在锚点上方（如权限档下拉）则从下往上滑入（+dy），在下方则从上往下滑入（-dy）。
                return m_popup->geometry().center().y() < anchorRect.center().y()
                           ? kPopupSlidePx
                           : -kPopupSlidePx;
            }
        }
        return -kPopupSlidePx;
    }

    void onShow() {
        m_canClose = true;
        if (!m_closeGhost.isNull()) {
            m_closeGhost->hide();
            m_closeGhost->deleteLater();
            m_closeGhost.clear();
        }
        if (m_popup->property("wtfmlCustomOpenAnim").toBool()) {
            return;
        }
        if (!m_openGroup.isNull()) {
            m_openGroup->stop();
            m_openGroup->deleteLater();
            m_openGroup.clear();
        }
        if (!Anim::enabled()) {
            m_popup->setWindowOpacity(1.0);
            return;
        }
        const int dy = resolveSlideOffset();
        m_lastSlideOffset = dy;
        const QPoint target = m_popup->pos();
        m_popup->setWindowOpacity(0.0);
        auto *group = new QParallelAnimationGroup(m_popup);
        auto *fade = new QPropertyAnimation(m_popup, "windowOpacity", group);
        fade->setDuration(kPopupFadeMs);
        fade->setStartValue(0.0);
        fade->setEndValue(1.0);
        fade->setEasingCurve(QEasingCurve::OutCubic);
        group->addAnimation(fade);
        if (dy != 0) {
            m_popup->move(target + QPoint(0, dy));
            auto *slide = new QPropertyAnimation(m_popup, "pos", group);
            slide->setDuration(kPopupFadeMs);
            slide->setStartValue(target + QPoint(0, dy));
            slide->setEndValue(target);
            slide->setEasingCurve(QEasingCurve::OutCubic);
            group->addAnimation(slide);
        }
        m_openGroup = group;
        group->start(QAbstractAnimation::DeleteWhenStopped);
    }

    void onCloseOrHide() {
        // QComboBox 析构时会关闭从没展开过的弹层。只有显示过的这一轮才能生成一次残影。
        if (!m_canClose) return;
        m_canClose = false;
        if (!m_openGroup.isNull()) {
            m_openGroup->stop();
            m_openGroup->deleteLater();
            m_openGroup.clear();
        }
        const int dy = m_popup->property("wtfmlPopupSlideOffset").isValid()
                           ? m_popup->property("wtfmlPopupSlideOffset").toInt()
                           : m_lastSlideOffset;
        PopupCloseGhost *ghost = PopupCloseGhost::spawn(m_popup, dy);
        m_closeGhost = ghost;
        if (ghost != nullptr) {
            if (const auto *guard = anchorGuard()) {
                if (QWidget *anchor = guard->anchorWidget()) {
                    Popups::guardClosingAnchor(anchor, ghost);
                } else if (const QRect rect = guard->anchorGlobalRect(); rect.isValid()) {
                    Popups::guardClosingAnchorRect(rect, guard->anchorReplayHost(), ghost);
                }
            }
        }
        // 复位不透明度，确保同一弹层实例下次打开（或测试中关动效打开）不会残留中间透明值。
        m_popup->setWindowOpacity(1.0);
    }

    QPointer<QWidget> m_popup;
    QPointer<QParallelAnimationGroup> m_openGroup;
    QPointer<PopupCloseGhost> m_closeGhost;
    int m_lastSlideOffset = -kPopupSlidePx;
    bool m_canClose;
};

}  // namespace

// ---------------------------------------------------------------------------
// 对外那几个口子
// ---------------------------------------------------------------------------

void Popups::paintSurface(QPainter &painter, const QRectF &rect, qreal radius) {
    // 面只有一份出处：主页那张玻璃卡片（`GlassPopover`）。顶层浮层是 Qt 自己的弹出窗口、
    // 装不进窗口里，所以共用的是**画法**（圆角 + 玻璃）。底下一律垫页底色：
    // 弹层是无边框半透明的分层窗口，亚克力/云母下 DWM 背板也贴不上，不垫就透出底下的控件。
    GlassPopover::paintSurface(painter, rect, radius, true);
}

void Popups::preparePopup(QWidget *popup) {
    if (popup == nullptr) {
        return;
    }
    // Qt 给没挂这个旗标的 Popup 在 Windows 上注册带 CS_DROPSHADOW 的窗口类（方形阴影），要赶在 HWND 建出来之前关。
    const bool shadowed = popup->windowType() == Qt::Popup &&
                          QGuiApplication::platformName() == QLatin1String("windows");
    if (shadowed && !popup->windowFlags().testFlag(Qt::NoDropShadowWindowHint) && !popup->isVisible()) {
        popup->setWindowFlag(Qt::NoDropShadowWindowHint, true);
    }
    if (shadowed && popup->findChild<QObject *>(QStringLiteral("wtfmlPopupShadowFollower"), Qt::FindDirectChildrenOnly) == nullptr) {
        new PopupShadowFollower(popup);
    }
    if (popup->windowType() == Qt::Popup &&
        popup->findChild<QObject *>(QStringLiteral("wtfmlPopupMotion"), Qt::FindDirectChildrenOnly) == nullptr) {
        new PopupMotion(popup);
    }
    if (!popup->windowFlags().testFlag(Qt::FramelessWindowHint)) {
        // 没上屏之前改旗标都算数（QMenu 在 Polish 时平台窗口已经建了，Qt 会按新旗标重建）；
        // 已经显示出来再改，Qt 要先藏起来销毁重建，弹层会闪没。
        if (!popup->isVisible()) {
            popup->setWindowFlag(Qt::FramelessWindowHint, true);
        } else {
            qWarning("Popups::preparePopup: %s(%s) 显示后才补无边框，四角会露黑",  // i18n-ignore
                     popup->metaObject()->className(), qPrintable(popup->objectName()));
        }
    }
    popup->setAttribute(Qt::WA_TranslucentBackground, true);
    popup->setAttribute(Qt::WA_NoSystemBackground, true);
    // DWM 那一层要真 HWND：`applyPopupDwmStyle()` 里有 `winId()`，在弹层还没上屏时调它
    // 会**提前**把原生窗口造出来（挂在控件树里当子窗口，主窗口的「没有原生子窗口」那条就红了）。
    if (popup->windowHandle() != nullptr) {
        applyPopupDwmStyle(popup);
    }
}

void Popups::setSlideOffset(QWidget *popup, int dy) {
    if (popup != nullptr) popup->setProperty("wtfmlPopupSlideOffset", dy);
}

void Popups::setCustomOpenAnimation(QWidget *popup, bool custom) {
    if (popup != nullptr) popup->setProperty("wtfmlCustomOpenAnim", custom);
}

void Popups::animateOpen(QWidget *window, int slideFromY) {
    fadeIn(window, kPopupFadeMs, slideFromY);
}

void Popups::animateClose(QWidget *window, int slideToY) {
    PopupCloseGhost::spawn(window, slideToY);
}

void Popups::guardClosingAnchor(QWidget *anchor, QObject *guardOwner) {
    if (anchor == nullptr || guardOwner == nullptr) return;
    new ClosingAnchorGuard(anchor, QRect(), nullptr, guardOwner);
}

void Popups::guardClosingAnchorRect(const QRect &anchorGlobal, QWidget *replayHost, QObject *guardOwner) {
    if (!anchorGlobal.isValid() || guardOwner == nullptr) return;
    new ClosingAnchorGuard(nullptr, anchorGlobal, replayHost, guardOwner);
}

void Popups::installOutsidePressPolicy(QWidget *popup, OutsidePressPolicy policy) {
    if (popup == nullptr) return;
    if (auto *existing = dynamic_cast<OutsidePressGuard *>(
            popup->findChild<QObject *>(QStringLiteral("wtfmlPopupOutsidePressGuard"),
                                        Qt::FindDirectChildrenOnly))) {
        existing->setPolicy(std::move(policy));
        return;
    }
    new OutsidePressGuard(popup, std::move(policy));
}

void Popups::suppressAnchorReplay(QWidget *popup, QWidget *anchor) {
    if (popup == nullptr || anchor == nullptr) return;
    const QPointer<QWidget> anchorGuard(anchor);
    OutsidePressPolicy policy;
    policy.shouldSuppressReplay = [anchorGuard](const QPoint &globalPos) {
        if (anchorGuard.isNull() || !anchorGuard->isVisible()) return false;
        return anchorGuard->rect().contains(anchorGuard->mapFromGlobal(globalPos));
    };
    policy.replayHost = anchor;
    installOutsidePressPolicy(popup, std::move(policy));
    if (auto *guard = dynamic_cast<OutsidePressGuard *>(
            popup->findChild<QObject *>(QStringLiteral("wtfmlPopupOutsidePressGuard"),
                                        Qt::FindDirectChildrenOnly))) {
        guard->setAnchorMeta(anchor, QRect(), anchor);
    }
}

void Popups::suppressAnchorReplay(QWidget *popup, const QRect &anchorGlobal, QWidget *replayHost) {
    if (popup == nullptr || !anchorGlobal.isValid()) return;
    OutsidePressPolicy policy;
    policy.shouldSuppressReplay = [anchorGlobal](const QPoint &globalPos) {
        return anchorGlobal.contains(globalPos);
    };
    policy.replayHost = replayHost;
    installOutsidePressPolicy(popup, std::move(policy));
    if (auto *guard = dynamic_cast<OutsidePressGuard *>(
            popup->findChild<QObject *>(QStringLiteral("wtfmlPopupOutsidePressGuard"),
                                        Qt::FindDirectChildrenOnly))) {
        guard->setAnchorMeta(nullptr, anchorGlobal, replayHost);
    }
}

void Popups::suppressOutsideReplay(QWidget *popup) {
    if (popup == nullptr) return;
    OutsidePressPolicy policy;
    policy.shouldSuppressReplay = [](const QPoint &) { return true; };
    installOutsidePressPolicy(popup, std::move(policy));
}

void Popups::showTooltip(const QString &text, const QPoint &globalPos, const QWidget *anchor) {
    Q_UNUSED(anchor);  // 位置只看鼠标；参数留着，调用方不用跟着改
    if (text.isEmpty()) {
        return;
    }
    TooltipBubble *tip = bubble();
    const int maxWidth = qMin(kTooltipMaxTextWidth, qMax(120, tooltipScreenArea(globalPos).width() - 60));
    const bool wasVisible = tip->isVisible();
    // 亮着的时候文案没变就不重排：尺寸一动窗口就重建一次，鼠标还在动的时候那一下就是抖。
    if (!wasVisible || tip->body() != text) {
        tip->setBody(text, maxWidth);
    }
    tip->move(placeNearCursor(tip->size(), globalPos));
    tip->show();
    tip->raise();
    // 已经亮着（相邻控件之间换字）：原地换，不把淡入重弹一遍。
    if (!wasVisible) {
        tip->fadeIn(kTooltipFadeMs);
    }
    if (!g_tooltipDriver.isNull()) {
        g_tooltipDriver->noteShown(anchor, globalPos);
    }
}

void Popups::moveTooltipTo(const QPoint &globalPos) {
    TooltipBubble *tip = bubble();
    if (tip->isVisible()) {
        tip->move(placeNearCursor(tip->size(), globalPos));
    }
}

void Popups::hideTooltip() {
    if (!g_tooltipDriver.isNull()) {
        g_tooltipDriver->noteHidden();
    }
    TooltipBubble *tip = bubble();
    if (tip->isVisible()) {
        tip->stopFade();
        tip->hide();
    }
}

QRect Popups::tooltipGeometry() {
    return bubble()->geometry();
}

QString Popups::tooltipText() {
    TooltipBubble *tip = bubble();
    return tip->isVisible() ? tip->body() : QString();
}

bool Popups::tooltipVisible() {
    return bubble()->isVisible();
}

bool Popups::isTextButton(const QWidget *widget) {
    auto *button = qobject_cast<const QAbstractButton *>(widget);
    if (button == nullptr) {
        return false;
    }
    // 「文字按钮」= 屏幕上真的画着一句字的按钮。下面两种身上也有 text()，但那是给
    // 无障碍 / 验证工程读的，屏幕上只有一个图标：图标钮该有提示，别一起掐掉。
    //  · `Theme::markIconButton()` 过的（属性 `wtfmlButtonSize = "icon"`，实例文件那排 ⓘ / ✕）；
    //  · `QToolButton` 摆成 `ToolButtonIconOnly` 的。
    if (button->property("wtfmlButtonSize").toString() == QLatin1String("icon")) {
        return false;
    }
    if (auto *tool = qobject_cast<const QToolButton *>(button);
        tool != nullptr && tool->toolButtonStyle() == Qt::ToolButtonIconOnly) {
        return false;
    }
    return !button->text().trimmed().isEmpty();
}

Popups::ChevronRotator::ChevronRotator(QObject *parent, std::function<void(qreal)> onAngle,
                                       QWidget *host, qreal restAngle, qreal openAngle)
    : QObject(parent),
      m_host(host),
      m_onAngle(std::move(onAngle)),
      m_restAngle(restAngle),
      m_openAngle(openAngle),
      m_angle(restAngle) {
    applyAngle(m_restAngle);
}

void Popups::ChevronRotator::setOpen(bool open, bool animate) {
    const qreal target = open ? m_openAngle : m_restAngle;
    if (m_open == open && animate && m_anim != nullptr) {
        return;
    }
    m_open = open;
    if (m_anim != nullptr) {
        m_anim->stop();
        m_anim->deleteLater();
        m_anim = nullptr;
    }
    if (!animate || !Anim::enabled() || qFuzzyCompare(m_angle + 1.0, target + 1.0)) {
        applyAngle(target);
        return;
    }
    auto *anim = new QVariantAnimation(this);
    anim->setDuration(open ? kPopupFadeMs : kPopupCloseMs);
    anim->setStartValue(m_angle);
    anim->setEndValue(target);
    anim->setEasingCurve(QEasingCurve::OutCubic);
    QObject::connect(anim, &QVariantAnimation::valueChanged, this, [this](const QVariant &v) {
        applyAngle(v.toReal());
    });
    QObject::connect(anim, &QVariantAnimation::finished, this, [this, target, anim] {
        if (m_anim == anim) m_anim = nullptr;
        applyAngle(target);
    });
    m_anim = anim;
    anim->start(QAbstractAnimation::DeleteWhenStopped);
}

void Popups::ChevronRotator::watchPopup(QWidget *popup) {
    if (!m_watchedPopup.isNull() && m_watchedPopup.data() != popup) {
        m_watchedPopup->removeEventFilter(this);
    }
    m_watchedPopup = popup;
    if (popup == nullptr) {
        setOpen(false, true);
        return;
    }
    popup->installEventFilter(this);
    QObject::connect(popup, &QObject::destroyed, this, [this, popup] {
        if (m_watchedPopup.data() == popup) {
            m_watchedPopup = nullptr;
            setOpen(false, true);
        }
    });
    if (popup->isVisible()) {
        setOpen(true, true);
    }
}

bool Popups::ChevronRotator::eventFilter(QObject *watched, QEvent *event) {
    if (watched == m_watchedPopup.data()) {
        if (event->type() == QEvent::Show) {
            setOpen(true, true);
        } else if (event->type() == QEvent::Hide) {
            setOpen(false, true);
        }
    }
    return QObject::eventFilter(watched, event);
}

void Popups::ChevronRotator::applyAngle(qreal degrees) {
    const qreal lo = qMin(m_restAngle, m_openAngle);
    const qreal hi = qMax(m_restAngle, m_openAngle);
    m_angle = qBound(lo, degrees, hi);
    if (!m_host.isNull()) m_host->setProperty("wtfmlChevronAngle", m_angle);
    if (m_onAngle) m_onAngle(m_angle);
}

QAction *Popups::attachComboChevron(QComboBox *combo, const QString &tooltip) {
    if (combo == nullptr || combo->lineEdit() == nullptr) {
        return nullptr;
    }
    class ComboChevronController final : public QObject {
    public:
        ComboChevronController(QComboBox *target, const QString &tip)
            : QObject(target), m_combo(target) {
            setObjectName(QStringLiteral("wtfmlComboChevron"));
            QLineEdit *edit = target->lineEdit();
            m_action = edit->addAction(QIcon(), QLineEdit::TrailingPosition);
            if (!tip.isEmpty()) m_action->setToolTip(tip);
            m_rotator = new Popups::ChevronRotator(
                this,
                [this](qreal angle) {
                    if (m_action == nullptr) return;
                    m_action->setIcon(QIcon(VersionIcons::chevronRotated(angle, 14, Theme::tokens().secondary)));
                },
                target);
            Theme::follow(target, [this] {
                if (m_action == nullptr || m_rotator == nullptr) return;
                m_action->setIcon(QIcon(VersionIcons::chevronRotated(m_rotator->angle(), 14, Theme::tokens().secondary)));
            });
            QObject::connect(m_action, &QAction::triggered, this, [this] {
                if (m_combo.isNull()) return;
                QWidget *popup = m_combo->view() != nullptr ? m_combo->view()->window() : nullptr;
                if (popup != nullptr && popup->isVisible()) {
                    m_combo->hidePopup();
                } else {
                    m_combo->showPopup();
                }
            });
            attachViewWatcher();
        }

        QAction *action() const { return m_action; }

    protected:
        bool eventFilter(QObject *watched, QEvent *event) override {
            if (watched == m_view.data() && event->type() == QEvent::Show) {
                if (QWidget *popup = m_view->window()) {
                    if (QToolButton *btn = actionButton()) {
                        Popups::suppressAnchorReplay(popup, btn);
                    }
                }
            }
            return QObject::eventFilter(watched, event);
        }

    private:
        void attachViewWatcher() {
            if (m_combo.isNull()) return;
            QAbstractItemView *view = m_combo->view();
            if (view == nullptr || m_view.data() == view) return;
            if (!m_view.isNull()) m_view->removeEventFilter(this);
            m_view = view;
            m_view->installEventFilter(this);
            m_rotator->watchPopup(view);
        }

        QToolButton *actionButton() const {
            if (m_combo.isNull() || m_combo->lineEdit() == nullptr || m_action == nullptr) return nullptr;
            for (QToolButton *btn : m_combo->lineEdit()->findChildren<QToolButton *>(
                     QString(), Qt::FindDirectChildrenOnly)) {
                if (btn->defaultAction() == m_action) return btn;
            }
            return nullptr;
        }

        QPointer<QComboBox> m_combo;
        QPointer<QAbstractItemView> m_view;
        QAction *m_action = nullptr;
        Popups::ChevronRotator *m_rotator = nullptr;
    };

    if (QObject *existing = combo->findChild<QObject *>(
            QStringLiteral("wtfmlComboChevron"), Qt::FindDirectChildrenOnly)) {
        return static_cast<ComboChevronController *>(existing)->action();
    }
    auto *controller = new ComboChevronController(combo, tooltip);
    return controller->action();
}

void Popups::install(QApplication &app) {
    // Qt 自己那套"下拉卷帘"（系统开着组合框动画时）会先抓一张不透明截图卷出来，和我们的
    // 半透明弹层 + 滑入淡入打架：关掉，动效只走 ComboDecorator 那一份。
    QApplication::setEffectEnabled(Qt::UI_AnimateCombo, false);
    if (app.findChild<QObject *>(QStringLiteral("wtfmlTooltipDriver")) == nullptr) {
        new TooltipDriver(app);
    }
    if (app.findChild<QObject *>(QStringLiteral("wtfmlComboWatcher")) == nullptr) {
        new ComboWatcher(app);
    }
    if (app.findChild<QObject *>(QStringLiteral("wtfmlMenuGlass")) == nullptr) {
        new MenuGlass(app);
    }
}

