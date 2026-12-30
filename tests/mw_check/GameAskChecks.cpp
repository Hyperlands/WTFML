/**
 * @file GameAskChecks.cpp
 * @brief 真 MainWindow 上的游戏内提问界面（#204）：小方什么时候出现、卡片跟着回答走、翻页与追问、
 *        键名、合成表、开关、桌面上的 HUD 收成小方再放回来。
 *
 * 模组那一头是真的本机连接；游戏窗口用假来源（离屏平台没有前台窗口可问），
 * 真窗口上的跟随、重抬和不抢焦点在 `wtfml_desktop_acceptance --game-ask` 里量。
 */

#include "modules/Support.hpp"

#include "GameAskOverlay.hpp"
#include "HudConversation.hpp"
#include "HudScale.hpp"
#include "HudWindow.hpp"
#include "agent/AgentLoop.hpp"
#include "agent/AgentModelClient.hpp"
#include "MainWindow.hpp"
#include "agent/GameBridge.hpp"
#include "controllers/AgentController.hpp"
#include "controllers/GameAskController.hpp"
#include "settings/LauncherSettings.hpp"

#include <QCursor>
#include <QLabel>
#include <QLineEdit>
#include <QSettings>
#include <QTcpSocket>
#include <QVariantAnimation>
#include <QWheelEvent>

namespace {

bool waitUntil(const std::function<bool()> &done, int timeoutMs = 5000) {
    QElapsedTimer clock;
    clock.start();
    while (!done() && clock.elapsed() < timeoutMs) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        QThread::msleep(5);
    }
    return done();
}

void pause(int ms) {
    waitUntil([] { return false; }, ms);
}

/// 一段一段吐字的假模型：`say()` 追加，`finish()` 收尾。
class ScriptedModel final : public AgentModelClient {
public:
    using AgentModelClient::AgentModelClient;
    void start(const Agent::ModelRequest &request) override {
        id = request.requestId;
        context = request.messages.isEmpty() ? QString() : request.messages.constLast().modelContext;
        text.clear();
        ++starts;
    }
    void say(const QString &piece) {
        text += piece;
        emit textDelta(id, piece);
    }
    void finish() {
        Agent::ModelReply reply;
        reply.message.role = Agent::Role::Assistant;
        reply.message.content = text;
        reply.message.status = Agent::MessageStatus::Complete;
        emit finished(id, reply);
    }
    void cancel(const QString &) override {}
    void testConnection(const Agent::ModelRequest &request) override {
        emit connectionTested(request.requestId, true, 200, QString());
    }
    QString id, text, context;
    int starts = 0;
};

struct Mod {
    QTcpSocket socket;
    QList<QJsonObject> queries;
    QStringList messages;

    bool join(const GameBridge::LaunchEnvironment &environment, const QJsonObject &keys) {
        QObject::connect(&socket, &QTcpSocket::readyRead, &socket, [this] {
            while (socket.canReadLine()) {
                const QJsonObject line = QJsonDocument::fromJson(socket.readLine()).object();
                const QString type = line.value(QStringLiteral("type")).toString();
                if (type == QLatin1String("query")) queries.append(line);
                if (type == QLatin1String("message")) messages.append(line.value(QStringLiteral("text")).toString());
            }
        });
        socket.connectToHost(QHostAddress::LocalHost,
                             environment.value(QString::fromLatin1(GameBridge::kPortVariable)).toUShort());
        if (!waitUntil([this] { return socket.state() == QAbstractSocket::ConnectedState; })) return false;
        send({{QStringLiteral("type"), QStringLiteral("hello")},
              {QStringLiteral("protocol"), 1},
              {QStringLiteral("token"), environment.value(QString::fromLatin1(GameBridge::kTokenVariable))},
              {QStringLiteral("minecraft"), QStringLiteral("1.20.1")},
              {QStringLiteral("loader"), QStringLiteral("fabric")},
              {QStringLiteral("keys"), keys}});
        return true;
    }
    void send(const QJsonObject &line) {
        socket.write(QJsonDocument(line).toJson(QJsonDocument::Compact) + '\n');
        socket.flush();
    }
    void ask(const QString &text) {
        send({{QStringLiteral("type"), QStringLiteral("ask")}, {QStringLiteral("text"), text}});
    }
    void press(const char *action) {
        send({{QStringLiteral("type"), QStringLiteral("action")}, {QStringLiteral("action"), QString::fromLatin1(action)}});
    }
};

QJsonObject keyNames(const char *ask, const char *prev, const char *next) {
    return {{QStringLiteral("ask"), QString::fromUtf8(ask)},
            {QStringLiteral("prev"), QString::fromUtf8(prev)},
            {QStringLiteral("next"), QString::fromUtf8(next)}};
}

QJsonObject item(const char *id, const char *name) {
    return {{QStringLiteral("id"), QString::fromUtf8(id)}, {QStringLiteral("name"), QString::fromUtf8(name)}};
}

void click(QWidget *window, const QPoint &global) {
    const QPointF at = window->mapFromGlobal(global);
    QMouseEvent press(QEvent::MouseButtonPress, at, global, Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
    QCoreApplication::sendEvent(window, &press);
    QMouseEvent release(QEvent::MouseButtonRelease, at, global, Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
    QCoreApplication::sendEvent(window, &release);
}

/// 思考结束时小方停在哪：跳着的先落地，看着天的先收回眼睛；看不见就立刻停。
void checkTileSettles() {
    using Mood = GameAskView::Mood;
    Anim::setEnabled(true);
    GameAskOverlay overlay;
    overlay.setBounds(QRect(0, 0, 1280, 720));
    GameAskView view;
    overlay.setView(view);
    overlay.setShown(true);
    auto *think = overlay.tileWindow()->findChild<QVariantAnimation *>(QStringLiteral("gameAskThink"));
    const auto leaveAt = [&](int ms, Mood to) {
        view.mood = Mood::Thinking;
        overlay.setView(view);
        think->setCurrentTime(ms);
        view.mood = to;
        overlay.setView(view);
    };
    const auto running = [&] { return think->state() == QAbstractAnimation::Running; };
    for (const Mood to : {Mood::Idle, Mood::Failed, Mood::Confirm}) {
        leaveAt(370, to);  // 跳到最高
        const bool inAir = running() && think->currentLoopTime() < 760;
        const bool stopped = waitUntil([&] { return !running(); });
        check(inAir && stopped && think->currentLoopTime() >= 760 && think->currentLoopTime() < 900,
              "游戏内提问：在半空时想完，先落地站稳再停", QString::number(think->currentLoopTime()));
    }
    leaveAt(1200, Mood::Idle);  // 正往上看
    check(running() && think->currentLoopTime() >= 1800, "游戏内提问：往上看着时想完，直接把眼睛收回来",
          QString::number(think->currentLoopTime()));
    check(waitUntil([&] { return !running(); }), "游戏内提问：收完就停，不再转下一圈");
    leaveAt(370, Mood::Idle);
    overlay.setShown(false);
    check(!running(), "游戏内提问：看不见时立刻停");
    Anim::setEnabled(false);
}

/// 正文放不下时的右键，和卡片底的深浅。
void checkCardFace() {
    GameAskOverlay overlay;
    overlay.setBounds(QRect(0, 0, 854, 480));
    GameAskView view;
    view.card = true;
    view.body = QStringLiteral("很长的正文。").repeated(80);
    view.writing = true;
    view.nextEnabled = false;
    overlay.setView(view);
    overlay.setShown(true);
    const auto next = [&] { return overlay.buttonRect(GameAskOverlay::Button::Next); };
    check(!next().isEmpty(), "游戏内提问：写到一半还能往下滚时右键可用");
    for (int i = 0; i < 20 && overlay.scrollBody(1); ++i) {}
    check(next().isEmpty(), "游戏内提问：滚到头、下一步还没写时右键不可用");
    QWidget *card = overlay.cardWindow();
    // 字体和缩放会改变笔画总长度。只比较紧邻亮字的黑色像素，柔和投影应占多数；
    // 一圈不透明描边和完全没有投影都应失败。
    const QImage still = card->grab().toImage().scaled(card->size(), Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
    const auto touchesInk = [&](int x, int y) {
        for (int dy = -1; dy <= 1; ++dy) {
            for (int dx = -1; dx <= 1; ++dx) {
                const QColor neighbor = still.pixelColor(x + dx, y + dy);
                if (neighbor.alpha() >= 128 && neighbor.value() >= 160) return true;
            }
        }
        return false;
    };
    int rim = 0, shadow = 0;
    for (int y = 1; y + 1 < still.height(); ++y) {
        for (int x = 1; x + 1 < still.width(); ++x) {
            const QColor c = still.pixelColor(x, y);
            if (c.alpha() < 10 || c.value() > 40 || !touchesInk(x, y)) continue;
            if (c.alpha() >= 180) ++rim;
            else ++shadow;
        }
    }
    check(shadow > 2 * rim, "游戏内提问：字外面只有投影，没有黑描边",
          QStringLiteral("投影 %1，深色边缘 %2").arg(shadow).arg(rim));
    const auto backing = [&] {  // 左缘中间那一点只有底色
        const QRect face = overlay.cardRect().translated(-card->pos());
        const QImage shot = card->grab().toImage();
        return shot.pixelColor((QPointF(face.left() + 2, face.center().y()) * shot.devicePixelRatio()).toPoint()).alpha();
    };
    const int resting = backing();
    QEnterEvent enter({}, {}, {});
    QApplication::sendEvent(card, &enter);
    const int hovered = backing();
    QEvent leave(QEvent::Leave);
    QApplication::sendEvent(card, &leave);
    check(resting > 0 && resting <= 3 && qAbs(hovered - 153) <= 2 && backing() == resting,
          "游戏内提问：卡片底平时看不见但收得到鼠标，鼠标在上面六成，移开退回",
          QStringLiteral("%1 / %2").arg(resting).arg(hovered));
}

using HudScale::Screen;
const QRect k2K(0, 0, 2560, 1440);
const Screen kDesk{k2K, QRect(0, 0, 2560, 1392)};  // 底下 48 是任务栏

void wheel(QWidget *target, int delta, Qt::KeyboardModifiers modifiers) {
    const QPointF at = target->rect().center();
    QWheelEvent event(at, target->mapToGlobal(at), QPoint(), QPoint(0, delta), Qt::NoButton, modifiers, Qt::NoScrollPhase, false);
    QCoreApplication::sendEvent(target, &event);
}
QString rectText(const QRect &r) {
    return QStringLiteral("%1,%2 %3x%4").arg(r.x()).arg(r.y()).arg(r.width()).arg(r.height());
}

/// 小方拖到哪都行，只是不出屏幕；大小看屏幕，不看游戏窗口。
void checkPlacing() {
    const QRect windowed(700, 300, 854, 480);
    HudScale::setScreensForTest({kDesk});
    GameAskOverlay overlay;
    overlay.setBounds(windowed);
    GameAskView view;
    view.card = true;
    view.title = QStringLiteral("一步");
    view.body = QStringLiteral("很长的正文。").repeated(120);
    overlay.setView(view);
    overlay.setShown(true);

    const QSize side = overlay.tileRect().size();
    const auto at = [&] { return overlay.tileRect().center(); };
    overlay.setTileCenter({200, 1100});
    check(at() == QPoint(200, 1100) && overlay.tileRatio().x() < 0 && overlay.tileRatio().y() > 1,
          "游戏内提问：小方拖得出游戏窗口，比例小于 0、大于 1", rectText(overlay.tileRect()));
    const QRect card = overlay.cardRect();
    check(kDesk.available.contains(card) && card.left() > overlay.tileRect().right() && card.height() > windowed.height(),
          "游戏内提问：小方在画面外面时，卡片按屏幕排，不受 62% 限制", rectText(card));
    overlay.setBounds(windowed.translated(60, -40));
    check(at() == QPoint(260, 1060), "游戏内提问：窗口挪动，外面的小方跟着走", rectText(overlay.tileRect()));
    overlay.setBounds(k2K);
    const QRect tucked = overlay.tileRect();
    check(k2K.contains(tucked) && tucked.left() == 0, "游戏内提问：切全屏，外面的小方收回屏幕边上", rectText(tucked));
    overlay.setBounds(windowed);
    check(at() == QPoint(200, 1100), "游戏内提问：退出全屏回到原处", rectText(overlay.tileRect()));

    overlay.setTileCenter({5000, 5000});
    check(overlay.tileRect().bottomRight() == kDesk.available.bottomRight(), "游戏内提问：拖过屏幕边就停在边上，不压任务栏",
          rectText(overlay.tileRect()));
    overlay.setBounds(k2K);
    overlay.setTileCenter({5000, 5000});
    check(overlay.tileRect().bottomRight() == k2K.bottomRight(), "游戏内提问：游戏全屏时可以停到任务栏那一条",
          rectText(overlay.tileRect()));

    const Screen second{QRect(2560, 0, 3840, 2160), QRect(2560, 0, 3840, 2100)};
    HudScale::setScreensForTest({kDesk, second});
    overlay.setBounds(windowed);
    overlay.setTileCenter({4000, 900});
    check(at() == QPoint(4000, 900) && overlay.tileRect().size() == side,
          "游戏内提问：拖得到另一块屏幕，大小仍按游戏那块屏幕", rectText(overlay.tileRect()));
    HudScale::setScreensForTest({kDesk});
    check(kDesk.available.contains(overlay.tileRect()), "游戏内提问：那块屏幕拔掉，小方回到剩下的这块", rectText(overlay.tileRect()));

    // 以前存下的 0..1 的比例，位置和原来一样
    overlay.setTileRatio({1.0, 0.3});
    check(overlay.tileRect() == QRect(700 + 854 - 20 - 48, 300 + 20 + qRound(392 * 0.3), 48, 48),
          "游戏内提问：旧设置里的比例照读", rectText(overlay.tileRect()));

    // 大小
    overlay.setTileRatio(GameAskOverlay::defaultTileRatio());
    const int narrow = overlay.cardRect().width();
    for (const QRect &client : {k2K, QRect(100, 50, 1280, 720), QRect(0, 0, 700, 1200)}) {
        overlay.setBounds(client);
        check(overlay.scale() == 1.0 && overlay.tileRect().size() == side, "游戏内提问：游戏窗口变大变小，HUD 大小不变",
              rectText(overlay.tileRect()));
    }
    overlay.setBounds(k2K);
    check(narrow < overlay.cardRect().width() && overlay.cardRect().width() == 500, "游戏内提问：小窗里只收窄卡片",
          QString::number(narrow));
    HudScale::setScreensForTest({{QRect(0, 0, 3840, 2160), QRect(0, 0, 3840, 2100)}});
    check(overlay.scale() == 1.5 && overlay.tileRect().width() == 72, "游戏内提问：屏幕分辨率变了，当场跟着变",
          rectText(overlay.tileRect()));
    HudScale::setScreensForTest({kDesk});

    // 玩家自己调：小方中心不动
    overlay.setTileCenter({900, 700});
    wheel(overlay.tileWindow(), 120, Qt::NoModifier);
    check(HudScale::gamePercent() == 100, "游戏内提问：没按 Ctrl 滚轮不改大小");
    wheel(overlay.tileWindow(), 120, Qt::ControlModifier);
    check(HudScale::gamePercent() == 105 && at() == QPoint(900, 700), "游戏内提问：Ctrl + 滚轮一格 5%，小方中心不动",
          QStringLiteral("%1 %2").arg(HudScale::gamePercent()).arg(rectText(overlay.tileRect())));
    wheel(overlay.cardWindow(), 120 * 20, Qt::ControlModifier);
    check(HudScale::gamePercent() == 150 && overlay.scale() == 1.5 && at() == QPoint(900, 700),
          "游戏内提问：在卡片上也能调，最大 150%", QString::number(HudScale::gamePercent()));
    overlay.setTileCenter({5000, 700});
    HudScale::setGamePercent(80);
    HudScale::setGamePercent(150);
    check(kDesk.available.contains(overlay.tileRect()), "游戏内提问：在屏幕边上放大，往里收", rectText(overlay.tileRect()));
    wheel(overlay.tileWindow(), -120 * 40, Qt::ControlModifier);
    check(HudScale::gamePercent() == 80, "游戏内提问：最小 80%", QString::number(HudScale::gamePercent()));
    HudScale::setGamePercent(100);
}

/// 展开的途中，落在旧那一行外面的字也已经画出来了：没有一道看不见的边。
void checkNotClipped() {
    Anim::setEnabled(true);
    GameAskOverlay overlay;
    overlay.setBounds(k2K);
    GameAskView view;
    view.line = QStringLiteral("一");
    overlay.setView(view);
    overlay.setShown(true);
    auto *flip = overlay.cardWindow()->findChild<QVariantAnimation *>(QStringLiteral("gameAskFlip"));
    waitUntil([&] { return flip->state() != QAbstractAnimation::Running; });
    view.card = true;
    view.title = QStringLiteral("一步");
    view.body = QStringLiteral("正文。").repeated(60);
    overlay.setView(view);
    flip->pause();
    const QRect next = overlay.buttonRect(GameAskOverlay::Button::Next).translated(-overlay.cardWindow()->pos());
    const auto strongest = [&](int ms) {
        flip->setCurrentTime(ms);
        const QImage shot = overlay.cardWindow()->grab(next).toImage();
        int most = 0;
        for (int y = 0; y < shot.height(); ++y)
            for (int x = 0; x < shot.width(); ++x) most = std::max(most, qAlpha(shot.pixel(x, y)));
        return most;
    };
    const int early = strongest(90), late = strongest(239);
    check(early > 60 && early < late, "游戏内提问：卡片展开到一半，右下角的字已经在淡入，没有被切掉",
          QStringLiteral("%1 → %2").arg(early).arg(late));
    Anim::setEnabled(false);
}

/// 整张红、绿色从上到下 0 到 255 的图：在卡片里找得到它在哪、露出了哪几段。
QImage testPicture(const QSize &size) {
    QImage image(size, QImage::Format_RGB32);
    for (int y = 0; y < size.height(); ++y) {
        const QRgb row = qRgb(255, 255 * y / std::max(1, size.height() - 1), 0);
        std::fill_n(reinterpret_cast<QRgb *>(image.scanLine(y)), size.width(), row);
    }
    return image;
}

/// 教程图片：摆多大、文字动不动、按键怎么滚、点开和收起。
void checkPicture() {
    using Button = GameAskOverlay::Button;
    GameAskOverlay overlay;
    overlay.setBounds(k2K);
    overlay.setTileRatio({0.0, 0.0});  // 下面够高
    GameAskView view;
    view.card = true;
    view.page = 1;
    view.pages = 3;
    view.title = QStringLiteral("放活塞和侦测器");
    view.body = QStringLiteral("在甘蔗后面放一个方块，方块上放活塞，活塞朝向甘蔗。").repeated(2);
    overlay.setView(view);
    overlay.setShown(true);
    QWidget *card = overlay.cardWindow(), *big = overlay.pictureWindow();
    const auto shot = [&] { return card->grab(overlay.cardRect().translated(-card->pos())).toImage(); };
    // 图占的那一块（卡片里的坐标）：红色满、蓝色空的只有它。
    const auto area = [&] {
        const QImage image = shot();
        QRect box;
        for (int y = 0; y < image.height(); ++y)
            for (int x = 0; x < image.width(); ++x) {
                const QColor c = image.pixelColor(x, y);
                if (c.alpha() > 200 && c.red() > 240 && c.blue() < 20) box |= QRect(x, y, 1, 1);
            }
        return box;
    };
    const auto put = [&](const QSize &size) {
        view.picture = size.isEmpty() ? QImage() : testPicture(size);
        view.pictureSite = size.isEmpty() ? QString() : QStringLiteral("example.com");
        overlay.setView(view);
        return area();
    };

    const QRect bare = overlay.cardRect();
    const QImage before = shot();
    const QRect wide = put({1080, 550});
    check(wide.size() == QSize(466, 237) && wide.left() == 17, "游戏内图片：横图占满正文宽", rectText(wide));
    const QRect grown = overlay.cardRect();
    const int above = bare.height() - 50;  // 按钮以上
    check(grown.topLeft() == bare.topLeft() && grown.height() > bare.height() + 237 &&
              shot().copy(0, 0, bare.width(), above) == before.copy(0, 0, bare.width(), above),
          "游戏内图片：图到了，上面的字一个像素都不动，卡片往下长", rectText(grown));
    const QRect square = put({800, 800});
    check(square.size() == QSize(300, 300) && square.left() == 17, "游戏内图片：方图最高 300，靠左", rectText(square));
    const QRect tall = put({400, 1000});
    check(tall.size() == QSize(120, 300) && tall.left() == 17, "游戏内图片：竖图按高缩", rectText(tall));
    const QRect little = put({320, 200});
    check(little.size() == QSize(320, 200) && overlay.buttonRect(Button::Picture).isEmpty(),
          "游戏内图片：小图不放大，也不能点", rectText(little));
    put({});
    check(overlay.cardRect() == bare && shot() == before, "游戏内图片：没有图和原来一模一样");

    // 下面不够高：先缩小一点，字不动
    const int limit = qRound(1440 * 0.62);
    overlay.setTileCenter({44, limit - grown.height() + 40 + 24});  // 差 40 才放得下原大小
    const QRect low = overlay.cardRect();
    const QRect squeezed = put({1080, 550});
    check(squeezed.width() < 466 && squeezed.width() >= 326 && overlay.cardRect().top() == low.top() && !overlay.scrollBody(1),
          "游戏内图片：下面不够高时图缩小一点，字不动，也不用滚", rectText(squeezed));
    overlay.setTileRatio({0.0, 0.60});
    const QRect lifted = area();
    check(lifted.width() == 466 && !overlay.scrollBody(1), "游戏内图片：再低就整张往上让，图照原大小", rectText(lifted));

    // 跟着大小走
    overlay.setTileRatio({0.0, 0.0});
    for (const auto &[percent, width] : {std::pair{80, 373}, std::pair{150, 699}}) {
        HudScale::setGamePercent(percent);
        const QRect scaled = area();
        check(qAbs(scaled.width() - width) <= 1 && qAbs(scaled.height() - width * 550 / 1080) <= 1,
              "游戏内图片：玩家调大小，图跟着缩放", QStringLiteral("%1% %2").arg(percent).arg(rectText(scaled)));
    }
    HudScale::setGamePercent(100);
    overlay.setTileRatio(GameAskOverlay::defaultTileRatio());

    // 小窗：先滚到图，滚到头才翻；比可见区还高的图每一段都露得出来
    const QRect small(700, 300, 854, 480);
    overlay.setBounds(small);
    check(!overlay.buttonRect(Button::Next).isEmpty() && overlay.scrollBody(1), "游戏内图片：小窗里放不下，按键先滚");
    while (overlay.scrollBody(1)) {}
    const QRect reached = area();
    check(reached.height() >= reached.width() * 550 / 1080 - 1 && !overlay.scrollBody(1), "游戏内图片：滚到头看得到整张图，再按才翻步",
          rectText(reached));
    put({500, 1000});
    while (overlay.scrollBody(-1)) {}
    QList<int> seen;
    do {
        const QImage image = shot();
        const QRect box = area();
        for (int y = box.top(); y <= box.bottom(); ++y) seen.append(image.pixelColor(box.center().x(), y).green());
    } while (overlay.scrollBody(1));
    std::sort(seen.begin(), seen.end());
    int gap = seen.isEmpty() ? 255 : std::max(seen.constFirst(), 255 - seen.constLast());
    for (int i = 1; i < seen.size(); ++i) gap = std::max(gap, seen.at(i) - seen.at(i - 1));
    check(gap <= 8, "游戏内图片：比可见区还高的图，滚着看得全", QString::number(gap));

    // ---- 点开 ----
    overlay.setBounds(k2K);
    put({1080, 550});
    const auto center = [&] { return overlay.buttonRect(Button::Picture).center(); };
    int sent = 0;
    QObject::connect(&overlay, &GameAskOverlay::buttonClicked, &overlay, [&] { ++sent; });
    const auto open = [&] {
        QCursor::setPos(center());
        pause(20);
        click(card, center());
        return big->isVisible();
    };
    check(open() && big->size() == QSize(1080, 550) && (big->geometry().center() - k2K.center()).manhattanLength() <= 1 && sent == 0,
          "游戏内图片：点一下在画面正中放大，不超过原图", rectText(big->geometry()));
    check(card->cursor().shape() == Qt::PointingHandCursor, "游戏内图片：能点的图上是手形");
    check(big->windowFlags().testFlag(Qt::WindowDoesNotAcceptFocus) && big->windowFlags().testFlag(Qt::WindowTransparentForInput) &&
              big->testAttribute(Qt::WA_ShowWithoutActivating),
          "游戏内图片：大图不拿焦点，鼠标穿得过去");
    check(overlay.windows().constLast() == big, "游戏内图片：大图也在要抬到游戏上面的窗口里");
    pause(250);
    check(big->isVisible(), "游戏内图片：鼠标停在小图上，大图一直在");
    click(card, center());
    check(!big->isVisible(), "游戏内图片：再点一下收起");

    const GameAskView shown = view;
    const auto closes = [&](const char *how, const std::function<void()> &act) {
        const bool opened = open();
        QMouseEvent over(QEvent::MouseMove, QPointF(center() - card->pos()), center(), Qt::NoButton, Qt::NoButton, Qt::NoModifier);
        QApplication::sendEvent(card, &over);
        act();
        pause(20);
        check(opened && !big->isVisible(), how);
        overlay.setBounds(k2K);
        overlay.setShown(true);
        overlay.setView(shown);
    };
    closes("游戏内图片：鼠标离开小图就收", [&] {
        const QPointF at = overlay.cardRect().center() - card->pos(), off(at.x(), overlay.cardRect().top() - card->y() + 4);
        QMouseEvent move(QEvent::MouseMove, off, card->mapToGlobal(off), Qt::NoButton, Qt::NoButton, Qt::NoModifier);
        QApplication::sendEvent(card, &move);
    });
    closes("游戏内图片：鼠标离开卡片就收", [&] {
        QEvent leave(QEvent::Leave);
        QApplication::sendEvent(card, &leave);
    });
    closes("游戏内图片：翻步就收", [&] { GameAskView next = shown; next.page = 2; next.title = QStringLiteral("下一步"); overlay.setView(next); });
    closes("游戏内图片：卡片收起就收", [&] { GameAskView line; line.line = QStringLiteral("2 / 3"); overlay.setView(line); });
    closes("游戏内图片：图换掉就收", [&] { GameAskView other = shown; other.picture = testPicture({1080, 550}); overlay.setView(other); });
    closes("游戏内图片：图没了就收", [&] { GameAskView none = shown; none.picture = QImage(); overlay.setView(none); });
    closes("游戏内图片：游戏离开前台就收", [&] { overlay.setShown(false); });
    closes("游戏内图片：窗口大小变了就收", [&] { overlay.setBounds(QRect(0, 0, 1920, 1080)); });
    {
        // 游戏把鼠标收走时不发「离开」：把这类事件拦掉，只剩自己看
        struct Deaf final : QObject {
            bool eventFilter(QObject *, QEvent *event) override {
                return event->type() == QEvent::Leave || event->type() == QEvent::MouseMove;
            }
        } deaf;
        const bool opened = open();
        card->installEventFilter(&deaf);
        QCursor::setPos(k2K.center());
        check(opened && waitUntil([&] { return !big->isVisible(); }, 1000), "游戏内图片：收不到「离开」时也自己收");
        card->removeEventFilter(&deaf);
    }
    overlay.setBounds(small);
    while (overlay.scrollBody(1)) {}
    check(open() && big->width() == int(854 * 0.7) && small.contains(big->geometry()), "游戏内图片：大图不超过画面的 70%",
          rectText(big->geometry()));
    overlay.scrollBody(-1);
    check(!big->isVisible(), "游戏内图片：滚动就收");
    overlay.setTileCenter({200, 300});
    check(open() && (big->geometry().center() - small.center()).manhattanLength() <= 1, "游戏内图片：小方在画面外，大图仍在画面正中",
          rectText(big->geometry()));
    put({500, 260});
    check(overlay.buttonRect(Button::Picture).isEmpty() && !big->isVisible() && card->cursor().shape() == Qt::ArrowCursor,
          "游戏内图片：原图不到显示宽度的 1.25 倍，不能点，不变手形");
    QCursor::setPos(0, 0);
}

}  // namespace

void runGameAskChecks(MainWindow &window) {
    HudScale::setScreensForTest({kDesk});
    checkTileSettles();
    checkCardFace();
    checkPlacing();
    checkNotClipped();
    checkPicture();
    {
        HudWindow fresh;
        const int inset = fresh.brandRect().x() - fresh.geometry().left();
        check(inset > 0, "游戏内提问：没显示过的对话框也量得准 W 的位置", QString::number(inset));
    }
    using Mood = GameAskView::Mood;
    using Button = GameAskOverlay::Button;
    using Turn = GameAskView::Turn;
    HudWindow *hud = window.hudWindow();
    AgentController *agent = window.agentController();
    GameAskController *ask = window.gameAsk();
    GameBridge *bridge = window.gameBridge();
    GameAskOverlay *overlay = ask->overlay();
    auto *model = new ScriptedModel(&window);  // 控制器拿着它，得和主窗口同寿
    agent->setModelClientForTest(model);

    // 假的前台：哪个会话在前台、画面多大。
    GameWindowTracker::Target front;
    ask->tracker()->setProbeForTest([&front](const GameWindowTracker::Sessions &) { return front; });
    const auto bringUp = [&](int session, const QRect &client) {
        front = {session, quintptr(session), client};
        ask->tracker()->poll();
    };
    const QRect game(0, 0, 1280, 720);
    const auto view = [&]() -> const GameAskView & { return overlay->view(); };

    // ---- 这一趟没带模组（开关关着、没配接口、没有对应的版本都是这样）：HUD 照旧 ----
    window.showHud();
    ask->gameStarted(901, 900001, QStringLiteral("1.20.1-HudA"));
    bringUp(901, game);
    check(!overlay->isShown() && hud->isVisible() && !hud->inGame(), "游戏内提问：没带模组的游戏不出小方，HUD 照旧在桌面上");
    front = {};
    ask->gameEnded(901);

    // ---- 桌面上的 HUD 收成小方 ----
    window.showHud();
    const QPoint desktopAnchor = hud->anchor();
    const GameBridge::LaunchEnvironment environment = bridge->beginLaunch();
    const QString key = GameBridge::sessionKey(902);
    ask->gameStarted(902, 900002, QStringLiteral("1.20.1-HudA"));
    bridge->bindSession(key);
    check(!overlay->isShown() && hud->isVisible(), "游戏内提问：游戏窗口还没到前台，HUD 照旧在桌面上");
    bringUp(902, game);
    check(waitUntil([&] { return overlay->isShown(); }) && !hud->isVisible(), "游戏内提问：游戏到前台，HUD 收成小方");
    check(view().mood == Mood::Idle && view().line.isEmpty() && !view().card, "游戏内提问：平时只有小方");
    const QRect tile = overlay->tileRect();
    check(tile.center().x() < game.width() * 0.08 && qAbs(tile.top() - game.height() * 0.30) < game.height() * 0.04,
          "游戏内提问：默认贴左边、高度约三成", QStringLiteral("%1,%2").arg(tile.x()).arg(tile.y()));

    front = {};
    ask->tracker()->poll();
    check(!overlay->isShown() && !overlay->tileWindow()->isVisible() && !hud->isVisible(),
          "游戏内提问：游戏不在前台就藏起来");
    bringUp(902, game);
    check(overlay->isShown() && overlay->tileWindow()->isVisible(), "游戏内提问：回到游戏再出现");

    // ---- 启动器里问的不出卡片 ----
    hud->submitted(QStringLiteral("启动器里问一句"));
    check(waitUntil([&] { return agent->loop()->state() == AgentLoop::State::Requesting; }), "游戏内提问：启动器里那一句发出去了");
    model->say(QStringLiteral("### 一\n一。\n\n### 二\n二。"));
    model->finish();
    waitUntil([&] { return !agent->loop()->busy(); });
    pause(150);
    check(!view().card && view().line.isEmpty() && view().mood == Mood::Idle, "游戏内提问：启动器里问的不出卡片、小方不动");

    // ---- 游戏里问：思考 → 第 1 步写完就显示 ----
    Mod mod;
    check(mod.join(environment, keyNames("`", ";", "'")) && waitUntil([&] { return bridge->isConnected(key); }),
          "游戏内提问：模组连上了");
    const int startsBefore = model->starts;
    mod.ask(QStringLiteral("信标怎么做"));
    check(waitUntil([&] { return model->starts == startsBefore + 1; }) && view().mood == Mood::Thinking && !view().line.isEmpty(),
          "游戏内提问：提问后小方转为思考，旁边一行状态", view().line);
    emit agent->hudToolStatus(QStringLiteral("查游戏里的配方…"));
    emit agent->hudToolStatus(QString());
    check(view().line == QStringLiteral("查询完成，正在整理…"), "游戏内提问：查完之后等模型时写明", view().line);
    auto *think = overlay->tileWindow()->findChild<QVariantAnimation *>(QStringLiteral("gameAskThink"));
    check(think != nullptr && (think->state() == QAbstractAnimation::Running) == Anim::enabled(), "游戏内提问：思考时小方在动");
    if (think != nullptr) {
        bool clipped = false;
        for (const int ms : {60, 370, 690, 1200}) {  // 压扁、跳到最高、落地、抬眼
            think->setCurrentTime(ms);
            const QImage tile = overlay->tileWindow()->grab().toImage().convertToFormat(QImage::Format_ARGB32);
            for (int i = 0; i < tile.width(); ++i)
                clipped = clipped || qAlpha(tile.pixel(i, 0)) || qAlpha(tile.pixel(i, tile.height() - 1));
            for (int i = 0; i < tile.height(); ++i)
                clipped = clipped || qAlpha(tile.pixel(0, i)) || qAlpha(tile.pixel(tile.width() - 1, i));
        }
        check(!clipped, "游戏内提问：小方跳起来不被窗口边裁掉");
    }
    model->say(QStringLiteral("先凑材料再合成。\n\n### 准备材料\n玻璃、黑曜石、下界之星。"));
    pause(200);
    check(!view().card, "游戏内提问：第 1 步没写完不出卡片");
    model->say(QStringLiteral("\n\n### 合成信标\n下界之星放中间"));
    check(waitUntil([&] { return view().card; }) && view().title == QStringLiteral("准备材料") &&
              view().summary == QStringLiteral("先凑材料再合成。") && !view().writing && view().mood == Mood::Thinking,
          "游戏内提问：第 1 步写完就显示，不等全部写完", view().title);
    check(view().prevKey == QStringLiteral(";") && view().nextKey == QStringLiteral("'"), "游戏内提问：按钮上是游戏报来的键名");
    mod.press("next");
    check(waitUntil([&] { return view().page == 1; }) && view().writing && view().summary.isEmpty() && view().pages == 0,
          "游戏内提问：下一步没写完也翻得过去，写着正在写，总步数先不给");
    mod.press("prev");
    mod.press("prev");
    check(waitUntil([&] { return !view().card; }) && view().line == QStringLiteral("第 1 步　准备材料"),
          "游戏内提问：没写完就收成一行，也不写总步数", view().line);
    mod.press("next");
    mod.press("next");
    check(waitUntil([&] { return view().page == 1; }), "游戏内提问：重新打开后接着往后翻");
    model->say(QStringLiteral("，玻璃围一圈。\n[[recipe:minecraft:beacon]]\n\n### 放好信标\n搭一层铁块底座。\n\n来源：游戏内配方"));
    model->finish();
    check(waitUntil([&] { return view().mood == Mood::Idle; }) && view().pages == 3 && !view().writing,
          "游戏内提问：写完后小方回到平时", QString::number(view().pages));
    check(think != nullptr && think->state() == QAbstractAnimation::Stopped, "游戏内提问：不在思考时小方不动");

    // ---- 合成表 ----
    check(waitUntil([&] { return !mod.queries.isEmpty(); }) &&
              mod.queries.constFirst().value(QStringLiteral("name")).toString() == QStringLiteral("recipes"),
          "游戏内提问：翻到带合成表的一步就向游戏要配方");
    if (!mod.queries.isEmpty()) {
        const QJsonObject glass = item("minecraft:glass", "玻璃"), star = item("minecraft:nether_star", "下界之星");
        const QJsonObject wrong{{QStringLiteral("type"), QStringLiteral("x")},
                                {QStringLiteral("slots"), QJsonArray{QJsonArray{item("a:b", "泥土")}}},
                                {QStringLiteral("result"), item("minecraft:beacon", "信标")}};
        const QJsonObject raw{{QStringLiteral("type"), QStringLiteral("y")}, {QStringLiteral("raw"), QJsonObject{}}};
        QJsonArray cells;
        for (int i = 0; i < 9; ++i) cells.append(QJsonArray{i == 4 ? star : glass});
        const QJsonObject right{{QStringLiteral("type"), QStringLiteral("minecraft:crafting_shaped")},
                                {QStringLiteral("width"), 3},
                                {QStringLiteral("height"), 3},
                                {QStringLiteral("slots"), cells},
                                {QStringLiteral("result"), item("minecraft:beacon", "信标")},
                                {QStringLiteral("station"), QStringLiteral("工作台")}};
        QJsonObject shipped = right;
        shipped.insert(QStringLiteral("source"), QStringLiteral("default"));
        check(GameAskController::pickRecipe({{QStringLiteral("recipes"), QJsonArray{shipped}}}, {}).station ==
                  QStringLiteral("工作台 · 默认配方"),
              "游戏内提问：游戏自带的默认配方，工作站名后面写明");
        // 主窗口接上的加载口：真的去那个实例的游戏 jar 里画。只放下界之星，别的画不出来。
        const QString jar = InstanceFiles::jarPath(QStringLiteral("1.20.1-HudA"));
        QDir().mkpath(QFileInfo(jar).absolutePath());
        QFile::remove(jar);
        check(makeFakeJar(jar, {{QStringLiteral("assets/minecraft/models/item/nether_star.json"),
                                 R"({"parent":"item/generated","textures":{"layer0":"minecraft:item/nether_star"}})"},
                                {QStringLiteral("assets/minecraft/textures/item/nether_star.png"), makePngBytes(Qt::red)}}),
              "游戏内提问 前提：造得出一份游戏 jar");
        mod.send({{QStringLiteral("type"), QStringLiteral("result")},
                  {QStringLiteral("id"), mod.queries.constFirst().value(QStringLiteral("id"))},
                  {QStringLiteral("ok"), true},
                  {QStringLiteral("data"), QJsonObject{{QStringLiteral("recipes"), QJsonArray{raw, wrong, right}}}}});
        check(waitUntil([&] { return !view().recipes.isEmpty(); }) && view().recipes.constFirst().cells.size() == 9 &&
                  view().recipes.constFirst().station == QStringLiteral("工作台"),
              "游戏内提问：几张配方里画和这一步文字对得上的那张，没有格子的跳过");
        const QHash<QString, QImage> drawn = overlay->icons();
        check(drawn.size() == 1 && drawn.value(QStringLiteral("minecraft:nether_star")).width() == GameAskOverlay::kIconSize,
              "游戏内提问：合成表的图标从这个实例的游戏 jar 里画，画不出来的不给", QStringList(drawn.keys()).join(QLatin1Char(' ')));

        // 图标没回来之前合成表先不出，不先闪一下名字；回来了（哪怕一个也画不出）就出。
        QStringList iconsAsked;
        std::function<void(const QHash<QString, QImage> &)> answer;
        ask->setIconLoader([&](const QStringList &ids, std::function<void(const QHash<QString, QImage> &)> done) {
            iconsAsked = ids;
            answer = std::move(done);
        });
        mod.press("prev");
        mod.press("next");
        check(waitUntil([&] { return bool(answer); }) && view().page == 1 && view().card && view().recipes.isEmpty() &&
                  iconsAsked.contains(QStringLiteral("minecraft:beacon")),
              "游戏内提问：等图标时先不出合成表", iconsAsked.join(QLatin1Char(' ')));
        if (answer) answer({});
        check(view().recipes.size() == 1 && overlay->icons().isEmpty(), "游戏内提问：图标答复之后合成表才出，画不出来就写名字");
        ask->setIconLoader({});
    }

    // ---- 两头收起、重开；按钮也能点 ----
    mod.press("next");
    check(waitUntil([&] { return view().page == 2; }) && view().source == QStringLiteral("游戏内配方") && view().nextTurn == Turn::Fold,
          "游戏内提问：来源在最后一步下面", view().source);
    mod.press("next");
    check(waitUntil([&] { return !view().card; }) && view().line.contains(QStringLiteral("放好信标")),
          "游戏内提问：最后一步再往后收成一行", view().line);
    mod.press("prev");
    check(waitUntil([&] { return view().card; }) && view().page == 2, "游戏内提问：收着时按任一个都重新打开");
    QWidget *focusBefore = QApplication::focusWidget();
    click(overlay->cardWindow(), overlay->buttonRect(Button::Prev).center());
    check(view().page == 1 && QApplication::focusWidget() == focusBefore, "游戏内提问：卡片上的按钮点得动，焦点没动");
    check(overlay->tileWindow()->windowFlags().testFlag(Qt::WindowDoesNotAcceptFocus) &&
              overlay->cardWindow()->windowFlags().testFlag(Qt::WindowDoesNotAcceptFocus),
          "游戏内提问：小方和卡片都不接受焦点");

    // ---- 改键 ----
    mod.send({{QStringLiteral("type"), QStringLiteral("keys")}, {QStringLiteral("keys"), keyNames("G", "[", "]")}});
    check(waitUntil([&] { return view().nextKey == QStringLiteral("]"); }) && view().prevKey == QStringLiteral("["),
          "游戏内提问：改键后键名跟着变", view().nextKey);

    // ---- 看着第 2 步追问：带上这一步；前面的答案留着 ----
    check(ask->viewingStep(key).value(QStringLiteral("number")).toInt() == 2, "游戏内提问：知道玩家正在看第 2 步");
    mod.ask(QStringLiteral("这步没懂"));
    check(waitUntil([&] { return view().mood == Mood::Thinking; }) && !view().card && !view().line.isEmpty() &&
              model->context.contains(QStringLiteral("viewing step 2: 合成信标")),
          "游戏内提问：追问时现场行写着正在看的那一步", model->context.left(200));
    mod.press("prev");
    check(waitUntil([&] { return view().card; }) && view().title == QStringLiteral("合成信标") && !view().note.isEmpty(),
          "游戏内提问：新答案写出来之前能翻回去看原来那一步", view().note);
    model->say(QStringLiteral("分两下摆。\n\n### 摆下界之星\n放正中一格。\n\n### 围玻璃\n摆满上面三格和两侧。"));
    model->finish();
    check(waitUntil([&] { return view().mood == Mood::Idle; }) && view().title == QStringLiteral("摆下界之星") && view().pages == 2 &&
              view().prevTurn == Turn::Answer,
          "游戏内提问：新答案第 1 步写完就翻过去", view().title);
    mod.press("prev");
    check(waitUntil([&] { return view().title == QStringLiteral("合成信标"); }) && view().page == 1 && view().card,
          "游戏内提问：第 1 步再往前，回到上一份答案离开时的那一步", view().title);
    mod.press("next");
    check(waitUntil([&] { return view().title == QStringLiteral("放好信标"); }) && view().nextTurn == Turn::Answer,
          "游戏内提问：接着看原来的第 3 步", view().title);
    mod.press("next");
    check(waitUntil([&] { return view().title == QStringLiteral("摆下界之星"); }) && view().card,
          "游戏内提问：旧答案的最后一步再往后，是下一份答案", view().title);

    // ---- 正忙：聊天栏和小方旁都写原因 ----
    hud->submitted(QStringLiteral("启动器里再问一句"));
    waitUntil([&] { return agent->loop()->busy(); });
    check(view().card && view().mood == Mood::Idle, "游戏内提问：启动器里另问时，游戏里的卡片留着不动");
    mod.ask(QStringLiteral("再问"));
    check(waitUntil([&] { return view().noteWarns; }) && view().title == QStringLiteral("摆下界之星"),
          "游戏内提问：正忙时写一行原因、步骤不变", view().note);
    check(waitUntil([&] { return !mod.messages.isEmpty(); }), "游戏内提问：正忙的原因也发回聊天栏");
    model->say(QStringLiteral("好。"));
    model->finish();
    waitUntil([&] { return !agent->loop()->busy(); });

    // ---- 出错 ----
    mod.ask(QStringLiteral("会出错的一问"));
    waitUntil([&] { return agent->loop()->state() == AgentLoop::State::Requesting && view().mood == Mood::Thinking; });
    {
        Agent::Error error;
        error.kind = Agent::ErrorKind::Unauthorized;
        error.message = QStringLiteral("API Key 无效");
        emit model->failed(model->id, error);
    }
    check(waitUntil([&] { return view().mood == Mood::Failed; }) && view().card && view().note.contains(QStringLiteral("API Key 无效")),
          "游戏内提问：出错时写一行原因，前面的答案还在", view().note + view().line);

    // ---- 卡片的尺寸与位置 ----
    mod.ask(QStringLiteral("量一量"));
    waitUntil([&] { return agent->loop()->state() == AgentLoop::State::Requesting; });
    model->say(QStringLiteral("### 一步\n") + QStringLiteral("很长的正文。").repeated(60) + QStringLiteral("\n\n### 两步\n完。"));
    model->finish();
    waitUntil([&] { return view().card && view().mood == Mood::Idle; });
    for (const QRect &client : {QRect(0, 0, 2560, 1440), QRect(100, 50, 1280, 720), QRect(0, 0, 854, 480), QRect(0, 0, 700, 1200)}) {
        for (const QPointF &at : {GameAskOverlay::defaultTileRatio(), QPointF(1.0, 0.3), QPointF(0.45, 0.4), QPointF(0.0, 1.0)}) {
            bringUp(902, client);
            overlay->setTileRatio(at);
            const QRect card = overlay->cardRect();
            const QString where = QStringLiteral("%1x%2 小方 %3,%4 卡片 %5,%6 %7x%8").arg(client.width()).arg(client.height())
                                      .arg(at.x()).arg(at.y()).arg(card.x()).arg(card.y()).arg(card.width()).arg(card.height());
            check(client.contains(card) && !card.contains(client.center()) && !card.intersects(overlay->tileRect()) &&
                      card.width() <= client.width() * 0.45 + 1 && card.bottom() <= client.top() + client.height() * 0.62 + 1,
                  "游戏内提问：卡片在画面里、不盖正中、不压小方、不过宽不过低", where);
        }
    }
    bringUp(902, game);
    overlay->setTileRatio(QPointF(1.0, 0.3));
    check(overlay->cardRect().right() < overlay->tileRect().left(), "游戏内提问：小方拖到右边，卡片往左开");
    overlay->setTileRatio(GameAskOverlay::defaultTileRatio());
    mod.press("next");
    check(waitUntil([&] { return overlay->view().page == 1; }, 400) == false, "游戏内提问：正文放不下时先滚，不直接翻走");
    for (int i = 0; i < 12 && view().page == 0; ++i) {
        mod.press("next");
        pause(60);
    }
    check(view().page == 1, "游戏内提问：滚到头再按就翻页");

    // ---- 点开小方：HUD 对话框 ----
    click(overlay->tileWindow(), overlay->tileRect().center());
    check(waitUntil([&] { return hud->isVisible(); }) && hud->inGame() && !overlay->isShown(), "游戏内提问：点小方变成 HUD 对话框");
    auto *input = hud->findChild<QLineEdit *>(QStringLiteral("hudInput"));
    check(input != nullptr && input->isReadOnly() && input->placeholderText().contains(QStringLiteral("「G」")),
          "游戏内提问：对话框不给输入框，占位处写按哪个键提问", input != nullptr ? input->placeholderText() : QString());
    check(hud->windowFlags().testFlag(Qt::WindowDoesNotAcceptFocus) && hud->belowPanel()->windowFlags().testFlag(Qt::WindowDoesNotAcceptFocus),
          "游戏内提问：对话框和它的浮层都不接受焦点");
    check(k2K.contains(hud->geometry()) && (hud->brandRect().center() - overlay->tileRect().center()).manhattanLength() <= 2,
          "游戏内提问：对话框的 W 落在小方那里", rectText(hud->geometry()));
    check(hud->size() == QSize(HudWindow::kWidth, HudWindow::kHeight), "游戏内提问：2K 屏幕上对话框和桌面 HUD 一样大");
    {
        const QPoint mark = hud->brandRect().center();
        wheel(hud->conversation()->scrollArea()->viewport(), 240, Qt::ControlModifier);
        check(HudScale::gamePercent() == 110 && hud->width() == 594 &&
                  (hud->brandRect().center() - mark).manhattanLength() <= 2,
              "游戏内提问：对话框上 Ctrl + 滚轮，当场变大，W 不动", rectText(hud->geometry()));
        check(LauncherSettings().gameAskScale() == 110, "游戏内提问：调过的大小落盘");
        // 人在设置页拖滑条时游戏不在前台：小方跟着改的位置也要落盘。
        front = {};
        ask->tracker()->poll();
        HudScale::setGamePercent(80);
        check(LauncherSettings().gameAskTile() == overlay->tileRatio(), "游戏内提问：游戏不在前台时调大小，位置一起落盘");
        bringUp(902, game);
        int least = 100;
        for (const QLabel *label : hud->belowPanel()->findChildren<QLabel *>()) least = std::min(least, label->font().pixelSize());
        check(least >= 12 && input->font().pixelSize() >= 12, "游戏内提问：缩到最小，字也不小于 12 像素", QString::number(least));
        HudScale::setGamePercent(100);
        // 拖出游戏窗口：停在哪就是哪，不出屏幕
        const auto drag = [&](const QPoint &by) {
            const QPointF grip(4, hud->height() / 2.0);
            const QPointF from = hud->mapToGlobal(grip), to = from + by;
            QMouseEvent press(QEvent::MouseButtonPress, grip, from, Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
            QCoreApplication::sendEvent(hud, &press);
            QMouseEvent move(QEvent::MouseMove, grip + by, to, Qt::NoButton, Qt::LeftButton, Qt::NoModifier);
            QCoreApplication::sendEvent(hud, &move);
            QMouseEvent release(QEvent::MouseButtonRelease, grip, to, Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
            QCoreApplication::sendEvent(hud, &release);
        };
        const QPoint before = hud->pos();
        drag({1300, 100});
        check(hud->pos() == before + QPoint(1300, 100) && !game.contains(hud->geometry()), "游戏内提问：对话框拖得出游戏窗口",
              rectText(hud->geometry()));
        drag({9000, 0});
        check(k2K.contains(hud->geometry()), "游戏内提问：对话框拖不出屏幕", rectText(hud->geometry()));
        overlay->setTileRatio(GameAskOverlay::defaultTileRatio());
    }
    mod.socket.disconnectFromHost();
    check(waitUntil([&] { return !bridge->isConnected(key); }) && input->isReadOnly() &&
              hud->windowFlags().testFlag(Qt::WindowDoesNotAcceptFocus),
          "游戏内提问：连接断了也不给输入框、不接受焦点");
    hud->findChild<QAbstractButton *>(QStringLiteral("hudMinimize"))->click();
    check(waitUntil([&] { return overlay->isShown(); }) && !hud->isVisible() && !hud->inGame(), "游戏内提问：收回小方");

    // ---- 游戏退出：HUD 恢复原样 ----
    front = {};
    ask->gameEnded(902);
    bridge->endSession(key);
    check(waitUntil([&] { return hud->isVisible(); }) && !overlay->isShown() && hud->anchor() == desktopAnchor &&
              !hud->windowFlags().testFlag(Qt::WindowDoesNotAcceptFocus) && !input->isReadOnly(),
          "游戏内提问：游戏退出后 HUD 回到桌面原处", QStringLiteral("%1,%2").arg(hud->anchor().x()).arg(hud->anchor().y()));

    // ---- 两局同时开：跟着前台那个 ----
    for (const int id : {903, 904}) {
        bridge->beginLaunch();
        bridge->bindSession(GameBridge::sessionKey(id));
    }
    ask->gameStarted(903, 900003, QStringLiteral("1.20.1-HudA"));
    ask->gameStarted(904, 900004, QStringLiteral("1.21-HudB"));
    bringUp(903, game);
    waitUntil([&] { return overlay->isShown(); });
    ask->showProblem(GameBridge::sessionKey(904), QStringLiteral("四号的原因"));
    check(ask->frontInstanceId() == QStringLiteral("1.20.1-HudA") && view().line.isEmpty(), "游戏内提问：两局同时开，小方跟前台那个");
    bringUp(904, QRect(0, 0, 1000, 700));
    check(ask->frontInstanceId() == QStringLiteral("1.21-HudB") && view().line == QStringLiteral("四号的原因") &&
              overlay->bounds().width() == 1000,
          "游戏内提问：前台换成另一局，小方和内容跟过去", view().line);
    front = {};
    for (const int id : {903, 904}) {
        ask->gameEnded(id);
        bridge->endSession(GameBridge::sessionKey(id));
    }

    // ---- 位置记得住 ----
    emit overlay->tileMoved(QPointF(0.25, 0.5));
    check(LauncherSettings().gameAskTile() == QPointF(0.25, 0.5), "游戏内提问：拖过的位置按比例落盘");
    emit overlay->tileMoved(QPointF(-0.4, 1.7));
    check(LauncherSettings().gameAskTile() == QPointF(-0.4, 1.7), "游戏内提问：画面外面的位置也落盘");
    for (const auto &[written, read] : {std::pair{999, 150}, std::pair{0, 80}, std::pair{103, 105}, std::pair{102, 100}}) {
        QSettings().setValue(QStringLiteral("Launcher/GameAskScale"), written);
        check(LauncherSettings().gameAskScale() == read, "游戏内提问：存着的大小越界夹到边上，不在档上取最近一档",
              QStringLiteral("%1 → %2").arg(written).arg(LauncherSettings().gameAskScale()));
    }
    QSettings().remove(QStringLiteral("Launcher/GameAskScale"));
    check(LauncherSettings().gameAskScale() == 100, "游戏内提问：没调过是 100%");

    // ---- 教程图片：答案一写出编号就都去取；图到了视图里才有；失败不重试；总量 64 MB ----
    {
        check(agent->pictureTransportForTest() != nullptr &&
                  agent->pictureTransportForTest() != agent->webTransportForTest(),
              "游戏内图片：取图走独立的一条网络传输，取消一轮提问不会掐掉正在下的图");
        int unknownCalls = 0;
        QImage unknownImage;
        QString unknownSite = QStringLiteral("unset");
        agent->loadWebPicture(QStringLiteral("ffffff"), [&](const QImage &image, const QString &site) {
            ++unknownCalls;
            unknownImage = image;
            unknownSite = site;
        });
        check(unknownCalls == 1 && unknownImage.isNull() && unknownSite.isEmpty(),
              "游戏内图片：不认识的编号也回调一次空图，不发请求", unknownSite);

        QStringList pictureAsked;
        QHash<QString, std::function<void(const QImage &, const QString &)>> pictureDone;
        ask->setPictureLoader([&](const QString &id, std::function<void(const QImage &, const QString &)> done) {
            pictureAsked.append(id);
            pictureDone.insert(id, std::move(done));
        });
        const auto askedCount = [&](const QString &id) { return pictureAsked.count(id); };
        const auto answerPicture = [&](const QString &id, const QImage &image, const QString &site) {
            const auto it = pictureDone.find(id);
            if (it == pictureDone.end()) return;
            auto done = std::move(it.value());
            pictureDone.erase(it);
            done(image, site);
        };
        const QImage smallPicture(320, 200, QImage::Format_ARGB32);

        const int pictureSession = 905;
        const GameBridge::LaunchEnvironment pictureEnv = bridge->beginLaunch();
        const QString pictureKey = GameBridge::sessionKey(pictureSession);
        ask->gameStarted(pictureSession, 900005, QStringLiteral("1.20.1-HudA"));
        bridge->bindSession(pictureKey);
        bringUp(pictureSession, game);
        check(waitUntil([&] { return overlay->isShown(); }), "游戏内图片：这一局的小方出来了");
        Mod pictureMod;
        check(pictureMod.join(pictureEnv, keyNames("`", ";", "'")) &&
                  waitUntil([&] { return bridge->isConnected(pictureKey); }),
              "游戏内图片：模组连上了");
        const int pictureStarts = model->starts;
        pictureMod.ask(QStringLiteral("刷铁机怎么搭"));
        check(waitUntil([&] { return model->starts == pictureStarts + 1; }), "游戏内图片：问题发出去了");
        model->say(QStringLiteral("先把平台搭起来。\n\n### 搭平台\n先铺 9×9 的石头。\n[[image:aaaaaa]]\n\n"
                                  "### 放床\n床摆在中间。\n[[image:bbbbbb]]\n\n"
                                  "### 封顶\n上面盖住。\n[[image:cccccc]]\n"));
        model->finish();
        check(waitUntil([&] {
                  return view().card && view().title == QStringLiteral("搭平台") && view().mood == Mood::Idle &&
                         askedCount(QStringLiteral("cccccc")) == 1;
              }),
              "游戏内图片：答案里写出编号就都去取，不等翻到那一步", pictureAsked.join(QLatin1Char(',')));
        check(view().picture.isNull() && view().pictureSite.isEmpty(),
              "游戏内图片：还没下到时不显示，两个字段都是空的");
        answerPicture(QStringLiteral("aaaaaa"), smallPicture, QStringLiteral("example.com"));
        check(waitUntil([&] { return !view().picture.isNull(); }) &&
                  view().pictureSite == QStringLiteral("example.com"),
              "游戏内图片：图到了当前这一步的视图里才有，带着来源网站", view().pictureSite);

        pictureMod.press("next");
        check(waitUntil([&] { return view().page == 1; }) && view().picture.isNull(),
              "游戏内图片：没下到的下一步没有图");
        const int askedBeforeFail = pictureAsked.size();
        answerPicture(QStringLiteral("bbbbbb"), QImage(), QStringLiteral("example.com"));
        pause(60);
        check(view().picture.isNull(), "游戏内图片：失败的图当没有这张图");
        pictureMod.press("prev");
        waitUntil([&] { return view().page == 0; });
        pictureMod.press("next");
        check(waitUntil([&] { return view().page == 1; }) && view().picture.isNull() &&
                  askedCount(QStringLiteral("bbbbbb")) == 1 && pictureAsked.size() == askedBeforeFail,
              "游戏内图片：失败的编号不重试", pictureAsked.join(QLatin1Char(',')));

        // 一份答案的图加起来超过 64 MB（单张 2048×2048 约 16 MB）：取图次数有限、不会来回重下。
        const QStringList bigIds{QStringLiteral("100000"), QStringLiteral("100001"), QStringLiteral("100002"),
                                 QStringLiteral("100003"), QStringLiteral("100004"), QStringLiteral("100005")};
        QString bigAnswer = QStringLiteral("第二台。\n");
        for (int i = 0; i < bigIds.size(); ++i) {
            bigAnswer += QStringLiteral("\n### 第 %1 步\n做第 %1 步。\n[[image:%2]]\n")
                             .arg(i + 1).arg(bigIds.at(i));
        }
        const QImage bigPicture(2048, 2048, QImage::Format_ARGB32);
        const int bigStarts = model->starts;
        pictureMod.ask(QStringLiteral("再搭一台"));
        check(waitUntil([&] { return model->starts == bigStarts + 1; }), "游戏内图片：第二个问题发出去了");
        model->say(bigAnswer);
        model->finish();
        check(waitUntil([&] {
                  return view().card && view().pages == 6 && view().mood == Mood::Idle &&
                         askedCount(QStringLiteral("100005")) == 1;
              }),
              "游戏内图片：第二份答案的 6 张图都去取了", pictureAsked.join(QLatin1Char(',')));
        for (const QString &id : bigIds) answerPicture(id, bigPicture, QStringLiteral("big.example"));
        pause(200);
        check(askedCount(QStringLiteral("100000")) == 1 && askedCount(QStringLiteral("100001")) == 1 &&
                  !view().picture.isNull(),
              "游戏内图片：一份答案的图超过 64 MB 时不会来回重下（正在看的那一步没被挤掉）",
              pictureAsked.join(QLatin1Char(',')));
        const int requestsAfterBig = pictureAsked.size();
        pause(200);
        check(pictureAsked.size() == requestsAfterBig, "游戏内图片：不再自动重下，取图次数有限",
              QString::number(pictureAsked.size()));

        pictureMod.press("next");
        check(waitUntil([&] { return view().page == 1; }) && askedCount(QStringLiteral("100001")) == 2 &&
                  view().picture.isNull(),
              "游戏内图片：翻到被挤出缓存的步骤时重取一次，取回来之前先不显示",
              pictureAsked.join(QLatin1Char(',')));
        answerPicture(QStringLiteral("100001"), bigPicture, QStringLiteral("big.example"));
        check(waitUntil([&] { return !view().picture.isNull(); }) &&
                  view().pictureSite == QStringLiteral("big.example"),
              "游戏内图片：重取的图到了就显示出来");
        pictureMod.press("prev");
        waitUntil([&] { return view().page == 0; });
        pictureMod.press("next");
        check(waitUntil([&] { return view().page == 1; }) && askedCount(QStringLiteral("100001")) == 2 &&
                  !view().picture.isNull(),
              "游戏内图片：缓存里还在的图翻回来不重取", pictureAsked.join(QLatin1Char(',')));

        // 游戏退出：清空图片和状态；退出时还在途的图回来直接丢掉。
        const int lateStarts = model->starts;
        pictureMod.ask(QStringLiteral("还会再问一次"));
        check(waitUntil([&] { return model->starts == lateStarts + 1; }), "游戏内图片：第三个问题发出去了");
        model->say(QStringLiteral("很快就好。\n\n### 一步\n先做这个。\n[[image:200000]]\n\n"
                                  "### 两步\n再做这个。\n[[image:200001]]\n"));
        model->finish();
        check(waitUntil([&] {
                  return view().card && view().pages == 2 && view().mood == Mood::Idle &&
                         askedCount(QStringLiteral("200001")) == 1;
              }),
              "游戏内图片：第三份答案的两张图都在取", pictureAsked.join(QLatin1Char(',')));
        answerPicture(QStringLiteral("200000"), smallPicture, QStringLiteral("late.example"));
        check(waitUntil([&] { return !view().picture.isNull(); }), "游戏内图片：先到的那张显示出来了");

        front = {};
        pictureMod.socket.disconnectFromHost();
        ask->gameEnded(pictureSession);
        bridge->endSession(pictureKey);
        check(waitUntil([&] { return hud->isVisible(); }), "游戏内图片：最后一个游戏退出，HUD 回来");
        const auto late = pictureDone.find(QStringLiteral("200001"));
        check(late != pictureDone.end(), "游戏内图片：退出时这一张还在途");
        if (late != pictureDone.end()) {
            auto done = std::move(late.value());
            pictureDone.erase(late);
            done(smallPicture, QStringLiteral("late.example"));
        }
        pause(100);

        // 再开一局：状态清空了，同一个编号重新去取；迟到的图没进缓存。
        const GameBridge::LaunchEnvironment againEnv = bridge->beginLaunch();
        const QString againKey = GameBridge::sessionKey(906);
        ask->gameStarted(906, 900006, QStringLiteral("1.20.1-HudA"));
        bridge->bindSession(againKey);
        bringUp(906, game);
        check(waitUntil([&] { return overlay->isShown(); }), "游戏内图片：再开一局小方出来了");
        Mod againMod;
        check(againMod.join(againEnv, keyNames("`", ";", "'")) &&
                  waitUntil([&] { return bridge->isConnected(againKey); }),
              "游戏内图片：再开一局的模组连上了");
        const int againStarts = model->starts;
        againMod.ask(QStringLiteral("再问一次"));
        check(waitUntil([&] { return model->starts == againStarts + 1; }), "游戏内图片：新一局的问题发出去了");
        model->say(QStringLiteral("答案。\n\n### 一步\n做这个。\n[[image:200001]]\n"));
        model->finish();
        check(waitUntil([&] {
                  return view().card && view().title == QStringLiteral("一步") && view().mood == Mood::Idle;
              }) &&
                  waitUntil([&] { return askedCount(QStringLiteral("200001")) == 2; }),
              "游戏内图片：游戏退出时清空状态，同一个编号在新的一局重新去取",
              pictureAsked.join(QLatin1Char(',')));
        check(view().picture.isNull(),
              "游戏内图片：退出时迟到的图被丢掉，没进缓存（新的一局取回来之前是空的）");

        front = {};
        againMod.socket.disconnectFromHost();
        ask->gameEnded(906);
        bridge->endSession(againKey);
        ask->setPictureLoader({});
        waitUntil([&] { return hud->isVisible(); });
    }
}
