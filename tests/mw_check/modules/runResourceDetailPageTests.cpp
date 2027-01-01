#include "Support.hpp"
#include "LoadingState.hpp"
#include "controllers/ResourcePageController.hpp"
#include "controllers/ResourceSearchController.hpp"
#include "download/ModNameIndex.hpp"
void runResourceDetailPageTests() {
    {
        ResourceDetailPage page;
        page.resize(800, 430);
        page.show();
        QList<ResourceDetail::Group> groups;
        for (int i = 0; i < 35; ++i) {
            ResourceDetail::Group group;
            group.title = QString::number(i);
            group.expanded = i == 16;
            ResourceDetail::Row row;
            row.title = QStringLiteral("version");
            group.rows.fill(row, 30);
            groups.append(group);
        }
        page.setGroups(groups, 16);
        auto *tree = page.versionList();
        const auto badgeAt = [tree](int group, int row) {
            const auto *root = tree->topLevelItem(group);
            const auto *item = root ? root->child(row) : nullptr;
            return item ? item->data(0, MainWindowUI::rowIconRole()).value<QPixmap>() : QPixmap();
        };
        check(page.versionRowCount() == 1050 && page.groupExpandedAt(16) && !badgeAt(0, 0).isNull() &&
                  badgeAt(0, 0).cacheKey() == badgeAt(34, 29).cacheKey(),
              "千条版本批量挂载后保留展开状态，首尾相同渠道共用徽标");
        check(pumpUntil([&] {
            return tree->itemAt(QPoint(30, 2)) == tree->topLevelItem(16);
        }, 3000), "详情版本组在列表布局完成后定位到视口顶部");
        page.setGroups(groups, 16);
        page.setGroups(groups);
        QApplication::processEvents();
        check(tree->itemAt(QPoint(30, 2)) == tree->topLevelItem(0),
              "详情分组重建后不执行上一份列表的延迟定位");
        page.hide();
        page.setGroups(groups, 16);
        QApplication::processEvents();
        page.show();
        check(pumpUntil([&] {
            return tree->itemAt(QPoint(30, 2)) == tree->topLevelItem(16);
        }, 3000), "隐藏时加载完的详情在重新显示后定位一次");
        tree->scrollToTop();
        page.hide();
        page.show();
        QApplication::processEvents();
        check(tree->itemAt(QPoint(30, 2)) == tree->topLevelItem(0), "再次显示详情保留手动滚动位置");
        page.setGroups(groups, 16);
        tree->topLevelItem(0)->setExpanded(true);
        QApplication::processEvents();
        check(tree->itemAt(QPoint(30, 2)) == tree->topLevelItem(0), "用户先展开其他分组时取消延迟定位");
        for (int i = 0; i < groups[0].rows.size(); ++i) groups[0].rows[i].key = QString::number(i);
        page.setGroups(groups);
        tree->topLevelItem(0)->setExpanded(true);
        tree->scrollToItem(tree->topLevelItem(0)->child(15), QAbstractItemView::PositionAtTop);
        groups[0].rows.prepend(ResourceDetail::Row{});
        page.setGroups(groups, -1, true);
        check(tree->topLevelItem(0)->isExpanded() &&
                  tree->itemAt(QPoint(30, 2)) == tree->topLevelItem(0)->child(16),
              "补齐整合包版本时保持用户展开的组和视口顶部的文件");
    }
    {
        // 服务端包那一行：它紧跟在客户端那一行下面、方块不是渠道色、点它发的是**另一条信号**。
        ResourceDetailPage page;
        page.resize(800, 430);
        page.show();
        ResourceDetail::Group group;
        group.title = QStringLiteral("Forge 1.20.1");
        ResourceDetail::Row client;
        client.key = QStringLiteral("8448903");
        client.title = QStringLiteral("5.10.17");
        client.channel = 0;
        ResourceDetail::Row pack;
        pack.key = client.key;
        pack.title = QStringLiteral("服务端包");
        pack.serverPack = true;
        group.rows = {client, pack};
        page.setGroups({group});
        QTreeWidget *list = page.versionList();
        check(list != nullptr && page.versionRowCount() == 2 && page.serverPackRowCount() == 1 &&
                  !page.rowIsServerPack(0, 0) && page.rowIsServerPack(0, 1) &&
                  !page.rowIsServerPack(0, 2),
              "ZJ0b 服务端包那一行紧跟在客户端那一行下面（组里两条，只有一条是服务端包）",
              QStringLiteral("%1 行 / %2 条服务端包")
                  .arg(page.versionRowCount())
                  .arg(page.serverPackRowCount()));
        if (list != nullptr && list->topLevelItemCount() == 1 &&
            list->topLevelItem(0)->childCount() == 2) {
            const QPixmap clientBadge = list->topLevelItem(0)->child(0)
                                            ->data(0, MainWindowUI::rowIconRole())
                                            .value<QPixmap>();
            const QPixmap packBadge = list->topLevelItem(0)->child(1)
                                          ->data(0, MainWindowUI::rowIconRole())
                                          .value<QPixmap>();
            check(!clientBadge.isNull() && !packBadge.isNull() &&
                      clientBadge.toImage() != packBadge.toImage() &&
                      packBadge.size() == QSize(ResourceDetailMarks::badgeSize(),
                                                ResourceDetailMarks::badgeSize()),
                  "ZJ0b 两行的方块不一样（服务端包那一枚不是渠道色，大小照旧）");
            QString clientKey;
            QString packKey;
            bool clientFired = false;
            bool packFired = false;
            QObject::connect(&page, &ResourceDetailPage::rowActivated, &page,
                             [&](const QString &key) { clientFired = true; clientKey = key; });
            QObject::connect(&page, &ResourceDetailPage::serverPackActivated, &page,
                             [&](const QString &key) { packFired = true; packKey = key; });
            QMetaObject::invokeMethod(list, "itemClicked", Qt::DirectConnection,
                                      Q_ARG(QTreeWidgetItem *, list->topLevelItem(0)->child(0)),
                                      Q_ARG(int, 0));
            check(clientFired && clientKey == QStringLiteral("8448903") && !packFired,
                  "ZJ0b 点客户端那一行发的是 rowActivated（钥匙是版本 id）", clientKey);
            QMetaObject::invokeMethod(list, "itemClicked", Qt::DirectConnection,
                                      Q_ARG(QTreeWidgetItem *, list->topLevelItem(0)->child(1)),
                                      Q_ARG(int, 0));
            check(packFired && packKey == QStringLiteral("8448903"),
                  "ZJ0b 点服务端包那一行发的是 serverPackActivated（钥匙还是那一版的版本 id）",
                  packKey);
        }
    }
    FakeResourceApi api;
    check(api.start(), "ZJ0 本地假接口起来了");
    // 搜索索引和文件清单刻意不同，下载树按索引生成，详情的筛选项按实际文件生成。
    api.searchBody = QByteArrayLiteral(
        "{\"data\":[{\"id\":1546263,\"name\":\"Arizona\",\"slug\":\"arizona\","
        "\"summary\":\"一句简介\",\"downloadCount\":642,"
        "\"authors\":[{\"name\":\"birdmuncher\"}],\"categories\":[{\"name\":\"Technology\"}],"
        "\"latestFilesIndexes\":[{\"gameVersion\":\"26.2\",\"modLoader\":4},"
        "{\"gameVersion\":\"26.3\",\"modLoader\":4},"
        "{\"gameVersion\":\"1.20.1\",\"modLoader\":4}]},"
        "{\"id\":2981874,\"name\":\"第二个模组\",\"slug\":\"second\","
        "\"summary\":\"另一句简介\",\"downloadCount\":12,"
        "\"authors\":[{\"name\":\"someone\"}],\"categories\":[{\"name\":\"Storage\"}],"
        // 第二行的搜索索引含有文件清单里没有的 1.30，也缺少清单里的 1.20.1。
        "\"latestFilesIndexes\":[{\"gameVersion\":\"1.21.1\",\"modLoader\":1},"
        "{\"gameVersion\":\"1.30\",\"modLoader\":1}]}],"
        "\"pagination\":{\"index\":0,\"pageSize\":20,\"resultCount\":2,\"totalCount\":2}}");
    // 三条版本。**id 刻意和行号不一样**（5100007 这种）：钥匙要是拿行号当 id，点第三行
    // 就会认成第一版，而那个错一个字都不报（见第 ⑤ 条）。
    // 一条声明 1.21.1、一条声明 1.21.1 但是测试版、一条只声明 1.20.1 —— 这样"筛"和"不筛"
    // 的组数/条数都不一样，chip 那几条才有得量。
    // NOTE: 这三条的 `fileDate` **不是接口顺序**：解析完按发布日期倒序排一次（#349），
    // 所以每一组里第一行是日期最新的那一条 —— `1.1.0-beta`（9 月 10 日）排在 `1.0.0`
    // （9 月 1 日）前面。接口顺序不是契约，这一节正好把"排完是发布日期倒序"也钉住。
    api.filesBody = QByteArrayLiteral(
        "{\"data\":["
        "{\"id\":5100003,\"displayName\":\"1.0.0 for Forge 1.21.1\","
        "\"fileName\":\"arizona-1.0.0.jar\",\"releaseType\":1,"
        "\"fileDate\":\"2026-09-01T10:00:00Z\",\"downloadCount\":120,\"fileLength\":1024,"
        "\"gameVersions\":[\"1.21.1\",\"Forge\",\"Client\"],"
        "\"downloadUrl\":\"http://127.0.0.1:1/arizona-1.0.0.jar\","
        "\"hashes\":[{\"value\":\"aa\",\"algo\":1}]},"
        "{\"id\":5100007,\"displayName\":\"1.1.0-beta for Forge 1.21.1\","
        "\"fileName\":\"arizona-1.1.0-beta.jar\",\"releaseType\":2,"
        "\"fileDate\":\"2026-09-10T10:00:00Z\",\"downloadCount\":5,\"fileLength\":1024,"
        "\"gameVersions\":[\"1.21.1\",\"Forge\"],"
        "\"downloadUrl\":\"http://127.0.0.1:1/arizona-1.1.0-beta.jar\"},"
        "{\"id\":5100011,\"displayName\":\"0.9.0 for Forge 1.20.1\","
        "\"fileName\":\"arizona-0.9.0.jar\",\"releaseType\":1,"
        "\"fileDate\":\"2026-06-01T10:00:00Z\",\"downloadCount\":80,\"fileLength\":1024,"
        "\"gameVersions\":[\"1.20.1\",\"Forge\"],"
        // 这一版声明了一条**必装前置**（relationType=3）：点「1.20.1」那一颗 chip 之后它
        // 就成了最上面那一版，中间那一行要去问「那个项目叫什么」（R3 量的是这一条路）。
        "\"dependencies\":[{\"modId\":999001,\"relationType\":3}],"
        "\"downloadUrl\":\"http://127.0.0.1:1/arizona-0.9.0.jar\"}]}");

    // 接口根地址是 MainWindow **构造那一刻**读进去的，所以先写 ini 再造窗口（和 ZI 同一个做法）。
    const QString kBaseKey = QStringLiteral("Launcher/CurseForgeApiBase");
    const QString kMrBaseKey = QStringLiteral("Launcher/ModrinthApiBase");
    const QVariant savedMrBase = QSettings().value(kMrBaseKey);
    const auto restoreBase = [kBaseKey, kMrBaseKey, savedMrBase] {
        QSettings sandbox;
        sandbox.remove(kBaseKey);
        if (savedMrBase.isValid()) sandbox.setValue(kMrBaseKey, savedMrBase);
        else sandbox.remove(kMrBaseKey);
        sandbox.sync();
    };
    {
        QSettings sandbox;
        sandbox.setValue(kBaseKey, api.baseUrl());
        sandbox.setValue(kMrBaseKey, api.baseUrl().chopped(2) + QStringLiteral("v2"));
        sandbox.sync();
    }
    // 身份：一个**新加的离线账号**（外观走本地，不发外网请求）。
    const QString accountName = QStringLiteral("Detail");
    {
        QString offlineError;
        check(AccountStore::addOffline(accountName, &offlineError),
              "ZJ0 当前身份换成一个离线账号（这一节一个外网请求都不发）", offlineError);
    }

    // 伪造鼠标事件（按下 + 松开，**不**顺手把事件泵干净）：行矩形是视口坐标系的。
    // NOTE: 这里刻意不 processEvents —— 点行体那一下产品要"排到下一轮事件循环"才开页，
    // 而下面的检查员必须**排在它后面**。中间泵一次，顺序就反了（先跑检查员、
    // 那时候页还没开）。泵的那一下交给调用方。
    const auto clickRow = [](QTreeWidget *tree, const QPoint &pos) {
        QWidget *viewport = tree->viewport();
        const QPointF local(pos);
        const QPointF global(viewport->mapToGlobal(pos));
        QMouseEvent press(QEvent::MouseButtonPress, local, global, Qt::LeftButton,
                          Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(viewport, &press);
        QMouseEvent release(QEvent::MouseButtonRelease, local, global, Qt::LeftButton,
                            Qt::NoButton, Qt::NoModifier);
        QApplication::sendEvent(viewport, &release);
    };

    {
        MainWindow w;
        w.show();
        // 取证用：设了 WTFML_DETAIL_SHOT_DIR 就把窗口缩到最小尺寸 900×590，并在下面 ZJ5 的几个
        // 节点各存一张整窗截图（真 MainWindow、离屏）。不设就什么都不变。
        const QString detailShotDir = qEnvironmentVariable("WTFML_DETAIL_SHOT_DIR");
        if (!detailShotDir.isEmpty()) {
            QDir().mkpath(detailShotDir);
            w.resize(900, 590);
        }
        const auto saveDetailShot = [&w, detailShotDir](const QString &name) {
            if (!detailShotDir.isEmpty()) {
                w.grab().save(QDir(detailShotDir).filePath(name + QStringLiteral(".png")));
            }
        };
        QApplication::processEvents();

        MainWindowUI *ui = w.ui();
        const QString key = ResourceCatalog::kindKey(ResourceCatalog::Kind::Mod);
        QComboBox *sourceCombo = ui == nullptr ? nullptr : ui->getDownloadFilterSourceCombo(key);
        QPushButton *searchButton = ui == nullptr ? nullptr : ui->getDownloadFilterSearchButton(key);
        QPushButton *nextPage = ui == nullptr ? nullptr : ui->getDownloadResourceNextPage(key);
        QLineEdit *searchEdit = ui == nullptr ? nullptr : ui->getDownloadSearchEdit(key);
        QTreeWidget *tree = ui == nullptr ? nullptr : ui->getDownloadResourceTree(key);
        QTabWidget *tabs = ui == nullptr ? nullptr : ui->getTabWidget();
        OverlayHost *overlay = ui == nullptr ? nullptr : ui->overlay();
        QComboBox *installed = ui == nullptr ? nullptr : ui->getInstalledVersionCombo();
        const bool haveAll = sourceCombo != nullptr && searchButton != nullptr && nextPage != nullptr &&
                             searchEdit != nullptr && tree != nullptr
                             && tabs != nullptr && overlay != nullptr && installed != nullptr;
        check(haveAll, "ZJ1 模组那一页的控件都在（来源框 / 搜索键 / 结果树 / 选项卡 / 覆盖层 /"
                       "「已安装版本」下拉框）");
        if (!haveAll) {
            restoreBase();
            return;
        }

        // 结果树在**哪一页**：下面要按坐标伪造鼠标事件，而藏在非当前页里的控件没有真实几何
        // （行矩形会是空的）。不写死页号 —— 从控件往上找它在选项卡里的那一页。
        // NOTE: 不能"找到 parentWidget() == tabs 的那一层再 indexOf"：选项卡自己那一叠页面
        // 外面还套着一个 QStackedWidget（addTab 装进去的），于是"直属于 tabWidget 的
        // 那个控件"是那个 stack，它 IndexOf 出来是 -1。逐层问 indexOf 才对。
        int tabIndex = -1;
        for (QWidget *walk = tree; walk != nullptr && tabIndex < 0; walk = walk->parentWidget()) {
            tabIndex = tabs->indexOf(walk);
        }
        check(tabIndex >= 0, "ZJ1 资源树所在那一页在选项卡里找得到（下面要把它翻成当前页）",
              QString::number(tabIndex));
        if (tabIndex < 0) {
            restoreBase();
            return;
        }
        tabs->setCurrentIndex(tabIndex);
        QApplication::processEvents();

        // 来源**先**切成 CurseForge：下面翻左栏那一列分类时，万一那一页顺手发一发
        // 「最热门的」，也会按本节夹具用的 CurseForge 响应解析。
        const int cfIndex =
            sourceCombo->findData(ResourceCatalog::sourceKey(ResourceCatalog::Source::CurseForge));
        check(cfIndex >= 0, "ZJ1 来源框里找得到 CurseForge");
        sourceCombo->setCurrentIndex(cfIndex);
        QApplication::processEvents();

        QListWidget *categories = ui->getDownloadCategoryList();
        QStackedWidget *stack = ui->getDownloadStack();
        int kindRow = -1;
        for (int i = 0; categories != nullptr && i < categories->count(); ++i) {
            if (categories->item(i)->data(Qt::UserRole).toString() == key) {
                kindRow = i;
                break;
            }
        }
        check(kindRow >= 0 && stack != nullptr, "ZJ1 左栏那一列里找得到「模组」那一行",
              QString::number(kindRow));
        if (kindRow < 0) {
            restoreBase();
            return;
        }
        categories->setCurrentRow(kindRow);
        QApplication::processEvents();
        check(tree->isVisible() && tree->viewport()->width() > 100 &&
                  tree->viewport()->height() >= MainWindowUI::versionTreeRowHeight(),
              "ZJ1 翻到「模组」那一页之后这张表真的在屏幕上（视口有真实几何 —— 不然后面按坐标"
              "伪造的鼠标事件一发都落不到行上，而那时候红的是一堆看起来毫不相干的断言）",
              QStringLiteral("视口 %1x%2 可见=%3")
                  .arg(tree->viewport()->width())
                  .arg(tree->viewport()->height())
                  .arg(tree->isVisible() ? 1 : 0));

        // 上一句可能顺手带出一发（那一页自己「获取最热门的」），所以先清账再点这一发。
        const auto originalSearchBody = api.searchBody;
        api.searchBody = QByteArrayLiteral(R"({"data":[
          {"id":394468,"name":"Sodium","slug":"sodium"},
          {"id":1990000000,"name":"No translation, original case","slug":"unmatched-wtfml-fixture"}
        ],"pagination":{"index":0,"pageSize":20,"resultCount":2,"totalCount":2}})");
        searchButton->click();
        const bool namedResults = pumpUntil([tree] {
            return tree->topLevelItemCount() == 2 && tree->topLevelItem(0)->text(0) == QStringLiteral("钠");
        }, 5000);
        check(namedResults && tree->topLevelItem(0)->data(0, VersionTreeDelegate::titleSuffixRole()).toString() ==
                  QStringLiteral("Sodium") &&
                  tree->topLevelItem(0)->toolTip(0) == QStringLiteral("钠 · Sodium") &&
                  tree->topLevelItem(1)->text(0) == QStringLiteral("No translation, original case") &&
                  tree->topLevelItem(1)->data(0, VersionTreeDelegate::titleSuffixRole()).toString().isEmpty(),
              "Mod search shows localized and original names together, and preserves names without a translation");
        if (namedResults) saveDetailShot(QStringLiteral("mod-search-names"));

        // ---- 翻页：先关预取，单独量失败/重试/回退 ----
        ResourceSearchController::setPrefetchNextPageForTest(false);
        api.holdCurseForgeSearchReplies = false;
        {
            const QString pack = ResourceCatalog::kindKey(ResourceCatalog::Kind::Modpack);
            auto *source = ui->getDownloadFilterSourceCombo(pack);
            auto *edit = ui->getDownloadSearchEdit(pack);
            auto *submit = ui->getDownloadFilterSearchButton(pack);
            auto *results = ui->getDownloadResourceTree(pack);
            auto *pager = ui->getDownloadResourcePager(pack);
            auto *next = ui->getDownloadResourceNextPage(pack);
            auto *prev = ui->getDownloadResourcePrevPage(pack);
            const int cf = source ? source->findData(ResourceCatalog::sourceKey(ResourceCatalog::Source::CurseForge)) : -1;
            const bool ready = cf >= 0 && edit && submit && results && pager && next && prev;
            check(ready, "ZJ1 整合包分页与来源选择控件齐全");
            if (ready) {
                source->setCurrentIndex(cf);
                api.requests.clear();
                api.searchBody = QByteArrayLiteral(R"({"data":[
                  {"id":88001,"name":"Atmosphere","slug":"atmosphere","downloadCount":100000},
                  {"id":88002,"name":"All the Mods 10","slug":"all-the-mods-10"}
                ],"pagination":{"index":0,"pageSize":20,"resultCount":2,"totalCount":4}})");
                edit->setText(QStringLiteral("1.21.1 AtM"));
                submit->click();
                const bool first = pumpUntil([&] {
                    return results->topLevelItemCount() == 2 && results->topLevelItem(0)->text(0) ==
                           QStringLiteral("All the Mods 10") && !pager->isHidden() && next->isEnabled();
                }, 5000);
                const auto requests = api.requests.filter(QStringLiteral("classId=4471"));
                check(first && requests.size() == 2 && requests.filter(QStringLiteral("gameVersion=1.21.1")).size() == 2 &&
                          requests.filter(QStringLiteral("searchFilter=atm")).size() == 1 &&
                          requests.filter(QStringLiteral("searchFilter=all%20the%20mods")).size() == 1,
                      "ZJ1 整合包全名和缩写查询共用筛选，合并真实结果并按系列优先排序",
                      requests.join(QLatin1Char('\n')));
                if (first) {
                    api.searchBody = QByteArrayLiteral(R"({"data":[
                      {"id":88002,"name":"All the Mods 10","slug":"all-the-mods-10"},
                      {"id":88003,"name":"All the Mods 9","slug":"all-the-mods-9",
                       "latestFilesIndexes":[{"gameVersion":"1.20.1"},{"gameVersion":"26.2"}]}
                    ],"pagination":{"index":2,"pageSize":20,"resultCount":2,"totalCount":4}})");
                    next->click();
                    const bool second = pumpUntil([&] {
                        return results->topLevelItemCount() == 1 && results->topLevelItem(0)->text(0) ==
                               QStringLiteral("All the Mods 9") && !next->isEnabled();
                    }, 5000);
                    const auto pages = api.requests.filter(QStringLiteral("classId=4471"));
                    check(second && pages.filter(QStringLiteral("index=2")).size() == 2,
                          "ZJ1 各词独立翻页，上一页已出现的项目不再重复");
                    if (second) {
                        const auto savedFiles = api.filesBody;
                        const auto complete = QByteArrayLiteral(R"({"data":[
                            {"id":711,"fileName":"old.zip","gameVersions":["1.20.1","Forge"]},
                            {"id":712,"fileName":"new.zip","gameVersions":["26.2","NeoForge"]}
                        ]})");
                        // 镜像在请求第二页时仍回相同的首页。保留首批，让用户在详情中手动重试。
                        api.filesBody = QByteArrayLiteral(R"({"data":[
                            {"id":711,"fileName":"old.zip","gameVersions":["1.20.1","Forge"]}
                        ],"pagination":{"index":0,"pageSize":1,"totalCount":2}})");
                        for (int i = 0; i < categories->count(); ++i) {
                            if (categories->item(i)->data(Qt::UserRole).toString() == pack) categories->setCurrentRow(i);
                        }
                        QApplication::processEvents();
                        auto *hit = results->topLevelItem(0);
                        check(hit && hit->childCount() == 2 && results->isVisible(),
                              "ZJ1 ATM9 整合包下载树有精确版本与系列行");
                        if (hit && hit->childCount() == 2) {
                            const QRect hitRect = results->visualItemRect(hit);
                            clickRow(results, VersionTreeDelegate::arrowRect(hitRect).center());
                            QApplication::processEvents();
                            auto *series = hit->child(0);
                            auto *exact = hit->child(1);
                            clickRow(results, results->visualItemRect(exact).center());
                            clickRow(results, hitRect.center());
                            const auto readyDetail = [&] {
                                auto *detail = w.findChild<ResourceDetailPage *>();
                                return overlay->pageOpen() && detail && detail->versionRowCount() == 2;
                            };
                            const auto files = [&] { return api.requests.filter(QStringLiteral("/mods/88003/files")); };
                            const auto retryAt = [&]() -> QRect {
                                auto *detail = w.findChild<ResourceDetailPage *>();
                                if (!overlay->pageOpen() || !detail || detail->versionRowCount() != 1) return {};
                                return LoadingState::rowRetryRect(detail->versionList()->model()->index(0, 0));
                            };
                            const bool partial = pumpUntil([&] { return !retryAt().isEmpty(); }, 5000);
                            check(partial && exact->childCount() == 2 && exact->child(1)->text(0) == QStringLiteral("old.zip") &&
                                      files().size() == 2 && !files().first().contains(QStringLiteral("gameVersion=")),
                                  "ZJ1 ATM9 树与详情共用两页请求，第二页异常仍可下载首批", files().join(' '));
                            api.filesBody = complete;
                            if (partial) clickRow(w.findChild<ResourceDetailPage *>()->versionList(), retryAt().center());
                            const bool shown = pumpUntil(readyDetail, 5000);
                            check(shown && exact->childCount() == 1 && exact->child(0)->text(0) == QStringLiteral("old.zip") &&
                                      files().size() == 3,
                                  "ZJ1 仅在详情重试后树同步恢复，精确行只列对应版本，详情列全", files().join(' '));
                            if (overlay->pageOpen()) overlay->closeOverlay();
                            QApplication::processEvents();
                            clickRow(results, results->visualItemRect(series).center());
                            check(pumpUntil([&] { return series->childCount() == 1 &&
                                            series->child(0)->text(0) == QStringLiteral("new.zip"); }, 3000) &&
                                      files().size() == 3,
                                  "ZJ1 回到树展开 26.x 在同一份整合包清单中筛选", files().join(' '));
                            clickRow(results, hitRect.center());
                            check(pumpUntil(readyDetail, 3000) && files().size() == 3,
                                  "ZJ1 再次打开整合包详情命中缓存", files().join(' '));
                            if (overlay->pageOpen()) overlay->closeOverlay();
                            QApplication::processEvents();

                            auto *store = w.findChild<ResourceStore *>(QString(), Qt::FindDirectChildrenOnly);
                            check(store != nullptr, "ZJ1 使用主窗口的资源缓存");
                            if (store) {
                                const auto hasFile = [](QTreeWidgetItem *row, const QString &name) {
                                    return row->childCount() == 1 && row->child(0)->text(0) == name;
                                };
                                // 两行之前都成功了，详情取到的新清单也要同步到树里的两个系列。
                                store->releaseMemoryCache();
                                api.filesBody.replace("old.zip", "fresh.zip").replace("new.zip", "fresh26.zip");
                                clickRow(results, results->visualItemRect(hit).center());
                                check(pumpUntil([&] {
                                          return readyDetail() && hasFile(exact, QStringLiteral("fresh.zip")) &&
                                                 hasFile(series, QStringLiteral("fresh26.zip"));
                                      }, 5000) && files().size() == 4,
                                      "ZJ1 详情刷新同步已加载的树行，保留各自的游戏版本筛选", files().join(' '));
                                if (overlay->pageOpen()) overlay->closeOverlay();
                                QApplication::processEvents();

                                const auto reopen = [&] {
                                    if (exact->isExpanded()) clickRow(results, results->visualItemRect(exact).center());
                                    clickRow(results, results->visualItemRect(exact).center());
                                };
                                reopen();
                                check(hasFile(exact, QStringLiteral("fresh.zip")) && files().size() == 4,
                                      "ZJ1 折叠重展仍有效的清单无需再次查询");
                                store->releaseMemoryCache();
                                api.filesBody.replace("fresh.zip", "next.zip").replace("fresh26.zip", "next26.zip");
                                reopen();
                                check(pumpUntil([&] {
                                          return hasFile(exact, QStringLiteral("next.zip")) &&
                                                 hasFile(series, QStringLiteral("next26.zip"));
                                      }, 5000) && files().size() == 5,
                                      "ZJ1 释放缓存后重新展开会更新同一项目的所有已加载行", files().join(' '));
                            }
                        }
                        api.filesBody = savedFiles;
                        categories->setCurrentRow(kindRow);
                        QApplication::processEvents();
                    }
                    prev->click();
                    check(results->topLevelItemCount() == 2 &&
                              api.requests.filter(QStringLiteral("classId=4471")).size() == pages.size(),
                          "ZJ1 回翻使用整合包结果缓存，保留同前缀的真实项目");
                }
                const int both = source->findData(QStringLiteral("all"));
                check(both >= 0, "ZJ1 整合包可同时搜索两个来源");
                if (both >= 0) {
                    source->setCurrentIndex(both);
                    api.curseForgeSearchStatus = 522;
                    api.holdSearchFragment = QStringLiteral("query=atm");
                    api.searchBody = QByteArrayLiteral(R"({"hits":[
                      {"project_id":"atm10","title":"All the Mods 10","slug":"all-the-mods-10"}
                    ],"offset":0,"limit":20,"total_hits":1})");
                    edit->setText(QStringLiteral("atm"));
                    submit->click();
                    const auto shown = [&] {
                        return results->topLevelItemCount() >= 1 &&
                               results->topLevelItem(0)->text(0) == QStringLiteral("All the Mods 10");
                    };
                    check(pumpUntil([&] { return !api.heldSearchReplies.isEmpty() && shown(); }, 5000),
                          "ZJ1 缩写查询未回时立即显示 Modrinth 全名查询的首屏");
                    api.holdSearchFragment.clear();
                    api.releaseSearchReplies();
                    check(pumpUntil([&] {
                        return shown() && results->topLevelItemCount() == 2 &&
                               next->toolTip().contains(QStringLiteral("522"));
                    }, 10000), "ZJ1 CurseForge 镜像 522 只增加失败提示，Modrinth 成功行仍保留且不重复");
                    api.curseForgeSearchStatus = 0;
                }
                api.requests.clear();
            }
        }
        api.searchBody = QByteArrayLiteral(R"({"data":[
          {"id":2990000000,"name":"Page one","slug":"page-one",
            "latestFilesIndexes":[{"gameVersion":"1.21.1","modLoader":4}]}
        ],"pagination":{"index":0,"pageSize":20,"resultCount":1,"totalCount":3}})");
        searchEdit->setText(QStringLiteral("1.21.1 page-one"));
        searchButton->click();
        auto *prevPage = ui->getDownloadResourcePrevPage(key);
        auto *pageLabel = ui->getDownloadResourcePageLabel(key);
        const bool readyForNext = pumpUntil([&] {
            return tree->topLevelItemCount() == 1 && nextPage->isVisible() && nextPage->isEnabled();
        }, 5000);
        check(readyForNext && prevPage != nullptr && pageLabel != nullptr &&
                  !prevPage->isEnabled() && pageLabel->text() == QStringLiteral("第 1 页"),
              "Resource search shows the pager as soon as the first page arrives (第 1 页, 上一页 disabled)");
        if (readyForNext && prevPage != nullptr && pageLabel != nullptr) {
            QTreeWidgetItem *oldRow = tree->topLevelItem(0);
            oldRow->setExpanded(true);
            searchEdit->setText(QStringLiteral("unsent-query"));
            api.searchStatus = 404;
            nextPage->click();
            const bool retryOffered = pumpUntil([&] {
                return nextPage->isEnabled() && nextPage->toolTip().contains(QStringLiteral("404"));
            }, 5000);
            check(retryOffered && tree->topLevelItem(0) == oldRow && oldRow->isExpanded() &&
                      pageLabel->text() == QStringLiteral("第 1 页") && nextPage->isVisible() &&
                      nextPage->text().contains(QStringLiteral("重试")),
                  "A failed next page leaves the current page untouched and offers 重试下一页",
                  QStringLiteral("enabled=%1 text=%2 tooltip=%3 sameRow=%4 expanded=%5 page=%6")
                      .arg(nextPage->isEnabled())
                      .arg(nextPage->text(), nextPage->toolTip())
                      .arg(tree->topLevelItemCount() > 0 && tree->topLevelItem(0) == oldRow)
                      .arg(oldRow->isExpanded())
                      .arg(pageLabel->text()));
            api.searchStatus = 200;
            api.searchBody = QByteArrayLiteral(R"({"data":[
              {"id":2990000000,"name":"Page one","slug":"page-one"},
              {"id":2990000001,"name":"Page two","slug":"page-two"}
            ],"pagination":{"index":1,"pageSize":20,"resultCount":2,"totalCount":3}})");
            nextPage->click();
            const bool paged = pumpUntil([&] {
                return tree->topLevelItemCount() == 2 && pageLabel->text() == QStringLiteral("第 2 页");
            }, 5000);
            const auto pageRequests = api.requests.filter(QStringLiteral("searchFilter=page-one"))
                                                   .filter(QStringLiteral("index=1"));
            check(paged && tree->topLevelItem(0)->text(0) == QStringLiteral("Page one") &&
                      tree->topLevelItem(1)->text(0) == QStringLiteral("Page two") &&
                      prevPage->isEnabled() && !nextPage->isEnabled() &&
                      pageRequests.size() == 2 &&
                      pageRequests.filter(QStringLiteral("gameVersion=1.21.1")).size() == 2,
                  "「重试下一页」重试的是下一页，成功后就换成那一页（不再追加到旧列表）",
                  pageRequests.join(QLatin1Char('\n')));
            if (paged) {
                api.requests.clear();
                prevPage->click();
                const bool back = pumpUntil([&] {
                    return tree->topLevelItemCount() == 1 &&
                           pageLabel->text() == QStringLiteral("第 1 页");
                }, 5000);
                check(back && tree->topLevelItem(0)->text(0) == QStringLiteral("Page one") &&
                          api.requests.isEmpty() && !prevPage->isEnabled(),
                      "Going back re-renders the cached page without another request");
            }
        }

        // ---- 一站在飞时也能翻页；慢站迟到的游标补进当前页 ----
        const int allIndex = sourceCombo->findData(QStringLiteral("all"));
        const int cfIndexValue = sourceCombo->findData(QStringLiteral("curseforge"));
        check(allIndex >= 0 && cfIndexValue >= 0, "Resource search offers 全部 / CurseForge");
        if (allIndex >= 0) {
            sourceCombo->setCurrentIndex(allIndex);
            api.holdCurseForgeSearchReplies = true;
            api.requests.clear();
            api.searchBody = QByteArrayLiteral(R"({"data":[{"id":2990000010,"name":"Combined CF"}],
              "pagination":{"index":0,"pageSize":20,"resultCount":1,"totalCount":3},
              "hits":[{"project_id":"mr-first","title":"Combined MR"}],"offset":0,"limit":20,"total_hits":2})");
            searchEdit->setText(QStringLiteral("slow-cf-fixture"));
            searchButton->click();
            const bool fastPlatformShown = pumpUntil([&] {
                return tree->topLevelItemCount() == 1 && nextPage->isEnabled();
            }, 5000);
            check(fastPlatformShown,
                  "CurseForge 还在路上时，先回来的平台已经能翻页（不再等另一站回信）");
            if (fastPlatformShown) {
                nextPage->click();
                check(pumpUntil([&] { return pageLabel->text() == QStringLiteral("第 2 页"); }, 3000),
                      "CurseForge 未回时点击下一页能立刻翻过去");
                check(api.requests.filter(QStringLiteral("/v1/mods/search?"))
                          .filter(QStringLiteral("index=1")).isEmpty(),
                      "还没有 CurseForge 的下一页游标时不乱发请求");
                api.holdCurseForgeSearchReplies = false;
                api.releaseSearchReplies();
                check(pumpUntil([&] { return tree->topLevelItemCount() >= 2; }, 5000),
                      "CurseForge 上一页迟到后把这一站补进当前页，不是整页缺席");
            }
            api.holdCurseForgeSearchReplies = false;
            api.releaseSearchReplies();
            sourceCombo->setCurrentIndex(cfIndexValue);
        }

        // ---- 预取：第一页一收尾就拉下一页，点过去不再等 ----
        if (cfIndexValue >= 0) {
            ResourceSearchController::setPrefetchNextPageForTest(true);
            sourceCombo->setCurrentIndex(cfIndexValue);
            api.searchBody = QByteArrayLiteral(R"({"data":[
              {"id":2990000000,"name":"Page one","slug":"page-one"}
            ],"pagination":{"index":0,"pageSize":20,"resultCount":1,"totalCount":3}})");
            api.requests.clear();
            searchEdit->setText(QStringLiteral("prefetch-fixture"));
            searchButton->click();
            const bool firstPage = pumpUntil([&] {
                return pageLabel != nullptr && pageLabel->text() == QStringLiteral("第 1 页") &&
                       nextPage->isEnabled();
            }, 5000);
            const bool prefetched = pumpUntil([&] {
                return api.requests.filter(QStringLiteral("index=1")).size() == 1;
            }, 5000);
            check(firstPage && prefetched, "第一页收尾后自动预取下一页");
            if (prefetched) {
                const int before = api.requests.filter(QStringLiteral("index=1")).size();
                nextPage->click();
                check(pumpUntil([&] {
                          return pageLabel != nullptr && pageLabel->text() == QStringLiteral("第 2 页") &&
                                 tree->topLevelItemCount() == 1;
                      }, 3000) &&
                          api.requests.filter(QStringLiteral("index=1")).size() == before,
                      "预取好的下一页点了就出来，不再重复请求");
            }
            ResourceSearchController::setPrefetchNextPageForTest(true);
        }
        searchEdit->clear();
        api.searchBody = originalSearchBody;
        api.requests.clear();
        searchButton->click();
        const bool filled = pumpUntil([tree] { return tree->topLevelItemCount() == 2; }, 10000);
        check(filled, "ZJ2 两条结果都摆上了（这一条不通，下面每一条都无从谈起）",
              QString::number(tree->topLevelItemCount()));
        if (!filled) {
            restoreBase();
            return;
        }

        QTreeWidgetItem *first = tree->topLevelItem(0);
        QTreeWidgetItem *second = tree->topLevelItem(1);
        tree->scrollToItem(first);
        const QRect firstRect =
            first == nullptr ? QRect() : tree->visualItemRect(first);
        const QRect arrowZone = VersionTreeDelegate::arrowRect(firstRect);
        check(first != nullptr && first->text(0) == QStringLiteral("Arizona") &&
                  first->childCount() == 2 && !first->isExpanded(),
              "ZJ3 第一行是那个模组、底下挂着两个游戏版本、而且是收着的",
              QStringLiteral("子项 %1").arg(first == nullptr ? -1 : first->childCount()));
        check(!firstRect.isEmpty() &&
                  firstRect.height() == VersionTreeDelegate::resourceRowHeight() &&
                  firstRect.contains(arrowZone.center()) &&
                  arrowZone.left() > firstRect.center().x(),
              "ZJ3 行矩形和箭头那一格都是真的（那一页是当前页、这一行也滚到了可见）"
              "—— 不然后面几条量的都是空气",
              QStringLiteral("行 %1x%2 箭头格 %3x%4")
                  .arg(firstRect.width())
                  .arg(firstRect.height())
                  .arg(arrowZone.width())
                  .arg(arrowZone.height()));

        // ---- ZJ3. 箭头那一格：点它是展开，**不是**进这一页 ----

        clickRow(tree, arrowZone.center());
        QApplication::processEvents();
        check(!overlay->isOpen(),
              "ZJ3 点箭头那一格**不开详情页**（那一格是展开/收起 —— 判据和代理画箭头是同一个"
              "arrowRect，两处各算一份就会错开，而错开的形状是「看着点的是箭头，其实进了一页」）");
        check(first->isExpanded(), "ZJ3 而它真的展开了（说明这一下确实落到了那一行上）");

        if (auto *series = first->child(0)) {
            const auto detailFiles = api.filesBody;
            api.filesBody = QByteArrayLiteral(R"({"data":[
                {"id":5100004,"fileName":"older.jar","gameVersions":["1.20.1","Forge"]},
                {"id":5100005,"fileName":"current.jar","gameVersions":["26.3","Forge"]}
            ]})");
            clickRow(tree, tree->visualItemRect(series).center());
            const bool loaded = pumpUntil([series] {
                return series->childCount() == 1 && series->child(0)->text(0) == QStringLiteral("current.jar");
            }, 5000);
            check(loaded && series->text(0) == QStringLiteral("26.x") &&
                      api.lastRequest().contains(QStringLiteral("index=0")) &&
                      api.lastRequest().contains(QStringLiteral("pageSize=50")) &&
                      !api.lastRequest().contains(QStringLiteral("gameVersion=")),
                  "ZJ3 下载树展开 26.x 时启用分页，清单取回后再按系列筛选", api.lastRequest());
            series->setExpanded(false);
            api.filesBody = detailFiles;
        }

        // ---- ZJ4. 点行体：开的是这一行那一页 ----
        const int requestsBeforeOpen = api.requests.size();
        // 看门狗：万一这一条路没把页面收掉，这一发在 12 秒后把它收掉。挂住比红更糟 ——
        // 挂住的话这一整跑一条结果都拿不到。
        // NOTE: 收的必须是**返回箭头**（= reject），不能是 `closeOverlay()`：后者不经过
        // 页面自己的 reject，收页钩子和页面收尾那一套都不跑。
        // NOTE: 用**停得掉**的定时器，不是 `QTimer::singleShot`：这一节正常走完只要几十
        // 毫秒，留一发 12 秒的定时器在队列里，它就会在**后面某一节**响 —— 那时候
        // 开着的可能是别人的一层页或者一条提示，它照着"返回箭头"按下去，红的却是
        // 那一节（测试自己两只手打架，见 `g_modalHandlerGeneration` 那段同一个道理）。
        QTimer watchdog;
        watchdog.setSingleShot(true);
        watchdog.setInterval(12000);
        QObject::connect(&watchdog, &QTimer::timeout, &w, [overlay] {
            if (!overlay->isOpen()) {
                return;
            }
            if (auto *box = overlay->findChild<InlineMessageBox *>()) {
                box->close();  // 提示那一层（它也一样只认 finished）
            }
            if (auto *back =
                    overlay->findChild<QPushButton *>(OverlayHost::overlayBackButtonName())) {
                back->click();
            }
        });
        watchdog.start();
        // 检查员：**点完再排**，而且没开起来就**再排自己一轮**。
        // NOTE: 为什么不能排在点之前：产品那句
        // `QTimer::singleShot(0, this, …)` 和这一发是同一个东西 —— 带 context 的
        // 零间隔在 Qt 里走的是 `QMetaObject::invokeMethod(Qt::QueuedConnection)`，
        // 一条投递事件，**不建定时器**（见 qtimer.cpp 的 singleShotImpl：
        // `msec == 0 && receiver` 那一支直接投递）。同一个队列里先排的先跑，于是
        // 点之前排的那一发必然跑在开页那一发**前面**，看到的是"还没开页"。
        // 更坏的是那一页是**建一次留着**的（`m_resourceDetailPage`，见
        // setupResourceDetailPage），`findChild` 会把**上一次**的内容原样交出来 ——
        // 于是"点第二行看到的是第一行的名字"这种真 bug 恰好被这一条盖住。
        int openTries = 0;
        bool inspected = false;
        std::function<void()> inspect;
        inspect = [&]() {
            if (!overlay->pageOpen() && ++openTries <= 50) {
                // 还没开起来：再排自己一轮。两种推迟机制（投递事件 / 真定时器）下都对 ——
                // 真正跑这一发的是**开起来之后**那一趟事件循环。
                QTimer::singleShot(0, &w, inspect);
                return;
            }
            inspected = true;
            ResourceDetailPage *page = w.findChild<ResourceDetailPage *>();
            check(page != nullptr && overlay->pageOpen(),
                  "ZJ4 详情页那一份真的建出来了，而且就开在**覆盖层那一层**上"
                  "（不是独立窗口，见用户那条总目标）",
                  page == nullptr ? QStringLiteral("没有这一份")
                                  : QStringLiteral("有这一份，但没开着"));
            if (page == nullptr) {
                if (auto *back =
                        overlay->findChild<QPushButton *>(OverlayHost::overlayBackButtonName())) {
                    back->click();
                }
                return;  // 后面每一条都要读这一页，读不了就别往下走
            }
            const QLabel *title =
                overlay->findChild<QLabel *>(OverlayHost::overlayTitleLabelName());
            check(title != nullptr && title->text() == QStringLiteral("Arizona"),
                  "ZJ4 页眉上写的是**这一行**那个资源名（用户要的「上方写名字」）",
                  title == nullptr ? QString() : title->text());
            check(page->titleText() == QStringLiteral("Arizona") &&
                      page->openButtonText() == QStringLiteral("转到 CurseForge"),
                  "ZJ4 头卡那颗按钮跟着这一行的来源走（这一行是 CurseForge 搜出来的）",
                  page->openButtonText());

            const bool loaded = pumpUntil([page] { return page->versionRowCount() == 3; }, 10000);
            check(loaded, "ZJ4 版本清单回来了并摆上了（三条）",
                  QString::number(page->versionRowCount()));

            // 中间那一排 chip 同步使用版本清单声明的游戏版本。
            const QList<QPushButton *> chips = page->chips();
            QStringList chipKeys;
            for (int i = 0; i < chips.size(); ++i) {
                chipKeys.append(page->chipKeyAt(i));
            }
            const auto chipIndexOf = [&page](const QString &wanted) {
                for (int i = 0; i < page->chips().size(); ++i) {
                    if (page->chipKeyAt(i) == wanted) {
                        return i;
                    }
                }
                return -1;
            };
            check(chips.size() == 3 && page->chipKeyAt(0).isEmpty() &&
                      page->chipTextAt(0) == QStringLiteral("全部") &&
                      chipKeys == QStringList({QString(), QStringLiteral("1.21"),
                                               QStringLiteral("1.20")}) &&
                      page->currentChip().isEmpty(),
                  "★ ZJ4 顶排是「全部」+ 这一行声明过的两个**大版本**（1.21、1.20，不是 1.21.1 "
                  "这种细版本），而且停在「全部」上",
                  chipKeys.join(QStringLiteral("|")));

            saveDetailShot(QStringLiteral("detail-all"));
            check(page->placeholderText().isEmpty(),
                  "ZJ4 回来之后那句「正在读版本列表…」撤掉了（留着的话用户会以为一直在读）",
                  page->placeholderText());
            check(page->groupCount() == 2 &&
                      page->groupTitleAt(0) == QStringLiteral("Forge 1.21.1") &&
                      page->groupTitleAt(1) == QStringLiteral("Forge 1.20.1") &&
                      !page->groupExpandedAt(0) && !page->groupExpandedAt(1),
                  "★★ ZJ4 按「加载器 + 游戏版本」分成两组、新的在前，**默认两组都收着**（点标题行才展开）",
                  page->groupTitleAt(0) + QStringLiteral(" / ") + page->groupTitleAt(1));
            check(api.requests.size() == requestsBeforeOpen + 1 &&
                      api.lastRequest().contains(QStringLiteral("/v1/mods/1546263/files")) &&
                      !api.lastRequest().contains(QStringLiteral("gameVersion=")),
                  "ZJ4 开页只发了一发，而且是「整份清单」那一发（地址里**不带** gameVersion ="
                  "不筛）—— 带上它的话，用户看到的是「这一档下的版本」，而不是这个资源的全部",
                  api.lastRequest());

            QTreeWidget *list = page->versionList();
            QTreeWidgetItem *g0 = list == nullptr ? nullptr : list->topLevelItem(0);
            QTreeWidgetItem *r0 = g0 == nullptr ? nullptr : g0->child(0);
            QTreeWidgetItem *r1 = g0 == nullptr ? nullptr : g0->child(1);
            const QString r0Key =
                r0 == nullptr ? QString() : r0->data(0, ResourceDetailPage::rowKeyRole()).toString();
            // 第一行是**发布日期最新**的那一条（`1.1.0-beta`，9 月 10 日）：解析完按
            // `fileDate` 倒序排过（#349），不是接口给的顺序。
            check(r0 != nullptr && r0Key == QStringLiteral("5100007") &&
                      r0->text(0) == QStringLiteral("1.1.0-beta for Forge 1.21.1") &&
                      !r0->data(0, MainWindowUI::rowSubTextRole()).toString().isEmpty(),
                  "ZJ4 行上那把钥匙是**版本 id**（不是行号 / 不是行位置），正文写的是版本号，"
                  "小字那一截也在；第一行是发布日期最新的那一条",
                  r0Key);
            const QVariant mark0 =
                r0 == nullptr ? QVariant() : r0->data(0, MainWindowUI::rowIconRole());
            const QVariant mark1 =
                r1 == nullptr ? QVariant() : r1->data(0, MainWindowUI::rowIconRole());
            const QPixmap pix0 = mark0.value<QPixmap>();
            const QPixmap pix1 = mark1.value<QPixmap>();
            check(!pix0.isNull() &&
                      pix0.size() == QSize(ResourceDetailMarks::badgeSize(),
                                           ResourceDetailMarks::badgeSize()) &&
                      !pix1.isNull() && pix0.toImage() != pix1.toImage(),
                  "ZJ4 两行的渠道方块不一样（这一版是正式版、那一版是测试版）—— 渠道从接口"
                  "那一路真的传到了这一格",
                  QStringLiteral("%1x%2").arg(pix0.width()).arg(pix0.height()));

            // ---- ZJ5. 点一颗 chip：本地筛，一个请求都不发 ----
            const int requestsBeforeChip = api.requests.size();
            const int chip121 = chipIndexOf(QStringLiteral("1.21"));
            check(chip121 > 0, "ZJ5 找得到「1.21」那一颗（0 号恒是「全部」）");
            if (chip121 > 0) {
                chips.at(chip121)->click();
            }
            QApplication::processEvents();
            check(api.requests.size() == requestsBeforeChip,
                  "ZJ5 点 chip **一个请求都不发**（在这一排上筛，就是拿已经在手里的清单筛一遍，"
                  "不是按这一档再问一次接口）",
                  api.lastRequest());
            check(page->currentChip() == QStringLiteral("1.21") && page->chips().at(chip121)->isChecked() &&
                      page->groupCount() == 1 && page->versionRowCount() == 2 &&
                      page->groupTitleAt(0) == QStringLiteral("Forge 1.21.1"),
                  "★★ ZJ5 点 1.21：按这个大版本筛，下面只剩属于 1.21 的那一个文件分组（两条）",
                  QStringLiteral("%1 组 %2 条").arg(page->groupCount()).arg(page->versionRowCount()));
            check(!page->groupExpandedAt(0),
                  "★ ZJ5 筛出来的文件分组仍是收着的（不是从实例进来的，没有预选版本）");
            saveDetailShot(QStringLiteral("detail-series121"));
            // 展开、收起那个文件分组：顶排选中的大版本不变、也不重新筛。
            if (list != nullptr && list->topLevelItem(0) != nullptr) {
                list->topLevelItem(0)->setExpanded(true);
                QApplication::processEvents();
                check(page->groupExpandedAt(0) && page->currentChip() == QStringLiteral("1.21") &&
                          page->chips().at(chip121)->isChecked() && page->groupCount() == 1,
                      "★★ ZJ5 展开文件分组：选中的 1.21 不变");
                saveDetailShot(QStringLiteral("detail-series121-expanded"));
                list->topLevelItem(0)->setExpanded(false);
                QApplication::processEvents();
                check(!page->groupExpandedAt(0) && page->currentChip() == QStringLiteral("1.21") &&
                          page->groupCount() == 1,
                      "★★ ZJ5 再收起：筛选条件仍不变");
            }
            const int chip120 = chipIndexOf(QStringLiteral("1.20"));
            if (chip120 > 0) {
                chips.at(chip120)->click();
            }
            QApplication::processEvents();
            check(page->groupCount() == 1 && page->versionRowCount() == 1 &&
                      page->groupTitleAt(0) == QStringLiteral("Forge 1.20.1"),
                  "ZJ5 换一档换一份（1.20.1 那一条只落在 1.20 这一档下）",
                  QStringLiteral("%1 组 %2 条").arg(page->groupCount()).arg(page->versionRowCount()));

            // ---- ZJ5b. 前置名字**问不着**的时候，不许原地重发（R3）----
            //
            // 最上面那一版声明了一条必装前置（999001），而假接口对 `POST /v1/mods` 答的是
            // 「200 + 空数组」= 查询成功、一条都没有（项目被删 / 限流 / 网络没通都是这一档）。
            // 旧代码回来一次就往缓存里找不到名字、`unknownIds` 还是那几个，于是**立刻再发
            // 一发**同一把钥匙的请求 —— 详情页开着的时候就一直在打接口。
            {
                const bool asked = pumpUntil([&api] { return api.projectBatchHits >= 1; }, 10000);
                check(asked, "ZJ5b 前置的名字真的去问了（这一发是 `POST /v1/mods`）",
                      QStringLiteral("%1 发").arg(api.projectBatchHits));
                const int settled = api.projectBatchHits;
                // 再转 600 毫秒事件循环（判据永远是假 ⇒ 等满就回）：
                // 旧代码的"回去一次就再发一发"是在这一个窗口里发生的。
                pumpUntil([] { return false; }, 600);
                check(api.projectBatchHits == settled && settled == 1,
                      "★ ZJ5b 回来的是空表（问不着）——**不许**再发第二发（问一次算数）",
                      QStringLiteral("%1 发").arg(api.projectBatchHits));
            }
            chips.at(0)->click();
            QApplication::processEvents();
            check(page->currentChip().isEmpty() && page->groupCount() == 2 &&
                      page->versionRowCount() == 3,
                  "ZJ5 「全部」点回去又是整份（筛的是「摆出来的那一份」，不是把清单删了）",
                  QStringLiteral("%1 组 %2 条").arg(page->groupCount()).arg(page->versionRowCount()));

            // ---- ZJ6. 点某一版：没有主页默认值也能打开目标选择器 ----
            installed->setCurrentIndex(-1);
            QApplication::processEvents();
            check(installed->currentIndex() < 0,
                  "ZJ6 前提：主页没有选中的实例",
                  QString::number(installed->currentIndex()));
            QTreeWidgetItem *g1 = list == nullptr ? nullptr : list->topLevelItem(1);
            QTreeWidgetItem *target = g1 == nullptr ? nullptr : g1->child(0);
            if (g1 != nullptr) {
                g1->setExpanded(true);  // 文件分组默认收着，点行之前先摊开
            }
            if (list != nullptr && target != nullptr) {
                list->scrollToItem(target);
            }
            const QRect targetRect = target == nullptr ? QRect() : list->visualItemRect(target);
            const QString targetKey = target == nullptr
                                          ? QString()
                                          : target->data(0, ResourceDetailPage::rowKeyRole())
                                                .toString();
            check(target != nullptr && !targetRect.isEmpty() &&
                      targetKey == QStringLiteral("5100011"),
                  "ZJ6 要点的这一条在**第二组**里（它的 id 和行号、组号全都不一样）", targetKey);
            if (target != nullptr && !targetRect.isEmpty()) {
                dismissNextPrompt();
                clickRow(list, targetRect.center());
                QApplication::processEvents();
                check(g_modalTitle == QStringLiteral("目标实例"),
                      "ZJ6 点版本行打开内置目标选择器，取消不启动安装",
                      g_modalTitle + QStringLiteral(" / ") + g_modalText);
                check(overlay->pageOpen(),
                      "ZJ6 选择器是叠在详情页上的，取消后详情页还在"
                      "（不是把用户踢回列表）");
            }

            // 收工：点返回箭头（见 OverlayHost::showPage，箭头 = reject）。
            if (auto *back =
                    overlay->findChild<QPushButton *>(OverlayHost::overlayBackButtonName())) {
                back->click();
            } else {
                overlay->closeOverlay();
            }
        };
        clickRow(tree, firstRect.center());  // 产品那一发在这一句里排上队
        QTimer::singleShot(0, &w, inspect);  // 所以这一发排在它后面
        QApplication::processEvents();
        watchdog.stop();
        check(inspected,
              "ZJ4 那一页真的开起来了（下面那些读数全建立在这一点上：没开起来的话它们量的是"
              "空气，而红的会是别处 —— 比如「上一次那一页」留下的名字）");
        check(first->isExpanded(),
              "ZJ4 点行体进页面那一下**不会顺手把这一行收起来**（按下/松开/双击三发都被"
              "MainWindow 吃掉了）");

        // ---- ZJ7. 再点第二行：开的是**它自己**那一页 ----
        // 钉的是"按 iconKey 认行"。认错了的症状是"点第二个资源看到的还是第一个的名字/chip"，
        // 而且一切都正常地跑着 —— 界面上没有人会报警。
        QString secondTitle;
        int secondChips = -1;
        api.filesStatus = 503;
        QTimer watchdog7;  // 同上：停得掉的那种
        watchdog7.setSingleShot(true);
        watchdog7.setInterval(12000);
        QObject::connect(&watchdog7, &QTimer::timeout, &w, [overlay] {
            if (!overlay->isOpen()) {
                return;
            }
            if (auto *box = overlay->findChild<InlineMessageBox *>()) {
                box->close();
            }
            if (auto *back =
                    overlay->findChild<QPushButton *>(OverlayHost::overlayBackButtonName())) {
                back->click();
            }
        });
        watchdog7.start();
        int secondTries = 0;
        // ZJ10（导航那三下）的两格读数**必须放在外面**：第三下之后整层的收尾
        // （`closeOverlay()`）排在那一层的嵌套事件循环**返回之后**，而那一节自己是卡在
        // 那个循环的回调里跑的 —— 在它里面读，读到的是"还没收"。
        int navDismissCount = 0;
        bool navDismissTried = false;
        std::function<void()> inspectSecond;
        inspectSecond = [&]() {
            if (!overlay->pageOpen() && ++secondTries <= 50) {
                QTimer::singleShot(0, &w, inspectSecond);  // 同上：点完再排 + 没开起来再等一轮
                return;
            }
            if (!overlay->pageOpen()) {
                // 没开起来就把读数写成一句人话：`findChild` 交出来的那一份是**建一次留着**
                // 的，它肚里装的还是上一次那一页 —— 直接读它正好会把这个检查要抓的形状
                // （点第二行看到第一行）当成"通过"。
                secondTitle = QStringLiteral("（详情页没开起来）");
                return;
            }
            ResourceDetailPage *page = w.findChild<ResourceDetailPage *>();
            secondTitle = page == nullptr ? QString() : page->titleText();
            if (page != nullptr) {
                const auto errorLayer = [page] { return LoadingState::overlay(page->versionList()); };
                const bool failed = pumpUntil([&] {
                    return errorLayer() && errorLayer()->property("state").toString() == QStringLiteral("error");
                }, 10000);
                auto *snapshots = page->findChild<QCheckBox *>(ResourceDetailPage::showSnapshotsCheckBoxName());
                if (snapshots) snapshots->click();
                auto *retry = page->findChild<QPushButton *>(LoadingState::retryButtonName());
                check(failed && snapshots && snapshots->isChecked() && errorLayer() &&
                          errorLayer()->property("state").toString() == QStringLiteral("error") &&
                          errorLayer()->accessibleName().contains(QStringLiteral("503")) &&
                          page->chips().size() == 1 && retry && retry->isVisible(),
                      "ZJ7 版本请求失败后切换快照仍显示 HTTP 503 和重试入口");
                if (snapshots) snapshots->click();
                api.filesStatus = 200;
                if (retry) retry->click();
                const bool retried = pumpUntil([page] { return page->versionRowCount() == 3; }, 10000);
                check(retried, "ZJ7 重试重新请求版本清单");
                secondChips = page->chips().size();
            }

            // ---- ZJ9. 这一页上方那颗「显示快照版」勾选框（端到端） ----
            //
            // 要求：「上方栏加一个显示快照版勾选框，更改以后自动刷新版本列表」。这一节量的
            // 就是后面那半句"自动刷新"：拨一下之后 chip 那一排**整个换一份**（折 ↔ 不折是两份
            // 不一样的表），而用户正按着的那一颗要**换算到新表上**（还在就留着、只在那一档里
            // 就换成同一个大版本的说法）—— 换算错了的症状是"整排 chip 都不亮、列表却少了一半"。
            //
            // 第二行这条线（1.21.1 + 1.21.2-pre1）是**唯一**一条带快照的：顶排的 key 是大版本，
            // 快照和正式版同属 1.21，所以拨这颗勾顶排不变、按着的 1.21 不动。
            // NOTE: 每一次拨动之后 chip 那些按钮**是新的**（setChips 把它们整个重建），所以
            // 下面一律按 key 现找现点，不留下任何一颗旧的按钮指针。
            if (page != nullptr && overlay->pageOpen()) {
                const auto chipKeys = [page] {
                    QStringList keys;
                    for (int i = 0; i < page->chips().size(); ++i) {
                        keys.append(page->chipKeyAt(i));
                    }
                    return keys;
                };
                const auto clickChip = [page](const QString &key) {
                    const QList<QPushButton *> now = page->chips();
                    for (int i = 0; i < now.size(); ++i) {
                        if (page->chipKeyAt(i) == key) {
                            now.at(i)->click();
                            return true;
                        }
                    }
                    return false;
                };
                auto *box =
                    page->findChild<QCheckBox *>(ResourceDetailPage::showSnapshotsCheckBoxName());
                check(box != nullptr && !box->isChecked(),
                      "ZJ9 开页那一下那颗勾是**不勾**的（用户原话「默认不勾选」）");
                // 这一页是**从下载页**点一行开出来的（哪怕点的是一个模组）
                // ⇒ 右上角那一格照旧是「显示快照版」。要求「而且和下载页有点区别，
                // **不要不小心把下载页改了**」—— 这一条就是那句话的判据：同一个页面对象，
                // 两条来路摆的东西不一样（见 MainWindow::DetailSource）。
                check(!page->modSettingsSlotShown() && box->isVisible() &&
                          page->modSettingsButton() != nullptr &&
                          !page->modSettingsButton()->isVisible(),
                      "★★ ZJ9 下载页点一行开出来的（这一行就是个模组）右上角照旧是"
                      "「显示快照版」—— 那颗「模组设置」只有从**实例的文件管理页**点一个模组"
                      "才摆，下载页一个字都不许改",
                      QStringLiteral("槽位=%1 勾选框露着=%2 模组设置露着=%3")
                          .arg(page->modSettingsSlotShown() ? QStringLiteral("模组设置")
                                                            : QStringLiteral("快照版"),
                               box->isVisible() ? QStringLiteral("是") : QStringLiteral("不是"),
                               page->modSettingsButton() != nullptr &&
                                       page->modSettingsButton()->isVisible()
                                   ? QStringLiteral("是")
                                   : QStringLiteral("不是")));
                check(chipKeys() == QStringList({QString(), QStringLiteral("1.21"), QStringLiteral("1.20")}),
                      "★ ZJ9 重试后用实际版本清单生成 1.21 和 1.20 两颗筛选项",
                      chipKeys().join(QStringLiteral("|")));
                // 版本清单：这一页开的那一发回来之后才有东西。
                const bool loaded =
                    pumpUntil([page] { return page->versionRowCount() == 3; }, 10000);
                check(loaded, "ZJ9 第二行那一页的版本清单也回来了（这一页开的那一发）",
                      QString::number(page->versionRowCount()));
                const int requestsBefore = api.requests.size();

                // ① 先落在 1.21 这一组上（这一档有两条）。
                check(clickChip(QStringLiteral("1.21")), "ZJ9 找得到「1.21」那一颗");
                QApplication::processEvents();
                check(page->currentChip() == QStringLiteral("1.21") &&
                          page->versionRowCount() == 2,
                      "ZJ9 前提：停在 1.21 上（这一档有两条）",
                      QStringLiteral("%1 条").arg(page->versionRowCount()));

                // ② 拨上：顶排的 key 是大版本，快照与正式版同属一组 ⇒ 那一排不变、按着的那一颗不动，
                // 列表重算后还是那两条。
                if (box != nullptr) {
                    box->click();
                }
                QApplication::processEvents();
                check(box != nullptr && box->isChecked() &&
                           chipKeys() == QStringList({QString(), QStringLiteral("1.21"), QStringLiteral("1.20")}) &&
                          page->currentChip() == QStringLiteral("1.21") &&
                          page->versionRowCount() == 2,
                      "★★ ZJ9 勾上之后顶排还是 1.21（快照归入所属大版本），按着的还是 1.21、"
                      "列表还是那两条（他留在他正看着的那条线上，列表也**重算**过了）",
                      QStringLiteral("chip 「%1」/ %2 条")
                          .arg(page->currentChip())
                          .arg(page->versionRowCount()));
                check(api.requests.size() == requestsBefore,
                      "★ ZJ9 拨这颗勾**一个请求都不发**（折与不折是拿已经在手里的那份清单算的）",
                      api.lastRequest());

                // ③ 拨回去：同样不变（来回两下都对）。
                if (box != nullptr) {
                    box->click();
                }
                QApplication::processEvents();
                check(box != nullptr && !box->isChecked() &&
                           chipKeys() == QStringList({QString(), QStringLiteral("1.21"), QStringLiteral("1.20")}) &&
                          page->currentChip() == QStringLiteral("1.21") &&
                          page->versionRowCount() == 2,
                      "ZJ9 再拨回去，按着的还是 1.21",
                      chipKeys().join(QStringLiteral("|")));

                // 收尾摆回不勾那一档（这一页是**建一次留着**的，下一次读它的人看到的该是
                // 默认那一档）。
                if (box != nullptr) {
                    box->click();
                }
                QApplication::processEvents();
            }

            // ---- ZJ10. 顶上那四颗导航按钮：切走 = 这一页收着，切回来 = 原样摆出来 ----
            //
            // 要求：切到别的选项卡时这一页自动收起；切回来原样摆出来 —— 连按着哪颗 chip、
            // 列表滚到哪儿都一起保留（四个选项卡都适用）。
            //
            // 这一节走**真按钮**（条上那四颗，`TitleBar::navButton()`），量的是那三下：
            // ① 切到别的选项卡 ⇒ 这一页**收着**（不是关掉：关掉的话"切回来还是原来那一页"
            // 就没了，用户再点回来只能重新开一遍）；
            // ② 再点回「下载」⇒ 原来那一页连"按着哪颗 chip、列表几条"一起回来；
            // ③ 站在「下载」上再点一下「下载」⇒ 回到这个功能的首页（那一层收掉）。
            if (page != nullptr && overlay->pageOpen()) {
                // 摆一个**说得出口的前提**：站到「1.21」那一颗上（这一档有两条）。上面
                // ZJ9 收尾那一下把它留在了折出来的 1.21.2 上（那一档下一条都没有）—— 照那个
                // 状态量"回来时一样不少"，两边都是"空"，量不出区别来。
                for (int i = 0; i < page->chips().size(); ++i) {
                    if (page->chipKeyAt(i) == QStringLiteral("1.21")) {
                        page->chips().at(i)->click();
                    }
                }
                QApplication::processEvents();
                const int chipsBeforeNavigation = page->chips().size();
                check(page->currentChip() == QStringLiteral("1.21") &&
                          page->versionRowCount() == 2,
                      "ZJ10 前提：站到「1.21」那一颗上（这一档有两条）",
                      QStringLiteral("%1 条").arg(page->versionRowCount()));
                QTabWidget *navTabs = w.ui() == nullptr ? nullptr : w.ui()->getTabWidget();
                TitleBar *strip = w.ui() == nullptr ? nullptr : w.ui()->titleBar();
                auto *homeNav = strip == nullptr ? nullptr
                                                 : strip->navButton(MainWindowUI::homeTabIndex());
                auto *downloadNav =
                    strip == nullptr ? nullptr : strip->navButton(MainWindowUI::downloadTabIndex());
                check(navTabs != nullptr && homeNav != nullptr && downloadNav != nullptr &&
                          navTabs->currentIndex() == MainWindowUI::downloadTabIndex(),
                      "ZJ10 前提：条上那四颗导航按钮在、现在正站在「下载」上",
                      QStringLiteral("tab %1 / 条上 %2 颗")
                          .arg(navTabs != nullptr ? navTabs->currentIndex() : -1)
                          .arg(strip != nullptr ? strip->navCount() : -1));
                if (navTabs != nullptr && homeNav != nullptr && downloadNav != nullptr) {
                    homeNav->click();
                    QApplication::processEvents();
                    check(navTabs->currentIndex() == MainWindowUI::homeTabIndex() &&
                              overlay->pageOpen() && overlay->parked() && !overlay->isVisible(),
                          "★★ ZJ10 切到别的选项卡 = 这一页**收着**（开着、但不露面 —— "
                          "不是关掉，那一页还卡在它自己的事件循环里等着人回去）",
                          QStringLiteral("tab %1 / parked %2 / 可见 %3")
                              .arg(navTabs->currentIndex())
                              .arg(overlay->parked())
                              .arg(overlay->isVisible()));
                    // 收着的时候**不许按住**下面那一页：用户正要用它。
                    check(navTabs->currentWidget() != nullptr && navTabs->currentWidget()->isEnabled(),
                          "★ ZJ10 收着的时候底下那一页是活的（收起来的层没盖住任何东西）");
                    check(page->titleText() == secondTitle &&
                              page->currentChip() == QStringLiteral("1.21") &&
                              page->versionRowCount() == 2,
                          "★ ZJ10 收着的是**原来那一页**（连按着哪颗 chip、列表几条都在）",
                          QStringLiteral("「%1」/ chip 「%2」/ %3 条")
                              .arg(page->titleText())
                              .arg(page->currentChip())
                              .arg(page->versionRowCount()));

                    downloadNav->click();
                    QApplication::processEvents();
                    check(navTabs->currentIndex() == MainWindowUI::downloadTabIndex() &&
                              overlay->pageOpen() && !overlay->parked() && overlay->isVisible(),
                          "★★ ZJ10 再点回「下载」= 原来那个界面原样摆出来"
                          "（用户原话「那就回到下载 sodium 界面」）",
                          QStringLiteral("tab %1 / parked %2")
                              .arg(navTabs->currentIndex())
                              .arg(overlay->parked()));
                    check(page->currentChip() == QStringLiteral("1.21") &&
                              page->versionRowCount() == 2 && page->chips().size() == chipsBeforeNavigation,
                          "★ ZJ10 回来时那一页的状态一样不少（chip 还是按着的那一颗、列表还是"
                          "那两条、那一排还是折过的那一份 —— 一个请求都不发）",
                          QStringLiteral("chip 「%1」/ %2 条")
                              .arg(page->currentChip())
                              .arg(page->versionRowCount()));

                    // ③ 站在「下载」上再点一下「下载」= 回到这个功能的首页。★ 收的必须是
                    // **返回箭头那一发**（`dismiss()` 发的就是它）：`closeOverlay()` 不经过
                    // 页面自己的 reject，收页钩子和页面收尾都不跑。（`backPressed` 只有返回
                    // 箭头和这一发会发，而这一节里返回箭头一次都没点过 ⇒ 数到的就是这一发。）
                    // NOTE: 这里只量"那一发发出来了没有"。整层收干净是这一发里的事
                    // （`reject ⇒ finished ⇒ closeOverlay`），但那一条判据放在后面读，
                    // 免得和这一发混在一起。
                    const QMetaObject::Connection navSpy = QObject::connect(
                        overlay, &OverlayHost::backPressed, overlay,
                        [&navDismissCount] { ++navDismissCount; });
                    const int requestsBeforeDismiss = api.requests.size();
                    downloadNav->click();
                    QApplication::processEvents();
                    check(navDismissCount == 1,
                          "★★ ZJ10 站在「下载」上再点一下「下载」= 发的是**返回箭头那一发**"
                          "（用户原话「在下载页点击 下载（顶上那个，不是下载确认键），那就回到"
                          "下载页的首页」）",
                          QStringLiteral("发了 %1 次").arg(navDismissCount));
                    check(navTabs->currentIndex() == MainWindowUI::downloadTabIndex() &&
                              api.requests.size() == requestsBeforeDismiss,
                          "ZJ10 那一下只收那一层：选项卡没动、也没有顺手再问一次接口");
                    QObject::disconnect(navSpy);
                    navDismissTried = true;
                }
            }

            // NOTE: ZJ10 走到第三下（导航收页）时这一发就免了 —— 那一页已经在收尾的路上，
            // 再照它按一下返回箭头就是同一件事做第二遍。
            if (!navDismissTried) {
                if (auto *back =
                        overlay->findChild<QPushButton *>(OverlayHost::overlayBackButtonName())) {
                    back->click();
                } else {
                    overlay->closeOverlay();
                }
            }
        };
        tree->scrollToItem(second);
        // 先转一趟：`scrollToItem` 之后行矩形要等布局重算才是新的，不然后面按坐标伪造的
        // 那一发点的是**老位置**（点到的可能是别的行，甚至是第一行）。
        QApplication::processEvents();
        const QRect secondRect = second == nullptr ? QRect() : tree->visualItemRect(second);
        check(second != nullptr && !secondRect.isEmpty() &&
                  tree->viewport()->rect().contains(secondRect.center()),
              "ZJ7 第二行也在屏幕上（矩形是真的，而且这一格落在视口里 —— 不然后面那一发伪造的"
              "鼠标事件落不到它身上，红的却会是「名字对不上」）",
              QStringLiteral("行 %1x%2 视口 %3x%4")
                  .arg(secondRect.width())
                  .arg(secondRect.height())
                  .arg(tree->viewport()->width())
                  .arg(tree->viewport()->height()));
        if (second != nullptr && !secondRect.isEmpty()) {
            clickRow(tree, secondRect.center());
            QTimer::singleShot(0, &w, inspectSecond);
            QApplication::processEvents();
        }
        watchdog7.stop();
        check(secondTitle == QStringLiteral("第二个模组") && secondChips == 3,
              "ZJ7 点第二行开的是第二行那一页（名字对得上，顶排按实际清单显示两个大版本"
              "—— 1.21.1 和 1.21.2-pre1 同属 1.21；第一行那页是 3 颗，认错行就会是 3）",
              secondTitle + QStringLiteral(" / chip ")
                  + QString::number(secondChips));
        check(!overlay->isOpen(), "ZJ7 收干净了");
        // ZJ10 的收尾：第三下导航发的那一发**真的把整层收干净了**。要在这里读 —— ZJ10
        // 自己是在定时器回调里跑的，那一发之后的收尾不在它那段代码里；换到这一节读，
        // 两件事分得开。这一条要是坏了，症状是"点一下导航，那一页还占着内容区"。
        check(!navDismissTried || (navDismissCount == 1 && !overlay->isOpen()),
              "★★ ZJ10 那一下之后这一层真的收干净了（回到这个功能的首页）",
              QStringLiteral("发了 %1 次 / isOpen %2")
                  .arg(navDismissCount)
                  .arg(overlay->isOpen()));

        // ---- #544：头卡那颗「转到 XXX」跟着版本来源下拉框走 ----
        {
            // 百科索引读的是本地数据根，换到临时目录，不碰本机那一份。
            QTemporaryDir dataRoot;
            const QString previousDataRoot = AppPaths::localDataRootOverride();
            AppPaths::setLocalDataRootOverride(dataRoot.path());
            QFile map(dataRoot.filePath(QStringLiteral("mod-map.json")));
            check(map.open(QIODevice::WriteOnly), "#544 临时数据根里写得进百科索引");
            map.write(R"({"format":1,"entries":[
              {"mcmod_id":99100001,"curseforge_id":1546263,"modrinth_id":"ArzTest1",
               "modrinth":["https://modrinth.com/mod/arizona-a","https://modrinth.com/mod/arizona-b"]},
              {"mcmod_id":99100002,"curseforge_id":2990000020,"modrinth_id":"NopTest1"},
              {"mcmod_id":99100003,"curseforge_id":2990000021,
               "modrinth":["https://modrinth.com/mod/only-other"]},
              {"mcmod_id":99100004,"modrinth_id":"MrEntry1","curseforge_id":424242,
               "curseforge":["https://www.curseforge.com/minecraft/mc-mods/entry-a",
                             "https://www.curseforge.com/minecraft/mc-mods/entry-b"]}
            ]})");
            map.close();
            ModNameIndex::releaseLocal();
            UrlSpy spy;
            QDesktopServices::setUrlHandler(QStringLiteral("https"), &spy, "handle");

            const auto search = [&](const QString &source, const QByteArray &body, const QString &query) {
                sourceCombo->setCurrentIndex(sourceCombo->findData(source));
                api.searchBody = body;
                searchEdit->setText(query);
                searchButton->click();
            };
            const auto openRow = [&](const QString &name) -> ResourceDetailPage * {
                QTreeWidgetItem *item = nullptr;
                pumpUntil([&] {
                    const auto found = tree->findItems(name, Qt::MatchExactly);
                    item = found.isEmpty() ? nullptr : found.first();
                    return item != nullptr;
                }, 5000);
                if (item == nullptr) return nullptr;
                tree->scrollToItem(item);
                QApplication::processEvents();
                clickRow(tree, tree->visualItemRect(item).center());
                if (!pumpUntil([&] { return overlay->pageOpen(); }, 5000)) return nullptr;
                return w.findChild<ResourceDetailPage *>();
            };
            const auto closePage = [overlay] {
                if (auto *back = overlay->findChild<QPushButton *>(OverlayHost::overlayBackButtonName()))
                    back->click();
                QApplication::processEvents();
            };
            // 按一下头卡那颗按钮，回它要打开的网址（没摆 = 空串）。
            const auto openedBy = [&spy](ResourceDetailPage *page) {
                spy.urls.clear();
                auto *button = page->findChild<QPushButton *>(ResourceDetailPage::openButtonName());
                if (button != nullptr && !button->isHidden()) button->click();
                return spy.urls.join(QLatin1Char('|'));
            };
            const auto shows = [&openedBy](ResourceDetailPage *page, const QString &label, const QString &url) {
                return page->openButtonText() == label && openedBy(page) == url;
            };
            const auto state = [&openedBy](ResourceDetailPage *page) {
                return page->openButtonText() + QStringLiteral(" / ") + openedBy(page);
            };
            // 焦点停在下拉框上按方向键，和用户用键盘换来源是同一条路。
            const auto arrow = [](QComboBox *combo, int key) {
                QKeyEvent press(QEvent::KeyPress, key, Qt::NoModifier);
                QApplication::sendEvent(combo, &press);
            };

            search(QStringLiteral("curseforge"), QByteArrayLiteral(R"({"data":[
              {"id":1546263,"name":"Arizona","slug":"arizona"},
              {"id":2990000020,"name":"No page","slug":"no-page"},
              {"id":2990000021,"name":"No slug"}
            ],"pagination":{"index":0,"pageSize":20,"resultCount":3,"totalCount":3}})"),
                   QStringLiteral("544-cf"));
            const QString cfUrl = QStringLiteral("https://www.curseforge.com/minecraft/mc-mods/arizona");
            if (ResourceDetailPage *page = openRow(QStringLiteral("Arizona"))) {
                auto *combo = page->findChild<QComboBox *>(QStringLiteral("resourceDetailVersionSource"));
                bool menuLeft = false;
                for (const auto *button : page->findChildren<QPushButton *>())
                    menuLeft = menuLeft || button->text() == QStringLiteral("…");
                check(!menuLeft, "#544 详情页上不再有「…」");
                check(shows(page, QStringLiteral("转到 CurseForge"), cfUrl),
                      "#544 进页时是进入时的来源", state(page));
                saveDetailShot(QStringLiteral("source-curseforge"));
                if (combo != nullptr && combo->count() == 2) {
                    combo->setFocus(Qt::TabFocusReason);
                    arrow(combo, Qt::Key_Down);
                    check(page->openButtonText() == QStringLiteral("转到 Modrinth") &&
                              w.focusWidget() == combo,
                          "#544 换来源那一下按钮立刻跟着换，焦点还在下拉框", page->openButtonText());
                    check(shows(page, QStringLiteral("转到 Modrinth"),
                                QStringLiteral("https://modrinth.com/mod/ArzTest1")),
                          "#544 索引给了多个网址时按项目编号打开（和版本列表同一个项目）", state(page));
                    pumpUntil([] { return false; }, 600);
                    check(page->openButtonText() == QStringLiteral("转到 Modrinth"),
                          "#544 版本列表回来（或没取到）之后按钮不变", state(page));
                    saveDetailShot(QStringLiteral("source-modrinth"));
                    arrow(combo, Qt::Key_Up);
                    check(shows(page, QStringLiteral("转到 CurseForge"), cfUrl), "#544 换回来也跟着换",
                          state(page));
                } else {
                    check(false, "#544 两个来源时有下拉框");
                }
                closePage();
            } else {
                check(false, "#544 开得出 Arizona 那一页");
            }

            if (ResourceDetailPage *page = openRow(QStringLiteral("No page"))) {
                auto *combo = page->findChild<QComboBox *>(QStringLiteral("resourceDetailVersionSource"));
                auto *button = page->findChild<QPushButton *>(ResourceDetailPage::openButtonName());
                if (combo != nullptr && button != nullptr && combo->count() == 2) {
                    arrow(combo, Qt::Key_Down);
                    check(button->isHidden() && page->openButtonText().isEmpty(),
                          "#544 选中的那家拼不出网址时不摆这颗按钮", state(page));
                    arrow(combo, Qt::Key_Up);
                    check(!button->isHidden() && page->openButtonText() == QStringLiteral("转到 CurseForge"),
                          "#544 换回有网址的来源又摆出来", state(page));
                } else {
                    check(false, "#544 两个来源时有下拉框");
                }
                closePage();
            } else {
                check(false, "#544 开得出 No page 那一页");
            }

            if (ResourceDetailPage *page = openRow(QStringLiteral("No slug"))) {
                auto *combo = page->findChild<QComboBox *>(QStringLiteral("resourceDetailVersionSource"));
                check(combo != nullptr && combo->isHidden() &&
                          shows(page, QStringLiteral("转到 Modrinth"),
                                QStringLiteral("https://modrinth.com/mod/only-other")),
                      "#544 只有一个来源、它拼不出网址时仍回退到另一家的链接", state(page));
                closePage();
            } else {
                check(false, "#544 开得出 No slug 那一页");
            }

            search(QStringLiteral("modrinth"), QByteArrayLiteral(
                       R"({"hits":[{"project_id":"MrEntry1","slug":"mr-entry","title":"MR entry"}],
                           "offset":0,"limit":20,"total_hits":1})"),
                   QStringLiteral("544-mr"));
            if (ResourceDetailPage *page = openRow(QStringLiteral("MR entry"))) {
                auto *combo = page->findChild<QComboBox *>(QStringLiteral("resourceDetailVersionSource"));
                if (combo != nullptr && combo->count() == 2) arrow(combo, Qt::Key_Down);
                check(shows(page, QStringLiteral("转到 CurseForge"),
                            QStringLiteral("https://www.curseforge.com/projects/424242")),
                      "#544 CurseForge 有多个网址时同样按项目编号打开", state(page));
                closePage();
            } else {
                check(false, "#544 开得出 MR entry 那一页");
            }

            QDesktopServices::unsetUrlHandler(QStringLiteral("https"));
            AppPaths::setLocalDataRootOverride(previousDataRoot);
            ModNameIndex::releaseLocal();
        }

        // 清单和单文件两条路径都要保留平台的不可用原因，并指出具体版本。
        auto *controller = w.findChild<ResourcePageController *>();
        check(controller != nullptr, "ZJ8 能取得资源详情控制器");
        if (controller) {
            controller->setup();
            auto &detailState = controller->state();
            detailState = {};
            detailState.open = true;
            detailState.kind = ResourceCatalog::Kind::Modpack;
            detailState.source = ResourceCatalog::Source::CurseForge;
            detailState.projectId = QStringLiteral("490660");
            detailState.title = QStringLiteral("Example");

            // 在同一事件循环内接连交付预览和完整清单，确保名字回信晚于两次渲染。
            const auto withDependency = ResourceCatalog::parseCurseForgeVersions(QByteArrayLiteral(
                R"({"data":[{"id":43,"fileName":"pack.zip","gameVersions":["1.20.1","Forge"],
                    "dependencies":[{"modId":999551,"relationType":3}]}]})"));
            const int before = api.projectBatchHits;
            api.projectBatchBody = QByteArrayLiteral(
                R"({"data":[{"id":999551,"name":"Late dependency","slug":"late-dependency"}]})");
            controller->setVersions(withDependency, {}, true);
            controller->setVersions(withDependency, {}, false);
            auto *dependencies = controller->page()->findChild<QLabel *>(ResourceDetailPage::dependenciesLabelName());
            check(dependencies && dependencies->text() == ModDependencies::detailPrerequisiteCountText(1),
                  "ZJ8 补齐清单后仍显示待查询的前置数量");
            check(pumpUntil([&] {
                      return dependencies && dependencies->text().contains(QStringLiteral("Late dependency"));
                  }, 5000) && api.projectBatchHits == before + 1,
                  "ZJ8 晚于完整清单的前置名称正常显示，同一项目只查一次",
                  dependencies ? dependencies->text() : QString());
            detailState.versions = ResourceCatalog::parseCurseForgeVersions(QByteArrayLiteral(R"({"data":[
                {"id":41,"displayName":"Pack 8.1","serverPackFileId":51},
                {"id":51,"isServerPack":true,"fileName":"blocked.zip","isAvailable":false},
                {"id":42,"displayName":"Pack 8.2","serverPackFileId":52},
                {"id":52,"isServerPack":true}]})"));
            const auto warningFor = [&](const QString &id, const QString &version) {
                PromptAnswerer prompts({0});
                prompts.start();
                controller->downloadServerPack(id);
                pumpUntil([&] { return !prompts.answered.isEmpty(); }, 5000);
                prompts.stop();
                return prompts.answered.size() == 1 && prompts.answered.first().title.contains(version) &&
                       prompts.answered.first().text.contains(QStringLiteral("文件不可用"));
            };
            api.singleFileHits = 0;
            api.singleFileStatus = 404;
            check(warningFor(QStringLiteral("41"), QStringLiteral("Pack 8.1")) && api.singleFileHits == 0,
                  "ZJ8 清单已标记服务端包不可用时显示版本和原因，不再查询单文件");
            api.singleFileStatus = 200;
            api.singleFileBody = QByteArrayLiteral(R"({"data":{"id":52,"modId":490660,"isServerPack":true,
                "fileName":"blocked.zip","isAvailable":false}})");
            check(warningFor(QStringLiteral("42"), QStringLiteral("Pack 8.2")) && api.singleFileHits == 1,
                  "ZJ8 清单只有文件号时补查，HTTP 200 但不可用仍提示对应版本和原因");
            detailState = {};
        }
    }

    restoreBase();
    check(!QSettings().contains(kBaseKey), "ZJ8 那个口子键还回去了（没留在沙盒里）");
}

