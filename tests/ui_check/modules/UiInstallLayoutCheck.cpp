#include "Support.hpp"
#include "ListRowDelegate.hpp"
#include "PresetEditorPage.hpp"
#include "PresetManagePage.hpp"
#include "PresetOptionsEditor.hpp"
#include "NewServerPage.hpp"
#include "ServerSettingsPage.hpp"
#include "SettingsPageParts.hpp"
#include "MainWindowPageLayout.hpp"
#include "MemorySlider.hpp"
#include "WheelFocusFilter.hpp"
#include "WorldSettingsPage.hpp"
#include <QComboBox>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QScrollArea>
#include <QScrollBar>
#include <QSlider>
#include <QSpinBox>
#include <QStackedWidget>
#include <QStyleOptionViewItem>
#include "PresetInstallPicker.hpp"
#include "LoadingState.hpp"
#include <QJsonArray>
int UiInstallLayoutCheck(QApplication &app) {

        const int fontId = QFontDatabase::addApplicationFont(QDir(qEnvironmentVariable("WINDIR")).filePath(QStringLiteral("Fonts/msyh.ttc")));
        const auto families = QFontDatabase::applicationFontFamilies(fontId);
        if (!families.isEmpty()) app.setFont(QFont(families.first(), 10));
        app.setStyle(Theme::createStyle());
        Theme::setSpec(Theme::defaultSpec());
        Theme::apply(app);
        Anim::setEnabled(false);
        QMainWindow window;
        MainWindowUI ui(&window);
        ui.getTabWidget()->setCurrentIndex(MainWindowUI::downloadTabIndex());
        ui.getDownloadStack()->setCurrentIndex(0);
        ui.getGameStack()->setCurrentIndex(1);
        int failures = 0;
        const auto expect = [&](bool ok, const char *label) {
            printf("%s %s\n", ok ? "PASS" : "FAIL", label);
            if (!ok) ++failures;
        };
        {
            QWidget *chipRow = window.findChild<QWidget *>(MainWindowUI::downloadCategoryChipsName());
            const int totalChips = MainWindowUI::downloadCategoryTexts().size();
            const auto visibleChipIndices = [&] {
                QList<int> shown;
                for (int i = 0; i < totalChips; ++i) {
                    if (auto *chip = chipRow ? chipRow->findChild<QPushButton *>(
                                                   MainWindowUI::downloadCategoryChipName(i))
                                             : nullptr) {
                        if (!chip->isHidden()) shown.append(i);
                    }
                }
                return shown;
            };
            const QList<int> installOnly = {MainWindowUI::downloadCategoryGameIndex(),
                                            MainWindowUI::downloadCategoryServerIndex()};
            expect(visibleChipIndices() == installOnly,
                   "game install page shows only game and server top category chips");
            ui.getGameStack()->setCurrentIndex(MainWindowUI::downloadGameTreeIndex());
            expect(visibleChipIndices().size() == totalChips,
                   "returning to game version list restores all seven top category chips");
            ui.getDownloadStack()->setCurrentIndex(MainWindowUI::downloadCategoryServerIndex());
            ui.getServerStack()->setCurrentIndex(MainWindowUI::downloadServerFormIndex());
            expect(visibleChipIndices() == installOnly,
                   "server install form shows only game and server top category chips");
            ui.getServerStack()->setCurrentIndex(MainWindowUI::downloadServerListIndex());
            expect(visibleChipIndices().size() == totalChips,
                   "returning to server version list restores all seven top category chips");
            ui.getDownloadStack()->setCurrentIndex(MainWindowUI::downloadCategoryGameIndex());
            ui.getGameStack()->setCurrentIndex(MainWindowUI::downloadGameInstallIndex());
            expect(visibleChipIndices() == installOnly,
                   "re-entering game install page hides resource category chips again");
        }
        auto *tree = ui.getLoaderTree();
        int visibleRows = 0;
        for (int i = 0; i < tree->topLevelItemCount(); ++i) {
            auto *row = tree->topLevelItem(i);
            if (!row->isHidden()) ++visibleRows;
            if (row->data(0, Qt::UserRole).toInt() == MainWindowUI::modLoaderNoneIndex())
                expect(row->isHidden(), "vanilla sentinel is not a duplicate visible option");
        }
        expect(visibleRows == 5, "five loader choices are visible");
        window.resize(1150, 720);
        window.show();
        app.processEvents();
        const auto *keys = window.findChild<QCheckBox *>(MainWindowUI::installDefaultKeysName());
        const auto *options = window.findChild<QCheckBox *>(MainWindowUI::installDefaultOptionsName());
        expect(keys && options && keys->isVisible() && options->isVisible() &&
                   !keys->isChecked() && !options->isChecked() && keys->y() == options->y() &&
                   keys->geometry().right() < options->geometry().left(),
               "install defaults are unchecked and side by side");
        expect(keys && options && keys->text() == QStringLiteral("使用自定义键位") &&
                   options->text() == QStringLiteral("使用自定义选项"),
               "install checkboxes distinguish saved custom choices from vanilla defaults");
        const QIcon themedGear = VersionIcons::actionIcon(VersionIcons::Action::Settings);
        const QIcon themedDetails = VersionIcons::actionIcon(VersionIcons::Action::Details);
        const QIcon themedDelete = VersionIcons::actionIcon(VersionIcons::Action::Delete);
        QImage lastIcon;
        for (const auto &preset : Theme::presetIds()) {
            if (preset == QStringLiteral("system")) continue; // May legitimately match a named preset.
            auto spec = Theme::defaultSpec();
            spec.presetId = preset;
            spec.accent = Theme::tokens(preset).primary;
            Theme::setSpec(spec);
            Theme::apply(app);
            const QImage normal = themedGear.pixmap(24, 24, QIcon::Normal).toImage();
            const QImage disabled = themedGear.pixmap(24, 24, QIcon::Disabled).toImage();
            expect(!normal.isNull() && normal != disabled, "action icons preserve a disabled colour");
            if (!lastIcon.isNull()) expect(normal != lastIcon, "existing icon follows theme changes");
            lastIcon = normal;
            for (const auto &icon : {themedDetails, themedDelete}) {
                const QImage enabled = icon.pixmap(24, 24, QIcon::Normal).toImage();
                expect(!enabled.isNull() && enabled != icon.pixmap(24, 24, QIcon::Disabled).toImage(),
                       "details and delete have distinct enabled and disabled icons");
            }
        }
        Theme::setSpec(Theme::defaultSpec());
        Theme::apply(app);
        for (const QSize size : {QSize(900, 620), QSize(1200, 800)}) {
            window.resize(size);
            window.show();
            for (int pass = 0; pass < 5; ++pass) app.processEvents();
            auto *button = ui.getInstallButton();
            auto *scroll = ui.getInstallScroll();
            const QPoint origin = scroll->mapFromGlobal(button->mapToGlobal(QPoint()));
            // 居中的是表单内容那一栏（右边让出滑条列 scrollBarGutterInset()，#136），不是连滑条在内的整个滚动区。
            expect(qAbs(origin.x() + button->width() / 2 - (scroll->width() - Theme::scrollBarGutterInset()) / 2) <= 2,
                   "install action is centred in the right pane");
            expect(origin.y() > 0 && origin.y() + button->height() <= scroll->height(),
                   "floating action remains inside the content pane");
            expect(!scroll->isAncestorOf(button), "action does not scroll with the form");
            expect(scroll->height() - origin.y() - button->height() <= 2,
                   "game install action sits at the bottom of its content pane");
            auto *row = tree->topLevelItem(0);
            const int stableWidth = tree->viewport()->width();
            const QRect clearBefore = VersionTreeDelegate::clearRect(tree->visualItemRect(row));
            const QRect arrowBefore = VersionTreeDelegate::arrowRect(tree->visualItemRect(row));
            for (int i = 0; i < 20; ++i) new QTreeWidgetItem(row, {QString::number(i)});
            row->setExpanded(true);
            // Nested layouts post their own LayoutRequest events; one pass only
            // updates the inner tree, not necessarily the outer scroll range.
            for (int pass = 0; pass < 5; ++pass) app.processEvents();
            expect(tree->verticalScrollBar()->maximum() == 0 && !tree->verticalScrollBar()->isVisible() &&
                       scroll->verticalScrollBar()->maximum() > 0,
                   "expanded loader list grows and only the page scrolls");
            expect(tree->viewport()->width() == stableWidth &&
                       VersionTreeDelegate::clearRect(tree->visualItemRect(row)).x() == clearBefore.x() &&
                       VersionTreeDelegate::arrowRect(tree->visualItemRect(row)).x() == arrowBefore.x(),
                   "expansion preserves text width and arrow/clear positions");
            scroll->verticalScrollBar()->setValue(scroll->verticalScrollBar()->maximum());
            // 最后一条露着的是「预设」（它后面只剩藏着的「不装」；前面插着藏着的「Fabric API」）。
            QTreeWidgetItem *lastVisibleItem = tree->topLevelItem(MainWindowUI::modLoaderNoneIndex() + 1);
            tree->scrollToItem(lastVisibleItem);
            for (int pass = 0; pass < 5; ++pass) app.processEvents();
            expect(scroll->mapFromGlobal(button->mapToGlobal(QPoint())) == origin, "expansion and scrolling do not move the action");
            const QPoint last = scroll->mapFromGlobal(tree->viewport()->mapToGlobal(tree->visualItemRect(lastVisibleItem).bottomLeft()));
            printf("layout last=%d action=%d outer=%d/%d tree=%d/%d\n", last.y(), origin.y(),
                   scroll->verticalScrollBar()->value(), scroll->verticalScrollBar()->maximum(),
                   tree->verticalScrollBar()->value(), tree->verticalScrollBar()->maximum());
            expect(last.y() < origin.y(), "last visible entry can scroll above the floating action");
            row->setExpanded(false);
            qDeleteAll(row->takeChildren());
            for (int pass = 0; pass < 5; ++pass) app.processEvents();
            if (app.arguments().contains(QStringLiteral("--install-layout-preview"))) {
                scroll->verticalScrollBar()->setValue(0);
                app.processEvents();
                QDir().mkpath(QStringLiteral("build/install-previews"));
                window.grab().save(QStringLiteral("build/install-previews/install-%1.png").arg(size.width()));
            }
        }
        // ---- FA16（#167）：「Fabric API」那一行和 Fabric 行同左缘、同行高、同图标；显隐后树高重算 ----
        // 显隐由 InstallPageController 管（这里不链它），按它那一处的做法：setHidden + fitLoaderTree。
        {
            const int column = MainWindowUI::loaderTreeKeyColumn();
            QTreeWidgetItem *fabricRow = nullptr;
            QTreeWidgetItem *apiRow = nullptr;
            for (int i = 0; i < tree->topLevelItemCount(); ++i) {
                const int role = tree->topLevelItem(i)->data(column, Qt::UserRole).toInt();
                if (role == 0) fabricRow = tree->topLevelItem(i);
                if (role == MainWindowUI::installFabricApiRowRole()) apiRow = tree->topLevelItem(i);
            }
            expect(fabricRow != nullptr && apiRow != nullptr && apiRow->isHidden() &&
                       tree->indexOfTopLevelItem(apiRow) == tree->indexOfTopLevelItem(fabricRow) + 1,
                   "FA16 Fabric API row is built hidden, directly below the Fabric row");
            if (fabricRow != nullptr && apiRow != nullptr) {
                const auto visibleTopRows = [tree] {
                    int rows = 0;
                    for (int i = 0; i < tree->topLevelItemCount(); ++i) rows += tree->topLevelItem(i)->isHidden() ? 0 : 1;
                    return rows;
                };
                const auto fitted = [tree](int rows) { return rows * tree->sizeHintForRow(0) + 2 * tree->frameWidth(); };
                MainWindowUI::fitLoaderTree(tree);
                for (int pass = 0; pass < 3; ++pass) app.processEvents();
                const int hiddenRows = visibleTopRows();
                expect(tree->height() == fitted(hiddenRows), "FA16 hidden Fabric API row adds no tree height");
                apiRow->setHidden(false);
                MainWindowUI::fitLoaderTree(tree);
                for (int pass = 0; pass < 3; ++pass) app.processEvents();
                const QRect fabricRect = tree->visualItemRect(fabricRow);
                const QRect apiRect = tree->visualItemRect(apiRow);
                expect(visibleTopRows() == hiddenRows + 1 && tree->height() == fitted(hiddenRows + 1),
                       "FA16 showing the row grows the tree by exactly one row height");
                expect(apiRect.left() == fabricRect.left() && apiRect.height() == fabricRect.height() &&
                           apiRect.top() == fabricRect.bottom() + 1,
                       "FA16 Fabric API row shares the Fabric row's left edge and height, directly beneath it");
                const QSize iconSize(MainWindowUI::versionTreeIconSize(), MainWindowUI::versionTreeIconSize());
                const QIcon apiIcon = apiRow->icon(column);
                const QIcon fabricIcon = fabricRow->icon(column);
                expect(!apiIcon.isNull() && apiIcon.actualSize(iconSize) == fabricIcon.actualSize(iconSize) &&
                           apiIcon.pixmap(iconSize).toImage() == fabricIcon.pixmap(iconSize).toImage(),
                       "FA16 Fabric API row reuses the Fabric mark at the same icon size");
                apiRow->setHidden(true);
                MainWindowUI::fitLoaderTree(tree);
                for (int pass = 0; pass < 3; ++pass) app.processEvents();
                expect(tree->height() == fitted(hiddenRows), "FA16 hiding the row again restores the tree height");
            }
        }
        {
            const bool preview = app.arguments().contains(QStringLiteral("--install-layout-preview"));
            ui.getTabWidget()->setCurrentIndex(MainWindowUI::instancesTabIndex());
            window.resize(1150, 720);
            ui.setInstanceMode(MainWindowUI::InstanceMode::Server);
            app.processEvents();
            auto *serverFilterRow = window.findChild<QWidget *>(MainWindowUI::serverFilterRowName());
            auto *serverSearch = ui.getServerSearchEdit();
            auto *serverTypeChip = ui.getServerFilterButton(MainWindowUI::ServerFilterButton::Vanilla);
            expect(serverFilterRow && serverSearch && serverTypeChip && serverFilterRow->isVisible() &&
                       // 34 高的片在 36 高的行里竖直居中。
                       serverTypeChip->geometry().top() ==
                           serverSearch->geometry().top() + (Theme::inputHeight() - Theme::actionHeight()) / 2 &&
                       serverTypeChip->geometry().left() == 0 &&
                       // 右缘对齐下面列表的行右缘：筛选行右边让出滑条列（#136）。
                       serverSearch->geometry().right() == serverFilterRow->rect().right() - Theme::scrollBarGutterInset(),
                   "server filters and search align to the left and right of the same row");
            if (preview) {
                QDir().mkpath("build/install-previews");
                auto *server = new QTreeWidgetItem(ui.getServerList(), {QStringLiteral("生存服务器")});
                const int color = VersionIcons::isoBlockKindFor(QStringLiteral("survival-server"));
                server->setData(0, ListRowDelegate::CoverRole, QIcon(VersionIcons::isoBlock(color, 48)));
                server->setData(0, ListRowDelegate::SubtitleRole, QStringLiteral("可启动"));
                server->setData(0, ListRowDelegate::MetaRole, QStringLiteral("Paper 1.21.1 #111"));
                server->setData(0, ListRowDelegate::MetaIconRole, QIcon(VersionIcons::loaderMark(5, 32)));
                ui.getServerEmptyLabel()->hide();
                expect(window.grab().save("build/install-previews/server-filters.png"), "server filter preview saved");
            }
        }
        {
            PresetEditorPage editor(QJsonObject{{"id","editor-test"},{"name","Original"}});
            if(app.arguments().contains(QStringLiteral("--install-layout-preview"))){
                editor.resize(980,640);editor.show();app.processEvents();QDir().mkpath("build/install-previews");editor.grab().save("build/install-previews/preset-editor.png");
            }
            editor.confirmReset=[](const QString &){return true;};
            auto *name=editor.findChild<QLineEdit *>("presetEditorName");
            expect(!editor.isDirty(),"new editor opens without false unsaved changes");
            name->setText("Changed");expect(editor.isDirty(),"name edits join the unsaved document");
            auto *nav=editor.findChild<QListWidget *>("presetEditorNavigation");int back=0;editor.backRequested=[&]{++back;};nav->setCurrentRow(2);
            expect(editor.isDirty()&&back==0,"internal page switches retain edits without leaving");
            editor.findChild<QPushButton *>("presetEditorRestore")->click();
            expect(!editor.isDirty()&&editor.document().value("name")=="Original","restore reloads the last saved document");
            bool draft=false;editor.saveRequested=[&](bool value){draft=value;};editor.findChild<QPushButton *>("presetEditorSaveDraft")->click();
            expect(draft,"draft button emits a draft save rather than publishing");
            editor.findChild<QPushButton *>("presetEditorClear")->click();
            expect(editor.document().value("name")=="Original","clear preserves the preset name");
            // 模组那一页在编辑器里是「嵌进来的对话框」：`embed()` 会把 QDialogButtonBox 和
            // 直属的说明文字藏掉，认不出平台的那两件不在那些里面，得照样露着。
            auto *onlyUnknown=editor.findChild<QCheckBox *>("presetModOnlyUnknown");
            auto *removeUnknown=editor.findChild<QPushButton *>("presetModRemoveUnknown");
            expect(onlyUnknown&&removeUnknown&&!onlyUnknown->isHidden()&&!removeUnknown->isHidden(),
                   "embedded mod editor keeps the unrecognized-row filter and bulk removal visible");
            QJsonObject packs{{"id","pack-test"},{"name","Packs"},{"sections",QJsonArray{QJsonObject{{"id","resourcePacks"},{"kind","genericFiles"},{"items",QJsonArray{QJsonObject{{"path","resourcepacks/low.zip"},{"enabled",true},{"priority",0}},QJsonObject{{"path","resourcepacks/high.zip"},{"enabled",true},{"priority",1}}}}}}}};
            PresetEditorPage packEditor(packs);
            auto *packTable=packEditor.findChild<QTableWidget *>("presetEditorFiles_resourcePacks");
            expect(packTable&&packTable->item(0,0)->text().endsWith("high.zip"),"resource pack editor displays highest priority first");
            QJsonArray storedPacks;
            for (const auto &section : packEditor.document().value("sections").toArray()) {
                if (section.toObject().value("id") == "resourcePacks")
                    storedPacks = section.toObject().value("items").toArray();
            }
            expect(storedPacks.size() == 2 && storedPacks.first().toObject().value("priority").toInt() >
                       storedPacks.last().toObject().value("priority").toInt(),
                   "saving the resource pack editor preserves effective pack priority");
            PresetEditorPage metadataEditor(QJsonObject{{"id","metadata"},{"name","Metadata"},{"sections",QJsonArray{QJsonObject{{"id","original-section"},{"kind","vanillaOptions"},{"mode","replace"},{"items",QJsonArray{QJsonObject{{"key","guiScale"},{"value","2"},{"extra","retained"}}}}}}}});
            const auto metadata=metadataEditor.document().value("sections").toArray().first().toObject();
            expect(metadata.value("mode")=="replace"&&metadata.value("items").toArray().first().toObject().value("extra")=="retained","editing preserves existing section policy and item metadata");
            PresetInstallPicker picker;
            picker.setContext("1.21.1", "Fabric");
            PresetInstallPicker::Category game;game.key="gameSettings";game.title="游戏设置";game.options.append({"game-child","日常配置",true,true});
            PresetInstallPicker::Category mods;mods.key="mods";mods.title="模组";mods.options.append({"mod-child","日常配置",true,true}); mods.options.append({"mod-other","建筑辅助",true,false});
            PresetInstallPicker::Category packCategory; packCategory.key="resourcePacks"; packCategory.title="资源包";
            PresetInstallPicker::Category dataCategory; dataCategory.key="dataPacks"; dataCategory.title="数据包";
            PresetInstallPicker::Category shaderCategory; shaderCategory.key="shaderPacks"; shaderCategory.title="光影包";
            picker.setCategories({game,mods,packCategory,dataCategory,shaderCategory});picker.setComposites({{"parent","日常配置",{{"gameSettings","game-child"},{"mods","mod-child"}}}});
            {
                // 步骤 133：右栏加载态、综合预设空态、「显示综合预设」是开关。
                PresetInstallPicker loading;
                loading.setContext("1.21.1", "Fabric");
                loading.beginLoading();
                auto *stack = loading.findChild<QStackedWidget *>();
                expect(stack && LoadingState::overlay(stack), "preset picker right pane shows the shared loading state while data is pending");
                // 步骤 136：读不了 ⇒ 出错态 +「重试」，点了再 begin。
                int retried = 0;
                loading.failLoading("预设文件夹读不了：X", [&] { ++retried; loading.beginLoading(); });
                QWidget *layer = stack ? LoadingState::overlay(stack) : nullptr;
                auto *retry = layer ? layer->findChild<QPushButton *>(LoadingState::retryButtonName()) : nullptr;
                expect(layer && layer->property("state").toString() == "error" && retry,
                       "preset picker data failure shows the error state with a retry button");
                if (retry) retry->click();
                expect(retried == 1 && LoadingState::overlay(stack) &&
                           LoadingState::overlay(stack)->property("state").toString() == "loading",
                       "retry on the preset picker asks again and goes back to loading");
                loading.setCategories({game, mods});
                expect(!LoadingState::overlay(stack), "setCategories retires the preset picker loading state");
                // 步骤 136：兼容检查没查完时，选着那一行的行尾挂一行加载态；查完 / 换一行就撤。
                auto *modList = loading.findChild<QListWidget *>(PresetInstallPicker::listName(1));
                const auto checking = [modList](int row) {
                    return modList && modList->item(row) &&
                           modList->item(row)->data(LoadingState::rowLoadingRole()).isValid();
                };
                if (modList) {
                    modList->setCurrentRow(1);
                    loading.setChecking("mods", true);
                    const qint64 started = modList->item(1)->data(LoadingState::rowLoadingRole()).toLongLong();
                    expect(checking(1) && !checking(0) && !checking(2) && LoadingState::clockRunning(),
                           "compatibility check in progress puts the inline loading state on the selected row only");
                    loading.setStatus("mods", "检查中 1/3", {}, false);
                    loading.setChecking("mods", true);
                    expect(checking(1) &&
                               modList->item(1)->data(LoadingState::rowLoadingRole()).toLongLong() == started,
                           "progress updates keep the same loading start (no re-gated flicker)");
                    loading.setChecking("mods", false);
                    expect(!checking(1), "finished compatibility check retires the row loading state");
                    loading.setChecking("mods", true);
                    modList->setCurrentRow(0);
                    expect(!checking(1) && !checking(0) && loading.selectedId("mods").isEmpty(),
                           "switching to none drops the previous row's loading state");
                } else {
                    expect(false, "preset picker mods list exists");
                }
                loading.setComposites({});
                expect(!loading.findChild<QListWidget *>("presetCompositeList") &&
                           loading.findChild<QLabel *>(PresetInstallPicker::emptyLabelName(2)) &&
                           loading.findChild<QPushButton *>(PresetInstallPicker::manageButtonName(2)),
                       "empty composite page shows an empty state with a manage button instead of an empty list");
                auto *show = loading.findChild<QCheckBox *>("presetShowComposite1");
                expect(show && show->property("wtfmlSwitch").toBool(),
                       "show-composite toggle is a switch on pages that list composite presets");
            }
            picker.findChild<QListWidget *>("presetCompositeList")->setCurrentRow(0);
            expect(picker.selectedId("gameSettings")=="game-child"&&picker.selectedId("mods")=="mod-child","composite selection maps to independent category parts");
            picker.findChild<QAbstractButton *>("presetCompositePart_mods")->setChecked(false);
            expect(picker.selectedId("mods").isEmpty()&&picker.selectedId("gameSettings")=="game-child","unchecking a composite part leaves other parts selected");
            auto *modChoices = picker.findChild<QListWidget *>(PresetInstallPicker::listName(1));
            expect(modChoices && modChoices->count() == 3 &&
                   modChoices->selectionMode() == QAbstractItemView::SingleSelection,
                   "preset categories use a visible single-choice list including none");
            if (modChoices) {
                modChoices->setCurrentRow(1);
                expect(picker.selectedId("mods") == "mod-child", "list choice updates the applied category part");
                picker.setStatus("mods", "缺失 2 项", {"Required mod is missing"}, true, 8);
                expect(modChoices->currentItem()->toolTip().contains("Required mod"),
                       "preset compatibility reasons stay attached to the selected row");
                modChoices->setCurrentRow(0);
                expect(picker.selectedId("mods").isEmpty(), "none row explicitly clears the category selection");
            }
            picker.setComposites({{"parent","日常配置",{{"gameSettings","game-child"},{"mods","mod-child"}}}});
            expect(picker.findChildren<QWidget *>("presetCompositePicker").size() == 1,
                   "refreshing composite choices replaces the previous panel");
            picker.setCurrentTab(1);
            if (modChoices) {
                modChoices->setCurrentRow(1);
                picker.setStatus("mods", "缺失 2 项", {"一个必要模组没有适配版本", "一个可选模组没有适配版本"}, true, 8);
                picker.resize(740, 440);
                picker.show();
                app.processEvents();
                picker.findChild<QPushButton *>(PresetInstallPicker::reasonsButtonName(1))->click();
                app.processEvents();
                auto *details = picker.findChild<QDialog *>("presetCompatibilityDetails");
                expect(details && details->isVisible() && details->isWindow(),
                       "preset compatibility details open in an independent window");
                if (details) details->close();
                auto *navigation = picker.findChild<QListWidget *>(PresetInstallPicker::tabBarName());
                expect(navigation && navigation->count() == 6 && picker.findChild<QWidget *>("presetInstallSummary"),
                       "preset picker has six sidebar categories and a fixed source summary");
                const QString capture = qEnvironmentVariable("WTFML_PRESET_PICKER_PREVIEW");
                if (!capture.isEmpty()) {
                    picker.findChild<QListWidget *>("presetCompositeList")->setCurrentRow(0);
                    app.processEvents();
                    expect(picker.grab().save(capture), "preset picker preview saved");
                }
                modChoices->setCurrentRow(2);
                expect(picker.selectedId("mods") == "mod-child" &&
                       picker.findChild<QWidget *>("presetReplacementPrompt")->isVisible(),
                       "replacing a category waits for explicit confirmation");
                picker.findChild<QPushButton *>("presetReplaceCancel")->click();
                expect(picker.selectedId("mods") == "mod-child", "cancelled replacement preserves original source");
                modChoices->setCurrentRow(2);
                picker.findChild<QPushButton *>("presetReplaceConfirm")->click();
                expect(picker.selectedId("mods") == "mod-other" && picker.selectedId("gameSettings") == "game-child",
                       "confirmed mod replacement preserves other category sources");
                auto *source = picker.findChild<QLabel *>("presetSource_mods");
                expect(source && source->text().contains("建筑辅助"), "summary reflects the final per-category source");
                picker.findChild<QAbstractButton *>("presetCompositePart_gameSettings")->setChecked(false);
                expect(picker.selectedId("mods") == "mod-other", "unchecking another composite part preserves independently replaced mods");
                picker.setContext("1.21.1", QString());
                expect(picker.selectedId("mods").isEmpty() &&
                       !(modChoices->item(1)->flags() & Qt::ItemIsEnabled),
                       "vanilla context clears and disables mod presets");
                picker.findChild<QListWidget *>("presetCompositeList")->setCurrentRow(0);
                expect(picker.selectedId("mods").isEmpty() &&
                       !picker.findChild<QAbstractButton *>("presetCompositePart_mods")->isEnabled(),
                       "composite preset cannot bypass the mod loader requirement");

            }
        }
        {
            QJsonObject shader{{"id", "legacy-shader"}, {"kind", "genericFiles"},
                {"items", QJsonArray{QJsonObject{{"path", "shaderpacks/example.zip"}}}}};
            QJsonObject pack{{"id", "legacy-pack"}, {"kind", "genericFiles"},
                {"items", QJsonArray{QJsonObject{{"path", "resourcepacks/example.zip"}}}}};
            PresetEditorPage legacy(QJsonObject{{"name", "Legacy"},
                {"sections", QJsonArray{pack, shader}},
                {"enabledParts", QJsonObject{{"resourcePacks", false}}}});
            auto *shaders = legacy.findChild<QTableWidget *>("presetEditorFiles_shaderPacks");
            auto *packs = legacy.findChild<QTableWidget *>("presetEditorFiles_resourcePacks");
            auto *enabled = legacy.findChild<QCheckBox *>("presetEditorEnabled_shaderPacks");
            expect(shaders && packs && shaders->rowCount() == 1 && packs->rowCount() == 1,
                   "editor separates legacy shader files from resource pack rows");
            expect(enabled && !enabled->isChecked(), "legacy disabled resource content does not silently enable shaders");
            if (enabled) enabled->setChecked(true);
            expect(legacy.document().value("enabledParts").toObject().value("shaderPacks").toBool(),
                   "shader preset section can be enabled independently");
        }
        {
            PresetOptionsEditor detailed({}, nullptr, PresetOptionsEditor::Mode::Options);
            auto *table = detailed.findChild<QTableWidget *>("presetOptionsEditorTable");
            const auto values = [](const PresetOptionsEditor &editor) {
                QHash<QString, QString> result;
                for (const auto &entry : editor.entries()) result.insert(entry.key, entry.value);
                return result;
            };
            const auto defaults = values(detailed);
            expect(table && table->columnCount() == 4 && table->rowCount() >= 25 &&
                       defaults.value("fov") == "0.0" && defaults.value("renderDistance") == "12",
                   "game options include the displayed defaults without requiring edits");
            auto itemFor = [table](const QString &key) -> QTableWidgetItem * {
                for (int row = 0; row < table->rowCount(); ++row) {
                    for (int column : {0, 2}) {
                        auto *item = table->item(row, column);
                        if (item && item->text() == key) return item;
                    }
                }
                return nullptr;
            };
            const auto *graphics = itemFor("graphicsMode");
            const auto *render = itemFor("renderDistance");
            const auto *vsync = itemFor("enableVsync");
            const auto *bobbing = itemFor("bobView");
            expect(graphics && render && graphics->row() == render->row() &&
                       graphics->column() == 0 && render->column() == 2 &&
                       vsync && bobbing && vsync->row() == bobbing->row() && bobbing->column() == 2,
                   "vanilla video options keep their original left and right slots");
            detailed.resize(760, 500);
            detailed.show();
            app.processEvents();
            expect(table && table->columnWidth(0) < table->columnWidth(1) &&
                       table->columnWidth(2) < table->columnWidth(3),
                   "paired game controls get more space than their option names");
            detailed.hide();
            auto *guiScale = detailed.findChild<QComboBox *>("presetValue_guiScale");
            expect(guiScale && guiScale->isEnabled() && guiScale->currentData().toString() == "0" && guiScale->findData("2") > 0,
                   "GUI scale can be edited directly using its automatic and numeric values");
            auto *resetScale = detailed.findChild<QPushButton *>("presetReset_guiScale");
            if (guiScale) guiScale->setCurrentIndex(guiScale->findData("2"));
            expect(resetScale && resetScale->isEnabled(), "a changed dropdown can be reset independently");
            if (resetScale) resetScale->click();
            expect(resetScale && !resetScale->isEnabled() && values(detailed).value("guiScale") == "0",
                   "dropdown reset writes the vanilla automatic setting");
            expect(defaults.value("toggleAttack") == "false" && defaults.value("toggleUse") == "false" &&
                       defaults.value("sprintWindow") == "7" && defaults.value("operatorItemsTab") == "false",
                   "the preset includes all vanilla controls shown in the controls screen");
            const auto *fovItem = itemFor("fov");
            const int fov = fovItem ? fovItem->row() : -1;
            if (fov >= 0) {
                auto *value = table->item(fov, 1);
                const QModelIndex index = table->indexFromItem(value);
                const auto paintCell = [&](bool selected) {
                    QImage image(210, 48, QImage::Format_ARGB32_Premultiplied);
                    image.fill(Qt::transparent);
                    QStyleOptionViewItem option;
                    option.initFrom(table);
                    option.widget = table;
                    option.rect = image.rect();
                    option.state.setFlag(QStyle::State_Selected, selected);
                    QPainter painter(&image);
                    table->itemDelegate()->paint(&painter, option, index);
                    painter.end();
                    return image;
                };
                const QString raw = value->text();
                const QImage normal = paintCell(false);
                const QImage selected = paintCell(true);
                value->setText(QString());
                const bool valueIsNotPainted = paintCell(false) == normal && paintCell(true) == selected;
                value->setText(raw);
                auto *angle = table->cellWidget(fov, 1)->findChild<QSlider *>();
                auto *angleLabel = table->cellWidget(fov, 1)->findChild<QLabel *>();
                expect(raw == QStringLiteral("0.0") && angle && angle->value() == 70 &&
                           angleLabel && angleLabel->text() == QStringLiteral("中") &&
                           valueIsNotPainted && normal != selected,
                       "preset value editor draws the formatted value without the raw value underneath");
            } else expect(false, "field of view option exists");
            auto *gamma = itemFor("gamma");
            auto *brightness = gamma ? table->cellWidget(gamma->row(), gamma->column() + 1)->findChild<QSlider *>() : nullptr;
            expect(gamma && !gamma->flags().testFlag(Qt::ItemIsUserCheckable) && brightness && brightness->isEnabled(),
                   "game option sliders can be edited directly without a row checkbox");
            if (gamma && brightness) {
                brightness->setValue(865);
                auto edited = defaults;
                edited["gamma"] = "0.865";
                expect(values(detailed) == edited, "slider changes save alongside every untouched game option");
            }
            auto *fps = detailed.findChild<QWidget *>("presetValue_maxFps");
            auto *fpsSlider = fps ? fps->findChild<QSlider *>() : nullptr;
            auto *resetFps = detailed.findChild<QPushButton *>("presetReset_maxFps");
            expect(fpsSlider && fpsSlider->minimum() == 1 && fpsSlider->maximum() == 26,
                   "framerate has only the game's 26 selectable positions");
            if (fpsSlider) fpsSlider->triggerAction(QAbstractSlider::SliderSingleStepAdd);
            expect(values(detailed).value("maxFps") == "130", "one framerate step changes the stored value by ten fps");
            if (resetFps) resetFps->click();
            expect(resetFps && !resetFps->isEnabled() && values(detailed).value("maxFps") == "120" &&
                       values(detailed).value("gamma") == "0.865", "resetting FPS restores its default independently");
            PresetOptionsEditor imported({{"gamma","2.5"},{"futureOption","keep:raw"}}, nullptr, PresetOptionsEditor::Mode::Options);
            const auto importedValues = values(imported);
            expect(importedValues.value("gamma") == "2.5" && importedValues.value("futureOption") == "keep:raw" &&
                       importedValues.value("renderDistance") == "12",
                   "older presets keep their imported values and include displayed defaults for missing options");
            auto *resetImported = imported.findChild<QPushButton *>("presetReset_gamma");
            if (resetImported) resetImported->click();
            auto *resetBrightness = imported.findChild<QWidget *>("presetValue_gamma");
            expect(resetImported && resetBrightness && resetBrightness->findChild<QSlider *>() &&
                       values(imported).value("gamma") == "0.5", "resetting an out-of-range value restores its slider");
            auto *chatOpacity = detailed.findChild<QWidget *>("presetValue_chatOpacity");
            auto *opacitySlider = chatOpacity ? chatOpacity->findChild<QSlider *>() : nullptr;
            auto *opacityLabel = chatOpacity ? chatOpacity->findChild<QLabel *>() : nullptr;
            if (opacitySlider) opacitySlider->setValue(0);
            expect(opacityLabel && opacityLabel->text() == "10%" && values(detailed).value("chatOpacity") == "0",
                   "chat opacity uses the vanilla readout and stores the original normalized value");
            {
                // #195：数值标签按最宽取值定宽，0% / 99% / 100% 来回变时滑条长度不变。
                // 编辑器上面量完排版就 hide() 了，这里重新摆出来；再滚到这一行（视口外的单元格控件是藏着的），
                // 不摆出来就不真排版，修前修后宽度都一样，断言就判不出红。
                detailed.resize(760, 500);
                detailed.show();
                app.processEvents();
                if (auto *row = itemFor("fovEffectScale")) table->scrollToItem(row);
                app.processEvents();
                auto *effect = detailed.findChild<QWidget *>("presetValue_fovEffectScale");
                auto *effectSlider = effect ? effect->findChild<QSlider *>() : nullptr;
                QStringList widths;
                if (effectSlider) {
                    for (const int v : {990, effectSlider->maximum(), 990, effectSlider->minimum(), effectSlider->maximum()}) {
                        effectSlider->setValue(v);
                        app.processEvents();
                        widths << QString::number(effectSlider->width());
                    }
                }
                const QString shown = widths.join(QLatin1Char('/'));
                const bool visible = effectSlider && effectSlider->isVisible();
                widths.removeDuplicates();
                expect(visible && widths.size() == 1,
                       QStringLiteral("option slider keeps its length while the readout changes (%1, visible=%2)")
                           .arg(shown).arg(visible).toUtf8().constData());
                detailed.hide();
            }
            PresetOptionsEditor bindings({}, nullptr, PresetOptionsEditor::Mode::Keys);
            auto *keyTable = bindings.findChild<QTableWidget *>("presetOptionsEditorTable");
            const auto bindingDefaults = values(bindings);
            expect(keyTable->rowCount() >= 25 && bindingDefaults.value("key_key.jump") == "key.keyboard.space" &&
                       bindingDefaults.size() == 61 && bindingDefaults.value("key_key.friends") == "key.keyboard.o" &&
                       bindingDefaults.value("key_key.socialInteractions") == "key.keyboard.p" &&
                       bindingDefaults.value("key_key.smoothCamera") == "key.keyboard.unknown",
                   "key presets include the displayed defaults without requiring edits");
            auto *jump = bindings.findChild<QPushButton *>("presetValue_key_key.jump");
            int jumpRow=-1;
            for(int row=0;row<keyTable->rowCount();++row) if(keyTable->item(row,0)->text()=="key_key.jump") jumpRow=row;
            if(jump && jumpRow>=0) {
                expect(jump->isEnabled() && !keyTable->item(jumpRow, 0)->flags().testFlag(Qt::ItemIsUserCheckable),
                       "key bindings are directly editable without a row checkbox");
                jump->click();
                QKeyEvent press(QEvent::KeyPress, Qt::Key_R, Qt::NoModifier);
                QApplication::sendEvent(jump,&press);
                auto edited = bindingDefaults;
                edited["key_key.jump"] = "key.keyboard.r";
                expect(values(bindings) == edited,
                       "key capture writes Minecraft binding rather than Qt shortcut text");
                jump->click();
                QKeyEvent cancel(QEvent::KeyPress,Qt::Key_Escape,Qt::NoModifier);
                QApplication::sendEvent(jump,&cancel);
                expect(values(bindings) == edited, "escape cancels key recording without losing the binding");
                jump->click();
                QKeyEvent clear(QEvent::KeyPress,Qt::Key_Backspace,Qt::NoModifier);
                QApplication::sendEvent(jump,&clear);
                expect(values(bindings).value("key_key.jump") == "key.keyboard.unknown" && jump->text() == "未指定",
                       "clearing a binding shows the game's own unbound label and saves its key identifier");
                auto *resetJump = bindings.findChild<QPushButton *>("presetReset_key_key.jump");
                if (resetJump) resetJump->click();
                expect(resetJump && !resetJump->isEnabled() && jump->text() == "空格" && values(bindings) == bindingDefaults,
                       "key reset restores the original game binding");
            } else expect(false,"jump binding control exists");
            auto *search=detailed.findChild<QLineEdit *>("presetOptionsSearch");
            search->setText("声音");
            const auto *masterVolume = itemFor("soundCategory_master");
            expect(fov >= 0 && masterVolume && table->isRowHidden(fov) && !table->isRowHidden(masterVolume->row()),
                   "settings search matches categories without excluding options from the preset");
            search->setText("renderDistance");
            expect(graphics && render && !table->isRowHidden(render->row()) &&
                       table->cellWidget(graphics->row(), graphics->column() + 1)->isHidden() &&
                       !table->cellWidget(render->row(), render->column() + 1)->isHidden(),
                   "search can isolate one setting in a paired row");
            if (app.arguments().contains(QStringLiteral("--install-layout-preview"))) {
                PresetOptionsEditor preview({{"fov", "0.0"}, {"graphicsMode", "1"}, {"renderDistance", "12"},
                                              {"gamma", "0.65"}, {"guiScale", "0"}}, nullptr, PresetOptionsEditor::Mode::Options);
                preview.resize(1100, 760);
                preview.show();
                app.processEvents();
                QDir().mkpath(QStringLiteral("build/install-previews"));
                preview.grab().save(QStringLiteral("build/install-previews/preset-game-options.png"));
                bindings.resize(780, 720);
                bindings.show();
                app.processEvents();
                bindings.grab().save(QStringLiteral("build/install-previews/preset-key-bindings.png"));
            }
        }
        {
            WheelFocusFilter::install(app);
            QMainWindow settingsWindow;
            MainWindowUI settingsUi(&settingsWindow);
            settingsWindow.resize(1150, 720);
            settingsWindow.show();
            settingsWindow.activateWindow();
            settingsUi.openToolboxTab();
            auto *toolbox = new ToolboxPage(settingsUi.toolboxTab());
            settingsUi.toolboxTab()->layout()->addWidget(toolbox);
            toolbox->setGameDefaultsHandlers([](bool keys) {
                return keys ? QVariantMap{} : QVariantMap{{QStringLiteral("mainHand"), QStringLiteral("left")}};
            }, {});
            toolbox->showTool(ToolboxPage::Tool::GameSettings);
            app.processEvents();
            auto *scroll = toolbox->findChild<QScrollArea *>(ToolboxPage::toolPageName(ToolboxPage::Tool::GameSettings));
            auto *bindingSection = scroll->findChild<SettingsParts::ExpandSection *>("gameSettingsBindings");
            auto *bindings = bindingSection->body();
            auto *options = scroll->findChild<QWidget *>("gameSettingsOptions");
            auto *table = options->findChild<QTableWidget *>("presetOptionsEditorTable");
            auto *fov = table->findChild<QWidget *>("presetValue_fov")->findChild<QSlider *>();
            auto *graphics = table->findChild<QComboBox *>("presetValue_graphicsMode");
            auto *search = options->findChild<QLineEdit *>("presetOptionsSearch");
            auto *resetOptions = options->findChild<QPushButton *>("presetOptionsResetAll");
            auto *resetKeys = bindings->findChild<QPushButton *>("presetOptionsResetAll");
            auto *topActions = table->cellWidget(0, 2);
            expect(resetOptions && topActions && topActions->isAncestorOf(resetOptions),
                   "inline options place restore defaults beside the field of view");
            expect(resetKeys && !resetKeys->isVisible(), "key reset stays inside the collapsed binding section");
            expect(!bindings->findChild<QWidget *>("presetValue_key_key.jump") &&
                       !table->findChild<QWidget *>("presetValue_mainHand"),
                   "collapsed bindings and distant options start without per-row editors");
            resetOptions->click();
            search->setText(QStringLiteral("mainHand"));
            app.processEvents();
            auto *hand = table->findChild<QComboBox *>("presetValue_mainHand");
            expect(hand && hand->isVisible() && hand->currentData().toString() == QStringLiteral("right"),
                   "search reveals an offscreen option with the reset applied before first edit");
            search->clear();
            app.processEvents();
            auto *bar = scroll->verticalScrollBar();
            bar->setValue(bar->maximum());
            app.processEvents();
            expect(table->findChild<QWidget *>("presetValue_modelPart_hat") &&
                       table->findChildren<QComboBox *>("presetValue_mainHand").size() == 1,
                   "scrolling to the last group fills adjacent options without duplicating existing editors");
            bar->setValue(0);
            app.processEvents();

            const auto wheel = [](QWidget *target) {
                const QPoint pos = target->rect().center();
                QWheelEvent event(pos, target->mapToGlobal(pos), {}, QPoint(0, -120),
                                  Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase, false);
                QApplication::sendEvent(target, &event);
            };
            search->setFocus();
            app.processEvents();
            const int defaultFov = fov->value();
            const int defaultGraphics = graphics->currentIndex();
            wheel(fov);
            expect(search->hasFocus() && bar->value() > 0 && fov->value() == defaultFov,
                   "wheel over an unfocused game slider scrolls the settings page");
            bar->setValue(0);
            wheel(graphics);
            expect(bar->value() > 0 && graphics->currentIndex() == defaultGraphics,
                   "wheel over an unfocused game menu scrolls the settings page");
            bar->setValue(0);
            wheel(table->viewport());
            expect(bar->value() > 0, "wheel over the options table surface scrolls the settings page");
            fov->setFocus();
            app.processEvents();
            const int before = bar->value();
            wheel(fov);
            expect(fov->hasFocus() && fov->value() != defaultFov && bar->value() == before,
                   "a focused slider still uses the wheel to adjust its value");
            graphics->setCurrentIndex((defaultGraphics + 1) % graphics->count());

            bindingSection->setExpanded(true, false);
            app.processEvents();
            auto *jump = bindings->findChild<QPushButton *>("presetValue_key_key.jump");
            jump->click();
            QKeyEvent press(QEvent::KeyPress, Qt::Key_R, Qt::NoModifier);
            QApplication::sendEvent(jump, &press);
            expect(jump->text() == QStringLiteral("R"), "inline binding can be changed before a group reset");
            search->setText(QStringLiteral("no matching option"));
            app.processEvents();
            expect(resetOptions && resetOptions->isVisible(), "option reset remains visible under a search");
            expect(!fov->isVisible(), "search hides the field-of-view slider while leaving the reset row in place");
            if (resetOptions) resetOptions->click();
            expect(fov->value() == defaultFov && graphics->currentIndex() == defaultGraphics &&
                       jump->text() == QStringLiteral("R"),
                   "restoring game options resets masked values and leaves key bindings intact");
            graphics->setCurrentIndex((defaultGraphics + 1) % graphics->count());
            expect(resetKeys && resetKeys->isVisible() &&
                       resetKeys->mapTo(bindings, QPoint()).y() < jump->mapTo(bindings, QPoint()).y(),
                   "key reset is above the list inside the expanded section");
            if (resetKeys) resetKeys->click();
            expect(jump->text() == QStringLiteral("空格") && graphics->currentIndex() != defaultGraphics,
                   "restoring bindings resets the displayed key and leaves options intact");
        }
        {
            NewServerPage server;
            NewServerPage::FlavorOption fabric;
            fabric.token="fabric"; fabric.name="Fabric"; fabric.needsLoader=true; fabric.needsInstaller=true;
            server.setFlavors({fabric},"fabric");
            auto *installer=server.findChild<QComboBox *>(MainWindowUI::newServerInstallerEditName()+"Combo");
            server.setVersionChoices(true,{"1.0.0","0.9.0"});
            expect(installer && installer->lineEdit()->isReadOnly() && server.installerVersion()=="1.0.0",
                   "server installer versions are selectable without manual version entry");
            installer->setCurrentIndex(1);
            server.setVersionChoices(true,{"1.0.0","0.9.0"});
            expect(server.installerVersion()=="0.9.0","refreshing server installer versions preserves an available selection");
            server.setVersionChoices(true,{},"Retry");
            expect(!installer->isEnabled() && server.installerVersion().isEmpty(),"failed server metadata cannot retain a stale installer version");
            auto *summary=server.findChild<QLabel *>(MainWindowUI::newServerSummaryLabelName());
            expect(summary && summary->isHidden(), "empty server summary reserves no vertical space");
            server.setSummary({}, "Invalid name");
            expect(!summary->isHidden(), "server errors remain visible when present");
            server.setSummary({}, {});
            expect(summary->isHidden(), "clearing the server error removes its reserved row");
            server.resize(720,520); server.show();
            for(int pass=0;pass<5;++pass) app.processEvents();
            auto *content=server.findChild<QWidget *>("newServerContent");
            auto *action=server.findChild<QPushButton *>(MainWindowUI::newServerCreateButtonName());
            const int bottom=action->mapTo(content,QPoint(0,action->height())).y();
            expect(content->height()-bottom<=2,"server install action shares the bottom placement of game installation");
            server.close();
        }
        {
            // 八档端类别各挂各家的标志：Paper / Purpur / Quilt / Spigot 以前认不出键、只能退回占位拼图。
            const QStringList tokens{"vanilla", "paper",  "purpur",   "fabric",
                                     "forge",   "neoforge", "quilt",   "spigot"};
            QList<NewServerPage::FlavorOption> options;
            for (const QString &token : tokens) {
                NewServerPage::FlavorOption option;
                option.token = token;
                option.name = token;
                options.append(option);
            }
            NewServerPage server;
            server.setFlavors(options, QStringLiteral("vanilla"));
            auto *flavors = server.findChild<QListWidget *>(MainWindowUI::newServerFlavorListName());
            const QSize iconSize = flavors != nullptr ? flavors->iconSize() : QSize();
            // 行首那张图左边补了一段透明留白（`NewServerPage.cpp` 里的 `kFlavorRowPad`）：期望值按
            // 同一个办法拼，逐行比整张图 —— 退回占位拼图的那些行这里就红。
            int rowsWithOwnMark = 0;
            QList<QImage> marks;
            for (int i = 0; flavors != nullptr && i < flavors->count() && i < tokens.size(); ++i) {
                const QPixmap mark = VersionIcons::serverFlavorMark(tokens.at(i), iconSize.height());
                marks.append(mark.toImage());
                if (mark.isNull()) continue;
                const qreal dpr = mark.devicePixelRatio();
                QPixmap padded(iconSize * dpr);
                padded.setDevicePixelRatio(dpr);
                padded.fill(Qt::transparent);
                QPainter painter(&padded);
                painter.drawPixmap(iconSize.width() - iconSize.height(), 0, mark);
                if (flavors->item(i)->icon().pixmap(iconSize).toImage() ==
                    QIcon(padded).pixmap(iconSize).toImage()) {
                    ++rowsWithOwnMark;
                }
            }
            expect(flavors != nullptr && iconSize.height() > 0 && rowsWithOwnMark == tokens.size(),
                   "every server flavor row shows its own logo (paper / purpur / quilt / spigot included)");
            bool allDistinct = marks.size() == tokens.size();
            for (int i = 0; allDistinct && i < marks.size(); ++i) {
                for (int j = i + 1; allDistinct && j < marks.size(); ++j) {
                    allDistinct = marks.at(i) != marks.at(j);
                }
            }
            expect(allDistinct, "the eight server flavor logos are pairwise distinct");
            expect(VersionIcons::serverFlavorMark(QStringLiteral("bukkit"), 26).isNull() &&
                       VersionIcons::serverFlavorMark(QStringLiteral("paper"), 0).isNull(),
                   "an unknown flavor token or a zero size gives an empty pixmap");
            server.close();
        }
        {
            ServerSettingsPage page;
            page.setLaunchMemoryCapMb(8192);
            page.setLaunchDefaults(0, 3072, false, false, 5632);
            page.setLaunchSettings({{}, 1789, {}});
            auto *slider = dynamic_cast<MemorySlider *>(
                page.findChild<QSlider *>(QStringLiteral("serverSettingsMemorySlider")));
            auto *input = page.findChild<QSpinBox *>(QStringLiteral("serverSettingsMemory"));
            auto *mode = page.findChild<QComboBox *>(QStringLiteral("serverMemoryMode"));
            expect(slider && input && mode && mode->currentIndex() == 2 && slider->maximumMb() == 8192
                       && input->value() == 1789 && page.launchSettings().memoryMb == 1789,
                   "server memory slider uses the client cap and keeps exact saved values");
            if (slider && input && mode) {
                expect(input->minimumWidth() == MainWindowPageLayout::kMemorySpinWidth &&
                           input->singleStep() == MainWindowUI::memoryStepMb() &&
                           input->suffix() == QStringLiteral(" MB") &&
                           input->minimum() == MainWindowUI::memoryMaxMinMb() &&
                           slider->minimumMb() == input->minimum() && slider->maximumMb() == input->maximum() &&
                           wheelGuardProblem(slider).isEmpty() && wheelGuardProblem(input).isEmpty(),
                       "server memory uses global step, range, input width, suffix and wheel protection");
                input->setValue(2560);
                expect(slider->valueMb() == 2560 && page.launchSettings().memoryMb == 2560,
                       "numeric server memory edits update the slider");
                slider->setValueMb(4096);
                expect(input->value() == 4096 && page.launchSettings().memoryMb == 4096,
                       "server memory slider edits the persisted numeric value");
                mode->setCurrentIndex(0);
                expect(!slider->isEnabled() && !input->isEnabled() && page.launchSettings().memoryMb == 0
                           && !page.launchSettings().autoMemory && !slider->hasAutoValue()
                           && slider->valueMb() == 3072 && input->value() == 3072,
                       "following global server memory clears the override and disables manual controls");
                mode->setCurrentIndex(1);
                expect(!slider->isEnabled() && !input->isEnabled() && page.launchSettings().memoryMb == 0
                           && page.launchSettings().autoMemory && slider->autoValueMb() == 5632
                           && input->value() == 5632,
                       "automatic server memory is distinct from following global settings");
                mode->setCurrentIndex(2);
                expect(slider->isEnabled() && input->isEnabled() && page.launchSettings().memoryMb == 4096
                           && !page.launchSettings().autoMemory && !slider->hasAutoValue(),
                       "returning to manual server memory keeps the previous value");
                page.setLaunchSettings({{}, 12288, {}});
                expect(slider->maximumMb() == 8192 && slider->valueMb() == 8192 && input->value() == 12288
                           && page.launchSettings().memoryMb == 12288,
                       "server memory preserves a saved value above the local cap without extending the slider");
                page.setEditable(false, {});
                expect(!mode->isEnabled() && !slider->isEnabled() && !input->isEnabled(),
                       "running server disables the memory mode and both manual controls");
            }
        }
        {
            ServerSettingsPage page;
            page.setSection(ServerSettingsPage::Section::Backups);
            auto *stack = page.findChild<QStackedWidget *>(QStringLiteral("serverWorldPanels"));
            auto *edit = page.findChild<QPushButton *>(QStringLiteral("serverWorldEditTab"));
            auto *backup = page.findChild<QPushButton *>(QStringLiteral("serverWorldBackupTab"));
            auto *world = page.findChild<WorldSettingsPage *>();
            expect(stack && edit && backup && world && edit->isChecked() && stack->currentWidget() == world,
                   "server world settings open on the themed edit segment");
            if (stack && edit && backup && world) {
                backup->click();
                expect(backup->isChecked() && !edit->isChecked() && stack->currentIndex() == 1,
                       "server world backup segment switches the panel and selection");
                edit->click();
                emit world->restoreBackupRequested();
                expect(backup->isChecked() && stack->currentIndex() == 1,
                       "restore opens the backup panel and updates the segment");
            }
        }
        return failures == 0 ? 0 : 1;
    
 return 0;
}
