#include "Support.hpp"
#include "controllers/InstanceUpdateCheckController.hpp"
#include <functional>
void runUpdateCheckSourceFallbackTests() {
    const QString originalDir = AppPaths::minecraftDir();
    QTemporaryDir root;
    check(root.isValid(), "T32.0 临时数据根目录建出来了");
    if (!root.isValid()) {
        return;
    }

    FakeLookupApi api;
    check(api.start(), "T32.0 假接口服务器起来了");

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

    // 报得出游戏版本号和加载器的实例（和 T28 同一个手法、同一个理由）。
    const QString idV = QStringLiteral("1.20.1");
    const QDir versionsDir(root.path() + QStringLiteral("/versions"));
    makeInstalledVersion(versionsDir, idV);
    makeVersionMeta(versionsDir, idV,
                    QByteArrayLiteral("{\"loaderName\":\"Fabric\",\"loaderVersion\":\"0.15.11\"}"));
    const QString dirV = AppPaths::versionDir(idV);

    // #349 用的那个实例：目录名不是版本号，meta 里也没写 `clientVersion` / `loaderName`
    // ⇒ `dependencyTargetFor()` 两格都是空的。它必须**一条更新检查请求都不发**。
    const QString unknownId = QStringLiteral("本地实例");
    makeInstalledVersion(versionsDir, unknownId);
    makeVersionMeta(versionsDir, unknownId, QByteArrayLiteral("{}"));
    const QString unknownJar =
        AppPaths::versionDir(unknownId) + QStringLiteral("/mods/认不出目标的模组.jar");
    writeFileAt(unknownJar, QByteArrayLiteral("T32-UNKNOWN-TARGET-MOD"));

    const QString dualJar = dirV + QStringLiteral("/mods/双认模组.jar");
    const QString cfOnlyJar = dirV + QStringLiteral("/mods/只有CF认得的模组.jar");
    writeFileAt(dualJar, QByteArrayLiteral("T32-DUAL-SOURCE-MOD"));
    writeFileAt(cfOnlyJar, QByteArrayLiteral("T32-CURSEFORGE-ONLY-MOD"));

    ModpackExport::FileHashes hDual;
    ModpackExport::FileHashes hOnly;
    QString hashError;
    const bool hashed = ModpackExport::hashFile(dualJar, true, &hDual, &hashError) &&
                        ModpackExport::hashFile(cfOnlyJar, true, &hOnly, &hashError) &&
                        hDual.fingerprintOk && hOnly.fingerprintOk;
    check(hashed, "T32.0 两个文件的 sha1 + 指纹都算出来了（走产品自己那份实现）", hashError);
    if (!hashed) {
        restoreSettings();
        return;
    }

    const QString dualProject = QStringLiteral("DUALMOD");
    const QString dualTitle = QStringLiteral("双认模组");
    const QString cfOnlyTitle = QStringLiteral("只有CF认得的模组");
    const int dualModId = 9001;
    const int cfOnlyModId = 9002;

    // ① Modrinth 反查：**只映射两家都认得出的那一个**（第二个压根不在这一家的表里 ——
    // 那正是"只有 CurseForge 认得出"的样子）。
    api.modrinthReply = QByteArrayLiteral("{\"") + hDual.sha1.toUtf8() +
                        QByteArrayLiteral("\":{\"project_id\":\"") + dualProject.toUtf8() +
                        QByteArrayLiteral("\",\"version_number\":\"1.0\",\"files\":[{\"hashes\":{"
                                          "\"sha1\":\"") +
                        hDual.sha1.toUtf8() +
                        QByteArrayLiteral("\",\"sha512\":\"cafe\"},\"url\":\"https://cdn."
                                          "modrinth.com/data/dual.jar\",\"filename\":"
                                          "\"双认模组.jar\",\"size\":10}]}}");
    api.modrinthProjectsReply =
        QByteArrayLiteral("[{\"id\":\"") + dualProject.toUtf8() +
        QByteArrayLiteral("\",\"title\":\"") + dualTitle.toUtf8() +
        QByteArrayLiteral("\",\"slug\":\"dual\",\"description\":\"两家都有的模组\","
                          "\"game_versions\":[\"1.20.1\"],\"loaders\":[\"fabric\"]}]");
    // 批量那一发**什么都不答**（一个空对象）—— 这就是"这个哈希在 Modrinth 的表里没有"
    // （或者它在这个游戏版本+加载器下没有版本）。这一条正是 T32 的正题：这一拨必须
    // **退回问 CurseForge**，而不是把这一条判成"说不清"了事。
    api.modrinthVersionFilesUpdateReply = QByteArrayLiteral("{}");
    // 把批量那一发压后 400 毫秒 ⇒ 只有 CurseForge 认得的那一个**先答**，于是这一趟
    // 走到过"单发那一拨先回来、而批量还押着"那一态（见 `modrinthVersionFilesUpdateDelayMs`
    // 那段）。收尾判据漏了 `pendingBatchKeys` 的话，报告里就只剩那一条。
    api.modrinthVersionFilesUpdateDelayMs = 400;
    // ② CurseForge 指纹：**两个文件都在**（第一个是那个"两家都认得出"的）。
    api.curseForgeReply =
        QByteArrayLiteral("{\"data\":{\"exactMatches\":["
                          "{\"id\":11,\"file\":{\"id\":11,\"modId\":") +
        QByteArray::number(dualModId) +
        QByteArrayLiteral(",\"displayName\":\"dual\",\"fileName\":\"双认模组.jar\","
                          "\"fileFingerprint\":") +
        QByteArray::number(hDual.fingerprint) +
        QByteArrayLiteral(",\"fileLength\":10,\"isAvailable\":true,\"downloadUrl\":null,"
                          "\"hashes\":[]}},"
                          "{\"id\":22,\"file\":{\"id\":22,\"modId\":") +
        QByteArray::number(cfOnlyModId) +
        QByteArrayLiteral(",\"displayName\":\"cfonly\",\"fileName\":\"只有CF认得的模组.jar\","
                          "\"fileFingerprint\":") +
        QByteArray::number(hOnly.fingerprint) +
        QByteArrayLiteral(",\"fileLength\":10,\"isAvailable\":true,\"downloadUrl\":null,"
                          "\"hashes\":[]}}],"
                          "\"unmatchedFingerprints\":[]}}");
    api.curseForgeModsReply =
        QByteArrayLiteral("{\"data\":[{\"id\":") + QByteArray::number(dualModId) +
        QByteArrayLiteral(",\"name\":\"") + dualTitle.toUtf8() +
        QByteArrayLiteral("\",\"slug\":\"dual\",\"summary\":\"两家都有的模组\","
                          "\"logo\":{\"thumbnailUrl\":\"https://media.forgecdn.net/t.png\","
                          "\"url\":\"https://media.forgecdn.net/u.png\"}},"
                          "{\"id\":") +
        QByteArray::number(cfOnlyModId) + QByteArrayLiteral(",\"name\":\"") +
        cfOnlyTitle.toUtf8() +
        QByteArrayLiteral("\",\"slug\":\"cfonly\",\"summary\":\"只有这一家认得\","
                          "\"logo\":{\"thumbnailUrl\":\"https://media.forgecdn.net/t2.png\","
                          "\"url\":\"https://media.forgecdn.net/u2.png\"}}]}");
    // ③ 两家各自的版本列表（退回那一发问的就是它）。
    // · 9001（那个双认的）：**两条** —— 最新那条的文件不是盘上这一份，第二条才正好是
    // ⇒ 判得出"有新版本"（只有一条的话判出来是"说不清"，而屏幕上和坏了一个样）。
    // · 9002（只有 CF 认得的）：**一条，就是盘上这一份** ⇒ "已是最新"。
    // （存成一份：后面第 ③ 段「部分资源没查成」要再用这份完整列表。）
    const QByteArray dualVersionList =
        QByteArrayLiteral("{\"data\":[{\"id\":90011,\"displayName\":\"2.0 for Fabric 1.20.1\","
                          "\"fileName\":\"双认模组-2.0.jar\",\"fileDate\":\"2026-09-01T00:00:00Z\","
                          "\"releaseType\":1,\"downloadCount\":100,"
                          "\"gameVersions\":[\"1.20.1\",\"Fabric\"],\"fileLength\":10,"
                          "\"hashes\":[{\"algo\":1,\"value\":"
                          "\"2222222222222222222222222222222222222222\"}],"
                          "\"downloadUrl\":\"https://edge.forgecdn.net/files/dual-2.0.jar\"},"
                          "{\"id\":90010,\"displayName\":\"1.0 for Fabric 1.20.1\","
                          "\"fileName\":\"双认模组.jar\",\"fileDate\":\"2025-01-01T00:00:00Z\","
                          "\"releaseType\":1,\"downloadCount\":10,"
                          "\"gameVersions\":[\"1.20.1\",\"Fabric\"],\"fileLength\":10,"
                          "\"hashes\":[{\"algo\":1,\"value\":\"") +
            hDual.sha1.toUtf8() +
            QByteArrayLiteral("\"}],"
                              "\"downloadUrl\":\"https://edge.forgecdn.net/files/dual-1.0.jar\"}]}");
    api.curseForgeVersionListByMod.insert(QString::number(dualModId), dualVersionList);
    api.curseForgeVersionListByMod.insert(
        QString::number(cfOnlyModId),
        QByteArrayLiteral("{\"data\":[{\"id\":90021,\"displayName\":\"1.0 for Fabric 1.20.1\","
                          "\"fileName\":\"只有CF认得的模组.jar\","
                          "\"fileDate\":\"2025-06-01T00:00:00Z\",\"releaseType\":1,"
                          "\"downloadCount\":5,\"gameVersions\":[\"1.20.1\",\"Fabric\"],"
                          "\"fileLength\":10,\"hashes\":[{\"algo\":1,\"value\":\"") +
            hOnly.sha1.toUtf8() + QByteArrayLiteral("\"}],"
                                                     "\"downloadUrl\":\"https://edge.forgecdn."
                                                     "net/files/cfonly-1.0.jar\"}]}"));

    resetAccountFixture();
    const QString accountName = QStringLiteral("T32User");
    QString offlineError;
    check(AccountStore::addOffline(accountName, &offlineError),
          "T32.0 建一个离线账号并设成当前身份（这一节一个外网请求都不发）", offlineError);

    {
        MainWindow w;
        w.show();
        QApplication::processEvents();
        OverlayHost *overlay = w.ui() != nullptr ? w.ui()->overlay() : nullptr;
        check(overlay != nullptr, "T32.1 覆盖层拿得到（那一页开在它上面）");
        if (overlay == nullptr) {
            restoreSettings();
            return;
        }

        // 点完按钮**马上收掉实例设置那一页**：新页只能在覆盖层空着的时候开，而"让位"
        // 要等这一页自己的嵌套循环退出去才生效（理由逐字写在 T28 那一节里）。
        PageCloser closer;
        closer.setOnlyTitle(UpdateCenterPage::windowTitle());
        closer.start();
        QTimer::singleShot(0, [&] {
            OverlayHost *host = currentPageOverlay();
            auto *page = host != nullptr ? host->findChild<InstanceSettingsDialog *>() : nullptr;
            if (page == nullptr) {
                return;
            }
            page->showPage(QStringLiteral("mod"));
            auto *mods = page->filesPage(QStringLiteral("mod"));
            check(pumpUntil([mods] { return mods && mods->updateChecked(); }, 20000),
                  "background update check finishes without navigation");
            check(currentPageOverlay() == host && host->findChild<InstanceSettingsDialog *>(),
                  "background result preserves the active instance page");
            QMetaObject::invokeMethod(page, "updateCenterRequested", Qt::DirectConnection);

            if (auto *back =
                    host->findChild<QPushButton *>(OverlayHost::overlayBackButtonName())) {
                back->click();
            } else {
                host->closeOverlay();
            }
        });
        QMetaObject::invokeMethod(&w, "openInstanceSettings", Qt::DirectConnection,
                                  Q_ARG(QString, idV));
        QApplication::processEvents();
        // 这一层空着 ⇒ 那一趟结果回来时自己开出「更新中心」，`closer` 记一条再收掉它。
        pumpUntil([&closer] { return !closer.seen.isEmpty(); }, 20000);
        closer.stop();
        pumpUntil([] { return currentOverlay() == nullptr; }, 8000);

        // 发出去的那几发（请求行里"含"这个串的有几发）。
        const auto countMatching = [&api](const QString &needle) {
            int n = 0;
            for (const QString &line : api.requests) {
                if (line.contains(needle)) {
                    ++n;
                }
            }
            return n;
        };

        check(closer.seen.size() == 1,
              "T32.1 那一趟真的跑完了、而且**只开了一页**（结论现在是开成一整页，不再弹一段字）",
              QStringLiteral("开了 %1 页").arg(closer.seen.size()));
        const PageCloser::Seen seen = closer.seen.isEmpty() ? PageCloser::Seen() : closer.seen.first();
        check(seen.title == UpdateCenterPage::windowTitle(),
              "T32.1 开出来的那一页就是「更新中心」（页眉上那行字）", seen.title);
        check(seen.updateCenterSummary.contains(ModDependencies::updateSummaryText(2, 1)),
              "★★ T32.2 顶上那句说的是「检查了 **2** 个资源，1 个有新版本」—— 盘上就是两个文件"
              "（那个双认的在两家各留了一条记录，否则这里会写成 3、而名单里同一行出现两次）",
              seen.updateCenterSummary);
        // 这一条是这一节的正题：**一条都不能是「说不清」**。退回问 CurseForge 那一发
        // 要是没发出去（或者发出去没接上），那个双认的文件那一行就只剩"说不清"。
        const QString unknownText = MainWindowUI::updateCenterRowStateText(2, 0, QString());
        check(!seen.updateCenterRowStates.contains(unknownText),
              "★★ T32.2 名单里**一条「说不清」都没有** —— 那一条已经在 CurseForge 那边"
              "问出口了（批量那一发对它一个答案都没给，全靠退回那一发兜住）",
              seen.updateCenterRowStates.join(QStringLiteral(" / ")));
        // 行数 = 2（每一条一行）。多于 2 = 同一个文件出了两行。
        check(seen.updateCenterRowNames.size() == 2,
              "★★ T32.2 名单正好两行（一个文件一行 —— 同一个模组出两行的话用户会以为盘上"
              "有两个一样的模组）",
              QStringLiteral("%1 行").arg(seen.updateCenterRowNames.size()));
        check(seen.updateCenterRowNames.count(dualTitle) == 1,
              "★★ T32.2 那个两家都认得出的模组在名单里**只出现一次**",
              QStringLiteral("%1 次").arg(seen.updateCenterRowNames.count(dualTitle)));
        check(seen.updateCenterRowNames.contains(dualTitle) &&
                  seen.updateCenterRowNames.contains(cfOnlyTitle),
              "★★ T32.2 两行写的是**名字**（不是文件名）：双认的和只有 CF 认得的那两个都在"
              "（名字取不到时才退回文件名）",
              seen.updateCenterRowNames.join(QStringLiteral(" / ")));
        // 状态那一格：双认的那条「可更新到 …」（答它的是 CurseForge 那一发）、只有 CF 认得
        // 的那条「已是最新（…）」。
        check(seen.updateCenterRowStates.size() == 2 &&
                  seen.updateCenterRowStates.at(0).startsWith(QStringLiteral("可更新到")) &&
                  seen.updateCenterRowStates.at(1).startsWith(QStringLiteral("已是最新")),
              "★★ T32.2 两行分别判出了结论：双认的「可更新到 X」（答它的是 CurseForge 那一发）、"
              "只有 CF 认得的「已是最新」",
              seen.updateCenterRowStates.join(QStringLiteral(" / ")));
        // 两组那一节：**组头自己带条数**，而且是"能动手的那一组在上面"。
        check(seen.updateCenterGroupTitles.size() == 2 &&
                  seen.updateCenterGroupTitles.at(0) ==
                      MainWindowUI::updateCenterOutdatedGroupTitleText(1) &&
                  seen.updateCenterGroupTitles.at(1) ==
                      MainWindowUI::updateCenterRestGroupTitleText(1),
              "★★ T32.2 两组都摆着、条数各是 1，而且**能动手的那一组在上面**",
              seen.updateCenterGroupTitles.join(QStringLiteral(" / ")));

        // ---------- 那几发请求本身 ----------
        check(countMatching(QStringLiteral("/version_files/update")) == 1,
              "★★ T32.3 那个双认的文件走的是**批量那一发**（Modrinth 那一拨一个文件只问一家）",
              QStringLiteral("%1 发").arg(countMatching(QStringLiteral("/version_files/update"))));
        check(countMatching(QStringLiteral("/project/DUALMOD/version")) == 0,
              "★★ T32.3 而它**没有**再被单独问一遍 Modrinth 的版本列表"
              "（同一件事问两家 = 请求数翻倍，那正是真机上撞 429 的那条路）",
              QStringLiteral("%1 发")
                  .arg(countMatching(QStringLiteral("/project/DUALMOD/version"))));
        check(countMatching(QStringLiteral("/mods/9001/files")) == 1,
              "★★ T32.3 批量那一发没答它 ⇒ **退回问 CurseForge 的版本列表**（那一发真的"
              "发出去了，而且只有一发）",
              QStringLiteral("%1 发").arg(countMatching(QStringLiteral("/mods/9001/files"))));
        check(countMatching(QStringLiteral("/mods/9002/files")) == 1,
              "T32.3 只有 CurseForge 认得的那一个也问了它这一家（一个文件至少被问过一次）",
              QStringLiteral("%1 发").arg(countMatching(QStringLiteral("/mods/9002/files"))));
        // 批量那一发的正文里带的是那个双认文件的 sha1（带错了 = 那一发白问）。
        QByteArray batchBody;
        for (int i = 0; i < api.requests.size(); ++i) {
            if (api.requests.at(i).contains(QStringLiteral("/version_files/update"))) {
                batchBody = api.bodies.value(i);
            }
        }
        check(batchBody.contains(hDual.sha1.toUtf8()) &&
                  !batchBody.contains(hOnly.sha1.toUtf8()),
              "★★ T32.3 批量那一发的正文里只有那个双认文件的 sha1"
              "（只有 CurseForge 认得的那个压根不该进这一发 —— 它连项目号都没有）",
              QString::fromUtf8(batchBody));
    }

    {
        api.modrinthVersionFilesUpdateReply = QByteArrayLiteral("{}");
        api.curseForgeVersionListByMod[QString::number(dualModId)] = QByteArrayLiteral("{\"data\":[]}");
        api.curseForgeVersionListByMod[QString::number(cfOnlyModId)] = QByteArrayLiteral("{\"data\":[]}");
        MainWindow w;
        w.show();
        QApplication::processEvents();
        auto *activity = w.findChild<ActivityCenterController *>();
        activity->tasks()->clearFinished();
        InstanceUpdateCheckController *controller = nullptr;
        for (auto *child : w.children())
            if (auto *candidate = dynamic_cast<InstanceUpdateCheckController *>(child)) controller = candidate;
        QTimer::singleShot(0, [&] {
            auto *host = currentPageOverlay();
            auto *page = host ? host->findChild<InstanceSettingsDialog *>() : nullptr;
            if (!page || !controller) return;
            page->showPage(QStringLiteral("mod"));
            auto *mods = page->filesPage(QStringLiteral("mod"));
            check(activity->tasks()->finished().isEmpty(), "no partial update notification before checking finishes");
            check(pumpUntil([&] { return mods->updateChecked() && !controller->findChild<QThread *>(); }, 20000),
                  "all failed resource checks finish before notification");
            const auto records = activity->tasks()->finished();
            check(records.size() == 1 && records.first().errorSummary.startsWith(QStringLiteral("更新检查结果可能不完整"))
                  && records.first().errorSummary.contains(dualTitle) && records.first().errorSummary.contains(cfOnlyTitle),
                  "multiple unknown resources produce one incomplete-result report with per-resource details");
            QMetaObject::invokeMethod(page, "checkUpdatesRequested", Qt::DirectConnection);
            check(pumpUntil([&] { return !controller->findChild<QThread *>(); }, 20000), "repeated background check completes");
            check(activity->tasks()->finished().size() == 1, "identical incomplete results are not repeatedly notified");
            host->closeOverlay();
        });
        QMetaObject::invokeMethod(&w, "openInstanceSettings", Qt::DirectConnection, Q_ARG(QString, idV));
        QApplication::processEvents();
    }

    // ---------- ③ 部分资源没能检查：任务记「完成」，详情里列出没查成的那条 ----------
    //
    // 判据是任务**完成**还是**失败**：以前只要有任何一条没查成，任务中心里就挂一条红色的
    // 「更新检查结果可能不完整」—— 整合包里几个被作者改过的 jar 每次进模组页都再红一次
    // （#175）。现在：查成了一些、个别没查成 ⇒ 完成，详情写摘要（多一句「K 个资源未能
    // 检查」）+ 没查成的那几条；一条都没查成才是失败（第 ② 段那一种）。
    {
        // 那个双认的照旧判得出「有新版本」（批量不答 ⇒ 退回问 CurseForge，列表是全的）；
        // 只有 CurseForge 认得的那一个**取不到版本列表** ⇒ 这一条没查成。
        api.modrinthVersionFilesUpdateDelayMs = 0;
        api.modrinthVersionFilesUpdateReply = QByteArrayLiteral("{}");
        api.curseForgeVersionListByMod[QString::number(dualModId)] = dualVersionList;
        api.curseForgeVersionListByMod[QString::number(cfOnlyModId)] = QByteArrayLiteral("{\"data\":[]}");
        MainWindow w;
        w.show();
        QApplication::processEvents();
        auto *activity = w.findChild<ActivityCenterController *>();
        activity->tasks()->clearFinished();
        InstanceUpdateCheckController *controller = nullptr;
        for (auto *child : w.children())
            if (auto *candidate = dynamic_cast<InstanceUpdateCheckController *>(child)) controller = candidate;
        QTimer::singleShot(0, [&] {
            auto *host = currentPageOverlay();
            auto *page = host ? host->findChild<InstanceSettingsDialog *>() : nullptr;
            if (!page || !controller) return;
            page->showPage(QStringLiteral("mod"));
            auto *mods = page->filesPage(QStringLiteral("mod"));
            check(pumpUntil([&] { return mods->updateChecked() && !controller->findChild<QThread *>(); }, 20000),
                  "partially unchecked update checks finish before notification");
            const auto records = activity->tasks()->finished();
            const QString detail = records.isEmpty() ? QString() : records.first().detail;
            const bool completed = records.size() == 1 &&
                                   records.first().state == Tasks::TaskState::Succeeded &&
                                   records.first().errorSummary.isEmpty();
            check(completed,
                  "★★ T32.3 一个查成、一个没查成 ⇒ 任务记为**完成**（不挂失败摘要）",
                  QStringLiteral("%1 条任务，状态 %2").arg(records.size()).arg(
                      records.isEmpty() ? -1 : static_cast<int>(records.first().state)));
            check(completed && records.first().kind == Tasks::TaskKind::UpdateCheck &&
                      records.first().title.startsWith(QStringLiteral("模组更新检查 / ")) &&
                      ModDependencies::updateSummaryText(2, 1).contains(QStringLiteral("模组")) &&
                      detail.contains(ModDependencies::updateSummaryText(2, 1)) &&
                      detail.contains(QStringLiteral("1 个模组未能检查。")) &&
                      detail.contains(cfOnlyTitle) && !detail.contains(dualTitle),
                  "★★ T32.3 模组更新检查记为 UpdateCheck 且文案写「模组」，详情 = 摘要 + 没查成的那条",
                  detail);
            // 连发第二次且结果不同（两条都失败）：任务中心里这个实例仍只留最新一条，不叠成两条。
            const Tasks::TaskId firstId = records.isEmpty() ? Tasks::invalidTaskId() : records.first().id;
            api.curseForgeVersionListByMod[QString::number(dualModId)] = QByteArrayLiteral("{\"data\":[]}");
            QMetaObject::invokeMethod(page, "checkUpdatesRequested", Qt::DirectConnection);
            check(pumpUntil([&] { return !controller->findChild<QThread *>(); }, 20000),
                  "T32.3b 第二次不同结果的模组更新检查完成");
            const auto afterSecond = activity->tasks()->finished();
            check(afterSecond.size() == 1 && afterSecond.first().id != firstId &&
                      afterSecond.first().kind == Tasks::TaskKind::UpdateCheck &&
                      afterSecond.first().state == Tasks::TaskState::Failed,
                  "★★ T32.3b 同实例连发两次不同结果的模组更新检查，任务中心只留最新一条",
                  QStringLiteral("count=%1 first=%2 latest=%3 state=%4")
                      .arg(afterSecond.size())
                      .arg(firstId)
                      .arg(afterSecond.isEmpty() ? 0 : afterSecond.first().id)
                      .arg(afterSecond.isEmpty() ? -1 : static_cast<int>(afterSecond.first().state)));
            api.curseForgeVersionListByMod[QString::number(dualModId)] = dualVersionList;
            host->closeOverlay();
        });
        QMetaObject::invokeMethod(&w, "openInstanceSettings", Qt::DirectConnection, Q_ARG(QString, idV));
        QApplication::processEvents();
    }

    // ---------- ④ 只查模组：任何页面发起都一样（#175）----------
    //
    // 盘上多放一个**只有 Modrinth 认得**的资源包。资源包、数据包、光影包都不在检查范围内：
    // 从模组页发起只查 2 个模组；进资源包页**根本不发起**（那一页也没有「可更新」那一档）；
    // 从概览页发起（别处的入口）也只查 `mods/`。
    {
        const QString packZip = dirV + QStringLiteral("/resourcepacks/测试材质包.zip");
        writeFileAt(packZip, QByteArrayLiteral("T32-RESOURCE-PACK"));
        ModpackExport::FileHashes hPack;
        QString packHashError;
        const bool packHashed =
            ModpackExport::hashFile(packZip, true, &hPack, &packHashError) && !hPack.sha1.isEmpty();
        check(packHashed, "T32.4 资源包的 sha1 算出来了", packHashError);
        if (packHashed) {
            const QByteArray packSha = hPack.sha1.toUtf8();
            // Modrinth 的指纹表里**只认那个资源包**（两个模组在这一段里由 CurseForge 认）。
            // 夹具答得出来只说明"真去问的话会有结论"，这一段的断言正好相反：**不该问它**。
            api.modrinthReply =
                QByteArrayLiteral("{\"") + packSha +
                QByteArrayLiteral("\":{\"project_id\":\"TESTPACK\",\"version_number\":\"1.0\","
                                  "\"files\":[{\"hashes\":{\"sha1\":\"") +
                packSha +
                QByteArrayLiteral("\",\"sha512\":\"cafe\"},\"url\":\"https://cdn.modrinth.com/data/"
                                  "pack.zip\",\"filename\":\"测试材质包.zip\",\"size\":10}]}}");
            api.modrinthProjectsReply =
                QByteArrayLiteral("[{\"id\":\"TESTPACK\",\"title\":\"测试材质包\","
                                  "\"slug\":\"testpack\",\"description\":\"#175 用的资源包\","
                                  "\"game_versions\":[\"1.20.1\"],\"loaders\":[\"minecraft\"]}]");
            api.modrinthVersionFilesUpdateReply =
                QByteArrayLiteral("{\"") + packSha +
                QByteArrayLiteral("\":{\"id\":\"PACKV1\",\"version_number\":\"1.0\","
                                  "\"date_published\":\"2025-01-01T00:00:00Z\","
                                  "\"game_versions\":[\"1.20.1\"],\"loaders\":[\"minecraft\"],"
                                  "\"files\":[{\"hashes\":{\"sha1\":\"") +
                packSha +
                QByteArrayLiteral("\",\"sha512\":\"cafe\"},\"url\":\"https://cdn.modrinth.com/data/"
                                  "pack.zip\",\"filename\":\"测试材质包.zip\",\"size\":10,"
                                  "\"primary\":true}]}}");
            MainWindow w;
            w.show();
            QApplication::processEvents();
            auto *activity = w.findChild<ActivityCenterController *>();
            InstanceUpdateCheckController *controller = nullptr;
            for (auto *child : w.children())
                if (auto *candidate = dynamic_cast<InstanceUpdateCheckController *>(child)) controller = candidate;
            QTimer::singleShot(0, [&] {
                auto *host = currentPageOverlay();
                auto *page = host ? host->findChild<InstanceSettingsDialog *>() : nullptr;
                if (!page || !controller) return;
                // 发起一趟，等到收尾那一行「更新检测（…）」写出来，把这趟新写的日志交回去。
                const auto runCheck = [&](const std::function<void()> &start) {
                    const int before = messagesSnapshot().size();
                    start();
                    check(pumpUntil([&] {
                             return countOccurrences(messagesSnapshot().mid(before),
                                                     QStringLiteral("更新检测（")) > 0;
                         }, 20000),
                          "T32.4 这一趟检查收尾（写出「更新检测（…）」那一行）");
                    return messagesSnapshot().mid(before);
                };
                // 转一会儿事件循环再断言"没有发起"（自动检查是 `singleShot(0)`，下一轮就跑）。
                const auto settle = [] { pumpUntil([] { return false; }, 500); };
                // 查询版本更新的请求不应带资源包哈希。页面独立的名称与图标补全允许查询哈希。
                const auto askedFor = [&](int from, const QByteArray &sha) {
                    for (int i = from; i < api.requests.size() && i < api.bodies.size(); ++i) {
                        if (api.requests.at(i).contains(QStringLiteral("/version_files/update")) &&
                            api.bodies.at(i).toLower().contains(sha.toLower())) return true;
                    }
                    return false;
                };

                // ① 停在模组页发起 ⇒ 只查 `mods/`（盘上两个模组）。
                // 图标反查也按 sha1 问（资源包在内）。
                check(waitForIconLookup(w), "T32.4 开页那一趟图标反查收尾");
                int from = api.requests.size();
                QStringList lines = runCheck([&] { page->showPage(QStringLiteral("mod")); });
                check(lines.join(QLatin1Char('\n')).contains(QStringLiteral("（2 个文件）")),
                      "★★ T32.4 从模组页发起 ⇒ 只查了 2 个文件（模组那两个）", lines.join(QStringLiteral(" / ")));
                check(!askedFor(from, packSha),
                      "★★ T32.4 从模组页发起 ⇒ 资源包**一次都没被问过**");
                InstanceFilesPage *mods = page->filesPage(QStringLiteral("mod"));
                QPushButton *modChip =
                    mods ? mods->stateButtonAt(InstanceFilesPage::StateFilter::Update) : nullptr;
                check(modChip && !modChip->isHidden() &&
                          modChip->text() == InstanceFilesPage::stateFilterButtonText(
                                                 InstanceFilesPage::StateFilter::Update, 1),
                      "T32.4 模组页那一趟照旧判出了「可更新(1)」",
                      modChip ? modChip->text() : QStringLiteral("(没有那一颗)"));

                // ② 切到资源包页 ⇒ **不发起检查**，也没有「可更新」那一档 / 那一颗「更新」。
                // 只看"检查的那几发"：进这一页本身会发图标反查之类**别的**请求（同样的
                // `/version_files` 路由），那不是更新检查。
                from = api.requests.size();
                const int checksBefore = countOccurrences(messagesSnapshot(), QStringLiteral("更新检测（"));
                const int batchesBefore = api.count(QStringLiteral("modrinth-version-files-update"));
                const int listsBefore = api.count(QStringLiteral("curseforge-mod-files"));
                page->showPage(QStringLiteral("resourcepack"));
                settle();
                check(countOccurrences(messagesSnapshot(), QStringLiteral("更新检测（")) == checksBefore &&
                          !controller->findChild<QThread *>() &&
                          api.count(QStringLiteral("modrinth-version-files-update")) == batchesBefore &&
                          api.count(QStringLiteral("curseforge-mod-files")) == listsBefore,
                      "★★ T32.4 进资源包页**不发起**更新检查（没有检查日志、没有批量/版本列表请求、"
                      "没有后台线程）",
                      QStringLiteral("日志 %1→%2，批量 %3→%4，版本列表 %5→%6")
                          .arg(checksBefore)
                          .arg(countOccurrences(messagesSnapshot(), QStringLiteral("更新检测（")))
                          .arg(batchesBefore)
                          .arg(api.count(QStringLiteral("modrinth-version-files-update")))
                          .arg(listsBefore)
                          .arg(api.count(QStringLiteral("curseforge-mod-files"))));
                InstanceFilesPage *packs = page->filesPage(QStringLiteral("resourcepack"));
                QPushButton *packChip =
                    packs ? packs->stateButtonAt(InstanceFilesPage::StateFilter::Update) : nullptr;
                QPushButton *packUpdate =
                    packs ? packs->selectionButtonAt(static_cast<int>(InstanceFilesPage::SelectionAction::Update))
                          : nullptr;
                check(packs && !packs->canFilterUpdates() &&
                          (packChip == nullptr || packChip->isHidden()) &&
                          (packUpdate == nullptr || packUpdate->isHidden()),
                      "★★ T32.4 资源包页没有「可更新」那一档，批量操作条上也没有「更新」",
                      QStringLiteral("canFilterUpdates=%1").arg(packs ? int(packs->canFilterUpdates()) : -1));
                check(modChip && !modChip->isHidden() &&
                          modChip->text() == InstanceFilesPage::stateFilterButtonText(
                                                 InstanceFilesPage::StateFilter::Update, 1),
                      "T32.4 去过资源包页之后，模组页顶上还是「可更新(1)」",
                      modChip ? modChip->text() : QStringLiteral("(没有那一颗)"));

                // ③ 从概览页发起（别处的入口）⇒ 也只查模组（2 个文件）。
                from = api.requests.size();
                const int modAsksBefore = api.count(QStringLiteral("curseforge-mod-files"));
                page->showPage(InstanceSettingsDialog::overviewCategoryKey());
                lines = runCheck([&] { QMetaObject::invokeMethod(page, "checkUpdatesRequested", Qt::DirectConnection); });
                check(lines.join(QLatin1Char('\n')).contains(QStringLiteral("（2 个文件）")),
                      "★★ T32.4 从任何页面发起都只查模组（2 个文件）",
                      lines.join(QStringLiteral(" / ")));
                check(!askedFor(from, packSha) &&
                          api.count(QStringLiteral("curseforge-mod-files")) == modAsksBefore + 2,
                      "★★ T32.4 那一趟模组问了、资源包**没问**",
                      QStringLiteral("模组版本列表多发了一次"));
                host->closeOverlay();
            });
            QMetaObject::invokeMethod(&w, "openInstanceSettings", Qt::DirectConnection, Q_ARG(QString, idV));
            QApplication::processEvents();
            QFile::remove(packZip);
        }
    }

    // ---------- ⑤ 切页不重复开任务（#175）----------
    //
    // 模组页有 1 条没查成 ⇒ 第一趟在任务中心开一件。进资源包页（不查），再回模组页
    // （又查一趟，结论一模一样）⇒ **不该多出第二件**。
    {
        api.modrinthVersionFilesUpdateReply = QByteArrayLiteral("{}");
        api.curseForgeVersionListByMod[QString::number(dualModId)] = dualVersionList;
        api.curseForgeVersionListByMod[QString::number(cfOnlyModId)] = QByteArrayLiteral("{\"data\":[]}");
        MainWindow w;
        w.show();
        QApplication::processEvents();
        auto *activity = w.findChild<ActivityCenterController *>();
        activity->tasks()->clearFinished();
        InstanceUpdateCheckController *controller = nullptr;
        for (auto *child : w.children())
            if (auto *candidate = dynamic_cast<InstanceUpdateCheckController *>(child)) controller = candidate;
        QTimer::singleShot(0, [&] {
            auto *host = currentPageOverlay();
            auto *page = host ? host->findChild<InstanceSettingsDialog *>() : nullptr;
            if (!page || !controller) return;
            page->showPage(QStringLiteral("mod"));
            auto *mods = page->filesPage(QStringLiteral("mod"));
            check(pumpUntil([&] { return mods->updateChecked() && !controller->findChild<QThread *>(); }, 20000),
                  "T32.5 第一趟检查收尾");
            check(activity->tasks()->finished().size() == 1,
                  "T32.5 第一趟在任务中心开了一件「更新检查结果可能不完整」",
                  QStringLiteral("%1 件").arg(activity->tasks()->finished().size()));
            // 去资源包页转一圈（不发起检查），再回模组页：第二趟查一模一样的文件。
            page->showPage(QStringLiteral("resourcepack"));
            pumpUntil([] { return false; }, 500);
            const int checksBefore = countOccurrences(messagesSnapshot(), QStringLiteral("更新检测（"));
            page->showPage(QStringLiteral("mod"));
            check(pumpUntil([&] {
                      return countOccurrences(messagesSnapshot(), QStringLiteral("更新检测（")) > checksBefore &&
                             !controller->findChild<QThread *>();
                  }, 20000),
                  "T32.5 回到模组页又查了一趟");
            check(activity->tasks()->finished().size() == 1,
                  "★★ T32.5 模组页 → 资源包页 → 模组页，任务中心只多一件（相同结论不重复通知）",
                  QStringLiteral("%1 件").arg(activity->tasks()->finished().size()));
            host->closeOverlay();
        });
        QMetaObject::invokeMethod(&w, "openInstanceSettings", Qt::DirectConnection, Q_ARG(QString, idV));
        QApplication::processEvents();
    }

    // ---------- ⑥ 两家都认得同一个文件：盘上缓存里得是**两条**身份（#354）----------
    //
    // 形状就是那几个真模组：CurseForge 上的最新版**就是盘上这一版**，而 Modrinth 上已经有
    // 新版。反查那一趟两家都认得出它，但缓存里只留一条（后写进去的 CurseForge）的话，
    // 下一趟「检查更新」就去问 CurseForge，答「已是最新」—— 用户永远看不到那个 ↑。
    // 这里用**一个全新的实例**（干净的缓存键）把两趟都跑一遍：第一趟现场算哈希，第二趟
    // 全从盘上那份读。实例目录名用清单里真有的 `1.21.4`（同 T24 那一段：凭空的版本号在
    // 清单已拉到的那台机器上会被当成“认不出来”；也不能和上面那个 `1.20.1` 撞目录）。
    // 夹具里每一处声明的游戏版本都是 `1.21.4`：#349 之后判定层只采用**声明支持目标实例**
    // 的版本，声明成别的版本号的那一发会被判「说不清」。
    {
        const QString idCache = QStringLiteral("1.21.4");
        makeInstalledVersion(versionsDir, idCache);
        makeVersionMeta(versionsDir, idCache,
                        QByteArrayLiteral("{\"loaderName\":\"Fabric\",\"loaderVersion\":\"0.15.11\"}"));
        const QString dirCache = AppPaths::versionDir(idCache);
        const QString staleJar = dirCache + QStringLiteral("/mods/盘上就是CF最新.jar");
        writeFileAt(staleJar, QByteArrayLiteral("T32-CACHE-KEEPS-BOTH-SOURCES"));
        ModpackExport::FileHashes hStale;
        QString staleError;
        const bool staleHashed =
            ModpackExport::hashFile(staleJar, true, &hStale, &staleError) && hStale.fingerprintOk;
        check(staleHashed, "T32.6 那个夹具算出了 sha1 + 指纹", staleError);
        if (staleHashed) {
            const QByteArray sha = hStale.sha1.toLower().toUtf8();
            const QString project = QStringLiteral("STALEMOD");
            const int cfModId = 9301;
            // 反查：两家都认得出它。Modrinth 那一份**带 `project_id`**（反查那一层按它认
            // 身份，空着的直接跳过 —— 只在 `id` 里写版本号是不行的），也带 `id`（缓存里
            // 那一条没有版本元数据的话，「检查更新」那一趟的 `requireVersionMetadata` 会把它
            // 重查一遍；这一节要量的是"缓存命中也照样问 Modrinth"）。
            api.modrinthReply =
                QByteArrayLiteral("{\"") + sha +
                QByteArrayLiteral("\":{\"id\":\"STALEV1\",\"project_id\":\"") +
                project.toUtf8() +
                QByteArrayLiteral("\",\"version_number\":\"1.0\","
                                  "\"files\":[{\"hashes\":{\"sha1\":\"") +
                sha +
                QByteArrayLiteral("\",\"sha512\":\"s1\"},\"url\":\"https://cdn.modrinth.com/"
                                  "data/stale.jar\",\"filename\":\"盘上就是CF最新.jar\","
                                  "\"size\":29}]}}");
            api.modrinthProjectsReply =
                QByteArrayLiteral("[{\"id\":\"") + project.toUtf8() +
                QByteArrayLiteral("\",\"title\":\"盘上就是CF最新\",\"slug\":\"stale\","
                                  "\"description\":\"两边都认得，CF 那边还没发新版\","
                                  "\"game_versions\":[\"1.21.4\"],\"loaders\":[\"fabric\"]}]");
            api.curseForgeReply =
                QByteArrayLiteral("{\"data\":{\"exactMatches\":[{\"id\":93011,\"file\":{"
                                  "\"id\":93011,\"modId\":") +
                QByteArray::number(cfModId) +
                QByteArrayLiteral(",\"displayName\":\"stale\",\"fileName\":\"盘上就是CF最新.jar\","
                                  "\"fileFingerprint\":") +
                QByteArray::number(hStale.fingerprint) +
                QByteArrayLiteral(",\"fileLength\":29,\"isAvailable\":true,\"downloadUrl\":null,"
                                  "\"hashes\":[]}}],\"unmatchedFingerprints\":[]}}");
            api.curseForgeModsReply =
                QByteArrayLiteral("{\"data\":[{\"id\":") + QByteArray::number(cfModId) +
                QByteArrayLiteral(",\"name\":\"盘上就是CF最新\",\"slug\":\"stale\","
                                  "\"summary\":\"两边都认得\","
                                  "\"logo\":{\"thumbnailUrl\":\"https://media.forgecdn.net/t.png\","
                                  "\"url\":\"https://media.forgecdn.net/u.png\"}}]}");
            // CurseForge 的版本列表：**只有盘上这一版** ⇒ 问它只会答「已是最新」。
            api.curseForgeVersionListByMod.insert(
                QString::number(cfModId),
                QByteArrayLiteral("{\"data\":[{\"id\":93011,\"displayName\":\"1.0 for Fabric 1.21.4\","
                                  "\"fileName\":\"盘上就是CF最新.jar\","
                                  "\"fileDate\":\"2026-10-08T00:00:00Z\",\"releaseType\":1,"
                                  "\"downloadCount\":100,\"gameVersions\":[\"1.21.4\",\"Fabric\"],"
                                  "\"fileLength\":29,\"hashes\":[{\"algo\":1,\"value\":\"") +
                    sha +
                    QByteArrayLiteral("\"}],\"downloadUrl\":\"https://edge.forgecdn.net/files/stale-1.0.jar\"}]}"));
            // 批量那一发：这个 sha1 的「最新版」是 1.1（Modrinth 上先发布的那一版）。
            api.modrinthVersionFilesUpdateReply =
                QByteArrayLiteral("{\"") + sha +
                QByteArrayLiteral("\":{\"id\":\"STALEV2\",\"version_number\":\"1.1\","
                                  "\"date_published\":\"2026-12-05T00:00:00Z\","
                                  "\"game_versions\":[\"1.21.4\"],\"loaders\":[\"fabric\"],"
                                  "\"files\":[{\"hashes\":{\"sha1\":"
                                  "\"ffffffffffffffffffffffffffffffffffffffff\","
                                  "\"sha512\":\"s2\"},\"url\":\"https://cdn.modrinth.com/"
                                  "data/stale-1.1.jar\",\"filename\":\"盘上就是CF最新-1.1.jar\","
                                  "\"size\":29,\"primary\":true}]}}");
            api.modrinthVersionFilesUpdateDelayMs = 0;

            MainWindow w;
            w.show();
            QApplication::processEvents();
            InstanceUpdateCheckController *controller = nullptr;
            for (auto *child : w.children())
                if (auto *candidate = dynamic_cast<InstanceUpdateCheckController *>(child)) controller = candidate;
            QTimer::singleShot(0, [&] {
                auto *host = currentPageOverlay();
                auto *page = host ? host->findChild<InstanceSettingsDialog *>() : nullptr;
                if (!page || !controller) return;
                const auto runCheck = [&](const std::function<void()> &start) {
                    const int before = messagesSnapshot().size();
                    start();
                    check(pumpUntil([&] {
                             return countOccurrences(messagesSnapshot().mid(before),
                                                     QStringLiteral("更新检测（")) > 0;
                         }, 20000),
                          "T32.6 这一趟检查收尾（写出「更新检测（…）」那一行）");
                    return messagesSnapshot().mid(before);
                };
                const auto askedFor = [&](int from, const QByteArray &wanted) {
                    for (int i = from; i < api.requests.size() && i < api.bodies.size(); ++i) {
                        if (api.bodies.at(i).toLower().contains(wanted.toLower())) return true;
                    }
                    return false;
                };

                QStringList lines = runCheck([&] { page->showPage(QStringLiteral("mod")); });
                check(lines.join(QLatin1Char('\n')).contains(QStringLiteral("有新版本 1.1")),
                      "★★ T32.6 第一趟（盘上还没有缓存）判出「有新版本 1.1」",
                      lines.join(QStringLiteral(" / ")));

                // 第二趟：同一个实例、同一批文件 —— 反查那一趟这一次**全是盘上缓存命中**。
                check(waitForIconLookup(w), "T32.6 开页那一趟图标反查收尾");
                const int lookupsBefore = api.count(QStringLiteral("modrinth-version-files"));
                const int fingerprintsBefore = api.count(QStringLiteral("curseforge-fingerprints"));
                const int batchesBefore = api.count(QStringLiteral("modrinth-version-files-update"));
                const int listsBefore = api.count(QStringLiteral("curseforge-mod-files"));
                const int from = api.requests.size();
                lines = runCheck([&] {
                    QMetaObject::invokeMethod(page, "checkUpdatesRequested", Qt::DirectConnection);
                });
                check(api.count(QStringLiteral("modrinth-version-files")) == lookupsBefore &&
                          api.count(QStringLiteral("curseforge-fingerprints")) == fingerprintsBefore,
                      "★★ T32.6 第二趟**一个哈希都没重算重问**（身份全在盘上那份缓存里）",
                      QStringLiteral("sha1 反查 %1→%2，指纹反查 %3→%4")
                          .arg(lookupsBefore)
                          .arg(api.count(QStringLiteral("modrinth-version-files")))
                          .arg(fingerprintsBefore)
                          .arg(api.count(QStringLiteral("curseforge-fingerprints"))));
                check(api.count(QStringLiteral("modrinth-version-files-update")) == batchesBefore + 1 &&
                          askedFor(from, sha),
                      "★★ T32.6 而它照旧问了 Modrinth 的批量那一发、正文里带着这个 sha1"
                      "（#354 的落点：缓存里只剩 CurseForge 一条时这一发根本不发）",
                      QStringLiteral("批量那一发 %1→%2")
                          .arg(batchesBefore)
                          .arg(api.count(QStringLiteral("modrinth-version-files-update"))));
                check(api.count(QStringLiteral("curseforge-mod-files")) == listsBefore,
                      "T32.6 这一趟没去问 CurseForge 的版本列表（Modrinth 答得出来）",
                      QStringLiteral("版本列表 %1→%2")
                          .arg(listsBefore)
                          .arg(api.count(QStringLiteral("curseforge-mod-files"))));
                const QString cachedResult = lines.join(QLatin1Char('\n'));
                check(cachedResult.contains(QStringLiteral("有新版本 1.1")) &&
                          !cachedResult.contains(QStringLiteral("已是最新")),
                      "★★ T32.6 第二趟（缓存命中）的结论还是「有新版本 1.1」—— CurseForge 上那份"
                      "就是盘上这一版，以前从缓存里读出来只剩它一条 ⇒ 这里写的是「已是最新」",
                      lines.join(QStringLiteral(" / ")));
                host->closeOverlay();
            });
            QMetaObject::invokeMethod(&w, "openInstanceSettings", Qt::DirectConnection,
                                      Q_ARG(QString, idCache));
            QApplication::processEvents();
        }
    }
    // ---------- ⑦ 目标认不出来：一条更新检查请求都不发，整批判「说不清」（#349） ----------
    {
        MainWindow w;
        w.show();
        QApplication::processEvents();
        auto *activity = w.findChild<ActivityCenterController *>();
        activity->tasks()->clearFinished();
        InstanceUpdateCheckController *controller = nullptr;
        for (auto *child : w.children())
            if (auto *candidate = dynamic_cast<InstanceUpdateCheckController *>(child)) controller = candidate;
        QTimer::singleShot(0, [&] {
            auto *host = currentPageOverlay();
            auto *page = host ? host->findChild<InstanceSettingsDialog *>() : nullptr;
            if (!page || !controller) return;
            const int checksBefore =
                countOccurrences(messagesSnapshot(), QStringLiteral("更新检测（"));
            check(waitForIconLookup(w), "T32.7 开页那一趟图标反查收尾");
            const int lookupsBefore = api.count(QStringLiteral("modrinth-version-files"));
            const int batchesBefore = api.count(QStringLiteral("modrinth-version-files-update"));
            const int curseForgeBefore = api.count(QStringLiteral("curseforge-fingerprints"));
            page->showPage(QStringLiteral("mod"));
            auto *mods = page->filesPage(QStringLiteral("mod"));
            const bool finishedNow =
                mods != nullptr &&
                pumpUntil(
                    [&] {
                        return mods->updateChecked() &&
                               countOccurrences(messagesSnapshot(), QStringLiteral("更新检测（")) >
                                   checksBefore;
                    },
                    5000);
            check(finishedNow,
                  "T32.7 目标认不出来时这一趟当场收尾（不挂后台线程）",
                  QStringLiteral("updateChecked=%1").arg(mods != nullptr ? int(mods->updateChecked()) : -1));
            check(controller->findChild<QThread *>() == nullptr,
                  "T32.7 目标认不出来时不启动反查线程");
            const QString log = messagesSnapshot().join(QLatin1Char('\n'));
            check(log.contains(ModDependencies::updateTargetUnknownText(false, false)) &&
                      log.contains(QStringLiteral("认不出目标的模组.jar")),
                  "★★ T32.7 报告写清「无法确定实例的游戏版本和加载器」，并且列出那个模组",
                  log.right(800));
#ifdef Q_OS_LINUX
            // Linux 上开页时 InstanceIconController 的身份反查（sha1 + CF 指纹）是异步起的，
            // 可能落在这一趟空目标检查之前：等盘上的身份反查静下来，再点一次「检查更新」，
            // 这一趟目标同样认不出来，三条计数都不该动。
            int quiet = 0;
            while (quiet < 3) {
                const int l = api.count(QStringLiteral("modrinth-version-files"));
                const int c = api.count(QStringLiteral("curseforge-fingerprints"));
                const int b = api.count(QStringLiteral("modrinth-version-files-update"));
                QApplication::processEvents();
                QThread::msleep(120);
                const bool same = l == api.count(QStringLiteral("modrinth-version-files")) &&
                                  c == api.count(QStringLiteral("curseforge-fingerprints")) &&
                                  b == api.count(QStringLiteral("modrinth-version-files-update"));
                quiet = same ? quiet + 1 : 0;
            }
            const int lookupsAgain = api.count(QStringLiteral("modrinth-version-files"));
            const int batchesAgain = api.count(QStringLiteral("modrinth-version-files-update"));
            const int curseForgeAgain = api.count(QStringLiteral("curseforge-fingerprints"));
            const int checksAgain =
                countOccurrences(messagesSnapshot(), QStringLiteral("更新检测（"));
            QMetaObject::invokeMethod(page, "checkUpdatesRequested", Qt::DirectConnection);
            const bool againDone = pumpUntil(
                [&] {
                    return countOccurrences(messagesSnapshot(), QStringLiteral("更新检测（")) > checksAgain;
                },
                5000);
            QApplication::processEvents();
            check(againDone && api.count(QStringLiteral("modrinth-version-files")) == lookupsAgain &&
                      api.count(QStringLiteral("modrinth-version-files-update")) == batchesAgain &&
                      api.count(QStringLiteral("curseforge-fingerprints")) == curseForgeAgain,
                  "★★ T32.7 空目标**一条更新检查请求都不发**（反查 / 批量 / CurseForge 都不发）",
                  QStringLiteral("反查 %1→%2，批量 %3→%4，CF %5→%6")
                      .arg(lookupsAgain)
                      .arg(api.count(QStringLiteral("modrinth-version-files")))
                      .arg(batchesAgain)
                      .arg(api.count(QStringLiteral("modrinth-version-files-update")))
                      .arg(curseForgeAgain)
                      .arg(api.count(QStringLiteral("curseforge-fingerprints"))));
#else
            check(api.count(QStringLiteral("modrinth-version-files")) == lookupsBefore &&
                      api.count(QStringLiteral("modrinth-version-files-update")) == batchesBefore &&
                      api.count(QStringLiteral("curseforge-fingerprints")) == curseForgeBefore,
                  "★★ T32.7 空目标**一条更新检查请求都不发**（反查 / 批量 / CurseForge 都不发）",
                  QStringLiteral("反查 %1→%2，批量 %3→%4，CF %5→%6")
                      .arg(lookupsBefore)
                      .arg(api.count(QStringLiteral("modrinth-version-files")))
                      .arg(batchesBefore)
                      .arg(api.count(QStringLiteral("modrinth-version-files-update")))
                      .arg(curseForgeBefore)
                      .arg(api.count(QStringLiteral("curseforge-fingerprints"))));
#endif
            const auto records = activity->tasks()->finished();
            check(records.size() == 1 && records.first().state == Tasks::TaskState::Failed,
                  "T32.7 整批说不清仍在任务中心记一条失败（原因就在详情里）",
                  QStringLiteral("%1 件").arg(records.size()));
            host->closeOverlay();
        });
        QMetaObject::invokeMethod(&w, "openInstanceSettings", Qt::DirectConnection,
                                  Q_ARG(QString, unknownId));
        QApplication::processEvents();
    }

    restoreSettings();
    check(AppPaths::minecraftDir() == originalDir, "T32.9 数据根目录换回来了");
}

