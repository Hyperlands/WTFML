#include "Support.hpp"

#include "InstanceUpgradePage.hpp"
#include "MainWindowUI.hpp"
#include "operations/UpgradePageState.hpp"
#include "operations/UpgradeSelection.hpp"

// UG：迁移式升级页的骨架（只画状态、只转发动作）。
//
// 判断在 `operations/UpgradePageState` / `UpgradeSelection` 里已经由 `verify_instances`
// 的 US 段钉过；这里只验"页面把这些状态画对了没有、把用户动作原样发出去没有"。
int UiUpgradePageChecks(QApplication &app) {
    Q_UNUSED(app);
    using InstanceUpgradePage = ::InstanceUpgradePage;

    InstanceUpgradePage page;
    page.setVersionOptions({QStringLiteral("1.21.4"), QStringLiteral("1.20.1")});
    page.setLoaderOptions({{QString(), QStringLiteral("原版")},
                           {QStringLiteral("fabric"), QStringLiteral("Fabric")}},
                          {QStringLiteral("0.15.0"), QStringLiteral("0.16.0")});

    int toggles = 0;
    QString lastKey;
    QObject::connect(&page, &InstanceUpgradePage::categoryToggled,
                     [&toggles, &lastKey](const QString &key, bool) {
                         ++toggles;
                         lastKey = key;
                     });

    UpgradePageState::State state;
    state.sourceId = QStringLiteral("源实例");
    state.sourceGameVersion = QStringLiteral("1.20.1");
    state.sourceLoaderKey = QStringLiteral("fabric");
    state.sourceLoaderVersion = QStringLiteral("0.15.0");
    page.setState(state);

    const QList<UpgradeSelection::Category> categories = UpgradeSelection::categories();
    int found = 0;
    QStringList checkedKeys;
    for (const UpgradeSelection::Category &category : categories) {
        auto *box = page.findChild<QAbstractButton *>(InstanceUpgradePage::categoryCheckName(category.key));
        if (box == nullptr) {
            continue;
        }
        ++found;
        if (box->isChecked()) {
            checkedKeys.append(category.key);
        }
    }
    check(found == 9, "UG1 九类都摆出来了", QString::number(found));
    check(!checkedKeys.contains(QStringLiteral("screenshots"))
              && !checkedKeys.contains(QStringLiteral("schematics")),
          "UG1 截图 / 原理图默认不勾", checkedKeys.join(QLatin1Char(',')));

    auto *blocker = page.findChild<QLabel *>(InstanceUpgradePage::blockerLabelName());
    check(blocker != nullptr && !blocker->text().isEmpty(),
          "UG2 名字还空着时底部说得出原因（不是一颗灰按钮没有解释）",
          blocker != nullptr ? blocker->text() : QString());
    auto *preview = page.findChild<QPushButton *>(InstanceUpgradePage::previewButtonName());
    check(preview != nullptr && !preview->isEnabled(), "UG2 有阻断时「预览并确认」不可点");

    state.target.gameVersion = QStringLiteral("1.21.4");
    state.target.instanceName = QStringLiteral("新实例");
    state.selection.state.set(QStringLiteral("saves"), true);
    page.setState(state);
    check(preview != nullptr && preview->isEnabled(),
          "UG3 目标、名字和迁移内容就绪后可以打开预览",
          blocker != nullptr ? blocker->text() : QString());

    auto *summary = page.findChild<QLabel *>(InstanceUpgradePage::summaryLabelName());
    check(summary != nullptr && summary->text().contains(QStringLiteral("已选 1 类")),
          "UG3 底部摘要显示已选类数", summary != nullptr ? summary->text() : QString());

    auto *modBox = page.findChild<QAbstractButton *>(
        InstanceUpgradePage::categoryCheckName(QStringLiteral("mods")));
    check(modBox != nullptr, "UG4 找得到 Mod 文件那一格");
    if (modBox != nullptr) {
        modBox->setChecked(true);
    }
    check(toggles == 1 && lastKey == QStringLiteral("mods"),
          "UG4 勾选把类别键原样发出去（页面自己不改状态）",
          QStringLiteral("%1 次 / %2").arg(toggles).arg(lastKey));

    page.setAmounts(12, 4 * 1024 * 1024);
    check(summary != nullptr && summary->text().contains(QStringLiteral("12 个文件"))
              && summary->text().contains(QStringLiteral("4.0 MB")),
          "UG5 扫描完的合计（文件数 + 体积）进摘要", summary != nullptr ? summary->text() : QString());

    // UG6：每一类的文件数/字节数、以及"没有"这一档。
    page.setCategoryAmounts({{QStringLiteral("saves"), {3, 2048}},
                             {QStringLiteral("mods"), {0, 0}}}, 1);
    auto *savesNote = page.findChild<QLabel *>(
        InstanceUpgradePage::categoryNoteName(QStringLiteral("saves")));
    check(savesNote != nullptr && savesNote->text().contains(QStringLiteral("1 个世界"))
              && savesNote->text().contains(QStringLiteral("2.0 KB")),
          "UG6 存档那一行显示「1 个世界 · 2.0 KB」", savesNote != nullptr ? savesNote->text() : QString());
    auto *modsNote = page.findChild<QLabel *>(
        InstanceUpgradePage::categoryNoteName(QStringLiteral("mods")));
    check(modsNote != nullptr && modsNote->text().contains(QStringLiteral("无")),
          "UG6 空的那一类明说「无」", modsNote != nullptr ? modsNote->text() : QString());
    check(summary != nullptr && summary->text().contains(QStringLiteral("3 个文件")),
          "UG6 摘要按选中的类别合计（只选了存档 ⇒ 3 个文件）",
          summary != nullptr ? summary->text() : QString());
    check(blocker != nullptr, "UG6 状态没被这一轮数字打乱");

    // UG10：换目标后等待新报告，预览继续可用。
    auto *report = page.findChild<QPushButton *>(InstanceUpgradePage::reportButtonName());
    state.target.gameVersion = QStringLiteral("1.21.5");
    page.setState(state);
    page.setCheckPending(true);
    check(preview && preview->isEnabled() && report && !report->isEnabled(),
          "★★ UG10 检查中仍可打开预览，报告按钮暂不可用");
    check(summary && summary->text().contains(QStringLiteral("正在检查兼容性")),
          "UG10 底部显示检查进度", summary ? summary->text() : QString());
    page.setCheckPending(false);
    check(report && report->isEnabled() && !summary->text().contains(QStringLiteral("正在检查兼容性")),
          "UG10 检查结束后可打开报告，清除检查提示");

    // UG11：某一类里有链接时，那一行明说"不会跟随"（复制链路遇到链接会拒绝）。
    page.setCategoryLinks({{QStringLiteral("saves"), 2}});
    check(savesNote != nullptr
              && savesNote->text().contains(QStringLiteral("含 2 个链接"))
              && savesNote->text().contains(QStringLiteral("不会跟随")),
          "UG11 有链接的那一类在行里说明", savesNote != nullptr ? savesNote->text() : QString());
    page.setCategoryLinks({{QStringLiteral("saves"), 0}});
    check(savesNote != nullptr && !savesNote->text().contains(QStringLiteral("链接")),
          "UG11 清零之后那段说明消失", savesNote != nullptr ? savesNote->text() : QString());

    // UG12：目标栏「Fabric API」那一格（#167）。默认不露；有列表时停在给定那一版、末尾「不安装」带
    // 依赖说明；取列表中 / 失败 / 为空时不可点、只写那一句；用户改选原样发出去（-1 = 不安装）。
    auto *api = page.findChild<QComboBox *>(InstanceUpgradePage::fabricApiComboName());
    check(api != nullptr && !api->isVisibleTo(&page), "UG12 默认不露「Fabric API」那一格");
    // 上面「游戏版本 / 加载器 / 加载器版本」三颗都不带标签：这一格也不单独多一个，和它们同一列、左沿对齐，
    // 是什么由悬停提示和读屏名说明。
    auto *loaderVersionBox = page.findChild<QComboBox *>(InstanceUpgradePage::targetLoaderVersionName());
    bool apiTag = false;
    for (QLabel *label : page.findChildren<QLabel *>())
        apiTag |= label->text() == QStringLiteral("Fabric API");
    if (api != nullptr) {
        int chosen = -2;
        int chosenCount = 0;
        QObject::connect(&page, &InstanceUpgradePage::fabricApiChosen, [&chosen, &chosenCount](int index) {
            chosen = index;
            ++chosenCount;
        });
        const QStringList labels{
            QStringLiteral("0.120.0-beta.1 ") + MainWindowUI::loaderVersionBetaSubText(),
            QStringLiteral("0.119.4"), QStringLiteral("0.119.3")};
        state.target.loaderKey = QStringLiteral("fabric");
        state.target.loaderVersion = QStringLiteral("0.16.0");
        page.setState(state);
        page.setLoaderVersions({{state.target.loaderVersion, state.target.loaderVersion}},
                               state.target.loaderVersion);
        page.setFabricApiChoices(true, labels, 1, QString());
        page.resize(1024, 680);
        page.show();
        QApplication::processEvents();
        // 加载状态用包装行承载。按实际左边缘检查布局。
        check(loaderVersionBox != nullptr && loaderVersionBox->isVisibleTo(&page)
                  && api->mapTo(&page, QPoint()).x() == loaderVersionBox->mapTo(&page, QPoint()).x()
                  && !apiTag && api->toolTip() == QStringLiteral("Fabric API")
                  && api->accessibleName() == QStringLiteral("Fabric API"),
              "★ UG12 和上面几颗下拉同一列、不带标签，悬停 / 读屏说明这是 Fabric API");
        check(api->isVisibleTo(&page) && api->isEnabled() && api->count() == 4 && api->currentIndex() == 1
                  && api->itemText(0) == QStringLiteral("Fabric API 0.120.0-beta.1 ")
                                             + MainWindowUI::loaderVersionBetaSubText()
                  && api->itemText(1) == QStringLiteral("Fabric API 0.119.4")
                  && api->itemText(3) == InstanceUpgradePage::fabricApiDeclinedItemText()
                  && api->itemText(3) == QStringLiteral("不安装 Fabric API")
                  && api->itemData(3, Qt::ToolTipRole).toString() == MainWindowUI::fabricApiDeclinedToolTip()
                  && api->toolTip() == QStringLiteral("Fabric API") && chosenCount == 0,
              "★ UG12 有列表：露出、停在默认那一版（跳过测试版）、末尾「不安装」带依赖说明；摆的时候不发信号",
              api->currentText());
        page.setFabricApiChoices(true, labels, int(labels.size()), QString());
        check(api->currentIndex() == 3 && api->toolTip() == MainWindowUI::fabricApiDeclinedToolTip() && chosenCount == 0,
              "★ UG12 记着「不安装」：停在末尾那一项，悬停写依赖说明", api->currentText());
        api->setCurrentIndex(2);
        check(chosen == 2 && chosenCount == 1 && api->toolTip() == QStringLiteral("Fabric API"),
              "★ UG12 用户改选别的版本：原样发出下标",
              QString::number(chosen));
        api->setCurrentIndex(3);
        check(chosen == -1 && chosenCount == 2, "★ UG12 用户选「不安装」：发 -1", QString::number(chosen));
        for (const QString &status : {MainWindowUI::loaderVersionFetchingText(), MainWindowUI::loaderVersionFailedText(),
                                      MainWindowUI::loaderVersionUnavailableText()}) {
            page.setFabricApiChoices(true, {}, 0, status);
            check(api->isVisibleTo(&page) && !api->isEnabled() && api->currentIndex() == -1
                      && api->placeholderText() == status && api->count() == 0 && chosenCount == 2,
                  QStringLiteral("★ UG12 列表没到手：不可点，只写「%1」").arg(status), api->placeholderText());
        }
        page.setFabricApiChoices(true, labels, 1, QString());
        check(api->isEnabled() && api->count() == 4 && api->currentIndex() == 1 && chosenCount == 2,
              "UG12 列表回来以后照常可选");
        page.setFabricApiChoices(false, {}, 0, QString());
        check(!api->isVisibleTo(&page), "UG12 目标不是 Fabric（或实例里已有）：收起来");
    }

    // UG13（#251）：加载器版本回填到目标框；纯原版时收起整行。
    if (loaderVersionBox != nullptr) {
        state.target.loaderKey = QStringLiteral("fabric");
        state.target.loaderVersion = QStringLiteral("0.16.0");
        page.setState(state);
        page.setLoaderVersions({{QStringLiteral("0.16.0"), QStringLiteral("0.16.0")},
                                {QStringLiteral("0.17.0"), QStringLiteral("0.17.0")}},
                               state.target.loaderVersion);
        check(loaderVersionBox->count() == 2 &&
                  loaderVersionBox->currentText() == state.target.loaderVersion &&
                  loaderVersionBox->isVisibleTo(&page),
              "UG13 加载器版本列表回填到目标框并保留选中项");
        state.target.loaderKey.clear();
        state.target.loaderVersion.clear();
        page.setState(state);
        check(!loaderVersionBox->isVisibleTo(&page) && !loaderVersionBox->isEnabled(),
              "UG13 纯原版时加载器版本框收起且不可点");
    }

    return g_fail == 0 ? 0 : 1;
}




