#include "Support.hpp"
#include "ActivityPopover.hpp"
#include "AuthlibLoginPrompt.hpp"
#include "MainWindowPageLayout.hpp"
#include "Popups.hpp"
#include "ResourceDetailPage.hpp"
#include "support/RegionScope.hpp"
#include <QVariantAnimation>
#include "TaskCenterPanel.hpp"
#include <QAccessible>
#include <QElapsedTimer>
#include <QGlyphRun>
#include <QKeyEvent>
#include <QHelpEvent>
#include <QTextLayout>
#include <QMouseEvent>
#include <QRegularExpression>
#include <QThread>
#include <QTimer>
namespace {

/// 按一下键：发给当前焦点控件（没有焦点时发给活动窗口），和真按键走同一条传播链。
void pressKey(Qt::Key key, const QString &text = {}) {
    QPointer<QWidget> target = QApplication::focusWidget();
    if (!target) target = QApplication::activeWindow();
    if (!target) return;
    QKeyEvent press(QEvent::KeyPress, key, Qt::NoModifier, text);
    QApplication::sendEvent(target, &press);
    if (target) {
        QKeyEvent release(QEvent::KeyRelease, key, Qt::NoModifier, text);
        QApplication::sendEvent(target, &release);
    }
    QApplication::processEvents();
}

/// 一直按 Tab 直到焦点满足条件；找不到回 false。
bool tabTo(const std::function<bool(QWidget *)> &wanted) {
    for (int i = 0; i < 300; ++i) {
        pressKey(Qt::Key_Tab);
        if (QWidget *focus = QApplication::focusWidget(); focus && wanted(focus)) return true;
    }
    return false;
}

/// 任务中心整页只用键盘走一遍（#539）。WTFML_KEYBOARD_SHOTS=<目录> 时另存静止与焦点两张图。
int taskRowKeyboardChecks() {
    int failures = 0;
    const auto expect = [&failures](bool ok, const char *message) {
        printf("%s %s\n", ok ? "PASS" : "FAIL", message);
        if (!ok) ++failures;
    };
    const QString shots = qEnvironmentVariable("WTFML_KEYBOARD_SHOTS");

    QList<TaskCenter::Item> tasks;
    TaskCenter::Item download;
    download.key = QStringLiteral("download");
    download.title = QStringLiteral("安装 1.21.1");
    download.state = TaskCenter::State::Running;
    download.detail = QStringLiteral("正在下载资源文件");
    download.percent = 40;
    download.capabilities.cancel = true;
    tasks.append(download);
    TaskCenter::Item done;
    done.key = QStringLiteral("done");
    done.title = QStringLiteral("导入整合包");
    done.state = TaskCenter::State::Succeeded;
    done.finishedAt = QDateTime(QDate(2026, 12, 31), QTime(9, 30));
    tasks.append(done);

    int cancels = 0;
    QMainWindow window;
    MainWindowUI ui(&window);
    ui.setTaskCenterContent([&] { return tasks; }, {});
    ui.setTaskCenterRowActivatedHandler([](const QString &) {});
    ui.setTaskCenterRowActionHandler([&](const QString &, TaskCenter::RowAction action) {
        if (action == TaskCenter::RowAction::Cancel) ++cancels;
    });
    window.resize(1280, 800);
    window.show();
    window.activateWindow();
    QApplication::processEvents();

    // ---- 打开任务中心：任务按钮 → 浮层「全部任务」----
    QPushButton *summary = ui.getTaskSummaryButton();
    expect(tabTo([&](QWidget *w) { return w == summary; }), "#539 Tab reaches the task summary button");
    pressKey(Qt::Key_Space, QStringLiteral(" "));
    expect(tabTo([](QWidget *w) { return w->objectName() == ActivityPopover::openAllButtonName(); }),
           "#539 Tab reaches the popover button that opens the task center");
    pressKey(Qt::Key_Space, QStringLiteral(" "));

    QWidget *panel = window.findChild<QWidget *>(MainWindowUI::taskCenterPanelName());
    expect(panel != nullptr, "#539 the task center opens from the keyboard");
    if (panel == nullptr) return failures;
    const auto row = [panel](const QString &key) -> QWidget * {
        for (QWidget *w : panel->findChildren<QWidget *>())
            if (w->property(MainWindowUI::taskCenterPanelRowKeyProperty()).toString() == key) return w;
        return nullptr;
    };
    const auto focusedKey = [] {
        QWidget *focus = QApplication::focusWidget();
        return focus ? focus->property(MainWindowUI::taskCenterPanelRowKeyProperty()).toString() : QString();
    };
    const auto ring = [] {
        QWidget *focus = QApplication::focusWidget();
        return focus && focus->property("wtfmlKeyboardFocus").toBool();
    };
    const auto selectedKey = [panel] {
        auto *content = panel->findChild<QWidget *>(QStringLiteral("taskCenterDetailContent"));
        return content ? content->property("taskKey").toString() : QString();
    };
    if (!shots.isEmpty()) {
        QDir().mkpath(shots);
        row(download.key)->grab().save(QDir(shots).filePath(QStringLiteral("rest-row-running.png")));
        row(done.key)->grab().save(QDir(shots).filePath(QStringLiteral("rest-row-done.png")));
    }

    // ---- Tab 到行，回车打开详情 ----
    const bool reached = tabTo([&](QWidget *w) { return w == row(download.key); });
    expect(reached && ring(), "#539 Tab reaches a task row and shows the focus ring");
    if (!reached) return failures;
    if (!shots.isEmpty()) window.grab().save(QDir(shots).filePath(QStringLiteral("task-row-focus.png")));
    pressKey(Qt::Key_Return, QStringLiteral("\r"));
    expect(selectedKey() == download.key, "#539 Enter on a task row opens its details");
    expect(focusedKey() == download.key, "#539 focus stays on the row after opening details");

    // ---- 行内按钮：排在本行之后、下一行之前；回车 / 空格只触发按钮 ----
    pressKey(Qt::Key_Tab);
    QWidget *focus = QApplication::focusWidget();
    expect(focus && focus->objectName() == MainWindowUI::taskCenterPanelRowCancelName(0),
           "#539 Tab goes from the row to its cancel button");
    pressKey(Qt::Key_Return, QStringLiteral("\r"));
    expect(cancels == 1 && selectedKey() == download.key, "#539 Enter on the cancel button only cancels");
    pressKey(Qt::Key_Space, QStringLiteral(" "));
    expect(cancels == 2 && selectedKey() == download.key, "#539 Space on the cancel button only cancels");

    const auto tick = [&](int percent) {
        for (auto &item : tasks)
            if (item.key == download.key) item.percent = percent;
        ui.refreshTaskCenterPanel();
        QApplication::processEvents();
        QApplication::processEvents();
    };
    tick(45);
    focus = QApplication::focusWidget();
    expect(focus && focus->objectName() == MainWindowUI::taskCenterPanelRowCancelName(0) && ring(),
           "#539 a progress rebuild returns focus to the row's cancel button");
    pressKey(Qt::Key_Tab);
    expect(focusedKey() == done.key, "#539 after a rebuild Tab still goes on to the next row");
    pressKey(Qt::Key_Space, QStringLiteral(" "));
    expect(selectedKey() == done.key, "#539 Space on a task row opens its details");

    // ---- 正在下载的行：进度更新若干次，焦点和焦点框都留着 ----
    expect(tabTo([&](QWidget *w) { return w == row(download.key); }), "#539 Tab comes back to the running row");
    for (int percent = 50; percent < 60; ++percent) tick(percent);
    expect(focusedKey() == download.key && ring(), "#539 progress updates keep focus and ring on the running row");

    // ---- 详情栏的按钮：进度刷新重建后焦点和焦点框都留着；按钮没了落回这项任务的行 ----
    const auto onDetailCancel = [] {
        QWidget *current = QApplication::focusWidget();
        return current && current->objectName() == MainWindowUI::taskDetailCancelName();
    };
    pressKey(Qt::Key_Return, QStringLiteral("\r"));  // 右栏换成正在下载这一项
    expect(tabTo([&](QWidget *w) { return w->objectName() == MainWindowUI::taskDetailCancelName(); }),
           "#539 Tab reaches the detail footer");
    tick(61);
    expect(onDetailCancel() && ring(), "#539 a progress rebuild keeps focus on the detail button");
    for (auto &item : tasks)
        if (item.key == download.key) {
            item.state = TaskCenter::State::Succeeded;
            item.capabilities.cancel = false;
        }
    tick(100);
    expect(focusedKey() == download.key && ring(), "#539 a vanished detail button hands focus to the task row");
    tasks[0] = download;  // 恢复成正在下载
    tick(62);
    tabTo([&](QWidget *w) { return w == row(done.key); });
    pressKey(Qt::Key_Space, QStringLiteral(" "));  // 右栏换回另一项，下面几条照原样
    tabTo([&](QWidget *w) { return w == row(download.key); });

    // ---- 鼠标点过之后焦点框收起，重建后也不冒出来 ----
    if (QWidget *target = row(done.key)) {
        const QPointF local = target->rect().center();
        QMouseEvent press(QEvent::MouseButtonPress, local, target->mapToGlobal(local), Qt::LeftButton,
                          Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(target, &press);
    }
    expect(focusedKey() == download.key && !ring(), "#539 a mouse click hides the ring without moving focus");
    tick(70);
    expect(focusedKey() == download.key && !ring(), "#539 a rebuild does not bring the ring back after a click");

    // ---- 读屏软件 ----
    QAccessibleInterface *iface = row(download.key) ? QAccessible::queryAccessibleInterface(row(download.key)) : nullptr;
    const QString name = iface ? iface->text(QAccessible::Name) : QString();
    expect(iface && iface->role() == QAccessible::Button && name.contains(download.title) &&
               name.contains(MainWindowUI::taskDetailStateText(download.state)),
           "#539 a task row is exposed as a button named by title and state");
    QAccessibleActionInterface *actions = iface ? iface->actionInterface() : nullptr;
    expect(actions && actions->actionNames().contains(QAccessibleActionInterface::pressAction()),
           "#539 a task row offers the press action");
    if (actions) actions->doAction(QAccessibleActionInterface::pressAction());
    QApplication::processEvents();
    expect(selectedKey() == download.key, "#539 the press action opens the details");

    // ---- Esc 返回 ----
    tabTo([&](QWidget *w) { return w == row(download.key); });
    pressKey(Qt::Key_Escape);
    QElapsedTimer closing;
    closing.start();
    QWidget *host = ui.overlay();
    while (host && host->isVisible() && closing.elapsed() < 2000) QApplication::processEvents(QEventLoop::AllEvents, 20);
    expect(host && !host->isVisible(), "#539 Esc leaves the task center");
    return failures;
}

/// 窄窗口（列表与详情同页切换）：键盘打开详情焦点进详情、返回回到原来那一行；鼠标不画焦点框（#539）。
int taskCompactKeyboardChecks() {
    int failures = 0;
    const auto expect = [&failures](bool ok, const char *message) {
        printf("%s %s\n", ok ? "PASS" : "FAIL", message);
        if (!ok) ++failures;
    };
    const QString shots = qEnvironmentVariable("WTFML_KEYBOARD_SHOTS");

    QList<TaskCenter::Item> tasks;
    TaskCenter::Item download;
    download.key = QStringLiteral("download");
    download.title = QStringLiteral("安装 1.21.1");
    download.state = TaskCenter::State::Running;
    download.detail = QStringLiteral("正在下载资源文件");
    download.percent = 40;
    download.capabilities.cancel = true;
    tasks.append(download);

    QMainWindow window;
    MainWindowUI ui(&window);
    ui.setTaskCenterContent([&] { return tasks; }, {});
    ui.setTaskCenterRowActivatedHandler([](const QString &) {});
    ui.setTaskCenterRowActionHandler([](const QString &, TaskCenter::RowAction) {});
    // 产品里最小 900 宽时任务中心实宽约 800，仍是分栏；这里硬压窄，走单栏那一支。
    window.setMinimumSize(0, 0);
    window.resize(760, 700);
    window.show();
    window.activateWindow();
    QApplication::processEvents();

    QPushButton *summary = ui.getTaskSummaryButton();
    tabTo([&](QWidget *w) { return w == summary; });
    pressKey(Qt::Key_Space, QStringLiteral(" "));
    tabTo([](QWidget *w) { return w->objectName() == ActivityPopover::openAllButtonName(); });
    pressKey(Qt::Key_Space, QStringLiteral(" "));
    QWidget *panel = window.findChild<QWidget *>(MainWindowUI::taskCenterPanelName());
    expect(panel != nullptr && panel->width() < 702, "#539 narrow: the task center uses the single column layout");
    if (panel == nullptr) return failures;
    const auto row = [panel, &download]() -> QWidget * {
        for (QWidget *w : panel->findChildren<QWidget *>())
            if (w->property(MainWindowUI::taskCenterPanelRowKeyProperty()).toString() == download.key) return w;
        return nullptr;
    };
    const auto focused = [](const QString &objectName) {
        QWidget *current = QApplication::focusWidget();
        return current && current->objectName() == objectName;
    };
    const auto ring = [] {
        QWidget *current = QApplication::focusWidget();
        return current && current->property("wtfmlKeyboardFocus").toBool();
    };
    const auto tick = [&](int percent) {
        tasks[0].percent = percent;
        ui.refreshTaskCenterPanel();
        QApplication::processEvents();
        QApplication::processEvents();
    };
    const QString back = QStringLiteral("taskCenterCompactBack");

    const bool reached = tabTo([&](QWidget *w) { return w == row(); });
    expect(reached, "#539 narrow: Tab reaches the task row");
    if (!reached) return failures;
    pressKey(Qt::Key_Return, QStringLiteral("\r"));
    expect(row() && !row()->isVisible() && focused(back) && ring(),
           "#539 narrow: keyboard opening lands on the back button");
    if (!shots.isEmpty()) window.grab().save(QDir(shots).filePath(QStringLiteral("compact-detail-focus.png")));
    tick(50);
    expect(focused(back) && ring(), "#539 narrow: a rebuild keeps focus on the back button");
    pressKey(Qt::Key_Tab);
    expect(focused(MainWindowUI::taskDetailCancelName()), "#539 narrow: Tab goes on to the footer button");
    tick(55);
    expect(focused(MainWindowUI::taskDetailCancelName()) && ring(), "#539 narrow: a rebuild keeps the footer button");
    pressKey(Qt::Key_Backtab);
    expect(focused(back), "#539 narrow: Shift+Tab returns to the back button");
    pressKey(Qt::Key_Space, QStringLiteral(" "));
    QApplication::processEvents();
    expect(row() && row()->isVisible() && QApplication::focusWidget() == row() && ring(),
           "#539 narrow: going back returns to the same row");

    // ---- 任务结束、按钮消失，而列表这时藏着：落到返回按钮上 ----
    pressKey(Qt::Key_Return, QStringLiteral("\r"));
    pressKey(Qt::Key_Tab);
    tasks[0].state = TaskCenter::State::Succeeded;
    tasks[0].capabilities.cancel = false;
    tick(100);
    expect(focused(back) && ring(), "#539 narrow: a vanished footer button falls back to the back button");

    // ---- 鼠标：返回、打开都不画焦点框 ----
    const auto click = [](QWidget *target) {
        if (!target) return;
        const QPointer<QWidget> alive = target;
        const QPointF local = target->rect().center();
        const QPointF global = target->mapToGlobal(local);
        QMouseEvent press(QEvent::MouseButtonPress, local, global, Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(target, &press);
        if (alive) {
            QMouseEvent release(QEvent::MouseButtonRelease, local, global, Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
            QApplication::sendEvent(alive, &release);
        }
        QApplication::processEvents();
        QApplication::processEvents();
    };
    click(panel->findChild<QPushButton *>(back));
    expect(row() && row()->isVisible() && !ring(), "#539 narrow: going back with the mouse draws no ring");
    click(row());
    expect(row() && !row()->isVisible() && !ring(), "#539 narrow: opening with the mouse draws no ring");
    return failures;
}

}  // namespace

int UiUiRefreshCheck(QApplication &app) {

        const int fontId = QFontDatabase::addApplicationFont(QDir(qEnvironmentVariable("WINDIR")).filePath(QStringLiteral("Fonts/msyh.ttc")));
        const QStringList families = QFontDatabase::applicationFontFamilies(fontId);
        if (!families.isEmpty()) app.setFont(QFont(families.first(), 9));
        app.setStyle(Theme::createStyle());
        Theme::setSpec(Theme::defaultSpec());
        Theme::apply(app);
        Anim::setEnabled(false);
        QMainWindow preview;
        MainWindowUI ui(&preview);
        preview.resize(1000, 650);
        preview.show();
        app.processEvents();
        int failures = 0;
        const auto expect = [&failures](bool ok, const char *message) {
            printf("%s %s\n", ok ? "PASS" : "FAIL", message);
            if (!ok) ++failures;
        };
        {
            using Dialog = InstanceSettingsDialog;
            Dialog dialog(QStringLiteral("Cover"), QStringLiteral("cover"), Dialog::Override{}, {}, {}, true);
            QImage gameIcon(16, 16, QImage::Format_ARGB32);
            gameIcon.fill(Qt::green);
            const QString name = QStringLiteral("Fixture item");
            dialog.setGameIconChoices({{name, gameIcon}});
            QToolButton *itemButton = nullptr;
            if (auto *menu = dialog.findChild<QWidget *>(Dialog::iconMenuName())) {
                for (auto *button : menu->findChildren<QToolButton *>()) {
                    if (button->text() == name) itemButton = button;
                }
            }
            if (itemButton != nullptr) itemButton->click();
            expect(itemButton != nullptr && dialog.iconChoice() == Dialog::localIconValue() &&
                       dialog.pickedIconImage() == gameIcon && dialog.pickedIconPath().isEmpty(),
                   "game item selection submits the decoded texture");
            dialog.markPickedIconSaved();
            auto *iconPreview = dialog.findChild<QLabel *>(Dialog::iconPreviewName());
            expect(dialog.pickedIconImage().isNull() && iconPreview && !iconPreview->pixmap().isNull(),
                   "saving the game item cover clears pending data and keeps the preview");
        }
        {
            ResourceDetailPage detail(&preview);
            detail.setModSettingsSlot(true);
            detail.setShowSnapshots(false);
            detail.show();
            auto *snapshots = detail.findChild<QCheckBox *>(ResourceDetailPage::showSnapshotsCheckBoxName());
            expect(snapshots && snapshots->isVisible() && detail.modSettingsButton()->isVisible(),
                   "instance mod details display both settings and snapshot controls");
            QKeyEvent alt(QEvent::KeyPress, Qt::Key_Alt, Qt::AltModifier);
            QApplication::sendEvent(&detail, &alt);
            expect(detail.showSnapshots(), "Alt toggles snapshots on instance mod details");
        }
        expect(ui.getTabWidget()->tabText(MainWindowUI::instancesTabIndex()) == QStringLiteral("管理"), "management navigation label");
        auto *launchSettings = preview.findChild<QWidget *>(MainWindowUI::settingsPanelName(QStringLiteral("launch")));
        auto *downloadSettings = preview.findChild<QWidget *>(MainWindowUI::settingsPanelName(QStringLiteral("download")));
        expect(launchSettings && launchSettings->isAncestorOf(preview.findChild<QWidget *>(MainWindowUI::gameLogWindowModeComboName())) &&
                   launchSettings->isAncestorOf(preview.findChild<QWidget *>(MainWindowUI::processPriorityComboName())),
               "game log window and process priority belong to launch settings");
        expect(downloadSettings && downloadSettings->isAncestorOf(preview.findChild<QWidget *>(MainWindowUI::warnMissingDependenciesCheckName())),
               "dependency warning belongs to download settings");
        {
            const QString creditButton = QStringLiteral("aboutModNameSource");
            auto *link = preview.findChild<QPushButton *>(creditButton);
            expect(link && link->isEnabled() && link->toolTip() == QStringLiteral("https://www.mcmod.cn/"),
                   "大陆地区的模组名称来源仍可跳转到 MC 百科");
            const RegionScope region(u"US");
            QMainWindow restricted;
            MainWindowUI restrictedUi(&restricted);
            auto *license = restricted.findChild<QPushButton *>(QStringLiteral("aboutModNameLicense"));
            bool hasCredit = false;
            for (const auto *label : restricted.findChildren<QLabel *>()) {
                if (label->text() == QStringLiteral("MC 百科") && !label->openExternalLinks()) hasCredit = true;
            }
            expect(hasCredit && !restricted.findChild<QWidget *>(creditButton) &&
                       license && license->isEnabled() && license->text() == QStringLiteral("CC BY-NC-SA 3.0"),
                   "受限地区保留 MC 百科文字署名和许可链接，移除百科跳转");
            auto *source = restricted.findChild<QPushButton *>(MainWindowUI::downloadSourceButtonName());
            auto *apiKey = restrictedUi.getCurseForgeApiKeyEdit();
            expect(source && !source->isEnabled() && source->toolTip().contains(QStringLiteral("MCIM")) &&
                       apiKey && apiKey->placeholderText() == MainWindowUI::curseForgeApiKeyPlaceholder(),
                   "受限地区仍禁用游戏换源，资源可用 MCIM，CurseForge 密钥可留空");
        }
        // 7a：实例带只剩「最近 / 收藏」两颗页签（28 高，字压在风景上），「当前」是上面那块启动区。
        for (const QString &name : {QStringLiteral("homeQuickRecentTab"), QStringLiteral("homeQuickFavoriteTab")}) {
            auto *tab = preview.findChild<QPushButton *>(name);
            expect(tab && tab->minimumSizeHint().width() >= 48 && tab->sizeHint().height() >= 28,
                   "home strip tabs keep a usable click target");
        }
        auto *currentTab = preview.findChild<QPushButton *>(QStringLiteral("homeQuickCurrentTab"));
        expect(currentTab && currentTab->isHidden(), "the current instance is the launch block, not a strip tab");
        // 「全部实例 ›」改成「管理」：纯导航，点了去管理页（不在主页里展开列表）。
        if (auto *manage = preview.findChild<QPushButton *>(MainWindowUI::homeInstanceSelectButtonName())) {
            expect(manage->text() == QStringLiteral("管理") && manage->toolTip().isEmpty(),
                   "strip header link reads 管理 with no tooltip");
            manage->click();
            app.processEvents();
            expect(ui.getTabWidget()->currentIndex() == MainWindowUI::instancesTabIndex(),
                   "管理 navigates to the instances page");
            ui.getTabWidget()->setCurrentIndex(MainWindowUI::homeTabIndex());
            app.processEvents();
        } else expect(false, "strip header link exists");
        MainWindowUI::HomePickerInstance instance;
        instance.id = QStringLiteral("custom-instance");
        instance.title = QStringLiteral("Adventure");
        instance.folderPath = QStringLiteral("D:/Games/Minecraft");
        instance.loaderKey = QStringLiteral("fabric");
        instance.favorite = true;
        instance.recent = true;
        instance.recentRank = 0;
        instance.current = true;
        instance.searchKeywords = QStringLiteral("1.21.1 0.16.9 我的整合包");
        // #255：中文实例名要能用全拼和首字母缩写查到。夹具沿用同一个 homePickerSearch。
        MainWindowUI::HomePickerInstance shenghuo;
        shenghuo.id = QStringLiteral("shenghuofixture");
        shenghuo.title = QStringLiteral("生活大冒险");
        shenghuo.folderPath = QStringLiteral("D:/Games/ShengHuo");
        shenghuo.loaderKey = QStringLiteral("forge");
        shenghuo.searchKeywords = QStringLiteral("1.20.1");
        {
            // 弹层锚在启动区那块「名字 + 版本」上：先摆一张当前实例卡。
            MainWindowUI::HomeQuickItem current;
            current.key = instance.id;
            current.name = instance.title;
            ui.setHomeQuickRows({current}, {}, {});
            app.processEvents();
        }
        ui.openHomeInstancePicker({}, {instance}, {}, {});
        app.processEvents();
        auto *search = preview.findChild<QLineEdit *>(QStringLiteral("homePickerSearch"));
        auto *list = preview.findChild<QListWidget *>(QStringLiteral("homePickerInstanceList"));
        if (search && list) {
            // #417：主页「当前实例」弹层直接列出全部实例，不显示「最近」或「收藏」分段。
            expect(list->count() == 1 && list->item(0)->text() == instance.title &&
                       list->item(0)->flags() != Qt::NoItemFlags,
                   "picker lists all instances directly without 最近 / 收藏 sections");
            for (const QString &query : {QStringLiteral("1.21 fabric 收藏"), QStringLiteral("0.16.9"),
                                        QStringLiteral("games recent"), QStringLiteral("我的整合包")}) {
                search->setText(query);
                expect(list->count() == 1, "expanded search keywords match");
            }
            search->setText(QStringLiteral("1.21 forge"));
            expect(list->count() == 0, "all search terms must match");
        } else expect(false, "home search controls exist");
        expect(preview.findChild<QPushButton *>(QStringLiteral("homePickerNew")) &&
                   preview.findChild<QPushButton *>(QStringLiteral("homePickerManage")),
               "picker footer has 新建实例 and 管理全部实例");
        ui.getTabWidget()->setCurrentIndex(MainWindowUI::instancesTabIndex());
        expect(!ui.homeInstancePickerOpen(), "switching away resets hidden home picker");
        ui.getTabWidget()->setCurrentIndex(MainWindowUI::homeTabIndex());
        expect(!ui.homeInstancePickerOpen(), "returning home does not restore stale picker");
        ui.openHomeInstancePicker({}, {instance}, {}, {});
        app.processEvents();
        if (auto *picker = preview.findChild<QWidget *>(MainWindowUI::homeInstancePickerName())) {
            QKeyEvent esc(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier);
            QApplication::sendEvent(picker, &esc);
            app.processEvents();
        }
        expect(!ui.homeInstancePickerOpen(), "escape closes home picker");
        ui.closeHomeInstancePicker();
        {
            // #255：中文实例名支持全拼与首字母缩写；拼音流按字段、按单个汉字切，
            // 不许把未识别字符（数字）跳过后再拼接，也不许跨字段拼出假命中。
            MainWindowUI::HomePickerInstance shenghuoDigit = shenghuo;
            shenghuoDigit.id = QStringLiteral("shenghuofixture-digit");
            shenghuoDigit.title = QStringLiteral("生活2大冒险");

            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
            ui.openHomeInstancePicker({}, {instance, shenghuo, shenghuoDigit}, {}, {});
            app.processEvents();
            auto *pinSearch = preview.findChild<QLineEdit *>(QStringLiteral("homePickerSearch"));
            auto *pinList = preview.findChild<QListWidget *>(QStringLiteral("homePickerInstanceList"));
            if (pinSearch == nullptr || pinList == nullptr) {
                expect(false, "home picker search controls exist for the pinyin fixture");
            } else {
                // 命中的那一行必须是目标实例，不能只是行数对得上。
                const auto matchedId = [pinSearch, pinList](const QString &query) {
                    pinSearch->setText(query);
                    return pinList->count() == 1 && pinList->item(0)->flags() != Qt::NoItemFlags
                               ? pinList->item(0)->data(Qt::UserRole).toString()
                               : QString();
                };
                expect(pinList->count() == 3 &&
                           pinList->item(0)->data(Qt::UserRole).toString() == instance.id &&
                           pinList->item(1)->data(Qt::UserRole).toString() == shenghuo.id &&
                           pinList->item(2)->data(Qt::UserRole).toString() == shenghuoDigit.id,
                       "the pinyin fixture lists all three instances directly");
                // 全拼与首字母都只该命中「生活大冒险」那一条：数字 2 不被跳过，
                // 否则「生活2大冒险」会被拼成同一条全拼 / 缩写，这里就该出两条。
                expect(matchedId(QStringLiteral("shenghuodamaoxian")) == shenghuo.id,
                       "full pinyin finds the Chinese instance and does not skip the digit in the other name");
                expect(matchedId(QStringLiteral("shdmx")) == shenghuo.id,
                       "initials find the Chinese instance and do not skip the digit in the other name");
                expect(matchedId(QStringLiteral("SHDMX")) == shenghuo.id,
                       "initials match regardless of case");
                expect(matchedId(QStringLiteral("shenghuodamaoxian 1.20.1")) == shenghuo.id,
                       "separate pinyin and version terms still match across fields");
                expect(matchedId(QStringLiteral("生活2大冒险")) == shenghuoDigit.id,
                       "the literal Chinese name of the digit fixture still finds it");
                // 字段之间不拼接：名字全拼的尾巴接不上后一个字段（id / 加载器）的开头。
                pinSearch->setText(QStringLiteral("xianshenghuo"));
                expect(pinList->count() == 0, "pinyin of the name does not run into the next field");
                pinSearch->setText(QStringLiteral("xianforge"));
                expect(pinList->count() == 0, "pinyin of the name does not run into the loader key");
                pinSearch->setText(QStringLiteral("shdmx 1.21"));
                expect(pinList->count() == 0, "a pinyin hit and another field's term still need every term");
                pinSearch->setText(QString());
                expect(pinList->count() == 3 &&
                           pinList->item(0)->data(Qt::UserRole).toString() == instance.id &&
                           pinList->item(1)->data(Qt::UserRole).toString() == shenghuo.id &&
                           pinList->item(2)->data(Qt::UserRole).toString() == shenghuoDigit.id,
                       "clearing the query restores all three instances directly");
                pinSearch->setText(QStringLiteral("   "));
                expect(pinList->count() == 3 &&
                           pinList->item(0)->data(Qt::UserRole).toString() == instance.id,
                       "a whitespace-only query keeps all three instances listed directly");
            }
            ui.closeHomeInstancePicker();
        }
        {
            // #194：弹层定宽，不随当前实例名变；长名那块收省略号、右边不从弹层下露出来；
            // 列表里名字被截断的行才出全名提示。
            MainWindowUI::HomePickerInstance longInstance = instance;
            longInstance.id = QStringLiteral("long-instance");
            longInstance.title = QStringLiteral("All the Mods 10 - ATM10-2-1.21.1-NeoForge（为检查截断提示而加长的一段整合包名称）");
            longInstance.current = false;
            struct Shot { int width = -1; bool covered = false; QListWidget *list = nullptr; };
            const auto openWith = [&](const MainWindowUI::HomePickerInstance &cur) {
                ui.closeHomeInstancePicker();
                QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
                MainWindowUI::HomeQuickItem current;
                current.key = cur.id;
                current.name = cur.title;
                ui.setHomeQuickRows({current}, {}, {});
                app.processEvents();
                ui.openHomeInstancePicker({}, {instance, longInstance}, {}, {});
                app.processEvents();
                Shot shot;
                auto *picker = preview.findChild<QWidget *>(MainWindowUI::homeInstancePickerName());
                auto *anchor = preview.findChild<QWidget *>(MainWindowUI::homeCurrentPickerName());
                if (picker == nullptr || anchor == nullptr || picker->parentWidget() == nullptr) return shot;
                shot.width = picker->width();
                const int anchorRight = anchor->mapTo(picker->parentWidget(), QPoint(anchor->width(), 0)).x();
                shot.covered = anchorRight <= picker->geometry().right() + 1;
                shot.list = picker->findChild<QListWidget *>(QStringLiteral("homePickerInstanceList"));
                return shot;
            };
            const Shot shortShot = openWith(instance);
            const Shot longShot = openWith(longInstance);
            expect(shortShot.width > 0 && shortShot.width == longShot.width,
                   QStringLiteral("home picker width stays fixed across short/long current names (%1 vs %2)")
                       .arg(shortShot.width).arg(longShot.width).toUtf8().constData());
            expect(shortShot.covered && longShot.covered, "the name block never pokes out from under the picker");
            if (QListWidget *list = longShot.list) {
                const QString sentinel = QStringLiteral("哨兵");
                const auto tipFor = [list, &sentinel](const QString &id) {
                    for (int i = 0; i < list->count(); ++i) {
                        if (list->item(i)->data(Qt::UserRole).toString() != id) continue;
                        const QPoint pos = list->visualItemRect(list->item(i)).center();
                        Popups::showTooltip(sentinel, list->viewport()->mapToGlobal(pos), list->viewport());
                        QHelpEvent event(QEvent::ToolTip, pos, list->viewport()->mapToGlobal(pos));
                        QApplication::sendEvent(list->viewport(), &event);
                        return Popups::tooltipText();
                    }
                    return QString();
                };
                expect(tipFor(longInstance.id) == longInstance.title, "a truncated picker row shows its full name on hover");
                expect(tipFor(instance.id) != instance.title, "a picker row whose name fits shows no tooltip");
                Popups::hideTooltip();
            } else expect(false, "home picker list exists");
            ui.closeHomeInstancePicker();
        }
        {
            // #387：实例切换弹层随窗口大小缩放、向上展开，搜索过滤时不改变尺寸与位置。
            const QSize savedSize = preview.size();
            QList<MainWindowUI::HomePickerInstance> many;
            many.reserve(30);
            for (int i = 0; i < 30; ++i) {
                MainWindowUI::HomePickerInstance item;
                item.id = QStringLiteral("resize-inst-%1").arg(i);
                item.title = i == 17 ? QStringLiteral("UniqueSearchTargetInstance")
                                     : QStringLiteral("生存整合包实例 %1").arg(i + 1);
                item.folderPath = QStringLiteral("D:/Games/Minecraft");
                item.loaderKey = (i % 2 == 0) ? QStringLiteral("fabric") : QStringLiteral("neoforge");
                item.subtitle = QStringLiteral("1.21.4");
                item.recent = i < 5;
                item.recentRank = i < 5 ? i : -1;
                item.current = (i == 0);
                many.append(item);
            }
            MainWindowUI::HomeQuickItem current;
            current.key = many.first().id;
            current.name = many.first().title;
            current.detail = QStringLiteral("1.21.4 / Fabric");
            current.current = true;
            ui.setHomeQuickRows({current}, {}, {});
            preview.resize(960, 620);
            app.processEvents();
            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
            ui.openHomeInstancePicker({}, many, {}, {});
            app.processEvents();

            auto *picker = preview.findChild<QWidget *>(MainWindowUI::homeInstancePickerName());
            auto *anchor = preview.findChild<QWidget *>(MainWindowUI::homeCurrentPickerName());
            auto *search = picker ? picker->findChild<QLineEdit *>(QStringLiteral("homePickerSearch")) : nullptr;
            auto *list = picker ? picker->findChild<QListWidget *>(QStringLiteral("homePickerInstanceList")) : nullptr;
            const auto coversAnchor = [](const QWidget *p, const QWidget *a) {
                if (!p || !a || !p->parentWidget()) return false;
                const QRect ar(a->mapTo(p->parentWidget(), QPoint(0, 0)), a->size());
                return p->geometry().contains(ar);
            };
            if (picker && anchor && search && list) {
                const QRect smallRect = picker->geometry();
                QWidget *host = picker->parentWidget();
                expect(smallRect.y() >= 48 && smallRect.y() + smallRect.height() == host->height() - 16 &&
                           coversAnchor(picker, anchor),
                       "home picker covers anchor and sits 16px above bottom at 960x620");

                preview.resize(1480, 970);
                app.processEvents();
                const QRect largeRect = picker->geometry();
                expect(largeRect.height() > smallRect.height() && largeRect.width() > smallRect.width(),
                       "open home picker grows wider and taller when window grows to 1480x970");
                expect(largeRect.y() >= 48 && largeRect.y() + largeRect.height() == host->height() - 16 &&
                           coversAnchor(picker, anchor),
                       "home picker covers anchor and sits 16px above bottom at 1480x970");

                search->setText(QStringLiteral("UniqueSearchTargetInstance"));
                app.processEvents();
                expect(list->isVisible() && list->count() == 1 && picker->geometry() == largeRect,
                       "filtering to 1 instance keeps home picker geometry unchanged");

                preview.resize(960, 620);
                app.processEvents();
                expect(picker->geometry() == smallRect,
                       "resizing window while filtered still uses full-list height");
                preview.resize(1480, 970);
                app.processEvents();
                expect(picker->geometry() == largeRect,
                       "resizing back while filtered restores large geometry");

                search->setText(QStringLiteral("NoSuchInstanceMatchesThisQuery"));
                app.processEvents();
                expect(list->isHidden() && picker->geometry() == largeRect,
                       "filtering to 0 instances keeps home picker geometry unchanged");

                search->clear();
                app.processEvents();
                expect(list->isVisible() && picker->geometry() == largeRect,
                       "clearing search keeps home picker geometry unchanged");
            } else {
                expect(false, "home picker resize fixtures exist");
            }
            ui.closeHomeInstancePicker();
            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);

            ui.openHomeInstancePicker({}, {instance}, {}, {});
            app.processEvents();
            auto *singlePicker = preview.findChild<QWidget *>(MainWindowUI::homeInstancePickerName());
            expect(singlePicker != nullptr && singlePicker->height() < qRound(970 * 0.6),
                   "home picker with 1 instance does not stretch to 60% window height");
            ui.closeHomeInstancePicker();
            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);

            preview.resize(savedSize);
            app.processEvents();
        }
        auto *button = ui.getToolboxButton();
        // 7a：工具箱是左导航轨底部的一项，和导航项一样铺满轨宽（不再按字宽收缩）。
        expect(button->sizePolicy().horizontalPolicy() == QSizePolicy::Expanding &&
                   button->parentWidget() != nullptr &&
                   button->width() * 10 >= button->parentWidget()->width() * 8,
               "toolbox trigger fills the rail footer width like a nav item");
        // 点「工具箱」直接切到工具箱选项卡并高亮，没有弹出框；已经在工具箱页上再点 = 回目录（交给 handler）。
        QStringList toolboxKeys;
        ui.setToolboxToolHandler([&toolboxKeys](const QString &key) { toolboxKeys << key; });
        expect(!button->isChecked(), "toolbox trigger idle before opening");
        button->click();
        expect(ui.getTabWidget()->currentIndex() == MainWindowUI::toolboxTabIndex() && button->isChecked() &&
                   toolboxKeys == QStringList{QString()},
               "toolbox button switches straight to the toolbox tab, no popup");
        button->click();
        expect(toolboxKeys == QStringList({QString(), QStringLiteral("catalog")}),
               "second click on the toolbox tab goes back to the catalog");
        ui.getTabWidget()->setCurrentIndex(MainWindowUI::homeTabIndex());
        expect(!button->isChecked(), "toolbox trigger highlight follows the current tab");
        AccountSkinDialog account;
        account.setStatusText(QStringLiteral("当前账号：Player（离线登录）"));
        account.setAccounts({{QStringLiteral("offline-player"), QStringLiteral("Player"), {}, true, true},
                             {QStringLiteral("other-player"), QStringLiteral("Adventure"), {}, false, true}});
        // （要求「那个账号页的宽度恢复一下，高度窄一点」）：这一页是**内嵌页**，
        // 摆进内容区之后宽高都由内容区说了算 ⇒ 这里量的是**它自己那两道约束**：
        // 宽**一道都不许有**（这一页铺满内容区 ⇒ 谁给它加一句 `setMaximumWidth` 这一条
        // 当场红）、高要有盖（否则它一路长到窗口底）。
        account.resize(900, 900);
        account.show();
        app.processEvents();
        expect(account.width() == 900, "account page width is not capped");
        auto *accountsPane = account.findChild<QWidget *>(QStringLiteral("accountManagementPane"));
        expect(accountsPane && accountsPane->width() <= 340,
               "account management pane stays compact instead of consuming half the page");
        auto *status = account.findChild<QLabel *>(AccountSkinDialog::statusLabelName());
        auto *pageTitle = account.findChild<QLabel *>(QStringLiteral("accountPageTitle"));
        expect(pageTitle && status && status->alignment().testFlag(Qt::AlignLeft) &&
                   status->mapTo(&account, QPoint()).y() > pageTitle->mapTo(&account, QPoint()).y(),
               "account page has a big title with the identity as its one-line subtitle (design .page-head)");
        auto *viewer = account.findChild<SkinViewer *>(AccountSkinDialog::viewerName());
        expect(viewer && viewer->width() == 288 && viewer->height() == 432,
               "account character preview has bounded dimensions");
        auto *login = account.findChild<QPushButton *>(AccountSkinDialog::addAccountButtonName());
        auto *body = account.findChild<QWidget *>(QStringLiteral("accountBody"));
        expect(body && body->height() < 520 && login &&
               login->mapTo(&account, QPoint()).y() < 280,  // 大标题 + 副标题之下：小节名、账号列表、「添加账号」
               "account controls stay top aligned without distributing surplus height into gaps");
        expect(login && login->grab().toImage().pixelColor(8, 8) == Theme::tokens().primary,
               "default login button keeps solid primary background");
        if (app.arguments().contains(QStringLiteral("--ui-refresh-preview")))
            account.grab().save(QStringLiteral("build/account-layout-preview.png"));
        // 中宽（真机默认窗 900 逻辑宽就在这一档）：两栏，皮肤 / 披风挪进账号栏下面，立绘放大占右栏。
        account.resize(720, 700);
        app.processEvents();
        auto *looks = account.findChild<QWidget *>(QStringLiteral("accountLooksPane"));
        const auto rectIn = [&account](QWidget *w) { return QRect(w->mapTo(&account, QPoint()), w->size()); };
        expect(accountsPane && viewer && looks && looks->parentWidget() == accountsPane &&
                   rectIn(viewer).left() > rectIn(accountsPane).right() && rectIn(viewer).right() < account.width() &&
                   viewer->width() > 208,
               "mid-width account page uses two columns (looks under accounts, larger preview on the right) without clipping");
        // 再窄（窗口最小宽 900 下到不了，兜底）才整列上下堆叠。
        account.resize(600, 700);
        app.processEvents();
        expect(accountsPane && viewer && rectIn(viewer).top() > rectIn(accountsPane).bottom(),
               "narrow account page stacks sections instead of clipping horizontal controls");
        account.hide();
        preview.resize(1200, 760);
        app.processEvents();
        auto *accountHost = ui.overlay();
        auto *accountArea = accountHost->openPage(AccountSkinDialog::windowTitle());
        expect(accountArea != nullptr, "account page opens in the real overlay shell");
        if (accountArea) {
            account.setParent(accountArea, Qt::Widget);
            accountArea->layout()->addWidget(&account);
            account.show();
            app.processEvents();
            auto *header = account.findChild<QWidget *>(QStringLiteral("accountHeaderBar"));
            // 设计稿：面包屑下面一行大标题（身份副标题 + 右侧「刷新档案」），留在本页顶上。
            expect(header && header->parentWidget() == &account && header->isVisible() && header->y() <= 16,
                   "embedded account page keeps its title row at the top of the page");
            expect(body && header && body->y() <= header->geometry().bottom() + 16,
                   "embedded account content follows the title row directly");
            if (app.arguments().contains(QStringLiteral("--ui-refresh-preview")))
                preview.grab().save(QStringLiteral("build/account-embedded-preview.png"));
            accountHost->closeOverlay();
            expect(header && header->parentWidget() == &account,
                   "closing account page returns header ownership safely");
        }
        {
            class MountProbe final : public QDialog {
            public:
                int parentChanges = 0;
                bool event(QEvent *event) override {
                    if (event->type() == QEvent::ParentChange) ++parentChanges;
                    return QDialog::event(event);
                }
            } page;
            class EnabledProbe final : public QObject {
            public:
                int changes = 0;
                bool eventFilter(QObject *, QEvent *event) override {
                    if (event->type() == QEvent::EnabledChange) ++changes;
                    return false;
                }
            } enabledProbe;
            QWidget *covered = ui.getTabWidget()->currentWidget();
            covered->installEventFilter(&enabledProbe);
            expect(accountHost->showPage(&page, QStringLiteral("Mount probe")),
                   "nonmodal page mounts successfully");
            expect(page.parentChanges == 1 && !page.isWindow()
                       && page.parentWidget()->layout()->indexOf(&page) >= 0,
                   "mounting reparents the dialog once directly into its final layout");
            const int changesAfterOpen = enabledProbe.changes;
            accountHost->setPromptBlockedWidget(nullptr);
            accountHost->setPromptBlockedWidget(button->parentWidget());
            expect(!covered->isEnabled() && enabledProbe.changes == changesAfterOpen,
                   "retargeting the same covered page does not enable and disable its subtree again");
            accountHost->closeOverlay();
            expect(covered->isEnabled(), "closing the page restores underlying keyboard access");
            covered->removeEventFilter(&enabledProbe);
            InstanceSettingsDialog embedded(QStringLiteral("Embedded"), QStringLiteral("Embedded"),
                                            {}, {}, {}, true, {}, accountHost->pageContainer(), true);
            expect(!embedded.isWindow() && embedded.parentWidget() == accountHost->pageContainer(),
                   "instance settings are constructed as a child of the final page container");
            expect(accountHost->showPage(&embedded, QStringLiteral("Embedded instance")),
                   "preconstructed instance settings mount without changing parents");
            embedded.showPage(InstanceSettingsDialog::launchCategoryKey());
            const QString oldJava = QStringLiteral("C:/test/java8-old/bin/java.exe");
            const QString newJava = QStringLiteral("C:/test/java8-new/bin/java.exe");
            int javaEdits = 0;
            QObject::connect(&embedded, &InstanceSettingsDialog::settingsEdited, &embedded, [&] { ++javaEdits; });
            const auto objectName = InstanceSettingsDialog::javaRuntimeComboName();
            auto *javaChoice = embedded.findChild<QComboBox *>(objectName);
            auto *javaPath = embedded.findChild<QLineEdit *>(InstanceSettingsDialog::javaPathEditName());
            expect(javaChoice && javaPath && !javaChoice->isEditable(),
                   "Java selection has a version list and a separate path editor");
            embedded.setJavaRuntimeChoices({{8, {oldJava, newJava}}});
            expect(javaChoice && javaChoice->count() == 5 && javaChoice->currentIndex() == 0 &&
                       javaChoice->itemText(2) != javaChoice->itemText(3) &&
                       !embedded.override().javaPath && !embedded.override().autoJava && javaEdits == 0,
                   "discovering multiple Java runtimes leaves the global selection unchanged");
            if (javaChoice) javaChoice->setCurrentIndex(javaChoice->findData(newJava));
            expect(embedded.override().javaPath == newJava && javaEdits == 1,
                   "picking a Java runtime writes its path as an override for this instance");
            if (javaChoice) javaChoice->setCurrentIndex(1);
            embedded.setJavaRuntimeChoices({{21, {oldJava}}});
            expect(!embedded.override().javaPath && embedded.override().autoJava && javaEdits == 2,
                   "choosing automatic persists even while runtime discovery finishes");
            if (javaChoice) javaChoice->setCurrentIndex(0);
            expect(!embedded.override().javaPath && !embedded.override().autoJava && javaEdits == 3,
                   "switching back to global removes the automatic override");
            if (javaPath) {
                javaPath->insert(newJava);
                javaPath->setCursorPosition(3);
                embedded.setJavaRuntimeChoices({{8, {oldJava, newJava}}});
                expect(javaChoice && javaChoice->currentData() == newJava && javaPath->cursorPosition() == 3 &&
                           embedded.override().javaPath == newJava && javaEdits == 3,
                       "runtime discovery keeps text and cursor while typing without forcing a save");
            }
            embedded.reject();
            expect(!accountHost->isOpen(), "embedded instance settings retain normal close semantics");
        }
        TaskCenterPanel running(nullptr, {}, {}, {}, nullptr, true);
        running.resize(1000, 500);
        running.showEmbedded();
        app.processEvents();
        auto *detailPane = running.findChild<QWidget *>(QStringLiteral("taskCenterDetailPane"));
        expect(detailPane && detailPane->width() == 270,
               "task center detail pane scales with the workspace (27% of 1000)");
        // 运行中的进程统一从导航轨底部的运行状态入口查看，任务中心里没有那一栏和它的开关。
        expect(!running.findChild<QWidget *>(QStringLiteral("taskCenterRunningPane"))
                   && !running.findChild<QPushButton *>(QStringLiteral("taskCenterRunningCollapse")),
               "task center has no running-process pane or toggle");
        running.resize(1400, 500);
        app.processEvents();
        expect(detailPane && detailPane->width() == 378,
               "wider workspace gives the detail pane more room (27% of 1400)");
        running.resize(700, 500);
        app.processEvents();
        running.resize(1000, 500);
        app.processEvents();
        expect(detailPane && detailPane->width() == 270, "detail width is restored after compact layout");
        {
            QList<TaskCenter::Item> longTasks;
            TaskCenter::Item longItem;
            longItem.key = QStringLiteral("long");
            longItem.title = QString(90, QLatin1Char('W')) + QStringLiteral(".jar");
            const QString summary = QStringLiteral("资源检查摘要 ").repeated(20).trimmed();
            longItem.detail = summary + QStringLiteral("\n检查结果\n").repeated(60);
            longItem.state = TaskCenter::State::Running;
            longItem.capabilities.cancel = true;
            longTasks << longItem;
            TaskCenter::Item doneItem = longItem;  // 同一份长说明，已结束那一档
            doneItem.key = QStringLiteral("longDone");
            doneItem.state = TaskCenter::State::Succeeded;
            doneItem.capabilities.cancel = false;
            doneItem.finishedAt = QDateTime::currentDateTime();
            longTasks << doneItem;
            TaskCenterPanel longPanel(nullptr, [&longTasks] { return longTasks; }, {},
                                      {}, nullptr, true);
            longPanel.setRowActionHandler(
                [](const QString &, TaskCenter::RowAction) {});
            longPanel.resize(1000, 500);
            longPanel.showEmbedded();
            app.processEvents();
            auto *longRow =
                longPanel.findChild<QWidget *>(MainWindowUI::taskCenterPanelRowName(0));
            auto *longCancel = longPanel.findChild<QPushButton *>(
                MainWindowUI::taskCenterPanelRowCancelName(0));
            // 行号 → 那一行的说明（按 key 认行，不假定进行中 / 已结束谁排前面）。
            const auto previewOf = [&longPanel](const QString &key) -> QLabel * {
                for (int i = 0; i < 4; ++i) {
                    QWidget *row = longPanel.findChild<QWidget *>(MainWindowUI::taskCenterPanelRowName(i));
                    if (row != nullptr && row->property(MainWindowUI::taskCenterPanelRowKeyProperty()).toString() == key)
                        return longPanel.findChild<QLabel *>(MainWindowUI::taskCenterPanelRowDetailName(i));
                }
                return nullptr;
            };
            // 进行中：固定两行高，放不下省略号收尾、全文进悬停提示（说明一直在变，行高不能跟着伸缩）。
            auto *preview = previewOf(QStringLiteral("long"));
            expect(preview && preview->height() == 2 * preview->fontMetrics().lineSpacing() &&
                       preview->text().startsWith(summary) && preview->toolTip().startsWith(summary),
                   "running task details take a fixed two-line preview and keep the full report in the tooltip");
            // 已结束：说明不会再变，保持最多折三行的预览。
            auto *donePreview = previewOf(QStringLiteral("longDone"));
            expect(donePreview && donePreview->wordWrap() && donePreview->text() == summary &&
                       donePreview->toolTip() == doneItem.detail &&
                       donePreview->height() > donePreview->fontMetrics().height() &&
                       donePreview->height() <= 3 * donePreview->fontMetrics().lineSpacing(),
                   "finished task details keep a wrapped, bounded preview and preserve the full report");
            auto *list = longPanel.findChild<QScrollArea *>(QStringLiteral("taskCenterTaskList"));
            expect(longRow && longCancel && list && list->viewport(),
                   "long task name still shows the row and its cancel button");
            if (longRow && longCancel && list && list->viewport()) {
                expect(longRow->width() <= list->viewport()->width(),
                       "a long file name does not widen the row past the scroll viewport");
                const QPoint corner =
                    longCancel->mapTo(&longPanel, QPoint(longCancel->width(), longCancel->height()));
                expect(corner.x() <= longPanel.width() && corner.y() <= longPanel.height(),
                       "the cancel button stays inside the panel with a long file name");
            }
            longPanel.hide();
        }
        {
            QList<TaskCenter::Item> tasks;
            TaskCenter::Item error;
            error.key = QStringLiteral("error"); error.title = QStringLiteral("游戏错误"); error.state = TaskCenter::State::Failed;
            TaskCenter::Item choice;
            choice.key = QStringLiteral("choice"); choice.title = QStringLiteral("等待选择"); choice.state = TaskCenter::State::WaitingUser;
            choice.percent = 70;
            choice.steps = {{QStringLiteral("检查启动文件"), TaskCenter::StepState::Done, {}},
                            {QStringLiteral("登录"), TaskCenter::StepState::Running, QStringLiteral("正在校验"), 35},
                            {QStringLiteral("等待启动"), TaskCenter::StepState::Pending, {}},
                            {QStringLiteral("完成"), TaskCenter::StepState::Pending, {}}};
            TaskCenter::Item interrupted;
            interrupted.key = QStringLiteral("interrupted"); interrupted.title = QStringLiteral("中断"); interrupted.state = TaskCenter::State::Interrupted;
            tasks = {error, choice, interrupted};
            TaskCenterPanel panel(nullptr, [&tasks] { return tasks; }, {}, {}, nullptr, true);
            panel.setRowActionHandler([&tasks](const QString &key, TaskCenter::RowAction action) {
                if (action != TaskCenter::RowAction::Viewed) return;
                for (auto &item : tasks)
                    if (item.key == key && (item.state == TaskCenter::State::Failed || item.state == TaskCenter::State::Interrupted))
                        item.attentionAcknowledged = true;
            });
            panel.resize(1000, 500); panel.showEmbedded(); app.processEvents();
            const auto row = [&panel](const QString &key) -> QWidget * {
                for (auto *widget : panel.findChildren<QWidget *>())
                    if (widget->property(MainWindowUI::taskCenterPanelRowKeyProperty()).toString() == key) return widget;
                return nullptr;
            };
            const auto click = [](QWidget *widget) {
                if (!widget) return;
                const QPointF p(widget->rect().center());
                QMouseEvent event(QEvent::MouseButtonPress, p, QPointF(widget->mapToGlobal(p.toPoint())),
                                  Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
                QApplication::sendEvent(widget, &event);
            };
            const auto attention = [&panel](int count) {
                for (auto *label : panel.findChildren<QLabel *>())
                    if (label->text() == QStringLiteral("需要处理：%1").arg(count)) return true;
                return false;
            };
            expect(attention(3), "unselected task details show outstanding attention count");
            click(row(error.key));
            expect(row(error.key) && row(error.key)->property("taskCenterSelected").toBool() && tasks[0].attentionAcknowledged,
                   "selecting an error highlights the row and acknowledges its attention");
            auto *detail = panel.findChild<QLabel *>(MainWindowUI::taskDetailTitleName());
            expect(detail && detail->text() == error.title && detail->isVisible(), "selected task details are visible immediately");
            click(row(choice.key));
            expect(row(choice.key)->property("taskCenterSelected").toBool() && !row(error.key)->property("taskCenterSelected").toBool(),
                   "task selection is exclusive");
            expect(!tasks[1].attentionAcknowledged, "viewing a choice does not resolve it");
            auto *stepBar = panel.findChild<TaskProgressBar *>(QStringLiteral("taskCenterFlowProgress"));
            expect(panel.findChild<QWidget *>(QStringLiteral("taskCenterFlowStep_3")) && stepBar &&
                       stepBar->maximum() == 100 && stepBar->value() == 35,
                   "details retain completed, current and pending workflow stages with active stage progress");
            click(row(choice.key));
            expect(attention(2) && !row(choice.key)->property("taskCenterSelected").toBool(),
                   "clicking the selected task again clears selection and restores overview");
            click(row(choice.key));
            auto *scroll = panel.findChild<QScrollArea *>(QStringLiteral("taskCenterTaskList"));
            click(scroll->viewport());
            expect(attention(2) && !row(choice.key)->property("taskCenterSelected").toBool(),
                   "blank click clears selection and restores updated overview counts");
            tasks[1].state = TaskCenter::State::Succeeded;
            tasks[1].percent = 100;
            for (auto &step : tasks[1].steps) step.state = TaskCenter::StepState::Done;
            click(row(choice.key));
            panel.refresh();
            expect(panel.findChild<QWidget *>(QStringLiteral("taskCenterFlowStep_3")) &&
                       !panel.findChild<TaskProgressBar *>(QStringLiteral("taskCenterFlowProgress")),
                   "workflow stages remain visible after progress completes");
            auto *completedBar = panel.findChild<TaskProgressBar *>(QStringLiteral("taskCenterDetailProgress"));
            expect(completedBar && completedBar->value() == 100, "completed task retains its measured overall progress");
            click(scroll->viewport());
            panel.refresh();
            expect(attention(1), "choice attention clears only after the task leaves WaitingUser");
            click(row(interrupted.key)); panel.refresh();
            expect(row(interrupted.key)->property("taskCenterSelected").toBool(), "selection survives refresh by task key");
            tasks.removeLast(); panel.refresh();
            expect(attention(0), "removing the selected task restores the unselected overview");
        }
        {
            // 失败行落在滚动区**下面**（用户没滚到）时，不许被标成"看过了"。
            // 旧实现只看 `m_scroll` 整体可不可见，一开面板就把所有失败行整批标掉 ——
            // 底栏那颗"没看过的失败"红点当场熄灭，用户却一行都没看见（而且是落盘的）。
            // 新判据是**逐行和视口相交**：滚下去露脸了才算看过。
            QList<TaskCenter::Item> tasks;
            for (int i = 0; i < 14; ++i) {
                TaskCenter::Item done;
                done.key = QStringLiteral("done-%1").arg(i);
                done.title = QStringLiteral("Completed task %1").arg(i);
                done.state = TaskCenter::State::Succeeded;
                tasks.append(done);
            }
            TaskCenter::Item failed;
            failed.key = QStringLiteral("failed-bottom");
            failed.title = QStringLiteral("Failed below the fold");
            failed.state = TaskCenter::State::Failed;
            failed.unreadFailure = true;
            tasks.append(failed);
            bool acknowledged = false;
            TaskCenterPanel panel(nullptr, [&tasks] { return tasks; }, {}, {}, nullptr, true);
            panel.setRowActionHandler([&acknowledged](const QString &key, TaskCenter::RowAction action) {
                if (action == TaskCenter::RowAction::Seen && key == QStringLiteral("failed-bottom")) {
                    acknowledged = true;
                }
            });
            panel.resize(1000, 420);
            panel.showEmbedded();
            app.processEvents();
            expect(!acknowledged, "a failed row below the fold is not silently marked as viewed");
            auto *list = panel.findChild<QScrollArea *>(QStringLiteral("taskCenterTaskList"));
            expect(list && list->verticalScrollBar()->maximum() > 0,
                   "the test really pushes the failed row out of the viewport");
            if (list) {
                list->verticalScrollBar()->setValue(list->verticalScrollBar()->maximum());
                app.processEvents();
                expect(acknowledged, "scrolling a failure into view marks unread only, not attention");
            }
            panel.hide();
        }
        {
            QList<TaskCenter::Item> tasks;
            for (const auto state : {TaskCenter::State::Running, TaskCenter::State::WaitingUser,
                                     TaskCenter::State::Failed, TaskCenter::State::Succeeded}) {
                TaskCenter::Item item;
                item.key = QString::number(tasks.size());
                item.title = QStringLiteral("任务-%1").arg(tasks.size());
                item.state = state;
                tasks.append(item);
            }
            TaskCenterPanel panel(nullptr, [&] { return tasks; }, [&] {
                tasks.removeIf([](const auto &item) { return !TaskCenter::stateIsActive(item.state); });
            }, {}, nullptr, true);
            panel.resize(1000, 500); panel.showEmbedded();
            app.processEvents();
            auto *filter = panel.findChild<QComboBox *>(QStringLiteral("taskCenterFilter"));
            auto *search = panel.findChild<QLineEdit *>(QStringLiteral("taskCenterSearch"));
            auto *clear = panel.findChild<QPushButton *>(MainWindowUI::taskCenterPanelClearButtonName());
            auto *scroll = panel.findChild<QScrollArea *>(QStringLiteral("taskCenterTaskList"));
            expect(filter && search && clear && scroll && !scroll->isAncestorOf(clear),
                   "task filtering and clear action stay outside the scrolling history");
            const auto rows = [&]() {
                int count = 0;
                for (auto *widget : panel.findChildren<QWidget *>())
                    if (widget->property(MainWindowUI::taskCenterPanelRowKeyProperty()).isValid()) ++count;
                return count;
            };
            const auto settle = [&]() { for (int pass = 0; pass < 5; ++pass) app.processEvents(); };
            if (filter && search && clear) {
                filter->setCurrentIndex(1); settle();
                expect(rows() == 2, "active filter includes running and waiting for a decision");
                filter->setCurrentIndex(2); settle();
                expect(rows() == 2, "finished filter includes both success and failure");
                filter->setCurrentIndex(3); settle();
                expect(rows() == 2, "attention filter includes unseen failures and decisions");
                auto *errorRow = panel.findChild<QWidget *>(MainWindowUI::taskCenterPanelRowName(1));
                if (errorRow) {
                    const QPointF p(errorRow->rect().center());
                    QMouseEvent press(QEvent::MouseButtonPress, p, QPointF(errorRow->mapToGlobal(p.toPoint())),
                                      Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
                    QApplication::sendEvent(errorRow, &press);
                }
                tasks[2].attentionAcknowledged = true;
                panel.refresh(); settle();
                auto *detail = panel.findChild<QLabel *>(MainWindowUI::taskDetailTitleName());
                expect(detail && detail->text() == tasks[2].title,
                       "acknowledging an error does not close its readable detail under attention filtering");
                search->setText(QStringLiteral("任务-1")); settle();
                expect(rows() == 1, "search combines with the state filter");
                search->clear(); filter->setCurrentIndex(0); settle();
                clear->click(); settle();
                expect(tasks.size() == 2 && rows() == 2 && !clear->isEnabled(),
                       "clear removes finished records but never cancels active work");
            }
            auto *host = ui.overlay();
            QWidget *page = host->openPage(QStringLiteral("任务工具栏测试"));
            expect(page != nullptr, "header actions can be attached to an open page");
            if (page) {
                auto *crumb = host->findChild<QLabel *>(OverlayHost::overlayTitleLabelName())->parentWidget();
                expect(crumb->height() == 30, "page without header widget keeps the 30px breadcrumb row");
                host->setPageHeaderWidget(panel.headerActions());
                expect(panel.headerActions()->parentWidget() != &panel, "task toolbar occupies the page title row");
                app.processEvents();
                for (QWidget *control : {static_cast<QWidget *>(filter), static_cast<QWidget *>(search),
                                         static_cast<QWidget *>(clear)}) {
                    const int want = control == clear ? Theme::actionHeight() : Theme::inputHeight();
                    expect(control && control->height() == want && control->mapTo(crumb, QPoint(0, 0)).y() >= 0 &&
                               control->mapTo(crumb, QPoint(0, 0)).y() + control->height() <= crumb->height(),
                           "header control (input / button height) fits inside the breadcrumb row");
                }
                host->closeOverlay();
                expect(panel.headerActions()->parentWidget() == &panel, "closing the page returns toolbar ownership safely");
                expect(crumb->height() == 30, "breadcrumb row returns to 30px once the header widget leaves");
            }
        }
        Anim::setEnabled(true);
        {
            QWidget canvas;
            canvas.resize(240, 160);
            canvas.show();
            app.processEvents();
            Anim::pageAppear(&canvas);
            auto *cover = canvas.findChild<QWidget *>(QStringLiteral("wtfmlPageCurtain"));
            expect(cover && cover->testAttribute(Qt::WA_OpaquePaintEvent),
                   "page curtain writes every pixel (underlay + content) so the covered page is not repainted each frame");
            QScrollBar bar(Qt::Vertical, &canvas);
            bar.resize(16, 120);
            bar.show();
            app.processEvents();
            Anim::scrollBarAppear(&bar);
            expect(bar.graphicsEffect() != nullptr, "scrollbar fade starts normally");
            // 模拟主线程错过整段动画，不应在恢复后重新补播全部帧。
            QThread::msleep(Anim::scrollBarMs() + 40);
            QElapsedTimer deadline;
            deadline.start();
            while (bar.graphicsEffect() && deadline.elapsed() < 100) {
                app.processEvents(QEventLoop::AllEvents, 5);
                QThread::msleep(1);
            }
            expect(bar.graphicsEffect() == nullptr,
                   "delayed animation catches up to elapsed time instead of replaying missed frames");
        }

        {
            QWidget canvas;
            canvas.resize(360,220);
            QFrame content(&canvas);
            content.setGeometry(canvas.rect());
            content.setStyleSheet(QStringLiteral("background: #aa1414; border: none;"));
            canvas.show();
            app.processEvents();
            bool coveredDuringChange=false;
            Anim::layoutTransition(&canvas,[&] {
                auto *cover=canvas.findChild<QWidget *>(QStringLiteral("wtfmlLayoutCurtain"),Qt::FindDirectChildrenOnly);
                coveredDuringChange=cover&&!cover->isHidden();
                content.raise();
                content.setStyleSheet(QStringLiteral("background: #2040a0; border: none;"));
                // QWidget/QSS geometry changes can finish on the next event turn.
                QTimer::singleShot(0,&content,[&] { content.setStyleSheet(QStringLiteral("background: #14a050; border: none;")); });
            },true);
            expect(coveredDuringChange,"layout transition covers the old frame before changing the live layout");
            auto *topCover=canvas.findChild<QWidget *>("wtfmlLayoutCurtain",Qt::FindDirectChildrenOnly);
            expect(canvas.findChildren<QWidget *>(QString(),Qt::FindDirectChildrenOnly).last()==topCover,
                   "opening a raised page cannot cover its own transition snapshot");
            QEventLoop ready;
            QTimer::singleShot(25,&ready,&QEventLoop::quit);
            ready.exec();
            auto *cover=canvas.findChild<QWidget *>(QStringLiteral("wtfmlLayoutCurtain"),Qt::FindDirectChildrenOnly);
            auto animations=cover?cover->findChildren<QVariantAnimation *>():QList<QVariantAnimation *>();
            if(!animations.isEmpty())animations.first()->setCurrentTime(animations.first()->duration()-1);
            const auto pixel=cover?cover->grab().toImage().pixelColor(180,110):QColor();
            expect(pixel.isValid()&&qAbs(pixel.red()-20)<3&&qAbs(pixel.green()-160)<3&&qAbs(pixel.blue()-80)<3,
                   "transition destination includes next-turn polish instead of flashing to a stale snapshot");
            Anim::cancelLayoutTransition(&canvas);
        }
        const auto settle = [] {
            QEventLoop loop;
            QTimer::singleShot(400, &loop, &QEventLoop::quit);
            loop.exec();
            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        };
        auto *home = ui.getTabWidget()->widget(MainWindowUI::homeTabIndex());
        const auto curtainCount = [&preview] {
            int count = 0;
            for (auto *curtain : preview.findChildren<QWidget *>(QStringLiteral("wtfmlLayoutCurtain")))
                if (!curtain->isHidden()) ++count;
            return count;
        };
        MainWindowUI::HomeQuickItem quick;
        quick.key = QStringLiteral("preview"); quick.name = QStringLiteral("Preview");
        quick.detail = QStringLiteral("Minecraft 1.21.1\nLast played today");
        MainWindowUI::HomeQuickItem longCard = quick;
        longCard.current = true;
        longCard.name = QStringLiteral("一个名称很长的整合包，用于检查主页卡片的显示宽度");
        longCard.detail = QStringLiteral("Minecraft 1.21.11-pre-release-with-a-long-version-name / NeoForge 21.11.0");
        ui.setHomeQuickRows({quick}, {longCard}, {quick});
        settle();
        auto *launchCard = home->findChild<QWidget *>(QStringLiteral("homeCurrentInstanceCard"));
        const int normalHeight = launchCard ? launchCard->height() : 0;
        auto *launchButton = home->findChild<QPushButton *>(QStringLiteral("homeCurrentLaunch"));
        ui.setHomeLaunchRunning(true);
        expect(launchButton && launchButton->property("wtfmlLaunchMode").toString() == QStringLiteral("launch") &&
                   launchButton->text() == QStringLiteral("启动游戏") && launchButton->iconSize() == QSize(18, 18) &&
                   launchButton->icon().pixmap(QSize(18, 18), 1.0).toImage() ==
                       VersionIcons::line(QStringLiteral("play"), 18, Theme::tokens().onPrimary, 2.0).toImage(),
               "even when the selected instance is running, the home primary button stays on launch for multi-launch");
        ui.setHomeLaunchRunning(false);
        expect(launchButton && launchButton->property("wtfmlLaunchMode").toString() == QStringLiteral("launch") &&
                   launchButton->text() == QStringLiteral("启动游戏"),
               "the home button stays in launch action");
        {
            auto *favorite = home->findChild<QWidget *>(QStringLiteral("homeFavoriteSection"));
            auto *recent = home->findChild<QWidget *>(QStringLiteral("homeQuickRecentSection"));
            auto *favoritePlay = favorite ? favorite->findChild<QPushButton *>(QStringLiteral("homeQuickPlay")) : nullptr;
            auto *recentPlay = recent ? recent->findChild<QPushButton *>(QStringLiteral("homeQuickPlay")) : nullptr;
            ui.setHomeLaunchBlocked(true);
            expect(ui.homeLaunchBlocked() && launchButton && !launchButton->isEnabled() &&
                       favoritePlay && !favoritePlay->isEnabled() && recentPlay && !recentPlay->isEnabled(),
                   "a running launch task disables the current launch button and both quick-play buttons");
            ui.setHomeLaunchBlocked(false);
            expect(!ui.homeLaunchBlocked() && launchButton && launchButton->isEnabled() &&
                       favoritePlay && favoritePlay->isEnabled() && recentPlay && recentPlay->isEnabled(),
                   "finishing the launch task restores the launch button and quick-play buttons");
        }
        // 实例切换是浮在页上的毛玻璃弹层：开着时启动区一像素都不动，也不起换页那层幕布。
        ui.openHomeInstancePicker({}, {instance}, {}, {});
        settle();
        expect(ui.homeInstancePickerOpen(), "the name block opens the instance popover");
        expect(launchCard && launchCard->height() == normalHeight && curtainCount() == 0,
               "the popover floats over the page; the launch card keeps its height");
        if (auto *anchor = home->findChild<QWidget *>(MainWindowUI::homeCurrentPickerName())) {
            expect(anchor->property("wtfmlOpen").toBool(), "the name block keeps its pressed look while the popover is open");
        }
        {
            // 点弹层外面（同一个窗里）= 收。
            QWidget *target = ui.getTabWidget();
            const QPointF local(2, 2);
            QMouseEvent press(QEvent::MouseButtonPress, local, target->mapToGlobal(local.toPoint()),
                              Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
            QCoreApplication::sendEvent(target, &press);
            settle();
            expect(!ui.homeInstancePickerOpen(), "an outside press closes the instance popover");
        }
        // 实例带：点卡片 = 设为当前（不展开别的面板）。
        {
            auto *favSection = home->findChild<QWidget *>(QStringLiteral("homeFavoriteSection"));
            auto *card = favSection ? favSection->findChild<QPushButton *>(QStringLiteral("homeQuickCard_preview"))
                                    : nullptr;
            expect(card != nullptr, "favorite page exposes the preview quick card");
            if (card) {
                auto *version = card->findChild<QLabel *>(QStringLiteral("homeQuickTileVersion"));
                auto *badge = card->findChild<QLabel *>(QStringLiteral("homeQuickCurrentBadge"));
                auto *play = card->findChild<QPushButton *>(QStringLiteral("homeQuickPlay"));
                expect(version && badge && play && version->property("elideMode").isValid() &&
                           card->toolTip().contains(longCard.name) && card->toolTip().contains(version->text()),
                       "long quick card labels elide and expose the full name and version");
                if (version && badge && play) {
                    card->setAttribute(Qt::WA_UnderMouse, false);
                    QEvent leave(QEvent::Leave);
                    QApplication::sendEvent(card, &leave);
                    card->clearFocus();
                    app.processEvents();
                    const QRect idleVersion = version->geometry();
                    const QRect idleBadge = badge->geometry();
                    card->setAttribute(Qt::WA_UnderMouse, true);
                    QEnterEvent enter(QPointF(1, 1), QPointF(1, 1), card->mapToGlobal(QPoint(1, 1)));
                    QApplication::sendEvent(card, &enter);
                    app.processEvents();
                    expect(!play->isHidden() && version->geometry() == idleVersion && badge->geometry() == idleBadge,
                           "revealing the play button keeps the version and current badge in place");
                    card->setDown(true);
                    app.processEvents();
                    expect(version->geometry() == idleVersion && badge->geometry() == idleBadge &&
                               version->geometry().right() < play->geometry().left() &&
                               badge->geometry().right() < play->geometry().left(),
                           "pressing the selected quick card keeps both labels clear of the play button");
                    card->setDown(false);
                    card->setAttribute(Qt::WA_UnderMouse, false);
                    QApplication::sendEvent(card, &leave);
                }
            }
            expect(preview.findChild<QWidget *>(QStringLiteral("homeQuickPopup")) == nullptr,
                   "the strip has no per-card popup any more");
        }
        // 名称和版本长度差异较大时，最近和收藏仍按相同宽度分配卡片。
        {
            MainWindowUI::HomeQuickItem wide = quick;
            wide.key = QStringLiteral("wide-version");
            wide.name = QStringLiteral("Pack");
            wide.detail = QStringLiteral("Minecraft 1.21.11-pre1 / NeoForge 21.11.0");
            auto longTile = longCard;
            longTile.key = QStringLiteral("long-preview");
            const QList<MainWindowUI::HomeQuickItem> items{quick, longTile, wide};
            ui.setHomeQuickRows({quick}, items, items);
            settle();
            for (const auto mode : {MainWindowUI::HomeQuickMode::Favorite, MainWindowUI::HomeQuickMode::Recent}) {
                ui.setHomeQuickMode(mode);
                settle();
                const auto sectionName = mode == MainWindowUI::HomeQuickMode::Favorite
                    ? QStringLiteral("homeFavoriteSection") : QStringLiteral("homeQuickRecentSection");
                auto *section = home->findChild<QWidget *>(sectionName);
                const auto findCard = [section](const QString &name) {
                    return section ? section->findChild<QPushButton *>(name) : nullptr;
                };
                auto *first = findCard(QStringLiteral("homeQuickCard_preview"));
                auto *second = findCard(QStringLiteral("homeQuickCard_long-preview"));
                auto *third = findCard(QStringLiteral("homeQuickCard_wide-version"));
                expect(first && second && third && first->width() == second->width() && second->width() == third->width() &&
                           third->mapTo(section, QPoint(third->width(), 0)).x() <= section->width() &&
                           third->toolTip().contains(QStringLiteral("NeoForge 1.21.11-pre1")),
                       "short and long quick cards share equal widths and keep their full labels in tooltips");
            }
            ui.setHomeLaunchBlocked(true);
            ui.setHomeQuickRows({quick}, {longCard}, {quick});
            ui.setHomeQuickMode(MainWindowUI::HomeQuickMode::Favorite);
            settle();
            auto *blockedSection = home->findChild<QWidget *>(QStringLiteral("homeFavoriteSection"));
            auto *blockedPlay = blockedSection
                ? blockedSection->findChild<QPushButton *>(QStringLiteral("homeQuickPlay")) : nullptr;
            auto *blockedLaunch = home->findChild<QPushButton *>(QStringLiteral("homeCurrentLaunch"));
            expect(blockedPlay && !blockedPlay->isEnabled() && blockedLaunch && !blockedLaunch->isEnabled(),
                   "rebuilt quick cards keep their play buttons disabled while a launch task runs");
            ui.setHomeLaunchBlocked(false);
            expect(blockedPlay->isEnabled() && blockedLaunch->isEnabled(),
                   "finishing the launch task restores rebuilt quick cards and the current launch button");
            settle();
        }
        // 实例带收起 / 展开：点箭头卡片排隐藏、页签留着，再点恢复；收起时点页签先展开再切过去。
        {
            const QSize previousSize = preview.size();
            preview.resize(MainWindowPageLayout::kMainWindowMinWidth, previousSize.height());
            QList<MainWindowUI::HomeQuickItem> tiles;
            for (int i = 0; i < 4; ++i) {
                auto item = longCard;
                item.key = QStringLiteral("compact-%1").arg(i);
                tiles.append(item);
            }
            ui.setHomeQuickRows({quick}, tiles, {quick});
            ui.setHomeQuickMode(MainWindowUI::HomeQuickMode::Favorite);
            settle();
            auto *section = home->findChild<QWidget *>(QStringLiteral("homeFavoriteSection"));
            auto *first = section ? section->findChild<QPushButton *>(QStringLiteral("homeQuickCard_compact-0")) : nullptr;
            auto *last = section ? section->findChild<QPushButton *>(QStringLiteral("homeQuickCard_compact-3")) : nullptr;
            auto *version = last ? last->findChild<QLabel *>(QStringLiteral("homeQuickTileVersion")) : nullptr;
            expect(section && first && last && version && first->width() == last->width() && version->isVisibleTo(last) &&
                       last->mapTo(section, QPoint(last->width(), 0)).x() <= section->width(),
                   "four long cards fit the minimum window width with equal widths and visible version labels");
            preview.resize(previousSize);
            ui.setHomeQuickRows({quick}, {longCard}, {quick});
            settle();
        }
        // T46.1 / T46.2：主页隐藏时改实例带数量（增 / 减，各连改两次），回到主页后卡宽与可见时一致。
        {
            const auto items = [&quick](int count) {
                QList<MainWindowUI::HomeQuickItem> list;
                for (int i = 0; i < count; ++i) {
                    auto item = quick;
                    item.key = QStringLiteral("count-%1").arg(i);
                    list.append(item);
                }
                return list;
            };
            const auto setCount = [&](int count) {
                ui.setHomeQuickRows({quick}, items(count), items(count));
                settle();
            };
            const auto widths = [&](MainWindowUI::HomeQuickMode mode) {
                ui.setHomeQuickMode(mode);
                settle();
                auto *section = home->findChild<QWidget *>(mode == MainWindowUI::HomeQuickMode::Favorite
                    ? QStringLiteral("homeFavoriteSection") : QStringLiteral("homeQuickRecentSection"));
                QList<int> result;
                for (auto *card : section->findChildren<QPushButton *>(
                         QRegularExpression(QStringLiteral("^homeQuickCard_count-"))))
                    result.append(card->width());
                return result;
            };
            setCount(2);
            const QList<int> two = widths(MainWindowUI::HomeQuickMode::Recent);
            setCount(4);
            const QList<int> four = widths(MainWindowUI::HomeQuickMode::Recent);
            const auto changeWhileHidden = [&](int from, int via, int to) {
                setCount(from);
                ui.getTabWidget()->setCurrentIndex(MainWindowUI::settingsTabIndex());
                settle();
                setCount(via);
                setCount(to);
                ui.getTabWidget()->setCurrentIndex(MainWindowUI::homeTabIndex());
                settle();
            };
            changeWhileHidden(2, 3, 4);
            expect(four.size() == 4 && widths(MainWindowUI::HomeQuickMode::Recent) == four && widths(MainWindowUI::HomeQuickMode::Favorite) == four,
                   "T46.1 strip cards keep the visible-state width after the count grows while home is hidden");
            changeWhileHidden(4, 3, 2);
            expect(two.size() == 2 && widths(MainWindowUI::HomeQuickMode::Recent) == two && widths(MainWindowUI::HomeQuickMode::Favorite) == two,
                   "T46.2 strip cards keep the visible-state width after the count shrinks while home is hidden");
            ui.setHomeQuickRows({quick}, {longCard}, {quick});
            ui.setHomeQuickMode(MainWindowUI::HomeQuickMode::Favorite);
            settle();
        }
        // #316 实例带收起 / 展开：选中的页签兼做开合钮（箭头在它字后面）；开合时当前实例区、启动按钮、
        // 立绘、账号头像、页签自己都不挪。默认窗口和 912×600 各量一次，动效开着，连动画中间帧一起量。
        {
            auto *cards = home->findChild<QWidget *>(QStringLiteral("homeQuickCards"));
            auto *favTab = home->findChild<QPushButton *>(QStringLiteral("homeQuickFavoriteTab"));
            auto *recentTab = home->findChild<QPushButton *>(QStringLiteral("homeQuickRecentTab"));
            auto *favSection = home->findChild<QWidget *>(QStringLiteral("homeFavoriteSection"));
            auto *recentSection = home->findChild<QWidget *>(QStringLiteral("homeQuickRecentSection"));
            auto *current = home->findChild<QWidget *>(QStringLiteral("homeQuickCurrentSection"));
            auto *viewer = home->findChild<QWidget *>(MainWindowUI::skinViewerName());
            auto *launch = home->findChild<QWidget *>(QStringLiteral("homeCurrentLaunch"));
            auto *account = home->findChild<QWidget *>(MainWindowUI::accountSkinButtonName());
            QList<bool> reported;
            ui.setHomeQuickCollapsedHandler([&reported](bool collapsed) { reported.append(collapsed); });
            expect(home->findChild<QWidget *>(QStringLiteral("homeQuickToggle")) == nullptr,
                   "the strip has no separate collapse arrow; the selected tab carries it");
            expect(cards && favTab && recentTab && favSection && recentSection && current && viewer && launch && account,
                   "the strip exposes its card body, tabs, both pages, and the home anchors to measure");
            if (cards && favTab && recentTab && favSection && recentSection && current && viewer && launch && account) {
                const auto run = [&app](int ms) {
                    QElapsedTimer clock;
                    clock.start();
                    while (clock.elapsed() < ms) app.processEvents();
                };
                const auto rectOf = [&preview](QWidget *w) { return QRect(w->mapTo(&preview, QPoint(0, 0)), w->size()); };
                const auto anchors = [&] {
                    return QList<QRect>{rectOf(current), rectOf(launch), rectOf(viewer), rectOf(account),
                                        rectOf(recentTab), rectOf(favTab)};
                };
                const QSize previousSize = preview.size();
                const bool animWas = Anim::enabled();
                Anim::setEnabled(true);
                for (const QSize size : {QSize(MainWindowPageLayout::kMainWindowDefaultWidth,
                                               MainWindowPageLayout::kMainWindowDefaultHeight),
                                         QSize(912, 600)}) {
                    printf("  #316 strip at %dx%d\n", size.width(), size.height());
                    preview.resize(size);
                    ui.setHomeQuickMode(MainWindowUI::HomeQuickMode::Recent);
                    run(300);
                    reported.clear();
                    expect(!ui.homeQuickCollapsed() && cards->isVisibleTo(&preview) && recentSection->isVisibleTo(&preview) &&
                               recentTab->isChecked() && !favTab->isChecked() &&
                               recentTab->toolTip() == QStringLiteral("收起最近与收藏") &&
                               recentTab->accessibleName() == recentTab->toolTip() && favTab->toolTip().isEmpty(),
                           "expanded strip shows its cards and the selected tab offers to collapse");
                    const QList<QRect> before = anchors();
                    recentTab->click();
                    run(90);
                    const QList<QRect> mid = anchors();
                    run(300);
                    expect(mid == before, "mid-collapse: current section, launch, figure, account and tabs stay put");
                    expect(ui.homeQuickCollapsed() && !cards->isVisibleTo(&preview) && !recentSection->isVisibleTo(&preview) &&
                               recentTab->isVisibleTo(&preview) && favTab->isVisibleTo(&preview) && recentTab->isChecked() &&
                               recentTab->toolTip() == QStringLiteral("展开最近与收藏") && reported == QList<bool>{true},
                           "clicking the selected tab hides the card row, keeps the tabs and reports the collapsed state");
                    expect(anchors() == before, "collapsed: nothing above the card row moved");
                    recentTab->click();
                    run(90);
                    const QList<QRect> midOpen = anchors();
                    run(300);
                    expect(midOpen == before && anchors() == before && !ui.homeQuickCollapsed() &&
                               cards->isVisibleTo(&preview) && recentSection->isVisibleTo(&preview) &&
                               reported == QList<bool>({true, false}),
                           "clicking it again expands the card row in place; nothing above moved");
                    recentTab->click();
                    run(300);
                    favTab->click();
                    run(300);
                    expect(!ui.homeQuickCollapsed() && cards->isVisibleTo(&preview) && favSection->isVisibleTo(&preview) &&
                               !recentSection->isVisibleTo(&preview) && favTab->isChecked() && !recentTab->isChecked() &&
                               favTab->toolTip() == QStringLiteral("收起最近与收藏") && recentTab->toolTip().isEmpty() &&
                               reported == QList<bool>({true, false, true, false}) && anchors() == before,
                           "clicking the other tab while collapsed expands, switches and moves the arrow there");
                }
                Anim::setEnabled(animWas);
                preview.resize(previousSize);
                // 启动时还原：不播动画，直接是收起的样子，也不再回调落盘。
                ui.setHomeQuickCollapsedHandler(nullptr);
                ui.setHomeQuickCollapsed(true, false);
                expect(!cards->isVisibleTo(&preview), "restoring a saved collapsed state hides the cards at once");
                ui.setHomeQuickCollapsed(false, false);
                settle();
            }
        }
        settle();
        ui.openHomeInstancePicker({}, {instance}, {}, {});
        ui.getTabWidget()->setCurrentIndex(MainWindowUI::instancesTabIndex());
        settle();
        ui.getTabWidget()->setCurrentIndex(MainWindowUI::homeTabIndex());
        expect(!ui.homeInstancePickerOpen() && !home->findChild<QWidget *>(QStringLiteral("wtfmlLayoutCurtain")),
               "switching tabs closes the picker without restoring stale content");
        {
            TaskCenter::Item item;
            item.key = QStringLiteral("popover-test-task");
            item.title = QStringLiteral("Open this task from the popover");
            item.state = TaskCenter::State::Running;
            ui.setTaskCenterContent([item] { return QList{item}; }, {});
            ui.getTaskSummaryButton()->click();
            auto *row = preview.findChild<QWidget *>(ActivityPopover::partName(QStringLiteral("Row"), item.key));
            if (row) {
                const QPointF local(row->rect().center());
                const QPointF global(row->mapToGlobal(local.toPoint()));
                QMouseEvent press(QEvent::MouseButtonPress, local, global, Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
                QMouseEvent release(QEvent::MouseButtonRelease, local, global, Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
                app.sendEvent(row, &press);
                app.sendEvent(row, &release);
                // 行点击要等这一轮事件派发完才关面板（回调里会析构这一行）。
                QApplication::processEvents();
            }
            const auto *detail = preview.findChild<QLabel *>(MainWindowUI::taskDetailTitleName());
            expect(preview.findChild<QWidget *>(MainWindowUI::taskCenterPanelName()) &&
                       detail && detail->text() == item.title,
                   "clicking a popover item opens the workspace with that task selected");
            ui.getTaskSummaryButton()->click();
            settle();
            ui.setTaskCenterContent({}, {});
        }
        ui.getTaskSummaryButton()->click();
        ActivityPopover::openAllIn(ui.getTaskSummaryButton()->window());
        expect(preview.findChild<QWidget *>(MainWindowUI::taskCenterPanelName()) && curtainCount() == 1,
               "task center open starts a bounded content transition");
        auto *curtain = preview.findChild<QWidget *>(QStringLiteral("wtfmlLayoutCurtain"));
        expect(curtain && curtain->testAttribute(Qt::WA_TransparentForMouseEvents) &&
                   curtain->geometry() == ui.overlay()->parentWidget()->rect(),
               "task center transition covers the full window surface for seamless backdrop fade without intercepting input");
        expect(curtain && curtain->parentWidget()->findChildren<QWidget *>(QString(),Qt::FindDirectChildrenOnly).last()==curtain,
               "task center opening snapshot is stacked above the page overlay");
        // 打开 / 收起任务中心中间帧：整窗背景一起过渡，内容区上边界与左边界内外两侧亮度不出现 L 形阶跃。
        {
            const auto sampleRowGray = [](const QImage &img, int x0, int x1, int y) {
                const qreal dpr = qMax(qreal(1.0), img.devicePixelRatio());
                const int py = qBound(0, qRound(y * dpr), img.height() - 1);
                const int px0 = qBound(0, qRound(x0 * dpr), img.width() - 1);
                const int px1 = qBound(px0, qRound(x1 * dpr), img.width() - 1);
                double sum = 0.0;
                int count = 0;
                for (int px = px0; px <= px1; ++px) {
                    sum += qGray(img.pixel(px, py));
                    ++count;
                }
                return count > 0 ? sum / count : 0.0;
            };
            const auto sampleColGray = [](const QImage &img, int x, int y0, int y1) {
                const qreal dpr = qMax(qreal(1.0), img.devicePixelRatio());
                const int px = qBound(0, qRound(x * dpr), img.width() - 1);
                const int py0 = qBound(0, qRound(y0 * dpr), img.height() - 1);
                const int py1 = qBound(py0, qRound(y1 * dpr), img.height() - 1);
                double sum = 0.0;
                int count = 0;
                for (int py = py0; py <= py1; ++py) {
                    sum += qGray(img.pixel(px, py));
                    ++count;
                }
                return count > 0 ? sum / count : 0.0;
            };
            const auto checkMidFrameContinuity = [&](const char *label) {
                QEventLoop waitReady;
                QTimer::singleShot(35, &waitReady, &QEventLoop::quit);
                waitReady.exec();
                auto *activeCurtain = preview.findChild<QWidget *>(QStringLiteral("wtfmlLayoutCurtain"));
                auto anims = activeCurtain ? activeCurtain->findChildren<QVariantAnimation *>()
                                           : QList<QVariantAnimation *>();
                if (!anims.isEmpty()) {
                    anims.first()->setCurrentTime(anims.first()->duration() / 2);
                    if (activeCurtain) activeCurtain->repaint();
                }
                const QImage mid = preview.grab().toImage();
                const QRect tabRect(ui.getTabWidget()->mapTo(&preview, QPoint(0, 0)),
                                    ui.getTabWidget()->size());
                const int topX0 = tabRect.left() + tabRect.width() * 35 / 100;
                const int topX1 = tabRect.left() + tabRect.width() * 55 / 100;
                const double topOut = sampleRowGray(mid, topX0, topX1, tabRect.top() - 3);
                const double topIn = sampleRowGray(mid, topX0, topX1, tabRect.top() + 3);
                const int leftY0 = tabRect.top() + tabRect.height() * 48 / 100;
                const int leftY1 = tabRect.top() + tabRect.height() * 68 / 100;
                const double leftOut = sampleColGray(mid, tabRect.left() - 3, leftY0, leftY1);
                const double leftIn = sampleColGray(mid, tabRect.left() + 3, leftY0, leftY1);
                const double topDiff = qAbs(topOut - topIn);
                const double leftDiff = qAbs(leftOut - leftIn);
                expect(activeCurtain != nullptr && !anims.isEmpty() && topDiff <= 12.0 && leftDiff <= 12.0, label);
            };
            checkMidFrameContinuity("task center open mid-frame has no luminance step across top or left content boundary");
            settle();
            ui.overlay()->dismiss();
            checkMidFrameContinuity("task center close mid-frame has no luminance step across top or left content boundary");
            settle();
            expect(!preview.findChild<QWidget *>(MainWindowUI::taskCenterPanelName()) && curtainCount() == 0,
                   "task center closes cleanly after mid-frame boundary check");
        }
        // 小提示弹窗打开时，外圈暗纱（overlayScrimVeil）与内容覆盖层同步淡入。
        {
            if (QWidget *prompt = ui.overlay()->openPrompt(true, false)) {
                Q_UNUSED(prompt);
                auto *veil = preview.findChild<QWidget *>(QStringLiteral("overlayScrimVeil"));
                expect(veil != nullptr && veil->isVisible() && veil->graphicsEffect() != nullptr &&
                           ui.overlay()->graphicsEffect() != nullptr,
                       "small prompt fades outer scrim veil together with the overlay content");
                ui.overlay()->closeOverlay();
                settle();
            }
        }
        ui.getTaskSummaryButton()->click();
        ActivityPopover::openAllIn(ui.getTaskSummaryButton()->window());
        ui.getTaskSummaryButton()->click();
        settle();
        expect(!preview.findChild<QWidget *>(MainWindowUI::taskCenterPanelName()) && curtainCount() == 0,
               "task center closes cleanly during opening animation");
        ui.getTaskSummaryButton()->click();
        ActivityPopover::openAllIn(ui.getTaskSummaryButton()->window());
        ui.getTabWidget()->setCurrentIndex(MainWindowUI::instancesTabIndex());
        expect(curtainCount() == 0, "switching tabs cancels task center animation immediately");
        ui.getTabWidget()->setCurrentIndex(MainWindowUI::homeTabIndex());
        ui.getTaskSummaryButton()->click();
        ActivityPopover::openAllIn(ui.getTaskSummaryButton()->window());
        preview.resize(1020, 670);
        settle();
        expect(curtainCount() == 0, "window resizing leaves no stale transition snapshot");
        // 页开着时点任务中心：必须是**提示层叠在页上**，不能挤掉页。
        {
            QDialog page;
            page.setObjectName(QStringLiteral("taskCenterOverlayProbePage"));
            auto *pageLayout = new QVBoxLayout(&page);
            auto *edit = new QLineEdit(QStringLiteral("unsaved-instance-state"), &page);
            pageLayout->addWidget(edit);
            auto *host = ui.overlay();
            expect(host->showPage(&page, QStringLiteral("测试页")),
                   "probe page opens on the overlay");
            QApplication::processEvents();
            ui.getTaskSummaryButton()->click();
            ActivityPopover::openAllIn(ui.getTaskSummaryButton()->window());
            QApplication::processEvents();
            expect(host->promptOpen(),
                   "task center stacks as a prompt layer over the page");
            expect(curtainCount() == 1, "task center over instance page uses the full content opening transition");
            auto *workspace = host->findChild<QWidget *>(QStringLiteral("taskCenterPromptWorkspace"));
            auto *toolbar = workspace ? workspace->findChild<QWidget *>(QStringLiteral("taskCenterToolbar")) : nullptr;
            expect(toolbar && toolbar->isVisible() && workspace->findChild<QComboBox *>(QStringLiteral("taskCenterFilter")),
                   "over-page task center retains filtering and header actions");
            expect(!host->graphicsEffect() && !host->promptCardWidget()->graphicsEffect(),
                   "full-size task center avoids a second prompt opacity effect");
            QDialog confirmation;
            auto *confirmationLayout = new QVBoxLayout(&confirmation);
            confirmationLayout->addWidget(new QLabel(QStringLiteral("Test confirmation"), &confirmation));
            QTimer::singleShot(0, &confirmation, [&] {
                QWidget *surface = confirmation.parentWidget();
                QImage image(surface->size(), QImage::Format_ARGB32_Premultiplied);
                image.fill(Qt::transparent);
                surface->render(&image, QPoint(), QRegion(), QWidget::DrawChildren);
                const QColor sampled = image.pixelColor(8, image.height() / 2);
                const QColor expected = Theme::tokens().card;
                expect(sampled.alpha() >= 240 && qAbs(sampled.red() - expected.red()) <= 2 &&
                           qAbs(sampled.green() - expected.green()) <= 2 &&
                           qAbs(sampled.blue() - expected.blue()) <= 2,
                       "a confirmation over the task center paints the normal prompt surface");
                confirmation.accept();
            });
            expect(host->execPromptOverTaskCenter(&confirmation) == QDialog::Accepted && host->promptOpen(),
                   "closing a nested confirmation leaves the task center open");
            if (auto *close = host->findChild<QPushButton *>(QStringLiteral("taskCenterPromptClose"))) {
                close->click();
                QElapsedTimer closeWait2;
                closeWait2.start();
                while (!host->pageOpen() && closeWait2.elapsed() < 1000) QApplication::processEvents();
                expect(host->pageOpen() && page.isVisible(),
                       "the close button returns to the same page");
            } else {
                expect(false, "task center prompt has a close button");
            }
            ui.getTaskSummaryButton()->click();
            ActivityPopover::openAllIn(ui.getTaskSummaryButton()->window());
            QApplication::processEvents();
            expect(host->promptOpen(), "task center reopens as a prompt layer");
            ui.getTaskSummaryButton()->click();
            {
                QElapsedTimer closeWait;
                closeWait.start();
                while (!host->pageOpen() && closeWait.elapsed() < 1000) QApplication::processEvents();
            }
            QApplication::processEvents();
            expect(host->pageOpen(), "prompt dismissed returns to page mode");
            expect(page.isVisible(), "prompt dismissed makes the page visible again");
            expect(edit->text() == QStringLiteral("unsaved-instance-state"), "task center closing preserves the original page edits");
            settle();
            expect(!host->findChild<QWidget *>(QStringLiteral("taskCenterPromptWorkspace")),
                   "closed task workspace and toolbar are released together");
            ui.getTaskSummaryButton()->click();
            ActivityPopover::openAllIn(ui.getTaskSummaryButton()->window());
            ui.getTabWidget()->setCurrentIndex(MainWindowUI::settingsTabIndex());
            QApplication::processEvents();
            expect(!host->promptOpen() && curtainCount() == 0,
                   "switching tabs clears an over-page task center without a stale transition");
            ui.getTabWidget()->setCurrentIndex(MainWindowUI::homeTabIndex());
            QApplication::processEvents();
            expect(host->pageOpen() && edit->text() == QStringLiteral("unsaved-instance-state"),
                   "returning to the owner tab restores the same underlying page");
            page.reject();
            QApplication::processEvents();
        }

        Anim::setEnabled(false);
        {
            QWidget host;
            host.resize(1100, 680);
            host.show();
            QList<TaskCenter::Item> tasks;
            for (int i = 0; i < 120; ++i) {
                TaskCenter::Item item;
                item.key = QString::number(i);
                item.title = QStringLiteral("Task %1").arg(i);
                item.state = i < 5 ? TaskCenter::State::Running : TaskCenter::State::Succeeded;
                item.percent = i < 5 ? 10 : 100;
                item.capabilities.cancel = i < 5;
                tasks.append(item);
            }
            int originalActions = 0, replacementActions = 0;
            TaskCenterPanel panel(&host, [&] { return tasks; }, {}, {}, &host, true);
            panel.setGeometry(host.rect());
            panel.setRowActivatedHandler([](const QString &) {});
            panel.setRowActionHandler([&](const QString &, TaskCenter::RowAction action) {
                if (action == TaskCenter::RowAction::Cancel) ++originalActions;
            });
            panel.showEmbedded();
            app.processEvents();
            QPointer<QWidget> stable = panel.findChild<QWidget *>(MainWindowUI::taskCenterPanelRowName(80));
            QPointer<QWidget> changed = panel.findChild<QWidget *>(MainWindowUI::taskCenterPanelRowName(0));
            QScrollBar *scrollBar = nullptr;
            for (auto *area : panel.findChildren<QScrollArea *>())
                if (stable && area->widget() == stable->parentWidget()) scrollBar = area->verticalScrollBar();
            expect(stable && changed && scrollBar && scrollBar->maximum() > 500,
                   "task refresh fixture has real scrollable rows");
            if (scrollBar) scrollBar->setValue(450);
            for (int frame = 0; frame < 20; ++frame) {
                tasks[0].percent = 20 + frame;
                panel.refresh();
                app.processEvents();
            }
            expect(stable && stable == panel.findChild<QWidget *>(MainWindowUI::taskCenterPanelRowName(80)),
                   "progress ticks preserve unchanged completed rows");
            auto *bar = panel.findChild<QProgressBar *>(MainWindowUI::taskCenterPanelRowBarName(0));
            expect(changed.isNull() && bar && bar->value() == 39,
                   "changed task updates progress without stale widgets");
            expect(scrollBar && scrollBar->value() == 450, "task progress preserves scroll position");
            if (stable) {
                const QPoint local = stable->rect().center();
                QMouseEvent press(QEvent::MouseButtonPress, QPointF(local),
                                  QPointF(stable->mapToGlobal(local)), Qt::LeftButton,
                                  Qt::LeftButton, Qt::NoModifier);
                app.sendEvent(stable, &press);
                tasks[80].bytesText = QStringLiteral("detail-only-fresh-bytes");
                panel.refresh();
                bool fresh = false;
                for (auto *label : panel.findChildren<QLabel *>())
                    fresh |= label->text() == tasks[80].bytesText;
                expect(stable && fresh, "reused row still shows latest selected task details");
            }
            QPointer<QWidget> beforeHandler = panel.findChild<QWidget *>(MainWindowUI::taskCenterPanelRowName(0));
            panel.setRowActionHandler([&](const QString &, TaskCenter::RowAction action) {
                if (action == TaskCenter::RowAction::Cancel) ++replacementActions;
            });
            panel.refresh();
            if (auto *cancel = panel.findChild<QPushButton *>(MainWindowUI::taskCenterPanelRowCancelName(0))) cancel->click();
            expect(beforeHandler.isNull() && originalActions == 0 && replacementActions == 1,
                   "replacing callbacks invalidates cached buttons");
            QPointer<QWidget> beforePalette = panel.findChild<QWidget *>(MainWindowUI::taskCenterPanelRowName(0));
            if (beforePalette) {
                QPalette next = beforePalette->parentWidget()->palette();
                next.setColor(QPalette::PlaceholderText, QColor(80, 60, 120));
                beforePalette->parentWidget()->setPalette(next);
                panel.refresh();
                expect(beforePalette.isNull(), "theme palette changes invalidate row presentation");
            }
            stable = panel.findChild<QWidget *>(MainWindowUI::taskCenterPanelRowName(80));
            expect(!stable.isNull(), "task still exists before removal");
            tasks.removeAt(80);
            panel.refresh();
            expect(stable.isNull(), "removed task releases cached row");
        }
        {
            QTemporaryDir files;
            QFile fixture(files.filePath(QStringLiteral("visible-row.jar")));
            expect(fixture.open(QIODevice::WriteOnly), "file row painting fixture opens");
            fixture.write("fixture");
            fixture.close();
            InstanceFilesPage page;
            page.setBatchMode(true);
            page.setCanDelete(true);  // 行尾有一颗垃圾桶，量它底下透不透选中底
            page.setMode(InstanceFilesPage::Mode::FilesOnly);
            page.resize(700, 350);
            page.setDirectory(files.path());
            page.refresh();
            // 先量隐藏状态，再用首次显示触发排版，避免用额外的 resize 掩盖时序问题。
            auto *tools = page.findChild<QWidget *>(QStringLiteral("modSelectionTools"));
            expect(tools && tools->styleSheet().isEmpty(),
                   "hidden file pages defer action bar padding until they have a visible width");
            page.show();
            app.processEvents();
            expect(tools && !tools->styleSheet().isEmpty(),
                   "the first show lays out the action bar without a manual resize");
            QListWidget *list = page.list();
            expect(list && list->count() == 1, "file row painting fixture displayed");
            if (list && list->count() == 1) {
                const QRect rowRect = list->visualItemRect(list->item(0));
                // 7a：行是代理画的（没有嵌进去的行控件），底只由视口铺一层 —— 半透明的 Base 叠两层，
                // 行就比列表空白处白一截。量法：整张列表垫在页面底上抓，行上那点对比列表空白处那点。
                expect(!rowRect.isEmpty() && list->indexWidget(list->model()->index(0, 0)) == nullptr,
                       "file row is painted by the delegate, no embedded row widget stacks a second base layer");
                if (!rowRect.isEmpty()) {
                    QWidget *viewport = list->viewport();
                    // 行左边距的竖直正中：选中底是圆角块，角上那几个像素是抗锯齿过渡，不能拿来比。
                    const QPoint rowSpot = viewport->mapTo(list, QPoint(rowRect.x() + 5, rowRect.center().y()));
                    const QPoint emptySpot(rowSpot.x(), viewport->mapTo(list, QPoint(0, rowRect.bottom() + 1)).y() + 20);
                    const auto shot = [list]() { return captureWidgetOn(list, Theme::tokens().page); };
                    const auto near = [](const QColor &a, const QColor &b) {
                        return qAbs(a.red() - b.red()) + qAbs(a.green() - b.green()) +
                                   qAbs(a.blue() - b.blue()) <= 4;
                    };
                    list->item(0)->setSelected(true);
                    app.processEvents();
                    {
                        const QImage image = shot();
                        const QColor got = image.pixelColor(rowSpot);
                        const QColor want = overOpaque(Theme::selectionFill(Theme::rowBase(list->palette())),
                                                       image.pixelColor(emptySpot));
                        expect(near(got, want), "embedded row shows exactly one selected layer over the list base");
                    }
                    {
                        // 行尾那颗垃圾桶是自动浮起的工具按钮：不悬停时一点底都不铺，选中底从它底下
                        // 透上来 —— 取它左边缘（字形之外）那一点，和行身同一个颜色。
                        const QRect trash = page.rowActionRect(0, InstanceFilesPage::RowAction::Delete);
                        const QImage image = shot();
                        const QPoint trashSpot = viewport->mapTo(list, QPoint(trash.left() + 1, trash.center().y()));
                        expect(!trash.isNull() && near(image.pixelColor(trashSpot), image.pixelColor(rowSpot)),
                               "row buttons sit on the selected background instead of white patches");
                    }
                    list->clearSelection();
                    app.processEvents();
                    {
                        const QImage image = shot();
                        expect(near(image.pixelColor(rowSpot), image.pixelColor(emptySpot)),
                               "embedded row restores background after selection clears");
                    }
                    list->item(0)->setSelected(true);
                    const QPoint point = list->visualItemRect(list->item(0)).center();
                    const QPoint global = list->viewport()->mapToGlobal(point);
                    QMouseEvent press(QEvent::MouseButtonPress, QPointF(point), QPointF(global),
                                      Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
                    QApplication::sendEvent(list->viewport(), &press);
                    expect(list->selectedItems().size() == 1,
                           "selected row stays selected until release so dragging remains possible");
                    QMouseEvent release(QEvent::MouseButtonRelease, QPointF(point), QPointF(global),
                                        Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
                    QApplication::sendEvent(list->viewport(), &release);
                    expect(list->selectedItems().isEmpty() && page.selectionBar()->isHidden(),
                           "clicking the only selected row clears selection and closes action panel");
                }
            }
        }
        {
            // #147：浮动面板里测不出进度的那件，条要滚，标题下那行跟着任务走。
            const bool animWas = Anim::enabled();
            Anim::setEnabled(true);
            QWidget host;
            host.resize(900, 700);
            auto *anchor = new QPushButton(QStringLiteral("Tasks"), &host);
            anchor->setGeometry(20, 640, 160, 40);
            host.show();
            QString detail = QStringLiteral("preparing");
            ActivityPopover::Handlers handlers;
            handlers.items = [&detail] {
                TaskCenter::Item run;
                run.key = QStringLiteral("i147");
                run.title = QStringLiteral("Install modpack");
                run.detail = detail;
                run.state = TaskCenter::State::Running;
                return QList<TaskCenter::Item>{run};
            };
            auto *pop = new ActivityPopover(anchor, handlers);
            pop->popUp();
            app.processEvents();
            const auto ticking = [pop] {
                auto *bar = pop->findChild<TaskProgressBar *>(
                    ActivityPopover::partName(QStringLiteral("Bar"), QStringLiteral("i147")));
                auto *timer = bar != nullptr ? bar->findChild<QTimer *>() : nullptr;
                return bar != nullptr && bar->minimum() == bar->maximum() && timer != nullptr && timer->isActive();
            };
            expect(ticking(), "popover indeterminate bar is a ticking TaskProgressBar");
            detail = QStringLiteral("installing loader");
            pop->refresh();
            app.processEvents();
            auto *line = pop->findChild<QLabel *>(
                ActivityPopover::partName(QStringLiteral("Detail"), QStringLiteral("i147")));
            expect(line != nullptr && line->text() == detail && ticking(),
                   "popover refresh updates the detail line and the rebuilt bar keeps ticking");
            pop->close();
            QApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
            Anim::setEnabled(animWas);
        }
        {
            QMainWindow window;
            MainWindowUI management(&window);
            auto *tree = management.getInstanceList();
            for (int i = 0; i < 60; ++i) {
                new QTreeWidgetItem(tree, {QStringLiteral("Fixture instance %1").arg(i)});
            }
            window.resize(1000, 650);
            auto *scrollbar = tree->verticalScrollBar();
            window.show();
            app.processEvents();

            Anim::installScrollBarAnimation(app);
            Anim::setEnabled(true);
            auto *tabs = management.getTabWidget();
            management.titleBar()->navButton(MainWindowUI::instancesTabIndex())->click();
            QCoreApplication::sendPostedEvents(tabs, QEvent::MetaCall);
            auto *cover = tabs->findChild<QWidget *>(QStringLiteral("wtfmlPageCurtain"),
                                                     Qt::FindDirectChildrenOnly);
            expect(tabs->currentIndex() == MainWindowUI::instancesTabIndex() &&
                       cover && cover->isVisible() && scrollbar->isVisible() && scrollbar->maximum() > 0,
                   "first sidebar visit animates a scrollable management list");
            expect(scrollbar->graphicsEffect() == nullptr,
                   "management snapshot includes the scrollbar at its final opacity");
            const auto pageShot = [&window] {
                const qreal dpr = window.devicePixelRatioF();
                QImage snapshot((QSizeF(window.size()) * dpr).toSize(), QImage::Format_ARGB32_Premultiplied);
                snapshot.setDevicePixelRatio(dpr);
                snapshot.fill(Qt::transparent);
                window.render(&snapshot);
                return snapshot;
            };
            const auto scrollbarPixel = [&window, scrollbar](const QImage &snapshot) {
                const qreal dpr = snapshot.devicePixelRatio();
                const QPoint point = scrollbar->mapTo(&window, QPoint(scrollbar->width() / 2, 20));
                return snapshot.pixelColor((QPointF(point) * dpr).toPoint());
            };
            QImage transitionShot;
            if (cover && cover->isVisible()) {
                if (auto *motion = cover->findChild<QVariantAnimation *>()) {
                    motion->setCurrentTime(motion->duration() - 1);
                }
                expect(!cover->testAttribute(Qt::WA_OpaquePaintEvent),
                       "the management animation reveals the live page before its curtain is removed");
                transitionShot = pageShot();
            }
            Anim::finishPageAppear(tabs);
            const auto liveShot = pageShot();
            const auto transitionPixel = transitionShot.isNull() ? QColor() : scrollbarPixel(transitionShot);
            const auto livePixel = scrollbarPixel(liveShot);
            const bool matchingPixel = transitionPixel.isValid() && livePixel.isValid() &&
                       qAbs(transitionPixel.red() - livePixel.red()) <= 3 &&
                       qAbs(transitionPixel.green() - livePixel.green()) <= 3 &&
                       qAbs(transitionPixel.blue() - livePixel.blue()) <= 3;
            if (!matchingPixel) {
                printf("Scrollbar pixels at handoff: %s, %s\n",
                       qUtf8Printable(transitionPixel.name(QColor::HexArgb)),
                       qUtf8Printable(livePixel.name(QColor::HexArgb)));
            }
            expect(matchingPixel,
                   "the scrollbar looks the same as the management animation hands off to the live page");
            const auto listRegion = QRect(tree->viewport()->mapTo(&window, QPoint()), tree->viewport()->size());
            const qreal dpr = liveShot.devicePixelRatio();
            const auto pixelRegion = QRect((QPointF(listRegion.topLeft()) * dpr).toPoint(),
                                           (QSizeF(listRegion.size()) * dpr).toSize()).intersected(liveShot.rect());
            const auto before = transitionShot.copy(pixelRegion);
            const auto after = liveShot.copy(pixelRegion);
            const bool validFrames = !before.isNull() && before.size() == after.size();
            int changed = 0;
            if (validFrames) {
                for (int y = 0; y < before.height(); ++y) {
                    const auto *a = reinterpret_cast<const QRgb *>(before.constScanLine(y));
                    const auto *b = reinterpret_cast<const QRgb *>(after.constScanLine(y));
                    for (int x = 0; x < before.width(); ++x)
                        changed += qMax(qAbs(qRed(a[x]) - qRed(b[x])),
                                        qMax(qAbs(qGreen(a[x]) - qGreen(b[x])), qAbs(qBlue(a[x]) - qBlue(b[x])))) > 8;
                }
            }
            printf("management list handoff: %d changed pixels in %dx%d at %.2f DPR\n",
                   changed, before.width(), before.height(), double(dpr));
            expect(validFrames && changed == 0,
                   "management list pixels stay consistent when the transition reveals the live page");

            scrollbar->hide();
            scrollbar->show();
            expect(scrollbar->graphicsEffect() != nullptr,
                   "scrollbars that appear outside a page transition still fade in");
            Anim::setEnabled(false);
        }
#ifdef Q_OS_LINUX
        {
            auto *maximize = preview.findChild<QAbstractButton *>(QStringLiteral("titleBarMaximize"));
            auto *minimize = preview.findChild<QAbstractButton *>(QStringLiteral("titleBarMinimize"));
            auto *close = preview.findChild<QAbstractButton *>(QStringLiteral("titleBarClose"));
            auto *border = preview.findChild<QWidget *>(QStringLiteral("linuxWindowResizeBorder"));
            const auto under = [&preview](QWidget *widget) {
                return widget && preview.childAt(widget->mapTo(&preview, widget->rect().center())) == widget;
            };
            expect(preview.windowFlags().testFlag(Qt::FramelessWindowHint) &&
                       under(maximize) && under(minimize) && under(close),
                   "Linux frameless controls are exposed and reachable");
            expect(border && preview.childAt(QPoint(0, 0)) == border &&
                       preview.childAt(preview.rect().center()) != border,
                   "Linux resize border only intercepts the outer edge");
            // Wayland 在 compositor 回送 configure 后才确认最大化或还原。
            const auto waitForMaximized = [&app, &preview](bool maximized) {
                QElapsedTimer deadline;
                deadline.start();
                while (preview.isMaximized() != maximized && deadline.elapsed() < 2000) {
                    app.processEvents();
                    QThread::msleep(10);
                }
                return preview.isMaximized() == maximized;
            };
            if (maximize) maximize->click();
            expect(waitForMaximized(true) && maximize &&
                       maximize->accessibleName() == QCoreApplication::translate("TitleBar", "还原") &&
                       border && border->isHidden(),
                   "Linux maximize changes the caption action and hides the resize border");
            if (maximize) maximize->click();
            expect(waitForMaximized(false) && maximize &&
                       maximize->accessibleName() == QCoreApplication::translate("TitleBar", "最大化") &&
                       border && border->isVisible(),
                   "Linux restore brings back the normal caption and resize border");
            if (minimize) minimize->click();
            expect(preview.isMinimized(), "Linux minimize changes the window state");
            preview.showNormal();
            if (close) close->click();
            expect(!preview.isVisible(), "Linux close closes the window");
        }
        {
            const QString simplified = QStringLiteral("Noto Sans CJK SC");
            const QStringList installed = QFontDatabase::families();
            QFont font(QStringLiteral("DejaVu Sans"));
            if (installed.contains(simplified) && installed.contains(font.family())) {
                QTextLayout layout(QStringLiteral("A设置"), font);
                layout.beginLayout();
                layout.createLine();
                layout.endLayout();
                const auto runs = layout.glyphRuns(1, 2);
                expect(!runs.isEmpty() && std::all_of(runs.cbegin(), runs.cend(), [&simplified](const QGlyphRun &run) {
                    return run.rawFont().familyName() == simplified;
                }), "Linux uses Simplified Chinese glyphs when the Latin font needs Han fallback");
            }
        }
#endif
        // #378: AuthlibLoginPrompt hint/status labels must not get inflated by QLabel::sizeHint()
        // narrow-width wrapping in either step 1 or confirmation step, at default or minimum window size.
        {
            for (const QSize winSize : {QSize(MainWindowPageLayout::kMainWindowDefaultWidth,
                                              MainWindowPageLayout::kMainWindowDefaultHeight),
                                        QSize(900, 590)}) {
                preview.resize(winSize);
                for (int i = 0; i < 4; ++i) app.processEvents();
                AuthlibLoginPrompt prompt;
                expect(prompt.show(ui.overlay()), "authlib prompt opens on overlay");
                prompt.serverEdit()->setText(QStringLiteral("https://littleskin.cn"));
                prompt.userEdit()->setText(QStringLiteral("alex@example.com"));
                prompt.passwordEdit()->setText(QStringLiteral("example-password"));
                for (int i = 0; i < 4; ++i) app.processEvents();
                QWidget *card = ui.overlay()->promptCardWidget();
                QWidget *content = prompt.box() ? prompt.box()->content() : nullptr;
                QLabel *status = prompt.statusLabel();
                QLabel *hint = nullptr;
                if (content != nullptr) {
                    for (QLabel *label : content->findChildren<QLabel *>()) {
                        if (label != status) {
                            hint = label;
                            break;
                        }
                    }
                }
                const auto checkSpacing = [&](bool confirmed) {
                    if (card == nullptr || content == nullptr || hint == nullptr || status == nullptr) {
                        expect(false, "authlib prompt geometry widgets exist");
                        return;
                    }
#ifdef Q_OS_LINUX
                    // 离屏平台上提示卡片刚 show / 刚切到确认步时内容还没过完第一趟布局
                    // （控件都还在 0,0，量到的间距是负的）：从里到外把这条链上的布局手动
                    // 激活一遍，再让事件循环走两拍。
                    for (QWidget *owner = content; owner != nullptr && owner != ui.overlay();
                         owner = owner->parentWidget()) {
                        if (owner->layout() != nullptr) owner->layout()->activate();
                    }
                    for (int pass = 0; pass < 4; ++pass) app.processEvents();
#endif
                    const int spacing = content->layout() ? content->layout()->spacing() : 8;
                    const int pwdToHint = hint->geometry().top() - prompt.passwordEdit()->geometry().bottom() - 1;
                    // Linux 的 CJK 回退字体行高比 14px 的拉丁字体大一档（21px），QLabel 与卡片
                    // 在高度上各让 1–2px：留出这一档余量，量到的数字写进失败文案里。
#ifdef Q_OS_LINUX
                    const int slack = 3;
#else
                    const int slack = 1;
#endif
                    const bool pwdOk = pwdToHint >= spacing - slack && pwdToHint <= spacing + slack + 1;
                    if (!pwdOk) {
                        printf("  pwdToHint=%d spacing=%d\n", pwdToHint, spacing);
                    }
                    expect(pwdOk, confirmed ? "authlib confirm step keeps hint tight below password field"
                                            : "authlib step 1 keeps hint tight below password field");
                    const bool hintOk = hint->height() <= hint->heightForWidth(hint->width()) + 2;
                    if (!hintOk) {
                        printf("  hint height=%d heightForWidth=%d\n", hint->height(),
                               hint->heightForWidth(hint->width()));
                    }
                    expect(hintOk, confirmed ? "authlib confirm step hint height matches heightForWidth"
                                             : "authlib step 1 hint height matches heightForWidth");
                    const bool cardOk = card->height() <= card->heightForWidth(card->width()) + 2 + slack;
                    if (!cardOk) {
                        printf("  card height=%d heightForWidth=%d\n", card->height(),
                               card->heightForWidth(card->width()));
                    }
                    expect(cardOk, confirmed ? "authlib confirm step card height matches heightForWidth"
                                             : "authlib step 1 card height matches heightForWidth");
                    if (confirmed) {
                        const int hintToStatus = status->geometry().top() - hint->geometry().bottom() - 1;
                        const bool statusGapOk =
                            hintToStatus >= spacing - slack && hintToStatus <= spacing + slack + 1;
                        if (!statusGapOk) {
                            printf("  hintToStatus=%d spacing=%d\n", hintToStatus, spacing);
                        }
                        expect(statusGapOk, "authlib confirm step keeps status tight below hint label");
                        expect(status->height() <= status->heightForWidth(status->width()) + 2,
                               "authlib confirm step status height matches heightForWidth");
                    }
                };
                checkSpacing(false);
                prompt.setConfirmation(QStringLiteral("LittleSkin"),
                                       QUrl(QStringLiteral("https://littleskin.cn/api/yggdrasil")));
                for (int i = 0; i < 4; ++i) app.processEvents();
                checkSpacing(true);
                prompt.close();
                for (int i = 0; i < 4; ++i) app.processEvents();
            }
        }
        Anim::setEnabled(false);
        failures += taskRowKeyboardChecks();
        failures += taskCompactKeyboardChecks();
        printf("UI refresh check: %d failure(s)\n", failures);
    return failures == 0 ? 0 : 1;
    
 return 0;
}



