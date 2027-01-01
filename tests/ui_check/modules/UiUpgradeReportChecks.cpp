#include "Support.hpp"

#include "Animations.hpp"
#include "UpgradeReportDialog.hpp"
#include "operations/UpgradeReport.hpp"
#include <QComboBox>
#include <QScrollBar>

// UG7：兼容性报告弹窗 —— 分组、默认折叠、搜索、必要项计数（判断在 UpgradeReport）。
int UiUpgradeReportChecks(QApplication &app) {
    using UpgradeReport::Bucket;
    using UpgradeReport::Row;

    UpgradeReportDialog dialog;
    QList<Row> rows;
    rows.append({QStringLiteral("Fabric API"), QStringLiteral("与目标发行版一致"),
                 Bucket::Compatible, true});
    rows.append({QStringLiteral("Sodium"), QStringLiteral("本地声明明确排除目标版本"),
                 Bucket::Incompatible, true});
    rows.append({QStringLiteral("Forge Config API Port"),
                 QStringLiteral("建议替换为 26.3.1\n平台有适配版\n当前文件不支持\n范围 ~26.2"),
                 Bucket::Replaceable, true});
    rows.append({QStringLiteral("Legacy"), QStringLiteral("平台未找到目标发行版"),
                 Bucket::NoRelease, true});
    rows.append({QStringLiteral("Iris"), QStringLiteral("查询超时"), Bucket::Failed, false});
    rows.append({QStringLiteral("Mystery"), QStringLiteral("认不出"), Bucket::Unknown, false});
    rows.append({QStringLiteral("Cloth Config"), QStringLiteral("缺必要前置"),
                 Bucket::MissingDependency, true});
    dialog.setRows(rows);

    auto *tree = dialog.findChild<QTreeWidget *>(UpgradeReportDialog::treeName());
    check(tree != nullptr, "UG7 报告列表在");
    check(tree != nullptr && tree->topLevelItemCount() == 6,
          "UG7 默认只隐藏可直接使用项",
          tree != nullptr ? QString::number(tree->topLevelItemCount()) : QString());
    auto *replace = tree ? tree->topLevelItem(0) : nullptr;
    check(replace && replace->isExpanded() && replace->childCount() == 1 &&
              replace->text(0).contains(UpgradeReport::bucketTitle(Bucket::Replaceable)) &&
              replace->child(0)->text(1).contains("26.3.1"),
          "UG7 有适配版的项目默认展开，版本号可见");
    auto *summary = dialog.findChild<QLabel *>(UpgradeReportDialog::summaryName());
    check(summary != nullptr && summary->text().contains(QStringLiteral("尚有 3 项")) &&
              summary->text().contains(QStringLiteral("建议替换 1 项")),
          "UG7 摘要说出必要项里还有几项没处理",
          summary != nullptr ? summary->text() : QString());

    auto *show = dialog.findChild<QCheckBox *>(UpgradeReportDialog::showCompatibleName());
    check(show != nullptr, "UG7 「显示可直接使用的项目」勾选框在");
    auto *bucket = dialog.findChild<QComboBox *>(UpgradeReportDialog::bucketFilterName());
    if (!tree || !bucket) return 1;
    bucket->setCurrentIndex(bucket->findData(int(Bucket::Compatible)));
    check(tree->topLevelItemCount() == 1 && tree->topLevelItem(0)->isExpanded() &&
              tree->topLevelItem(0)->childCount() == 1, "UG7 单独筛选可直接使用项无需再勾选");
    bucket->setCurrentIndex(bucket->findData(int(Bucket::NoRelease)));
    check(tree->topLevelItemCount() == 1 && tree->topLevelItem(0)->childCount() == 1 &&
              tree->topLevelItem(0)->child(0)->text(0) == "Legacy",
          "UG7 未找到适配版单独筛选，不混入不兼容项");
    bucket->setCurrentIndex(0);
    if (show != nullptr) {
        show->setChecked(true);
    }
    check(tree != nullptr && tree->topLevelItemCount() == 7, "UG7 勾上之后七组都在");
    auto *first = tree != nullptr ? tree->topLevelItem(0) : nullptr;
    check(first != nullptr && first->text(0).contains(QStringLiteral("当前文件可直接使用 (1)")),
          "UG7 第一组是可直接使用项，标题带条数",
          first != nullptr ? first->text(0) : QString());

    auto *search = dialog.findChild<QLineEdit *>(UpgradeReportDialog::searchName());
    check(search != nullptr, "UG7 搜索框在");
    if (search != nullptr) {
        search->setText(QStringLiteral("26.3.1"));
        check(tree->topLevelItemCount() == 1 && tree->topLevelItem(0)->isExpanded() &&
                  tree->topLevelItem(0)->childCount() == 1 &&
                  tree->topLevelItem(0)->child(0)->text(0) == "Forge Config API Port",
              "UG7 按适配版本搜索并自动展开，隐藏空分组");
        search->setText(QStringLiteral("no-such-item"));
        check(!tree->topLevelItemCount() && summary && summary->text().contains("没有符合筛选条件的项目"),
              "UG7 无搜索结果时说明原因");
        search->setText(QStringLiteral("sod"));
    }
    int rowsShown = 0;
    if (tree != nullptr) {
        for (int i = 0; i < tree->topLevelItemCount(); ++i) {
            rowsShown += tree->topLevelItem(i)->childCount();
        }
    }
    check(rowsShown == 1, "UG7 搜索之后只剩 Sodium 那一条", QString::number(rowsShown));

    // ---- UG7b 自绘窄标题条（ChromeDialog）：系统标题栏收掉之后，标题 / 关闭得自己管 ----
    auto *strip = dialog.findChild<QWidget *>(ChromeDialog::titleStripName());
    auto *title = dialog.findChild<QLabel *>(ChromeDialog::titleLabelName());
    check(strip != nullptr && strip->height() == ChromeDialog::stripHeight() && strip->y() == 0,
          "UG7b 标题条贴在最上面、是窄的那一档",
          strip != nullptr ? QStringLiteral("y=%1 h=%2").arg(strip->y()).arg(strip->height()) : QString());
    check(title != nullptr && title->text() == dialog.windowTitle(), "UG7b 条上的字就是 windowTitle()",
          title != nullptr ? title->text() : QString());
    dialog.setWindowTitle(QStringLiteral("兼容性报告 · 测试"));
    check(title != nullptr && title->text() == QStringLiteral("兼容性报告 · 测试"), "UG7b 改了 windowTitle 条上跟着改");
    check(tree != nullptr && dialog.body()->isAncestorOf(tree), "UG7b 内容排在 body() 里（标题条下面）");
    auto *closeButton = dialog.findChild<QAbstractButton *>(ChromeDialog::closeButtonName());
    check(closeButton != nullptr, "UG7b 条上有关闭钮");
    if (closeButton != nullptr) {
        dialog.show();
        closeButton->click();
        check(!dialog.isVisible() && dialog.result() == QDialog::Rejected, "UG7b 点 × = reject()（和 Esc 一个意思）");
    }

    // ---- UG7c 展开/收起回归（#253）：组头整行单次翻转、快速点击每下都算 ----
    // 夹具包含足够多的正常项，覆盖展开时列表出现滚动条的情形。
    {
        UpgradeReportDialog dlg;
        QList<Row> expandedRows = rows;
        for (int i = 1; i < 43; ++i) {
            expandedRows.append({QStringLiteral("Compatible %1").arg(i), QString(),
                                 Bucket::Compatible, false});
        }
        dlg.setRows(expandedRows);
        auto *t = dlg.findChild<QTreeWidget *>(UpgradeReportDialog::treeName());
        auto *showC = dlg.findChild<QCheckBox *>(UpgradeReportDialog::showCompatibleName());
        check(t != nullptr && !t->isAnimated(),
              "UG7c 报告列表关掉 Qt 原生展开动画（setAnimated(false)）");
        check(t != nullptr && !Anim::hasExpansionAnimation(t),
              "UG7c 报告列表不再挂自绘展开动效（不再在 expanded/collapsed 里重入 setExpanded）");
        if (t == nullptr || showC == nullptr) {
            return g_fail == 0 ? 0 : 1;
        }
        showC->setChecked(true);
        QApplication::processEvents();

        dlg.show();
        QApplication::processEvents();

        QTreeWidgetItem *compat = t->topLevelItem(0);
        check(compat != nullptr && compat->childCount() == 43 && !compat->isExpanded(),
              "UG7c 正常兼容组有 43 项且默认折叠");
        if (compat == nullptr) return 1;

        const auto sendMouse = [](QTreeWidget *tree, QEvent::Type type, const QPoint &pos,
                                  Qt::MouseButtons buttons, Qt::MouseButton button = Qt::LeftButton) {
            QMouseEvent event(type, QPointF(pos), QPointF(tree->viewport()->mapToGlobal(pos)),
                              button, buttons, Qt::NoModifier);
            QApplication::sendEvent(tree->viewport(), &event);
        };
        const auto clickRow = [&](QTreeWidget *tree, QTreeWidgetItem *item) {
            const QPoint pos = tree->visualItemRect(item).center();
            sendMouse(tree, QEvent::MouseButtonPress, pos, Qt::LeftButton);
            sendMouse(tree, QEvent::MouseButtonRelease, pos, Qt::NoButton);
            QApplication::processEvents();
        };
        // 点得快的那一发：到的是 MouseButtonDblClick（和真机 Windows 一样，见 MwRapidRowActivationChecks）。
        const auto fastClickRow = [&](QTreeWidget *tree, QTreeWidgetItem *item) {
            const QPoint pos = tree->visualItemRect(item).center();
            sendMouse(tree, QEvent::MouseButtonDblClick, pos, Qt::LeftButton);
            sendMouse(tree, QEvent::MouseButtonRelease, pos, Qt::NoButton);
            QApplication::processEvents();
        };

        clickRow(t, compat);
        check(compat->isExpanded(), "UG7c 点一下组头整行：展开");
        clickRow(t, compat);
        check(!compat->isExpanded(), "UG7c 再点一下：收起");

        bool alternates = true;
        for (int i = 0; i < 30; ++i) {
            fastClickRow(t, compat);
            alternates = alternates && compat->isExpanded() == (i % 2 == 0);
        }
        check(alternates, "UG7c 快速点击 30 次，每次切换一次");

        QKeyEvent enter(QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier);
        QApplication::sendEvent(t, &enter);
        check(dlg.isVisible() && compat->isExpanded(), "UG7c 回车展开选中的组头，弹窗保持打开");

        const QPoint headerPos = t->visualItemRect(compat).center();
        sendMouse(t, QEvent::MouseButtonPress, headerPos, Qt::RightButton, Qt::RightButton);
        sendMouse(t, QEvent::MouseButtonRelease, headerPos, Qt::NoButton, Qt::RightButton);
        fastClickRow(t, compat);
        check(!compat->isExpanded(), "UG7c 右键之后的快速左键只切换一次");

        // 点模组行时分组保持展开。
        compat->setExpanded(true);
        QApplication::processEvents();
        if (QTreeWidgetItem *leaf = compat->child(0)) {
            clickRow(t, leaf);
            check(compat->isExpanded(), "UG7c 点模组那一行不翻转组头");
        }
    }

    // ---- UG7d 过滤刷新与销毁回归（#253）----
    // 在可见弹窗中刷新分组，核对筛选结果，再关闭并销毁弹窗。
    {
        UpgradeReportDialog dlg;
        dlg.setRows(rows);
        auto *t = dlg.findChild<QTreeWidget *>(UpgradeReportDialog::treeName());
        auto *showC = dlg.findChild<QCheckBox *>(UpgradeReportDialog::showCompatibleName());
        auto *searchE = dlg.findChild<QLineEdit *>(UpgradeReportDialog::searchName());
        check(t && showC && searchE, "UG7d 报告含筛选控件和列表");
        if (!t || !showC || !searchE) return 1;
        dlg.show();
        app.processEvents();
        showC->setChecked(true);
        if (!t->topLevelItem(0)) return 1;
        t->topLevelItem(0)->setExpanded(true);
        searchE->setText(QStringLiteral("sod"));
        check(t->topLevelItemCount() == 1 && t->topLevelItem(0)->childCount() == 1 &&
                  t->topLevelItem(0)->child(0)->text(0) == QStringLiteral("Sodium"),
              "UG7d 搜索后仅保留匹配分组");
        searchE->clear();
        showC->setChecked(false);
        check(t->topLevelItemCount() == 6, "UG7d 取消勾选后隐藏可直接使用项");
        showC->setChecked(true);
        check(t->topLevelItem(0) && t->topLevelItem(0)->childCount() == 1 &&
                  !t->topLevelItem(0)->isExpanded(),
              "UG7d 恢复正常兼容项后重新折叠");
        dlg.close();
    }

    {
        UpgradeReportDialog dlg;
        const QString name = QStringLiteral("example-long-mod-name-").repeated(4);
        const QString reason = QStringLiteral("当前加载器和游戏版本没有匹配发行版，请检查模组依赖。 ").repeated(7);
        dlg.setRows({{name, reason, Bucket::Incompatible, true}});
        dlg.show();
        app.processEvents();
        auto *report = dlg.findChild<QTreeWidget *>(UpgradeReportDialog::treeName());
        if (!report) return 1;
        auto *group = report->topLevelItem(2);
        if (!group || !group->child(0)) {
            for (int i = 0; i < report->topLevelItemCount(); ++i) {
                if (report->topLevelItem(i)->childCount()) group = report->topLevelItem(i);
            }
        }
        if (!group || !group->child(0)) return 1;
        auto *row = group->child(0);
        const int initialHeight = report->visualItemRect(row).height();
        check(report->horizontalScrollBar()->maximum() == 0 &&
                  report->columnWidth(1) >= report->viewport()->width() / 3 &&
                  initialHeight > 2 * report->fontMetrics().height() &&
                  row->toolTip(1) == reason,
              "UG7e 默认宽度容纳两列，长依据换行并可悬停阅读");
        dlg.resize(1000, 520);
        app.processEvents();
        app.processEvents();
        check(report->visualItemRect(row).height() < initialHeight,
              "UG7e 窗口变宽后重新计算报告行高");
    }

    return g_fail == 0 ? 0 : 1;
}
