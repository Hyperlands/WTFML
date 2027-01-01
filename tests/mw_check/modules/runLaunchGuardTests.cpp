#include "Support.hpp"
#include "controllers/LaunchController.hpp"
void runLaunchGuardTests() {
    const QString originalDir = AppPaths::minecraftDir();
    QTemporaryDir root;
    check(root.isValid(), "AJ0 临时数据根目录建出来了");
    if (!root.isValid()) {
        return;
    }
    // 数据根目录**两头都要改**（理由见 AH0 那段：MainWindow 构造里会拿盘上那个「当前游戏
    // 文件夹」再把 AppPaths 改一次）。
    QSettings sandbox;
    const QVariant foldersBefore = sandbox.value(QStringLiteral("Launcher/Folders"));
    const QVariant currentBefore = sandbox.value(QStringLiteral("Launcher/CurrentFolder"));
    const QStringList memoryKeys{QStringLiteral("Java/MemoryAuto"), QStringLiteral("Java/Xmx"),
                                 QStringLiteral("Java/Xms"), QStringLiteral("Home/RecentCount")};
    QVariantMap memoryBefore;
    for (const QString &key : memoryKeys) {
        if (sandbox.contains(key)) memoryBefore.insert(key, sandbox.value(key));
        sandbox.remove(key);
    }
    sandbox.setValue(QStringLiteral("Launcher/Folders"), QStringList({root.path()}));
    sandbox.setValue(QStringLiteral("Launcher/CurrentFolder"), root.path());
    sandbox.sync();
    AppPaths::setMinecraftDir(root.path());
    QDir().mkpath(root.path() + QStringLiteral("/libraries/占位"));
    QDir().mkpath(root.path() + QStringLiteral("/assets"));
    const QDir versionsDir(root.path() + QStringLiteral("/versions"));

    // 一个"真走得完启动路径"的实例：客户端 jar 要有（checkPreLaunch 要）、json 要有主类。
    const QString id = QStringLiteral("1.20.1");
    const QString customName = QStringLiteral("护栏测试包");
    const QDir instanceDir(versionsDir.filePath(id));
    instanceDir.mkpath(QStringLiteral("."));
    writeFileAt(instanceDir.filePath(id + QStringLiteral(".jar")), QByteArrayLiteral("stub"));
    writeFileAt(instanceDir.filePath(id + QStringLiteral(".json")),
                QByteArrayLiteral("{\"id\":\"1.20.1\",\"libraries\":[],"
                                  "\"mainClass\":\"net.minecraft.client.main.Main\","
                                  "\"javaVersion\":{\"majorVersion\":17}}"));
    // 假 java：**这个 exe 的一份副本** + 旁边一个 release 文件（和 AG0 同一套；没有
    // release 就会真的去跑一次 `java.exe -version` 探主版本）。
    const QDir fakeJavaDir(root.filePath(QStringLiteral("java/guard17")));
    fakeJavaDir.mkpath(QStringLiteral("bin"));
    const QString fakeJava = fakeJavaDir.filePath(QStringLiteral("bin/java.exe"));
    check(QFile::copy(QCoreApplication::applicationFilePath(), fakeJava),
          "AJ0 假 java 摆好了（这个 exe 的一份副本）", fakeJava);
    writeFileAt(fakeJavaDir.filePath(QStringLiteral("release")),
                QByteArrayLiteral("JAVA_VERSION=\"17.0.12\"\n"));
    {
        QJsonObject meta;
        meta.insert(QStringLiteral("javaPath"), fakeJava);
        meta.insert(QStringLiteral("name"), customName);
        writeFileAt(instanceDir.filePath(QStringLiteral("wtfml.meta")),
                    QJsonDocument(meta).toJson(QJsonDocument::Compact));
    }

    // 身份：一个**新加的离线账号**。列表先清空 —— 上一节（AH）留下了什么不该混进来，
    // 而"当前是谁"正是 ① 那条判据的一半。
    TokenStore::clear(TokenStore::microsoftKey());
    TokenStore::clear(TokenStore::minecraftKey());
    TokenStore::clear(TokenStore::accountsKey());
    TokenStore::clear(TokenStore::currentUuidKey());
    const QString accountName = QStringLiteral("Guard");
    QString offlineError;
    check(AccountStore::addOffline(accountName, &offlineError) &&
              AccountStore::activeUuid() == AccountStore::offlineUuidFor(accountName),
          "AJ0 当前身份 = 刚加的那个离线账号（离线 ⇒ 这一节一个请求都不发）", offlineError);

    // 让开窗时就把那个实例选上：盘上记着的「上次启动的版本」是产品**唯一**的恢复来源
    // （和 AG 那节同一个做法）。不写这一句的话，下拉框里明明有那个实例、却一个都没选 ——
    // 而 `onStartButtonClicked()` 里"没选版本"那一档会拦在前面，两条提醒根本轮不到。
    rememberLastVersion(id);

    bool ready = false;
    {
        MainWindow w;
        // 多次启动会挤占共享账本的历史容量。用独立账本保存这组启动记录。
        auto *activity = w.findChild<ActivityCenterController *>();
        check(activity != nullptr, "AJ0 任务中心可隔离启动记录");
        if (activity) {
            activity->tasks()->setHistoryPath(root.filePath(QStringLiteral("launch-guard.tasks")));
            activity->loadHistory();
        }
        w.show();
        QApplication::processEvents();
        QComboBox *combo = comboByObjectName(&w, MainWindowUI::installedVersionComboName());
        // 产品那条恢复路走完之后是**没选中**（沙盒里那个键第一次写，理论上现在该选中了）——
        // 真没选上就直接摆一下，同时在断言明细里报出来（`selectedBySettings`），
        // 免得"产品那条路其实断了、靠这一句兜住了"被这一句盖过去。
        const bool selectedBySettings = combo != nullptr && selectedId(combo) == id;
        if (!selectedBySettings && combo != nullptr && combo->findData(id) >= 0) {
            combo->setCurrentIndex(combo->findData(id));
            QApplication::processEvents();
        }
        LauncherManager *manager = w.findChild<LauncherManager *>();
        AuthManager *auth = w.findChild<AuthManager *>();
        QCheckBox *duplicateCheck =
            w.ui() != nullptr ? w.ui()->getWarnDuplicateLaunchCheck() : nullptr;
        QCheckBox *worldLossCheck =
            w.ui() != nullptr ? w.ui()->getWarnWorldLossCheck() : nullptr;
        ready = combo != nullptr && manager != nullptr && auth != nullptr &&
                duplicateCheck != nullptr && worldLossCheck != nullptr &&
                selectedId(combo) == id;
        check(ready,
              "AJ0 下拉框（选中的就是那一个实例）/ LauncherManager / AuthManager / "
              "设置页那两个勾选框都找得到",
              // NOTE: 这里的分档表是精心数过的：**最多用到 %9**。写成 %10 会让
              // `QString::arg` 报一句"Argument missing"（两位数那一档它按自己的规矩
              // 找不着），而这句警告出现在输出里很像"某条断言挂了"。
              QStringLiteral("combo=%1(%2 项, 选中 %3) manager=%4 auth=%5 dup=%6 "
                             "loss=%7 期望选中 %8（产品那条恢复路给的是 %9）")
                  .arg(combo != nullptr)
                  .arg(combo != nullptr ? combo->count() : -1)
                  .arg(combo != nullptr ? combo->currentText() : QString())
                  .arg(manager != nullptr)
                  .arg(auth != nullptr)
                  .arg(duplicateCheck != nullptr)
                  .arg(worldLossCheck != nullptr)
                  .arg(id)
                  .arg(selectedBySettings));
        check(duplicateCheck != nullptr && duplicateCheck->isChecked() &&
                  worldLossCheck != nullptr && worldLossCheck->isChecked(),
              "AJ0 两个开关默认都是**开着**的（默认就该拦一下）");
        if (ready) {
            // 两个开关怎么写盘：改一下立刻存（这一格是边改边存，和「外观」那格同一个规矩）。
            duplicateCheck->setChecked(false);
            QApplication::processEvents();
            {
                LauncherSettings probe;
                check(!probe.warnDuplicateLaunch() && probe.warnWorldLoss(),
                      "AJ0 取消「重复启动」那一格 ⇒ 盘上那个键立刻跟着变（另一个不动）");
            }
            duplicateCheck->setChecked(true);
            QApplication::processEvents();
            {
                LauncherSettings probe;
                check(probe.warnDuplicateLaunch(),
                      "AJ0 勾回来 ⇒ 盘上也跟着回来（这一节后面靠的就是「它是对的」）");
            }
        }

        const auto activeLaunchCount = [&w]() -> int {
            auto *activity = w.findChild<ActivityCenterController *>();
            if (activity == nullptr) return -1;
            int count = 0;
            for (const Tasks::TaskSnapshot &task : activity->tasks()->active()) {
                if (task.kind == Tasks::TaskKind::Launch && Tasks::isActiveState(task.state)) ++count;
            }
            return count;
        };
        int holder = 0;
        const auto stopLaunchedSessions = [&]() -> bool {
            for (const LauncherManager::GameSession &game : manager->runningGames()) {
                if (game.sessionId == holder) continue;
                // 先喂一行输出：停掉之后这次启动按「异常退出」归档（不是 StartFailed），
                // 主页「最近」卡片才会留下来给后面的禁用 / 恢复断言看。
                QMetaObject::invokeMethod(&w, "onProcessOutput", Qt::DirectConnection,
                                          Q_ARG(int, game.sessionId),
                                          Q_ARG(QString, QStringLiteral("fake game output")));
                manager->stopGame(game.sessionId);
            }
            return pumpUntil([&] {
                return manager->runningGames().size() <= 1 && activeLaunchCount() == 0;
            }, 15000);
        };

        // ---- AJ1 一场"同一个身份、同一个实例"的会话：两条提醒的输入齐了 ----
        if (ready) {
            // 让主页最近一排有卡片，便于量启动任务进行时的播放钮禁用。
            if (QSpinBox *recentSpin = w.ui()->getHomeRecentCountSpin()) {
                recentSpin->setValue(1);
                QApplication::processEvents();
            }
            EffectiveJavaSettings holderSettings;
            // javaPath = **这个 exe 自己**，argv 里那一个词让它睡够四分钟（见 main() 开头）。
            holderSettings.javaPath = QCoreApplication::applicationFilePath();
            const QStringList holderArgs{QStringLiteral("session-holder")};
            check(auth->playerName() == accountName,
                  "AJ1 前提：当前身份的名字就是那个离线账号（① 那条判据的一半就在这儿）",
                  auth->playerName());
            // 身份按**产品那一套规矩**给（离线账号的 uuid 是空的，所以键落在名字上）——
            // 这里直接抄 auth->playerName()，正是 launchIdentityKey() 对离线账号取的那个值。
            holder =
                manager->startGame(holderArgs, holderSettings, id, customName, auth->playerName());
            check(holder > 0 && manager->runningGames().size() == 1,
                  "AJ1 前提：那个实例上有一份会话在跑（身份 = 当前这个离线账号）",
                  QStringLiteral("会话 %1 · 在跑 %2 份")
                      .arg(holder)
                      .arg(manager->runningGames().size()));
            {
                QFile optionsFile(instanceDir.filePath(QStringLiteral("options.txt")));
                const QByteArray initial = optionsFile.open(QIODevice::ReadOnly)
                    ? optionsFile.readAll() : QByteArray{};
                check(initial.contains("lang:") && initial.contains("onboardAccessibility:false"),
                      "AJ1 首次启动写入 options.txt 时带语言与无障碍导览关闭（#405）",
                      QString::fromUtf8(initial));
            }
        }

        // 点一下「启动游戏」，把这一发弹的每一条按脚本答掉；返回**依次**弹了哪几条。
        const auto startWith = [&w](const QList<int> &script, const QList<bool> &checkScript = {}) {
            PromptAnswerer answerer(script, checkScript);
            answerer.start();
            QMetaObject::invokeMethod(&w, "onStartButtonClicked", Qt::DirectConnection);
            QApplication::processEvents();
            answerer.stop();
            return answerer.answered;
        };
        const auto titlesOf = [](const QList<PromptAnswerer::Answered> &answered) {
            QStringList titles;
            for (const PromptAnswerer::Answered &one : answered) {
                titles.append(one.title);
            }
            return titles;
        };
        const auto runningCount = [&w]() -> int {
            LauncherManager *manager3 = w.findChild<LauncherManager *>();
            return manager3 != nullptr ? manager3->runningGames().size() : -1;
        };
        // 用户点名的那两句（① 是他逐字写的），写死在这里就是**钉住措辞本身**。
        const QString duplicateTitle = QStringLiteral("已有相同的游戏进程正在运行");
        const QString worldLossTitle = QStringLiteral("进入单人世界可能会丢失进度");
        const QString canDisable = QStringLiteral("可以在设置中关闭此提示");
        const QStringList bothButtons{QStringLiteral("取消"), QStringLiteral("仍要启动")};

        if (ready) {
            // ---- AJ2 同一实例已有一份在跑：先问 ①，取消就停；放行 ① 后再问 ② ----
            {
                const QList<PromptAnswerer::Answered> answered = startWith({0});
                check(titlesOf(answered) == QStringList({duplicateTitle}),
                      "AJ2 点启动先问 ①「重复启动」（不再受时间窗口限制）",
                      titlesOf(answered).join(QStringLiteral(" | ")));
                const PromptAnswerer::Answered first =
                    answered.isEmpty() ? PromptAnswerer::Answered() : answered.first();
                check(first.buttons == bothButtons,
                      "AJ2 ① 下方是「取消 / 仍要启动」两颗",
                      first.buttons.join(QStringLiteral(" | ")));
                check(first.text.contains(customName),
                      "AJ2 ① 正文里点着实例的**名字**（不是版本号）", first.text);
                check(first.note.contains(canDisable) && first.note.contains(QStringLiteral("重复启动")),
                      "AJ2 ① 小字指明的是「重复启动」那个开关", first.note);
                check(first.hasCheckBox && first.checkBoxText == QStringLiteral("不再提示"),
                      "AJ2 ① 弹窗内带有「不再提示」勾选框", first.checkBoxText);
                check(runningCount() == 1 && activeLaunchCount() == 0,
                      "AJ2 ① 点取消 ⇒ 没有新进程，也没有新启动任务",
                      QStringLiteral("进程 %1 / 启动任务 %2")
                          .arg(runningCount()).arg(activeLaunchCount()));
            }
            {
                const QList<PromptAnswerer::Answered> answered = startWith({1, 0});
                check(titlesOf(answered) == QStringList({duplicateTitle, worldLossTitle}),
                      "AJ2b ① 选「仍要启动」之后紧接着问 ②「进度提醒」",
                      titlesOf(answered).join(QStringLiteral(" | ")));
                const PromptAnswerer::Answered second = answered.size() < 2
                    ? PromptAnswerer::Answered() : answered.at(1);
                check(second.buttons == bothButtons && second.text.contains(customName) &&
                          second.note.contains(canDisable) &&
                          second.note.contains(QStringLiteral("同一实例已运行时提醒")) &&
                          second.hasCheckBox && second.checkBoxText == QStringLiteral("不再提示"),
                      "AJ2b ② 是同一套按钮 / 实例名 / 小字 / 不再提示勾选框",
                      second.note);
                check(runningCount() == 1 && activeLaunchCount() == 0,
                      "AJ2b ② 点取消 ⇒ 一份新进程和新任务都没有",
                      QStringLiteral("进程 %1 / 启动任务 %2")
                          .arg(runningCount()).arg(activeLaunchCount()));
            }

            // ---- AJ3 主页主按钮启动：启动过程中禁用所有主页启动入口，且拒绝下一个任务 ----
            {
                QPushButton *homeLaunch = w.findChild<QPushButton *>(QStringLiteral("homeCurrentLaunch"));
                check(homeLaunch != nullptr &&
                          homeLaunch->property("wtfmlLaunchMode").toString() == QStringLiteral("launch") &&
                          homeLaunch->text() == QStringLiteral("启动游戏"),
                      "AJ3 前提：即使当前实例已在运行，主页主按钮仍显示「启动游戏」",
                      homeLaunch != nullptr ? homeLaunch->text() : QStringLiteral("<null>"));
                PromptAnswerer answerer({1, 1});
                answerer.start();
                if (homeLaunch != nullptr) {
                    homeLaunch->click();
                } else {
                    QMetaObject::invokeMethod(&w, "onStartButtonClicked", Qt::DirectConnection);
                }
                QApplication::processEvents();
                answerer.stop();
                const QList<PromptAnswerer::Answered> answered = answerer.answered;
                check(titlesOf(answered) == QStringList({duplicateTitle, worldLossTitle}),
                      "AJ3 点主页「启动游戏」依次问 ① 与 ②",
                      titlesOf(answered).join(QStringLiteral(" | ")));
                check(runningCount() == 2 && activeLaunchCount() == 1,
                      "AJ3 两问都放行 ⇒ 新进程与启动任务各多一份",
                      QStringLiteral("进程 %1 / 启动任务 %2")
                          .arg(runningCount()).arg(activeLaunchCount()));
                homeLaunch = w.findChild<QPushButton *>(QStringLiteral("homeCurrentLaunch"));
                check(w.ui()->homeLaunchBlocked() && homeLaunch != nullptr && !homeLaunch->isEnabled(),
                      "AJ3 启动任务进行中：主页主按钮禁用，界面状态已置为禁用");
                const QList<QPushButton *> quickPlays =
                    w.findChildren<QPushButton *>(QStringLiteral("homeQuickPlay"));
                bool allQuickDisabled = !quickPlays.isEmpty();
                for (QPushButton *play : quickPlays) allQuickDisabled = allQuickDisabled && !play->isEnabled();
                check(allQuickDisabled,
                      "AJ3 启动任务进行中：「最近 / 收藏」的播放钮也禁用",
                      QStringLiteral("播放钮 %1 个").arg(quickPlays.size()));

                const QList<PromptAnswerer::Answered> blocked = startWith({0});
                check(blocked.isEmpty() && runningCount() == 2 && activeLaunchCount() == 1,
                      "AJ3 上一个启动任务完成前再点启动：不弹框、不起进程、不建第二个任务",
                      QStringLiteral("弹框 %1 个 / 进程 %2 / 启动任务 %3")
                          .arg(blocked.size()).arg(runningCount()).arg(activeLaunchCount()));
            }

            // ---- AJ4 停掉刚起来的假 java（任务进入终态）后，才允许下一次启动 ----
            {
                check(stopLaunchedSessions(),
                      "AJ4 停掉刚启动的假 java，启动任务进入终态（holder 仍在跑）",
                      QStringLiteral("进程 %1 / 启动任务 %2")
                          .arg(runningCount()).arg(activeLaunchCount()));
                check(!w.ui()->homeLaunchBlocked(),
                      "AJ4 启动任务结束后界面解除禁用");
                QPushButton *homeLaunch = w.findChild<QPushButton *>(QStringLiteral("homeCurrentLaunch"));
                check(homeLaunch != nullptr && homeLaunch->isEnabled(),
                      "AJ4 主页主按钮恢复可用");
                const QList<QPushButton *> quickPlays =
                    w.findChildren<QPushButton *>(QStringLiteral("homeQuickPlay"));
                bool allQuickEnabled = !quickPlays.isEmpty();
                for (QPushButton *play : quickPlays) allQuickEnabled = allQuickEnabled && play->isEnabled();
                check(allQuickEnabled, "AJ4 最近 / 收藏播放钮随任务结束恢复可用",
                      QStringLiteral("播放钮 %1 个").arg(quickPlays.size()));

                const QList<PromptAnswerer::Answered> again = startWith({0});
                check(titlesOf(again) == QStringList({duplicateTitle}),
                      "AJ4 任务结束后再次启动同一实例：仍问 ①（不再受时间窗口限制）",
                      titlesOf(again).join(QStringLiteral(" | ")));
                check(runningCount() == 1 && activeLaunchCount() == 0,
                      "AJ4 取消后仍只有 holder 一份进程",
                      QStringLiteral("进程 %1 / 启动任务 %2")
                          .arg(runningCount()).arg(activeLaunchCount()));
            }

            // ---- AJ5 同步启动路上（m_startInProgress）也拦住下一次启动 ----
            {
                LaunchController *launch = w.findChild<LaunchController *>();
                check(launch != nullptr, "AJ5 启动控制器拿得到");
                if (launch != nullptr) {
                    launch->setStartingForTest(true);
                    const QList<PromptAnswerer::Answered> blocked = startWith({0});
                    launch->setStartingForTest(false);
                    check(blocked.isEmpty() && runningCount() == 1 && activeLaunchCount() == 0,
                          "AJ5 启动流程走在半路时再启动：不弹框、不增加进程和任务",
                          QStringLiteral("弹框 %1 个 / 进程 %2 / 启动任务 %3")
                              .arg(blocked.size()).arg(runningCount()).arg(activeLaunchCount()));
                }
            }

            // ---- AJ6 弹窗里勾选「不再提示」并「仍要启动」⇒ 自动关闭对应开关 ----
            {
                const QList<PromptAnswerer::Answered> muted =
                    startWith({1, 1}, {true, true});
                check(titlesOf(muted) == QStringList({duplicateTitle, worldLossTitle}),
                      "AJ6 两条「不再提示」前先完整看到 ① 与 ②");
                {
                    LauncherSettings probe;
                    check(!probe.warnDuplicateLaunch() && !duplicateCheck->isChecked() &&
                              !probe.warnWorldLoss() && !worldLossCheck->isChecked(),
                          "AJ6 两条都勾「不再提示」并「仍要启动」后对应开关都关闭并同步设置页");
                }
                check(runningCount() == 2 && activeLaunchCount() == 1,
                      "AJ6 两问放行后新进程与启动任务各多一份",
                      QStringLiteral("进程 %1 / 启动任务 %2")
                          .arg(runningCount()).arg(activeLaunchCount()));
                check(stopLaunchedSessions(), "AJ6 停掉刚启动的假 java 收掉启动任务");

                const QList<PromptAnswerer::Answered> silent = startWith({0});
                check(silent.isEmpty() && runningCount() == 2 && activeLaunchCount() == 1,
                      "AJ6 两个开关都关闭后不再弹窗，直接开始下一次启动",
                      titlesOf(silent).join(QStringLiteral(" | ")));
                check(stopLaunchedSessions(), "AJ6 收掉第二次启动的假 java 与任务");

                duplicateCheck->setChecked(true);
                worldLossCheck->setChecked(true);
                QApplication::processEvents();
                LauncherSettings probe;
                check(probe.warnDuplicateLaunch() && probe.warnWorldLoss(),
                      "AJ6 收尾：设置页仍保留两个开关，可手动重新打开并落盘");
            }

            // ---- AJ8 收尾：会话全停（holder + 假 java），启动任务也全部收口 ----
            for (const LauncherManager::GameSession &game : manager->runningGames()) {
                manager->stopGame(game.sessionId);
            }
            const bool empty = pumpUntil([&] {
                return manager->runningGames().isEmpty() && activeLaunchCount() == 0;
            }, 15000);
            check(empty, "AJ8 会话全停（活着的 holder / 假 java 会锁住 exe，下次构建写不进去）",
                  QStringLiteral("进程 %1 / 启动任务 %2")
                      .arg(manager->runningGames().size()).arg(activeLaunchCount()));

            if (auto *javaSettings = w.findChild<GlobalJavaSettings *>(); empty && javaSettings) {
                const bool wasAuto = javaSettings->autoMemory();
                writeFileAt(instanceDir.filePath(QStringLiteral("mods/memorysettings-test.jar")), "stub");
                const QString configPath = instanceDir.filePath(QStringLiteral("config/memorysettings.json"));
                writeFileAt(configPath,
                            R"json({"minimumClient":{"minimumClient":3000},
                                    "recommendedMemory":{"memory values":["32000:8932"]}})json");
                const QByteArray previousAvailable = qgetenv("WTFML_AVAILABLE_MB");
                const QStringList memoryTitle{QStringLiteral("整合包内存分配偏低")};
                const auto finishMemoryTestGame = [&] {
                    for (const auto &game : manager->runningGames()) manager->stopGame(game.sessionId);
                    return pumpUntil([&] {
                        return manager->runningGames().isEmpty() && activeLaunchCount() == 0;
                    }, 15000);
                };
                check(javaSettings->usesDefaultMemory(), "AJ9 出厂内存设置可采用整合包推荐");
                qputenv("WTFML_AVAILABLE_MB", "6144");
                const auto constrained = startWith({1, 0});
                const auto constrainedGames = manager->runningGames();
                check(titlesOf(constrained) == memoryTitle &&
                          constrained.value(0).text.contains(QStringLiteral("8960 MiB")) &&
                          constrainedGames.size() == 1 && constrainedGames.first().xmxMb == 4096,
                      "AJ9 余量只能分配 4 GiB 时列出完整推荐，经确认才按低值启动",
                      constrained.value(0).text);
                check(finishMemoryTestGame(), "AJ9 关闭低内存测试会话");

                if (SystemMemory::read().totalMb >= 13056) {
                    qputenv("WTFML_AVAILABLE_MB", "13056");
                    const auto defaultAnswers = startWith({0});
                    const auto defaultGames = manager->runningGames();
                    check(defaultAnswers.isEmpty() && defaultGames.size() == 1 &&
                              defaultGames.first().xmxMb == 8960 && javaSettings->usesDefaultMemory(),
                          "AJ9 出厂 4096 在预算足够时直接按 8960 启动，保留全局设置");
                    check(finishMemoryTestGame(), "AJ9 关闭默认分配测试会话");

                    sandbox.setValue(QStringLiteral("Java/Xmx"), 4096);
                    sandbox.sync();
                    const auto manualAnswers = startWith({2, 0});
                    const auto manualGames = manager->runningGames();
                    const auto manualPrompt = manualAnswers.value(0);
                    check(titlesOf(manualAnswers) == memoryTitle && manualPrompt.defaultButton == 2 &&
                              manualPrompt.text.contains(QStringLiteral("4096 MiB")) &&
                              manualGames.size() == 1 && manualGames.first().xmxMb == 8960,
                          "AJ9 手动 4096 高于最低值时可临时按推荐内存启动",
                          manualPrompt.text);
                    const auto manualOverride = javaOverrideFromJson(QJsonDocument::fromJson(
                        readBytesAt(instanceDir.filePath(QStringLiteral("wtfml.meta")))).object());
                    check(!manualOverride.xmx && javaSettings->xmx() == 4096,
                          "AJ9 推荐启动一次保留实例和全局手动配置");
                    check(finishMemoryTestGame(), "AJ9 关闭手动分配测试会话");
                    sandbox.remove(QStringLiteral("Java/Xmx"));
                    sandbox.sync();
                }
                javaSettings->setAutoMemory(true);
                writeFileAt(instanceDir.filePath(QStringLiteral("config/memorysettings.json")),
                            R"json({"recommendedMemory":{"memory values":["16000:8192"]}})json");
                qputenv("WTFML_AVAILABLE_MB", "1536");
                const auto cancelled = startWith({0});
                const PromptAnswerer::Answered prompt = cancelled.value(0);
                check(titlesOf(cancelled) == memoryTitle && runningCount() == 0 &&
                          prompt.buttons == QStringList({QStringLiteral("取消"),
                                                        QStringLiteral("低内存启动"),
                                                        QStringLiteral("推荐内存启动")}) &&
                          prompt.defaultButton == 0 && prompt.text.contains(QStringLiteral("2048 MiB")),
                      "AJ9 低于 2 GiB 时显示两种分配并默认取消", prompt.text);

                for (const int choice : {1, 2}) {
                    // 意外弹出第二个对话框时取消，便于断言实际的弹窗数量。
                    const auto answered = startWith({choice, 0});
                    const auto games = manager->runningGames();
                    const int expectedMb = choice == 1 ? 2048 : 8192;
                    check(titlesOf(answered) == memoryTitle && games.size() == 1 &&
                              games.first().xmxMb == expectedMb,
                          QStringLiteral("AJ9 一次确认后使用 %1 MiB 启动").arg(expectedMb),
                          titlesOf(answered).join(QStringLiteral(" | ")));
                    for (const auto &game : games) manager->stopGame(game.sessionId);
                    check(pumpUntil([&] {
                              return manager->runningGames().isEmpty() && activeLaunchCount() == 0;
                          }, 15000),
                          "AJ9 关闭测试会话");
                }
                writeFileAt(instanceDir.filePath(QStringLiteral("config/memorysettings.json")),
                            R"json({"recommendedMemory":{"memory values":["32000:8932"]}})json");
                qputenv("WTFML_AVAILABLE_MB", "13056");
                if (SystemMemory::read().totalMb >= 13056) {
                    const auto plentyAnswered = startWith({0});
                    const auto plentyGames = manager->runningGames();
                    check(plentyAnswered.isEmpty() && plentyGames.size() == 1 && plentyGames.first().xmxMb == 8960,
                          "AJ9 实测可用量足够时直接使用 BMC4 推荐堆内存");
                    for (const auto &game : plentyGames) manager->stopGame(game.sessionId);
                    check(pumpUntil([&] {
                              return manager->runningGames().isEmpty() && activeLaunchCount() == 0;
                          }, 15000),
                          "AJ9 关闭推荐内存测试会话");
                }
                qputenv("WTFML_AVAILABLE_MB", previousAvailable);
                if (!wasAuto) javaSettings->restoreManualMemory();

                // ---- AJ10 手动档低于整合包最低值：点「使用 6000 MB 启动」只管这一次 ----
                // 全局值足够启动，选中实例的独立值不足。若误用了全局内存，连确认框都不会出现。
                {
                    const bool wasAutoBefore = javaSettings->autoMemory();
                    if (wasAutoBefore) javaSettings->restoreManualMemory();  // 先回到手动档
                    javaSettings->setXmx(7168);
                    javaSettings->setXms(1024);
                    javaSettings->save();
                    const QString metaPath = instanceDir.filePath(QStringLiteral("wtfml.meta"));
                    QJsonObject meta = QJsonDocument::fromJson(readBytesAt(metaPath)).object();
                    meta.insert(QStringLiteral("autoMemory"), false);
                    meta.insert(QStringLiteral("xmx"), 4096);
                    meta.insert(QStringLiteral("xms"), 768);
                    writeFileAt(metaPath, QJsonDocument(meta).toJson(QJsonDocument::Compact));
                    writeFileAt(instanceDir.filePath(QStringLiteral("config/memorysettings.json")),
                                R"json({"minimumClient":{"minimumClient":6000}})json");
                    qputenv("WTFML_AVAILABLE_MB", "16000");
                    const QString packTitle = QStringLiteral("整合包内存分配偏低");
                    {
                        const auto answered = startWith({2, 0});
                        const auto games = manager->runningGames();
                        const QString detail = answered.isEmpty() ? QString() : answered.constFirst().text;
                        check(titlesOf(answered) == QStringList({packTitle}) && games.size() == 1 &&
                                  games.first().xmxMb == 6000,
                              "AJ10 手动档 4096 低于整合包最低 6000：点「使用 6000 MB 启动」这次按 6000 起",
                              titlesOf(answered).join(QStringLiteral(" | ")));
                        check(detail.contains(QStringLiteral("本次启动最多分配 4096 MB 内存，"
                                                             "整合包最低需要 6000 MB。")) &&
                                  detail.contains(QStringLiteral("本次按 6000 MB 启动")) &&
                                  !detail.contains(QStringLiteral("主页选中")),
                              "AJ10 弹窗写明实例分配值、整合包最低值和本次调整", detail);
                        check(finishMemoryTestGame(), "AJ10 关闭临时调高内存的会话");
                    }
                    {
                        const auto saved = javaOverrideFromJson(
                            QJsonDocument::fromJson(readBytesAt(metaPath)).object());
                        check(saved.autoMemory == false && saved.xmx == 4096 && saved.xms == 768,
                              "AJ10 临时调高内存后仍保留实例原有的手动分配");
                        const GlobalJavaSettings persisted;
                        check(!javaSettings->autoMemory() && javaSettings->xmx() == 7168 &&
                                  javaSettings->xms() == 1024 && !persisted.autoMemory() &&
                                  persisted.xmx() == 7168 && persisted.xms() == 1024,
                              "AJ10 全局设置和盘上保存的内存仍是 7168 / 1024");
                    }
                    {
                        const auto answered = startWith({1, 0});
                        const auto games = manager->runningGames();
                        check(titlesOf(answered) == QStringList({packTitle}) && games.size() == 1 &&
                                  games.first().xmxMb == 4096,
                              "AJ10 再次启动选「仍要启动」按实例的 4096 MB 分配",
                              titlesOf(answered).join(QStringLiteral(" | ")));
                        check(finishMemoryTestGame(), "AJ10 关闭按实例原值启动的会话");
                    }
                    {
                        // 点「取消」（下标 0）：不启动，也不多弹别的框。
                        const auto answered = startWith({0});
                        check(titlesOf(answered) == QStringList({packTitle}) &&
                                  manager->runningGames().isEmpty(),
                              "★ AJ10 再启动还会问一次（不记进实例设置）",
                              titlesOf(answered).join(QStringLiteral(" | ")));
                    }
                    {
                        meta.insert(QStringLiteral("jvmArgs"), QJsonArray{QStringLiteral("-Xms5G")});
                        writeFileAt(metaPath, QJsonDocument(meta).toJson(QJsonDocument::Compact));
                        const auto answered = startWith({0});
                        check(titlesOf(answered) == QStringList{QStringLiteral("内存设置冲突")} &&
                                  manager->runningGames().isEmpty(),
                              "AJ10 手写初始堆高于实例最大值时给出原因并停止启动",
                              titlesOf(answered).join(QStringLiteral(" | ")));
                    }
                    {
                        // 追加的堆大小超过整合包最低值，启动检查和运行会话都应使用它。
                        meta.insert(QStringLiteral("jvmArgs"), QJsonArray{QStringLiteral("-Xmx6656m")});
                        writeFileAt(metaPath, QJsonDocument(meta).toJson(QJsonDocument::Compact));
                        const auto answered = startWith({0});
                        const auto games = manager->runningGames();
                        check(answered.isEmpty() && games.size() == 1 && games.first().xmxMb == 6656,
                              "AJ10 手写 Xmx 满足整合包要求，直接启动并按 6656 MB 记录会话",
                              titlesOf(answered).join(QStringLiteral(" | ")));
                        check(finishMemoryTestGame(), "AJ10 关闭手写 Xmx 的会话");
                    }
                    qputenv("WTFML_AVAILABLE_MB", previousAvailable);
                    if (!wasAutoBefore) {
                        javaSettings->restoreManualMemory();
                    } else {
                        javaSettings->setAutoMemory(true);
                    }
                }
            } else {
                check(false, "AJ9 整合包内存选择测试前置条件");
            }
        }
    }

    TokenStore::clear(TokenStore::microsoftKey());
    TokenStore::clear(TokenStore::minecraftKey());
    TokenStore::clear(TokenStore::accountsKey());
    TokenStore::clear(TokenStore::currentUuidKey());
    check(AccountStore::accounts().isEmpty() && AccountStore::activeUuid().isEmpty(),
          "AJ8 这一节加的账号清干净了（后面不该知道它存在过）");

    for (const QString &key : memoryKeys) {
        if (memoryBefore.contains(key)) sandbox.setValue(key, memoryBefore.value(key));
        else sandbox.remove(key);
    }
    sandbox.setValue(QStringLiteral("Launcher/Folders"), foldersBefore);
    sandbox.setValue(QStringLiteral("Launcher/CurrentFolder"), currentBefore);
    sandbox.sync();
    AppPaths::setMinecraftDir(originalDir);
    check(AppPaths::minecraftDir() == originalDir, "AJ8 数据根目录换回来了");
}

