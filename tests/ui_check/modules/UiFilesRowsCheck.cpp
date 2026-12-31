// 实例设置文件页的行是**代理画的**（步骤 139）：一页 60 条不该冒出 60 套行控件，
// 点行尾那颗开关要真把盘上的文件改名，刷新只换模型数据、视图和滚动位置都不动。
#include "Support.hpp"
#include "UiInstanceFilesTestHelpers.hpp"

#include "Popups.hpp"
#include "OverlayHost.hpp"
#include "VersionIcons.hpp"

#include <QCryptographicHash>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QHelpEvent>
#include <QImage>
#include <QKeyEvent>
#include <QMainWindow>
#include <QMouseEvent>
#include <QPainter>
#include <QScrollBar>
#include <QSettings>
#include <QTemporaryDir>
#include <QToolButton>
#include <cmath>

int UiFilesRowsCheck(QApplication &app) {
    app.setStyle(Theme::createStyle());
    Theme::setSpec(Theme::defaultSpec());
    Theme::apply(app);
    int failures = 0;
    const auto expect = [&failures](bool ok, const char *message, const QString &detail = QString()) {
        printf("%s %s%s\n", ok ? "PASS" : "FAIL", message,
               detail.isEmpty() ? "" : qUtf8Printable(QStringLiteral("  [") + detail + QLatin1Char(']')));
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
    const bool wasAnim = Anim::enabled();
    Anim::setEnabled(true);
    if (toggle != nullptr) toggle->click();
    app.processEvents();
    row = rowOf(QStringLiteral("mod-30.jar.disabled"));
    // 开关滑过去的途中再来一次重列（目录监视、图标回来都会触发）：接着放，不断、不重播。
    SwitchMotion *motion = switchMotionOf(&page);
    expect(motion != nullptr && motion->sliding() && !motion->on() && motion->position() > 0.0,
           "the painted switch starts sliding from on to off after the rename");
    if (motion != nullptr) {
        QElapsedTimer clock;
        clock.start();
        while (motion->position() > 0.6 && clock.elapsed() < 1000) QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
        const qreal before = motion->position();
        page.refresh();
        const qreal after = motion->position();
        qreal highest = after;
        while (motion->sliding() && clock.elapsed() < 2000) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
            highest = qMax(highest, motion->position());
        }
        expect(before > 0.0 && before < 1.0 && qAbs(after - before) < 0.05 && highest <= before + 0.05 && motion->position() == 0.0,
               "a refresh halfway neither interrupts nor replays the slide",
               QStringLiteral("%1 -> %2, highest %3").arg(before).arg(after).arg(highest));
        page.refresh();
        app.processEvents();
        expect(!motion->sliding() && motion->position() == 0.0, "a later refresh does not play the slide again");
    }
    Anim::setEnabled(wasAnim);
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

        // 回归：更新箭头悬停底必须是圆角（四个顶角像素保持行底色/透明），不是 QToolButton 半径溢出退化成的方底。
        {
            const Theme::Spec prevTheme = Theme::current();
            Theme::setSpec(Theme::presetSpec(QStringLiteral("dark")));
            Theme::apply(app);
            app.processEvents();
            const QRect rowRect = arrowList->visualItemRect(arrowList->item(bothRow));
            const QRect markRect = arrowPage->rowActionRect(bothRow, Action::Update);
            const auto renderArrowRow = [&](qreal dpr) {
                QImage img(QSize(qRound(rowRect.width() * dpr), qRound(rowRect.height() * dpr)),
                           QImage::Format_ARGB32_Premultiplied);
                img.setDevicePixelRatio(dpr);
                img.fill(Theme::tokens().page);
                QPainter p(&img);
                p.translate(-rowRect.topLeft());
                QStyleOptionViewItem opt;
                opt.initFrom(arrowList);
                opt.rect = rowRect;
                opt.font = arrowList->font();
                opt.palette = arrowList->palette();
                arrowList->itemDelegate()->paint(&p, opt, arrowList->indexFromItem(arrowList->item(bothRow)));
                return img.convertToFormat(QImage::Format_ARGB32);
            };
            const auto maxRgbDiff = [](QRgb a, QRgb b) {
                return qMax(qAbs(qRed(a) - qRed(b)), qMax(qAbs(qGreen(a) - qGreen(b)), qAbs(qBlue(a) - qBlue(b))));
            };
            for (const qreal dpr : {1.0, 1.25}) {
                // 先悬停在同一行名字上（行有悬停底、箭头无悬停底），再悬停在箭头上。
                sendMouse(QEvent::MouseMove, arrowPage->rowGeometry(bothRow).name.topLeft() + QPoint(2, 2),
                          Qt::NoButton, Qt::NoButton);
                const QImage restImg = renderArrowRow(dpr);
                sendMouse(QEvent::MouseMove, markRect.center(), Qt::NoButton, Qt::NoButton);
                const QImage hovImg = renderArrowRow(dpr);

                const QRect rel = markRect.translated(-rowRect.topLeft());
                const int x0 = qBound(0, qRound(rel.left() * dpr), restImg.width() - 1);
                const int y0 = qBound(0, qRound(rel.top() * dpr), restImg.height() - 1);
                const int x1 = qBound(0, qRound((rel.right() + 1) * dpr) - 1, restImg.width() - 1);
                const int y1 = qBound(0, qRound((rel.bottom() + 1) * dpr) - 1, restImg.height() - 1);
                const int xm = (x0 + x1) / 2;
                const int ym = (y0 + y1) / 2;

                // 四条直边中点处有悬停底色差，四个极端角像素必须保持与行底一致（无方角填色）。
                const int edgeDiff = qMax(
                    qMax(maxRgbDiff(restImg.pixel(xm, y0 + 1), hovImg.pixel(xm, y0 + 1)),
                         maxRgbDiff(restImg.pixel(xm, y1 - 1), hovImg.pixel(xm, y1 - 1))),
                    qMax(maxRgbDiff(restImg.pixel(x0 + 1, ym), hovImg.pixel(x0 + 1, ym)),
                         maxRgbDiff(restImg.pixel(x1 - 1, ym), hovImg.pixel(x1 - 1, ym))));
                const int cornerDiff = qMax(
                    qMax(maxRgbDiff(restImg.pixel(x0, y0), hovImg.pixel(x0, y0)),
                         maxRgbDiff(restImg.pixel(x1, y0), hovImg.pixel(x1, y0))),
                    qMax(maxRgbDiff(restImg.pixel(x0, y1), hovImg.pixel(x0, y1)),
                         maxRgbDiff(restImg.pixel(x1, y1), hovImg.pixel(x1, y1))));
                expect(edgeDiff >= 6 && cornerDiff <= 2,
                       "update arrow hover background has rounded corners (corners stay at row background)",
                       QStringLiteral("dpr=%1 box=%2x%3 edgeDiff=%4 cornerDiff=%5")
                           .arg(dpr).arg(markRect.width()).arg(markRect.height()).arg(edgeDiff).arg(cornerDiff));
            }
            Theme::setSpec(prevTheme);
            Theme::apply(app);
            app.processEvents();
            sendMouse(QEvent::MouseMove, bothCenter, Qt::NoButton, Qt::NoButton);
        }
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

    // ---- 回归：模组行尾删除钮悬停照常出底、变红，且在 1.0/1.25/1.5 缩放下图标零位移并严格居中于悬停底 ----
    {
        Theme::setSpec(Theme::presetSpec(QStringLiteral("dark")));
        Theme::apply(app);
        page.setBatchMode(true);
        const QString path0 = list->item(0)->data(InstanceFilesPage::pathRole()).toString();
        page.setResourceForPath(path0, QStringLiteral("Sodium"));
        app.processEvents();

        const QIcon quietDelete = VersionIcons::actionIcon(VersionIcons::Action::QuietDelete);
        const QRect rowRect = list->visualItemRect(list->item(0));
        const QRect delRect = page.rowActionRect(0, InstanceFilesPage::RowAction::Delete);
        const QRect detRect = page.rowActionRect(0, InstanceFilesPage::RowAction::Detail);

        const auto hoverAt = [&](const QPoint &pos) {
            QMouseEvent move(QEvent::MouseMove, QPointF(pos), QPointF(viewport->mapToGlobal(pos)), Qt::NoButton,
                             Qt::NoButton, Qt::NoModifier);
            QApplication::sendEvent(viewport, &move);
        };
        const auto renderRow = [&](qreal dpr) {
            const int w = qRound(rowRect.width() * dpr);
            const int h = qRound(rowRect.height() * dpr);
            QImage canvas(QSize(w, h), QImage::Format_ARGB32_Premultiplied);
            canvas.setDevicePixelRatio(dpr);
            canvas.fill(Theme::tokens().page);
            QPainter p(&canvas);
            p.translate(-rowRect.topLeft());
            QStyleOptionViewItem opt;
            opt.initFrom(list);
            opt.rect = rowRect;
            opt.font = list->font();
            opt.palette = list->palette();
            list->itemDelegate()->paint(&p, opt, list->indexFromItem(list->item(0)));
            return canvas.convertToFormat(QImage::Format_ARGB32);
        };

        struct Metrics {
            int x0 = 999999, x1 = -1, y0 = 999999, y1 = -1;
            double cx = 0.0, cy = 0.0;
            int maxRedExcess = 0;
        };
        const auto measureIcon = [](const QImage &img, const QRect &pixBox, const QColor &bg) {
            Metrics m;
            double sum = 0.0;
            for (int y = pixBox.top(); y <= pixBox.bottom(); ++y) {
                for (int x = pixBox.left(); x <= pixBox.right(); ++x) {
                    const QRgb px = img.pixel(x, y);
                    const double dr = qRed(px) - bg.red();
                    const double dg = qGreen(px) - bg.green();
                    const double db = qBlue(px) - bg.blue();
                    const double dist = std::sqrt(dr * dr + dg * dg + db * db);
                    if (dist > 30.0) {
                        m.x0 = qMin(m.x0, x);
                        m.x1 = qMax(m.x1, x);
                        m.y0 = qMin(m.y0, y);
                        m.y1 = qMax(m.y1, y);
                        sum += dist;
                        m.cx += x * dist;
                        m.cy += y * dist;
                        m.maxRedExcess = qMax(m.maxRedExcess, qRed(px) - qMax(qGreen(px), qBlue(px)));
                    }
                }
            }
            if (sum > 0.0) {
                m.cx /= sum;
                m.cy /= sum;
            }
            return m;
        };

        for (const qreal dpr : {1.0, 1.25, 1.5}) {
            // ① ActionIconEngine::scaledPixmap 返回同物理尺寸、同 DPR、同 alpha 遮罩的 Normal / Active 图。
            const QPixmap pmNorm = quietDelete.pixmap(QSize(20, 20), dpr, QIcon::Normal, QIcon::Off);
            const QPixmap pmAct = quietDelete.pixmap(QSize(20, 20), dpr, QIcon::Active, QIcon::Off);
            const int expectSide = qRound(20.0 * dpr);
            const QImage imgN = pmNorm.toImage().convertToFormat(QImage::Format_ARGB32);
            const QImage imgA = pmAct.toImage().convertToFormat(QImage::Format_ARGB32);
            int alphaMismatches = 0;
            if (imgN.size() == imgA.size()) {
                for (int y = 0; y < imgN.height(); ++y)
                    for (int x = 0; x < imgN.width(); ++x)
                        if (qAbs(qAlpha(imgN.pixel(x, y)) - qAlpha(imgA.pixel(x, y))) > 1) ++alphaMismatches;
            }
            expect(pmNorm.size() == QSize(expectSide, expectSide) && pmAct.size() == QSize(expectSide, expectSide) &&
                       qFuzzyCompare(pmNorm.devicePixelRatio(), dpr) && qFuzzyCompare(pmAct.devicePixelRatio(), dpr) &&
                       alphaMismatches == 0,
                   "QuietDelete scaledPixmap matches size, dpr, and alpha mask across Normal/Active",
                   QStringLiteral("dpr=%1 norm=%2x%3 act=%4x%5 mismatch=%6")
                       .arg(dpr).arg(pmNorm.width()).arg(pmNorm.height())
                       .arg(pmAct.width()).arg(pmAct.height()).arg(alphaMismatches));

            // ② 真实代理渲染：静止（悬停行名）vs 悬停删除钮 vs 悬停详情钮。
            hoverAt(page.rowGeometry(0).name.center());
            const QImage restImg = renderRow(dpr);
            hoverAt(delRect.center());
            const QImage delImg = renderRow(dpr);
            hoverAt(detRect.center());
            const QImage detImg = renderRow(dpr);

            const auto toPixRect = [&](const QRect &r) {
                const QRect rel = r.translated(-rowRect.topLeft());
                return QRect(qMax(0, int(std::floor(rel.left() * dpr)) - 2),
                             qMax(0, int(std::floor(rel.top() * dpr)) - 2),
                             int(std::ceil(rel.width() * dpr)) + 4,
                             int(std::ceil(rel.height() * dpr)) + 4)
                    .intersected(restImg.rect());
            };
            const QRect delBox = toPixRect(delRect);
            const QRect detBox = toPixRect(detRect);

            // 找删除钮悬停底的物理外框（对比 delImg 与 restImg）。
            int px0 = 999999, px1 = -1, py0 = 999999, py1 = -1;
            for (int y = delBox.top(); y <= delBox.bottom(); ++y) {
                for (int x = delBox.left(); x <= delBox.right(); ++x) {
                    const QRgb a = restImg.pixel(x, y);
                    const QRgb b = delImg.pixel(x, y);
                    if (qAbs(qRed(b) - qRed(a)) > 3 || qAbs(qGreen(b) - qGreen(a)) > 3 ||
                        qAbs(qBlue(b) - qBlue(a)) > 3) {
                        px0 = qMin(px0, x);
                        px1 = qMax(px1, x);
                        py0 = qMin(py0, y);
                        py1 = qMax(py1, y);
                    }
                }
            }
            const QColor restBg = restImg.pixelColor(delBox.left(), delBox.top());
            // 取悬停底左缘中点（避开 8px 圆角切掉的四角，1.5× 下不会落在底外）。
            const QColor hoverBg = delImg.pixelColor(qMin(px0 + 3, delBox.right()), (py0 + py1) / 2);
            const Metrics delRest = measureIcon(restImg, delBox, restBg);
            const Metrics delHover = measureIcon(delImg, delBox, hoverBg);
            const Metrics detRest = measureIcon(restImg, detBox, restBg);
            const Metrics detHover = measureIcon(detImg, detBox, hoverBg);

            const bool pillShown = px1 > px0 && py1 > py0 && hoverBg != restBg;
            const bool turnsRed = delHover.maxRedExcess >= 40 && delRest.maxRedExcess < 15;
            const bool delStill = delRest.x0 == delHover.x0 && delRest.x1 == delHover.x1 &&
                                  delRest.y0 == delHover.y0 && delRest.y1 == delHover.y1 &&
                                  std::abs(delHover.cx - delRest.cx) < 0.08 &&
                                  std::abs(delHover.cy - delRest.cy) < 0.08;
            const bool detStill = detRest.x0 == detHover.x0 && detRest.x1 == detHover.x1 &&
                                  detRest.y0 == detHover.y0 && detRest.y1 == detHover.y1 &&
                                  std::abs(detHover.cx - detRest.cx) < 0.08 &&
                                  std::abs(detHover.cy - detRest.cy) < 0.08;
            const int leftGap = delHover.x0 - px0;
            const int rightGap = px1 - delHover.x1;
            const int topGap = delHover.y0 - py0;
            const int bottomGap = py1 - delHover.y1;
            const bool centeredInPill = qAbs(leftGap - rightGap) <= 1 && qAbs(topGap - bottomGap) <= 1;

            expect(pillShown && turnsRed && delStill && detStill && centeredInPill,
                   "delete hover shows pill, turns red, does not shift icon, and centers icon in pill",
                   QStringLiteral("dpr=%1 pill=%2 red=%3(%4) delDelta=(%5,%6) detDelta=(%7,%8) gaps=L%9/R%10/T%11/B%12")
                       .arg(dpr).arg(pillShown).arg(turnsRed).arg(delHover.maxRedExcess)
                       .arg(delHover.cx - delRest.cx, 0, 'f', 3).arg(delHover.cy - delRest.cy, 0, 'f', 3)
                       .arg(detHover.cx - detRest.cx, 0, 'f', 3).arg(detHover.cy - detRest.cy, 0, 'f', 3)
                       .arg(leftGap).arg(rightGap).arg(topGap).arg(bottomGap));
        }

        Theme::setSpec(Theme::defaultSpec());
        Theme::apply(app);
    }

    {
        const QString scope = scratch.path() + QStringLiteral("/alias-scope");
        const QString key = QStringLiteral("Resource/ModAliases/")
            + QString::fromLatin1(QCryptographicHash::hash(scope.toUtf8(), QCryptographicHash::Sha256).toHex());
        const QString folder = scratch.path() + QStringLiteral("/named-mods");
        QDir().mkpath(folder);
        const QString name = QStringLiteral("real.jar.disabled");
        uiMkFile(folder + QLatin1Char('/') + name);
        QSettings().setValue(key, QVariantMap{{QStringLiteral("real.jar"), QStringLiteral("My Label")}});
        InstanceFilesPage named;
        named.setModMenu(true);
        named.setModNamingScope(scope);
        named.setCanToggle(true);
        named.setDirectory(folder);
        named.refresh();
        named.setModDisplayName(folder + QLatin1Char('/') + name, QStringLiteral("Platform title"));
        named.setSearchText(QStringLiteral("My Label"));
        auto *row = named.list()->item(0);
        expect(row && row->data(Qt::AccessibleTextRole).toString().startsWith(QStringLiteral("My Label"))
                   && QFileInfo::exists(folder + QLatin1Char('/') + name),
               "Instance alias is searchable and takes precedence without renaming a disabled JAR");
        named.setSearchText(QStringLiteral("real.jar"));
        expect(named.list()->count() == 1, "Instance alias preserves filename search");
        named.setModNamingScope(scope + QStringLiteral("-other-instance"));
        expect(named.list()->item(0) &&
                   named.list()->item(0)->data(Qt::AccessibleTextRole).toString().startsWith(QStringLiteral("real.jar")),
               "Instance alias does not affect another instance");
        QSettings().remove(key);
    }
    printf("%s files-rows: %d failure(s)\n", failures == 0 ? "PASS" : "FAIL", failures);
    return failures == 0 ? 0 : 1;
}
