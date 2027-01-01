/**
 * @file UiWindowChromeCheck.cpp
 * @brief 窗口外框在真 HWND 上的行为：主窗口和每一扇独立窗口都量同一组事。
 *
 * 平台插件必须是 `windows`（CTest 里 wtfml.window-chrome 已设；窗口摆在屏外、不激活，不碰前台）：
 * 1. 空白处判定（`WindowChrome::isDragBlank`）：按钮 / 输入框 / 列表 / 滚动条等控件上永远不是空白，
 *    每扇窗口里都找得到空白点；
 * 2. 顶部条：WM_NCHITTEST 在空白格回 HTCAPTION、在控件格不回；
 * 3. 没有原生子窗口盖住客户区（对子控件调 winId() 会造出来，HTCAPTION 就到不了顶层窗）；
 * 4. 窗口隐藏再显示（HWND 重建）后系统标题栏没有回来（高速下载窗第二次打开带系统标题栏的根因）。
 * 5. 背板：DWM 背板类型跟着档位（亚克力 3、云母 2、别的 1），HWND 重建后照样；亚克力 / 云母档模拟一次失焦
 *    （发 WM_NCACTIVATE FALSE）后非客户区仍是激活态 —— DWM 只在激活态画材质，这就是「失焦不退色」；
 *    别的档、`WTFML_KEEP_BACKDROP_ACTIVE=0` 时照系统默认退成未激活。
 *    另钉住系统材质模型的合成色 = 本机量的那几个数（纯黑 / 纯白 / 棋盘，见 SystemBackdrop.cpp）。
 * 6. 主页风景进出主页时淡入 / 淡出（`Glass::Backdrop::heroOpacity()`）：中途 0<α<1 且单调，终值恰为 0 / 1，
 *    动效关着时直接落到终值。
 * 7. 窗口边（Win11）：客户区铺满窗口矩形（留着非客户区就有 1px 亮边）、Qt 几何对账、三边能拖着缩放、
 *    重开和最大化往返不漂。
 * 8. 游戏内提问的大图（#204）：不拿焦点、鼠标穿得过去；真鼠标不在小图上时自己收起。
 * offscreen 下 2~5、7、8 跳过并明说，1、6 和配方照量。
 */

#include "Support.hpp"

#include "AccountSkinDialog.hpp"
#include "Animations.hpp"
#include "ChromeDialog.hpp"
#include "GameLogWindow.hpp"
#include "GameAskOverlay.hpp"
#include "Glass.hpp"
#include "HudScale.hpp"
#include "OverlayHost.hpp"
#include "Popups.hpp"
#include "SystemBackdrop.hpp"

#include "InstanceUpdateWizard.hpp"
#include "ShellOpenWith.hpp"
#include "UpgradeHistoryDialog.hpp"
#include "UpgradeReportDialog.hpp"
#include "WindowChrome.hpp"
#include "WindowEdge.hpp"
#include "chrome_native.hpp"

#include <QAbstractSlider>
#include <QAbstractSpinBox>
#include <QTabBar>
#include <QElapsedTimer>
#include <algorithm>
#include <functional>
#include <QVBoxLayout>
#include <QScrollArea>
#include <QScrollBar>
#include <QLabel>
#include <QDialog>
#include <QVariantAnimation>

namespace {

/// 主窗口在 ui_check 里是裸 QMainWindow：补上产品 MainWindow::nativeEvent 那一句转发。
class HostWindow : public QMainWindow {
public:
    WindowChrome *chrome = nullptr;

protected:
    bool nativeEvent(const QByteArray &type, void *message, qintptr *result) override {
        if (chrome != nullptr && chrome->handleNativeEvent(message, result)) return true;
        return QMainWindow::nativeEvent(type, message, result);
    }
};

void settle() {
    QEventLoop loop;
    QTimer::singleShot(250, &loop, &QEventLoop::quit);
    loop.exec();
}

void showQuiet(QWidget *window) {
    window->setAttribute(Qt::WA_ShowWithoutActivating);
    window->move(-20000, 200);  // 屏外：不盖用户的屏幕
    window->show();
    settle();
}

bool underControl(const QWidget *under, const QWidget *window) {
    for (const QWidget *w = under; w != nullptr && w != window; w = w->parentWidget()) {
        if (qobject_cast<const QAbstractButton *>(w) || qobject_cast<const QLineEdit *>(w) ||
            qobject_cast<const QAbstractSpinBox *>(w) || qobject_cast<const QComboBox *>(w) ||
            qobject_cast<const QAbstractItemView *>(w) || qobject_cast<const QAbstractSlider *>(w) ||
            qobject_cast<const QTextEdit *>(w) || qobject_cast<const QPlainTextEdit *>(w) ||
            qobject_cast<const QTabBar *>(w)) {
            return true;
        }
    }
    return false;
}

QString className(const QWidget *w) { return QString::fromLatin1(w->metaObject()->className()); }

/// 从 `w` 往上到窗口的类名链，排错时一眼看出点在谁身上。
QString chain(const QWidget *w, const QWidget *window) {
    QStringList names;
    for (; w != nullptr && w != window; w = w->parentWidget()) names << className(w);
    return names.join(QLatin1Char('<'));
}

/// 整窗按 10px 网格扫：控件上永远不是空白，窗口里找得到空白点。
void scanBlank(const QString &name, QWidget *window) {
    int blank = 0;
    QStringList wrong;
    for (int y = 6; y < window->height(); y += 10) {
        for (int x = 6; x < window->width(); x += 10) {
            QWidget *hit = window->childAt(x, y);
            QWidget *under = hit != nullptr ? hit : window;
            const bool isBlank = WindowChrome::isDragBlank(under, window);
            if (underControl(under, window)) {
                if (isBlank) wrong << QStringLiteral("%1(%2,%3)").arg(chain(under, window)).arg(x).arg(y);
            } else if (isBlank) {
                ++blank;
            }
        }
    }
    check(wrong.isEmpty(), QStringLiteral("WC %1 控件上不是空白（点了不会拖窗）").arg(name), wrong.mid(0, 6).join(QLatin1Char(' ')));
    check(blank > 0, QStringLiteral("WC %1 窗口里找得到空白点").arg(name), QString::number(blank));
}

/// 5) 背板：DWM 背板类型跟着档位；模拟一次失焦后，亚克力 / 云母档（开关没关）非客户区仍是激活态，别的情况退成未激活。
/// 切到 `tab`，边等风景淡完边每 8 ms 记一次 `heroOpacity()`（含切之前那一刻和淡完那一刻）。
QList<qreal> sweepHeroFade(Glass::Backdrop *backdrop, const std::function<void()> &act) {
    auto *fade = backdrop->findChild<QVariantAnimation *>(QStringLiteral("glassHeroFade"));
    QList<qreal> seen{backdrop->heroOpacity()};
    act();
    QElapsedTimer clock;
    clock.start();
    while (fade != nullptr && fade->state() != QAbstractAnimation::Stopped && clock.elapsed() < 2000) {
        seen << backdrop->heroOpacity();
        QEventLoop loop;
        QTimer::singleShot(8, &loop, &QEventLoop::quit);
        loop.exec();
    }
    seen << backdrop->heroOpacity();
    return seen;
}

QList<qreal> sweepHeroFade(QTabWidget *tabs, Glass::Backdrop *backdrop, int tab) {
    return sweepHeroFade(backdrop, [tabs, tab] { tabs->setCurrentIndex(tab); });
}

/// `host` 底下那块换页幕布（`Anim::pageAppear()` 摆的）此刻露着没有。
bool curtainShown(const QWidget *host) {
    const QWidget *curtain = host == nullptr ? nullptr
        : host->findChild<QWidget *>(QStringLiteral("wtfmlPageCurtain"), Qt::FindDirectChildrenOnly);
    return curtain != nullptr && curtain->isVisible();
}

/// 风景淡变那一串采样：有中间值、单调（`down` = 往 0 走）、终值恰为 `end`。
void checkHeroSweep(const QList<qreal> &seen, bool down, qreal end, const char *name) {
    bool monotonic = true;
    int middle = 0;
    QStringList trace;
    for (int i = 0; i < seen.size(); ++i) {
        trace << QString::number(seen.at(i), 'f', 3);
        if (seen.at(i) > 0.0 && seen.at(i) < 1.0) ++middle;
        if (i > 0 && (down ? seen.at(i) > seen.at(i - 1) : seen.at(i) < seen.at(i - 1))) monotonic = false;
    }
    check(middle > 0 && monotonic && seen.last() == end, name,
          QStringLiteral("中间值 %1 个 / 单调 %2 / %3").arg(middle).arg(monotonic).arg(trace.join(QLatin1Char(' '))));
}

void checkBackdrop(const QString &name, QWidget *window, const QString &when) {
    const Glass::Mode mode = Glass::effectiveMode();
    const bool system = mode == Glass::Mode::Acrylic || mode == Glass::Mode::Mica;
    const bool keep = system && qEnvironmentVariable("WTFML_KEEP_BACKDROP_ACTIVE") != QLatin1String("0");
    const int dwm = mode == Glass::Mode::Acrylic ? 3 : (mode == Glass::Mode::Mica ? 2 : 1);
    const int type = chromeNativeBackdropType(window);
    chromeNativeSendNcActivate(window, false);
    const int frame = chromeNativeFrameActive(window);
    chromeNativeSendNcActivate(window, true);  // 还原成激活态（真实的键盘焦点不受这两条影响）
    check(type == dwm && frame == (keep ? 1 : 0),
          QStringLiteral("WC %1 %2：背板类型跟档位、失焦后%3").arg(name, when, keep ? QStringLiteral("仍是激活态（不退色）") : QStringLiteral("照常退成未激活")),
          QStringLiteral("%1 DWM=%2 失焦后激活态=%3").arg(Glass::modeName(mode)).arg(type).arg(frame));
}

/// 配方合成色和本机对着系统材质量的数差不过 `tolerance`（每通道）。
bool closeEnough(unsigned got, unsigned want, int tolerance) {
    for (int shift : {16, 8, 0}) {
        if (qAbs(int((got >> shift) & 0xff) - int((want >> shift) & 0xff)) > tolerance) return false;
    }
    return true;
}

void checkRecipes() {
    using SystemBackdrop::Material;
    struct Case {
        Material material;
        bool dark;
        unsigned behind, measured;
        const char *what;
    };
    // 2026-11-12 本机 26200：同一扇窗、DWM 系统背板聚焦态，背后垫纯黑 / 纯白 / 红蓝棋盘（模糊后 #7f007f）量的平均色。
    const Case cases[] = {
        {Material::Acrylic, false, 0x000000, 0x878787, "浅色亚克力 背后纯黑"},  {Material::Acrylic, false, 0xffffff, 0xe3e3e3, "浅色亚克力 背后纯白"},
        {Material::Acrylic, false, 0x7f007f, 0xcd75cd, "浅色亚克力 背后棋盘"},  {Material::Acrylic, true, 0x000000, 0x363636, "深色亚克力 背后纯黑"},
        {Material::Acrylic, true, 0xffffff, 0x929292, "深色亚克力 背后纯白"},   {Material::Acrylic, true, 0x7f007f, 0x931493, "深色亚克力 背后棋盘"},
        {Material::Mica, false, 0x000000, 0xf3f3f3, "浅色云母 明度整个换掉"}, {Material::Mica, true, 0xffffff, 0x202020, "深色云母 明度整个换掉"},
    };
    QStringList off;
    for (const Case &c : cases) {
        const unsigned got = SystemBackdrop::composite(SystemBackdrop::recipe(c.material, c.dark), c.behind);
        if (!closeEnough(got, c.measured, 5)) off << QStringLiteral("%1 #%2≠#%3").arg(QString::fromUtf8(c.what)).arg(got, 6, 16, QLatin1Char('0')).arg(c.measured, 6, 16, QLatin1Char('0'));
    }
    check(off.isEmpty(), "WC 系统材质模型合成色 = 本机量的数（每通道 ±5）", off.join(QLatin1Char(' ')));
    // 对比度现算用的区间要包住两端：浅色亚克力背后纯黑那一下（#878787）是最暗的一档。
    Glass::setMode(Glass::Mode::Acrylic);
    bool darkest = false;
    for (const QColor &c : Glass::systemBackdropRange()) darkest = darkest || c.lightness() <= 0x90;
    check(darkest, "WC 背板区间含背后纯黑那一档（浅色亚克力 #878787，不是旧估计的 #b4）");
}

/// 7) 窗口边：Win11 上客户区铺满整个窗口矩形（留着非客户区，系统就在外面画 1px 没着色的背板 = 亚克力下那圈亮边），
/// Qt 记的几何和 Win32 对得上（对不上内容就错位）。
void checkEdge(const QString &name, QWidget *window, const QString &when) {
    if (!WindowEdge::enabled()) return;
    const QMargins frame = chromeNativeFrame(window);
    const int error = chromeNativeGeometryError(window);
    check(frame.isNull() && error >= 0 && error <= 1,
          QStringLiteral("★ WC %1 %2：客户区铺满窗口矩形，Qt 几何对得上").arg(name, when),
          QStringLiteral("缩进 %1,%2,%3,%4 / 差 %5").arg(frame.left()).arg(frame.top()).arg(frame.right()).arg(frame.bottom()).arg(error));
}

/// 左右下三边和两个下角自己认成缩放边（系统那圈边框没有了）；往里 12px 就还给控件。
void checkEdgeHits(const QString &name, QWidget *window) {
    if (!WindowEdge::enabled()) return;
    const int w = window->width(), h = window->height();
    const QList<int> got{chromeNativeHitTest(window, QPoint(1, h / 2)), chromeNativeHitTest(window, QPoint(w - 2, h / 2)),
                         chromeNativeHitTest(window, QPoint(w / 2, h - 2)), chromeNativeHitTest(window, QPoint(1, h - 2)),
                         chromeNativeHitTest(window, QPoint(w - 2, h - 2))};
    QStringList text;
    for (int ht : got) text << QString::number(ht);
    check(got == chromeHtSides() && chromeNativeHitTest(window, QPoint(12, h / 2)) == chromeHtClient(),
          QStringLiteral("★ WC %1 左 / 右 / 下 / 左下 / 右下都是缩放边，往里 12px 是客户区").arg(name), text.join(QLatin1Char(',')));
}

/// 主窗口点真实按钮，游戏日志窗走系统请求。最大化时内容不出屏，还原后几何原样回来。
void checkMaximizeRoundTrip(const QString &name, QWidget *window, QAbstractButton *button = nullptr) {
    if (!chromeNativeAvailable()) return;
    // 摆进屏内、缩到最小宽：整个在屏外的窗口还原时系统会挪回来；最小宽才量得出「还原被顶宽一圈边框」。
    const QPoint home = window->pos();
    const QSize originalSize = window->size();
    window->move(window->screen()->availableGeometry().topLeft() + QPoint(40, 60));
    window->resize(window->minimumSizeHint().expandedTo(window->minimumSize()));
    settle();
    const QRect before = chromeNativeWindowRect(window);
    if (button != nullptr) button->click();
    else window->showMaximized();
    settle();
    const int error = chromeNativeGeometryError(window);
    const QSize available = window->screen()->availableGeometry().size();
    check(error >= 0 && error <= 1 && window->size() == available, QStringLiteral("★ WC %1 最大化：客户区正好是可用区，Qt 几何对得上").arg(name),
          QStringLiteral("差 %1，窗 %2x%3 / 可用区 %4x%5").arg(error).arg(window->width()).arg(window->height())
              .arg(available.width()).arg(available.height()));
    if (button != nullptr) {
        const QPoint restore = button->mapTo(window, button->rect().center());
        check(window->isMaximized() && chromeNativeHitTest(window, restore) == chromeHtClient() &&
                  chromeNativeHitTest(window, QPoint(window->width() / 2, 20)) == chromeHtCaption(),
              "WC 最大化主窗口的还原按钮可点，空白标题栏交给系统拖动还原");
        button->click();
    } else {
        window->showNormal();
    }
    settle();
    checkEdge(name, window, QStringLiteral("最大化再还原"));
    const QRect after = chromeNativeWindowRect(window);
    check(after == before, QStringLiteral("★ WC %1 最大化再还原：位置大小原样").arg(name),
          QStringLiteral("%1,%2 %3x%4 → %5,%6 %7x%8").arg(before.x()).arg(before.y()).arg(before.width()).arg(before.height())
              .arg(after.x()).arg(after.y()).arg(after.width()).arg(after.height()));
    window->move(home);
    window->resize(originalSize);
}

/// @p ownMove 自己拖窗的窗口（主窗口）：顶部条和导航轨一格都不回 HTCAPTION（回了就进系统移动循环、带出贴靠）。
void checkWindow(const QString &name, QWidget *window, bool cycleByClose = true, bool ownMove = false) {
    showQuiet(window);
    scanBlank(name, window);

    if (!chromeNativeAvailable()) {
        std::printf("  SKIP  WC %s 真 HWND 那几项（平台插件不是 windows）\n", qUtf8Printable(name));
        return;
    }
    // ---- 2) 顶部一行：控件格不回 HTCAPTION、空白格回 HTCAPTION ----
    int caption = 0;
    QStringList stolen;
    for (int x = 8; x < window->width() - 8; x += 6) {
        const QPoint p(x, 14);
        QWidget *hit = window->childAt(p);
        const int ht = chromeNativeHitTest(window, p);
        if (hit != nullptr && underControl(hit, window)) {
            if (ht == chromeHtCaption()) stolen << QStringLiteral("%1(%2)").arg(className(hit)).arg(x);
        } else if (ht == chromeHtCaption()) {
            ++caption;
        }
    }
    check(stolen.isEmpty(), QStringLiteral("WC %1 顶部条上的按钮格不被当成标题栏（点得动）").arg(name), stolen.mid(0, 6).join(QLatin1Char(' ')));
    if (ownMove) {
        check(caption == 0 && stolen.isEmpty(), QStringLiteral("★ UI问题 #2 %1 顶部条没有一格回 HTCAPTION（拖窗自己搬，不进系统移动循环，没有贴靠）").arg(name),
              QString::number(caption));
        const int top = chromeNativeHitTest(window, QPoint(window->width() / 2, 0));
        check(top >= chromeHtTop() && top <= chromeHtTop() + 2, QStringLiteral("UI问题 #2 %1 上沿那一圈仍是缩放边").arg(name),
              QString::number(top));
    } else {
        check(caption >= 5, QStringLiteral("WC %1 顶部条的空白格回 HTCAPTION（拖得动）").arg(name), QString::number(caption));
    }
    // ---- 3) 没有原生子窗口盖住 ----
    check(chromeNativeChildCount(window) == 0 && chromeNativeMouseReachesWindow(window, QPoint(window->width() / 2, 14)) == 1,
          QStringLiteral("WC %1 没有原生子窗口盖住客户区").arg(name), QString::number(chromeNativeChildCount(window)));
    // ---- 4) 标题栏收掉，隐藏再显示两次也一样 ----
    check(chromeNativeCaptionHeight(window) == 0, QStringLiteral("WC %1 第一次显示没有系统标题栏").arg(name),
          QString::number(chromeNativeCaptionHeight(window)));
    checkBackdrop(name, window, QStringLiteral("第一次显示"));
    checkEdge(name, window, QStringLiteral("第一次显示"));
    checkEdgeHits(name, window);
    const QRect firstRect = chromeNativeWindowRect(window);
    for (int round = 2; round <= 3; ++round) {
        // 对话框关窗口走 close / reject：Qt 会销毁平台窗口，再 show 时 HWND 是新建的。
        // 主窗口 close 会走产品的 closeEvent 一整套，这里的 HostWindow 只是壳，用 hide。
        cycleByClose ? static_cast<void>(window->close()) : window->hide();
        settle();
        window->show();
        window->raise();  // 产品里 open() 是 show + raise + activateWindow
        settle();
        check(chromeNativeCaptionHeight(window) == 0, QStringLiteral("WC %1 第 %2 次显示没有系统标题栏").arg(name).arg(round),
              QString::number(chromeNativeCaptionHeight(window)));
        checkBackdrop(name, window, QStringLiteral("第 %1 次显示").arg(round));
        checkEdge(name, window, QStringLiteral("第 %1 次显示").arg(round));
        const QRect rect = chromeNativeWindowRect(window);
        check(rect == firstRect, QStringLiteral("★ WC %1 第 %2 次显示位置大小不漂").arg(name).arg(round),
              QStringLiteral("%1,%2 %3x%4 → %5,%6 %7x%8").arg(firstRect.x()).arg(firstRect.y()).arg(firstRect.width()).arg(firstRect.height())
                  .arg(rect.x()).arg(rect.y()).arg(rect.width()).arg(rect.height()));
    }
}

}  // namespace

int UiWindowChromeCheck(QApplication &) {
    // 产品里这些窗口都以主窗口为 parent 开出来（带 owner 的顶层窗：关闭时 Qt 会销毁平台窗口，
    // 再打开是新建的 HWND）；这里照样挂在主窗口下，才测得到「第二次打开」。
    checkRecipes();  // 顺带把档位定在亚克力：下面每扇窗口都按亚克力量背板
    HostWindow window;
    MainWindowUI ui(&window);
    window.chrome = ui.chrome();
    window.resize(1100, 760);
    checkWindow(QStringLiteral("主窗口"), &window, false, true);
    auto *maximize = ui.titleBar()->maximizeButton();
    check(maximize != nullptr, "WC 主窗口有最大化按钮");
    checkMaximizeRoundTrip(QStringLiteral("主窗口"), &window, maximize);
    if (chromeNativeAvailable()) {
        QString detail;
        check(chromeNativeIconicMessagesGuarded(window.chrome, &detail),
              "★ WC 最小化窗口：WM_MOVE / SIZE_RESTORED 被消费，WM_DPICHANGED 的 -32000 建议矩形被夹回屏内",
              detail);
    }
    // 主窗口的五页（主页 / 管理 / 下载 / 设置 / 智能体）各扫一遍。
    if (QTabWidget *tabs = ui.getTabWidget()) {
        for (int i = 1; i < tabs->count(); ++i) {
            tabs->setCurrentIndex(i);
            settle();
            scanBlank(QStringLiteral("主窗口·%1页").arg(tabs->tabText(i)), &window);
        }
        tabs->setCurrentIndex(0);
        settle();
    }
    // 导航轨：自己拖窗之后一格都不回 HTCAPTION。
    if (chromeNativeAvailable() && ui.titleBar() != nullptr) {
        TitleBar *rail = ui.titleBar();
        int railCaption = 0;
        QStringList stolen;
        for (int y = 60; y < rail->height() - 4; y += 8) {
            const QPoint p = rail->mapTo(&window, QPoint(rail->width() / 2, y));
            QWidget *hit = window.childAt(p);
            const int ht = chromeNativeHitTest(&window, p);
            if (hit != nullptr && underControl(hit, &window)) {
                if (ht == chromeHtCaption()) stolen << QString::number(y);
            } else if (ht == chromeHtCaption()) {
                ++railCaption;
            }
        }
        check(stolen.isEmpty() && railCaption == 0, QStringLiteral("★ UI问题 #2 主窗口 导航轨一格都不回 HTCAPTION（没有贴靠）"),
              QStringLiteral("空白 %1 / 误吞 %2").arg(railCaption).arg(stolen.join(QLatin1Char(','))));
    }
    // ---- 6) 主页风景淡入 / 淡出（#68）----
    if (QTabWidget *tabs = ui.getTabWidget(); tabs != nullptr) {
        auto *backdrop = window.findChild<Glass::Backdrop *>();
        const int home = MainWindowUI::homeTabIndex();
        const int away = MainWindowUI::settingsTabIndex();
        tabs->setCurrentIndex(home);
        settle();
        // 上面隐藏再显示过；摆在屏外的窗口重显后 Windows 不一定送 WM_PAINT，没画过的 Backdrop 按「还没上屏」
        // 直接跳终值（启动 / 从托盘回来不淡）。先画一帧 = 已经上过屏。
        window.grab();
        check(backdrop != nullptr && backdrop->heroOpacity() == 1.0, "WC 风景淡变 起点：停在主页时风景不透明度恰为 1",
              backdrop != nullptr ? QString::number(backdrop->heroOpacity()) : QStringLiteral("没有 Backdrop"));
        if (backdrop != nullptr) {
            Anim::setEnabled(true);
            checkHeroSweep(sweepHeroFade(tabs, backdrop, away), true, 0.0,
                           "WC 风景淡变 主页→设置：中途 0<α<1、单调变小、终值恰为 0");
            checkHeroSweep(sweepHeroFade(tabs, backdrop, home), false, 1.0,
                           "WC 风景淡变 设置→主页：中途 0<α<1、单调变大、终值恰为 1");
            Anim::setEnabled(false);
            tabs->setCurrentIndex(away);
            const qreal off = backdrop->heroOpacity();
            tabs->setCurrentIndex(home);
            const qreal on = backdrop->heroOpacity();
            check(off == 0.0 && on == 1.0, "WC 风景淡变 动效关着：换页当下直接落到终值（0 / 1，不经中间值）",
                  QStringLiteral("出 %1 / 回 %2").arg(off).arg(on));
            settle();
        }
        // ---- 6b) 主页上开整页（账号页那条路，体验反馈2 第 1、2 条）：和导航轨换页同一发过渡 ----
        OverlayHost *overlay = ui.overlay();
        if (backdrop != nullptr && overlay != nullptr) {
            tabs->setCurrentIndex(home);
            settle();
            window.grab();
            Anim::setEnabled(true);
            QDialog page;
            auto *pageBox = new QVBoxLayout(&page);
            pageBox->addWidget(new QLabel(QStringLiteral("整页过渡检查"), &page));
            QWidget *pageFrame = nullptr;
            bool curtainOnOpen = false;
            QColor overlayPixel, backdropPixel;
            checkHeroSweep(sweepHeroFade(backdrop, [&] {
                               overlay->showPage(&page, QStringLiteral("整页过渡检查"));
                               for (QWidget *w = &page; w != nullptr && w != overlay; w = w->parentWidget()) {
                                   if (w->parentWidget() == overlay) pageFrame = w;
                               }
                               curtainOnOpen = curtainShown(pageFrame);
                               // 覆盖层自己那一笔底和整窗底同一个像素：风景层也在里面（不然淡变被整块挡住）。
                               QImage mine(overlay->size(), QImage::Format_ARGB32_Premultiplied);
                               mine.fill(Qt::transparent);
                               overlay->render(&mine, QPoint(), QRegion(), QWidget::RenderFlags());
                               QImage under(overlay->size(), QImage::Format_ARGB32_Premultiplied);
                               under.fill(Qt::transparent);
                               backdrop->render(&under, QPoint(), QRegion(QRect(overlay->mapTo(backdrop, QPoint()), overlay->size())),
                                                QWidget::RenderFlags());
                               const QPoint mid(overlay->width() / 2, overlay->height() / 2);
                               overlayPixel = mine.pixelColor(mid);
                               backdropPixel = under.pixelColor(mid);
                           }),
                           true, 0.0, "WC 整页过渡 主页开整页：风景中途 0<α<1、单调变小、终值恰为 0");
            check(curtainOnOpen, "WC 整页过渡 开页那一刻整页挂着换页幕布（内容淡入上抬，不硬切）");
            const auto near = [](const QColor &a, const QColor &b) {
                return qAbs(a.red() - b.red()) <= 3 && qAbs(a.green() - b.green()) <= 3 && qAbs(a.blue() - b.blue()) <= 3;
            };
            check(near(overlayPixel, backdropPixel), "WC 整页过渡 覆盖层铺的底带着正在淡的风景（和整窗底同色）",
                  QStringLiteral("覆盖层 %1 / 整窗底 %2").arg(overlayPixel.name(), backdropPixel.name()));
            // 开页半路弹提示：过渡收到终点，风景不回来，覆盖层铺整页底（不透出底下的主页）。
            overlay->closeOverlay();
            settle();
            tabs->setCurrentIndex(home);
            settle();
            window.grab();
            const auto cornerAlpha = [overlay] {
                QImage shot(overlay->size(), QImage::Format_ARGB32_Premultiplied);
                shot.fill(Qt::transparent);
                overlay->render(&shot, QPoint(), QRegion(), QWidget::RenderFlags());
                return shot.pixelColor(4, overlay->height() - 4).alpha();
            };
            const QList<qreal> promptSweep = sweepHeroFade(backdrop, [&] {
                overlay->showPage(&page, QStringLiteral("整页过渡检查"));
                overlay->openPrompt();
                check(!curtainShown(pageFrame), "WC 整页过渡 换页半路弹提示：幕布收到终点，底图不是半透明的中间帧");
            });
            bool neverBack = true;
            for (int i = 1; i < promptSweep.size(); ++i) neverBack = neverBack && promptSweep.at(i) <= promptSweep.at(i - 1);
            check(neverBack && !backdrop->heroShown() && backdrop->heroOpacity() == 0.0,
                  "WC 整页过渡 提示叠在整页上：主页风景一路淡到 0，不回来",
                  QString::number(backdrop->heroOpacity()));
            // 底下那块的不透明度和整页单独开着时一样（亚克力 / 云母档本来就半透，不能拿 255 比）。
            const int promptAlpha = cornerAlpha();
            overlay->closeOverlay();  // 收提示，回到那一页
            settle();
            const int pageAlpha = cornerAlpha();
            check(promptAlpha >= pageAlpha && pageAlpha > 0,
                  "WC 整页过渡 提示叠在整页上：覆盖层先铺整页底（不透出底下的主页）",
                  QStringLiteral("提示 %1 / 整页 %2").arg(promptAlpha).arg(pageAlpha));
            checkHeroSweep(sweepHeroFade(backdrop, [&] {
                               overlay->closeOverlay();
                               curtainOnOpen = curtainShown(tabs);
                           }),
                           false, 1.0, "WC 整页过渡 返回主页：风景中途 0<α<1、单调变大、终值恰为 1");
            check(curtainOnOpen, "WC 整页过渡 返回那一刻主页挂着换页幕布（和导航轨换页同一发）");
            // 6c) 开页第一帧就是最终版面：幕布在 showPage() 里当场拍快照，那一刻页里控件的几何
            // 必须和稳定后一致（差 ≤1px）。账号与外观页：套在滚动区里、按宽窄换横排 / 竖排，
            // 首次打开（刚建出来、布局还没算过、未登录）和再次打开（已建好、两个离线账号）各量一次；
            // 窗口 902x801（真机 1127x1001 物理像素 / 125%，正落在中宽两栏那一档）。
            // 顺带量中宽版面：皮肤、披风两组整个落在窗口里、页面不用滚，立绘撑开右栏、右边不空一大片。
            {
                const QSize oldSize = window.size();
                window.resize(902, 801);
                settle();
                auto *account = new AccountSkinDialog(&window);
                const auto keyRects = [account] {
                    QList<QRect> rects;
                    for (const QString &name : {AccountSkinDialog::addAccountButtonName(), AccountSkinDialog::offlineNameEditName(),
                                                AccountSkinDialog::viewerName(), AccountSkinDialog::variantComboName()}) {
                        const auto *w = account->findChild<QWidget *>(name);
                        rects << (w != nullptr ? QRect(w->mapTo(account, QPoint()), w->size()) : QRect());
                    }
                    return rects;
                };
                for (const char *pass : {"首次打开", "再次打开"}) {
                    if (QByteArray(pass) == "再次打开") {
                        account->setAccounts({{QStringLiteral("offline-steve"), QStringLiteral("Steve"), {}, true, true},
                                              {QStringLiteral("offline-alex"), QStringLiteral("Alex"), {}, false, true}});
                    }
                    account->showOfflineAddRow();
                    overlay->showPage(account, AccountSkinDialog::windowTitle());
                    const bool curtained = curtainShown(pageFrame);
                    const QList<QRect> atOpen = keyRects();
                    QEventLoop wait;
                    QTimer::singleShot(400, &wait, &QEventLoop::quit);
                    wait.exec();
                    const QList<QRect> settled = keyRects();
                    int drift = 0;
                    QStringList trace;
                    for (int i = 0; i < atOpen.size(); ++i) {
                        const QRect a = atOpen.at(i), b = settled.at(i);
                        drift = std::max({drift, qAbs(a.x() - b.x()), qAbs(a.y() - b.y()), qAbs(a.width() - b.width()),
                                          qAbs(a.height() - b.height())});
                        trace << QStringLiteral("(%1,%2 %3x%4→%5,%6 %7x%8)")
                                     .arg(a.x()).arg(a.y()).arg(a.width()).arg(a.height())
                                     .arg(b.x()).arg(b.y()).arg(b.width()).arg(b.height());
                    }
                    check(curtained && drift <= 1,
                          QStringLiteral("WC 整页过渡 账号页%1：过渡第一帧就是最终版面（页签 / 名字框 / 立绘 / 皮肤下拉框差 ≤1px）")
                              .arg(QString::fromUtf8(pass)),
                          QStringLiteral("幕布 %1 / 差 %2 px %3").arg(curtained).arg(drift).arg(trace.join(QLatin1Char(' '))));
                    const auto *looks = account->findChild<QWidget *>(QStringLiteral("accountLooksPane"));
                    const auto *viewer = account->findChild<QWidget *>(AccountSkinDialog::viewerName());
                    const auto *scroll = pageFrame->findChild<QScrollArea *>();
                    const int looksBottom = looks != nullptr ? looks->mapTo(&window, QPoint(0, looks->height())).y() : -1;
                    const int rightGap = viewer != nullptr ? account->width() - viewer->mapTo(account, QPoint(viewer->width(), 0)).x() : -1;
                    check(looks != nullptr && scroll != nullptr && looksBottom > 0 && looksBottom <= window.height() &&
                              scroll->verticalScrollBar()->maximum() == 0,
                          QStringLiteral("WC 账号页中宽 %1：皮肤 / 披风两组整个落在 902x801 窗口里，页面不用滚").arg(QString::fromUtf8(pass)),
                          QStringLiteral("披风组底 %1 / 窗高 %2 / 滚动上限 %3").arg(looksBottom).arg(window.height())
                              .arg(scroll != nullptr ? scroll->verticalScrollBar()->maximum() : -1));
                    check(viewer != nullptr && viewer->width() > 208 && rightGap >= 0 && rightGap <= 64,
                          QStringLiteral("WC 账号页中宽 %1：两栏不整列堆叠，立绘放大撑满右栏、右边不留大片空白").arg(QString::fromUtf8(pass)),
                          QStringLiteral("立绘宽 %1 / 右边留白 %2").arg(viewer != nullptr ? viewer->width() : -1).arg(rightGap));
                    overlay->closeOverlay();
                    QEventLoop back;
                    QTimer::singleShot(400, &back, &QEventLoop::quit);
                    back.exec();
                }
                delete account;
                window.resize(oldSize);
                settle();
            }
            Anim::setEnabled(false);
            settle();
        }
    }
    {
        UpgradeHistoryDialog dialog(&window);
        checkWindow(QStringLiteral("升级历史窗"), &dialog);
    }
    {
        UpgradeReportDialog dialog(&window);
        checkWindow(QStringLiteral("升级报告窗"), &dialog);
    }
    {
        GameLogWindow log(QStringLiteral("check"), &window);
        checkWindow(QStringLiteral("游戏日志窗"), &log, false);
        checkMaximizeRoundTrip(QStringLiteral("游戏日志窗"), &log);
    }
    {
        InstanceUpdateWizard wizard(new QWidget, new QWidget, new QWidget, new QWidget);
        checkWindow(QStringLiteral("实例更新向导"), &wizard);
    }
    // 原理图信息窗 / 模组预设确认窗是 src/ 里的 ChromeDialog 子类，ui 验证工程不链它们；
    // 它们和下面这个基类同壳，TL1（UiTopLevelDialogChecks）钉住继承关系。
    {  // 基类本身（所有 ChromeDialog 子类的共同壳）
        ChromeDialog dialog(&window);
        checkWindow(QStringLiteral("ChromeDialog"), &dialog);
    }
    // ---- 5b) 换档跟着换背板；回退开关 WTFML_KEEP_BACKDROP_ACTIVE=0；窗口正失焦时换进亚克力要补回激活态 ----
    if (chromeNativeAvailable()) {
        const QString main = QStringLiteral("主窗口");
        Glass::setMode(Glass::Mode::Mica);
        settle();
        checkBackdrop(main, &window, QStringLiteral("换到云母"));
        Glass::setMode(Glass::Mode::Scene);
        settle();
        checkBackdrop(main, &window, QStringLiteral("换到风景底"));
        qputenv("WTFML_KEEP_BACKDROP_ACTIVE", "0");
        Glass::setMode(Glass::Mode::Acrylic);
        settle();
        checkBackdrop(main, &window, QStringLiteral("WTFML_KEEP_BACKDROP_ACTIVE=0"));
        chromeNativeSendNcActivate(&window, false);  // 开关关着时失焦：DWM 按未激活画平色
        qunsetenv("WTFML_KEEP_BACKDROP_ACTIVE");
        window.chrome->applyFrame();  // 撤掉开关后重贴（档位没变 Theme 不一定重贴，手动贴一次）
        settle();
        if (Glass::systemBackdrop()) {  // 没有系统背板（Win10、Server）时亚克力落到风景底，本来就不补
            check(chromeNativeFrameActive(&window) == 1, "WC 主窗口 失焦时重贴外框补回激活态（不等下一次得焦点）",
                  QString::number(chromeNativeFrameActive(&window)));
        }
        checkBackdrop(main, &window, QStringLiteral("撤掉开关"));
    }

    // ---- UI问题 #1：浮层不用原生阴影（矩形），改由跟圆角同形的阴影窗垫在后面 ----
    if (chromeNativeAvailable()) {
        QFrame popup(&window, Qt::Popup);
        Popups::preparePopup(&popup);
        check(popup.windowFlags().testFlag(Qt::NoDropShadowWindowHint),
              "★ UI问题 #1 Qt::Popup 浮层关掉了原生（矩形）阴影");
        popup.setAttribute(Qt::WA_ShowWithoutActivating, true);
        popup.setGeometry(-4000, -4000, 200, 120);
        popup.show();
        settle();
        QWidget *shadow = nullptr;
        for (QWidget *top : QApplication::topLevelWidgets()) {
            if (top->objectName() == QStringLiteral("wtfmlPopupShadow")) shadow = top;
        }
        check(shadow != nullptr && shadow->isVisible() && shadow->geometry().contains(popup.geometry()) &&
                  shadow->width() > popup.width() && shadow->height() > popup.height(),
              "★ UI问题 #1 浮层上屏后有一块比它大一圈的阴影窗垫在后面",
              shadow != nullptr ? QStringLiteral("阴影 %1x%2 / 浮层 %3x%4").arg(shadow->width()).arg(shadow->height())
                                      .arg(popup.width()).arg(popup.height())
                                : QStringLiteral("没找到"));
        popup.hide();
        settle();
        check(shadow != nullptr && !shadow->isVisible(), "UI问题 #1 浮层收起，阴影窗跟着收起");
    }

    // ---- 8) 游戏内提问的大图 ----
    if (chromeNativeAvailable()) {
        const QRect away(-20000, 0, 2560, 1440);  // 屏外：不盖用户的屏幕，真鼠标也到不了
        HudScale::setScreensForTest({{away, away}});
        GameAskOverlay overlay;
        overlay.setBounds(away);
        GameAskView view;
        view.card = true;
        view.title = QStringLiteral("一步");
        view.picture = QImage(1080, 550, QImage::Format_RGB32);
        view.picture.fill(Qt::darkGreen);
        overlay.setView(view);
        overlay.setShown(true);
        QWidget *card = overlay.cardWindow(), *big = overlay.pictureWindow();
        const QPoint at = overlay.buttonRect(GameAskOverlay::Button::Picture).center();
        for (const auto type : {QEvent::MouseButtonPress, QEvent::MouseButtonRelease}) {
            QMouseEvent event(type, at - card->pos(), at, Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
            QApplication::sendEvent(card, &event);
        }
        check(big->isVisible() && chromeNativePassive(big) == 1, "WC 游戏内提问的大图：不拿焦点，鼠标穿得过去");
        settle();
        settle();
        check(!big->isVisible(), "WC 游戏内提问的大图：真鼠标不在小图上，自己收起");
        overlay.setShown(false);
        HudScale::setScreensForTest({});
    }

    // ---- 原生子窗口的来源：对子控件调 winId() 的后果，和「打开方式」挂的那个 owner ----
    {
        HostWindow plain;
        auto *central = new QWidget;
        auto *child = new QLabel(QStringLiteral("子控件"), central);
        plain.setCentralWidget(central);
        plain.resize(500, 300);
        showQuiet(&plain);
        QWidget *owner = ShellOpenWith::ownerWindow(child);
        check(owner == &plain, "WC 「打开方式」挂在顶层窗上（不是子控件）");
        if (chromeNativeAvailable()) {
            owner->winId();
            settle();
            check(chromeNativeChildCount(&plain) == 0, "WC 对顶层窗取 winId() 不造原生子窗口");
            child->winId();  // 对照：旧写法
            settle();
            check(chromeNativeChildCount(&plain) > 0 && chromeNativeMouseReachesWindow(&plain, QPoint(250, 150)) == 0,
                  "WC 对照：对子控件取 winId() 会造出盖住客户区的原生子窗口（本组断言抓的就是它）");
        }
    }
    return g_fail == 0 ? 0 : 1;
}


