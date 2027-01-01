#include "Support.hpp"
#include "MainWindowPageLayout.hpp"
#include "OverlayHost.hpp"

#include <QDialog>
#include <QMainWindow>
#include <QScreen>

// 155：主窗口默认 1024×620、最小 900×590、每次启动导航收起、记住窗口大小（界面这一侧：夹值、
// 设置·外观「窗口大小 · 恢复默认」的置灰与效果）。落盘那一半在
// core_modules/LaunchOptionsTests.cpp 的 ZD2b。
int UiWindowSizeCheck(QApplication &app) {
    using namespace MainWindowPageLayout;
    const auto pump = [&app] {
        app.processEvents();
        app.processEvents();
    };
    const QSize def(kMainWindowDefaultWidth, kMainWindowDefaultHeight);
    const QSize min(kMainWindowMinWidth, kMainWindowMinHeight);
    check(def == QSize(1024, 620) && min == QSize(900, 590), "★ 155 默认 1024×620、最小 900×590",
          QStringLiteral("%1x%2 / %3x%4").arg(def.width()).arg(def.height()).arg(min.width()).arg(min.height()));

    // ---- 夹值：最小尺寸 ≤ 结果 ≤ 屏幕可用区；可用区比最小还小时最小尺寸说了算 ----
    const QSize big(1920, 1040);
    check(MainWindowUI::fittedWindowSize(QSize(1100, 700), big) == QSize(1100, 700), "155 屏幕放得下：记的大小原样用");
    check(MainWindowUI::fittedWindowSize(QSize(300, 200), big) == min, "★ 155 记的值比最小还小：夹到最小尺寸");
    check(MainWindowUI::fittedWindowSize(QSize(5000, 3000), big) == big, "★ 155 记的值比屏幕可用区大：夹到可用区",
          QStringLiteral("%1x%2").arg(MainWindowUI::fittedWindowSize(QSize(5000, 3000), big).width())
              .arg(MainWindowUI::fittedWindowSize(QSize(5000, 3000), big).height()));
    check(MainWindowUI::fittedWindowSize(QSize(1300, 300), big) == QSize(1300, 590), "155 宽高各夹各的");
    check(MainWindowUI::fittedWindowSize(def, QSize(800, 600)) == QSize(900, 600),
          "155 屏幕比最小尺寸还窄：不缩到最小值以下");

    QMainWindow window;
    MainWindowUI ui(&window);
    const QSize avail = window.screen()->availableGeometry().size();
    const QSize fittedDefault = MainWindowUI::fittedWindowSize(def, avail);
    check(window.size() == fittedDefault && window.minimumSize() == min, "★ 155 主窗口按默认大小开、最小尺寸已设",
          QStringLiteral("%1x%2（可用区 %3x%4）").arg(window.width()).arg(window.height()).arg(avail.width()).arg(avail.height()));
    check(ui.titleBar()->isCollapsed() && ui.titleBar()->width() == TitleBar::collapsedRailWidth(),
          "★ 155 默认启动导航收起", QString::number(ui.titleBar()->width()));

    MainWindowUI::restoreWindowSize(&window, QSize());
    check(window.size() == fittedDefault, "155 没记过大小：按默认开");
    MainWindowUI::restoreWindowSize(&window, QSize(100, 100));
    check(window.size() == min, "155 记的值过小：启动时夹到最小尺寸");
    MainWindowUI::restoreWindowSize(&window, QSize(20000, 20000));
    check(window.size() == avail.expandedTo(min), "155 记的值过大：启动时夹到屏幕可用区",
          QStringLiteral("%1x%2").arg(window.width()).arg(window.height()));

    // ---- 最小化 / 离屏污染不能当作可保存尺寸；离屏窗口还原时拉回当前屏 ----
    {
        QMainWindow probe;
        probe.setMinimumSize(min);
        probe.resize(1100, 700);
        probe.show();
        pump();
        const QSize good(1100, 700);
        const QSize backup(1234, 777);
        check(MainWindowUI::windowOnSomeScreen(&probe) &&
                  MainWindowUI::rememberedWindowSize(&probe, backup) == good,
              "★ 155 正常在屏窗口：可保存尺寸取当前正常大小",
              QStringLiteral("记 %1x%2").arg(MainWindowUI::rememberedWindowSize(&probe, backup).width())
                  .arg(MainWindowUI::rememberedWindowSize(&probe, backup).height()));
        probe.showMinimized();
        pump();
        check(MainWindowUI::rememberedWindowSize(&probe, backup) == backup,
              "★ 155 最小化期间不把当前几何当可保存尺寸，沿用最后一次正常尺寸",
              QStringLiteral("%1x%2").arg(MainWindowUI::rememberedWindowSize(&probe, backup).width())
                  .arg(MainWindowUI::rememberedWindowSize(&probe, backup).height()));
        probe.showNormal();
        pump();
        probe.setGeometry(-20000, -20000, min.width(), min.height());
        pump();
        check(!MainWindowUI::windowOnSomeScreen(&probe) && MainWindowUI::rememberedWindowSize(&probe, backup) == backup,
              "★ 155 离屏几何不算可保存尺寸");
        const QScreen *target = probe.screen();
        const QSize expected = MainWindowUI::fittedWindowSize(
            good, target != nullptr ? target->availableGeometry().size() : QSize());
        check(MainWindowUI::ensureWindowOnScreen(&probe, good) && MainWindowUI::windowOnSomeScreen(&probe) &&
                  probe.size() == expected,
              "★ 155 离屏窗口按最后一次正常尺寸拉回当前屏可用区",
              QStringLiteral("几何 %1,%2 %3x%4 / 期望 %5x%6")
                  .arg(probe.x()).arg(probe.y()).arg(probe.width()).arg(probe.height())
                  .arg(expected.width()).arg(expected.height()));
        probe.close();
        pump();
    }

    // ---- 窗口大小一变就通知；最大化时记还原后的大小 ----
    int notified = 0;
    ui.setWindowSizeHandler([&notified] { ++notified; });
    window.show();
    pump();
    const QSize custom = QSize(min.width() + 37, min.height() + 11);
    window.resize(custom);
    pump();
    check(notified > 0 && MainWindowUI::rememberedWindowSize(&window) == custom, "★ 155 改大小后通知存盘，记的是当前大小",
          QStringLiteral("通知 %1 次，记 %2x%3").arg(notified).arg(MainWindowUI::rememberedWindowSize(&window).width())
              .arg(MainWindowUI::rememberedWindowSize(&window).height()));
    QPushButton *reset = ui.getWindowSizeResetButton();
    check(reset != nullptr && reset->objectName() == MainWindowUI::windowSizeResetButtonName() &&
              reset->text() == QStringLiteral("恢复默认"),
          "155 设置·外观有「窗口大小 · 恢复默认」");
    if (reset == nullptr) return 0;
    check(reset->isEnabled(), "★ 155 不是默认大小时「恢复默认」可点");

    // ---- 打开整页时反复最大化，按钮与内容仍然可达。关闭覆盖层后从最大化恢复默认。 ----
    auto *maximize = ui.titleBar()->maximizeButton();
    check(maximize && maximize->isVisible() && window.windowFlags().testFlag(Qt::WindowMaximizeButtonHint),
          "155 主窗口显示最大化按钮");
    if (maximize != nullptr) {
        QDialog page;
        check(ui.overlay()->showPage(&page, QStringLiteral("窗口缩放检查")), "155 打开整页覆盖层");
        pump();
        const auto reachable = [&] {
            const QPoint center = maximize->mapTo(&window, maximize->rect().center());
            return window.childAt(center) == maximize && ui.overlay()->pageOpen() && page.isVisible() &&
                   ui.overlay()->geometry() == ui.overlay()->contentRect();
        };
        notified = 0;
        for (int cycle = 0; cycle < 3; ++cycle) {
            maximize->click();
            pump();
            check(window.isMaximized() && reachable() && maximize->toolTip() == QStringLiteral("还原") &&
                      maximize->accessibleName() == maximize->toolTip(), "155 最大化时整页跟随，按钮切到还原");
            check(notified > 0 && MainWindowUI::rememberedWindowSize(&window, def) == custom,
                  "155 最大化时保存还原后的窗口大小");
            maximize->click();
            pump();
            check(!window.isMaximized() && reachable() && window.size() == custom &&
                      maximize->toolTip() == QStringLiteral("最大化") && maximize->accessibleName() == maximize->toolTip(),
                  "155 还原后整页跟随，尺寸没有漂移，按钮恢复为最大化");
        }
        page.reject();
        pump();
    }
    window.showMaximized();
    pump();
    check(reset->isEnabled() && !MainWindowUI::isDefaultWindowSize(&window), "155 最大化时可恢复默认窗口大小");
    MainWindowUI::resetWindowSize(&window);
    pump();
    const QRect area = window.screen()->availableGeometry();
    const QPoint center = window.frameGeometry().center();
    check(!window.isMaximized() && window.size() == fittedDefault, "★ 155 恢复默认：回到默认大小",
          QStringLiteral("最大化 %1，%2x%3").arg(window.isMaximized()).arg(window.width()).arg(window.height()));
    // offscreen 有系统窗框，边距要等平台回报才准（产品窗口是自绘窗框，没有这层）：容差放到窗框宽。
    const int slack = qMax(window.frameGeometry().width() - window.width(),
                           window.frameGeometry().height() - window.height()) + 1;
    check(qAbs(center.x() - area.center().x()) <= slack && qAbs(center.y() - area.center().y()) <= slack,
          "155 恢复默认后在当前屏幕可用区居中",
          QStringLiteral("窗中心 %1,%2 / 可用区中心 %3,%4（容差 %5）").arg(center.x()).arg(center.y())
              .arg(area.center().x()).arg(area.center().y()).arg(slack));
    check(MainWindowUI::isDefaultWindowSize(&window) && !reset->isEnabled(), "★ 155 已是默认大小：「恢复默认」置灰");
    // 默认 offscreen 屏 800×600，比 1024 窄：恢复默认后的窗不是 1024×620，但它就是这块屏上的默认大小。
    check(avail.width() < def.width() && window.size() != def && MainWindowUI::isDefaultWindowSize(&window) &&
              !reset->isEnabled(),
          "★ 155 屏幕装不下 1024：按可用区夹出来的大小也算默认，「恢复默认」置灰",
          QStringLiteral("可用区 %1x%2，窗 %3x%4").arg(avail.width()).arg(avail.height()).arg(window.width())
              .arg(window.height()));
    window.resize(window.width() + 20, window.height());
    pump();
    check(reset->isEnabled(), "★ 155 窗口大小一变，「恢复默认」跟着变回可点");
    MainWindowUI::resetWindowSize(&window);
    pump();
    check(!reset->isEnabled(), "155 再点恢复默认又置灰");
    window.close();
    return 0;
}
