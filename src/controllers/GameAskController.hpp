/**
 * @file GameAskController.hpp
 * @brief 游戏内提问（#204）的界面接线：小方什么时候出现、旁边写什么、点开后的 HUD 对话框摆在哪。
 *
 * 四样东西在这里碰头：`GameWindowTracker`（哪个游戏在前台、画面在哪）、`AgentController` 的 hud* 信号
 * （回答写到哪了）、`GameBridge`（翻页键、键名、配方）、`GameAskOverlay` 与 `HudWindow`（画）。
 *
 * - 只在这一趟启动带上了模组时出现（`GameBridge::hasSession()`，不等模组连上）；开关与模型接口在启动那一刻已经由
 *   `LaunchController` 判过。没带模组的游戏，HUD 照桌面上的老样子。
 * - 一次游戏一份状态（`Session`）：几份答案、一行状态、对话框开没开，游戏结束就清。同时开几个游戏时画前台那一个的。
 * - 只有游戏里问的才出卡片：`AgentController::gameTurnStarting` 之后的 hud* 信号归那次游戏，
 *   直到这一轮收尾，或者启动器里另发了一句。
 * - 玩家调了大小、屏幕变了：小方自己重摆，这里重摆点开的对话框并记下新位置。
 * - 游戏在前台时桌面上的 HUD 收成小方，游戏全部退出后放回去（`restoreHud`）。
 */

#pragma once

#include "agent/GameAskDeck.hpp"
#include "controllers/GameWindowTracker.hpp"

#include "AgentViewTypes.hpp"
#include "GameAskOverlay.hpp"

#include <QCache>
#include <QHash>
#include <QJsonObject>
#include <QObject>
#include <QSet>

#include <functional>

class AgentController;
class GameBridge;
class HudWindow;
class LauncherSettings;

class GameAskController : public QObject {
    Q_OBJECT

public:
    /// 物品图标：给一批物品 ID，画得出来的交回去（边长 `GameAskOverlay::kIconSize`；异步，每批一定交一次，
    /// 可以少给）。交回来之前那张合成表先不出，免得名字闪一下再换成图标；没给到的格子写物品名。
    using IconLoader = std::function<void(const QStringList &itemIds,
                                          std::function<void(const QHash<QString, QImage> &)> done)>;
    /// 教程图片：按模型写出的 6 位编号取一张图（长边已缩到 1600）与来源网站。异步，每张一定回一次，
    /// 失败时给空图。图片只放内存（`QCache`，按 KB 计，总量 64 MB），不落盘。
    using PictureLoader =
        std::function<void(const QString &id, std::function<void(const QImage &, const QString &site)> done)>;

    /// @param restoreHud 游戏全部退出后把桌面上的 HUD 放回去（用户现在用的界面不是 HUD 就什么都不做）。
    GameAskController(AgentController *agent, GameBridge *bridge, HudWindow *hud, LauncherSettings *settings,
                      std::function<void()> restoreHud, QObject *parent = nullptr);
    ~GameAskController() override;

    void setIconLoader(IconLoader loader);
    void setPictureLoader(PictureLoader loader);
    /// 现在在前台的那个游戏跑的是哪个实例（图标加载按它找 jar）；没有是空串。
    QString frontInstanceId() const;

    void gameStarted(int sessionId, qint64 processId, const QString &instanceId);
    void gameEnded(int sessionId);
    /// 这一句没能发出去：在那次游戏的小方旁写一行原因。
    void showProblem(const QString &sessionKey, const QString &reason);
    /// 那次游戏的玩家正在看卡片的哪一步：`{number, title}`；没有摊开的卡片是空的。
    QJsonObject viewingStep(const QString &sessionKey) const;
    /// 桌面上要用 HUD 或完整界面了：对话框收起，HUD 回到桌面上的样子（不改桌面位置）。
    void leaveDialog();

    /// 从配方查询的答复里挑一张来画：没有格子信息的跳过；同一物品有几张时取材料名在 @p stepText 里
    /// 出现最多的那张。一张都没有时 `cells` 是空的。
    static GameAskRecipe pickRecipe(const QJsonObject &data, const QString &stepText);

    GameAskOverlay *overlay() { return &m_overlay; }
    GameWindowTracker *tracker() { return &m_tracker; }

private:
    struct Session {
        int id = 0;
        QString key;
        qint64 processId = 0;
        QString instanceId;
        GameAskDeck deck;
        QString problem;         ///< 出错 / 没能发出去的原因（停留一会儿就收）
        int problemSerial = 0;
        bool dialog = false;     ///< 点开了 HUD 对话框
        bool answeredInDialog = false;  ///< 回答是对着对话框读完的：收回小方时不再摊开卡片
        QHash<QString, QJsonObject> recipes;  ///< 物品 ID → `recipes` 查询的答复
        QSet<QString> recipesAsked;
    };

    Session *byKey(const QString &key);
    Session *front();
    /// 按「谁在前台」把该显示的显示、该藏的藏。
    void sync();
    /// 重画前台那一份：小方的样子、旁边一行或一步。
    void refresh();
    GameAskView viewOf(const Session &session) const;
    void fetchRecipes(Session &session);
    void fetchIcons(const QStringList &itemIds);
    void dropIcons();
    void fetchPictures(Session &session);
    void dropPictures();

    void beginTurn(const QString &key);
    void onMessage(const AgentView::Message &message);
    void onStreaming(bool streaming);
    void finishTurn();
    void abandonTurn();
    void onAction(const QString &key, const QString &action);

    void openDialog();
    void closeDialog();
    void placeDialog();
    QString askKey(const Session &session) const;

    AgentController *m_agent;
    GameBridge *m_bridge;
    HudWindow *m_hud;
    LauncherSettings *m_settings;
    std::function<void()> m_restoreHud;
    IconLoader m_icons;
    GameAskOverlay m_overlay;
    GameWindowTracker m_tracker;
    QHash<int, Session> m_sessions;
    int m_front = 0;             ///< 小方现在跟着哪个会话；0 = 没显示
    bool m_tookHud = false;      ///< 桌面上的 HUD 是我们收起来的
    QHash<QString, QImage> m_iconCache;
    QSet<QString> m_iconsAsked;
    QSet<QString> m_iconsReady;  ///< 加载口已经答复过的（画不出来的也算）
    int m_iconSession = 0;
    int m_iconSerial = 0;        ///< 换了游戏或加载口就加一，迟到的那批作废

    struct Picture {
        QImage image;
        QString site;
    };
    /// 每个编号取到哪一步：在途、失败、取到过。失败的与在途的不再重取；取到过但被挤出缓存的，
    /// 只有当它正好是正在显示的那一步时才重取。
    enum class PictureState { Loading, Failed, Loaded };
    PictureLoader m_pictureLoader;
    QCache<QString, Picture> m_pictures{64 * 1024};  ///< 按 KB 计：总量 64 MB
    QHash<QString, PictureState> m_pictureStates;
    int m_pictureSerial = 0;     ///< 游戏全部退出或换了加载口就加一，还在途的回来时丢掉

    // ---- 正在跑的这一轮（智能体一次只跑一轮） ----
    QString m_turn;              ///< 归哪次游戏；空 = 没有，或者是启动器里问的
    int m_turnSerial = 0;
    bool m_awaitUser = false;    ///< 还没见到这一轮自己的那条用户消息
    bool m_streamed = false;
    bool m_confirming = false;
    bool m_looked = false;       ///< 这一轮查过东西
    QString m_text, m_error, m_notice, m_tool;
    QString m_textAtTool;        ///< 上一次工具状态变化时已经写出的正文
};
