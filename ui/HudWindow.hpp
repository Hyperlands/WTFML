/**
 * @file HudWindow.hpp
 * @brief HUD 小窗（#432）：一条输入条（品牌标、当前实例图标、▷、输入框、最小化），
 *        实例列表是另开的下拉弹层，登录卡 / 启动失败等内容放在输入条下方另一块浮层里。
 *
 * 只是视图：不 include `src/`，数据由 MainWindow 灌进来（`setInstances` 等），动作全部以信号交出去。
 * 接线在 `src/MainWindowHud.cpp`（B3）。方案见 `.tongxi/任务书/方案-HUD模式.md` §12.2（覆盖 §2、§3 的窗口结构）。
 *
 * 几何：窗口就是第一版（ff1a4230）那条胶囊，2560×1440 的屏幕上宽 `kWidth`、高 `kHeight`，不随列表、浮层变化；
 * 别的屏幕上连列表、浮层和字号一起按 `HudScale::forScreen` 缩放，拖到另一块屏幕松手后换成那块的大小。
 * 无边框、透明底：胶囊外全透明（不挂 DWM 背板、不铺风景、点得穿），胶囊面垫页底色再压玻璃色，和下拉弹层一样实。
 * 位置按**输入条底边中点**（`anchor()`）记。
 * - 实例列表：`Qt::Popup` 顶层弹层（`Popups::preparePopup` + `paintSurface`），默认在输入条上方，
 *   上方放不下才翻到下方（`PopupPlacement::around`）。点外面、Esc 关。
 * - 下方浮层：无边框的工具窗（同一种面），挂在输入条下方、隔一道缝；有内容才出现，点外面不关；
 *   跟着输入条走（拖窗时一起动）。下方放不下时翻到上方。
 *
 * 窗口是工具窗（不占任务栏按钮）、默认置顶（§12.1）；游戏运行期间由 MainWindow 用 `setPinned(false)` 临时取消。
 * 最小化按钮只发 `minimizeRequested()`，收进托盘由 MainWindow 做。
 * 退出：HUD 上没有 ✕（方案 §12 P2 改）。Alt+F4 进 `closeEvent`，这里不关窗，
 * 只发 `closeRequested()`，由 MainWindow 走自己那条 `close()`（要确认时它会展开完整界面）。
 * 弹层或浮层在当前位置放不下（胶囊伸出屏幕、上下都没地方）时整窗临时往里挪，都收起后回原处。
 *
 * 对话（#447 A3，方案 §4.2、§6.2、§6.3）：住在下方浮层里（`HudConversation`），整块浮层最高 `kPanelMaxHeight`，
 * 超出就滚。智能体这一段在 Thinking / Confirming 时 ▷ 换成「停止」；输入框为空时 Esc 收起浮层
 * （不取消正在跑的请求，有新内容再展开），Confirming 时 Esc 等于「取消」。
 * 游戏里（`enterGame`，#204）：小方点开后就是这同一条胶囊。窗口改成不接受焦点并一直置顶，大小用小方那个系数
 * （`GameAskOverlay::scale`），能拖到任意屏幕，不碰桌面上记住的位置；实例图标和 ▷ 收起，最右边那颗钮和 W 都是「收回小方」。
 * 输入框只读，占位处写按哪个键提问。
 *
 * 给 B7 直连的入口：`showAgentMessage` / `showToolStatus` / `showApproval` / `hideApproval` / `setAgentStreaming`
 * 对应 AgentController 的 hud* 信号；进度和启动结果另有 setter；出口是 `submitted` / `approvalAnswered` /
 * `approvalSessionAllowed` / `stopRequested`。
 */
#pragma once

#include "AgentViewTypes.hpp"
#include "HudAgentState.hpp"
#include "HudScale.hpp"

#include <QIcon>
#include <QJsonObject>
#include <QList>
#include <QPointer>
#include <QString>
#include <QWidget>

#include <functional>

class HudConversation;
class OverlayHost;
class QLabel;
class QLineEdit;
class QPainter;
class QScrollArea;
class QTimer;
class QVBoxLayout;
class TitleBarButton;

namespace HudParts {
class InstanceChip;
class InstancePopup;
class InstanceRow;
class PlayButton;
class IconButton;
class NoticeRow;
class BelowPanel;
}  // namespace HudParts

class HudWindow : public QWidget {
    Q_OBJECT

public:
    /// 列表里的一行。顺序由调用方排好（`HudInstanceOrder::sorted`），第一行是当前实例。
    struct Instance {
        QString id;
        QString title;
        QString subtitle;  ///< 例如「Fabric 1.21.11」
        QIcon icon;        ///< 空的话画方块图标，和主页切换弹层一样
        /// 主页「切换实例」弹层用的那串搜索材料（自定义名 / 真实版本 / 加载器 / 文件夹名）。
        /// 本地搜索和那边是同一份数据；空串时只按标题、副标题和 id 匹配。
        QString searchKeywords;
    };

    explicit HudWindow(QWidget *parent = nullptr);
    ~HudWindow() override;

    /// 系数为 1 时的尺寸；实际多大用 `width()`、`height()`，还没摆出来时用 `capsuleAt()`。
    static constexpr int kWidth = 540;
    static constexpr int kHeight = 52;
    static constexpr int kMaxVisibleRows = 6;
    /// 下方浮层（含内边距）最高多少，对话超出就在里面滚。
    static constexpr int kPanelMaxHeight = 420;

    void setInstances(const QList<Instance> &instances, const QString &currentId);
    QString currentInstanceId() const { return m_currentId; }
    int instanceCount() const { return int(m_instances.size()); }

    /// 实例列表弹层开着没有。
    bool isListExpanded() const;
    /// 打开实例列表弹层（点实例图标、Alt+↓ 同此）。空列表时弹层里是「暂无实例」「下载游戏」。
    void expandList();
    void collapseList();
    /// 实例列表弹层（验证工程用）。
    QWidget *instancePopup() const;

    /// 启动中：▷ 换成环形进度（悬停「正在启动」），点了不再发 `launchRequested`。
    void setStarting(bool starting);
    bool isStarting() const { return m_starting; }
    /// 下方浮层出一行失败原因 + 「展开」，6 秒后淡出。
    void showLaunchFailure(const QString &reason);
    static int failureVisibleMs() { return 6000; }

    /// 智能体有没有配好 API。没配：输入框可写，按本地实例名 / 版本号搜索，↑↓ 移动，回车或点击选中为当前实例（不启动）。
    /// 配好之后仍是智能体输入框（回车交 `submitted`）。
    void setAgentConfigured(bool configured);
    bool agentConfigured() const { return m_configured; }
    static QString configuredPlaceholder();
    static QString localSearchPlaceholder();

    /// HUD 自己的覆盖层（登录卡摆在这里）：住在下方浮层里，有提示时浮层才出现。
    OverlayHost *overlay() const { return m_overlay; }
    /// 下方浮层（验证工程用）。
    QWidget *belowPanel() const;

    /// 输入条底边中点（全局逻辑坐标）。
    QPoint anchor() const;
    /// 把输入条底边中点摆到 @p point，大小换成那块屏幕的。不做屏幕范围校验（B3 负责兜底）。
    void setAnchor(const QPoint &point);
    /// 桌面上底边中点在 @p anchor 时输入条占哪里。
    static QRect capsuleAt(const QPoint &anchor);
    /// 默认位置（§12.1）：在 @p available 里水平居中，胶囊中线落在高度约三分之一处。
    static QPoint defaultAnchor(const QRect &available);

    /// 置顶（默认开）。游戏运行期间 MainWindow 临时关掉；换标志不会把窗口藏起来。
    void setPinned(bool pinned);
    bool isPinned() const { return windowFlags().testFlag(Qt::WindowStaysOnTopHint); }

    // ---- 游戏里的对话框（#204） ----
    /// 进入：不接受焦点、置顶、按 @p scale 倍画。@p bounds 是游戏画面（全局逻辑坐标），占位处写按 @p askKey 提问。
    /// 已在里面时只更新。
    void enterGame(const QRect &bounds, const QString &askKey, qreal scale);
    /// 退出：标志、控件、占位文字都回到桌面上的样子。不改显示 / 隐藏。
    void leaveGame();
    bool inGame() const { return m_inGame; }
    /// 品牌标的全局矩形（胶囊和小方互相变时，W 从这里走）。
    QRect brandRect() const;
    /// 胶囊的底：玻璃色 + 内侧高光 + 描边。小方用同一套。
    static void paintGlass(QPainter &painter, const QRectF &rect, qreal radius);

    /// 智能体这一段走到哪了。
    HudAgentState agentState() const;
    /// 浮层里的对话（验证工程用）。
    HudConversation *conversation() const { return m_conv; }
    /// 任务做完后对话浮层自动收起的停留时长（毫秒）：启动成功默认 1500，跑过工具或取消安装默认 4000。测试可注入小值。
    void setAutoCollapseMs(int launchMs, int taskMs);
    int launchAutoCollapseMs() const { return m_launchCollapseMs; }
    int taskAutoCollapseMs() const { return m_taskCollapseMs; }
    /// 对话浮层当前是否已收起（Esc 或自动收起）。
    bool isConversationCollapsed() const { return m_convCollapsed; }

    /// 显示并播开窗动效：输入条从下方 12 px 浮上、淡入（220 ms）。
    void showAnimated();
    /// 退出前自己淡出（120 ms），跑完调 @p done。
    void fadeOut(const std::function<void()> &done);

public slots:
    // ---- B7 直连 AgentController 的 hud* 信号（一一对应） ----
    void showAgentMessage(const AgentView::Message &message);
    /// 工具状态行：`displayName` 加「…」；空串收起。@p mutating 为真表示该工具会改动状态（非 ReadOnly / NetworkRead）。
    void showToolStatus(const QString &displayName, bool mutating = false, bool spelledOut = false);
    /// 确认卡：带 `play` 对象是「安装并启动」卡，否则是通用审批卡。
    void showApproval(const QJsonObject &request);
    void hideApproval();
    void setAgentStreaming(bool streaming);
    // ---- 进度、启动结果 ----
    /// 安装进度：@p waiting 时第一行「排队中」；@p percent < 0 是不确定进度。
    void setInstallProgress(const QString &instanceName, const QString &step, int percent, bool waiting = false);
    void setLaunchProgress(const QString &instanceName, const QString &step, int percent);
    /// 启动有结果了：成功 → Done；失败 → Failed，一行 @p reason +「打开完整界面」。
    void setLaunchResult(bool started, const QString &reason = QString());
    /// 安装失败等：Failed。
    void showAgentFailure(const QString &reason);
    /// 任务中心里取消了安装：Cancelled，「已取消安装。」。
    void setInstallCancelled();
    /// 装好了但没登录、不会自动启动：HUD 里一行「{name} 已装好，登录后自动启动」+「登录」按钮（发 loginRequested）。
    /// 登录成功后调 clearLaunchNeedsLogin() 清掉这一行，再启动游戏。
    void setLaunchNeedsLogin(const QString &name);
    void clearLaunchNeedsLogin();
    /// 控制器的一行提示（如停止后「已停止生成，已保留收到的部分。」）：淡字一行，不是失败。HUD 不自己写文案。
    void showNotice(const QString &text);
    /// 智能体页换会话或新建对话时清空浮层对话，不回放旧消息（#317 E6）。
    void resetConversation();

signals:
    /// 失败行 / 会话收尾行的「打开完整界面」：回到完整界面并切到智能体页。
    void expandRequested();
    /// 品牌标单击：回到进入 HUD 前的那个完整界面页签。
    void brandExpandRequested();
    /// 「登录后自动启动」那一行的「登录」：MainWindow 据此打开账号登录。
    void loginRequested();
    /// Alt+F4：窗口没关，B3 接到 `MainWindow::close()`。
    void closeRequested();
    /// 输入条右端的最小化按钮。窗口自己不动：收进托盘由 B3 做。
    void minimizeRequested();
    /// 用户拖完窗口松手（品牌标或空白处）。MainWindow 据此记住位置。
    void dragFinished();
    /// 列表里选了一行（弹层已关）。
    void instanceSelected(const QString &id);
    /// ▷：启动当前实例。
    void launchRequested(const QString &id);
    /// 空态「下载游戏」。
    void downloadRequested();
    /// 已配置时回车，文字已去掉首尾空白，不会是空的（输入框随即清空）。
    void submitted(const QString &text);
    /// 确认卡的回答（卡上按钮；Confirming 时 Esc、「停止」都是 false）。
    void approvalAnswered(bool approved);
    /// 确认卡上点了「本会话允许」（联网工具才有这颗按钮）。
    void approvalSessionAllowed();
    /// Thinking 时点了 ▷ 位的「停止」。
    void stopRequested();
    /// 游戏里：收回小方。
    void tileRequested();
    /// 游戏里拖完松手（不改桌面上记住的位置）。
    void gameDragFinished();

protected:
    void paintEvent(QPaintEvent *event) override;
    bool eventFilter(QObject *watched, QEvent *event) override;
    void closeEvent(QCloseEvent *event) override;
    void mousePressEvent(QMouseEvent *event) override;
    void mouseMoveEvent(QMouseEvent *event) override;
    void mouseReleaseEvent(QMouseEvent *event) override;
    void keyPressEvent(QKeyEvent *event) override;
    void wheelEvent(QWheelEvent *event) override;
    void moveEvent(QMoveEvent *event) override;
    void showEvent(QShowEvent *event) override;
    void hideEvent(QHideEvent *event) override;
    void changeEvent(QEvent *event) override;

private:
    void rebuildRows();
    void syncState();
    void pick(int index);
    void refreshInput();
    void triggerLaunch();
    void restyle();
    void fitPanel();
    /// 能摆的范围：所在屏幕的可用区（游戏全屏铺满那块屏幕时是整块）。
    QRect room() const;
    void setScale(qreal scale);
    int px(qreal value) const { return HudScale::px(value, m_scale); }
    void dragTo(QPoint to);
    /// 按置顶、游戏里两样算出两块窗口的标志并换上。
    void applyFlags();
    void finishDrag();
    void placePopup();
    /// 要在胶囊上方或下方摆一块高 @p extra 的东西：放不下就把整窗临时挪进屏幕（记下原处）。
    void nudgeInside(int extra);
    /// 弹层、浮层都收了：临时挪过的话回原处。
    void settleBack();
    /// 合并同一轮里的多次重摆。
    void queueFitPanel();
    /// ▷ 现在是不是「停止」。
    bool stopMode() const;
    /// 当前是否满足自动收起条件；满足返回等待毫秒数，否则返回 -1。
    int autoCollapseDelayMs() const;
    /// 按当前状态和鼠标悬停重算自动收起计时（有新内容时从头算）。
    void refreshAutoCollapse();
    /// 未配置 API 时，按输入框里的词筛本地实例，结果摆进下方浮层。
    void refreshSearchResults(bool forceRebuild = false);
    void hideSearchResults();
    void setSearchHighlight(int index);
    void moveSearchHighlight(int delta);
    void selectSearchResult();
    static bool instanceMatches(const Instance &instance, const QStringList &terms);

    TitleBarButton *m_brand = nullptr;
    HudParts::PlayButton *m_play = nullptr;
    HudParts::InstanceChip *m_chip = nullptr;
    QLineEdit *m_input = nullptr;
    QLabel *m_hint = nullptr;
    QWidget *m_searchResults = nullptr;
    QScrollArea *m_searchScroll = nullptr;
    QWidget *m_searchRowsHost = nullptr;
    QVBoxLayout *m_searchRowsLayout = nullptr;
    QLabel *m_searchEmpty = nullptr;
    QList<HudParts::InstanceRow *> m_searchRows;
    /// 命中的实例在 `m_instances` 里的下标；与 `m_searchRows` 同序。
    QList<int> m_searchMatches;
    int m_searchHighlight = -1;
    bool m_searchActive = false;
    HudParts::IconButton *m_minimize = nullptr;

    HudParts::InstancePopup *m_popup = nullptr;
    QScrollArea *m_scroll = nullptr;
    QWidget *m_rowsHost = nullptr;
    QVBoxLayout *m_rowsLayout = nullptr;
    QList<HudParts::InstanceRow *> m_rows;  ///< 和 m_instances 同序；0 号（当前实例）摆在贴着输入条的那头
    QWidget *m_empty = nullptr;

    HudParts::BelowPanel *m_panel = nullptr;
    HudParts::NoticeRow *m_failRow = nullptr;
    QWidget *m_overlayArea = nullptr;
    OverlayHost *m_overlay = nullptr;
    HudConversation *m_conv = nullptr;
    QTimer *m_autoCollapse = nullptr;
    int m_launchCollapseMs = 1500;
    int m_taskCollapseMs = 4000;
    bool m_panelHovered = false;
    bool m_convCollapsed = false;  ///< Esc 或自动收起了对话（新内容到了再展开）
    bool m_fitQueued = false;
    QPointer<QWidget> m_watchedCard;  ///< 盯着它的 LayoutRequest：内容后填、换行重排时卡片会变高

    QList<Instance> m_instances;
    QString m_currentId;
    bool m_pinned = true;
    bool m_inGame = false;
    QRect m_gameBounds;
    qreal m_scale = 0.0;  ///< 构造时 setScale(1) 定下来
    int m_brandSide = 0;  ///< 品牌标原来多大
    QString m_askKey;
    bool m_starting = false;
    bool m_configured = false;
    bool m_brandDragging = false;
    bool m_dragging = false;
    bool m_dragMoved = false;
    QPoint m_dragOffset;  ///< 拖窗：按下点相对窗口左上角
    QPoint m_brandPressAt;
    bool m_nudged = false;  ///< 现在是不是临时挪开的（m_home 是原处）
    QPoint m_home;
};
