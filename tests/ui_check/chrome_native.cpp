/**
 * @file chrome_native.cpp
 * @brief 真 HWND 上的几件量：WM_NCHITTEST、标题栏高度、原生子窗口数（见 chrome_native.hpp）。
 */

#include "chrome_native.hpp"

// Linux 移植：此头文件来自 Windows SDK，Linux 目标应使用独立平台实现。
#include <windows.h>   // 必须在 Qt 头之前
#include <dwmapi.h>

#include <QCoreApplication>
#include <QGuiApplication>
#include <QScreen>
#include <QStringList>
#include <QWidget>
#include <QWindow>

#include "WindowChrome.hpp"

namespace {
bool realPlatform() { return QGuiApplication::platformName() == QLatin1String("windows"); }

HWND hwndOf(QWidget *window) {
    if (window == nullptr || !realPlatform() || window->windowHandle() == nullptr) return nullptr;
    return reinterpret_cast<HWND>(window->winId());
}

POINT screenPoint(QWidget *window, const QPoint &local) {
    const qreal dpr = window->windowHandle()->devicePixelRatio();
    const QPoint global = window->mapToGlobal(local);
    // Windows 上 Qt 只缩放屏内偏移，副屏的桌面原点仍是原生像素。
    const QPoint origin = window->screen()->geometry().topLeft();
    const QPoint physical = origin + (global - origin) * dpr;
    return POINT{physical.x(), physical.y()};
}
}  // namespace

bool chromeNativeAvailable() { return realPlatform(); }

int chromeNativeHitTest(QWidget *window, const QPoint &local) {
    const HWND hwnd = hwndOf(window);
    if (hwnd == nullptr) return -1;
    const POINT p = screenPoint(window, local);
    return int(SendMessageW(hwnd, WM_NCHITTEST, 0, MAKELPARAM(p.x, p.y)));
}

int chromeNativeCaptionHeight(QWidget *window) {
    const HWND hwnd = hwndOf(window);
    if (hwnd == nullptr) return -1;
    POINT origin{0, 0};
    RECT wr{};
    ClientToScreen(hwnd, &origin);
    GetWindowRect(hwnd, &wr);
    return int(origin.y - wr.top);
}

QMargins chromeNativeFrame(QWidget *window) {
    const HWND hwnd = hwndOf(window);
    if (hwnd == nullptr) return QMargins(-1000, -1000, -1000, -1000);
    POINT origin{0, 0};
    RECT wr{}, cr{};
    ClientToScreen(hwnd, &origin);
    GetWindowRect(hwnd, &wr);
    GetClientRect(hwnd, &cr);
    return QMargins(int(origin.x - wr.left), int(origin.y - wr.top), int(wr.right - origin.x - cr.right),
                    int(wr.bottom - origin.y - cr.bottom));
}

QRect chromeNativeWindowRect(QWidget *window) {
    RECT wr{};
    const HWND hwnd = hwndOf(window);
    if (hwnd == nullptr || GetWindowRect(hwnd, &wr) == FALSE) return QRect();
    return QRect(QPoint(wr.left, wr.top), QSize(wr.right - wr.left, wr.bottom - wr.top));
}

int chromeNativeGeometryError(QWidget *window) {
    const HWND hwnd = hwndOf(window);
    if (hwnd == nullptr) return -1;
    const POINT topLeft = screenPoint(window, QPoint(0, 0));
    const QSizeF size = QSizeF(window->size()) * window->windowHandle()->devicePixelRatio();
    POINT origin{0, 0};
    RECT cr{};
    ClientToScreen(hwnd, &origin);
    GetClientRect(hwnd, &cr);
    return qMax(qMax(qAbs(int(topLeft.x - origin.x)), qAbs(int(topLeft.y - origin.y))),
                qMax(qAbs(qRound(size.width()) - int(cr.right)), qAbs(qRound(size.height()) - int(cr.bottom))));
}

int chromeNativeChildCount(QWidget *window) {
    const HWND hwnd = hwndOf(window);
    if (hwnd == nullptr) return -1;
    int count = 0;
    EnumChildWindows(
        hwnd, [](HWND, LPARAM l) -> BOOL { ++*reinterpret_cast<int *>(l); return TRUE; }, reinterpret_cast<LPARAM>(&count));
    return count;
}

int chromeNativeBackdropType(QWidget *window) {
    const HWND hwnd = hwndOf(window);
    if (hwnd == nullptr) return -1;
    int type = -1;
    return SUCCEEDED(DwmGetWindowAttribute(hwnd, 38, &type, sizeof(type))) ? type : -1;  // DWMWA_SYSTEMBACKDROP_TYPE
}

int chromeNativeFrameActive(QWidget *window) {
    const HWND hwnd = hwndOf(window);
    if (hwnd == nullptr) return -1;
    WINDOWINFO info{};
    info.cbSize = sizeof(info);
    if (GetWindowInfo(hwnd, &info) == FALSE) return -1;
    return info.dwWindowStatus == WS_ACTIVECAPTION ? 1 : 0;
}

void chromeNativeSendNcActivate(QWidget *window, bool active) {
    if (const HWND hwnd = hwndOf(window)) SendMessageW(hwnd, WM_NCACTIVATE, active ? TRUE : FALSE, 0);
}

int chromeNativeMouseReachesWindow(QWidget *window, const QPoint &local) {
    const HWND hwnd = hwndOf(window);
    if (hwnd == nullptr) return -1;
    // ChildWindowFromPointEx 只看这个窗口的直接子窗口，不受别的程序盖在上面的影响。
    POINT p = screenPoint(window, local);
    ScreenToClient(hwnd, &p);
    return ChildWindowFromPointEx(hwnd, p, CWP_SKIPINVISIBLE | CWP_SKIPTRANSPARENT) == hwnd ? 1 : 0;
}

QList<int> chromeHtSides() { return {HTLEFT, HTRIGHT, HTBOTTOM, HTBOTTOMLEFT, HTBOTTOMRIGHT}; }
int chromeNativePassive(QWidget *window) {
    const HWND hwnd = hwndOf(window);
    if (hwnd == nullptr) return -1;
    constexpr LONG_PTR wanted = WS_EX_TRANSPARENT | WS_EX_NOACTIVATE;
    return (GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & wanted) == wanted && GetForegroundWindow() != hwnd ? 1 : 0;
}

int chromeHtCaption() { return HTCAPTION; }
int chromeHtTop() { return HTTOP; }
int chromeHtClient() { return HTCLIENT; }

bool chromeNativeIconicMessagesGuarded(WindowChrome *chrome, QString *detail) {
    if (!realPlatform() || chrome == nullptr) return false;
    QWidget probe;
    probe.setAttribute(Qt::WA_ShowWithoutActivating, true);
    probe.setMinimumSize(900, 590);
    probe.setGeometry(-20000, 200, 1100, 760);
    probe.show();
    QCoreApplication::processEvents();
    probe.showMinimized();
    QCoreApplication::processEvents();
    const HWND hwnd = hwndOf(&probe);
    if (hwnd == nullptr || !IsIconic(hwnd)) {
        if (detail != nullptr) *detail = QStringLiteral("临时窗口没有进入最小化");
        return false;
    }

    qintptr result = 0;
    const auto send = [&](UINT message, WPARAM wParam, LPARAM lParam, MSG *out = nullptr) {
        MSG msg{};
        msg.hwnd = hwnd;
        msg.message = message;
        msg.wParam = wParam;
        msg.lParam = lParam;
        const bool handled = chrome->handleNativeEvent(&msg, &result);
        if (out != nullptr) *out = msg;
        return handled;
    };

    QStringList problems;
    const bool moveConsumed = send(WM_MOVE, 0, MAKELPARAM(-32000, -32045));
    const bool restoredConsumed = send(WM_SIZE, SIZE_RESTORED, MAKELPARAM(0, 45));
    const bool minimizedPassed = !send(WM_SIZE, SIZE_MINIMIZED, MAKELPARAM(0, 45));
    if (!moveConsumed) problems << QStringLiteral("WM_MOVE 未消费");
    if (!restoredConsumed) problems << QStringLiteral("SIZE_RESTORED 未消费");
    if (!minimizedPassed) problems << QStringLiteral("SIZE_MINIMIZED 被误吞");

    RECT sentinel{-32000, -32000, -32000 + 1372, -32000 + 896};
    MSG dpi{};
    const bool dpiHandled = send(WM_DPICHANGED, MAKEWPARAM(96, 96), reinterpret_cast<LPARAM>(&sentinel), &dpi);
    const RECT *rewritten = reinterpret_cast<const RECT *>(dpi.lParam);
    const bool dpiSanitized = rewritten != nullptr && MonitorFromRect(rewritten, MONITOR_DEFAULTTONULL) != nullptr &&
                              (rewritten->left != -32000 || rewritten->top != -32000) &&
                              rewritten->right > rewritten->left && rewritten->bottom > rewritten->top;
    if (dpiHandled) problems << QStringLiteral("WM_DPICHANGED 被误吞");
    if (!dpiSanitized) problems << QStringLiteral("WM_DPICHANGED 建议矩形未夹回显示器");

    RECT valid{100, 100, 1700, 1300};
    MSG validMsg{};
    validMsg.hwnd = hwnd;
    validMsg.message = WM_DPICHANGED;
    validMsg.wParam = MAKEWPARAM(96, 96);
    validMsg.lParam = reinterpret_cast<LPARAM>(&valid);
    chrome->handleNativeEvent(&validMsg, &result);
    const RECT *kept = reinterpret_cast<const RECT *>(validMsg.lParam);
    const bool validKept = kept != nullptr && kept->left == 100 && kept->top == 100 &&
                           kept->right == 1700 && kept->bottom == 1300;
    if (!validKept) problems << QStringLiteral("合法的 WM_DPICHANGED 建议矩形被改动");

    if (detail != nullptr) {
        *detail = problems.isEmpty()
                      ? QStringLiteral("move=1 restored=1 minimized=0 dpi夹回=%1")
                            .arg(dpiSanitized ? QStringLiteral("1") : QStringLiteral("0"))
                      : problems.join(QStringLiteral("；"));
    }
    return problems.isEmpty();
}
