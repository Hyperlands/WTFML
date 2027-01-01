#include "Support.hpp"
#include "controllers/ResourceInstallController.hpp"
#include "controllers/DependencyPreview.hpp"
#include "download/DependencyInspection.hpp"
#include "manage/InstanceIconLookup.hpp"
#include "ui_check/modules/UiInstanceFilesTestHelpers.hpp"

#include <algorithm>
#include <QScopeGuard>
void runDependencyAndBatchTests() {
    // 那两项设置在盘上的名字。和 T25 一个规矩：这一节量的是"盘上那个键"，
    // 而 `LauncherSettings` 里那两个常量在匿名命名空间里、外面看不见，所以字面量写这儿。
    const QString kAutoIntoKey = QStringLiteral("Download/AutoIntoInstance");
    const QString kWarnKey = QStringLiteral("Download/WarnMissingDependencies");

    const QString originalDir = AppPaths::minecraftDir();
    QTemporaryDir root;
    check(root.isValid(), "T31.0 临时数据根目录建出来了");
    if (!root.isValid()) {
        return;
    }

    FakeLookupApi api;
    check(api.start(), "T31.0 假接口服务器起来了");

    {
        FakeLookupApi labels;
        check(labels.start(), "T31.0 前置名称使用独立本地接口");
        labels.modrinthProjectsReply = R"([{"id":"Library","title":"Friendly Library","slug":"library"}])";
        labels.extraGetReplies.insert(QStringLiteral("/v2/version/Pin42"),
            R"({"id":"Pin42","project_id":"Library","version_number":"4.2"})");
        labels.extraGetReplies.insert(QStringLiteral("/v2/version/Pin43"),
            R"({"id":"Pin43","project_id":"Other","version_number":"4.3"})");
        ResourceStore store;
        store.setModrinthApiBaseOverride(labels.modrinthBase());
        const auto source = ResourceCatalog::Source::Modrinth;
        ResourceCatalog::VersionEntry entry;
        entry.dependencies = {{QStringLiteral("Library"), QStringLiteral("Pin42"), QStringLiteral("required")},
                              {QStringLiteral("Library"), QStringLiteral("Pin43"), QStringLiteral("optional")}};
        DependencyPreview report(&store, QStringLiteral("modDependencyInspectionText"));
        report.observe(source, entry);
        report.observe(source, entry);
        int updates = 0;
        report.prepare({}, {}, [&] { ++updates; });
        auto *status = report.findChild<QLabel *>(QStringLiteral("modDependencyLookupStatus"));
        check(!report.findChild<QPushButton *>(QStringLiteral("modDependencyLookupNames")) &&
                  status && !status->isHidden() && labels.requests.isEmpty() && !updates,
              "T31.0 未知名称自动在后台补充，打开报告时直接显示已有内容");
        const bool received = pumpUntil([&] { return updates > 0 && status && status->isHidden(); }, 5000);
        const auto names = report.names.value(source);
        check(received && labels.requests.size() == 3 && labels.count(QStringLiteral("modrinth-projects")) == 1 &&
                  names.project(QStringLiteral("Library")) == QStringLiteral("Friendly Library") &&
                  names.release(QStringLiteral("Library"), QStringLiteral("Pin42")) == QStringLiteral("4.2") &&
                  names.release(QStringLiteral("Library"), QStringLiteral("Pin43")).contains(QStringLiteral("版本号未知")),
              "T31.0 按需异步补名，重复请求去重，发行版所属项目不符时保留编号");
        const auto completed = updates;
        const auto before = labels.requests.size();
        DependencyPreview cached(&store, QStringLiteral("modDependencyInspectionText"));
        cached.observe(source, entry.dependencies.first());
        cached.prepare({}, {}, [&] { ++updates; });
        QApplication::processEvents();
        check(cached.names.value(source).project(QStringLiteral("Library")) == QStringLiteral("Friendly Library") &&
                  cached.names.value(source).release(QStringLiteral("Library"), QStringLiteral("Pin42")) ==
                      QStringLiteral("4.2") &&
                  store.dependencyLabel(ResourceCatalog::Source::CurseForge, QStringLiteral("Library"), {}).isEmpty() &&
                  store.dependencyLabel(source, QStringLiteral("Other"), QStringLiteral("Pin42")).isEmpty() &&
                  labels.requests.size() == before && updates == completed,
              "T31.0 再开报告直接命中成功缓存，项目、来源和版本分别隔离");
        DependencyPreview known(&store, QStringLiteral("modDependencyInspectionText"));
        ResourceCatalog::VersionEntry version;
        version.id = QStringLiteral("LocalVersion");
        version.projectId = QStringLiteral("LocalProject");
        version.versionNumber = QStringLiteral("9.9");
        ResourceCatalog::Hit item;
        item.source = source;
        item.projectId = version.projectId;
        const auto versionKey = ResourceCatalog::versionsRequestKey(item.projectId, {}, {}, source);
        known.observeCurrent(source, item.projectId, version);
        known.prepare({}, {{versionKey, {version}}}, [&] { ++updates; },
                      {{item.iconCacheId(), QStringLiteral("From details")}});
        QApplication::processEvents();
        check(known.names.value(source).project(item.projectId) == QStringLiteral("From details") &&
                  known.names.value(source).release(item.projectId, version.id) == version.versionNumber &&
                  labels.requests.size() == before && updates == completed,
              "T31.0 复用详情标题和已见版本，资料齐全不发请求");
        ModDependencies::InstalledItem unnamed;
        unnamed.source = source;
        unnamed.path = QStringLiteral("renamed.jar");
        unnamed.projectId = item.projectId;
        unnamed.currentVersion.id = version.id;
        const auto details = ModDependencies::inspectInstalledDependencies({unnamed}, {unnamed}, known.names);
        check(details.contains(QStringLiteral("From details")) && details.contains(version.versionNumber),
              "T31.0 来源只给编号时报告标题和当前版本使用已有名称");
        DependencyPreview indexed(&store, QStringLiteral("modDependencyInspectionText"));
        const QString sodium = QStringLiteral("AANobbMI");
        indexed.observe(source, ResourceCatalog::Dependency{sodium, {}, QStringLiteral("required")});
        bool indexedReady = false;
        indexed.prepare({}, {}, [&] { indexedReady = true; });
        check(pumpUntil([&] { return indexedReady; }, 5000) &&
                  indexed.names.value(source).projects.contains(sodium) && labels.requests.size() == before,
              "T31.0 本地已核实的项目编号可直接补名，不联网");
        DependencyPreview dismissed(&store, QStringLiteral("modDependencyInspectionText"));
        dismissed.observe(source, entry);
        dismissed.prepare({}, {}, [&] { ++updates; });
        dismissed.cancelLookups();
        QApplication::processEvents();
        check(updates == completed && labels.requests.size() == before,
              "T31.0 关闭报告后不再启动排队中的查询或接收补名回调");
    }

    // Zoomify 的同一发行版包含两个加载器的前置。旧身份缓存已能显示名字，却没有加载器。
    {
        FakeLookupApi scopeApi;
        check(scopeApi.start(), "T31.0 跨加载器前置使用单独的本地接口");
        scopeApi.modrinthProjectsReply = R"([{"id":"1vrSzlao","title":"KotlinLangForge","loaders":["forge","neoforge"]}])";
        scopeApi.extraGetReplies.insert(QStringLiteral("/v2/version/2G1MPaaj"),
            R"({"id":"2G1MPaaj","project_id":"w7ThoJFB","version_number":"2.17.2","loaders":["fabric","neoforge"]})");
        ResourceStore store;
        store.setModrinthApiBaseOverride(scopeApi.modrinthBase());
        const auto source = ResourceCatalog::Source::Modrinth;
        const auto forge = QStringLiteral("1vrSzlao");
        const auto optional = QStringLiteral("mOgUt4GM");
        ModDependencies::InstalledItem zoom;
        zoom.path = QStringLiteral("/mods/renamed.jar");
        zoom.projectId = QStringLiteral("w7ThoJFB");
        zoom.title = QStringLiteral("Zoomify");
        auto &version = zoom.currentVersion;
        version.id = QStringLiteral("2G1MPaaj");
        version.versionNumber = QStringLiteral("2.17.2");
        version.dependencyMetadataKnown = true;
        version.dependencies = {{forge, {}, QStringLiteral("required")}, {optional, {}, QStringLiteral("optional")}};
        QHash<ResourceCatalog::Source, ModDependencies::Target> targets;
        auto &target = targets[source];
        target.gameVersion = QStringLiteral("26.2");
        target.loader = QStringLiteral("fabric");
        const auto populate = [&](DependencyPreview &report) {
            report.names[source].remember(zoom.projectId, version, zoom.title);
            report.names[source].remember(forge, {}, QStringLiteral("KotlinLangForge"));
            report.names[source].remember(optional, {}, QStringLiteral("Mod Menu"));
            report.observe(source, version);
            report.observeCurrent(source, zoom.projectId, version);
            report.observeScope(zoom, {forge});
        };
        DependencyPreview first(&store, QStringLiteral("inspection"));
        populate(first);
        int draws = 0;
        first.prepare({}, {}, [&] { ++draws; });
        check(first.checkingScope() && pumpUntil([&] { return !first.checkingScope() && draws > 0; }, 5000) &&
              scopeApi.requests.size() == 2, "T31.0 项目名称已知也只补查缺失前置项目与精确父版本");
        QList<ModDependencies::InstalledItem> current{zoom};
        first.applyScope(current, targets);
        const auto report = ModDependencies::inspectInstalledDependencies(current, current, first.names, targets);
        check(report.contains(QStringLiteral("KotlinLangForge [当前加载器不适用]")) &&
              report.contains(QStringLiteral("Mod Menu [可选]")) && !report.contains(QStringLiteral("需确认")) &&
              ModDependencies::missingRequiredDependenciesForSelected(current, current, targets.value(source)).isEmpty(),
              "T31.0 Fabric 不补 KotlinLangForge，真正可选的 Mod Menu 单独标注", report);
        auto neo = targets.value(source);
        neo.loader = QStringLiteral("neoforge");
        const auto required = ModDependencies::missingRequiredDependenciesForSelected(current, current, neo);
        check(required.size() == 1 && required.first().dependency.projectId == forge &&
              ModDependencies::excludesLookup(required.first(), targets.value(source)) &&
              !ModDependencies::excludesLookup(required.first(), neo),
              "T31.0 NeoForge 保留必需项，延后取得的项目加载器遵循同一规则");
        DependencyPreview reopened(&store, QStringLiteral("inspection"));
        populate(reopened);
        reopened.prepare({}, {}, [] {});
        current = {zoom};
        reopened.applyScope(current, targets);
        QApplication::processEvents();
        check(!reopened.checkingScope() && scopeApi.requests.size() == 2 &&
              ModDependencies::missingRequiredDependenciesForSelected(current, current, targets.value(source)).isEmpty() &&
              store.dependencyLoaders(ResourceCatalog::Source::CurseForge, forge).isEmpty() &&
              store.dependencyLoaders(source, zoom.projectId).isEmpty(),
              "T31.0 会话内复用核实结果，平台、项目和发行版互不串用");
        store.releaseMemoryCache();
        check(store.dependencyLoaders(source, forge).isEmpty(), "T31.0 清理会话缓存后不复用加载器声明");
    }

    QSettings sandbox;
    const QVariant foldersBefore = sandbox.value(QStringLiteral("Launcher/Folders"));
    const QVariant currentBefore = sandbox.value(QStringLiteral("Launcher/CurrentFolder"));
    const QVariant sourceBefore = sandbox.value(QStringLiteral("Download/Source"));
    const QVariant modrinthBefore = sandbox.value(QStringLiteral("Launcher/ModrinthApiBase"));
    const QVariant curseForgeBefore = sandbox.value(QStringLiteral("Launcher/CurseForgeApiBase"));
    const QVariant autoIntoBefore = sandbox.value(kAutoIntoKey);
    const QVariant warnBefore = sandbox.value(kWarnKey);
    const auto restoreSettings = [&] {
        sandbox.setValue(QStringLiteral("Launcher/Folders"), foldersBefore);
        sandbox.setValue(QStringLiteral("Launcher/CurrentFolder"), currentBefore);
        sandbox.setValue(QStringLiteral("Download/Source"), sourceBefore);
        sandbox.setValue(QStringLiteral("Launcher/ModrinthApiBase"), modrinthBefore);
        sandbox.setValue(QStringLiteral("Launcher/CurseForgeApiBase"), curseForgeBefore);
        sandbox.setValue(kAutoIntoKey, autoIntoBefore);
        sandbox.setValue(kWarnKey, warnBefore);
        sandbox.sync();
        AppPaths::setMinecraftDir(originalDir);
    };
    sandbox.setValue(QStringLiteral("Launcher/Folders"), QStringList({root.path()}));
    sandbox.setValue(QStringLiteral("Launcher/CurrentFolder"), root.path());
    sandbox.setValue(QStringLiteral("Download/Source"),
                     LauncherSettings::downloadSourceKey(DownloadSource::Official));
    sandbox.setValue(QStringLiteral("Launcher/ModrinthApiBase"), api.modrinthBase());
    sandbox.setValue(QStringLiteral("Launcher/CurseForgeApiBase"), api.curseForgeBase());
    // 两个开关都**清掉**：这一节第一趟要的就是"从没配过的用户"看到的那一档
    // （「缺失前置提醒」默认**开着**，见 verify 的 I5；这里的第二趟再手动关掉它）。
    sandbox.remove(kAutoIntoKey);
    sandbox.remove(kWarnKey);
    sandbox.sync();
    AppPaths::setMinecraftDir(root.path());
    QDir().mkpath(root.path() + QStringLiteral("/libraries"));
    QDir().mkpath(root.path() + QStringLiteral("/assets"));

    // ---------- 夹具：一个实例（Fabric）+ 两个模组文件 ----------
    const QString idV = QStringLiteral("1.95.1");
    const QString alternateId = QStringLiteral("1.95.2");
    const QDir versionsDir(root.path() + QStringLiteral("/versions"));
    makeInstalledVersion(versionsDir, idV);
    makeVersionMeta(versionsDir, idV,
                    QByteArrayLiteral("{\"loaderName\":\"Fabric\",\"loaderVersion\":\"0.15.11\"}"));
    makeInstalledVersion(versionsDir, alternateId);
    makeVersionMeta(versionsDir, alternateId,
                    QByteArrayLiteral("{\"loaderName\":\"Fabric\",\"loaderVersion\":\"0.15.11\"}"));
    const QString dirV = AppPaths::versionDir(idV);

    const QString modJar = dirV + QStringLiteral("/mods/模组丙.jar");
    const QString plainJar = dirV + QStringLiteral("/mods/无关甲.jar");
    writeFileAt(modJar, QByteArrayLiteral("T31-MOD-C"));
    writeFileAt(plainJar, QByteArrayLiteral("T31-PLAIN-A"));
    const QString nestedModDir = dirV + QStringLiteral("/mods/内嵌的文件夹");
    QDir().mkpath(nestedModDir + QStringLiteral("/内层"));
    writeFileAt(nestedModDir + QStringLiteral("/内层/里面的.jar"), QByteArrayLiteral("T31-NESTED"));

    ModpackExport::FileHashes hMod;
    QString hashError;
    const bool hashed = ModpackExport::hashFile(modJar, true, &hMod, &hashError);
    check(hashed, "T31.0 夹具那个模组的 sha1 算出来了（详情按钮要靠它认出来）", hashError);
    if (!hashed) {
        restoreSettings();
        return;
    }

    const QString apiRoot = api.modrinthBase().chopped(3);  // 去掉尾巴上那个 `/v2`
    const QString modProject = QStringLiteral("MODPROJC");
    const QString depProject = QStringLiteral("DEPPROJB");
    const QString modTitle = QStringLiteral("模组丙");
    const QString depTitle = QStringLiteral("前置乙");
    // 两份要下的文件都指向**这台假服务器**：产品会真的发 GET 出去，而这一节要量的正是
    // "前置那一份有没有被排进这一批"（404 不要紧 —— 请求行照样记在 api.requests 里，
    // 而且 404 是立刻回来的，不会把测试吊在那儿等超时）。
    const QString modFileUrl = apiRoot + QStringLiteral("/mod-c.jar");
    const QString depFileUrl = apiRoot + QStringLiteral("/dep-b.jar");

    // `POST /v2/version_files`：哈希 → 项目号（只映射那一个**认得出来**的）。
    api.modrinthReply = QByteArrayLiteral("{\"") + hMod.sha1.toUtf8() +
                        QByteArrayLiteral("\":{\"project_id\":\"") + modProject.toUtf8() +
                        QByteArrayLiteral("\",\"version_number\":\"1.0\",\"files\":[{\"hashes\":{"
                                          "\"sha1\":\"") +
                        hMod.sha1.toUtf8() +
                        QByteArrayLiteral("\",\"sha512\":\"cafebabe\"},\"url\":\"https://cdn."
                                          "modrinth.com/data/mod-c.jar\",\"filename\":\"模组丙.jar\","
                                          "\"size\":10}]}}");
    // `GET /v2/projects?ids=…`：那一份项目对象。**两条都在里面** —— 一条是那个模组自己
    // （详情页顶上那行字要它），一条是它的前置（弹窗名单里那一行要它）。
    api.modrinthProjectsReply =
        QByteArrayLiteral("[{\"id\":\"") + modProject.toUtf8() +
        QByteArrayLiteral("\",\"title\":\"") + modTitle.toUtf8() +
        QByteArrayLiteral("\",\"slug\":\"mod-c\",\"description\":\"一个模组\","
                          "\"game_versions\":[\"1.95.1\"],\"loaders\":[\"fabric\"]},{\"id\":\"") +
        depProject.toUtf8() + QByteArrayLiteral("\",\"title\":\"") + depTitle.toUtf8() +
        QByteArrayLiteral("\",\"slug\":\"dep-b\",\"description\":\"一个前置模组\","
                          "\"game_versions\":[\"1.95.1\"],\"loaders\":[\"fabric\"]}]");
    // 版本列表那一发**按项目号分叉**（见 FakeLookupApi::modrinthVersionListByProject）：
    // 模组那一份里声明了一个必装前置，前置那一份里什么都没有（有的话就成了递归）。
    const auto versionJson = [](const QString &id, const QString &number, const QString &fileName,
                                const QString &url, const QByteArray &dependencies) {
        return QByteArrayLiteral("[{\"id\":\"") + id.toUtf8() +
               QByteArrayLiteral("\",\"version_number\":\"") + number.toUtf8() +
               QByteArrayLiteral("\",\"date_published\":\"2026-09-01T00:00:00Z\","
                                 "\"game_versions\":[\"1.95.1\"],\"loaders\":[\"fabric\"],"
                                 "\"dependencies\":") +
               dependencies +
               QByteArrayLiteral(",\"files\":[{\"hashes\":{\"sha1\":\"aa\",\"sha512\":\"bb\"},"
                                 "\"url\":\"") +
               url.toUtf8() + QByteArrayLiteral("\",\"filename\":\"") + fileName.toUtf8() +
               QByteArrayLiteral("\",\"size\":10,\"primary\":true}]}]");
    };
    const QByteArray releaseBytes = QByteArrayLiteral("T31-V1-XYZ");
    const QString releaseName = QStringLiteral("模组丙-1.0.0.jar");
    const QString releasePath = dirV + QStringLiteral("/mods/") + releaseName;
    api.modrinthVersionListByProject.insert(
        modProject,
        versionJson(QStringLiteral("V1"), QStringLiteral("1.0.0"), releaseName,
                    modFileUrl,
                    // ★ 同一条 required 前置**写了两遍**（R7）。接口允许作者这样写，而按条数
                    // 等回信的一方会永远差一发：产品必须按项目号去重，只问一发、只等一发。
                    // 这一整节后面的断言（弹窗正文逐字比、日志里「含 1 个前置」、两份文件
                    // 都在下）会一起把它钉住 —— 去重丢了的话那一趟根本走不到弹窗。
                    QByteArrayLiteral("[{\"project_id\":\"DEPPROJB\",\"version_id\":null,"
                                      "\"dependency_type\":\"required\"},"
                                      "{\"project_id\":\"DEPPROJB\",\"version_id\":null,"
                                      "\"dependency_type\":\"required\"}]"))
            .replace("\"aa\"", '"' + QCryptographicHash::hash(releaseBytes, QCryptographicHash::Sha1).toHex() + '"'));
    const QByteArray newestDependency = versionJson(
        QStringLiteral("D2"), QStringLiteral("2.1.0"), QStringLiteral("前置乙-新版.jar"),
        apiRoot + QStringLiteral("/dep-b-latest.jar"), QByteArrayLiteral("[]"));
    const QByteArray olderDependency = versionJson(
        QStringLiteral("D1"), QStringLiteral("2.0.0"), QStringLiteral("前置乙.jar"),
        depFileUrl, QByteArrayLiteral("[]"));
    api.modrinthVersionListByProject.insert(depProject,
        newestDependency.chopped(1) + ',' + olderDependency.mid(1));
    // 兜底：别的项目号来问版本就是空表（这一节只会问上面那两个，写这个是防"某一条走岔了
    // 却拿到别人的版本"那种最难查的夹具事故）。
    api.modrinthVersionListReply = QByteArrayLiteral("[]");
    // CurseForge 那一支也要**答得上话**（每一趟反查都会发一发）：空结果、没有未匹配的。
    api.curseForgeReply =
        QByteArrayLiteral("{\"data\":{\"exactMatches\":[],\"unmatchedFingerprints\":[]}}");

    TokenStore::clear(TokenStore::microsoftKey());
    TokenStore::clear(TokenStore::minecraftKey());
    TokenStore::clear(TokenStore::accountsKey());
    TokenStore::clear(TokenStore::currentUuidKey());
    const QString accountName = QStringLiteral("T31User");
    QString offlineError;
    check(AccountStore::addOffline(accountName, &offlineError),
          "T31.0 建一个离线账号并设成当前身份（这一节一个外网请求都不发）", offlineError);

    {
        MainWindow w;
        w.show();
        QApplication::processEvents();

        OverlayHost *overlay = w.ui() != nullptr ? w.ui()->overlay() : nullptr;
        check(overlay != nullptr, "T31.1 覆盖层拿得到（下面每一步都挂在它身上）");

        // 设置 → 下载 里**真的有那一项**（要求「并在设置里面可以关闭这个弹窗」）。
        // 两趟量的都是"这一格管不管事"，所以先钉住它自己：在、默认勾着、文字就是产品那句。
        {
            QCheckBox *box =
                w.ui() != nullptr ? w.ui()->getWarnMissingDependenciesCheck() : nullptr;
            check(box != nullptr && box->isChecked() &&
                      box->text() == MainWindowUI::warnMissingDependenciesCheckText(),
                  "★ T31.1 前提：设置里那一项**在，而且默认是勾着的**"
                  "（用户要的「灰字写可以在设置里面关掉弹窗」，得真有那一格）",
                  box == nullptr ? QStringLiteral("没找到那颗勾选框")
                                 : QStringLiteral("勾着=%1 文字=%2")
                                       .arg(box->isChecked() ? QStringLiteral("是")
                                                             : QStringLiteral("不是"),
                                            box->text()));
        }

        // 某一页上某一条文件的行尾那颗「详情」（按路径找行，不按行号）。
        const auto detailForPath = [](InstanceFilesPage *files,
                                      const QString &path) -> UiRowCellPtr {
            if (files == nullptr || files->list() == nullptr) {
                return nullptr;
            }
            for (int row = 0; row < files->list()->count(); ++row) {
                QListWidgetItem *item = files->list()->item(row);
                if (item != nullptr &&
                    item->data(InstanceFilesPage::pathRole()).toString() == path) {
                    return uiDetailAt(files, row);
                }
            }
            return nullptr;
        };

        // 一趟走完攒下来的读数。
        struct PassResult {
            bool settingsOpened = false;
            bool detailOpened = false;
            int versionRows = 0;
            bool rowClicked = false;
            QStringList promptTitles;      ///< 这一趟弹出来的那几条提示，按先后
            QString depPromptTitle;        ///< 第一条如果是前置弹窗，它说了什么
            QString depPromptText;
            QString depPromptNote;
            QStringList depPromptButtons;
            QString currentAtLastPrompt;
            int promptCount = 0;
            QStringList newRequests;       ///< 这一趟里发出去的新请求行
            QStringList newLogs;           ///< 这一趟里新写出来的日志
            bool done = false;
        };

        int logCursor = messagesSnapshot().size();
        // 跑一趟：实例设置 → 模组 → 详情 → 点某一版 → 等提示 → 收页。
        //
        // @param tag 这一趟的标签（断言里那句人话的前缀）。
        // @param expectDepPrompt 这一趟期不期待那个前置弹窗（决定脚本点哪一颗按钮）。
        // @param expectedPrompts 这一趟一共该弹几条（等不到就超时，断言自己会红）。
        const auto runPass = [&](const QString &tag, bool expectDepPrompt, int expectedPrompts,
                                 int dependencyButton = 1) {
            PassResult r;
            const QStringList requestsBefore = api.requests;
            // 上一趟收掉的那一页是 `deleteLater()` 走的（`DeferredDelete`），
            // `processEvents()` 不递它 —— 不先冲掉的话它会一直**停在覆盖层的停放区**里，
            // 下面 `findChild<InstanceSettingsDialog *>()` 找到的就是这一份已经收掉的旧页
            // （拿它去 `showPage()` / 读行，然后在下一个事件循环里被析构 ⇒ 悬空指针）。
            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);

            // ① 开实例设置 → 模组那一页 → 等那颗「详情」亮 → 点它。
            //
            // 这一页现在**不阻塞**（`showPage()` 摆上去就返回），所以开完页当场跑这一段；
            // 别做成 0 毫秒定时器 —— 那要等下面 `pumpUntil` 才醒，而 `settingsOpened`
            // 是在那之前读的。
            QMetaObject::invokeMethod(&w, "openInstanceSettings", Qt::DirectConnection,
                                      Q_ARG(QString, idV));
            {
                OverlayHost *host = currentPageOverlay();
                auto *page =
                    host != nullptr ? host->findChild<InstanceSettingsDialog *>() : nullptr;
                if (page != nullptr) {
                    r.settingsOpened = true;
                    page->showPage(QStringLiteral("mod"));
                    InstanceFilesPage *mods = page->filesPage(QStringLiteral("mod"));
                    if (mods != nullptr && mods->list() != nullptr) {
                        UiRowCellPtr detail;
                        pumpUntil(
                            [&] {
                                detail = detailForPath(mods, modJar);
                                return detail != nullptr && detail->isEnabled();
                            },
                            15000);
                        if (detail != nullptr) {
                            detail->click();
                        }
                    }
                }
            }
            check(r.settingsOpened, tag + QStringLiteral("：实例设置那一页开起来了"));

            // ② 详情页那一层。产品那一发"开新页"排在队列里（这一页走 `showPage()`，
            // 摆上去就返回），所以量它的动作自己排一发 0 毫秒定时器 —— 产品的定时器
            // 排在前面，等它开完页才轮到这一发。
            //
            // 确认下载目标后，「一起下载」那一趟的按钮脚本是 `{1, 0}`：第 1 条提示（前置）点右边那颗
            // 「一起下载」，第 2 条（下载失败 —— 这一节那两份文件都指向假服务器，
            // 404 是必然的）点「确定」。第二趟（开关关掉）只会弹后者。
            auto *installed = w.ui()->getInstalledVersionCombo();
            installed->setCurrentIndex(installed->findData(idV));
            PromptAnswerer answerer(expectDepPrompt ? QList<int>{dependencyButton, 0} : QList<int>{0});
            struct DependencyPicker final : QObject {
                QComboBox *installed = nullptr;
                QString currentAtLastPrompt;
                bool eventFilter(QObject *watched, QEvent *event) override {
                    if (event->type() != QEvent::Show) return false;
                    auto *box = qobject_cast<InlineMessageBox *>(watched);
                    if (box && installed) currentAtLastPrompt = installed->currentData().toString();
                    auto *select = box ? box->findChild<QComboBox *>() : nullptr;
                    if (select && select->count() == 2 && select->currentText() == QStringLiteral("2.1.0"))
                        select->setCurrentText(QStringLiteral("2.0.0"));
                    return false;
                }
            } dependencyPicker;
            dependencyPicker.installed = installed;
            qApp->installEventFilter(&dependencyPicker);
            const auto removePicker = qScopeGuard([&] { qApp->removeEventFilter(&dependencyPicker); });
            QTimer pickerAnswerer;
            QObject::connect(&pickerAnswerer, &QTimer::timeout, [&] {
                auto *box = currentPrompt();
                if (box == nullptr) return;
                pickerAnswerer.stop();
                const bool isPicker = box->objectName() == MainWindowUI::resourceDownloadInstancePickerName();
                auto *search = box->findChild<QLineEdit *>(QStringLiteral("homePickerSearch"));
                auto *list = box->findChild<QListWidget *>(QStringLiteral("homePickerInstanceList"));
                check(isPicker && list != nullptr && list->currentItem() != nullptr
                          && list->currentItem()->data(Qt::UserRole).toString() == idV,
                      tag + QStringLiteral("：内置选择器默认选中详情页所属实例"));
                answerer.start();
                if (!isPicker) return;
                if (!expectDepPrompt && search != nullptr && list != nullptr) {
                    search->setText(alternateId);
                    check(list->count() == 1 && list->item(0)->data(Qt::UserRole).toString() == alternateId
                              && !box->buttonAt(0)->isEnabled(),
                          tag + QStringLiteral("：搜索能找到另一个实例，隐藏的原目标不能确认"));
                    list->setCurrentRow(0);
                }
                if (box->buttonAt(0)->isEnabled()) {
                    box->buttonAt(0)->click();
                } else {
                    box->reject();
                }
            });
            QTimer::singleShot(0, [&, overlay] {
                auto *detail = w.findChild<ResourceDetailPage *>();
                if (detail != nullptr && overlay->pageOpen()) {
                    r.detailOpened = true;
                    // 版本清单是开页前发出去的那一发，答复在这一层循环里才落地。
                    pumpUntil([detail] { return detail->versionRowCount() > 0; }, 8000);
                    r.versionRows = detail->versionRowCount();
                    QTreeWidget *list = detail->versionList();
                    QTreeWidgetItem *row = nullptr;
                    if (list != nullptr && list->topLevelItemCount() > 0) {
                        QTreeWidgetItem *group = list->topLevelItem(0);
                        if (group != nullptr && group->childCount() > 0) {
                            row = group->child(0);
                        }
                    }
                    if (list != nullptr && row != nullptr) {
                        ++g_modalHandlerGeneration;
                        pickerAnswerer.start(20);
                        list->scrollToItem(row);
                        clickDetailTreeRow(list, list->visualItemRect(row).center());
                        r.rowClicked = true;
                    }
                    pumpUntil([&] { return answerer.answered.size() >= expectedPrompts; }, 20000);
                    // 再给一小段静默期：那两条提示是前后脚来的（前置那条答完，产品才去下
                    // 文件，下失败才弹第二条），只等条数容易在第一发上就跑掉。
                    QElapsedTimer quiet;
                    quiet.start();
                    while (quiet.elapsed() < 1200) {
                        QApplication::processEvents(QEventLoop::AllEvents, 50);
                    }
                    // 收页：返回箭头一点，详情页当场收掉（`showPage()` 摆上去的那种，
                    // 收页是同步的），产品紧接着把实例设置**排到下一轮**再开起来
                    // （见 openFileResourcePage 里那句 `QTimer::singleShot`）——
                    // 所以「再点一下返回把它收掉」这一发必须等它真起来：没开就再排
                    // 自己一轮（和 T24.5 那一段同一个写法）。不等的话这一发会点空，
                    // 那一页开着没人收，整份 mw_check 就停在那层循环里了（一行日志
                    // 都不出）。
                    int backTries = 0;
                    std::function<void()> closeSettings;
                    closeSettings = [&, overlay] {
                        if (!overlay->pageOpen() && ++backTries <= 50) {
                            QTimer::singleShot(0, closeSettings);
                            return;
                        }
                        if (auto *back = overlay->findChild<QPushButton *>(
                                OverlayHost::overlayBackButtonName())) {
                            back->click();
                        }
                        r.done = true;
                    };
                    if (auto *back = overlay->findChild<QPushButton *>(
                            OverlayHost::overlayBackButtonName())) {
                        back->click();
                    }
                    QTimer::singleShot(0, closeSettings);
                } else {
                    r.done = true;
                }
            });
            pumpUntil([&] { return r.done; }, 40000);

            answerer.stop();
            r.currentAtLastPrompt = dependencyPicker.currentAtLastPrompt;
            r.promptCount = answerer.answered.size();
            for (const PromptAnswerer::Answered &one : answerer.answered) {
                r.promptTitles.append(one.title);
            }
            if (!answerer.answered.isEmpty()) {
                r.depPromptTitle = answerer.answered.first().title;
                r.depPromptText = answerer.answered.first().text;
                r.depPromptNote = answerer.answered.first().note;
                r.depPromptButtons = answerer.answered.first().buttons;
            }
            for (const QString &line : api.requests) {
                if (!requestsBefore.contains(line)) {
                    r.newRequests.append(line);
                }
            }
            r.newLogs = messagesSnapshot().mid(logCursor);
            logCursor = messagesSnapshot().size();
            return r;
        };

        // ================= 第一趟：开关开着（默认那一档）=================
        PassResult on = runPass(QStringLiteral("T31.1"), true, 2);
        check(on.settingsOpened && on.detailOpened && on.rowClicked,
              "T31.1 前提：实例设置 → 模组 → 详情 → 点某一版，这一整条路真的走到了"
              "（少任何一步，下面量的都是空气）",
              QStringLiteral("设置页=%1 详情页=%2 版本行=%3 点了=%4")
                  .arg(on.settingsOpened ? QStringLiteral("开") : QStringLiteral("没开"),
                       on.detailOpened ? QStringLiteral("开") : QStringLiteral("没开"))
                  .arg(on.versionRows)
                  .arg(on.rowClicked ? QStringLiteral("是") : QStringLiteral("不是")));
        // 这一条是用户那句话的落点：正文 = 判据层那一段（句头 + 一条一行的名单 + 问句）。
        check(on.promptCount >= 1 &&
                  on.depPromptTitle == ModDependencies::dependencyPromptTitle() &&
                  on.depPromptText ==
                      ModDependencies::dependencyPromptText(ResourceCatalog::Kind::Mod,
                                                            {depTitle}),
              "★★ T31.1 弹窗正文**逐字**就是判据层那一段（「此模组缺失必要的前置：」+ 一行一个"
              "名字 + 「要一起下载吗？」）—— 用户原话「弹出 此模组缺失必要的前置：（模组名称，"
              "一行一个」",
              QStringLiteral("标题=%1 正文=%2").arg(on.depPromptTitle, on.depPromptText));
        // 灰字：要求「弹窗里灰字写可以在设置里面关掉弹窗」。**逐字**比，不 contains。
        check(on.depPromptNote == ModDependencies::dependencyPromptNoteText() &&
                  !on.depPromptNote.isEmpty(),
              "★★ T31.1 弹窗里那行**灰字**就是「可以在设置里关掉」那句（唯一出处 "
              "ModDependencies::dependencyPromptNoteText()）",
              on.depPromptNote);
        // 两颗按钮：左「只下这个」（默认）右「一起下载」—— 顺序反了的话，误按回车
        // 就替用户多做了一件事。
        check(on.depPromptButtons.size() == 2 &&
                  on.depPromptButtons.at(0) == ModDependencies::dependencyOnlyThisButtonText() &&
                  on.depPromptButtons.at(1) == ModDependencies::dependencyCompleteButtonText(),
              "★ T31.1 两颗按钮是「仅下载此项」「补全前置」（顺序 = 左边那颗是「不」，默认落它上头）",
              on.depPromptButtons.join(QStringLiteral(" / ")));

        // 「一起下载」按下去之后：前置那一份**真的被排进了这一批**（它的地址出现在请求里）。
        bool askedDepProject = false;
        bool gotDepFile = false;
        bool gotLatestDependency = false;
        bool gotModFile = false;
        for (const QString &line : on.newRequests) {
            if (line.contains(QStringLiteral("/v2/projects?")) && line.contains(depProject)) {
                askedDepProject = true;
            }
            if (line.contains(QStringLiteral("/dep-b.jar"))) {
                gotDepFile = true;
            }
            if (line.contains(QStringLiteral("/dep-b-latest.jar"))) gotLatestDependency = true;
            if (line.contains(QStringLiteral("/mod-c.jar"))) {
                gotModFile = true;
            }
        }
        check(gotDepFile && !gotLatestDependency,
              "前置版本下拉框选了 2.0.0 后，实际下载选中的文件");
        check(askedDepProject,
              "★★ T31.1 点完那一版之后，产品**真的去问过**那条前置「你有哪些版本」"
              "（`GET /v2/projects?ids=DEPPROJB`）—— 这一发是「要不要一起下」那条路的第一步",
              on.newRequests.join(QStringLiteral(" | ")).left(200));
        check(gotModFile && gotDepFile,
              "★★ T31.1 按了「一起下载」⇒ 这一批里**两份都在下**（那个模组 + 它的前置）"
              "—— 前置那一份没排进去的话，用户看到的是「下好了」，而进游戏那一下就崩",
              QStringLiteral("模组那份=%1 前置那份=%2")
                  .arg(gotModFile ? QStringLiteral("在") : QStringLiteral("不在"),
                       gotDepFile ? QStringLiteral("在") : QStringLiteral("不在")));
        // 「落进**那一个**实例」：产品自己写的那行日志里带着这个实例的 mods 目录。
        const QString destNative = QDir::toNativeSeparators(AppPaths::versionDir(idV) +
                                                            QStringLiteral("/mods"));
        bool landedInInstance = false;
        for (const QString &line : on.newLogs) {
            if (line.contains(destNative) && line.contains(QStringLiteral("含 1 个前置"))) {
                landedInInstance = true;
            }
        }
        check(landedInInstance,
              "★★ T31.1 而且下进的是**这个实例的 mods/**（日志里那行带着它的绝对路径），"
              "前置也落在同一个目录",
              destNative);

        // 从详情再次选择同一版时，不应因主文件存在而漏掉前置。同名不同内容仍应整批拒绝。
        writeFileAt(releasePath, releaseBytes);
        api.requests.clear();
        // 在前置文件请求发出、假接口尚未回复时模拟一次目录变动，固定「下载中重扫」的时序。
        auto *versions = w.findChild<VersionManager *>(QString(), Qt::FindDirectChildrenOnly);
        auto *launchable = w.ui()->getInstalledVersionCombo();
        bool filteredDuringWrite = false;
        const auto rescan = QObject::connect(&api.server, &QTcpServer::newConnection, &w, [&] {
            if (filteredDuringWrite || !versions || versions->busyVersionId() != idV ||
                versions->activeResourceDownloadPaths().isEmpty()) return;
            w.refreshInstalledVersionsForTest();
            filteredDuringWrite = launchable->findData(idV) < 0 && launchable->findData(alternateId) >= 0;
        });
        const auto alreadyHere = runPass(QStringLiteral("T31.1c"), true, 2);
        QObject::disconnect(rescan);
        check(filteredDuringWrite, "T31.1c 重扫时只禁止启动正在写入前置的实例");
        check(alreadyHere.promptCount == 2 && alreadyHere.currentAtLastPrompt == idV
                  && launchable->currentData().toString() == idV,
              "T31.1c 下载失败提示显示前已恢复原实例和启动选择", alreadyHere.currentAtLastPrompt);
        const auto fetched = alreadyHere.newRequests.join(QLatin1Char('\n'));
        check(fetched.contains(QStringLiteral("/dep-b.jar")) && !fetched.contains(QStringLiteral("/mod-c.jar"))
                  && !fetched.contains(QStringLiteral("/dep-b-latest.jar")) && readBytesAt(releasePath) == releaseBytes,
              "T31.1c 已有同版主模组时只补所选前置，原件保持不变", fetched.left(250));

        // 复用上一趟前置的 404。重试返回后先同步重扫，再让假接口应答，避免依赖目录监听时序。
        {
            PromptAnswerer retryPrompt({0});
            bool restoredAtPrompt = false;
            retryPrompt.prepareFirstAnswer = [&] {
                restoredAtPrompt = launchable->currentData().toString() == idV;
                return true;
            };
            retryPrompt.start();
            const bool started = versions && versions->canRetryDownload() && versions->retryDownload();
            check(started, "T31.1c 前置下载失败后可重试");
            if (started) {
                const QString depPath = QDir::cleanPath(dirV + QStringLiteral("/mods/前置乙.jar"));
                check(versions->busyVersionId() == idV &&
                          versions->activeResourceDownloadPaths() == QSet<QString>{depPath},
                      "T31.1c 重试仅占用失败的前置文件");
                w.refreshInstalledVersionsForTest();
                check(launchable->findData(idV) < 0 && launchable->findData(alternateId) >= 0,
                      "T31.1c 重试中重扫仍只隐藏正在写入的实例");
                const bool finished = pumpUntil([&] { return !retryPrompt.answered.isEmpty(); }, 20000);
                check(finished && restoredAtPrompt && versions->activeResourceDownloadPaths().isEmpty() &&
                          launchable->currentData().toString() == idV,
                      "T31.1c 重试再次失败时在提示前恢复原实例及启动选择");
            }
            retryPrompt.stop();
        }

        const QByteArray different = QByteArrayLiteral("T31-V1-ABC");
        writeFileAt(releasePath, different);
        api.requests.clear();
        const auto collision = runPass(QStringLiteral("T31.1d"), true, 2);
        check(collision.promptCount == 2 && !collision.newRequests.join(QLatin1Char('\n')).contains(QStringLiteral(".jar"))
                  && readBytesAt(releasePath) == different,
              "T31.1d 同名同大小但内容不同，提示冲突且不下载、不覆盖");

        QByteArray wrongLoader = newestDependency;
        wrongLoader.replace("\"fabric\"", "\"forge\"");
        const QByteArray savedDependencies = api.modrinthVersionListByProject.value(depProject);
        api.modrinthVersionListByProject.insert(depProject, wrongLoader);
        api.requests.clear();
        const PassResult missing = runPass(QStringLiteral("T31.1b"), true, 1, 0);
        check(missing.depPromptButtons == QStringList{QStringLiteral("取消"),
                                                    ModDependencies::dependencyOnlyThisButtonText()} &&
                  missing.depPromptText.contains(QStringLiteral("无兼容的前置版本")) &&
                  !missing.depPromptText.contains(QStringLiteral("已下载")),
              "T31.1b 接口返回其他加载器的文件时提示无兼容前置，下载前只提供取消和仅下载主模组");
        check(std::none_of(missing.newRequests.cbegin(), missing.newRequests.cend(), [](const auto &line) {
                  return line.contains(QStringLiteral(".jar"));
              }), "T31.1b 取消后主模组和前置都未发下载请求");
        api.modrinthVersionListByProject.insert(depProject, savedDependencies);

        // ================= 第二趟：设置里关掉之后 =================
        //
        // 关的方式走**用户那条路**（那颗勾选框），不是直接往 QSettings 里写：产品那一份
        // `m_settings` 是构造时读进内存的，外面改盘它一个字都不知道 —— 直接写键的话，
        // 这一趟量到的还是"开着"的那一套，而红的是别处（最难查的那种）。
        QCheckBox *warnBox =
            w.ui() != nullptr ? w.ui()->getWarnMissingDependenciesCheck() : nullptr;
        if (warnBox != nullptr) {
            warnBox->setChecked(false);
            QApplication::processEvents();
        }
        {
            LauncherSettings reread;
            check(warnBox != nullptr && !warnBox->isChecked() && !reread.warnMissingDependencies(),
                  "★ T31.2 前提：在设置里把那一项**关掉了**，而且真的落了盘"
                  "（这一下走的是用户那条路：那颗勾选框）",
                  warnBox == nullptr ? QStringLiteral("没找到那颗勾选框")
                                     : QStringLiteral("勾着=%1 盘上=%2")
                                           .arg(warnBox->isChecked() ? QStringLiteral("是")
                                                                     : QStringLiteral("不是"),
                                                reread.warnMissingDependencies()
                                                    ? QStringLiteral("开着")
                                                    : QStringLiteral("关着")));
        }
        PassResult off = runPass(QStringLiteral("T31.2"), false, 1);
        const QString alternateMods =
            QDir::toNativeSeparators(AppPaths::versionDir(alternateId) + QStringLiteral("/mods"));
        check(std::any_of(off.newLogs.cbegin(), off.newLogs.cend(), [&](const QString &line) {
                  return line.contains(QStringLiteral("正在下载")) && line.contains(alternateMods);
              }) && w.ui()->getInstalledVersionCombo()->currentData().toString() == idV,
              "T31.2 改选只修改本次安装落点，主页当前实例不变");
        // 「关掉 = 什么都不装」：那一发问名字的请求**压根没发**。这是这条路上唯一一次
        // "要不要一起下"的问句，它没发出去就说明整段被跳过了（不是"问了但没下"）。
        bool askedDepProjectOff = false;
        bool gotDepFileOff = false;
        for (const QString &line : off.newRequests) {
            if (line.contains(QStringLiteral("/v2/projects?")) && line.contains(depProject)) {
                askedDepProjectOff = true;
            }
            if (line.contains(QStringLiteral("/dep-b.jar"))) {
                gotDepFileOff = true;
            }
        }
        check(!askedDepProjectOff,
              "★★ T31.2 设置里关掉之后，那一发前置查询**一条都不发**"
              "（用户确认过：关掉 = 只下他点的那一版）",
              off.newRequests.join(QStringLiteral(" | ")).left(200));
        check(!gotDepFileOff,
              "★★ T31.2 也就**没有装前置**（那一份文件根本没被要求下）");
        check(off.promptTitles.isEmpty() ||
                  !off.promptTitles.contains(ModDependencies::dependencyPromptTitle()),
              "★★ T31.2 而且那个前置弹窗**一次都不弹**（屏幕上只有「下失败了」那种）",
              off.promptTitles.join(QStringLiteral(" / ")));

        // ---------- 从实例设置进入下载页时复核已安装前置 ----------
        {
            auto *warn = w.ui()->getWarnMissingDependenciesCheck();
            warn->setChecked(true);
            const QByteArray existing = QByteArrayLiteral("OLD-DEP-31");
            const QByteArray addition = QByteArrayLiteral("NEW-DEP-31");
            const QByteArray newMod = QByteArrayLiteral("NEW-MOD-31");
            const QString existingPath = dirV + QStringLiteral("/mods/renamed-dependency.jar");
            const QString addedPath = dirV + QStringLiteral("/mods/alternate-dependency.jar");
            const QString mainPath = dirV + QStringLiteral("/mods/new-mod.jar");
            writeFileAt(existingPath, existing);
            const auto withHash = [](QByteArray json, const QByteArray &body) {
                return json.replace("\"aa\"", '\"' + QCryptographicHash::hash(body, QCryptographicHash::Sha1).toHex() + '\"');
            };
            const auto previousModVersions = api.modrinthVersionListByProject.value(modProject);
            const auto previousDepVersions = api.modrinthVersionListByProject.value(depProject);
            api.modrinthVersionListByProject[modProject] = withHash(
                versionJson(QStringLiteral("V2"), QStringLiteral("1.1"), QStringLiteral("new-mod.jar"),
                            apiRoot + QStringLiteral("/new-mod.jar"),
                            QByteArrayLiteral(R"([{"project_id":"DEPPROJB","dependency_type":"required"},{"project_id":null,"version_id":"unknown-version","dependency_type":"required"}])")),
                newMod);
            const auto installedVersion = withHash(olderDependency, existing);
            const auto alternate = withHash(
                versionJson(QStringLiteral("D3"), QStringLiteral("2.2.0"), QStringLiteral("alternate-dependency.jar"),
                            apiRoot + QStringLiteral("/alternate-dependency.jar"), QByteArrayLiteral("[]")),
                addition);
            const auto colliding = withHash(
                versionJson(QStringLiteral("D4"), QStringLiteral("2.3.0"), QStringLiteral("renamed-dependency.jar"),
                            apiRoot + QStringLiteral("/same-name.jar"), QByteArrayLiteral("[]")),
                QByteArrayLiteral("DIFFERENT!"));
            api.modrinthVersionListByProject[depProject] =
                alternate.chopped(1) + ',' + installedVersion.mid(1).chopped(1) + ',' + colliding.mid(1);
            api.extraGetReplies.insert(QStringLiteral("/v2/search"), QByteArrayLiteral(
                R"({"hits":[{"project_id":"MODPROJC","title":"模组丙","slug":"mod-c","versions":["1.95.1"]}],"total_hits":1})"));
            api.extraGetReplies.insert(QStringLiteral("/new-mod.jar"), newMod);
            api.extraGetReplies.insert(QStringLiteral("/alternate-dependency.jar"), addition);

            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
            QMetaObject::invokeMethod(&w, "openInstanceSettings", Qt::DirectConnection, Q_ARG(QString, idV));
            auto *settings = overlay->findChild<InstanceSettingsDialog *>();
            if (settings) settings->browseDownloadsRequested(QStringLiteral("mod"));
            const QString key = ResourceCatalog::kindKey(ResourceCatalog::Kind::Mod);
            auto *source = w.ui()->getDownloadFilterSourceCombo(key);
            source->setCurrentIndex(source->findData(ResourceCatalog::sourceKey(ResourceCatalog::Source::Modrinth)));
            auto *tree = w.ui()->getDownloadResourceTree(key);
            w.ui()->getDownloadFilterSearchButton(key)->click();
            const int column = MainWindowUI::versionTreeKeyColumn();
            const bool found = pumpUntil([&] {
                return tree->isVisible() && tree->topLevelItemCount() > 0 &&
                    tree->topLevelItem(0)->data(column, Qt::UserRole).toString() == modProject;
            }, 8000);
            check(settings && found, "实例下载入口能检索待安装模组");
            if (found) {
                auto *project = tree->topLevelItem(0);
                tree->scrollToItem(project);
                clickDetailTreeRow(tree, tree->visualItemRect(project).center());
                auto *detail = w.findChild<ResourceDetailPage *>();
                const bool ready = pumpUntil([&] {
                    detail = w.findChild<ResourceDetailPage *>();
                    return detail && detail->isVisible() && detail->versionRowCount() > 0;
                }, 8000);
                check(ready, "实例下载入口打开带前置的模组版本列表");
                if (ready) {
                    bool inspected = false;
                    QTimer prompts;
                    QObject::connect(&prompts, &QTimer::timeout, [&] {
                        auto *box = currentPrompt();
                        if (!box) return;
                        if (box->objectName() == MainWindowUI::resourceDownloadInstancePickerName()) {
                            box->buttonAt(0)->click();
                        } else if (box->findChild<QComboBox *>()) {
                            const auto choices = box->findChildren<QComboBox *>();
                            auto *choice = choices.first();
                            inspected = true;
                            check(choices.size() == 2 && !choices.last()->isEnabled(),
                                  "必需前置缺少项目号时仍列出无法确认的选项");
                            check(choice->currentText().contains(QStringLiteral("2.0.0")) &&
                                      choice->currentData().toInt() == -1,
                                  "通过内容识别改名的前置，默认保留已装版本", choice->currentText());
                            const int alternateIndex = choice->findText(QStringLiteral("下载 2.2.0"));
                            check(alternateIndex > 0, "已装前置可以选择另下兼容版本");
                            check(choice->findText(QStringLiteral("下载 2.3.0")) < 0,
                                  "目标文件名已存在时跳过对应的前置版本");
                            if (alternateIndex < 0) {
                                box->reject();
                                return;
                            }
                            choice->setCurrentIndex(alternateIndex);
                            const auto *note = box->findChild<QLabel *>(InlineMessageBox::noteLabelName());
                            check(note && note->text().contains(QStringLiteral("同时启用")),
                                  "手动另下版本时显示重复启用提示");
                            box->buttonAt(1)->click();
                        } else {
                            box->reject();
                        }
                    });
                    auto *list = detail->versionList();
                    auto *group = list->topLevelItem(0);
                    group->setExpanded(true);
                    auto *row = group->child(0);
                    list->scrollToItem(row);
                    QApplication::processEvents();
                    prompts.start(20);
                    clickDetailTreeRow(list, list->visualItemRect(row).center());
                    check(pumpUntil([&] { return inspected && QFileInfo::exists(addedPath) &&
                                                       QFileInfo::exists(mainPath); }, 12000),
                          "主模组与手选前置版本作为新文件下载");
                    QFile original(existingPath);
                    check(original.open(QIODevice::ReadOnly) && original.readAll() == existing,
                          "另下前置版本后原 JAR 保持原字节");
                }
            }
            if (overlay->isOpen()) overlay->dismiss();
            QFile::remove(existingPath);
            QFile::remove(addedPath);
            QFile::remove(mainPath);
            // 「前置与冲突」只补已安装模组的前置，没有待下载的主文件。
            ResourceInstallController *installer = nullptr;
            for (auto *child : w.children()) {
                if ((installer = dynamic_cast<ResourceInstallController *>(child))) break;
            }
            check(installer != nullptr, "可访问实例前置安装入口");
            if (installer) {
                ResourceCatalog::VersionEntry parent;
                parent.dependencies.append({depProject, QString(), QStringLiteral("required")});
                ModDependencies::Target target;
                target.instanceId = target.gameVersion = idV;
                target.loader = QStringLiteral("fabric");
                const auto missing = ModDependencies::missingRequiredDependencies(parent, {}, target);
                bool selected = false;
                QTimer choose;
                QObject::connect(&choose, &QTimer::timeout, [&] {
                    auto *box = currentPrompt();
                    if (!box) return;
                    auto *choice = box->findChild<QComboBox *>();
                    const int index = choice ? choice->findText(QStringLiteral("下载 2.2.0")) : -1;
                    if (index < 0) { box->reject(); return; }
                    choice->setCurrentIndex(0);
                    check(!box->buttonAt(1)->isEnabled(), "单独补前置未选择文件时禁用下载");
                    choice->setCurrentIndex(index);
                    check(box->buttonAt(1)->isEnabled(), "选择可下载的前置后允许确认");
                    selected = true;
                    box->buttonAt(1)->click();
                });
                choose.start(20);
                installer->completeInstanceDependencies(idV, missing, target.source);
                const bool done = pumpUntil([&] { return selected && QFileInfo::exists(addedPath); }, 12000);
                choose.stop();
                QFile dep(addedPath);
                check(done && dep.open(QIODevice::ReadOnly) && dep.readAll() == addition &&
                          !QFileInfo::exists(mainPath), "单独补前置只安装选定版本，不要求主文件");
                dep.close();
                QFile::remove(addedPath);
            }
            api.modrinthVersionListByProject[modProject] = previousModVersions;
            api.modrinthVersionListByProject[depProject] = previousDepVersions;
            api.extraGetReplies.clear();
            warn->setChecked(false);
        }

        // ================= 第三趟：批量 禁用 / 启用 / 删除 真改盘 =================
        const QString disabledJar = modJar + InstanceFilesPage::disabledSuffix();
        const QString disabledPlain = plainJar + InstanceFilesPage::disabledSuffix();
        struct BatchProbe {
            bool ran = false;
            bool rowsFound = false;
            bool barShown = false;
            bool afterDisableRelisted = false;
            // 盘上的读数**必须在这一发里面记下来**：这三下是**前后串着**做的
            // （禁用 → 启用 → 删除），等整段跑完再到外面去读盘，读到的已经是
            // "启用回来之后 + 删掉一个"那个终态 —— 禁用那一条永远看不见自己的现场。
            bool disabledBoth = false;   ///< 点完「禁用」：两条都挂上了后缀
            bool reenabledBoth = false;  ///< 点完「启用」：又都改回原名了
            bool plainGone = false;      ///< 点完「删除」：选中的那一份没了
            bool modKept = false;        ///< 而没选中的那一份还在
            bool nestedKept = false;     ///< ★ 拿一个**目录**走「禁用」：盘上原样不动
            bool nestedSaid = false;     ///< ★ 而且当场说了一句人话（不是静默什么都不做）
        };
        BatchProbe batch;
        {
            // 删除那一颗会弹「真的要删吗」那个框（产品对整批**只问一次**）：点左边那颗「删除」。
            PromptAnswerer deleter(QList<int>{0});
            // 这一页现在**不阻塞**（`showPage()`）：开完页当场跑这一段。
            // 先把上一趟收页留下的 `DeferredDelete` 冲掉 —— 理由同 runPass 开头那一段：
            // 不然 `findChild()` 会先把那份已经收掉的旧页交回来，而它会在下一个事件循环
            // 里被析构（`mods` 跟着悬空）。
            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
            const auto runBatch = [&] {
                OverlayHost *host = currentPageOverlay();
                auto *page =
                    host != nullptr ? host->findChild<InstanceSettingsDialog *>() : nullptr;
                if (page == nullptr) {
                    return;
                }
                page->showPage(QStringLiteral("mod"));
                InstanceFilesPage *mods = page->filesPage(QStringLiteral("mod"));
                if (mods == nullptr || mods->list() == nullptr) {
                    return;
                }
                batch.rowsFound = pumpUntil([mods] { return mods->list()->count() >= 2; }, 8000);
                // 按路径选中（"选中"这件事在屏幕上就是那一条的选中态，产品按路径记账）。
                // 先把旧的选择**清干净**再选 —— 这个 helper 三个调用点的意思都是
                // 「把选择设成这几条」，而 `setSelected(true)` 只会**加**不会减。
                // 为什么这里必须先清：产品在拨开关时**不**取消选中 —— 那两条会
                // **留在选中**里；不清的话这一发等于"两条都选着"，删除会把 modJar 也
                // 带走，而这条断言的**本意**是"只删选中的那一条"。
                const auto selectByPaths = [&](const QStringList &paths) {
                    mods->list()->clearSelection();
                    for (int row = 0; row < mods->list()->count(); ++row) {
                        QListWidgetItem *item = mods->list()->item(row);
                        if (item != nullptr &&
                            paths.contains(
                                item->data(InstanceFilesPage::pathRole()).toString())) {
                            item->setSelected(true);
                        }
                    }
                    QApplication::processEvents();
                };
                selectByPaths({modJar, plainJar});
                QWidget *bar = mods->selectionBar();
                batch.barShown = bar != nullptr && !bar->isHidden();
                if (QPushButton *b = mods->selectionButtonAt(
                        static_cast<int>(InstanceFilesPage::SelectionAction::Disable))) {
                    b->click();
                }
                QApplication::processEvents();
                // 现场在**这一句**上：三下是串着做的，等整段跑完再读盘读到的已经是终态。
                batch.disabledBoth = QFile::exists(disabledJar) && QFile::exists(disabledPlain);
                // 改完名产品会**重列**那一页（`refreshFilePages()`）⇒ 路径已经带上后缀了。
                batch.afterDisableRelisted = mods->list()->count() >= 2;
                selectByPaths({disabledJar, disabledPlain});
                if (QPushButton *b = mods->selectionButtonAt(
                        static_cast<int>(InstanceFilesPage::SelectionAction::Enable))) {
                    b->click();
                }
                QApplication::processEvents();
                batch.reenabledBoth = QFile::exists(modJar) && QFile::exists(plainJar) &&
                                      !QFile::exists(disabledJar) &&
                                      !QFile::exists(disabledPlain);
                // 删掉那个"无关"的（留下认得出资源的那一个，前面的断言还认它）。
                deleter.start();
                selectByPaths({plainJar});
                if (QPushButton *b = mods->selectionButtonAt(
                        static_cast<int>(InstanceFilesPage::SelectionAction::Delete))) {
                    b->click();
                }
                pumpUntil([&] { return !deleter.answered.isEmpty(); }, 8000);
                deleter.stop();
                batch.plainGone = !QFile::exists(plainJar);
                batch.modKept = QFile::exists(modJar);
                // ---- ★★ ：**目录不许被"禁用"**（用户点名的那一幕）----
                //
                // 走的是悬浮条上那颗「禁用」真正走的那条路（`batchToggleRequested` →
                // 对话框转发 → `MainWindow::toggleInstanceFiles()` → 逐条
                // `toggleInstanceFile()`）。喂进去的是一个**目录** —— 目录不许被改名成
                // `.connector.disabled`（真机上发生过）。这里只该说一句人话，一个字节都
                // 不动盘。整批都不改的话 `toggleInstanceFiles()` 末尾那个「改动失败」框
                // 就是这一句话的出口。
                const int saidBefore = deleter.answered.size();
                if (InstanceFilesPage *dirPage = page->filesPage(QStringLiteral("mod"))) {
                    // 这一发**自己带一个 answerer** —— 上面那个 `deleter` 已经 `stop()`
                    // 过了（它只管"删除"那一问），而整批都没改成的话产品会在末尾弹一个
                    // 「改动失败」的框；没有 answerer 在跑的话那是个嵌套事件循环，测试就
                    // 挂在那儿等一个永远没人点的框。
                    PromptAnswerer nestedAnswerer({0});
                    nestedAnswerer.start();
                    dirPage->batchToggleRequested({nestedModDir}, true);
                    QApplication::processEvents();
                    for (auto &one : nestedAnswerer.answered) {
                        deleter.answered.append(one);
                    }
                    nestedAnswerer.stop();
                }
                batch.nestedKept =
                    QFileInfo(nestedModDir).isDir() &&
                    !QFileInfo(nestedModDir + InstanceFilesPage::disabledSuffix()).exists() &&
                    QFile::exists(nestedModDir + QStringLiteral("/内层/里面的.jar"));
                for (int i = saidBefore; i < deleter.answered.size(); ++i) {
                    // 「文件夹」那两个字是这一句话唯一的记号（产品那句是
                    // 「「…」是一个文件夹，不能启用 / 禁用。」）。
                    if (deleter.answered.at(i).text.contains(QStringLiteral("文件夹"))) {
                        batch.nestedSaid = true;
                    }
                }
                if (auto *back =
                        overlay->findChild<QPushButton *>(OverlayHost::overlayBackButtonName())) {
                    back->click();
                }
                batch.ran = true;
            };
            QMetaObject::invokeMethod(&w, "openInstanceSettings", Qt::DirectConnection,
                                      Q_ARG(QString, idV));
            runBatch();
        }
        check(batch.ran && batch.rowsFound && batch.afterDisableRelisted,
              "T31.3 前提：模组那一页上那两个文件都在，改完名字之后那一页重列了",
              QStringLiteral("跑了=%1 行=%2 重列=%3")
                  .arg(batch.ran ? QStringLiteral("是") : QStringLiteral("不是"),
                       batch.rowsFound ? QStringLiteral("有") : QStringLiteral("没有"),
                       batch.afterDisableRelisted ? QStringLiteral("是") : QStringLiteral("不是")));
        check(batch.barShown,
              "T31.3 前提：选中两条之后那条悬浮操作条露出来了（灰化规则在 ui_check 里量）");
        check(batch.disabledBoth,
              "★★ T31.3 点「禁用」⇒ 盘上那两条都挂上了 `.disabled`"
              "（用户原话「在选中任意数量模组时…显示几个按钮：更新 禁用 启用 全选 反选 取消 删除」）");
        check(batch.reenabledBoth,
              "★★ T31.3 再点「启用」⇒ 又改回来了（那一批里两条都按同一个方向走）");
        check(batch.plainGone && batch.modKept,
              "★★ T31.3 点「删除」⇒ 那一份真从盘上没了，而**没选中的那个一个字节都没动**"
              "（批量删就是批量删，不是把这一页清空）",
              QStringLiteral("选中的那份没了=%1 没选中的那份还在=%2")
                  .arg(batch.plainGone ? QStringLiteral("是") : QStringLiteral("**不是**"),
                       batch.modKept ? QStringLiteral("是") : QStringLiteral("**不是（被连坐了）**")));
        // 要求：「游戏模组文件夹里套的文件夹也会被列出来，而禁用对其的作用只是改个
        // 名」。真机上 `mods/.connector` 就是这么被改成 `.connector.disabled` 的 ——
        // 里面的 jar 一起从游戏眼里消失。现在这一发只说话不动手。
        check(batch.nestedKept && batch.nestedSaid,
              "★★ T31.3 拿一个**目录**走「禁用」：盘上**一个字节都没动**（名字没加后缀、"
              "里面的东西照旧），而且当场说了一句人话 —— 用户原话：「游戏模组文件夹里套的"
              "文件夹也会被列出来，而禁用对其的作用只是改个名」",
              QStringLiteral("目录原样还在=%1 说了那句话=%2")
                  .arg(batch.nestedKept ? QStringLiteral("是") : QStringLiteral("**不是**"),
                       batch.nestedSaid ? QStringLiteral("是") : QStringLiteral("**不是**")));
        // 从实例页真的打开报告，模拟旧缓存没有发行版加载器、项目名也要补查的情形。
        if (overlay->isOpen()) overlay->dismiss();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QMetaObject::invokeMethod(&w, "openInstanceSettings", Qt::DirectConnection, Q_ARG(QString, alternateId));
        auto *page = overlay->findChild<InstanceSettingsDialog *>();
        bool filtered = false;
        QString inspection;
        if (page) {
            const auto path = AppPaths::versionDir(alternateId) + QStringLiteral("/mods/multi.jar");
            writeFileAt(path, QByteArrayLiteral("UNIVERSAL"));
            InstanceIconLookup::Options options;
            options.cacheDir = AppPaths::instanceIconCacheDir();
            options.cacheKey = alternateId;
            const QFileInfo file(path);
            ResourceCatalog::Hit owner;
            owner.projectId = QStringLiteral("SharedParent");
            owner.title = QStringLiteral("Shared Parent");
            const QJsonObject meta{{"id", "Multi31"}, {"version_number", "3.1"}, {"dependencies", QJsonArray{
                QJsonObject{{"project_id", "OtherLoader31"}, {"dependency_type", "required"}},
                QJsonObject{{"project_id", "Optional31"}, {"dependency_type", "optional"}}}}};
            const QJsonObject cached{{"size", file.size()}, {"mtime", file.lastModified().toMSecsSinceEpoch()},
                {"hit", ResourceCatalog::hitToJson(owner)}, {"currentVersion", meta}};
            writeFileAt(InstanceIconLookup::cachePath(options), QJsonDocument(QJsonObject{
                {"version", InstanceIconLookup::kCacheVersion}, {"files", QJsonObject{{file.absoluteFilePath(), cached}}}}).toJson());
            api.modrinthProjectsReply = R"([{"id":"OtherLoader31","title":"Other Loader","loaders":["neoforge"]},{"id":"Optional31","title":"Extra Mod"}])";
            api.extraGetReplies.insert(QStringLiteral("/v2/version/Multi31"),
                R"({"id":"Multi31","project_id":"SharedParent","version_number":"3.1","loaders":["fabric","neoforge"]})");
            QElapsedTimer timeout;
            timeout.start();
            QTimer observe;
            QObject::connect(&observe, &QTimer::timeout, [&] {
                auto *box = currentPrompt();
                if (!box) return;
                auto *text = box->findChild<QPlainTextEdit *>(QStringLiteral("modDependencyInspectionText"));
                if (text) inspection = text->toPlainText();
                filtered = inspection.contains(QStringLiteral("Other Loader [当前加载器不适用]")) &&
                    inspection.contains(QStringLiteral("Extra Mod [可选]")) &&
                    (!box->buttonAt(1) || !box->buttonAt(1)->isVisible());
                if (filtered || timeout.elapsed() > 5000) box->reject();
            });
            observe.start(20);
            page->modInspectDependenciesRequested({file.absoluteFilePath()});
            observe.stop();
            overlay->dismiss();
        }
        check(filtered, "T31.4 前置报告补查旧缓存后自动收起无用的补装按钮，保留可选与不适用说明", inspection);
    }

    TokenStore::clear(TokenStore::microsoftKey());
    TokenStore::clear(TokenStore::minecraftKey());
    TokenStore::clear(TokenStore::accountsKey());
    TokenStore::clear(TokenStore::currentUuidKey());
    check(AccountStore::accounts().isEmpty() && AccountStore::activeUuid().isEmpty(),
          "T31.4 这一节加的账号清干净了");

    restoreSettings();
    check(AppPaths::minecraftDir() == originalDir, "T31.4 数据根目录换回来了");
}

