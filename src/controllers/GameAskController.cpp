/**
 * @file GameAskController.cpp
 * @brief 游戏内提问的界面接线（分工与规则见头文件）。
 */

#include "controllers/GameAskController.hpp"

#include "agent/AgentAnswerSteps.hpp"
#include "agent/GameBridge.hpp"
#include "controllers/AgentController.hpp"
#include "settings/LauncherSettings.hpp"

#include "HudConversation.hpp"
#include "HudScale.hpp"
#include "HudWindow.hpp"

#include <QCoreApplication>
#include <QJsonArray>
#include <QTimer>

#include <algorithm>
#include <utility>

namespace {

constexpr int kProblemMs = 10000;
constexpr int kMaxColumns = 9;
constexpr int kMaxCells = 81;

GameAskItem itemFrom(const QJsonObject &json) {
    const QString id = json.value(QStringLiteral("id")).toString();
    const QString name = json.value(QStringLiteral("name")).toString();
    return {id, name.isEmpty() ? id : name, std::max(1, json.value(QStringLiteral("count")).toInt(1))};
}

GameAskRecipe recipeFrom(const QJsonObject &json) {
    GameAskRecipe out;
    const QJsonArray slotList = json.value(QStringLiteral("slots")).toArray();
    const int size = int(slotList.size());
    // 无序合成和熔炉没有宽高：按格数排成最接近工作台的样子。
    const int fallback = size <= 1 ? 1 : size <= 4 ? 2 : size <= 9 ? 3 : kMaxColumns;
    out.columns = std::max(1, json.value(QStringLiteral("width")).toInt(fallback));
    if (size == 0 || size > kMaxCells || out.columns > kMaxColumns) return {};
    for (const QJsonValue &slot : slotList) {
        QList<GameAskItem> choices;
        for (const QJsonValue &item : slot.toArray()) choices.append(itemFrom(item.toObject()));
        out.cells.append(choices);
    }
    QJsonObject result = json.value(QStringLiteral("result")).toObject();
    if (result.isEmpty()) result = json.value(QStringLiteral("results")).toArray().first().toObject();
    if (result.isEmpty()) return {};
    out.result = itemFrom(result);
    out.station = json.value(QStringLiteral("station")).toString();
    // 26.2 联机时服务器不发配方，模组给的是游戏自带的那一份，服务器可能改过。
    if (json.value(QStringLiteral("source")).toString() == QLatin1String("default")) {
        const QString note = QCoreApplication::translate("GameAskController", "默认配方");
        out.station = out.station.isEmpty() ? note : out.station + QStringLiteral(" · ") + note;
    }
    return out;
}

}  // namespace

GameAskRecipe GameAskController::pickRecipe(const QJsonObject &data, const QString &stepText) {
    GameAskRecipe best;
    int bestScore = -1;
    for (const QJsonValue &value : data.value(QStringLiteral("recipes")).toArray()) {
        const GameAskRecipe recipe = recipeFrom(value.toObject());
        if (recipe.cells.isEmpty()) continue;
        QSet<QString> mentioned;
        for (const QList<GameAskItem> &cell : recipe.cells) {
            for (const GameAskItem &item : cell) {
                if (stepText.contains(item.name, Qt::CaseInsensitive)) mentioned.insert(item.name);
            }
        }
        if (int(mentioned.size()) > bestScore) {
            bestScore = int(mentioned.size());
            best = recipe;
        }
    }
    return best;
}

GameAskController::GameAskController(AgentController *agent, GameBridge *bridge, HudWindow *hud,
                                     LauncherSettings *settings, std::function<void()> restoreHud,
                                     QObject *parent)
    : QObject(parent), m_agent(agent), m_bridge(bridge), m_hud(hud), m_settings(settings),
      m_restoreHud(std::move(restoreHud)) {
    m_overlay.setTileRatio(m_settings->gameAskTile().value_or(GameAskOverlay::defaultTileRatio()));

    connect(&m_tracker, &GameWindowTracker::targetChanged, this, &GameAskController::sync);
    m_tracker.setKeepAbove([this] {
        QList<QWidget *> ours = m_overlay.windows();
        if (m_hud->inGame() && m_hud->isVisible()) {
            ours.append(m_hud);
            if (m_hud->belowPanel()->isVisible()) ours.append(m_hud->belowPanel());
        }
        return ours;
    });

    connect(&m_overlay, &GameAskOverlay::tileClicked, this, &GameAskController::openDialog);
    connect(&m_overlay, &GameAskOverlay::tileMoved, this,
            [this](const QPointF &ratio) { m_settings->setGameAskTile(ratio); });
    connect(&m_overlay, &GameAskOverlay::buttonClicked, this, [this](GameAskOverlay::Button button) {
        const Session *session = front();
        if (session == nullptr) return;
        switch (button) {
        case GameAskOverlay::Button::Prev: onAction(session->key, QStringLiteral("prev")); break;
        case GameAskOverlay::Button::Next: onAction(session->key, QStringLiteral("next")); break;
        case GameAskOverlay::Button::Line:
            // 收起的步骤点开接着看；思考、出错、等确认点开对话框。
            if (session->deck.ready() && session->deck.collapsed() && m_turn != session->key) {
                onAction(session->key, QStringLiteral("next"));
            } else {
                openDialog();
            }
            break;
        case GameAskOverlay::Button::Picture:
        case GameAskOverlay::Button::None: break;
        }
    });

    connect(m_hud, &HudWindow::tileRequested, this, &GameAskController::closeDialog);
    connect(m_hud, &HudWindow::gameDragFinished, this, [this] {
        m_overlay.setTileCenter(m_hud->brandRect().center());
        m_settings->setGameAskTile(m_overlay.tileRatio());
    });

    // 小方先收到（它在自己的构造里接的），这时位置和大小已经是新的。
    connect(HudScale::watch(), &HudScale::Watch::gamePercentChanged, this, [this] {
        if (!m_overlay.bounds().isEmpty()) m_settings->setGameAskTile(m_overlay.tileRatio());
        const Session *session = front();
        if (session != nullptr && session->dialog) placeDialog();
    });
    connect(HudScale::watch(), &HudScale::Watch::screensChanged, this, [this] {
        const Session *session = front();
        if (session != nullptr && session->dialog) placeDialog();
    });

    connect(m_agent, &AgentController::gameTurnStarting, this, &GameAskController::beginTurn);
    connect(m_agent, &AgentController::hudMessage, this, &GameAskController::onMessage);
    connect(m_agent, &AgentController::hudStreaming, this, &GameAskController::onStreaming);
    connect(m_agent, &AgentController::hudToolStatus, this, [this](const QString &text, bool mutating) {
        m_tool = text;
        m_textAtTool = m_text;
        m_looked = m_looked || (!text.isEmpty() && !mutating);
        refresh();
    });
    connect(m_agent, &AgentController::hudApproval, this, [this] {
        m_confirming = !m_turn.isEmpty();
        refresh();
    });
    connect(m_agent, &AgentController::hudApprovalHidden, this, [this] {
        m_confirming = false;
        refresh();
    });
    connect(m_agent, &AgentController::hudFailed, this, [this](const QString &reason) {
        if (m_turn.isEmpty()) return;
        m_error = reason;
        finishTurn();
    });
    connect(m_agent, &AgentController::hudNotice, this, [this](const QString &text) { m_notice = text; });
    connect(m_agent, &AgentController::hudConversationReset, this, &GameAskController::abandonTurn);

    connect(m_bridge, &GameBridge::actionTriggered, this, &GameAskController::onAction);
    // 连上、断开、改键：键名和对话框里那句「按哪个键」跟着变。
    const auto bridgeChanged = [this] {
        const Session *session = front();
        if (session != nullptr && session->dialog) m_hud->enterGame(m_overlay.bounds(), askKey(*session), m_overlay.scale());
        refresh();
    };
    connect(m_bridge, &GameBridge::keysChanged, this, bridgeChanged);
    connect(m_bridge, &GameBridge::connected, this, bridgeChanged);
    connect(m_bridge, &GameBridge::disconnected, this, bridgeChanged);
}

GameAskController::~GameAskController() = default;

GameAskController::Session *GameAskController::byKey(const QString &key) {
    for (Session &session : m_sessions) {
        if (session.key == key) return &session;
    }
    return nullptr;
}

GameAskController::Session *GameAskController::front() {
    const auto it = m_sessions.find(m_front);
    return it == m_sessions.end() ? nullptr : &*it;
}

QString GameAskController::frontInstanceId() const { return m_sessions.value(m_front).instanceId; }

// ---------------------------------------------------------------------------
// 游戏起停、前台切换
// ---------------------------------------------------------------------------

void GameAskController::gameStarted(int sessionId, qint64 processId, const QString &instanceId) {
    Session session;
    session.id = sessionId;
    session.key = GameBridge::sessionKey(sessionId);
    session.processId = processId;
    session.instanceId = instanceId;
    m_sessions.insert(sessionId, session);
    GameWindowTracker::Sessions processes;
    for (const Session &s : std::as_const(m_sessions)) processes.insert(s.processId, s.id);
    m_tracker.setSessions(processes);
}

void GameAskController::gameEnded(int sessionId) {
    if (!m_sessions.contains(sessionId)) return;
    if (m_turn == m_sessions.value(sessionId).key) m_turn.clear();
    if (m_front == sessionId || (m_hud->inGame() && m_sessions.value(sessionId).dialog)) leaveDialog();
    m_sessions.remove(sessionId);
    // 最后一个游戏退出：图片只属于这一次游戏，连编号状态一起清掉；那时还在途的图回来时
    // 按 m_pictureSerial 直接丢掉，不进缓存也不刷新。
    if (m_sessions.isEmpty()) dropPictures();
    GameWindowTracker::Sessions processes;
    for (const Session &s : std::as_const(m_sessions)) processes.insert(s.processId, s.id);
    m_tracker.setSessions(processes);
    sync();
    if (!m_sessions.isEmpty() || !std::exchange(m_tookHud, false)) return;
    // 排到下一轮：崩溃提示可能正要把完整界面撑开，那时就不放回 HUD 了。
    QTimer::singleShot(0, this, m_restoreHud);
}

void GameAskController::sync() {
    const GameWindowTracker::Target target = m_tracker.target();
    const auto it = m_sessions.constFind(target.sessionId);
    if (it == m_sessions.constEnd() || !m_bridge->hasSession(it->key)) {
        m_overlay.setShown(false);
        if (m_hud->inGame() && m_hud->isVisible()) m_hud->hide();
        m_front = 0;
        return;
    }
    const bool switched = m_front != target.sessionId;
    m_front = target.sessionId;
    if (m_iconSession != m_front) {  // 换了一个游戏：同一个物品 ID 在别的整合包里可能是另一张图
        m_iconSession = m_front;
        dropIcons();
    }
    m_overlay.setBounds(target.client);
    Session &session = *front();

    if (session.dialog) {
        if (m_hud->isVisible() && !m_hud->inGame()) m_tookHud = true;
        m_overlay.setShown(false);
        placeDialog();
        m_hud->show();
        return;
    }
    if (m_hud->isVisible() && !m_hud->inGame()) {
        // 桌面上的 HUD 收成小方。
        m_tookHud = true;
        const QRect capsule = m_hud->geometry(), mark = m_hud->brandRect();
        const QPixmap shot = m_hud->grab();
        m_hud->hide();
        m_overlay.morph(capsule, mark, shot, true, [this] { refresh(); });
        return;
    }
    if (m_hud->inGame() && switched) {  // 上一个游戏开着对话框，切到了这一个
        m_hud->hide();
        m_hud->leaveGame();
    }
    if (m_overlay.isMorphing()) return;
    refresh();
    m_overlay.setShown(true);
}

// ---------------------------------------------------------------------------
// 一轮回答
// ---------------------------------------------------------------------------

void GameAskController::beginTurn(const QString &key) {
    m_turn = key;
    m_bridge->activate(key);
    ++m_turnSerial;
    m_awaitUser = true;
    m_streamed = false;
    m_confirming = false;
    m_text.clear();
    m_error.clear();
    m_notice.clear();
    m_tool.clear();
    m_looked = false;
    m_textAtTool.clear();
    if (Session *session = byKey(key)) {
        session->problem.clear();
        session->answeredInDialog = false;
        session->deck.begin();
    }
    m_hud->conversation()->beginTurn();
    refresh();
}

void GameAskController::onMessage(const AgentView::Message &message) {
    if (m_turn.isEmpty() || message.system) return;
    if (message.user) {
        // 这一轮自己的那句之后又来一句：启动器里另问了，不归这次游戏。
        if (!std::exchange(m_awaitUser, false)) abandonTurn();
        return;
    }
    if (message.status == AgentView::MessageStatus::Error) {
        m_error = message.errorText.isEmpty() ? message.content.trimmed() : message.errorText;
        if (message.errorText.isEmpty()) return;
    }
    if (message.content.trimmed().isEmpty()) return;
    m_text = message.content;
    if (Session *session = byKey(m_turn)) {
        session->deck.setAnswer(AgentAnswerSteps::split(m_text, false), false);
    }
    refresh();
}

void GameAskController::onStreaming(bool streaming) {
    if (m_turn.isEmpty()) return;
    if (streaming) {
        m_streamed = true;
        return;
    }
    if (!m_streamed) return;  // 还没开始就来的「不忙」不算收尾
    // 「不忙」比最后一份正文早到：排到下一轮再收尾。
    QTimer::singleShot(0, this, [this, serial = m_turnSerial] {
        if (serial == m_turnSerial && !m_turn.isEmpty()) finishTurn();
    });
}

void GameAskController::finishTurn() {
    Session *session = byKey(std::exchange(m_turn, QString()));
    m_confirming = false;
    m_tool.clear();
    if (session == nullptr) return;
    const bool answered = !m_text.trimmed().isEmpty();
    if (answered) session->deck.setAnswer(AgentAnswerSteps::split(m_text, true), true);
    else session->deck.drop();
    session->answeredInDialog = session->dialog;
    if (!m_error.isEmpty()) showProblem(session->key, m_error);
    else if (!answered) showProblem(session->key, m_notice.isEmpty() ? tr("智能体没有给出回答。") : m_notice);
    refresh();
}

void GameAskController::abandonTurn() {
    if (m_turn.isEmpty()) return;
    if (Session *session = byKey(std::exchange(m_turn, QString()))) {
        if (m_text.trimmed().isEmpty()) session->deck.drop();
        else session->deck.setAnswer(AgentAnswerSteps::split(m_text, true), true);
    }
    m_confirming = false;
    refresh();
}

void GameAskController::showProblem(const QString &sessionKey, const QString &reason) {
    Session *session = byKey(sessionKey);
    if (session == nullptr) return;
    session->problem = reason;
    QTimer::singleShot(kProblemMs, this, [this, sessionKey, serial = ++session->problemSerial] {
        Session *later = byKey(sessionKey);
        if (later == nullptr || later->problemSerial != serial) return;
        later->problem.clear();
        refresh();
    });
    refresh();
}

// ---------------------------------------------------------------------------
// 翻页
// ---------------------------------------------------------------------------

void GameAskController::onAction(const QString &key, const QString &action) {
    Session *session = byKey(key);
    if (session == nullptr || session->dialog) return;
    const int direction = action == QLatin1String("next") ? 1 : -1;
    // 这一步放不下时先滚到头，再翻。
    if (m_front == session->id && m_overlay.scrollBody(direction)) return;
    direction > 0 ? session->deck.next() : session->deck.prev();
    refresh();
}

// ---------------------------------------------------------------------------
// 画什么
// ---------------------------------------------------------------------------

QJsonObject GameAskController::viewingStep(const QString &sessionKey) const {
    const auto it = std::find_if(m_sessions.cbegin(), m_sessions.cend(),
                                 [&sessionKey](const Session &s) { return s.key == sessionKey; });
    if (it == m_sessions.cend() || it->dialog || it->deck.collapsed() || !it->deck.ready()) return {};
    const QString title = it->deck.current().title;
    if (title.isEmpty()) return {};  // 一句话的回答，没有分步
    return {{QStringLiteral("number"), it->deck.index() + 1}, {QStringLiteral("title"), title}};
}

GameAskView GameAskController::viewOf(const Session &session) const {
    using Mood = GameAskView::Mood;
    const bool running = m_turn == session.key && !m_turn.isEmpty();
    const GameAskDeck &deck = session.deck;
    GameAskView view;
    view.mood = running ? (m_confirming ? Mood::Confirm : Mood::Thinking)
                : !session.problem.isEmpty() ? Mood::Failed
                                             : Mood::Idle;
    const QString confirm = tr("需要确认，请按 Esc 后点击小方");
    // 查过东西之后再等模型，写明查完了：否则又回到「正在思考…」，半分钟看不出进展。
    const QString waiting = m_looked ? tr("查询完成，正在整理…") : tr("正在思考…");
    if (!deck.ready() || deck.collapsed()) {
        if (!session.problem.isEmpty()) view.line = session.problem;
        else if (running && m_confirming) view.line = confirm;
        else if (deck.ready()) {
            const AgentAnswerStep step = deck.current();
            const QString title = step.title.isEmpty() ? step.body.section(QLatin1Char('\n'), 0, 0) : step.title;
            view.line = deck.growing()
                            ? tr("第 %1 步　%2").arg(deck.index() + 1).arg(title)
                            : tr("%1 / %2　%3").arg(deck.index() + 1).arg(deck.count()).arg(title);
        } else if (running) {
            // 工具之前那几句开场白不算在写答案。
            view.line = !m_tool.isEmpty() ? m_tool : m_text == m_textAtTool ? waiting : tr("正在写第 1 步…");
        }
        return view;
    }

    const AgentAnswerStep step = deck.current();
    view.card = true;
    view.answer = deck.answer();
    view.page = deck.index();
    view.pages = deck.growing() ? 0 : deck.count();
    view.writing = !step.complete;
    view.summary = deck.summary();
    view.title = step.title;
    view.body = step.body;
    view.source = deck.source();
    for (const QString &id : step.recipeIds) {
        const GameAskRecipe recipe = pickRecipe(session.recipes.value(id), step.title + QLatin1Char('\n') + step.body);
        if (!recipe.cells.isEmpty()) view.recipes.append(recipe);
    }
    if (!step.imageId.isEmpty()) {
        if (const Picture *picture = m_pictures.object(step.imageId)) {
            view.picture = picture->image;
            view.pictureSite = picture->site;
        }
    }
    if (!session.problem.isEmpty()) {
        view.note = session.problem;
        view.noteWarns = true;
    } else if (running && m_confirming) {
        view.note = confirm;
        view.noteWarns = true;
    } else if (running && deck.hasNewer()) {  // 新的一问还在写，回来看前面的答案
        view.note = m_tool.isEmpty() ? waiting : m_tool;
    }
    const QJsonObject keys = m_bridge->keys(session.key);
    view.prevKey = keys.value(QStringLiteral("prev")).toString();
    view.nextKey = keys.value(QStringLiteral("next")).toString();
    using Turn = GameAskView::Turn;
    view.prevTurn = deck.index() > 0 ? Turn::Step : deck.hasOlder() ? Turn::Answer : Turn::Fold;
    view.nextTurn = !deck.atLast() || deck.growing() ? Turn::Step : deck.hasNewer() ? Turn::Answer : Turn::Fold;
    view.nextEnabled = !deck.atLast() || !deck.growing();
    return view;
}

void GameAskController::refresh() {
    Session *session = front();
    if (session == nullptr || session->dialog) return;
    fetchRecipes(*session);
    fetchPictures(*session);
    GameAskView view = viewOf(*session);
    if (m_icons) {
        fetchIcons(view.itemIds());
        view.recipes.removeIf([this](const GameAskRecipe &recipe) {
            GameAskView alone;
            alone.recipes = {recipe};
            const QStringList ids = alone.itemIds();
            return !std::all_of(ids.cbegin(), ids.cend(), [this](const QString &id) { return m_iconsReady.contains(id); });
        });
    }
    m_overlay.setView(view);
}

void GameAskController::setIconLoader(IconLoader loader) {
    m_icons = std::move(loader);
    dropIcons();
}

void GameAskController::setPictureLoader(PictureLoader loader) {
    m_pictureLoader = std::move(loader);
    dropPictures();
    refresh();
}

void GameAskController::dropPictures() {
    m_pictures.clear();
    m_pictureStates.clear();
    ++m_pictureSerial;
}

void GameAskController::fetchPictures(Session &session) {
    if (!m_pictureLoader) return;
    const GameAskDeck &deck = session.deck;
    // 正在显示的那一步：被挤出缓存的图只有它才立刻重取，别的不来回重下。
    QString shown;
    if (deck.ready() && !deck.collapsed()) shown = deck.current().imageId;
    for (const QString &id : deck.imageIds()) {
        const auto state = m_pictureStates.constFind(id);
        if (state != m_pictureStates.constEnd()) {
            if (state.value() != PictureState::Loaded) continue;  // 在途或失败的不重取
            if (m_pictures.contains(id)) continue;
            if (id != shown) continue;  // 取到过、已被挤出：等翻到那一步再说
        }
        m_pictureStates.insert(id, PictureState::Loading);
        m_pictureLoader(id, [self = QPointer<GameAskController>(this), serial = m_pictureSerial,
                             id](const QImage &image, const QString &site) {
            if (self.isNull() || self->m_pictureSerial != serial) return;
            if (image.isNull()) {
                self->m_pictureStates.insert(id, PictureState::Failed);
                return;
            }
            self->m_pictureStates.insert(id, PictureState::Loaded);
            auto *picture = new Picture{image, site};
            const int cost = std::max(1, int(picture->image.sizeInBytes() / 1024));
            if (!self->m_pictures.insert(id, picture, cost)) {
                // 单张就超过总量：QCache 不收，也不再重取。
                self->m_pictureStates.insert(id, PictureState::Failed);
                return;
            }
            self->refresh();
        });
    }
}

void GameAskController::dropIcons() {
    m_iconCache.clear();
    m_iconsAsked.clear();
    m_iconsReady.clear();
    ++m_iconSerial;
    m_overlay.setIcons({});
}

void GameAskController::fetchIcons(const QStringList &itemIds) {
    QStringList wanted;
    for (const QString &id : itemIds) {
        if (!m_iconsAsked.contains(id)) wanted.append(id);
    }
    if (wanted.isEmpty()) return;
    const QSet<QString> batch(wanted.cbegin(), wanted.cend());
    m_iconsAsked.unite(batch);
    m_icons(wanted, [self = QPointer<GameAskController>(this), serial = m_iconSerial,
                     batch](const QHash<QString, QImage> &icons) {
        if (self.isNull() || self->m_iconSerial != serial) return;
        self->m_iconCache.insert(icons);
        self->m_iconsReady.unite(batch);
        self->m_overlay.setIcons(self->m_iconCache);
        self->refresh();
    });
}

void GameAskController::fetchRecipes(Session &session) {
    if (!session.deck.ready() || session.deck.collapsed()) return;
    for (const QString &id : session.deck.current().recipeIds) {
        if (session.recipesAsked.contains(id)) continue;
        const QJsonObject args{{QStringLiteral("item"), id},
                               {QStringLiteral("mode"), QStringLiteral("make")},
                               {QStringLiteral("limit"), 10}};
        const bool sent = m_bridge->query(session.key, QStringLiteral("recipes"), args,
                                          [self = QPointer<GameAskController>(this), key = session.key,
                                           id](bool ok, const QJsonObject &data, const QString &) {
                                              Session *later = self.isNull() ? nullptr : self->byKey(key);
                                              if (later == nullptr) return;
                                              // 没取到就不记：下次翻到这一步再问一次。
                                              if (ok) later->recipes.insert(id, data);
                                              else later->recipesAsked.remove(id);
                                              if (ok) self->refresh();
                                          });
        if (sent) session.recipesAsked.insert(id);
    }
}

// ---------------------------------------------------------------------------
// 点开的对话框
// ---------------------------------------------------------------------------

QString GameAskController::askKey(const Session &session) const {
    const QString key = m_bridge->keys(session.key).value(QStringLiteral("ask")).toString();
    return key.isEmpty() ? QStringLiteral("`") : key;
}

void GameAskController::placeDialog() {
    const QRect game = m_overlay.bounds();
    m_hud->enterGame(game, askKey(*front()), m_overlay.scale());
    // 胶囊左端的 W 落在小方原来的位置；小方那块屏幕放不下就往里收。
    const QRect tile = m_overlay.tileRect();
    const QSize size = m_hud->size();
    const int markAt = m_hud->brandRect().center().x() - m_hud->geometry().left();
    const QRect box = HudScale::keepInside(QRect(tile.center() - QPoint(markAt, size.height() / 2), size),
                                           HudScale::roomFor(tile, game).adjusted(8, 8, -8, -8));
    m_hud->setAnchor(QPoint(box.left() + size.width() / 2, box.top() + size.height()));
}

void GameAskController::openDialog() {
    Session *session = front();
    if (session == nullptr || session->dialog) return;
    session->dialog = true;
    placeDialog();
    const QPixmap shot = m_hud->grab();
    m_overlay.morph(m_hud->geometry(), m_hud->brandRect(), shot, false, [this] {
        const Session *now = front();
        if (now != nullptr && now->dialog) m_hud->show();
    });
}

void GameAskController::closeDialog() {
    Session *session = front();
    if (session == nullptr || !session->dialog) return;
    session->dialog = false;
    if (std::exchange(session->answeredInDialog, false) && session->deck.ready()) session->deck.setCollapsed(true);
    const QRect capsule = m_hud->geometry(), mark = m_hud->brandRect();
    const QPixmap shot = m_hud->grab();
    m_hud->hide();
    m_hud->leaveGame();
    m_overlay.setView(viewOf(*session));
    m_overlay.morph(capsule, mark, shot, true, [this] { refresh(); });
}

void GameAskController::leaveDialog() {
    if (!m_hud->inGame()) return;
    for (Session &session : m_sessions) session.dialog = false;
    m_hud->hide();
    m_hud->leaveGame();
}
