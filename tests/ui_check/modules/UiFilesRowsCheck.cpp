// 实例设置文件页的行是**代理画的**（步骤 139）：一页 60 条不该冒出 60 套行控件，
// 点行尾那颗开关要真把盘上的文件改名，刷新只换模型数据、视图和滚动位置都不动。
#include "Support.hpp"
#include "UiInstanceFilesTestHelpers.hpp"

#include "Popups.hpp"
#include "OverlayHost.hpp"

#include <QHelpEvent>
#include <QKeyEvent>
#include <QMainWindow>
#include <QMouseEvent>
#include <QScrollBar>
#include <QTemporaryDir>
#include <QToolButton>

int UiFilesRowsCheck(QApplication &app) {
    app.setStyle(Theme::createStyle());
    Theme::setSpec(Theme::defaultSpec());
    Theme::apply(app);
    int failures = 0;
    const auto expect = [&failures](bool ok, const char *message, const QString &detail = QString()) {
        printf("%s %s%s\n", ok ? "PASS" : "FAIL", message,
               detail.isEmpty() ? "" : qPrintable(QStringLiteral("  [") + detail + QLatin1Char(']')));
        if (!ok) ++failures;
    };

    QTemporaryDir scratch(QDir::current().filePath(QStringLiteral(".files-rows-XXXXXX")));
    if (!scratch.isValid()) return 1;
    const QString mods = scratch.path() + QStringLiteral("/mods");
    QDir().mkpath(mods);

    InstanceFilesPage page;
    page.setCanToggle(true);
    page.setCanDelete(true);
    page.resize(900, 620);
    page.setDirectory(mods);
    page.refresh();
    page.show();
    app.processEvents();
    const int emptyChildren = static_cast<int>(page.findChildren<QWidget *>().size());

    for (int i = 0; i < 60; ++i) {
        uiMkFile(mods + QStringLiteral("/mod-%1.jar").arg(i, 2, 10, QLatin1Char('0')));
    }
    QListWidget *list = page.list();
    QWidget *viewport = list->viewport();
    page.refresh();
    app.processEvents();

    // ---- 守卫 1：60 行不建 60 套控件 ----
    const int fullChildren = static_cast<int>(page.findChildren<QWidget *>().size());
    expect(list->count() == 60, "fixture lists 60 mods", QString::number(list->count()));
    expect(fullChildren - emptyChildren < 10 && viewport->findChildren<QWidget *>().size() < 10,
           "60 rows add no per-row child widgets (rows are painted by the delegate)",
           QStringLiteral("空页 %1 / 60 行 %2 / 视口 %3")
               .arg(emptyChildren)
               .arg(fullChildren)
               .arg(viewport->findChildren<QWidget *>().size()));

    // ---- 守卫 2：点开关 ⇒ 盘上真改名，那一行跟着翻 ----
    // 产品里 toggleRequested 由控制器改名再刷新；这里照同一个约定接一份最小的改名。
    QObject::connect(&page, &InstanceFilesPage::toggleRequested, &page, [&page](const QString &path) {
        const QString target = path.endsWith(QStringLiteral(".disabled"))
                                   ? path.chopped(int(sizeof(".disabled") - 1))
                                   : path + QStringLiteral(".disabled");
        QFile::rename(path, target);
        page.refresh();
    });
    const auto rowOf = [&page, list](const QString &fileName) {
        for (int row = 0; row < list->count(); ++row) {
            if (QFileInfo(uiItemPath(&page, row)).fileName() == fileName) return row;
        }
        return -1;
    };
    const QString jar = mods + QStringLiteral("/mod-30.jar");
    int row = rowOf(QStringLiteral("mod-30.jar"));
    const auto toggle = uiToggleAt(&page, row);
    expect(toggle != nullptr && toggle->isEnabled() && toggle->isChecked(),
           "enabled mod shows a switched-on toggle at the row end");

    QScrollBar *bar = list->verticalScrollBar();
    bar->setValue(bar->maximum() / 2);
    app.processEvents();
    const int scrollBefore = bar->value();
    if (toggle != nullptr) toggle->click();
    app.processEvents();
    row = rowOf(QStringLiteral("mod-30.jar.disabled"));
    expect(!QFileInfo::exists(jar) && QFileInfo::exists(jar + QStringLiteral(".disabled")),
           "clicking the toggle renames the file to .disabled on disk");
    expect(row >= 0 && list->item(row)->checkState() == Qt::Unchecked &&
               list->item(row)->data(InstanceFilesPage::disabledRole()).toBool(),
           "after refresh the row shows disabled (toggle off, disabled role set)");
    expect(page.list() == list && list->viewport() == viewport,
           "refresh replaces model data only: same list, same viewport");
    expect(qAbs(bar->value() - scrollBefore) <= list->sizeHintForRow(0),
           "scroll position does not jump after the refresh",
           QStringLiteral("%1 -> %2").arg(scrollBefore).arg(bar->value()));

    if (const auto back = uiToggleAt(&page, row)) back->click();
    app.processEvents();
    row = rowOf(QStringLiteral("mod-30.jar"));
    expect(QFileInfo::exists(jar) && row >= 0 && list->item(row)->checkState() == Qt::Checked,
           "clicking it again renames back and the toggle is on again");

    // ---- 读屏：名字和开关状态在条目上 ----
    expect(row >= 0 && list->item(row)->data(Qt::AccessibleTextRole).toString() == QStringLiteral("mod-30.jar") &&
               (list->item(row)->flags() & Qt::ItemIsUserCheckable),
           "screen readers get the name (AccessibleTextRole) and a checkable state");

    // ---- 空格不改盘（原来那套行控件也不响应空格切换）----
    list->setCurrentRow(row);
    list->setFocus();
    QKeyEvent space(QEvent::KeyPress, Qt::Key_Space, Qt::NoModifier, QStringLiteral(" "));
    QApplication::sendEvent(list, &space);
    QKeyEvent spaceUp(QEvent::KeyRelease, Qt::Key_Space, Qt::NoModifier, QStringLiteral(" "));
    QApplication::sendEvent(list, &spaceUp);
    app.processEvents();
    expect(QFileInfo::exists(jar), "Space on a focused row does not rename the file");

    // ---- U10M 那条路：选着一条**在视口下面看不见**的行、拨它的开关 ----
    // 原来 clickRowAction() 先 scrollToItem() 把那一行滚进来，刷新再按挪过的位置还原 ——
    // 滚动凭空往下跳了几行（全量 wtfml.ui 里 27 → 35）。这里要的是一个像素都不差。
    const auto topIdentity = [list]() {
        for (int r = 0; r < list->count(); ++r) {
            if (list->visualItemRect(list->item(r)).bottom() > 0)
                return InstanceFilesPage::identityPath(list->item(r)->data(InstanceFilesPage::pathRole()).toString());
        }
        return QString();
    };
    list->clearSelection();
    bar->setValue(bar->maximum() / 2);
    app.processEvents();
    const int midValue = bar->value();
    const QString topBefore = topIdentity();
    int below = -1;
    for (int r = 0; r < list->count(); ++r) {
        if (list->visualItemRect(list->item(r)).top() > viewport->height() + list->sizeHintForRow(0) * 3) {
            below = r;
            break;
        }
    }
    const QString belowJar = below >= 0 ? uiItemPath(&page, below) : QString();
    expect(below >= 0, "U10M path: a row well below the visible area exists", QString::number(below));
    if (below >= 0) {
        list->item(below)->setSelected(true);
        if (const auto offscreen = uiToggleAt(&page, below)) offscreen->click();
        QEventLoop settle;
        QTimer::singleShot(50, &settle, &QEventLoop::quit);
        settle.exec();
        app.processEvents();
        expect(QFileInfo::exists(belowJar + QStringLiteral(".disabled")),
               "U10M path: toggling an off-screen selected row still renames it on disk");
        expect(bar->value() == midValue && topIdentity() == topBefore,
               "U10M path: the visible stretch does not move (same scroll value, same top row)",
               QStringLiteral("%1 -> %2 / %3 -> %4").arg(midValue).arg(bar->value()).arg(topBefore, topIdentity()));
    }

    // ---- #70 第二批 ①：键盘走到的当前行露出行尾「详情」按钮，鼠标时不露 ----
    {
        page.setBatchMode(true);  // 「详情」按钮只在批量页上有
        QEventLoop rebuilt;
        QTimer::singleShot(80, &rebuilt, &QEventLoop::quit);
        rebuilt.exec();
        bar->setValue(0);
        list->scrollToTop();
        app.processEvents();
        list->clearSelection();
        list->setCurrentRow(0, QItemSelectionModel::NoUpdate);
        page.activateWindow();
        list->setFocus(Qt::OtherFocusReason);
        app.processEvents();
        const QRect firstRow = list->visualItemRect(list->item(0));
        const auto rowImage = [list, firstRow]() { return list->viewport()->grab(firstRow).toImage(); };
        // 鼠标按一下（落在不吃事件的页面本身上）：把"最后一次输入是键盘"摘掉。
        const QPoint nowhere(2, 2);
        QMouseEvent mouseDown(QEvent::MouseButtonPress, nowhere, page.mapToGlobal(nowhere), Qt::LeftButton,
                              Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(&page, &mouseDown);
        app.processEvents();
        const QImage mouseMode = rowImage();
        QKeyEvent keyDown(QEvent::KeyPress, Qt::Key_F13, Qt::NoModifier);
        QApplication::sendEvent(list, &keyDown);
        app.processEvents();
        const QImage keyboardMode = rowImage();
        expect(list->property("wtfmlKeyboardFocus").toBool() && keyboardMode != mouseMode,
               "keyboard-current row shows its end-of-row Details button (pixels differ from mouse mode)");
        QApplication::sendEvent(&page, &mouseDown);
        app.processEvents();
        expect(!list->property("wtfmlKeyboardFocus").toBool() && rowImage() == mouseMode,
               "a mouse press hides it again (back to the mouse-mode pixels)");
    }

    // ---- 守卫：行提示走自绘磨砂提示，屏幕上不出系统 QTipLabel（R6）----
    {
        const QRect firstRow = list->visualItemRect(list->item(0));
        const auto systemTipShown = [] {
            if (QToolTip::isVisible()) return true;
            for (QWidget *top : QApplication::topLevelWidgets()) {
                const bool isTip = QLatin1String(top->metaObject()->className()) == QLatin1String("QTipLabel");
                if (top->isVisible() && isTip) {
                    return true;
                }
            }
            return false;
        };
        // 扫行尾：开关、删除等按钮由代理的 helpEvent 出提示。
        bool anyPopup = false;
        bool anySystem = false;
        for (int x = firstRow.right() - 200; x < firstRow.right(); x += 4) {
            Popups::hideTooltip();
            QToolTip::hideText();
            const QPoint pos(x, firstRow.center().y());
            QHelpEvent help(QEvent::ToolTip, pos, viewport->mapToGlobal(pos));
            // 直接叫代理：全局驱动见到条目有提示会先接走事件，不会走到这里。
            list->itemDelegate()->helpEvent(&help, list, QStyleOptionViewItem(),
                                            list->indexFromItem(list->item(0)));
            anyPopup |= Popups::tooltipVisible();
            anySystem |= systemTipShown();
        }
        expect(anyPopup && !anySystem, "row tooltips use Popups (no system QTipLabel on screen)",
               QStringLiteral("popups=%1 system=%2").arg(anyPopup).arg(anySystem));
        Popups::hideTooltip();
        QToolTip::hideText();
    }

    // ---- 守卫：#525 R2 纯图标 autoRaise QToolButton 的 sizeHint 不受全局样式 padding 漂移 ----
    // 改前基线（77590b05，无 .QToolButton[autoRaise="true"] QSS）：
    //   m_buttonProbe（20×20 图标）= 28×27，instanceHeaderFolder（18×18 图标）= 26×25。
    // 任一处 padding 改动若把它们撑大，模组列表行尾列和实例页眉就会整体移位。
    {
        constexpr QSize kExpectedRowProbeHint(28, 27);
        constexpr QSize kExpectedHeaderFolderHint(26, 25);
        QToolButton *probe = nullptr;
        for (auto *btn : page.findChildren<QToolButton *>(QString(), Qt::FindDirectChildrenOnly)) {
            if (btn->autoRaise() && !btn->isVisible()) {
                probe = btn;
                break;
            }
        }
        const QSize probeHint = probe != nullptr ? probe->sizeHint() : QSize();
        const QSize rowDeleteSize = page.rowActionRect(0, InstanceFilesPage::RowAction::Delete).size();
        expect(probe != nullptr && probeHint == kExpectedRowProbeHint && rowDeleteSize == kExpectedRowProbeHint,
               "m_buttonProbe sizeHint matches 77590b05 baseline (28x27)",
               QStringLiteral("probe=%1x%2 rowRect=%3x%4")
                   .arg(probeHint.width())
                   .arg(probeHint.height())
                   .arg(rowDeleteSize.width())
                   .arg(rowDeleteSize.height()));

        InstanceSettingsDialog::GlobalValues global;
        InstanceSettingsDialog dialog(QStringLiteral("1.20.1"), QStringLiteral("1.20.1-Forge"),
                                      InstanceSettingsDialog::Override(), global, QStringList(), false);
        dialog.resize(900, 620);
        dialog.show();
        app.processEvents();
        auto *folder = dialog.findChild<QToolButton *>(QStringLiteral("instanceHeaderFolder"));
        const QSize folderHint = folder != nullptr ? folder->sizeHint() : QSize();
        expect(folder != nullptr && folderHint == kExpectedHeaderFolderHint,
               "instanceHeaderFolder sizeHint matches 77590b05 baseline (26x25)",
               QStringLiteral("folder=%1x%2").arg(folderHint.width()).arg(folderHint.height()));
    }


    // ---- 更新箭头（#352）：命中区域、悬停提示、左键只更新这一条、右键看更新日志 ----
    {
        QTemporaryDir arrowScratch(QDir::current().filePath(QStringLiteral(".files-arrow-XXXXXX")));
        expect(arrowScratch.isValid(), "arrow fixture dir is created");
        const QString arrowMods = arrowScratch.path() + QStringLiteral("/mods");
        const QString longName = QStringLiteral("a-very-long-mod-name-that-cannot-fit-in-a-narrow-name-column-1.0.0.jar");
        for (const QString &name : {QStringLiteral("both.jar"), QStringLiteral("modrinth.jar"),
                                    QStringLiteral("none.jar"), QStringLiteral("current.jar"), longName}) {
            uiMkFile(arrowMods + QLatin1Char('/') + name);
        }
        const auto arrowPath = [&arrowMods](const QString &name) { return arrowMods + QLatin1Char('/') + name; };

        QMainWindow hostWindow;
        auto *anchor = new QWidget(&hostWindow);
        hostWindow.setCentralWidget(anchor);
        auto *host = new OverlayHost(anchor, &hostWindow);
        hostWindow.resize(900, 620);
        hostWindow.show();
        host->setGeometry(0, 0, 900, 620);
        host->show();  // 覆盖层平时藏着；页挂在它底下要它露着才有几何
        auto *arrowPage = new InstanceFilesPage(host);
        arrowPage->setBatchMode(true);
        arrowPage->resize(900, 560);
        arrowPage->setDirectory(arrowMods);
        arrowPage->show();

        const QString modrinthUrl = QStringLiteral("https://modrinth.com/mod/l6YH9Als/changelog?g=26.2");
        const QString curseforgeUrl = QStringLiteral("https://www.curseforge.com/minecraft/mc-mods/sodium/files");
        QHash<QString, UpdateArrowInfo> info;
        info.insert(arrowPath(QStringLiteral("both.jar")),
                    {QStringLiteral("0.5.0"), QStringLiteral("14 天前"), QStringLiteral("0.6.0"),
                     QStringLiteral("2 小时前"), modrinthUrl, curseforgeUrl});
        info.insert(arrowPath(QStringLiteral("modrinth.jar")),
                    {QStringLiteral("1.0"), QString(), QStringLiteral("1.1"), QString(), modrinthUrl, QString()});
        info.insert(arrowPath(QStringLiteral("none.jar")),
                    {QStringLiteral("2.0"), QStringLiteral("3 个月前"), QStringLiteral("2.1"),
                     QStringLiteral("5 分钟前"), QString(), QString()});
        info.insert(arrowPath(longName), {QStringLiteral("3.0"), QString(), QStringLiteral("3.1"), QString(),
                                          QString(), curseforgeUrl});
        arrowPage->setUpdateResult({arrowPath(QStringLiteral("both.jar")), arrowPath(QStringLiteral("modrinth.jar")),
                                    arrowPath(QStringLiteral("none.jar")), arrowPath(longName)},
                                   true, info);
        arrowPage->refresh();
        app.processEvents();

        QListWidget *arrowList = arrowPage->list();
        const auto arrowRow = [&](const QString &name) {
            for (int row = 0; row < arrowList->count(); ++row)
                if (QFileInfo(uiItemPath(arrowPage, row)).fileName() == name) return row;
            return -1;
        };
        const int bothRow = arrowRow(QStringLiteral("both.jar"));
        const int modrinthRow = arrowRow(QStringLiteral("modrinth.jar"));
        const int noneRow = arrowRow(QStringLiteral("none.jar"));
        const int currentRow = arrowRow(QStringLiteral("current.jar"));
        const int longRow = arrowRow(longName);
        expect(bothRow >= 0 && modrinthRow >= 0 && noneRow >= 0 && currentRow >= 0 && longRow >= 0,
               "arrow fixture lists five rows",
               QStringLiteral("viewport %1x%2").arg(arrowList->viewport()->width()).arg(arrowList->viewport()->height()));

        // ① 命中区域：可更新的行有、紧跟名字、落在名字那一格里；不可更新的行没有。
        using Action = InstanceFilesPage::RowAction;
        const QRect bothMark = arrowPage->rowActionRect(bothRow, Action::Update);
        const InstanceFilesPage::RowGeometry bothGeometry = arrowPage->rowGeometry(bothRow);
        const auto insideNameCell = [](const QRect &mark, const QRect &name) {
            return !mark.isNull() && mark.left() >= name.left() && mark.right() <= name.right();
        };
        expect(insideNameCell(bothMark, bothGeometry.name) && bothMark.left() > bothGeometry.name.left(),
               "update arrow sits inside the name cell after the name");
        expect(arrowPage->rowActionRect(currentRow, Action::Update).isNull() &&
                   !arrowPage->rowActionEnabled(currentRow, Action::Update),
               "an up-to-date row has no update arrow");
        expect(arrowPage->rowActionToolTip(currentRow, Action::Update).isEmpty(),
               "an up-to-date row has no arrow tooltip");

        // 名字被省略号截断时：把页收窄到装不下长名字，箭头仍在名字那一格内、不压到行尾那几格。
        arrowPage->resize(420, 560);
        app.processEvents();
        arrowPage->refresh();
        app.processEvents();
        arrowPage->grab();  // 画一遍，名字那一格才记得有没有收省略号
        const QRect longMark = arrowPage->rowActionRect(longRow, Action::Update);
        const InstanceFilesPage::RowGeometry longGeometry = arrowPage->rowGeometry(longRow);
        expect(arrowPage->rowNameElided(longRow) && insideNameCell(longMark, longGeometry.name),
               "elided name still gets an in-cell update arrow",
               QStringLiteral("elided=%1 mark=%2,%3 name=%4,%5+%6")
                   .arg(arrowPage->rowNameElided(longRow))
                   .arg(longMark.left())
                   .arg(longMark.right())
                   .arg(longGeometry.name.left())
                   .arg(longGeometry.name.right())
                   .arg(longGeometry.name.width()));
        expect(!longGeometry.detail.isNull() && longMark.right() < longGeometry.detail.left() && longMark.right() <= longGeometry.name.right(),
               "elided arrow does not overlap the row-end cells");
        arrowPage->resize(900, 560);
        app.processEvents();
        arrowPage->refresh();
        app.processEvents();

        // 回归（用户实测箭头压住文件名末尾）：箭头左边界必须在文字右边界右边 6px 以上，而且命中矩形就是画出来的那个。
        // 文字宽度用和画笔同一个设备（视口）的度量算；画过之后命中矩形取自画的时候量到的边界。
        {
            const QFontMetrics deviceMetrics(arrowList->font(), arrowList->viewport());
            for (const QString &rowName : {QStringLiteral("both.jar"), QStringLiteral("none.jar"), longName}) {
                const int row = arrowRow(rowName);
                const QRect before = arrowPage->rowActionRect(row, Action::Update);
                arrowPage->grab();
                const QRect after = arrowPage->rowActionRect(row, Action::Update);
                const QRect nameCell = arrowPage->rowGeometry(row).name;
                const QString shown = deviceMetrics.elidedText(
                    rowName, Qt::ElideMiddle, qMax(0, nameCell.width() - InstanceFilesPage::updateMarkSpace(deviceMetrics)));
                const int textRight = nameCell.left() + deviceMetrics.horizontalAdvance(shown) - 1;
                const QRect glyph = InstanceFilesPage::updateGlyphRect(after);
                const int spaceWidth = deviceMetrics.horizontalAdvance(QLatin1Char(' '));
                const int hitPad = (after.width() - glyph.width()) / 2;
                const int expectedLeft = qMin(textRight + 1 + spaceWidth, nameCell.right() + 1 - hitPad - glyph.width());
                expect(glyph.left() >= expectedLeft - 1 && glyph.left() > textRight && after.right() <= nameCell.right(),
                       "update arrow sits right of the drawn text without overlap and inside the name cell",
                       QStringLiteral("%1 left=%2 need>=%3 right=%4 cellRight=%5")
                           .arg(rowName).arg(glyph.left()).arg(expectedLeft).arg(after.right()).arg(nameCell.right()));
                // 箭头和名字字体一样大：可见高度不超过字高，也不比中文字矮（同一套设备度量量出来的墨迹高度）。
                const int charInk = deviceMetrics.tightBoundingRect(QStringLiteral("字")).height();
                expect(glyph.height() <= deviceMetrics.height() && glyph.height() == charInk && glyph.width() == glyph.height(),
                       "update arrow is as tall as a CJK character of the name font",
                       QStringLiteral("%1 glyph=%2x%3 charInk=%4 fontHeight=%5")
                           .arg(rowName).arg(glyph.width()).arg(glyph.height()).arg(charInk).arg(deviceMetrics.height()));
                // 间距约一个空格宽（不超过两个），不是原来写死的 6px。
                expect(glyph.left() - textRight - 1 <= 2 * spaceWidth + 1 || glyph.left() == nameCell.right() + 1 - hitPad - glyph.width(),
                       "gap between text and update arrow is about one space",
                       QStringLiteral("%1 gap=%2 space=%3").arg(rowName).arg(glyph.left() - textRight - 1).arg(spaceWidth));
                expect(before == after, "hit rect before and after painting is the same rect",
                       QStringLiteral("%1 before=%2,%3 after=%4,%5").arg(rowName).arg(before.left()).arg(before.top())
                           .arg(after.left()).arg(after.top()));
            }
        }

        // ② 悬停：光标变手形，提示三行 / 只有前两行 / 没有括号那一段。
        QWidget *arrowViewport = arrowList->viewport();
        const auto sendMouse = [&](QEvent::Type type, const QPoint &pos, Qt::MouseButton button,
                                   Qt::MouseButtons buttons) {
            QMouseEvent event(type, pos, arrowViewport->mapToGlobal(pos), button, buttons, Qt::NoModifier);
            QApplication::sendEvent(arrowViewport, &event);
        };
        const QPoint bothCenter = arrowPage->rowActionRect(arrowRow(QStringLiteral("both.jar")), Action::Update).center();
        sendMouse(QEvent::MouseMove, bothCenter, Qt::NoButton, Qt::NoButton);
        expect(arrowViewport->cursor().shape() == Qt::ArrowCursor,
               "hovering the arrow keeps the arrow cursor (#324: no hand cursor)");
        expect(arrowList->item(bothRow)->toolTip().isEmpty(),
               "row items carry no ToolTipRole, so the global tooltip driver cannot shadow cell tips");
        expect(arrowPage->rowActionToolTip(bothRow, Action::Update) ==
                   QStringLiteral("当前版本：0.5.0（14 天前）\n最新版本：0.6.0（2 小时前）\n单击以更新，右键查看更新日志。"),
               "two sources: three-line tooltip with relative times",
               arrowPage->rowActionToolTip(bothRow, Action::Update));
        expect(arrowPage->rowActionToolTip(modrinthRow, Action::Update) ==
                   QStringLiteral("当前版本：1.0\n最新版本：1.1\n单击以更新，右键查看更新日志。"),
               "missing times drop the parenthesis part",
               arrowPage->rowActionToolTip(modrinthRow, Action::Update));
        expect(arrowPage->rowActionToolTip(noneRow, Action::Update) ==
                   QStringLiteral("当前版本：2.0（3 个月前）\n最新版本：2.1（5 分钟前）\n单击以更新。"),
               "no source: tooltip ends with the click-to-update line only",
               arrowPage->rowActionToolTip(noneRow, Action::Update));

        // ③ 左键：只发这一条路径的更新请求，不改选中、不开详情。
        QStringList updateRequests;
        int detailRequests = 0;
        QStringList changelogUrls;
        QObject::connect(arrowPage, &InstanceFilesPage::batchUpdateRequested, arrowPage,
                         [&updateRequests](const QStringList &paths) { updateRequests.append(paths.join(QLatin1Char('|'))); });
        QObject::connect(arrowPage, &InstanceFilesPage::detailRequested, arrowPage,
                         [&detailRequests](const QString &) { ++detailRequests; });
        QObject::connect(arrowPage, &InstanceFilesPage::updateChangelogRequested, arrowPage,
                         [&changelogUrls](const QString &url) { changelogUrls.append(url); });
        arrowList->item(currentRow)->setSelected(true);
        app.processEvents();
        const auto selectedRows = [&arrowList]() {
            QStringList names;
            for (const QListWidgetItem *item : arrowList->selectedItems())
                names.append(QFileInfo(item->data(InstanceFilesPage::pathRole()).toString()).fileName());
            names.sort();
            return names.join(QLatin1Char(','));
        };
        const QString selectionBefore = selectedRows();
        expect(arrowPage->clickRowAction(bothRow, Action::Update), "left-clicking the arrow is accepted");
        expect(updateRequests == QStringList{arrowPath(QStringLiteral("both.jar"))},
               "left click requests an update of that single path", updateRequests.join(QStringLiteral(" ; ")));
        expect(selectedRows() == selectionBefore && detailRequests == 0,
               "left click on the arrow leaves selection and detail untouched", selectedRows());

        // ④ 右键：两边来源 → 弹框选；一边 → 直接开；没有 → 不响应。右键都不改选中。
        const auto rightClickArrow = [&](int row) {
            const QPoint pos = arrowPage->rowActionRect(row, Action::Update).center();
            sendMouse(QEvent::MouseButtonPress, pos, Qt::RightButton, Qt::RightButton);
            sendMouse(QEvent::MouseButtonRelease, pos, Qt::RightButton, Qt::NoButton);
        };
        QString promptTitle, promptText, promptButtons;
        const auto answerPrompt = [&](int index) {
            QTimer::singleShot(0, host, [&, index] {
                auto *box = host->findChild<InlineMessageBox *>();
                if (box == nullptr) return;
                if (auto *title = box->findChild<QLabel *>(InlineMessageBox::titleLabelName())) promptTitle = title->text();
                if (auto *text = box->findChild<QLabel *>(InlineMessageBox::textLabelName())) promptText = text->text();
                QStringList labels;
                for (int i = 0; i < 3; ++i)
                    if (auto *button = box->findChild<QPushButton *>(InlineMessageBox::buttonName(i)))
                        labels.append(button->text());
                promptButtons = labels.join(QLatin1Char('|'));
                if (auto *button = box->findChild<QPushButton *>(InlineMessageBox::buttonName(index))) button->click();
                else box->close();
            });
        };
        answerPrompt(1);  // CurseForge
        rightClickArrow(bothRow);
        expect(promptTitle == QStringLiteral("查看更新日志") &&
                   promptText == QStringLiteral("要在哪个网站上查看更新日志？") &&
                   promptButtons == QStringLiteral("Modrinth|CurseForge|取消"),
               "two sources: right click asks which site", promptTitle + QLatin1Char('/') + promptText + QLatin1Char('/') + promptButtons);
        expect(changelogUrls == QStringList{curseforgeUrl}, "choosing CurseForge opens the CurseForge page",
               changelogUrls.join(QStringLiteral(" ; ")));
        changelogUrls.clear();
        answerPrompt(0);  // Modrinth
        rightClickArrow(bothRow);
        expect(changelogUrls == QStringList{modrinthUrl}, "choosing Modrinth opens the Modrinth changelog",
               changelogUrls.join(QStringLiteral(" ; ")));
        changelogUrls.clear();
        answerPrompt(2);  // 取消
        rightClickArrow(bothRow);
        expect(changelogUrls.isEmpty(), "cancel opens nothing");
        rightClickArrow(modrinthRow);
        expect(changelogUrls == QStringList{modrinthUrl} && host->findChild<InlineMessageBox *>() == nullptr,
               "one source: opens it directly without asking", changelogUrls.join(QStringLiteral(" ; ")));
        changelogUrls.clear();
        rightClickArrow(noneRow);
        expect(changelogUrls.isEmpty() && host->findChild<InlineMessageBox *>() == nullptr,
               "no source: right click does nothing");
        expect(selectedRows() == selectionBefore && detailRequests == 0 && updateRequests.size() == 1,
               "right clicks on the arrow change neither selection nor update requests", selectedRows());
        delete arrowPage;
    }

    printf("%s files-rows: %d failure(s)\n", failures == 0 ? "PASS" : "FAIL", failures);
    return failures == 0 ? 0 : 1;
}
