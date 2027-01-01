/**
 * @file WindowChrome.cpp
 * @brief Windows 原生外框与 Linux 无边框窗口的移动和缩放。
 */

#include "WindowChrome.hpp"

#include "Glass.hpp"
#include "Theme.hpp"
#include "WindowEdge.hpp"

#include <QAbstractButton>
#include <QAbstractItemView>
#include <QAbstractSlider>
#include <QAbstractSpinBox>
#include <QApplication>
#include <QComboBox>
#include <QDialog>
#include <QEvent>
#include <QGuiApplication>
#include <QLabel>
#include <QLineEdit>
#include <QMouseEvent>
#include <QPlainTextEdit>
#include <QRegion>
#include <QSet>
#include <QString>
#include <QTabBar>
#include <QTextEdit>
#include <QTimer>
#include <QWidget>
#include <QWindow>

#include <QtGlobal>

#include <algorithm>

// Linux 移植：此分支只在 Windows 目标或指定的 Windows 工具链启用。
#ifdef Q_OS_WIN
#  include <QtGui/qpa/qplatformwindow_p.h>
#  include <dwmapi.h>
#  include <windows.h>
#  include <windowsx.h>   // GET_X_LPARAM / GET_Y_LPARAM
// 手上这份 mingw 的 dwmapi.h 比 Win11 旧，这几个名字自己补（值取自 Windows SDK 的 dwmapi.h）。
#  ifndef DWMWA_WINDOW_CORNER_PREFERENCE
#    define DWMWA_WINDOW_CORNER_PREFERENCE 33
#  endif
#  ifndef DWMWCP_ROUND
#    define DWMWCP_ROUND 2
#  endif
#  define WTFML_DWMWA_USE_IMMERSIVE_DARK_MODE 20
#  define WTFML_DWMWA_BORDER_COLOR 34
#  define WTFML_DWMWA_CAPTION_COLOR 35
#  define WTFML_DWMWA_SYSTEMBACKDROP_TYPE 38
#  define WTFML_DWMWA_COLOR_NONE 0xFFFFFFFEu
#endif

namespace {

// Linux 移植：此分支只在 Windows 目标或指定的 Windows 工具链启用。
#ifdef Q_OS_WIN
/// 缩放边（看不见的那圈 + 1px 可见边）有多宽，物理像素。按窗口所在那块屏的 DPI 取，
/// 和 AdjustWindowRectExForDpi 用同一个 DPI（混用系统 DPI 会在非 100% 屏上差 1px）。
int resizeBorderPhysical(UINT dpi) {
    return GetSystemMetricsForDpi(SM_CXSIZEFRAME, dpi) + GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
}

/// 系统那一档缩放比（折物理 <-> 逻辑用）。用系统 DPI 而不是 QScreen：上面那两个度量是
/// 按系统 DPI 给的，验证工程跑 offscreen 时 QScreen 是个 1.0 的假屏。
qreal systemDpr() {
    HDC screen = GetDC(nullptr);
    if (screen == nullptr) return 1.0;
    const int dpi = GetDeviceCaps(screen, LOGPIXELSY);
    ReleaseDC(nullptr, screen);
    return dpi > 0 ? dpi / 96.0 : 1.0;
}

bool realWindowsPlatform() { return QGuiApplication::platformName() == QLatin1String("windows"); }

/// 失焦也让 DWM 按激活态画亚克力 / 云母（文件头【失焦不退色】）。WTFML_KEEP_BACKDROP_ACTIVE=0 关掉，回到系统默认的失焦退色。
bool keepBackdropActive() {
    return Glass::systemBackdrop() && qEnvironmentVariable("WTFML_KEEP_BACKDROP_ACTIVE") != QLatin1String("0");
}

/// 窗口最小尺寸换算成新 DPI 下的外框物理尺寸（含当前窗框差）。
QSize minimumFrameSizePhysical(const QWidget *window, UINT dpi) {
    if (window == nullptr) return QSize();
    const QSize minClient = window->minimumSize();
    if (minClient.isEmpty()) return QSize();
    const QSize extra = window->frameGeometry().size() - window->size();
    const qreal factor = dpi > 0 ? qreal(dpi) / 96.0 : window->devicePixelRatioF();
    return QSize(qCeil(minClient.width() * factor) + qMax(0, qRound(extra.width() * factor)),
                 qCeil(minClient.height() * factor) + qMax(0, qRound(extra.height() * factor)));
}

/// 这个 RECT 是不是落在某块显示器上的正常矩形；-32000 附近是最小化哨兵，不当正常位置。
bool rectOnAnyMonitor(const RECT &rect) {
    if (rect.right <= rect.left || rect.bottom <= rect.top) return false;
    if (rect.left <= -30000 || rect.top <= -30000) return false;
    return MonitorFromRect(&rect, MONITOR_DEFAULTTONULL) != nullptr;
}

bool dpiSuggestedRectUsable(const QWidget *window, const RECT &rect, UINT newDpi) {
    if (!rectOnAnyMonitor(rect)) return false;
    const QSize minFrame = minimumFrameSizePhysical(window, newDpi);
    if (minFrame.isEmpty()) return true;
    return rect.right - rect.left >= minFrame.width() && rect.bottom - rect.top >= minFrame.height();
}

/// Qt 处理 WM_DPICHANGED 前把屏外 / 最小化哨兵 / 小于最小尺寸的 suggested rect 夹回
/// 某个可用区里的正常外框矩形：旧正常矩形按新旧 DPI 缩放；旧矩形也不可信时按窗口
/// 正常逻辑尺寸在显示器可用区内居中。
RECT safeDpiSuggestedRect(const QWidget *window, HWND hwnd, UINT newDpi, const RECT &suggested) {
    const UINT oldDpi = hwnd != nullptr ? GetDpiForWindow(hwnd) : 0;
    WINDOWPLACEMENT wp{};
    wp.length = sizeof(wp);
    RECT base{};
    bool haveBase = false;
    if (hwnd != nullptr && GetWindowPlacement(hwnd, &wp)) {
        if (IsIconic(hwnd) || wp.showCmd == SW_SHOWMINIMIZED) {
            base = wp.rcNormalPosition;
            haveBase = rectOnAnyMonitor(base);
        } else if (GetWindowRect(hwnd, &base)) {
            haveBase = rectOnAnyMonitor(base);
        }
    }
    if (haveBase) {
        const qreal scale = oldDpi > 0 && newDpi > 0 ? qreal(newDpi) / qreal(oldDpi) : 1.0;
        const LONG width = qMax<LONG>(1, LONG(qRound((base.right - base.left) * scale)));
        const LONG height = qMax<LONG>(1, LONG(qRound((base.bottom - base.top) * scale)));
        base = RECT{base.left, base.top, base.left + width, base.top + height};
    } else {
        HMONITOR monitor = hwnd != nullptr ? MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST) : nullptr;
        if (monitor == nullptr) monitor = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (monitor == nullptr || !GetMonitorInfoW(monitor, &mi)) return suggested;
        QSize logical = window != nullptr ? window->normalGeometry().size() : QSize();
        if (window != nullptr && (logical.isEmpty() || logical.width() < window->minimumWidth() ||
                                  logical.height() < window->minimumHeight())) {
            logical = window->minimumSize();
        }
        if (logical.isEmpty()) logical = QSize(1024, 620);
        const qreal factor = newDpi > 0 ? qreal(newDpi) / 96.0
                                       : (window != nullptr ? window->devicePixelRatioF() : 1.0);
        const QSize extra = window != nullptr ? window->frameGeometry().size() - window->size() : QSize();
        const LONG width = qMax<LONG>(1, LONG(qCeil(logical.width() * factor)) +
                                             qMax(0, qRound(extra.width() * factor)));
        const LONG height = qMax<LONG>(1, LONG(qCeil(logical.height() * factor)) +
                                              qMax(0, qRound(extra.height() * factor)));
        const LONG workW = mi.rcWork.right - mi.rcWork.left;
        const LONG workH = mi.rcWork.bottom - mi.rcWork.top;
        const LONG widthClamped = qBound<LONG>(1, width, qMax<LONG>(1, workW));
        const LONG heightClamped = qBound<LONG>(1, height, qMax<LONG>(1, workH));
        const LONG left = mi.rcWork.left + qMax<LONG>(0, (workW - widthClamped) / 2);
        const LONG top = mi.rcWork.top + qMax<LONG>(0, (workH - heightClamped) / 2);
        base = RECT{left, top, left + widthClamped, top + heightClamped};
    }

    HMONITOR monitor = MonitorFromRect(&base, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (monitor == nullptr || !GetMonitorInfoW(monitor, &mi)) return base;
    const LONG workW = qMax<LONG>(1, mi.rcWork.right - mi.rcWork.left);
    const LONG workH = qMax<LONG>(1, mi.rcWork.bottom - mi.rcWork.top);
    const QSize minFrame = minimumFrameSizePhysical(window, newDpi);
    LONG width = base.right - base.left;
    LONG height = base.bottom - base.top;
    if (!minFrame.isEmpty()) {
        width = qMax(width, qMin<LONG>(minFrame.width(), workW));
        height = qMax(height, qMin<LONG>(minFrame.height(), workH));
    }
    width = qBound<LONG>(1, width, workW);
    height = qBound<LONG>(1, height, workH);
    LONG left = base.left;
    LONG top = base.top;
    if (left + width > mi.rcWork.right) left = mi.rcWork.right - width;
    if (top + height > mi.rcWork.bottom) top = mi.rcWork.bottom - height;
    if (left < mi.rcWork.left) left = mi.rcWork.left;
    if (top < mi.rcWork.top) top = mi.rcWork.top;
    return RECT{left, top, left + width, top + height};
}
#endif

#ifdef Q_OS_LINUX
constexpr int kLinuxResizeBorder = 6;

/// 用遮罩把鼠标热区限制在外沿，中央仍由正常控件处理。
class LinuxResizeBorder final : public QWidget {
public:
    explicit LinuxResizeBorder(QWidget *window) : QWidget(window) {
        setObjectName(QStringLiteral("linuxWindowResizeBorder"));
        setMouseTracking(true);
        window->installEventFilter(this);
        syncGeometry();
    }

protected:
    bool eventFilter(QObject *watched, QEvent *event) override {
        if (watched == parentWidget() &&
            (event->type() == QEvent::Resize || event->type() == QEvent::WindowStateChange ||
             event->type() == QEvent::Show)) {
            syncGeometry();
        }
        return QWidget::eventFilter(watched, event);
    }

    void mouseMoveEvent(QMouseEvent *event) override {
        const Qt::Edges edges = edgesAt(event->position().toPoint());
        const bool horizontal = edges.testAnyFlags(Qt::LeftEdge | Qt::RightEdge);
        const bool vertical = edges.testAnyFlags(Qt::TopEdge | Qt::BottomEdge);
        if (horizontal && vertical) {
            setCursor(edges.testFlag(Qt::LeftEdge) == edges.testFlag(Qt::TopEdge)
                          ? Qt::SizeFDiagCursor : Qt::SizeBDiagCursor);
        } else if (horizontal) {
            setCursor(Qt::SizeHorCursor);
        } else if (vertical) {
            setCursor(Qt::SizeVerCursor);
        }
    }

    void mousePressEvent(QMouseEvent *event) override {
        QWindow *handle = parentWidget()->windowHandle();
        const Qt::Edges edges = edgesAt(event->position().toPoint());
        if (event->button() != Qt::LeftButton || edges == Qt::Edges{}) {
            event->ignore();
            return;
        }
        if (handle != nullptr) handle->startSystemResize(edges);
        event->accept();
    }

private:
    void syncGeometry() {
        QWidget *target = parentWidget();
        setGeometry(target->rect());
        setMask(QRegion(rect()) - QRegion(rect().adjusted(kLinuxResizeBorder, kLinuxResizeBorder,
                                                         -kLinuxResizeBorder, -kLinuxResizeBorder)));
        setVisible(!target->isMaximized() && !target->isFullScreen());
        raise();
    }

    Qt::Edges edgesAt(const QPoint &point) const {
        const bool top = point.y() < kLinuxResizeBorder;
        const bool bottom = point.y() >= height() - kLinuxResizeBorder;
        const bool left = point.x() < kLinuxResizeBorder;
        const bool right = point.x() >= width() - kLinuxResizeBorder;
        Qt::Edges edges;
        const int corner = kLinuxResizeBorder * 2;
        if (left || ((top || bottom) && point.x() < corner)) edges |= Qt::LeftEdge;
        if (right || ((top || bottom) && point.x() >= width() - corner)) edges |= Qt::RightEdge;
        if (top || ((left || right) && point.y() < corner)) edges |= Qt::TopEdge;
        if (bottom || ((left || right) && point.y() >= height() - corner)) edges |= Qt::BottomEdge;
        return edges;
    }
};
#endif

}  // namespace

WindowChrome::WindowChrome(QWidget *window, QWidget *strip, QObject *parent)
    : QObject(parent), m_window(window), m_strip(strip) {
    if (m_window == nullptr) return;
// Linux 移植：此分支只在 Windows 目标或指定的 Windows 工具链启用。
#ifdef Q_OS_WIN
    // 半透明必须在 HWND 出来之前说：系统背板要透过客户区露出来。纯色 / 风景底那几档整窗
    // 都画不透明像素，开着它也没有区别。
    if (realWindowsPlatform()) m_window->setAttribute(Qt::WA_TranslucentBackground, true);
#endif
    m_window->installEventFilter(this);
#ifdef Q_OS_LINUX
    if (m_window->windowFlags().testFlag(Qt::FramelessWindowHint)) new LinuxResizeBorder(m_window);
#endif
    // 换档、换深浅：重贴背板类型和深色标题区。
    Theme::follow(m_window, [this] { applyFrame(); });
}

void WindowChrome::setStrip(QWidget *strip) { m_strip = strip; }

void WindowChrome::addDragStrip(QWidget *strip) {
    if (strip != nullptr) m_extraStrips.append(strip);
}

int WindowChrome::resizeBorder() {
// Linux 移植：此分支只在 Windows 目标或指定的 Windows 工具链启用。
#ifdef Q_OS_WIN
    return qCeil(resizeBorderPhysical(GetDpiForSystem()) / systemDpr());
#else
    return 0;
#endif
}

void WindowChrome::applyFrame() {
// Linux 移植：此分支只在 Windows 目标或指定的 Windows 工具链启用。
#ifdef Q_OS_WIN
    // offscreen 平台给的 winId() 是个非空假句柄，整层只在真 windows 平台上做。
    if (m_window == nullptr || !realWindowsPlatform() || m_window->windowHandle() == nullptr) return;
    // 关掉再打开：Qt 销毁了平台窗口，Show 事件到这儿时新的还没建出来（handle() 为空，winId() 也给不出 HWND）。
    // 这一拍什么都不做的话，新 HWND 带着系统标题栏就这么上屏了（customMargins 没人再贴）。下一拍平台窗口在了再贴。
    if (m_window->windowHandle()->handle() == nullptr) {
        if (m_window->isVisible() && !m_retryPending) {
            m_retryPending = true;
            QTimer::singleShot(0, this, [this] {
                m_retryPending = false;
                applyFrame();
            });
        }
        return;
    }
    // 句柄从 QWindow 取：QWidget::winId() 缓存着上一个（已销毁的）HWND，新平台窗口建出来之后它还没更新
    // （实测：旧 HWND 的 GetWindowLong 全是 0，AdjustWindowRect 算出 customMargins = 0，重贴等于没贴）。
    const HWND hwnd = reinterpret_cast<HWND>(m_window->windowHandle()->winId());
    if (hwnd == nullptr) return;
    // 最小化时不要改 customMargins / 重贴几何：Qt/Win32 可能把最小化哨兵和最小尺寸
    // 写进正常位置；等还原到非 iconic 后再补贴（见 eventFilter 的 WindowStateChange）。
    if (IsIconic(hwnd)) {
        m_frameApplyPending = true;
        return;
    }
    m_frameApplyPending = false;

    // 1) 标题栏收进客户区：顶上那一段非客户区（标题 + 上边框）给负的 customMargins。
    // Win11 连左右下三边一起收，那是 handleNativeEvent 的 WM_NCCALCSIZE 做的（文件头【窗口边不画线】）；
    // customMargins 在那里只用来让 Qt 最大化时算对边距，收过一次就不再改 —— 改它 Qt 会顺手改窗口大小。
    // 最大化时那一档也在 WM_NCCALCSIZE 里自己算（见那边）。
    const bool edgeless = WindowEdge::enabled();
    RECT frame{0, 0, 0, 0}, wr{}, cr{};
    POINT origin{0, 0};
    GetWindowRect(hwnd, &wr);
    GetClientRect(hwnd, &cr);
    ClientToScreen(hwnd, &origin);
    const LONG style = GetWindowLongW(hwnd, GWL_STYLE);
    const LONG exStyle = GetWindowLongW(hwnd, GWL_EXSTYLE);
    AdjustWindowRectExForDpi(&frame, DWORD(style), FALSE, DWORD(exStyle), GetDpiForWindow(hwnd));
    const QMargins margins(0, int(frame.top), 0, 0);
    const bool stale = !m_marginsApplied || margins != m_appliedMargins;
    m_marginsApplied = true;  // 先记：setCustomMargins 会同步回来一条 WM_NCCALCSIZE
    if (auto *native = m_window->windowHandle()->nativeInterface<QNativeInterface::Private::QWindowsWindow>();
        native != nullptr && stale && (!edgeless || native->customMargins().isNull())) {
        native->setCustomMargins(margins);
        m_appliedMargins = margins;
    }

    // 1b) 新 HWND 还带着系统边框：重算非客户区，客户区保持 Qt 要的位置（横向）和大小。
    if (edgeless && !IsZoomed(hwnd)) {
        if (cr.right != wr.right - wr.left || cr.bottom != wr.bottom - wr.top) {
            SetWindowPos(hwnd, nullptr, origin.x, wr.top, cr.right, cr.bottom, SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
        }
    } else if (margins.top() < 0 && !IsZoomed(hwnd)) {
        // Win10：同一个平台窗口对象换了新 HWND 时，Qt 记着 customMargins 没变，不会再触发 SWP_FRAMECHANGED，
        // 新 HWND 的系统标题栏就留着。客户区顶比窗口顶低一截 = 标题栏还在：窗口矮一截、重算非客户区
        // （Qt 的 WM_NCCALCSIZE 按记着的 customMargins 把客户区顶上去，客户区尺寸不变）。
        origin = POINT{0, 0};
        ClientToScreen(hwnd, &origin);
        GetWindowRect(hwnd, &wr);
        const int caption = origin.y - wr.top;
        if (caption > 0) {
            SetWindowPos(hwnd, nullptr, wr.left, wr.top, wr.right - wr.left, wr.bottom - wr.top - caption,
                         SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
        }
    }

    // 2) 圆角、深浅、标题区不着色。
    const DWORD corner = DWMWCP_ROUND;
    DwmSetWindowAttribute(hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &corner, sizeof(corner));
    const BOOL dark = Theme::tokens().page.lightness() < 128 ? TRUE : FALSE;
    DwmSetWindowAttribute(hwnd, WTFML_DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));
    const COLORREF none = WTFML_DWMWA_COLOR_NONE;
    DwmSetWindowAttribute(hwnd, WTFML_DWMWA_CAPTION_COLOR, &none, sizeof(none));
    // 窗口边不要线：把系统那条 1px 硬边去掉（Win11 才认这一项，旧系统返回错误、忽略）；
    // WTFML_WINDOW_EDGE=0 时还给系统默认色；Win10 及以下不动系统边。
    if (WindowEdge::supported()) {
        const COLORREF border = WindowEdge::enabled() ? WTFML_DWMWA_COLOR_NONE : 0xFFFFFFFFu;  // DWMWA_COLOR_DEFAULT
        DwmSetWindowAttribute(hwnd, WTFML_DWMWA_BORDER_COLOR, &border, sizeof(border));
    }

    // 3) 系统背板（文件头"为什么只从底边往上扩"）。用不了的系统上这两句返回错误，忽略。
    const Glass::Mode mode = Glass::effectiveMode();
    const bool system = mode == Glass::Mode::Acrylic || mode == Glass::Mode::Mica;
    const MARGINS extend{0, 0, 0, system ? 10000 : 0};
    DwmExtendFrameIntoClientArea(hwnd, &extend);
    const int backdrop = mode == Glass::Mode::Acrylic ? 3 : (mode == Glass::Mode::Mica ? 2 : 1);
    DwmSetWindowAttribute(hwnd, WTFML_DWMWA_SYSTEMBACKDROP_TYPE, &backdrop, sizeof(backdrop));
    // 换档时窗口可能正失焦：换进亚克力 / 云母补一句激活态，换走还回真实状态（-1 = 不重画非客户区）。
    DefWindowProcW(hwnd, WM_NCACTIVATE, keepBackdropActive() || GetForegroundWindow() == hwnd, -1);
    m_window->update();
#endif
}

bool WindowChrome::handleNativeEvent(void *message, qintptr *result) {
// Linux 移植：此分支只在 Windows 目标或指定的 Windows 工具链启用。
#ifdef Q_OS_WIN
    if (m_window == nullptr || message == nullptr || result == nullptr) return false;
    MSG *msg = static_cast<MSG *>(message);
    switch (msg->message) {
    case WM_MOVE:
        // Windows 把最小化窗口移到 -32000 附近会发 WM_MOVE；最小化期间不让它流进 Qt
        // 几何状态（handleMoved 自己也有 IsIconic，这里在 Qt 消息 switch 之前挡掉）。
        if (IsIconic(msg->hwnd)) return true;
        return false;
    case WM_SIZE:
        // 最小化窗口仍可能收到 SIZE_RESTORED / SIZE_MAXIMIZED（显示器热插拔 / DPI 变化时
        // 实测会出现）：Qt 的 handleResized 对这两档没有 IsIconic 保护，会读 rcNormalPosition
        // 并把 Qt windowState 翻成 WindowNoState。这里只放行 SIZE_MINIMIZED。
        if (IsIconic(msg->hwnd) && msg->wParam != SIZE_MINIMIZED) return true;
        return false;
    case WM_DPICHANGED: {
        // suggested rect 可能是 -32000 最小化哨兵，或小于最小尺寸：交给 Qt 前夹回屏内正常
        // 矩形，避免 handleDpiChanged 的 SetWindowPos 把 rcNormalPosition 写坏。
        if (msg->lParam != 0) {
            RECT *suggested = reinterpret_cast<RECT *>(msg->lParam);
            const UINT newDpi = HIWORD(msg->wParam);
            if (!dpiSuggestedRectUsable(m_window, *suggested, newDpi))
                *suggested = safeDpiSuggestedRect(m_window, msg->hwnd, newDpi, *suggested);
        }
        // 标题栏高度跟着 DPI 变，等 Qt 把这一条处理完再按新 DPI 重收一次。
        QTimer::singleShot(0, this, [this] { applyFrame(); });
        return false;
    }
    case WM_NCACTIVATE:
        // 失焦也按激活交给系统：DWM 只在激活态画亚克力 / 云母（文件头【失焦不退色】）。焦点、键盘走 WM_ACTIVATE，不受影响。
        if (!keepBackdropActive()) return false;
        *result = DefWindowProcW(msg->hwnd, WM_NCACTIVATE, TRUE, msg->lParam);
        return true;
    case WM_NCCALCSIZE: {
        // 最大化：窗口矩形四边各伸出屏外一圈缩放边。按 customMargins 那套算，顶边会跟着标题栏一起收、
        // 落到屏幕上沿往上一圈缩放边的地方（内容最上面那几像素在屏外）；左右下给可见边的那 1px 也会出屏。
        // 这一档自己算：系统默认结果的左右下正好贴屏，顶边改成窗口上沿往下一圈缩放边。
        if (msg->wParam == FALSE) return false;
        auto *params = reinterpret_cast<NCCALCSIZE_PARAMS *>(msg->lParam);
        m_zoomedFrame = IsZoomed(msg->hwnd) != FALSE;
        if (!m_zoomedFrame) {
            // Win11 平时：客户区 = 整个窗口矩形，系统没有地方画那 1px 可见边（文件头【窗口边不画线】）。
            if (!m_marginsApplied || !WindowEdge::enabled() || IsIconic(msg->hwnd)) return false;
            *result = 0;
            return true;
        }
        const LONG windowTop = params->rgrc[0].top;
        DefWindowProcW(msg->hwnd, msg->message, msg->wParam, msg->lParam);
        params->rgrc[0].top = windowTop + resizeBorderPhysical(GetDpiForWindow(msg->hwnd));
        *result = 0;
        return true;
    }
    case WM_GETMINMAXINFO: {
        // 从最大化还原时系统先问这一条，Qt 记着的还是最大化那档的边距，会把最小尺寸多算一圈边框、窗口被顶宽。
        const QWindow *handle = m_window->windowHandle();
        if (!m_marginsApplied || !WindowEdge::enabled() || handle == nullptr) return false;
        auto *info = reinterpret_cast<MINMAXINFO *>(msg->lParam);
        const qreal dpr = handle->devicePixelRatio();
        const QSize least = handle->minimumSize(), most = handle->maximumSize();
        if (least.width() > 0) info->ptMinTrackSize.x = qRound(least.width() * dpr);
        if (least.height() > 0) info->ptMinTrackSize.y = qRound(least.height() * dpr);
        if (most.width() < QWIDGETSIZE_MAX) info->ptMaxTrackSize.x = qRound(most.width() * dpr);
        if (most.height() < QWIDGETSIZE_MAX) info->ptMaxTrackSize.y = qRound(most.height() * dpr);
        *result = 0;
        return true;
    }
    case WM_GETDPISCALEDSIZE: {
        // 换到 DPI 不同的屏：窗口就是客户区，按比例缩放即可。Qt 会再减一遍 customMargins，窗口就矮了一截。
        RECT wr{};
        const UINT dpi = GetDpiForWindow(msg->hwnd);
        if (!m_marginsApplied || !WindowEdge::enabled() || IsZoomed(msg->hwnd) || IsIconic(msg->hwnd) || dpi == 0 ||
            !GetWindowRect(msg->hwnd, &wr)) {
            return false;
        }
        auto *size = reinterpret_cast<SIZE *>(msg->lParam);
        size->cx = MulDiv(wr.right - wr.left, int(msg->wParam), int(dpi));
        size->cy = MulDiv(wr.bottom - wr.top, int(msg->wParam), int(dpi));
        *result = TRUE;
        return true;
    }
    case WM_ENTERSIZEMOVE:
        m_inSizeMove = true;
        return false;
    case WM_EXITSIZEMOVE:
        m_inSizeMove = false;
        return false;
    case WM_WINDOWPOSCHANGING: {
        // 自己拖窗的窗口不要 Win+←/→ 的键盘贴靠（拖动的贴靠在上面已经不会发生）。键盘贴靠不进系统的移动循环、
        // 也不是跨线程 SetWindowPos（实测 InSendMessageEx 为 0），带的标志位含 0x80000（Qt 自己的 resize、DPI 变化、
        // 显示隐藏都不带），而且一定改大小。所以：循环外、没最小化、改大小、带这一位 = 贴靠，把大小和位置都按住。
        // shortcut: 0x80000 是未公开的标志位，在 Win11 实测；换了系统版本若贴靠又出现，来这里重新量标志位。
        // 从最大化还原的那一下不给 Qt：它拿最大化的边距校正布局最小尺寸，窗口会被撑大一圈（最小尺寸由 WM_GETMINMAXINFO 保住）。
        if (m_zoomedFrame && WindowEdge::enabled() && !IsZoomed(msg->hwnd) && !IsIconic(msg->hwnd)) {
            *result = DefWindowProcW(msg->hwnd, msg->message, msg->wParam, msg->lParam);
            return true;
        }
        if (!m_ownMove || m_inSizeMove || IsZoomed(msg->hwnd) || m_window->isMaximized()) return false;
        auto *pos = reinterpret_cast<WINDOWPOS *>(msg->lParam);
        if ((pos->flags & SWP_NOSIZE) != 0 || (pos->flags & 0x80000) == 0 || IsIconic(msg->hwnd)) return false;
        pos->flags |= SWP_NOSIZE | SWP_NOMOVE;
        return false;
    }
    case WM_NCLBUTTONDBLCLK:
        // 双击上 / 下 / 左 / 右边框：系统把窗口纵向（横向）贴满工作区，这也是一种贴靠，吃掉。
        if (m_ownMove && msg->wParam >= HTLEFT && msg->wParam <= HTBOTTOMRIGHT) {
            *result = 0;
            return true;
        }
        return false;
    case WM_NCHITTEST: {
        RECT wr{};
        if (GetWindowRect(msg->hwnd, &wr) == FALSE) return false;
        // 1) 上沿那一圈 = 缩放边（标题栏收进客户区之后，上边没有系统边框可拖了）。
        if (!IsZoomed(msg->hwnd)) {
            const int px = GET_X_LPARAM(msg->lParam) - wr.left;
            const int py = GET_Y_LPARAM(msg->lParam) - wr.top;
            const int band = resizeBorderPhysical(GetDpiForWindow(msg->hwnd));
            const int w = wr.right - wr.left;
            if (py >= 0 && py < band) {
                *result = px < band * 2 ? HTTOPLEFT : (px >= w - band * 2 ? HTTOPRIGHT : HTTOP);
                return true;
            }
            // 左右下三边的系统边框也收掉了，照样自己认；做窄一点，别压住贴边的滚动条和按钮。
            const int side = band / 2;
            const int h = wr.bottom - wr.top;
            const bool left = px < side, right = px >= w - side, bottom = py >= h - side;
            const bool fixed = m_window->minimumWidth() == m_window->maximumWidth() ||
                               m_window->minimumHeight() == m_window->maximumHeight();
            if (WindowEdge::enabled() && !fixed && (left || right || bottom)) {
                if (py >= h - band * 2 && px < band * 2) *result = HTBOTTOMLEFT;
                else if (py >= h - band * 2 && px >= w - band * 2) *result = HTBOTTOMRIGHT;
                else *result = left ? HTLEFT : (right ? HTRIGHT : HTBOTTOM);
                return true;
            }
        }
        // 2) 拖拽区的空白处 = HTCAPTION（系统拖窗、贴边吸附都白拿）；子控件那一格不认。
        // 普通主窗口继续自己拖。最大化后让系统处理标题栏的拖动还原和双击，保留正常窗口的几何。
        if (m_ownMove && !IsZoomed(msg->hwnd)) return false;
        const QPoint local = hitTestPoint(message);
        QList<QWidget *> strips;
        if (m_strip != nullptr) strips.append(m_strip);
        for (const QPointer<QWidget> &s : std::as_const(m_extraStrips)) {
            if (s != nullptr) strips.append(s.data());
        }
        for (QWidget *strip : std::as_const(strips)) {
            if (!strip->isVisible()) continue;
            const QRect bar(strip->mapTo(m_window, QPoint(0, 0)), strip->size());
            if (!bar.contains(local)) continue;
            if (strip->childAt(local - bar.topLeft()) != nullptr) return false;
            *result = HTCAPTION;
            return true;
        }
        return false;
    }
    default:
        break;
    }
#else
    Q_UNUSED(message);
    Q_UNUSED(result);
#endif
    return false;
}

bool WindowChrome::isDragBlank(const QWidget *under, const QWidget *window) {
    if (under == nullptr || window == nullptr) return false;
    for (const QWidget *w = under; w != nullptr && w != window; w = w->parentWidget()) {
        if (w->testAttribute(Qt::WA_SetCursor) && w->cursor().shape() != Qt::ArrowCursor) return false;
        // 控件自己的内部子件（表头视口、编辑框的内部控件…）也算控件，不管它们的类是什么。
        if (qobject_cast<const QAbstractButton *>(w) || qobject_cast<const QLineEdit *>(w) ||
            qobject_cast<const QAbstractSpinBox *>(w) || qobject_cast<const QComboBox *>(w) ||
            qobject_cast<const QAbstractItemView *>(w) || qobject_cast<const QAbstractSlider *>(w) ||
            qobject_cast<const QTextEdit *>(w) || qobject_cast<const QPlainTextEdit *>(w) ||
            qobject_cast<const QTabBar *>(w)) {
            return false;
        }
    }
    if (under == window) return true;
    if (const auto *label = qobject_cast<const QLabel *>(under)) {
        return !(label->textInteractionFlags() & (Qt::TextSelectableByMouse | Qt::LinksAccessibleByMouse));
    }
    // shortcut: 只认这几种纯容器；自绘的可点卡片是自己的类，一律不算空白，新增纯容器类要加进这里。
    static const QSet<QByteArray> plain{"QWidget",    "QFrame",         "QStackedWidget", "QTabWidget",
                                        "QGroupBox",  "ThemeBackground", "Glass::Backdrop"};
    return plain.contains(under->metaObject()->className()) || qobject_cast<const QDialog *>(under) != nullptr;
}

bool WindowChrome::handleBlankPress(QEvent *event) {
    const auto *me = static_cast<QMouseEvent *>(event);
    if (me->button() != Qt::LeftButton || m_window->isFullScreen() || m_window->windowHandle() == nullptr) return false;
    const QPoint global = me->globalPosition().toPoint();
#ifdef Q_OS_LINUX
    // Wayland 不提供跨窗口的全局坐标，按当前窗口内的事件位置查找子控件。
    const QWidget *under = m_window->childAt(me->position().toPoint());
    if (under == nullptr) under = m_window;
    const bool handleStrips = m_window->windowFlags().testFlag(Qt::FramelessWindowHint);
#else
    const QWidget *under = QApplication::widgetAt(global);
    if (under == nullptr || under->window() != m_window) return false;
    const bool handleStrips = m_ownMove;
#endif
    const bool onStrip = handleStrips && (under == m_strip ||
        std::any_of(m_extraStrips.cbegin(), m_extraStrips.cend(),
                    [under](const QPointer<QWidget> &strip) { return strip.data() == under; }));
    if (!onStrip && !isDragBlank(under, m_window)) return false;
    // 双击只在窗口能最大化时有意义；不能最大化的窗口里，第二下照样是一次拖窗的开始。
    const bool canMaximize = m_window->windowFlags() & Qt::WindowMaximizeButtonHint;
    const bool second = canMaximize &&
                        (event->type() == QEvent::MouseButtonDblClick ||
                         (m_blankClock.isValid() && !m_blankClock.hasExpired(QApplication::doubleClickInterval()) &&
                          (global - m_blankPos).manhattanLength() <= QApplication::startDragDistance()));
    if (second) {
        m_blankClock.invalidate();
        m_window->isMaximized() ? m_window->showNormal() : m_window->showMaximized();
        return true;
    }
    m_blankClock.restart();
    m_blankPos = global;
    if (m_ownMove && !m_window->isMaximized()) {
        beginOwnMove();
    } else {
        m_window->windowHandle()->startSystemMove();
    }
    return true;
}

void WindowChrome::beginOwnMove() {
// Linux 移植：此分支只在 Windows 目标或指定的 Windows 工具链启用。
#ifdef Q_OS_WIN
    if (!realWindowsPlatform()) {
        m_window->windowHandle()->startSystemMove();  // offscreen 没有真 HWND 可搬
        return;
    }
    const HWND hwnd = reinterpret_cast<HWND>(m_window->windowHandle()->winId());
    POINT cursor{};
    RECT wr{};
    if (hwnd == nullptr || !GetCursorPos(&cursor) || !GetWindowRect(hwnd, &wr)) return;
    m_moveOffset = QPoint(wr.left - cursor.x, wr.top - cursor.y);
    m_moveDpi = GetDpiForWindow(hwnd);
    if (m_moveTimer == nullptr) {
        m_moveTimer = new QTimer(this);
        m_moveTimer->setInterval(8);
        connect(m_moveTimer, &QTimer::timeout, this, &WindowChrome::stepOwnMove);
    }
    m_moveTimer->start();
#endif
}

void WindowChrome::stepOwnMove() {
// Linux 移植：此分支只在 Windows 目标或指定的 Windows 工具链启用。
#ifdef Q_OS_WIN
    const HWND hwnd = m_window != nullptr && m_window->windowHandle() != nullptr
                          ? reinterpret_cast<HWND>(m_window->windowHandle()->winId())
                          : nullptr;
    // 左键松开（含系统按键互换）、窗口没了、最小化 = 收手。窗口留在松手的地方。
    const int button = GetSystemMetrics(SM_SWAPBUTTON) != 0 ? VK_RBUTTON : VK_LBUTTON;
    POINT cursor{};
    if (hwnd == nullptr || (GetAsyncKeyState(button) & 0x8000) == 0 || IsIconic(hwnd) || IsZoomed(hwnd) ||
        !GetCursorPos(&cursor)) {
        m_moveTimer->stop();
        return;
    }
    // 拖到 DPI 不同的屏上，系统会换窗口大小：偏移按新旧 DPI 之比换算，鼠标还指着窗口里同一个相对位置。
    const unsigned dpi = GetDpiForWindow(hwnd);
    if (dpi != m_moveDpi && dpi != 0 && m_moveDpi != 0) {
        m_moveOffset = m_moveOffset * int(dpi) / int(m_moveDpi);
        m_moveDpi = dpi;
    }
    RECT wr{};
    if (GetWindowRect(hwnd, &wr) && wr.left == cursor.x + m_moveOffset.x() && wr.top == cursor.y + m_moveOffset.y()) return;
    SetWindowPos(hwnd, nullptr, cursor.x + m_moveOffset.x(), cursor.y + m_moveOffset.y(), 0, 0,
                 SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
#endif
}

bool WindowChrome::eventFilter(QObject *watched, QEvent *event) {
    if (watched == m_window) {
        switch (event->type()) {
        case QEvent::MouseButtonPress:
        case QEvent::MouseButtonDblClick:
            // 走到窗口这一层的按下 = 路上没有控件接（接了的不会冒泡上来）。
            if (handleBlankPress(event)) return true;
            break;
        // 第一次 show 之后 HWND 才在；改窗口标志会重建 HWND。都幂等。
        case QEvent::Show:
        case QEvent::WinIdChange:
            m_marginsApplied = false;
            applyFrame();
            break;
        case QEvent::WindowStateChange:
            m_blankClock.invalidate();
            if (m_moveTimer != nullptr) m_moveTimer->stop();
            if (m_frameApplyPending) applyFrame();
            break;
        default:
            break;
        }
    }
    return QObject::eventFilter(watched, event);
}

QPoint WindowChrome::hitTestPoint(void *message) const {
// Linux 移植：此分支只在 Windows 目标或指定的 Windows 工具链启用。
#ifdef Q_OS_WIN
    const MSG *msg = static_cast<const MSG *>(message);
    QWindow *win = m_window->windowHandle();
    const qreal dpr = win != nullptr ? win->devicePixelRatio() : 1.0;
    // 混合 DPI 下副屏原点不随本窗口的比例缩放。先减去原生客户区原点，再换算控件坐标。
    POINT p{GET_X_LPARAM(msg->lParam), GET_Y_LPARAM(msg->lParam)};
    if (!ScreenToClient(msg->hwnd, &p)) return QPoint(-1, -1);
    return QPoint(qRound(p.x / dpr), qRound(p.y / dpr));
#else
    Q_UNUSED(message);
    return QPoint();
#endif
}
