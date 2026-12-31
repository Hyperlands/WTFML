#include "HudScale.hpp"

#include "util/GameHudPercent.hpp"

#include <QGuiApplication>
#include <QScreen>
#include <QWheelEvent>
#include <QWidget>

#include <algorithm>

#ifdef Q_OS_WIN
#include <qt_windows.h>
#endif

namespace HudScale {
namespace {

QList<Screen> testScreens;
int percentNow = GameHudPercent::kDefault;

/// 我们的窗口不拿焦点，前台是游戏：Qt 记的修饰键停在上一次拿到焦点的时候，要问系统现在按没按着。
bool ctrlHeld(const QWheelEvent *event) {
#ifdef Q_OS_WIN
    if (QGuiApplication::platformName() == QLatin1String("windows")) return (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
#endif
    return event->modifiers().testFlag(Qt::ControlModifier);
}

}  // namespace

qreal forScreen(const QSize &screen) {
    const qreal longSide = std::max(screen.width(), screen.height()), shortSide = std::min(screen.width(), screen.height());
    return std::max(std::min(longSide / 2560, shortSide / 1440), 0.85);
}

Screen screenOf(const QRect &box) {
    QList<Screen> screens = testScreens;
    if (screens.isEmpty()) {
        for (const QScreen *screen : QGuiApplication::screens()) screens.append({screen->geometry(), screen->availableGeometry()});
    }
    if (screens.isEmpty()) return {box, box};
    const auto distance = [&box](const Screen &screen) {
        const QRect shared = screen.geometry & box;
        if (!shared.isEmpty()) return -qreal(shared.width()) * shared.height();
        const QPoint at = box.center(), nearest(std::clamp(at.x(), screen.geometry.left(), screen.geometry.right()),
                                                std::clamp(at.y(), screen.geometry.top(), screen.geometry.bottom()));
        return qreal((at - nearest).manhattanLength());
    };
    return *std::min_element(screens.cbegin(), screens.cend(),
                             [&distance](const Screen &a, const Screen &b) { return distance(a) < distance(b); });
}

QRect roomFor(const QRect &box, const QRect &game) {
    const Screen screen = screenOf(box);
    return game.contains(screen.geometry) ? screen.geometry : screen.available;
}

QRect keepInside(const QRect &box, const QRect &room) {
    return QRect(QPoint(std::max(room.left(), std::min(box.left(), room.right() + 1 - box.width())),
                        std::max(room.top(), std::min(box.top(), room.bottom() + 1 - box.height()))),
                 box.size());
}

void setScreensForTest(const QList<Screen> &screens) {
    testScreens = screens;
    emit watch()->screensChanged();
}

int gamePercent() { return percentNow; }

void setGamePercent(int percent) {
    percent = GameHudPercent::normalize(percent);
    if (percent == percentNow) return;
    percentNow = percent;
    emit watch()->gamePercentChanged(percent);
}

bool zoomGame(QWheelEvent *event) {
    if (!ctrlHeld(event)) return false;
    static int rest = 0;  // 触控板和高精度滚轮一次给不满一格
    rest += event->angleDelta().y();
    const int steps = rest / 120;
    rest -= steps * 120;
    setGamePercent(percentNow + steps * GameHudPercent::kStep);
    event->accept();
    return true;
}

bool mouseVisible() {
#ifdef Q_OS_WIN
    if (QGuiApplication::platformName() == QLatin1String("windows")) {
        CURSORINFO info{};
        info.cbSize = sizeof info;
        // 游戏收鼠标有两种做法：藏起来，或者把指针设成空的。
        return !GetCursorInfo(&info) || ((info.flags & CURSOR_SHOWING) != 0 && info.hCursor != nullptr);
    }
#endif
    return true;
}

Watch *watch() {
    static Watch *const instance = [] {
        auto *made = new Watch;
        const auto follow = [made](QScreen *screen) {
            QObject::connect(screen, &QScreen::geometryChanged, made, &Watch::screensChanged);
            QObject::connect(screen, &QScreen::availableGeometryChanged, made, &Watch::screensChanged);
        };
        for (QScreen *screen : QGuiApplication::screens()) follow(screen);
        QObject::connect(qGuiApp, &QGuiApplication::screenAdded, made, [made, follow](QScreen *screen) {
            follow(screen);
            emit made->screensChanged();
        });
        QObject::connect(qGuiApp, &QGuiApplication::screenRemoved, made, &Watch::screensChanged);
        return made;
    }();
    return instance;
}

QFont font(QFont font, Theme::TextRole role, qreal scale) {
    font.setPixelSize(std::max(kMinTextPx, px(Theme::textSize(role), scale)));
    return font;
}

void setBodyFont(std::initializer_list<QWidget *> widgets, qreal scale) {
    for (QWidget *widget : widgets) widget->setFont(font(widget->font(), Theme::TextRole::Body, scale));
}

QString buttons(qreal scale) {
    if (scale == 1.0) return {};
    const int pad = px(6, scale), chrome = 2 * pad + 2;
    return QStringLiteral("QPushButton { min-height: %1px; padding: %2px; border-radius: %3px; }"
                          "QPushButton[wtfmlButtonKind=\"primary\"] { min-height: %4px; min-width: %5px;"
                          " padding-left: %6px; padding-right: %6px; border-radius: %3px; }"
                          "QPushButton[wtfmlRoomy=\"true\"] { padding-left: %7px; padding-right: %7px; }"
                          "QPushButton[wtfmlButtonSize=\"icon\"] { min-height: 0px; }")
        .arg(px(Theme::actionHeight(), scale) - chrome)
        .arg(pad)
        .arg(px(Theme::buttonRadius(), scale))
        .arg(px(Theme::primaryActionHeight(), scale) - chrome)
        .arg(px(Theme::primaryButtonMinWidth(), scale) - 2 * px(Theme::primaryButtonPadX(), scale) - 2)
        .arg(px(Theme::primaryButtonPadX(), scale))
        .arg(px(16, scale));
}

}  // namespace HudScale
