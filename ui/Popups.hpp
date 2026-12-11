/**
 * @file Popups.hpp
 * @brief 浮层那一层：自绘 tooltip、下拉弹层、菜单共用的磨砂外壳与动效。
 *
 * 「浮层」在这套界面里只有一种面：磨砂玻璃（`tokens().glass`）+ 1px 亮边（`glassEdge`），
 * 没有硬描边。窗口内的一切浮层都走这里，不再各画各的一块不透明方块：
 * - **tooltip**：自绘（系统那个黄底方角气泡不再出现），停 500ms 出、120ms 淡入；淡入**只动
 *   透明度、不动位置**（位置跟着鼠标走，再叠一段位移动画就是两处抢同一个坐标，屏幕上就是抖）；
 *   出现在鼠标右下方并跟着鼠标走，正文最宽 420 到了换行，字少时框跟着变窄；
 *   只给图标按钮和条目用，文字按钮不出提示（按 `text()` 判，见 `TooltipDriver::isTextButton`）；
 *   `ElidedLabel` 那类“控件比文字宽”的控件只有落在**画出来的那截字**上才出（见
 *   `ElidedLabel::textRect()`）；在紧挨着的两格之间挪动时提示原地换字、不收起重弹
 *   （离开后延 `kTooltipSwapMs` 才真收）。
 * - **下拉弹层**（`QComboBox` 那 67 处全仓一个样）：圆角 14、内边距 6、行高 34、圆角 8，
 *   最多露 8 项，超出在弹层里滚（滚轮 / 拖动 / 键盘），右缘一条 3px 细条**只在滚动时**露
 *   出来、停 600ms 淡出；项数超过 15 的（旗帜图案、附魔）顶上多一条搜索框。
 * - **菜单**（右键 / 「…」）、补全列表以及其他 `Qt::Popup` 自建浮层：同一个 `paintSurface()` 画的底，
 *   建窗都走 `preparePopup()`。
 *
 * 真·透桌面：Win11 且磨砂生效时给浮层挂 DWM 瞬态亚克力（`DWMSBT_TRANSIENTWINDOW`），
 * 与主窗口同一档材质；系统背板用不了（Win10 / 关透明 / 高对比度）就只剩这层着色玻璃。
 *
 * 限制：截图（`QWidget::grab()`）拍不到 DWM 合成的那一层，验收图里看到的是自绘着色玻璃。
 */

#pragma once

#include <QColor>
#include <QObject>
#include <QPoint>
#include <QPointer>
#include <QRect>
#include <QRectF>
#include <QString>

#include <functional>

class QAction;
class QApplication;
class QComboBox;
class QPainter;
class QVariantAnimation;
class QWidget;

namespace Popups {

/// 产品与验证工程各调一次（`Theme::apply()` 里调，重复调用无副作用）。
void install(QApplication &app);

/// 浮层面：磨砂底 + 1px 亮边，无硬描边。半径按规格给（tooltip 8 / 下拉与菜单 14）。
void paintSurface(QPainter &painter, const QRectF &rect, qreal radius);

/// 弹层打开 / 收起动效时长（ms）与默认纵向滑距（px），全仓浮层共用同一套节奏。
constexpr int openDurationMs() { return 150; }
constexpr int closeDurationMs() { return 120; }
constexpr int slideDistancePx() { return 6; }

/// 建弹层窗的唯一入口：自造的顶层浮层（`Qt::Popup` / `Qt::ToolTip`）一律在构造里、第一次
/// `show()` 之前调一次，接着在 `paintEvent` 里用 `paintSurface()` 画底。
/// 它做四件事：无边框、半透明（两样齐了 Windows 才建分层窗口，圆角外不露直角黑框）、
/// HWND 已在时挂 Win11 瞬态亚克力、以及给 `Qt::Popup` 统一挂开合动效。幂等，上屏后再调只补背板。
/// 注意：旗标要在显示之前改；已经显示了才来补无边框时只打一条警告，
/// ui_check 的弹层守卫（`PopupWindowGuard`）会把这块窗报成 FAIL。
void preparePopup(QWidget *popup);

/// 指定弹层打开时的起手纵向偏移（正数 = 从下往上滑入，如在锚点上方弹出；负数 = 从上往下滑入；0 = 仅淡入）。
/// 不显式设时按锚点相对位置自动判断，无锚点默认 `-slideDistancePx()`。
void setSlideOffset(QWidget *popup, int dy);
/// 标记弹层自己接管打开动效（如下拉框、底栏上拉面板），`preparePopup()` 的动效只负责其收起淡出，不叠播打开动画。
void setCustomOpenAnimation(QWidget *popup, bool custom = true);
/// 顶层浮层共用的打开（淡入 + 滑入）与收起（点击穿透残影淡出 + 滑回）动效，供 `Qt::Tool` 等非 Popup 浮层复用。
void animateOpen(QWidget *window, int slideFromY = -slideDistancePx());
void animateClose(QWidget *window, int slideToY = -slideDistancePx());
/// 收起动画期间护住触发控件（或全局锚点矩形）：在 @p guardOwner 销毁前再点触发按钮只吞事件、不重开也不闪。
void guardClosingAnchor(QWidget *anchor, QObject *guardOwner);
void guardClosingAnchorRect(const QRect &anchorGlobal, QWidget *replayHost, QObject *guardOwner);

/// 弹层外部按下的处理策略（由 `installOutsidePressPolicy()` 挂在 `Qt::Popup` 上）。
///
/// 根因：Qt 关掉 `Qt::Popup` 时会把框外那记按下重放给光标底下的控件；落回触发按钮就会
/// 「刚关掉又被 clicked 重开」（闪一下）。必须在 `close()` 之前钉 `Qt::WA_NoMouseReplay`
///（Qt 关窗那一刻读它，且控件之后收到鼠标事件会清掉，挂在构造里没用）。
struct OutsidePressPolicy {
    /// 命中这一下时压掉重放并由本守卫关闭弹层；返回 false 则不压重放。
    std::function<bool(const QPoint &globalPos)> shouldSuppressReplay;
    /// 命中并关掉弹层之后再跑的动作（如底栏点另一颗钮时切换面板；可空）。
    std::function<void(const QPoint &globalPos)> afterDismiss;
    /// 需要一并钉 `Qt::WA_NoMouseReplay` 的底层承接控件（如委托自绘按钮所在的 viewport；可空）。
    QPointer<QWidget> replayHost;
    /// 未命中 `shouldSuppressReplay` 的框外按下是否仍由守卫直接 `close()`（不压重放）。
    /// 底栏面板等需兼顾直接 sendEvent 的场景传 true；普通弹层/菜单留 false，交回 Qt 照旧关 + 重放。
    bool closeOnUnclaimed = false;
};

/// 给 `Qt::Popup`（含 `QMenu`）挂「再点触发控件只收起、不重开」守卫。
/// 幂等：同一个弹层重复调用时只更新策略，不叠装过滤器。
void suppressAnchorReplay(QWidget *popup, QWidget *anchor);
/// 同上，用于委托自绘按钮等没有真实控件的锚点：按全局矩形命中，并对 @p replayHost 一并压重放。
void suppressAnchorReplay(QWidget *popup, const QRect &anchorGlobal, QWidget *replayHost = nullptr);
/// 框外任意按下都只关弹层、不重放到底下控件（如覆盖层里的菜单，防止误点返回钮）。
void suppressOutsideReplay(QWidget *popup);
/// 通用入口：自定义外部按下命中判据与关后回调（如底栏多面板切换）。
void installOutsidePressPolicy(QWidget *popup, OutsidePressPolicy policy);

/// 共用开合箭头旋转控制器：展开用 `openDurationMs()`（150ms）转到展开角，收起用 `closeDurationMs()`
/// （120ms）转回初始角，统一 OutCubic 缓动，关闭动效时立刻到位；若给了宿主控件，当前角度实时写入其
/// `wtfmlChevronAngle` 动态属性。可编辑下拉框、智能体权限档胶囊、审批卡展开钮、主页页签与加载器展开行共用。
class ChevronRotator final : public QObject {
public:
    explicit ChevronRotator(QObject *parent, std::function<void(qreal)> onAngle,
                            QWidget *host = nullptr,
                            qreal restAngle = 0.0, qreal openAngle = 180.0);
    ~ChevronRotator() override = default;

    qreal angle() const { return m_angle; }
    bool isOpen() const { return m_open; }
    /// 切换开合态；@p animate 为假或 `Anim::enabled()` 关闭时直接到位。
    void setOpen(bool open, bool animate = true);
    /// 监听弹层的 Show / Hide / destroyed，自动驱动开合旋转（各种收起方式都能转回初始角）。
    void watchPopup(QWidget *popup);

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    void applyAngle(qreal degrees);

    QPointer<QWidget> m_host;
    QPointer<QWidget> m_watchedPopup;
    std::function<void(qreal)> m_onAngle;
    QPointer<QVariantAnimation> m_anim;
    qreal m_restAngle = 0.0;
    qreal m_openAngle = 180.0;
    qreal m_angle = 0.0;
    bool m_open = false;
};

/// 给可编辑下拉框的内嵌输入框行尾挂一颗随弹层开合平滑旋转（0° 朝下 ↔ 180° 朝上）的箭头动作。
/// 旋转时长对齐 `openDurationMs()` / `closeDurationMs()`，弹层展开时再点箭头只收起不重开，颜色随主题更新。
/// 当前角度实时写入 @p combo 的 `wtfmlChevronAngle` 动态属性（0.0 ~ 180.0）。
QAction *attachComboChevron(QComboBox *combo, const QString &tooltip = QString());

/// 自己弹一条提示（列表代理那种 `QToolTip::showText` 的去处用它）。
/// 落在 @p globalPos（鼠标）右下方，放不下翻到另一侧；`anchor` 不参与定位，只为调用方不用改。
void showTooltip(const QString &text, const QPoint &globalPos, const QWidget *anchor = nullptr);
/// 提示正亮着时把它挪到鼠标 @p globalPos 旁（不亮就什么都不做）。
void moveTooltipTo(const QPoint &globalPos);
void hideTooltip();
/// 正在显示的那条（测试用）：文案与它落的全局几何。
QString tooltipText();
QRect tooltipGeometry();
bool tooltipVisible();

/// 文字按钮不出提示：`QAbstractButton` 且 `text()` 非空。图标钮（没字）照旧出。
bool isTextButton(const QWidget *widget);

}  // namespace Popups
