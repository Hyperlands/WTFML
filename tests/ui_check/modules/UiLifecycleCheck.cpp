#include "Support.hpp"
#include <QScrollBar>
#include <QThread>
#include <QStackedWidget>
#include <QScrollArea>
#include <QPlainTextEdit>
int UiLifecycleCheck(QApplication &app) {

        if (app.arguments().contains(QStringLiteral("--lifecycle-preview"))) {
            const int fontId = QFontDatabase::addApplicationFont(
                QDir(qEnvironmentVariable("WINDIR")).filePath(QStringLiteral("Fonts/msyh.ttc")));
            const auto families = QFontDatabase::applicationFontFamilies(fontId);
            if (!families.isEmpty()) app.setFont(QFont(families.first(), 9));
            app.setStyle(Theme::createStyle());
            Theme::setSpec(Theme::defaultSpec());
            Theme::apply(app);
        }
        QTemporaryDir scratch(QDir::current().filePath(QStringLiteral(".lifecycle-check-XXXXXX")));
        if (!scratch.isValid()) return 1;
        int failures = 0;
        const auto expect = [&failures](bool ok, const char *message) {
            printf("%s %s\n", ok ? "PASS" : "FAIL", message);
            if (!ok) ++failures;
        };
        {
            QWidget anchor;
            QWidget home(&anchor);
            OverlayHost host(&anchor, &home);
            auto *prompt = new QDialog;
            QTimer::singleShot(0, prompt, &QObject::deleteLater);
            expect(host.execPrompt(prompt, false) == QDialog::Rejected && !host.isOpen(),
                   "destroyed prompt exits embedded loop and closes overlay");
        }
        using Dlg = InstanceSettingsDialog;
        {
            QWidget anchor;
            anchor.resize(1068, 593);
            QWidget home(&anchor);
            OverlayHost host(&anchor, &home);
            anchor.show();
            auto *page = new Dlg(QStringLiteral("Timeline"), QStringLiteral("test"),
                                 Dlg::Override(), Dlg::GlobalValues(), {}, true);
            host.showPage(page, QStringLiteral("Settings"));
            page->setHeaderMeta(QStringLiteral("Fabric / Minecraft"));
            page->showPage(QStringLiteral("timeline"));
            auto *scroll = host.findChild<QScrollArea *>(OverlayHost::overlayPageScrollName());
            auto *detail = page->findChild<QPlainTextEdit *>(QStringLiteral("instanceHistoryDetail"));
            for (int lines : {6, 7, 6}) {
                const auto body = QStringLiteral("模组更新检查 / Test\n").repeated(lines - 1) + QStringLiteral("最后一行");
                page->setInstanceHistory({{QStringLiteral("1"), QStringLiteral("checked"), body,
                                          false, QDateTime::currentDateTime()}}, true);
                for (int i = 0; i < 5; ++i) app.processEvents();
                expect(detail && detail->toPlainText() == body && scroll && scroll->verticalScrollBar()->maximum() == 0 &&
                       (lines == 6 ? detail->verticalScrollBar()->maximum() == 0
                                   : detail->verticalScrollBar()->maximum() > 0),
                       "history fits six lines at default size and scrolls only from line seven");
                if (detail) printf("history lines=%d area=%d viewport=%d line=%d range=%d\n", lines,
                    detail->height(), detail->viewport()->height(), detail->fontMetrics().lineSpacing(),
                    detail->verticalScrollBar()->maximum());
            }
            for (int h : {593, 530, 690}) {
                anchor.resize(1068, h);
                page->setInstanceHistory({{QStringLiteral("1"), QStringLiteral("failed"),
                    QStringLiteral("missing file\n").repeated(100), true, QDateTime::currentDateTime()}}, h != 593);
                for (int i = 0; i < 5; ++i) app.processEvents();
                if (scroll) scroll->verticalScrollBar()->setValue(1000);
                expect(scroll && scroll->verticalScrollBar()->maximum() == 0 &&
                       page->mapTo(scroll->viewport(), QPoint()).y() >= 0 && detail &&
                       detail->verticalScrollBar()->maximum() > 0 &&
                       detail->mapTo(scroll->viewport(), detail->rect().bottomLeft()).y() < scroll->viewport()->height(),
                       "history scrolls inside details and keeps instance header in view");
            }
            page->reject();
        }
        Dlg dialog(QStringLiteral("Test"), QStringLiteral("test"), Dlg::Override(),
                   Dlg::GlobalValues(), {}, true);
        auto *lastLaunch = dialog.findChild<QLabel *>(QStringLiteral("instanceLastLaunch"));
        expect(lastLaunch && lastLaunch->text() == QStringLiteral("从未启动"),
               "overview does not invent a last launch for a new instance");
        const auto launched = QDateTime::fromString(QStringLiteral("2026-10-20T10:20:00"), Qt::ISODate);
        dialog.setLastLaunch(launched);
        expect(lastLaunch && lastLaunch->text().contains(QStringLiteral("2026-10-20 10:20")),
               "overview displays the supplied real launch timestamp");
        dialog.setLastLaunch(QDateTime());
        expect(lastLaunch && lastLaunch->text() == QStringLiteral("从未启动"),
               "overview clears a previous timestamp when the record is absent");
        QHash<QString, QString> dirs;
        const QStringList keys{QStringLiteral("screenshots"), QStringLiteral("replay"),
                               QStringLiteral("logs"), QStringLiteral("crash"), QStringLiteral("structure")};
        for (const QString &key : keys) {
            const QString root = scratch.path() + QLatin1Char('/') + key;
            dirs.insert(key == QStringLiteral("structure") ? QStringLiteral("save") : key, root);
            const QString folder = key == QStringLiteral("structure")
                ? root + QStringLiteral("/World/generated/test/structures") : root;
            expect(QDir().mkpath(folder), "create lifecycle fixture directory");
            const QString suffix = key == QStringLiteral("screenshots") ? QStringLiteral(".png")
                : key == QStringLiteral("replay") ? QStringLiteral(".mcpr")
                : key == QStringLiteral("structure") ? QStringLiteral(".nbt") : QStringLiteral(".log");
            for (const QString &name : {QStringLiteral("Alpha-2026"), QStringLiteral("Beta-2025")}) {
                const QString path = folder + QLatin1Char('/') + name + suffix;
                if (key == QStringLiteral("screenshots")) {
                    QImage image(16, 16, QImage::Format_RGB32);
                    image.fill(Qt::green);
                    expect(image.save(path), "write screenshot fixture");
                } else {
                    QFile file(path);
                    expect(file.open(QIODevice::WriteOnly) && file.write("test") == 4,
                           "write lifecycle fixture");
                }
            }
        }
        const QString schematicsDir = scratch.filePath(QStringLiteral("schematics"));
        dirs.insert(QStringLiteral("schematic"), schematicsDir);
        expect(QDir().mkpath(schematicsDir + QStringLiteral("/not-a-file.schem")),
               "create schematic batch fixtures");
        for (const QString &name : {QStringLiteral("first.litematic"), QStringLiteral("second.schem"),
                                    QStringLiteral("notes.txt")}) {
            QFile file(QDir(schematicsDir).filePath(name));
            expect(file.open(QIODevice::WriteOnly) && file.write("test") == 4,
                   "write schematic batch fixture");
        }
        dialog.setFileDirs(dirs);
        dialog.resize(1100, 720);
        dialog.show();
        dialog.showPage(Dlg::overviewCategoryKey());
        app.processEvents();
        // 「最后启动：…」那一行要**整句**摆得下：它按 sizeHint 宽摆在行里（overviewRow 的
        // AlignLeft），折行的标签会把日期折到行高看不见的第二行 —— 屏幕上只剩「最后启动：」。
        dialog.setLastLaunch(launched);
        app.processEvents();
        if (lastLaunch) {
            const int needed = lastLaunch->fontMetrics().horizontalAdvance(lastLaunch->text());
            printf("last launch geometry: width=%d needed=%d height=%d\n", lastLaunch->width(), needed,
                   lastLaunch->height());
            expect(!lastLaunch->wordWrap() && lastLaunch->width() >= needed &&
                       lastLaunch->height() >= lastLaunch->fontMetrics().height(),
                   "overview shows the whole last-launch line on one line");
        }
        dialog.setLastLaunch(QDateTime());
        const QList<QPushButton *> overviewCommands = {
            dialog.findChild<QPushButton *>(Dlg::changeIconButtonName()),
            dialog.findChild<QPushButton *>(Dlg::groupButtonName())};
        auto *firstShortcut = dialog.findChild<QPushButton *>(Dlg::shortcutButtonName(0));
        // 概览是「左标题 | 右控件」一行一行（e5a3b79）：按钮按自己的字宽，各行最右那颗收在同一条右边线上；
        // 快捷方式那排是摆在标题下面的整行，不参与对齐。
        for (auto *button : overviewCommands) {
            if (button) printf("overview geometry %s: x=%d width=%d parentWidth=%d\n", qUtf8Printable(button->objectName()),
                               button->mapTo(&dialog, QPoint()).x(), button->width(), button->parentWidget()->width());
        }
        const auto rightEdge = [&dialog](QPushButton *b) { return b ? b->mapTo(&dialog, QPoint(b->width(), 0)).x() : -1; };
        const int edge = rightEdge(overviewCommands.at(0));
        bool sameEdge = edge > 0;
        for (int i : {1}) sameEdge &= qAbs(rightEdge(overviewCommands.at(i)) - edge) <= 1;
        expect(sameEdge && firstShortcut != nullptr,
               "overview row commands end on one right edge across independent rows");

        auto *navigation = dialog.findChild<QTreeWidget *>(Dlg::navigationTreeName());
        bool backupLeaf = false;
        int collapsedGroups = 0;
        for (QTreeWidgetItemIterator it(navigation); navigation && *it; ++it) {
            backupLeaf |= (*it)->data(0, Qt::UserRole).toString() == QStringLiteral("worldbackup");
            const QString group = (*it)->data(0, Qt::UserRole + 1).toString();
            if ((group == QStringLiteral("creative") || group == QStringLiteral("maintenance")) && !(*it)->isExpanded())
                ++collapsedGroups;
        }
        expect(navigation && !backupLeaf, "world backup is not a standalone navigation item");
        expect(collapsedGroups == 2, "creative and maintenance groups start collapsed");
        // 组头那一行：点**行身**（不是最左边那颗小箭头）也要展开 / 收起 ——
        // 截图点名要改的就是这一处（原来整行只有那颗箭头管用）。
        {
            QTreeWidgetItem *contentGroup = nullptr;
            for (QTreeWidgetItemIterator it(navigation); navigation && *it; ++it) {
                if ((*it)->data(0, Qt::UserRole + 1).toString() == QStringLiteral("content")) {
                    contentGroup = *it;
                    break;
                }
            }
            bool toggledOff = false;
            bool toggledBack = false;
            if (navigation != nullptr && contentGroup != nullptr && navigation->viewport() != nullptr) {
                auto *viewport = navigation->viewport();
                const auto clickRowBody = [navigation, viewport, contentGroup] {
                    // 落点取**行身**（离左边那颗箭头半个行宽远）：这不是"点在箭头上"的
                    // 那一发，正是要验的那件事。
                    const QRect row = navigation->visualItemRect(contentGroup);
                    const QPoint pos(row.left() + row.height(), row.center().y());
                    QMouseEvent press(QEvent::MouseButtonPress, QPointF(pos),
                                      QPointF(viewport->mapToGlobal(pos)), Qt::LeftButton,
                                      Qt::LeftButton, Qt::NoModifier);
                    QApplication::sendEvent(viewport, &press);
                    QMouseEvent release(QEvent::MouseButtonRelease, QPointF(pos),
                                        QPointF(viewport->mapToGlobal(pos)), Qt::LeftButton,
                                        Qt::NoButton, Qt::NoModifier);
                    QApplication::sendEvent(viewport, &release);
                };
                const bool wasExpanded = contentGroup->isExpanded();
                clickRowBody();
                toggledOff = contentGroup->isExpanded() != wasExpanded;
                clickRowBody();  // 再点一下翻回去，别把后面的断言建立在被改过的状态上
                toggledBack = contentGroup->isExpanded() == wasExpanded;
            }
            expect(toggledOff, "clicking a group row body collapses it without aiming at the arrow");
            expect(toggledBack, "clicking the same group row body again expands it back");
        }
        QStringList maintenanceKeys;
        for (QTreeWidgetItemIterator it(navigation); navigation && *it; ++it) {
            auto *parent = (*it)->parent();
            if (parent && parent->data(0, Qt::UserRole + 1).toString() == QStringLiteral("maintenance"))
                maintenanceKeys.append((*it)->data(0, Qt::UserRole).toString());
        }
        expect(maintenanceKeys == QStringList{QStringLiteral("timeline"), QStringLiteral("diagnosis"), QStringLiteral("logs"),
                   QStringLiteral("operationsmenu"), QStringLiteral("migration"), QStringLiteral("upgrade")},
               "maintenance opens with instance history ahead of diagnosis and logs");
        {
            dialog.showPage(QStringLiteral("timeline"));
            auto *list = dialog.findChild<QListWidget *>(QStringLiteral("instanceHistoryList"));
            auto *errors = dialog.findChild<QCheckBox *>(QStringLiteral("instanceHistoryProblems"));
            auto *query = dialog.findChild<QLineEdit *>(QStringLiteral("instanceHistorySearch"));
            const auto now = QDateTime::currentDateTime();
            dialog.setInstanceHistory({{QStringLiteral("1"), QStringLiteral("older"), QStringLiteral("installed"), false, now.addSecs(-5)},
                                       {QStringLiteral("2"), QStringLiteral("failure"), QStringLiteral("fabric-api"), true, now}}, false);
            expect(list && list->count() == 2 && list->item(0)->text().contains(QStringLiteral("failure")),
                   "history is newest first");
            if (errors && query && list) {
                errors->setChecked(true);
                expect(list->count() == 1, "history can restrict to problems");
                query->setText(QStringLiteral("installed"));
                expect(list->count() == 0, "history combines search with problem filter");
                errors->setChecked(false);
                expect(list->count() == 1 && list->item(0)->text().contains(QStringLiteral("older")),
                       "history can search details without reloading");
            } else expect(false, "history has both filters");
            dialog.showPage(Dlg::overviewCategoryKey());
        }
        {
            // #323：版本不支持的功能在左侧导航隐藏，与「显示页面」勾选项一致；跳到被隐藏页回退到概览不崩溃。
            const auto treeHasKey = [navigation](const QString &key) {
                for (QTreeWidgetItemIterator it(navigation); navigation && *it; ++it) {
                    if ((*it)->data(0, Qt::UserRole).toString() == key) return true;
                }
                return false;
            };
            const auto treeHasGroup = [navigation](const QString &id) {
                for (QTreeWidgetItemIterator it(navigation); navigation && *it; ++it) {
                    if ((*it)->data(0, Qt::UserRole + 1).toString() == id) return true;
                }
                return false;
            };
            dialog.setModUsable(false);
            dialog.setDatapackUsable(false);
            dialog.setShaderUsable(false);
            dialog.setSchematicUsable(false);
            bool matched = true;
            for (const QString &key : Dlg::optionalPageKeys()) {
                auto *chk = dialog.findChild<QCheckBox *>(Dlg::pageCheckName(key));
                const bool active = chk != nullptr && chk->isEnabled() && chk->isChecked();
                if (treeHasKey(key) != active) matched = false;
            }
            expect(matched && !treeHasKey(QStringLiteral("mod")) && !treeHasKey(QStringLiteral("datapack")) &&
                       !treeHasKey(QStringLiteral("shader")) && !treeHasKey(QStringLiteral("schematic")) &&
                       treeHasKey(QStringLiteral("resourcepack")) && treeHasKey(QStringLiteral("save")) &&
                       treeHasKey(QStringLiteral("server")),
                   "#323 unsupported features are hidden in navigation tree and match Show Pages checkboxes");
            for (const QString &hiddenKey : {QStringLiteral("mod"), QStringLiteral("datapack"),
                                             QStringLiteral("shader"), QStringLiteral("schematic")}) {
                dialog.showPage(hiddenKey);
                expect(dialog.currentPageKey() == Dlg::overviewCategoryKey() &&
                           dialog.stack()->currentWidget() != nullptr && navigation->currentItem() != nullptr &&
                           navigation->currentItem()->data(0, Qt::UserRole).toString() == Dlg::overviewCategoryKey(),
                       "#323 showPage on unavailable page falls back cleanly to overview");
            }
            dialog.setPageChoices(QJsonObject{{QStringLiteral("resourcepack"), false}});
            expect(!treeHasKey(QStringLiteral("resourcepack")) && !treeHasGroup(QStringLiteral("content")),
                   "#323 manually hiding the last visible page in a group hides both leaf and empty group");
            dialog.showPage(QStringLiteral("resourcepack"));
            expect(dialog.currentPageKey() == Dlg::overviewCategoryKey() &&
                       dialog.stack()->currentWidget() != nullptr,
                   "#323 showPage on user-hidden page falls back cleanly to overview");
            dialog.setPageChoices(QJsonObject{});
            dialog.setModUsable(true);
            dialog.setDatapackUsable(true);
            dialog.setShaderUsable(true);
            dialog.setSchematicUsable(true);
            expect(treeHasGroup(QStringLiteral("content")) && treeHasKey(QStringLiteral("mod")) &&
                       treeHasKey(QStringLiteral("datapack")) && treeHasKey(QStringLiteral("shader")) &&
                       treeHasKey(QStringLiteral("schematic")),
                   "#323 restoring feature support brings navigation items back");
        }
        dialog.showPage(QStringLiteral("diagnosticsmenu"));
        expect(dialog.currentPageKey() == QStringLiteral("diagnosis"), "legacy diagnostics route opens actual report");
        expect(navigation->currentItem() && navigation->currentItem()->data(0, Qt::UserRole).toString() == QStringLiteral("diagnosis"),
               "direct diagnostics page keeps the correct navigation selection");
        dialog.showPage(QStringLiteral("export"));
        expect(dialog.currentPageKey() == QStringLiteral("operationsmenu"), "legacy export route opens instance actions");
        int repairs = 0, inspections = 0;
        QObject::connect(&dialog, &Dlg::repairFilesRequested, [&repairs] { ++repairs; });
        QObject::connect(&dialog, &Dlg::integrityCheckRequested, [&inspections] { ++inspections; });
        auto *repair = dialog.findChild<QPushButton *>(Dlg::repairFilesButtonName());
        dialog.showPage(Dlg::launchCategoryKey());
        expect(repair && !repair->isVisibleTo(&dialog), "launch settings no longer duplicate file repair");
        dialog.showPage(QStringLiteral("repair"));
        expect(repair && repair->isVisibleTo(&dialog), "maintenance repair owns the file completion action");
        auto *inspection = dialog.findChild<QPushButton *>(Dlg::integrityCheckButtonName());
        expect(dialog.currentPageKey() == QStringLiteral("diagnosis") && inspection && inspection->isVisibleTo(&dialog),
               "repair and integrity actions share one page without another entry button");
        if (repair) repair->click();
        expect(repairs == 1 && inspections == 0, "repair page repairs instead of duplicating integrity scan");
        const QList<QPair<QString, QString>> movedActions = {
            {Dlg::exportButtonName(), QStringLiteral("export")},
            {Dlg::copyButtonName(), QStringLiteral("operationsmenu")},
            {Dlg::deleteButtonName(), QStringLiteral("operationsmenu")},
            {Dlg::integrityCheckButtonName(), QStringLiteral("integrity")},
            {Dlg::createSnapshotButtonName(), QStringLiteral("snapshots")},
            {Dlg::restoreSnapshotButtonName(), QStringLiteral("snapshots")}};
        for (const auto &entry : movedActions) {
            auto *control = dialog.findChild<QPushButton *>(entry.first);
            dialog.showPage(Dlg::overviewCategoryKey());
            expect(control && !control->isVisibleTo(&dialog), "maintenance action no longer appears on overview");
            dialog.showPage(entry.second);
            expect(control && control->isVisibleTo(&dialog), "relocated action appears on dedicated page");
            expect(dialog.findChildren<QPushButton *>(entry.first).size() == 1, "relocated action is not duplicated");
        }
        dialog.showPage(Dlg::overviewCategoryKey());
        expect(!dialog.findChild<QPushButton *>(Dlg::checkUpdatesButtonName()),
               "overview has no manual update check entry");
        {
            // #144 概览页底部的「删除…」和维护页那颗发同一个信号。
            int deleteRequests = 0;
            const auto counting = QObject::connect(&dialog, &Dlg::deleteInstanceRequested,
                                                   [&deleteRequests] { ++deleteRequests; });
            auto *overviewRemove = dialog.findChild<QPushButton *>(Dlg::overviewDeleteButtonName());
            expect(overviewRemove && overviewRemove->isVisibleTo(&dialog)
                       && overviewRemove->text() == QStringLiteral("删除…")
                       && overviewRemove->property("wtfmlButtonKind").toString()
                              == Theme::buttonKindKey(Theme::ButtonKind::Danger),
                   "overview offers a danger delete action");
            if (overviewRemove) overviewRemove->click();
            expect(deleteRequests == 1, "overview delete emits deleteInstanceRequested once");
            dialog.showPage(QStringLiteral("operationsmenu"));
            auto *remove = dialog.findChild<QPushButton *>(Dlg::deleteButtonName());
            expect(remove && remove->isVisibleTo(&dialog), "maintenance page keeps its delete action");
            if (remove) remove->click();
            expect(deleteRequests == 2, "maintenance delete emits the same signal");
            QObject::disconnect(counting);
        }
        dialog.showPage(QStringLiteral("snapshots"));
        expect(dialog.currentPageKey() == QStringLiteral("operationsmenu"), "snapshot route opens consolidated backup and operations page");
        auto *snapshot = dialog.findChild<QPushButton *>(Dlg::createSnapshotButtonName());
        auto *exportCommand = dialog.findChild<QPushButton *>(Dlg::exportButtonName());
        expect(snapshot && exportCommand && snapshot->width() == exportCommand->width() && snapshot->width() < 320,
               "backup and instance commands have consistent compact widths");
        app.processEvents();
        const auto commandsDoNotOverlap = [&dialog](const QStringList &names) {
            QRect previous;
            QWidget *row = nullptr;
            for (const QString &name : names) {
                auto *button = dialog.findChild<QPushButton *>(name);
                if (button) printf("maintenance geometry %s visible=%d parent=%s x=%d y=%d w=%d h=%d\n",
                    qUtf8Printable(name), button->isVisibleTo(&dialog), qUtf8Printable(button->parentWidget()->objectName()),
                    button->mapTo(&dialog,QPoint()).x(), button->mapTo(&dialog,QPoint()).y(), button->width(), button->height());
                if (!button || !button->isVisibleTo(&dialog)) return false;
                if (row && row != button->parentWidget()) return false;
                row = button->parentWidget();
                if (!row->rect().contains(button->geometry())) return false;
                const QRect box(button->mapTo(&dialog, QPoint()), button->size());
                if (!dialog.rect().contains(box)) return false;
                if (!previous.isNull() && (box.left() < previous.right() + 8 || box.top() != previous.top())) return false;
                previous = box;
            }
            return row && row->layout() && row->width() >= previous.width();
        };
        expect(commandsDoNotOverlap({Dlg::createSnapshotButtonName(), Dlg::restoreSnapshotButtonName(),
                       QStringLiteral("inspectRecoveryButton")}),
               "all three backup commands occupy separate horizontal click targets in one managed row");
        expect(commandsDoNotOverlap({Dlg::copyButtonName(), Dlg::exportButtonName()}),
               "copy and export commands do not overlap after reparenting");
        const QStringList customCommands{QStringLiteral("instanceSaveDefaultKeys"), QStringLiteral("instanceUseDefaultKeys"),
                                         QStringLiteral("instanceSaveDefaultOptions"), QStringLiteral("instanceUseDefaultOptions")};
        expect(commandsDoNotOverlap(customCommands), "all four custom settings commands share one horizontal row");
        dialog.resize(900, 590);
        app.processEvents();
        expect(commandsDoNotOverlap(customCommands), "custom settings commands fit on one row at the minimum window width");
        dialog.resize(1100, 720);
        dialog.showPage(QStringLiteral("save"));
        dialog.showPage(QStringLiteral("resourcepack"));
        auto *packMode = dialog.findChild<QPushButton *>(QStringLiteral("resourcePackFileMode"));
        auto *packReturn = dialog.findChild<QPushButton *>(QStringLiteral("resourcePackMode"));
        expect(packMode && packReturn && packMode->isVisibleTo(&dialog) && !packReturn->isVisibleTo(&dialog),
               "resource pack file mode puts its switch inside the compact toolbar");
        if (packMode && packReturn) {
            packMode->click();
            expect(packReturn->isVisibleTo(&dialog), "resource pack order mode retains a visible way back");
            packReturn->click();
            expect(packMode->isVisibleTo(&dialog), "resource pack file toolbar returns after changing mode");
        }
        // #363：模组页的页内按钮拿到焦点不许变成对话框的默认按钮。
        //
        // `QPushButton` 在 `QDialog` 里默认 `autoDefault = true`：一聚焦就成了这个对话框的
        // 默认按钮，样式表那条 `QPushButton:default:enabled` 给它换一层底。用户看到的是
        // 点完「打开文件夹」再把资源管理器关掉、点完「更多」里的一项、点完「全选」「反选」
        // 之后那颗按钮一直亮着，得点别处才恢复常态。修法是
        // InstanceFilesPageInternals::markPageAction()。
        dialog.showPage(QStringLiteral("mod"));
        if (auto *mods = dialog.filesPage(QStringLiteral("mod"))) {
            auto *headerMore = mods->findChild<QPushButton *>(QStringLiteral("modHeaderMore"));
            const QList<QPushButton *> pageActions = {
                mods->downloadButton(), mods->openFolderButton(), headerMore,
                mods->selectionButtonAt(
                    static_cast<int>(InstanceFilesPage::SelectionAction::SelectAll)),
                mods->selectionButtonAt(
                    static_cast<int>(InstanceFilesPage::SelectionAction::InvertAll))};
            bool present = true;
            QStringList defaulted;
            for (QPushButton *button : pageActions) {
                if (button == nullptr) {
                    present = false;
                    continue;
                }
                QFocusEvent focusIn(QEvent::FocusIn, Qt::MouseFocusReason);
                QApplication::sendEvent(button, &focusIn);
                if (button->isDefault()) defaulted.append(button->text());
                QFocusEvent focusOut(QEvent::FocusOut, Qt::MouseFocusReason);
                QApplication::sendEvent(button, &focusOut);
            }
            expect(present, "#363 mod page keeps its download, folder, more, select-all and invert actions");
            expect(defaulted.isEmpty(),
                   "#363 page actions do not become the dialog default button and stay lit after a click");
            if (!defaulted.isEmpty()) printf("defaulted page actions: %s\n", qUtf8Printable(defaulted.join(QStringLiteral(" | "))));
        } else {
            expect(false, "#363 mod page is available for the default-button regression");
        }
        dialog.showPage(QStringLiteral("server"));
        auto *serverColumns = dialog.findChild<QTreeWidget *>(Dlg::serverTreeName());
        expect(serverColumns && serverColumns->columnWidth(1) == 240 && serverColumns->columnWidth(2) == 144,
               "server address and status have bounded default widths instead of following long error text");
        dialog.setUpgradeContext(QStringLiteral("当前实例：测试实例 · Minecraft 1.20.1 · Fabric"));
        dialog.setTransferTargets(QStringLiteral("upgrade"), {{QStringLiteral("1.21 尚未准备"), QStringLiteral("@download:1.21")},
                                                              {QStringLiteral("1.21 Fabric 核心已准备"), QStringLiteral("ready-core")}});
        dialog.showPage(QStringLiteral("upgrade"));
        auto *upgradeTarget = dialog.findChild<QComboBox *>(Dlg::transferTargetComboName(QStringLiteral("upgrade")));
        auto *upgradeApply = dialog.findChild<QPushButton *>(Dlg::transferApplyButtonName(QStringLiteral("upgrade")));
        auto *inPlace = dialog.findChild<QPushButton *>(QStringLiteral("instanceUpgradeInPlaceButton"));
        auto *prepare = dialog.findChild<QPushButton *>(QStringLiteral("instanceUpgradePrepareTarget"));
        expect(upgradeTarget && dialog.transferTarget(QStringLiteral("upgrade")).isEmpty() && !upgradeApply->isEnabled() && !inPlace->isEnabled(),
               "upgrade never silently chooses a different instance as a target");
        QString preparedVersion;
        QObject::connect(&dialog, &Dlg::prepareUpgradeTargetRequested, &dialog, [&](const QString &version) { preparedVersion = version; });
        upgradeTarget->setCurrentIndex(1);
        expect(prepare->isVisibleTo(&dialog) && !inPlace->isEnabled(), "unprepared core cannot trigger an in-place update");
        prepare->click();
        expect(preparedVersion == QStringLiteral("1.21"), "preparing an update carries the exact selected game version");
        upgradeTarget->setCurrentIndex(2);
        dialog.setTransferItems(QStringLiteral("upgrade"), {{QStringLiteral("存档"), QStringLiteral("saves")}}, {QStringLiteral("saves")});
        expect(upgradeApply->isEnabled() && inPlace->isEnabled() && !prepare->isVisibleTo(&dialog), "prepared target enables the existing protected update actions");
        upgradeTarget->setEditText(QStringLiteral("1.99 输入但未选中"));
        expect(!inPlace->isEnabled() && !upgradeApply->isEnabled(), "typing a search cannot execute the previously selected target");
        dialog.setUpgradeModChecks({{QStringLiteral("示例模组"), QStringLiteral("平台未找到目标发行版\n本地 Minecraft 声明符合"), QStringLiteral(">=1.20 <1.22")}}, QStringLiteral("声明不是运行保证"));
        auto *modChecks = dialog.findChild<QTreeWidget *>(QStringLiteral("instanceUpgradeModChecks"));
        expect(modChecks && modChecks->topLevelItemCount() == 1 && modChecks->topLevelItem(0)->text(1).contains(QStringLiteral("声明符合")),
               "platform release absence and local declaration support can be displayed together");
        if (app.arguments().contains(QStringLiteral("--lifecycle-preview"))) {
            upgradeTarget->setCurrentIndex(2);
            dialog.setTransferPlan(QStringLiteral("upgrade"), QStringLiteral("示例评估（测试数据）\nMinecraft 1.20.1 → 1.21\n游戏版本发生变化；请检查存档、模组与配置。\n原地更新需要完整快照；创建副本不会修改原实例。"));
            dialog.resize(1100, 650); app.processEvents();
            dialog.grab().save(QStringLiteral("build/upgrade-layout-preview.png"));
        }
        dialog.showPage(QStringLiteral("save"));
        auto *backups = dialog.findChild<QPushButton *>(QStringLiteral("instanceSaveBackups"));
        expect(backups != nullptr, "saves page provides world backup entry");
        auto *saves = dialog.findChild<InstanceFilesPage *>(Dlg::filesPageName(QStringLiteral("save")));
        if (saves) {
            saves->setJoinText(QStringLiteral("加入选中的世界"), QStringLiteral("启动并进入选中存档"));
            auto *join = saves->findChild<QPushButton *>(InstanceFilesPage::joinButtonName());
            auto *state = saves->findChild<QComboBox *>(InstanceFilesPage::stateComboName());
            auto *batchEdit = saves->findChild<QPushButton *>(InstanceFilesPage::batchButtonName());
            auto *idle = saves->findChild<QWidget *>(QStringLiteral("modIdleActions"));
            expect(state && !state->isVisibleTo(&dialog), "worlds never expose enabled/disabled filters");
            saves->setStateFilter(InstanceFilesPage::StateFilter::Disabled);
            expect(saves->stateFilter() == InstanceFilesPage::StateFilter::All,
                   "worlds cannot retain a hidden disabled-state filter");
            // 统一骨架：「世界备份」在常用行最前，「加入世界」在批量行（只对单选有意义）。
            expect(backups && idle && idle->isAncestorOf(backups) && join && saves->selectionBar()
                       && saves->selectionBar()->isAncestorOf(join) && join->text() == QStringLiteral("加入世界"),
                   "world backup leads the common row and join world sits in the batch row");
            expect(batchEdit && !batchEdit->isVisibleTo(&dialog), "unimplemented batch world edit does not occupy toolbar");
            expect(!dialog.findChild<QLabel *>(Dlg::filesHintName(QStringLiteral("save"))),
                   "obsolete world-management footer no longer reduces list height");
        }
        if (backups) backups->click();
        expect(dialog.currentPageKey() == QStringLiteral("worldbackup") && navigation &&
                   navigation->currentItem() && navigation->currentItem()->data(0, Qt::UserRole).toString() == QStringLiteral("save"),
               "nested backups keep saves navigation selected");
        auto *worlds = dialog.findChild<QListWidget *>(QStringLiteral("instanceWorldBackupList"));
        expect(worlds && worlds->count() == 1 && worlds->item(0)->data(Qt::UserRole).toString() ==
                   dirs.value(QStringLiteral("save")) + QStringLiteral("/World"),
               "nested backup page still loads worlds from saves directory");
        auto *back = dialog.findChild<QPushButton *>(QStringLiteral("instanceWorldBackupBack"));
        if (back) back->click();
        expect(back && dialog.currentPageKey() == QStringLiteral("save"), "backup page returns to saves");
        dialog.showPage(QStringLiteral("screenshots"));
        expect(navigation && navigation->currentItem() && navigation->currentItem()->parent()->isExpanded(),
               "entering creative page reveals its navigation group");
        // 截图 / 回放 / 日志 / 结构：和模组页同一个 InstanceFilesPage（搜索行、常用行 / 批量行、56 px 行）。
        // 崩溃报告并进日志页，showPage("crash") 落在日志页并亮「崩溃报告」那颗筛选片。
        const auto filesOf = [&dialog](const QString &key) {
            return dialog.filesPage(key == QStringLiteral("crash") ? QStringLiteral("logs") : key);
        };
        for (const QString &key : keys) {
            dialog.showPage(key);
            app.processEvents();
            InstanceFilesPage *page = filesOf(key);
            auto *search = page ? page->findChild<QLineEdit *>(InstanceFilesPage::searchEditName()) : nullptr;
            QListWidget *list = page ? page->list() : nullptr;
            expect(page && search && list, "lifecycle page is an InstanceFilesPage with its own search");
            if (!page || !search || !list) continue;
            if (key == QStringLiteral("crash") || key == QStringLiteral("logs"))
                expect(page->sourceFilter() == (key == QStringLiteral("crash") ? 1 : 0)
                           && dialog.currentPageKey() == QStringLiteral("logs"),
                       "crash reports open the log page on the crash-report chip");
            expect(list->count() == 2, "lifecycle files loaded");
            if (key == QStringLiteral("crash") || key == QStringLiteral("logs")) {
                auto *summary = page->findChild<QLabel *>(QStringLiteral("instanceFilesSummary"));
                expect(summary && summary->text() == (key == QStringLiteral("crash") ? QStringLiteral("共 2 个崩溃报告")
                                                                                    : QStringLiteral("共 2 个日志文件")),
                       "the log page count names what the chosen chip lists");
            }
            expect(list->count() > 0 && list->item(0)->sizeHint().height() == MainWindowUI::instanceFileRowHeight()
                       && !page->rowGeometry(0).icon.isNull(),
                   "lifecycle rows use the 56 px row with the icon slot kept");
            search->setText(QStringLiteral("ALPHA 2026"));
            app.processEvents();
            expect(list->count() == 1, "file search is case insensitive and matches all terms");
            dialog.showPage(QStringLiteral("overview"));
            dialog.showPage(key);
            app.processEvents();
            expect(search->text() == QStringLiteral("ALPHA 2026") && list->count() == 1,
                   "refresh preserves search and reapplies filter");
            search->clear();
            app.processEvents();
            expect(list->count() == 2, "clearing search restores files");
        }
        {
            dialog.showPage(QStringLiteral("logs"));
            InstanceFilesPage *logs = filesOf(QStringLiteral("logs"));
            auto *gameChip = logs ? logs->sourceButtonAt(0) : nullptr;
            auto *crashChip = logs ? logs->sourceButtonAt(1) : nullptr;
            expect(gameChip && crashChip && gameChip->text().contains(QStringLiteral("(2)"))
                       && crashChip->text().contains(QStringLiteral("(2)")) && gameChip->isChecked(),
                   "log page shows two counted chips: game logs and crash reports");
            auto *structure = filesOf(QStringLiteral("structure"));
            expect(structure && structure->list()->count() > 0
                       && structure->list()->item(0)->data(InstanceFilesPage::pathRole()).toString()
                              .contains(QStringLiteral("/World/generated/")),
                   "structure page lists generated structures");
        }
        {
            using Action = Dlg::LifecycleBatchAction;
            expect(Dlg::pageText(QStringLiteral("replay")) == QStringLiteral("回放"),
                   "replay page uses its Chinese name");
            QString requestedPage;
            QStringList requestedPaths;
            Action requestedAction = Action::Remove;
            int requests = 0;
            qsizetype selectedAtRequest = -1;
            bool reclickBlocked = false;
            InstanceFilesPage *page = nullptr;
            // 请求在飞时（确认框的嵌套事件循环里）再点一次「删除」发不出第二发；选择留着
            // （issue #26：用户在确认框上点「取消」时选择不能跟着没了）。
            const auto connection = QObject::connect(&dialog, &Dlg::lifecycleBatchRequested, &dialog,
                [&](const QString &key, const QStringList &paths, Action action) {
                    requestedPage = key;
                    requestedPaths = paths;
                    requestedAction = action;
                    selectedAtRequest = page ? page->list()->selectedItems().size() : -1;
                    const int prior = requests;
                    ++requests;
                    if (auto *again = page ? page->selectionButtonAt(static_cast<int>(
                                                 InstanceFilesPage::SelectionAction::Delete)) : nullptr)
                        again->click();
                    reclickBlocked = requests == prior + 1;
                });
            for (const QString &key : {QStringLiteral("screenshots"), QStringLiteral("schematic"),
                                       QStringLiteral("replay"), QStringLiteral("structure"),
                                       QStringLiteral("logs"), QStringLiteral("crash")}) {
                dialog.showPage(key);
                app.processEvents();
                page = filesOf(key);
                const QString batchKey = key == QStringLiteral("crash") ? QStringLiteral("logs") : key;
                QListWidget *list = page ? page->list() : nullptr;
                auto *all = page ? page->selectionButtonAt(static_cast<int>(InstanceFilesPage::SelectionAction::SelectAll)) : nullptr;
                auto *clear = page ? page->selectionButtonAt(static_cast<int>(InstanceFilesPage::SelectionAction::ClearAll)) : nullptr;
                auto *remove = page ? page->selectionButtonAt(static_cast<int>(InstanceFilesPage::SelectionAction::Delete)) : nullptr;
                auto *copy = page ? page->copyToButton() : nullptr;
                auto *move = page ? page->moveToButton() : nullptr;
                expect(list && all && clear && copy && move && remove, "all batch actions exist on the supported page");
                if (!list || !all || !clear || !copy || !move || !remove) continue;
                expect(!page->selectionBar()->isVisible(), "batch row is hidden until something is selected");
                all->click();
                app.processEvents();
                expect(page->selectionBar()->isVisible() && copy->isVisible() && move->isVisible() && remove->isVisible(),
                       "selecting swaps the common row for the batch row with copy, move and delete");
                const int before = requests;
                copy->click();
                // 原理图那一页的文件夹和不认识的后缀不进批量。
                expect(requests == before + 1 && reclickBlocked && requestedPage == batchKey
                           && requestedAction == Action::Copy && requestedPaths.size() == 2
                           && selectedAtRequest == list->count(),
                       "copy sends only eligible paths and a second click in flight is ignored");
                expect(list->selectedItems().size() == list->count(),
                       "a request that never refreshes keeps the selection (the cancel path)");
                move->click();
                expect(requests == before + 2 && requestedAction == Action::Move && requestedPaths.size() == 2,
                       "move sends the batch");
                remove->click();
                expect(requests == before + 3 && requestedAction == Action::Remove && requestedPaths.size() == 2,
                       "delete sends the batch");
                clear->click();
                app.processEvents();
                expect(list->selectedItems().isEmpty() && !page->selectionBar()->isVisible(),
                       "clear selection returns to the common row");
            }
            // 存档页：批量对象是世界文件夹，只有复制和删除（没有移动）。
            {
                const QString worldsDir = scratch.filePath(QStringLiteral("worlds"));
                for (const QString &name : {QStringLiteral("WorldA"), QStringLiteral("WorldB")})
                    expect(QDir().mkpath(worldsDir + QLatin1Char('/') + name), "create world batch fixtures");
                auto worldDirs = dirs;
                worldDirs.insert(QStringLiteral("save"), worldsDir);
                dialog.setFileDirs(worldDirs);
                dialog.showPage(QStringLiteral("save"));
                app.processEvents();
                page = dialog.filesPage(QStringLiteral("save"));
                QListWidget *list = page ? page->list() : nullptr;
                if (list) {
                    page->setJoinText(InstanceFilesPage::joinText(), InstanceFilesPage::joinTip());
                    list->selectAll();
                    app.processEvents();
                    auto *join = page->joinButton();
                    expect(page->copyToButton()->isVisible() && !page->moveToButton()->isVisible()
                               && join && join->isVisible() && !join->isEnabled(),
                           "saves page batch row has copy and delete, no move; join is single-only");
                    const int before = requests;
                    page->copyToButton()->click();
                    expect(requests == before + 1 && requestedPage == QStringLiteral("save")
                               && requestedAction == Action::Copy && requestedPaths.size() == 2
                               && requestedPaths.first().startsWith(worldsDir),
                           "saves page copy sends the selected world folders");
                    list->clearSelection();
                    list->item(0)->setSelected(true);
                    app.processEvents();
                    expect(join && join->isEnabled(), "join world is enabled with exactly one world selected");
                    list->clearSelection();
                }
                dialog.setFileDirs(dirs);
                dialog.showPage(QStringLiteral("screenshots"));
                app.processEvents();
            }
            QObject::disconnect(connection);
            expect(Dlg::isLifecycleBatchFile(QStringLiteral("structure"), QStringLiteral("/x/a.NBT"))
                       && !Dlg::isLifecycleBatchFile(QStringLiteral("structure"), QStringLiteral("/x/a.txt")),
                   "structure page batches nbt files only");
            // 日志、崩溃报告不按后缀判断：任何文件都能批量；其余页仍按后缀。
            expect(Dlg::isLifecycleBatchFile(QStringLiteral("logs"), QStringLiteral("/x/logs/2026-11-18-1.log.gz"))
                       && Dlg::isLifecycleBatchFile(QStringLiteral("logs"), QStringLiteral("/x/logs/noext"))
                       && Dlg::isLifecycleBatchFile(QStringLiteral("crash"), QStringLiteral("/x/crash-reports/crash-1.txt"))
                       && !Dlg::isLifecycleBatchFile(QStringLiteral("logs"), QString()),
                   "log and crash pages accept any file for batch actions");
            expect(!Dlg::isLifecycleBatchFile(QStringLiteral("screenshots"), QStringLiteral("/x/a.txt"))
                       && Dlg::isLifecycleBatchFile(QStringLiteral("screenshots"), QStringLiteral("/x/a.PNG"))
                       && !Dlg::isLifecycleBatchFile(QStringLiteral("replay"), QStringLiteral("/x/a.nbt")),
                   "other pages still judge batch files by suffix");
            // 行尾「详情」发信息请求（页底信息栏收掉了）；双击日志走内置查看器，别的页交给外部程序。
            {
                dialog.showPage(QStringLiteral("logs"));
                InstanceFilesPage *logs = filesOf(QStringLiteral("logs"));
                QString infoKey, infoPath, openedLog, openedExternal;
                const auto c1 = QObject::connect(&dialog, &Dlg::lifecycleFileInfoRequested, &dialog,
                    [&](const QString &key, const QString &path) { infoKey = key; infoPath = path; });
                const auto c2 = QObject::connect(&dialog, &Dlg::openLogFileRequested, &dialog,
                    [&](const QString &path) { openedLog = path; });
                const auto c3 = QObject::connect(&dialog, &Dlg::openInstanceFileRequested, &dialog,
                    [&](const QString &path) { openedExternal = path; });
                if (logs && logs->list()->count() > 0) {
                    const QString first = logs->list()->item(0)->data(InstanceFilesPage::pathRole()).toString();
                    expect(logs->rowActionEnabled(0, InstanceFilesPage::RowAction::Detail),
                           "each log row has a details action");
                    logs->clickRowAction(0, InstanceFilesPage::RowAction::Detail);
                    expect(infoKey == QStringLiteral("logs") && infoPath == first,
                           "row details request carries the clicked path");
                    emit logs->list()->itemActivated(logs->list()->item(0));
                    expect(openedLog == first && openedExternal.isEmpty(),
                           "activating a log opens the built-in viewer, not the external program");
                }
                dialog.showPage(QStringLiteral("screenshots"));
                InstanceFilesPage *shots = filesOf(QStringLiteral("screenshots"));
                openedLog.clear();
                if (shots && shots->list()->count() > 0) emit shots->list()->itemActivated(shots->list()->item(0));
                expect(openedLog.isEmpty() && !openedExternal.isEmpty(),
                       "other pages still open files with the external program");
                for (const QString &key : {QStringLiteral("replay"), QStringLiteral("structure"), QStringLiteral("schematic")}) {
                    InstanceFilesPage *page = filesOf(key);
                    int fileRow = -1;  // 原理图那一页文件夹排在前面，文件夹没有「详情」
                    for (int row = 0; page && row < page->list()->count() && fileRow < 0; ++row)
                        if (!page->list()->item(row)->data(InstanceFilesPage::isDirRole()).toBool()) fileRow = row;
                    expect(page && fileRow >= 0 && page->rowActionEnabled(fileRow, InstanceFilesPage::RowAction::Detail)
                               && (fileRow == 0 || !page->rowActionEnabled(0, InstanceFilesPage::RowAction::Detail)),
                           "replay, structure and schematic file rows open their details from the row");
                }
                QObject::disconnect(c1);
                QObject::disconnect(c2);
                QObject::disconnect(c3);
            }
        }
        {
            // 截图缩略图位：缩略图回来之前是 16:9 的占位块（不先画文件图标），回了空图（坏图）才退回文件图标。
            QTemporaryDir thumbs;
            QFile file(thumbs.filePath(QStringLiteral("shot.png")));
            expect(file.open(QIODevice::WriteOnly) && file.write("not a png") == 9, "write thumbnail fixture");
            file.close();
            InstanceFilesPage page;
            page.setIconSlot(QSize(57, 32));
            page.setDirectory(thumbs.path());
            QListWidget *list = page.list();
            const auto shownIcon = [list] {
                return list->count() == 1 ? list->item(0)->data(Qt::DecorationRole).value<QPixmap>().deviceIndependentSize().toSize()
                                          : QSize();
            };
            expect(shownIcon() == QSize(57, 32), "a screenshot row shows the 16:9 placeholder until its thumbnail arrives");
            page.setIconForPath(file.fileName(), QPixmap());
            expect(shownIcon().isValid() && shownIcon() != QSize(57, 32),
                   "an unreadable screenshot falls back to the generic file icon");
        }
        {
            // 服务器列表：「全部 / 收藏」筛选片，常用行 ↔ 批量行；加入、编辑只在恰好选中一台时可用。
            dialog.setServerList({qMakePair(QStringLiteral("甲"), QStringLiteral("a.example.com")),
                                  qMakePair(QStringLiteral("乙"), QStringLiteral("b.example.com")),
                                  qMakePair(QStringLiteral("丙"), QStringLiteral("c.example.com"))},
                                 QString());
            dialog.setServerJoinText(Dlg::serverJoinText(), Dlg::serverJoinTip());
            dialog.setServerFavorites({QStringLiteral("b.example.com")});
            dialog.showPage(Dlg::serverPageKey());
            app.processEvents();
            QTreeWidget *tree = dialog.serverTree();
            auto *stack = dialog.findChild<QStackedWidget *>(QStringLiteral("serverActionStack"));
            auto *all = dialog.findChild<QPushButton *>(QStringLiteral("serverFilterAll"));
            auto *favorites = dialog.findChild<QPushButton *>(QStringLiteral("serverFilterFavorites"));
            auto *summary = dialog.findChild<QLabel *>(QStringLiteral("serverSummary"));
            expect(tree && stack && all && favorites && summary && stack->currentIndex() == 0
                       && all->text() == QStringLiteral("全部(3)") && favorites->text() == QStringLiteral("收藏(1)")
                       && summary->text() == QStringLiteral("共 3 个服务器"),
                   "server page shows counted all/favorites chips and the common row");
            if (tree && stack && favorites && all) {
                tree->topLevelItem(0)->setSelected(true);
                tree->topLevelItem(2)->setSelected(true);
                app.processEvents();
                expect(stack->currentIndex() == 1 && !dialog.serverEditButton()->isEnabled()
                           && !dialog.serverJoinButton()->isEnabled() && dialog.serverDeleteButton()->isEnabled(),
                       "two selected servers swap in the batch row; join and edit wait for a single server");
                expect(!dialog.serverJoinButton()->isHidden() && !dialog.serverEditButton()->isHidden(),
                       "join and edit stay in the batch row (greyed) while several servers are selected");
                // 批量行和文件页批量行同一套：图标按钮 + 「更多」，右边 ✕ 清除选择；删除是危险档。
                bool iconButtons = true;
                for (const char *name : {"serverFavorite", "serverBatchMore", "serverClearSelection"}) {
                    auto *button = dialog.findChild<QPushButton *>(QString::fromLatin1(name));
                    iconButtons = iconButtons && button && !button->icon().isNull() && button->property("wtfmlModAction").toBool();
                }
                for (QPushButton *button : {dialog.serverJoinButton(), dialog.serverEditButton(), dialog.serverDeleteButton()})
                    iconButtons = iconButtons && !button->icon().isNull() && button->property("wtfmlModAction").toBool();
                expect(iconButtons && dialog.serverDeleteButton()->property("wtfmlButtonKind").toString()
                                          == Theme::buttonKindKey(Theme::ButtonKind::Danger),
                       "the server batch row uses the file page batch buttons (icon, label, danger delete)");
                // 选中行：整行一块圆角底，名称列和地址 / 状态列是同一块（不在列与列之间断开）。
                const auto block = [tree](int column) {
                    return DesignDefaults::selectionBlock(tree, tree->model()->index(0, column)).rect;
                };
                expect(block(0) == block(1) && block(1) == block(2) && block(0).left() == 0 && block(0).width() > 0,
                       "a selected server row is one rounded block across all columns");
                // 图标位一直留着：没有 favicon 的服务器也摆默认图标，名字从同一条竖线起。
                bool icons = true;
                for (int row = 0; row < tree->topLevelItemCount(); ++row) icons = icons && !tree->topLevelItem(row)->icon(0).isNull();
                expect(icons, "every server row keeps an icon (default icon without a favicon)");
                tree->clearSelection();
                tree->topLevelItem(1)->setSelected(true);
                app.processEvents();
                auto *favorite = dialog.findChild<QPushButton *>(QStringLiteral("serverFavorite"));
                expect(dialog.serverEditButton()->isEnabled() && dialog.serverJoinButton()->isEnabled()
                           && favorite && favorite->property("actionLabel").toString() == QStringLiteral("取消收藏"),
                       "one selected server enables join and edit; a favorited one offers unfavorite");
                favorites->click();
                app.processEvents();
                expect(tree->topLevelItem(0)->isHidden() && !tree->topLevelItem(1)->isHidden(),
                       "the favorites chip shows only favorited servers");
                all->click();
                tree->clearSelection();
                app.processEvents();
                expect(stack->currentIndex() == 0, "clearing the selection returns to the common row");
            }
            if (summary != nullptr) {
                // 一台都没有时「共 0 个服务器」和居中的「暂无服务器」说的是一回事：只留后者。
                const auto servers = QList<QPair<QString, QString>>{
                    qMakePair(QStringLiteral("甲"), QStringLiteral("a.example.com"))};
                QWidget *filterRow = dialog.findChild<QWidget *>(QStringLiteral("serverFilterRow"));
                dialog.setServerList({}, QString());
                expect(summary->isHidden(), "an empty server list hides the server count");
                // 筛选片那一排也收起（同文件列表页目录为空），常用行成第一行。
                expect(filterRow && filterRow->isHidden(), "an empty server list hides the filter chips row");
                dialog.setServerList(servers, QString());
                expect(!summary->isHidden(), "the server count comes back once a server is listed");
                expect(filterRow && !filterRow->isHidden(), "the filter chips come back once a server is listed");
                // 列表不空、「收藏」里筛完一条不剩：筛选片照旧露着，要靠它切回「全部」。
                if (favorites && all) {
                    favorites->click();
                    app.processEvents();
                    expect(dialog.serverTree()->topLevelItem(0)->isHidden() && filterRow && !filterRow->isHidden(),
                           "favorites filtered down to nothing keeps the filter chips");
                    all->click();
                    app.processEvents();
                }
            }
        }
        {
            // 重列之后选择按路径还回去（issue #26）：删掉的那一份不会"补"成别的行。
            const QString shotDir = dirs.value(QStringLiteral("screenshots"));
            QStringList extras;
            for (int index = 0; index < 4; ++index) {
                const QString path = shotDir + QStringLiteral("/Extra-%1.png").arg(index, 2, 10, QLatin1Char('0'));
                QImage image(16, 16, QImage::Format_RGB32);
                image.fill(Qt::blue);
                expect(image.save(path), "write extra screenshot fixture");
                extras.append(path);
            }
            dialog.showPage(QStringLiteral("screenshots"));
            dialog.refreshLifecycleBatchFiles(QStringLiteral("screenshots"));
            app.processEvents();
            InstanceFilesPage *page = filesOf(QStringLiteral("screenshots"));
            QListWidget *list = page ? page->list() : nullptr;
            expect(list && list->count() == 6, "extra screenshots are listed");
            if (list) {
                const auto rowOf = [list](const QString &name) {
                    for (int row = 0; row < list->count(); ++row)
                        if (QFileInfo(list->item(row)->data(InstanceFilesPage::pathRole()).toString()).fileName() == name)
                            return row;
                    return -1;
                };
                list->clearSelection();
                for (const QString &name : {QStringLiteral("Extra-01.png"), QStringLiteral("Extra-02.png")})
                    if (auto *item = list->item(rowOf(name))) item->setSelected(true);
                expect(QFile::remove(extras.value(2)), "remove one selected screenshot");
                dialog.refreshLifecycleBatchFiles(QStringLiteral("screenshots"));
                app.processEvents();
                const auto selected = list->selectedItems();
                expect(selected.size() == 1
                           && QFileInfo(selected.first()->data(InstanceFilesPage::pathRole()).toString()).fileName()
                                  == QStringLiteral("Extra-01.png"),
                       "refresh keeps the surviving selection and does not pick another row");
                for (const QString &path : extras) QFile::remove(path);
                list->clearSelection();
                dialog.refreshLifecycleBatchFiles(QStringLiteral("screenshots"));
                app.processEvents();
                expect(list->count() == 2, "the screenshot fixture is back to its original two files");
            }
        }
        {
            const QString folder = scratch.path() + QStringLiteral("/mixed-mods");
            expect(QDir().mkpath(folder + QStringLiteral("/libraries")), "create mixed selection fixture");
            for (const QString &name : {QStringLiteral("active.jar"), QStringLiteral("inactive.jar.disabled")}) {
                QFile file(folder + QLatin1Char('/') + name);
                expect(file.open(QIODevice::WriteOnly), "create toggle fixture file");
            }
            InstanceFilesPage files;
            files.setCanToggle(true);
            files.setBatchMode(true);
            files.setDirectory(folder);
            files.list()->selectAll();
            QStringList affected;
            bool disabling = false;
            int requests = 0;
            QObject::connect(&files, &InstanceFilesPage::batchToggleRequested, &files,
                [&](const QStringList &paths, bool disable) { affected = paths; disabling = disable; ++requests; });
            auto *disable = files.selectionButtonAt(static_cast<int>(InstanceFilesPage::SelectionAction::Disable));
            auto *enable = files.selectionButtonAt(static_cast<int>(InstanceFilesPage::SelectionAction::Enable));
            disable->click();
            expect(disabling && affected == QStringList{folder + QStringLiteral("/active.jar")},
                   "mixed selection disables only active files, not folders or already-disabled files");
            expect(disable->toolTip().contains(QStringLiteral("禁用 1"))
                       && disable->toolTip().contains(QStringLiteral("2 项不变")),
                   "toggle tooltip explains affected and unchanged counts");
            enable->click();
            expect(!disabling && affected == QStringList{folder + QStringLiteral("/inactive.jar.disabled")},
                   "mixed selection enables only disabled files");
            files.list()->clearSelection();
            disable->click();
            enable->click();
            expect(requests == 2 && !disable->isEnabled() && !enable->isEnabled(),
                   "empty selection cannot emit a toggle request");
        }
        {
            ConfigFileEditorPage editor;
            int requests = 0;
            QObject::connect(&editor, &ConfigFileEditorPage::historyRequested, &editor,
                [&](const QString &path) { if (path == QStringLiteral("/config/test.json")) ++requests; });
            editor.setFile(QStringLiteral("/config/test.json"), ConfigFileText::decode("{}"));
            expect(editor.historyButton()->isHidden(), "config history hidden without backups");
            editor.setBackupAvailable(true);
            editor.historyButton()->click();
            expect(!editor.historyButton()->isHidden() && requests == 1,
                   "config history emits request for current file");
            editor.setFile(QStringLiteral("/config/other.json"), ConfigFileText::decode("{}"));
            expect(editor.historyButton()->isHidden() && !editor.historyButton()->isEnabled(),
                   "switching config file clears stale history availability");
        }
        ResourceDetailPage resource;
        int configRequests = 0;
        QObject::connect(&resource, &ResourceDetailPage::modSettingsRequested,
                         &resource, [&configRequests] { ++configRequests; });
        resource.modSettingsButton()->click();
        expect(configRequests == 0, "download details cannot request local config");
        resource.setModSettingsSlot(true);
        resource.modSettingsButton()->click();
        expect(configRequests == 1, "instance mod settings emits config request");
        resource.setModSettingsSlot(false);
        resource.modSettingsButton()->click();
        expect(configRequests == 1 && !resource.modSettingsButton()->isEnabled(),
               "reusing detail page for downloads resets config access");
        {
            // #136 深色下构造、再切浅色：游玩记录两行和页眉副题要跟着换色。
            const Theme::Spec before = Theme::current();
            Theme::setSpec(Theme::presetSpec(QStringLiteral("dark")));
            Theme::apply(app);
            Dlg themed(QStringLiteral("Test"), QStringLiteral("test"), Dlg::Override(),
                       Dlg::GlobalValues(), {}, true);
            themed.show();
            app.processEvents();
            Theme::setSpec(Theme::presetSpec(QStringLiteral("emerald")));
            Theme::apply(app);
            app.processEvents();
            for (const QString &name : {QStringLiteral("instanceLastLaunch"), QStringLiteral("instancePlayTime"),
                                        Dlg::headerMetaName()}) {
                auto *label = themed.findChild<QLabel *>(name);
                expect(label && label->palette().color(QPalette::WindowText) == Theme::tokens().secondary,
                       "secondary text line follows the theme switched after construction");
            }
            Theme::setSpec(before);
            Theme::apply(app);
        }
        return failures == 0 ? 0 : 1;
    
 return 0;
}

