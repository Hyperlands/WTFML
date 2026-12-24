#include "PresetInstallChecks.hpp"
#include "PresetDependencyChecks.hpp"
#include "PresetManifestChecks.hpp"
#include "PresetPreviewChecks.hpp"
#include "PresetNavigationChecks.hpp"
#include "Theme.hpp"
#include "InlineMessage.hpp"
#include <QJsonObject>
#include <QKeyEvent>
#include <QMouseEvent>
#include "presets/PresetModInstaller.hpp"
#include "presets/PresetModTargets.hpp"
#include "controllers/ActivityCenterController.hpp"
#include "controllers/DownloadBatchController.hpp"
#include "download/DownloadManager.hpp"
#include <QProcess>
#include "download/ResourceStore.hpp"
#include "PresetModEditor.hpp"
#include "PresetEditorPage.hpp"
#include "PresetInstancePicker.hpp"
#include "PresetOptionsEditor.hpp"
#include "PresetManagePage.hpp"
#include "PresetModReview.hpp"
#include "DesignDefaults.hpp"
#include "manage/ModpackExport.hpp"
#include "manage/VersionManager.hpp"
#include "util/AppPaths.hpp"
#include "util/ZipUtil.hpp"
#include <QDialogButtonBox>
#include <QCheckBox>
#include <QComboBox>
#include <QHeaderView>
#include <QTableWidget>
#include <QLineEdit>
#include <QLabel>
#include <QTreeWidget>
#include <QListView>
#include <QListWidget>
#include <QPromise>
#include <QSortFilterProxyModel>
#include <QPersistentModelIndex>
#include <QPushButton>
#include <QScrollArea>
#include <QScrollBar>
#include <QSlider>
#include <QStackedWidget>
#include "presets/PresetStore.hpp"
#include "presets/PresetCatalog.hpp"
#include "controllers/PresetController.hpp"
#include "presets/PresetApply.hpp"
#include "presets/PresetWorkspace.hpp"
#include "presets/VanillaOptions.hpp"
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QBuffer>
#include <QCryptographicHash>
#include <QJsonDocument>
#include <QJsonArray>
#include <QTimer>
#include <QEventLoop>
#include <QFile>
#include <QDir>
#include <QTableWidget>
#include <QFontDatabase>
#include <QApplication>
#include <QPointer>
#include <cstdio>
#include <QSemaphore>
#include <QElapsedTimer>
#include <QThread>
#include <atomic>
#include <memory>

int runPresetInstallChecks() {
    const auto args = QCoreApplication::arguments();
    const int childAt = args.indexOf("--preset-stage-resume");
    if (childAt >= 0) {
        const auto root = args.value(childAt + 1), endpoint = args.value(childAt + 2);
        if (!QDir::isAbsolutePath(root) || !QFileInfo(root + "/tasks.json").isFile()) return 2;
        ActivityCenterController activity; activity.tasks()->setHistoryPath(root + "/tasks.json"); activity.loadHistory();
        DownloadManager files; DownloadBatchController recovery(&activity, &files, [] { return Tasks::invalidTaskId(); });
        ResourceStore store; store.setModrinthApiBaseOverride(endpoint);
        int continued = 0; bool deployed = false;
        recovery.setContinuation({}, [&](Tasks::TaskId id, const QJsonObject &intent) {
            if (intent.value("kind") != "preset-mods" || Presets::snapshotModTargets(root) != intent.value("modTargets").toObject()) return false;
            ++continued;
            auto *task = new Presets::PresetModInstaller(&store, &store);
            task->setRecovery(&activity, id, intent);
            Presets::ModReference ref; ref.platform = "modrinth"; ref.projectId = "main";
            task->start({ref}, root, "1.20.1", "fabric", {}, [] { return false; }, [&](auto result) {
                deployed = result.ok; activity.finish(id, result.ok, {}, false);
            });
            return true;
        });
        recovery.load();
        const auto wait = [](auto done) { QElapsedTimer timer; timer.start(); while (!done() && timer.elapsed() < 10000) QApplication::processEvents(); return done(); };
        for (const auto &task : activity.tasks()->all()) if (recovery.owns(task.id)) {
            if (!recovery.resume(task.id) || !wait([&] { return activity.tasks()->snapshot(task.id).state == Tasks::TaskState::Paused; })) return 3;
            if (continued || QFileInfo::exists(root + "/mods/main.jar")) return 4;
            if (!recovery.resume(task.id) || !wait([&] { return deployed; }) || continued != 1) return 5;
            return QFileInfo::exists(root + "/mods/main.jar") && QFileInfo::exists(root + "/mods/dep.jar") ? 0 : 6;
        }
        return 7;
    }
    int failures = 0;
    auto check = [&](bool ok, const char *name, const QString &detail = QString()) {
        std::printf("%s %s%s\n", ok ? "PASS" : "FAIL", name,
            !ok && !detail.isEmpty() ? (" [" + detail + "]").toUtf8().constData() : "");
        if (!ok) ++failures;
    };
    const auto pumpFor = [](const std::function<bool()> &done, int limitMs) {
        QElapsedTimer deadline;
        deadline.start();
        while (!done() && deadline.elapsed() < limitMs) {
            QApplication::processEvents();
            QThread::msleep(1);
        }
        QApplication::processEvents();
        return done();
    };
    const auto pump = [&pumpFor](const std::function<bool()> &done) {
        return pumpFor(done, 4000);
    };
    /// 32 MiB 本地文件的后台哈希在慢 runner 上会超过 4 秒（CI #319）；这一档只给
    /// 预设安装那几段用，普通界面断言仍按 4 秒判"没有立刻发生"。
    const auto pumpSlow = [&pumpFor](const std::function<bool()> &done) {
        return pumpFor(done, 30000);
    };
    struct CatalogGate {
        QSemaphore entered, release;
        std::atomic<int> calls{0};
        std::atomic<bool> done{false};
    };
    const auto scanGate = [](const std::shared_ptr<CatalogGate> &gate, const QString &root) {
        ++gate->calls;
        gate->entered.release();
        (void)gate->release.tryAcquire(1, 3000); // A failing test cannot leave a worker stuck.
        gate->done = true;
        Presets::CatalogSnapshot snapshot;
        snapshot.root = root;
        return snapshot;
    };
    {
        const auto first = std::make_shared<CatalogGate>();
        const auto second = std::make_shared<CatalogGate>();
        int deliveries = 0;
        QString deliveredRoot;
        bool onGuiThread = false;
        Presets::CatalogLoader loader(nullptr, [=](const QString &root) {
            return scanGate(root == QLatin1String("A") ? first : second, root);
        });
        const auto completed = [&](const Presets::CatalogSnapshot &snapshot) {
            ++deliveries;
            deliveredRoot = snapshot.root;
            onGuiThread = QThread::currentThread() == qApp->thread();
        };
        loader.load(QStringLiteral("A"), completed);
        loader.load(QStringLiteral("A"), completed);
        check(pump([&] { return first->entered.available() > 0; }) && loader.isLoading() && !first->done && first->calls == 1,
              "catalog reader runs in background and repeated opens share one request");
        loader.load(QStringLiteral("B"), completed);
        check(pump([&] { return second->entered.available() > 0; }), "new catalog root starts a new generation");
        first->release.release();
        check(pump([&] { return first->done.load(); }) && deliveries == 0 && loader.isLoading(),
              "old root completion cannot replace a newer in-flight catalog");
        second->release.release();
        check(pump([&] { return !loader.isLoading(); }) && deliveries == 1 &&
                  deliveredRoot == QLatin1String("B") && onGuiThread,
              "only current catalog is delivered on the GUI thread");
    }
    {
        const auto gate = std::make_shared<CatalogGate>();
        int deliveries = 0;
        auto loader = std::make_unique<Presets::CatalogLoader>(nullptr, [=](const QString &root) { return scanGate(gate, root); });
        loader->load(QStringLiteral("cancelled"), [&](const auto &) { ++deliveries; });
        check(pump([&] { return gate->entered.available() > 0; }), "invalidated catalog fixture is running");
        loader->invalidate();
        gate->release.release();
        check(pump([&] { return gate->done.load(); }) && !loader->isLoading() && deliveries == 0,
              "explicit refresh invalidates older asynchronous results");
        loader.reset();
    }
    {
        const auto gate = std::make_shared<CatalogGate>();
        int deliveries = 0;
        auto loader = std::make_unique<Presets::CatalogLoader>(nullptr, [=](const QString &root) { return scanGate(gate, root); });
        loader->load(QStringLiteral("destroyed"), [&](const auto &) { ++deliveries; });
        check(pump([&] { return gate->entered.available() > 0; }), "destroyed loader fixture is running");
        loader.reset();
        gate->release.release();
        check(pump([&] { return gate->done.load(); }) && deliveries == 0,
              "destroying loader never calls back into deleted UI");
    }
    {
        const auto gate = std::make_shared<CatalogGate>();
        QWidget host;
        PresetController::Host callbacks;
        callbacks.readCatalog = [=](const QString &root) { return scanGate(gate, root); };
        PresetController controller(nullptr, &host, callbacks);
        controller.open();
        controller.open();
        auto *page = host.findChild<PresetManagePage *>();
        bool uiEvent = false;
        QTimer::singleShot(0, &host, [&] { uiEvent = true; });
        check(pump([&] { return uiEvent && gate->entered.available() > 0; }) &&
                  page && page->isBusy() && !gate->done && gate->calls == 1,
              "real preset page opens and processes input before catalog I/O finishes");
        auto *status = page ? page->findChild<QLabel *>(PresetManagePage::statusLabelName()) : nullptr;
        check(status && !status->isHidden() && status->parentWidget() == page &&
                  status->text().contains(QStringLiteral("读取")),
              "catalog loading feedback stays outside the scrolling editor");
        gate->release.release();
        check(pump([&] { return page && !page->isBusy(); }) &&
                  page->findChild<QPushButton *>(PresetManagePage::newButtonName())->isEnabled(),
              "catalog completion restores preset actions");
        gate->done = false;
        (void)gate->entered.tryAcquire(gate->entered.available());
        controller.refreshList();
        page->showStatus(QStringLiteral("保存了。"));
        uiEvent = false;
        QTimer::singleShot(0, &host, [&] { uiEvent = true; });
        check(pump([&] { return uiEvent && gate->entered.available() > 0; }) &&
                  page->isBusy() && !gate->done,
              "mutation catalog refresh keeps GUI responsive while reading storage");
        gate->release.release();
        check(pump([&] { return !page->isBusy(); }) && status->text() == QStringLiteral("保存了。"),
              "mutation refresh restores actions without erasing operation feedback");
        gate->done = false;
        (void)gate->entered.tryAcquire(gate->entered.available());
        controller.open();
        check(pump([&] { return gate->entered.available() > 0; }), "page destruction fixture is running");
        delete page;
        gate->release.release();
        check(pump([&] { return !controller.catalogLoading(); }) && gate->done && !host.findChild<PresetManagePage *>(),
              "catalog completion tolerates page deletion while controller remains alive");
    }
    {
        QTemporaryDir root;
        check(root.isValid(), "large preset naming fixture has an isolated data root");
        if (root.isValid()) {
            const auto previousRoot = qApp->property("wtfml.testDefaultMinecraftDir");
            qApp->setProperty("wtfml.testDefaultMinecraftDir", root.path());
            {
                Presets::CatalogSnapshot catalog;
                for (int i = 1; i <= 1000; ++i) {
                    Presets::PresetSummary summary;
                    summary.id = Presets::newPresetId();
                    summary.name = i == 1 ? QStringLiteral("新预设") : QStringLiteral("新预设 %1").arg(i);
                    summary.category = Presets::PresetCategory::GameSettings;
                    catalog.presets.append(summary);
                }
                const auto calls = std::make_shared<std::atomic<int>>(0);
                PresetController::Host callbacks;
                callbacks.readCatalog = [catalog, calls](const QString &path) {
                    return ++*calls == 1 ? catalog : Presets::readCatalog(path);
                };
                QWidget host;
                PresetController controller(nullptr, &host, callbacks);
                controller.open();
                check(pump([&] { return !controller.catalogLoading() && !controller.detailsLoading(); }), "large preset naming catalog loads");
                controller.createPreset(Presets::presetCategoryKey(Presets::PresetCategory::GameSettings));
                check(pump([&] { return !controller.catalogLoading() && !controller.detailsLoading(); }), "new preset refresh completes");
                auto *page = host.findChild<PresetManagePage *>();
                bool ok = false;
                const auto created = Presets::loadManifest(PresetController::presetsRoot(), page ? page->currentPresetId() : QString(), &ok);
                // The 1000 catalog names deliberately have no files on disk. A
                // synchronous disk rescan would lose them and choose the base name.
                check(ok && created.name == QStringLiteral("新预设 1001") && *calls == 2,
                      "new preset uses loaded names beyond 999 without rescanning manifests");
                if (ok) Presets::remove(PresetController::presetsRoot(), created.id);
            }
            qApp->setProperty("wtfml.testDefaultMinecraftDir", previousRoot);
        }
    }
    {
        QTemporaryDir root;
        check(root.isValid(), "install picker fixture has an isolated data root");
        if (root.isValid()) {
            const auto previousRoot = qApp->property("wtfml.testDefaultMinecraftDir");
            qApp->setProperty("wtfml.testDefaultMinecraftDir", root.path());
            const QString presetsRoot = PresetController::presetsRoot();
            const QString gameId = Presets::newPresetId();
            const QString modsId = Presets::newPresetId();
            const QString packsId = Presets::newPresetId();
            const QString dataId = Presets::newPresetId();
            const QString compositeId = Presets::newPresetId();
            const QString childModsId = Presets::newPresetId();
            const QString childPacksId = Presets::newPresetId();
            const auto add = [&presetsRoot](const QString &id, const QString &name,
                                            Presets::PresetCategory category,
                                            const QJsonObject &components = QJsonObject()) {
                Presets::PresetManifest manifest;
                manifest.id = id;
                manifest.name = name;
                manifest.category = category;
                if (!components.isEmpty()) {
                    manifest.editorState.insert(QStringLiteral("components"), components);
                }
                return Presets::saveManifest(presetsRoot, manifest);
            };
            QJsonObject parts;
            parts.insert(Presets::presetCategoryKey(Presets::PresetCategory::Mods), childModsId);
            parts.insert(Presets::presetCategoryKey(Presets::PresetCategory::ResourcePacks),
                         childPacksId);
            Presets::PresetIndex index;
            index.order = {gameId, modsId, packsId, dataId, compositeId};
            const bool written =
                add(gameId, QStringLiteral("游戏设置"), Presets::PresetCategory::GameSettings)
                && add(modsId, QStringLiteral("模组"), Presets::PresetCategory::Mods)
                && add(packsId, QStringLiteral("资源包"), Presets::PresetCategory::ResourcePacks)
                && add(dataId, QStringLiteral("数据包"), Presets::PresetCategory::DataPacks)
                && add(compositeId, QStringLiteral("综合"), Presets::PresetCategory::Unset, parts)
                && Presets::saveIndex(presetsRoot, index);
            check(written, "install picker fixture writes four presets plus a composite");
            if (written) {
                QWidget host;
                host.show();
                PresetController controller(nullptr, &host, PresetController::Host{});
                const PresetController::InstallPickerData picker = controller.installPickerData();
                const auto idsOf = [&picker](Presets::PresetCategory category) {
                    QStringList ids;
                    for (const Presets::PresetSummary &summary :
                         picker.optionsFor(Presets::presetCategoryKey(category))) {
                        ids.append(summary.id);
                    }
                    return ids;
                };
                check(picker.presets.size() == 5,
                      "install picker reads the whole store in one pass");
                check(idsOf(Presets::PresetCategory::GameSettings) == QStringList{gameId},
                      "install picker only offers a category's own presets in it");
                // 复合预设那几段跟着父项次序排在普通预设后面，子项带着父项的名字。
                check(idsOf(Presets::PresetCategory::Mods) == QStringList{modsId, childModsId},
                      "install picker offers a composite preset's mod part under mods");
                controller.open();
                check(pump([&] { return !controller.catalogLoading() && !controller.detailsLoading(); }),
                      "composite category fixture opens");
                auto *page = host.findChild<PresetManagePage *>();
                check(page && !page->hasEmbeddedEditor(), "catalog selection does not open a hidden editor");
                auto *chip = page ? page->findChild<QPushButton *>(
                    PresetManagePage::categoryChipName(QStringLiteral("composite"))) : nullptr;
                if (chip) chip->click();
                auto *list = page ? page->findChild<QTreeWidget *>(PresetManagePage::presetListName()) : nullptr;
                auto *row = list ? list->currentItem() : nullptr;
                const bool selectedComposite = chip && chip->isChecked() && row &&
                    page->currentPresetId() == compositeId;
                check(selectedComposite, "composite category filter selects the composite preset",
                      page ? page->currentPresetId() : QStringLiteral("missing preset page"));
                if (selectedComposite) list->itemClicked(row, 0);
                auto *meta = host.findChild<QLabel *>(QStringLiteral("presetMetaLabel"));
                const bool headerMatches = selectedComposite && meta && pump([&] {
                    return page->hasEmbeddedEditor() && meta->isVisible() &&
                           meta->text().contains(QStringLiteral("综合预设"));
                });
                check(headerMatches, "composite preset detail header agrees with the catalog category",
                    meta ? meta->text() : QStringLiteral("missing preset header"));
                check(idsOf(Presets::PresetCategory::ResourcePacks)
                          == QStringList{packsId, childPacksId},
                      "install picker offers a composite preset's pack part under resource packs");
                check(idsOf(Presets::PresetCategory::DataPacks) == QStringList{dataId},
                      "install picker does not invent a part a composite preset lacks");
                check(picker.optionsFor(QStringLiteral("no-such-category")).isEmpty(),
                      "install picker answers an unknown category with nothing");
                bool compositeSeen = false;
                for (const PresetController::InstallPickerPreset &row : picker.presets) {
                    if (row.summary.id != compositeId) continue;
                    compositeSeen =
                        row.componentsLoaded
                        && row.components.value(
                               Presets::presetCategoryKey(Presets::PresetCategory::Mods))
                               == childModsId
                        && row.components.size() == 2;
                }
                check(compositeSeen,
                      "install picker carries the composite's parts without rereading the manifest");
                for (const Presets::PresetSummary &option :
                     picker.optionsFor(Presets::presetCategoryKey(Presets::PresetCategory::Mods))) {
                    if (option.id == childModsId) {
                        check(option.name == QStringLiteral("综合")
                                  && option.category == Presets::PresetCategory::Mods,
                              "a composite part keeps the parent's name and takes the asked category");
                    }
                }
            }
            qApp->setProperty("wtfml.testDefaultMinecraftDir", previousRoot);
        }
    }
    {
        QTemporaryDir root;
        check(root.isValid(), "preset validation fixture has an isolated root");
        if (root.isValid()) {
            const auto previousRoot = qApp->property("wtfml.testDefaultMinecraftDir");
            qApp->setProperty("wtfml.testDefaultMinecraftDir", root.path());
            {
                const auto manifest = Presets::create(PresetController::presetsRoot(), QStringLiteral("Validation fixture"), {},
                                                      Presets::PresetCategory::GameSettings);
                QWidget host;
                host.resize(1000, 700);
                host.show();
                PresetController controller(nullptr, &host, PresetController::Host{});
                controller.open();
                check(pump([&] { return !controller.catalogLoading() && !controller.detailsLoading(); }),
                      "preset validation fixture loads");
                auto *list = host.findChild<QTreeWidget *>(PresetManagePage::presetListName());
                if (list && list->currentItem()) list->itemClicked(list->currentItem(), 0);
                auto *nav = host.findChild<QTreeWidget *>(QStringLiteral("presetDetailNav"));
                auto *apply = host.findChild<QPushButton *>(PresetManagePage::applyButtonName());
                auto *blocker = host.findChild<QLabel *>(QStringLiteral("presetApplyBlocker"));
                auto *target = host.findChild<QComboBox *>(PresetManagePage::applyInstanceComboName());
                if (nav && nav->topLevelItemCount() > 1) {
                    auto *transfer = nav->topLevelItem(nav->topLevelItemCount() - 1);
                    nav->setCurrentItem(transfer->child(1));
                    check(apply && target && apply->parentWidget() == target->parentWidget() &&
                              apply->isVisibleTo(&host) && !apply->isEnabled() &&
                              blocker && blocker->isVisibleTo(&host) && !blocker->text().isEmpty(),
                          "preset apply row owns its button and shows why it is disabled");
                    nav->setCurrentItem(transfer->child(0));
                    check(apply && !apply->isVisibleTo(&host),
                          "preset extraction does not show the apply button");
                    nav->setCurrentItem(nav->topLevelItem(1)->child(0));
                }
                auto *editor = host.findChild<QDialog *>(QStringLiteral("presetEditorPage"));
                auto *name = editor ? editor->findChild<QLineEdit *>(QStringLiteral("presetEditorName")) : nullptr;
                auto *save = editor ? editor->findChild<QPushButton *>(QStringLiteral("presetEditorPublish")) : nullptr;
                auto *error = editor ? editor->findChild<QLabel *>(QStringLiteral("presetEditorProblem")) : nullptr;
                check(nav && name && save && error && !name->isVisibleTo(editor),
                      "preset validation starts from a non-overview editor section");
                if (nav && name && save && error) {
                    name->clear();
                    save->click();
                    check(pump([&] { return editor->isEnabled() && error->text().contains(QStringLiteral("请填写预设名称")); }) &&
                              name->isVisibleTo(editor) && name->hasFocus() &&
                              nav->currentItem() == nav->topLevelItem(0) &&
                              error->styleSheet().contains(Theme::errorTextColor(editor->palette()).name()),
                          "missing name highlights the editor error and focuses the overview name field");
                    name->setText(manifest.name);
                    save->click();
                    check(pump([&] { return editor->isEnabled() && error->text().contains(QStringLiteral("至少添加并启用一项")); }) &&
                              !error->isHidden() && error->styleSheet().contains(Theme::errorTextColor(editor->palette()).name()),
                          "publishing with no enabled content shows the error in the editor");
                }
            }
            qApp->setProperty("wtfml.testDefaultMinecraftDir", previousRoot);
        }
    }
    QTemporaryDir scratch;
    QTcpServer server;
    check(scratch.isValid() && server.listen(QHostAddress::LocalHost, 0), "local preset fixture starts");
    if (!server.isListening()) return 1;
    const QByteArray payload("preset-fixture-jar");
    const QByteArray legacyPayload("legacy-installed-jar");
    int scenario = 0;
    int exactQueries = 0;
    QPointer<Presets::PresetModInstaller> activeTask;
    QString activeRoot;
    bool mutatedInventory = false;
    int hashQueries = 0;
    bool validHashRequests = true;
    bool holdPresetDownload = false;
    int presetFileRequests = 0;
    int presetProjectRequests = 0;
    int pickerFingerprintRequests = 0;
    bool failPresetProjects = false;
    QPointer<QTcpSocket> deferredFingerprints;
    QJsonArray requestedFingerprints;
    bool expireNextPresetFile = false;
    const auto sendReply = [](QTcpSocket *socket, int status, const QByteArray &body) {
        socket->write("HTTP/1.1 " + QByteArray::number(status) + " Fixture\r\nContent-Length: " + QByteArray::number(body.size()) +
                      "\r\nContent-Type: application/json\r\nConnection: close\r\n\r\n" + body);
        socket->disconnectFromHost();
    };
    QObject::connect(&server, &QTcpServer::newConnection, &server, [&] {
        while (auto *socket = server.nextPendingConnection()) {
            QObject::connect(socket, &QTcpSocket::readyRead, socket, [&, socket] {
                const auto request = socket->property("request").toByteArray() + socket->readAll();
                socket->setProperty("request", request);
                if (!request.contains("\r\n\r\n") || socket->property("served").toBool()) return;
                const int headerEnd = request.indexOf("\r\n\r\n") + 4;
                qint64 contentLength = 0;
                for (const auto &line : request.left(headerEnd).split('\n'))
                    if (line.toLower().startsWith("content-length:")) contentLength = line.mid(15).trimmed().toLongLong();
                if (request.size() < headerEnd + contentLength) return;
                socket->setProperty("served", true);
                if (request.contains("/file.jar")) {
                    ++presetFileRequests;
                    if (holdPresetDownload) { socket->write("HTTP/1.1 200 OK\r\nContent-Length: 18\r\n\r\np"); return; }
                    if (expireNextPresetFile) {
                        expireNextPresetFile = false;
                        socket->write("HTTP/1.1 403 Expired\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
                        socket->disconnectFromHost(); return;
                    }
                }
                if (scenario == 5) return;
                QByteArray body = payload;
                if (scenario == 29 && request.contains("/project/") && !mutatedInventory) {
                    QFile::remove(activeRoot + QStringLiteral("/wtfml.preset-mod-install.json"));
                    mutatedInventory = QDir().rmdir(activeRoot);
                }
                if (scenario == 25 && request.contains("/file.jar") && !mutatedInventory) {
                    mutatedInventory = true;
                    QFile changed(activeRoot + QStringLiteral("/mods/renamed.jar"));
                    if (changed.open(QIODevice::WriteOnly)) changed.write("externally-changed");
                }
                int status = 200;
                if (request.startsWith("GET /projects?")) {
                    ++presetProjectRequests;
                    if (failPresetProjects) status = 503;
                    body = R"([{"id":"mod-a","slug":"sodium-fixture","title":"Sodium"},{"id":"mod-b","title":"AppleSkin"},{"id":"mod-c","title":"Published name"}])";
                }
                if (request.startsWith("POST /v1/fingerprints ")) {
                    requestedFingerprints = QJsonDocument::fromJson(request.mid(headerEnd)).object().value("fingerprints").toArray();
                    ++pickerFingerprintRequests;
                    deferredFingerprints = socket;
                    return;
                }
                if (request.contains("/project/")) {
                    const bool missing = request.contains("/missing/");
                    const bool dependency = request.contains("/dep/");
                    QJsonArray versions;
                    if (!missing) {
                        const QString hash = (scenario == 3 || ((scenario == 7 || scenario == 10) && dependency)) ? QString(40, QLatin1Char('0')) :
                            QString::fromLatin1(QCryptographicHash::hash(payload, QCryptographicHash::Sha1).toHex());
                        QJsonArray dependencies;
                        if (!dependency) dependencies.append(QJsonObject{{"project_id", "dep"}, {"dependency_type", "required"}});
                        if (!dependency && scenario == 8) {
                            auto pin = dependencies[0].toObject(); pin.insert("version_id", "dep-old"); dependencies[0] = pin;
                        }
                        if (!dependency && scenario >= 11 && scenario < 41) {
                            dependencies = QJsonArray{QJsonObject{{"version_id", "dep-exact"}, {"dependency_type", "required"}}};
                            if (scenario == 16) dependencies.append(dependencies[0]);
                        }
                        versions.append(QJsonObject{{"id", dependency ? "dep-version" : "main-version"},
                            {"version_number", "1"}, {"game_versions", QJsonArray{"1.20.1"}}, {"loaders", QJsonArray{"fabric"}},
                            {"dependencies", dependencies}, {"files", QJsonArray{QJsonObject{
                                {"url", QStringLiteral("http://127.0.0.1:%1/file.jar").arg(server.serverPort())},
                                {"filename", dependency ? "dep.jar" : scenario == 41 ? "main.txt" : "main.jar"},
                                {"size", payload.size()}, {"primary", true},
                                {"hashes", QJsonObject{{"sha1", hash}}}}}}});
                        if (dependency && scenario == 8) {
                            auto old = versions[0].toObject(); old.insert("id", "dep-old");
                            auto files = old.value("files").toArray(); auto file = files[0].toObject();
                            file.insert("filename", "dep-old.jar"); files[0] = file; old.insert("files", files);
                            versions.append(old);
                        }
                    }
                    body = QJsonDocument(versions).toJson(QJsonDocument::Compact);
                }
                if (request.contains("/version/")) {
                    ++exactQueries;
                    if (scenario == 17) {
                        // Cancel only after the request actually arrived: no timing race
                        // with metadata processing on a slow CI runner.
                        if (activeTask) QTimer::singleShot(0, activeTask, [task = activeTask] {
                            if (task) task->cancel();
                        });
                        return;
                    }
                    const bool leaf = request.contains("/leaf-exact");
                    QJsonObject release{
                        {"id", scenario == 14 ? "wrong-release" : (leaf ? "leaf-exact" : "dep-exact")},
                        {"project_id", leaf ? "leaf" : "dep"},
                        {"version_number", "1"},
                        {"game_versions", QJsonArray{scenario == 15 ? "1.19.4" : "1.20.1"}},
                        {"loaders", QJsonArray{"fabric"}},
                        {"dependencies", scenario == 18 && !leaf
                            ? QJsonArray{QJsonObject{{"version_id", "leaf-exact"}, {"dependency_type", "required"}}}
                            : QJsonArray{}},
                        {"files", QJsonArray{QJsonObject{
                            {"url", QStringLiteral("http://127.0.0.1:%1/file.jar").arg(server.serverPort())},
                            {"filename", leaf ? "leaf-exact.jar" : "dep-exact.jar"},
                            {"size", payload.size()}, {"primary", true},
                            {"hashes", QJsonObject{{"sha1", QString::fromLatin1(QCryptographicHash::hash(payload, QCryptographicHash::Sha1).toHex())}}}}}}};
                    if (scenario == 12) status = 404;
                    if (scenario == 19) release.remove("project_id");
                    body = scenario == 13 ? QByteArray("not-json") : QJsonDocument(release).toJson(QJsonDocument::Compact);
                }
                if (request.startsWith("POST /version_files ")) {
                    ++hashQueries;
                    const auto lookup = QJsonDocument::fromJson(request.mid(headerEnd)).object();
                    const auto hashes = lookup.value("hashes").toArray();
                    QSet<QString> unique;
                    for (const auto &hash : hashes) unique.insert(hash.toString());
                    validHashRequests = validHashRequests && !hashes.isEmpty() && hashes.size() <= 100
                        && hashes.size() == unique.size() && lookup.size() == 2
                        && lookup.value("algorithm").toString() == QStringLiteral("sha1");
                    if (scenario == 38) {
                        if (activeTask) QTimer::singleShot(0, activeTask, [task = activeTask] { if (task) task->cancel(); });
                        return;
                    }
                    QJsonObject found;
                    const QString legacySha = QString::fromLatin1(QCryptographicHash::hash(legacyPayload, QCryptographicHash::Sha1).toHex());
                    if (scenario >= 30 && scenario != 33 && scenario != 34 && scenario != 35 && scenario != 40) {
                        const QJsonObject release{
                            {"id", scenario == 31 ? "dep-old" : "dep-exact"}, {"project_id", "dep"},
                            {"version_number", "old"}, {"game_versions", QJsonArray{scenario == 32 ? "1.19.4" : "1.20.1"}},
                            {"loaders", QJsonArray{"fabric"}}, {"dependencies", QJsonArray{}},
                            {"files", QJsonArray{QJsonObject{{"filename", "old-download-name.jar"},
                                {"url", QStringLiteral("http://127.0.0.1:%1/file.jar").arg(server.serverPort())},
                                {"size", legacyPayload.size()}, {"primary", true},
                                {"hashes", QJsonObject{{"sha1", scenario == 37 ? QString(40, QLatin1Char('0')) : legacySha}}}}}}};
                        found.insert(scenario == 36 ? QString(40, QLatin1Char('1')) : legacySha, release);
                    }
                    if (scenario == 34) status = 429;
                    body = scenario == 35 ? QByteArray("invalid-json") : QJsonDocument(found).toJson(QJsonDocument::Compact);
                }
                sendReply(socket, status, body);
            });
            QObject::connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
        }
    });
    for (bool expired : {false, true}) {
        const auto root = scratch.filePath(expired ? "expired-preset" : "restart-preset"); QDir().mkpath(root);
        ActivityCenterController activity; activity.tasks()->setHistoryPath(root + "/tasks.json");
        const auto id = activity.begin(Tasks::TaskKind::Install, "preset stage", "test");
        ResourceStore store; const auto endpoint = QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort());
        store.setModrinthApiBaseOverride(endpoint);
        QPointer<Presets::PresetModInstaller> task = new Presets::PresetModInstaller(&store, &store);
        const QJsonObject intent{{"kind", "preset-mods"}, {"modTargets", Presets::snapshotModTargets(root)}};
        task->setRecovery(&activity, id, intent);
        Presets::ModReference ref; ref.platform = "modrinth"; ref.projectId = "main";
        bool finished = false; holdPresetDownload = true; const int before = presetFileRequests;
        task->start({ref}, root, "1.20.1", "fabric", {}, [] { return false; }, [&](auto) { finished = true; });
        check(pump([&] { return presetFileRequests > before; }) && task && task->pauseDownload() && !finished,
              "preset file stage pauses without deployment or a failure terminal signal");
        check(activity.tasks()->saveHistory(), "paused preset task history saved");
        delete task.data(); holdPresetDownload = false; expireNextPresetFile = expired;
        QProcess child; auto childArgs = args.mid(1); childArgs << "--preset-stage-resume" << root << endpoint;
        child.start(QCoreApplication::applicationFilePath(), childArgs);
        QElapsedTimer timer; timer.start();
        while (child.state() != QProcess::NotRunning && timer.elapsed() < 15000) QApplication::processEvents();
        check(child.state() == QProcess::NotRunning && child.exitCode() == 0,
              "fresh process fills preset stage then waits for explicit deployment and rechecks metadata", QString::fromUtf8(child.readAllStandardOutput() + child.readAllStandardError()));
        if (child.state() != QProcess::NotRunning) { child.kill(); child.waitForFinished(1000); }
        check(presetFileRequests == before + (expired ? 3 : 2) && QFileInfo::exists(root + "/mods/main.jar"),
              "restart reuses verified stage; expired source requires explicit requery and never silently deploys");
    }
    {
        const auto previousRoot = AppPaths::minecraftDir();
        for (const QString mode : {QString("normal"), QString("cancel"), QString("changed"), QString("destroy"), QString("running")}) {
            scenario = 0;
            const auto gameRoot = scratch.filePath("controller-resume-" + mode);
            const QString instance = "resume-fixture";
            const auto root = gameRoot + "/versions/" + instance;
            QDir().mkpath(root + "/mods");
            AppPaths::setMinecraftDir(gameRoot);
            VersionManager versions;
            check(versions.updateVersionMeta(instance, {{"realVersion","1.20.1"},{"loaderName","Fabric"},{"loaderVersion","0.16.9"}}),
                  "controller resume owns isolated version metadata");
            QFile bulk(root + "/mods/local-data.bin");
            bool prepared=bulk.open(QIODevice::WriteOnly);
            const QByteArray chunk(1024*1024,'r');
            for(int i=0;i<32 && prepared;++i) prepared=bulk.write(chunk)==chunk.size();
            bulk.close();
            check(prepared,"controller resume owns a 32 MiB original");
            if(!prepared)continue;
            auto manifest=Presets::create(PresetController::presetsRoot(),"resume fixture",{},Presets::PresetCategory::Mods);
            Presets::ModReference ref;ref.platform="modrinth";ref.projectId="main";manifest.modReferences.append(ref);
            check(Presets::saveManifest(PresetController::presetsRoot(),manifest),"controller resume stores exact preset consent");
            const auto targets=Presets::snapshotModTargets(root);
            if(mode=="changed") {QFile added(root+"/mods/external.json");check(added.open(QIODevice::WriteOnly)&&added.write("user-file")==9,"controller resume external change fixture");}
            QString loader,loaderVersion;versions.instanceLoaderInfo(instance,&loader,&loaderVersion);
            const QJsonObject intent{{"kind","preset-mods"},{"root",gameRoot},{"instance",instance},
                {"game",versions.instanceGameVersion(instance)},{"loader",loader},{"modTargets",targets},
                {"selection",QJsonArray{Presets::manifestToJson(manifest)}}};
            ActivityCenterController activity;activity.tasks()->setHistoryPath(gameRoot+"/tasks.json");
            const auto id=activity.begin(Tasks::TaskKind::Install,"controller continuation",instance);
            QWidget host;bool running=false,busy=false;
            PresetController::Host callbacks;
            callbacks.isRunning=[&](const QString &){return running;};
            callbacks.setFileOperationBusy=[&](const QString &,bool value){busy=value;};
            auto controller=std::make_unique<PresetController>(&versions,&host,callbacks);
            controller->setRecoveryHost(&activity,{});
            const int before=presetFileRequests;
            QElapsedTimer submit;submit.start();
            check(controller->continueModInstallation(id,intent)&&controller->isInstallingMods()&&busy,
                "real continuation admits background validation while retaining instance busy guard");
            printf("MEASURE preset-controller-resume mode=%s bytes=33554432 submit_us=%lld\n",qPrintable(mode),static_cast<long long>(submit.nsecsElapsed()/1000));
            check(activity.tasks()->snapshot(id).detail.contains(QStringLiteral("后台建立"))&&presetFileRequests==before,
                "real continuation returns before target hash, platform queries or deployment");
            for(auto *store:controller->findChildren<ResourceStore *>())store->setModrinthApiBaseOverride(QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort()));
            check(!controller->continueModInstallation(id,intent),"duplicate continuation cannot create a second validator");
            if(mode=="running")running=true;
            if(mode=="cancel")controller->cancelModInstall();
            if(mode=="destroy") {controller.reset();QApplication::processEvents();}
            else check(pump([&]{
                if (mode == "normal") {
                    for (auto *dialog : host.findChildren<QDialog *>()) {
                        auto *review = dynamic_cast<PresetModReview *>(dialog);
                        if (review && review->isVisible())
                            review->findChild<QPushButton *>(PresetModReview::confirmButtonName())->click();
                    }
                }
                return !controller->isInstallingMods();
            }),"real continuation finishes validation or safely rejects it");
            check(QFileInfo::exists(root+"/mods/main.jar")==(mode=="normal"),"real continuation never deploys after change, cancellation, destruction or running state");
            if(mode=="normal")check(activity.tasks()->snapshot(id).state==Tasks::TaskState::Succeeded,"unchanged continuation completes the same original task");
            else check(presetFileRequests==before,"rejected real continuation does not download a mod");
            if(mode=="cancel")check(activity.tasks()->snapshot(id).state==Tasks::TaskState::Cancelled,"user-cancelled continuation is cancelled rather than failed");
            check(QFileInfo(root+"/mods/local-data.bin").size()==32LL*1024*1024,"real continuation retains original user file");
        }
        AppPaths::setMinecraftDir(previousRoot);
    }
    for (const QString mode : {QString("normal"), QString("cancel"), QString("changed"), QString("destroy")}) {
        scenario = 0;
        const auto root = scratch.filePath("initial-snapshot-" + mode);
        QDir().mkpath(root + "/mods");
        const auto original = root + "/mods/local-data.bin";
        QFile bulk(original);
        bool prepared = bulk.open(QIODevice::WriteOnly);
        const QByteArray chunk(1024 * 1024, 's');
        for (int i = 0; i < 32 && prepared; ++i) prepared = bulk.write(chunk) == chunk.size();
        bulk.close();
        check(prepared, "initial preset snapshot owns a 32 MiB local file");
        if (!prepared) continue;
        ActivityCenterController activity; activity.tasks()->setHistoryPath(root + "/tasks.json");
        const auto id = activity.begin(Tasks::TaskKind::Install, "initial snapshot", "test");
        ResourceStore store;
        store.setModrinthApiBaseOverride(QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort()));
        QPointer<Presets::PresetModInstaller> task = new Presets::PresetModInstaller(&store, &store);
        QJsonObject intent{{"kind", "preset-mods"}};
        if (mode == "changed") {
            intent.insert("modTargets", Presets::snapshotModTargets(root));
            QFile added(root + "/mods/external.json");
            check(added.open(QIODevice::WriteOnly) && added.write("user-file") == 9, "initial snapshot external change fixture");
        }
        task->setRecovery(&activity, id, intent);
        Presets::ModReference ref; ref.platform = "modrinth"; ref.projectId = "main";
        bool finished = false; Presets::PresetModInstaller::Result result;
        const int before = presetFileRequests;
        QElapsedTimer submit; submit.start();
        task->start({ref}, root, "1.20.1", "fabric", {}, [] { return false; }, [&](auto value) { result = value; finished = true; });
        const auto submittedUs = submit.nsecsElapsed()/1000;
        check(!finished && activity.tasks()->snapshot(id).detail.contains(QStringLiteral("后台建立")) && presetFileRequests == before,
              "initial snapshot returns before hashing completion, network or deployment");
        printf("MEASURE preset-initial-snapshot mode=%s bytes=33554432 submit_us=%lld\n",qPrintable(mode),static_cast<long long>(submittedUs));
        if (mode == "cancel") task->cancel();
        if (mode == "destroy") {
            delete task.data();
            QApplication::processEvents();
            check(task.isNull() && !finished, "destroyed initial snapshot owner never delivers a completion callback");
        } else {
            check(pumpSlow([&]{return finished;}), "initial snapshot reaches a bounded completion");
            check(mode == "normal" ? result.ok : (!result.ok && (mode != "cancel" || result.cancelled)),
                  "initial snapshot accepts normal state and rejects cancelled or changed state");
        }
        check(QFileInfo::exists(root + "/mods/main.jar") == (mode == "normal"), "initial snapshot cancellation/change/destruction never deploys");
        check(QFileInfo(original).size() == 32LL*1024*1024, "initial snapshot preserves the user file");
        if (mode != "normal") check(presetFileRequests == before, "rejected initial snapshot never downloads a mod");
    }
    for (const QString mode : {QString("resume"), QString("changed"), QString("cancel")}) {
        const auto root = scratch.filePath("resume-scan-" + mode);
        QDir().mkpath(root + "/mods");
        QFile bulk(root + "/mods/local-data.bin");
        bool prepared = bulk.open(QIODevice::WriteOnly);
        const QByteArray chunk(1024 * 1024, 'm');
        for (int i = 0; i < 32 && prepared; ++i) prepared = bulk.write(chunk) == chunk.size();
        bulk.close();
        check(prepared, "preset resume scan owns a 32 MiB local file");
        if (!prepared) continue;
        ActivityCenterController activity; activity.tasks()->setHistoryPath(root + "/tasks.json");
        const auto id = activity.begin(Tasks::TaskKind::Install, "resume scan", "test");
        ResourceStore store;
        store.setModrinthApiBaseOverride(QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort()));
        QPointer<Presets::PresetModInstaller> task = new Presets::PresetModInstaller(&store, &store);
        task->setRecovery(&activity, id, {{"kind", "preset-mods"}, {"modTargets", Presets::snapshotModTargets(root)}});
        Presets::ModReference ref; ref.platform = "modrinth"; ref.projectId = "main";
        bool finished = false; Presets::PresetModInstaller::Result result;
        holdPresetDownload = true; const int before = presetFileRequests;
        task->start({ref}, root, "1.20.1", "fabric", {}, [] { return false; }, [&](auto value) { result = value; finished = true; });
        const bool paused = pumpSlow([&] { return presetFileRequests > before; }) && task && task->pauseDownload();
        check(paused, "live preset download pauses before asynchronous target scan");
        holdPresetDownload = false;
        if (!paused) { if (task) task->cancel(); continue; }
        if (mode == "changed") {
            QFile added(root + "/mods/external.json");
            check(added.open(QIODevice::WriteOnly) && added.write("user-file") == 9,
                "external user file appears after preset consent");
            added.close();
        }
        QElapsedTimer submit; submit.start();
        check(task->resumeDownload() && !finished, "preset resume accepts background scanning without deploying synchronously");
        printf("MEASURE preset-resume-submit mode=%s bytes=33554432 elapsed_us=%lld\n", qPrintable(mode), static_cast<long long>(submit.nsecsElapsed() / 1000));
        fflush(stdout);
        check(!task->resumeDownload(), "preset resume rejects duplicate directory scans");
        if (mode == "cancel") task->cancel();
        if (mode == "changed") {
            check(pumpSlow([&] { return activity.tasks()->snapshot(id).detail.contains(QStringLiteral("外部修改")); }) && !finished &&
                !QFileInfo::exists(root + "/mods/main.jar") && QFileInfo::exists(root + "/mods/external.json"),
                "changed directory blocks resume and preserves the external user file");
            if (task) task->cancel();
        } else {
            check(pumpSlow([&] { return finished; }) && (mode == "cancel" ? result.cancelled : result.ok),
                "background preset scan resumes successfully or honours cancellation");
            check(QFileInfo::exists(root + "/mods/main.jar") == (mode == "resume"),
                "cancelled directory scan never deploys a mod");
        }
    }
    for (scenario = 0; scenario < 41; ++scenario) {
        exactQueries = 0;
        hashQueries = 0;
        validHashRequests = true;
        const QString root = scratch.filePath(QString::number(scenario)); QDir().mkpath(root);
        activeRoot = root;
        mutatedInventory = false;
        ResourceStore store;
        store.setModrinthApiBaseOverride(QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort()));
        auto *task = new Presets::PresetModInstaller(&store, &store);
        activeTask = task;
        QList<Presets::ModReference> refs;
        Presets::ModReference main; main.platform = QStringLiteral("modrinth");
        main.projectId = scenario == 1 ? QStringLiteral("missing") : QStringLiteral("main");
        if (scenario == 7 || scenario == 10) main.required = false;
        if (scenario == 9 || scenario == 26) main.gameVersion = QStringLiteral("1.19.4");
        refs.append(main);
        if (scenario == 28) { auto optional = main; optional.projectId = QStringLiteral("optional"); optional.required = false; refs.append(optional); }
        if (scenario == 10) { auto dependency = main; dependency.projectId = QStringLiteral("dep"); dependency.required = true; refs.append(dependency); }
        if (scenario == 2) { auto optional = main; optional.projectId = QStringLiteral("missing"); optional.required = false; refs.append(optional); }
        if (scenario == 4) { QDir().mkpath(root + "/mods"); QFile f(root + "/mods/main.jar"); if (f.open(QIODevice::WriteOnly)) f.write("existing"); }
        if (scenario >= 20 && scenario < 29) {
            QDir().mkpath(root + "/mods");
            const QString name = scenario == 22 ? QStringLiteral("renamed.jar.disabled") : QStringLiteral("renamed.jar");
            QFile existing(root + "/mods/" + name);
            if (existing.open(QIODevice::WriteOnly)) existing.write(payload);
            existing.close();
            const auto identity = [&](const QString &filename) { return QJsonObject{
                {"filename", filename}, {"sha1", QString::fromLatin1(QCryptographicHash::hash(payload, QCryptographicHash::Sha1).toHex())},
                {"project", scenario == 24 ? "modrinth:main" : (scenario == 28 ? "modrinth:optional" : "modrinth:dep")},
                {"versionId", scenario == 24 ? "main-version" : ((scenario == 21 || scenario == 28) ? "dep-old" : "dep-exact")}}; };
            QJsonArray seeded{identity(name)};
            if (scenario == 23) {
                QFile duplicate(root + "/mods/duplicate.jar");
                if (duplicate.open(QIODevice::WriteOnly)) duplicate.write(payload);
                seeded.append(identity(QStringLiteral("duplicate.jar")));
            }
            QFile audit(root + "/wtfml.preset-mod-install.json");
            if (scenario != 27 && audit.open(QIODevice::WriteOnly)) audit.write(QJsonDocument(QJsonObject{
                {"format", "wtfml-preset-mod-result/1"}, {"plannedFiles", seeded}}).toJson());
        }
        if (scenario >= 30) {
            QDir().mkpath(root + "/mods");
            const int count = scenario == 40 ? 101 : (scenario == 39 ? 2 : 1);
            for (int i = 0; i < count; ++i) {
                QFile old(root + QStringLiteral("/mods/untracked-%1.jar").arg(i));
                if (old.open(QIODevice::WriteOnly)) old.write(scenario == 40 ? legacyPayload + QByteArray::number(i) : legacyPayload);
            }
        }
        QEventLoop loop; QTimer deadline; deadline.setSingleShot(true);
        Presets::PresetModInstaller::Result result;
        bool completed = false;
        QObject::connect(&deadline, &QTimer::timeout, &loop, [&] { task->cancel(); }); deadline.start(6000);
        task->start(refs, root, QStringLiteral("1.20.1"), QStringLiteral("fabric"), {},
            [&] { return scenario == 6; }, [&](const auto &value) { result = value; completed = true; loop.quit(); });
        if (scenario == 5) QTimer::singleShot(50, task, [task] { task->cancel(); });
        if (!completed) loop.exec();
        check(completed && result.ok == (scenario == 0 || scenario == 8 || scenario == 11 || scenario == 16 || scenario == 18
                                         || scenario == 20 || scenario == 22 || scenario == 24 || scenario == 30
                                         || (scenario >= 33 && scenario <= 37) || scenario == 40), "preset resolves/downloads or reports an explicit partial/failure result", QString::number(scenario) + ": " + result.lines.join("; "));
        if (scenario >= 30) {
            check(validHashRequests && hashQueries == (scenario == 40 ? 2 : 1),
                  "exact installed hash requests are deduplicated, bounded to 100 and contain only hashes/algorithm");
            if (scenario == 30) check(result.installed == 1 && QFile::exists(root + "/mods/main.jar")
                && !QFile::exists(root + "/mods/dep-exact.jar"),
                "hash lookup recognizes an untracked renamed exact dependency without downloading a duplicate");
            if (scenario == 31 || scenario == 32 || scenario == 38 || scenario == 39)
                check(!QFile::exists(root + "/mods/main.jar") && !QFile::exists(root + "/mods/dep-exact.jar"),
                      "old/incompatible/duplicate installed identity or cancellation blocks new writes");
            if (scenario == 38) check(result.cancelled, "hash lookup cancellation is explicit");
            if ((scenario >= 33 && scenario <= 37) || scenario == 40) {
                bool unknownReported = false;
                for (const auto &line : result.lines) if (line.contains(QStringLiteral("身份尚未确认"))) unknownReported = true;
                check(unknownReported && QFile::exists(root + "/mods/untracked-0.jar"),
                      "unmatched/throttled/malformed/extra/mismatched hash response stays unknown and preserves old files");
            }
        }
        if (scenario >= 11 && scenario < 20) {
            check(exactQueries == (scenario == 18 ? 2 : 1), "version-only dependency lookup is bounded and deduplicated");
            if (scenario == 11 || scenario == 16 || scenario == 18) {
                check(QFile::exists(root + "/mods/main.jar") && QFile::exists(root + "/mods/dep-exact.jar")
                          && !QFile::exists(root + "/mods/dep.jar"),
                      "version-only dependency installs its exact release, never a guessed latest release");
                if (scenario == 18) check(QFile::exists(root + "/mods/leaf-exact.jar"), "version-only transitive dependency resolves recursively");
            } else {
                check(!QFile::exists(root + "/mods/main.jar") && !QFile::exists(root + "/mods/dep-exact.jar"),
                      "failed/malformed/mismatched/incompatible/cancelled identity lookup writes no mods");
                check(!result.lines.isEmpty(), "identity lookup failure has an explicit report");
                if (scenario == 17) check(result.cancelled, "identity lookup cancellation remains explicit");
            }
        }
        if (scenario == 20) check(result.installed == 1 && QFile::exists(root + "/mods/main.jar")
            && !QFile::exists(root + "/mods/dep-exact.jar"), "renamed installed exact dependency is satisfied without a duplicate JAR");
        if (scenario == 21 || scenario == 23) check(!QFile::exists(root + "/mods/main.jar") && !QFile::exists(root + "/mods/dep-exact.jar"),
            "different installed release or duplicate project blocks the install without replacing anything");
        if (scenario == 22) check(QFile::exists(root + "/mods/renamed.jar.disabled") && QFile::exists(root + "/mods/dep-exact.jar"),
            "disabled dependency is preserved but does not satisfy an enabled dependency");
        if (scenario == 24) check(result.installed == 1 && !QFile::exists(root + "/mods/main.jar")
            && QFile::exists(root + "/mods/dep-exact.jar"), "installed parent is kept while its missing dependency is repaired");
        if (scenario == 25) check(mutatedInventory && !QFile::exists(root + "/mods/main.jar"),
            "inventory mutation during downloads aborts before writing new mods");
        if (scenario == 27) check(!result.ok && !QFile::exists(root + "/mods/main.jar")
            && !QFile::exists(root + "/mods/dep-exact.jar"),
            "a partial hash match is reconsidered when another project shares the bytes; ambiguity blocks duplicates");
        if (scenario == 28) check(result.optionalFailures > 0 && QFile::exists(root + "/mods/main.jar")
            && QFile::exists(root + "/mods/dep-exact.jar"),
            "unknown installed optional release is reported without blocking required mods");
        if (scenario == 29) check(mutatedInventory && !QDir(root).exists(),
            "externally removed empty instance is not recreated by the commit phase");
        if (scenario == 0) check(result.installedFiles.contains(QStringLiteral("modrinth:main")),
            "success exposes which project produced which installed file");
        if (scenario == 20) check(result.installedFiles.contains(QStringLiteral("modrinth:main")) &&
            result.alreadyInstalledKeys.contains(QStringLiteral("modrinth:dep")),
            "already-installed dependencies are reported separately from downloaded files");
        if (scenario == 0 || scenario == 2)
            check(QFile::exists(root + "/mods/main.jar") && QFile::exists(root + "/mods/dep.jar"), "main mod and required dependency reach the instance");
        if (scenario == 1 || scenario == 3 || scenario == 5 || scenario == 6)
            check(!QFile::exists(root + "/mods/main.jar"), "missing/checksum/cancel/running guard never writes a main mod");
        if (scenario == 4) { QFile f(root + "/mods/main.jar"); check(f.open(QIODevice::ReadOnly) && f.readAll() == "existing", "existing conflicting jar is preserved"); }
        if (scenario == 2) check(result.optionalFailures > 0, "optional missing is reported independently from installed required mods");
        if (scenario == 5) check(result.cancelled, "cancellation is explicit");
        if (scenario == 7) check(!QFile::exists(root + "/mods/main.jar") && result.optionalFailures > 0,
                                 "optional parent is not installed when its required dependency download fails");
        if (scenario == 8) check(QFile::exists(root + "/mods/dep-old.jar") && !QFile::exists(root + "/mods/dep.jar"),
                                 "exact dependency version is selected rather than the newest incompatible release");
        if (scenario == 9) check(!QFile::exists(root + "/mods/main.jar"), "preset version restriction never installs into the wrong game version");
        if (scenario == 10) check(!QFile::exists(root + "/mods/main.jar") && !QFile::exists(root + "/mods/dep.jar"),
                                  "dependency encountered through optional parent stays required for an explicit required root");
        QFile audit(root + "/wtfml.preset-mod-install.json");
        const bool audited = audit.open(QIODevice::ReadOnly);
        const auto record = audited ? QJsonDocument::fromJson(audit.readAll()).object() : QJsonObject();
        if (scenario >= 30) {
            bool tracked = false;
            for (const auto &entry : record.value("plannedFiles").toArray())
                if (entry.toObject().value("filename").toString() == QStringLiteral("untracked-0.jar")) tracked = true;
            check(tracked == (scenario == 30 || scenario == 31 || scenario == 32 || scenario == 39),
                  "only verified hash identity is recorded for preexisting untracked files");
        }
        if (scenario != 29) check(audited && record.value("gameVersion").toString() == QStringLiteral("1.20.1") &&
              record.value("success").toBool() == result.ok, "preset operation records context and truthful result");
        if (scenario >= 20 && scenario != 27 && scenario < 29) {
            bool retained = false;
            for (const auto &entry : record.value("plannedFiles").toArray())
                if (entry.toObject().value("filename").toString().startsWith(QStringLiteral("renamed.jar"))) retained = true;
            check(retained, "success or failure preserves previously recorded installed identities");
        }
    }
    {
        // #470：前置只有项目号时问名字；失败项结构化（哪个模组、哪一版、缺哪个前置、
        // 这个前置支持哪些加载器），总括句只留在 `problem` 里、不占失败项那几格。
        QTcpServer titleServer;
        check(titleServer.listen(QHostAddress::LocalHost, 0), "structured failure fixture listens");
        if (titleServer.isListening()) {
            int projectQueries = 0;
            const auto release = [](const QString &id, const QString &project, const QString &number,
                                    const QStringList &games, const QStringList &loaders,
                                    const QJsonArray &dependencies, const QString &filename) {
                return QJsonObject{{"id", id}, {"project_id", project}, {"version_number", number},
                    {"game_versions", QJsonArray::fromStringList(games)},
                    {"loaders", QJsonArray::fromStringList(loaders)}, {"dependencies", dependencies},
                    {"files", QJsonArray{QJsonObject{{"url", "http://127.0.0.1:1/" + filename},
                        {"filename", filename}, {"size", 1}, {"primary", true},
                        {"hashes", QJsonObject{{"sha1", QString(40, QLatin1Char('a'))}}}}}}};
            };
            QObject::connect(&titleServer, &QTcpServer::newConnection, &titleServer, [&] {
                while (auto *socket = titleServer.nextPendingConnection()) {
                    QObject::connect(socket, &QTcpSocket::readyRead, socket, [&, socket] {
                        const QByteArray request = socket->property("request").toByteArray() + socket->readAll();
                        socket->setProperty("request", request);
                        if (!request.contains("\r\n\r\n") || socket->property("served").toBool()) return;
                        socket->setProperty("served", true);
                        const QByteArray line = request.left(request.indexOf("\r\n"));
                        QByteArray body = "[]";
                        if (line.startsWith("GET /projects?")) {
                            ++projectQueries;
                            body = R"([{"id":"main","title":"主模组"},{"id":"dep","title":"前置乙"}])";
                        } else if (line.contains("/project/main/version")) {
                            body = QJsonDocument(QJsonArray{release(
                                QStringLiteral("main-version"), QStringLiteral("main"), QStringLiteral("2.0"),
                                {QStringLiteral("1.20.1")}, {QStringLiteral("fabric")},
                                QJsonArray{QJsonObject{{"project_id", "dep"},
                                                       {"dependency_type", "required"}}},
                                QStringLiteral("main.jar"))}).toJson(QJsonDocument::Compact);
                        } else if (line.contains("/project/dep/version")) {
                            body = QJsonDocument(QJsonArray{release(
                                QStringLiteral("dep-version"), QStringLiteral("dep"), QStringLiteral("1.0"),
                                {QStringLiteral("1.19.4")}, {QStringLiteral("forge"), QStringLiteral("neoforge")},
                                QJsonArray{}, QStringLiteral("dep.jar"))}).toJson(QJsonDocument::Compact);
                        }
                        socket->write("HTTP/1.1 200 Fixture\r\nContent-Length: " + QByteArray::number(body.size())
                                      + "\r\nContent-Type: application/json\r\nConnection: close\r\n\r\n" + body);
                        socket->disconnectFromHost();
                    });
                    QObject::connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
                }
            });
            const QString root = scratch.filePath(QStringLiteral("structured-failure"));
            QDir().mkpath(root);
            ResourceStore store;
            store.setModrinthApiBaseOverride(QStringLiteral("http://127.0.0.1:%1").arg(titleServer.serverPort()));
            auto *task = new Presets::PresetModInstaller(&store, &store);
            Presets::ModReference main;
            main.platform = QStringLiteral("modrinth");
            main.projectId = QStringLiteral("main");
            Presets::PresetModInstaller::Result result;
            bool completed = false;
            QEventLoop loop;
            QTimer deadline;
            deadline.setSingleShot(true);
            QPointer<Presets::PresetModInstaller> guard(task);
            QObject::connect(&deadline, &QTimer::timeout, &loop, [guard] { if (guard) guard->cancel(); });
            deadline.start(8000);
            task->start({main}, root, QStringLiteral("1.20.1"), QStringLiteral("fabric"), {},
                        [] { return false; },
                        [&](const Presets::PresetModInstaller::Result &value) {
                            result = value; completed = true; loop.quit();
                        });
            if (!completed) loop.exec();
            deadline.stop();
            check(completed && !result.ok, "structured failure fixture reports an explicit failure",
                  result.problem);
            check(projectQueries == 1, "root and dependency titles are asked in one batched request",
                  QString::number(projectQueries));
            const auto summaryInEntries = std::any_of(
                result.failures.cbegin(), result.failures.cend(),
                [&](const Presets::PresetModInstaller::FailureItem &item) {
                    return !result.problem.isEmpty() && item.problem == result.problem;
                });
            check(!result.problem.isEmpty() && !summaryInEntries,
                  "the summary sentence stays out of the failure entries");
            const auto find = [&](const QString &key) {
                for (const auto &item : result.failures)
                    if (item.projectKey == key) return item;
                return Presets::PresetModInstaller::FailureItem{};
            };
            const auto dependency = find(QStringLiteral("modrinth:dep"));
            check(dependency.title == QStringLiteral("前置乙")
                      && dependency.loaders.contains(QStringLiteral("forge"))
                      && dependency.loaders.contains(QStringLiteral("neoforge"))
                      && dependency.problem.contains(QStringLiteral("1.19.4")),
                  "★ failed dependency names the mod and lists the loaders it supports",
                  dependency.title + QStringLiteral(" / ") + dependency.problem);
            const auto parent = find(QStringLiteral("modrinth:main"));
            check(parent.versionId == QStringLiteral("main-version")
                      && parent.versionNumber == QStringLiteral("2.0")
                      && parent.dependencies.size() == 1
                      && parent.dependencies.first().title == QStringLiteral("前置乙")
                      && !parent.dependencies.first().resolved,
                  "★★ parent entry carries the chosen release and its unresolved dependency",
                  parent.versionId + QStringLiteral(" / ") + QString::number(parent.dependencies.size()));
        }
    }
    {
        QImage image(16, 16, QImage::Format_RGB32);
        image.fill(Qt::green);
        QByteArray png;
        QBuffer buffer(&png);
        buffer.open(QIODevice::WriteOnly);
        bool iconReady = image.save(&buffer, "PNG");
        for (const auto &id : {QStringLiteral("mod-a"), QStringLiteral("mod-b"), QStringLiteral("mod-c")}) {
            const auto cacheId = QStringLiteral("modrinth-") + id;
            iconReady = iconReady && ResourceStore::saveIconToCache(cacheId, png) &&
                ResourceStore::saveIconValidators(cacheId, {}, ResourceCatalog::iconUrlForProject(id));
        }
        check(iconReady, "preset editor fixture seeds isolated icons for the project responses");
        auto manifest = Presets::create(PresetController::presetsRoot(), QStringLiteral("Project metadata"), {},
                                        Presets::PresetCategory::Mods);
        Presets::ModReference sodium, apple, custom;
        sodium.platform = apple.platform = custom.platform = QStringLiteral("modrinth");
        sodium.projectId = QStringLiteral("sodium-fixture");
        sodium.name = QStringLiteral("renamed-sodium.jar");
        apple.projectId = QStringLiteral("mod-b");
        apple.name = QStringLiteral("[Apple] appleskin.jar");
        custom.projectId = QStringLiteral("mod-c");
        custom.name = QStringLiteral("Custom label");
        manifest.modReferences = {sodium, apple, custom};
        check(Presets::saveManifest(PresetController::presetsRoot(), manifest), "project metadata preset is saved");
        QWidget host;
        host.resize(760, 620);
        host.setStyleSheet(Theme::widgetStyleSheet());
        host.show();
        VersionManager versions;
        versions.setModrinthApiBaseOverride(QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort()));
        versions.setCurseForgeApiBaseOverride(QStringLiteral("http://127.0.0.1:%1/v1").arg(server.serverPort()));
        const auto write = [](const QString &path, const QByteArray &bytes) {
            QFile file(path);
            return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
        };
        const auto addInstance = [&](const QString &id, const QString &game, const QString &loader) {
            const QDir dir(AppPaths::versionDir(id));
            return QDir().mkpath(dir.path()) && write(dir.filePath(id + ".jar"), "fixture") &&
                write(dir.filePath(id + ".json"), QJsonDocument(QJsonObject{{"id", id}, {"clientVersion", game}}).toJson()) &&
                versions.updateVersionMeta(id, {{"realVersion", game}, {"loaderName", loader}, {"loaderVersion", "1"}});
        };
        check(addInstance("a-recent-fabric", "1.20.1", "Fabric") &&
              addInstance("b-favorite-forge", "1.12.2", "Forge") &&
              addInstance("c-favorite-fabric", "1.20.1", "Fabric") &&
              addInstance("d-recent-vanilla", "1.20.1", {}) &&
              addInstance("e-optifine", "1.20.1", "OptiFine"),
              "preset instance picker fixtures are installed with isolated version metadata");
        {
            const auto vanilla = QStringLiteral("d-recent-vanilla");
            const QDir vanillaRoot(AppPaths::versionDir(vanilla));
            check(write(vanillaRoot.filePath(QStringLiteral("options.txt")),
                        "fov:0.5\nkey_key.jump:key.keyboard.z\n"),
                  "new preset extraction fixture has a game setting");
            const auto localPack = QStringLiteral("saves/world/datapacks/test-pack");
            check(vanillaRoot.mkpath(localPack) &&
                      write(vanillaRoot.filePath(localPack + QStringLiteral("/pack.mcmeta")), "fixture"),
                  "current preset extraction fixture has a directory data pack");
            QImage resourceIcon(16, 16, QImage::Format_ARGB32);
            resourceIcon.fill(Qt::cyan);
            const auto resourceIconPath = scratch.filePath(QStringLiteral("capture-pack-icon.png"));
            const auto resourcePack = QStringLiteral("resourcepacks/§aClear Pack.zip");
            check(resourceIcon.save(resourceIconPath) && vanillaRoot.mkpath(QStringLiteral("resourcepacks")) &&
                      ZipUtil::createZip(vanillaRoot.filePath(resourcePack),
                                         {{QStringLiteral("pack.png"), resourceIconPath}}),
                  "capture fixture has a resource pack with formatting and an embedded icon");
            const auto presetRoot = PresetController::presetsRoot();
            const auto id = Presets::newPresetId();
            QJsonArray initialSections;
            for (const auto &section : Presets::sectionsFromOptions(
                     Presets::parseOptions("fov:0.25\nkey_key.jump:key.keyboard.a\n"
                                           "key_key.fixture.openMenu:key.keyboard.g:SHIFT\n"
                                           "key_key.fixture.map:key.keyboard.m\n"),
                     {QStringLiteral("fov"), QStringLiteral("key_key.jump"),
                      QStringLiteral("key_key.fixture.openMenu"), QStringLiteral("key_key.fixture.map")})) {
                initialSections.append(Presets::sectionToJson(section));
            }
            const auto original = Presets::saveEditorDocument(presetRoot, QJsonObject{
                {"id", id}, {"name", QStringLiteral("Capture into this preset")},
                {"modReferences", QJsonArray{Presets::modReferenceToJson(apple)}},
                {"sections", initialSections}}, false);
            const bool originalReady = original.ok &&
                !original.manifest.editorState.value("components").toObject().isEmpty();
            check(originalReady, "current-preset extraction starts with a published composite");
            QWidget captureSurface;
            captureSurface.resize(760, 620);
            captureSurface.show();
            QPointer<QDialog> shown;
            PresetController::Host captureHost;
            bool sourceRunning = false;
            captureHost.isRunning = [&](const QString &instanceId) { return sourceRunning && instanceId == vanilla; };
            captureHost.showPage = [&](QDialog *page, const QString &, int, std::function<void(int)> onClosed) {
                page->setParent(&captureSurface, Qt::Widget);
                shown = page;
                QObject::connect(page, &QDialog::finished, &captureSurface, std::move(onClosed));
                page->show();
                return true;
            };
            PresetController captureController(&versions, &captureSurface, captureHost);
            captureController.open();
            auto *manage = captureSurface.findChild<PresetManagePage *>();
            if (!manage) return 1;
            check(pump([&] { return !captureController.catalogLoading(); }), "new preset catalog is ready");
            check(!manage->findChild<QPushButton *>(QStringLiteral("presetCaptureAsNewButton")) &&
                      !manage->findChild<QLineEdit *>(QStringLiteral("presetNewNameEdit")),
                  "extract as new and its name input are absent from preset details");
            if (originalReady) {
                auto *catalog = manage->findChild<QTreeWidget *>(PresetManagePage::presetListName());
                const auto rows = catalog->findItems(original.manifest.name, Qt::MatchExactly | Qt::MatchRecursive);
                if (!rows.isEmpty()) {
                    catalog->setCurrentItem(rows.first());
                    catalog->itemClicked(rows.first(), 0);
                }
                auto *nav = manage->findChild<QTreeWidget *>(QStringLiteral("presetDetailNav"));
                auto *transfer = nav ? nav->topLevelItem(2) : nullptr;
                auto *update = manage->findChild<QPushButton *>(PresetManagePage::captureButtonName());
                auto *source = manage->findChild<QComboBox *>(PresetManagePage::captureInstanceComboName());
                check(transfer && update && source && pump([&] {
                    return manage->currentPresetId() == id && !captureController.detailsLoading();
                }), "capture test opens the published preset details");
                if (transfer && update && source) {
                    nav->setCurrentItem(transfer->child(0));
                    check(pump([&] {
                        return update->isVisible() && !captureController.catalogLoading() &&
                               !captureController.detailsLoading();
                    }), "capture options are ready after leaving the overview");
                    const auto *panel = manage->findChild<PresetCapturePanel *>();
                    const auto captureOptions = panel->findChildren<QCheckBox *>();
                    for (auto *box : captureOptions)
                        box->setChecked(box->text() == QStringLiteral("基础设置") ||
                                        box->text() == QStringLiteral("存档数据包") ||
                                        box->text() == QStringLiteral("资源包"));
                    check(std::any_of(captureOptions.cbegin(), captureOptions.cend(), [](const auto *box) {
                                          return box->text() == QStringLiteral("模组");
                                      }), "existing preset extraction offers the mod option");
                    source->setCurrentIndex(source->findData(vanilla));
                    const auto drafts = presetRoot + QStringLiteral("/drafts");
                    const auto draftsBefore = QDir(drafts).entryList(QDir::Dirs | QDir::NoDotAndDotDot);
                    check(update->isVisible() && update->isEnabled(), "current preset can update checked game settings",
                          QStringLiteral("visible=%1 source=%2 selection=%3")
                              .arg(update->isVisible()).arg(source->currentData().toString())
                              .arg(!manage->captureChoice().isEmpty()));
                    update->click();
                    check(pump([&] { return update->isEnabled() && !captureController.catalogLoading() &&
                                            !captureController.detailsLoading(); }),
                          "updated preset finishes refreshing before checking its contents");
                    const auto updated = Presets::loadManifest(presetRoot, id);
                    const auto *status = manage->findChild<QLabel *>(PresetManagePage::statusLabelName());
                    check(updated.sourceInstanceId == vanilla, "extracting from detail updates the same published preset",
                          status ? status->text() : QString());
                    const auto optionId = Presets::sectionIdFor(Presets::SectionKind::VanillaOptions);
                    const auto keyId = Presets::sectionIdFor(Presets::SectionKind::VanillaKeys);
                    const auto sectionValue = [&](const QString &sectionId) {
                        for (const auto &section : updated.sections)
                            if (section.id == sectionId && !section.items.isEmpty())
                                return section.items.first().toObject().value("value").toString();
                        return QString();
                    };
                    const auto components = updated.editorState.value("components").toObject();
                    const auto child = Presets::loadManifest(presetRoot, components.value("gameSettings").toString());
                    const auto packId = components.value("dataPacks").toString();
                    const auto packs = Presets::loadManifest(presetRoot, packId);
                    const auto packPath = packs.sections.isEmpty() || packs.sections.first().items.isEmpty()
                        ? QString() : packs.sections.first().items.first().toObject().value("path").toString();
                    QFile packaged(QDir(Presets::filesDir(presetRoot, packId)).filePath(
                        packPath + QStringLiteral("/pack.mcmeta")));
                    check(updated.id == id && updated.name == original.manifest.name &&
                              updated.modReferences.size() == 1 && updated.modReferences.first().key() == apple.key() &&
                              sectionValue(optionId) == QStringLiteral("0.5") &&
                              sectionValue(keyId) == QStringLiteral("key.keyboard.a") &&
                              child.sections.size() == 2 && child.sections.first().items.first().toObject().value("value") ==
                                  QStringLiteral("0.5") &&
                              QDir(drafts).entryList(QDir::Dirs | QDir::NoDotAndDotDot) == draftsBefore,
                          "update replaces the selected section in the editor and published component without a new draft");
                    check(!packPath.isEmpty() && packaged.open(QIODevice::ReadOnly) && packaged.readAll() == "fixture",
                          "current-preset capture publishes a directory data pack in its component");
                    auto *content = nav->topLevelItem(1);
                    nav->setCurrentItem(content->child(1));
                    auto *packTable = manage->findChild<QTableWidget *>(QStringLiteral("presetEditorFiles_resourcePacks"));
                    check(packTable && packTable->rowCount() == 1 && pump([&] {
                        const auto item = packTable->item(0, 0);
                        const auto pixmap = item->icon().pixmap(24, 24).toImage();
                        return item->text() == QStringLiteral("Clear Pack.zip") &&
                               !pixmap.isNull() && pixmap.pixelColor(12, 12) == QColor(Qt::cyan);
                    }), "captured resource pack shows its clean name and saved icon");
                    nav->setCurrentItem(transfer->child(1));
                    auto *resume = manage->findChild<QPushButton *>(QStringLiteral("presetResumeButton"));
                    auto *apply = manage->findChild<QPushButton *>(PresetManagePage::applyButtonName());
                    auto *target = manage->findChild<QComboBox *>(PresetManagePage::applyInstanceComboName());
                    check(pump([&] { return !manage->isBusy() && !captureController.detailsLoading(); }),
                          "apply section is ready after leaving the resource-pack editor");
                    if (target) target->setCurrentIndex(target->findData(vanilla));
                    check(resume && apply && !resume->isEnabled() && !apply->isEnabled(),
                          "resume and apply both wait for a preview");
                    if (resume && apply) {
                        PresetManagePage::PlanView preview;
                        preview.ok = preview.canApply = true;
                        preview.rows.append({QStringLiteral("fixture preview"), false});
                        manage->showPlan(preview);
                        check(resume->isEnabled() && apply->isEnabled(), "preview enables both operations");
                        auto *results = manage->findChild<QListWidget *>(PresetManagePage::planListName());
                        auto *report = manage->findChild<QPushButton *>(QStringLiteral("presetExecutionReportButton"));
                        auto *reportStatus = manage->findChild<QLabel *>(QStringLiteral("presetApplyStatus"));
                        auto *footer = manage->findChild<QLabel *>(PresetManagePage::statusLabelName());
                        const QString footerBefore = footer ? footer->text() : QString();
                        if (report) report->click();
                        QApplication::processEvents();
                        check(report && reportStatus && reportStatus->isVisible() &&
                                  reportStatus->parentWidget() == report->parentWidget() &&
                                  reportStatus->geometry().top() > report->geometry().bottom() &&
                                  reportStatus->text().contains(QStringLiteral("无可读取的执行报告")) &&
                                  footer && footer->text() == footerBefore && results && results->count() == 1 &&
                                  apply->isEnabled(),
                              "missing execution report appears under its controls and preserves the preview");
                        nav->setCurrentItem(transfer->child(0));
                        nav->setCurrentItem(transfer->child(1));
                        check(reportStatus && reportStatus->isHidden() && reportStatus->text().isEmpty(),
                              "leaving the apply section clears its report message");
                        preview.rows.clear();
                        manage->showPlan(preview);
                        resume->click();
                        check(results && results->count() == 0 && resume->isEnabled(),
                              "resume confirmation keeps the current preview");
                        resume->click();
                        check(results && results->count() > 0 &&
                                  results->item(0)->text().contains(QStringLiteral("报告")) &&
                                  !vanillaRoot.exists(QStringLiteral("mods")) &&
                                  !vanillaRoot.exists(QStringLiteral("wtfml.preset-apply.json")),
                              "composite resume without a report stops before the mod stage");
                        auto *scope = manage->findChild<QWidget *>(QStringLiteral("presetApplySections"));
                        auto *previewButton = manage->findChild<QPushButton *>(PresetManagePage::previewButtonName());
                        if (scope && previewButton) {
                            for (auto *box : scope->findChildren<QCheckBox *>())
                                box->setChecked(box->property("sectionId").toString() == optionId);
                            check(!apply->isEnabled() && manage->selectedApplySections() == QStringList{optionId},
                                  "changing apply scope invalidates an earlier plan");
                            const auto optionsFile = vanillaRoot.filePath(QStringLiteral("options.txt"));
                            check(write(optionsFile, "fov:0.1\nkey_key.jump:key.keyboard.z\n"
                                                     "key_key.fixture.openMenu:key.keyboard.z\n"),
                                  "partial application starts with different game settings and key bindings");
                            previewButton->click();
                            check(pump([&] { return apply->isEnabled(); }) && results && results->count() == 1,
                                  "partial preview includes only the selected options section");
                            apply->click();
                            QFile options(optionsFile);
                            const auto bytes = options.open(QIODevice::ReadOnly) ? options.readAll() : QByteArray();
                            const bool appliedPartial = bytes.contains("fov:0.5") && bytes.contains("key_key.jump:key.keyboard.z") &&
                                !vanillaRoot.exists(QStringLiteral("mods"));
                            check(appliedPartial, "partial application updates settings without writing keys or mods");
                            options.close();
                            auto *modKeys = scope->findChild<QCheckBox *>(QStringLiteral("presetApplyModKeys"));
                            check(modKeys && modKeys->isVisible() && !modKeys->isChecked() && !modKeys->isEnabled(),
                                  "mod key application defaults to off and requires a key bindings section");
                            for (auto *box : scope->findChildren<QCheckBox *>())
                                if (box != modKeys) box->setChecked(box->property("sectionId").toString() == keyId);
                            if (modKeys) {
                                const auto binding = [&options](const QString &key) {
                                    if (!options.open(QIODevice::ReadOnly)) return QString();
                                    const auto contents = options.readAll();
                                    options.close();
                                    return Presets::parseOptions(contents).value(key);
                                };
                                check(modKeys->isEnabled(), "selecting the key section enables its mod-key choice");
                                previewButton->click();
                                check(pump([&] { return apply->isEnabled(); }), "mixed key bindings can be previewed");
                                apply->click();
                                check(binding("key_key.jump") == QStringLiteral("key.keyboard.a") &&
                                          binding("key_key.fixture.openMenu") == QStringLiteral("key.keyboard.z") &&
                                          binding("key_key.fixture.map").isEmpty(),
                                      "default application changes vanilla keys and keeps existing mod keys");
                                modKeys->click();
                                check(!apply->isEnabled(), "changing the mod-key choice invalidates the preview");
                                previewButton->click();
                                check(pump([&] { return apply->isEnabled(); }), "mod-key opt-in produces an applicable preview");
                                apply->click();
                                check(binding("key_key.fixture.openMenu") == QStringLiteral("key.keyboard.g:SHIFT") &&
                                          binding("key_key.fixture.map") == QStringLiteral("key.keyboard.m"),
                                      "opting in writes original mod binding values, including new bindings");
                            }
                        } else {
                            check(false, "partial apply options are visible");
                        }
                    }
                    if (auto *report = manage->findChild<QPushButton *>(QStringLiteral("presetExecutionReportButton")))
                        report->click();
                    if (auto *back = manage->findChild<QPushButton *>(PresetManagePage::backButtonName())) back->click();
                    const auto *reportStatus = manage->findChild<QLabel *>(QStringLiteral("presetApplyStatus"));
                    check(reportStatus && reportStatus->text().isEmpty(),
                          "returning to the preset list clears the apply message");
                }
            }
            auto *create = manage->findChild<QPushButton *>(PresetManagePage::newButtonName());
            check(create && pump([&] { return create->isVisible() && create->isEnabled(); }),
                  "new action is ready after the previous capture refreshes the catalog");
            if (create) create->click();
            auto *nav = shown ? shown->findChild<QListWidget *>(QStringLiteral("presetEditorNavigation")) : nullptr;
            auto *panel = shown ? shown->findChild<PresetCapturePanel *>() : nullptr;
            auto *capture = panel ? panel->findChild<QPushButton *>(PresetManagePage::captureButtonName()) : nullptr;
            check(nav && capture && !capture->isVisible() &&
                      nav->findItems(QStringLiteral("实例操作"), Qt::MatchExactly).isEmpty() &&
                      nav->item(nav->count() - 1)->text() == QStringLiteral("从实例提取"),
                  "new preset extraction is a direct sidebar item");
            if (capture) {
                const auto originalEditor = shown;
                const auto requestedName = QStringLiteral("Custom captured preset");
                if (auto *name = shown->findChild<QLineEdit *>(QStringLiteral("presetEditorName")))
                    name->setText(requestedName);
                const auto iconPath = scratch.filePath(QStringLiteral("capture-cover.png"));
                QImage cover(16, 16, QImage::Format_ARGB32);
                cover.fill(Qt::magenta);
                check(cover.save(iconPath), "new preset capture has a custom icon fixture");
                if (auto *icon = shown->findChild<QLineEdit *>(QStringLiteral("presetEditorIcon")))
                    icon->setText(iconPath);
                if (nav) nav->setCurrentRow(nav->count() - 1);
                auto *source = panel->findChild<QComboBox *>(PresetManagePage::captureInstanceComboName());
                if (source) source->setCurrentIndex(source->findData(vanilla));
                for (auto *box : panel->findChildren<QCheckBox *>())
                    box->setChecked(box->text() == QStringLiteral("基础设置"));
                const auto choice = panel->choice();
                check(capture->isVisible() && capture->isEnabled() && choice.vanillaOptions && !choice.vanillaKeys &&
                          !choice.servers && !choice.mods && !choice.dataPacks,
                      "sidebar shows the shared extraction options");
                const auto before = static_cast<PresetEditorPage *>(shown.data())->document();
                const auto *blocked = shown->findChild<QLabel *>(QStringLiteral("presetEditorProblem"));
                sourceRunning = true;
                capture->click();
                check(blocked && blocked->text().contains(QStringLiteral("请先停止实例")) &&
                          static_cast<PresetEditorPage *>(shown.data())->document() == before,
                      "extracting from a running instance preserves the open preset");
                sourceRunning = false;
                capture->click();
                const bool captured = pump([&] {
                    if (!shown || shown != originalEditor) return false;
                    const auto state = static_cast<PresetEditorPage *>(shown.data())->document();
                    const auto sections = state.value("sections").toArray();
                    return state.value("name").toString() == requestedName && capture->isVisible() &&
                           capture->isEnabled() && sections.size() == 1 &&
                           sections.first().toObject().value("kind").toString() == QStringLiteral("vanillaOptions");
                });
                const auto state = shown ? static_cast<PresetEditorPage *>(shown.data())->document() : QJsonObject{};
                const auto *problem = shown ? shown->findChild<QLabel *>(QStringLiteral("presetEditorProblem")) : nullptr;
                QStringList kinds;
                const auto sections = state.value("sections").toArray();
                for (const auto &section : sections) kinds.append(section.toObject().value("kind").toString());
                const QImage savedCover(state.value("icon").toString());
                check(captured && !savedCover.isNull() && savedCover.pixelColor(0, 0) == QColor(Qt::magenta),
                      "sidebar extraction preserves the name and icon and captures only the checked content",
                      QStringLiteral("name=%1 sections=%2 visible=%3 enabled=%4 status=%5")
                          .arg(state.value("name").toString(), kinds.join(QLatin1Char(',')))
                          .arg(capture->isVisible()).arg(capture->isEnabled()).arg(problem ? problem->text() : QString()));
                auto *editorPage = static_cast<PresetEditorPage *>(shown.data());
                if (editorPage && nav) {
                    editorPage->removeCapturePage();
                    check(nav->count() == PresetEditorPage::sectionTitles().size() &&
                              nav->item(nav->count() - 1)->text() == PresetEditorPage::sectionTitles().last(),
                          "removing extraction preserves all standard sidebar items");
                }
            }
            if (shown) shown->accept();
        }
        const QDir sourceInstance(AppPaths::versionDir(QStringLiteral("c-favorite-fabric")));
        check(QDir().mkpath(sourceInstance.filePath("mods")), "picker fixture creates a mods directory");
        const QByteArray curseForgeJar("curseforge-only-fixture");
        const QByteArray unmatchedJar("unmatched-mod-fixture");
        check(write(sourceInstance.filePath("mods/curseforge.jar"), curseForgeJar) &&
                  write(sourceInstance.filePath("mods/unmatched.jar"), unmatchedJar),
              "picker fixture writes CurseForge and unmatched mods without install records");
        image.fill(Qt::red);
        const QString embeddedIcon = scratch.filePath("picker-icon.png");
        const QString modMetadata = scratch.filePath("picker-fabric.json");
        const QString modLanguage = scratch.filePath("picker-language.json");
        const QString jar = sourceInstance.filePath("mods/picker.jar");
        check(image.save(embeddedIcon) && write(modMetadata, R"({"id":"picker","icon":"assets/picker.png"})") &&
            write(modLanguage, R"({"key.picker.menu":"Open Picker Menu"})") &&
            ZipUtil::createZip(jar, {{QStringLiteral("fabric.mod.json"), modMetadata},
                                    {QStringLiteral("assets/picker/lang/en_us.json"), modLanguage},
                                    {QStringLiteral("assets/picker.png"), embeddedIcon}}),
            "picker mod JAR embeds a red Fabric icon");
        const auto languageFiles = ZipUtil::readMetadataBatch({jar}, {QStringLiteral("@wtfml-lang")})
                                       .value(jar).entries.value(QStringLiteral("@wtfml-lang"));
        check(QJsonDocument::fromJson(languageFiles).object().value("assets/picker/lang/en_us.json")
                  .toString().contains(QStringLiteral("Open Picker Menu")),
              "preset localization reads a mod language file from its JAR");
        QFile mod(jar);
        check(mod.open(QIODevice::ReadOnly), "picker fixture reads JAR identity");
        const QString sha1 = QString::fromLatin1(QCryptographicHash::hash(mod.readAll(), QCryptographicHash::Sha1).toHex());
        mod.close();
        check(write(sourceInstance.filePath("wtfml.preset-mod-install.json"),
            QJsonDocument(QJsonObject{{"format", "wtfml-preset-mod-result/1"},
                {"plannedFiles", QJsonArray{QJsonObject{{"filename", "picker.jar"}, {"project", "modrinth:mod-a"},
                                                     {"sha1", sha1}}}}}).toJson()),
            "picker fixture records a project with a conflicting green cached icon");

        PresetController::Host callbacks;
        callbacks.pickerPriorities = [] {
            return QHash<QString, QPair<bool, int>>{
                {"a-recent-fabric", {false, 0}}, {"b-favorite-forge", {true, -1}},
                {"c-favorite-fabric", {true, 2}}, {"d-recent-vanilla", {false, 1}}};
        };
        PresetController controller(&versions, &host, callbacks);
        controller.open();
        check(pump([&] { return !controller.catalogLoading() && !controller.detailsLoading(); }),
              "preset catalog is ready for the metadata fixture");
        for (const auto &comboName : {PresetManagePage::captureInstanceComboName(),
                                      PresetManagePage::applyInstanceComboName()}) {
            auto *combo = host.findChild<QComboBox *>(comboName);
            check(combo && combo->count() >= 4 &&
                      combo->itemData(0).toString() == QStringLiteral("c-favorite-fabric") &&
                      combo->itemData(1).toString() == QStringLiteral("b-favorite-forge") &&
                      combo->itemData(2).toString() == QStringLiteral("a-recent-fabric") &&
                      combo->itemData(3).toString() == QStringLiteral("d-recent-vanilla"),
                  "capture and apply pickers list favorites first and then most recently launched");
        }
        auto *list = host.findChild<QTreeWidget *>(PresetManagePage::presetListName());
        const auto matches = list ? list->findItems(manifest.name, Qt::MatchExactly | Qt::MatchRecursive)
                                  : QList<QTreeWidgetItem *>();
        if (!matches.isEmpty()) list->itemClicked(matches.first(), 0);
        const int before = presetProjectRequests;
        controller.openEditor(manifest.id, false, PresetEditorPage::Mods);
        auto *table = host.findChild<QTableWidget *>(QStringLiteral("presetModEditorTable"));
        check(table && table->item(0, 2)->text() == QStringLiteral("正在读取名称…"),
              "uncached platform titles show a loading label before the request completes");
        check(table && pump([&] {
            return table->rowCount() == 3 && table->item(0, 2)->text() == QStringLiteral("Sodium") &&
                   table->item(1, 2)->text() == QStringLiteral("AppleSkin") &&
                   !table->item(0, 2)->icon().isNull();
        }), "preset loads project titles and uses the canonical ID for its icon");
        check(table && table->rowCount() == 3 && table->item(2, 2)->text() == custom.name &&
                  table->item(0, 2)->data(Qt::EditRole).toString() == sodium.name &&
                  presetProjectRequests == before + 1,
              "project metadata is batched and preserves stored names and custom labels");
        if (table) {
            const auto *header = table->horizontalHeader();
            QFont font = header->font();
            font.setBold(true);
            const int minimum = QFontMetrics(font).horizontalAdvance(table->horizontalHeaderItem(5)->text()) +
                2 * DesignDefaults::cellTextInset() + table->property("wtfmlScrollContentGap").toInt();
            check(table->columnWidth(5) >= minimum && table->horizontalScrollBarPolicy() == Qt::ScrollBarAsNeeded,
                  "embedded mod header reserves room for the full loader label and scrollbar gutter");
        }
        const auto readCombo = [](const PresetInstancePicker *picker) {
            QStringList ids;
            const auto *combo = picker->findChild<QComboBox *>();
            for (int i = 0; i < combo->count(); ++i) ids.append(combo->itemData(i).toString());
            return ids;
        };
        auto *fromInstance = host.findChild<QPushButton *>(QStringLiteral("presetModFromInstanceButton"));
        check(fromInstance != nullptr, "mod editor shows its instance picker action");
        if (fromInstance) {
            QTimer::singleShot(0, &host, [&] {
                auto *picker = host.findChild<PresetInstancePicker *>();
                check(picker && readCombo(picker) == QStringList{"c-favorite-fabric", "b-favorite-forge", "a-recent-fabric"},
                      "mod picker ranks favorites by recency and excludes vanilla and OptiFine-only instances");
                if (!picker) return;
                const auto *choices = picker->findChild<QListWidget *>();
                check(pump([&] {
                    if (choices->count() != 3) return false;
                    const auto icon = choices->item(1)->icon().pixmap(16, 16).toImage();
                    return !icon.isNull() && icon.pixelColor(8, 8) == Qt::red;
                }), "picker uses the embedded mod image ahead of its cached project icon");
                const auto curseForgeFingerprint = ModpackExport::curseForgeFingerprintOfBytes(curseForgeJar);
                const auto unmatchedFingerprint = ModpackExport::curseForgeFingerprintOfBytes(unmatchedJar);
                check(pump([&] { return !deferredFingerprints.isNull(); }) && choices->count() == 3 &&
                          choices->item(0)->toolTip().contains(QStringLiteral("正在识别来源…")) &&
                          !choices->item(0)->flags().testFlag(Qt::ItemIsSelectable) &&
                          requestedFingerprints.size() == 2 && requestedFingerprints.contains(qint64(curseForgeFingerprint)) &&
                          requestedFingerprints.contains(qint64(unmatchedFingerprint)),
                      "unresolved rows stay pending while CurseForge checks the untracked JAR fingerprints");
                if (deferredFingerprints) {
                    const auto cfSha1 = QString::fromLatin1(QCryptographicHash::hash(curseForgeJar, QCryptographicHash::Sha1).toHex());
                    const QJsonObject file{{"id", 456}, {"modId", 123}, {"fileFingerprint", qint64(curseForgeFingerprint)},
                        {"hashes", QJsonArray{QJsonObject{{"algo", 1}, {"value", cfSha1}}}}};
                    const QJsonObject data{{"exactMatches", QJsonArray{QJsonObject{{"file", file}}}}};
                    sendReply(deferredFingerprints, 200, QJsonDocument(QJsonObject{{"data", data}}).toJson());
                    check(pump([&] { return choices->item(0)->toolTip().contains(QStringLiteral("CurseForge / 123")); }) &&
                              choices->item(0)->flags().testFlag(Qt::ItemIsSelectable) &&
                              choices->item(2)->toolTip().endsWith(QStringLiteral("未识别来源")),
                          "CurseForge exact matches become selectable and a completed miss gets the concise label");
                }
                picker->reject();
            });
            fromInstance->click();
            const int requestsBeforeReopen = pickerFingerprintRequests;
            QTimer::singleShot(0, &host, [&] {
                auto *picker = host.findChild<PresetInstancePicker *>();
                if (!picker) return;
                auto *choices = picker->findChild<QListWidget *>();
                const bool restored = choices && pump([&] {
                    if (choices->count() != 3) return false;
                    const auto icon = choices->item(1)->icon().pixmap(16, 16).toImage();
                    return choices->item(0)->toolTip().contains(QStringLiteral("CurseForge / 123")) &&
                           !icon.isNull() && icon.pixelColor(8, 8) == Qt::red;
                });
                check(restored && pickerFingerprintRequests == requestsBeforeReopen,
                      "reopened mod picker reuses resolved identities and embedded icons");
                if (restored) {
                    for (int index : {0, 1}) {
                        const QPointF pos = choices->visualItemRect(choices->item(index)).center();
                        QMouseEvent press(QEvent::MouseButtonPress, pos, choices->viewport()->mapToGlobal(pos),
                                          Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
                        QMouseEvent release(QEvent::MouseButtonRelease, pos, choices->viewport()->mapToGlobal(pos),
                                            Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
                        QApplication::sendEvent(choices->viewport(), &press);
                        QApplication::sendEvent(choices->viewport(), &release);
                    }
                    check(choices->property("wtfmlSelectionChecks").toBool() && picker->selectedItems().size() == 2,
                          "two ordinary clicks check two mods for batch addition");
                }
                picker->reject();
            });
            fromInstance->click();
        }
        auto *pageWidget = host.findChild<QWidget *>(QStringLiteral("presetEditorPage"));
        check(pageWidget != nullptr, "picker fixture is hosted in the preset editor");
        if (pageWidget) {
            auto *editorPage = static_cast<PresetEditorPage *>(pageWidget);
            editorPage->selectSection(PresetEditorPage::DataPacks);
            const auto *sections = editorPage->findChild<QStackedWidget *>(QStringLiteral("presetEditorSections"));
            auto *packPage = sections ? sections->currentWidget() : nullptr;
            QPushButton *addPack = nullptr;
            bool hasFileAction = false;
            if (packPage) {
                for (auto *button : packPage->findChildren<QPushButton *>()) {
                    if (button->text() == QStringLiteral("从实例添加")) addPack = button;
                    if (button->text() == QStringLiteral("从文件添加")) hasFileAction = true;
                }
            }
            if (addPack) {
                QTimer::singleShot(0, &host, [&] {
                    auto *picker = host.findChild<PresetInstancePicker *>();
                    check(picker && readCombo(picker) == QStringList{"c-favorite-fabric", "a-recent-fabric",
                          "d-recent-vanilla", "e-optifine"}, "data pack picker omits the older Forge instance");
                    if (picker) picker->reject();
                });
                addPack->click();
            }
            check(addPack && hasFileAction, "data pack editor names the file and instance actions clearly");
        }
        failPresetProjects = true;
        check(controller.leaveEditor() && pump([&] { return !controller.catalogLoading() && !controller.detailsLoading(); }),
              "retrieving project titles leaves the preset editor clean");
        controller.openEditor(manifest.id, false, PresetEditorPage::Mods);
        table = host.findChild<QTableWidget *>(QStringLiteral("presetModEditorTable"));
        check(table && table->item(0, 2)->text() == QStringLiteral("Sodium") &&
                  table->item(1, 2)->text() == QStringLiteral("AppleSkin") &&
                  table->item(0, 2)->data(Qt::EditRole).toString() == sodium.name,
              "reopened preset displays cached names immediately without saving");
        failPresetProjects = false;
    }
    PresetModEditor editor({{QStringLiteral("modrinth"), QStringLiteral("abc123"), QStringLiteral("Example"), {}, {}, false}});
    {
        QWidget parent;
        PresetModEditor embedded({}, &parent);
        embedded.setWindowFlags(Qt::Widget);
        parent.show();
        embedded.show();
        auto *projectInput = embedded.findChild<QLineEdit *>(QStringLiteral("presetModQuickAdd"));
        check(projectInput != nullptr, "embedded mod editor has a project input");
        if (projectInput) {
            projectInput->setText(QStringLiteral("unsaved-project"));
            projectInput->setFocus();
            QKeyEvent escape(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier);
            QApplication::sendEvent(projectInput, &escape);
            check(!embedded.isHidden() && projectInput->text() == QStringLiteral("unsaved-project"),
                  "Escape in the embedded mod editor preserves the section and input");
        }
    }
    const auto values = editor.entries();
    check(values.size() == 1 && values[0].projectId == QStringLiteral("abc123") && !values[0].required,
          "mod preset editor round-trips stable identity and optional status");
    auto *modTable = editor.findChild<QTableWidget *>(QStringLiteral("presetModEditorTable"));
    check(modTable && !modTable->isColumnHidden(0) && !modTable->isColumnHidden(1),
          "the mod editor exposes platform and project ID for manual fixes");
    auto *quickInput = editor.findChild<QLineEdit *>(QStringLiteral("presetModQuickAdd"));
    auto *quickAdd = editor.findChild<QPushButton *>(QStringLiteral("presetModQuickAddButton"));
    quickInput->setText(QStringLiteral("https://modrinth.com/mod/sodium?from=test")); quickAdd->click();
    check(editor.entries().size() == 2 && editor.entries().last().projectId == QStringLiteral("sodium"),
          "mod preset accepts a public Modrinth URL without asking the user for an ID");
    quickInput->setText(QStringLiteral("https://modrinth.com/mod/sodium")); quickAdd->click();
    check(editor.entries().size() == 2, "duplicate quick add locates existing row instead of duplicating it");
    quickInput->setText(QStringLiteral("https://untrusted.example/mod/foo")); quickAdd->click();
    check(editor.entries().size() == 2, "unknown site cannot become a trusted project reference");
    {
        // 从实例提取时两个平台都没认出来的行：平台那格停在「未知来源（请选择）」。
        // 「只看没认出来的」只藏行、不动数据；「移除没认出来的」才真删，并且不碰认出来的那些。
        PresetModEditor unknownEditor(
            {{QString(), QString(), QStringLiteral("mystery.jar"), {}, {}, true},
             {QStringLiteral("modrinth"), QStringLiteral("abc123"), QStringLiteral("Example"), {}, {}, true},
             {QStringLiteral("ftb"), QString(), QStringLiteral("odd.jar"), {}, {}, true}});
        auto *onlyUnknown = unknownEditor.findChild<QCheckBox *>(QStringLiteral("presetModOnlyUnknown"));
        auto *removeUnknown = unknownEditor.findChild<QPushButton *>(QStringLiteral("presetModRemoveUnknown"));
        auto *table = unknownEditor.findChild<QTableWidget *>(QStringLiteral("presetModEditorTable"));
        auto *problem = unknownEditor.findChild<QLabel *>(QStringLiteral("presetModProblem"));
        check(onlyUnknown != nullptr && removeUnknown != nullptr && table != nullptr && problem != nullptr
                  && table->rowCount() == 3,
              "★ 模组编辑页有「只看没认出来的」与「移除没认出来的」两件（没认出来的行照样在表里）");
        if (onlyUnknown && removeUnknown && table && problem) {
            check(!onlyUnknown->isChecked() && !table->isRowHidden(0) && !table->isRowHidden(2),
                  "★ 默认不筛：没认出来的行和认出来的一起露着");
            onlyUnknown->setChecked(true);
            check(!table->isRowHidden(0) && table->isRowHidden(1) && !table->isRowHidden(2)
                      && unknownEditor.entries().size() == 3,
                  "★★ 勾上「只看没认出来的」⇒ 只露没认出来的那两行，数据一行都没少",
                  QStringLiteral("%1 %2 %3 / %4")
                      .arg(table->isRowHidden(0)).arg(table->isRowHidden(1))
                      .arg(table->isRowHidden(2)).arg(unknownEditor.entries().size()));
            onlyUnknown->setChecked(false);
            check(!table->isRowHidden(0) && !table->isRowHidden(2),
                  "★ 取消筛选 ⇒ 之前藏起来的行都回来");
            removeUnknown->click();
            const auto left = unknownEditor.entries();
            check(left.size() == 1 && left.first().platform == QStringLiteral("modrinth")
                      && left.first().projectId == QStringLiteral("abc123"),
                  "★★ 「移除没认出来的」只删平台还不认识的那几行，认出来的原样留着",
                  QString::number(left.size()));
            check(problem->text().contains(QStringLiteral("已移除 2 条来源未知的记录")) &&
                      problem->text().contains(QStringLiteral("选择「取消」可撤回本次编辑")),
                  "★ 删完说清楚删了几行（并且提醒「取消」能撤回）", problem->text());
            removeUnknown->click();
            check(problem->text().contains(QStringLiteral("无未识别的模组")),
                  "★ 再点一次 ⇒ 说「没有没认出来的行」，不是默默无反应", problem->text());
        }
    }
    {
        scenario = 41;
        const QString root = scratch.filePath(QStringLiteral("invalid-filename"));
        check(QDir().mkpath(root), "invalid filename fixture has an isolated instance");
        ResourceStore store;
        store.setModrinthApiBaseOverride(QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort()));
        QPointer<Presets::PresetModInstaller> task = new Presets::PresetModInstaller(&store, &store);
        Presets::ModReference ref;
        ref.platform = QStringLiteral("modrinth");
        ref.projectId = QStringLiteral("main");
        bool completed = false;
        Presets::PresetModInstaller::Result result;
        const int requestsBefore = presetFileRequests;
        task->start({ref}, root, QStringLiteral("1.20.1"), QStringLiteral("fabric"), {},
            [] { return false; }, [&](auto value) { result = std::move(value); completed = true; });
        check(pump([&] { return completed; }) && !result.ok && result.installed == 0 &&
                  presetFileRequests == requestsBefore + 1 &&
                  !QFile::exists(root + QStringLiteral("/mods/main.txt")) &&
                  !QFile::exists(root + QStringLiteral("/mods/dep.jar")),
              "a required file with invalid metadata cannot reuse a valid dependency's staged bytes");
        if (!completed && task) task->cancel();
    }
    {
        QPromise<PresetInstancePicker::LoadResult> slow, fast;
        slow.start();
        fast.start();
        PresetInstancePicker picker({{QStringLiteral("slow"), QStringLiteral("Slow")},
                                     {QStringLiteral("fast"), QStringLiteral("Fast")}},
            [&](const QString &id) { return id == QLatin1String("slow") ? slow.future() : fast.future(); },
            QStringLiteral("Choose"), QStringLiteral("Filter"));
        auto *instances = picker.findChild<QComboBox *>();
        auto *list = picker.findChild<QListWidget *>();
        auto *search = picker.findChild<QLineEdit *>();
        instances->setCurrentIndex(1);
        PresetInstancePicker::Item visible, unknown, stale;
        visible.name = QStringLiteral("Fast result");
        unknown.name = QStringLiteral("Unknown");
        unknown.selectable = false;
        stale.name = QStringLiteral("Stale result");
        fast.addResult({{visible, unknown}, {}});
        check(pump([&] { return list->count() == 2; }), "picker shows rows before the background load finishes");
        slow.addResult({{stale}, {}});
        slow.finish();
        QApplication::processEvents();
        check(list->count() == 2 && list->item(0)->text() == visible.name,
              "a late picker response cannot replace the current instance");
        if (list->count() == 2) {
            list->item(0)->setSelected(true);
            check(picker.selectedItems().size() == 1 && !list->item(0)->icon().isNull(),
                  "picker offers a selectable row with a fallback icon");
            visible.icon = QImage(16, 16, QImage::Format_RGB32);
            visible.icon.fill(Qt::blue);
            fast.addResult({{visible}, {}, 0});
            check(pump([&] {
                const auto selected = picker.selectedItems();
                return selected.size() == 1 && !selected.front().icon.isNull();
            }), "a later icon update preserves the selected row");
            search->setText(unknown.name);
            list->item(1)->setSelected(true);
            check(picker.selectedItems().isEmpty(), "picker excludes hidden selections and unknown entries");
        }
        fast.finish();
    }
    PresetOptionsEditor options({{QStringLiteral("fov"), QStringLiteral("0.5")},
                                {QStringLiteral("key_key.jump"), QStringLiteral("key.keyboard.space")}});
    check(options.entries().size() == 2 && options.entries()[0].value == QStringLiteral("0.5"),
          "game settings editor round-trips selected options and keys");
    auto *optionTable = options.findChild<QTableWidget *>(QStringLiteral("presetOptionsEditorTable"));
    auto *fovEditor = optionTable ? optionTable->cellWidget(0, 1) : nullptr;
    auto *degrees = fovEditor ? fovEditor->findChild<QSlider *>() : nullptr;
    check(degrees && degrees->value() == 90, "stored FOV is edited in human-readable degrees");
    if (degrees) {
        degrees->setValue(80);
        check(options.entries()[0].value == QStringLiteral("0.25"), "human-readable FOV writes the original normalized game format");
    }
    {
        const auto modKey = QStringLiteral("key_key.fixture.openMenu");
        const auto binding = QStringLiteral("key.keyboard.g:SHIFT");
        PresetOptionsEditor editor({{QStringLiteral("forceUnicodeFont"), QStringLiteral("true")}, {modKey, binding}});
        editor.setOptionLabels({{QStringLiteral("key.fixture.openMenu"), QStringLiteral("Open fixture menu")}});
        auto *unicode = editor.findChild<QComboBox *>(QStringLiteral("presetValue_forceUnicodeFont"));
        auto *key = editor.findChild<QPushButton *>(QStringLiteral("presetValue_") + modKey);
        auto *table = editor.findChild<QTableWidget *>(QStringLiteral("presetOptionsEditorTable"));
        check(unicode && unicode->currentText() == QStringLiteral("开") &&
                  key && key->text() == QStringLiteral("Shift + G") &&
                  table && table->item(1, 0)->toolTip().contains(QStringLiteral("Open fixture menu")) &&
                  editor.entries().at(1).value == binding,
              "localized mod key labels and Unicode controls preserve raw option values");
    }
    {
        const QList<PresetOptionsEditor::Entry> imported{{"lang", "zh_cn"}, {"useNativeTransport", "true"},
                                                       {"skipMultiplayerWarning", "false"}, {"syncChunkWrites", "false"},
                                                       {"allowServerListing", "true"}, {"soundCategory_ui", "1.0"}};
        PresetOptionsEditor editor(imported, nullptr, PresetOptionsEditor::Mode::Options);
        editor.resize(680, 440);
        editor.show();
        auto *table = editor.findChild<QTableWidget *>(QStringLiteral("presetOptionsEditorTable"));
        auto *search = editor.findChild<QLineEdit *>(QStringLiteral("presetOptionsSearch"));
        const auto matching = table ? table->findItems(imported.first().key, Qt::MatchExactly)
                                    : QList<QTableWidgetItem *>{};
        if (!matching.isEmpty() && search) {
            const int first = matching.first()->row();
            auto *left = table->cellWidget(first, 1);
            auto *right = table->cellWidget(first, 3);
            check(left && right && table->item(first, 2) && table->item(first, 2)->text() == imported[1].key &&
                      table->item(first + 1, 0) && table->item(first + 1, 0)->text() == imported[2].key &&
                      table->item(first + 1, 2) && table->item(first + 1, 2)->text() == imported[3].key,
                  "imported game settings fill both columns in their original order");
            const QStringList names{QStringLiteral("游戏语言"), QStringLiteral("使用原生网络传输"),
                                    QStringLiteral("跳过多人游戏警告"), QStringLiteral("同步写入区块"),
                                    QStringLiteral("允许服务器列表显示玩家名"), QStringLiteral("界面音量")};
            bool translated = true;
            for (int i = 0; i < names.size(); ++i) {
                const auto *item = table->item(first + i / 2, (i % 2) * 2);
                translated &= item && item->toolTip().startsWith(names[i] + QLatin1Char('\n'));
            }
            auto *language = qobject_cast<QLineEdit *>(left);
            check(translated && language && language->text() == QStringLiteral("zh_cn"),
                  "imported game settings show localized labels and the original language code");
            search->setText(names[1]);
            check(left && right && left->isHidden() && !right->isHidden() &&
                      !table->isRowHidden(first) && table->isRowHidden(first + 1),
                  "search filters each half of a paired option row");
            const auto serialized = editor.entries(false);
            bool same = serialized.size() == imported.size();
            for (int i = 0; same && i < imported.size(); ++i)
                same = serialized[i].key == imported[i].key && serialized[i].value == imported[i].value;
            check(same, "paired game settings keep their original keys and values");
            if (language) {
                language->setText(QStringLiteral("es_mx"));
                check(editor.entries(false).first().value == QStringLiteral("es_mx"),
                      "the game language editor preserves manually entered codes");
            }
        } else {
            check(false, "paired game settings fixture is available");
        }
    }
    {
        PresetManagePage manage;
        PresetManagePage::PresetItem one; one.id = QStringLiteral("one"); one.name = QStringLiteral("建筑"); one.description = QStringLiteral("creative keys");
        PresetManagePage::PresetItem two; two.id = QStringLiteral("two"); two.name = QStringLiteral("生存");
        manage.setPresets({one, two}, {}, one.id);
        auto *search = manage.findChild<QLineEdit *>(QStringLiteral("presetSearchEdit"));
        search->setText(QStringLiteral("CREATIVE"));
        check(manage.currentPresetId() == one.id, "preset search matches descriptions case-insensitively");
        search->setText(QStringLiteral("no-match"));
        check(manage.currentPresetId().isEmpty(), "empty search results cannot retain an actionable stale preset");
        search->clear();
        check(!manage.currentPresetId().isEmpty(), "clearing preset search restores selectable entries");
        auto *body = manage.findChild<QWidget *>(QStringLiteral("presetCaptureBody"));
        auto *toggle = manage.findChild<QPushButton *>(QStringLiteral("presetCaptureToggle"));
        check(body && !body->isHidden(), "extraction options are visible without a redundant toggle");
        check(toggle == nullptr, "extraction has no meaningless expand button");
    }
    {
        PresetManagePage manage;
        manage.setStyleSheet(Theme::widgetStyleSheet());
        const QList<PresetManagePage::CategoryOption> categories{
            {QString(), QStringLiteral("全部"), true},
            {QStringLiteral("settings"), QStringLiteral("游戏设置"), false},
            {QStringLiteral("mods"), QStringLiteral("模组"), false},
            {QStringLiteral("resources"), QStringLiteral("资源包"), false},
            {QStringLiteral("data"), QStringLiteral("数据包"), false},
            {QStringLiteral("shaders"), QStringLiteral("光影包"), false},
            {QStringLiteral("legacy"), QStringLiteral("旧版"), true},
            {QStringLiteral("composite"), QStringLiteral("综合预设"), true},
            {QStringLiteral("draft"), QStringLiteral("草稿"), true},
        };
        manage.setCategories(categories);
        auto *filter = manage.findChild<QWidget *>(QStringLiteral("presetFilterRow"));
        auto *search = manage.findChild<QLineEdit *>(QStringLiteral("presetSearchEdit"));
        auto *scroll = filter ? filter->findChild<QScrollArea *>() : nullptr;
        auto *draft = manage.findChild<QPushButton *>(PresetManagePage::categoryChipName(QStringLiteral("draft")));
        const auto staysInOneRow = [&] {
            if (!filter || !search) return false;
            for (const auto &category : categories) {
                auto *chip = filter->findChild<QPushButton *>(PresetManagePage::categoryChipName(category.key));
                // 34 高的片在 36 高的行里竖直居中。
                constexpr int inset = (Theme::inputHeight() - Theme::actionHeight()) / 2;
                if (!chip || chip->mapTo(filter, QPoint()).y() != search->y() + inset) return false;
            }
            return true;
        };
        const auto fitsWithoutScrolling = [&] {
            return staysInOneRow() && scroll && !scroll->horizontalScrollBar()->isVisible() &&
                   scroll->horizontalScrollBar()->maximum() == 0 && filter->height() == search->height();
        };

        manage.resize(980, 640);
        manage.show();
        check(pump(fitsWithoutScrolling),
              "all nine preset filters fit on the same row as search at the standard width");
        if (scroll && draft) {
            auto *bar = scroll->horizontalScrollBar();
            manage.resize(680, manage.height());
            QApplication::processEvents();
            check(staysInOneRow() && bar->isVisible() && bar->maximum() > 0 &&
                      scroll->viewport()->height() >= draft->height(),
                  "narrow preset filters keep one full-height row with horizontal scrolling");
            bar->setValue(bar->maximum());
            const QRect draftRect(draft->mapTo(scroll->viewport(), QPoint()), draft->size());
            check(scroll->viewport()->rect().contains(draftRect), "scrolling exposes the entire draft filter");
            draft->click();
            check(draft->isChecked(), "the scrolled draft filter can still be selected");
            manage.resize(980, manage.height());
            check(pump(fitsWithoutScrolling),
                  "widening the preset page reclaims the horizontal scrollbar space");
        }
    }
    {
        int selectedCalls = 0;
        int clearedCalls = 0;
        QString defaultId;
        bool makeDefault = true;
        PresetManagePage manage;
        manage.setCategories({{QString(), QStringLiteral("全部"), true},
                              {QStringLiteral("settings"), QStringLiteral("设置"), false},
                              {QStringLiteral("mods"), QStringLiteral("模组"), false}});
        QList<PresetManagePage::PresetItem> items;
        for (int i = 0; i < 1000; ++i) {
            PresetManagePage::PresetItem item;
            item.id = QString::number(i);
            item.name = QStringLiteral("Preset %1").arg(i);
            item.description = QStringLiteral("creative keys");
            item.categoryKey = i % 2 ? QStringLiteral("mods") : QStringLiteral("settings");
            item.isDefault = i == 0;
            items.append(item);
        }
        manage.setPresets(items, {{QStringLiteral("broken"), QStringLiteral("bad manifest")}}, QStringLiteral("700"));
        // 左栏是**按类别分组**的一棵树（组头 + 预设行）：没有筛选 chip、也没有代理模型，
        // 行就长在各自的组下面。"哪一行是谁"按 `rowIdRole()` 认，组头没有 id。
        auto *view = manage.findChild<QTreeWidget *>(PresetManagePage::presetListName());
        auto *search = manage.findChild<QLineEdit *>(QStringLiteral("presetSearchEdit"));
        const auto rows = [view] {
            int n = 0;
            if (view != nullptr)
                for (int g = 0; g < view->topLevelItemCount(); ++g) n += view->topLevelItem(g)->childCount();
            return n;
        };
        const auto visibleRows = [view] {
            int n = 0;
            if (view == nullptr) return n;
            for (int g = 0; g < view->topLevelItemCount(); ++g) {
                QTreeWidgetItem *group = view->topLevelItem(g);
                if (group->isHidden()) continue;
                for (int i = 0; i < group->childCount(); ++i)
                    if (!group->child(i)->isHidden()) ++n;
            }
            return n;
        };
        const auto rowFor = [view](const QString &id) -> QTreeWidgetItem * {
            if (view == nullptr) return nullptr;
            for (int g = 0; g < view->topLevelItemCount(); ++g) {
                QTreeWidgetItem *group = view->topLevelItem(g);
                for (int i = 0; i < group->childCount(); ++i)
                    if (group->child(i)->data(0, PresetManagePage::rowIdRole()).toString() == id)
                        return group->child(i);
            }
            return nullptr;
        };
        check(view && rows() == 1001 && manage.currentPresetId() == QStringLiteral("700"),
              "large preset list keeps every entry and the requested identity");
        check(view && view->topLevelItemCount() == 3 && view->topLevelItem(0)->text(0) == QStringLiteral("设置") &&
                  view->topLevelItem(1)->text(0) == QStringLiteral("模组") &&
                  view->topLevelItem(2)->text(0) == QStringLiteral("无法读取"),
              "groups follow the category order the controller supplies and unreadable presets get their own last group");
        bool grouped = view != nullptr;
        for (int g = 0; g < (view ? view->topLevelItemCount() : 0); ++g) {
            QTreeWidgetItem *group = view->topLevelItem(g);
            const bool mods = group->text(0) == QStringLiteral("模组");
            if (group->text(0) != QStringLiteral("设置") && !mods) continue;
            for (int i = 0; i < group->childCount(); ++i) {
                const int id = group->child(i)->data(0, PresetManagePage::rowIdRole()).toString().toInt();
                grouped = grouped && (id % 2 == 1) == mods;
            }
        }
        check(grouped, "every preset row sits under its own category header");
        if (search) {
            QObject::connect(&manage, &PresetManagePage::presetSelected, &manage,
                             [&](const QString &id) { if (id.isEmpty()) ++clearedCalls; else ++selectedCalls; });
            search->setText(QStringLiteral("  CREATIVE  "));
            check(rows() == 1001 && selectedCalls == 0 && manage.currentPresetId() == QStringLiteral("700"),
                  "search trims input, matches descriptions case-insensitively and emits no duplicate callbacks");
            search->setText(QStringLiteral("no matches"));
            check(visibleRows() == 1 && manage.currentPresetId().isEmpty() && clearedCalls == 1 &&
                      !manage.findChild<QPushButton *>(PresetManagePage::deleteButtonName())->isEnabled(),
                  "broken presets remain visible but cannot become a stale actionable selection");
            check(rowFor(QStringLiteral("broken")) && !rowFor(QStringLiteral("broken"))->isHidden(),
                  "the unreadable group is not hidden by an unrelated search query");
            search->clear();
            check(rows() == 1001 && manage.currentPresetId() == QStringLiteral("0") && selectedCalls == 1,
                  "clearing search selects the first visible preset exactly once");
            manage.setPresets(items, {}, QStringLiteral("700"));
            check(rows() == 1000 && manage.currentPresetId() == QStringLiteral("700"),
                  "data refresh keeps the requested identity when it is still present");
            view->setCurrentItem(rowFor(QStringLiteral("0")));
            QObject::connect(&manage, &PresetManagePage::defaultRequested, &manage,
                             [&](const QString &id, bool enabled) { defaultId = id; makeDefault = enabled; });
            manage.findChild<QPushButton *>(PresetManagePage::defaultButtonName())->click();
            check(defaultId == QStringLiteral("0") && !makeDefault && rowFor(QStringLiteral("0")) &&
                      rowFor(QStringLiteral("0"))->text(0).contains(QStringLiteral("默认")),
                  "default indicator and toggle refer to the selected preset's identity");
        }
    }
    const auto presetRoot = scratch.filePath(QStringLiteral("presets"));
    auto manifest = Presets::create(presetRoot, QStringLiteral("settings"), {}, Presets::PresetCategory::GameSettings);
    Presets::PresetSection section;
    section.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    section.kind = Presets::SectionKind::VanillaOptions;
    section.items = QJsonArray{QJsonObject{{"key", "fov"}, {"value", "0.5"}}};
    manifest.sections.append(section);
    check(Presets::saveManifest(presetRoot, manifest), "edited settings manifest saves atomically");
    const auto gameRoot = scratch.filePath(QStringLiteral("settings-instance")); QDir().mkpath(gameRoot);
    QFile config(gameRoot + "/options.txt");
    check(config.open(QIODevice::WriteOnly) &&
              config.write("fov:0.0\nkey_key.jump:key.keyboard.r\nunknownPreserved:yes\n") > 0,
          "settings target fixture is isolated"); config.close();
    Presets::PresetApplyRequest apply;
    apply.instanceId = QStringLiteral("test"); apply.instanceRoot = gameRoot;
    const auto applied = Presets::applyPresetToInstance(presetRoot, manifest, apply);
    const bool opened = config.open(QIODevice::ReadOnly);
    const auto contents = config.readAll(); config.close();
    check(applied.ok && opened && contents.contains("fov:0.5") && contents.contains("unknownPreserved:yes"),
          "settings application changes selected keys and preserves unknown fields");
    {
        using namespace Presets;
        const auto target = parseOptions("key_key.jump:key.keyboard.z\nkey_key.attack:key.mouse.left\n"
                                         "key_key.fixture.jump:key.keyboard.q\n");
        const auto source = parseOptions("key_key.jump:key.keyboard.space\nkey_key.fixture.jump:key.keyboard.g\n");
        const auto selected = QSet<QString>{QStringLiteral("key_key.jump"), QStringLiteral("key_key.fixture.jump")};
        const auto allowlist = QSet<QString>{QStringLiteral("key_key.jump"), QStringLiteral("key_key.attack")};
        const auto result = applyOptions(SectionKind::VanillaKeys, target, source, selected, ApplyMode::Replace, true,
                                         allowlist);
        check(result.report.ok && result.report.removed == 1 && result.report.written == 1 &&
                  result.bytes == "key_key.jump:key.keyboard.space\nkey_key.fixture.jump:key.keyboard.q\n",
              "vanilla-only replacement can remove vanilla bindings and preserves target mod keys");
    }
    {
        PresetEditorPage fresh(QJsonObject{{"id", manifest.id}, {"name", manifest.name},
            {"enabledParts", QJsonObject{{"gameSettings", true}}},
            {"modReferences", QJsonArray{QJsonObject{{"platform", "modrinth"}, {"projectId", "test-mod"}}}}});
        auto *enableGame = fresh.findChild<QCheckBox *>("presetEditorEnabled_gameSettings");
        check(enableGame && !enableGame->isChecked() && enableGame->isEnabled(),
              "legacy presets without game data keep the empty group unchecked but usable");
        const auto disabled = Presets::saveEditorDocument(presetRoot, fresh.document(), false);
        check(disabled.ok && disabled.manifest.sections.isEmpty() &&
                  disabled.manifest.editorState.value("sections").toArray().isEmpty(),
              "an empty group has no implicit game settings after moving the controls");
        if (enableGame) enableGame->setChecked(true);
        check(fresh.document().value("sections").toArray().isEmpty(),
              "enabling an empty group does not inject vanilla defaults");
        auto captured = fresh.document();
        const QJsonArray sections{
            QJsonObject{{"id", "vanillaOptions"}, {"kind", "vanillaOptions"}, {"mode", "merge"},
                        {"items", QJsonArray{QJsonObject{{"key", "fov"}, {"value", "0.25"}},
                                             QJsonObject{{"key", "renderDistance"}, {"value", "15"}}}}},
            QJsonObject{{"id", "vanillaKeys"}, {"kind", "vanillaKeys"}, {"mode", "merge"},
                        {"items", QJsonArray{QJsonObject{{"key", "key_key.jump"}, {"value", "key.keyboard.p"}}}}},
        };
        captured["sections"] = sections;
        PresetEditorPage capturedEditor(captured);
        const auto enabled = Presets::saveEditorDocument(presetRoot, capturedEditor.document(), false);
        auto withGameSettings = enabled.manifest;
        withGameSettings.modReferences.clear();
        const auto overwritten = Presets::applyPresetToInstance(presetRoot, withGameSettings, apply);
        const bool reopened = config.open(QIODevice::ReadOnly);
        const auto after = config.readAll(); config.close();
        check(capturedEditor.document().value("sections").toArray() == sections &&
                  enabled.ok && overwritten.ok && reopened && after.contains("fov:0.25") &&
                  after.contains("renderDistance:15") && after.contains("key_key.jump:key.keyboard.p") &&
                  after.contains("unknownPreserved:yes"),
              "preserved game settings and key bindings still apply from existing presets");
        check(Presets::optionsConflicts(Presets::parseOptions(after), {},
                                      Presets::defaultSelection(Presets::parseOptions(after))).isEmpty(),
              "original shared or unassigned bindings are not reported as conflicts");
    }
    const QString preview = qEnvironmentVariable("WTFML_PRESET_PREVIEW_DIR");
    if (!preview.isEmpty()) {
        QDir().mkpath(preview);
        const int font = QFontDatabase::addApplicationFont(QStringLiteral("C:/Windows/Fonts/msyh.ttc"));
        const auto families = QFontDatabase::applicationFontFamilies(font);
        if (!families.isEmpty()) QApplication::setFont(QFont(families.first(), 10));
        qApp->setStyleSheet(Theme::widgetStyleSheet());
        editor.show(); QApplication::processEvents();
        check(editor.grab().save(QDir(preview).filePath(QStringLiteral("preset-mod-editor.png"))), "mod editor preview renders");
        editor.hide(); options.show(); QApplication::processEvents();
        check(options.grab().save(QDir(preview).filePath(QStringLiteral("preset-options-editor.png"))), "settings editor preview renders");
        options.hide();
    }
    failures += runPresetManifestChecks();
    failures += runPresetPreviewChecks();
    failures += runPresetNavigationChecks();
    failures += runPresetDependencyChecks();
    return failures ? 1 : 0;
}
