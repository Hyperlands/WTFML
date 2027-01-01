#include "Support.hpp"
#include "controllers/DownloadBatchController.hpp"
#include "controllers/ActivityCenterController.hpp"
void runUpdateCenterActionTests() {
    const QString originalDir = AppPaths::minecraftDir();
    QTemporaryDir root;
    check(root.isValid(), "T38.0 临时数据根目录建出来了");
    if (!root.isValid()) {
        return;
    }
    struct DefaultRootGuard {
        QVariant previous = qApp->property("wtfml.testDefaultMinecraftDir");
        ~DefaultRootGuard() { qApp->setProperty("wtfml.testDefaultMinecraftDir", previous); }
    } defaultRoot;
    qApp->setProperty("wtfml.testDefaultMinecraftDir", root.filePath("launcher-data"));

    FakeLookupApi api;
    check(api.start(), "T38.0 假接口服务器起来了");

    QSettings sandbox;
    const QVariant foldersBefore = sandbox.value(QStringLiteral("Launcher/Folders"));
    const QVariant currentBefore = sandbox.value(QStringLiteral("Launcher/CurrentFolder"));
    const QVariant sourceBefore = sandbox.value(QStringLiteral("Download/Source"));
    const QVariant modrinthBefore = sandbox.value(QStringLiteral("Launcher/ModrinthApiBase"));
    const QVariant curseForgeBefore = sandbox.value(QStringLiteral("Launcher/CurseForgeApiBase"));
    const QString lastVersionBefore = LauncherSettings().lastLaunchedVersion();
    const auto restoreSettings = [&] {
        sandbox.setValue(QStringLiteral("Launcher/Folders"), foldersBefore);
        sandbox.setValue(QStringLiteral("Launcher/CurrentFolder"), currentBefore);
        sandbox.setValue(QStringLiteral("Download/Source"), sourceBefore);
        sandbox.setValue(QStringLiteral("Launcher/ModrinthApiBase"), modrinthBefore);
        sandbox.setValue(QStringLiteral("Launcher/CurseForgeApiBase"), curseForgeBefore);
        sandbox.sync();
        LauncherSettings().setLastLaunchedVersion(lastVersionBefore);
        AppPaths::setMinecraftDir(originalDir);
    };
    sandbox.setValue(QStringLiteral("Launcher/Folders"), QStringList({root.path()}));
    sandbox.setValue(QStringLiteral("Launcher/CurrentFolder"), root.path());
    sandbox.setValue(QStringLiteral("Download/Source"),
                     LauncherSettings::downloadSourceKey(DownloadSource::Official));
    sandbox.setValue(QStringLiteral("Launcher/ModrinthApiBase"), api.modrinthBase());
    sandbox.setValue(QStringLiteral("Launcher/CurseForgeApiBase"), api.curseForgeBase());
    sandbox.sync();
    AppPaths::setMinecraftDir(root.path());
    QDir().mkpath(root.path() + QStringLiteral("/libraries"));
    QDir().mkpath(root.path() + QStringLiteral("/assets"));

    // 报得出游戏版本号和加载器的实例（和 T28/T32 同一个手法、同一个理由）。
    const QString idV = QStringLiteral("1.20.1");
    const QDir versionsDir(root.path() + QStringLiteral("/versions"));
    makeInstalledVersion(versionsDir, idV);
    const auto originalMeta = QByteArrayLiteral(R"({"loaderName":"Fabric","loaderVersion":"0.15.11"})");
    makeVersionMeta(versionsDir, idV, originalMeta);
    const QString dirV = AppPaths::versionDir(idV);
    // makeInstalledVersion 只生成占位 jar。两次更新分别模拟自定义和标准入口。
    writeFileAt(AppPaths::versionJsonPath(idV),
                QByteArrayLiteral(R"({"id":"1.20.1","mainClass":"net.minecraft.client.main.Main"})"));

    const QByteArray originalBytes = QByteArrayLiteral("T38-ORIGINAL-MOD");
    const QString modJar = dirV + QStringLiteral("/mods/测试模组.jar");
    writeFileAt(modJar, originalBytes);
    // ② 一条**禁用着**的、内容和上面那一份**逐字节一样**（⇒ 同一个 sha1 ⇒ 真查的话它照样
    // 判得出"可更新"）。它的用处只有一个：量这一趟**整个跳过**了它，而且"更新"那一批
    // 也**没有**把它启用回来（「禁用资源保持跳过，不擅自启用或更新」）。
    const QString disabledJar = dirV + QStringLiteral("/mods/禁用模组.jar.disabled");
    writeFileAt(disabledJar, originalBytes);

    ModpackExport::FileHashes hMod;
    QString hashError;
    const bool hashed = ModpackExport::hashFile(modJar, true, &hMod, &hashError);
    check(hashed, "T38.0 那个模组的 sha1 算出来了（用产品自己那份实现）", hashError);
    if (!hashed) {
        restoreSettings();
        return;
    }

    const QString project = QStringLiteral("UCPROJ38");
    const QString modTitle = QStringLiteral("测试模组");
    const QString targetVersionId = QStringLiteral("VN38");
    const QString targetVersionNumber = QStringLiteral("2.0");
    const QString targetFileName = QStringLiteral("测试模组-2.0.jar");
    // 这一版给的地址指向**假服务器上一个不存在的路径**（那台机器只认得那几条反查路由，
    // 别的一律 404）—— 于是这一批**必定失败**，而且**一个字节的外网都不碰**。选 404 而不
    // 选别的：回滚点是**动手之前**摆的，所以"失败了"和"留了回滚点"这两件事同时成立，
    // 正好把「更新前创建轻量回滚点，失败时可恢复原文件」那半句量完整。
    const QString deadUrl = api.modrinthBase() + QStringLiteral("/nope-38.jar");

    // `POST /v2/version_files`：哈希 → 项目号。
    api.modrinthReply = QByteArrayLiteral("{\"") + hMod.sha1.toUtf8() +
                        QByteArrayLiteral("\":{\"project_id\":\"") + project.toUtf8() +
                        QByteArrayLiteral("\",\"version_number\":\"1.0\",\"files\":[{\"hashes\":{"
                                          "\"sha1\":\"") +
                        hMod.sha1.toUtf8() +
                        QByteArrayLiteral("\",\"sha512\":\"cafe\"},"
                                          "\"url\":\"https://cdn.modrinth.com/data/uc.jar\","
                                          "\"filename\":\"测试模组.jar\",\"size\":10}]}}");
    api.modrinthProjectsReply =
        QByteArrayLiteral("[{\"id\":\"") + project.toUtf8() +
        QByteArrayLiteral("\",\"title\":\"") + modTitle.toUtf8() +
        QByteArrayLiteral("\",\"slug\":\"uc\",\"description\":\"一个模组\","
                          "\"game_versions\":[\"1.20.1\"],\"loaders\":[\"fabric\"]}]");
    // `POST /v2/version_files/update`：那一拨要换上的那一版（判"可更新"靠的就是它 ——
    // 这一条的文件 sha1 和盘上那份**不一样**）。
    api.modrinthVersionFilesUpdateReply =
        QByteArrayLiteral("{\"") + hMod.sha1.toUtf8() +
        QByteArrayLiteral("\":{\"id\":\"") + targetVersionId.toUtf8() +
        QByteArrayLiteral("\",\"version_number\":\"") + targetVersionNumber.toUtf8() +
        QByteArrayLiteral("\",\"date_published\":\"2026-09-01T00:00:00Z\","
                          "\"game_versions\":[\"1.20.1\"],\"loaders\":[\"fabric\"],"
                          "\"files\":[{\"hashes\":{"
                          "\"sha1\":\"a9993e364706816aba3e25717850c26c9cd0d89d\","
                          "\"sha512\":\"aa\"},"
                          "\"url\":\"") +
        deadUrl.toUtf8() +
        QByteArrayLiteral("\",\"filename\":\"") + targetFileName.toUtf8() +
        QByteArrayLiteral("\",\"size\":3,\"primary\":true}]}}");
    // CurseForge 那一支也要答得上话（那一趟反查每回都发指纹那一发）：空结果、没有未匹配的。
    api.curseForgeReply =
        QByteArrayLiteral("{\"data\":{\"exactMatches\":[],\"unmatchedFingerprints\":[]}}");

    TokenStore::clear(TokenStore::microsoftKey());
    TokenStore::clear(TokenStore::minecraftKey());
    TokenStore::clear(TokenStore::accountsKey());
    TokenStore::clear(TokenStore::currentUuidKey());
    const QString accountName = QStringLiteral("T38User");
    QString offlineError;
    check(AccountStore::addOffline(accountName, &offlineError),
          "T38.0 建一个离线账号并设成当前身份（这一节一个外网请求都不发）", offlineError);

    // 那一笔记录在这本账里的键（**相对实例目录**那一条，唯一出处 `UpdatePolicy::storeKey()`）。
    const QString policyKey = UpdatePolicy::storeKey(dirV, modJar);
    check(!policyKey.isEmpty(), "T38.0 那一笔在账本里的键拼得出来", policyKey);
    check(!QFileInfo::exists(UpdatePolicy::storePath()) &&
              !QFileInfo::exists(UpdateRollback::snapshotDir(idV)),
          "T38.0 开局是干净的：账本和回滚点都还不存在（后面每一条「写下去了」才说得通）");
    const auto disabledKey = UpdatePolicy::storeKey(dirV, InstanceFilesPage::identityPath(disabledJar));
    UpdatePolicy::Store initial;
    UpdatePolicy::setPinned(initial, idV, disabledKey, hMod.sha1);
    UpdatePolicy::setIgnored(initial, idV, policyKey, QStringLiteral("older-target"));
    UpdatePolicy::setPinned(initial, idV, policyKey, QString(40, QLatin1Char('0')));
    check(UpdatePolicy::save(initial, UpdatePolicy::storePath()), "T38.0 设置禁用项和已过期的固定版本");

    {
        MainWindow w;
        w.show();
        QApplication::processEvents();
        OverlayHost *overlay = w.ui() != nullptr ? w.ui()->overlay() : nullptr;
        check(overlay != nullptr, "T38.1 覆盖层拿得到（那一页开在它上面）");
        if (overlay == nullptr) {
            restoreSettings();
            return;
        }

        // 每一回都从**盘上**重新读一遍那本账：读内存里那份等于让产品自己证明自己。
        const auto policyEntry = [&]() {
            QString problem;
            const UpdatePolicy::Store store =
                UpdatePolicy::load(UpdatePolicy::storePath(), &problem);
            return UpdatePolicy::entryOf(store, idV, policyKey);
        };
        const auto snapshotFiles = [&]() -> int {
            bool has = false;
            return UpdateRollback::read(idV, &has).fileCount();
        };
        bool updatePaused = false, updateResumed = false, originalWhilePaused = false, pausing = false;
        QStringList pauseObservations;
        QObject pauseObserver;
        auto *activity = w.findChild<ActivityCenterController *>();
        DownloadBatchController *batches = nullptr;
        for (auto *child : w.children()) {
            if (auto *candidate = dynamic_cast<DownloadBatchController *>(child)) batches = candidate;
        }
        if (activity && batches) QObject::connect(activity->tasks(), &Tasks::TaskManager::taskChanged, &pauseObserver,
            [&](Tasks::TaskId id) {
                if (pausing || updatePaused) return;
                const auto task = activity->tasks()->snapshot(id);
                if (task.title.contains(QStringLiteral("更新")) && pauseObservations.size() < 20)
                    pauseObservations.append(QStringLiteral("id=%1 target=%2 owner=%3 pause=%4 state=%5")
                        .arg(id).arg(task.targetId).arg(batches->owns(id)).arg(task.capabilities.canPause)
                        .arg(int(task.state)));
                if (!batches->owns(id)) return;
                if (task.targetId != idV || !task.capabilities.canPause) return;
                pausing = true;
                updatePaused = batches->pause(id);
                QFile original(modJar);
                originalWhilePaused = original.open(QIODevice::ReadOnly) && original.readAll() == originalBytes;
                original.close();
                if (updatePaused) QTimer::singleShot(0, &pauseObserver, [&, id] { updateResumed = batches->resume(id); });
                pausing = false;
            });

        if (activity) {
            auto *tasks = activity->tasks();
            tasks->succeed(tasks->begin(Tasks::TaskKind::Backup, QStringLiteral("fixture-current"), idV));
            tasks->succeed(tasks->begin(Tasks::TaskKind::Backup, QStringLiteral("fixture-other"),
                                        QStringLiteral("other")));
        }
        QMetaObject::invokeMethod(&w, "openInstanceSettings", Qt::DirectConnection,
                                  Q_ARG(QString, idV), Q_ARG(QString, QStringLiteral("timeline")));
        QPointer<InstanceSettingsDialog> page = overlay->findChild<InstanceSettingsDialog *>();
        check(page && page->isVisible(), "T38.1 进入实例历史记录");
        if (!page) {
            restoreSettings();
            return;
        }
        QPointer<QListWidget> history = page->findChild<QListWidget *>(QStringLiteral("instanceHistoryList"));
        QPointer<QPushButton> undo = page->findChild<QPushButton *>(InstanceSettingsDialog::undoUpdateButtonName());
        const auto inHistory = [&] {
            return page && page->currentPageKey() == QStringLiteral("timeline") &&
                   currentPageOverlay() == overlay && history && history->isVisible();
        };
        check(inHistory() && history->findItems(QStringLiteral("fixture-current"), Qt::MatchContains).size() == 1 &&
                  history->findItems(QStringLiteral("fixture-other"), Qt::MatchContains).isEmpty() &&
                  history->findItems(QStringLiteral("撤销「"), Qt::MatchContains).isEmpty() &&
                  undo && undo->isHidden(),
              "T38.1 历史仅列本实例任务，无回滚点时隐藏撤销按钮");

        page->showPage(QStringLiteral("mod"));
        QPointer<InstanceFilesPage> mods = page->filesPage(QStringLiteral("mod"));
        const auto inMods = [&] {
            return page && currentPageOverlay() == overlay && mods && mods->isVisible();
        };
        const bool ready = mods && pumpUntil([&] { return mods && mods->updateChecked(); }, 20000);
        check(ready && inMods(), "T38.1 进入模组页后自动检查完成，仍停留在模组页");
        check(policyEntry().pinnedSha1.isEmpty() && policyEntry().ignoreVersionId == QStringLiteral("older-target") &&
                  UpdatePolicy::entryOf(UpdatePolicy::load(UpdatePolicy::storePath()), idV, disabledKey)
                          .pinnedSha1 == hMod.sha1,
              "T38.1 保留禁用模组的固定版本，过期固定和忽略并存时只移除固定并写回");
        if (!ready || !inMods()) {
            restoreSettings();
            return;
        }
        const auto available = [&](bool offered) {
            if (!inMods()) return false;
            auto *state = mods->stateButtonAt(InstanceFilesPage::StateFilter::Update);
            auto *button = selectModsForUpdate(mods, {modJar});
            return state && state->isHidden() == !offered &&
                   state->text() == InstanceFilesPage::stateFilterButtonText(
                       InstanceFilesPage::StateFilter::Update, offered ? 1 : 0) &&
                   button && button->isEnabled() == offered;
        };
        auto *disabled = selectModsForUpdate(mods, {disabledJar});
        check(mods->list()->count() == 2 && disabled && !disabled->isEnabled() && available(true),
              "T38.2 相同内容的禁用文件仍可见，只有启用的模组能更新");
        emit mods->ignoreUpdateRequested(modJar, true);
        check(policyEntry().ignoreVersionId == targetVersionId && available(false),
              "T38.3 忽略目标版本后保存其版本 ID，并从可更新项中移除");
        emit mods->ignoreUpdateRequested(modJar, false);
        check(policyEntry().ignoreVersionId.isEmpty() && available(true),
              "T38.3 取消忽略后恢复更新");
        emit mods->pinUpdateRequested(modJar, true);
        check(policyEntry().pinnedSha1 == hMod.sha1 && available(false) &&
                  readBytesAt(modJar) == originalBytes && snapshotFiles() == 0,
              "T38.3 固定当前文件的 SHA-1 后禁用批量更新，不改文件也不建回滚点");
        emit mods->pinUpdateRequested(modJar, false);
        check(policyEntry().pinnedSha1.isEmpty() && available(true), "T38.3 取消固定后恢复更新");

        const auto update = [&] {
            auto *button = selectModsForUpdate(mods, {modJar});
            check(button && button->isEnabled(), "T38.4 选中目标文件后批量更新可用");
            if (button) button->click();
        };
        const QString jsonPath = AppPaths::versionJsonPath(idV);
        const auto original = readBytesAt(jsonPath);
        auto json = QJsonDocument::fromJson(original).object();
        json.insert(QStringLiteral("mainClass"), QStringLiteral("fixture.CustomGame"));
        writeFileAt(jsonPath, QJsonDocument(json).toJson());
        PromptAnswerer risk({1});
        risk.start();
        update();
        risk.stop();
        writeFileAt(jsonPath, original);
        check(risk.answered.size() == 1 && risk.answered.first().title.contains(QStringLiteral("自定义启动配置")) &&
                  inMods() && snapshotFiles() == 0 && readBytesAt(modJar) == originalBytes,
              "T38.4 自定义启动配置先提示兼容风险，取消后不提交");

        QString differences;
        PromptAnswerer cancelReview({1});
        cancelReview.prepareFirstAnswer = [&] {
            auto *text = currentPrompt()->findChild<QPlainTextEdit *>(QStringLiteral("modUpdateDifferenceText"));
            if (text && text->isVisible()) differences = text->toPlainText();
            return true;
        };
        cancelReview.start();
        update();
        cancelReview.stop();
        check(cancelReview.answered.size() == 1 &&
                  cancelReview.answered.first().title == QStringLiteral("模组更新差异") &&
                  differences.contains(QFileInfo(modJar).fileName()) && differences.contains(targetVersionNumber) &&
                  differences.contains(targetFileName) && !differences.contains(QFileInfo(disabledJar).fileName()) &&
                  inMods() && readBytesAt(modJar) == originalBytes && snapshotFiles() == 0,
              "T38.4 差异列出文件、目标版本和目标文件，取消不改原件、不建回滚点", differences);

        const auto external = QByteArrayLiteral("T38-external-change");
        PromptAnswerer stale({0, 0});
        stale.prepareFirstAnswer = [&] {
            if (stale.answered.first().title != QStringLiteral("模组更新差异")) return false;
            writeFileAt(modJar, external);
            return readBytesAt(modJar) == external;
        };
        stale.start();
        update();
        stale.stop();
        check(stale.answered.size() == 2 && stale.answered.last().title == QStringLiteral("更新清单已变化") &&
                  inMods() && readBytesAt(modJar) == external && snapshotFiles() == 0 &&
                  countOccurrences(api.requests, QStringLiteral("/nope-38.jar")) == 0,
              "T38.4 确认期间文件被修改后拒绝旧计划，保留外部修改且未下载");
        writeFileAt(modJar, originalBytes);

        // 已确认的更新在共享下载器后等待。保留项和目标也必须仍与预览一致。
        const auto staleQueue = [&](const auto &change, const QString &what) {
            if (!activity) {
                check(false, what);
                return;
            }
            const auto requestsBefore = countOccurrences(api.requests, QStringLiteral("/nope-38.jar"));
            w.seedDownloadInFlightForTest(true);
            PromptAnswerer queued({0});
            queued.start();
            update();
            auto *tasks = activity->tasks();
            auto id = Tasks::invalidTaskId();
            for (const auto &task : tasks->active())
                if (task.targetId == idV && task.state == Tasks::TaskState::Queued &&
                    task.kind == Tasks::TaskKind::Download) id = task.id;
            change();
            w.seedDownloadInFlightForTest(false);
            activity->startReady();
            const bool rejected = id != Tasks::invalidTaskId() &&
                pumpUntil([&] { return tasks->snapshot(id).state == Tasks::TaskState::Failed; }, 3000);
            queued.stop();
            const auto reason = tasks->snapshot(id).errorSummary;
            check(rejected && reason.contains(QStringLiteral("请重新检查更新")) && queued.answered.size() == 1 &&
                      readBytesAt(modJar) == originalBytes && snapshotFiles() == 0 &&
                      countOccurrences(api.requests, QStringLiteral("/nope-38.jar")) == requestsBefore, what, reason);
        };
        staleQueue([&] {
            makeVersionMeta(versionsDir, idV, QByteArrayLiteral(R"({"loaderName":"NeoForge","loaderVersion":"0.15.11"})"));
        }, QStringLiteral("T38.4 排队期间切换加载器，原更新不下载、不建回滚点"));
        makeVersionMeta(versionsDir, idV, originalMeta);
        staleQueue([&] {
            makeVersionMeta(versionsDir, idV, QByteArrayLiteral(R"({"loaderName":"Fabric","loaderVersion":"0.15.11","realVersion":"1.20.4"})"));
        }, QStringLiteral("T38.4 排队期间切换游戏版本，原更新不下载、不建回滚点"));
        makeVersionMeta(versionsDir, idV, originalMeta);
        staleQueue([&] {
            makeVersionMeta(versionsDir, idV, QByteArrayLiteral(R"({"loaderName":"Fabric","loaderVersion":"0.15.11","realVersion":"1.21.4"})"));
        }, QStringLiteral("T38.4 排队期间切换到清单已收录的游戏版本，原更新不下载、不建回滚点"));
        makeVersionMeta(versionsDir, idV, originalMeta);
        staleQueue([&] {
            makeVersionMeta(versionsDir, idV, QByteArrayLiteral(R"({"loaderName":"Fabric","loaderVersion":"0.15.12"})"));
        }, QStringLiteral("T38.4 排队期间只改变加载器版本，原更新不下载、不建回滚点"));
        makeVersionMeta(versionsDir, idV, originalMeta);
        const auto retained = dirV + QStringLiteral("/mods/retained.jar");
        check(writeFileAt(retained, QByteArrayLiteral("T38-retained")), "T38.4 准备保留模组");
        staleQueue([&] {
            check(QFile::rename(retained, retained + QStringLiteral(".disabled")), "T38.4 禁用保留模组");
        }, QStringLiteral("T38.4 排队期间禁用未选中的模组，原更新不下载、不建回滚点"));

        PromptAnswerer failure({0, 0});
        failure.start();
        update();
        const auto *toast = w.findChild<QWidget *>(QStringLiteral("startNoticeToast"));
        check(toast && toast->accessibleName().startsWith(QStringLiteral("已开始更新「")),
              "T38.4 更新开始时给出提示（#168）");
        pumpUntil([&] { return failure.answered.size() >= 2; }, 30000);
        failure.stop();
        const auto reported = failure.answered.value(1);
        check(failure.answered.size() == 2 && failure.answered.first().title == QStringLiteral("模组更新差异") &&
                  reported.title == QStringLiteral("部分更新文件未能替换") &&
                  reported.text.contains(QFileInfo(modJar).fileName() + QStringLiteral("：替换失败")) &&
                  countOccurrences(api.requests, QStringLiteral("/nope-38.jar")) > 0 && inMods(),
              "T38.4 404 后逐文件报告替换失败，留在模组页", reported.text);
        check(updatePaused && updateResumed && originalWhilePaused,
              "T38.4 文件批次归原任务所有，暂停保留原件，继续后沿原任务收尾",
              pauseObservations.join(QStringLiteral(" / ")));
        bool retryBlocked = false;
        if (activity) {
            for (const auto &task : activity->tasks()->finished()) {
                if (task.targetId == idV && task.state == Tasks::TaskState::Failed &&
                    task.title.contains(QStringLiteral("更新")))
                    retryBlocked = !task.capabilities.canRetry && !task.capabilities.canRecover;
            }
        }
        check(retryBlocked, "T38.4 失败后不提供绕过模组预检和还原点的通用重试或恢复");
        check(snapshotFiles() == 1 && readBytesAt(modJar) == originalBytes &&
                  readBytesAt(disabledJar) == originalBytes &&
                  !QFile::exists(dirV + QStringLiteral("/mods/禁用模组.jar")),
              "T38.4 失败保留原文件和更新前的回滚点，禁用文件未被改写或启用");

        // 模拟目标版本已写入，摘要与下载接口中给出的文件一致。
        writeFileAt(modJar, QByteArrayLiteral("abc"));
        if (page) page->showPage(QStringLiteral("timeline"));
        check(inHistory() && undo && undo->isVisible() && undo->isEnabled() &&
                  !history->findItems(QStringLiteral("可撤销"), Qt::MatchContains).isEmpty(),
              "T38.5 在历史记录看到还原点，可直接撤销");
        if (inHistory() && undo && undo->isEnabled() && undo->isVisible()) {
            QString paths;
            PromptAnswerer cancelUndo({1});
            cancelUndo.prepareFirstAnswer = [&] {
                auto *text = currentPrompt()->findChild<QPlainTextEdit *>(QStringLiteral("modUndoDifferenceText"));
                if (text && text->isVisible()) paths = QDir::fromNativeSeparators(text->toPlainText());
                return true;
            };
            cancelUndo.start();
            undo->click();
            cancelUndo.stop();
            const auto prompt = cancelUndo.answered.value(0);
            check(cancelUndo.answered.size() == 1 && prompt.title == QStringLiteral("撤销上一次更新") &&
                      prompt.buttons == QStringList{QStringLiteral("撤销"), QStringLiteral("取消")} &&
                      prompt.defaultButton == 1 && paths.contains(policyKey) && inHistory() &&
                      snapshotFiles() == 1 && readBytesAt(modJar) == QByteArrayLiteral("abc"),
                  "T38.5 撤销默认取消，展示完整文件路径，取消后保留回滚点和文件", paths);
            PromptAnswerer confirm({0});
            confirm.start();
            if (undo) undo->click();
            confirm.stop();
            const bool refreshed = pumpUntil([&] {
                return inHistory() && undo && undo->isHidden() &&
                       history->findItems(QStringLiteral("可撤销"), Qt::MatchContains).isEmpty() &&
                       !history->findItems(QStringLiteral("撤销「"), Qt::MatchContains).isEmpty();
            }, 5000);
            check(confirm.answered.size() == 1 && confirm.answered.first().title == QStringLiteral("撤销上一次更新") &&
                      refreshed,
                  "T38.5 撤销后原地刷新历史，显示独立事件并收起入口");
        }
        check(readBytesAt(modJar) == originalBytes && snapshotFiles() == 0 &&
                  !QFileInfo::exists(UpdateRollback::snapshotDir(idV)),
              "T38.5 确认后恢复原文件并用掉回滚点");
        bool undoRecorded = false;
        if (activity) {
            for (const auto &task : activity->tasks()->finished()) {
                if (task.targetId == idV && task.title.startsWith(QStringLiteral("撤销「")) &&
                    task.state == Tasks::TaskState::Succeeded && task.detail.contains(QFileInfo(modJar).fileName()))
                    undoRecorded = true;
            }
        }
        check(undoRecorded, "T38.5 撤销成功后记录所属实例、任务状态和文件");
        check(UpdatePolicy::entryOf(UpdatePolicy::load(UpdatePolicy::storePath()), idV, disabledKey)
                  .pinnedSha1 == hMod.sha1, "T38.5 撤销不清除未参与检查的模组的固定版本");
        check(waitForIconLookup(w), "T38.5 上一窗口的文件图标反查已结束");
        overlay->closeOverlay();
    }

    // 重开启动器，不进模组页也能从历史记录直接确认撤销。
    {
        const auto saved = UpdateRollback::create(dirV, idV, {QStringLiteral("mods/测试模组.jar")});
        check(saved.fileCount() == 1, "T38.6 为离线撤销准备回滚点");
        auto policy = UpdatePolicy::load(UpdatePolicy::storePath());
        const auto untouched = QStringLiteral("mods/untouched.jar");
        UpdatePolicy::setPinned(policy, idV, untouched, hMod.sha1);
        check(UpdatePolicy::save(policy, UpdatePolicy::storePath()), "T38.6 保留另一模组的固定版本");
        FakeLookupApi offline;
        check(offline.start(), "T38.6 用独立的回环接口区分上个窗口的迟到请求");
        sandbox.setValue(QStringLiteral("Launcher/ModrinthApiBase"), offline.modrinthBase());
        sandbox.setValue(QStringLiteral("Launcher/CurseForgeApiBase"), offline.curseForgeBase());
        sandbox.sync();
        const auto logStart = messagesSnapshot().size();
        MainWindow reopened;
        reopened.show();
        QApplication::processEvents();
        bool retainedFailure = false;
        const QString laterTitle = QStringLiteral("fixture-later-download");
        if (auto *reloaded = reopened.findChild<ActivityCenterController *>()) {
            for (const auto &task : reloaded->tasks()->finished()) {
                if (task.targetId == idV && task.title.contains(QStringLiteral("更新")) &&
                    task.state == Tasks::TaskState::Failed)
                    retainedFailure = !task.capabilities.canRetry && !task.capabilities.canRecover;
            }
            // 模拟清理任务记录后重启，同实例的新下载拿到了旧还原点的编号。
            const auto later = reloaded->tasks()->begin(Tasks::TaskKind::Download, laterTitle, idV);
            auto older = saved;
            older.taskId = later;
            older.createdAt = reloaded->tasks()->snapshot(later).startedAt.addSecs(-1);
            reloaded->tasks()->succeed(later);
            if (older.isValid())
                writeFileAt(QDir(older.dir).filePath(UpdateRollback::manifestName()), UpdateRollback::manifestToJson(older));
            check(UpdateRollback::read(idV).taskId == later, "T38.6 模拟还原点与后续下载编号相同");
        }
        check(retainedFailure, "T38.6 重开后失败的更新仍不可作为普通下载重放");
        auto *host = reopened.ui()->overlay();
        QMetaObject::invokeMethod(&reopened, "openInstanceSettings", Qt::DirectConnection,
                                  Q_ARG(QString, idV), Q_ARG(QString, QStringLiteral("timeline")));
        QPointer<QPushButton> undo = host->findChild<QPushButton *>(InstanceSettingsDialog::undoUpdateButtonName());
        const bool ready = pumpUntil([&] { return undo && undo->isVisible() && undo->isEnabled(); }, 5000);
        check(ready, "T38.6 离线重开后从历史记录直接撤销");
        QPointer<QListWidget> history = host->findChild<QListWidget *>(QStringLiteral("instanceHistoryList"));
        check(history && !history->findItems(QStringLiteral("可撤销"), Qt::MatchContains).isEmpty() &&
                  !history->findItems(QStringLiteral("撤销「"), Qt::MatchContains).isEmpty(),
              "T38.6 撤销事件和新还原点在历史记录里分别保留");
        if (history) {
            const auto later = history->findItems(laterTitle, Qt::MatchContains);
            const auto points = history->findItems(QStringLiteral("可撤销"), Qt::MatchContains);
            check(later.size() == 1 && points.size() == 1 &&
                      points.first()->data(Qt::UserRole).toString().startsWith(QStringLiteral("point-")),
                  "T38.6 早于新任务的还原点单独显示，未挂到复用编号的下载上");
        }
        if (ready) {
            PromptAnswerer confirm({0});
            confirm.start();
            undo->click();
            confirm.stop();
            pumpUntil([&] { return undo && undo->isHidden(); }, 5000);
            check(waitForIconLookup(reopened), "T38.6 历史页没有遗留图标查询");
            const auto requests = offline.requests;
            const auto logs = messagesSnapshot().mid(logStart);
            check(confirm.answered.size() == 1 && confirm.answered.first().title == QStringLiteral("撤销上一次更新") &&
                      confirm.answered.first().defaultButton == 1 && undo && undo->isHidden() &&
                      history && history->isVisible() && currentPageOverlay() == host &&
                      requests.isEmpty() && countOccurrences(logs, QStringLiteral("正在读取「")) == 0 &&
                      countOccurrences(logs, QStringLiteral("正在检查「")) == 0 &&
                      !QFileInfo::exists(UpdateRollback::snapshotDir(idV)) && readBytesAt(modJar) == originalBytes &&
                      UpdatePolicy::entryOf(UpdatePolicy::load(UpdatePolicy::storePath()), idV, untouched)
                              .pinnedSha1 == hMod.sha1,
                  "T38.6 未检查更新也可撤销，入口收起且另一模组的固定版本仍保留",
                  (requests + logs.filter(QStringLiteral("正在"))).join(QLatin1Char('\n')));
        }
        host->closeOverlay();
    }
    restoreSettings();
    check(AppPaths::minecraftDir() == originalDir, "T38.9 数据根目录换回来了");
}

