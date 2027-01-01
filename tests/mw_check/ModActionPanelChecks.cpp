#include "ModActionPanelChecks.hpp"
#include "Theme.hpp"
#include "InstanceFilesPage.hpp"
#include "Animations.hpp"
#include "Glass.hpp"
#include "download/ModDependencies.hpp"
#include "download/DependencyInspection.hpp"
#include "controllers/DependencyPreview.hpp"
#include <QMenu>
#include "operations/TransferApply.hpp"
#include "manage/InstanceIconLookup.hpp"
#include "util/ZipUtil.hpp"
#include "util/ImageDecode.hpp"
#include <QBuffer>
#include <QJsonDocument>
#include <QJsonArray>
#include <QJsonObject>
#include <QApplication>
#include <QTemporaryDir>
#include <QListWidget>
#include <QHBoxLayout>
#include <QPushButton>
#include <QFile>
#include <QDir>
#include <QFontDatabase>
#include <QFutureWatcher>
#include <QtConcurrent/QtConcurrentRun>
#include <QEventLoop>
#include <QElapsedTimer>
#include <QTimer>
#include <QThread>
#include <QScrollArea>
#include <QScrollBar>
#include <QScreen>
#include <QDrag>
#include <QMouseEvent>
#include <QKeyEvent>
#include <cstdio>

int runModActionPanelChecks() {
    Anim::setEnabled(false);
    int failed = 0;
    auto check = [&](bool ok, const char *name) {
        std::printf("%s %s\n", ok ? "PASS" : "FAIL", name); if (!ok) ++failed;
    };
    QFontDatabase::addApplicationFont(QStringLiteral("C:/Windows/Fonts/msyh.ttc"));
    QApplication::setFont(QFont(QStringLiteral("Microsoft YaHei"), 10));
    qApp->setStyleSheet(Theme::widgetStyleSheet());
    // 不要写在 `cwd/build/...`：`mw_check.exe` 是从自己的目录跑的，
    // 那里没有 `build/` 这一层 ⇒ QTemporaryDir 无效、第一条 fixture 就 `return 1`，
    // 而且**一个字都不打印**（看起来像崩溃）。系统临时目录永远可用。
    QTemporaryDir dir;
    if (!dir.isValid()) { std::printf("FAIL temporary fixture directory unavailable\n"); return 2; }
    {
        QTemporaryDir iconFixtures;
        if (!iconFixtures.isValid()) return 2;
        const auto writeIconFixture = [](const QString &path, const QByteArray &bytes) {
            QFile file(path);
            return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
        };
        QImage image(8, 8, QImage::Format_ARGB32);
        image.fill(Qt::red);
        QByteArray png;
        QBuffer buffer(&png);
        if (!buffer.open(QIODevice::WriteOnly) || !image.save(&buffer, "PNG")) return 2;
        const QString icon = iconFixtures.filePath(QStringLiteral("embedded.png"));
        if (!writeIconFixture(icon, png)) return 2;
        const QString invalidIcon = iconFixtures.filePath(QStringLiteral("invalid.png"));
        if (!writeIconFixture(invalidIcon, "invalid image")) return 2;
        QStringList archives;
        const QList<QPair<QString, QByteArray>> declarations = {
            {QStringLiteral("fabric.mod.json"), R"({"icon":{"32":"assets/custom.png"}})"},
            {QStringLiteral("quilt.mod.json"), R"({"quilt_loader":{"metadata":{"icon":"assets/custom.png"}}})"},
            {QStringLiteral("META-INF/mods.toml"), "[[mods]]\nlogoFile=\"assets/custom.png\"\n"},
            {QStringLiteral("META-INF/neoforge.mods.toml"), "[[mods]]\nlogoFile='assets/custom.png'\n"},
            {QStringLiteral("mcmod.info"), R"([{"logoFile":"assets/custom.png"}])"}
        };
        int index = 0;
        for (const auto &declaration : declarations) {
            const QString manifest = iconFixtures.filePath(QStringLiteral("manifest-%1.json").arg(index));
            if (!writeIconFixture(manifest, declaration.second)) return 2;
            const QString archive = iconFixtures.filePath(QStringLiteral("icon-%1.jar.disabled").arg(index++));
            check(ZipUtil::createZip(archive, {{declaration.first, manifest},
                  {QStringLiteral("assets/custom.png"), icon}, {QStringLiteral("pack.png"), invalidIcon}}),
                  "create embedded mod icon fixture with different fallback");
            archives.append(archive);
        }
        const QString pack = iconFixtures.filePath(QStringLiteral("texture.zip"));
        check(ZipUtil::createZip(pack, {{QStringLiteral("pack.png"), icon}}), "create pack icon fixture");
        archives.append(pack);
        const auto icons = ZipUtil::readIconsBatch(archives);
        for (const auto &archive : archives) {
            check(icons.value(archive) == png && !ImageDecode::decode(icons.value(archive)).isNull(),
                  "embedded mod and pack icons read without network including disabled archives");
        }
        check(ZipUtil::readIconsBatch({iconFixtures.filePath(QStringLiteral("missing.zip"))}).isEmpty(),
              "unreadable archive allows network fallback");
        const QString corrupt = iconFixtures.filePath(QStringLiteral("corrupt.zip"));
        check(ZipUtil::createZip(corrupt, {{QStringLiteral("pack.png"), invalidIcon}}), "create invalid image fixture");
        const auto corruptBytes = ZipUtil::readIconsBatch({corrupt});
        check(ImageDecode::decode(corruptBytes.value(corrupt)).isNull(), "invalid embedded image allows network fallback");
        const QString large = iconFixtures.filePath(QStringLiteral("large.png"));
        if (!writeIconFixture(large, QByteArray(1024 * 1024 + 1, 'x'))) return 2;
        const QString oversized = iconFixtures.filePath(QStringLiteral("oversized.zip"));
        check(ZipUtil::createZip(oversized, {{QStringLiteral("pack.png"), large}}), "create oversized icon fixture");
        check(ZipUtil::readIconsBatch({oversized}).isEmpty(), "oversized embedded icon rejected before decode");
        for (const auto &archive : archives) QFile::remove(archive);
    }
    for (const auto &name : {QStringLiteral("Sodium.jar"), QStringLiteral("Iris.jar.disabled")}) {
        QFile file(dir.filePath(name));
        if (!file.open(QIODevice::WriteOnly) || file.write("fixture") < 0) return 1;
    }
    InstanceFilesPage page;
    page.setBatchMode(true); page.setCanToggle(true); page.setCanDelete(true);
    page.setActionPanelEnabled(true); page.setModMenu(true); page.setMode(InstanceFilesPage::Mode::FilesOnly);
    page.setDownloadText(QStringLiteral("下载新模组"), QStringLiteral("安装更多模组"));
    page.resize(1000, 640); page.show(); page.setDirectory(dir.path()); page.refresh();
    QApplication::processEvents();
    auto *list = page.findChild<QListWidget *>();
    auto *panel = page.selectionBar();
    check(list && list->count() == 2, "mod fixture displayed");
    const QString dragProbe = qEnvironmentVariable("WTFML_MOD_DRAG_PROBE");
    if (!dragProbe.isEmpty()) {
        QDir().mkpath(dragProbe);
        for (int i = 0; i < 50; ++i) {
            QFile file(dir.filePath(QStringLiteral("Drag-Fixture-%1.jar").arg(i, 2, 10, QLatin1Char('0'))));
            if (file.open(QIODevice::WriteOnly)) file.write("drag fixture");
        }
        page.refresh();
        page.resize(1100, 740);
        page.setWindowTitle(QStringLiteral("WTFML Drag Reproduction"));
        list->selectAll();
        QEventLoop interaction;
        QTimer capture;
        int frames = 0;
        QObject::connect(&capture, &QTimer::timeout, &page, [&] {
            if (!page.findChild<QDrag *>() || frames >= 120) return;
            page.screen()->grabWindow(page.winId()).save(dragProbe + QStringLiteral("/frame-%1.png").arg(frames++, 3, 10, QLatin1Char('0')));
        });
        capture.start(40);
        QTimer::singleShot(120000, &interaction, &QEventLoop::quit);
        QObject::connect(qApp, &QGuiApplication::lastWindowClosed, &interaction, &QEventLoop::quit);
        interaction.exec();
        return 0;
    }
    check(panel->isHidden(), "no selection hides action panel");
    auto *all = page.findChild<QPushButton *>(InstanceFilesPage::selectionButtonName(InstanceFilesPage::SelectionAction::SelectAll));
    auto *clear = page.findChild<QPushButton *>(InstanceFilesPage::selectionButtonName(InstanceFilesPage::SelectionAction::ClearAll));
    check(all->isVisible() && !clear->isEnabled(), "selection tools visible without selection");
    all->click(); QApplication::processEvents();
    auto *invert = page.selectionButtonAt(static_cast<int>(InstanceFilesPage::SelectionAction::InvertAll));
    int selectionChanges = 0;
    const auto selectionConnection = QObject::connect(list, &QListWidget::itemSelectionChanged,
        &page, [&] { ++selectionChanges; });
    invert->click();
    check(selectionChanges == 1 && list->selectedItems().isEmpty() && panel->isHidden(),
          "invert clears selected rows in one notification and refreshes panel state");
    invert->click();
    check(selectionChanges == 2 && list->selectedItems().size() == 2 && !panel->isHidden(),
          "invert restores visible selection in one notification");
    QObject::disconnect(selectionConnection);
    {
        QWidget *viewport = list->viewport();
        const QRect row = list->visualItemRect(list->item(0));
        const QPoint point(row.left() + 80, row.center().y());
        const QImage before = viewport->grab().toImage();
        QMouseEvent press(QEvent::MouseButtonPress, point, viewport->mapToGlobal(point),
                          Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(viewport, &press);
        const QImage held = viewport->grab().toImage();
        check(before.copy(row) == held.copy(row),
              "holding a selected row allows viewport paint events and preserves its rendering");
        QMouseEvent release(QEvent::MouseButtonRelease, point, viewport->mapToGlobal(point),
                            Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
        QApplication::sendEvent(viewport, &release);
        all->click();
    }
    QStringList inspectedPaths;
    QObject::connect(&page, &InstanceFilesPage::inspectDependenciesRequested, &page,
        [&](const QStringList &paths) { inspectedPaths = paths; });
    QTimer::singleShot(0, &page, [&page] {
        auto *menu = page.findChild<QMenu *>();
        if (!menu) return;
        if (auto *action = menu->findChild<QAction *>(QStringLiteral("modInspectDependencies"))) action->trigger();
        menu->close();
    });
    QTimer::singleShot(1000, &page, [&page] { if (auto *menu = page.findChild<QMenu *>()) menu->close(); });
    page.findChild<QPushButton *>(QStringLiteral("modMoreActions"))->click();
    check(inspectedPaths.size() == 2 && list->selectedItems().size() == 2,
          "dependency inspection menu forwards selected paths without clearing selection");
    check(!page.findChild<QPushButton *>(QStringLiteral("modCheckSelectedUpdates")),
          "manual update check removed from action panel");
    check(list->selectedItems().size() == 2 && !panel->isHidden(), "multi-selection opens panel");
    // #136：操作排在列表正上方一行（照 PCL），不再有右侧那条竖着滚的操作栏。
    // 整页只许列表自己一条竖滑条；选中后批量条原地顶替常用操作那一页。
    const auto onlyListScrolls = [&page, list] {
        for (auto *bar : page.findChildren<QScrollBar *>())
            if (bar->orientation() == Qt::Vertical && bar->isVisible() && bar != list->verticalScrollBar()) return false;
        return true;
    };
    auto *actionStack = page.findChild<QWidget *>(QStringLiteral("modActionStack"));
    auto *headerMore = page.findChild<QPushButton *>(QStringLiteral("modHeaderMore"));
    auto *headerFolder = page.openFolderButton();
    check(actionStack && !page.findChild<QScrollArea *>(QStringLiteral("modActionScroll")) && onlyListScrolls() &&
              list->width() > 850,
          "action row leaves the list full width and the list is the only vertical scroller");
    check(actionStack->mapTo(&page, QPoint(0, actionStack->height())).y() <= list->mapTo(&page, QPoint()).y() &&
              panel->parentWidget() == actionStack && !headerMore->isVisible() && all->isVisible(),
          "selection swaps the common actions for the batch bar in the row above the list");
    // 「下载新模组」「打开文件夹」「更多」同在常用操作那一页。
    check(page.downloadButton()->parentWidget() == headerMore->parentWidget() &&
              headerFolder->parentWidget() == headerMore->parentWidget() && !headerFolder->text().isEmpty(),
          "common action page pairs install, folder and maintenance actions");
    {
        // #322：多选后不可用的「启用」「更新」按钮使用实线框 + 低透明度文字/图标，不再画虚线框。
        list->clearSelection();
        for (int row = 0; row < list->count(); ++row) {
            if (!list->item(row)->data(InstanceFilesPage::disabledRole()).toBool()) {
                list->item(row)->setSelected(true);
                break;
            }
        }
        QApplication::processEvents();
        auto *enableBtn = page.selectionButtonAt(static_cast<int>(InstanceFilesPage::SelectionAction::Enable));
        auto *disableBtn = page.selectionButtonAt(static_cast<int>(InstanceFilesPage::SelectionAction::Disable));
        auto *updateBtn = page.selectionButtonAt(static_cast<int>(InstanceFilesPage::SelectionAction::Update));
        check(enableBtn && disableBtn && updateBtn && !enableBtn->isEnabled() && !updateBtn->isEnabled() &&
                  disableBtn->isEnabled(),
              "#322 selecting only an enabled mod disables Enable and Update while keeping Disable enabled");
        const auto maxAlpha = [](const QImage &img) {
            int peak = 0;
            for (int y = 0; y < img.height(); ++y)
                for (int x = 0; x < img.width(); ++x) peak = qMax(peak, qAlpha(img.pixel(x, y)));
            return peak;
        };
        for (QPushButton *btn : {enableBtn, updateBtn}) {
            const QString sheet = btn->styleSheet();
            check(!sheet.contains(QStringLiteral("dashed"), Qt::CaseInsensitive) &&
                      sheet.contains(QStringLiteral("QPushButton:disabled")) &&
                      sheet.contains(QStringLiteral("border: 1px solid ")),
                  "#322 disabled batch action button uses a solid border instead of dashed");
            const QImage normalIcon = btn->icon().pixmap(QSize(18, 18), QIcon::Normal).toImage();
            const QImage disabledIcon = btn->icon().pixmap(QSize(18, 18), QIcon::Disabled).toImage();
            check(maxAlpha(disabledIcon) > 0 && maxAlpha(disabledIcon) < maxAlpha(normalIcon),
                  "#322 disabled batch action icon lowers opacity relative to enabled state");
        }
        const QImage disabledShot = enableBtn->grab().toImage();
        all->click();
        QApplication::processEvents();
        const QImage enabledShot = enableBtn->grab().toImage();
        check(enableBtn->isEnabled() && disabledShot != enabledShot,
              "#322 disabled and enabled states of Enable button are visually distinct");
    }
    {
        list->setFocus();
        QKeyEvent esc(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier);
        QApplication::sendEvent(list, &esc);
        QApplication::processEvents();
        check(esc.isAccepted() && list->selectedItems().isEmpty() && panel->isHidden() && headerMore->isVisible(),
              "Esc clears the selection and brings the common actions back");
        QKeyEvent second(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier);
        second.ignore();
        QApplication::sendEvent(list, &second);
        check(!second.isAccepted(), "Esc without a selection is left for the dialog to go back");
        all->click(); QApplication::processEvents();
    }
    int toggles = 0;
    QObject::connect(&page, &InstanceFilesPage::batchToggleRequested, &page,
        [&](const QStringList &paths, bool) { toggles += paths.size(); });
    auto *enable = page.selectionButtonAt(static_cast<int>(InstanceFilesPage::SelectionAction::Enable));
    auto *disable = page.selectionButtonAt(static_cast<int>(InstanceFilesPage::SelectionAction::Disable));
    check(enable->isVisible() && disable->isVisible() && enable->isEnabled() && disable->isEnabled(),
          "mixed selection exposes both direct state actions");
    enable->click();
    check(toggles == 1 && list->selectedItems().size() == 2, "mixed selection enables only disabled file and keeps selection");
    const QString renamed = dir.filePath(QStringLiteral("Iris.jar"));
    QFile::rename(dir.filePath(QStringLiteral("Iris.jar.disabled")), renamed);
    page.refresh(); QApplication::processEvents();
    check(list->selectedItems().size() == 2, "refresh preserves stable file identities after rename");
    const auto preview = qEnvironmentVariable("WTFML_MOD_PREVIEW_DIR");
    if (!preview.isEmpty()) { QDir().mkpath(preview); page.grab().save(preview + QStringLiteral("/mods-wide.png")); }
    {
        const auto previousTheme = Theme::current();
        Theme::setSpec(Theme::presetSpec(QStringLiteral("emerald")));
        Theme::apply(*qApp);
        QApplication::processEvents();
        const QImage lightIcon = disable->icon().pixmap(18, 18).toImage();
        Theme::setSpec(Theme::presetSpec(QStringLiteral("dark")));
        Theme::apply(*qApp);
        QApplication::processEvents();
        auto *remove = page.selectionButtonAt(static_cast<int>(InstanceFilesPage::SelectionAction::Delete));
        const auto fill = [&page](QPushButton *button) {
            const QPoint at = button->mapTo(&page, QPoint(button->width() / 2, 3));
            return page.grab().toImage().scaled(page.size()).pixelColor(at);
        };
        check(Glass::contrast(remove->palette().color(QPalette::ButtonText), fill(remove)) >= 4.5,
              "dark-theme delete text has readable contrast against its button surface");
        check(!enable->isEnabled() && disable->isEnabled() && fill(enable) != fill(disable),
              "disabled mod action has a distinct surface from available actions in dark theme");
        check(enable->icon().pixmap(18, 18, QIcon::Disabled).toImage() != enable->icon().pixmap(18, 18).toImage(),
              "action icons distinguish disabled state after a live theme switch");
        check(lightIcon != disable->icon().pixmap(18, 18).toImage(), "enabled action icons follow a light-to-dark theme change");
        if (!preview.isEmpty()) page.grab().save(preview + QStringLiteral("/mods-dark.png"));
        Theme::setSpec(previousTheme);
        Theme::apply(*qApp);
        QApplication::processEvents();
    }
    check(!enable->text().isEmpty() && !enable->icon().isNull(), "wide batch bar shows icons with text labels");
    for (int w : {760, 480, 760}) {
        page.resize(w, 640);
        QApplication::processEvents();
        if (w == 760) {
            auto *more = page.findChild<QPushButton *>(QStringLiteral("modMoreActions"));
            check(!enable->text().isEmpty() && !disable->text().isEmpty() && more &&
                      !more->text().isEmpty() && more->geometry().right() < clear->geometry().left(),
                  "standard instance width shows labeled mod actions after shrinking and growing");
            if (!preview.isEmpty()) page.grab().save(preview + QStringLiteral("/mods-standard.png"));
        }
    }
    page.resize(560, 640); QApplication::processEvents();
    auto *moreActions = page.findChild<QPushButton *>(QStringLiteral("modMoreActions"));
    const auto insidePage = [&page](QWidget *w) {
        return w->isVisible() && page.rect().contains(QRect(w->mapTo(&page, QPoint()), w->size()));
    };
    check(page.width() == 560 && list->width() > 450 && insidePage(moreActions) && insidePage(clear) &&
              insidePage(invert),
          "narrow batch bar does not force minimum width and keeps every action on screen");
    if (!preview.isEmpty()) page.grab().save(preview + QStringLiteral("/mods-narrow.png"));
    page.resize(440, 640); QApplication::processEvents();
    check(enable->text().isEmpty() && !enable->icon().isNull() && !enable->toolTip().isEmpty() &&
              !enable->accessibleName().isEmpty() && insidePage(moreActions) && insidePage(invert),
          "too narrow for labels: batch bar falls back to icons with tooltips and accessible names");
    page.resize(560, 640); QApplication::processEvents();
    page.resize(560, 420); QApplication::processEvents();
    check(page.height() == 420 && insidePage(moreActions) && onlyListScrolls(),
          "short window keeps the action row and only the list scrolls");
    if (!preview.isEmpty()) page.grab().save(preview + QStringLiteral("/mods-short.png"));
    page.resize(560, 640); QApplication::processEvents();
    // 「已选 N 项」按最大位数预留宽度：选中 1 个和 12 个只差一位数字，按钮带不带字
    // 不该跟着变（判定只看页宽）。二分出「刚够带字」的最小页宽，再在同一个宽度上把
    // 选中数从 1 加到 12 —— 修之前 12 会多顶出一位数字，六颗按钮当场收成图标。
    {
        QTemporaryDir countDir;
        if (!countDir.isValid()) return 2;
        for (int i = 0; i < 12; ++i) {
            QFile file(countDir.filePath(QStringLiteral("count-%1.jar").arg(i, 2, 10, QLatin1Char('0'))));
            if (!file.open(QIODevice::WriteOnly) || file.write("fixture") < 0) return 1;
        }
        InstanceFilesPage counted;
        counted.setBatchMode(true);
        counted.setCanToggle(true);
        counted.setCanDelete(true);
        counted.setActionPanelEnabled(true);
        counted.setMode(InstanceFilesPage::Mode::FilesOnly);
        counted.resize(900, 640);
        counted.show();
        counted.setDirectory(countDir.path());
        counted.refresh();
        QApplication::processEvents();
        auto *countedList = counted.findChild<QListWidget *>();
        auto *countedEnable = counted.findChild<QPushButton *>(
            InstanceFilesPage::selectionButtonName(InstanceFilesPage::SelectionAction::Enable));
        auto *countedAll = counted.findChild<QPushButton *>(
            InstanceFilesPage::selectionButtonName(InstanceFilesPage::SelectionAction::SelectAll));
        if (countedList == nullptr || countedEnable == nullptr || countedAll == nullptr) return 2;
        const auto labelsShown = [&countedEnable] {
            QApplication::processEvents();
            return !countedEnable->text().isEmpty();
        };
        countedList->item(0)->setSelected(true);
        int lo = 240;
        int hi = 1400;
        while (lo < hi) {
            const int mid = lo + (hi - lo) / 2;
            counted.resize(mid, 640);
            QApplication::processEvents();
            if (labelsShown()) hi = mid; else lo = mid + 1;
        }
        counted.resize(lo, 640);
        QApplication::processEvents();
        const bool oneShown = labelsShown();
        countedAll->click();
        const bool twelveShown = labelsShown();
        check(oneShown && twelveShown && countedList->selectedItems().size() == 12,
              "selection count does not fold batch labels: 1 and 12 keep text at the label threshold");

        // 藏起来的按钮不参与「带字时排不排得下」：否则模组页的复制/移动（这一页用不上）
        // 会把展开阈值抬高，造成收着时拉很宽才展开、展开后又提前收回去的死区。
        {
            QWidget bar;
            auto *layout = new QHBoxLayout(&bar);
            const QString label = QStringLiteral("启用");
            QPushButton visible(label, &bar);
            QPushButton hidden(QString(80, QLatin1Char('x')), &bar);
            InstanceFilesPage::markSelectionAction(&visible, InstanceFilesPage::SelectionIcon::Enable);
            InstanceFilesPage::markSelectionAction(&hidden, InstanceFilesPage::SelectionIcon::CopyTo);
            layout->addWidget(&visible);
            layout->addWidget(&hidden);
            hidden.hide();
            bar.show();
            QApplication::processEvents();
            const int available = bar.sizeHint().width() + 8;
            visible.setText({});
            hidden.setText({});
            check(!InstanceFilesPage::fitSelectionLabels(&bar, available) && visible.text() == label,
                  "hidden batch actions do not raise the icon-to-label threshold");
        }
    }
    QFile::remove(renamed);
    page.refresh(); QApplication::processEvents();
    check(list->selectedItems().size() == 1 && !panel->isHidden(), "partial removal retains remaining selection");
    page.setSearchText(QStringLiteral("no-such-mod")); QApplication::processEvents();
    check(list->selectedItems().isEmpty() && panel->isHidden(), "filter cannot leave hidden selected operations");
    page.setSearchText(QString()); all->click();
    clear->click();
    check(list->selectedItems().isEmpty() && panel->isHidden(), "clear selection closes panel");
    check(page.downloadButton()->isVisible() && headerMore->isVisible() && headerFolder->isVisible(),
          "clearing the selection restores install, folder and maintenance actions");
    // 第一次禁用一项时「启用 / 禁用」两颗胶囊冒出来：操作行、列表视口落在哪，都得和禁用前一样
    // （否则列表整体下跳，指针底下换成另一行，连点开关会点错）。胶囊排进搜索那一排还是另起一行
    // 的临界宽度随字体浮动，所以 400~1120 每 40 一档逐档扫，两种都得稳。
    {
        QStringList moved;
        bool sawTwoRows = false, sawOneRow = false;
        QTemporaryDir stableDir;
        for (int i = 0; i < 12; ++i) {
            QFile file(stableDir.filePath(QStringLiteral("stable-%1.jar").arg(i, 2, 10, QLatin1Char('0'))));
            if (!file.open(QIODevice::WriteOnly) || file.write("fixture") < 0) return 1;
        }
        for (int width = 400; width <= 1120; width += 40) {
            InstanceFilesPage stable;
            stable.setBatchMode(true); stable.setCanToggle(true); stable.setCanDelete(true);
            stable.setCanFilterUpdates(true);
            stable.setActionPanelEnabled(true); stable.setMode(InstanceFilesPage::Mode::FilesOnly);
            stable.setDownloadText(QStringLiteral("下载新模组"), QStringLiteral("安装更多模组"));
            stable.resize(width, 640); stable.show();
            const QString first = stableDir.filePath(QStringLiteral("stable-00.jar"));
            QFile::rename(first + QStringLiteral(".disabled"), first);
            stable.setDirectory(stableDir.path()); stable.refresh(); QApplication::processEvents();
            auto *stableList = stable.findChild<QListWidget *>();
            auto *tools = stable.findChild<QWidget *>(QStringLiteral("modSelectionTools"));
            const auto listY = [&] { return stableList->viewport()->mapTo(&stable, QPoint()).y(); };
            const auto toolsY = [&] { return tools->mapTo(&stable, QPoint()).y(); };
            const int listBefore = listY(), toolsBefore = toolsY();
            QFile::rename(first, first + QStringLiteral(".disabled"));
            stable.refresh(); QApplication::processEvents();
            const bool pillsShown = stable.findChild<QPushButton *>(InstanceFilesPage::stateButtonName(
                InstanceFilesPage::StateFilter::Disabled))->isVisible();
            if (!pillsShown || listY() != listBefore || toolsY() != toolsBefore)
                moved << QStringLiteral("%1: list %2->%3 row %4->%5").arg(width).arg(listBefore).arg(listY())
                             .arg(toolsBefore).arg(toolsY());
            QWidget *stateRow = stable.findChild<QPushButton *>(InstanceFilesPage::stateButtonName(
                InstanceFilesPage::StateFilter::Disabled))->parentWidget()->parentWidget();
            (stateRow->parentWidget() == stable.findChild<QWidget *>(InstanceFilesPage::searchEditName())->parentWidget()
                 ? sawOneRow : sawTwoRows) = true;
        }
        const QByteArray name = (QStringLiteral("first disable keeps list viewport and selection row in place "
            "at widths 400..1120 ") + moved.join(QStringLiteral("; "))).toUtf8();
        check(moved.isEmpty() && sawTwoRows && sawOneRow, name.constData());
    }
    // 紧凑页头（资源包页）：查完更新「可更新」冒出来、再查一趟收回去，列表视口都不许动。
    // 同样逐档扫页宽，窄档胶囊单占一排、宽档排进搜索那一排，两种都得见到。
    {
        QStringList moved;
        bool sawOwnRow = false, sawInline = false;
        QTemporaryDir packDir;
        for (int i = 0; i < 12; ++i) {
            QFile file(packDir.filePath(QStringLiteral("pack-%1.zip").arg(i, 2, 10, QLatin1Char('0'))));
            if (!file.open(QIODevice::WriteOnly) || file.write("fixture") < 0) return 1;
        }
        for (int width = 240; width <= 1120; width += 40) {
            InstanceFilesPage pack;
            pack.setActionPanelEnabled(true, {new QPushButton(QStringLiteral("启用与顺序"), &pack)});
            pack.setMode(InstanceFilesPage::Mode::FilesAndDirs);
            pack.setCanDelete(true); pack.setCanFilterUpdates(true);
            pack.setDownloadText(QStringLiteral("下载新资源包"), QStringLiteral("安装更多资源包"));
            pack.setBatchMode(true);
            pack.resize(width, 640); pack.show();
            pack.setDirectory(packDir.path()); pack.refresh(); QApplication::processEvents();
            auto *packList = pack.findChild<QListWidget *>();
            auto *update = pack.findChild<QPushButton *>(
                InstanceFilesPage::stateButtonName(InstanceFilesPage::StateFilter::Update));
            const auto listY = [&] { return packList->viewport()->mapTo(&pack, QPoint()).y(); };
            const int before = listY();
            pack.setUpdateResult({packList->item(0)->data(InstanceFilesPage::pathRole()).toString()}, true);
            QApplication::processEvents();
            const bool shown = update->isVisible();
            const int afterShow = listY();
            pack.setUpdateResult({}, true); QApplication::processEvents();
            const int afterHide = listY();
            if (!shown || update->isVisible() || afterShow != before || afterHide != before)
                moved << QStringLiteral("%1: list %2->%3->%4").arg(width).arg(before).arg(afterShow).arg(afterHide);
            QWidget *stateRow = update->parentWidget()->parentWidget();
            (stateRow->parentWidget() == pack.findChild<QWidget *>(InstanceFilesPage::searchEditName())->parentWidget()
                 ? sawInline : sawOwnRow) = true;
        }
        const QByteArray name = (QStringLiteral("compact header keeps list viewport in place when the update pill "
            "appears and goes at widths 240..1120 ") + moved.join(QStringLiteral("; "))).toUtf8();
        std::printf("DBG own=%d inline=%d\n", sawOwnRow, sawInline);
        check(moved.isEmpty() && sawOwnRow && sawInline, name.constData());
    }
    // Opt-in real-widget comparison. Keep timing out of pass/fail thresholds:
    // the reference intentionally repeats the old row-by-row notification path.
    const int requestedRows = qEnvironmentVariableIntValue("WTFML_MOD_SELECTION_PROBE_ROWS");
    {
        QTemporaryDir marks;
        QFile file(marks.filePath(QStringLiteral("[物品管理器] jei-26.2-fabric-30.9.0.23-long-filename.jar")));
        check(file.open(QIODevice::WriteOnly), "create update marker alignment fixture");
        file.write("fixture"); file.close();
        InstanceFilesPage markedPage;
        markedPage.resize(1400, 180); markedPage.show(); markedPage.setDirectory(marks.path());
        QApplication::processEvents();
        auto *markedList = markedPage.findChild<QListWidget *>();
        const QRect name = markedPage.rowGeometry(0).name;
        const auto capture = [&] { return markedList->viewport()->grab().toImage().scaled(markedList->viewport()->size()); };
        const QImage plain = capture();
        markedPage.setUpdateResult({file.fileName()}, true);
        QApplication::processEvents();
        const QImage marked = capture();
        const QRgb background = plain.pixel(name.right() - 1, name.center().y());
        int overwritten = 0;
        for (int y = name.top(); y <= name.bottom(); ++y)
            for (int x = name.left(); x <= name.right(); ++x)
                if (plain.pixel(x, y) != background && marked.pixel(x, y) != plain.pixel(x, y)) ++overwritten;
        check(overwritten == 0 && plain != marked, "update glyph appears after filename without overwriting text pixels");
        if (!preview.isEmpty()) markedPage.grab().save(preview + QStringLiteral("/update-marker.png"));
    }
    if (requestedRows > 0) {
        const int rows = qBound(10, requestedRows, 2000);
        const QString probeRoot = dir.filePath(QStringLiteral("selection-probe"));
        if (!QDir().mkpath(probeRoot)) return 1;
        for (int i = 0; i < rows; ++i) {
            QFile file(QDir(probeRoot).filePath(QStringLiteral("mod-%1.jar").arg(i)));
            if (!file.open(QIODevice::WriteOnly) || file.write("fixture") < 0) return 1;
        }
        page.setDirectory(probeRoot); QApplication::processEvents();
        check(list->count() == rows, "selection probe displays requested fixture rows");
        int notices = 0;
        const auto connection = QObject::connect(list, &QListWidget::itemSelectionChanged,
            &page, [&] { ++notices; });
        QElapsedTimer timer; timer.start();
        for (int i = 0; i < list->count(); ++i) list->item(i)->setSelected(true);
        const qint64 referenceUs = timer.nsecsElapsed() / 1000;
        const int referenceNotices = notices;
        clear->click(); notices = 0;
        timer.restart(); invert->click();
        const qint64 bulkUs = timer.nsecsElapsed() / 1000;
        check(list->selectedItems().size() == rows && notices == 1,
              "large invert preserves the same selected set with one notification");
        std::printf("SELECTION-PROBE rows=%d reference_us=%lld reference_notices=%d bulk_us=%lld bulk_notices=%d\n",
            rows, static_cast<long long>(referenceUs), referenceNotices,
            static_cast<long long>(bulkUs), notices);
        QObject::disconnect(connection);
        clear->click();
    }
    // Opt-in 首绘 / 重列 / 滚动测量（P2「复杂预设/大列表」：先测，再决定要不要走模型委托 /
    // 虚拟化）。**只打印、不设阈值** —— 耗时跟机器走，写死数字只会变成一条噪声断言。
    // 量的三件事：① 换到这份目录（扫盘 + 逐行建控件 + 一次事件循环）；② 同一份目录再
    // refresh 一遍（重扫 + 整表重建）；③ 滚到底（视图重绘那一截）。
    const int paintRows = qEnvironmentVariableIntValue("WTFML_FILES_PAINT_PROBE_ROWS");
    if (paintRows > 0) {
        const int rows = qBound(10, paintRows, 2000);
        const QString paintRoot = dir.filePath(QStringLiteral("paint-probe"));
        if (!QDir().mkpath(paintRoot)) return 1;
        for (int i = 0; i < rows; ++i) {
            QFile file(QDir(paintRoot).filePath(QStringLiteral("paint-%1.jar").arg(i)));
            if (!file.open(QIODevice::WriteOnly) || file.write("fixture") < 0) return 1;
        }
        QElapsedTimer timer;
        timer.start();
        page.setDirectory(paintRoot); QApplication::processEvents();
        const qint64 buildUs = timer.nsecsElapsed() / 1000;
        check(list->count() == rows, "paint probe displays requested fixture rows");
        timer.restart();
        page.refresh(); QApplication::processEvents();
        const qint64 refreshUs = timer.nsecsElapsed() / 1000;
        auto *probeBar = list->verticalScrollBar();
        timer.restart();
        probeBar->setValue(probeBar->maximum()); QApplication::processEvents();
        const qint64 scrollUs = timer.nsecsElapsed() / 1000;
        timer.restart();
        page.setSearchText(QStringLiteral("paint-1"));
        QApplication::processEvents();
        const qint64 filterUs = timer.nsecsElapsed() / 1000;
        std::printf("FILES-PAINT-PROBE rows=%d build_us=%lld refresh_us=%lld scroll_us=%lld filter_us=%lld filtered=%d\n",
            rows, static_cast<long long>(buildUs), static_cast<long long>(refreshUs),
            static_cast<long long>(scrollUs), static_cast<long long>(filterUs), list->count());
        page.setSearchText(QString());
    }
    const auto emptyDirectory = dir.filePath(QStringLiteral("empty-mods"));
    QDir().mkpath(emptyDirectory);
    page.setDirectory(emptyDirectory); page.refresh(); QApplication::processEvents();
    check(page.downloadButton()->isVisible() && page.findChild<QPushButton *>(QStringLiteral("modHeaderMore"))->isVisible(),
          "empty mod directory retains install and folder maintenance actions");
    ModDependencies::UpdateVerdict oldA, oldB, newA;
    oldA.item.path = QStringLiteral("a.jar"); oldA.latestVersionId = QStringLiteral("old");
    oldB.item.path = QStringLiteral("b.jar"); newA = oldA; newA.latestVersionId = QStringLiteral("new");
    const auto merged = ModDependencies::mergeScopedUpdates({oldA, oldB}, {newA}, {QStringLiteral("a.jar")});
    check(merged.size() == 2 && merged.first().latestVersionId == QStringLiteral("new") &&
          merged.last().item.path == QStringLiteral("b.jar"), "partial check replaces selected result but preserves unrelated result");
    check(ModDependencies::mergeScopedUpdates({oldA, oldB}, {}, {QStringLiteral("a.jar")}).size() == 1,
          "unknown or removed selected file clears its old update verdict only");
    check(ModDependencies::mergeScopedUpdates({oldA, oldB}, {newA}, {}).size() == 1,
          "full-instance check replaces entire result");
    const QString sourceRoot = dir.filePath(QStringLiteral("source"));
    const QString targetRoot = dir.filePath(QStringLiteral("target"));
    QDir().mkpath(sourceRoot + QStringLiteral("/mods"));
    QDir().mkpath(targetRoot + QStringLiteral("/mods"));
    const auto sourcePath = [&](const QString &name) { return sourceRoot + QStringLiteral("/mods/") + name; };
    const auto targetPath = [&](const QString &name) { return targetRoot + QStringLiteral("/mods/") + name; };
    const auto writeFile = [](const QString &path, const QByteArray &data) {
        QFile f(path); return f.open(QIODevice::WriteOnly) && f.write(data) == data.size();
    };
    const auto readFile = [](const QString &path) {
        QFile f(path); return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
    };
    const QByteArray payload(1024 * 1024, 'm');
    if (!writeFile(sourcePath("copy.jar"), payload)) return 1;
    auto outcome = TransferApply::transferMods(sourceRoot, targetRoot, {sourcePath("copy.jar")}, false);
    if (outcome.failed) std::printf("transfer fixture: %s\n", qPrintable(outcome.problems.join(QStringLiteral("; "))));
    check(outcome.copied == 1 && outcome.failed == 0 && readFile(targetPath("copy.jar")) == payload &&
          QFileInfo::exists(sourcePath("copy.jar")), "streamed copy verifies content and preserves source");
    outcome = TransferApply::transferMods(sourceRoot, targetRoot, {sourcePath("copy.jar")}, true);
    check(outcome.skipped == 1 && QFileInfo::exists(sourcePath("copy.jar")), "existing destination is never overwritten or used to delete source");
    if (!writeFile(sourcePath("move.jar"), payload)) return 1;
    outcome = TransferApply::transferMods(sourceRoot, targetRoot, {sourcePath("move.jar")}, true);
    check(outcome.moved == 1 && !QFileInfo::exists(sourcePath("move.jar")) &&
          readFile(targetPath("move.jar")) == payload, "move removes source only after verified publication");
    if (!writeFile(sourcePath("cancel.jar"), payload)) return 1;
    bool cancelFlag = true;
    outcome = TransferApply::transferMods(sourceRoot, targetRoot, {sourcePath("cancel.jar")}, true, {}, [&] { return cancelFlag; });
    check(outcome.cancelled && QFileInfo::exists(sourcePath("cancel.jar")) &&
          !QFileInfo::exists(targetPath("cancel.jar")), "pre-cancel leaves source and target untouched");
    cancelFlag = false;
    outcome = TransferApply::transferMods(sourceRoot, targetRoot, {sourcePath("cancel.jar")}, true,
        [&](int, int, const QString &detail) { if (detail.startsWith(QStringLiteral("校验"))) cancelFlag = true; },
        [&] { return cancelFlag; });
    check(outcome.cancelled && QFileInfo::exists(sourcePath("cancel.jar")) &&
          !QFileInfo::exists(targetPath("cancel.jar")), "cancellation before verification removes staging and keeps source");
    int polls = 0;
    outcome = TransferApply::transferMods(sourceRoot, targetRoot, {sourcePath("cancel.jar")}, true, {},
        [&] { return ++polls >= 5; });
    check(outcome.cancelled && !QFileInfo::exists(targetPath("cancel.jar")) &&
          QFileInfo::exists(sourcePath("cancel.jar")), "mid-stream cancellation leaves no partial jar and preserves source");
    if (!writeFile(sourcePath("first.jar"), payload) || !writeFile(sourcePath("second.jar"), payload)) return 1;
    cancelFlag = false;
    outcome = TransferApply::transferMods(sourceRoot, targetRoot, {sourcePath("first.jar"), sourcePath("second.jar")}, true,
        [&](int, int, const QString &detail) { if (detail.startsWith(QStringLiteral("完成"))) cancelFlag = true; },
        [&] { return cancelFlag; });
    check(outcome.cancelled && outcome.moved == 1 && QFileInfo::exists(targetPath("first.jar")) &&
          !QFileInfo::exists(sourcePath("first.jar")) && QFileInfo::exists(sourcePath("second.jar")),
          "partial cancellation retains completed move and untouched pending source");
    if (!writeFile(sourcePath("published.jar"), payload)) return 1;
    cancelFlag = false;
    int lastCompleted = -1;
    outcome = TransferApply::transferMods(sourceRoot, targetRoot, {sourcePath("published.jar")}, true,
        [&](int completed, int, const QString &detail) {
            lastCompleted = completed;
            if (detail.startsWith(QStringLiteral("已复制"))) cancelFlag = true;
        },
        [&] { return cancelFlag; });
    check(outcome.cancelled && outcome.copied == 1 && outcome.moved == 0 && lastCompleted == 1 &&
          QFileInfo::exists(targetPath("published.jar")) && QFileInfo::exists(sourcePath("published.jar")),
          "cancellation between publish and source removal still counts the completed copy");
    if (!writeFile(sourcePath("changing.jar"), payload)) return 1;
    outcome = TransferApply::transferMods(sourceRoot, targetRoot, {sourcePath("changing.jar")}, true,
        [&](int, int, const QString &detail) {
            if (detail.startsWith(QStringLiteral("校验"))) writeFile(sourcePath("changing.jar"), QByteArray("changed"));
        });
    check(outcome.failed == 1 && readFile(sourcePath("changing.jar")) == QByteArray("changed") &&
          !QFileInfo::exists(targetPath("changing.jar")), "changing source cannot be published or deleted");
    if (!writeFile(sourcePath("collision.jar"), payload)) return 1;
    outcome = TransferApply::transferMods(sourceRoot, targetRoot, {sourcePath("collision.jar")}, true,
        [&](int, int, const QString &detail) {
            if (detail.startsWith(QStringLiteral("校验"))) writeFile(targetPath("collision.jar"), QByteArray("existing"));
        });
    check(outcome.failed == 1 && readFile(targetPath("collision.jar")) == QByteArray("existing") &&
          QFileInfo::exists(sourcePath("collision.jar")), "late destination collision never overwrites target or deletes source");
    if (!writeFile(sourcePath("disabled.jar.disabled"), payload) || !writeFile(targetPath("disabled.jar"), QByteArray("active"))) return 1;
    outcome = TransferApply::transferMods(sourceRoot, targetRoot, {sourcePath("disabled.jar.disabled")}, true);
    check(outcome.skipped == 1 && QFileInfo::exists(sourcePath("disabled.jar.disabled")), "enabled-disabled counterpart collision preserves source");
    outcome = TransferApply::transferMods(sourceRoot, sourceRoot, {sourcePath("copy.jar")}, true);
    check(outcome.failed == 1 && QFileInfo::exists(sourcePath("copy.jar")), "same-root transfer is rejected");
    outcome = TransferApply::transferMods(sourceRoot, targetRoot, {dir.filePath("Sodium.jar")}, true);
    check(outcome.failed == 1 && QFileInfo::exists(dir.filePath("Sodium.jar")), "paths outside source mods are rejected");
    check(QDir(targetRoot + QStringLiteral("/mods")).entryList({QStringLiteral(".wtfml-transfer-*")},
          QDir::Files | QDir::Hidden).isEmpty(), "cancelled and failed transfers leave no staging files");
    if (!writeFile(sourcePath("background.jar"), payload)) return 1;
    QFutureWatcher<TransferApply::ModTransferResult> watcher;
    QEventLoop loop;
    QTimer heartbeat; int beats = 0;
    QObject::connect(&heartbeat, &QTimer::timeout, &loop, [&] { ++beats; });
    QObject::connect(&watcher, &QFutureWatcher<TransferApply::ModTransferResult>::finished, &loop, &QEventLoop::quit);
    heartbeat.start(1);
    const QString backgroundFile = sourcePath("background.jar");
    watcher.setFuture(QtConcurrent::run([sourceRoot, targetRoot, backgroundFile] {
        return TransferApply::transferMods(sourceRoot, targetRoot, {backgroundFile}, false,
            [](int, int, const QString &) { QThread::msleep(15); });
    }));
    QTimer::singleShot(3000, &loop, &QEventLoop::quit);
    loop.exec(); heartbeat.stop();
    check(watcher.isFinished() && watcher.result().copied == 1 && beats > 0,
          "slow background transfer leaves GUI event loop responsive");
    ResourceCatalog::VersionEntry oldVersion, newVersion;
    oldVersion.id = QStringLiteral("old"); oldVersion.versionNumber = QStringLiteral("1.0");
    newVersion.id = QStringLiteral("new"); newVersion.versionNumber = QStringLiteral("2.0");
    oldVersion.dependencyMetadataKnown = newVersion.dependencyMetadataKnown = true;
    oldVersion.dependencies = {{QStringLiteral("removed"), {}, QStringLiteral("required")},
        {QStringLiteral("changed"), QStringLiteral("v1"), QStringLiteral("optional")}};
    newVersion.dependencies = {{QStringLiteral("added"), {}, QStringLiteral("required")},
        {QStringLiteral("changed"), QStringLiteral("v2"), QStringLiteral("required")},
        {QStringLiteral("conflict"), {}, QStringLiteral("incompatible")}};
    const QString diff = ModDependencies::updateDifferenceText(oldVersion, newVersion,
        {{QStringLiteral("changed"), QStringLiteral("v1")}, {QStringLiteral("conflict"), QStringLiteral("c1")}});
    check(diff.contains(QStringLiteral("1.0 → 2.0")), "preview displays current and target version");
    check(diff.contains(QStringLiteral("新增依赖：added")) && diff.contains(QStringLiteral("移除声明：removed")),
          "preview distinguishes added dependency and removed declaration");
    check(diff.contains(QStringLiteral("依赖变化：changed")) && diff.contains(QStringLiteral("固定版本 v2")),
          "preview detects dependency type and exact-version changes");
    check(diff.contains(QStringLiteral("版本不符")) && diff.contains(QStringLiteral("冲突提示")),
          "preview warns about known version mismatch and installed incompatible project");
    check(diff.contains(QStringLiteral("不代表确定未安装")) &&
              !diff.contains(QStringLiteral("此预览不是完整依赖求解")),
          "incomplete inventory never claims missing dependency and does not repeat disclaimer per item");
    const QString plannedDiff = ModDependencies::updateDifferenceText(oldVersion, newVersion,
        {{QStringLiteral("changed"), QStringLiteral("v2")}});
    check(!plannedDiff.contains(QStringLiteral("版本不符")), "planned dependency version can satisfy exact pin");
    auto unknownCurrent = oldVersion; unknownCurrent.id.clear(); unknownCurrent.dependencyMetadataKnown = false;
    const QString unknownDiff = ModDependencies::updateDifferenceText(unknownCurrent, newVersion);
    check(unknownDiff.contains(QStringLiteral("当前依赖资料未知")) &&
          !unknownDiff.contains(QStringLiteral("新增依赖")) && !unknownDiff.contains(QStringLiteral("移除声明：")),
          "unknown baseline lists requirements without fabricated changes");
    auto unknownTarget = newVersion; unknownTarget.dependencyMetadataKnown = false;
    check(ModDependencies::updateDifferenceText(oldVersion, unknownTarget).contains(QStringLiteral("不能判断变化")),
          "unknown target dependencies are not treated as empty");
    auto malformed = newVersion; malformed.dependencies = {{QString(), QString(), QString()}};
    check(!ModDependencies::updateDifferenceText(malformed, malformed).contains(QStringLiteral("依赖声明未变化")),
          "malformed dependency data does not receive unchanged assurance");
    const auto explicitEmpty = ResourceCatalog::parseVersions(R"([{"id":"empty","dependencies":[]}])");
    const auto absentDeps = ResourceCatalog::parseVersions(R"([{"id":"unknown"}])");
    check(explicitEmpty.size() == 1 && explicitEmpty.first().dependencyMetadataKnown &&
          absentDeps.size() == 1 && !absentDeps.first().dependencyMetadataKnown,
          "parser distinguishes empty dependencies from missing metadata");
    oldVersion.files = {{QStringLiteral("https://example.invalid/old"), QStringLiteral("old.jar"), 1, QStringLiteral("oldhash"), true}};
    newVersion.files = {{QStringLiteral("https://example.invalid/new"), QStringLiteral("new.jar"), 1, QStringLiteral("newhash"), true}};
    ModDependencies::InstalledItem installed; installed.sha1 = QStringLiteral("oldhash"); installed.currentVersion = oldVersion;
    const auto fullVerdict = ModDependencies::judgeUpdate(installed, {newVersion, oldVersion});
    const auto batchVerdict = ModDependencies::judgeUpdateAgainstLatest(installed, newVersion);
    check(fullVerdict.currentVersion.id == QStringLiteral("old") && batchVerdict.currentVersion.id == QStringLiteral("old"),
          "full-list and batch update checks retain current metadata");
    InstanceIconLookup::Options cacheOptions;
    cacheOptions.cacheDir = dir.path(); cacheOptions.cacheKey = QStringLiteral("preview-cache");
    cacheOptions.requireVersionMetadata = true;
    const QFileInfo cachedFile(sourcePath("copy.jar"));
    ResourceCatalog::Hit hit; hit.projectId = QStringLiteral("project");
    QJsonObject cacheEntry{{"size", double(cachedFile.size())},
        {"mtime", double(cachedFile.lastModified().toMSecsSinceEpoch())}, {"sha1", "oldhash"},
        {"hit", ResourceCatalog::hitToJson(hit)},
        {"currentVersion", QJsonObject{{"id", "old"}, {"version_number", "1.0"}, {"dependencies", QJsonArray{}}}}};
    const QString cacheFile = InstanceIconLookup::cachePath(cacheOptions);
    if (!writeFile(cacheFile, QJsonDocument(QJsonObject{{"version", InstanceIconLookup::kCacheVersion},
                                 {"files", QJsonObject{{cachedFile.absoluteFilePath(), cacheEntry}}}}).toJson())) return 1;
    const auto cacheFirst = InstanceIconLookup::lookup({cachedFile.absoluteFilePath()}, cacheOptions);
    const auto cacheSecond = InstanceIconLookup::lookup({cachedFile.absoluteFilePath()}, cacheOptions);
    check(cacheFirst.hashed == 0 && cacheSecond.found.size() == 1 &&
          cacheSecond.found.first().currentVersion.id == QStringLiteral("old") &&
          cacheSecond.found.first().currentVersion.dependencyMetadataKnown,
          "current-version cache survives load-save-load without network or loss of known-empty dependencies");
    auto cachedMetadata = cacheEntry.value(QStringLiteral("currentVersion")).toObject();
    cachedMetadata.insert(QStringLiteral("loaders"), QJsonArray{"fabric", "neoforge"});
    cachedMetadata.insert(QStringLiteral("dependencies"), QJsonArray{QJsonObject{
        {"project_id", "dep"}, {"version_id", "pin"}, {"dependency_type", "required"}}});
    cacheEntry.insert(QStringLiteral("currentVersion"), cachedMetadata);
    if (!writeFile(cacheFile, QJsonDocument(QJsonObject{{"version", InstanceIconLookup::kCacheVersion},
                                 {"files", QJsonObject{{cachedFile.absoluteFilePath(), cacheEntry}}}}).toJson())) return 1;
    InstanceIconLookup::lookup({cachedFile.absoluteFilePath()}, cacheOptions);
    const auto cachedDependencies = InstanceIconLookup::lookup({cachedFile.absoluteFilePath()}, cacheOptions);
    check(cachedDependencies.found.size() == 1 && cachedDependencies.found.first().currentVersion.dependencies.size() == 1 &&
          cachedDependencies.found.first().currentVersion.loaders == QStringList{QStringLiteral("fabric"), QStringLiteral("neoforge")} &&
          cachedDependencies.found.first().currentVersion.dependencies.first().versionId == QStringLiteral("pin"),
          "current dependency project, type and pin survive cache serialization");
    const auto cfVersions = ResourceCatalog::parseCurseForgeVersions(R"({"data":[{"id":7,"fileName":"x.jar","dependencies":[{"modId":1,"relationType":2},{"modId":2,"relationType":5},{"modId":3,"relationType":1}]}]})");
    check(cfVersions.size() == 1 && cfVersions.first().dependencyMetadataKnown && cfVersions.first().dependencies.size() == 3 &&
          cfVersions.first().dependencies.at(0).type == QStringLiteral("optional") &&
          cfVersions.first().dependencies.at(1).type == QStringLiteral("incompatible") &&
          cfVersions.first().dependencies.at(2).type == QStringLiteral("embedded"),
          "CurseForge optional, incompatible and embedded dependencies retain their semantics");
    ResourceCatalog::VersionEntry noDependencies; noDependencies.id = QStringLiteral("none"); noDependencies.dependencyMetadataKnown = true;
    check(ModDependencies::updateDifferenceText(noDependencies, noDependencies).contains(QStringLiteral("依赖声明未变化")),
          "two known-empty lists are genuinely unchanged");
    auto pinned = noDependencies; pinned.dependencies = {{QStringLiteral("dep"), QStringLiteral("pin"), QStringLiteral("required")}};
    const auto unknownPin = ModDependencies::updateDifferenceText(noDependencies, pinned, {{QStringLiteral("dep"), QString()}});
    check(unknownPin.contains(QStringLiteral("版本号未知")) && !unknownPin.contains(QStringLiteral("版本不符")),
          "unknown installed pin is not claimed as a definite mismatch");
    auto optional = noDependencies; optional.dependencies = {{QStringLiteral("extra"), {}, QStringLiteral("optional")}};
    check(!ModDependencies::updateDifferenceText(noDependencies, optional).contains(QStringLiteral("未在本次更新后的已识别清单中找到")),
          "optional dependency is not presented as mandatory missing content");
    auto versionConflict = noDependencies; versionConflict.dependencies = {{QStringLiteral("dep"), QStringLiteral("bad"), QStringLiteral("incompatible")}};
    check(!ModDependencies::updateDifferenceText(noDependencies, versionConflict, {{QStringLiteral("dep"), QStringLiteral("good")}})
          .contains(QStringLiteral("冲突提示")), "specific-version conflict does not flag a different known version");
    ModDependencies::InstalledItem inspected;
    inspected.path = QStringLiteral("/mods/owner.jar"); inspected.projectId = QStringLiteral("owner");
    inspected.title = QStringLiteral("Owner"); inspected.currentVersion = pinned;
    ModDependencies::InstalledItem dependency;
    dependency.path = QStringLiteral("/mods/dep.jar"); dependency.projectId = QStringLiteral("dep");
    dependency.title = QStringLiteral("Dependency"); dependency.currentVersion = noDependencies;
    dependency.currentVersion.id = QStringLiteral("pin");
    const auto inspection = ModDependencies::inspectInstalledDependencies({inspected}, {inspected, dependency});
    check(inspection.contains(QStringLiteral("当前版本")) && inspection.contains(QStringLiteral("声明：Dependency")) &&
          !inspection.contains(QStringLiteral("版本不符")), "read-only inspection resolves same-platform exact dependency from current inventory");
    {
        const auto source = ResourceCatalog::Source::Modrinth;
        auto exact = dependency.currentVersion;
        exact.versionNumber = QStringLiteral("1.4.2");
        ResourceCatalog::Hit library;
        library.source = source;
        library.projectId = dependency.projectId;
        library.title = QStringLiteral("Example Library");
        DependencyPreview view(nullptr, QStringLiteral("modDependencyInspectionText"));
        view.observe(source, inspected.currentVersion);
        view.prepare({{library.iconCacheId(), library}},
                     {{ResourceCatalog::versionsRequestKey(library.projectId, {}, {}, source), {exact}}}, [] {});
        const auto missing = ModDependencies::inspectInstalledDependencies({inspected}, {inspected}, view.names);
        check(missing.contains(QStringLiteral("声明：Example Library")) &&
              missing.contains(QStringLiteral("固定版本 1.4.2")) && missing.contains(QStringLiteral("需确认")),
              "前置名称和版本号可取自同一平台的会话缓存，缓存中的项目不视为已安装");
        const auto offline = ModDependencies::inspectInstalledDependencies({inspected}, {inspected});
        check(offline.contains(QStringLiteral("dep（项目名称未知）")) && offline.contains(QStringLiteral("pin（版本号未知）")),
              "离线无记录时保留可核对的项目和发行版编号");
        auto wrong = inspected;
        wrong.source = ResourceCatalog::Source::CurseForge;
        check(!ModDependencies::inspectInstalledDependencies({wrong}, {wrong}, view.names)
                   .contains(QStringLiteral("Example Library")),
              "不同平台的同号前置不共用名称");
        view.resize(730, 380);
        view.showStatus(QStringLiteral("请返回调整所选模组"));
        view.showReport(QStringLiteral("模组更新详情\n").repeated(100));
        view.show();
        QApplication::processEvents();
        const auto *status = view.findChild<QLabel *>(QStringLiteral("modDependencyStatus"));
        auto *details = view.findChild<QPlainTextEdit *>(QStringLiteral("modDependencyInspectionText"));
        if (details) details->verticalScrollBar()->setValue(details->verticalScrollBar()->maximum());
        check(status && status->isVisible() && status->text().contains(QStringLiteral("请返回")) &&
              details && details->verticalScrollBar()->value() > 0 &&
              status->geometry().bottom() < details->geometry().top(),
              "滚动到长报告末尾仍能看到操作提示，内容与提示没有重叠");
        view.showStatus({});
        check(status && status->isHidden(), "解除阻断后收起原来的提示");
    }
    auto disabledDependency = dependency; disabledDependency.path += QStringLiteral(".disabled");
    const auto disabledReport = ModDependencies::inspectInstalledDependencies({inspected}, {inspected, disabledDependency});
    check(disabledReport.contains(QStringLiteral("需确认")) && disabledReport.contains(QStringLiteral("不代表确定未安装")),
          "disabled dependency cannot satisfy active dependency but absence is not overstated");
    auto foreignDependency = dependency; foreignDependency.source = ResourceCatalog::Source::CurseForge;
    check(ModDependencies::inspectInstalledDependencies({inspected}, {inspected, foreignDependency})
          .contains(QStringLiteral("需确认")), "project identifiers from different platforms never satisfy each other");
    auto unknownItem = inspected; unknownItem.currentVersion = {};
    check(ModDependencies::inspectInstalledDependencies({unknownItem}, {unknownItem}).contains(QStringLiteral("资料未知")),
          "unknown current dependency metadata is not presented as no dependencies");
    auto duplicate = dependency; duplicate.path = QStringLiteral("/mods/dep-other.jar");
    const auto duplicateReport = ModDependencies::inspectInstalledDependencies({inspected}, {inspected, dependency, duplicate});
    check(duplicateReport.contains(QStringLiteral("重复启用")) && duplicateReport.contains(QStringLiteral("dep-other.jar")) &&
          duplicateReport.contains(QStringLiteral("版本号未知")), "duplicate active project files are reported without choosing a winning version");
    check(!ModDependencies::inspectInstalledDependencies({inspected}, {inspected, dependency, dependency})
          .contains(QStringLiteral("重复启用")), "same physical inventory entry is not counted twice");
    check(!ModDependencies::inspectInstalledDependencies({dependency}, {dependency, foreignDependency})
          .contains(QStringLiteral("重复启用")), "same project number across providers is not reported as a duplicate");
    auto inactive = inspected; inactive.path += QStringLiteral(".disabled");
    const auto inactiveReport = ModDependencies::inspectInstalledDependencies({inactive}, {inactive});
    check(inactiveReport.contains(QStringLiteral("当前未启用")) && !inactiveReport.contains(QStringLiteral("版本不符")),
          "selected inactive mod only displays declarations without active dependency warnings");
    auto conflictOwner = inspected; conflictOwner.currentVersion = versionConflict;
    auto badDependency = dependency; badDependency.currentVersion.id = QStringLiteral("bad");
    check(ModDependencies::inspectInstalledDependencies({conflictOwner}, {conflictOwner, badDependency})
          .contains(QStringLiteral("冲突提示")), "inspection reports explicit incompatibility against current known version");
    auto missingIdentity = dependency; missingIdentity.projectId.clear();
    check(ModDependencies::inspectInstalledDependencies({inspected}, {inspected, missingIdentity})
          .contains(QStringLiteral("未识别启用文件 1 项")), "inspection quantifies unknown active files instead of claiming a complete scan");
    cacheOptions.cacheOnly = true;
    cacheOptions.modrinthApiBaseOverride = QStringLiteral("http://127.0.0.1:1");
    cacheOptions.curseForgeApiBaseOverride = QStringLiteral("http://127.0.0.1:1");
    cacheOptions.cacheKey = QStringLiteral("missing-read-only-cache");
    const auto cacheMiss = InstanceIconLookup::lookup({cachedFile.absoluteFilePath()}, cacheOptions);
    check(cacheMiss.hashed == 0 && cacheMiss.found.isEmpty() && !QFileInfo::exists(InstanceIconLookup::cachePath(cacheOptions)),
          "read-only cache miss never hashes, contacts a provider, or creates cache files");
    cacheOptions.cacheKey = QStringLiteral("preview-cache");
    cacheEntry.remove(QStringLiteral("currentVersion"));
    const QByteArray oldCache = QJsonDocument(QJsonObject{{"version", InstanceIconLookup::kCacheVersion},
                                 {"files", QJsonObject{{cachedFile.absoluteFilePath(), cacheEntry}}}}).toJson();
    if (!writeFile(cacheFile, oldCache)) return 1;
    const auto oldReadOnly = InstanceIconLookup::lookup({cachedFile.absoluteFilePath()}, cacheOptions);
    check(oldReadOnly.found.size() == 1 && oldReadOnly.found.first().currentVersion.id.isEmpty() && readFile(cacheFile) == oldCache,
          "read-only inspection accepts old identity cache without metadata upgrades or writes");
    if (!writeFile(cachedFile.absoluteFilePath(), QByteArray("file changed"))) return 1;
    const auto staleReadOnly = InstanceIconLookup::lookup({cachedFile.absoluteFilePath()}, cacheOptions);
    check(staleReadOnly.found.isEmpty() && staleReadOnly.hashed == 0 && readFile(cacheFile) == oldCache,
          "read-only inspection rejects stale file metadata without rewriting cache");

    // #135: newly declared missing required dependencies after batch mod update
    {
        ModDependencies::Target depTarget;
        depTarget.instanceId = QStringLiteral("fabric-1.21.11");
        depTarget.gameVersion = QStringLiteral("1.21.11");
        depTarget.loader = QStringLiteral("fabric");
        depTarget.source = ResourceCatalog::Source::Modrinth;

        ResourceCatalog::VersionEntry prevA, nextA;
        prevA.id = QStringLiteral("a1"); prevA.dependencyMetadataKnown = true;
        prevA.dependencies = {
            {QStringLiteral("alreadyReq"), {}, QStringLiteral("required")},
            {QStringLiteral("promotedDep"), {}, QStringLiteral("optional")},
            {QStringLiteral("removedDep"), {}, QStringLiteral("required")},
        };
        nextA.id = QStringLiteral("a2"); nextA.dependencyMetadataKnown = true;
        nextA.dependencies = {
            {QStringLiteral("alreadyReq"), {}, QStringLiteral("required")},
            {QStringLiteral("promotedDep"), {}, QStringLiteral("required")},
            {QStringLiteral("newMissing"), {}, QStringLiteral("required")},
            {QStringLiteral("newAlreadyInstalled"), {}, QStringLiteral("required")},
            {QStringLiteral("newOptional"), {}, QStringLiteral("optional")},
            {QStringLiteral("newConflict"), {}, QStringLiteral("incompatible")},
            {QStringLiteral("newEmbedded"), {}, QStringLiteral("embedded")},
        };

        // Second mod also newly requires "newMissing" (must deduplicate) and has unknown previous metadata.
        ResourceCatalog::VersionEntry prevB, nextB;
        prevB.dependencyMetadataKnown = false;
        nextB.id = QStringLiteral("b2"); nextB.dependencyMetadataKnown = true;
        nextB.dependencies = {
            {QStringLiteral("newMissing"), {}, QStringLiteral("required")},
            {QStringLiteral("fromUnknownPrev"), QStringLiteral("pin-v1"), QStringLiteral("required")},
            {QStringLiteral("otherSourceInstalled"), {}, QStringLiteral("required")},
        };

        QSet<QString> installedKeys{
            depTarget.installedKey(QStringLiteral("newAlreadyInstalled")),
            ResourceCatalog::Hit{.projectId = QStringLiteral("otherSourceInstalled"),
                                 .source = ResourceCatalog::Source::CurseForge}
                .iconCacheId(),
        };
        const QList<ModDependencies::Lookup> missingNew = ModDependencies::missingNewRequiredDependencies(
            {{prevA, nextA}, {prevB, nextB}}, installedKeys, depTarget);
        QStringList ids;
        for (const auto &l : missingNew) ids.append(l.dependency.projectId);
        check(ids == QStringList({QStringLiteral("promotedDep"), QStringLiteral("newMissing"),
                                  QStringLiteral("fromUnknownPrev"), QStringLiteral("otherSourceInstalled")}),
              "missingNewRequiredDependencies finds newly required / promoted / unknown-prev missing deps, deduplicates, and ignores existing/optional/cross-source");
        check(missingNew.size() == 4 && missingNew.at(2).dependency.versionId == QStringLiteral("pin-v1"),
              "missingNewRequiredDependencies preserves pinned versionId");

        {
            using ModDependencies::PlannedMod;
            using ModDependencies::reviewChanges;
            using ResourceCatalog::Source;
            using ResourceCatalog::VersionEntry;
            const auto mr = Source::Modrinth;
            const auto cf = Source::CurseForge;
            const auto needs = [](const QString &project, const QString &pin = {}) {
                return ResourceCatalog::Dependency{project, pin, QStringLiteral("required")};
            };
            VersionEntry root, lib, runtime;
            root.id = QStringLiteral("root2");
            root.dependencies = {needs(QStringLiteral("lib"), QStringLiteral("lib2"))};
            lib.id = QStringLiteral("lib2");
            lib.gameVersions = {depTarget.gameVersion};
            lib.loaders = {depTarget.loader};
            ResourceCatalog::FileEntry file;
            file.filename = QStringLiteral("lib.jar");
            file.url = QStringLiteral("https://example.invalid/lib.jar");
            lib.files = {file};
            lib.dependencies = {needs(QStringLiteral("runtime"))};
            runtime = lib;
            runtime.id = QStringLiteral("runtime1");
            runtime.dependencies.clear();
            runtime.files.first().filename = QStringLiteral("runtime.jar");
            const PlannedMod update{mr, QStringLiteral("root"), root};
            auto oldLib = lib;
            oldLib.id = QStringLiteral("lib1");
            const PlannedMod keep{mr, QStringLiteral("lib"), oldLib, false};
            check(!reviewChanges({update, keep}, depTarget).conflicts.isEmpty(),
                  "同一项目前置锁版变化不能被已安装项目号掩盖");
            check(!reviewChanges({{mr, QStringLiteral("root"), root, false},
                                  {mr, QStringLiteral("lib"), oldLib}}, depTarget).conflicts.isEmpty(),
                  "保留项的反向锁版约束参与检查");
            {
                ModDependencies::NamesBySource labels;
                auto installedLib = oldLib;
                installedLib.versionNumber = QStringLiteral("1.2");
                auto requiredLib = lib;
                requiredLib.versionNumber = QStringLiteral("1.1");
                labels[mr].remember(QStringLiteral("root"), root, QStringLiteral("Iris"));
                labels[mr].remember(QStringLiteral("lib"), requiredLib, QStringLiteral("Sodium"));
                labels[cf].remember(QStringLiteral("lib"), requiredLib, QStringLiteral("Other"));
                const auto mismatch = reviewChanges({{mr, QStringLiteral("root"), root, false},
                    {mr, QStringLiteral("lib"), installedLib}}, depTarget, {}, labels);
                const auto reason = mismatch.conflicts.join(QStringLiteral(" "));
                check(reason.contains(QStringLiteral("Iris")) && reason.contains(QStringLiteral("Sodium")) &&
                      reason.contains(QStringLiteral("1.1")) && reason.contains(QStringLiteral("1.2")) &&
                      !reason.contains(QStringLiteral("modrinth-")) && !reason.contains(QStringLiteral("Other")) &&
                      mismatch.resolution.contains(QStringLiteral("取消勾选")),
                      "反向锁版冲突显示两个项目、两个版本的名称和暂缓更新建议");
                installedLib.versionNumber = requiredLib.versionNumber;
                const auto sameName = reviewChanges({update, {mr, QStringLiteral("lib"), installedLib}}, depTarget, {}, labels);
                check(!sameName.conflicts.isEmpty() && sameName.conflicts.first().contains(oldLib.id) &&
                      sameName.conflicts.first().contains(lib.id),
                      "同名的不同发行版仍阻止更新并列出编号");
                installedLib.id.clear();
                const auto unknown = reviewChanges({update, {mr, QStringLiteral("lib"), installedLib}}, depTarget, {}, labels);
                check(unknown.conflicts.isEmpty() && !unknown.notes.isEmpty(),
                      "未知发行版只提示核对，不按名称推断精确锁版冲突");
            }
            const auto together = reviewChanges({update, {mr, QStringLiteral("lib"), lib}}, depTarget);
            check(together.conflicts.isEmpty() && together.pending.size() == 1 &&
                      together.pending.first().lookup.dependency.projectId == QStringLiteral("runtime"),
                  "同批更新的前置按新版本结算");
            const auto request = reviewChanges({update, {cf, QStringLiteral("other"), root}}, depTarget);
            check(request.pending.size() == 2 && request.pending.first().key != request.pending.last().key &&
                      request.pending.first().lookup.requestKey != request.pending.last().lookup.requestKey,
                  "不同平台的同号必需前置不能互相抵消");
            const auto libKey = depTarget.installedKey(QStringLiteral("lib"));
            const auto runtimeKey = depTarget.installedKey(QStringLiteral("runtime"));
            const auto all = reviewChanges({update}, depTarget, {{libKey, {oldLib, lib}}, {runtimeKey, {runtime}}});
            check(all.conflicts.isEmpty() && all.pending.isEmpty() && all.downloads.size() == 2 &&
                      all.downloads.first().version.id == lib.id && all.downloads.last().version.id == runtime.id,
                  "按锁版选择并展开间接必需前置");
            auto otherRoot = root;
            otherRoot.dependencies.first().versionId = QStringLiteral("lib1");
            check(!reviewChanges({update, {mr, QStringLiteral("other"), otherRoot}}, depTarget).conflicts.isEmpty(),
                  "两份声明要求不同的固定版本时阻止执行");
            otherRoot.dependencies.first().type = QStringLiteral("incompatible");
            check(!reviewChanges({{mr, QStringLiteral("other"), otherRoot}, keep}, depTarget).conflicts.isEmpty(),
                  "已安装的精确冲突阻止执行");
            lib.environment = QStringLiteral("client_only");
            auto server = depTarget;
            server.server = true;
            check(!reviewChanges({update}, server, {{libKey, {lib}}}).conflicts.isEmpty() &&
                      ModDependencies::supportsRuntime(lib, false), "服务端不能选择纯客户端发行版");
            lib.environment = QStringLiteral("client");
            check(ModDependencies::supportsRuntime(lib, true), "单端正向标签不等于另一端不可用");
        }

        // Compatibility line summary
        ResourceCatalog::VersionEntry manyVersions;
        manyVersions.loaders = {QStringLiteral("fabric"), QStringLiteral("quilt")};
        for (int i = 0; i < 20; ++i) manyVersions.gameVersions.append(QStringLiteral("1.21.%1").arg(i));
        const QString compatOk = ModDependencies::updateCompatibilityLine(
            manyVersions, QStringLiteral("Fabric"), QStringLiteral("1.21.11"));
        check(compatOk == QStringLiteral("兼容本实例（Fabric · 1.21.11）"),
              "updateCompatibilityLine collapses matched loader and game version into one concise phrase");

        const QString compatLoaderOnlyMismatch = ModDependencies::updateCompatibilityLine(
            manyVersions, QStringLiteral("Forge"), QStringLiteral("1.21.11"));
        check(compatLoaderOnlyMismatch.contains(QStringLiteral("未注明支持 Forge")) &&
                  compatLoaderOnlyMismatch.endsWith(QStringLiteral("游戏版本：支持 1.21.11")) &&
                  !compatLoaderOnlyMismatch.contains(QStringLiteral("共 20")),
              "updateCompatibilityLine omits total version count when game version matches");

        const QString compatMismatch = ModDependencies::updateCompatibilityLine(
            manyVersions, QStringLiteral("Forge"), QStringLiteral("1.20.1"));
        check(compatMismatch.contains(QStringLiteral("未注明支持 Forge")) &&
                  compatMismatch.contains(QStringLiteral("未列出 1.20.1")) &&
                  compatMismatch.contains(QStringLiteral("等 20 项")),
              "updateCompatibilityLine highlights mismatched loader/version with truncated declarations");

        const QString compatUnknown = ModDependencies::updateCompatibilityLine(
            manyVersions, QString(), QString());
        check(compatUnknown.contains(QStringLiteral("fabric / quilt")) &&
                  compatUnknown.contains(QStringLiteral("等 20 项")),
              "updateCompatibilityLine truncates raw lists when instance metadata is unknown");
    }
    return failed ? 1 : 0;
}
