/**
 * @file WindowChrome.hpp
 * @brief 处理 Windows 原生外框和 Linux 无边框窗口交互。
 *
 * Linux 无边框窗口的空白区域和外沿分别交给 Qt 的系统拖动和缩放。
 *
 * 【Windows 为什么不用 Qt::FramelessWindowHint】带这个标志、又要半透明的窗口，Qt 会给它加
 * WS_EX_LAYERED，而分层窗口拿不到 DWM 系统背板（本机实测：只剩一块灰）。所以主窗口保持
 * 普通带框窗口（WS_CAPTION | WS_THICKFRAME），由 Qt 的 customMargins 把顶上那条标题栏
 * 收进客户区 —— Qt 自己知道这件事，几何账目（geometry / mapToGlobal）不会错位。
 *
 * 【为什么只从底边往上扩 DWM 边框】`DwmExtendFrameIntoClientArea` 给 -1（整窗）时，DWM 会在
 * 原来标题栏那一角画一组淡淡的系统按钮；只给 bottom = 10000（从底边一路扩到顶）同样整窗
 * 透出背板，但不算"扩进了标题栏"，那组按钮不出来。
 *
 * 【失焦不退色】DWM 只在窗口「非客户区激活」时画亚克力 / 云母，一失焦就换成一块平色（实测 std 0.80 → 0.00），
 * 它认的是交给 `DefWindowProc` 的那条 `WM_NCACTIVATE`：这里总按 TRUE 交，
 * DWM 就一直画激活态（和聚焦时逐像素一样）。键盘焦点、Qt 的活动窗口走 `WM_ACTIVATE`，不受影响。
 * 换档时窗口可能正失焦，`applyFrame()` 补一句激活态。
 * 只在亚克力 / 云母档生效；`WTFML_KEEP_BACKDROP_ACTIVE=0` 关掉（回到系统默认的失焦退色）。
 *
 * 【窗口边不画线】只要还留着非客户区，DWM 就在客户区外画 1px 可见边，亚克力 / 云母下那是一条没着色的背板，
 * 深色时比里面亮一圈。实测（Win11 26200，2026-12-25）：可见边 = 客户区外扩 1px、再夹在窗口矩形之内，所以只有
 * 客户区等于整个窗口矩形时它才没地方画（customMargins 给 -1、剩 1px 边框都还在）；圆角照旧。
 * `DWMWA_ALLOW_NCPAINT` 自己给那 1px 着色行不通：整圈看不见的边框会一起露出来，圆角也没了。
 * 所以 Win11 平时四边全收（WM_NCCALCSIZE 自己算，Qt 按窗口和客户区的实际差值记边距）；最大化时系统边框照留、
 * 客户区正好贴屏。Win10 仍只收标题栏。客户区边上什么都不自画（见 WindowEdge.hpp）。
 *
 * 命中测试：四边最外一圈 = 缩放边（Win11 上系统边框收掉了，左右下三边也在窗口里面认，做得比上沿窄）；
 * 拖拽区（`addDragStrip`）的空白处 = HTCAPTION；拖拽区上有子控件的格子不认。
 *
 * 【窗口里其余的空白处】没有人接的左键按下一路冒泡到窗口，在这里 `startSystemMove()`（系统拖窗，
 * 贴边吸附照常），双击 = 最大化 / 还原。
 *
 * 【自己拖窗】`setOwnMove(true)`（主窗口用）：普通大小时不进系统的移动过程，最大化后由系统处理拖动还原。
 * Windows 的贴靠（拖到边 / 角吸成半屏、四分之一屏，
 * 拖到顶出贴靠布局浮条）都发生在系统接管的那个移动循环里，进去的路有两条：命中测试回 `HTCAPTION`、`startSystemMove()`。
 * 这个模式两条都不走：拖拽区的命中测试交还客户区，按住空白处改由一个 8 ms 的定时器按鼠标位移 `SetWindowPos`
 * 搬窗口（只改位置不改大小，跨 DPI 屏时按新旧 DPI 之比换算偏移，窗口不跳位），松手即停，窗口停在松手的地方。
 * 缩放仍走系统的边框（四边那一圈），不受影响。「空白」见 `isDragBlank()`：最深那个控件是纯容器 / 不可选的
 * 标签，而且它到窗口那一路上没有设过手形光标的控件。按钮、输入框、列表、滚动条、自绘的可点卡片都不是空白。
 *
 * 【关掉再打开要重贴】关窗口会销毁平台窗口，再 show 时 Show 事件先到、新的平台窗口后建
 * （`windowHandle()->handle()` 为空）。这一拍贴不上，新 HWND 就带着系统标题栏上屏（高速下载窗第二次打开
 * 变成「系统标题栏 + 窗内标题条」两层）。`applyFrame()` 在平台窗口没建好时排下一拍再贴。
 */

#pragma once

#include <QElapsedTimer>
#include <QList>
#include <QMargins>
#include <QObject>
#include <QPoint>
#include <QPointer>
#include <QtGlobal>

class QTimer;
class QWidget;

class WindowChrome : public QObject {
    Q_OBJECT

public:
    explicit WindowChrome(QWidget *window, QWidget *strip = nullptr, QObject *parent = nullptr);

    /// 第一条拖拽区（右上那条窗口按钮所在的条）。
    void setStrip(QWidget *strip);
    QWidget *strip() const { return m_strip; }
    /// 再加一条拖拽区（导航轨顶上的品牌那一格）。
    void addDragStrip(QWidget *strip);
    /// 普通大小时自己拖窗（见文件头【自己拖窗】），避免贴靠、贴靠布局浮条和拖到顶自动最大化。默认关。
    void setOwnMove(bool enabled) { m_ownMove = enabled; }
    bool ownMove() const { return m_ownMove; }

    /// 处理一条原生窗口消息（WM_NCHITTEST、WM_NCCALCSIZE、WM_WINDOWPOSCHANGING、WM_DPICHANGED 等）。
    /// @return true = 这一条我们回了。
    bool handleNativeEvent(void *message, qintptr *result);

    /// 把外框贴到真窗口上：收标题栏、DWM 背板 / 深浅 / 圆角。幂等。
    void applyFrame();

    /// 上沿那一圈缩放边有多宽（逻辑像素）。
    static int resizeBorder();

    /// `under` 是不是「空白」：窗口里按下去可以拖窗的地方（见文件头）。`under == window` 算空白。
    static bool isDragBlank(const QWidget *under, const QWidget *window);

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    QPoint hitTestPoint(void *message) const;
    bool handleBlankPress(QEvent *event);
    void beginOwnMove();
    void stepOwnMove();

    QWidget *m_window = nullptr;
    QWidget *m_strip = nullptr;
    QList<QPointer<QWidget>> m_extraStrips;
    QMargins m_appliedMargins;
    bool m_marginsApplied = false;
    bool m_zoomedFrame = false;  // 上一次算非客户区时是最大化
    bool m_retryPending = false;  // 平台窗口还没建好，已排了下一拍重贴
    bool m_frameApplyPending = false;  // 最小化期间跳过了 applyFrame，还原后再贴
    QElapsedTimer m_blankClock;  // 上一次空白处按下的时刻，认双击用
    QPoint m_blankPos;
    bool m_ownMove = false;
    bool m_inSizeMove = false;      // 系统缩放边框的模态循环里（WM_ENTERSIZEMOVE … EXITSIZEMOVE）
    QTimer *m_moveTimer = nullptr;  // 自己拖窗时每 8 ms 跟一次鼠标
    QPoint m_moveOffset;            // 窗口左上角 - 鼠标（物理像素）
    unsigned m_moveDpi = 0;         // 上一拍的窗口 DPI，变了就换算偏移
};
