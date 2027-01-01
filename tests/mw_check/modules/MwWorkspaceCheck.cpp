#include "Support.hpp"
#include "HomeQuickLimit.hpp"
#include "ListRowDelegate.hpp"
#include "controllers/HomeQuickController.hpp"
#include "controllers/MainWindowViewData.hpp"
#include "controllers/TaskDetailController.hpp"
#include "manage/ModpackInstallReport.hpp"
#include "manage/ModpackCompletion.hpp"
#include "controllers/ImportController.hpp"
#include "controllers/LauncherPreferencesController.hpp"
#include "controllers/ResourceInstallController.hpp"
#include "controllers/InstanceDialogController.hpp"
#include "SettingsPageParts.hpp"
#include "TitleBar.hpp"
#include "Glass.hpp"
#include "Animations.hpp"
#include "settings/LauncherSettings.hpp"
#include "update/UpdateStatus.hpp"
#include <QDesktopServices>
#include <QElapsedTimer>
#include <QKeyEvent>
#include <QTranslator>
#include <QScopeGuard>
namespace {
/// 接住 QDesktopServices::openUrl()，测试里不真开浏览器。
struct UrlCatcher : QObject {
    Q_OBJECT
public:
    QUrl last;
public slots:
    void open(const QUrl &url) { last = url; }
};

/// 「关于」页的启动器更新：每种状态的文字、按钮与点击去向，更新方式存取。
void checkLauncherUpdatePanel(QApplication &app) {
    using S = UpdateState;
    using P = UpdateProblem;
    QMainWindow window;
    MainWindowUI ui(&window);
    LauncherSettings settings;
    check(settings.launcherUpdateMode() == LauncherUpdateMode::Automatic, "启动器更新：默认是自动更新");
    // 手动检查会真发请求：指到本机没人监听的端口。
    LauncherPreferencesController controller(&ui, &settings, nullptr, nullptr, nullptr,
                                             {.releaseApiUrl = QUrl(QStringLiteral("http://127.0.0.1:9/"))});
    window.resize(900, 590);
    window.show();
    ui.getTabWidget()->setCurrentIndex(MainWindowUI::settingsTabIndex());
    ui.showSettingsCategory(QStringLiteral("about"));
    app.processEvents();
    auto *primary = ui.aboutCheckUpdateButton();
    auto *side = window.findChild<QPushButton *>(QStringLiteral("aboutReleaseLink"));
    auto *text = window.findChild<QLabel *>(QStringLiteral("aboutUpdateStatus"));
    if (!primary || !side || !text) {
        check(false, "启动器更新：按钮与状态行都在");
        return;
    }
    UrlCatcher urls;
    QDesktopServices::setUrlHandler(QStringLiteral("https"), &urls, "open");
    const auto unset = qScopeGuard([] { QDesktopServices::unsetUrlHandler(QStringLiteral("https")); });
    QString sent;
    using C = LauncherPreferencesController;
    QObject::connect(&controller, &C::updateCheckRequested, &window, [&] { sent = QStringLiteral("check"); });
    QObject::connect(&controller, &C::updateDownloadRequested, &window, [&] { sent = QStringLiteral("download"); });
    QObject::connect(&controller, &C::updateRestartRequested, &window, [&] { sent = QStringLiteral("restart"); });

    const QString v = QStringLiteral("0.8.2");
    const QString tag = QStringLiteral("v0.8.2");
    const QString tagPage = MainWindowUI::aboutSourceUrl() + QStringLiteral("/releases/tag/v0.8.2");
    struct Case {
        UpdateStatus status;
        const char *text;
        const char *primary;  // 空 = 不显示
        const char *side;
        const char *sent;     // 点主按钮发什么；open = 打开发布页
    };
    const Case cases[] = {
        {{S::Idle, P::None, {}, {}}, "尚未检查更新。", "检查更新", "", "check"},
        {{S::Checking, P::None, {}, {}}, "正在检查更新…", "检查更新", "", ""},
        {{S::UpToDate, P::None, v, tag}, "当前已是最新正式版。", "检查更新", "", "check"},
        {{S::Newer, P::None, v, tag}, "当前版本高于最新正式版 0.8.2。", "检查更新", "", "check"},
        {{S::Available, P::None, v, tag}, "发现新版本 0.8.2。", "下载更新", "版本记录", "download"},
        {{S::Downloading, P::None, v, tag, 42, 100}, "正在下载新版本 0.8.2（42%）。", "", "", ""},
        {{S::Downloading, P::None, v, tag, 42, 0}, "正在下载新版本 0.8.2。", "", "", ""},
        {{S::Ready, P::None, v, tag}, "新版本 0.8.2 已就绪，将在退出启动器后替换。", "立即重启更新", "", "restart"},
        {{S::ManualOnly, P::None, v, tag}, "发现新版本 0.8.2。", "打开发布页", "", "open"},
        {{S::Failed, P::Network, {}, {}}, "无法检查或下载更新，请稍后重试。", "重试", "打开发布页", "check"},
        {{S::Failed, P::Network, v, tag}, "无法检查或下载更新，请稍后重试。", "重试", "打开发布页", "download"},
        {{S::Failed, P::NotPublished, {}, {}}, "暂无可用的正式版本。", "检查更新", "", "check"},
        {{S::Failed, P::Invalid, v, tag}, "更新文件校验失败，未安装。", "重试", "打开发布页", "download"},
        {{S::Failed, P::NotWritable, v, tag}, "启动器所在文件夹无法写入，请手动下载新版本。", "打开发布页", "", "open"},
        {{S::Failed, P::DiskFull, v, tag}, "磁盘空间不足，无法下载更新。", "重试", "", "download"},
        {{S::Failed, P::SelfCheck, v, tag}, "新版本无法在本机运行，已保留当前版本。", "打开发布页", "", "open"},
    };
    const auto place = [&](const QWidget *w) { return QRect(w->mapTo(&window, QPoint()), w->size()); };
    // 切页动画期间坐标还在变：连续 200ms 不动才当基准。
    QRect settled;
    QElapsedTimer still;
    still.start();
    pumpUntil([&] {
        const QRect now = place(primary);
        if (now != settled) {
            settled = now;
            still.restart();
        }
        return still.elapsed() > 200;
    }, 5000);
    const QRect primaryAt = place(primary);
    const QRect textAt = place(text);
    for (const Case &c : cases) {
        ui.setLauncherUpdateStatus(c.status);
        app.processEvents();
        const QString wantPrimary = QString::fromUtf8(c.primary);
        const QString wantSide = QString::fromUtf8(c.side);
        check(text->text() == QString::fromUtf8(c.text) && primary->isVisible() == !wantPrimary.isEmpty() &&
                  (wantPrimary.isEmpty() || primary->text() == wantPrimary) &&
                  side->isVisible() == !wantSide.isEmpty() && (wantSide.isEmpty() || side->text() == wantSide) &&
                  primary->isEnabled() == (c.status.state != S::Checking),
              "启动器更新：状态的文字和按钮", text->text());
        check((!primary->isVisible() || (place(primary) == primaryAt && primary->width() >= primary->sizeHint().width())) &&
                  (!side->isVisible() || side->width() >= side->sizeHint().width()) &&
                  text->mapTo(&window, QPoint()) == textAt.topLeft(),
              "启动器更新：换状态时按钮和状态行不挪位置，按钮文字放得下",
              QStringLiteral("%1 主按钮 x=%2 宽=%3（基准 x=%4 宽=%5，要 %6）状态行 y=%7（基准 %8）")
                  .arg(text->text()).arg(place(primary).x()).arg(primary->width()).arg(primaryAt.x())
                  .arg(primaryAt.width()).arg(primary->sizeHint().width()).arg(place(text).y()).arg(textAt.y()));
        sent.clear();
        urls.last.clear();
        primary->click();
        const QString want = QString::fromUtf8(c.sent);
        check(want == QStringLiteral("open") ? urls.last == QUrl(tagPage) && sent.isEmpty()
                                             : sent == want && urls.last.isEmpty(),
              "启动器更新：主按钮的去向", text->text() + QStringLiteral(" → ") + sent + urls.last.toString());
    }
    ui.setLauncherUpdateStatus({S::Available, P::None, v, tag});
    urls.last.clear();
    side->click();
    check(urls.last == QUrl(tagPage), "启动器更新：版本记录打开新版本的发布页", urls.last.toString());

    QComboBox *combo = ui.launcherUpdateModeCombo();
    QStringList names;
    for (int i = 0; i < combo->count(); ++i) names << combo->itemText(i);
    check(names == QStringList{QStringLiteral("自动更新"), QStringLiteral("仅提示"), QStringLiteral("关闭")} &&
              combo->currentIndex() == 0,
          "启动器更新：三档文字与默认选中", names.join(QLatin1Char('/')));
    QList<LauncherUpdateMode> modes;
    QObject::connect(&controller, &C::launcherUpdateModeChanged, &window, [&](LauncherUpdateMode m) { modes << m; });
    const QString key = QStringLiteral("launcher/updateMode");
    for (const auto &[mode, stored] : {std::pair{LauncherUpdateMode::NotifyOnly, "notify"},
                                       std::pair{LauncherUpdateMode::Off, "off"},
                                       std::pair{LauncherUpdateMode::Automatic, "automatic"}}) {
        combo->setCurrentIndex(combo->findData(int(mode)));
        check(LauncherSettings().launcherUpdateMode() == mode && !modes.isEmpty() && modes.last() == mode &&
                  QSettings().value(key).toString() == QLatin1String(stored),
              "启动器更新：选中即落盘并发信号", QSettings().value(key).toString());
    }
    settings.setLauncherUpdateMode(LauncherUpdateMode::Off);
    MainWindowUI reopened(new QMainWindow(&window));
    LauncherPreferencesController again(&reopened, &settings, nullptr, nullptr, nullptr, {});
    check(reopened.launcherUpdateModeCombo()->currentData().toInt() == int(LauncherUpdateMode::Off),
          "启动器更新：重新打开时选中已存的一档");
    settings.setLauncherUpdateMode(LauncherUpdateMode::Automatic);
    QSettings().setValue(key, QStringLiteral("unknown"));
    check(LauncherSettings().launcherUpdateMode() == LauncherUpdateMode::Automatic, "启动器更新：认不出的值按自动更新");
    QSettings().remove(key);
}

/// 只翻主页那一行，看英文宽度。
class HintTranslator : public QTranslator {
public:
    bool isEmpty() const override { return false; }
    QString translate(const char *, const char *source, const char *, int) const override {
        return qstrcmp(source, "新版本 %1") == 0 ? QStringLiteral("Version %1 available") : QString();
    }
};

/// 主页「新版本」提示：各档位各状态出不出现、位置、点击、换页、拖窗区。
void checkHomeUpdateHint(QApplication &app) {
    using S = UpdateState;
    using P = UpdateProblem;
    using M = LauncherUpdateMode;
    QSettings().remove(QStringLiteral("launcher/updateNotifiedVersion"));
    QMainWindow window;
    MainWindowUI ui(&window);
    LauncherSettings settings;
    LauncherPreferencesController controller(&ui, &settings, nullptr, nullptr, nullptr, {});
    window.resize(900, 590);
    window.show();
    QTabWidget *tabs = ui.getTabWidget();
    tabs->setCurrentIndex(MainWindowUI::homeTabIndex());
    TitleBarButton *hint = ui.titleBar()->updateHint();
    QWidget *strip = ui.titleBar()->captionStrip();
    QComboBox *combo = ui.launcherUpdateModeCombo();
    const auto setMode = [&](M mode) { combo->setCurrentIndex(combo->findData(int(mode))); };
    const auto settled = [&](bool shown) {
        // 「不出现」也等一会儿：淡入有 250ms，刚设完必然还没露出来。
        if (shown) return pumpUntil([&] { return hint->isVisible() && hint->contentOpacity() >= 1.0; }, 3000);
        pumpUntil([] { return false; }, 60);
        return !hint->isVisible();
    };
    pumpUntil([&] { return Glass::Backdrop::of(strip)->heroOpacity() >= 1.0; }, 3000);

    const QString v = QStringLiteral("0.8.2");
    const QString tag = QStringLiteral("v0.8.2");
    struct Case {
        const char *name;
        UpdateStatus status;
        bool automatic, notify;  // 「关闭」那一档一律不出现
    };
    const Case cases[] = {
        {"尚未检查", {S::Idle, P::None, {}, {}}, false, false},
        {"已是最新", {S::UpToDate, P::None, v, tag}, false, false},
        {"高于正式版", {S::Newer, P::None, v, tag}, false, false},
        {"发现新版本", {S::Available, P::None, v, tag}, false, true},
        {"已就绪", {S::Ready, P::None, v, tag}, false, false},
        {"只能手动更新", {S::ManualOnly, P::None, v, tag}, true, true},
        {"下载失败", {S::Failed, P::Network, v, tag}, true, true},
        {"校验失败", {S::Failed, P::Invalid, v, tag}, true, true},
        {"写不进", {S::Failed, P::NotWritable, v, tag}, true, true},
        {"磁盘满", {S::Failed, P::DiskFull, v, tag}, true, true},
        {"自检没过或已换回", {S::Failed, P::SelfCheck, v, tag}, true, true},
        {"清单没取到", {S::Failed, P::Network, {}, {}}, false, false},
        {"没有正式版", {S::Failed, P::NotPublished, {}, {}}, false, false},
    };
    for (const auto &[mode, modeName] : {std::pair{M::Automatic, "自动更新"}, std::pair{M::NotifyOnly, "仅提示"},
                                         std::pair{M::Off, "关闭"}}) {
        setMode(mode);
        for (const Case &c : cases) {
            ui.setLauncherUpdateStatus({});
            ui.setLauncherUpdateStatus(c.status);
            const bool want = mode == M::Automatic ? c.automatic : mode == M::NotifyOnly && c.notify;
            check(settled(want), want ? "主页新版本提示：该出现" : "主页新版本提示：不该出现",
                  QString::fromUtf8(modeName) + QLatin1Char('/') + QString::fromUtf8(c.name));
        }
    }

    const UpdateStatus failed{S::Failed, P::Network, v, tag};
    setMode(M::Automatic);
    ui.setLauncherUpdateStatus({});
    ui.setLauncherUpdateStatus({S::Checking, P::None, v, tag});
    check(settled(false), "主页新版本提示：没显示时检查中不会冒出来");
    ui.setLauncherUpdateStatus(failed);
    check(settled(true) && hint->text() == QStringLiteral("新版本 0.8.2") && hint->accessibleName() == hint->text() &&
              hint->focusPolicy() == Qt::NoFocus,
          "主页新版本提示：文字、无障碍名，不进 Tab 序", hint->text());
    bool kept = true;
    for (const S state : {S::Checking, S::Downloading}) {
        ui.setLauncherUpdateStatus({state, P::None, v, tag});
        kept = kept && hint->isVisible() && hint->contentOpacity() >= 1.0;
    }
    check(kept, "主页新版本提示：检查中、下载中保持原样");
    ui.setLauncherUpdateStatus({S::Ready, P::None, v, tag});
    check(settled(false), "主页新版本提示：变成已就绪就收起");
    ui.setLauncherUpdateStatus(failed);
    check(settled(true), "主页新版本提示：又失败了再出现");
    setMode(M::Off);
    check(settled(false), "主页新版本提示：改成「关闭」当场收起");
    setMode(M::Automatic);
    check(settled(true), "主页新版本提示：改回来当场出现");

    // 位置与窄窗（900）：紧挨切换 HUD 那颗；左边空着的地方照样是拖窗区；不压主页内容。中英文都看。
    HintTranslator english;
    const auto checkPlace = [&](const QString &language) {
        const auto at = [&](const QWidget *w) { return QRect(w->mapTo(&window, QPoint()), w->size()); };
        const QRect r = at(hint);
        QStringList hit;
        for (const QString &name : {QStringLiteral("homeHeroTitle"), QStringLiteral("titleBarLogo"),
                                    MainWindowUI::accountSkinButtonName()}) {
            const QWidget *w = window.findChild<QWidget *>(name);
            if (w == nullptr || r.intersects(at(w))) hit << name;
        }
        check(settled(true) && r.right() + 1 == at(ui.titleBar()->hudButton()).left() && r.top() == 0 &&
                  r.height() == TitleBar::barHeight() && r.left() > at(strip).left() + 100 && hit.isEmpty() &&
                  strip->childAt(hint->x() - 10, 20) == nullptr && strip->childAt(hint->geometry().center()) == hint,
              "主页新版本提示：位置、高度、不压别的内容、左边仍可拖窗",
              QStringLiteral("%1 %2,%3 %4x%5 压到：%6").arg(language).arg(r.x()).arg(r.y()).arg(r.width()).arg(r.height())
                  .arg(hit.join(QLatin1Char(' '))));
    };
    checkPlace(hint->text());
    app.installTranslator(&english);
    ui.setLauncherUpdateStatus({});
    ui.setLauncherUpdateStatus(failed);
    settled(true);
    checkPlace(hint->text());
    check(hint->text() == QStringLiteral("Version 0.8.2 available"), "主页新版本提示：英文", hint->text());
    app.removeTranslator(&english);
    ui.setLauncherUpdateStatus({});
    ui.setLauncherUpdateStatus(failed);
    settled(true);

    // 换页：跟主页风景一起淡出，淡没了那一块就是空白拖窗区；回主页再淡回来。
    const QPoint spot = hint->geometry().center();
    bool between = !Anim::enabled();
    tabs->setCurrentIndex(MainWindowUI::downloadTabIndex());
    const bool gone = pumpUntil([&] {
        between = between || (hint->isVisible() && hint->contentOpacity() > 0.0 && hint->contentOpacity() < 1.0);
        return !hint->isVisible();
    }, 3000);
    check(gone && between && strip->childAt(spot) == nullptr, "主页新版本提示：换页时淡出，淡没了不占拖窗区");
    tabs->setCurrentIndex(MainWindowUI::homeTabIndex());
    check(settled(true), "主页新版本提示：回主页再出现");

    hint->click();
    check(!hint->isVisible() && LauncherSettings().updateNotifiedVersion() == v &&
              tabs->currentIndex() == MainWindowUI::settingsTabIndex() &&
              ui.getSettingsCategoryStack()->currentIndex() ==
                  MainWindowUI::settingsCategoryKeys().indexOf(QStringLiteral("about")),
          "主页新版本提示：点击后立即收起、记下版本号、到「关于」页", LauncherSettings().updateNotifiedVersion());
    tabs->setCurrentIndex(MainWindowUI::homeTabIndex());
    pumpUntil([&] { return Glass::Backdrop::of(strip)->heroOpacity() >= 1.0; }, 3000);
    ui.setLauncherUpdateStatus({});
    ui.setLauncherUpdateStatus(failed);
    check(settled(false), "主页新版本提示：点过的版本不再出现");
    ui.setLauncherUpdateStatus({S::Failed, P::Network, QStringLiteral("0.8.3"), QStringLiteral("v0.8.3")});
    check(settled(true) && hint->text() == QStringLiteral("新版本 0.8.3"), "主页新版本提示：下一个版本照常出现", hint->text());
    {
        QMainWindow next;
        MainWindowUI nextUi(&next);
        LauncherSettings nextSettings;
        LauncherPreferencesController nextController(&nextUi, &nextSettings, nullptr, nullptr, nullptr, {});
        next.show();
        nextUi.setLauncherUpdateStatus(failed);
        pumpUntil([] { return false; }, 400);
        check(!nextUi.titleBar()->updateHint()->isVisible(), "主页新版本提示：重启后点过的版本仍不出现");
    }
    QSettings().remove(QStringLiteral("launcher/updateNotifiedVersion"));
    QSettings().remove(QStringLiteral("launcher/updateMode"));
}

/// 「已更新」「已换回」两条轻提示；主窗口没显示时攒到下次显示再说，只说一次。
void checkLauncherUpdateNotices(MainWindow &window) {
    const auto toast = [&] {
        return dynamic_cast<SettingsParts::SavedToast *>(window.findChild<QWidget *>(QStringLiteral("startNoticeToast")));
    };
    window.notifyLauncherUpdateApplied(QStringLiteral("0.8.2"));
    check(toast() && toast()->isVisible() && toast()->text() == QStringLiteral("启动器已更新至 0.8.2。"), "更新提示：已更新");
    window.hide();
    window.notifyLauncherUpdateRolledBack(QStringLiteral("0.8.3"));
    check(toast() && toast()->text() == QStringLiteral("启动器已更新至 0.8.2。"), "更新提示：主窗口没显示时先不提示");
    if (toast()) toast()->hide();
    window.show();
    check(pumpUntil([&] { return toast() && toast()->isVisible(); }, 3000) &&
              toast()->text() == QStringLiteral("新版本 0.8.3 无法启动，已恢复原版本。"),
          "更新提示：主窗口显示后补上「已换回」", toast() ? toast()->text() : QString());
    if (toast()) toast()->hide();
    window.hide();
    window.show();
    pumpUntil([] { return false; }, 100);
    check(toast() && !toast()->isVisible(), "更新提示：补过一次就不再重复");
}
}  // namespace

int MwWorkspaceCheck(QApplication &app) {
        // ---------- 主页「最近 / 收藏」两排：只有一个「当前」 ----------
        //
        // 「当前」这一位不是另一份持久化状态：它严格来自下拉框里选中的那一份
        // （`MainWindow::updateHomeRecent()` → `HomeQuickController::build()`）。四份实例、
        // 两排一起摆着的时候，标着「当前」的必须**正好一个**，而且就是 currentId 那一份 ——
        // r81 那批走查截图里"最近"那一排两个实例都带着「当前」，根因在截图夹具（四个样例
        // 全写成 true），这一条钉的是产品这一侧的判据。
        {
            QList<HomeQuickController::Instance> installed;
            const QList<QPair<QString, QString>> samples{
                {QStringLiteral("a"), QStringLiteral("1.20.1-Forge 47.2.0")},
                {QStringLiteral("b"), QStringLiteral("1.21.4-Fabric 0.16.9")},
                {QStringLiteral("c"), QStringLiteral("1.20.4 原版")},
                {QStringLiteral("d"), QStringLiteral("1.19.2-NeoForge 20.4.237")}};
            for (const auto &sample : samples) {
                HomeQuickController::Instance instance;
                instance.id = sample.first;
                instance.name = sample.second;
                instance.version = QStringLiteral("Minecraft 1.20.1 / Forge 47.2.0");
                instance.favorite = sample.first == QStringLiteral("b") || sample.first == QStringLiteral("d");
                installed.append(instance);
            }
            QList<LaunchHistory::Record> history;
            for (const QString &id : {QStringLiteral("a"), QStringLiteral("b")}) {
                LaunchHistory::Record record;
                record.instanceId = id;
                record.startedAt = QDateTime::currentDateTime().addSecs(id == QStringLiteral("a") ? -3600 : -7200);
                record.durationSeconds = 600;
                record.result = LaunchHistory::Result::NormalExit;
                history.append(record);
            }
            const HomeQuickController::Rows rows =
                HomeQuickController::build(installed, history, QStringLiteral("a"), 3, 3);
            QHash<QString, int> details;
            const auto limited = HomeQuickController::build(
                installed, history, QStringLiteral("a"), 1, 2, [&](HomeQuickController::Instance &instance) {
                    ++details[instance.id];
                    instance.version = QStringLiteral("Minecraft ") + instance.id;
                });
            check(details.size() == 2 && details.value(QStringLiteral("a")) == 1 &&
                      details.value(QStringLiteral("b")) == 1 && limited.current.size() == 1 &&
                      limited.favorites.size() == 1 && limited.recent.size() == 2 &&
                      limited.current.first().detail.startsWith(QStringLiteral("Minecraft a\n")) &&
                      limited.favorites.first().detail.startsWith(QStringLiteral("Minecraft b\n")) &&
                      limited.favorites.first().detail == limited.recent.last().detail,
                  "主页只为显示的实例读取详情，当前、收藏和最近共用版本与游玩记录");
            // 「当前」那一张卡（左下启动区）另算：它只有一份，眉题是「当前实例」。
            int currentRows = 0;
            QStringList currentKeys;
            for (const QList<MainWindowUI::HomeQuickItem> &row : {rows.favorites, rows.recent}) {
                for (const MainWindowUI::HomeQuickItem &item : row) {
                    if (item.current) {
                        ++currentRows;
                        currentKeys << item.key;
                    }
                }
            }
            check(rows.current.size() == 1 && rows.current.first().key == QStringLiteral("a") &&
                      currentRows == 1 && currentKeys.value(0) == QStringLiteral("a"),
                  "★★ 主页「最近 / 收藏」两排里正好一个「当前」，而且是 currentId 那一份",
                  QStringLiteral("标了 %1 个：%2")
                      .arg(currentRows)
                      .arg(currentKeys.join(QStringLiteral(","))));
        }
        runPromptProbeChecks();
        QPointer<QObject> resourceLifetime;
        {
            MainWindow lifetimeWindow;
            int resourceControllers = 0;
            for (auto *child : lifetimeWindow.children()) {
                if (dynamic_cast<ResourceInstallController *>(child)) {
                    resourceLifetime = child;
                    ++resourceControllers;
                }
            }
            check(resourceControllers == 1, "资源安装控制器由真实主窗口持有且只有一份");
        }
        check(resourceLifetime.isNull(), "关闭主窗口同步释放资源安装控制器，断开异步回信接线");


        QTemporaryDir fixture(QDir::current().filePath(QStringLiteral(".workspace-check-XXXXXX")));
        if (!fixture.isValid()) return 2;
        app.setOrganizationName(QStringLiteral("WTFML-workspace-check"));
        app.setApplicationName(QStringLiteral("workspace-check"));
        QSettings::setDefaultFormat(QSettings::IniFormat);
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, fixture.path());
        {
            FakeIconServer releases;
            releases.headers = QByteArrayLiteral("Connection: close\r\n");
            const bool listening = releases.start();
            check(listening, "关于页更新：本地发布接口可用");
            if (listening) {
                const QString previousVersion = app.applicationVersion();
                const auto restoreVersion = qScopeGuard([&] { app.setApplicationVersion(previousVersion); });
                app.setApplicationVersion(QStringLiteral("0.6.9"));
                QMainWindow aboutWindow;
                MainWindowUI about(&aboutWindow);
                LauncherPreferencesController controller(
                    &about, nullptr, nullptr, nullptr, nullptr,
                    {.releaseApiUrl = QUrl(QStringLiteral("http://127.0.0.1:%1/releases/latest")
                                               .arg(releases.server.serverPort()))});
                // 主窗口在不能自动更新的构建里就是这么接的（MainWindow::setupLauncherUpdates）。
                QObject::connect(&controller, &LauncherPreferencesController::updateCheckRequested, &controller,
                                 &LauncherPreferencesController::checkLauncherUpdate);
                aboutWindow.show();
                about.getTabWidget()->setCurrentIndex(MainWindowUI::settingsTabIndex());
                about.showSettingsCategory(QStringLiteral("about"));
                app.processEvents();
                const auto *runtime = aboutWindow.findChild<SettingsParts::ExpandSection *>(
                    QStringLiteral("settingsGroup-about-runtime"));
                const auto *people = aboutWindow.findChild<SettingsParts::ExpandSection *>(
                    QStringLiteral("settingsGroup-about-people"));
                auto *version = aboutWindow.findChild<QLabel *>(MainWindowUI::aboutVersionLabelName());
                auto *button = about.aboutCheckUpdateButton();
                auto *status = aboutWindow.findChild<QLabel *>(QStringLiteral("aboutUpdateStatus"));
                auto *link = aboutWindow.findChild<QPushButton *>(QStringLiteral("aboutReleaseLink"));
                check(version && version->isVisible() && version->text() == QStringLiteral("0.6.9") &&
                          button && button->isVisible() && runtime && runtime->body()->isHidden() &&
                          people && people->body()->isHidden() && releases.requests == 0,
                      "关于页首屏显示版本和检查入口，详情折叠，打开时不联网");
                // 用户协议：正文由 LauncherPreferencesController 读运行时资源后交给界面。
                const auto *agreementSection = aboutWindow.findChild<SettingsParts::ExpandSection *>(
                    MainWindowUI::aboutUserAgreementSectionName());
                const auto *agreement = aboutWindow.findChild<QLabel *>(
                    MainWindowUI::aboutUserAgreementLabelName());
                check(agreementSection != nullptr && !agreementSection->isHidden() && agreement != nullptr &&
                          agreement->text().contains(QStringLiteral("再分发")),
                      "关于页的用户协议折叠节显示正文",
                      agreement != nullptr ? agreement->text().left(24) : QString());
                if (button && status && link) {
                    const QString releaseList = MainWindowUI::aboutSourceUrl() + QStringLiteral("/releases");
                    const auto checkResponse = [&](const QByteArray &body, int httpStatus,
                                                   const QString &expected, const QString &target) {
                        releases.body = body;
                        releases.status = httpStatus;
                        const int before = releases.requests;
                        about.setLauncherUpdateStatus({});  // 上一条查到新版后主按钮是「打开发布页」
                        button->click();
                        check(!button->isEnabled() && status->text().contains(QStringLiteral("正在检查")),
                              "检查中显示状态并禁用按钮");
                        button->click();
                        const bool finished = pumpUntil([&] { return button->isEnabled(); }, 5000);
                        check(finished && status->text().contains(expected) && link->toolTip() == target &&
                                  releases.requests == before + 1,
                              "检查结果和 GitHub 发布链接正确，连续点击只发一次请求",
                              status->text());
                    };
#ifdef Q_OS_LINUX
                    checkResponse(R"({"tag_name":"v0.6.10","assets":[{"name":"WTFMinecraftLauncher-v0.6.10.exe"}]})",
                                  200, QStringLiteral("暂无可用的正式版本。"), releaseList);
                    checkResponse(R"({"tag_name":"v0.6.10","assets":[]})",
                                  200, QStringLiteral("暂无可用的正式版本。"), releaseList);
#endif
                    checkResponse(R"({"tag_name":"v0.6.10","html_url":"https://example.invalid/",)"
                                  R"("assets":[{"name":"WTFMinecraftLauncher-v0.6.10.AppImage"}]})", 200,
                                  QStringLiteral("发现新版本 0.6.10。"), releaseList + QStringLiteral("/tag/v0.6.10"));
                    checkResponse(R"({"tag_name":"v0.6.9","assets":[{"name":"WTFMinecraftLauncher-v0.6.9.AppImage"}]})",
                                  200, QStringLiteral("已是最新"), releaseList + QStringLiteral("/tag/v0.6.9"));
                    checkResponse(R"({"tag_name":"v0.6.8","assets":[{"name":"WTFMinecraftLauncher-v0.6.8.AppImage"}]})",
                                  200, QStringLiteral("高于最新正式版"), releaseList + QStringLiteral("/tag/v0.6.8"));
                    checkResponse(R"({"tag_name":"v0.6.10-rc.1","prerelease":true})", 200,
                                  QStringLiteral("暂无可用的正式版本。"), releaseList);
                    checkResponse(QByteArrayLiteral("{}"), 404, QStringLiteral("暂无可用的正式版本。"), releaseList);
                    checkResponse(QByteArrayLiteral("{}"), 429, QStringLiteral("请稍后重试"), releaseList);
                    checkResponse(QByteArrayLiteral("{}"), 500, QStringLiteral("请稍后重试"), releaseList);
                }
            }
        }
        checkLauncherUpdatePanel(app);
        checkHomeUpdateHint(app);
        {
            QSettings parent(QStringLiteral("WTFML-check"), QStringLiteral("mw-module"));
            parent.setValue(QStringLiteral("Sandbox/ParentSentinel"), QStringLiteral("keep-parent"));
            parent.sync();
            QProcess child;
            child.setProgram(QCoreApplication::applicationFilePath());
            child.setArguments({QStringLiteral("sandbox-probe")});
            child.start();
            const bool started = child.waitForStarted(5000);
            const bool finished = started && child.waitForFinished(15000);
            if (child.state() != QProcess::NotRunning) {
                child.kill();
                child.waitForFinished(3000);
            }
            check(finished && child.exitStatus() == QProcess::NormalExit && child.exitCode() == 0,
                  "独立沙盒探针子进程在期限内正常退出");
            QJsonObject report;
            for (const auto &line : child.readAllStandardOutput().split('\n')) {
                if (line.startsWith("SANDBOX_PROBE:"))
                    report = QJsonDocument::fromJson(line.mid(14)).object();
            }
            const QString childRoot = report.value(QStringLiteral("root")).toString();
            check(!childRoot.isEmpty() && childRoot != QFileInfo(AppPaths::defaultMinecraftDir()).absolutePath() &&
                      !report.value(QStringLiteral("inheritedParent")).toBool(true) &&
                      report.value(QStringLiteral("saved")).toBool(),
                  "真实子进程使用另一份默认根且读不到父进程设置");
            check(!childRoot.isEmpty() &&
                      report.value(QStringLiteral("settingsFile")).toString().startsWith(childRoot + QLatin1Char('/')) &&
                      report.value(QStringLiteral("dataRoot")).toString().startsWith(childRoot + QLatin1Char('/')) &&
                      !QFileInfo::exists(childRoot),
                  "子进程设置和账本归本进程目录所有且退出后回收");
            parent.sync();
            check(parent.value(QStringLiteral("Sandbox/ParentSentinel")).toString() == QStringLiteral("keep-parent") &&
                      !parent.contains(QStringLiteral("Sandbox/ChildSentinel")),
                  "子进程写入不污染父设置且不删除父设置");
        }
        const QString gameRoot = fixture.filePath(QStringLiteral("minecraft"));
        const QString version = QStringLiteral("workspace-test");
        QDir().mkpath(gameRoot + QStringLiteral("/versions"));
        makeInstalledVersion(QDir(gameRoot + QStringLiteral("/versions")), version);
        const QString localGameVersion = QStringLiteral("26.2hyperland");
        writeFileAt(gameRoot + QStringLiteral("/versions/workspace-test/workspace-test.json"),
                    R"({"id":"workspace-test","type":"release","clientVersion":"26.2hyperland"})");
        {
            QFile meta(gameRoot + QStringLiteral("/versions/") + version + QStringLiteral("/wtfml.meta"));
            if (!meta.open(QIODevice::WriteOnly)) return 2;
            meta.write(R"({"name":"workspace-test","instanceId":"workspace-stable-identity"})");
        }
        {
            QSettings settings;
            settings.setValue(QStringLiteral("Launcher/Folders"), QStringList{gameRoot});
            settings.setValue(QStringLiteral("Launcher/CurrentFolder"), gameRoot);
            // 主页实例带的两项数量出厂默认是 0（隐藏），这一节要测「收藏马上出现在主页」，
            // 所以显式放开到上限，不靠出厂默认值。
            settings.setValue(QStringLiteral("Home/FavoriteCount"), kHomeQuickMaxCount);
            settings.setValue(QStringLiteral("Home/RecentCount"), kHomeQuickMaxCount);
        }
        AppPaths::setMinecraftDir(gameRoot);
        QString accountError;
        AccountStore::addOffline(QStringLiteral("WorkspaceCheck"), &accountError);
        // 这一条也会构造 MainWindow ⇒ 一构造就发版本清单。不装夹具的话这一跑实际打的是
        // 真 Mojang：断网机器上卡满 10 秒超时、连得上时把当天官方清单塞进树里，
        // 而断言照样全绿 —— 于是它被当成"全量非 visual"的一部分，却从来不是离线的。
        // 夹具起不来就停：接着跑等于把"离线"偷偷换成真网络。
        FakeNetwork fakeNet;
        if (!fakeNet.start()) {
            check(false, "workspace 的假外网起来了（起不来就不往下跑：会打到真地址上）");
            return 2;
        }
        fakeNet.versionManifestDelayMs = 450;
        installFakeNetworkSettings(fakeNet);
        MainWindow window;
        window.resize(1100, 700);
        window.show();
        auto *tabs = window.findChild<QTabWidget *>(MainWindowUI::tabWidgetName());
        auto *host = window.findChild<OverlayHost *>();
        check(tabs && host, "workspace navigation widgets exist");
        if (!tabs || !host) return 2;
        auto *groups = window.findChild<InstanceGroupStore *>();
        auto *versions = window.findChild<VersionManager *>();
        auto *tree = window.ui()->getInstanceList();
        if (versions && tree) {
            const auto currentCardMatches = [&](const QString &name) {
                const auto *combo = window.ui()->getInstalledVersionCombo();
                const auto *title = window.findChild<QLabel *>(QStringLiteral("homeCurrentName"));
                const auto *meta = window.findChild<QLabel *>(QStringLiteral("homeCurrentVersion"));
                return combo && MainWindowViewData::selectedVersionId(combo) == version &&
                       combo->currentText() == name && title && title->text() == name &&
                       meta && meta->text().contains(localGameVersion);
            };
            check(currentCardMatches(version), "自动选中实例后，主页立即显示当前实例名和本地游戏版本");
            const auto findInstance = [&]() -> QTreeWidgetItem * {
                for (QTreeWidgetItemIterator it(tree); *it; ++it)
                    if (MainWindowViewData::instanceIdOf(*it) == version) return *it;
                return nullptr;
            };
            int scans = 0;
            int resets = 0;
            const auto scanned = QObject::connect(versions, &VersionManager::installedVersionsScanned, &window,
                                                  [&] { ++scans; });
            const auto reset = QObject::connect(tree->model(), &QAbstractItemModel::modelReset, &window,
                                                [&] { ++resets; });
            tabs->setCurrentIndex(MainWindowUI::instancesTabIndex());
            const auto *firstRow = findInstance();
            const auto subtitle = [](const QTreeWidgetItem *item) {
                return item ? item->data(0, ListRowDelegate::SubtitleRole).toString() : QString();
            };
            const QString firstSubtitle = subtitle(firstRow);
            check(firstRow && pumpUntil([&] { return scans == 1; }, 5000)
                      && fakeNet.count(QStringLiteral("/version_manifest_v2.json")) == 1
                      && resets == 0 && firstRow == findInstance()
                      && firstSubtitle == localGameVersion && subtitle(findInstance()) == firstSubtitle
                      && versions->instanceGameVersion(version).isEmpty(),
                  "首次切到管理后，延迟清单不改写合并实例的本地版本副标题，导出仍按在线清单校验",
                  QStringLiteral("扫描 %1 次，列表重置 %2 次，副标题 %3 → %4")
                      .arg(scans).arg(resets).arg(firstSubtitle, subtitle(findInstance())));
            fakeNet.versionManifestDelayMs = 0;
            const auto renamed = QStringLiteral("Renamed workspace fixture");
            check(versions->updateVersionMeta(version, {{QStringLiteral("name"), renamed}}),
                  "后台刷新测试写入实际变化的实例名称");
            versions->fetchAvailableVersions();
            check(pumpUntil([&] { return scans == 2; }, 5000) && resets > 0
                      && findInstance() && findInstance()->text(0) == renamed,
                  "后台扫描发现实例变化时更新管理列表");
            check(currentCardMatches(renamed), "后台扫描改名后，主页卡片和已选实例仍保持一致");
            QObject::disconnect(scanned);
            QObject::disconnect(reset);
        }
        check(groups && versions && versions->instanceId(version) == QStringLiteral("workspace-stable-identity"),
              "favorite regression uses stable identity distinct from directory name");
        if (groups && versions) {
            const QString key = versions->instanceId(version);
            const auto homeHasFavorite = [&]() {
                auto *section = window.findChild<QWidget *>(QStringLiteral("homeFavoriteSection"));
                return section && section->findChild<QPushButton *>(QStringLiteral("homeQuickCard_") + version);
            };
            QString error;
            check(groups->pinInstance(key, &error), "management favorite write succeeds", error);
            app.processEvents();
            check(homeHasFavorite(), "management favorite immediately appears on home without restarting");
            // 2C #6：主页实例带未手挑图标时显示整合包封面（与管理页共用 instanceCoverMark）。
            {
                const QString coverPath = InstanceFiles::modpackCoverPath(version);
                QImage solid(64, 64, QImage::Format_ARGB32);
                const QColor expected(220, 40, 180);
                solid.fill(expected);
                check(solid.save(coverPath, "PNG"), "2C-6 前提：写入纯色整合包封面成功", coverPath);
                window.refreshInstalledVersionsForTest();
                app.processEvents();
                auto *favSection = window.findChild<QWidget *>(QStringLiteral("homeFavoriteSection"));
                auto *card = favSection ? favSection->findChild<QPushButton *>(QStringLiteral("homeQuickCard_") + version)
                                        : nullptr;
                QLabel *coverLabel = nullptr;
                if (card != nullptr) {
                    for (QLabel *label : card->findChildren<QLabel *>()) {
                        if (label->size() == QSize(48, 48) && !label->pixmap().isNull()) {
                            coverLabel = label;
                            break;
                        }
                    }
                }
                QColor center;
                if (coverLabel != nullptr) {
                    const QImage img = coverLabel->pixmap().toImage().convertToFormat(QImage::Format_ARGB32);
                    center = img.pixelColor(img.width() / 2, img.height() / 2);
                }
                const bool matched = coverLabel != nullptr && qAbs(center.red() - expected.red()) <= 8 &&
                                     qAbs(center.green() - expected.green()) <= 8 &&
                                     qAbs(center.blue() - expected.blue()) <= 8;
                check(matched, "2C-6 主页实例带未手挑图标时显示整合包封面而非默认方块",
                      QStringLiteral("center=(%1,%2,%3) expected=(%4,%5,%6)")
                          .arg(center.red())
                          .arg(center.green())
                          .arg(center.blue())
                          .arg(expected.red())
                          .arg(expected.green())
                          .arg(expected.blue()));
                QFile::remove(coverPath);
                window.refreshInstalledVersionsForTest();
                app.processEvents();
            }
            check(groups->unpinInstance(key, &error), "management favorite removal succeeds", error);
            app.processEvents();
            check(!homeHasFavorite(), "removing favorite immediately updates home");
        }
        for (const int source : {MainWindowUI::homeTabIndex(), MainWindowUI::instancesTabIndex()}) {
            tabs->setCurrentIndex(source);
            if (source == MainWindowUI::homeTabIndex()) {
                // 点启动区那块「名字 + 版本」= 开实例切换弹层。
                if (auto *picker = window.findChild<QAbstractButton *>(MainWindowUI::homeCurrentPickerName()))
                    picker->click();
                app.processEvents();
                check(window.findChild<QWidget *>(MainWindowUI::homeInstancePickerName()) != nullptr,
                      "home name block opens the instance popover");
                if (auto *search = window.findChild<QLineEdit *>(QStringLiteral("homePickerSearch")))
                    search->setText(QStringLiteral("remember-filter"));
            }
            bool sawSettings = false;
            // 实例设置页现在**不阻塞**（`showPage()` 摆上去就返回）：开完页当场观察、
            // 当场点返回，别再挂一个 5 秒超时等 `invokeMethod` 卡回来。
            QMetaObject::invokeMethod(&window, "openInstanceSettings", Qt::DirectConnection,
                                      Q_ARG(QString, version));
            app.processEvents();
            sawSettings = host->pageOpen();
            check(tabs->currentIndex() == source, "instance settings keeps source tab");
            if (auto *back = host->findChild<QPushButton *>(OverlayHost::overlayBackButtonName())) back->click();
            app.processEvents();
            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
            check(sawSettings && !host->pageOpen() && tabs->currentIndex() == source,
                  "back returns to source root page");
            if (source == MainWindowUI::homeTabIndex()) {
                // 整页摆上来时浮在页上的弹层让位收掉（不盖在设置页上，返回后也不复活）。
                auto *picker = window.findChild<QWidget *>(MainWindowUI::homeInstancePickerName());
                check(picker == nullptr || !picker->isVisible(),
                      "opening a full page closes the floating instance popover");
            }
        }
        {
            const QString sourcePath = AppPaths::versionDir(version) + QStringLiteral("/options.txt");
            const QString targetId = QStringLiteral("workspace-defaults-target");
            const QString targetPath = AppPaths::versionDir(targetId) + QStringLiteral("/options.txt");
            const QByteArray source = "fov:0.25\nkey_key.jump:key.keyboard.p\nkey_mod.menu:key.keyboard.q\ncustom:source\n";
            const QByteArray target = "fov:0.5\nkey_key.jump:key.keyboard.space\nkey_mod.menu:key.keyboard.z\ncustom:target\n";
            const auto readOptions = [](const QString &path) {
                QFile file(path);
                return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray{};
            };
            const auto press = [host](const QString &name, const QList<int> &answers) {
                auto *page = host->pageContainer()->findChild<InstanceSettingsDialog *>();
                auto *button = page ? page->findChild<QPushButton *>(name) : nullptr;
                if (!button || !button->isVisibleTo(page)) return 0;
                PromptAnswerer answerer(answers);
                answerer.start();
                button->click();
                return int(answerer.answered.size());
            };
            const auto openActions = [&](const QString &id) {
                QMetaObject::invokeMethod(&window, "openInstanceSettings", Qt::DirectConnection,
                                          Q_ARG(QString, id), Q_ARG(QString, QStringLiteral("operationsmenu")));
                app.processEvents();
            };
            QMetaObject::invokeMethod(&window, "openInstallPage", Qt::DirectConnection, Q_ARG(QString, version));
            auto *installKeys = window.findChild<QCheckBox *>(MainWindowUI::installDefaultKeysName());
            auto *installOptions = window.findChild<QCheckBox *>(MainWindowUI::installDefaultOptionsName());
            check(installKeys && installOptions && !installKeys->isEnabled() && !installOptions->isEnabled(),
                  "installer starts with both custom groups unavailable");
            const auto openGameSettings = [&] {
                window.ui()->openToolboxTab(QStringLiteral("gameSettings"));
                app.processEvents();
            };
            const auto fovSlider = [&]() -> QSlider * {
                auto *editor = window.findChild<QWidget *>("presetValue_fov");
                return editor ? editor->findChild<QSlider *>() : nullptr;
            };
            openGameSettings();
            auto *optionGroup = window.findChild<QWidget *>("gameSettingsOptions");
            if (!installKeys || !installOptions || !optionGroup || !fovSlider()) return 2;
            auto *slider = fovSlider();
            slider->setSliderDown(true);
            slider->setValue(85);
            slider->setValue(90);
            check(!installOptions->isEnabled() && !QSettings().contains(QStringLiteral("GameDefaults/Options")),
                  "dragging previews the option before the slider is released");
            slider->setSliderDown(false);
            check(installOptions->isEnabled() && !installKeys->isEnabled() &&
                      QSettings().value(QStringLiteral("GameDefaults/Options")).toMap() ==
                          QVariantMap{{QStringLiteral("fov"), QStringLiteral("0.5")}},
                  "editing settings activates only the matching install checkbox and saves the edited option");
            optionGroup->findChild<QPushButton *>("presetOptionsResetAll")->click();
            check(!installOptions->isEnabled() && !QSettings().contains(QStringLiteral("GameDefaults/Options")),
                  "restoring options clears their saved overrides and disables the install checkbox");

            writeFileAt(sourcePath, source);
            openActions(version);
            const int keysSaved = press(QStringLiteral("instanceSaveDefaultKeys"), {0});
            const int optionsSaved = press(QStringLiteral("instanceSaveDefaultOptions"), {0});
            check(keysSaved == 1 && optionsSaved == 1 && readOptions(sourcePath) == source &&
                      QSettings().value(QStringLiteral("GameDefaults/Keys")).toMap().size() == 1 &&
                      QSettings().value(QStringLiteral("GameDefaults/Options")).toMap().size() == 1,
                  "存为默认分别记录两组原版项目，来源文件原样保留");

            host->dismiss();
            app.processEvents();
            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
            makeInstalledVersion(QDir(AppPaths::versionsDir()), targetId);
            writeFileAt(targetPath, target);
            openActions(targetId);
            check(press(QStringLiteral("instanceUseDefaultKeys"), {1}) == 1 && readOptions(targetPath) == target,
                  "取消使用默认键位时保留实例文件");
            check(press(QStringLiteral("instanceUseDefaultKeys"), {0, 0}) == 2 &&
                      readOptions(targetPath) == QByteArray(target).replace("key.keyboard.space", "key.keyboard.p"),
                  "使用默认键位只替换原版键位，保留模组键位和选项");
            check(press(QStringLiteral("instanceUseDefaultOptions"), {0, 0}) == 2 &&
                      readOptions(targetPath) == QByteArray(target).replace("key.keyboard.space", "key.keyboard.p")
                                                                   .replace("fov:0.5", "fov:0.25") &&
                      readOptions(sourcePath) == source,
                  "使用默认选项保留键位和未知字段");
            host->dismiss();
            app.processEvents();
            openGameSettings();
            auto *bindingGroup = window.findChild<SettingsParts::ExpandSection *>("gameSettingsBindings");
            if (!bindingGroup || !fovSlider()) return 2;
            bindingGroup->setExpanded(true, false);
            auto *jump = bindingGroup->findChild<QPushButton *>("presetValue_key_key.jump");
            check(jump && jump->text() == QStringLiteral("P") && fovSlider()->value() == 80,
                  "settings refresh both groups after capturing values from an instance");
            if (!jump) return 2;
            jump->click();
            QKeyEvent pressKey(QEvent::KeyPress, Qt::Key_R, Qt::NoModifier);
            QApplication::sendEvent(jump, &pressKey);
            fovSlider()->setValue(94);
            check(installKeys->isEnabled() && installOptions->isEnabled() &&
                      QSettings().value(QStringLiteral("GameDefaults/Keys")).toMap().value("key_key.jump").toString() == "key.keyboard.r" &&
                      QSettings().value(QStringLiteral("GameDefaults/Options")).toMap().value("fov").toString() == "0.6" &&
                      readOptions(sourcePath) == source,
                  "replacing captured values updates the shared groups without touching the source instance");
            installKeys->setChecked(true);
            bindingGroup->findChild<QPushButton *>("presetReset_key_key.jump")->click();
            check(!installKeys->isEnabled() && !installKeys->isChecked() && installOptions->isEnabled() &&
                      jump->text() == QStringLiteral("空格"),
                  "resetting the last key override clears the corresponding installer selection");
        }
        {
            // #405：下载新实例第一次落自定义设置时要把语言与无障碍导览开关一并补上；
            // 已有 options.txt 的实例不动语言与导览开关。
            const QString freshId = QStringLiteral("workspace-defaults-fresh");
            const QString freshDir = AppPaths::versionDir(freshId);
            QDir().mkpath(freshDir);
            QFile::remove(freshDir + QStringLiteral("/options.txt"));
            const QString problem = InstanceDialogController::applyGameDefaults(
                freshId, QVariantMap{{QStringLiteral("fov"), QStringLiteral("0.6")},
                                     {QStringLiteral("key_key.jump"), QStringLiteral("key.keyboard.r")}});
            QFile freshFile(freshDir + QStringLiteral("/options.txt"));
            const QByteArray fresh = freshFile.open(QIODevice::ReadOnly) ? freshFile.readAll() : QByteArray{};
            const int langPos = fresh.indexOf("lang:");
            const int langEnd = langPos >= 0 ? fresh.indexOf('\n', langPos) : -1;
            const QString langLine = langPos >= 0 && langEnd > langPos
                ? QString::fromUtf8(fresh.mid(langPos, langEnd - langPos)) : QString();
            check(problem.isEmpty() && fresh.contains("onboardAccessibility:false")
                      && fresh.contains("fov:0.6")
                      && fresh.contains("key_key.jump:key.keyboard.r")
                      && langLine.startsWith(QStringLiteral("lang:"))
                      && langLine.size() > 6 && langLine.contains(QLatin1Char('_'))
                      && langLine == langLine.toLower(),
                  "下载新实例首次落自定义设置时同时补上语言与 onboardAccessibility:false",
                  QString::fromUtf8(fresh));

            const QString existingId = QStringLiteral("workspace-defaults-existing");
            const QString existingPath = AppPaths::versionDir(existingId) + QStringLiteral("/options.txt");
            QDir().mkpath(AppPaths::versionDir(existingId));
            writeFileAt(existingPath, QByteArrayLiteral(
                "lang:fr_fr\nonboardAccessibility:true\nfov:0.3\nkey_mod.menu:key.keyboard.q\n"));
            const QString existingProblem = InstanceDialogController::applyGameDefaults(
                existingId, QVariantMap{{QStringLiteral("fov"), QStringLiteral("0.6")}});
            QFile existingFile(existingPath);
            const QByteArray existing = existingFile.open(QIODevice::ReadOnly) ? existingFile.readAll() : QByteArray{};
            check(existingProblem.isEmpty() && existing.contains("lang:fr_fr")
                      && existing.contains("onboardAccessibility:true")
                      && existing.contains("fov:0.6")
                      && existing.contains("key_mod.menu:key.keyboard.q"),
                  "已有 options.txt 的实例应用自定义选项时不覆盖语言与无障碍导览开关",
                  QString::fromUtf8(existing));
        }
        {
            auto *activity = window.findChild<ActivityCenterController *>();
            auto *details = window.findChild<TaskDetailController *>();
            const QString repairId = QStringLiteral("repair-report-probe");
            writeFileAt(InstanceFiles::importMarkerPath(repairId), "{}");
            writeFileAt(AppPaths::versionDir(repairId) + QStringLiteral("/wtfml.import-report.json"),
                R"({"schemaVersion":1,"packName":"Repair probe","complete":false,"issues":[]})");
            check(activity && details, "repair report uses real window controllers");
            if (activity && details) {
                const auto task = activity->begin(Tasks::TaskKind::Import, QStringLiteral("Repair probe"), repairId);
                activity->finish(task, false, QStringLiteral("missing files"), false);
                host->openPage(QStringLiteral("任务中心"));
                bool sawReport = false;
                QTimer timeout;
                timeout.setSingleShot(true);
                QObject::connect(&timeout, &QTimer::timeout, &window, [&] {
                    check(false, "repair report action completed within five seconds");
                    for (auto *box : window.findChildren<InlineMessageBox *>()) box->reject();
                });
                timeout.start(5000);
                QTimer::singleShot(0, &timeout, [&] {
                    for (auto *box : window.findChildren<InlineMessageBox *>()) {
                        auto *title = box->findChild<QLabel *>(InlineMessageBox::titleLabelName());
                        if (title && title->text().contains(QStringLiteral("Repair probe"))) {
                            sawReport = true; box->reject();
                        }
                    }
                });
                details->action(QString::number(task), TaskDetailPage::Action::RepairImport);
                timeout.stop();
                check(sawReport && host->pageOpen(), "task repair opens report over activity page and preserves page on close");
                const QString repairRoot = AppPaths::versionDir(repairId);
                const QByteArray probe("recheck-probe");
                writeFileAt(repairRoot + QStringLiteral("/mods/probe.jar"), probe);
                ModpackImport::Pack pack; pack.name = QStringLiteral("Repair probe");
                const ModpackImport::FileIssue issue{{123,456}, QStringLiteral("probe.jar"),
                    QStringLiteral("mods/probe.jar"), QString::fromLatin1(QCryptographicHash::hash(
                    probe, QCryptographicHash::Sha1).toHex()), probe.size(), QStringLiteral("missing")};
                QString reportError;
                check(ModpackInstallReport::write(repairRoot, pack, {issue}, false, &reportError),
                    "prepare report entry for real background recheck", reportError);
                bool requestedRecheck = false, sawRechecked = false;
                QTimer pulse;
                QObject::connect(&pulse, &QTimer::timeout, &pulse, [&] {
                    for (auto *box : window.findChildren<InlineMessageBox *>()) {
                        if (!box->isVisible()) continue;
                        auto *title = box->findChild<QLabel *>(InlineMessageBox::titleLabelName());
                        if (!title || !title->text().contains(QStringLiteral("Repair probe"))) continue;
                        if (!requestedRecheck) {
                            requestedRecheck = true;
                            if (auto *button = box->findChild<QPushButton *>(InlineMessageBox::buttonName(3))) button->click();
                        } else {
                            auto *note = box->findChild<QLabel *>(InlineMessageBox::noteLabelName());
                            sawRechecked = note && note->text().contains(QStringLiteral("本次校验通过 1 项"));
                            pulse.stop(); box->reject();
                        }
                        break;
                    }
                });
                timeout.start(5000); pulse.start(10);
                details->action(QString::number(task), TaskDetailPage::Action::RepairImport);
                pulse.stop(); timeout.stop();
                check(requestedRecheck && sawRechecked && host->pageOpen(),
                    "report recheck runs in background without choosing archive or source file");
                QFile persisted(repairRoot + QStringLiteral("/wtfml.import-report.json"));
                check(persisted.open(QIODevice::ReadOnly) &&
                    !QJsonDocument::fromJson(persisted.readAll()).object().value(QStringLiteral("complete")).toBool()
                    && QFileInfo::exists(InstanceFiles::importMarkerPath(repairId))
                    && !QFileInfo::exists(AppPaths::versionMetaPath(repairId)),
                    "read-only recheck never publishes installation success or clears marker");
                persisted.close();
                makeInstalledVersion(QDir(gameRoot + QStringLiteral("/versions")), repairId);
                const QString fingerprint(64, QLatin1Char('b'));
                writeFileAt(InstanceFiles::importMarkerPath(repairId), QJsonDocument(QJsonObject{
                    {QStringLiteral("manifestSha256"), fingerprint}, {QStringLiteral("attempt"), QStringLiteral("ui-finish")}}).toJson());
                pack.fileIssues = {issue}; pack.gameVersion = QStringLiteral("1.20.1");
                check(ModpackCompletion::capture(repairRoot, gameRoot, pack, fingerprint, {}, &reportError, {}),
                      "prepare stage evidence for real report completion action", reportError);
                bool requestedFinish = false, sawCompleted = false;
                QObject::disconnect(&pulse, nullptr, nullptr, nullptr);
                QObject::connect(&pulse, &QTimer::timeout, &pulse, [&] {
                    for (auto *box : window.findChildren<InlineMessageBox *>()) {
                        if (!box->isVisible()) continue;
                        auto *title = box->findChild<QLabel *>(InlineMessageBox::titleLabelName());
                        if (!title) continue;
                        if (title->text() == QStringLiteral("安装完成")) {
                            sawCompleted = true; pulse.stop(); box->reject(); break;
                        }
                        if (!requestedFinish && title->text().contains(QStringLiteral("Repair probe"))) {
                            requestedFinish = true;
                            if (auto *button = box->findChild<QPushButton *>(InlineMessageBox::buttonName(4))) button->click();
                            break;
                        }
                    }
                });
                timeout.start(5000); pulse.start(10);
                details->action(QString::number(task), TaskDetailPage::Action::RepairImport);
                pulse.stop(); timeout.stop();
                check(requestedFinish && sawCompleted && !QFileInfo::exists(InstanceFiles::importMarkerPath(repairId)) &&
                      QFileInfo::exists(AppPaths::versionMetaPath(repairId)),
                      "real report completion button verifies evidence and publishes without original archive");
                host->closeOverlay();
            }
        }
        {
            // ---------- 任务详情页：非阻塞开 ----------
            // 点任务中心一行 ⇒ `openTaskDetailPage()` ⇒ 控制器里 `showPage()`。以前那一下
            // 走 `execPage()`，调用方卡在嵌套事件循环里直到用户点返回 —— 这一节量的就是
            // "那一句返回的时候页已经摆上了"，以及三条收页路都收得干净。
            auto *activity = window.findChild<ActivityCenterController *>();
            auto *details = window.findChild<TaskDetailController *>();
            check(activity && details, "workspace 拿得到任务详情控制器");
            if (activity && details) {
                const auto task = activity->begin(Tasks::TaskKind::Import,
                                                  QStringLiteral("Detail probe"),
                                                  QStringLiteral("detail-probe"));
                activity->finish(task, true, QString(), false);
                const QString key = QString::number(task);
                details->open(key);   // 以前这一句要等用户点返回才回来
                app.processEvents();
                auto *page = window.findChild<TaskDetailPage *>();
                check(host->pageOpen() && host->pageTitle() == TaskDetailPage::windowTitle() &&
                          page != nullptr && page->isVisible() && !page->isWindow() &&
                          page->taskKey() == key,
                      "★★ 任务详情页非阻塞开出来了：这一句返回的时候页已经摆上、挂在内容区里",
                      QStringLiteral("pageOpen %1 / 可见 %2 / 是窗 %3 / key %4")
                          .arg(host->pageOpen())
                          .arg(page != nullptr && page->isVisible())
                          .arg(page != nullptr && page->isWindow())
                          .arg(page != nullptr ? page->taskKey() : QString()));
                check(host->openPage(QStringLiteral("插队")) == nullptr,
                      "一层只放一页：详情页开着的时候别人开不进来");
                auto *close = page != nullptr
                                  ? page->findChild<QPushButton *>(MainWindowUI::taskDetailCloseName())
                                  : nullptr;
                if (close != nullptr) {
                    close->click();
                }
                app.processEvents();
                check(!host->pageOpen() && page != nullptr && !page->isVisible(),
                      "★ 详情页那颗「关闭」= 这一层收干净（reject → finished），页对象留着");
                details->open(key);
                app.processEvents();
                check(host->pageOpen() && page != nullptr && page->isVisible(),
                      "同一个页对象还能再摆上来（建一次留着）");
                if (auto *back = host->findChild<QPushButton *>(OverlayHost::overlayBackButtonName())) {
                    back->click();
                }
                app.processEvents();
                check(!host->pageOpen() && page != nullptr && !page->isVisible(),
                      "★ 点返回箭头也收得掉这一页");
            }
        }
        TaskCenterPanel panel(nullptr, {}, {}, {}, nullptr, true);
        panel.resize(1000, 500);
        panel.showEmbedded();
        app.processEvents();
        // 运行中的进程统一从导航轨底部的运行状态入口查看，任务中心里不再有那一栏和工具条上的开关。
        auto *toolbar = panel.findChild<QWidget *>(QStringLiteral("taskCenterToolbar"));
        check(panel.findChild<QWidget *>(QStringLiteral("taskCenterRunningPane")) == nullptr &&
                  panel.findChild<QPushButton *>(QStringLiteral("taskCenterRunningCollapse")) == nullptr,
              "任务中心没有「运行中的进程」那一栏，工具条上也没有它的开关");
        check(toolbar != nullptr && toolbar->isAncestorOf(panel.findChild<QWidget *>(QStringLiteral("taskCenterFilter"))) &&
                  panel.findChild<QWidget *>(QStringLiteral("taskCenterTaskList")) != nullptr &&
                  panel.findChild<QWidget *>(QStringLiteral("taskCenterDetailPane")) != nullptr,
              "任务中心只剩工具条（筛选、搜索）、任务列表和详情两列");
        check(fakeNet.notFound == 0, "workspace 的假外网没有收到没路由的请求",
              QStringLiteral("404 了 %1 发：%2")
                  .arg(fakeNet.notFound)
                  .arg(fakeNet.unrouted.mid(0, 8).join(QStringLiteral(", "))));
        checkLauncherUpdateNotices(window);  // 会隐藏再显示主窗口，放在扫描、换页那些用例之后
        // 从真实执行入口建任务，不能手动 begin(..., target) 掩盖缺失的目标 ID 接线。
        if (auto *imports = window.findChild<ImportController *>()) {
            const QByteArray manifest = R"({"formatVersion":1,"game":"minecraft","name":"Target wiring","versionId":"1","dependencies":{"minecraft":"1.20.1"},"files":[{"path":"mods/probe.jar","hashes":{"sha1":"0000000000000000000000000000000000000000"},"downloads":["https://cdn.modrinth.com/data/test/versions/test/probe.jar"],"fileSize":1}]})";
            const QString target = QStringLiteral("real-import-target");
            const bool started = imports->applyModpackImport(fixture.filePath("target.zip"), target,
                manifest, ModpackImport::Format::Modrinth);
            auto *activity = window.findChild<ActivityCenterController *>();
            bool bound = false;
            if (activity) for (const auto &task : activity->tasks()->all())
                if (task.kind == Tasks::TaskKind::Import && task.targetId == target) bound = true;
            check(started && bound, "real import entry binds task target instance for repair action");
        } else check(false, "real import controller exists for target wiring test");
        printf("Workspace check: %d/%d passed\n", g_pass, g_pass + g_fail);
        return g_fail == 0 ? 0 : 1;
    
    return 0;
}

#include "MwWorkspaceCheck.moc"
