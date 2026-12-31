#pragma once
// 游戏内提问（#204）的两样开发工具，不进启动器（样张里的物品图标取自环境变量 WTFML_GAME_JAR 指的那份 26.2 游戏 jar）：
// - `--game-ask-shots <底图目录>`：把小方、卡片、对话框按原尺寸叠到游戏截图上（离屏出，不动桌面）。
//   底图按文件名取：day / snow / pack / bag / dark（2560×1440）、small（854×480）。
// - `--game-ask-review <底图目录>`：同一套内容在几种底图、四种窗口大小下的卡片与对话框，展开与翻步逐帧，小方逐像素放大。
//   底图：day / night（2560×1440）、day1080、day4k、small（854×480，2K 屏幕上的小窗）。屏幕多大由底图定，不看本机的。
// - `--game-ask-pictures <底图目录>`：带教程图片的卡片、点开的大图、图到了以后长出来的过程。底图同上；
//   图取自环境变量 WTFML_ASK_PICTURES 指的目录（别人网页上的图，不进仓库）。
// - `--game-ask-check`：真桌面、真鼠标。开一个假的游戏窗口（失去焦点时，全屏的它会像 Minecraft 那样
//   把自己最小化），量小方跟不跟得上、被盖住抬不抬得回来、点按钮滚动拖动抢不抢焦点。约 25 秒，期间别动鼠标。
#include "AgentSettingsPage.hpp"
#include "DesktopHudShots.hpp"
#include "GameAskOverlay.hpp"
#include "HudConversation.hpp"
#include "HudScale.hpp"
#include "HudWindow.hpp"
#include "MainWindow.hpp"
#include "Theme.hpp"
#include "agent/GameBridge.hpp"
#include "controllers/AgentController.hpp"
#include "controllers/GameAskController.hpp"
#include "manage/ItemIcons.hpp"

#include <QApplication>
#include <QElapsedTimer>
#include <QEnterEvent>
#include <QImage>
#include <QJsonArray>
#include <QLineEdit>
#include <QPainter>
#include <QPainterPath>
#include <QProcess>
#include <QScreen>
#include <QScrollArea>
#include <QTextStream>
#include <QThread>
#include <QTimer>
#include <QVariantAnimation>

#ifdef Q_OS_WIN
#include <qt_windows.h>
#endif

namespace GameAskAcceptance {

inline bool waitFor(const std::function<bool()> &done, int ms) {
    QElapsedTimer clock;
    clock.start();
    while (!done() && clock.elapsed() < ms) {
        QApplication::processEvents(QEventLoop::AllEvents, 10);
        QThread::msleep(5);
    }
    return done();
}
inline void pause(int ms) { waitFor([] { return false; }, ms); }

inline void configure(AgentController *agent, AgentModelClient *model) {
    agent->setModelClientForTest(model);
    AgentProviderProfile profile;
    profile.id = QStringLiteral("shot");
    profile.name = QStringLiteral("示例服务");
    profile.baseUrl = QStringLiteral("https://api.example.com/v1");
    profile.model = QStringLiteral("example-model");
    agent->applyProfileForTest(profile, QStringLiteral("sk-example"));
}

// ---------------------------------------------------------------------------
// 样张
// ---------------------------------------------------------------------------

inline GameAskRecipe beaconRecipe() {
    const GameAskItem glass{QStringLiteral("minecraft:glass"), QStringLiteral("玻璃")};
    const GameAskItem obsidian{QStringLiteral("minecraft:obsidian"), QStringLiteral("黑曜石")};
    const GameAskItem star{QStringLiteral("minecraft:nether_star"), QStringLiteral("下界之星")};
    GameAskRecipe out;
    for (int i = 0; i < 9; ++i) out.cells.append({i == 4 ? star : i >= 6 ? obsidian : glass});
    out.result = {QStringLiteral("minecraft:beacon"), QStringLiteral("信标")};
    out.station = QStringLiteral("工作台");
    return out;
}

/// 盾牌：26.2 里它的模型画不出来，结果那一格写名字，材料照常有图标。
inline GameAskView shieldView() {
    const GameAskItem planks{QStringLiteral("minecraft:oak_planks"), QStringLiteral("橡木木板")};
    const GameAskItem iron{QStringLiteral("minecraft:iron_ingot"), QStringLiteral("铁锭")};
    GameAskRecipe recipe;
    for (int i = 0; i < 9; ++i)
        recipe.cells.append(i == 6 || i == 8 ? QList<GameAskItem>{} : QList<GameAskItem>{i == 1 ? iron : planks});
    recipe.result = {QStringLiteral("minecraft:shield"), QStringLiteral("盾牌")};
    recipe.station = QStringLiteral("工作台");
    GameAskView v;
    v.card = true;
    v.page = 1;
    v.pages = 2;
    v.prevKey = QStringLiteral(";");
    v.nextKey = QStringLiteral("'");
    v.nextTurn = GameAskView::Turn::Fold;
    v.title = QStringLiteral("在工作台合成盾牌");
    v.body = QStringLiteral("铁锭放第一行正中，其余六格放同一种木板，最下面一行只放中间。");
    v.recipes = {recipe};
    return v;
}
/// 凋灵骷髅头颅也画不出来：材料里有一格写名字。
inline GameAskView skullView() {
    GameAskRecipe recipe;
    recipe.cells = QList<QList<GameAskItem>>(9);
    recipe.cells[0] = {{QStringLiteral("minecraft:paper"), QStringLiteral("纸")}};
    recipe.cells[1] = {{QStringLiteral("minecraft:wither_skeleton_skull"), QStringLiteral("凋灵骷髅头颅")}};
    recipe.result = {QStringLiteral("minecraft:skull_banner_pattern"), QStringLiteral("头颅盾徽图案")};
    recipe.station = QStringLiteral("工作台");
    GameAskView v = shieldView();
    v.title = QStringLiteral("合成头颅盾徽图案");
    v.body = QStringLiteral("纸和凋灵骷髅头颅各一个，放在任意两格。");
    v.recipes = {recipe};
    return v;
}

inline GameAskView stepView(int page) {
    GameAskView v;
    v.card = true;
    v.page = page;
    v.pages = 3;
    v.prevKey = QStringLiteral(";");
    v.nextKey = QStringLiteral("'");
    if (page == 0) v.prevTurn = GameAskView::Turn::Fold;
    if (page == 2) v.nextTurn = GameAskView::Turn::Fold;
    if (page == 0) {
        v.summary = QStringLiteral("信标要用下界之星，得先击败凋灵。");
        v.title = QStringLiteral("备齐三种材料");
        v.body = QStringLiteral("下界之星 1 个，击败凋灵后掉落。玻璃 5 块，用沙子在熔炉里烧制。"
                                "黑曜石 3 块，用钻石镐开采。");
    } else if (page == 1) {
        v.title = QStringLiteral("在工作台合成信标");
        v.body = QStringLiteral("下界之星放正中一格，黑曜石铺满最下面一行，其余五格放玻璃。");
        v.recipes = {beaconRecipe()};
    } else {
        v.title = QStringLiteral("搭底座，点亮信标");
        v.body = QStringLiteral("用 9 块铁块铺成 3×3 的底座，信标放在正中间，上方不能有遮挡。"
                                "右键打开信标，放入一块铁锭，选择效果后确认。");
        v.source = QStringLiteral("游戏内配方；Minecraft Wiki《信标》");
    }
    return v;
}

/// 把屏幕当成 @p screen 这么大。
inline void useScreen(const QSize &screen) {
    HudScale::setScreensForTest({{QRect(QPoint(), screen), QRect(QPoint(), screen)}});
}

struct Shots {
    QApplication &app;
    QString backgrounds, out;
    QString gameJar;  ///< 图标从这份游戏本体 jar 里画
    GameAskOverlay overlay;

    QImage background(const char *name) const {
        const QImage image = QImage(QStringLiteral("%1/%2.png").arg(backgrounds, QLatin1String(name))).convertToFormat(QImage::Format_RGB32);
        useScreen(image.width() < 1000 ? QSize(2560, 1440) : image.size());
        return image;
    }
    static void put(QPainter &p, QWidget *w) {
        if (w == nullptr || !w->isVisible()) return;
        p.setOpacity(w->windowOpacity());
        p.drawPixmap(w->geometry().topLeft(), w->grab());
        p.setOpacity(1);
    }
    /// 小方停在那一周动作的第 @p ms 毫秒（只在思考时有用）。
    void think(int ms) {
        if (auto *run = overlay.tileWindow()->findChild<QVariantAnimation *>(QStringLiteral("gameAskThink"))) run->setCurrentTime(ms);
    }
    /// 小方四周那一块放大 @p zoom 倍；@p wide 连旁边的一行字也带上。
    QImage closeUp(const QImage &canvas, bool wide, int zoom = 4) const {
        const QRect tile = overlay.tileRect();
        const QRect part = tile.adjusted(-24, -24, wide ? 330 : 24, 24) & canvas.rect();
        return canvas.copy(part).scaled(part.size() * zoom, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
    }
    QImage take(const char *bg, const char *name, const GameAskView &view,
                const QPointF &at = GameAskOverlay::defaultTileRatio(), int ms = 1200) {
        QImage canvas = background(bg);
        overlay.setBounds(canvas.rect());
        overlay.setTileRatio(at);
        overlay.setIcons(ItemIcons::render({gameJar}, view.itemIds(), GameAskOverlay::kIconSize));
        overlay.setView(view);
        overlay.setShown(true);
        pause(700);  // 等小方与卡片的过渡走完
        think(ms);
        QPainter p(&canvas);
        for (QWidget *w : overlay.windows()) put(p, w);
        p.end();
        if (*name != 0) {
            canvas.save(QStringLiteral("%1/%2.png").arg(out, QString::fromUtf8(name)));
            if (!view.card)
                closeUp(canvas, !view.line.isEmpty()).save(QStringLiteral("%1/%2-放大.png").arg(out, QString::fromUtf8(name)));
            else if (!view.recipes.isEmpty()) {  // 合成表：原样的像素放大 3 倍，看得出糊不糊
                const QImage card = canvas.copy(overlay.cardRect());
                card.scaled(card.size() * 3, Qt::KeepAspectRatio, Qt::FastTransformation)
                    .save(QStringLiteral("%1/%2-放大.png").arg(out, QString::fromUtf8(name)));
            }
        }
        return canvas;
    }
    void theme(const char *id) {
        Theme::setSpec(Theme::presetSpec(QString::fromLatin1(id)));
        Theme::apply(app);
    }
};

inline void enterGame(HudWindow &hud, Shots &s, const QRect &client, const QString &askKey) {
    s.overlay.setBounds(client);
    hud.enterGame(client, askKey, s.overlay.scale());
}

inline void dialogShot(Shots &s, const char *bg, const char *name, const QString &askKey) {
    QImage canvas = s.background(bg);
    s.overlay.setShown(false);
    HudWindow hud;
    hud.setAgentConfigured(true);
    hud.setInstances(HudShots::demoInstances(), QStringLiteral("spring"));
    enterGame(hud, s, canvas.rect(), askKey);
    hud.setAnchor(QPoint(24 + hud.width() / 2, 430 + hud.height()));
    hud.show();
    const auto say = [&hud](const QString &id, bool user, const QString &text) {
        AgentView::Message m;
        m.id = id;
        m.user = user;
        m.content = text;
        m.status = AgentView::MessageStatus::Complete;
        hud.showAgentMessage(m);
    };
    hud.conversation()->beginTurn();
    hud.setAgentStreaming(true);
    say(QStringLiteral("u1"), true, QStringLiteral("信标怎么做"));
    say(QStringLiteral("a1"), false,
        QStringLiteral("信标要用下界之星，得先击败凋灵。\n\n### 备齐三种材料\n下界之星 1 个，玻璃 5 块，黑曜石 3 块。\n\n"
                       "### 在工作台合成信标\n下界之星放正中一格，黑曜石铺满最下面一行，其余五格放玻璃。\n\n"
                       "### 搭底座，点亮信标\n用 9 块铁块铺成 3×3 的底座，信标放在正中间。\n\n来源：游戏内配方"));
    hud.setAgentStreaming(false);
    pause(1200);
    QPainter p(&canvas);
    Shots::put(p, &hud);
    Shots::put(p, hud.belowPanel());
    p.end();
    canvas.save(QStringLiteral("%1/%2.png").arg(s.out, QString::fromUtf8(name)));
}

inline void morphStrip(Shots &s, const char *name) {
    const QImage bg = s.background("day");
    s.overlay.setBounds(bg.rect());
    s.overlay.setTileRatio(GameAskOverlay::defaultTileRatio());
    HudWindow hud;
    hud.setAgentConfigured(true);
    hud.setInstances(HudShots::demoInstances(), QStringLiteral("spring"));
    hud.setAnchor(QPoint(1280, 470));
    hud.show();
    pause(300);
    const QPixmap shot = hud.grab();
    const QRectF capsule = hud.geometry(), mark = hud.brandRect(), tile = s.overlay.tileRect();
    const QRect crop(0, 380, 1640, 170);
    const qreal moments[] = {0.0, 0.2, 0.4, 0.6, 0.8, 1.0};
    QImage strip(crop.width(), (crop.height() + 6) * 6 - 6, QImage::Format_RGB32);
    strip.fill(Qt::black);
    QPainter out(&strip);
    int y = 0;
    for (const qreal t : moments) {
        QImage frame = bg;
        QPainter p(&frame);
        p.setRenderHints(QPainter::Antialiasing | QPainter::SmoothPixmapTransform);
        GameAskOverlay::paintMorph(p, capsule, mark, tile, shot, t);
        p.end();
        out.drawImage(0, y, frame, crop.x(), crop.y(), crop.width(), crop.height());
        y += crop.height() + 6;
    }
    out.end();
    strip.save(QStringLiteral("%1/%2.png").arg(s.out, QString::fromUtf8(name)));
}

/// 思考那一周里的三帧：跳到最高、抬眼、眨眼。
constexpr int kThinkFrames[] = {370, 1200, 1420};

inline void thinkStrip(Shots &s, const GameAskView &view) {
    QList<QImage> frames;
    for (const int ms : kThinkFrames)
        frames << s.closeUp(s.take("pack", "", view, GameAskOverlay::defaultTileRatio(), ms), false, 6);
    QImage strip(frames[0].width() * 3 + 12, frames[0].height(), QImage::Format_RGB32);
    strip.fill(Qt::black);
    QPainter p(&strip);
    for (int i = 0; i < 3; ++i) p.drawImage(i * (frames[0].width() + 6), 0, frames[i]);
    p.end();
    strip.save(s.out + QStringLiteral("/02b-小方-思考-跳起抬眼眨眼.png"));
}

/// 三套主题色（横着）在天空、雪地、草地、夜里（竖着），都是平时那一档不透明度。
inline void themeGrid(Shots &s) {
    struct Spot { const char *bg; QPointF at; };
    const Spot spots[] = {{"day", {0.0, 0.10}}, {"snow", {0.0, 0.80}}, {"day", {0.0, 0.80}}, {"dark", {0.0, 0.80}}};
    QImage grid;
    int column = 0;
    for (const char *id : {"dark", "emerald", "ocean"}) {
        s.theme(id);
        int row = 0;
        for (const Spot &spot : spots) {
            const QImage cell = s.closeUp(s.take(spot.bg, "", GameAskView(), spot.at), false, 4);
            if (grid.isNull()) {
                grid = QImage((cell.width() + 6) * 3 - 6, (cell.height() + 6) * 4 - 6, QImage::Format_RGB32);
                grid.fill(Qt::black);
            }
            QPainter(&grid).drawImage(column * (cell.width() + 6), row++ * (cell.height() + 6), cell);
        }
        ++column;
    }
    grid.save(s.out + QStringLiteral("/18-小方-三套主题色与四种背景.png"));
    s.theme("dark");
}

/// 上排是 HUD 对话里的那只，下排是游戏里的，身体放到一样大；从左到右平时、跳起、抬眼、眨眼。
inline void sideBySide(Shots &s) {
    HudWindow hud;
    hud.setAgentConfigured(true);
    hud.setInstances(HudShots::demoInstances(), QStringLiteral("spring"));
    hud.show();
    hud.conversation()->beginTurn();
    hud.setAgentStreaming(true);
    GameAskView view;
    view.mood = GameAskView::Mood::Thinking;
    s.take("day", "", view);
    QWidget *small = hud.conversation()->statusIndicator(), *large = s.overlay.tileWindow();
    const auto shot = [](QWidget *w, int ms, qreal bodyShare) {
        for (QVariantAnimation *run : w->findChildren<QVariantAnimation *>()) {
            if (run->duration() == 2400) run->setCurrentTime(ms);
        }
        const qreal zoom = 240.0 / bodyShare;
        QImage image((QSizeF(w->size()) * zoom).toSize(), QImage::Format_ARGB32_Premultiplied);
        image.setDevicePixelRatio(zoom);
        image.fill(Qt::transparent);
        w->render(&image, QPoint(), QRegion(), QWidget::RenderFlags());
        image.setDevicePixelRatio(1);
        return image;
    };
    QImage out(4 * 420, 2 * 420, QImage::Format_RGB32);
    out.fill(QColor(58, 62, 78));
    QPainter p(&out);
    int column = 0;
    for (const int ms : {0, kThinkFrames[0], kThinkFrames[1], kThinkFrames[2]}) {
        const QImage a = shot(small, ms, 15.0), b = shot(large, ms, s.overlay.tileRect().width() / 18.0 * 15.0);
        // 两边都让平时的身体中心落在格子正中
        p.drawImage(QPointF(column * 420 + 210 - 16 * 16, 210 - 10.3 * 16), a);
        p.drawImage(QPointF(column * 420 + 210 - b.width() / 2.0, 420 + 210 - b.height() / 2.0), b);
        ++column;
    }
    p.end();
    out.save(s.out + QStringLiteral("/19-小方特写-上HUD下游戏.png"));
}

/// 设置页「游戏中」那一组。
inline void settingsShot(const QString &path) {
    AgentSettingsPage page;
    page.resize(820, 900);
    page.setAutoFillBackground(true);
    page.show();
    pause(300);
    auto *toggle = page.findChild<QWidget *>(QStringLiteral("agentGameAskToggle"));
    if (toggle == nullptr) return;
    if (auto *scroll = page.findChild<QScrollArea *>()) scroll->ensureWidgetVisible(toggle, 0, 200);
    pause(300);
    const int y = toggle->mapTo(&page, QPoint(0, 0)).y();
    page.grab(QRect(0, std::max(0, y - 110), page.width(), 300)).save(path);
}

inline void runShots(QApplication &app, MainWindow &window, const QString &backgrounds, const QString &out) {
    window.hide();
    Shots s{app, backgrounds, out, qEnvironmentVariable("WTFML_GAME_JAR"), GameAskOverlay{}};
    QDir().mkpath(out);
    s.theme("dark");
    using Mood = GameAskView::Mood;
    const auto mood = [](Mood m, const QString &line) {
        GameAskView v;
        v.mood = m;
        v.line = line;
        return v;
    };
    s.take("day", "01-小方-平时", mood(Mood::Idle, {}));
    s.take("snow", "01b-小方-平时-雪地", mood(Mood::Idle, {}));
    s.take("pack", "02-小方-思考", mood(Mood::Thinking, QStringLiteral("查游戏里的配方…")));
    thinkStrip(s, mood(Mood::Thinking, {}));
    s.take("dark", "03-小方-出错", mood(Mood::Failed, QStringLiteral("网络连接超时，请稍候再试。")));
    s.take("snow", "03b-小方-出错-雪地", mood(Mood::Failed, QStringLiteral("网络连接超时，请稍候再试。")));
    s.take("snow", "04-小方-等确认", mood(Mood::Confirm, QStringLiteral("需要确认，请按 Esc 后点击小方")));
    s.take("day", "05-卡片-第1步带结论", stepView(0));
    s.take("pack", "06-卡片-合成表-有图标", stepView(1));
    s.take("pack", "07-卡片-合成表-写名字", shieldView());
    s.take("pack", "07b-卡片-合成表-材料写名字", skullView());
    s.take("dark", "08-卡片-最后一步带来源", stepView(2));
    s.take("snow", "08b-卡片-雪地", stepView(1));
    s.take("bag", "08c-卡片-开着背包", stepView(1));
    s.take("day", "09-收成一行", mood(Mood::Idle, QStringLiteral("2 / 3　在工作台合成信标")));
    {
        GameAskView writing = stepView(1);
        writing.mood = Mood::Thinking;
        writing.writing = true;
        writing.pages = 0;
        writing.recipes.clear();
        writing.body = QStringLiteral("下界之星放正中一格，黑曜石铺满");
        writing.nextEnabled = false;
        s.take("pack", "10-卡片-正在写", writing);
        GameAskView followUp;  // 看着第 2 步追问之后的新答案：往前是原来那份
        followUp.card = true;
        followUp.pages = 2;
        followUp.prevKey = QStringLiteral(";");
        followUp.nextKey = QStringLiteral("'");
        followUp.prevTurn = GameAskView::Turn::Answer;
        followUp.summary = QStringLiteral("按三行摆，中间一格最要紧。");
        followUp.title = QStringLiteral("先放下界之星");
        followUp.body = QStringLiteral("打开工作台，把下界之星放在九格正中间那一格。");
        s.take("day", "10b-卡片-追问后的新答案", followUp, QPointF(1.0, 0.30));
    }
    dialogShot(s, "pack", "11-对话框", QStringLiteral("`"));
    morphStrip(s, "12-胶囊变小方");
    s.take("small", "13-小窗854x480", stepView(1));
    {
        GameAskView list = stepView(1);
        list.title = QStringLiteral("列表的圆点与编号");
        list.body = QStringLiteral("按顺序做：\n1. 用沙子在熔炉里烧出 5 块玻璃，燃料用煤炭或木炭都可以。\n"
                                   "2. 击败凋灵，拿到下界之星。\n\n10. 两位数的编号不越出左边界。\n\n"
                                   "- 黑曜石要用钻石镐开采，换别的镐挖掉了什么也不掉。\n- 玻璃可以换成染色玻璃。");
        list.recipes.clear();
        s.take("pack", "20-卡片-列表的圆点与编号", list);
        GameAskView tall = stepView(0);
        tall.title = QStringLiteral("结论超过两行");
        tall.summary = QStringLiteral("信标要用下界之星，得先击败凋灵；凋灵要用 4 块灵魂沙和 3 个凋灵骷髅头颅召唤，"
                                      "头颅掉得很少，建议带抢夺附魔的剑去下界要塞多刷几轮，再准备好药水和弓箭。");
        tall.source = QStringLiteral("游戏内配方；Minecraft Wiki《信标》《凋灵》《下界之星》《下界要塞》");
        s.take("day", "21-卡片-结论超过两行", tall);
        tall.title = QStringLiteral("小窗里放不下");
        s.take("small", "22-小窗-右键是向下滚动", tall);
    }
    // 无底的字在四种背景上都要读得清：整合包、雪地是 06、08b，这里补白天、夜里，再拍鼠标移上去。
    s.take("day", "23-卡片-合成表-白天", stepView(1));
    s.take("dark", "24-卡片-合成表-夜里", stepView(1));
    {
        QEnterEvent enter({}, {}, {});
        QApplication::sendEvent(s.overlay.cardWindow(), &enter);
        s.take("day", "25-卡片-鼠标移上去", stepView(1));
        s.take("snow", "27-卡片-雪地-鼠标移上去", stepView(1));
        QEvent leave(QEvent::Leave);
        QApplication::sendEvent(s.overlay.cardWindow(), &leave);
        GameAskView waiting = stepView(1);  // 下一步还没写完：右键和它的键帽压到 40%
        waiting.writing = true;
        waiting.pages = 0;
        waiting.nextEnabled = false;
        s.take("snow", "26-卡片-雪地-合成表-不可用按钮", waiting);
    }
    s.theme("emerald");
    s.take("day", "14-浅色主题-小方与卡片", stepView(0));
    s.overlay.setShown(false);
    morphStrip(s, "14b-浅色主题-胶囊变小方");
    s.theme("dark");
    themeGrid(s);
    sideBySide(s);
    s.overlay.setShown(false);
    settingsShot(out + QStringLiteral("/15-设置开关.png"));
    app.exit(0);
}

/// 内容照实机那几张：信标合成、放不下的长答案。
inline GameAskView beaconView() {
    GameAskView v = stepView(1);
    v.page = 0;
    v.pages = 2;
    v.prevTurn = GameAskView::Turn::Fold;
    v.summary = QStringLiteral("信标要在工作台里合成，需要 5 个玻璃、1 个下界之星和 3 个黑曜石。");
    v.title = QStringLiteral("材料");
    v.body = QStringLiteral("合成一次得到 1 个信标，共需要 5 个玻璃、1 个下界之星、3 个黑曜石，在工作台里摆放合成。"
                            "玻璃用沙子烧制，黑曜石用水浇在岩浆上再用钻石镐挖。");
    return v;
}
inline GameAskView longView() {
    GameAskView v = beaconView();
    v.pages = 1;
    v.recipes.clear();
    v.nextTurn = GameAskView::Turn::Fold;
    v.summary = QStringLiteral("打末影龙前先备好装备和末影之眼，进末地后先拆水晶再打龙。");
    v.title = QStringLiteral("从准备到打龙");
    v.body = QStringLiteral(
        "1. 先备齐装备：铁套或钻石套、铁剑或钻石剑、弓和至少一组箭。这些是打龙的基本保障，缺了很容易被末影人或龙息打死。\n"
        "2. 再带消耗品：金苹果、水桶、垫脚的方块、食物，还可以带几张床。水桶能用来灭火和摔落缓冲，方块能垫高躲避攻击。\n"
        "3. 用末影珍珠加烈焰粉合成末影之眼，烈焰粉来自烈焰人掉落的烈焰棒。建议做 12 个以上，因为传送门要 12 个，找路时眼睛还会碎。\n"
        "4. 在开阔处扔末影之眼，它会朝要塞方向飞，跟着它走并反复扔。眼睛有概率碎掉，所以多带几个备用。\n"
        "5. 找到要塞里的末地传送门框架，把 12 个框架全部放上末影之眼。填满后传送门激活，跳进去就到末地。\n"
        "6. 进入末地后先站在黑曜石平台上别急着往下跳。主岛周围有末影人，掉下去容易被围攻。\n"
        "7. 先处理黑曜石柱顶上的末影水晶，它们会持续给末影龙回血。用弓箭射掉，或者爬上去用镐挖掉，带铁栏杆的那种要靠近挖。\n"
        "8. 末影龙俯冲时攻击头部，停在中央祭坛上时伤害最高。龙息落在地上的紫色雾气不能踩，可以用玻璃瓶收集。\n"
        "9. 打完后中央的返回传送门会开，龙蛋在传送门顶上，用火把或活塞取下来。\n"
        "10. 之后可以从外岛的折跃门去找末地城，那里有鞘翅和潜影贝。");
    v.source = QStringLiteral("中文 Minecraft Wiki、MC百科");
    return v;
}

/// 对话框叠在底图上，W 落在小方平时的位置。
inline void reviewDialog(Shots &s, const char *bg, const QString &name) {
    QImage canvas = s.background(bg);
    s.overlay.setShown(false);
    s.overlay.setBounds(canvas.rect());
    s.overlay.setTileRatio(GameAskOverlay::defaultTileRatio());
    HudWindow hud;
    hud.setAgentConfigured(true);
    hud.setInstances(HudShots::demoInstances(), QStringLiteral("spring"));
    enterGame(hud, s, canvas.rect(), QStringLiteral("`"));
    const QPoint tile = s.overlay.tileRect().center();
    const int mark = hud.brandRect().center().x() - hud.geometry().left();
    hud.setAnchor(QPoint(std::max(8, tile.x() - mark) + hud.width() / 2, tile.y() + hud.height() / 2));
    hud.show();
    const auto say = [&hud](const QString &id, bool user, const QString &text) {
        AgentView::Message m;
        m.id = id;
        m.user = user;
        m.content = text;
        m.status = AgentView::MessageStatus::Complete;
        hud.showAgentMessage(m);
    };
    hud.conversation()->beginTurn();
    hud.setAgentStreaming(true);
    say(QStringLiteral("u1"), true, QStringLiteral("刚才说的信标，最大的基座一共要多少个铁块"));
    say(QStringLiteral("a1"), false,
        QStringLiteral("满级信标基座要 164 个铁块，折合 1476 个铁锭。\n\n### 各层数量\n从下往上四层分别是 9×9、7×7、5×5、3×3，"
                       "加起来 81+49+25+9 = 164 块。每层都要填满，不能空心。\n\n### 其他等级\n1 级只要 3×3 共 9 块，2 级 34 块，"
                       "3 级 83 块，4 级才是 164 块。基座可以用铁块、金块、钻石块、绿宝石块或下界合金块，也可以混着用，效果只跟层数有关。\n\n"
                       "### 摆放\n把信标放在最上层 3×3 的正中央，上方要直通天空。\n\n来源：中文 Minecraft Wiki、MC百科"));
    hud.setAgentStreaming(false);
    pause(1200);
    const auto save = [&](const QString &as) {
        QImage shot = canvas;
        QPainter p(&shot);
        Shots::put(p, &hud);
        Shots::put(p, hud.belowPanel());
        p.end();
        shot.save(QStringLiteral("%1/%2.png").arg(s.out, as));
    };
    save(name);
    hud.showApproval({{QStringLiteral("approvalId"), QStringLiteral("a")},
                      {QStringLiteral("displayName"), QStringLiteral("读取网页")},
                      {QStringLiteral("summary"), QStringLiteral("读取一个网页的正文，用来核对信标基座的数量。")},
                      {QStringLiteral("egress"), QJsonObject{{QStringLiteral("kind"), QStringLiteral("web")},
                                                             {QStringLiteral("reason"), QStringLiteral("向 zh.minecraft.wiki 请求页面")}}},
                      {QStringLiteral("sessionAllowAvailable"), true}});
    pause(400);
    save(name + QStringLiteral("-等确认"));
}

/// 桌面上的 HUD：收起、列表、带对话，屏幕就是底图那么大。
inline void desktopHud(Shots &s, const char *bg, const QString &name) {
    const QImage canvas = s.background(bg);
    HudWindow hud;
    hud.setInstances(HudShots::demoInstances(), QStringLiteral("spring"));
    hud.setAgentConfigured(true);
    hud.setAnchor(HudWindow::defaultAnchor(canvas.rect()));
    hud.show();
    const auto save = [&](const char *state, std::initializer_list<QWidget *> windows) {
        pause(500);
        QImage shot = canvas;
        QPainter p(&shot);
        for (QWidget *w : windows) Shots::put(p, w);
        p.end();
        shot.save(QStringLiteral("%1/%2-%3.png").arg(s.out, name, QString::fromUtf8(state)));
    };
    save("收起", {&hud});
    if (QGuiApplication::platformName() == QLatin1String("offscreen")) {  // 列表会要激活：真平台上不拍
        hud.expandList();
        save("列表", {&hud, hud.instancePopup()});
        hud.collapseList();
    }
    hud.conversation()->beginTurn();
    AgentView::Message m;
    m.id = QStringLiteral("u1");
    m.user = true;
    m.content = QStringLiteral("帮我装一个 1.21.1 的 Fabric，再加上钠和锂");
    m.status = AgentView::MessageStatus::Complete;
    hud.showAgentMessage(m);
    m.id = QStringLiteral("a1");
    m.user = false;
    m.content = QStringLiteral("可以。会新建一个 Fabric 1.21.1 实例，再装两个模组：\n\n- 钠：提高画面帧率\n- 锂：减轻逻辑线程负担\n\n确认后开始下载。");
    hud.showAgentMessage(m);
    hud.showApproval({{QStringLiteral("approvalId"), QStringLiteral("a")},
                      {QStringLiteral("displayName"), QStringLiteral("安装模组")},
                      {QStringLiteral("target"), QStringLiteral("春日生存")},
                      {QStringLiteral("summary"), QStringLiteral("安装 2 个模组。")},
                      {QStringLiteral("preview"), QStringLiteral("钠 0.6.13\n锂 0.15.0")}});
    save("带对话", {&hud, hud.belowPanel()});
}

/// 从现在这一面变到 @p to：在底图 @p bg 上取 @p crop 那一块，几刻横着排。
inline QImage frameStrip(Shots &s, const QImage &bg, const GameAskView &to, const QRect &crop) {
    const int moments[] = {0, 40, 80, 120, 160, 200, 240};
    s.overlay.setView(to);
    auto *flip = s.overlay.cardWindow()->findChild<QVariantAnimation *>(QStringLiteral("gameAskFlip"));
    flip->pause();
    QImage strip((crop.width() + 6) * int(std::size(moments)) - 6, crop.height(), QImage::Format_RGB32);
    strip.fill(Qt::black);
    QPainter out(&strip);
    int x = 0;
    for (const int ms : moments) {
        flip->setCurrentTime(std::min(ms, flip->duration() - 1));
        QImage frame = bg;
        QPainter p(&frame);
        for (QWidget *w : s.overlay.windows()) Shots::put(p, w);
        p.end();
        out.drawImage(x, 0, frame, crop.x(), crop.y(), crop.width(), crop.height());
        x += crop.width() + 6;
    }
    out.end();
    flip->resume();
    return strip;
}

/// 展开、翻到更高的一步、状态行变长。
inline void motionStrips(Shots &s) {
    GameAskView line, longer, step = beaconView();
    line.line = QStringLiteral("1 / 2　材料");
    longer.mood = GameAskView::Mood::Thinking;
    longer.line = QStringLiteral("正在搜索「信标 基座 铁块 数量」…");
    GameAskView shortStep = stepView(0);
    const std::pair<const char *, std::pair<GameAskView, GameAskView>> runs[] = {
        {"展开", {line, step}}, {"换到更高的一步", {shortStep, step}}, {"状态行变长", {line, longer}}};
    const QImage bg = s.background("day");
    for (const auto &[name, views] : runs) {
        s.take("day", "", views.first);
        s.overlay.setIcons(ItemIcons::render({s.gameJar}, step.itemIds(), GameAskOverlay::kIconSize));
        pause(400);
        frameStrip(s, bg, views.second, QRect(60, 400, 640, 480))
            .save(QStringLiteral("%1/e-%2.png").arg(s.out, QString::fromUtf8(name)));
    }
}

inline void runReview(QApplication &app, MainWindow &window, const QString &backgrounds, const QString &out) {
    window.hide();
    Shots s{app, backgrounds, out, qEnvironmentVariable("WTFML_GAME_JAR"), GameAskOverlay{}};
    QDir().mkpath(out);
    s.theme("dark");
    const QPointF side = GameAskOverlay::defaultTileRatio(), sky(0.615, 0.45);
    s.take("day", "a1-信标合成", beaconView(), side);
    s.take("day", "a2-长答案", longView(), side);
    s.take("day", "a3-亮天空", beaconView(), sky);
    s.take("night", "a4-夜里", beaconView(), side);
    struct Size { const char *bg, *name; };
    for (const Size &size : {Size{"small", "854x480"}, Size{"day1080", "1920x1080"}, Size{"day", "2560x1440"}, Size{"day4k", "3840x2160"}}) {
        const QString name = QString::fromUtf8(size.name);
        s.take(size.bg, qPrintable(QStringLiteral("b-") + name + QStringLiteral("-card")), beaconView(), side);
        s.take(size.bg, qPrintable(QStringLiteral("b-") + name + QStringLiteral("-long")), longView(), side);
        reviewDialog(s, size.bg, QStringLiteral("b-") + name + QStringLiteral("-dialog"));
    }
    for (const int percent : {80, 100, 150}) {
        HudScale::setGamePercent(percent);
        s.take("day", qPrintable(QStringLiteral("p-%1").arg(percent)), beaconView(), side);
        reviewDialog(s, "day", QStringLiteral("p-%1-dialog").arg(percent));
    }
    HudScale::setGamePercent(100);
    s.overlay.setShown(false);
    for (const Size &size : {Size{"day1080", "1080p"}, Size{"day", "2K"}, Size{"day4k", "4K"}})
        desktopHud(s, size.bg, QStringLiteral("h-桌面HUD-") + QLatin1String(size.name));
    motionStrips(s);
    // 小方：平时、思考里的抬眼、出错、等确认；窗口三种大小。原样像素，放大在外面做。
    using Mood = GameAskView::Mood;
    for (const Size &size : {Size{"day1080", "1080"}, Size{"day", "1440"}, Size{"day4k", "2160"}, Size{"night", "1440night"}}) {
        for (const auto &[mood, word] : {std::pair{Mood::Idle, "idle"}, std::pair{Mood::Thinking, "think"},
                                         std::pair{Mood::Failed, "failed"}, std::pair{Mood::Confirm, "confirm"}}) {
            GameAskView v;
            v.mood = mood;
            const QImage canvas = s.take(size.bg, "", v, qstrcmp(size.bg, "day") == 0 ? sky : side);
            canvas.copy(s.overlay.tileRect().adjusted(-12, -12, 12, 12))
                .save(QStringLiteral("%1/c-tile-%2-%3.png").arg(out, QLatin1String(size.name), QLatin1String(word)));
        }
    }
    s.overlay.setShown(false);
    morphStrip(s, "d-胶囊变小方");
    settingsShot(out + QStringLiteral("/s-设置页滑条.png"));
    app.exit(0);
}

/// 内容照 12-29 真模型、真网页评测里的回答（自动甘蔗农场、刷铁机）。
inline void runPictures(QApplication &app, MainWindow &window, const QString &backgrounds, const QString &out) {
    window.hide();
    Shots s{app, backgrounds, out, qEnvironmentVariable("WTFML_GAME_JAR"), GameAskOverlay{}};
    QDir().mkpath(out);
    s.theme("dark");
    const auto picture = [](const char *name) {
        return QImage(QStringLiteral("%1/%2.png").arg(qEnvironmentVariable("WTFML_ASK_PICTURES"), QLatin1String(name)));
    };
    const auto step = [&](int page, const char *title, const char *body, const QImage &image, const char *site) {
        GameAskView v;
        v.card = true;
        v.page = page;
        v.pages = 10;
        v.prevKey = QStringLiteral(";");
        v.nextKey = QStringLiteral("'");
        if (page == 0) v.prevTurn = GameAskView::Turn::Fold;
        v.title = QString::fromUtf8(title);
        v.body = QString::fromUtf8(body);
        v.picture = image;
        v.pictureSite = QString::fromUtf8(site);
        return v;
    };
    GameAskView first = step(0, "挖坑倒水种甘蔗",
                             "先挖一个一格深的坑，在坑里倒一桶水，然后在水的两侧种上甘蔗。甘蔗只能种在水边或沙子、泥土、草方块上，"
                             "所以水要留在中间。单台机器只需要活塞 1 个、侦测器 1 个、红石粉 1 份。",
                             picture("g4-run1/ffba60"), "7723.cn");
    first.summary = QStringLiteral("可以，用「侦测器 + 活塞」就能搭一台全自动甘蔗机：甘蔗长到第三格时，侦测器会检测到，并让活塞把它推掉，"
                                   "掉落的甘蔗由漏斗矿车收进箱子。下面按最省材料的单台做法讲起，再扩成一排并加上自动收集。");
    const GameAskView piston = step(1, "放活塞和侦测器",
                                    "在甘蔗后面放一个任意方块，在方块上放一个活塞，活塞的推面朝向甘蔗。再在活塞上面放一个侦测器，"
                                    "侦测器的“脸”（检测面）也要朝向甘蔗。",
                                    picture("g4-run1/7a9889"), "7723.cn");
    GameAskView hopper = step(5, "做处理层", "在顶盖旁边开洞：2 格放大型箱子，3 格放漏斗，让漏斗朝箱子方向输出。",
                              picture("g1-run1/7d313b"), "chinon69.com");
    {
        const GameAskItem iron{QStringLiteral("minecraft:iron_ingot"), QStringLiteral("铁锭")};
        const GameAskItem chest{QStringLiteral("minecraft:chest"), QStringLiteral("箱子")};
        GameAskRecipe recipe;
        recipe.cells = {{iron}, {}, {iron}, {iron}, {chest}, {iron}, {}, {iron}, {}};
        recipe.result = {QStringLiteral("minecraft:hopper"), QStringLiteral("漏斗")};
        recipe.station = QStringLiteral("工作台");
        hopper.recipes = {recipe};
    }
    const QImage row = picture("g4-run1/8f4f0b");
    const GameAskView square = step(3, "扩成一排",
                                    "想提高产量，就把这套结构横向复制成一排，每格甘蔗配一个活塞和一个侦测器。下面几步讲的是这一排的自动收集部分。",
                                    row.copy((row.width() - row.height()) / 2, 0, row.height(), row.height()), "7723.cn");
    s.take("day", "a1-2K-文字加图", piston);
    s.take("day", "a2-2K-图加合成表", hopper);
    s.take("day", "a3-2K-方图", square);
    s.take("day", "a4-2K-第1步", first);
    s.take("day1080", "b1-1080p-文字加图", piston);
    s.take("day1080", "b2-1080p-第1步", first);
    const auto compose = [&s](QImage canvas) {
        QPainter p(&canvas);
        for (QWidget *w : s.overlay.windows()) Shots::put(p, w);
        p.end();
        return canvas;
    };
    s.take("small", "c0-小窗", piston);
    for (int i = 1; i < 6 && s.overlay.scrollBody(1); ++i)
        compose(s.background("small")).save(QStringLiteral("%1/c%2-小窗-滚动.png").arg(out).arg(i));
    for (const auto &[bg, view, name] : {std::tuple{"day", piston, "d1-2K-点开"}, std::tuple{"small", piston, "d2-小窗-点开"}}) {
        s.take(bg, "", view);
        const QImage canvas = s.background(bg);
        while (s.overlay.scrollBody(1)) {}
        QWidget *card = s.overlay.cardWindow();
        const QPoint at = s.overlay.buttonRect(GameAskOverlay::Button::Picture).center();
        for (const auto type : {QEvent::MouseButtonPress, QEvent::MouseButtonRelease}) {
            QMouseEvent click(type, at - card->pos(), at, Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
            QApplication::sendEvent(card, &click);
        }
        card->findChild<QTimer *>(QStringLiteral("gameAskPictureWatch"))->stop();  // 真鼠标不在这里，不停它马上就收
        pause(400);
        compose(canvas).save(QStringLiteral("%1/%2.png").arg(out, QString::fromUtf8(name)));
    }
    // 图到了以后长出来：2K 上字不动；1080p 的第 1 步放不下，整张往上让
    for (const auto &[bg, view, crop, name] : {std::tuple{"day", piston, QRect(0, 400, 620, 500), "e1-长出来-2K"},
                                               std::tuple{"day1080", first, QRect(0, 190, 520, 500), "e2-长出来-1080p第1步"}}) {
        GameAskView bare = view;
        bare.picture = QImage();
        bare.pictureSite.clear();
        s.take(bg, "", bare);
        const QImage canvas = s.background(bg);
        pause(300);
        frameStrip(s, canvas, view, crop).save(QStringLiteral("%1/%2.png").arg(out, QString::fromUtf8(name)));
    }
    for (const auto &[bg, at, word] : {std::tuple{"day", QPointF(0.615, 0.45), "亮云"}, std::tuple{"night", QPointF(0.0, 0.30), "夜里"}}) {
        s.take(bg, "", GameAskView(), at);
        const QImage canvas = s.background(bg);
        pause(300);
        for (const int percent : {75, 90, 100}) {
            s.overlay.tileWindow()->setWindowOpacity(percent / 100.0);
            compose(canvas).copy(s.overlay.tileRect().adjusted(-30, -20, 30, 20))
                .save(QStringLiteral("%1/f-小方-%2-%3.png").arg(out, QString::fromUtf8(word)).arg(percent));
        }
    }
    s.take("day", "g-结论-亮云", beaconView(), QPointF(0.615, 0.45));
    s.take("day", "g-结论-亮云-长", first, QPointF(0.700, 0.30));
    app.exit(0);
}

// ---------------------------------------------------------------------------
// 真桌面检查
// ---------------------------------------------------------------------------
#ifdef Q_OS_WIN

/// 假游戏：子进程里的一个原生窗口。标题里记着它一共失去过几次焦点。
namespace FakeGame {
constexpr UINT kFullscreen = WM_APP + 1;  // 销毁重建成置顶全屏（1.12.2 按 F11 就是这样）
constexpr UINT kVanish = WM_APP + 2;      // 窗口没了，进程还在
inline int losses = 0;
inline bool full = false, changing = false;
inline HWND make(const RECT &r, bool fullscreen);
inline LRESULT CALLBACK proc(HWND w, UINT message, WPARAM wp, LPARAM lp) {
    switch (message) {
    case WM_ACTIVATEAPP:
        if (!wp && !changing) {
            SetWindowTextW(w, reinterpret_cast<const wchar_t *>(QString::number(++losses).utf16()));
            if (full) ShowWindow(w, SW_MINIMIZE);
        }
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        const HDC dc = BeginPaint(w, &ps);
        RECT r;
        GetClientRect(w, &r);
        const HBRUSH brush = CreateSolidBrush(full ? RGB(60, 96, 48) : RGB(96, 140, 190));
        FillRect(dc, &r, brush);
        DeleteObject(brush);
        EndPaint(w, &ps);
        return 0;
    }
    case kFullscreen: {
        MONITORINFO info{};
        info.cbSize = sizeof info;
        GetMonitorInfoW(MonitorFromWindow(w, MONITOR_DEFAULTTONEAREST), &info);
        changing = true;
        DestroyWindow(w);
        full = true;
        SetForegroundWindow(make(info.rcMonitor, true));
        changing = false;
        return 0;
    }
    case kVanish: DestroyWindow(w); return 0;
    case WM_CLOSE: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(w, message, wp, lp);
}
inline HWND make(const RECT &r, bool fullscreen) {
    const HWND w = CreateWindowExW(fullscreen ? WS_EX_TOPMOST : 0, L"WtfmlFakeGame", L"0",
                                   (fullscreen ? WS_POPUP : WS_OVERLAPPEDWINDOW) | WS_VISIBLE, r.left, r.top,
                                   r.right - r.left, r.bottom - r.top, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    UpdateWindow(w);
    return w;
}
inline int run() {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    WNDCLASSW c{};
    c.lpfnWndProc = proc;
    c.hInstance = GetModuleHandleW(nullptr);
    c.hCursor = LoadCursorW(nullptr, reinterpret_cast<LPCWSTR>(IDC_ARROW));
    c.lpszClassName = L"WtfmlFakeGame";
    RegisterClassW(&c);
    make({60, 160, 60 + 1080, 160 + 760}, false);
    const UINT_PTR expiry = SetTimer(nullptr, 0, 120000, nullptr);  // 父进程没了也不会一直留着
    MSG message;
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        if (message.message == WM_TIMER && message.hwnd == nullptr && message.wParam == expiry) break;
        DispatchMessageW(&message);
    }
    return 0;
}
}  // namespace FakeGame

struct Check {
    QTextStream &log;
    DWORD game = 0;
    int failed = 0;
    bool blocked = false;  ///< 鼠标跑到别人的窗口上了
    bool pressed = false;

    HWND window() const {
        struct Find { DWORD pid; HWND found; } find{game, nullptr};
        EnumWindows([](HWND w, LPARAM p) -> BOOL {
            auto *f = reinterpret_cast<Find *>(p);
            DWORD pid = 0;
            GetWindowThreadProcessId(w, &pid);
            wchar_t name[32]{};
            GetClassNameW(w, name, 32);
            if (pid != f->pid || QString::fromWCharArray(name) != QLatin1String("WtfmlFakeGame")) return TRUE;
            f->found = w;
            return FALSE;
        }, reinterpret_cast<LPARAM>(&find));
        return find.found;
    }
    bool gameInFront() const { return window() != nullptr && GetForegroundWindow() == window(); }
    int losses() const {
        wchar_t text[16]{};
        GetWindowTextW(window(), text, 16);
        return QString::fromWCharArray(text).toInt();
    }
    QRect client() const {
        RECT r{};
        POINT at{};
        GetClientRect(window(), &r);
        ClientToScreen(window(), &at);
        return GameWindowTracker::toLogical(QRect(at.x, at.y, r.right, r.bottom));
    }
    static POINT physical(const QPoint &p) {
        const QScreen *screen = QGuiApplication::screenAt(p);
        if (screen == nullptr) screen = QGuiApplication::primaryScreen();
        const QPoint o = screen->geometry().topLeft();
        const qreal k = screen->devicePixelRatio();
        return {LONG(o.x() + qRound((p.x() - o.x()) * k)), LONG(o.y() + qRound((p.y() - o.y()) * k))};
    }
    /// 鼠标底下是不是我们自己的窗口或假游戏。不是就再也不动鼠标键：点到的会是用户别的程序。
    bool ours() const {
        POINT at{};
        GetCursorPos(&at);
        DWORD pid = 0;
        GetWindowThreadProcessId(WindowFromPoint(at), &pid);
        return pid == GetCurrentProcessId() || pid == game;
    }
    void mouse(DWORD flags, DWORD data = 0) {
        const bool release = flags == MOUSEEVENTF_LEFTUP && std::exchange(pressed, false);
        blocked = blocked || !ours();
        if (blocked && !release) return;
        pressed = flags == MOUSEEVENTF_LEFTDOWN;
        INPUT in{};
        in.type = INPUT_MOUSE;
        in.mi.dwFlags = flags;
        in.mi.mouseData = data;
        SendInput(1, &in, sizeof in);
        pause(60);
    }
    void moveTo(const QPoint &p) {
        if (blocked) return;
        const POINT at = physical(p);
        SetCursorPos(at.x, at.y);
        pause(60);
    }
    void click(const QPoint &p) {
        moveTo(p);
        mouse(MOUSEEVENTF_LEFTDOWN);
        mouse(MOUSEEVENTF_LEFTUP);
        pause(250);
    }
    static bool above(const QWidget *ours, HWND other) {
        for (HWND w = GetTopWindow(nullptr); w != nullptr; w = GetWindow(w, GW_HWNDNEXT)) {
            if (w == reinterpret_cast<HWND>(ours->winId())) return true;
            if (w == other) return false;
        }
        return false;
    }
    void check(bool ok, const QString &what, const QString &detail = {}) {
        failed += ok ? 0 : 1;
        log << (ok ? "PASS  " : "FAIL  ") << what << (detail.isEmpty() ? QString() : QStringLiteral("  [%1]").arg(detail)) << "\n";
        log.flush();
    }
};

inline void runCheck(QApplication &app, MainWindow &window, const QString &root) {
    QFile file(root + QStringLiteral("/game-ask-check.txt"));
    if (!file.open(QIODevice::WriteOnly)) return app.exit(2);
    QTextStream log(&file);
    Check c{log};
    POINT cursor{};
    GetCursorPos(&cursor);

    auto *model = new HudShots::B7Model(&window);
    model->reply = QStringLiteral("信标要用下界之星。\n\n### 备齐材料\n下界之星、玻璃、黑曜石。\n\n### 合成信标\n"
                                  "下界之星放正中一格。\n\n### 搭底座\n铺 9 块铁块。\n\n来源：演示");
    configure(window.agentController(), model);
    window.showHud();
    pause(500);
    HudWindow *hud = window.hudWindow();
    GameAskController *ask = window.gameAsk();
    GameAskOverlay *overlay = ask->overlay();
    const QPoint desktopAnchor = hud->anchor();

    QProcess game;
    game.start(QCoreApplication::applicationFilePath(), {QStringLiteral("--fake-game")});
    game.waitForStarted();
    c.game = DWORD(game.processId());
    c.check(waitFor([&] { return c.window() != nullptr; }, 30000), QStringLiteral("假游戏开出窗口"), game.errorString());
    const QString key = GameBridge::sessionKey(77);
    window.gameBridge()->beginLaunch();
    window.gameBridge()->bindSession(key);  // 带上了模组的一趟（模组有没有连上不影响小方出现）
    ask->gameStarted(77, game.processId(), QStringLiteral("spring"));
    const QRect screen = QGuiApplication::primaryScreen()->geometry();
    log << "屏幕 " << screen.width() << "x" << screen.height() << " 缩放 " << qApp->devicePixelRatio() << "\n";

    // 后台起的进程没有切前台的权利，窗口会压在别人下面：先置顶，真点一下切到前台，再还原成普通窗口。
    const auto stack = [&](HWND place) {
        SetWindowPos(c.window(), place, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        pause(200);
    };
    stack(HWND_TOPMOST);
    c.click(c.client().center() + QPoint(200, 200));
    stack(HWND_NOTOPMOST);
    c.check(waitFor([&] { return c.gameInFront(); }, 1000), QStringLiteral("假游戏在前台"));
    if (c.failed > 0) {
        POINT at{};
        GetCursorPos(&at);
        wchar_t under[64]{}, front[64]{};
        GetClassNameW(WindowFromPoint(at), under, 64);
        GetClassNameW(GetForegroundWindow(), front, 64);
        log << "鼠标 " << at.x << "," << at.y << " 底下 " << QString::fromWCharArray(under) << " 前台 "
            << QString::fromWCharArray(front) << " 拦下 " << c.blocked << "\n";
        game.kill();
        game.waitForFinished(3000);
        return app.exit(3);
    }
    c.check(waitFor([&] { return overlay->isShown(); }, 3000) && !hud->isVisible(), QStringLiteral("桌面上的 HUD 收成了小方"));
    const int before = c.losses();
    const auto kept = [&](const QString &what) {
        c.check(c.gameInFront() && c.losses() == before, what + QStringLiteral("：前台还是游戏"),
                QStringLiteral("失焦 %1 次").arg(c.losses() - before));
    };
    kept(QStringLiteral("小方出现"));
    const auto tileAt = [&] { return QStringLiteral("画面 %1,%2 %3x%4 小方 %5,%6").arg(c.client().x()).arg(c.client().y())
                                         .arg(c.client().width()).arg(c.client().height())
                                         .arg(overlay->tileRect().x()).arg(overlay->tileRect().y()); };
    c.check(c.client().contains(overlay->tileRect()) && overlay->tileRect().left() - c.client().left() < 40,
            QStringLiteral("小方贴着画面左边"), tileAt());

    // 窗口拖动、改大小
    SetWindowPos(c.window(), nullptr, 140, 320, 1000, 700, SWP_NOZORDER | SWP_NOACTIVATE);
    c.check(waitFor([&] { return overlay->bounds() == c.client(); }, 600) && c.client().contains(overlay->tileRect()),
            QStringLiteral("窗口挪了、变小了：小方跟上"), tileAt());

    // 卡片：出现、点按钮、滚动、拖动
    const QString reason = window.agentController()->sendFromGame(key, QStringLiteral("spring"), QStringLiteral("信标怎么做"), {});
    c.check(waitFor([&] { return overlay->view().card && overlay->view().mood == GameAskView::Mood::Idle; }, 6000),
            QStringLiteral("回答出来，卡片摊开"), reason);
    pause(500);
    kept(QStringLiteral("卡片出现"));
    c.click(overlay->buttonRect(GameAskOverlay::Button::Next).center());
    c.check(overlay->view().page == 1, QStringLiteral("真鼠标点「下一步」翻到第 2 步"), QString::number(overlay->view().page));
    kept(QStringLiteral("点卡片按钮"));
    c.moveTo(overlay->cardRect().center());
    c.mouse(MOUSEEVENTF_WHEEL, DWORD(-120));
    kept(QStringLiteral("在卡片上滚动"));
    const QPoint from = overlay->tileRect().center(), to = c.client().center() + QPoint(350, -40);
    c.moveTo(from);
    c.mouse(MOUSEEVENTF_LEFTDOWN);
    for (int i = 1; i <= 12; ++i) c.moveTo(from + (to - from) * i / 12);
    c.mouse(MOUSEEVENTF_LEFTUP);
    pause(500);
    c.check((overlay->tileRect().center() - to).manhattanLength() < 12, QStringLiteral("小方拖得动"), tileAt());
    c.check(overlay->cardRect().right() < overlay->tileRect().left(), QStringLiteral("拖到右半边，卡片往左开"));
    kept(QStringLiteral("拖动小方"));
    {
        const QRect r = c.client();
        qApp->primaryScreen()->grabWindow(0, r.x(), r.y(), r.width(), r.height()).save(root + QStringLiteral("/check-card.png"));
    }

    // 点开对话框、滚动、收回
    c.click(overlay->tileRect().center());
    c.check(waitFor([&] { return hud->isVisible() && hud->inGame(); }, 2000) && !overlay->isShown(), QStringLiteral("点小方：变成 HUD 对话框"));
    pause(500);
    kept(QStringLiteral("对话框出现"));
    c.check(c.client().contains(hud->geometry()), QStringLiteral("对话框在画面里"));
    if (hud->belowPanel()->isVisible()) {
        c.click(hud->belowPanel()->geometry().center());
        c.mouse(MOUSEEVENTF_WHEEL, DWORD(-120));
    }
    kept(QStringLiteral("点、滚对话内容"));
    {
        const QRect r = c.client();
        qApp->primaryScreen()->grabWindow(0, r.x(), r.y(), r.width(), r.height()).save(root + QStringLiteral("/check-dialog.png"));
    }
    auto *close = hud->findChild<QWidget *>(QStringLiteral("hudMinimize"));
    c.click(close->mapToGlobal(close->rect().center()));
    c.check(waitFor([&] { return overlay->isShown(); }, 2000) && !hud->isVisible(), QStringLiteral("真鼠标点收回，变回小方"));
    kept(QStringLiteral("收回小方"));

    // 输入框那一段也不拿焦点
    c.click(overlay->tileRect().center());
    waitFor([&] { return hud->isVisible(); }, 2000);
    pause(400);
    auto *input = hud->findChild<QLineEdit *>(QStringLiteral("hudInput"));
    c.click(input->mapToGlobal(input->rect().center()));
    kept(QStringLiteral("点占位文字"));
    c.click(close->mapToGlobal(close->rect().center()));
    waitFor([&] { return overlay->isShown() && !overlay->isMorphing(); }, 2000);

    // 全屏：窗口销毁重建、置顶盖住我们，失焦就最小化
    PostMessageW(c.window(), FakeGame::kFullscreen, 0, 0);
    waitFor([&] { return c.gameInFront() && c.client().height() > 1000 / qApp->devicePixelRatio(); }, 3000);
    c.check(waitFor([&] { return overlay->isShown() && overlay->bounds() == c.client(); }, 2000), QStringLiteral("全屏重建窗口：小方跟到新窗口"), tileAt());
    c.check(waitFor([&] { return Check::above(overlay->tileWindow(), c.window()); }, 1000), QStringLiteral("全屏置顶的游戏盖不住小方"));
    SetWindowPos(c.window(), HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    c.check(waitFor([&] { return Check::above(overlay->tileWindow(), c.window()); }, 1000), QStringLiteral("又被盖住：重新抬上来"));
    c.click(overlay->tileRect().center());
    waitFor([&] { return hud->isVisible(); }, 2000);
    pause(400);
    c.click(close->mapToGlobal(close->rect().center()));
    waitFor([&] { return overlay->isShown() && !overlay->isMorphing(); }, 2000);
    if (overlay->view().card) c.click(overlay->buttonRect(GameAskOverlay::Button::Prev).center());
    c.check(!IsIconic(c.window()) && c.gameInFront() && c.losses() == 0, QStringLiteral("全屏时点小方、收回、点按钮：游戏没有最小化"),
            QStringLiteral("失焦 %1 次").arg(c.losses()));

    // 最小化、切回来、窗口没了
    ShowWindow(c.window(), SW_MINIMIZE);
    c.check(waitFor([&] { return !overlay->isShown() && !overlay->tileWindow()->isVisible(); }, 1000), QStringLiteral("游戏最小化：小方藏起"));
    ShowWindow(c.window(), SW_RESTORE);
    SetForegroundWindow(c.window());
    c.check(waitFor([&] { return overlay->isShown(); }, 2000), QStringLiteral("游戏切回来：小方再出现"));
    PostMessageW(c.window(), FakeGame::kVanish, 0, 0);
    c.check(waitFor([&] { return !overlay->isShown(); }, 1000) && game.state() == QProcess::Running, QStringLiteral("窗口没了、进程还在：小方藏起"));
    game.kill();
    game.waitForFinished(3000);
    ask->gameEnded(77);
    const bool back = waitFor([&] { return hud->isVisible(); }, 1500);
    pause(600);  // 出场动效走完再量位置
    c.check(back && !hud->inGame() && hud->anchor() == desktopAnchor,
            QStringLiteral("游戏退出：HUD 回到桌面原处"),
            QStringLiteral("显示 %1 原处 %2,%3 现在 %4,%5").arg(hud->isVisible()).arg(desktopAnchor.x()).arg(desktopAnchor.y())
                .arg(hud->anchor().x()).arg(hud->anchor().y()));
    hud->activateWindow();
    pause(200);
    c.check(!hud->windowFlags().testFlag(Qt::WindowDoesNotAcceptFocus), QStringLiteral("桌面上的 HUD 照旧能拿焦点"));

    c.check(!c.blocked, QStringLiteral("鼠标一直在自己的窗口上"));
    SetCursorPos(cursor.x, cursor.y);
    log << (c.failed == 0 ? QStringLiteral("全部通过") : QStringLiteral("%1 项没过").arg(c.failed)) << "\n";
    log.flush();
    app.exit(c.failed == 0 ? 0 : 1);
}
#endif

}  // namespace GameAskAcceptance
