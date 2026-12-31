/**
 * @file GameAskOverlay.hpp
 * @brief 游戏内提问（#204）浮在游戏画面上的两样东西：小方，和小方旁边的分步卡片（或一行字）。
 *
 * 只是视图：显示什么由 `GameAskView` 给，点了什么以信号交出去，接线在 `src/controllers/GameAskController`。
 *
 * - **小方**：HUD 对话里「模型在忙」的那只（`HudMascot`），放大。平时睁眼不动、压低不透明度；思考时跑那一周动作，想完落稳了再停；
 *   出错、等确认换眼神并加一个角标。能拖到任意屏幕的任意位置，按游戏画面的比例记（`tileRatio`），
 *   摆的时候保证整块留在某块屏幕里（`HudScale::roomFor()`）。
 * - **卡片**：平时没有底，只有文字和图标，带投影（鼠标移上去垫深底），一次一步。旁边只有一行字时是同一块面收短。
 *   窗口取卡片能占到的整条区域，面在里面变形；没画到的像素点得穿。
 * - **教程图片**：在卡片里跟着文字滚，点一下在游戏画面正中放大（另一块鼠标穿得过去的窗口），鼠标离开小图就收。
 * - 几块窗口都不接受焦点、显示时不激活：全屏的游戏一失去焦点就会最小化。
 *
 * 坐标全是 Qt 逻辑像素；`setBounds()` 给的是游戏画面（客户区）。大小按 `scale()` 缩放：
 * 游戏所在屏幕的系数 × 玩家定的百分比（`HudScale`），和游戏窗口多大无关；窗口窄到放不下时只收窄卡片。
 */

#pragma once

#include <QHash>
#include <QImage>
#include <QList>
#include <QObject>
#include <QPixmap>
#include <QPointF>
#include <QRect>
#include <QString>
#include <QStringList>

#include <functional>
#include <memory>

class QWidget;

struct GameAskItem {
    QString id;
    QString name;
    int count = 1;
};

/// 一张合成表。`cells` 逐格从左到右、从上到下，每格是可选物品（多种时轮流显示），空格是空表。
struct GameAskRecipe {
    int columns = 3;
    QList<QList<GameAskItem>> cells;
    GameAskItem result;
    QString station;  ///< 表头那一行：工作站名，后面可以跟一句配方的来路
};

struct GameAskView {
    enum class Mood { Idle, Thinking, Failed, Confirm };
    Mood mood = Mood::Idle;
    QString line;         ///< 小方旁边一行字；`card` 为真时不看它
    bool card = false;    ///< 摊开一步
    int answer = 0;       ///< 第几份答案（只用来定翻页往哪边滑）
    int page = 0;         ///< 从 0 数
    int pages = 0;        ///< 总步数；答案还没写完、定不下来时是 0
    bool writing = false; ///< 这一步还没写完
    QString summary, title, body, source;
    QList<GameAskRecipe> recipes;
    QImage picture;        ///< 这一步的教程图片；还没下到或失败时是空图
    QString pictureSite;   ///< 图片来源网站的主机名（去掉 `www.`）；和图片一起给
    QString note;         ///< 卡片底部一行状态（新的一问正在写、没能发出去的原因）
    bool noteWarns = false;
    QString prevKey, nextKey;  ///< 游戏报来的键名；模组还没连上时是空的，只画按钮
    /// 再按一下去哪：同一份答案的邻步、前后另一份答案、收起。按钮上的字跟着它变。
    enum class Turn { Step, Answer, Fold };
    Turn prevTurn = Turn::Step, nextTurn = Turn::Step;
    bool nextEnabled = true;

    /// 这一份 view 里要用到的物品图标。
    QStringList itemIds() const;
};

class GameAskTile;
class GameAskCard;
class GameAskPicture;

class GameAskOverlay : public QObject {
    Q_OBJECT

public:
    enum class Button { None, Prev, Next, Line, Picture };

    explicit GameAskOverlay(QObject *parent = nullptr);
    ~GameAskOverlay() override;

    static QPointF defaultTileRatio() { return {0.0, 0.30}; }
    /// 游戏画面（全局逻辑坐标）。
    void setBounds(const QRect &client);
    QRect bounds() const { return m_bounds; }
    /// 现在按几倍画；点开的对话框也用它。
    qreal scale() const { return m_scale; }
    /// 小方左上角在游戏画面里的比例，默认贴左边、高度约三成；小于 0、大于 1 是放在画面外面。
    void setTileRatio(const QPointF &ratio);
    QPointF tileRatio() const { return m_ratio; }
    /// 把小方中心摆到 @p center（拖动时、对话框拖过之后）；出了屏幕就收回来。
    void setTileCenter(const QPoint &center);

    void setView(const GameAskView &view);
    const GameAskView &view() const { return m_view; }
    /// 物品图标要多大（像素）：比画出来的大得多，画的时候再缩到格子的实际像素。直接按几十像素画，
    /// 方块斜着的细边会断；这样窗口变大变小也不用重取。
    static constexpr int kIconSize = 192;
    void setIcons(const QHash<QString, QImage> &icons);
    const QHash<QString, QImage> &icons() const;

    void setShown(bool shown);
    bool isShown() const { return m_shown; }
    /// 胶囊和小方互相变：@p capsule 是胶囊的全局矩形，@p mark 是它左端 W 的全局矩形，@p shot 是它的样子。
    /// 变的时候两边真窗口都藏着，变完调 @p done。
    void morph(const QRect &capsule, const QRect &mark, const QPixmap &shot, bool toTile,
               std::function<void()> done);
    bool isMorphing() const { return m_morph != nullptr; }

    /// 卡片正文放不下时先滚一截；已经到头（或不用滚）回 false，由调用方翻步。
    bool scrollBody(int direction);

    /// 小方（不含外圈余量）、卡片面的全局矩形。
    QRect tileRect() const;
    QRect cardRect() const;
    /// 按钮的全局矩形；没有这颗按钮是空的。
    QRect buttonRect(Button button) const;
    QWidget *tileWindow() const;
    QWidget *cardWindow() const;
    /// 点开的大图。
    QWidget *pictureWindow() const;
    /// 正在显示的窗口，从下到上（被游戏盖住时按这个顺序重新抬上来）。
    QList<QWidget *> windows() const;
    /// 动画跳到第 @p t（0..1）刻，只给样张用。
    static void paintMorph(QPainter &painter, const QRectF &capsule, const QRectF &mark,
                           const QRectF &tile, const QPixmap &shot, qreal t);

signals:
    void tileClicked();
    /// 拖完松手：新的比例位置。
    void tileMoved(const QPointF &ratio);
    /// 图片不发：放大在这里自己做。
    void buttonClicked(GameAskOverlay::Button button);

private:
    friend class GameAskTile;
    friend class GameAskCard;
    /// 重算 `scale()`；真变了返回真。
    bool rescale();
    void relayout();
    /// 这一步的图放大后多大：不超过画面的 70%，不超过原图像素。没有图是空的。
    QSize zoomSize() const;
    void zoom(bool open);

    QRect m_bounds;
    qreal m_scale = 1.0;
    QPointF m_ratio = defaultTileRatio();
    GameAskView m_view;
    bool m_shown = false;
    std::unique_ptr<GameAskPicture> m_picture;
    std::unique_ptr<GameAskTile> m_tile;
    std::unique_ptr<GameAskCard> m_card;
    std::unique_ptr<QWidget> m_morph;
};
