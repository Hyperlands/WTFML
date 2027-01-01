/**
 * @file UiWindowMotionCheck.cpp
 * @brief 开关程序「雾散开」（`ui/WindowMotion`）：
 * 1. 开场：`armOpening()` 把四组内容藏起（占位）、柔光关掉、品牌标空着；时间线跑完各组回到原位且可见、
 *    占位标记还原、柔光从淡渐亮到原色（#310）、品牌标写完、风景淡到 1、幕布都收掉。
 * 2. 关窗合雾：动效关着 / 不可见 / 最小化时直接放行；正常时第一次拦下、途中再关吞掉、播完自己关窗，
 *    Done 之后不再拦。
 * 3. `PageCurtain` 放开负偏移之后，换页那一发照旧：内容顶边从不被裁掉（偏移从不为负）。
 * 4. 浮入幕布跟着目标走（#171）：目标半路挪位、改尺寸，幕布跟到新矩形；收掉之后才回调 done。
 */

#include "Support.hpp"

#include "Animations.hpp"
#include "Glass.hpp"
#include "TitleBar.hpp"
#include "WindowMotion.hpp"

#include <QCheckBox>
#include <QCloseEvent>
#include <QProgressBar>
#include <QScrollBar>
#include <QSettings>
#include <QGraphicsDropShadowEffect>
#include <QMainWindow>
#include <QVariantAnimation>

namespace {

void wait(int ms) {
    QEventLoop loop;
    QTimer::singleShot(ms, &loop, &QEventLoop::quit);
    loop.exec();
}

bool curtainShown(const QWidget *root) {
    for (const QWidget *w : root->findChildren<QWidget *>(QStringLiteral("wtfmlPageCurtain")))
        if (w->isVisible()) return true;
    return false;
}

/// 主页摆一份「当前实例」，启动行（含柔光）才建得出来。
void fillHome(MainWindowUI &ui) {
    MainWindowUI::HomeQuickItem item;
    item.key = QStringLiteral("demo");
    item.name = QStringLiteral("1.21.4 Fabric");
    item.detail = QStringLiteral("Fabric 0.16.9 · 1.21.4");
    item.current = true;
    ui.setHomeQuickRows({item}, {item}, {item});
    ui.setHomeQuickMode(MainWindowUI::HomeQuickMode::Current);
}

QStringList groupNames() {
    return {MainWindowUI::homeHeroTitleName(), MainWindowUI::homeHeroQuoteName(), MainWindowUI::skinViewerName(),
            MainWindowUI::homeCurrentPickerName(), QStringLiteral("homeCurrentLaunch"),
            QStringLiteral("homeCurrentEdit")};
}

}  // namespace

int UiWindowMotionCheck(QApplication &) {
    // ---- 1) 开场时间线 ----
    {
        // 对照：同样一扇主窗口，动效关着直接上屏，量各组的终态几何。
        QMainWindow reference;
        MainWindowUI referenceUi(&reference);
        fillHome(referenceUi);
        reference.resize(1100, 760);
        reference.show();
        wait(200);
        QHash<QString, QRect> expected;
        for (const QString &name : groupNames())
            if (QWidget *w = reference.findChild<QWidget *>(name); w != nullptr && w->isVisibleTo(&reference))
                expected.insert(name, w->geometry());
        reference.hide();

        Anim::setEnabled(true);
        QMainWindow window;
        MainWindowUI ui(&window);
        fillHome(ui);
        window.resize(1100, 760);
        QHash<QString, bool> retainBefore;
        for (const QString &name : expected.keys())
            if (QWidget *w = window.findChild<QWidget *>(name))
                retainBefore.insert(name, w->sizePolicy().retainSizeWhenHidden());
        auto *launch = window.findChild<QWidget *>(QStringLiteral("homeCurrentLaunch"));
        auto *glow = launch != nullptr ? qobject_cast<QGraphicsDropShadowEffect *>(launch->graphicsEffect()) : nullptr;
        const QColor glowColor = glow != nullptr ? glow->color() : QColor();
        auto *logo = window.findChild<TitleBarButton *>(QStringLiteral("titleBarLogo"));
        auto *backdrop = window.findChild<Glass::Backdrop *>();

        WindowMotion::armOpening(&window);
        QStringList notHidden;
        for (const QString &name : expected.keys())
            if (QWidget *w = window.findChild<QWidget *>(name); w == nullptr || w->isVisibleTo(&window)) notHidden << name;
        check(expected.contains(QStringLiteral("homeCurrentLaunch")) && expected.contains(MainWindowUI::homeHeroTitleName()) &&
                  glow != nullptr && backdrop != nullptr,
              "开场 夹具：主页有问候、启动行（带柔光），下面几条不是空过",
              QStringLiteral("%1 组：%2").arg(expected.size()).arg(expected.keys().join(QLatin1Char(','))));
        check(!expected.isEmpty() && notHidden.isEmpty(),
              "开场 首帧前四组内容都藏起来（名字和 MainWindowUI 对得上）",
              QStringLiteral("%1 组 / 没藏 %2").arg(expected.size()).arg(notHidden.join(QLatin1Char(','))));
        check(glow == nullptr || !glow->isEnabled(), "开场 首帧前启动按钮的柔光关着（幕布盖不住它）");
        check(logo != nullptr && logo->writeProgress() == 0.0, "开场 首帧前品牌标空着（写到 0）",
              logo != nullptr ? QString::number(logo->writeProgress()) : QStringLiteral("没有品牌标"));

        window.show();
        // 时间线最长一条约 800 ms（启动行浮完 600 ms 后柔光再淡 180 ms），留足余量。
        // 途中逐帧看：柔光亮着时，启动按钮那一格不能还压着幕布（#171：幕布格子里是没柔光的底板，
        // 下沿两角缺一块）。
        int glowUnderCurtain = 0;
        QList<qreal> glowAlphas;
        {
            QElapsedTimer clock;
            clock.start();
            while (clock.elapsed() < 1400) {
                if (glow != nullptr && glow->isEnabled() && launch != nullptr && launch->parentWidget() != nullptr)
                    for (const QWidget *c : launch->parentWidget()->findChildren<QWidget *>(
                             QStringLiteral("wtfmlPageCurtain"), Qt::FindDirectChildrenOnly))
                        if (c->isVisible() && c->geometry().intersects(launch->geometry())) ++glowUnderCurtain;
                // #310：柔光要从 0 渐到原色（kGlowMs），不能一开就满。记下开着时的每一次取样。
                if (glow != nullptr && glow->isEnabled()) glowAlphas << glow->color().alphaF();
                wait(8);
            }
        }
        check(glowUnderCurtain == 0, "开场 启动按钮的柔光等它那块幕布收掉才亮（#171 下沿两角）",
              QStringLiteral("柔光亮着、幕布还在的取样 %1 次").arg(glowUnderCurtain));
        {
            // #310：渐亮那条 QVariantAnimation 起止值类型不一（double 0.0 / float alphaF()）时 Qt 不插值、
            // 一次 valueChanged 都不发，柔光 setEnabled(true) 那一刻就按原色满亮，阴影「跳」出来。
            const qreal full = glowColor.alphaF();
            const bool rampsUp = !glowAlphas.isEmpty() && glowAlphas.first() < full * 0.5 &&
                                 std::any_of(glowAlphas.cbegin(), glowAlphas.cend(),
                                             [full](qreal a) { return a > 0.05 && a < full - 0.05; });
            QStringList seen;
            for (qreal a : std::as_const(glowAlphas).mid(0, 12)) seen << QString::number(a, 'f', 2);
            check(rampsUp, "开场 启动按钮的柔光从淡到原色渐亮，不是一开就满（#310 阴影跳变）",
                  QStringLiteral("原色 %1 / 开着时的取样 %2").arg(full, 0, 'f', 2).arg(seen.join(QLatin1Char(' '))));
        }

        QStringList moved, hidden, retain;
        for (auto it = expected.cbegin(); it != expected.cend(); ++it) {
            QWidget *w = window.findChild<QWidget *>(it.key());
            if (w == nullptr || !w->isVisible()) {
                hidden << it.key();
                continue;
            }
            if (w->geometry() != it.value())
                moved << QStringLiteral("%1 %2,%3→%4,%5").arg(it.key()).arg(it.value().x()).arg(it.value().y())
                             .arg(w->geometry().x()).arg(w->geometry().y());
            if (w->sizePolicy().retainSizeWhenHidden() != retainBefore.value(it.key())) retain << it.key();
        }
        check(hidden.isEmpty() && moved.isEmpty(), "开场 跑完各组都可见、几何和不播动效时一模一样",
              QStringLiteral("没出来 %1 / 挪了 %2").arg(hidden.join(QLatin1Char(',')), moved.join(QLatin1Char(';'))));
        check(retain.isEmpty(), "开场 跑完「藏起来也占位」标记还原成原来的值", retain.join(QLatin1Char(',')));
        check(!curtainShown(&window), "开场 跑完幕布都收掉了（露出的是真控件）");
        check(glow == nullptr || (glow->isEnabled() && qAbs(glow->color().alphaF() - glowColor.alphaF()) < 0.01 &&
                                  glow->color().rgb() == glowColor.rgb()),
              "开场 跑完柔光开着、颜色和透明度还原",
              glow != nullptr ? QStringLiteral("%1 → %2").arg(glowColor.name(QColor::HexArgb), glow->color().name(QColor::HexArgb))
                              : QStringLiteral("这扇窗没有柔光"));
        check(logo != nullptr && logo->writeProgress() == 1.0, "开场 跑完品牌标写完（平常的样子）",
              logo != nullptr ? QString::number(logo->writeProgress()) : QString());
        check(backdrop != nullptr && backdrop->heroShown() && backdrop->heroOpacity() == 1.0,
              "开场 跑完主页风景淡到 1",
              backdrop != nullptr ? QString::number(backdrop->heroOpacity()) : QStringLiteral("没有 Backdrop"));
        window.hide();
        Anim::setEnabled(false);
    }

    // ---- 2) 关窗合雾：拦下 / 放行 ----
    {
        QWidget window;
        window.resize(320, 200);
        WindowMotion::CloseFog state = WindowMotion::CloseFog::Idle;
        const auto intercept = [&]() {
            QCloseEvent event;
            event.accept();
            const bool held = WindowMotion::interceptClose(&window, &event, state);
            return held && !event.isAccepted();
        };

        window.show();
        wait(50);
        check(!intercept() && state == WindowMotion::CloseFog::Idle, "关窗 动效关着（测试截图）：直接放行");
        Anim::setEnabled(true);
        window.hide();
        check(!intercept() && state == WindowMotion::CloseFog::Idle, "关窗 窗口不可见：直接放行");
        window.showMinimized();
        wait(50);
        check(!window.isMinimized() || (!intercept() && state == WindowMotion::CloseFog::Idle),
              "关窗 最小化：直接放行", QStringLiteral("isMinimized %1").arg(window.isMinimized()));
        window.showNormal();
        wait(50);
        const bool first = intercept();
        check(first && state == WindowMotion::CloseFog::Running, "关窗 正常：第一次拦下，开始合雾");
        const bool again = intercept();
        check(again && state == WindowMotion::CloseFog::Running, "关窗 合雾途中再关一次：吞掉，等它播完");
        wait(500);
        check(state == WindowMotion::CloseFog::Done && !window.isVisible(), "关窗 合雾播完自己关窗（第二次 close 放行）",
              QStringLiteral("state %1 / visible %2").arg(int(state)).arg(window.isVisible()));
        window.show();
        wait(50);
        check(!intercept(), "关窗 Done 之后不再拦");
        Anim::setEnabled(false);
    }

    // ---- 3) 换页幕布：负偏移放开之后，换页的内容顶边从不被裁 ----
    {
        QWidget host;
        host.resize(120, 80);
        QPalette hostPalette = host.palette();
        hostPalette.setColor(QPalette::Window, Qt::black);
        host.setPalette(hostPalette);
        auto *page = new QWidget(&host);
        page->setGeometry(0, 0, 120, 80);
        page->setAutoFillBackground(true);
        QPalette pagePalette = page->palette();
        pagePalette.setColor(QPalette::Window, Qt::white);
        page->setPalette(pagePalette);
        auto *band = new QWidget(page);  // 顶边一条红：偏移若为负，它会被裁出幕布、一帧里找不到
        band->setGeometry(0, 0, 120, 3);
        band->setAutoFillBackground(true);
        QPalette bandPalette = band->palette();
        bandPalette.setColor(QPalette::Window, Qt::red);
        band->setPalette(bandPalette);
        host.show();
        wait(50);

        Anim::setEnabled(true);
        Anim::pageAppear(page);
        int frames = 0, missing = 0;
        QElapsedTimer clock;
        clock.start();
        while (curtainShown(&host) && clock.elapsed() < 2000) {
            const QImage shot = host.grab().toImage();
            bool red = false;
            for (int y = 0; y < shot.height() && !red; ++y) {
                const QColor c = shot.pixelColor(60, y);
                red = c.red() > c.green() + 20 && c.red() > c.blue() + 20;
            }
            ++frames;
            if (!red) ++missing;
            wait(8);
        }
        Anim::setEnabled(false);
        check(frames > 0 && missing == 0, "换页 幕布负偏移放开后：每一帧内容顶边那条都在（偏移从不为负）",
              QStringLiteral("取样 %1 帧 / 顶边丢了 %2 帧").arg(frames).arg(missing));
    }

    // ---- 4) 浮入幕布跟着目标走（#171）：开窗首帧之后业务数据才灌进来，目标会被布局挪位、改尺寸；
    //         幕布还停在旧框里的话，旧底板盖住挪过去的真控件（立绘头顶漏出一截、身子框在旧底色里）。
    {
        QWidget host;
        host.resize(240, 200);
        auto *target = new QWidget(&host);
        target->setGeometry(20, 20, 60, 80);
        host.show();
        wait(50);

        Anim::setEnabled(true);
        Anim::riseIn(target, 0, 400, 18.0);
        wait(40);
        target->setGeometry(100, 70, 90, 110);  // 半路被布局挪走、变大
        wait(60);
        QWidget *curtain = nullptr;
        for (QWidget *c : host.findChildren<QWidget *>(QStringLiteral("wtfmlPageCurtain"), Qt::FindDirectChildrenOnly))
            if (c->isVisible()) curtain = c;
        check(curtain != nullptr && curtain->geometry() == target->geometry(),
              "浮入 目标半路挪位、改尺寸：幕布跟到新矩形上（不停在旧框里）",
              curtain != nullptr ? QStringLiteral("幕布 %1,%2 %3x%4 / 目标 %5,%6 %7x%8")
                                       .arg(curtain->x()).arg(curtain->y()).arg(curtain->width()).arg(curtain->height())
                                       .arg(target->x()).arg(target->y()).arg(target->width()).arg(target->height())
                                 : QStringLiteral("没有可见的幕布"));
        wait(500);  // 上一发（400 ms）先收完
        bool doneCalled = false;
        Anim::riseIn(target, 0, 60, 18.0, [&doneCalled]() { doneCalled = true; });
        wait(300);
        check(doneCalled && !curtainShown(&host), "浮入 幕布收掉之后才回调 done");
        Anim::setEnabled(false);
    }
    // 中途开「减少动态效果」时，Qt 动画和手动采样的进度条都要收尾。
    {
        const bool wasEnabled = Anim::enabled();
        QSettings settings;
        const QString key = QStringLiteral("Look/ReduceMotion");
        const QVariant saved = settings.value(key);
        settings.remove(key);
        check(!Anim::reduceMotionSetting(), "未配置时保留原有动效");
        QMainWindow window;
        MainWindowUI ui(&window);
        auto *reduce = window.findChild<QCheckBox *>(QStringLiteral("reduceMotionCheck"));
        check(reduce && !reduce->isChecked(), "外观设置提供默认关闭的「减少动态效果」");
        if (reduce) {
            QWidget host;
            auto *target = new QPushButton(&host);
            host.show();
            wait(10);
            int finished = 0;
            int clicked = 0;
            QObject::connect(target, &QPushButton::clicked, &host, [&] { ++clicked; });
            Anim::setEnabled(true);
            Anim::setManualClockForTest(true);
            QProgressBar progress;
            progress.setRange(0, 100);
            Anim::smoothProgress(&progress, 10);
            Anim::smoothProgress(&progress, 80);
            QScrollBar scroll;
            scroll.setRange(0, 100);
            Anim::smoothScrollTo(&scroll, 80, 5000);
            Anim::riseIn(target, 0, 5000, 12.0, [&] { ++finished; });
            reduce->click();
            check(!Anim::enabled() && Anim::reduceMotionSetting() && progress.value() == 80 && scroll.value() == 80,
                  "切换后记住偏好，滚动与进度立刻到达目标");
            Anim::smoothProgress(&progress, 90);
            QApplication::processEvents();
            check(progress.value() == 90, "过渡收尾不覆盖新到的进度");
            check(finished == 1 && !curtainShown(&host) && target->isVisible(),
                  "切换后收掉尚在浮入的幕布，完成回调仅一次");
            Anim::setManualClockForTest(false);
            Anim::pageAppear(target);
            Anim::riseIn(target, 500, 5000, 12.0, [&] { ++finished; });
            Anim::fogClose(&host, 5000, 10, [&] { ++finished; });
            target->click();
            check(finished == 3 && !curtainShown(&host) && clicked == 1,
                  "跳过过渡时直接完成，按钮可操作");
            reduce->click();
            check(Anim::enabled() && !Anim::reduceMotionSetting(), "关闭「减少动态效果」立即恢复动效");
        }
        if (saved.isValid()) settings.setValue(key, saved);
        else settings.remove(key);
        Anim::setEnabled(wasEnabled);
    }
    return g_fail == 0 ? 0 : 1;
}
