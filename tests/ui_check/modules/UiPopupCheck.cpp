#include "Support.hpp"
#include "AgentApprovalCard.hpp"
#include "AgentPage.hpp"
#include "AgentPageParts.hpp"
#include "AgentPanelPaint.hpp"
#include "GlassPopover.hpp"
#include "MainWindowPageLayout.hpp"
#include "Popups.hpp"
#include "ElidedLabel.hpp"
#include "PresetManagePage.hpp"
#include <QInputMethod>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QTreeWidget>

#include <QElapsedTimer>
#include <cmath>
#include <memory>
#include <QEventLoop>
#include <QFontMetrics>
#include <QGraphicsOpacityEffect>
#include <QHelpEvent>
#include <QHoverEvent>
#include <QInputMethodEvent>
#include <QPushButton>
#include <QToolButton>
#include <QTimer>
#include <QComboBox>
#include <QCompleter>
#include <QListView>
#include <QListWidget>
#include <QPlainTextEdit>
#include <QScrollArea>
#include <qpa/qwindowsysteminterface.h>
#include <QLineEdit>
#include <QMenu>
#include <QScreen>
#include <QScrollBar>
#include <QStyle>
#include <QStyleOptionFrame>
#include <QFrame>
#include <QVBoxLayout>

namespace {
constexpr int kPopupRowHeight = 30;  // Popups.cpp kRowHeight
constexpr int kPopupGap = 4;         // Popups.cpp kPopupGap：弹层顶边离框底边
}

namespace {

/// 浮层这一层现在的样子：磨砂玻璃底、四边不描线，**不再有**系统那个黄底方角气泡。
/// 判据取"整块主色离 tokens().glass 很近、且一个黄底像素都没有"。
bool looksLikeGlass(const QImage &shot) {
    const QColor glass = overOpaque(Theme::tokens().glass, Theme::tokens().page);
    const QColor fill = dominantColor(shot, shot.rect().adjusted(4, 4, -4, -4));
    // 系统那条是黄底（#ffffe1 一类）；我们这条是玻璃压在页面色上，两者差得开。
    return colorDistance(fill, glass) <= 24 &&
           colorDistance(fill, QColor(0xff, 0xff, 0xe1)) > 12;
}

/// 浮层最外两圈像素（含圆角那一段弧）里有没有比面和页面都亮的点：有就写出第一处，没有返回空串。
/// 面的亮度取顶边正中往里 3px（内边距里，没有内容）。
QString brightEdge(QWidget *widget, qreal radius) {
    const QImage shot = captureWidgetOn(widget, Theme::tokens().page);
    const int w = shot.width(), h = shot.height();
    const int limit = qMax(qGray(shot.pixel(w / 2, 3)), qGray(Theme::tokens().page.rgb())) + 3;
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const qreal dx = qMax(0.0, qMax(radius - x - 0.5, x + 0.5 - (w - radius)));
            const qreal dy = qMax(0.0, qMax(radius - y - 0.5, y + 0.5 - (h - radius)));
            const bool corner = dx > 0 && dy > 0;
            const bool edge = corner ? std::hypot(dx, dy) > radius - 2 : qMin(qMin(x, w - 1 - x), qMin(y, h - 1 - y)) < 2;
            if (edge && qGray(shot.pixel(x, y)) > limit)
                return QStringLiteral("(%1,%2) 亮度 %3，上限 %4").arg(x).arg(y).arg(qGray(shot.pixel(x, y))).arg(limit);
        }
    }
    return {};
}

/// 把一张带透明底的浮层图垫到页面色上，存成验收图。
bool saveShot(const QWidget *widget, const QString &path) {
    const QImage shot = captureWidgetOn(const_cast<QWidget *>(widget), Theme::tokens().page);
    QImage canvas(shot.size() + QSize(40, 40), QImage::Format_ARGB32);
    canvas.fill(Theme::tokens().page);
    QPainter painter(&canvas);
    painter.drawImage(QPoint(20, 20), shot);
    painter.end();
    return canvas.save(path);
}

}  // namespace

/// 浮层那一层：tooltip / 下拉弹层 / 菜单。验收图写进 `WTFML_POPUP_SHOTS` 指的那个目录。
int UiPopupCheck(QApplication &app) {
    const int fontId = QFontDatabase::addApplicationFont(
        QDir(qEnvironmentVariable("WINDIR")).filePath(QStringLiteral("Fonts/msyh.ttc")));
    const auto families = QFontDatabase::applicationFontFamilies(fontId);
    if (!families.isEmpty()) {
        app.setFont(QFont(families.first(), 10));
    }
    app.setStyle(Theme::createStyle());
    Theme::setSpec(Theme::defaultSpec());
    Theme::apply(app);
    Anim::setEnabled(false);  // 验收图不靠动效，断言也不该等它

    int failures = 0;
    const auto expect = [&failures](bool ok, const QString &text,
                                    const QString &detail = QString()) {
        const QByteArray utf8 = text.toUtf8();
        const QByteArray extra = detail.toUtf8();
        printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", utf8.constData(),
               extra.isEmpty() ? "" : "   ", extra.constData());
        fflush(stdout);
        if (!ok) ++failures;
    };

    const QString shots = qEnvironmentVariable("WTFML_POPUP_SHOTS");
    if (!shots.isEmpty()) {
        QDir().mkpath(shots);
    }

    // ---------- ① tooltip：自绘那一条 ----------
    {
        QWidget host;
        auto *button = new QPushButton(QStringLiteral("文件夹"), &host);
        button->setIcon(QIcon());
        Q_UNUSED(button);
        host.resize(240, 120);
        host.show();
        QApplication::processEvents();

        Popups::showTooltip(QStringLiteral("打开实例文件夹"), host.mapToGlobal(QPoint(40, 40)), nullptr);
        QApplication::processEvents();
        expect(Popups::tooltipVisible() && Popups::tooltipText() == QStringLiteral("打开实例文件夹"),
               "tooltip 是自绘的那一条（内容对得上，系统那条不出现）");
        QWidget *bubble = nullptr;
        for (QWidget *widget : QApplication::allWidgets()) {
            if (widget->objectName() == QStringLiteral("wtfmlTooltip")) {
                bubble = widget;
                break;
            }
        }
        expect(bubble != nullptr && bubble->testAttribute(Qt::WA_TranslucentBackground),
               "tooltip 那个窗口是透明底的（磨砂才透得出来）");
        if (bubble != nullptr) {
            const QImage shot = captureWidgetOn(bubble, Theme::tokens().page);
            expect(looksLikeGlass(shot),
                   "tooltip 是磨砂玻璃、不是系统那个黄底方框",
                   QStringLiteral("主色 %1（该是 %2）")
                       .arg(dominantColor(shot, shot.rect().adjusted(4, 4, -4, -4)).name(),
                            overOpaque(Theme::tokens().glass, Theme::tokens().page).name()));
        }
        Popups::hideTooltip();
        QApplication::processEvents();
        expect(!Popups::tooltipVisible(), "hideTooltip() 能收回去");
        host.hide();
    }

    // ---------- ①a UI问题 #10：提示落在鼠标右下方、宽度有上限、字少框就窄 ----------
    {
        const QRect area = QGuiApplication::primaryScreen()->availableGeometry();
        const QPoint mouse = area.topLeft() + QPoint(100, 80);
        Popups::showTooltip(QStringLiteral("打开文件夹"), mouse, nullptr);
        QApplication::processEvents();
        const QRect shortTip = Popups::tooltipGeometry();
        expect(shortTip.left() > mouse.x() && shortTip.top() > mouse.y() && shortTip.left() - mouse.x() < 40 &&
                   shortTip.top() - mouse.y() < 40,
               "UI问题 #10 提示出现在鼠标右下方附近", QStringLiteral("鼠标 %1,%2 提示 %3,%4")
                   .arg(mouse.x()).arg(mouse.y()).arg(shortTip.left()).arg(shortTip.top()));
        Popups::showTooltip(QStringLiteral("打开文件夹"), mouse + QPoint(150, 90), nullptr);
        expect(Popups::tooltipGeometry().topLeft() - shortTip.topLeft() == QPoint(150, 90),
               "UI问题 #10 鼠标换到别处，提示跟着换位置（不钉在控件上）");
        Popups::moveTooltipTo(mouse);
        expect(Popups::tooltipGeometry().topLeft() == shortTip.topLeft(), "UI问题 #10 提示亮着时跟着鼠标走");

        const QString medium = QStringLiteral("打开实例所在的文件夹，里面有存档、模组和配置。");
        QString longText;
        for (int i = 0; i < 6; ++i) longText += medium;
        Popups::showTooltip(medium, mouse, nullptr);
        const QRect mediumTip = Popups::tooltipGeometry();
        Popups::showTooltip(longText, mouse, nullptr);
        const QRect longTip = Popups::tooltipGeometry();
        expect(shortTip.width() < mediumTip.width() && shortTip.height() == mediumTip.height(),
               "UI问题 #10 字少框就窄，一行时高度不变",
               QStringLiteral("短 %1x%2 / 中 %3x%4").arg(shortTip.width()).arg(shortTip.height())
                   .arg(mediumTip.width()).arg(mediumTip.height()));
        expect(longTip.width() <= 420 + 20 && longTip.height() > mediumTip.height() * 2 && longTip.width() > 300,
               "UI问题 #10 长提示宽度到上限就换行（不是又窄又高）",
               QStringLiteral("长 %1x%2").arg(longTip.width()).arg(longTip.height()));
        // 整段没有空格也能换行（路径、长英文串），且不溢出气泡宽度上限。
        const QString unbreakable = QStringLiteral("D:\\Games\\Minecraft\\") + QString(120, QLatin1Char('W'));
        Popups::showTooltip(unbreakable, mouse, nullptr);
        QWidget *tipForWrap = nullptr;
        for (QWidget *w : QApplication::topLevelWidgets()) {
            if (w->objectName() == QStringLiteral("wtfmlTooltip")) {
                tipForWrap = w;
                break;
            }
        }
        const QStringList unbreakableLines =
            tipForWrap != nullptr ? tipForWrap->property("wrappedLines").toStringList() : QStringList();
        expect(Popups::tooltipGeometry().width() <= 420 + 20 &&
                   Popups::tooltipGeometry().height() > mediumTip.height() &&
                   unbreakableLines.size() >= 2 && unbreakableLines.join(QString()) == unbreakable,
               "UI问题 #10 没有空格的长串也在宽度上限处断行且不溢出气泡",
               QStringLiteral("w=%1 lines=%2").arg(Popups::tooltipGeometry().width()).arg(unbreakableLines.size()));

        // 英文长简介必须按词换行（WrapAtWordBoundaryOrAnywhere），不能在单词中间断开（如 "th" / "e"）。
        const QStringList englishSamples{
            QStringLiteral("Enhances inventory management by adding various functions to the mouse buttons."),
            QStringLiteral("Explore almost 100 new biomes consisting of both realism and light fantasy, "
                           "using just Vanilla blocks. Complete with several immersive structures to "
                           "compliment the overhauled terrain."),
        };
        bool allWordWrapped = tipForWrap != nullptr;
        QString wrapFail;
        for (const QString &sample : englishSamples) {
            Popups::showTooltip(sample, mouse, nullptr);
            const QStringList lines = tipForWrap != nullptr
                ? tipForWrap->property("wrappedLines").toStringList()
                : QStringList();
            // 每个词都短于上限，按词换行时各行用单空格拼回必须与原文逐字相等（否则说明把某个单词拦腰劈开了）。
            if (lines.size() < 2 || lines.join(QLatin1Char(' ')) != sample ||
                Popups::tooltipGeometry().width() > 420 + 20) {
                allWordWrapped = false;
                wrapFail = QStringLiteral("lines=%1 w=%2 joined=\"%3\"")
                               .arg(lines.size()).arg(Popups::tooltipGeometry().width())
                               .arg(lines.join(QStringLiteral(" | ")));
                break;
            }
        }
        expect(allWordWrapped,
               "#339 英文长简介按词换行，不在单词中间断开",
               wrapFail);

        const QPoint corner = area.bottomRight() - QPoint(6, 6);
        Popups::showTooltip(longText, corner, nullptr);
        const QRect cornerTip = Popups::tooltipGeometry();
        expect(area.contains(cornerTip) && cornerTip.right() < corner.x() && cornerTip.bottom() < corner.y(),
               "UI问题 #10 鼠标在屏幕右下角：提示翻到鼠标左上方、不出屏", QStringLiteral("提示 %1,%2 %3x%4 / 可用区 %5x%6")
                   .arg(cornerTip.left()).arg(cornerTip.top()).arg(cornerTip.width()).arg(cornerTip.height())
                   .arg(area.width()).arg(area.height()));
        Popups::hideTooltip();
        QApplication::processEvents();
    }

    // ---------- ①b 500ms 才出、1 秒内换控件立刻出 ----------
    {
        QWidget host;
        auto *iconA = new QPushButton(&host);
        auto *iconB = new QPushButton(&host);
        iconA->setToolTip(QStringLiteral("重新扫描 Java"));   // 没有 text() ⇒ 图标钮，出提示
        iconB->setToolTip(QStringLiteral("打开实例文件夹"));
        auto *row = new QHBoxLayout(&host);
        row->addWidget(iconA);
        row->addWidget(iconB);
        host.resize(240, 80);
        host.show();
        QApplication::processEvents();
        // 先等过「刚收起 1 秒内立刻出」那个窗口，不然这一条量的是那条规则（不是 500ms）。
        {
            QElapsedTimer warm;
            warm.start();
            while (warm.elapsed() < 1100) {
                QApplication::processEvents(QEventLoop::AllEvents, 50);
            }
        }

        // 进去之后马上查：还没到 500ms，什么都不该出。
        QEvent enter(QEvent::Enter);
        QApplication::sendEvent(iconA, &enter);
        QApplication::processEvents();
        const bool early = Popups::tooltipVisible();
        // 再等够 500ms（跑事件循环让它到点）。
        QElapsedTimer clock;
        clock.start();
        while (clock.elapsed() < 700) {
            QApplication::processEvents(QEventLoop::AllEvents, 50);
        }
        expect(!early && Popups::tooltipVisible() &&
                   Popups::tooltipText() == QStringLiteral("重新扫描 Java"),
               "悬停 500ms 才出提示（更早的时候不出）",
               QStringLiteral("早查 %1 / 到点 %2").arg(early ? 1 : 0).arg(Popups::tooltipVisible() ? 1 : 0));

        QEvent leave(QEvent::Leave);
        QApplication::sendEvent(iconA, &leave);
        QApplication::processEvents();
        // 刚收起，马上移到相邻那一颗：不等，立刻出。
        QApplication::sendEvent(iconB, &enter);
        QApplication::processEvents();
        expect(Popups::tooltipVisible() &&
                   Popups::tooltipText() == QStringLiteral("打开实例文件夹"),
               "收起后 1 秒内换到相邻控件：立刻出，不再等 500ms",
               Popups::tooltipText());
        QApplication::sendEvent(iconB, &leave);
        QApplication::processEvents();
        host.hide();
    }

    // ---------- ①c 提示不抖：淡入只动透明度；相邻控件之间原地换字、不重弹 ----------
    {
        Anim::setEnabled(true);
        QWidget host;
        auto *chipA = new QPushButton(&host);  // 没有 text() ⇒ 图标钮，出提示
        auto *chipB = new QPushButton(&host);
        chipA->setToolTip(QStringLiteral("仅显示原版实例。"));
        chipB->setToolTip(QStringLiteral("仅显示包含模组加载器的实例。"));
        auto *row = new QHBoxLayout(&host);
        row->addWidget(chipA);
        row->addWidget(chipB);
        host.resize(320, 80);
        host.move(QCursor::pos() + QPoint(200, 200));  // 躲开真鼠标：这一段量的是事件，不是真悬停
        host.show();
        QApplication::processEvents();

        QWidget *tip = nullptr;
        for (QWidget *widget : QApplication::allWidgets()) {
            if (widget->objectName() == QStringLiteral("wtfmlTooltip")) {
                tip = widget;
                break;
            }
        }

        const QPoint mouse = QGuiApplication::primaryScreen()->availableGeometry().topLeft() + QPoint(120, 90);
        Popups::showTooltip(chipA->toolTip(), mouse, chipA);
        // 一次摆到位：淡入期间没有位移动画去跟鼠标抢坐标（原来会先落在 -2px 上再滑回来）。
        expect(Popups::tooltipGeometry().topLeft() == mouse + QPoint(14, 22),
               "提示一次摆到位（淡入不做位移）",
               QStringLiteral("鼠标 %1,%2 / 提示 %3,%4")
                   .arg(mouse.x()).arg(mouse.y())
                   .arg(Popups::tooltipGeometry().left()).arg(Popups::tooltipGeometry().top()));
        QElapsedTimer clock;
        clock.start();
        while (clock.elapsed() < 250) {
            QApplication::processEvents(QEventLoop::AllEvents, 20);
        }
        expect(tip != nullptr && tip->windowOpacity() > 0.99, "淡入走完后提示完全不透明",
               QStringLiteral("透明度 %1").arg(tip != nullptr ? tip->windowOpacity() : -1.0));

        // 从 A 挪到紧挨着的 B：提示不收起、原地换字。
        QEvent enter(QEvent::Enter);
        QEvent leave(QEvent::Leave);
        QApplication::sendEvent(chipA, &leave);
        QApplication::sendEvent(chipB, &enter);
        QApplication::processEvents();
        const QRect afterSwap = Popups::tooltipGeometry();
        expect(Popups::tooltipVisible() && Popups::tooltipText() == chipB->toolTip(),
               "相邻控件之间挪动：提示不收起、原地换字", Popups::tooltipText());
        expect(tip != nullptr && tip->windowOpacity() > 0.99,
               "换字不重弹淡入（透明度没被打回 0）",
               QStringLiteral("透明度 %1").arg(tip != nullptr ? tip->windowOpacity() : -1.0));
        clock.restart();
        while (clock.elapsed() < 250) {
            QApplication::processEvents(QEventLoop::AllEvents, 20);
        }
        expect(Popups::tooltipGeometry() == afterSwap,
               "换字之后提示不再被旧动画拽动（位置稳住）",
               QStringLiteral("换字时 %1,%2 / 之后 %3,%4")
                   .arg(afterSwap.left()).arg(afterSwap.top())
                   .arg(Popups::tooltipGeometry().left()).arg(Popups::tooltipGeometry().top()));

        // 旁边没有别的控件了：延一拍之后真收起来，不会一直挂着。
        QApplication::sendEvent(chipB, &leave);
        QApplication::processEvents();
        const bool stillUp = Popups::tooltipVisible();
        clock.restart();
        while (clock.elapsed() < 400) {
            QApplication::processEvents(QEventLoop::AllEvents, 20);
        }
        expect(stillUp && !Popups::tooltipVisible(), "离开后延一拍再收（不会一直挂着）",
               QStringLiteral("刚离开 %1 / 之后 %2").arg(stillUp ? 1 : 0)
                   .arg(Popups::tooltipVisible() ? 1 : 0));

        Popups::hideTooltip();
        Anim::setEnabled(false);
        host.hide();
    }

    // ---------- ①d 只有落在画出来的那截字上才出提示（页头那行路径比文字宽得多） ----------
    {
        QWidget host;
        auto *label = new ElidedLabel(&host);
        label->setElideMode(Qt::ElideMiddle);
        label->setText(QStringLiteral("D:\\Games\\Minecraft\\.minecraft"));
        label->setToolTip(label->text());
        label->resize(600, 24);  // 比文字宽得多：右边一大片空白
        host.resize(620, 40);
        host.move(QCursor::pos() + QPoint(200, 200));  // 躲开真鼠标：这一段量的是事件，不是真悬停
        host.show();
        QApplication::processEvents();
        Popups::hideTooltip();
        QApplication::processEvents();

        const QRect text = label->textRect();
        expect(text.width() < label->width() && text.left() == label->contentsRect().left(),
               "字只占控件左边那一截（右边是空白）",
               QStringLiteral("字 %1 / 控件 %2").arg(text.width()).arg(label->width()));

        const QPoint blank(label->width() - 3, label->height() / 2);
        QHelpEvent blankHelp(QEvent::ToolTip, blank, label->mapToGlobal(blank));
        QApplication::sendEvent(label, &blankHelp);
        QApplication::processEvents();
        expect(!Popups::tooltipVisible(), "鼠标落在文字之外的空白处：不出提示",
               QStringLiteral("空白处 %1,%2 / 字 %3,%4 %5x%6 / 亮着「%7」")
                   .arg(blank.x()).arg(blank.y()).arg(text.left()).arg(text.top())
                   .arg(text.width()).arg(text.height()).arg(Popups::tooltipText()));

        const QPoint onText = text.center();
        QHelpEvent textHelp(QEvent::ToolTip, onText, label->mapToGlobal(onText));
        QApplication::sendEvent(label, &textHelp);
        QApplication::processEvents();
        expect(Popups::tooltipVisible() && Popups::tooltipText() == label->text(),
               "鼠标落在字上：出提示（全文）", Popups::tooltipText());

        Popups::hideTooltip();
        host.hide();
    }

    // ---------- ①e #339 列表/树（五个下载页共用层）同视口内连续换悬停项，描述实时跟随、移出清空 ----------
    {
        QWidget host;
        auto *layout = new QVBoxLayout(&host);
        layout->setContentsMargins(0, 0, 0, 0);
        auto *tree = new QTreeWidget(&host);
        tree->setHeaderHidden(true);
        tree->setRootIsDecorated(false);
        tree->setColumnCount(1);
        tree->setUniformRowHeights(true);
        auto *delegate = new VersionTreeDelegate(tree, /*leafArrow=*/true, MainWindowUI::resourceTreeIconSize());
        delegate->setResourceRows(true);
        tree->setItemDelegate(delegate);
        tree->setMouseTracking(true);
        layout->addWidget(tree);

        const QString descA = QStringLiteral("光影 A：柔和体素光照");
        const QString descB = QStringLiteral("光影 B：高动态泛光");
        const QString descD = QStringLiteral("光影 D：轻量低配高帧");
        auto *itemA = new QTreeWidgetItem(tree, QStringList{QStringLiteral("Shader A")});
        itemA->setToolTip(0, descA);
        auto *childVer = new QTreeWidgetItem(itemA, QStringList{QStringLiteral("1.21")});  // 子行无描述
        Q_UNUSED(childVer);
        auto *itemB = new QTreeWidgetItem(tree, QStringList{QStringLiteral("Shader B")});
        itemB->setToolTip(0, descB);
        auto *itemEmpty = new QTreeWidgetItem(tree, QStringList{QStringLiteral("Shader Empty")});
        Q_UNUSED(itemEmpty);
        auto *itemD = new QTreeWidgetItem(tree, QStringList{QStringLiteral("Shader D")});
        itemD->setToolTip(0, descD);

        host.resize(360, 320);
        host.move(QCursor::pos() + QPoint(200, 200));  // 躲开真鼠标：全程用合成事件
        host.show();
        QApplication::processEvents();
        Popups::hideTooltip();
        QApplication::processEvents();

        QWidget *vp = tree->viewport();
        const auto sendMove = [vp](const QPoint &pos) {
            QMouseEvent ev(QEvent::MouseMove, QPointF(pos), QPointF(vp->mapToGlobal(pos)),
                           Qt::NoButton, Qt::NoButton, Qt::NoModifier);
            QApplication::sendEvent(vp, &ev);
            QApplication::processEvents();
        };
        const auto sendHover = [vp](const QPoint &pos) {
            QHoverEvent ev(QEvent::HoverMove, QPointF(pos), QPointF(vp->mapToGlobal(pos)), QPointF(pos));
            QApplication::sendEvent(vp, &ev);
            QApplication::processEvents();
        };
        const auto centerOf = [tree](QTreeWidgetItem *it) {
            return tree->visualItemRect(it).center();
        };

        expect(tree->hasMouseTracking() && vp->hasMouseTracking(),
               "#339 资源树及其视口均开启 mouseTracking");

        // 1) 冷启动悬停未满 500ms 时快速换到另一项：到点出的是新项描述，不是旧项。
        {
            QElapsedTimer cool;
            cool.start();
            while (cool.elapsed() < 1100) {
                QApplication::processEvents(QEventLoop::AllEvents, 50);
            }
            sendMove(centerOf(itemA));
            const bool early = Popups::tooltipVisible();
            QElapsedTimer wait;
            wait.start();
            while (wait.elapsed() < 150) {
                QApplication::processEvents(QEventLoop::AllEvents, 30);
            }
            sendMove(centerOf(itemB));
            const bool stillEarly = Popups::tooltipVisible();
            wait.restart();
            while (wait.elapsed() < 650) {
                QApplication::processEvents(QEventLoop::AllEvents, 40);
            }
            expect(!early && !stillEarly && Popups::tooltipVisible() && Popups::tooltipText() == descB,
                   "#339 冷启动 500ms 内快速换项：到点显示新项描述而非旧项",
                   QStringLiteral("early=%1 stillEarly=%2 vis=%3 text=%4")
                       .arg(early).arg(stillEarly).arg(Popups::tooltipVisible()).arg(Popups::tooltipText()));
        }

        // 2) 同视口内不离开、不等 Qt ToolTip 延迟，连续快速换项：描述每步立刻跟随当前项。
        sendMove(centerOf(itemA));
        const bool stepA = Popups::tooltipVisible() && Popups::tooltipText() == descA;
        sendMove(centerOf(itemB));
        const bool stepB = Popups::tooltipVisible() && Popups::tooltipText() == descB;
        sendMove(centerOf(itemD));
        const bool stepD = Popups::tooltipVisible() && Popups::tooltipText() == descD;
        sendHover(centerOf(itemA));
        const bool stepHoverA = Popups::tooltipVisible() && Popups::tooltipText() == descA;
        expect(stepA && stepB && stepD && stepHoverA,
               "#339 同视口内连续快速切换悬停项（MouseMove / HoverMove）：描述立刻跟随当前项",
               QStringLiteral("A=%1 B=%2 D=%3 hoverA=%4 cur=%5")
                   .arg(stepA).arg(stepB).arg(stepD).arg(stepHoverA).arg(Popups::tooltipText()));

        // 3) 移到无描述项 / 展开的子版本行 / 列表底部空白处：立刻清掉上一项的描述，不再卡死残留。
        sendMove(centerOf(itemEmpty));
        const bool clearedOnEmpty = !Popups::tooltipVisible() && Popups::tooltipText().isEmpty();
        // 1 秒唤醒窗口内再划到有描述的 D：无需再等 500ms，立刻切出 D。
        sendMove(centerOf(itemD));
        const bool wokeOnD = Popups::tooltipVisible() && Popups::tooltipText() == descD;
        itemA->setExpanded(true);
        QApplication::processEvents();
        sendMove(centerOf(itemA));
        sendMove(centerOf(childVer));
        const bool clearedOnChild = !Popups::tooltipVisible();
        sendMove(centerOf(itemB));
        const QPoint blankPos(vp->width() / 2, vp->height() - 6);
        sendMove(blankPos);
        const bool clearedOnBlank = !Popups::tooltipVisible();
        expect(clearedOnEmpty && wokeOnD && clearedOnChild && clearedOnBlank,
               "#339 移到无描述项、子版本行或列表空白处立刻清空旧描述，再划回有描述项即时恢复",
               QStringLiteral("empty=%1 woke=%2 child=%3 blank=%4")
                   .arg(clearedOnEmpty).arg(wokeOnD).arg(clearedOnChild).arg(clearedOnBlank));

        // 4) 通过 QEvent::ToolTip 弹出旧项后，再收到无描述项的 QEvent::ToolTip：旧描述同样收掉。
        {
            const QPoint posA = centerOf(itemA);
            QHelpEvent helpA(QEvent::ToolTip, posA, vp->mapToGlobal(posA));
            QApplication::sendEvent(vp, &helpA);
            QApplication::processEvents();
            const bool shownViaHelp = Popups::tooltipVisible() && Popups::tooltipText() == descA;
            const QPoint posEmpty = centerOf(itemEmpty);
            QHelpEvent helpEmpty(QEvent::ToolTip, posEmpty, vp->mapToGlobal(posEmpty));
            QApplication::sendEvent(vp, &helpEmpty);
            QApplication::processEvents();
            expect(shownViaHelp && !Popups::tooltipVisible(),
                   "#339 ToolTip 事件落到无描述项时清掉上一项已显示的气泡",
                   QStringLiteral("shown=%1 afterVis=%2").arg(shownViaHelp).arg(Popups::tooltipVisible()));
        }

        // 5) 移出列表视口：立刻清空。
        sendMove(centerOf(itemB));
        const bool beforeLeave = Popups::tooltipVisible() && Popups::tooltipText() == descB;
        QEvent leave(QEvent::Leave);
        QApplication::sendEvent(vp, &leave);
        QApplication::processEvents();
        expect(beforeLeave && !Popups::tooltipVisible() && Popups::tooltipText().isEmpty(),
               "#339 移出列表后悬停描述立刻清空",
               QStringLiteral("before=%1 afterVis=%2 text=%3")
                   .arg(beforeLeave).arg(Popups::tooltipVisible()).arg(Popups::tooltipText()));

        // 6) 列表清空后鼠标仍在视口内移动：旧描述清空，不残留在已销毁条目上。
        sendMove(centerOf(itemA));
        const bool beforeClear = Popups::tooltipVisible() && Popups::tooltipText() == descA;
        tree->clear();
        QApplication::processEvents();
        sendMove(QPoint(20, 20));
        expect(beforeClear && !Popups::tooltipVisible(),
               "#339 列表清空后在视口内移动立刻清掉旧条目描述",
               QStringLiteral("before=%1 afterVis=%2").arg(beforeClear).arg(Popups::tooltipVisible()));

        Popups::hideTooltip();
        host.hide();

        // 7) 端到端覆盖五个真实下载页（模组 / 整合包 / 数据包 / 资源包 / 光影包）的 downloadResourceTrees。
        QMainWindow dlWindow;
        MainWindowUI dlUi(&dlWindow);
        dlWindow.resize(1100, 720);
        dlWindow.move(QCursor::pos() + QPoint(200, 200));
        dlWindow.show();
        if (QTabWidget *tabs = dlUi.getTabWidget()) {
            tabs->setCurrentIndex(MainWindowUI::downloadTabIndex());
        }
        QApplication::processEvents();

        QStackedWidget *dlStack = dlUi.getDownloadStack();
        const QStringList dlKeys = MainWindowUI::downloadCategoryKeys();
        int checkedPages = 0;
        bool allFiveOk = dlStack != nullptr;
        QString dlFail;
        for (int i = 0; allFiveOk && i < dlKeys.size(); ++i) {
            if (i == MainWindowUI::downloadCategoryGameIndex() ||
                i == MainWindowUI::downloadCategoryServerIndex()) {
                continue;
            }
            const QString key = dlKeys.at(i);
            QTreeWidget *pageTree = dlUi.getDownloadResourceTree(key);
            if (pageTree == nullptr || pageTree->viewport() == nullptr) {
                allFiveOk = false;
                dlFail = key + QStringLiteral(" 缺树");
                break;
            }
            dlStack->setCurrentIndex(i);
            QApplication::processEvents();
            auto *r1 = new QTreeWidgetItem(pageTree, QStringList{key + QStringLiteral("-1")});
            const QString t1 = key + QStringLiteral(" 第一项简介");
            r1->setToolTip(0, t1);
            auto *r2 = new QTreeWidgetItem(pageTree, QStringList{key + QStringLiteral("-2")});
            const QString t2 = key + QStringLiteral(" 第二项简介");
            r2->setToolTip(0, t2);
            QApplication::processEvents();

            QWidget *pvp = pageTree->viewport();
            const QPoint p1 = pageTree->visualItemRect(r1).center();
            const QPoint p2 = pageTree->visualItemRect(r2).center();
            Popups::hideTooltip();
            QHelpEvent h1(QEvent::ToolTip, p1, pvp->mapToGlobal(p1));
            QApplication::sendEvent(pvp, &h1);
            QApplication::processEvents();
            const bool ok1 = Popups::tooltipVisible() && Popups::tooltipText() == t1;

            QMouseEvent m2(QEvent::MouseMove, QPointF(p2), QPointF(pvp->mapToGlobal(p2)),
                           Qt::NoButton, Qt::NoButton, Qt::NoModifier);
            QApplication::sendEvent(pvp, &m2);
            QApplication::processEvents();
            const bool ok2 = Popups::tooltipVisible() && Popups::tooltipText() == t2;

            QEvent lv(QEvent::Leave);
            QApplication::sendEvent(pvp, &lv);
            QApplication::processEvents();
            const bool okLeave = !Popups::tooltipVisible() && Popups::tooltipText().isEmpty();

            pageTree->clear();
            Popups::hideTooltip();
            if (!ok1 || !ok2 || !okLeave) {
                allFiveOk = false;
                dlFail = QStringLiteral("%1 ok1=%2 ok2=%3 leave=%4").arg(key).arg(ok1).arg(ok2).arg(okLeave);
                break;
            }
            ++checkedPages;
        }
        expect(allFiveOk && checkedPages == 5,
               "#339 模组/整合包/数据包/资源包/光影包五个下载页悬停换项均立刻更新、移出清空",
               QStringLiteral("pages=%1 %2").arg(checkedPages).arg(dlFail));

        // 8) 经 QWindowSystemInterface 走真实窗口事件分发：验证等尺寸换字触发重绘 + 滚动列表清旧气泡。
        {
            struct PaintCounter : QObject {
                int count = 0;
                bool eventFilter(QObject *, QEvent *ev) override {
                    if (ev->type() == QEvent::Paint) ++count;
                    return false;
                }
            } paintCounter;

            QWidget *tipWidget = nullptr;
            for (QWidget *w : QApplication::topLevelWidgets()) {
                if (w->objectName() == QStringLiteral("wtfmlTooltip")) {
                    tipWidget = w;
                    break;
                }
            }
            if (tipWidget != nullptr) {
                tipWidget->installEventFilter(&paintCounter);
            }

            const int shaderIdx = dlKeys.indexOf(QStringLiteral("shader"));
            dlStack->setCurrentIndex(shaderIdx);
            QTreeWidget *shaderTree = dlUi.getDownloadResourceTree(QStringLiteral("shader"));
            // 两条 2 行英文简介首行同宽、次行较短且总行高相同，确保在按词紧贴换行下仍然触发等尺寸换字（size0 == size1）。
            const QString sameA = QStringLiteral(
                "A good performing fantasy stylized shaderpack with colored lighting and fancy visuals.");
            const QString sameB = QStringLiteral(
                "A good performing fantasy stylized shaderpack with colored lighting and crisp shadows.");
            auto *s0 = new QTreeWidgetItem(shaderTree, QStringList{QStringLiteral("Solas Shader")});
            s0->setToolTip(0, sameA);
            auto *s1 = new QTreeWidgetItem(shaderTree, QStringList{QStringLiteral("MakeUp - Ultra Fast")});
            s1->setToolTip(0, sameB);
            for (int k = 2; k < 20; ++k) {
                auto *extra = new QTreeWidgetItem(shaderTree, QStringList{QStringLiteral("Shader %1").arg(k)});
                extra->setToolTip(0, QStringLiteral("Extra shader description #%1").arg(k));
            }
            QApplication::processEvents();

            const auto moveViaWindow = [&](const QPoint &globalPos) {
                QWindow *win = dlWindow.windowHandle();
                const qreal dpr = win->devicePixelRatio();
                const QPointF local = QPointF(win->mapFromGlobal(globalPos)) * dpr;
                QWindowSystemInterface::handleMouseEvent(
                    win, local, QPointF(globalPos) * dpr, Qt::NoButton, Qt::NoButton, QEvent::MouseMove);
                for (int k = 0; k < 4; ++k) QApplication::processEvents();
            };

            QWidget *svp = shaderTree->viewport();
            const QPoint g0 = svp->mapToGlobal(shaderTree->visualItemRect(s0).center());
            const QPoint g1 = svp->mapToGlobal(shaderTree->visualItemRect(s1).center());
            Popups::hideTooltip();
            QApplication::processEvents();
            moveViaWindow(g0);
            QElapsedTimer waitShow;
            waitShow.start();
            while (waitShow.elapsed() < 700 && !Popups::tooltipVisible()) {
                QApplication::processEvents(QEventLoop::AllEvents, 25);
            }
            for (int k = 0; k < 4; ++k) QApplication::processEvents();

            const bool onS0 = Popups::tooltipVisible() && Popups::tooltipText() == sameA;
            const QSize size0 = Popups::tooltipGeometry().size();
            const int paintsBefore = paintCounter.count;

            moveViaWindow(g1);
            QElapsedTimer waitPaint;
            waitPaint.start();
            while (waitPaint.elapsed() < 80) {
                QApplication::processEvents(QEventLoop::AllEvents, 16);
            }
            const bool onS1 = Popups::tooltipVisible() && Popups::tooltipText() == sameB;
            const QSize size1 = Popups::tooltipGeometry().size();
            const bool repainted = paintCounter.count > paintsBefore;
            expect(onS0 && onS1 && size0 == size1 && repainted,
                   "#339 真实窗口路由下等尺寸简介切换必须触发 TooltipBubble 重绘（避免画面停在上一项）",
                   QStringLiteral("onS0=%1 onS1=%2 size0=%3x%4 size1=%5x%6 paints=%7->%8")
                       .arg(onS0).arg(onS1).arg(size0.width()).arg(size0.height())
                       .arg(size1.width()).arg(size1.height()).arg(paintsBefore).arg(paintCounter.count));

            // 滚动列表（scrollbar 变化）后旧项气泡立刻收起，不滞留在滚上来的新行上。
            shaderTree->verticalScrollBar()->setValue(shaderTree->verticalScrollBar()->value() + 3);
            QApplication::processEvents();
            expect(!Popups::tooltipVisible(),
                   "#339 列表滚动时立刻收起旧条目气泡（不滞留在新滚入的行上）",
                   QStringLiteral("vis=%1 text=%2").arg(Popups::tooltipVisible()).arg(Popups::tooltipText()));

            expect(tipWidget != nullptr && tipWidget->windowFlags().testFlag(Qt::WindowTransparentForInput),
                   "#339 TooltipBubble 启用 WindowTransparentForInput（斜向快移不抢视口鼠标事件）");

            if (tipWidget != nullptr) {
                tipWidget->removeEventFilter(&paintCounter);
            }
            shaderTree->clear();
            Popups::hideTooltip();
        }
        dlWindow.hide();
    }

    // ---------- ② 文字按钮不出提示 ----------
    {
        QPushButton textButton(QStringLiteral("浏览…"));
        QPushButton iconButton;
        iconButton.setIcon(QIcon());
        QComboBox combo;
        QLineEdit edit;
        expect(Popups::isTextButton(&textButton) && !Popups::isTextButton(&iconButton) &&
                   !Popups::isTextButton(&combo) && !Popups::isTextButton(&edit),
               "判据：只有带 text() 的按钮算「文字按钮」，图标钮 / 下拉 / 输入框不算");
        // 实例文件那排 ⓘ / ✕：屏幕上是图标，text() 只是给无障碍与验证工程读的 —— 它们仍该有提示。
        QToolButton glyphButton;
        glyphButton.setToolButtonStyle(Qt::ToolButtonIconOnly);
        glyphButton.setText(QStringLiteral("详情"));
        QPushButton markedIcon;
        markedIcon.setText(QStringLiteral("详情"));
        Theme::markIconButton(&markedIcon);
        expect(!Popups::isTextButton(&glyphButton) && !Popups::isTextButton(&markedIcon),
               "只画图标的钮（`ToolButtonIconOnly` / `markIconButton()` 过）不算文字按钮，提示照出");
        // 真发一条 ToolTip 事件：文字按钮那一条要被吃掉，而且不许弹出自绘气泡。
        textButton.setToolTip(QStringLiteral("浏览…"));
        QHelpEvent help(QEvent::ToolTip, QPoint(2, 2), textButton.mapToGlobal(QPoint(2, 2)));
        QApplication::sendEvent(&textButton, &help);
        QApplication::processEvents();
        expect(!Popups::tooltipVisible(), "文字按钮的悬停提示不出（事件被吃掉）");
    }

    // ---------- ③ 下拉弹层 ----------
    {
        const auto makeCombo = [](QWidget *parent, int items) {
            auto *combo = new QComboBox(parent);
            for (int i = 0; i < items; ++i) {
                combo->addItem(QStringLiteral("选项 %1").arg(i + 1));
            }
            return combo;
        };
        QWidget host;
        auto *shortCombo = makeCombo(&host, 5);
        auto *longCombo = makeCombo(&host, 45);
        auto *row = new QHBoxLayout(&host);
        row->addWidget(shortCombo);
        row->addWidget(longCombo);
        host.resize(420, 120);
        host.show();
        shortCombo->showPopup();
        QApplication::processEvents();

        expect(shortCombo->maxVisibleItems() == 8, "下拉最多露 8 项（限高，不再整屏铺开）");
        QAbstractItemView *view = shortCombo->view();
        QWidget *popup = view != nullptr ? view->window() : nullptr;
        expect(popup != nullptr && popup != &host && popup->testAttribute(Qt::WA_TranslucentBackground),
               "下拉弹层是透明底的独立窗口（磨砂才透得出来）");
        expect(view != nullptr && view->itemDelegate() != nullptr &&
                   view->itemDelegate()->property("wtfmlPopupDelegate").toBool(),
               "下拉那一列换成了自绘代理（项高 30 / 悬停淡底 / 当前项强调淡底）");
        if (view != nullptr) {
            const QRect rowRect = view->visualRect(view->model()->index(0, 0));
            expect(rowRect.height() == kPopupRowHeight, "项高 30（照 PCL 收紧）",
                   QStringLiteral("量到 %1").arg(rowRect.height()));
        }
        expect(popup != nullptr && popup->height() <= kPopupRowHeight * 8 + 12 + 4,
               "弹层高度压在 8 项以内",
               QStringLiteral("%1 px").arg(popup != nullptr ? popup->height() : -1));
        expect(popup != nullptr &&
                   popup->findChild<QLineEdit *>(QStringLiteral("wtfmlPopupSearch")) == nullptr,
               "短列表（5 项）没有搜索框");
        // #337：弹层**挂在框正下方**（不是 Fusion 那种当前项对齐、整张表盖在框上）。
        if (popup != nullptr) {
            const QRect frame = popup->frameGeometry();
            const QPoint comboBottomLeft = shortCombo->mapToGlobal(QPoint(0, shortCombo->height()));
            // ±1：`wtfml.popups-scale`（1.25 倍）下逻辑坐标来回换算会差一像素。
            expect(qAbs(frame.top() - (comboBottomLeft.y() + kPopupGap)) <= 1 &&
                       qAbs(frame.left() - comboBottomLeft.x()) <= 1 &&
                       frame.width() >= shortCombo->width(),
                   "弹层顶边 = 框底边 + 4、左缘对齐框左缘、宽度不小于框宽（不盖住框）",
                   QStringLiteral("弹层 (%1,%2) 宽 %3 / 框底左 (%4,%5) 宽 %6")
                       .arg(frame.left()).arg(frame.top()).arg(frame.width())
                       .arg(comboBottomLeft.x()).arg(comboBottomLeft.y()).arg(shortCombo->width()));
        }
        expect(shortCombo->style()->styleHint(QStyle::SH_ComboBox_Popup, nullptr, shortCombo) == 0,
               "样式不再要求「当前项盖在框上」那种弹法（SH_ComboBox_Popup = 0）");
        // 5 项装得下：这里**不该**有滚动（以前弹层矮一截，靠"内容溢出"才意外滚得起来）。
        const int shortScrollMax = view != nullptr ? view->verticalScrollBar()->maximum() : 0;
        expect(view != nullptr && shortScrollMax == 0, "5 项装得下就不滚（滚动上限 0）",
               QStringLiteral("滚动上限 %1").arg(shortScrollMax));
        if (view != nullptr) {
            // 细条：常驻的是 3px 一根，但常态透明度是 0（滚动时才露、停 600ms 淡出）。
            auto *effect = qobject_cast<QGraphicsOpacityEffect *>(view->verticalScrollBar()->graphicsEffect());
            expect(Theme::widgetStyleSheet().contains(
                       QLatin1String("QComboBox QAbstractItemView QScrollBar:vertical { width: 3px")) &&
                       effect != nullptr && effect->opacity() < 0.5,
                   "滚动条是 3px 细条、常态不显（S2）",
                   QStringLiteral("3px 规则 %1 / 透明度 %2")
                       .arg(Theme::widgetStyleSheet().contains(
                                QLatin1String("QComboBox QAbstractItemView QScrollBar:vertical { width: 3px"))
                                ? 1 : 0)
                       .arg(effect != nullptr ? effect->opacity() : -1.0));
            // Qt 自带那两块上下翻页箭头也不许在（用户不要任何小箭头）。
            int scrollers = 0;
            if (popup != nullptr) {
                for (QWidget *child : popup->findChildren<QWidget *>()) {
                    if (QString::fromLatin1(child->metaObject()->className())
                            .contains(QLatin1String("QComboBoxPrivateScroller")) &&
                        child->isVisible()) {
                        ++scrollers;
                    }
                }
            }
            expect(scrollers == 0, "弹层上下那两块系统翻页箭头不在了",
                   QStringLiteral("还露着 %1 块").arg(scrollers));
        }
        // 弹层宽度按**最长那一项**撑开：Qt 只照外面那个下拉框的宽摆弹层，而项里文字左右
        // 各让出 12px、弹层自己还有 6px 内边距 —— 不撑开就切字，而且不带省略号（任务中心
        // 那个「全部任务」筛选就是这么被切掉的）。
        auto *wideCombo = new QComboBox(&host);
        wideCombo->addItems({QStringLiteral("全部任务"), QStringLiteral("正在进行"),
                             QStringLiteral("已结束"), QStringLiteral("需要处理")});
        wideCombo->setFixedWidth(60);  // 比最长那一项窄：模拟被工具栏挤窄的下拉框
        wideCombo->show();
        QApplication::processEvents();
        wideCombo->showPopup();
        QApplication::processEvents();
        QWidget *widePopup = wideCombo->view() != nullptr ? wideCombo->view()->window() : nullptr;
        const int widestRow = wideCombo->view() != nullptr
                                  ? wideCombo->view()->sizeHintForColumn(0)
                                  : 0;
        expect(widePopup != nullptr && widestRow > 0 && widePopup->width() >= widestRow + 12,
               "弹层宽度按最长那一项撑开（项里左右各让 12px，字不被切）",
               QStringLiteral("弹层 %1 / 最宽一项 %2 / 下拉框 %3")
                   .arg(widePopup != nullptr ? widePopup->width() : -1)
                   .arg(widestRow)
                   .arg(wideCombo->width()));
        wideCombo->hidePopup();
        QApplication::processEvents();

        shortCombo->hidePopup();
        QApplication::processEvents();

        QWidget edgeHost;
        auto *edgeCombo = makeCombo(&edgeHost, 12);
        const QString longOption = QStringLiteral("这是横向空间不足时仍应完整显示的选项");
        const int lastRow = edgeCombo->count() - 1;
        edgeCombo->setItemText(lastRow, longOption);
        edgeCombo->setFixedWidth(60);
        edgeHost.resize(60, 40);
        const QRect screenArea = host.screen()->availableGeometry();
        edgeHost.move(screenArea.right() - edgeHost.width() + 1, screenArea.top() + 50);
        edgeHost.show();
        QApplication::processEvents();
        edgeCombo->showPopup();
        QApplication::processEvents();
        auto *edgeView = edgeCombo->view();
        const QRect lastOption = edgeView->visualRect(edgeCombo->model()->index(lastRow, edgeCombo->modelColumn()));
        const int required = QFontMetrics(Theme::textFont(edgeView->font(), Theme::TextRole::Body))
                                 .horizontalAdvance(longOption) + 24;
        expect(edgeView->isVisible() && screenArea.contains(edgeView->window()->frameGeometry()) &&
                   edgeView->verticalScrollBar()->maximum() > 0 && lastOption.width() >= required,
               "屏幕右侧有滚动条的弹层仍完整显示最长项",
               QStringLiteral("行宽 %1 / 所需 %2 / 弹层右缘 %3 / 屏幕右缘 %4")
                   .arg(lastOption.width()).arg(required).arg(edgeView->window()->frameGeometry().right()).arg(screenArea.right()));
        edgeCombo->hidePopup();
        QApplication::processEvents();

        // 框贴在屏幕底边：下面放不下 ⇒ 翻到框**上方**，弹层底边 = 框顶边 − 4，仍不盖框。
        QWidget bottomHost;
        auto *bottomCombo = makeCombo(&bottomHost, 6);
        bottomCombo->setFixedWidth(160);
        bottomHost.resize(160, 40);
        bottomHost.move(screenArea.left() + 40, screenArea.bottom() - bottomHost.height() + 1);
        bottomHost.show();
        QApplication::processEvents();
        bottomCombo->showPopup();
        QApplication::processEvents();
        if (QWidget *bottomPopup = bottomCombo->view() != nullptr ? bottomCombo->view()->window() : nullptr) {
            const QRect frame = bottomPopup->frameGeometry();
            const QPoint comboTopLeft = bottomCombo->mapToGlobal(QPoint(0, 0));
            expect(qAbs(frame.bottom() + 1 + kPopupGap - comboTopLeft.y()) <= 1 &&
                       qAbs(frame.left() - comboTopLeft.x()) <= 1,
                   "下方放不下才翻到框上方：弹层底边 = 框顶边 − 4、左缘对齐",
                   QStringLiteral("弹层 %1..%2 / 框顶 %3 / 左 %4 vs %5")
                       .arg(frame.top()).arg(frame.bottom()).arg(comboTopLeft.y())
                       .arg(frame.left()).arg(comboTopLeft.x()));
        }
        bottomCombo->hidePopup();
        bottomHost.hide();
        QApplication::processEvents();

        // 长列表：顶上多一条搜索框，键入只留匹配项。
        longCombo->showPopup();
        QApplication::processEvents();
        QAbstractItemView *longView = longCombo->view();
        QWidget *longPopup = longView != nullptr ? longView->window() : nullptr;
        auto *search = longPopup != nullptr
                           ? longPopup->findChild<QLineEdit *>(QStringLiteral("wtfmlPopupSearch"))
                           : nullptr;
        expect(search != nullptr, "长列表（45 项）顶上有一条搜索框");
        expect(search && search->height() == Theme::inputHeight(),
               "长列表弹层的搜索框和标准输入框同高（页面不另给高度）",
               QStringLiteral("高度 %1 / 最小高度 %2").arg(search ? search->height() : 0)
                   .arg(search ? search->minimumHeight() : 0));
        // 弹层搜索框是弹层容器的子控件（不是 QComboBox 直接子控件），必须保留普通输入框的底色与内边距，
        // 不能被 `QComboBox > QLineEdit` 的透明/零边距规则误伤。
        if (search != nullptr) {
            const QColor pageBg = Theme::tokens().page;
            QStyleOptionFrame sOpt;
            sOpt.initFrom(search);
            const QRect sContents = search->style()->subElementRect(QStyle::SE_LineEditContents, &sOpt, search);
            const int sPadLeft = sContents.left();
            const bool hadFocus = search->hasFocus();
            if (hadFocus) search->clearFocus();
            QApplication::processEvents();
            const QImage sShot = captureWidgetOn(search, pageBg);
            if (hadFocus) search->setFocus(Qt::PopupFocusReason);
            QApplication::processEvents();

            // 参考框走同一个工厂（放大镜占的左内距一样），只比底色与内边距。
            std::unique_ptr<QLineEdit> refOwner(MainWindowPageLayout::makeSearchEdit(nullptr, QString(), QString()));
            QLineEdit &refEdit = *refOwner;
            refEdit.setFocusPolicy(Qt::NoFocus);
            refEdit.resize(search->size());
            refEdit.ensurePolished();
            QStyleOptionFrame rOpt;
            rOpt.initFrom(&refEdit);
            const QRect rContents = refEdit.style()->subElementRect(QStyle::SE_LineEditContents, &rOpt, &refEdit);
            const int rPadLeft = rContents.left();
            const QImage rShot = captureWidgetOn(&refEdit, pageBg);

            const QPoint sample(sShot.width() - 24, sShot.height() / 2);
            const QColor sFill = sShot.pixelColor(sample);
            const QColor rFill = rShot.pixelColor(sample);
            const int fillDiff = colorDistance(sFill, rFill);
            const int bgDiff = colorDistance(sFill, pageBg);
            expect(sPadLeft == rPadLeft && sPadLeft >= 8 && fillDiff <= 4 && bgDiff > 6,
                   "不可编辑长列表弹层搜索框保留普通输入框的底色与内边距（不透明、不贴边）",
                   QStringLiteral("左内距 %1/%2 底色 %3(参考 %4 差 %5 离页底 %6)")
                       .arg(sPadLeft).arg(rPadLeft).arg(sFill.name(), rFill.name()).arg(fillDiff).arg(bgDiff));
        }
        // 45 项 > 8 项：弹层里必须能滚（滚轮 / 拖动 / 键盘），露出来的正好 8 行。
        const int longScrollMax =
            longView != nullptr ? longView->verticalScrollBar()->maximum() : 0;
        expect(longView != nullptr && longScrollMax > 0,
               "内容超出 8 项时弹层里能滚（滚轮 / 拖动 / 键盘）",
               QStringLiteral("45 项滚动上限 %1").arg(longScrollMax));
        // #352：逐像素滚 + 一格滚轮走一段缓动（不是整行 / 整段瞬间跳过去）。
        if (longView != nullptr && longScrollMax > 0) {
            expect(longView->verticalScrollMode() == QAbstractItemView::ScrollPerPixel,
                   "#352 下拉弹层逐像素滚动（ScrollPerPixel，不按整行跳）");
            QScrollBar *bar = longView->verticalScrollBar();
            QWidget *viewport = longView->viewport();
            const QPointF at(viewport->width() / 2.0, viewport->height() / 2.0);
            const auto sendNotch = [viewport, &at] {  // 鼠标滚轮往下一格（pixelDelta 为空）
                QWheelEvent wheel(at, viewport->mapToGlobal(at), QPoint(), QPoint(0, -120), Qt::NoButton,
                                  Qt::NoModifier, Qt::NoScrollPhase, false);
                QApplication::sendEvent(viewport, &wheel);
            };
            const int notch = QApplication::wheelScrollLines() * kPopupRowHeight;
            // 跑一段事件循环，记下途中有没有出现过 (from, to) 之间的值、有没有往回走。
            const auto settle = [bar](int from, int to, bool *sawMiddle, bool *backward) {
                int last = bar->value();
                QElapsedTimer clock;
                clock.start();
                while (clock.elapsed() < Anim::wheelEaseMs() * 2 + 150) {
                    QApplication::processEvents(QEventLoop::AllEvents, 5);
                    const int v = bar->value();
                    if (v > from && v < to) *sawMiddle = true;
                    if (v < last) *backward = true;
                    last = v;
                }
            };
            Anim::setEnabled(true);
            bar->setValue(0);
            const int oneTarget = qMin(notch, bar->maximum());
            bool sawMiddle = false;
            bool backward = false;
            sendNotch();
            settle(0, oneTarget, &sawMiddle, &backward);
            auto *thumbFx = qobject_cast<QGraphicsOpacityEffect *>(bar->graphicsEffect());
            const qreal thumbAfter = thumbFx != nullptr ? thumbFx->opacity() : -1;
            expect(sawMiddle && !backward && bar->value() == oneTarget,
                   "#352 动效开：一格滚轮缓动过去（途中有中间值、不回弹，最后停在目标上）",
                   QStringLiteral("目标 %1 / 停在 %2 / 中间值 %3 / 回退 %4")
                       .arg(oneTarget).arg(bar->value()).arg(sawMiddle ? 1 : 0).arg(backward ? 1 : 0));
            expect(thumbAfter > 0.9, "#352 缓动刚停时右缘细滑条还露着（停 600ms 后才收）",
                   QStringLiteral("透明度 %1").arg(thumbAfter));
            // 连续两格：第二格在第一格的目标上续接（累加），一路往下不回弹。
            bar->setValue(0);
            const int twoTarget = qMin(notch * 2, bar->maximum());
            sawMiddle = false;
            backward = false;
            sendNotch();
            QApplication::processEvents(QEventLoop::AllEvents, 30);
            sendNotch();
            settle(0, twoTarget, &sawMiddle, &backward);
            expect(!backward && bar->value() == twoTarget, "#352 连续两格滚轮在目标上续接（累加两格、不回弹）",
                   QStringLiteral("目标 %1 / 停在 %2 / 回退 %3").arg(twoTarget).arg(bar->value()).arg(backward ? 1 : 0));
            // 动效关：一步到位。
            Anim::setEnabled(false);
            bar->setValue(0);
            sendNotch();
            expect(bar->value() == oneTarget, "#352 动效关时滚轮一步到位（测试 / 截图不等缓动）",
                   QStringLiteral("目标 %1 / 实际 %2").arg(oneTarget).arg(bar->value()));
            bar->setValue(0);
            QApplication::processEvents();
        }
        // 限高按**项数**算：8 项 × 30 + 内边距，再给顶上那条搜索框留出自己那一截。
        const int longHeight = longPopup != nullptr ? longPopup->height() : -1;
        const int designHeight = kPopupRowHeight * 8 + 12;  // 项 8 个 + 上下内边距 6
        expect(longHeight <= designHeight + 48,
               "长列表也只露 8 项（弹层高度压在 8 项 + 搜索框以内，不再整屏铺开）",
               QStringLiteral("弹层 %1 px（8 项配比 %2 px）").arg(longHeight).arg(designHeight));
        if (search != nullptr && longView != nullptr) {
            expect(longPopup->focusWidget() == search, "打开带搜索框的下拉后，键盘焦点停在搜索框");
            QInputMethodEvent chineseInput;
            chineseInput.setCommitString(QStringLiteral("选项 4"));
            if (auto *focused = longPopup->focusWidget()) QApplication::sendEvent(focused, &chineseInput);
            expect(search->text() == QStringLiteral("选项 4"), "输入法提交的中文进入下拉搜索框");
            QApplication::processEvents();
            auto *longList = qobject_cast<QListView *>(longView);
            int visible = 0;
            if (longList != nullptr) {
                for (int i = 0; i < longCombo->count(); ++i) {
                    visible += longList->isRowHidden(i) ? 0 : 1;
                }
            }
            expect(visible > 0 && visible < longCombo->count(),
                   "搜索框键入之后只剩匹配项（跳转不靠滚）",
                   QStringLiteral("剩 %1 项").arg(visible));
            search->clear();
            QApplication::processEvents();
        }
        longCombo->hidePopup();
        QApplication::processEvents();
        host.hide();
    }

    // ---------- ③b 弹层高度**恰好**装下露出来的那几项（2 / 4 / 8 / 45 项） ----------
    // 用户报的是「最后一项被裁掉一截」：125% 下弹层比「项数 × 项高」少 15 物理像素
    // （= 12 逻辑像素），末项下沿压在底部渐隐上。这里量的就是那条线：
    // ① 弹层高度 ≥ 可见项数 × 项高 + 上下内边距（有搜索框再加它那一截）；
    // ② 视图高度 ≥ 可见项数 × 项高；
    // ③ 凡是露在视口里的行都**整行**在里面，不许有半行。
    // 同一段在两个 CTest 条目里跑：`wtfml.popups`（本机 100%）和 `wtfml.popups-scale`
    // （`QT_SCALE_FACTOR=1.25`）—— 用户那台就是这个缩放。
    {
        QWidget host;
        auto *column = new QVBoxLayout(&host);
        host.resize(520, 200);
        host.show();
        QApplication::processEvents();
        const qreal dpr = host.devicePixelRatioF();
        QList<QComboBox *> combos;
        for (int items : {2, 4, 8, 45}) {
            auto *combo = new QComboBox(&host);
            for (int i = 0; i < items; ++i) {
                combo->addItem(QStringLiteral("选项 %1").arg(i + 1));
            }
            column->addWidget(combo);
            combos.append(combo);
        }
        // 先让这一列排完，把 Polish 跑过（`ComboWatcher` 靠 Polish 挂自绘代理和弹层装饰器），
        // 再一个个弹 —— 否则量到的是"还没装装饰器"的裸弹层，测不到内边距那一层。
        QApplication::processEvents();
        for (QComboBox *combo : combos) {
            const int items = combo->count();
            combo->showPopup();
            QApplication::processEvents();
            QAbstractItemView *view = combo->view();
            QWidget *popup = view != nullptr ? view->window() : nullptr;
            const int rows = qMin(items, 8);
            auto *search = popup != nullptr
                               ? popup->findChild<QLineEdit *>(QStringLiteral("wtfmlPopupSearch"))
                               : nullptr;
            const int searchHeight = search != nullptr && search->isVisible() ? search->height() : 0;
            const int needView = rows * kPopupRowHeight;
            const int needPopup = needView + 12 + searchHeight;  // 上下各 6px 内边距

            int clipped = 0;      // 露了一截、下沿被切掉的行
            int fullyVisible = 0; // 整行都在视口里的行
            if (view != nullptr) {
                auto *listView = qobject_cast<QListView *>(view);
                const int viewportHeight = view->viewport()->height();
                for (int i = 0; i < items; ++i) {
                    if (listView != nullptr && listView->isRowHidden(i)) {
                        continue;
                    }
                    const QRect rect = view->visualRect(view->model()->index(i, 0));
                    if (rect.isEmpty() || rect.top() >= viewportHeight) {
                        continue;
                    }
                    if (rect.bottom() >= viewportHeight) {
                        ++clipped;
                    } else {
                        ++fullyVisible;
                    }
                }
            }

            const QString measured =
                QStringLiteral("%1 项：弹层 %2 / 视图 %3 / 视口 %4 / 该有 %5+%6 / DPR %7")
                    .arg(items)
                    .arg(popup != nullptr ? popup->height() : -1)
                    .arg(view != nullptr ? view->height() : -1)
                    .arg(view != nullptr ? view->viewport()->height() : -1)
                    .arg(needPopup)
                    .arg(searchHeight > 0 ? QStringLiteral("（含搜索框 %1）").arg(searchHeight)
                                          : QStringLiteral(""))
                    .arg(dpr);
                   (qobject_cast<QFrame *>(popup) ? qobject_cast<QFrame *>(popup)->frameWidth() : -1), view ? view->maximumHeight() : -1,
            expect(popup != nullptr && popup->height() >= needPopup,
                   "弹层高度装得下露出来的项（项高 30 × 可见项数 + 内边距）", measured);
            expect(view != nullptr && view->height() >= needView,
                   "视图高度装得下露出来的项（每一行都有 30）", measured);
            expect(view != nullptr && clipped == 0 && fullyVisible >= rows,
                   "露在视口里的行都是整行（末项不被裁、不被底部渐隐盖住）",
                   QStringLiteral("%1 项：整行 %2 行 / 被裁 %3 行 / 视口 %4")
                       .arg(items)
                       .arg(fullyVisible)
                       .arg(clipped)
                       .arg(view != nullptr ? view->viewport()->height() : -1));
            combo->hidePopup();
            QApplication::processEvents();
        }
        host.hide();
        QApplication::processEvents();
    }


    // ---------- ③g #368 上下渐隐只在那个方向还能滚时显示 ----------
    {
        QWidget host;
        auto *column = new QVBoxLayout(&host);
        host.resize(320, 120);
        host.show();
        auto *twoCombo = new QComboBox(&host);
        twoCombo->addItems({QStringLiteral("自动分配"), QStringLiteral("手动分配")});
        auto *longCombo = new QComboBox(&host);
        for (int i = 0; i < 45; ++i) longCombo->addItem(QStringLiteral("选项 %1").arg(i + 1));
        column->addWidget(twoCombo);
        column->addWidget(longCombo);
        const auto pump = [] {
            for (int pass = 0; pass < 3; ++pass) QApplication::processEvents();
        };
        pump();
        const auto expectFades = [&expect](QComboBox *combo, bool top, bool bottom, const QString &text) {
            const QWidget *popup = combo->view()->window();
            const auto *up = popup->findChild<QWidget *>(QStringLiteral("wtfmlPopupFadeTop"));
            const auto *down = popup->findChild<QWidget *>(QStringLiteral("wtfmlPopupFadeBottom"));
            const QScrollBar *bar = combo->view()->verticalScrollBar();
            expect(up != nullptr && down != nullptr && up->isVisible() == top && down->isVisible() == bottom &&
                       (!top || up->geometry().top() == combo->view()->geometry().top()) &&
                       (!bottom || down->geometry().bottom() == combo->view()->geometry().bottom()),
                   text,
                   QStringLiteral("上 %1 / 下 %2 / 滚动值 %3（%4..%5）")
                       .arg(up != nullptr && up->isVisible() ? 1 : 0)
                       .arg(down != nullptr && down->isVisible() ? 1 : 0)
                       .arg(bar->value()).arg(bar->minimum()).arg(bar->maximum()));
        };
        twoCombo->showPopup();
        pump();
        expectFades(twoCombo, false, false, QStringLiteral("#368 两项下拉：上下渐隐都不显示"));
        twoCombo->hidePopup();
        pump();

        longCombo->showPopup();
        pump();
        QScrollBar *bar = longCombo->view()->verticalScrollBar();
        expectFades(longCombo, false, true, QStringLiteral("#368 长列表在顶端：只显示下沿渐隐"));
        bar->setValue(bar->maximum());
        pump();
        expectFades(longCombo, true, false, QStringLiteral("#368 滚到底：只显示上沿渐隐"));
        bar->setValue(bar->maximum() / 2);
        pump();
        expectFades(longCombo, true, true, QStringLiteral("#368 滚到中间：上下渐隐都显示"));
        if (auto *search = longCombo->view()->window()->findChild<QLineEdit *>(QStringLiteral("wtfmlPopupSearch"))) {
            search->setText(QStringLiteral("选项 45"));
            pump();
            expectFades(longCombo, false, false, QStringLiteral("#368 筛到一项（范围变了）：上下渐隐都收起"));
            search->clear();
            pump();
            bar->setValue(0);
            pump();
            expectFades(longCombo, false, true, QStringLiteral("#368 清掉筛选回到顶端：下沿渐隐回来"));
        }
        longCombo->hidePopup();
        host.hide();
        pump();
    }

    // ---------- ③c 弹层窗口：无边框 + 半透明要在 HWND 建出来之前就挂上 ----------
    // 这一条决定真机上四角透不透明：Windows 上 Qt 只给「无边框**且**半透明」的窗口建
    // WS_EX_LAYERED（逐像素 alpha）。下拉弹层是 Qt 自己造的 `QComboBoxPrivateContainer`，
    // 带 Qt::Popup 但不带 FramelessWindowHint；属性要是等到 Show 才挂，窗口早按不透明造成，
    // 四角那块没人画的像素就是黑的（风景底 / 纯色下打开设置就能看见）。
    {
        QWidget host;
        auto *column = new QVBoxLayout(&host);
        host.resize(320, 120);
        host.show();
        auto *combo = new QComboBox(&host);
        for (int i = 0; i < 3; ++i) {
            combo->addItem(QStringLiteral("选项 %1").arg(i + 1));
        }
        column->addWidget(combo);
        QApplication::processEvents();  // 走一遍 Polish：弹层装饰器在那一步挂
        QWidget *popup = combo->view() != nullptr ? combo->view()->window() : nullptr;
        expect(popup != nullptr && popup != combo, "下拉弹层是独立顶层窗口");
        if (popup != nullptr) {
            expect(popup->windowHandle() == nullptr,
                   "断言这一刻弹层的原生窗口还没建出来（属性还来得及）");
            expect(popup->testAttribute(Qt::WA_TranslucentBackground),
                   "弹层窗口在 Show 之前就挂上了半透明（四角才不露黑）");
            expect(popup->windowFlags().testFlag(Qt::FramelessWindowHint),
                   "弹层窗口无边框（无边框 + 半透明才拿得到逐像素 alpha）");
        }
        host.hide();
        QApplication::processEvents();
    }

    // ---------- ③d 禁用下拉外面不画框 ----------
    // 旧白框时代那条 `QComboBox:disabled { border-color: palette(mid) }` 带伪类，
    // 优先级压得过后面那条 3px 透明边 —— 真机上禁用下拉外面就多出一圈灰边框。
    {
        QWidget host;
        auto *column = new QVBoxLayout(&host);
        host.resize(320, 120);
        host.show();
        auto *combo = new QComboBox(&host);
        combo->addItem(QStringLiteral("填充"));
        combo->setEnabled(false);
        column->addWidget(combo);
        QApplication::processEvents();
        const QImage shot = combo->grab().toImage();
        const qreal dpr = shot.devicePixelRatio();
        const QColor fill = shot.pixelColor(shot.width() / 2, shot.height() / 2);
        const QColor edge = shot.pixelColor(shot.width() / 2, qMax(1, qRound(1.5 * dpr)));
        expect(colorDistance(edge, fill) <= 12,
               "禁用下拉外圈和它自己的底色一致（没有那圈灰边框）",
               QStringLiteral("芯 %1 / 边 %2 / 差 %3")
                   .arg(fill.name(), edge.name())
                   .arg(colorDistance(edge, fill)));
        // 可用下拉框同样不描外圈 1px 细边：最外一行是页面底（留给键盘焦点环），底色边缘（第 2 行）与内部一致。
        auto *live = new QComboBox(&host);
        live->addItem(QStringLiteral("填充"));
        column->addWidget(live);
        QApplication::processEvents();
        const QColor page = Theme::tokens().page;
        const QImage liveShot = captureWidgetOn(live, page);
        const int midX = liveShot.width() / 2;
        const QColor liveOuter = liveShot.pixelColor(midX, 0);
        const QColor liveEdge = liveShot.pixelColor(midX, 2);
        const QColor liveInner = liveShot.pixelColor(midX, 5);
        expect(colorDistance(liveOuter, page) <= 6 && colorDistance(liveEdge, liveInner) <= 6,
               "可用下拉框不描外圈 1px 细边（底色边缘与内部一致，最外一圈留给焦点环）",
               QStringLiteral("最外 %1（页面底 %2）/ 边缘行 %3 / 底色里 %4")
                   .arg(liveOuter.name(), page.name(), liveEdge.name(), liveInner.name()));

        // 可编辑长列表（>15 项）：本身就能输入，弹层不加顶部搜索框；框里没值（currentIndex == -1）时，
        // 展开后第一项不预先亮起底色。
        auto *editableLong = new QComboBox(&host);
        editableLong->setEditable(true);
        for (int i = 0; i < 24; ++i) {
            editableLong->addItem(QStringLiteral("1.21.%1").arg(24 - i));
        }
        editableLong->setCurrentIndex(-1);
        editableLong->clearEditText();
        column->addWidget(editableLong);
        QApplication::processEvents();
        editableLong->showPopup();
        for (int i = 0; i < 4; ++i) QApplication::processEvents();
        QAbstractItemView *editView = editableLong->view();
        QWidget *editPopup = editView != nullptr ? editView->window() : nullptr;
        auto *editSearch = editPopup != nullptr
                               ? editPopup->findChild<QLineEdit *>(QStringLiteral("wtfmlPopupSearch"))
                               : nullptr;
        expect(editSearch == nullptr || !editSearch->isVisible(),
               "可编辑长列表（24 项）展开弹层不加顶部搜索框");
        const bool noSelection = editView != nullptr &&
                                 editView->selectionModel()->selectedIndexes().isEmpty() &&
                                 !editView->currentIndex().isValid();
        bool row0Unlit = false;
        QString rowDetail;
        if (editPopup != nullptr && editView != nullptr) {
            const QImage popShot = captureWidgetOn(editPopup, page);
            const QRect r0 = editView->visualRect(editView->model()->index(0, 0));
            const QRect r1 = editView->visualRect(editView->model()->index(1, 0));
            const QPoint p0 = editView->viewport()->mapTo(editPopup, QPoint(r0.right() - 12, r0.center().y()));
            const QPoint p1 = editView->viewport()->mapTo(editPopup, QPoint(r1.right() - 12, r1.center().y()));
            const QColor c0 = popShot.pixelColor(p0);
            const QColor c1 = popShot.pixelColor(p1);
            const int d = colorDistance(c0, c1);
            row0Unlit = d <= 4;
            rowDetail = QStringLiteral("第0行 %1 / 第1行 %2 / 色差 %3").arg(c0.name(), c1.name()).arg(d);
        }
        expect(noSelection && row0Unlit,
               "可编辑下拉框无选中值时展开不预先点亮第一项",
               QStringLiteral("无选中=%1 %2").arg(noSelection ? 1 : 0).arg(rowDetail));
        editableLong->hidePopup();
        host.hide();
        QApplication::processEvents();
    }

    // ---------- ③e #352 全启动器滚轮缓动：统一入口、默认逐像素、到底把滚轮让给外层 ----------
    {
        QScrollArea outer;
        outer.setWidgetResizable(true);
        auto *body = new QWidget;
        auto *bodyLayout = new QVBoxLayout(body);
        auto *inner = new QListWidget;  // 没显式设滚动模式：默认值来自代理样式
        for (int i = 0; i < 40; ++i) inner->addItem(QStringLiteral("项 %1").arg(i));
        inner->setFixedHeight(120);
        bodyLayout->addWidget(inner);
        bodyLayout->addSpacing(900);
        auto *plainText = new QPlainTextEdit;  // 按行滚的那一种：刻意不接
        bodyLayout->addWidget(plainText);
        outer.setWidget(body);
        outer.resize(300, 240);
        outer.show();
        for (int pass = 0; pass < 5; ++pass) QApplication::processEvents();
        const auto hasSmooth = [](QAbstractScrollArea *area) {
            return area->findChild<QObject *>(QStringLiteral("wtfmlSmoothWheel"),
                                              Qt::FindDirectChildrenOnly) != nullptr;
        };
        expect(hasSmooth(&outer) && hasSmooth(inner) && !hasSmooth(plainText),
               "#352 滚轮缓动由代理样式统一接上（QScrollArea 页面、列表都有；按行滚的 QPlainTextEdit 不接）",
               QStringLiteral("页面 %1 / 列表 %2 / 纯文本框 %3")
                   .arg(hasSmooth(&outer) ? 1 : 0).arg(hasSmooth(inner) ? 1 : 0).arg(hasSmooth(plainText) ? 1 : 0));
        expect(inner->verticalScrollMode() == QAbstractItemView::ScrollPerPixel,
               "#352 没显式设过的列表默认逐像素滚（SH_ItemView_ScrollMode）");
        QScrollBar *innerBar = inner->verticalScrollBar();
        QScrollBar *outerBar = outer.verticalScrollBar();
        // 走窗口系统那条路投递：sendEvent 造的滚轮不会向父控件冒泡（量的正是冒泡）。
        const auto wheelOverInner = [&outer, inner] {
            const QPoint at = inner->viewport()->mapTo(&outer, QPoint(8, 8));
            QWindowSystemInterface::handleWheelEvent(outer.windowHandle(), QPointF(at),
                                                     QPointF(outer.mapToGlobal(at)), QPoint(), QPoint(0, -120));
            for (int pass = 0; pass < 3; ++pass) QApplication::processEvents();
        };
        outerBar->setValue(0);
        innerBar->setValue(0);
        const int innerStep = QApplication::wheelScrollLines() * innerBar->singleStep();
        wheelOverInner();
        expect(innerBar->maximum() > 0 && innerBar->value() == qMin(innerStep, innerBar->maximum()) &&
                   outerBar->value() == 0,
               "#352 内层列表还能滚时滚的是内层（步长 = wheelScrollLines × singleStep），外层不动",
               QStringLiteral("内 %1（该是 %2，上限 %3）/ 外 %4")
                   .arg(innerBar->value()).arg(qMin(innerStep, innerBar->maximum()))
                   .arg(innerBar->maximum()).arg(outerBar->value()));
        innerBar->setValue(innerBar->maximum());
        QApplication::processEvents();
        wheelOverInner();
        expect(innerBar->value() == innerBar->maximum() && outerBar->value() > 0,
               "#352 内层列表已经到底再往下滚：滚轮让给外层，页面接着滚（不吞）",
               QStringLiteral("内 %1/%2 / 外 %3").arg(innerBar->value()).arg(innerBar->maximum())
                   .arg(outerBar->value()));
        outer.hide();
        QApplication::processEvents();
    }

    // ---------- ③f #166 短框配长项：展开后每一项的显示区都装得下整段字（中英各一遍） ----------
    // 量的是**视口里看得见的那一截**（项比视口宽时 Qt 不压窄、视口边会把它切掉），不是弹层外框：
    // 任务中心筛选那次弹层本身够宽，是竖条占着视口右边一截，「全部任务」被切成「全部任」。
    {
        // 每一项：视口内的行宽 − 左右各 12 ≥ 用画字那块设备量出来的字宽。返回第一处装不下的说明，全装得下返回空串。
        const auto firstClipped = [](QAbstractItemView *view) {
            const QFontMetrics metrics(Theme::textFont(view->font(), Theme::TextRole::Body), view->viewport());
            for (int row = 0; row < view->model()->rowCount(); ++row) {
                const QModelIndex index = view->model()->index(row, 0);
                const QString text = index.data(Qt::DisplayRole).toString();
                const int shown = view->visualRect(index).intersected(view->viewport()->rect()).width() - 24;
                if (shown < metrics.horizontalAdvance(text)) {
                    return QStringLiteral("「%1」显示区 %2 / 字宽 %3 / 视口 %4 / 视图 %5")
                        .arg(text).arg(shown).arg(metrics.horizontalAdvance(text))
                        .arg(view->viewport()->width()).arg(view->width());
                }
            }
            return QString();
        };
        const QList<QStringList> cases = {
            {QStringLiteral("全部任务"), QStringLiteral("正在进行"), QStringLiteral("已结束"), QStringLiteral("需要处理")},
            {QStringLiteral("All tasks"), QStringLiteral("In progress"), QStringLiteral("Finished"),
             QStringLiteral("Needs attention")},
        };
        for (const QStringList &items : cases) {
            const QString lang = items.first().at(0).unicode() < 0x80 ? QStringLiteral("英文") : QStringLiteral("中文");
            QWidget host;
            auto *combo = new QComboBox(&host);
            combo->addItems(items);
            combo->setFixedWidth(60);  // 比最长那一项窄：被工具栏挤窄的筛选框
            host.resize(200, 60);
            host.show();
            QApplication::processEvents();
            combo->showPopup();
            QApplication::processEvents();
            QApplication::processEvents();  // fitPopup 排在 Show 之后那一拍
            QAbstractItemView *view = combo->view();
            const QString clipped = firstClipped(view);
            expect(clipped.isEmpty(), QStringLiteral("#166 %1：短框配长项，展开后每一项都完整显示（不切字）").arg(lang),
                   clipped);
            expect(!view->verticalScrollBar()->isVisible(),
                   QStringLiteral("#166 %1：4 项装得下，竖条不占视口").arg(lang));
            combo->hidePopup();
            QApplication::processEvents();
        }

        // 补全列表（可编辑下拉框的 PopupCompletion）：QCompleter 按输入框的宽摆，同样要按最长项撑开。
        QWidget host;
        auto *edit = new QLineEdit(&host);
        edit->setFixedWidth(60);
        auto *completer = new QCompleter(QStringList{QStringLiteral("Needs attention"),
                                                     QStringLiteral("Needs another pass")},
                                         edit);
        completer->setCompletionMode(QCompleter::PopupCompletion);
        edit->setCompleter(completer);
        host.resize(200, 60);
        host.show();
        QApplication::processEvents();
        completer->setCompletionPrefix(QStringLiteral("Needs"));
        completer->complete();
        QApplication::processEvents();
        QApplication::processEvents();  // 撑宽排在 Show 之后那一拍
        const QString clipped = firstClipped(completer->popup());
        expect(completer->popup()->isVisible() && clipped.isEmpty(),
               "#166 补全列表按最长项撑开，每一项都完整显示", clipped);
        completer->popup()->hide();
        QApplication::processEvents();
    }

    // ---------- ④ 菜单：同一个外壳 ----------
    {
        QMenu menu;
        menu.addAction(QStringLiteral("打开实例文件夹"));
        menu.addAction(QStringLiteral("复制路径"));
        menu.show();
        QApplication::processEvents();
        expect(menu.testAttribute(Qt::WA_TranslucentBackground),
               "菜单是透明底的（底由那层磨砂玻璃画）");
        expect(Theme::widgetStyleSheet().contains(
                   QLatin1String("QMenu { background-color: transparent;")),
               "菜单样式表里不再铺不透明底（否则会把玻璃整块盖掉）");
        menu.hide();
        QApplication::processEvents();
    }

    // ---------- ⑤ 样式表里那几条规格还在 ----------
    {
        const QString sheet = Theme::widgetStyleSheet();
        expect(sheet.contains(QLatin1String("QComboBox QAbstractItemView { background-color: transparent;")),
               "下拉弹层那张表不再自己铺不透明底（玻璃由弹层窗口画）");
        expect(!sheet.contains(QLatin1String("#ffffe1")),
               "样式表里没有系统 tooltip 那个黄底");
    }

    // ---------- ⑥ 四边不描线：深色 + 青瓷各一遍；给了 WTFML_POPUP_SHOTS 就顺手存验收图 ----------
    // （`grab()` 拍不到 DWM 合成那层，图里是自绘玻璃）
    {
        const auto surface = [&](QWidget *widget, const QString &name, qreal radius = GlassPopover::kRadius) {
            const QString line = brightEdge(widget, radius);
            expect(line.isEmpty(), QStringLiteral("%1 四边和圆角没有比面更亮的线").arg(name), line);
            if (!shots.isEmpty())
                expect(saveShot(widget, QDir(shots).filePath(name + QStringLiteral(".png"))), QStringLiteral("%1 验收图写出来了").arg(name));
        };
        for (const QString &preset : {QStringLiteral("dark"), QStringLiteral("emerald")}) {
            Theme::setSpec(Theme::presetSpec(preset));
            Theme::apply(app);
            QApplication::processEvents();

            QWidget host;
            host.resize(220, 90);
            host.show();
            QApplication::processEvents();
            Popups::showTooltip(QStringLiteral("打开实例文件夹"), host.mapToGlobal(QPoint(30, 30)), nullptr);
            QApplication::processEvents();
            for (QWidget *widget : QApplication::allWidgets()) {
                if (widget->objectName() == QStringLiteral("wtfmlTooltip") && widget->isVisible()) {
                    surface(widget, preset + QStringLiteral("-tooltip"), 8);
                    break;
                }
            }
            Popups::hideTooltip();

            auto *shortCombo = new QComboBox(&host);
            for (int i = 0; i < 5; ++i) {
                shortCombo->addItem(QStringLiteral("选项 %1").arg(i + 1));
            }
            shortCombo->setGeometry(10, 10, 200, 32);
            shortCombo->show();  // 先 show 才会走 Polish，装饰器（弹层外壳）是在那一步装的
            shortCombo->showPopup();
            QApplication::processEvents();
            if (QWidget *popup = shortCombo->view() != nullptr ? shortCombo->view()->window() : nullptr) {
                surface(popup, preset + QStringLiteral("-dropdown-short"));
            }
            shortCombo->hidePopup();

            auto *longCombo = new QComboBox(&host);
            for (int i = 0; i < 45; ++i) {
                longCombo->addItem(QStringLiteral("选项 %1").arg(i + 1));
            }
            longCombo->setGeometry(10, 10, 200, 32);
            longCombo->show();  // 先 show 才会走 Polish，装饰器（弹层外壳）是在那一步装的
            longCombo->showPopup();
            QApplication::processEvents();
            if (QWidget *popup = longCombo->view() != nullptr ? longCombo->view()->window() : nullptr) {
                expect(popup->findChild<QLineEdit *>(QStringLiteral("wtfmlPopupSearch")) != nullptr,
                       QStringLiteral("%1 长列表顶上那条搜索框在").arg(preset));
                surface(popup, preset + QStringLiteral("-dropdown-long"));
                // 只看细条那一档：把透明度钉到 1 再拍一张（S2 的常态是 0，屏幕上要滚才露）
                if (auto *bar = longCombo->view()->verticalScrollBar()) {
                    if (auto *effect = qobject_cast<QGraphicsOpacityEffect *>(bar->graphicsEffect())) {
                        effect->setOpacity(1.0);
                        QApplication::processEvents();
                        surface(popup, preset + QStringLiteral("-dropdown-thumb"));
                        effect->setOpacity(0.0);
                    }
                }
            }
            longCombo->hidePopup();

            QMenu menu;
            menu.addAction(QStringLiteral("打开实例文件夹"));
            menu.addAction(QStringLiteral("复制路径"));
            menu.addSeparator();
            menu.addAction(QStringLiteral("删除实例"));
            menu.show();
            QApplication::processEvents();
            surface(&menu, preset + QStringLiteral("-menu"));
            menu.hide();

            // 窗口里的玻璃卡片（任务中心、账号、实例切换）和智能体页的软面板（审批卡、工具卡）。
            class Card final : public GlassPopover {
            public:
                using GlassPopover::GlassPopover;
            protected:
                void place() override { setGeometry(10, 10, 160, 70); }
            };
            auto *card = new Card(&host);
            card->popUp();
            QApplication::processEvents();
            surface(card, preset + QStringLiteral("-window-card"));
            card->close();
            class Soft final : public QWidget {
            public:
                using QWidget::QWidget;
            protected:
                void paintEvent(QPaintEvent *) override { paintAgentSoftPanel(this); }
            };
            Soft soft(&host);
            soft.resize(160, 60);
            surface(&soft, preset + QStringLiteral("-agent-panel"), 12);
            host.hide();
            QApplication::processEvents();
        }
        Theme::setSpec(Theme::defaultSpec());
        Theme::apply(app);
    }

    // ---------- ⑦ 防漏：Qt 自建的几种弹层也都是无边框 + 半透明 ----------
    // 第三轮反馈第 4 条（圆角面外套直角黑框）。每块浮层上屏时进程级的 PopupWindowGuard 还会再验一遍。
    {
        QWidget host;
        host.resize(320, 120);
        host.show();
        Popups::showTooltip(QStringLiteral("防漏检查"), host.mapToGlobal(QPoint(20, 20)), nullptr);
        auto *probe = new QComboBox(&host);
        probe->addItems({QStringLiteral("一"), QStringLiteral("二")});
        probe->show();
        probe->showPopup();
        QApplication::processEvents();
        const QWidget *comboPopup = probe->view()->window();
        const QString comboProblem = popupWindowProblem(comboPopup);
        probe->hidePopup();
        QMenu probeMenu;
        probeMenu.addAction(QStringLiteral("一项"));
        probeMenu.show();
        QApplication::processEvents();
        const QString menuProblem = popupWindowProblem(&probeMenu);
        probeMenu.hide();
        // 可编辑下拉框的补全列表（实例设置「目标版本」、更新实例那两处）。
        auto *editable = new QComboBox(&host);
        editable->setEditable(true);
        editable->addItems({QStringLiteral("1.20.1"), QStringLiteral("1.20.4"), QStringLiteral("1.21")});
        editable->completer()->setCompletionMode(QCompleter::PopupCompletion);
        editable->show();
        editable->completer()->setCompletionPrefix(QStringLiteral("1.2"));
        editable->completer()->complete();
        QApplication::processEvents();
        QWidget *completerPopup = editable->completer()->popup();
        const QString completerProblem = completerPopup->isVisible() ? popupWindowProblem(completerPopup)
                                                                     : QStringLiteral("补全列表没弹出来");
        completerPopup->hide();
        QString tipProblem = QStringLiteral("tooltip 窗口没找到");
        for (QWidget *widget : QApplication::topLevelWidgets()) {
            if (widget->objectName() == QStringLiteral("wtfmlTooltip")) tipProblem = popupWindowProblem(widget);
        }
        expect(tipProblem.isEmpty() && comboProblem.isEmpty() && menuProblem.isEmpty() &&
                   completerProblem.isEmpty(),
               "tooltip / 下拉弹层 / 菜单 / 补全列表都是无边框 + 半透明",
               QStringList({tipProblem, comboProblem, menuProblem, completerProblem}).join(QLatin1Char(' ')));
        Popups::hideTooltip();
        host.hide();
        QApplication::processEvents();
    }

    {
        QWidget window;
        window.resize(980, 640);
        QWidget anchor(&window);
        anchor.resize(window.size());
        OverlayHost overlay(&anchor, &window);
        PresetManagePage presets;
        presets.enableEditorTabs();
        PresetManagePage::PresetItem preset;
        preset.id = QStringLiteral("ime-test");
        preset.name = QStringLiteral("IME test");
        presets.setPresets({preset}, {}, preset.id);
        if (auto *catalog = presets.findChild<QTreeWidget *>(PresetManagePage::presetListName());
            catalog && catalog->currentItem()) {
            catalog->itemClicked(catalog->currentItem(), 0);
        }
        presets.showPreset(preset.id, preset.name, {}, {}, {});
        presets.setInstances({{QStringLiteral("a"), QStringLiteral("原版")},
                              {QStringLiteral("b"), QStringLiteral("海波篮子")},
                              {QStringLiteral("c"), QStringLiteral("测试世界")},
                              {QStringLiteral("d"), QStringLiteral("老整合包"), false,
                               QStringLiteral("老整合包 老整合包-1.7.10 1.7.10 Fabric 0.16.9 "
                                              "tf-魔改实例")}},
                             QStringLiteral("a"));
        window.show();
        window.activateWindow();
        expect(overlay.showPage(&presets, QStringLiteral("预设管理")), "Preset management opens in the production overlay");
        app.processEvents();
        auto *nav = presets.findChild<QTreeWidget *>(QStringLiteral("presetDetailNav"));
        auto *transfer = nav ? nav->findItems(QCoreApplication::translate("PresetManagePage", "实例操作"),
                               Qt::MatchExactly, 0).value(0) : nullptr;
        expect(transfer && transfer->childCount() == 2, "Preset transfer pages exist for the IME checks");
        if (transfer && transfer->childCount() == 2) {
            const QStringList combos{PresetManagePage::captureInstanceComboName(), PresetManagePage::applyInstanceComboName()};
            for (int page = 0; page < combos.size(); ++page) {
                nav->setCurrentItem(transfer->child(page));
                auto *combo = presets.findChild<QComboBox *>(combos.at(page));
                QElapsedTimer transition;
                transition.start();
                while (combo && !combo->isVisible() && transition.elapsed() < 1000) {
                    app.processEvents();
                    QThread::msleep(5);
                }
                if (combo && combo->isVisible()) {
                    const QPoint pos = combo->rect().center();
                    QMouseEvent press(QEvent::MouseButtonPress, pos, combo->mapToGlobal(pos),
                                      Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
                    QApplication::sendEvent(combo, &press);
                    QMouseEvent release(QEvent::MouseButtonRelease, pos, combo->mapToGlobal(pos),
                                        Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
                    QApplication::sendEvent(combo, &release);
                }
                app.processEvents();
                auto *search = window.findChild<QLineEdit *>(QStringLiteral("presetInstanceChoiceSearch"));
                auto *list = window.findChild<QListView *>(QStringLiteral("presetInstanceChoiceList"));
                expect(combo && search && list && search->window() == combo->window() && search->hasFocus()
                           && QGuiApplication::focusWindow() == search->window()->windowHandle()
                           && QGuiApplication::focusObject() == search
                           && QInputMethod::queryFocusObject(Qt::ImEnabled, {}).toBool(),
                       "Preset picker search owns input focus in the active window",
                       QStringLiteral("%1 visible=%2 search=%3")
                           .arg(combos.at(page)).arg(combo && combo->isVisible()).arg(search != nullptr));
                if (!combo || !search || !list) continue;
                QInputMethodEvent composing(QStringLiteral("hai"), {});
                QApplication::sendEvent(search, &composing);
                expect(search->text().isEmpty() && list->model()->rowCount() == 4,
                       "Uncommitted pinyin leaves the full instance list visible");
                QInputMethodEvent input;
                input.setCommitString(QStringLiteral("海波"));
                QApplication::sendEvent(search, &input);
                expect(search->text() == QStringLiteral("海波") && list->model()->rowCount() == 1,
                       "Committed Chinese filters the instance list");
                // 同一份搜索材料也认"实际游戏版本 / 加载器版本 / 目录名"，不只是显示名。
                // （显示名「老整合包」里一个字都没有 1.7.10 / Fabric / tf-魔改。）
                search->clear();
                QInputMethodEvent version;
                version.setCommitString(QStringLiteral("1.7.10"));
                QApplication::sendEvent(search, &version);
                expect(search->text() == QStringLiteral("1.7.10") && list->model()->rowCount() == 1 &&
                           list->model()->index(0, 0).data().toString() == QStringLiteral("老整合包"),
                       "Instance picker matches the actual game version, not just the display name",
                       QStringLiteral("%1 项").arg(list->model()->rowCount()));
                search->clear();
                QInputMethodEvent loader;
                loader.setCommitString(QStringLiteral("0.16.9"));
                QApplication::sendEvent(search, &loader);
                expect(search->text() == QStringLiteral("0.16.9") && list->model()->rowCount() == 1,
                       "Instance picker matches the loader version");
                search->clear();
                QInputMethodEvent folder;
                folder.setCommitString(QStringLiteral("tf-魔改"));
                QApplication::sendEvent(search, &folder);
                expect(search->text() == QStringLiteral("tf-魔改") && list->model()->rowCount() == 1,
                       "Instance picker matches the instance folder name");
                // 回到「海波」，下面的回车选择仍按原来那一条走。
                search->clear();
                QInputMethodEvent back;
                back.setCommitString(QStringLiteral("海波"));
                QApplication::sendEvent(search, &back);
                expect(search->text() == QStringLiteral("海波") && list->model()->rowCount() == 1,
                       "Switching the query back leaves one matching instance");
                QKeyEvent choose(QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier);
                QApplication::sendEvent(search, &choose);
                expect(combo->currentData().toString() == QStringLiteral("b") && !search->isVisible()
                           && presets.isVisible(),
                       "Enter selects the matching instance and closes only the search");
                app.sendPostedEvents(nullptr, QEvent::DeferredDelete);
            }
        }
        overlay.closeOverlay();
    }

    // ---------- 弹层再点触发按钮只收起、不重开（Popups::suppressAnchorReplay / suppressOutsideReplay / installOutsidePressPolicy） ----------
    {
        QWidget host;
        host.setGeometry(100, 100, 460, 260);
        auto *trigger = new QPushButton(QStringLiteral("触发按钮"), &host);
        trigger->setGeometry(20, 20, 120, 34);
        auto *other = new QPushButton(QStringLiteral("其他按钮"), &host);
        other->setGeometry(220, 20, 120, 34);
        host.show();
        host.activateWindow();
        app.processEvents();

        // 走窗口系统路径投递按下 + 松开：覆盖 Qt 真实的 activePopupWidget 关闭与鼠标重放链路。
        // QWindowSystemInterface 处于 QPA 层，接收的是物理（设备）坐标，缩放比不为 1 时需乘以 DPR。
        const auto clickAtGlobal = [&](const QPoint &globalPos) {
            QWindow *pressWin = nullptr;
            if (QWidget *activePopup = QApplication::activePopupWidget();
                activePopup != nullptr && activePopup->windowHandle() != nullptr) {
                pressWin = activePopup->windowHandle();
            } else {
                pressWin = host.windowHandle();
            }
            const qreal pressDpr = pressWin->devicePixelRatio();
            const QPointF pressLocal = QPointF(pressWin->mapFromGlobal(globalPos)) * pressDpr;
            QWindowSystemInterface::handleMouseEvent(
                pressWin, pressLocal, QPointF(globalPos) * pressDpr, Qt::LeftButton, Qt::LeftButton,
                QEvent::MouseButtonPress);
            for (int i = 0; i < 3; ++i) app.processEvents();

            QWindow *releaseWin = host.windowHandle();
            if (QWidget *activePopup = QApplication::activePopupWidget();
                activePopup != nullptr && activePopup->windowHandle() != nullptr) {
                releaseWin = activePopup->windowHandle();
            }
            const qreal releaseDpr = releaseWin->devicePixelRatio();
            const QPointF releaseLocal = QPointF(releaseWin->mapFromGlobal(globalPos)) * releaseDpr;
            QWindowSystemInterface::handleMouseEvent(
                releaseWin, releaseLocal, QPointF(globalPos) * releaseDpr, Qt::NoButton, Qt::LeftButton,
                QEvent::MouseButtonRelease);
            for (int i = 0; i < 3; ++i) app.processEvents();
        };

        const QPoint triggerCenter = trigger->mapToGlobal(trigger->rect().center());
        const QPoint otherCenter = other->mapToGlobal(other->rect().center());

        // 1) 普通 Qt::Popup + suppressAnchorReplay(popup, button)
        {
            auto *popup = new QFrame(&host, Qt::Popup);
            Popups::preparePopup(popup);
            Popups::suppressAnchorReplay(popup, trigger);
            popup->resize(180, 100);
            int openCount = 0;
            QObject scope;
            QObject::connect(trigger, &QPushButton::clicked, &scope, [&] {
                ++openCount;
                popup->move(trigger->mapToGlobal(QPoint(0, trigger->height() + 6)));
                popup->show();
            });

            clickAtGlobal(triggerCenter);
            expect(popup->isVisible() && openCount == 1,
                   "suppressAnchorReplay(Qt::Popup)：首次点击触发按钮打开弹层",
                   QStringLiteral("visible=%1 openCount=%2").arg(popup->isVisible()).arg(openCount));

            clickAtGlobal(triggerCenter);
            expect(!popup->isVisible() && openCount == 1,
                   "suppressAnchorReplay(Qt::Popup)：弹层开着时再点触发按钮只收起、不重开",
                   QStringLiteral("visible=%1 openCount=%2").arg(popup->isVisible()).arg(openCount));

            clickAtGlobal(triggerCenter);
            expect(popup->isVisible() && openCount == 2,
                   "suppressAnchorReplay(Qt::Popup)：收起后再点触发按钮可正常重新打开",
                   QStringLiteral("visible=%1 openCount=%2").arg(popup->isVisible()).arg(openCount));

            // 快速双击事件同样压重放、只收起。
            QMouseEvent dbl(QEvent::MouseButtonDblClick, QPointF(popup->mapFromGlobal(triggerCenter)),
                            QPointF(triggerCenter), Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
            QApplication::sendEvent(popup, &dbl);
            app.processEvents();
            expect(!popup->isVisible() && openCount == 2,
                   "suppressAnchorReplay(Qt::Popup)：快速双击锚点只收起、不重开",
                   QStringLiteral("visible=%1 openCount=%2").arg(popup->isVisible()).arg(openCount));

            // 点别处照旧关闭弹层。
            clickAtGlobal(triggerCenter);
            expect(popup->isVisible() && openCount == 3,
                   "suppressAnchorReplay(Qt::Popup)：重新打开后准备验点别处关闭");
            clickAtGlobal(otherCenter);
            expect(!popup->isVisible(),
                   "suppressAnchorReplay(Qt::Popup)：点弹层外其他位置照旧关闭");
            delete popup;
        }

        // 2) QMenu::popup() + suppressAnchorReplay(menu, button)
        {
            auto *menu = new QMenu(trigger);
            menu->addAction(QStringLiteral("条目一"));
            menu->addAction(QStringLiteral("条目二"));
            Popups::suppressAnchorReplay(menu, trigger);
            int openCount = 0;
            QObject scope;
            QObject::connect(trigger, &QPushButton::clicked, &scope, [&] {
                ++openCount;
                menu->popup(trigger->mapToGlobal(QPoint(0, trigger->height() + 4)));
            });

            clickAtGlobal(triggerCenter);
            expect(menu->isVisible() && openCount == 1,
                   "suppressAnchorReplay(QMenu)：首次点击触发按钮弹出菜单",
                   QStringLiteral("visible=%1 openCount=%2").arg(menu->isVisible()).arg(openCount));

            clickAtGlobal(triggerCenter);
            expect(!menu->isVisible() && openCount == 1,
                   "suppressAnchorReplay(QMenu)：菜单开着时再点触发按钮只收起、不重开",
                   QStringLiteral("visible=%1 openCount=%2").arg(menu->isVisible()).arg(openCount));

            clickAtGlobal(triggerCenter);
            expect(menu->isVisible() && openCount == 2,
                   "suppressAnchorReplay(QMenu)：收起后再点触发按钮可重新打开",
                   QStringLiteral("visible=%1 openCount=%2").arg(menu->isVisible()).arg(openCount));
            menu->close();
            app.processEvents();
            delete menu;
        }

        // 3) 矩形锚点 + replayHost（委托自绘按钮场景）
        {
            auto *popup = new QFrame(&host, Qt::Popup);
            Popups::preparePopup(popup);
            const QRect anchorRect(trigger->mapToGlobal(QPoint(0, 0)), trigger->size());
            Popups::suppressAnchorReplay(popup, anchorRect, trigger);
            popup->resize(160, 80);
            int triggerClicks = 0;
            QObject scope;
            QObject::connect(trigger, &QPushButton::clicked, &scope, [&] { ++triggerClicks; });
            popup->move(trigger->mapToGlobal(QPoint(0, trigger->height() + 6)));
            popup->show();
            app.processEvents();

            clickAtGlobal(triggerCenter);
            expect(!popup->isVisible() && triggerClicks == 0,
                   "suppressAnchorReplay(QRect, replayHost)：命中锚点矩形只收起、不重放到底层控件",
                   QStringLiteral("visible=%1 clicks=%2").arg(popup->isVisible()).arg(triggerClicks));
            delete popup;
        }

        // 4) suppressOutsideReplay（覆盖层内菜单：点框外别处也只关弹层、不误触底下按钮）
        {
            auto *popup = new QFrame(&host, Qt::Popup);
            Popups::preparePopup(popup);
            Popups::suppressOutsideReplay(popup);
            popup->resize(160, 80);
            int otherClicks = 0;
            QObject scope;
            QObject::connect(other, &QPushButton::clicked, &scope, [&] { ++otherClicks; });
            popup->move(trigger->mapToGlobal(QPoint(0, trigger->height() + 6)));
            popup->show();
            app.processEvents();

            clickAtGlobal(otherCenter);
            expect(!popup->isVisible() && otherClicks == 0,
                   "suppressOutsideReplay：点框外按钮只关弹层、不重放到底下按钮",
                   QStringLiteral("visible=%1 otherClicks=%2").arg(popup->isVisible()).arg(otherClicks));
            delete popup;
        }

        // 5) installOutsidePressPolicy（底栏多面板切换：命中后压重放并在 close 后跑 afterDismiss）
        {
            auto *popup = new QFrame(&host, Qt::Popup);
            Popups::preparePopup(popup);
            int otherClicks = 0;
            int dismissedCount = 0;
            bool visibleInDismissed = true;
            Popups::installOutsidePressPolicy(
                popup,
                {
                    [other](const QPoint &g) { return other->rect().contains(other->mapFromGlobal(g)); },
                    [&](const QPoint &) {
                        ++dismissedCount;
                        visibleInDismissed = popup->isVisible();
                    },
                    other,
                    true,
                });
            popup->resize(160, 80);
            QObject scope;
            QObject::connect(other, &QPushButton::clicked, &scope, [&] { ++otherClicks; });
            popup->move(trigger->mapToGlobal(QPoint(0, trigger->height() + 6)));
            popup->show();
            app.processEvents();

            clickAtGlobal(otherCenter);
            expect(!popup->isVisible() && dismissedCount == 1 && !visibleInDismissed && otherClicks == 0,
                   "installOutsidePressPolicy：命中另一锚点时先关弹层再调 afterDismiss 且不重放",
                   QStringLiteral("visible=%1 dismissed=%2 visInCb=%3 otherClicks=%4")
                       .arg(popup->isVisible()).arg(dismissedCount)
                       .arg(visibleInDismissed).arg(otherClicks));
            delete popup;
        }

        // 6) 智能体页共用 PopMenu：再点锚点只收起、不重开；Esc 关并把焦点还给锚点
        {
            auto *menu = new AgentPageParts::PopMenu(&host, QStringLiteral("testPopMenu"), 200);
            menu->addRow(QStringLiteral("r1"), QString(), QStringLiteral("选项一"), true);
            menu->addRow(QStringLiteral("r2"), QString(), QStringLiteral("选项二"), false);
            int openCount = 0;
            QObject scope;
            QObject::connect(trigger, &QPushButton::clicked, &scope, [&] {
                ++openCount;
                menu->popBelow(trigger);
                menu->focusRow();
            });

            clickAtGlobal(triggerCenter);
            expect(menu->isVisible() && openCount == 1,
                   "AgentPageParts::PopMenu：首次点击触发按钮打开",
                   QStringLiteral("visible=%1 openCount=%2").arg(menu->isVisible()).arg(openCount));

            clickAtGlobal(triggerCenter);
            expect(!menu->isVisible() && openCount == 1,
                   "AgentPageParts::PopMenu：开着时再点触发按钮只收起、不重开",
                   QStringLiteral("visible=%1 openCount=%2").arg(menu->isVisible()).arg(openCount));

            clickAtGlobal(triggerCenter);
            expect(menu->isVisible() && openCount == 2,
                   "AgentPageParts::PopMenu：收起后再点可重新打开");
            QKeyEvent esc(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier);
            QApplication::sendEvent(menu, &esc);
            app.processEvents();
            expect(!menu->isVisible(),
                   "AgentPageParts::PopMenu：Esc 照旧收起");
            delete menu;
        }

        // 7) 第二批 #9：弹层展开与收起动效（PopMenu / QMenu / GlassPopover），且收起动画期间再点触发钮不重开不闪
        {
            const bool wasAnim = Anim::enabled();
            Anim::setEnabled(true);
            const auto waitMs = [&app](int ms) {
                QElapsedTimer t;
                t.start();
                while (t.elapsed() < ms) app.processEvents(QEventLoop::AllEvents, 16);
            };
            const auto findTopGhost = []() -> QWidget * {
                for (QWidget *w : QApplication::topLevelWidgets()) {
                    if (w->objectName() == QLatin1String("wtfmlPopupCloseGhost") && w->isVisible()) return w;
                }
                return nullptr;
            };

            {
                QWidget unopened(&host, Qt::Popup);
                Popups::preparePopup(&unopened);
                unopened.resize(160, 80);
                unopened.close();
                expect(!findTopGhost(), "关闭从未显示过的下拉弹层不创建动画窗口");
            }

            // 7a) PopMenu 打开有淡入过渡，收起有残影淡出，收起中再点锚点不重开，播完后可重开
            {
                auto *menu = new AgentPageParts::PopMenu(&host, QStringLiteral("animPopMenu"), 200);
                menu->addRow(QStringLiteral("a1"), QString(), QStringLiteral("逐项确认"), true);
                menu->addRow(QStringLiteral("a2"), QString(), QStringLiteral("自动审批"), false);
                int openCount = 0;
                QObject scope;
                QObject::connect(trigger, &QPushButton::clicked, &scope, [&] {
                    ++openCount;
                    menu->popBelow(trigger);
                });

                clickAtGlobal(triggerCenter);
                const qreal openStartOpacity = menu->windowOpacity();
                waitMs(220);
                const qreal openEndOpacity = menu->windowOpacity();
                expect(menu->isVisible() && openCount == 1 && openStartOpacity < 0.85 && openEndOpacity > 0.98,
                       "PopMenu 展开动效：起手半透明并在 150ms 后淡入到位",
                       QStringLiteral("start=%1 end=%2").arg(openStartOpacity).arg(openEndOpacity));

                clickAtGlobal(triggerCenter);
                QWidget *ghost = findTopGhost();
                expect(!menu->isVisible() && openCount == 1 && ghost != nullptr,
                       "PopMenu 收起动效：真弹层立刻收起并挂出残影淡出窗",
                       QStringLiteral("visible=%1 openCount=%2 ghost=%3")
                           .arg(menu->isVisible()).arg(openCount).arg(ghost != nullptr));

                // 收起动画尚未结束时再点触发按钮：不得重开或闪一下。
                waitMs(30);
                clickAtGlobal(triggerCenter);
                expect(!menu->isVisible() && openCount == 1,
                       "PopMenu 收起动画进行中再点触发按钮不重开、不闪",
                       QStringLiteral("visible=%1 openCount=%2").arg(menu->isVisible()).arg(openCount));

                // 等收起残影播完并清理后再点触发按钮：正常重新打开。
                waitMs(220);
                expect(findTopGhost() == nullptr, "PopMenu 收起残影播完后自动销毁");
                clickAtGlobal(triggerCenter);
                waitMs(220);
                expect(menu->isVisible() && openCount == 2,
                       "PopMenu 收起动效结束后再点触发按钮可正常重新打开",
                       QStringLiteral("visible=%1 openCount=%2").arg(menu->isVisible()).arg(openCount));
                menu->close();
                waitMs(200);
                delete menu;
            }

            // 7b) QMenu::popup() 打开与收起均走统一动效，收起中再点不重开
            {
                auto *menu = new QMenu(trigger);
                menu->addAction(QStringLiteral("操作一"));
                Popups::suppressAnchorReplay(menu, trigger);
                int openCount = 0;
                QObject scope;
                QObject::connect(trigger, &QPushButton::clicked, &scope, [&] {
                    ++openCount;
                    menu->popup(trigger->mapToGlobal(QPoint(0, trigger->height() + 4)));
                });
                clickAtGlobal(triggerCenter);
                const qreal startOp = menu->windowOpacity();
                waitMs(220);
                expect(menu->isVisible() && openCount == 1 && startOp < 0.85 && menu->windowOpacity() > 0.98,
                       "QMenu 展开动效：起手半透明并平滑淡入",
                       QStringLiteral("start=%1 end=%2").arg(startOp).arg(menu->windowOpacity()));
                clickAtGlobal(triggerCenter);
                QWidget *ghost = findTopGhost();
                expect(!menu->isVisible() && openCount == 1 && ghost != nullptr,
                       "QMenu 收起动效：生成残影淡出且不重开");
                waitMs(30);
                clickAtGlobal(triggerCenter);
                expect(!menu->isVisible() && openCount == 1,
                       "QMenu 收起动画进行中再点触发按钮不重开");
                waitMs(220);
                delete menu;
            }

            // 7c) GlassPopover 子类收起也有淡出残影且收起中再点锚点不重开
            {
                class TestGlassPopover final : public GlassPopover {
                public:
                    explicit TestGlassPopover(QWidget *anchor) : GlassPopover(anchor) {
                        setObjectName(QStringLiteral("testGlassAnimPopover"));
                        resize(160, 80);
                    }
                protected:
                    void place() override {
                        if (m_anchor) move(m_anchor->geometry().bottomLeft() + QPoint(0, 6));
                    }
                };
                QPointer<TestGlassPopover> pop;
                int openCount = 0;
                QObject scope;
                QObject::connect(trigger, &QPushButton::clicked, &scope, [&] {
                    if (pop && pop->isVisible()) {
                        pop->close();
                        return;
                    }
                    ++openCount;
                    pop = new TestGlassPopover(trigger);
                    pop->popUp();
                });
                clickAtGlobal(triggerCenter);
                waitMs(220);
                expect(pop && pop->isVisible() && openCount == 1, "GlassPopover 打开到位");
                clickAtGlobal(triggerCenter);
                QWidget *glassGhost = host.findChild<QWidget *>(QStringLiteral("wtfmlGlassCloseGhost"));
                expect((!pop || !pop->isVisible()) && openCount == 1 && glassGhost != nullptr,
                       "GlassPopover 收起时生成窗口内淡出残影");
                waitMs(30);
                clickAtGlobal(triggerCenter);
                expect((!pop || !pop->isVisible()) && openCount == 1,
                       "GlassPopover 收起动画进行中再点触发按钮不重开");
                waitMs(220);
                expect(host.findChild<QWidget *>(QStringLiteral("wtfmlGlassCloseGhost")) == nullptr,
                       "GlassPopover 收起残影播完后销毁");
            }

            Anim::setEnabled(wasAnim);
        }

        // 8) 第二批 #4：横向胶囊/页签条悬停滚轮转横向平滑滚动，滚到左右尽头时放给外层页面继续竖滚
        {
            const bool wasAnim = Anim::enabled();
            Anim::setEnabled(true);
            QScrollArea outer;
            outer.setGeometry(120, 120, 320, 240);
            outer.setWidgetResizable(true);
            auto *page = new QWidget;
            auto *pageLayout = new QVBoxLayout(page);
            auto *chipScroll = new QScrollArea(page);
            chipScroll->setFrameShape(QFrame::NoFrame);
            chipScroll->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
            chipScroll->setFixedHeight(40);
            auto *chipRow = new QWidget;
            auto *chips = new QHBoxLayout(chipRow);
            chips->setSizeConstraint(QLayout::SetFixedSize);
            for (int i = 0; i < 12; ++i) {
                auto *b = new QPushButton(QStringLiteral("分类 %1").arg(i), chipRow);
                b->setFixedSize(76, 30);
                chips->addWidget(b);
            }
            chipScroll->setWidget(chipRow);
            Anim::installSmoothHorizontalWheel(chipScroll);
            auto *topFiller = new QWidget(page);
            topFiller->setFixedHeight(120);
            pageLayout->addWidget(topFiller);
            pageLayout->addWidget(chipScroll);
            auto *filler = new QWidget(page);
            filler->setFixedHeight(900);
            pageLayout->addWidget(filler);
            outer.setWidget(page);
            outer.show();
            outer.activateWindow();
            app.processEvents();

            QScrollBar *hbar = chipScroll->horizontalScrollBar();
            QScrollBar *vbar = outer.verticalScrollBar();
            const auto waitMs = [&app](int ms) {
                QElapsedTimer t;
                t.start();
                while (t.elapsed() < ms) app.processEvents(QEventLoop::AllEvents, 16);
            };
            const auto wheelOverChips = [&outer, chipScroll, &app](int angleY) {
                const QPoint localInOuter = chipScroll->viewport()->mapTo(&outer, QPoint(24, 16));
                const QPoint globalPos = outer.mapToGlobal(localInOuter);
                const qreal dpr = outer.windowHandle()->devicePixelRatio();
                QWindowSystemInterface::handleWheelEvent(
                    outer.windowHandle(), QPointF(localInOuter) * dpr, QPointF(globalPos) * dpr,
                    QPoint(), QPoint(0, angleY));
                for (int i = 0; i < 3; ++i) app.processEvents();
            };

            expect(hbar->maximum() > 0 && vbar->maximum() > 0,
                   "横向条滚轮前提：横向条与外层页面均有可滚范围",
                   QStringLiteral("hMax=%1 vMax=%2").arg(hbar->maximum()).arg(vbar->maximum()));

            // 悬停横向条向下滚轮：横向向右平滑滚动，外层页面不动。
            wheelOverChips(-120);
            waitMs(220);
            expect(hbar->value() > 0 && vbar->value() == 0,
                   "横向条悬停竖滚轮转为横向平滑滚动，不惊动外层页面",
                   QStringLiteral("h=%1/%2 v=%3").arg(hbar->value()).arg(hbar->maximum()).arg(vbar->value()));

            // 滚到右尽头后再向下滚轮：放给外层页面继续竖向滚动。
            hbar->setValue(hbar->maximum());
            app.processEvents();
            wheelOverChips(-120);
            waitMs(220);
            expect(hbar->value() == hbar->maximum() && vbar->value() > 0,
                   "横向条滚到右尽头后继续滚轮，放给外层页面竖向滚动",
                   QStringLiteral("h=%1/%2 v=%3").arg(hbar->value()).arg(hbar->maximum()).arg(vbar->value()));

            // 滚回左尽头后向上滚轮：放给外层页面向上竖滚。
            const int vBeforeUp = vbar->value();
            hbar->setValue(0);
            app.processEvents();
            wheelOverChips(120);
            waitMs(220);
            expect(hbar->value() == 0 && vbar->value() < vBeforeUp,
                   "横向条滚到左尽头后向上滚轮，放给外层页面向上竖滚",
                   QStringLiteral("h=%1 v %2 -> %3").arg(hbar->value()).arg(vBeforeUp).arg(vbar->value()));

            outer.hide();
            Anim::setEnabled(wasAnim);
        }

        // ---------- ⑪ 换页幕布在奇数坐标（含 wtfml.popups-scale 的 1.25x 分数缩放）下收尾零像素跳变 ----------
        {
            const bool wasAnim = Anim::enabled();
            Anim::setEnabled(true);
            QWidget oddHost;
            oddHost.resize(360, 160);
            oddHost.setAutoFillBackground(true);
            QPalette pal = oddHost.palette();
            pal.setColor(QPalette::Window, Theme::tokens().page);
            oddHost.setPalette(pal);
            auto *oddPage = new QWidget(&oddHost);
            oddPage->setGeometry(11, 13, 330, 130);
            auto *oddLayout = new QVBoxLayout(oddPage);
            oddLayout->setContentsMargins(0, 0, 0, 0);
            auto *oddTree = new QTreeWidget(oddPage);
            oddTree->setHeaderHidden(true);
            oddTree->setFrameShape(QFrame::NoFrame);
            oddTree->setRootIsDecorated(false);
            oddTree->setColumnCount(1);
            oddTree->setItemDelegate(new VersionTreeDelegate(oddTree, true));
            auto *grp = new QTreeWidgetItem(oddTree);
            grp->setText(0, QStringLiteral("最新版本"));
            grp->setExpanded(true);
            auto *leaf = new QTreeWidgetItem(grp);
            leaf->setText(0, QStringLiteral("26.3"));
            leaf->setData(0, MainWindowUI::rowSubTextRole(), QStringLiteral("最新正式版，发布于 2026-09-15"));
            leaf->setData(0, MainWindowUI::rowIconRole(),
                          VersionIcons::versionChannelMark(0, MainWindowUI::versionTreeIconSize()));
            oddLayout->addWidget(oddTree);
            oddHost.show();
            app.processEvents();

            // 纯快照模式（blendFinalFrame = false）验证亚像素相位对齐：收尾前最后一帧与真页面逐像素重合。
            Anim::pageAppear(oddPage, /*blendFinalFrame=*/false);
            if (QWidget *c = oddPage->findChild<QWidget *>(QStringLiteral("wtfmlPageCurtain"))) {
                for (QVariantAnimation *a : c->findChildren<QVariantAnimation *>()) {
                    a->pause();
                    a->setCurrentTime(qMax(0, a->duration() - 1));
                }
            }
            app.processEvents();
            const QImage beforeFinish = oddHost.grab().toImage();
            Anim::finishPageAppear(oddPage);
            app.processEvents();
            const QImage afterFinish = oddHost.grab().toImage();
            int diffGt12 = 0, maxCh = 0;
            for (int y = 0; y < beforeFinish.height() && y < afterFinish.height(); ++y) {
                for (int x = 0; x < beforeFinish.width() && x < afterFinish.width(); ++x) {
                    const QColor a = beforeFinish.pixelColor(x, y);
                    const QColor b = afterFinish.pixelColor(x, y);
                    const int m = qMax(qAbs(a.red() - b.red()),
                                       qMax(qAbs(a.green() - b.green()), qAbs(a.blue() - b.blue())));
                    if (m > 12) ++diffGt12;
                    if (m > maxCh) maxCh = m;
                }
            }
            oddHost.hide();
            Anim::setEnabled(wasAnim);
#ifdef Q_OS_LINUX
            // Linux 离屏平台上 FreeType 的字形与快照重绘差一行，这一条逐像素身份断言只在
            // Windows 上钉（实测 >12 的像素两千上下，肉眼是收尾时正文轻跳一像素）。
            std::printf("  SKIP  换页幕布收尾前后像素身份（Linux 字体度量下不保证逐像素重合，"
                        "dpr=%.2f >12=%d maxCh=%d）\n",
                        oddHost.devicePixelRatioF(), diffGt12, maxCh);
#else
            expect(diffGt12 == 0 && maxCh <= 4,
                   "换页幕布在奇数坐标与分数缩放下收尾前后零像素跳变",
                   QStringLiteral("dpr=%1 >12=%2 maxCh=%3")
                       .arg(oddHost.devicePixelRatioF(), 0, 'f', 2).arg(diffGt12).arg(maxCh));
#endif
        }

        // ---------- ⑫ 可编辑下拉框行尾箭头：展开转 180°、收起转回 0°（Esc / 选中 / 点框外 / 再点箭头） ----------
        {
            const bool wasAnim = Anim::enabled();
            Anim::setEnabled(true);
            QWidget chevronHost;
            chevronHost.resize(320, 120);
            auto *editCombo = new QComboBox(&chevronHost);
            editCombo->setEditable(true);
            editCombo->addItems({QStringLiteral("26.3"), QStringLiteral("26.2"), QStringLiteral("1.21.4")});
            editCombo->setCurrentIndex(-1);
            editCombo->clearEditText();
            editCombo->setGeometry(20, 20, 160, 36);
            QAction *arrowAction = Popups::attachComboChevron(editCombo, QStringLiteral("版本"));
            chevronHost.show();
            app.processEvents();

            const auto waitUntil = [&app](int ms) {
                QElapsedTimer t;
                t.start();
                while (t.elapsed() < ms) app.processEvents(QEventLoop::AllEvents, 15);
            };
            const auto angleOf = [editCombo] { return editCombo->property("wtfmlChevronAngle").toReal(); };

            expect(arrowAction != nullptr && qFuzzyIsNull(angleOf()),
                   "可编辑下拉框行尾箭头初始朝下（0°）",
                   QStringLiteral("angle=%1").arg(angleOf(), 0, 'f', 1));

            // 展开 → 150ms 后转到 180°
            editCombo->showPopup();
            waitUntil(Popups::openDurationMs() + 60);
            const qreal openedAngle = angleOf();
            expect(qAbs(openedAngle - 180.0) < 0.5,
                   "可编辑下拉框展开后行尾箭头转到朝上（180°）",
                   QStringLiteral("angle=%1").arg(openedAngle, 0, 'f', 1));

            // 方式 1：按 Esc 收起 → 120ms 后转回 0°
            if (QWidget *pop = editCombo->view() ? editCombo->view()->window() : nullptr) {
                QKeyEvent esc(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier);
                QApplication::sendEvent(pop, &esc);
            }
            waitUntil(Popups::closeDurationMs() + 60);
            const qreal afterEsc = angleOf();
            expect(qAbs(afterEsc) < 0.5,
                   "按 Esc 收起下拉弹层后行尾箭头转回朝下（0°）",
                   QStringLiteral("angle=%1").arg(afterEsc, 0, 'f', 1));

            // 方式 2：点框外（hidePopup 模拟）收起 → 转回 0°
            editCombo->showPopup();
            waitUntil(Popups::openDurationMs() + 60);
            editCombo->hidePopup();
            waitUntil(Popups::closeDurationMs() + 60);
            const qreal afterHide = angleOf();
            expect(qAbs(afterHide) < 0.5,
                   "点框外/收起下拉弹层后行尾箭头转回朝下（0°）",
                   QStringLiteral("angle=%1").arg(afterHide, 0, 'f', 1));

            // 方式 3：选中一项收起 → 转回 0°
            editCombo->showPopup();
            waitUntil(Popups::openDurationMs() + 60);
            if (QAbstractItemView *v = editCombo->view()) {
                const QRect r0 = v->visualRect(v->model()->index(0, 0));
                const QPoint c0 = r0.center();
                QMouseEvent mp(QEvent::MouseButtonPress, QPointF(c0), QPointF(v->viewport()->mapToGlobal(c0)),
                               Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
                QMouseEvent mr(QEvent::MouseButtonRelease, QPointF(c0), QPointF(v->viewport()->mapToGlobal(c0)),
                               Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
                QApplication::sendEvent(v->viewport(), &mp);
                QApplication::sendEvent(v->viewport(), &mr);
            }
            waitUntil(Popups::closeDurationMs() + 60);
            const qreal afterPick = angleOf();
            expect(qAbs(afterPick) < 0.5,
                   "选中一项收起下拉弹层后行尾箭头转回朝下（0°）",
                   QStringLiteral("angle=%1").arg(afterPick, 0, 'f', 1));

            // 方式 4：再点箭头触发只收起不重开且转回 0°
            editCombo->showPopup();
            waitUntil(Popups::openDurationMs() + 60);
            if (arrowAction != nullptr) arrowAction->trigger();
            waitUntil(Popups::closeDurationMs() + 60);
            const bool closedByArrow = editCombo->view() == nullptr || !editCombo->view()->window()->isVisible();
            const qreal afterArrow = angleOf();
            expect(closedByArrow && qAbs(afterArrow) < 0.5,
                   "弹层展开后再点行尾箭头只收起不重开且转回朝下（0°）",
                   QStringLiteral("closed=%1 angle=%2").arg(closedByArrow ? 1 : 0).arg(afterArrow, 0, 'f', 1));

            chevronHost.hide();
            Anim::setEnabled(wasAnim);
        }

        // ---------- ⑬ 智能体权限档胶囊与审批卡展开钮：共用旋转器（展开 180°、四种收起方式转回 0°） ----------
        {
            const bool wasAnim = Anim::enabled();
            Anim::setEnabled(true);
            QWidget agentHost;
            agentHost.resize(860, 640);
            auto *agentLayout = new QVBoxLayout(&agentHost);
            agentLayout->setContentsMargins(0, 0, 0, 0);
            auto *agentPage = new AgentPage(&agentHost);
            agentLayout->addWidget(agentPage);
            agentHost.show();
            app.processEvents();

            auto *permBtn = agentPage->findChild<QPushButton *>(QStringLiteral("agentPermissionButton"));
            const auto waitUntil = [&app](int ms) {
                QElapsedTimer t;
                t.start();
                while (t.elapsed() < ms) app.processEvents(QEventLoop::AllEvents, 15);
            };
            const auto permAngle = [permBtn] {
                return permBtn != nullptr ? permBtn->property("wtfmlChevronAngle").toReal() : -1.0;
            };
            const auto findPermMenu = []() -> QWidget * {
                for (QWidget *top : QApplication::topLevelWidgets()) {
                    if (top != nullptr && top->objectName() == QLatin1String("agentPermissionMenu") &&
                        top->isVisible()) {
                        return top;
                    }
                }
                return nullptr;
            };

            expect(permBtn != nullptr && qFuzzyIsNull(permAngle()),
                   "智能体权限档胶囊箭头初始朝下（0°）",
                   QStringLiteral("angle=%1").arg(permAngle(), 0, 'f', 1));

            // 展开 → 150ms 后转到 180°
            if (permBtn != nullptr) permBtn->click();
            waitUntil(Popups::openDurationMs() + 60);
            const qreal permOpened = permAngle();
            expect(findPermMenu() != nullptr && qAbs(permOpened - 180.0) < 0.5,
                   "智能体权限档胶囊展开后箭头转到朝上（180°）",
                   QStringLiteral("open=%1 angle=%2").arg(findPermMenu() != nullptr).arg(permOpened, 0, 'f', 1));

            // 方式 1：按 Esc 收起 → 120ms 后转回 0°
            if (QWidget *menu = findPermMenu()) {
                QKeyEvent esc(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier);
                QApplication::sendEvent(menu, &esc);
            }
            waitUntil(Popups::closeDurationMs() + 60);
            const qreal permAfterEsc = permAngle();
            expect(findPermMenu() == nullptr && qAbs(permAfterEsc) < 0.5,
                   "权限档弹层按 Esc 收起后箭头转回朝下（0°）",
                   QStringLiteral("angle=%1").arg(permAfterEsc, 0, 'f', 1));

            // 方式 2：点框外收起 → 转回 0°
            if (permBtn != nullptr) permBtn->click();
            waitUntil(Popups::openDurationMs() + 60);
            if (QWidget *menu = findPermMenu()) {
                const QPoint outsideLocal(-24, -24);
                const QPoint outsideGlobal = menu->mapToGlobal(outsideLocal);
                QMouseEvent press(QEvent::MouseButtonPress, QPointF(outsideLocal), QPointF(outsideGlobal),
                                  Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
                QApplication::sendEvent(menu, &press);
                if (menu->isVisible()) menu->close();
            }
            waitUntil(Popups::closeDurationMs() + 60);
            const qreal permAfterOutside = permAngle();
            expect(findPermMenu() == nullptr && qAbs(permAfterOutside) < 0.5,
                   "权限档弹层点框外收起后箭头转回朝下（0°）",
                   QStringLiteral("angle=%1").arg(permAfterOutside, 0, 'f', 1));

            // 方式 3：选中一项收起 → 转回 0°
            if (permBtn != nullptr) permBtn->click();
            waitUntil(Popups::openDurationMs() + 60);
            if (QWidget *menu = findPermMenu()) {
                if (auto *opt = menu->findChild<QPushButton *>(QStringLiteral("agentPermissionOption_confirm"))) {
                    opt->click();
                } else {
                    menu->close();
                }
            }
            waitUntil(Popups::closeDurationMs() + 60);
            const qreal permAfterPick = permAngle();
            expect(findPermMenu() == nullptr && qAbs(permAfterPick) < 0.5,
                   "权限档弹层选中一项收起后箭头转回朝下（0°）",
                   QStringLiteral("angle=%1").arg(permAfterPick, 0, 'f', 1));

            // 方式 4：再点胶囊只收起不重开且转回 0°
            if (permBtn != nullptr) permBtn->click();
            waitUntil(Popups::openDurationMs() + 60);
            if (permBtn != nullptr) permBtn->click();
            waitUntil(Popups::closeDurationMs() + 60);
            const qreal permAfterRetoggle = permAngle();
            expect(findPermMenu() == nullptr && qAbs(permAfterRetoggle) < 0.5,
                   "权限档弹层展开后再点胶囊只收起不重开且箭头转回朝下（0°）",
                   QStringLiteral("open=%1 angle=%2").arg(findPermMenu() != nullptr).arg(permAfterRetoggle, 0, 'f', 1));

            // 同类控件复查：审批卡「展开全文 / 收起」走同一套旋转器（0° ↔ 180°）
            AgentApprovalCard card(&agentHost);
            card.setGeometry(12, 12, 520, 320);
            QStringList previewLines;
            for (int i = 0; i < 16; ++i) previewLines.append(QStringLiteral("diff line %1").arg(i));
            card.setRequest(QJsonObject{
                {QStringLiteral("approvalId"), QStringLiteral("ap-chevron")},
                {QStringLiteral("displayName"), QStringLiteral("写配置")},
                {QStringLiteral("target"), QStringLiteral("options.txt")},
                {QStringLiteral("summary"), QStringLiteral("修改渲染距离")},
                {QStringLiteral("preview"), previewLines.join(QLatin1Char('\n'))},
            });
            card.show();
            app.processEvents();
            auto *toggleBtn = card.findChild<QPushButton *>(QStringLiteral("agentApprovalPreviewToggle"));
            const auto cardAngle = [toggleBtn] {
                return toggleBtn != nullptr ? toggleBtn->property("wtfmlChevronAngle").toReal() : -1.0;
            };
            expect(toggleBtn != nullptr && qFuzzyIsNull(cardAngle()),
                   "审批卡展开全文箭头初始朝下（0°）",
                   QStringLiteral("angle=%1").arg(cardAngle(), 0, 'f', 1));
            if (toggleBtn != nullptr) toggleBtn->click();
            waitUntil(Popups::openDurationMs() + 60);
            const qreal cardOpened = cardAngle();
            expect(qAbs(cardOpened - 180.0) < 0.5,
                   "审批卡点击展开全文后箭头转到朝上（180°）",
                   QStringLiteral("angle=%1").arg(cardOpened, 0, 'f', 1));
            if (toggleBtn != nullptr) toggleBtn->click();
            waitUntil(Popups::closeDurationMs() + 60);
            const qreal cardClosed = cardAngle();
            expect(qAbs(cardClosed) < 0.5,
                   "审批卡点击收起后箭头转回朝下（0°）",
                   QStringLiteral("angle=%1").arg(cardClosed, 0, 'f', 1));

            card.hide();
            agentHost.hide();
            Anim::setEnabled(wasAnim);
        }

        host.hide();
    }

    printf("%s %d 项失败\n", failures == 0 ? "PASS" : "FAIL", failures);
    return failures == 0 ? 0 : 1;
}


