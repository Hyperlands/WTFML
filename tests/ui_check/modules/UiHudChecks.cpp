// HUD 小窗（#432）：只测 HudWindow 本身，不立主窗口（接线在 MwHudChecks）。
// 覆盖方案 §8 UiHudChecks 第 1、2、3、4、6 条（按 §12.2 的新结构：窗口只是一条输入条、实例列表是下拉弹层、
// 登录卡和失败原因在下方浮层），以及 §12 P2 改的最小化按钮（只发信号）与关窗；
// 第 5 条（对话态，#447 A3）见块 5，第 7 条（表面登记）由 wtfml.surface-registry 和 sweep 验。
#include "Support.hpp"
#include "AgentApprovalCard.hpp"
#include "Animations.hpp"
#include "ElidedLabel.hpp"
#include "InkProbe.hpp"
#include "HudConversation.hpp"
#include "HudScale.hpp"
#include "HudWindow.hpp"
#include "MicrosoftLoginPrompt.hpp"
#include "OverlayHost.hpp"
#include "TaskProgressBar.hpp"
#include "Theme.hpp"

#include <QAbstractButton>
#include <QCloseEvent>
#include <QDesktopServices>
#include <QDir>
#include <QElapsedTimer>
#include <QEnterEvent>
#include <QImage>
#include <QJsonObject>
#include <QMouseEvent>
#include <QScreen>
#include <QEventLoop>
#include <QFontDatabase>
#include <QFormLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QMouseEvent>
#include <QPushButton>
#include <QScreen>
#include <QScrollArea>
#include <QScrollBar>
#include <QTimer>
#include <QVariantAnimation>
#include <QWheelEvent>
#include <functional>

namespace {
QList<HudWindow::Instance> sampleInstances(int count) {
    QList<HudWindow::Instance> rows;
    for (int i = 0; i < count; ++i) {
        rows.append(HudWindow::Instance{QStringLiteral("inst-%1").arg(i), QStringLiteral("实例 %1").arg(i),
                     QStringLiteral("Fabric 1.21.%1").arg(i), QIcon()});
    }
    return rows;
}

void pump() {
    for (int i = 0; i < 4; ++i) QApplication::processEvents();
}

void key(QWidget *target, int code, Qt::KeyboardModifiers mods = Qt::NoModifier) {
    QKeyEvent press(QEvent::KeyPress, code, mods, code == Qt::Key_Space ? QStringLiteral(" ") : QString());
    QApplication::sendEvent(target, &press);
    QKeyEvent release(QEvent::KeyRelease, code, mods);
    QApplication::sendEvent(target, &release);
}

void leftClick(QWidget *target) {
    const QPoint at = target->rect().center();
    const QPoint global = target->mapToGlobal(at);
    QMouseEvent press(QEvent::MouseButtonPress, at, global, Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(target, &press);
    QMouseEvent release(QEvent::MouseButtonRelease, at, global, Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
    QApplication::sendEvent(target, &release);
}

QAbstractButton *rowFor(HudWindow &hud, const QString &id) {
    for (QAbstractButton *b : hud.findChildren<QAbstractButton *>(QStringLiteral("hudInstanceRow")))
        if (b->property("hudInstanceId").toString() == id && b->parentWidget() != nullptr) return b;
    return nullptr;
}

QRect available() { return QGuiApplication::primaryScreen()->availableGeometry(); }

/// B3 的默认位置：屏幕约三分之一高处。上方放得下列表、下方放得下登录卡。
void placeDefault(HudWindow &hud) {
    const QRect a = available();
    hud.setAnchor(QPoint(a.center().x(), a.top() + a.height() / 3 + HudWindow::kHeight));
}

/// 让事件循环转 @p ms 毫秒（等定时器用）。
void waitMs(int ms) {
    QEventLoop loop;
    QTimer::singleShot(ms, &loop, &QEventLoop::quit);
    loop.exec();
}

/// 事件过滤器：把过滤到的每个事件交给 @p on，不拦截。
class EventTap final : public QObject {
public:
    std::function<void(QEvent *)> on;

protected:
    bool eventFilter(QObject *, QEvent *event) override {
        if (on) on(event);
        return false;
    }
};

QString rectText(const QRect &r) {
    return QStringLiteral("%1,%2 %3x%4").arg(r.x()).arg(r.y()).arg(r.width()).arg(r.height());
}
}  // namespace

int UiHudChecks(QApplication &app) {
    // 离屏平台的屏幕只有 800×800：按 2560×1440 算大小，下面写死的尺寸才对得上。
    const HudScale::Screen desk{QRect(0, 0, 2560, 1440), available()};
    HudScale::setScreensForTest({desk});
    // ---- 大小跟着屏幕走 ----
    {
        const std::pair<QSize, qreal> cases[] = {{{1920, 1080}, 0.85}, {{2560, 1440}, 1.0}, {{3840, 2160}, 1.5},
                                                 {{1440, 2560}, 1.0},  {{960, 1536}, 0.85}, {{1280, 720}, 0.85},
                                                 {{3440, 1440}, 1.0}};
        for (const auto &[size, scale] : cases)
            check(HudScale::forScreen(size) == scale, "HUD 大小：屏幕系数",
                  QStringLiteral("%1x%2 → %3").arg(size.width()).arg(size.height()).arg(HudScale::forScreen(size)));

        const auto fill = [](HudWindow &hud) {
            hud.setInstances(sampleInstances(4), QStringLiteral("inst-0"));
            hud.setAgentConfigured(true);
            AgentView::Message m;
            m.id = QStringLiteral("a");
            m.content = QStringLiteral("### 标题\n正文一行。");
            m.status = AgentView::MessageStatus::Complete;
            hud.showAgentMessage(m);
            hud.showApproval({{QStringLiteral("approvalId"), QStringLiteral("x")},
                              {QStringLiteral("displayName"), QStringLiteral("写文件")},
                              {QStringLiteral("target"), QStringLiteral("某处")},
                              {QStringLiteral("summary"), QStringLiteral("一句说明")},
                              {QStringLiteral("preview"), QStringLiteral("内容")}});
        };
        const auto look = [](HudWindow &hud) {
            pump();
            hud.instancePopup()->ensurePolished();
            return std::pair{hud.grab().toImage(), hud.belowPanel()->grab().toImage()};
        };
        HudWindow fresh, moved;
        for (HudWindow *hud : {&fresh, &moved}) {
            fill(*hud);
            hud->setAnchor({400, 300});
            hud->show();
        }
        const auto plain = look(fresh);
        {
            HudWindow hud;
            hud.setAnchor({400, 300});
            hud.show();
            AgentView::Message m;
            m.id = QStringLiteral("u");
            m.user = true;
            m.content = QStringLiteral("一句话");
            hud.showAgentMessage(m);
            fill(hud);
            waitMs(200);
            const QLabel *line = hud.belowPanel()->findChild<QLabel *>(QStringLiteral("hudUserLine"));
            check(line->height() == line->heightForWidth(line->width()), "确认卡的预览框定下高度后，上面那句话不被撑高",
                  QStringLiteral("%1 / %2").arg(line->height()).arg(line->heightForWidth(line->width())));
        }
        // 右边接一块 4K：拖过去松手才变大，拖回来变回去，和没动过的一样。
        HudScale::setScreensForTest({desk, {QRect(2560, 0, 3840, 2160), QRect(2560, 0, 3840, 2100)}});
        const auto dragTo = [&moved](const QPoint &by, bool drop) {
            const QPointF grip(4, moved.height() / 2.0), from = moved.mapToGlobal(grip), to = from + by;
            QMouseEvent press(QEvent::MouseButtonPress, grip, from, Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
            QApplication::sendEvent(&moved, &press);
            QMouseEvent move(QEvent::MouseMove, grip + by, to, Qt::NoButton, Qt::LeftButton, Qt::NoModifier);
            QApplication::sendEvent(&moved, &move);
            if (!drop) return;
            QMouseEvent release(QEvent::MouseButtonRelease, grip, to, Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
            QApplication::sendEvent(&moved, &release);
        };
        dragTo({3600, 600}, false);
        check(moved.width() == HudWindow::kWidth, "HUD 大小：拖着的时候不变", QString::number(moved.width()));
        dragTo({}, true);
        dragTo({1, 0}, true);
        check(moved.size() == QSize(810, 78), "HUD 大小：拖到 4K 屏松手，换成那块屏幕的大小", rectText(moved.geometry()));
        QStringList small;
        for (const QWidget *w : moved.belowPanel()->findChildren<QWidget *>()) {
            const bool text = qobject_cast<const QLabel *>(w) || qobject_cast<const QPushButton *>(w) || qobject_cast<const QPlainTextEdit *>(w);
            if (text && !w->isHidden() && w->isVisibleTo(moved.belowPanel()) && w->font().pixelSize() < 20)
                small << QStringLiteral("%1 %2").arg(w->objectName()).arg(w->font().pixelSize());
        }
        check(small.isEmpty(), "HUD 大小：浮层里的字、按钮、预览一起变，没有漏的", small.join(QLatin1String("；")));
        check(HudWindow::capsuleAt({4000, 900}).size() == QSize(810, 78), "HUD 大小：还没摆出来就算得出多大");
        moved.setAnchor({400, 300});
        const auto back = look(moved);
        check(back.first == plain.first && back.second == plain.second, "HUD 大小：回到 2K 屏，和没动过的逐像素一样");
        HudScale::setScreensForTest({desk});
        moved.setAnchor({400, 300});
        HudScale::setScreensForTest({{QRect(0, 0, 1920, 1080), available()}});
        check(moved.size() == QSize(459, 44) && moved.anchor().y() == 300, "HUD 大小：改分辨率当场跟着变", rectText(moved.geometry()));
        HudScale::setScreensForTest({desk});
    }

    // ---- 外框：窗口就是一条输入条，宽高恒定、置顶、不占任务栏按钮（§12.1 托盘） ----
    {
        HudWindow hud;
        hud.setInstances(sampleInstances(3), QStringLiteral("inst-0"));
        hud.setAnchor(QPoint(800, 900));
        hud.show();
        pump();
        check(hud.width() == HudWindow::kWidth && hud.minimumWidth() == HudWindow::kWidth &&
                  hud.maximumWidth() == HudWindow::kWidth,
              "HUD 宽恒为胶囊宽", QString::number(hud.width()));
        // 外形是第一版那条胶囊：无边框透明底（分层窗口挂不上 DWM 背板），不铺风景。
        check(hud.windowFlags().testFlag(Qt::FramelessWindowHint) && hud.testAttribute(Qt::WA_TranslucentBackground),
              "HUD 无边框、透明底（不挂 DWM 背板）");
        {
            const QImage img = hud.grab().toImage();
            const int w = img.width() - 1, h = img.height() - 1;
            const bool cornersClear = qAlpha(img.pixel(0, 0)) == 0 && qAlpha(img.pixel(w, 0)) == 0 &&
                                      qAlpha(img.pixel(0, h)) == 0 && qAlpha(img.pixel(w, h)) == 0;
            check(cornersClear, "胶囊外的四角全透明（没有风景、没有底）",
                  QStringLiteral("%1 %2 %3 %4").arg(qAlpha(img.pixel(0, 0))).arg(qAlpha(img.pixel(w, 0)))
                      .arg(qAlpha(img.pixel(0, h))).arg(qAlpha(img.pixel(w, h))));
            // 半透明玻璃面：透得出桌面，但压暗过、透明度不低于 .84（浅色桌面上不发白）。
            const int top = qAlpha(img.pixel(img.width() / 2, 4)), bottom = qAlpha(img.pixel(img.width() / 2, h - 4));
            check(top >= 210 && top < 255 && bottom >= 210 && bottom < 255, "胶囊面半透明（α ≥ .84，不垫实底）",
                  QStringLiteral("%1 %2").arg(top).arg(bottom));
        }
        check(hud.height() == HudWindow::kHeight && hud.minimumHeight() == hud.maximumHeight(),
              "HUD 高恒为一条输入条", QString::number(hud.height()));
        check(hud.windowTitle() == QStringLiteral("WTFML"), "窗口标题是 WTFML", hud.windowTitle());
        check(!(hud.windowFlags() & Qt::WindowMaximizeButtonHint), "HUD 没有最大化框（双击不放大）");
        check((hud.windowFlags() & Qt::WindowType_Mask) == Qt::Tool, "HUD 是工具窗：不占任务栏按钮（最小化收进托盘，§12.1）");
        check(hud.isPinned() && hud.windowFlags().testFlag(Qt::WindowStaysOnTopHint), "HUD 默认置顶（§12.1）");
        hud.setPinned(false);
        pump();
        check(!hud.isPinned() && !hud.windowFlags().testFlag(Qt::WindowStaysOnTopHint) && hud.isVisible(),
              "取消置顶：标志去掉，窗口不因换标志藏起来");
        hud.setPinned(true);
        pump();
        check(hud.isPinned() && hud.windowFlags().testFlag(Qt::WindowStaysOnTopHint) && hud.isVisible(), "恢复置顶");
        check(hud.anchor() == QPoint(800, 900), "锚点 = 输入条底边中点，摆在哪就在哪",
              QStringLiteral("%1,%2").arg(hud.anchor().x()).arg(hud.anchor().y()));
        check(hud.findChild<QWidget *>(QStringLiteral("hudQuit")) == nullptr, "输入条上没有 ✕（§12 P2 改）");
        auto *chip = hud.findChild<QAbstractButton *>(QStringLiteral("hudInstanceChip"));
        check(chip != nullptr && chip->isVisible() && chip->text().isEmpty(), "条上只有当前实例的图标，不写名字");
        check(chip != nullptr && chip->toolTip() == QStringLiteral("实例 0"), "实例图标悬停提示实例名",
              chip != nullptr ? chip->toolTip() : QString());
        auto *brand = hud.findChild<QAbstractButton *>(QStringLiteral("hudBrand"));
        check(brand != nullptr && brand->toolTip() == HudWindow::tr("打开完整界面") &&
                  brand->accessibleName() == HudWindow::tr("打开完整界面"),
              "品牌标悬停提示 / 无障碍名「打开完整界面」", brand != nullptr ? brand->toolTip() : QString());
        check(hud.belowPanel() != nullptr && !hud.belowPanel()->isVisible(), "没有内容时下方浮层不出现");
        // 条内顺序（用户 11-30 看 d9cf2cdd 样张后定）：W 标、当前实例图标、▷、输入框、最小化；Tab 序同此。
        auto *play = hud.findChild<QAbstractButton *>(QStringLiteral("hudPlay"));
        auto *input = hud.findChild<QWidget *>(QStringLiteral("hudInput"));
        auto *minimize = hud.findChild<QWidget *>(QStringLiteral("hudMinimize"));
        if (brand != nullptr && chip != nullptr && play != nullptr && input != nullptr && minimize != nullptr) {
            check(brand->x() < chip->x() && chip->x() < play->x() && play->x() < input->x() && input->x() < minimize->x(),
                  "条内从左到右：W 标、实例图标、▷、输入框、最小化",
                  QStringLiteral("%1 %2 %3 %4 %5").arg(brand->x()).arg(chip->x()).arg(play->x()).arg(input->x()).arg(minimize->x()));
            QStringList chain;
            QWidget *w = brand;
            for (int i = 0; i < 12 && w != nullptr; ++i) {
                if (w->focusPolicy() & Qt::TabFocus) chain.append(w->objectName());
                w = w->nextInFocusChain();
                if (w == brand) break;
            }
            const QStringList head = chain.mid(0, 5);
            check(head == QStringList{QStringLiteral("hudBrand"), QStringLiteral("hudInstanceChip"), QStringLiteral("hudPlay"),
                                      QStringLiteral("hudInput"), QStringLiteral("hudMinimize")},
                  "Tab 序：W 标 → 实例图标 → ▷ → 输入框 → 最小化", chain.join(QLatin1Char(' ')));
        } else {
            check(false, "条上五个控件都找得到");
        }
    }

    // ---- 1. 实例列表：另开的下拉弹层，默认在输入条上方；≤6 行可滚；选中、Esc、↑↓ 回车、Alt+↓ ----
    {
        HudWindow hud;
        hud.setInstances(sampleInstances(8), QStringLiteral("inst-0"));
        placeDefault(hud);
        hud.show();
        pump();
        QStringList selected;
        QObject::connect(&hud, &HudWindow::instanceSelected, [&](const QString &id) { selected.append(id); });
        auto *chip = hud.findChild<QAbstractButton *>(QStringLiteral("hudInstanceChip"));
        auto *list = hud.findChild<QScrollArea *>(QStringLiteral("hudInstanceList"));
        QWidget *popup = hud.instancePopup();
        check(popup != nullptr && !popup->isVisible(), "收起态不显示列表弹层");
        const QRect barBefore = hud.geometry();

        if (chip != nullptr) chip->click();
        pump();
        check(hud.isListExpanded() && popup != nullptr && popup->isVisible(), "点实例图标 → 打开列表弹层");
        check(popup != nullptr && popup->isWindow() && popup->windowType() == Qt::Popup, "列表是单独的 Qt::Popup 弹层");
        check(hud.geometry() == barBefore, "打开列表时 HUD 窗口大小、位置都不变",
              rectText(barBefore) + QStringLiteral(" → ") + rectText(hud.geometry()));
        if (popup != nullptr) {
            const QRect g = popup->geometry();
            check(g.bottom() < hud.geometry().top(), "列表弹层在输入条上方、不盖住它",
                  rectText(g) + QStringLiteral(" / bar ") + rectText(hud.geometry()));
        }
        check(list != nullptr && list->height() == 6 * 40, "列表最多显示 6 行",
              list != nullptr ? QString::number(list->height()) : QString());
        check(list != nullptr && list->verticalScrollBar()->maximum() > 0, "多于 6 行能滚");
        QAbstractButton *first = rowFor(hud, QStringLiteral("inst-0"));
        QAbstractButton *second = rowFor(hud, QStringLiteral("inst-1"));
        check(first != nullptr && second != nullptr && first->mapToGlobal(QPoint()).y() > second->mapToGlobal(QPoint()).y(),
              "列表在上方时第 0 行（当前实例）在最下面、贴着输入条");

        // 再点一次实例图标（弹层开着时这一下先落到弹层上）= 收起，而且不被重放成又打开。
        if (popup != nullptr && chip != nullptr) {
            const QPoint global = chip->mapToGlobal(chip->rect().center());
            QMouseEvent press(QEvent::MouseButtonPress, popup->mapFromGlobal(global), global, Qt::LeftButton,
                              Qt::LeftButton, Qt::NoModifier);
            QApplication::sendEvent(popup, &press);
            pump();
            check(!hud.isListExpanded(), "弹层开着时再点实例图标 → 收起");
        }

        hud.expandList();
        pump();
        if (QAbstractButton *pickMe = rowFor(hud, QStringLiteral("inst-3"))) pickMe->click();
        pump();
        check(selected == QStringList{QStringLiteral("inst-3")}, "单击一行发 instanceSelected(id)", selected.join(','));
        check(!hud.isListExpanded(), "选中后弹层关上");
        check(hud.currentInstanceId() == QStringLiteral("inst-3") && chip != nullptr &&
                  chip->toolTip() == QStringLiteral("实例 3"),
              "实例图标换成刚选的实例");

        // Esc 关
        hud.expandList();
        pump();
        if (popup != nullptr) key(popup, Qt::Key_Escape);
        pump();
        check(!hud.isListExpanded(), "Esc 关列表");
        check(selected.size() == 1, "Esc 不算选中");

        // 键盘：Alt+↓ 打开；上方的列表里 ↑ 往远离输入条走、↓ 回来；回车选中并关上
        key(&hud, Qt::Key_Down, Qt::AltModifier);
        pump();
        check(hud.isListExpanded(), "Alt+↓ 打开列表");
        if (popup != nullptr) {
            key(popup, Qt::Key_Up);
            key(popup, Qt::Key_Up);
            key(popup, Qt::Key_Down);
            key(popup, Qt::Key_Return);
        }
        pump();
        // 当前是 inst-3，高亮从它起：↑↑↓ = inst-4。
        check(selected.size() == 2 && selected.last() == QStringLiteral("inst-4"), "↑↓ 移动、回车选中",
              selected.join(','));
        check(!hud.isListExpanded(), "回车选中后关上");

        hud.expandList();
        pump();
        hud.hide();
        pump();
        check(!hud.isListExpanded(), "HUD 藏起来时列表一起关");
    }

    // ---- 1b. 上方放不下：HUD 摆到屏幕上缘，列表翻到下方 ----
    {
        HudWindow hud;
        hud.setInstances(sampleInstances(8), QStringLiteral("inst-0"));
        const QRect a = available();
        hud.setAnchor(QPoint(a.center().x(), a.top() + HudWindow::kHeight));
        hud.show();
        pump();
        QStringList selected;
        QObject::connect(&hud, &HudWindow::instanceSelected, [&](const QString &id) { selected.append(id); });
        hud.expandList();
        pump();
        QWidget *popup = hud.instancePopup();
        if (popup != nullptr) {
            check(popup->isVisible() && popup->geometry().top() > hud.geometry().bottom(),
                  "上方放不下时列表翻到输入条下方", rectText(popup->geometry()) + QStringLiteral(" / bar ") +
                                                       rectText(hud.geometry()));
        }
        QAbstractButton *first = rowFor(hud, QStringLiteral("inst-0"));
        QAbstractButton *second = rowFor(hud, QStringLiteral("inst-1"));
        check(first != nullptr && second != nullptr && first->mapToGlobal(QPoint()).y() < second->mapToGlobal(QPoint()).y(),
              "列表在下方时第 0 行在最上面、贴着输入条");
        check(hud.height() == HudWindow::kHeight, "翻到下方时 HUD 高度也不变");
        if (popup != nullptr) {
            key(popup, Qt::Key_Down);
            key(popup, Qt::Key_Return);
        }
        pump();
        check(selected == QStringList{QStringLiteral("inst-1")}, "下方的列表里 ↓ 往远离输入条走", selected.join(','));
    }

    // ---- 2. 空列表：弹层里「暂无实例」「下载游戏」，▷ 置灰 ----
    {
        HudWindow hud;
        hud.setInstances({}, QString());
        placeDefault(hud);
        hud.show();
        pump();
        int downloads = 0;
        QObject::connect(&hud, &HudWindow::downloadRequested, [&]() { ++downloads; });
        auto *play = hud.findChild<QAbstractButton *>(QStringLiteral("hudPlay"));
        auto *chip = hud.findChild<QAbstractButton *>(QStringLiteral("hudInstanceChip"));
        check(chip != nullptr && chip->toolTip() == QCoreApplication::translate("MainWindowUI", "暂无实例"),
              "没有实例时图标悬停提示「暂无实例」", chip != nullptr ? chip->toolTip() : QString());
        check(play != nullptr && !play->isEnabled(), "空列表 ▷ 置灰");
        check(play != nullptr && play->toolTip() == QCoreApplication::translate("MainWindowUI", "暂无实例"),
              "置灰的 ▷ 悬停提示「暂无实例」", play != nullptr ? play->toolTip() : QString());
        hud.expandList();
        pump();
        auto *empty = hud.findChild<QWidget *>(QStringLiteral("hudEmpty"));
        auto *text = hud.findChild<QLabel *>(QStringLiteral("hudEmptyText"));
        auto *download = hud.findChild<QPushButton *>(QStringLiteral("hudDownload"));
        check(hud.isListExpanded(), "空列表也能打开弹层");
        check(empty != nullptr && empty->isVisible() && empty->window() == hud.instancePopup(), "空态那一行在弹层里");
        check(text != nullptr && text->text() == QCoreApplication::translate("MainWindowUI", "暂无实例"),
              "空态文字「暂无实例」（与主页同一句）", text != nullptr ? text->text() : QString());
        check(download != nullptr && download->text() == QCoreApplication::translate("MainWindowUI", "下载游戏"),
              "空态文字按钮「下载游戏」（与主页同一句）");
        if (download != nullptr) download->click();
        pump();
        check(downloads == 1 && !hud.isListExpanded(), "点「下载游戏」发 downloadRequested 并关上弹层");
    }

    // ---- ▷：启动当前实例；启动中换环形进度、不再发；失败原因在下方浮层 ----
    {
        HudWindow hud;
        hud.setInstances(sampleInstances(2), QStringLiteral("inst-1"));
        placeDefault(hud);
        hud.show();
        pump();
        QStringList launches;
        int expands = 0;
        int brandExpands = 0;
        QObject::connect(&hud, &HudWindow::launchRequested, [&](const QString &id) { launches.append(id); });
        QObject::connect(&hud, &HudWindow::expandRequested, [&]() { ++expands; });
        QObject::connect(&hud, &HudWindow::brandExpandRequested, [&]() { ++brandExpands; });
        auto *play = hud.findChild<QAbstractButton *>(QStringLiteral("hudPlay"));
        if (play != nullptr) play->click();
        check(launches == QStringList{QStringLiteral("inst-1")}, "▷ 发 launchRequested(当前 id)", launches.join(','));
        hud.setStarting(true);
        check(play != nullptr && play->toolTip() == HudWindow::tr("正在启动"), "启动中 ▷ 悬停提示「正在启动」");
        if (play != nullptr) play->click();
        check(launches.size() == 1, "启动中再点 ▷ 不再发");
        hud.setStarting(false);

        hud.showLaunchFailure(QStringLiteral("找不到 Java"));
        pump();
        QWidget *panel = hud.belowPanel();
        auto *failRow = hud.findChild<QWidget *>(QStringLiteral("hudFailRow"));
        auto *failText = hud.findChild<QLabel *>(QStringLiteral("hudFailText"));
        auto *failExpand = hud.findChild<QPushButton *>(QStringLiteral("hudFailExpand"));
        check(panel != nullptr && panel->isVisible() && panel->isWindow() && panel->windowType() != Qt::Popup,
              "启动失败：下方浮层出现（单独的窗，不是点外面就关的 Popup）");
        check(failRow != nullptr && failRow->isVisible() && failRow->window() == panel, "失败原因在下方浮层里");
        check(failText != nullptr && failText->text() == QStringLiteral("找不到 Java"), "失败行写原因",
              failText != nullptr ? failText->text() : QString());
        check(failExpand != nullptr && failExpand->text() == HudWindow::tr("打开完整界面"), "失败行带「打开完整界面」");
        check(hud.height() == HudWindow::kHeight, "出失败原因时 HUD 高度不变", QString::number(hud.height()));
        if (panel != nullptr) {
            check(panel->geometry().top() > hud.geometry().bottom(), "下方浮层在输入条下方、隔一道缝、不重叠",
                  rectText(panel->geometry()) + QStringLiteral(" / bar ") + rectText(hud.geometry()));
            const QPoint offset = panel->pos() - hud.pos();
            hud.move(hud.pos() + QPoint(-30, 40));
            pump();
            check(panel->pos() - hud.pos() == offset, "拖动输入条时下方浮层跟着走",
                  QStringLiteral("%1,%2").arg((panel->pos() - hud.pos()).x()).arg((panel->pos() - hud.pos()).y()));
        }
        if (failExpand != nullptr) failExpand->click();
        check(expands == 1, "失败行「打开完整界面」发 expandRequested");
        QEventLoop wait;
        QTimer::singleShot(HudWindow::failureVisibleMs() + 200, &wait, &QEventLoop::quit);
        wait.exec();
        pump();
        check(failRow != nullptr && !failRow->isVisible() && panel != nullptr && !panel->isVisible(),
              "6 秒后失败原因淡出、下方浮层收走");

        auto *brand = hud.findChild<QAbstractButton *>(QStringLiteral("hudBrand"));
        if (brand != nullptr) brand->click();
        check(expands == 1 && brandExpands == 1, "单击品牌标发 brandExpandRequested，不走失败行的 expandRequested");
    }

    // ---- 3. 未配置：输入框按本地实例搜索，↑↓ 移动，回车或点击只选中不启动，点 ▷ 才启动；已配置仍走 submitted ----
    {
        HudWindow hud;
        hud.setInstances(
            {{QStringLiteral("fabric-1211"), QStringLiteral("1.21.1-Fabric"),
              QStringLiteral("Fabric 1.21.1"), QIcon(), QStringLiteral("樱花 生存")},
             {QStringLiteral("forge-1201"), QStringLiteral("1.20.1-Forge"),
              QStringLiteral("Forge 1.20.1"), QIcon(), QStringLiteral("机械动力")},
             {QStringLiteral("optifine-1211"), QStringLiteral("1.21.1-OptiFine"),
              QStringLiteral("OptiFine 1.21.1"), QIcon(), QStringLiteral("光影 测试")},
             {QStringLiteral("vanilla-1122"), QStringLiteral("1.12.2"),
              QStringLiteral("原版 1.12.2"), QIcon(), QString()}},
            QStringLiteral("fabric-1211"));
        hud.setAgentConfigured(false);
        placeDefault(hud);
        hud.show();
        pump();
        QStringList launched;
        QStringList selected;
        QStringList prompts;
        QObject::connect(&hud, &HudWindow::launchRequested, [&](const QString &id) { launched.append(id); });
        QObject::connect(&hud, &HudWindow::instanceSelected, [&](const QString &id) { selected.append(id); });
        QObject::connect(&hud, &HudWindow::submitted, [&](const QString &text) { prompts.append(text); });
        auto *input = hud.findChild<QLineEdit *>(QStringLiteral("hudInput"));
        auto *hint = hud.findChild<QLabel *>(QStringLiteral("hudEnterHint"));
        auto *play = hud.findChild<QAbstractButton *>(QStringLiteral("hudPlay"));
        auto *chip = hud.findChild<QAbstractButton *>(QStringLiteral("hudInstanceChip"));
        auto *search = hud.findChild<QWidget *>(QStringLiteral("hudLocalSearch"));
        auto *empty = hud.findChild<QLabel *>(QStringLiteral("hudLocalSearchEmpty"));
        const auto resultRows = [&hud] {
            QStringList ids;
            for (auto *row : hud.findChildren<QAbstractButton *>(QStringLiteral("hudLocalSearchRow")))
                if (row->parentWidget() != nullptr && !row->isHidden())
                    ids.append(row->property("hudInstanceId").toString());
            return ids;
        };
        const auto findResultRow = [&hud](const QString &id) -> QAbstractButton * {
            for (auto *row : hud.findChildren<QAbstractButton *>(QStringLiteral("hudLocalSearchRow")))
                if (row->parentWidget() != nullptr && !row->isHidden() &&
                    row->property("hudInstanceId").toString() == id)
                    return row;
            return nullptr;
        };
        check(input != nullptr && !input->isReadOnly(), "未配置：输入框可写");
        check(input != nullptr && input->placeholderText() == HudWindow::localSearchPlaceholder() &&
                  HudWindow::localSearchPlaceholder() == HudWindow::tr("输入版本名或版本号"),
              "未配置：占位只写「输入版本名或版本号」", input != nullptr ? input->placeholderText() : QString());
        check(input != nullptr && input->cursor().shape() == Qt::IBeamCursor, "未配置：输入光标是 I 形");
        check(hint != nullptr && hint->isHidden(),
              "未配置：输入框右侧不显示提示", hint != nullptr ? hint->text() : QString());
        if (input != nullptr) {
            input->setText(QStringLiteral("1.21.1"));
            pump();
            check(search != nullptr && search->isVisible() && resultRows() ==
                      QStringList({QStringLiteral("fabric-1211"), QStringLiteral("optifine-1211")}),
                  "未配置：版本号命中两份实例", resultRows().join('|'));
            const int twoRowH = hud.belowPanel()->height();
            input->setText(QStringLiteral("1"));
            pump();
            const int fourRowH = hud.belowPanel()->height();
            input->setText(QStringLiteral("1.20"));
            pump();
            const int oneRowH = hud.belowPanel()->height();
            check(oneRowH == 40 + 16 && twoRowH == 2 * 40 + 16 && fourRowH == 4 * 40 + 16,
                  "未配置：命中数增减时浮层高度实时贴合行数（1/2/4 行）",
                  QStringLiteral("1=%1 2=%2 4=%3").arg(oneRowH).arg(twoRowH).arg(fourRowH));
            input->setText(QStringLiteral("1.21.1"));
            pump();
            key(input, Qt::Key_Return);
            pump();
            check(launched.isEmpty() && selected == QStringList{QStringLiteral("fabric-1211")} &&
                      hud.currentInstanceId() == QStringLiteral("fabric-1211"),
                  "未配置：回车只选中高亮项，不发 launchRequested",
                  launched.join('|') + QStringLiteral(" / ") + selected.join('|'));
            check(prompts.isEmpty() && input->text().isEmpty() && search->isHidden() &&
                      !hud.belowPanel()->isVisible(),
                  "未配置：回车选中后不发 submitted、清空输入并收起结果");

            input->setText(QStringLiteral("1.21.1"));
            pump();
            key(input, Qt::Key_Down);
            key(input, Qt::Key_Return);
            pump();
            check(launched.isEmpty() && selected.size() == 2 && selected.last() == QStringLiteral("optifine-1211") &&
                      hud.currentInstanceId() == QStringLiteral("optifine-1211") &&
                      chip != nullptr && chip->toolTip() == QStringLiteral("1.21.1-OptiFine"),
                  "未配置：↓ 换到第二份，回车只切换当前实例、不启动", selected.join('|'));

            // 鼠标点击命中项也只选中不启动
            input->setText(QStringLiteral("forge"));
            pump();
            if (auto *forgeRow = findResultRow(QStringLiteral("forge-1201"))) {
                forgeRow->click();
            }
            pump();
            check(launched.isEmpty() && selected.size() == 3 && selected.last() == QStringLiteral("forge-1201") &&
                      hud.currentInstanceId() == QStringLiteral("forge-1201") &&
                      input->text().isEmpty() && search->isHidden() && !hud.belowPanel()->isVisible(),
                  "未配置：鼠标点击命中项只切换当前实例并收起结果，不启动",
                  launched.join('|') + QStringLiteral(" / ") + selected.join('|'));

            // 点 ▷ 才发 launchRequested（启动刚选中的实例）
            if (play != nullptr) play->click();
            pump();
            check(launched == QStringList{QStringLiteral("forge-1201")},
                  "未配置：点 ▷ 才发 launchRequested(当前实例)", launched.join('|'));

            input->setText(QStringLiteral("1.21.1"));
            pump();
            key(input, Qt::Key_Up);
            key(input, Qt::Key_Up);
            key(input, Qt::Key_Return);
            pump();
            check(launched.size() == 1 && selected.size() == 4 && selected.last() == QStringLiteral("fabric-1211"),
                  "未配置：↑ 在最上面停住，回车选中第一份且不启动", selected.join('|'));
            input->setText(QStringLiteral("樱花"));
            pump();
            check(resultRows() == QStringList{QStringLiteral("fabric-1211")},
                  "未配置：也搜实例的搜索材料（自定义名 / 文件夹）", resultRows().join('|'));
            input->setText(QStringLiteral("没有这个版本"));
            pump();
            key(input, Qt::Key_Return);
            check(empty != nullptr && empty->isVisible() && selected.size() == 4 && launched.size() == 1,
                  "未配置：没有匹配项时回车不选中也不启动", selected.join('|'));
            input->setText(QStringLiteral("forge"));
            pump();
            key(input, Qt::Key_Escape);
            pump();
            check(input->text().isEmpty() && search->isHidden() && !hud.belowPanel()->isVisible(),
                  "未配置：Esc 清空搜索并收起结果");
        }
        check(prompts.isEmpty(), "未配置：从不把本地搜索词发给智能体");

        // ---- 3b. 清空搜索收起不露空面板帧（退格删光 / Esc / 回车选中） ----
        if (input != nullptr && search != nullptr) {
            QWidget *panel = hud.belowPanel();
            int emptyPanelPaints = 0;
            EventTap paintTap;
            paintTap.on = [&](QEvent *event) {
                if (event->type() == QEvent::Paint && panel->isVisible() && search->isHidden()) {
                    ++emptyPanelPaints;
                }
            };
            panel->installEventFilter(&paintTap);

            // 开启临时动效验证收起残影（PopupCloseGhost）抓到的是有内容的行，而不是空壳。
            const bool prevAnim = Anim::enabled();
            Anim::setEnabled(true);
            const auto checkCloseGhostHasRows = [&](const char *label, const std::function<void()> &triggerClose) {
                input->setText(QStringLiteral("1.21.1"));
                pump();
                // 等打开淡入动画落定，避免 windowOpacity <= 0.05 时 PopupCloseGhost::spawn 直接跳过。
                waitMs(220);
                pump();
                const QImage openSnap = panel->grab().toImage();
                // 取顶部内边距中点作为面板玻璃底色参考（避开圆角外透明角）。
                const QColor bgRef = openSnap.pixelColor(openSnap.width() / 2, 4);
                const auto contentPixels = [&](const QImage &img) {
                    int n = 0;
                    for (int y = 10; y < img.height() - 10; ++y) {
                        for (int x = 10; x < img.width() - 10; ++x) {
                            const QColor c = img.pixelColor(x, y);
                            if (qAbs(c.red() - bgRef.red()) + qAbs(c.green() - bgRef.green()) +
                                    qAbs(c.blue() - bgRef.blue()) > 24) {
                                ++n;
                            }
                        }
                    }
                    return n;
                };
                const int openContent = contentPixels(openSnap);
                triggerClose();
                QWidget *ghost = nullptr;
                for (QWidget *top : QApplication::topLevelWidgets()) {
                    if (top->objectName() == QStringLiteral("wtfmlPopupCloseGhost") && top->isVisible()) {
                        ghost = top;
                        break;
                    }
                }
                const int ghostContent = ghost != nullptr ? contentPixels(ghost->grab().toImage()) : 0;
                check(ghost != nullptr && openContent > 200 && ghostContent >= openContent / 2,
                      QStringLiteral("未配置：%1收起残影保留结果内容（不先变空再收）").arg(QString::fromUtf8(label)),
                      QStringLiteral("open=%1 ghost=%2").arg(openContent).arg(ghostContent));
                if (ghost != nullptr) {
                    ghost->hide();
                    ghost->deleteLater();
                }
                pump();
            };

            checkCloseGhostHasRows("退格删光", [&]() {
                while (!input->text().isEmpty()) {
                    key(input, Qt::Key_Backspace);
                }
            });
            checkCloseGhostHasRows("Esc 清空", [&]() { key(input, Qt::Key_Escape); });
            checkCloseGhostHasRows("回车选中", [&]() { key(input, Qt::Key_Return); });

            Anim::setEnabled(prevAnim);
            panel->removeEventFilter(&paintTap);
            check(emptyPanelPaints == 0,
                  "未配置：清空搜索收起过程面板零次空壳 Paint（不闪烁）",
                  QString::number(emptyPanelPaints));
        }

        // ---- 4. 已配置：回车发 submitted(text)，空白不发 ----
        hud.setAgentConfigured(true);
        pump();
        check(input != nullptr && !input->isReadOnly(), "已配置：输入框可写");
        check(input != nullptr && input->placeholderText() == HudWindow::configuredPlaceholder() &&
                  HudWindow::configuredPlaceholder() == HudWindow::tr("描述想玩的版本或整合包…"),
              "已配置：占位「描述想玩的版本或整合包…」");
        check(hint != nullptr && hint->isVisible() && hint->text() == HudWindow::tr("Enter 发送"),
              "已配置：显示「Enter 发送」");
        check(search != nullptr && search->isHidden(), "已配置：收起本地搜索结果");
        if (input != nullptr) {
            input->setText(QStringLiteral("   "));
            key(input, Qt::Key_Return);
            check(prompts.isEmpty(), "已配置：空白文本回车不发");
            input->setText(QStringLiteral("  装一个 1.21.1 的 Fabric  "));
            key(input, Qt::Key_Enter);
            check(prompts == QStringList{QStringLiteral("装一个 1.21.1 的 Fabric")}, "已配置：回车发去掉首尾空白的文字",
                  prompts.join('|'));
            leftClick(input);
        }
        check(launched.size() == 1, "已配置：回车走智能体，不再启动本地实例", launched.join('|'));
    }

    // ---- 6. 登录卡摆进下方浮层：胶囊宽下不被截断，HUD 高度不变 ----
    {
        HudWindow hud;
        hud.setInstances(sampleInstances(2), QStringLiteral("inst-0"));
        placeDefault(hud);
        hud.show();
        pump();
        const QRect barBefore = hud.geometry();
        QObject noBrowser;  // 打开网页那一发拦成失败（处理函数不存在），验证不真开浏览器
        QDesktopServices::setUrlHandler(QStringLiteral("https"), &noBrowser, "wtfmlHudNoBrowser");
        MicrosoftLoginPrompt prompt;
        const bool shown = prompt.show(hud.overlay(), QStringLiteral("ABCD-EFGH"),
                                       QUrl(QStringLiteral("https://www.microsoft.com/link")));
        pump();
        pump();
        check(shown && prompt.isOpen(), "登录卡能摆进 HUD 覆盖层");
        QWidget *panel = hud.belowPanel();
        QWidget *card = hud.overlay()->promptCardWidget();
        check(panel != nullptr && panel->isVisible(), "开登录卡时下方浮层出现");
        if (card != nullptr && panel != nullptr) {
            const QRect inPanel(card->mapTo(panel, QPoint()), card->size());
            // 登录卡想要的宽跟着说明文字走（主窗口里约 712），浮层和胶囊同宽、放不下：照 OverlayHost 一贯做法夹窄、
            // 文字折行变高。所以不比宽，只验整张落在浮层里、高度没被夹（折行后的内容全露出来）。
            check(card->window() == panel, "登录卡在下方浮层里");
            check(card->width() >= OverlayHost::promptWidth(), "登录卡不窄于 480", QString::number(card->width()));
            check(panel->rect().contains(inPanel), "登录卡整张落在浮层里",
                  QStringLiteral("card %1 / panel %2x%3").arg(rectText(inPanel)).arg(panel->width()).arg(panel->height()));
            const int neededHeight = (card->width() > 0 && card->hasHeightForWidth())
                                         ? card->heightForWidth(card->width())
                                         : card->sizeHint().height();
            check(card->height() >= neededHeight, "登录卡高度没被夹",
                  QStringLiteral("card %1 / hint %2").arg(card->height()).arg(neededHeight));
            check(!panel->geometry().intersects(hud.geometry()), "下方浮层不压住输入条",
                  rectText(panel->geometry()) + QStringLiteral(" / bar ") + rectText(hud.geometry()));
        } else {
            check(false, "登录卡能摆进下方浮层（卡片）");
        }
        check(hud.geometry() == barBefore, "开登录卡时 HUD 窗口大小、位置都不变",
              rectText(barBefore) + QStringLiteral(" → ") + rectText(hud.geometry()));
        prompt.close();
        hud.overlay()->closeOverlay();
        pump();
        QApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        pump();
        check(panel != nullptr && !panel->isVisible(), "登录卡收起后下方浮层收走");
        check(hud.geometry() == barBefore, "登录卡收起后 HUD 还是原样");
        QDesktopServices::unsetUrlHandler(QStringLiteral("https"));
    }

    // ---- §12 P2 改：最小化按钮；关窗事件只发信号、窗口不关 ----
    {
        HudWindow hud;
        hud.setInstances(sampleInstances(1), QStringLiteral("inst-0"));
        hud.show();
        pump();
        auto *minimize = hud.findChild<QAbstractButton *>(QStringLiteral("hudMinimize"));
        check(minimize != nullptr, "输入条右端是最小化按钮");
        check(minimize != nullptr && minimize->toolTip() == QCoreApplication::translate("TitleBar", "最小化"),
              "最小化按钮悬停提示「最小化」", minimize != nullptr ? minimize->toolTip() : QString());
        int minimizes = 0;
        QObject::connect(&hud, &HudWindow::minimizeRequested, [&]() { ++minimizes; });
        if (minimize != nullptr) minimize->click();
        pump();
        check(minimizes == 1, "点最小化按钮发 minimizeRequested()", QString::number(minimizes));
        check(!hud.isMinimized() && hud.isVisible(), "点最小化按钮窗口本身不动（去哪由 B3 定）");

        int closes = 0;
        QObject::connect(&hud, &HudWindow::closeRequested, [&]() { ++closes; });
        const bool closed = hud.close();
        pump();
        check(!closed && hud.isVisible(), "关窗（Alt+F4）HUD 自己不关");
        check(closes == 1, "关窗只发 closeRequested", QString::number(closes));
    }

    // ---- §12.1 默认位置、拖完发信号、弹层放不下时整窗临时往里移 ----
    {
        const QRect avail(100, 40, 1200, 900);
        const QPoint def = HudWindow::defaultAnchor(avail);
        check(def.x() == avail.left() + avail.width() / 2 && def.y() - HudWindow::kHeight / 2 == avail.top() + avail.height() / 3,
              "默认锚点：水平居中，胶囊中线在可用区三分之一高处",
              QStringLiteral("%1,%2").arg(def.x()).arg(def.y()));

        HudWindow hud;
        hud.setInstances(sampleInstances(3), QStringLiteral("inst-0"));
        hud.show();
        pump();
        const QRect screen = hud.screen()->availableGeometry();
        // 胶囊一半伸出屏幕左边：开列表时整窗挪进来，弹层和胶囊左对齐；收起后回原处。
        hud.setAnchor(QPoint(screen.left() + 40, screen.top() + screen.height() / 2));
        pump();
        const QPoint home = hud.pos();
        hud.expandList();
        pump();
        check(hud.isListExpanded() && hud.geometry().left() >= screen.left(), "列表开着时胶囊整条挪进屏幕",
              QStringLiteral("%1 vs %2").arg(hud.geometry().left()).arg(screen.left()));
        check(hud.instancePopup() != nullptr && hud.instancePopup()->x() == hud.x(), "挪进来后弹层仍和胶囊左对齐",
              hud.instancePopup() != nullptr ? QStringLiteral("%1 vs %2").arg(hud.instancePopup()->x()).arg(hud.x()) : QString());
        hud.collapseList();
        pump();
        check(hud.pos() == home, "列表收起后回到原处",
              QStringLiteral("%1,%2 vs %3,%4").arg(hud.x()).arg(hud.y()).arg(home.x()).arg(home.y()));

        // 用户按住空白处拖动：松手发一次 dragFinished()；位置由 MainWindow 记。
        hud.setAnchor(HudWindow::defaultAnchor(screen));
        pump();
        int drags = 0;
        QObject::connect(&hud, &HudWindow::dragFinished, [&]() { ++drags; });
        const QPoint grip(4, HudWindow::kHeight / 2);
        const QPoint start = hud.mapToGlobal(grip);
        QMouseEvent press(QEvent::MouseButtonPress, QPointF(grip), QPointF(start), Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(&hud, &press);
        const QPoint to = start + QPoint(30, 20);
        QMouseEvent move(QEvent::MouseMove, QPointF(hud.mapFromGlobal(to)), QPointF(to), Qt::NoButton, Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(&hud, &move);
        QMouseEvent release(QEvent::MouseButtonRelease, QPointF(hud.mapFromGlobal(to)), QPointF(to), Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
        QApplication::sendEvent(&hud, &release);
        pump();
        check(drags == 1, "拖完松手发一次 dragFinished()", QString::number(drags));
        // 只按一下不动：不算拖。
        QMouseEvent tap(QEvent::MouseButtonPress, QPointF(grip), QPointF(hud.mapToGlobal(grip)), Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(&hud, &tap);
        QMouseEvent tapUp(QEvent::MouseButtonRelease, QPointF(grip), QPointF(hud.mapToGlobal(grip)), Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
        QApplication::sendEvent(&hud, &tapUp);
        pump();
        check(drags == 1, "按一下没拖动不发 dragFinished()", QString::number(drags));
    }
    // ---- 5. 对话态（#447 A3，方案 §6.3）：每个状态、420 上限滚动、Esc 收起再展开、▷ / 停止、确认卡两个可选字段 ----
    {
        using State = HudAgentState;
        const auto msg = [](const QString &id, bool user, const QString &content,
                            AgentView::MessageStatus status = AgentView::MessageStatus::Complete) {
            AgentView::Message m;
            m.id = id;
            m.user = user;
            m.content = content;
            m.status = status;
            return m;
        };
        const auto label = [](QWidget *root, const char *name) {
            QLabel *found = root->findChild<QLabel *>(QString::fromLatin1(name));
            return found != nullptr ? found->text() : QStringLiteral("<无>");
        };
        HudWindow hud;
        hud.setInstances(sampleInstances(1), QStringLiteral("inst-0"));
        hud.setAgentConfigured(true);
        placeDefault(hud);
        hud.show();
        pump();
        HudConversation *conv = hud.conversation();
        auto *input = hud.findChild<QLineEdit *>(QStringLiteral("hudInput"));
        auto *play = hud.findChild<QAbstractButton *>(QStringLiteral("hudPlay"));
        QWidget *panel = hud.belowPanel();
        check(conv != nullptr && input != nullptr && play != nullptr && panel != nullptr, "A3：对话、输入框、▷、浮层都在");
        if (conv == nullptr || input == nullptr || play == nullptr || panel == nullptr) return 1;
        QStringList sent;
        QList<bool> answers;
        int stops = 0;
        int launches = 0;
        int expands = 0;
        int sessionAnswers = 0;
        QObject::connect(&hud, &HudWindow::submitted, [&](const QString &text) { sent.append(text); });
        QObject::connect(&hud, &HudWindow::approvalAnswered, [&](bool ok) { answers.append(ok); });
        QObject::connect(&hud, &HudWindow::approvalSessionAllowed, [&]() { ++sessionAnswers; });
        QObject::connect(&hud, &HudWindow::stopRequested, [&]() { ++stops; });
        QObject::connect(&hud, &HudWindow::launchRequested, [&]() { ++launches; });
        QObject::connect(&hud, &HudWindow::expandRequested, [&]() { ++expands; });
        const QString launchTip = QCoreApplication::translate("MainWindowUI", "启动游戏");
        const QString stopTip = HudWindow::tr("停止");
        const auto submit = [&](const QString &text) {
            input->setText(text);
            key(input, Qt::Key_Return);
            pump();
        };

        // Idle
        check(hud.agentState() == State::Idle && !panel->isVisible(), "Idle：没有浮层");
        check(play->toolTip() == launchTip, "Idle：▷ 是「启动游戏」", play->toolTip());

        // Thinking：提交 → 清空输入框、发 submitted、▷ 换「停止」；流式内容逐段更新
        submit(QStringLiteral("  装一个 1.21.1 的 Fabric  "));
        check(sent == QStringList{QStringLiteral("装一个 1.21.1 的 Fabric")} && input->text().isEmpty(),
              "提交：发 submitted(去空白文字)、输入框清空", sent.join('|'));
        check(hud.agentState() == State::Thinking, "提交后 Thinking");
        check(play->toolTip() == stopTip && play->isEnabled(), "Thinking：▷ 换成「停止」（悬停「停止」）", play->toolTip());
        hud.setAgentStreaming(true);
        hud.showAgentMessage(msg(QStringLiteral("u1"), true, QStringLiteral("装一个 1.21.1 的 Fabric")));
        hud.showAgentMessage(msg(QStringLiteral("a1"), false, QStringLiteral("好的，"), AgentView::MessageStatus::Streaming));
        pump();
        check(panel->isVisible() && conv->isVisible(), "Thinking：有内容浮层出现");
        hud.showAgentMessage(msg(QStringLiteral("a1"), false, QStringLiteral("好的，先看看 **Fabric** 有哪些版本。"),
                                 AgentView::MessageStatus::Streaming));
        pump();
        const QList<QLabel *> assistants = conv->findChildren<QLabel *>(QStringLiteral("hudAssistantLine"));
        const QString rendered = assistants.size() == 1 ? assistants.first()->text() : QString();
        check(assistants.size() == 1 && rendered.contains(QStringLiteral("Fabric")) && !rendered.contains(QStringLiteral("**")),
              "流式：同一条助手消息原地更新，Markdown 渲染掉标记", rendered);
        check(label(conv, "hudUserLine") == QStringLiteral("装一个 1.21.1 的 Fabric"), "用户那句显示在对话里");
        hud.showToolStatus(QStringLiteral("搜索整合包"));
        pump();
        check(conv->statusIndicator()->isVisible() && conv->statusIndicator()->toolTip() == QStringLiteral("搜索整合包"),
              "指示器：工具名放进悬停提示（不写字）", conv->statusIndicator()->toolTip());
        check(!conv->statusLine()->isVisible(), "指示器：普通工具旁边不写字");
        conv->setStatusHoldMs(0);
        const QString searching = QStringLiteral("正在搜索「%1」").arg(QString(200, QChar(0x94c1)));
        hud.showToolStatus(searching, false, true);
        pump();
        check(conv->statusLine()->isVisible() && conv->statusLine()->text() == searching &&
                  conv->statusLine()->geometry().right() <= conv->width(),
              "指示器：联网时旁边写出在查什么，太长不撑宽", QString::number(conv->statusLine()->geometry().right()));
        hud.showToolStatus(QStringLiteral("搜索整合包"));
        pump();
        check(!conv->statusLine()->isVisible(), "指示器：换成普通工具，那句收起");
        conv->setStatusHoldMs(800);
        check(conv->findChildren<QWidget *>(QStringLiteral("agentToolCard")).isEmpty(), "不画工具卡");
        // 停止：Thinking 时点 ▷ 发 stopRequested，不发 launchRequested；模型停下后 Cancelled
        play->click();
        pump();
        check(stops == 1 && launches == 0, "Thinking：点「停止」发 stopRequested、不启动",
              QStringLiteral("stops=%1 launches=%2").arg(stops).arg(launches));
        hud.setAgentStreaming(false);
        // 照 AgentController::onStop：先收流，再给控制器那句提示（HUD 不自己写）。
        const QString stopNotice = QCoreApplication::translate("AgentController", "已停止生成，已保留收到的部分。");
        hud.showNotice(stopNotice);
        pump();
        check(hud.agentState() == State::Cancelled && !conv->statusIndicator()->isVisible(), "停止后流结束：Cancelled，指示器收起");
        {
            auto *noticeExpand = conv->findChild<QPushButton *>(QStringLiteral("hudEndExpand"));
            check(conv->endLine()->isVisible() && conv->endLine()->text() == stopNotice && noticeExpand != nullptr &&
                      !noticeExpand->isVisible(),
                  "停止后：一行控制器给的提示，不带按钮、不是失败", conv->endLine()->text());
        }
        check(play->toolTip() == launchTip, "Cancelled：▷ 换回启动", play->toolTip());
        play->click();
        check(launches == 1, "非 Thinking：▷ 照旧启动");

        // 下一次提交另起一段：旧对话清掉
        submit(QStringLiteral("来个科技整合包"));
        check(hud.agentState() == State::Thinking && conv->findChildren<QLabel *>(QStringLiteral("hudUserLine")).isEmpty(),
              "Cancelled 后再提交：另起一段（旧对话清掉）");
        hud.setAgentStreaming(true);
        hud.showAgentMessage(msg(QStringLiteral("u2"), true, QStringLiteral("来个科技整合包")));
        hud.showAgentMessage(msg(QStringLiteral("a2"), false, QStringLiteral("想要哪个版本？")));
        hud.setAgentStreaming(false);
        pump();
        check(hud.agentState() == State::Asking, "只回文字：Asking");
        check(play->toolTip() == launchTip, "Asking：▷ 是启动");

        // Esc：输入框为空时收起浮层（不发 stop），新内容到了再展开
        key(input, Qt::Key_Escape);
        pump();
        check(!panel->isVisible() && stops == 1 && hud.agentState() == State::Asking, "Esc：收起浮层，不取消请求");
        hud.showAgentMessage(msg(QStringLiteral("a2"), false, QStringLiteral("想要哪个版本？1.20.1 还是 1.21.1？")));
        pump();
        check(panel->isVisible() && conv->isVisible(), "收起后来了新内容：浮层再展开");
        input->setText(QStringLiteral("x"));
        key(input, Qt::Key_Escape);
        pump();
        check(panel->isVisible(), "输入框有字时 Esc 不收起");
        input->clear();

        // Confirming：play 卡
        submit(QStringLiteral("1.20.1"));
        hud.setAgentStreaming(true);
        const QJsonObject playInfo{
            {QStringLiteral("instanceName"), QStringLiteral("机械动力 1.20.1")},
            {QStringLiteral("minecraftVersion"), QStringLiteral("1.20.1")},
            {QStringLiteral("loader"),
             QJsonObject{{QStringLiteral("type"), QStringLiteral("Forge")}, {QStringLiteral("version"), QStringLiteral("47.3.0")}}},
            {QStringLiteral("modpack"), QStringLiteral("Create: Above and Beyond")},
            {QStringLiteral("source"), QStringLiteral("Modrinth")},
            {QStringLiteral("downloadSize"), 524288000.0}};
        const auto playRequest = [](const QString &id, const QJsonObject &info) {
            return QJsonObject{{QStringLiteral("approvalId"), id}, {QStringLiteral("play"), info}};
        };
        hud.showApproval(playRequest(QStringLiteral("ap1"), playInfo));
        hud.setAgentStreaming(false);
        pump();
        AgentApprovalCard *card = conv->approvalCard();
        check(hud.agentState() == State::Confirming && card->isVisible() && card->isPlayMode(), "Confirming：确认卡出现");
        {
            const QImage face = card->grab().toImage().convertToFormat(QImage::Format_ARGB32);
            const QColor c = QColor::fromRgba(face.pixel(4, face.height() / 2));
            check(qAlpha(face.pixel(4, face.height() / 2)) > 0 && qAbs(c.red() - c.blue()) <= 4 &&
                      qAbs(c.red() - c.green()) <= 4,
                  "play 卡：中性抬升面，不垫警示暖色", rgbText(c));
        }
        check(play->toolTip() == stopTip, "Confirming：▷ 是「停止」");
        {
            QScrollBar *fits = conv->scrollArea()->verticalScrollBar();
            check(panel->height() >= HudWindow::kPanelMaxHeight || (!fits->isVisible() && fits->maximum() == 0),
                  "内容由矮变高、仍放得下：不出滚动条", QStringLiteral("panel=%1 max=%2").arg(panel->height()).arg(fits->maximum()));
        }
        auto *allow = card->findChild<QPushButton *>(QStringLiteral("agentApprovalAllow"));
        auto *deny = card->findChild<QPushButton *>(QStringLiteral("agentApprovalDeny"));
        check(label(card, "agentApprovalTitle") == AgentApprovalCard::tr("安装并启动"), "play 卡标题「安装并启动」",
              label(card, "agentApprovalTitle"));
        check(allow != nullptr && allow->text() == AgentApprovalCard::tr("安装并启动") &&
                  allow->property("wtfmlButtonKind").toString() == Theme::buttonKindKey(Theme::ButtonKind::Primary),
              "play 卡：「安装并启动」是主按钮");
        check(deny != nullptr && deny->text() == AgentApprovalCard::tr("取消"), "play 卡：「取消」");
        check(label(card, "agentApprovalPlay_instanceName") == QStringLiteral("机械动力 1.20.1") &&
                  label(card, "agentApprovalPlay_minecraftVersion") == QStringLiteral("1.20.1") &&
                  label(card, "agentApprovalPlay_loader") == QStringLiteral("Forge 47.3.0") &&
                  label(card, "agentApprovalPlay_source") == QStringLiteral("Modrinth"),
              "play 卡：几行名称 / 值（加载器写「类型 版本」）", label(card, "agentApprovalPlay_loader"));
        check(!label(card, "agentApprovalPlay_downloadSize").isEmpty() &&
                  label(card, "agentApprovalPlay_downloadSize") != QStringLiteral("<无>"),
              "play 卡：下载大小格式化", label(card, "agentApprovalPlay_downloadSize"));
        // 引擎给的完整 play 对象（ATM10）：9 行都带标签；没有 java / account / modpackVersion 的键对应行不出。
        {
            const QJsonObject atm{
                {QStringLiteral("instanceName"), QStringLiteral("ATM10")},
                {QStringLiteral("minecraftVersion"), QStringLiteral("1.21.1")},
                {QStringLiteral("loader"), QJsonObject{{QStringLiteral("type"), QStringLiteral("NeoForge")}}},
                {QStringLiteral("modpack"), QStringLiteral("All the Mods 10 - ATM10")},
                {QStringLiteral("modpackVersion"), QStringLiteral("8.6")},
                {QStringLiteral("source"), QStringLiteral("CurseForge")},
                {QStringLiteral("downloadSize"), 205884168.0},
                {QStringLiteral("java"), QStringLiteral("将自动下载 Java 21")},
                {QStringLiteral("account"), QStringLiteral("未登录，安装完成后需登录才能启动")}};
            const auto captions = [&]() {
                QStringList names;
                auto *form = qobject_cast<QFormLayout *>(card->findChild<QWidget *>(QStringLiteral("agentApprovalPlayRows"))->layout());
                for (int i = 0; i < form->rowCount(); ++i)
                    if (auto *item = form->itemAt(i, QFormLayout::LabelRole); item != nullptr && item->widget() != nullptr)
                        names << static_cast<QLabel *>(item->widget())->text();
                return names;
            };
            hud.showApproval(playRequest(QStringLiteral("ap1"), atm));
            pump();
            const QStringList want{AgentApprovalCard::tr("实例名称"), AgentApprovalCard::tr("游戏版本"), AgentApprovalCard::tr("加载器"),
                                   AgentApprovalCard::tr("整合包"),   AgentApprovalCard::tr("版本"),     AgentApprovalCard::tr("来源"),
                                   AgentApprovalCard::tr("下载"),     AgentApprovalCard::tr("Java"),     AgentApprovalCard::tr("账号")};
            check(captions() == want, "play 卡：9 个标签按序都出现", captions().join(QStringLiteral("|")));
            check(label(card, "agentApprovalPlay_loader") == QStringLiteral("NeoForge") &&
                      label(card, "agentApprovalPlay_modpackVersion") == QStringLiteral("8.6") &&
                      label(card, "agentApprovalPlay_downloadSize") ==
                          AgentApprovalCard::tr("%1 整合包，模组与游戏文件另计").arg(QStringLiteral("196.3 MB")) &&
                      label(card, "agentApprovalPlay_java") == QStringLiteral("将自动下载 Java 21"),
                  "play 卡：加载器版本为空只写名；有「版本」行；下载写整合包大小；Java 行",
                  label(card, "agentApprovalPlay_downloadSize"));
            auto *account = card->findChild<QLabel *>(QStringLiteral("agentApprovalPlay_account"));
            auto *java = card->findChild<QLabel *>(QStringLiteral("agentApprovalPlay_java"));
            const Theme::Tokens tk = Theme::tokens();
            const QString warn = Theme::textTone(tk.warnInk, tk.warn).name(QColor::HexArgb);
            check(account != nullptr && account->text() == QStringLiteral("未登录，安装完成后需登录才能启动") &&
                      account->styleSheet().contains(warn) && java != nullptr && java->styleSheet().isEmpty(),
                  "play 卡：账号行用警示色，其余行不染", account != nullptr ? account->styleSheet() : QString());
            QJsonObject bare = atm;
            for (const char *key : {"java", "account", "modpackVersion"}) bare.remove(QLatin1String(key));
            hud.showApproval(playRequest(QStringLiteral("ap1"), bare));
            pump();
            check(captions().size() == 6 && !captions().contains(AgentApprovalCard::tr("Java")) &&
                      !captions().contains(AgentApprovalCard::tr("账号")) && !captions().contains(AgentApprovalCard::tr("版本")),
                  "play 卡：没有 java / account / modpackVersion 的键，对应行不出现", captions().join(QStringLiteral("|")));
        }
        QJsonObject sparse = playInfo;
        sparse.remove(QStringLiteral("modpack"));
        hud.showApproval(playRequest(QStringLiteral("ap1"), sparse));
        pump();
        check(label(card, "agentApprovalPlay_modpack") == QStringLiteral("<无>") &&
                  label(card, "agentApprovalPlay_source") == QStringLiteral("Modrinth"),
              "play 卡：没值的行（整合包）不显示");
        // Confirming 时 Esc = 取消
        key(input, Qt::Key_Escape);
        pump();
        check(answers == QList<bool>{false} && hud.agentState() == State::Thinking && !card->isVisible(),
              "Confirming 时 Esc = 取消：approvalAnswered(false)，回 Thinking");
        hud.showApproval(playRequest(QStringLiteral("ap2"), playInfo));
        pump();
        play->click();
        pump();
        check(answers == (QList<bool>{false, false}) && stops == 1, "Confirming 时「停止」= 取消，不发 stopRequested");
        // 本会话允许：联网工具的审批请求带这颗按钮，点了发 approvalSessionAllowed、不发 approvalAnswered
        {
            const QJsonObject webRequest{{QStringLiteral("approvalId"), QStringLiteral("ap-session")},
                                         {QStringLiteral("displayName"), QStringLiteral("联网搜索")},
                                         {QStringLiteral("target"), QStringLiteral("modrinth.com")},
                                         {QStringLiteral("summary"), QStringLiteral("把搜索词发到这个来源")},
                                         {QStringLiteral("sessionAllowAvailable"), true}};
            hud.showApproval(webRequest);
            pump();
            auto *sessionAllow = card->findChild<QPushButton *>(QStringLiteral("agentApprovalSessionAllow"));
            check(hud.agentState() == State::Confirming && sessionAllow != nullptr && sessionAllow->isVisible(),
                  "联网审批卡：露出「本会话允许」");
            if (sessionAllow != nullptr) sessionAllow->click();
            pump();
            check(sessionAnswers == 1 && answers.size() == 2 && !card->isVisible() &&
                      hud.agentState() == State::Thinking,
                  "本会话允许：发 approvalSessionAllowed、不发 approvalAnswered，卡片收起、回 Thinking",
                  QStringLiteral("session=%1 answers=%2").arg(sessionAnswers).arg(answers.size()));
        }
        hud.showApproval(playRequest(QStringLiteral("ap3"), playInfo));
        pump();
        if (allow != nullptr) allow->click();
        pump();
        // Installing：先「排队中」不确定进度，再标题 + 百分比
        check(answers.size() == 3 && answers.last() && hud.agentState() == State::Installing, "安装并启动：Installing",
              QString::number(answers.size()));
        check(conv->progressBlock()->isVisible() && conv->progressBar()->maximum() == 0 &&
                  label(conv, "hudProgressTitle") == HudConversation::tr("排队中"),
              "Installing 等待中：第一行「排队中」、进度条不确定态", label(conv, "hudProgressTitle"));
        hud.setInstallProgress(QStringLiteral("机械动力 1.20.1"), QStringLiteral("下载模组 (37/212)"), 42);
        pump();
        check(label(conv, "hudProgressTitle") == HudConversation::tr("安装 %1").arg(QStringLiteral("机械动力 1.20.1")) &&
                  label(conv, "hudProgressStep") == QStringLiteral("下载模组 (37/212)"),
              "Installing：标题「安装 名称」、副行步骤");
        check(conv->progressBlock()->y() < conv->scrollArea()->y(), "进度条在浮层最上");
        // #561：HUD 的进度条一律流光、不显示百分比（60% 一下跳到 100% 不协调）；步骤小字里句末的「NN%」也不显示
        {
            bool allIndeterminate = true;
            QStringList bad;
            for (const int percent : {-1, 0, 37, 60, 100}) {
                hud.setInstallProgress(QStringLiteral("机械动力 1.20.1"), QStringLiteral("下载模组"), percent);
                if (conv->progressBar()->minimum() != 0 || conv->progressBar()->maximum() != 0) bad << QStringLiteral("安装 %1").arg(percent);
                hud.setLaunchProgress(QStringLiteral("机械动力 1.20.1"), QStringLiteral("检查启动文件"), percent);
                if (conv->progressBar()->minimum() != 0 || conv->progressBar()->maximum() != 0) bad << QStringLiteral("启动 %1").arg(percent);
            }
            allIndeterminate = bad.isEmpty();
            check(allIndeterminate && conv->findChild<QLabel *>(QStringLiteral("hudProgressPercent")) == nullptr,
                  "进度条：任意百分比下都是流光（范围 0..0），没有百分比那一格", bad.join(QLatin1Char(',')));
            hud.setInstallProgress(QStringLiteral("机械动力 1.20.1"), QStringLiteral("正在下载 Java 21… 37%"), -1);
            check(label(conv, "hudProgressStep") == QStringLiteral("正在下载 Java 21…"),
                  "进度小字：句末的「 37%」不显示（Java 下载那一句）", label(conv, "hudProgressStep"));
            hud.setLaunchProgress(QStringLiteral("机械动力 1.20.1"), QStringLiteral("正在下载 Java 21… 100%"), -1);
            check(label(conv, "hudProgressStep") == QStringLiteral("正在下载 Java 21…"),
                  "启动小字：句末的「 100%」同样不显示", label(conv, "hudProgressStep"));
            hud.setInstallProgress(QStringLiteral("机械动力 1.20.1"), QStringLiteral("下载模组 (37/212)"), 42);
            check(label(conv, "hudProgressStep") == QStringLiteral("下载模组 (37/212)"),
                  "进度小字：不带百分比的句子原样显示", label(conv, "hudProgressStep"));
        }
        hud.setAgentStreaming(true);
        hud.setAgentStreaming(false);
        check(hud.agentState() == State::Installing, "安装中模型那一轮结束：仍是 Installing");
        hud.setLaunchProgress(QStringLiteral("机械动力 1.20.1"), QString(), 10);
        pump();
        check(hud.agentState() == State::Launching &&
                  label(conv, "hudProgressTitle") == HudConversation::tr("启动 %1").arg(QStringLiteral("机械动力 1.20.1")),
              "Launching：标题「启动 名称」");
        hud.setLaunchResult(true);
        pump();
        check(hud.agentState() == State::Done && !conv->progressBlock()->isVisible(), "启动成功：Done，进度条收起");

        // 装好了但没登录：一行「尚未登录账号」+「登录」；点按钮发 loginRequested；清除后那一行消失。
        {
            int logins = 0;
            QObject::connect(&hud, &HudWindow::loginRequested, [&]() { ++logins; });
            hud.setInstallProgress(QStringLiteral("ATM10"), QString(), 99);
            hud.setLaunchNeedsLogin(QStringLiteral("ATM10"));
            pump();
            auto *loginButton = conv->findChild<QPushButton *>(QStringLiteral("hudLoginButton"));
            check(conv->loginText()->isVisible() &&
                      conv->loginText()->text() == HudConversation::tr("尚未登录账号") &&
                      loginButton != nullptr && loginButton->isVisible() && loginButton->text() == HudConversation::tr("登录") &&
                      !conv->progressBlock()->isVisible(),
                  "装好未登录：出现「尚未登录账号」和「登录」按钮，进度条收起", conv->loginText()->text());
            if (loginButton != nullptr) loginButton->click();
            check(logins == 1, "「登录」按钮发 loginRequested");
            submit(QStringLiteral("随便问一句"));
            hud.setAgentStreaming(false);
            pump();
            check(conv->loginRow()->isVisible(), "用户再说话，登录行仍在（要等登录成功才清）");
            hud.clearLaunchNeedsLogin();
            pump();
            check(!conv->loginRow()->isVisible(), "clearLaunchNeedsLogin：登录行消失");
        }

        // Failed：一行原因 +「打开完整界面」
        submit(QStringLiteral("再装一个"));
        hud.setInstallProgress(QStringLiteral("A"), QString(), 0, true);
        hud.showAgentFailure(QStringLiteral("下载失败：网络超时"));
        pump();
        auto *expand = conv->findChild<QPushButton *>(QStringLiteral("hudEndExpand"));
        check(hud.agentState() == State::Failed && conv->endLine()->isVisible() &&
                  conv->endLine()->text() == QStringLiteral("下载失败：网络超时") && expand != nullptr && expand->isVisible(),
              "Failed：一行原因 +「打开完整界面」");
        check(!conv->progressBlock()->isVisible(), "Failed：进度条收起");
        if (expand != nullptr) expand->click();
        check(expands == 1, "Failed 的「打开完整界面」发 expandRequested");
        // 启动失败也是 Failed
        submit(QStringLiteral("启动它"));
        hud.setLaunchProgress(QStringLiteral("A"), QString(), -1);
        hud.setLaunchResult(false, QStringLiteral("Java 版本不对"));
        pump();
        check(hud.agentState() == State::Failed && conv->endLine()->text() == QStringLiteral("Java 版本不对"), "启动失败：Failed");
        // 模型出错也是 Failed
        submit(QStringLiteral("再来"));
        hud.setAgentStreaming(true);
        AgentView::Message broken = msg(QStringLiteral("a9"), false, QString(), AgentView::MessageStatus::Error);
        broken.errorText = QStringLiteral("API 返回 401");
        hud.showAgentMessage(broken);
        hud.setAgentStreaming(false);
        pump();
        check(hud.agentState() == State::Failed && conv->endLine()->text() == QStringLiteral("API 返回 401"), "模型出错：Failed",
              conv->endLine()->text());

        // Cancelled（任务中心取消安装）
        submit(QStringLiteral("装"));
        hud.setInstallProgress(QStringLiteral("A"), QString(), 5);
        hud.setInstallCancelled();
        pump();
        check(hud.agentState() == State::Cancelled && conv->endLine()->text() == HudConversation::tr("已取消安装。") &&
                  expand != nullptr && !expand->isVisible(),
              "Cancelled：「已取消安装。」，不带按钮", conv->endLine()->text());

        // #317 E6：智能体页切会话/新建对话时 resetConversation() 清空浮层并回到 Idle。
        hud.resetConversation();
        pump();
        check(hud.agentState() == State::Idle && !conv->hasContent() && !panel->isVisible(),
              "resetConversation：清空浮层对话并回到 Idle");

        // 420 上限：长对话浮层不超过 420，滚动区出滚动条且停在底部
        submit(QStringLiteral("长对话"));
        hud.setAgentStreaming(true);  // 真流程里回车之后一定先来「忙」，再来「不忙」
        QScrollBar *bar = conv->scrollArea()->verticalScrollBar();
        // 浮层已经开着时同一轮里连来几句（每句用户的话都新建一行，addWidget 只给它排了异步 show）：
        // 量高度时这几行都要算上。
        hud.showAgentMessage(msg(QStringLiteral("short-head"), false, QStringLiteral("好的。")));
        pump();
        for (int i = 0; i < 3; ++i) {
            hud.showAgentMessage(msg(QStringLiteral("short-u%1").arg(i), true, QStringLiteral("问 %1").arg(i)));
            hud.showAgentMessage(msg(QStringLiteral("short-a%1").arg(i), false, QStringLiteral("答 %1").arg(i)));
        }
        pump();
        check(panel->height() < HudWindow::kPanelMaxHeight && bar->maximum() == 0, "同一轮连来几句、放得下：高度量全、不用滚",
              QStringLiteral("panel=%1 max=%2").arg(panel->height()).arg(bar->maximum()));
        for (int i = 0; i < 24; ++i)
            hud.showAgentMessage(msg(QStringLiteral("long%1").arg(i), i % 2 == 0,
                                     QStringLiteral("第 %1 段：这是一段比较长的对话内容，用来把浮层撑到上限以上。").arg(i)));
        hud.setAgentStreaming(false);
        pump();
        check(panel->height() <= HudWindow::kPanelMaxHeight && panel->height() >= HudWindow::kPanelMaxHeight - 24,
              "长对话：浮层高度封顶 420", QString::number(panel->height()));
        check(bar->maximum() > 0 && bar->value() == bar->maximum(), "长对话：滚动区可滚、停在最底",
              QStringLiteral("%1/%2").arg(bar->value()).arg(bar->maximum()));
        // 跟到底的规矩同智能体页：往上翻过就不拽回去；离底 8 px 以内照样跟；自己提交一句回到底部。
        bar->setValue(0);
        hud.showAgentMessage(msg(QStringLiteral("long-tail"), false, QStringLiteral("新的一段")));
        pump();
        check(bar->value() == 0 && bar->maximum() > 0, "往上翻过：新内容到了位置不动",
              QStringLiteral("%1/%2").arg(bar->value()).arg(bar->maximum()));
        bar->setValue(bar->maximum() - 6);
        hud.showAgentMessage(msg(QStringLiteral("long-tail2"), false, QStringLiteral("又一段：离底不到 8 px 时照样跟到底。")));
        pump();
        check(bar->value() == bar->maximum(), "离底 8 px 以内：新内容到了跟到底",
              QStringLiteral("%1/%2").arg(bar->value()).arg(bar->maximum()));
        bar->setValue(0);
        submit(QStringLiteral("再说说"));
        hud.showAgentMessage(msg(QStringLiteral("long-u"), true, QStringLiteral("再说说")));
        pump();
        check(bar->value() == bar->maximum() && bar->maximum() > 0, "提交一句：滚到底",
              QStringLiteral("%1/%2").arg(bar->value()).arg(bar->maximum()));
    }

    // ---- 确认卡两个可选字段；智能体页那张（不带 play、不带字段）外观行为不变 ----
    {
        AgentApprovalCard card;
        const auto generic = [](const QString &id) {
            return QJsonObject{{QStringLiteral("approvalId"), id},
                               {QStringLiteral("displayName"), QStringLiteral("写入文件")},
                               {QStringLiteral("target"), QStringLiteral("config/a.toml")},
                               {QStringLiteral("summary"), QStringLiteral("改一行")}};
        };
        card.setRequest(generic(QStringLiteral("x")));
        auto *title = card.findChild<QLabel *>(QStringLiteral("agentApprovalTitle"));
        auto *target = card.findChild<QLabel *>(QStringLiteral("agentApprovalTarget"));
        auto *allow = card.findChild<QPushButton *>(QStringLiteral("agentApprovalAllow"));
        auto *deny = card.findChild<QPushButton *>(QStringLiteral("agentApprovalDeny"));
        auto *rows = card.findChild<QWidget *>(QStringLiteral("agentApprovalPlayRows"));
        check(title != nullptr && target != nullptr && allow != nullptr && deny != nullptr && rows != nullptr, "确认卡控件都在");
        if (title == nullptr || target == nullptr || allow == nullptr || deny == nullptr || rows == nullptr) return 1;
        const QString genericTitle = AgentApprovalCard::tr("需要确认：%1").arg(QStringLiteral("写入文件"));
        check(!card.isPlayMode() && title->text() == genericTitle, "智能体页卡：标题照旧「需要确认：…」", title->text());
        check(!target->isHidden() && rows->isHidden(), "智能体页卡：目标行在、没有 play 行");
        {
            card.resize(360, card.sizeHint().height());
            const QImage face = card.grab().toImage().convertToFormat(QImage::Format_ARGB32);
            const QColor c = QColor::fromRgba(face.pixel(4, face.height() / 2));
            check(c.red() <= c.blue() + 20, "智能体页卡：中性底、不垫警示暖色（#209）", rgbText(c));
        }
        check(allow->text() == AgentApprovalCard::tr("允许本次") && deny->text() == AgentApprovalCard::tr("拒绝"),
              "智能体页卡：默认字「允许本次」「拒绝」");
        check(deny->isDefault() && allow->property("wtfmlButtonKind").toString() ==
                                       Theme::buttonKindKey(Theme::ButtonKind::Primary),
              "智能体页卡：拒绝是默认钮、允许是主按钮（#209）");
        QJsonObject custom = generic(QStringLiteral("y"));
        custom.insert(QStringLiteral("approveText"), QStringLiteral("写入"));
        custom.insert(QStringLiteral("denyText"), QStringLiteral("不写"));
        card.setRequest(custom);
        check(allow->text() == QStringLiteral("写入") && deny->text() == QStringLiteral("不写"), "approveText / denyText 覆盖按钮字");
        card.setRequest(QJsonObject{{QStringLiteral("approvalId"), QStringLiteral("z")},
                                    {QStringLiteral("play"), QJsonObject{{QStringLiteral("instanceName"), QStringLiteral("A")}}},
                                    {QStringLiteral("approveText"), QStringLiteral("装")}});
        check(allow->text() == QStringLiteral("装") && deny->text() == AgentApprovalCard::tr("取消"),
              "play 卡也认 approveText，没给 denyText 用「取消」");
        card.setRequest(generic(QStringLiteral("w")));
        check(allow->text() == AgentApprovalCard::tr("允许本次") && deny->text() == AgentApprovalCard::tr("拒绝") &&
                  deny->isDefault() && rows->isHidden() && !target->isHidden() && title->text() == genericTitle,
              "play 卡之后再来通用请求：恢复原样");
    }

    // ---- #541 U1：换置顶标志后整窗重画（Windows 上换标志会清掉分层画面，只补脏区会留下半条胶囊） ----
    {
        HudWindow hud;
        hud.setInstances(sampleInstances(1), QStringLiteral("inst-0"));
        hud.setAgentConfigured(true);
        placeDefault(hud);
        hud.show();
        AgentView::Message note;
        note.id = QStringLiteral("a");
        note.content = QStringLiteral("好的");
        hud.showAgentMessage(note);
        pump();
        QWidget *panel = hud.belowPanel();
        check(panel != nullptr && panel->isVisible(), "U1：浮层显示着（两扇窗都验）");
        if (panel != nullptr) {
            QRegion hudPainted, panelPainted;
            EventTap hudTap, panelTap;
            hudTap.on = [&](QEvent *e) {
                if (e->type() == QEvent::Paint) hudPainted += static_cast<QPaintEvent *>(e)->region();
            };
            panelTap.on = [&](QEvent *e) {
                if (e->type() == QEvent::Paint) panelPainted += static_cast<QPaintEvent *>(e)->region();
            };
            hud.installEventFilter(&hudTap);
            panel->installEventFilter(&panelTap);
            // 输入条自己的 Paint 区域要盖满整窗；浮层里被不透明子控件（滚动区）占着的那块由子控件自己重画、
            // 不在浮层自己的 Paint 区域里，所以浮层只要求区域外框是整窗（一旦没有 update()，两扇窗都收不到重画）。
            const auto covers = [](const QWidget *w, const QRegion &painted) {
                return !painted.isEmpty() && QRegion(w->rect()).subtracted(painted).isEmpty();
            };
            const auto reaches = [](const QWidget *w, const QRegion &painted) {
                return !painted.isEmpty() && painted.boundingRect() == w->rect();
            };
            for (const bool pinned : {false, true}) {
                pump();
                hudPainted = QRegion();
                panelPainted = QRegion();
                hud.setPinned(pinned);
                pump();
                const QString what = pinned ? QStringLiteral("恢复置顶") : QStringLiteral("取消置顶");
                check(covers(&hud, hudPainted), QStringLiteral("U1：%1后输入条收到覆盖整窗的重画").arg(what),
                      rectText(hudPainted.boundingRect()));
                check(reaches(panel, panelPainted), QStringLiteral("U1：%1后浮层收到覆盖整窗的重画").arg(what),
                      rectText(panelPainted.boundingRect()));
            }
            hud.removeEventFilter(&hudTap);
            panel->removeEventFilter(&panelTap);
        }
    }

    // ---- #541 U2：浮层翻到输入条上方时，折行长高一次落定（先长高再挪位会先往下长一帧） ----
    {
        HudWindow hud;
        hud.setInstances(sampleInstances(1), QStringLiteral("inst-0"));
        hud.setAgentConfigured(true);
        const QRect a = available();
        hud.setAnchor(QPoint(a.center().x(), a.bottom() - 30));  // 输入条贴着屏幕底部：下方放不下，浮层翻到上方
        hud.show();
        AgentView::Message note;
        note.id = QStringLiteral("a");
        note.content = QStringLiteral("好的");
        hud.showAgentMessage(note);
        pump();
        QWidget *panel = hud.belowPanel();
        check(panel != nullptr && panel->isVisible() && panel->y() < hud.y(), "U2：输入条在底部时浮层翻到上方");
        if (panel != nullptr) {
            int seen = 0, torn = 0;
            EventTap tap;
            tap.on = [&](QEvent *e) {
                if (e->type() != QEvent::Move && e->type() != QEvent::Resize) return;
                ++seen;
                if (panel->geometry().bottom() + 7 != hud.geometry().top()) ++torn;  // 过程中浮层没贴着输入条
            };
            panel->installEventFilter(&tap);
            const int before = panel->height();
            note.content = QString(120, QChar(0x5B57)).append(QStringLiteral("，折成几行。")).repeated(3);
            hud.showAgentMessage(note);
            pump();
            panel->removeEventFilter(&tap);
            check(panel->height() > before && seen > 0, "U2：正文折行后浮层长高",
                  QStringLiteral("%1 -> %2，事件 %3").arg(before).arg(panel->height()).arg(seen));
            // 行为保护：新旧写法最终位置相同，这里靠逐个几何事件看过程中有没有「先长高、后挪位」的中间态。
            check(torn == 0, "U2：长高过程中浮层底边始终贴着输入条上方那道缝", QString::number(torn));
        }
    }

    // ---- #541 U3：指示器（一个小动画、不写字；回车即出现，每次至少停一阵，收起优先；工具名在悬停提示里） ----
    {
        using State = HudAgentState;
        const auto msg = [](const QString &id, bool user, const QString &content) {
            AgentView::Message m;
            m.id = id;
            m.user = user;
            m.content = content;
            return m;
        };
        HudWindow hud;
        hud.setInstances(sampleInstances(1), QStringLiteral("inst-0"));
        hud.setAgentConfigured(true);
        placeDefault(hud);
        hud.show();
        pump();
        HudConversation *conv = hud.conversation();
        auto *input = hud.findChild<QLineEdit *>(QStringLiteral("hudInput"));
        QWidget *ind = conv->statusIndicator();
        constexpr int kHold = 300;
        check(conv->statusHoldMs() == 800, "U3：每次至少停 800 ms（产品默认值）", QString::number(conv->statusHoldMs()));
        conv->setStatusHoldMs(kHold);
        const auto submit = [&](const QString &text) {
            input->setText(text);
            key(input, Qt::Key_Return);
            pump();
        };

        // 回车即出现；占位尺寸高 20、宽不超过 32；左对齐、没有文字
        submit(QStringLiteral("我想玩 ATM10"));
        hud.setAgentStreaming(true);
        check(ind->isVisible() && ind->toolTip().isEmpty(), "U3：回车后马上出现指示器（没有工具名）");
        check(ind->height() == 20 && ind->width() <= 32 && qobject_cast<QLabel *>(ind) == nullptr,
              "U3：指示器高 20、宽不超过 32，不是文字行", QStringLiteral("%1x%2").arg(ind->width()).arg(ind->height()));
        check(ind->x() <= 2, "U3：指示器左对齐", QString::number(ind->x()));
        check(hud.belowPanel()->isVisible(), "U3：只有指示器时浮层也出现");

        // 每次至少停够：工具只跑一瞬，工具名也要停满，再回到没有提示
        waitMs(kHold + 80);  // 先让第一句停满
        hud.showToolStatus(QStringLiteral("查看实例"));
        check(ind->toolTip() == QStringLiteral("查看实例"), "U3：工具运行时悬停提示是显示名（上一句已停满，立刻换）", ind->toolTip());
        hud.showToolStatus(QString());
        pump();
        check(ind->toolTip() == QStringLiteral("查看实例"), "U3：工具一瞬就跑完：这句仍停着，没到最短停留不换", ind->toolTip());
        waitMs(kHold + 80);
        check(ind->isVisible() && ind->toolTip().isEmpty(), "U3：停够之后提示清空，指示器还在", ind->toolTip());

        // 停留期内来了多句：只留最新的一句；带「…」的显示名去掉「…」
        hud.showToolStatus(QStringLiteral("搜索整合包"));
        hud.showToolStatus(QStringLiteral("查看整合包版本…"));
        check(ind->toolTip().isEmpty(), "U3：停留期内先不换", ind->toolTip());
        waitMs(kHold + 80);
        check(ind->toolTip() == QStringLiteral("查看整合包版本"), "U3：停留期内来了多句只留最新，末尾的「…」去掉", ind->toolTip());

        // 最新一句就是正在显示的这句：等着的那句作废
        hud.showToolStatus(QStringLiteral("启动实例"));
        hud.showToolStatus(QStringLiteral("查看整合包版本"));
        waitMs(kHold + 80);
        check(ind->toolTip() == QStringLiteral("查看整合包版本"), "U3：又回到正在显示的那句：等着的作废", ind->toolTip());

        // 出字：立刻收起，等着的那句也作废；之后再调工具，指示器在正文下面重新出现
        hud.showToolStatus(QStringLiteral("启动实例"));
        hud.showAgentMessage(msg(QStringLiteral("u"), true, QStringLiteral("我想玩 ATM10")));
        hud.showAgentMessage(msg(QStringLiteral("a"), false, QStringLiteral("好的")));
        check(!ind->isVisible(), "U3：助手出字：指示器立刻收起（不等停留）");
        waitMs(kHold + 80);
        check(!ind->isVisible(), "U3：收起优先于停留：等着的那句不会再把它顶出来");
        hud.showToolStatus(QStringLiteral("启动实例"));
        check(ind->isVisible() && ind->toolTip() == QStringLiteral("启动实例"), "U3：出字之后再调工具：指示器重新出现", ind->toolTip());
        const QLabel *reply = conv->findChild<QLabel *>(QStringLiteral("hudAssistantLine"));
        check(reply != nullptr && ind->y() > reply->y() && ind->x() <= reply->x() + 2, "U3：指示器在回话下面、左对齐");

        // 其余收起情形：确认卡、安装进度、setStreaming(false)、收尾行；收起期间指示器不再冒出来
        const QJsonObject request{{QStringLiteral("approvalId"), QStringLiteral("ap")},
                                  {QStringLiteral("play"), QJsonObject{{QStringLiteral("instanceName"), QStringLiteral("ATM10")}}}};
        hud.showApproval(request);
        check(!ind->isVisible() && hud.agentState() == State::Confirming, "U3：确认卡出现：指示器收起");
        hud.showToolStatus(QStringLiteral("查看实例"));
        check(!ind->isVisible(), "U3：确认卡在场时不叠指示器");
        conv->answerApproval(false);
        pump();
        check(ind->isVisible() && ind->toolTip().isEmpty(), "U3：拒绝后模型接着想：指示器回来");
        hud.setInstallProgress(QStringLiteral("ATM10"), QStringLiteral("下载"), 10);
        check(!ind->isVisible(), "U3：安装进度出现：指示器收起");
        hud.showToolStatus(QStringLiteral("安装并启动"));
        check(!ind->isVisible(), "U3：进度在场时不叠指示器");
        hud.setInstallCancelled();
        submit(QStringLiteral("再来一次"));
        check(ind->isVisible() && ind->toolTip().isEmpty(), "U3：下一段另起：指示器又从头出现");
        hud.setAgentStreaming(false);
        check(!ind->isVisible(), "U3：setStreaming(false)：指示器收起");
        submit(QStringLiteral("还有一次"));
        check(ind->isVisible(), "U3：新一轮回车：指示器出现");
        // 本来就没在流式时再来的「不忙」（新会话 updateHeader 那一发）不算收尾：小方和状态都不动（#557）
        hud.setAgentStreaming(false);
        check(ind->isVisible() && hud.agentState() == State::Thinking, "U3：没在流式时又收到「不忙」：忽略，小方还在",
              QString::number(int(hud.agentState())));
        hud.showToolStatus(QStringLiteral("查看实例"));  // 留一句等着的，收尾行出现时一并作废
        hud.showAgentFailure(QStringLiteral("下载失败：网络超时"));
        check(!ind->isVisible(), "U3：收尾行出现：指示器收起");
        waitMs(kHold + 80);
        check(!ind->isVisible(), "U3：收尾行在场：等着的那句不会冒出来");
    }

    // ---- #557 U3：正在想或等确认时回车：不发送、输入框里的字原样保留、对话里没有新气泡 ----
    {
        using State = HudAgentState;
        HudWindow hud;
        hud.setInstances(sampleInstances(1), QStringLiteral("inst-0"));
        hud.setAgentConfigured(true);
        placeDefault(hud);
        hud.show();
        pump();
        auto *input = hud.findChild<QLineEdit *>(QStringLiteral("hudInput"));
        QStringList sent;
        QObject::connect(&hud, &HudWindow::submitted, [&](const QString &text) { sent.append(text); });
        const auto userLines = [&] { return hud.findChildren<QLabel *>(QStringLiteral("hudUserLine")).size(); };
        input->setText(QStringLiteral("第一句"));
        key(input, Qt::Key_Return);
        hud.setAgentStreaming(true);
        pump();
        const int lines = userLines();
        check(sent == QStringList{QStringLiteral("第一句")} && hud.agentState() == State::Thinking,
              "U3 回车守卫前提：第一句发出，进入 Thinking", sent.join('|'));
        input->setText(QStringLiteral("再来一次"));
        key(input, Qt::Key_Return);
        pump();
        check(sent.size() == 1 && input->text() == QStringLiteral("再来一次") && userLines() == lines,
              "U3 回车守卫：正在想时回车不发送、字留在输入框、没有新气泡",
              QStringLiteral("%1 / %2 / %3").arg(sent.size()).arg(input->text()).arg(userLines()));
        hud.showApproval(QJsonObject{{QStringLiteral("approvalId"), QStringLiteral("ap")},
                                     {QStringLiteral("play"), QJsonObject{{QStringLiteral("instanceName"), QStringLiteral("ATM10")}}}});
        check(hud.agentState() == State::Confirming, "U3 回车守卫前提：确认卡在场是 Confirming");
        key(input, Qt::Key_Return);
        pump();
        check(sent.size() == 1 && input->text() == QStringLiteral("再来一次") && userLines() == lines,
              "U3 回车守卫：等确认时回车同样不发送、字留着",
              QStringLiteral("%1 / %2 / %3").arg(sent.size()).arg(input->text()).arg(userLines()));
    }

    // ---- #541 U3：「小方」的外形与动效（动效开着量；强制开启，只在可见时跑） ----
    {
        HudWindow hud;
        hud.setInstances(sampleInstances(1), QStringLiteral("inst-0"));
        hud.setAgentConfigured(true);
        placeDefault(hud);
        hud.show();
        pump();
        HudConversation *conv = hud.conversation();
        QWidget *ind = conv->statusIndicator();
        const auto pixelAt = [&](int x, int y) {
            QImage canvas(ind->size(), QImage::Format_ARGB32_Premultiplied);
            canvas.fill(Qt::transparent);
            ind->render(&canvas, QPoint(), QRegion(), QWidget::DrawChildren);
            return canvas.convertToFormat(QImage::Format_ARGB32).pixelColor(x, y);
        };
        const auto findLoop = [&]() -> QVariantAnimation * {
            for (auto *animation : ind->findChildren<QVariantAnimation *>())
                if (animation->loopCount() == -1) return animation;
            return nullptr;
        };
        // 动效关着（截图用）：不起动画，停在 t = 0：身体主色、顶面亮色、眼睛 onPrimary
        conv->beginTurn();
        pump();
        check(ind->isVisible() && findLoop() != nullptr && findLoop()->state() != QAbstractAnimation::Running,
              "U3：动效关着（只给测试截图）时小方不动");
        const Theme::Tokens t = Theme::tokens();
        const QColor accent = Theme::accentShade(Theme::AccentShade::Pure);
        const QColor accentHi(accent.red() + (255 - accent.red()) * 3 / 10, accent.green() + (255 - accent.green()) * 3 / 10,
                              accent.blue() + (255 - accent.blue()) * 3 / 10);
        const QColor body = pixelAt(16, 15), top = pixelAt(16, 4), eye = pixelAt(13, 12);
        check(body.alpha() == 255 && sameColor(body, accent), "U3：小方身体取主题色", rgbText(body) + QStringLiteral(" 应为 ") + rgbText(accent));
        check(top.alpha() == 255 && sameColor(top, accentHi), "U3：小方顶面是主题色混 30% 白", rgbText(top) + QStringLiteral(" 应为 ") + rgbText(accentHi));
        check(eye.alpha() == 255 && sameColor(eye, t.onPrimary), "U3：小方眼睛取 onPrimary", rgbText(eye) + QStringLiteral(" 应为 ") + rgbText(t.onPrimary));
        check(pixelAt(1, 10).alpha() == 0 && pixelAt(30, 10).alpha() == 0, "U3：小方只占中间一块，两侧透明");
        hud.setAgentStreaming(true);
        hud.setAgentStreaming(false);
        pump();
        check(!ind->isVisible(), "U3：（收起，准备开动效再来一遍）");

        Anim::setEnabled(true);
        conv->beginTurn();
        pump();
        QVariantAnimation *loop = findLoop();
        check(ind->isVisible() && loop != nullptr && loop->state() == QAbstractAnimation::Running &&
                  loop->duration() == 2400 && loop->loopCount() == -1 && loop->easingCurve().type() == QEasingCurve::Linear,
              "U3：可见时小方在循环（一周 2400 ms，线性驱动）");
        QVariantAnimation *fade = nullptr;
        for (auto *animation : ind->findChildren<QVariantAnimation *>())
            if (animation != loop) fade = animation;
        check(fade != nullptr && fade->duration() == 120 && ind->graphicsEffect() != nullptr,
              "U3：出现时淡入 120 ms（只动透明度）");
        if (fade != nullptr) {
            fade->setCurrentTime(fade->duration());  // 淡入走完：效果摘掉，之后量到的才是真色
            check(ind->graphicsEffect() == nullptr, "U3：淡入走完后摘掉透明度效果");
        }
        if (loop != nullptr) {
            loop->pause();
            loop->setCurrentTime(0);
            const int onGround = pixelAt(16, 16).alpha();
            loop->setCurrentTime(370);  // 起跳最高点：身体离地 2.5 px，脚下那一行空出来
            const int inAir = pixelAt(16, 16).alpha();
            check(onGround == 255 && inAir < 200, "U3：小方随时间起跳（最高点脚下空出来）", QStringLiteral("%1 -> %2").arg(onGround).arg(inAir));
            const bool eyeAtRest = sameColor(pixelAt(14, 11), t.onPrimary);  // 平视时左眼占 x 12–14，这格在眼外
            loop->setCurrentTime(1100);  // 抬眼：两只眼睛往右上挪 1.2 / 1.0 px，左眼占 x 13.2–15.2
            const QColor looking = pixelAt(14, 11);
            check(!eyeAtRest && sameColor(looking, t.onPrimary), "U3：抬眼时眼睛往右上挪", rgbText(looking));
            loop->resume();
        }
        hud.setAgentStreaming(true);
        hud.setAgentStreaming(false);
        pump();
        check(!ind->isVisible() && loop != nullptr && loop->state() == QAbstractAnimation::Stopped,
              "U3：指示器收起后动画停掉（闲着不占 CPU）");
        Anim::setEnabled(false);
    }

    // ---- #315：任务做完后对话浮层自动收起（启动成功 / 跑过工具 / 取消安装；悬停暂停；新内容重计时；纯聊天/失败/待登录不收） ----
    {
        using State = HudAgentState;
        const auto msg = [](const QString &id, bool user, const QString &content) {
            AgentView::Message m;
            m.id = id;
            m.user = user;
            m.content = content;
            return m;
        };
        HudWindow hud;
        hud.setInstances(sampleInstances(1), QStringLiteral("inst-0"));
        hud.setAgentConfigured(true);
        placeDefault(hud);
        hud.show();
        pump();
        HudConversation *conv = hud.conversation();
        auto *input = hud.findChild<QLineEdit *>(QStringLiteral("hudInput"));
        QWidget *panel = hud.belowPanel();
        check(conv != nullptr && input != nullptr && panel != nullptr, "315：夹具齐全");
        if (conv == nullptr || input == nullptr || panel == nullptr) return 1;

        check(hud.launchAutoCollapseMs() == 1500 && hud.taskAutoCollapseMs() == 4000,
              "315：默认停留时长为启动 1500 ms、其余 4000 ms",
              QStringLiteral("%1 / %2").arg(hud.launchAutoCollapseMs()).arg(hud.taskAutoCollapseMs()));
        constexpr int kLaunchMs = 180;
        constexpr int kTaskMs = 320;
        hud.setAutoCollapseMs(kLaunchMs, kTaskMs);
        conv->setStatusHoldMs(0);

        const auto submit = [&](const QString &text) {
            input->setText(text);
            key(input, Qt::Key_Return);
            pump();
        };

        // 1. 启动成功：过 launchMs 后自动收起
        submit(QStringLiteral("启动实例 0"));
        hud.showAgentMessage(msg(QStringLiteral("u-launch"), true, QStringLiteral("启动实例 0")));
        hud.setLaunchProgress(QStringLiteral("实例 0"), QStringLiteral("启动中"), -1);
        hud.setLaunchResult(true);
        pump();
        check(hud.agentState() == State::Done && panel->isVisible() && !hud.isConversationCollapsed(),
              "315：启动成功当下浮层仍在");
        waitMs(kLaunchMs + 100);
        pump();
        check(!panel->isVisible() && hud.isConversationCollapsed(), "315：启动成功安静满 N 后浮层自动收起");

        // 1b. 启动先成、智能体还在流式补收尾句：流式未结束前不先收起（避免先收又被顶开），收流后才开始计时
        submit(QStringLiteral("再启动一次"));
        hud.setAgentStreaming(true);
        hud.showAgentMessage(msg(QStringLiteral("u-race"), true, QStringLiteral("再启动一次")));
        hud.showToolStatus(QStringLiteral("启动实例…"), true);
        hud.setLaunchProgress(QStringLiteral("实例 0"), QString(), -1);
        hud.setLaunchResult(true);
        pump();
        waitMs(kLaunchMs + 100);
        pump();
        check(panel->isVisible() && !hud.isConversationCollapsed(),
              "315：启动先成但智能体尚未收流时不提前收起");
        hud.showAgentMessage(msg(QStringLiteral("a-race"), false, QStringLiteral("已为你启动实例 0。")));
        hud.setAgentStreaming(false);
        pump();
        check(panel->isVisible(), "315：智能体收尾消息到达并收流当下仍在");
        waitMs(kLaunchMs + 100);
        pump();
        check(!panel->isVisible() && hud.isConversationCollapsed(), "315：收流后安静满 N 收起");

        // 2. Failed 不自动收起
        submit(QStringLiteral("装一个"));
        hud.setInstallProgress(QStringLiteral("A"), QString(), 10);
        hud.showAgentFailure(QStringLiteral("下载失败"));
        pump();
        waitMs(kTaskMs + 120);
        pump();
        check(hud.agentState() == State::Failed && panel->isVisible() && !hud.isConversationCollapsed(),
              "315：Failed 不自动收起");

        // 启动失败同样不自动收起
        submit(QStringLiteral("启动它"));
        hud.setLaunchProgress(QStringLiteral("A"), QString(), -1);
        hud.setLaunchResult(false, QStringLiteral("找不到 Java"));
        pump();
        waitMs(kTaskMs + 120);
        pump();
        check(hud.agentState() == State::Failed && panel->isVisible() && !hud.isConversationCollapsed(),
              "315：启动失败不自动收起");

        // 3. 装好待登录不自动收起（即使后续有跑过工具的回合，登录行在场也不收起）
        submit(QStringLiteral("装 ATM10"));
        hud.setInstallProgress(QStringLiteral("ATM10"), QString(), 99);
        hud.setLaunchNeedsLogin(QStringLiteral("ATM10"));
        pump();
        waitMs(kTaskMs + 120);
        pump();
        check(hud.agentState() == State::Done && panel->isVisible() && !hud.isConversationCollapsed(),
              "315：装好待登录不自动收起");
        submit(QStringLiteral("改一下配置"));
        hud.setAgentStreaming(true);
        hud.showToolStatus(QStringLiteral("写入文件…"), true);
        hud.showToolStatus(QString());
        hud.showAgentMessage(msg(QStringLiteral("a-login-tool"), false, QStringLiteral("已更新配置。")));
        hud.setAgentStreaming(false);
        pump();
        waitMs(kTaskMs + 120);
        pump();
        check(panel->isVisible() && !hud.isConversationCollapsed(),
              "315：待登录行仍在场时跑过写入工具也不自动收起");
        hud.clearLaunchNeedsLogin();
        pump();

        // 4. 纯聊天（没跑工具）与只跑过只读工具不自动收起；跑过写入工具的正常结束会收起
        submit(QStringLiteral("你好"));
        hud.setAgentStreaming(true);
        hud.showAgentMessage(msg(QStringLiteral("u-chat"), true, QStringLiteral("你好")));
        hud.showAgentMessage(msg(QStringLiteral("a-chat"), false, QStringLiteral("你好，有什么想玩的？")));
        hud.setAgentStreaming(false);
        pump();
        waitMs(kTaskMs + 120);
        pump();
        check(hud.agentState() == State::Asking && !conv->usedTool() && panel->isVisible() &&
                  !hud.isConversationCollapsed(),
              "315：纯聊天回答（未跑工具）不自动收起");

        submit(QStringLiteral("ATM10 最新版是多少"));
        hud.setAgentStreaming(true);
        hud.showAgentMessage(msg(QStringLiteral("u-readonly"), true, QStringLiteral("ATM10 最新版是多少")));
        hud.showToolStatus(QStringLiteral("查看整合包版本…"), false);
        hud.showToolStatus(QString());
        hud.showAgentMessage(msg(QStringLiteral("a-readonly"), false, QStringLiteral("最新版是 8.6。")));
        hud.setAgentStreaming(false);
        pump();
        waitMs(kTaskMs + 120);
        pump();
        check(hud.agentState() == State::Asking && !conv->usedTool() && panel->isVisible() &&
                  !hud.isConversationCollapsed(),
              "315：只跑过只读工具的 Asking 不自动收起");

        submit(QStringLiteral("帮我改个配置"));
        hud.setAgentStreaming(true);
        hud.showAgentMessage(msg(QStringLiteral("u-tool"), true, QStringLiteral("帮我改个配置")));
        hud.showToolStatus(QStringLiteral("写入文件…"), true);
        hud.showToolStatus(QString());
        hud.showAgentMessage(msg(QStringLiteral("a-tool"), false, QStringLiteral("已修改完成。")));
        hud.setAgentStreaming(false);
        pump();
        waitMs(kLaunchMs);  // 比启动时长久，但未满任务时长
        pump();
        check(hud.agentState() == State::Asking && conv->usedTool() && panel->isVisible() &&
                  !hud.isConversationCollapsed(),
              "315：跑过写入工具的回答未满任务时长时不提前收起");
        waitMs(kTaskMs);
        pump();
        check(!panel->isVisible() && hud.isConversationCollapsed(),
              "315：跑过写入工具的 Asking 安静满 N 后自动收起");

        // 5. 已取消安装（Cancelled）自动收起
        submit(QStringLiteral("装一个整合包"));
        hud.setInstallProgress(QStringLiteral("A"), QString(), 20);
        hud.setInstallCancelled();
        pump();
        check(hud.agentState() == State::Cancelled && panel->isVisible(), "315：取消安装当下浮层仍在");
        waitMs(kTaskMs + 120);
        pump();
        check(!panel->isVisible() && hud.isConversationCollapsed(), "315：取消安装安静满 N 后自动收起");

        // 6. 停留期间来新内容会从头重新计时
        submit(QStringLiteral("再启动"));
        hud.showAgentMessage(msg(QStringLiteral("u-reset"), true, QStringLiteral("再启动")));
        hud.setLaunchProgress(QStringLiteral("实例 0"), QString(), -1);
        hud.setLaunchResult(true);
        pump();
        waitMs(kLaunchMs * 2 / 3);
        hud.showAgentMessage(msg(QStringLiteral("a-reset"), false, QStringLiteral("实例 0 已启动。")));
        pump();
        waitMs(kLaunchMs * 2 / 3);
        pump();
        check(panel->isVisible() && !hud.isConversationCollapsed(),
              "315：停留期间来新内容后从头计时（总时长已超 N 但距新内容未满 N 仍展开）");
        waitMs(kLaunchMs);
        pump();
        check(!panel->isVisible() && hud.isConversationCollapsed(),
              "315：新内容之后安静满 N 收起");

        // 7. 鼠标停在浮层上暂停计时，移开后重新计时
        submit(QStringLiteral("悬停测试"));
        hud.showAgentMessage(msg(QStringLiteral("u-hover"), true, QStringLiteral("悬停测试")));
        hud.setLaunchProgress(QStringLiteral("实例 0"), QString(), -1);
        hud.setLaunchResult(true);
        pump();
        {
            const QPointF local(10, 10);
            const QPointF global = panel->mapToGlobal(local);
            QEnterEvent enter(local, local, global);
            QApplication::sendEvent(panel, &enter);
        }
        waitMs(kLaunchMs + 120);
        pump();
        check(panel->isVisible() && !hud.isConversationCollapsed(),
              "315：鼠标停在浮层上时暂停计时，不会收起");
        {
            QEvent leave(QEvent::Leave);
            QApplication::sendEvent(panel, &leave);
        }
        waitMs(kLaunchMs / 2);
        pump();
        check(panel->isVisible() && !hud.isConversationCollapsed(),
              "315：鼠标移开后重新计时（未满 N 仍在）");
        waitMs(kLaunchMs + 80);
        pump();
        check(!panel->isVisible() && hud.isConversationCollapsed(),
              "315：鼠标移开并安静满 N 后收起");

        // 8. 收起后只打字不展开，提交新的一句才展开；来新内容也会展开
        input->setText(QStringLiteral("只打字不回车"));
        pump();
        check(!panel->isVisible() && hud.isConversationCollapsed(),
              "315：收起后只打字不展开");
        key(input, Qt::Key_Return);
        pump();
        check(panel->isVisible() && !hud.isConversationCollapsed() && hud.agentState() == State::Thinking,
              "315：收起后提交新的一句会展开");
        hud.setAgentStreaming(true);
        hud.showToolStatus(QStringLiteral("写入文件…"), true);
        hud.showAgentMessage(msg(QStringLiteral("a-reopen"), false, QStringLiteral("完成。")));
        hud.setAgentStreaming(false);
        pump();
        waitMs(kTaskMs + 120);
        pump();
        check(!panel->isVisible() && hud.isConversationCollapsed(), "315：再次自动收起");
        hud.showAgentMessage(msg(QStringLiteral("a-reopen2"), false, QStringLiteral("补充一句。")));
        pump();
        check(panel->isVisible() && !hud.isConversationCollapsed(), "315：收起后来新内容会展开");
        // Esc 逻辑不变：停留期按 Esc 立刻收起
        key(input, Qt::Key_Escape);
        pump();
        check(!panel->isVisible() && hud.isConversationCollapsed(), "315：Esc 立刻收起浮层");
    }

    // ---- 浮层里几行淡字实际画成次要字色：要挂上应用样式表才量得出（产品里一直挂着）。放最后，免得影响上面各块 ----
    {
        // 照截图工具的顺序：HUD 先建好，之后换过几次主题才露面（暮色雪山 → 冰川碧湖 → 暮色雪山）。
        app.setStyle(Theme::createStyle());
        const auto applyPreset = [&app](const QString &id) {
            Theme::setSpec(Theme::presetSpec(id));
            Theme::apply(app);
        };
        applyPreset(QStringLiteral("dark"));
        HudWindow hud;
        hud.setInstances(sampleInstances(1), QStringLiteral("inst-0"));
        hud.setAgentConfigured(true);
        placeDefault(hud);
        pump();
        applyPreset(QStringLiteral("emerald"));
        pump();
        applyPreset(QStringLiteral("dark"));
        pump();
        hud.show();
        pump();
        HudConversation *conv = hud.conversation();
        const Theme::Tokens t = Theme::tokens();
        const auto inkCheck = [&](QWidget *w, const QColor &want, const QColor &notWant, const QString &what) {
            const QColor ink = w != nullptr ? inkOf(w) : QColor();
            check(w != nullptr && sameColor(ink, want) && !sameColor(ink, notWant), what,
                  rgbText(ink) + QStringLiteral(" 应为 ") + rgbText(want));
        };
        conv->beginTurn();
        hud.setAgentStreaming(true);
        AgentView::Message user;
        user.id = QStringLiteral("u");
        user.user = true;
        user.content = QStringLiteral("装一个整合包");
        hud.showAgentMessage(user);
        hud.showToolStatus(QStringLiteral("搜索整合包"));
        pump();
        inkCheck(conv->findChild<QLabel *>(QStringLiteral("hudUserLine")), t.text, t.secondary, QStringLiteral("对话正文仍是正文色"));
        // 换主题之后，联网时小方旁那句仍是次要字色。
        conv->setStatusHoldMs(0);
        hud.showToolStatus(QStringLiteral("正在读取 mcmod.cn"), false, true);
        pump();
        inkCheck(conv->statusLine(), t.secondary, t.text, QStringLiteral("联网状态画成次要字色"));
        // Qt 6.8 重新套用样式时，隐藏过的标签可能恢复成应用默认的 WindowText。
        const QPalette savedStatusPalette = conv->statusLine()->palette();
        QPalette restored = savedStatusPalette;
        restored.setColor(QPalette::WindowText, t.text);
        conv->statusLine()->setPalette(restored);
        inkCheck(conv->statusLine(), t.secondary, t.text, QStringLiteral("恢复默认正文色后，联网状态仍使用次要字色"));
        conv->statusLine()->setPalette(savedStatusPalette);
        conv->markStopRequested();
        hud.setAgentStreaming(false);
        hud.showNotice(QCoreApplication::translate("AgentController", "已停止生成，已保留收到的部分。"));
        pump();
        inkCheck(conv->endLine(), t.secondary, t.text, QStringLiteral("停止后的提示画成次要字色"));
        conv->beginTurn();
        hud.setInstallProgress(QStringLiteral("A"), QStringLiteral("下载模组 (37/212)"), 42);
        pump();
        inkCheck(conv->findChild<QLabel *>(QStringLiteral("hudProgressStep")), t.secondary, t.text,
                 QStringLiteral("进度副行画成次要字色"));
        inkCheck(conv->findChild<QLabel *>(QStringLiteral("hudProgressTitle")), t.text, t.secondary,
                 QStringLiteral("进度标题是正文色"));
        // 淡字靠样式表的次要字规则取色：只写调色板时，真窗口样张里工具行画成了正文色。
        const QByteArray role = Theme::textRolePropertyName().toUtf8();
        const auto secondaryRole = [&](QWidget *w) {
            return w != nullptr && w->property(role.constData()).toString() == Theme::secondaryTextRoleValue();
        };
        check(secondaryRole(conv->endLine()) &&
                  secondaryRole(conv->findChild<QLabel *>(QStringLiteral("hudProgressStep"))),
              "提示行与进度副行挂次要字角色");
        hud.showAgentFailure(QStringLiteral("下载失败：网络超时"));
        pump();
        check(!secondaryRole(conv->endLine()), "失败那行摘掉次要字角色");
        inkCheck(conv->endLine(), Theme::textTone(t.dangerInk, t.danger), t.secondary, QStringLiteral("失败那行画成危险色"));
        conv->beginTurn();
        hud.setInstallProgress(QStringLiteral("A"), QString(), 5);
        hud.setInstallCancelled();
        pump();
        check(secondaryRole(conv->endLine()), "失败之后再来「已取消安装。」：换回次要字角色");
        inkCheck(conv->endLine(), t.secondary, t.text, QStringLiteral("「已取消安装。」画成次要字色"));

        // ---- 实例弹层键盘回车选中后焦点交回输入框：不画键盘焦点框；只有 Tab / Shift+Tab 才画 ----
        {
            hud.hide();
            pump();
            HudWindow focusHud;
            focusHud.setInstances(sampleInstances(4), QStringLiteral("inst-0"));
            focusHud.setAgentConfigured(false);
            placeDefault(focusHud);
            focusHud.show();
            focusHud.activateWindow();
            pump();
            auto *edit = focusHud.findChild<QLineEdit *>(QStringLiteral("hudInput"));
            auto *chip = focusHud.findChild<QAbstractButton *>(QStringLiteral("hudInstanceChip"));
            QWidget *popup = focusHud.instancePopup();
            const auto topBorderBand = [](const QImage &img) {
                return img.copy(img.width() / 5, 0, img.width() * 3 / 5, 3);
            };
            if (edit != nullptr && chip != nullptr && popup != nullptr) {
                leftClick(edit);
                edit->setFocus(Qt::MouseFocusReason);
                pump();
                const QImage mouseFocused = edit->grab().toImage();
                check(edit->hasFocus() && !edit->property("wtfmlKeyboardFocus").toBool(),
                      "焦点框：鼠标点进输入框不挂键盘焦点属性");

                // 点实例图标打开弹层 → ↑ + Enter 选中切换实例 → 弹层关闭焦点回到输入框
                leftClick(chip);
                pump();
                check(focusHud.isListExpanded(), "焦点框：点实例图标打开弹层");
                key(popup, Qt::Key_Up);
                key(popup, Qt::Key_Return);
                pump();
                // 离屏平台下 Qt::Popup 关闭后不会自动重新激活父窗，这里按 Windows 真窗顺序重新激活并交回焦点。
                focusHud.activateWindow();
                if (!edit->hasFocus()) edit->setFocus(Qt::PopupFocusReason);
                pump();
                const QImage afterPopupEnter = edit->grab().toImage();
                check(!focusHud.isListExpanded() && focusHud.currentInstanceId() == QStringLiteral("inst-1"),
                      "焦点框：弹层 ↑ 回车选中切换实例并收起");
                check(edit->hasFocus() && !edit->property("wtfmlKeyboardFocus").toBool() &&
                          topBorderBand(afterPopupEnter) == topBorderBand(mouseFocused),
                      "焦点框：弹层键盘回车选中后交回输入框不画焦点框（像素与鼠标聚焦一致）");

                for (const Qt::FocusReason reason :
                     {Qt::PopupFocusReason, Qt::ActiveWindowFocusReason, Qt::OtherFocusReason}) {
                    edit->clearFocus();
                    pump();
                    focusHud.activateWindow();
                    edit->setFocus(reason);
                    QFocusEvent back(QEvent::FocusIn, reason);
                    QApplication::sendEvent(edit, &back);
                    pump();
                    check(edit->hasFocus() && !edit->property("wtfmlKeyboardFocus").toBool() &&
                              topBorderBand(edit->grab().toImage()) == topBorderBand(mouseFocused),
                          "焦点框：Popup / ActiveWindow / Other 交回焦点一律不画框",
                          QString::number(int(reason)));
                }

                // 本地搜索结果收起后输入框也不画框
                edit->setText(QStringLiteral("实例 2"));
                pump();
                key(edit, Qt::Key_Return);
                pump();
                focusHud.activateWindow();
                pump();
                check(edit->hasFocus() && !edit->property("wtfmlKeyboardFocus").toBool() &&
                          topBorderBand(edit->grab().toImage()) == topBorderBand(mouseFocused),
                      "焦点框：本地搜索回车选中收起后输入框不画框");

                // 正面对照：窗口已激活时，Tab 到达输入框照旧画焦点框
                edit->clearFocus();
                focusHud.activateWindow();
                pump();
                QKeyEvent tabKey(QEvent::KeyPress, Qt::Key_Tab, Qt::NoModifier);
                QApplication::sendEvent(&focusHud, &tabKey);
                edit->setFocus(Qt::TabFocusReason);
                pump();
                const QImage afterTab = edit->grab().toImage();
                const bool tabProp = edit->property("wtfmlKeyboardFocus").toBool();
                const bool tabDiff = topBorderBand(afterTab) != topBorderBand(mouseFocused);
                check(edit->hasFocus() && tabProp && tabDiff,
                      "焦点框：Tab 导航到达输入框时照旧画焦点框（正面对照）",
                      QStringLiteral("focus=%1 prop=%2 diff=%3").arg(edit->hasFocus()).arg(tabProp).arg(tabDiff));
            } else {
                check(false, "焦点框：找到 hudInput / hudInstanceChip / popup");
            }
        }
    }

    // ---- 4. 本地搜索认实际游戏版本 / 加载器版本 / 目录名，不只显示名（#336） ----
    {
        HudWindow hud;
        hud.setInstances(
            {{QStringLiteral("merged"), QStringLiteral("老整合包"), QStringLiteral("Fabric"), QIcon(),
              QStringLiteral("老整合包 老整合包-1.7.10 1.7.10 Fabric 0.16.9 tf-魔改实例")},
             {QStringLiteral("other"), QStringLiteral("测试世界"), QStringLiteral("原版 1.20.1"),
              QIcon(), QStringLiteral("测试世界 1.20.1 原版")}},
            QStringLiteral("merged"));
        hud.setAgentConfigured(false);
        placeDefault(hud);
        hud.show();
        pump();
        auto *input = hud.findChild<QLineEdit *>(QStringLiteral("hudInput"));
        const auto resultRows = [&hud] {
            QStringList ids;
            for (auto *row : hud.findChildren<QAbstractButton *>(QStringLiteral("hudLocalSearchRow")))
                if (row->parentWidget() != nullptr && !row->isHidden())
                    ids.append(row->property("hudInstanceId").toString());
            return ids;
        };
        if (input != nullptr) {
            input->setText(QStringLiteral("1.7.10"));
            pump();
            check(resultRows() == QStringList{QStringLiteral("merged")},
                  "★ 未配置：HUD 本地搜索认实际游戏版本（显示名里没有 1.7.10）",
                  resultRows().join(QLatin1Char('|')));
            input->setText(QStringLiteral("0.16.9"));
            pump();
            check(resultRows() == QStringList{QStringLiteral("merged")},
                  "★ 未配置：HUD 本地搜索认加载器版本", resultRows().join(QLatin1Char('|')));
            input->setText(QStringLiteral("tf-魔改"));
            pump();
            check(resultRows() == QStringList{QStringLiteral("merged")},
                  "★ 未配置：HUD 本地搜索认实例目录名", resultRows().join(QLatin1Char('|')));
            input->setText(QStringLiteral("1.20.1"));
            pump();
            check(resultRows() == QStringList{QStringLiteral("other")},
                  "未配置：别的实例照旧按显示名 / 副标题命中", resultRows().join(QLatin1Char('|')));
        } else {
            check(false, "未配置：HUD 输入框找得到（#336 那几条的前提）");
        }
    }

    // ---- 回归：HUD 对话浮层在流式更新期间向上滚轮不回弹、不被拉回底部 ----
    {
        const bool prevAnim = Anim::enabled();
        Anim::setEnabled(false);
        HudWindow hud;
        hud.setInstances(sampleInstances(1), QStringLiteral("inst-0"));
        hud.setAgentConfigured(true);
        placeDefault(hud);
        hud.show();
        pump();
        HudConversation *conv = hud.conversation();
        QScrollArea *scroll = conv != nullptr ? conv->scrollArea() : nullptr;
        QScrollBar *bar = scroll != nullptr ? scroll->verticalScrollBar() : nullptr;
        check(conv != nullptr && scroll != nullptr && bar != nullptr,
              "HUD 滚动回归：找得到对话滚动区");
        if (conv != nullptr && scroll != nullptr && bar != nullptr) {
            const auto msg = [](const QString &id, bool user, const QString &content,
                                AgentView::MessageStatus status) {
                AgentView::Message m;
                m.id = id;
                m.user = user;
                m.content = content;
                m.status = status;
                return m;
            };
            conv->beginTurn();
            QString text;
            for (int i = 0; i < 40; ++i) {
                text += QStringLiteral("第 %1 行助手输出用于撑满 HUD 对话滚动区。\n").arg(i);
            }
            hud.setAgentStreaming(true);
            hud.showAgentMessage(msg(QStringLiteral("hud-scroll-a"), false, text,
                                     AgentView::MessageStatus::Streaming));
            for (int i = 0; i < 20 && bar->maximum() <= 0; ++i) pump();
            check(bar->maximum() > 0 && bar->value() == bar->maximum(),
                  "HUD 滚动回归：长回复后可以滚动且贴在底部",
                  QStringLiteral("%1/%2").arg(bar->value()).arg(bar->maximum()));

            Anim::setEnabled(true);
            QWidget *viewport = scroll->viewport();
            const QPointF center(viewport->width() / 2.0, viewport->height() / 2.0);
            const int startBottom = bar->maximum();
            int lastValue = bar->value();
            bool rebounded = false;
            QWheelEvent wheelUp(center, viewport->mapToGlobal(center), QPoint(), QPoint(0, 120),
                                Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase, false);
            QApplication::sendEvent(viewport, &wheelUp);
            for (int step = 0; step < 10; ++step) {
                text += QStringLiteral("流式新行 %1 用于验证上滚时不抢回底部。\n").arg(step);
                hud.showAgentMessage(msg(QStringLiteral("hud-scroll-a"), false, text,
                                         AgentView::MessageStatus::Streaming));
                QElapsedTimer wait;
                wait.start();
                while (wait.elapsed() < 25) {
                    QApplication::processEvents(QEventLoop::AllEvents, 5);
                    const int v = bar->value();
                    if (v > lastValue) rebounded = true;
                    lastValue = v;
                }
            }
            check(!rebounded && bar->value() < startBottom,
                  "HUD 滚动回归：流式更新时向上滚轮单调上移不回弹",
                  QStringLiteral("start=%1 final=%2 max=%3 rebounded=%4")
                      .arg(startBottom)
                      .arg(bar->value())
                      .arg(bar->maximum())
                      .arg(rebounded ? 1 : 0));
        }
        Anim::setEnabled(prevAnim);
    }

    // ---- 开发用样张：只在设了 WTFML_HUD_SHOT_DIR 时存图（不进断言路径、不进启动器）。浮层里只有用户一句和小方，深 / 浅各一张 ----
    if (const QString shotDir = qEnvironmentVariable("WTFML_HUD_SHOT_DIR"); !shotDir.isEmpty()) {
        // 离屏平台没有中文字体，样张里的汉字会是方框：借系统的微软雅黑画。
        const int fontId = QFontDatabase::addApplicationFont(QStringLiteral("C:/Windows/Fonts/msyh.ttc"));
        const QStringList families = fontId >= 0 ? QFontDatabase::applicationFontFamilies(fontId) : QStringList();
        if (!families.isEmpty()) QApplication::setFont(QFont(families.first()));
        for (const QString &preset : {QStringLiteral("dark"), QStringLiteral("emerald")}) {
            Theme::setSpec(Theme::presetSpec(preset));
            Theme::apply(app);
            HudWindow hud;
            hud.setInstances(sampleInstances(1), QStringLiteral("inst-0"));
            hud.setAgentConfigured(true);
            placeDefault(hud);
            hud.show();
            pump();
            AgentView::Message user;
            user.id = QStringLiteral("u");
            user.user = true;
            user.content = QStringLiteral("我想玩 ATM10");
            hud.conversation()->beginTurn();  // 照产品顺序：先开一轮（会清掉上一段），用户那句随后到
            hud.showAgentMessage(user);
            pump();
            QWidget *ind = hud.conversation()->statusIndicator();
            for (auto *animation : ind->findChildren<QVariantAnimation *>())
                if (animation->loopCount() == -1) animation->setCurrentTime(1100);  // 抬眼那一帧：眼睛睁着，往右上看
            pump();
            const QString tag = preset == QStringLiteral("dark") ? QStringLiteral("dark") : QStringLiteral("light");
            hud.belowPanel()->grab().save(QDir(shotDir).filePath(QStringLiteral("thinking-%1.png").arg(tag)));
            hud.grab().save(QDir(shotDir).filePath(QStringLiteral("bar-%1.png").arg(tag)));
            ind->grab().scaled(ind->size() * 8, Qt::KeepAspectRatio, Qt::FastTransformation)
                .save(QDir(shotDir).filePath(QStringLiteral("cube-%1-8x.png").arg(tag)));
        }
    }

    return 0;
}
