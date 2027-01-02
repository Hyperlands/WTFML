#include "Support.hpp"
#include "controllers/ActivityCenterController.hpp"
#include "controllers/AgentHandoffPicker.hpp"
#include "controllers/CrashReportController.hpp"
#include "controllers/GameSessionController.hpp"
#include "controllers/LaunchHistoryController.hpp"
#include "tasks/TaskHistory.hpp"
void runGameCrashTests() {
    const QString ledgerPath =
        AppPaths::defaultMinecraftDir() + QStringLiteral("/wtfml.tasks");
    const auto crashTasks = [&ledgerPath]() {
        QList<Tasks::TaskSnapshot> found;
        for (const Tasks::TaskSnapshot &task : Tasks::load(ledgerPath)) {
            if (task.kind == Tasks::TaskKind::Crash) {
                found.append(task);
            }
        }
        return found;
    };
    // 账本上**已经有的**那些号。挑"这一发新补出来的那一条"靠它，而不是靠位置 ——
    // 这一本账是同一个可执行文件里所有节一起写的、而且**跨运行留着**（见上面那一段），
    // 位置会随别的节写了什么而变。顺带把 `TaskHistory.hpp` 那句「第 0 条是最近的」也
    // 绕开了：按位置取的话，`last()` 拿到的是**最老**的那一条（地雷就在那儿）。
    const auto crashIds = [&ledgerPath]() {
        QSet<quint64> ids;
        for (const Tasks::TaskSnapshot &task : Tasks::load(ledgerPath)) {
            if (task.kind == Tasks::TaskKind::Crash) {
                ids.insert(task.id);
            }
        }
        return ids;
    };
    // 跑之前没有、跑之后有的那一条。正常只该有一条；真出了两条就按文件顺序取**先遇到的**
    // 那一条（第 0 条是最近的 ⇒ 先遇到的更近）。
    const auto newCrash = [&ledgerPath](const QSet<quint64> &known) {
        Tasks::TaskSnapshot found;
        for (const Tasks::TaskSnapshot &task : Tasks::load(ledgerPath)) {
            if (task.kind == Tasks::TaskKind::Crash && !known.contains(task.id)) {
                found = task;
                break;
            }
        }
        return found;
    };
    const int baseline = crashTasks().size();

    // 一个"假 Java"：只有 `release`（`probeJavaMajorVersion()` 认的就是它里面的
    // JAVA_VERSION），**不需要**一个能跑的 java.exe —— 那一步根本走不到。
    QTemporaryDir jdkRoot;
    check(jdkRoot.isValid(), "T34.0 临时目录建出来了（摆那个假 Java）");
    if (!jdkRoot.isValid()) {
        return;
    }
    const QDir jdk(jdkRoot.path());
    jdk.mkpath(QStringLiteral("jdk17/bin"));
    writeFileAt(jdk.filePath(QStringLiteral("jdk17/bin/java.exe")), QByteArrayLiteral("stub"));
    writeFileAt(jdk.filePath(QStringLiteral("jdk17/release")),
                QByteArrayLiteral("JAVA_VERSION=\"17.0.9\"\n"));
    const QString javaPath = jdk.filePath(QStringLiteral("jdk17/bin/java.exe"));
    check(QFileInfo::exists(javaPath), "T34.0 那个假 Java 摆在盘上了");

    // 离线身份：MainWindow 构造末尾那次皮肤加载要走本地，这一节一个请求都不发。
    TokenStore::clear(TokenStore::microsoftKey());
    TokenStore::clear(TokenStore::minecraftKey());
    TokenStore::clear(TokenStore::accountsKey());
    TokenStore::clear(TokenStore::currentUuidKey());
    const QString accountName = QStringLiteral("T34User");
    QString offlineError;
    check(AccountStore::addOffline(accountName, &offlineError),
          "T34.0 建一个离线账号并设成当前身份", offlineError);

    {
        MainWindow w;
        w.show();
        QApplication::processEvents();

        // ---------- ① 崩溃那一趟：账本上补出一项 ----------
        //
        // 摆的现场是**三条提示凑齐**的那一种：要 Java 21 而实际用的是 17（两个数都有 ⇒
        // 说得出来）、崩在"坏内存"那一类上（装了加载器 ⇒ 口风指向模组）、以及这一趟
        // 压根没拿到游戏的输出（没有日志窗 ⇒ 明说少一份依据）。内存那一条**故意不摆**：
        // 它要跟这台机器的物理内存比，那个数在这里不可控（规则本身在 verify 的 ZP5）。
        const int crashSession = 4242;
        const QString crashInstance = QStringLiteral("1.199.1-T34崩溃");
        w.seedSessionFactsForTest(crashSession, crashInstance, QStringLiteral("T34崩溃目标"), 21,
                                  javaPath, 0, 0, QStringLiteral("Fabric"),
                                  QStringLiteral("0.15.11"));
        const QSet<quint64> beforeCrash = crashIds();
        const bool invoked =
            QMetaObject::invokeMethod(&w, "onGameFinished", Qt::DirectConnection,
                                      Q_ARG(int, crashSession), Q_ARG(int, -1073741819),
                                      Q_ARG(QProcess::ExitStatus, QProcess::CrashExit));
        check(invoked, "★ T34.1 onGameFinished 那一槽真的打进去了");

        QList<Tasks::TaskSnapshot> after = crashTasks();
        check(after.size() == baseline + 1,
              "★★ T34.1 崩溃退出 ⇒ 账本上**多出一项**「游戏异常退出」",
              QStringLiteral("%1 → %2").arg(baseline).arg(after.size()));
        if (after.size() == baseline + 1) {
            const Tasks::TaskSnapshot crash = newCrash(beforeCrash);
            check(crash.state == Tasks::TaskState::Failed,
                  "★ T34.1 它是**失败**收尾的（底栏那颗红点靠这个亮起来）");
            check(crash.title == QStringLiteral("游戏异常退出 / T34崩溃目标"),
                  "★ T34.1 标题里带着**用户认得的那个名字**", crash.title);
            check(crash.targetId == crashInstance,
                  "★ T34.1 targetId = 实例 id（「打开目标位置」那一颗要照它开目录）",
                  crash.targetId);
            // 那一句原因 = 概括 + 空行 + 那几条提示（并成**一整块**：「复制摘要」复制的就是它）。
            check(crash.errorSummary.startsWith(
                      QStringLiteral("「T34崩溃目标」崩溃退出（0xC0000005（内存访问冲突））。")),
                  "★★ T34.1 第一句说的是谁、怎么退的（退出码写成人话）",
                  crash.errorSummary.left(60));
            check(crash.errorSummary.contains(QStringLiteral("要求 Java 21"))
                      && crash.errorSummary.contains(QStringLiteral("实际使用的是 Java 17")),
                  "★★ T34.1 「Java 版本对不上」那一条在（两个数都是现算的：要的来自会话事实、"
                  "用的来自那个假 release 文件）",
                  crash.errorSummary);
            check(crash.errorSummary.contains(QStringLiteral("模组")),
                  "★ T34.1 装了加载器 ⇒ 崩在坏内存上那句话指向模组（不是「驱动」）",
                  crash.errorSummary);
            check(crash.errorSummary.contains(QStringLiteral("未生成日志")),
                  "★ T34.1 这一趟没有日志窗 ⇒ 明说少一份依据（而不是假装日志干净）");
        }

        // ---------- ② 以 0 正常退出：一项都不补 ----------
        //
        // 要求的是「游戏**异常**退出后…」—— 跑得好好的退出一项都不该冒出来。
        QMetaObject::invokeMethod(&w, "onGameFinished", Qt::DirectConnection,
                                  Q_ARG(int, 4243), Q_ARG(int, 0),
                                  Q_ARG(QProcess::ExitStatus, QProcess::NormalExit));
        check(crashTasks().size() == baseline + 1,
              "★★ T34.2 以 0 正常退出 ⇒ 一条都不补（判据是 isAbnormal()）",
              QString::number(crashTasks().size()));

        // ---------- ③ 非崩溃、但退出码非 0：也算异常 ----------
        const int quietSession = 4244;
        w.seedSessionFactsForTest(quietSession, QStringLiteral("1.199.2-T34安静"),
                                  QStringLiteral("T34安静退出"), 17, javaPath, 0, 0, QString(),
                                  QString());
        const QSet<quint64> beforeQuiet = crashIds();
        QMetaObject::invokeMethod(&w, "onGameFinished", Qt::DirectConnection,
                                  Q_ARG(int, quietSession), Q_ARG(int, 1),
                                  Q_ARG(QProcess::ExitStatus, QProcess::NormalExit));
        QList<Tasks::TaskSnapshot> quiet = crashTasks();
        check(quiet.size() == baseline + 2,
              "★ T34.3 非崩溃、但退出码是 1 ⇒ 也算异常退出，补一项",
              QString::number(quiet.size()));
        if (quiet.size() == baseline + 2) {
            const Tasks::TaskSnapshot added = newCrash(beforeQuiet);
            check(added.errorSummary.startsWith(
                      QStringLiteral("「T34安静退出」以非 0 退出码结束（1）。")),
                  "★ T34.3 这一档说的是「以非 0 退出码结束」，**不是**「崩溃退出」",
                  added.errorSummary.left(60));
        }

        // ---------- ④ 那一份启动事实是**用掉就删**的 ----------
        //
        // 盯着这一条是因为 `m_sessionLaunchFacts` 不清会随开过的实例数一直长（和
        // `m_sessionDisplayNames` 同一个理由）。同一个会话号再来一发，那一份已经没了 ⇒
        // 出来的就是"只知道退出码"的一份：名字退回没有、标题里那个实例也不在了。
        const QSet<quint64> beforeAgain = crashIds();
        QMetaObject::invokeMethod(&w, "onGameFinished", Qt::DirectConnection,
                                  Q_ARG(int, quietSession), Q_ARG(int, 1),
                                  Q_ARG(QProcess::ExitStatus, QProcess::NormalExit));
        QList<Tasks::TaskSnapshot> again = crashTasks();
        check(again.size() == baseline + 3,
              "★ T34.4 同一个会话号再来一发 ⇒ 又补一项（这一槽本身不认「这号跑过没有」）",
              QString::number(again.size()));
        if (again.size() == baseline + 3) {
            const Tasks::TaskSnapshot added = newCrash(beforeAgain);
            check(added.title == QStringLiteral("游戏异常退出")
                      && added.errorSummary.startsWith(
                          QStringLiteral("游戏以非 0 退出码结束（1）。")),
                  "★★ T34.4 这一发手上没有任何会话事实了（名字那一份**用掉就删**）—— "
                  "标题退回没有实例、那句概括也不带名字",
                  added.title);
        }

        // ---------- ⑤ 用户从任务中心主动停止：强杀形状也不算异常 ----------
        // Windows 上 QProcess::kill() 通常给 CrashExit / 非零码；这里钉的是“谁要求停的”，
        // 不能只看进程退出形状，否则用户自己的停止动作会制造一条失败任务和红点。
        const int stoppedSession = 4245;
        w.seedSessionFactsForTest(stoppedSession, QStringLiteral("1.199.3-T34主动停止"),
                                  QStringLiteral("T34主动停止"), 17, javaPath, 0, 0,
                                  QString(), QString());
        w.markGameStopRequestedForTest(stoppedSession);
        QMetaObject::invokeMethod(&w, "onGameFinished", Qt::DirectConnection,
                                  Q_ARG(int, stoppedSession), Q_ARG(int, -1),
                                  Q_ARG(QProcess::ExitStatus, QProcess::CrashExit));
        check(crashTasks().size() == baseline + 3,
              "★★ T34.5 用户主动停止 ⇒ 即使是 CrashExit / 非零码也不补异常退出任务",
              QString::number(crashTasks().size()));

        // ---------- ⑥ 出过话的崩溃：没有日志窗也要带着那段日志 ----------
        const int talkativeSession = 4246;
        w.seedSessionFactsForTest(talkativeSession, QStringLiteral("1.199.4-T34出过话"),
                                  QStringLiteral("T34出过话"), 17, javaPath, 0, 0,
                                  QStringLiteral("Fabric"), QStringLiteral("0.15.11"));
        QMetaObject::invokeMethod(&w, "onProcessOutput", Qt::DirectConnection,
                                  Q_ARG(int, talkativeSession),
                                  Q_ARG(QString, QStringLiteral("[12:00:00] [main/ERROR] boom\n")));
        const QSet<quint64> beforeTalkative = crashIds();
        QMetaObject::invokeMethod(&w, "onGameFinished", Qt::DirectConnection,
                                  Q_ARG(int, talkativeSession), Q_ARG(int, -1073741819),
                                  Q_ARG(QProcess::ExitStatus, QProcess::CrashExit));
        check(crashTasks().size() == baseline + 4,
              "★ T34.6 出过话的崩溃照样补一项",
              QString::number(crashTasks().size()));
        if (crashTasks().size() == baseline + 4) {
            const Tasks::TaskSnapshot added = newCrash(beforeTalkative);
            check(!added.errorSummary.contains(QStringLiteral("未生成日志")),
                  "★★ T34.6 进程输出有底账（和日志窗无关）⇒ 不再说「一行都没收到」",
                  added.errorSummary);
        }

        // ---------- ⑦ #151：退出码 0，但本次日志有 Forge 加载失败特征 → 判为异常 ----------
        const int forgeFailSession = 4247;
        w.seedSessionFactsForTest(forgeFailSession, QStringLiteral("1.20.1-T34Forge失败"),
                                  QStringLiteral("T34Forge加载失败"), 17, javaPath, 0, 0,
                                  QStringLiteral("Forge"), QStringLiteral("47.3.0"));
        QMetaObject::invokeMethod(
            &w, "onProcessOutput", Qt::DirectConnection, Q_ARG(int, forgeFailSession),
            Q_ARG(QString,
                  QStringLiteral("[15:50:52] [main/ERROR]: Missing or unsupported mandatory dependencies:\n"
                                 "net.minecraftforge.fml.ModLoadingException: Mod loading has failed\n")));
        const QSet<quint64> beforeForgeFail = crashIds();
        QMetaObject::invokeMethod(&w, "onGameFinished", Qt::DirectConnection,
                                  Q_ARG(int, forgeFailSession), Q_ARG(int, 0),
                                  Q_ARG(QProcess::ExitStatus, QProcess::NormalExit));
        check(crashTasks().size() == baseline + 5,
              "★★ T34.7 退出码 0 但日志含 Forge 加载失败特征 ⇒ 判为异常退出，补一项",
              QString::number(crashTasks().size()));
        if (crashTasks().size() == baseline + 5) {
            const Tasks::TaskSnapshot added = newCrash(beforeForgeFail);
            check(added.errorSummary.contains(QStringLiteral("模组加载失败并退出（退出码 0）"))
                      && added.errorSummary.contains(QStringLiteral("缺少前置模组")),
                  "★ T34.7 摘要写明模组加载失败且退出码 0，并保留缺前置提示",
                  added.errorSummary);
        }

        // ---------- ⑧ #151：退出码 0，只有早于本次启动的旧崩溃报告 → 判为正常退出 ----------
        const QString reportInstance = QStringLiteral("1.20.1-T34崩溃目录");
        const QString reportCrashDir =
            AppPaths::versionDir(reportInstance) + QStringLiteral("/crash-reports");
        QDir().mkpath(reportCrashDir);
        const qint64 sessionStartMs = QDateTime::currentMSecsSinceEpoch();
        const QString oldCrashPath =
            reportCrashDir + QStringLiteral("/crash-2020-01-01_00.00.00-client.txt");
        {
            QFile f(oldCrashPath);
            if (f.open(QIODevice::WriteOnly)) {
                f.write("---- Minecraft Crash Report ----\n");
                f.setFileTime(QDateTime::fromMSecsSinceEpoch(sessionStartMs - 60000),
                                    QFileDevice::FileModificationTime);
                f.close();
            }
        }
        const int oldReportSession = 4248;
        w.seedSessionFactsForTest(oldReportSession, reportInstance,
                                  QStringLiteral("T34旧崩溃报告"), 17, javaPath, 0, 0,
                                  QStringLiteral("Forge"), QStringLiteral("47.3.0"),
                                  sessionStartMs);
        QMetaObject::invokeMethod(&w, "onGameFinished", Qt::DirectConnection,
                                  Q_ARG(int, oldReportSession), Q_ARG(int, 0),
                                  Q_ARG(QProcess::ExitStatus, QProcess::NormalExit));
        check(crashTasks().size() == baseline + 5,
              "★★ T34.8 退出码 0 且只有早于本次启动的旧崩溃报告 ⇒ 判为正常退出，不补异常任务",
              QString::number(crashTasks().size()));

        // ---------- ⑨ #151：退出码 0，本次启动后新生成崩溃报告 → 判为异常 ----------
        const QString newCrashPath =
            reportCrashDir + QStringLiteral("/crash-2026-11-27_00.00.00-client.txt");
        {
            QFile f(newCrashPath);
            if (f.open(QIODevice::WriteOnly)) {
                f.write("---- Minecraft Crash Report ----\n");
                f.setFileTime(QDateTime::fromMSecsSinceEpoch(sessionStartMs + 1000),
                                    QFileDevice::FileModificationTime);
                f.close();
            }
        }
        const int newReportSession = 4249;
        w.seedSessionFactsForTest(newReportSession, reportInstance,
                                  QStringLiteral("T34新崩溃报告"), 17, javaPath, 0, 0,
                                  QStringLiteral("Forge"), QStringLiteral("47.3.0"),
                                  sessionStartMs);
        QMetaObject::invokeMethod(&w, "onGameFinished", Qt::DirectConnection,
                                  Q_ARG(int, newReportSession), Q_ARG(int, 0),
                                  Q_ARG(QProcess::ExitStatus, QProcess::NormalExit));
        check(crashTasks().size() == baseline + 6,
              "★ T34.8b 退出码 0 但本次启动后新生成了崩溃报告 ⇒ 判为异常退出",
              QString::number(crashTasks().size()));
        QDir(AppPaths::versionDir(reportInstance)).removeRecursively();

        // ---------- ⑩ 接回来的会话（启动器重启后仍在跑的那一局）异常退出 ⇒ 照样补一项 ----------
        //
        // 这一局当初也是从启动器里启动的：它崩了同样要能交给智能体。手上没有输出管道、没有
        // 启动事实，只有会话账带过来的实例 id、名字、退出码与启动时刻。
        const int adoptedSession = 4250;
        const QString adoptedInstance = QStringLiteral("1.199.5-T34接回");
        const QString adoptedName = QStringLiteral("T34接回的那一局");
        const QSet<quint64> beforeAdopted = crashIds();
        const QString gameRoot = AppPaths::minecraftDir();
        const QString originalAccount = QStringLiteral("T34-Account");
        const auto finishAdopted = [&](int session, const QString &instance, int code,
                                       qint64 start, const QString &root) {
            return QMetaObject::invokeMethod(
                &w, "onAdoptedSessionFinished", Qt::DirectConnection, Q_ARG(int, session),
                Q_ARG(QString, adoptedName), Q_ARG(QString, instance), Q_ARG(int, code),
                Q_ARG(qint64, start), Q_ARG(QString, root), Q_ARG(QString, originalAccount));
        };
        const qint64 adoptedStart = QDateTime::currentMSecsSinceEpoch() - 5000;
        const bool adoptedInvoked = finishAdopted(adoptedSession, adoptedInstance, -1, adoptedStart, gameRoot);
        check(adoptedInvoked, "★ T34.10 onAdoptedSessionFinished 那一槽真的打进去了");
        check(crashTasks().size() == baseline + 7,
              "★★ T34.10 接回来的会话以 -1 退出 ⇒ 账本上**多出一项**「游戏异常退出」",
              QStringLiteral("%1 → %2").arg(baseline + 6).arg(crashTasks().size()));
        auto *crashController = w.findChild<CrashReportController *>();
        if (crashTasks().size() == baseline + 7 && crashController != nullptr) {
            const Tasks::TaskSnapshot added = newCrash(beforeAdopted);
            check(added.title == QStringLiteral("游戏异常退出 / T34接回的那一局")
                      && added.targetId == adoptedInstance,
                  "★★ T34.10 标题与 targetId 用的都是接回来那一份的实例（名字与 id 随信号带过来）",
                  added.title);
            const CrashReportController::AgentHandoff handoff =
                crashController->agentHandoff(QString::number(added.id));
            check(handoff.available && handoff.instanceId == adoptedInstance
                      && handoff.context.contains(adoptedName),
                  "★★ T34.10 这一笔照样能交给智能体（实例 id + 摘要）",
                  handoff.context.left(60));
        }

        // ---------- ⑪ 接回来的会话以 0 正常退出：一项都不补 ----------
        check(finishAdopted(4251, adoptedInstance, 0, adoptedStart, gameRoot),
              "T34.11 正常退出信号送达");
        check(crashTasks().size() == baseline + 7,
              "★★ T34.11 接回来的会话以 0 正常退出 ⇒ 一条都不补",
              QString::number(crashTasks().size()));

        // ---------- ⑫ 接回来的会话退出码 0，但实例日志里有加载器报的原文 ⇒ 判为异常 ----------
        const QString adoptedFailInstance = QStringLiteral("1.199.6-T34接回加载失败");
        const QString adoptedLogDir = AppPaths::versionDir(adoptedFailInstance) + QStringLiteral("/logs");
        QDir().mkpath(adoptedLogDir);
        writeFileAt(adoptedLogDir + QStringLiteral("/latest.log"),
                    QByteArrayLiteral("[15:50:52] [main/ERROR]: Missing or unsupported mandatory dependencies:\n"
                                      "net.minecraftforge.fml.ModLoadingException: Mod loading has failed\n"));
        const QSet<quint64> beforeAdoptedFail = crashIds();
        check(finishAdopted(4252, adoptedFailInstance, 0, adoptedStart, gameRoot),
              "T34.12 模组加载失败的进程结束信号送达");
        check(crashTasks().size() == baseline + 8,
              "★★ T34.12 接回来的会话退出码 0 但实例日志里有模组加载失败原文 ⇒ 判为异常，补一项",
              QString::number(crashTasks().size()));
        if (crashTasks().size() == baseline + 8) {
            const Tasks::TaskSnapshot added = newCrash(beforeAdoptedFail);
            check(added.targetId == adoptedFailInstance
                      && added.errorSummary.contains(QStringLiteral("模组加载失败")),
                  "★ T34.12 摘要写明模组加载失败（证据是实例自己写的那份 latest.log）",
                  added.errorSummary.left(60));
        }
        // 同一份错误文本，缺少可信的时间或目录关联就不能当成本次退出的证据。
        check(finishAdopted(4253, adoptedFailInstance, 0, 0, gameRoot)
                  && finishAdopted(4254, adoptedFailInstance, 0, adoptedStart, jdkRoot.path())
                  && crashTasks().size() == baseline + 8,
              "T34.12a 接回会话缺启动时刻或游戏根已经切换，忽略同名日志");
        const QString latest = adoptedLogDir + QStringLiteral("/latest.log");
        QFile stale(latest);
        const bool backdated = stale.open(QIODevice::ReadWrite)
            && stale.setFileTime(QDateTime::fromMSecsSinceEpoch(adoptedStart - 60000),
                                 QFileDevice::FileModificationTime);
        stale.close();
        check(backdated && finishAdopted(4255, adoptedFailInstance, 0, adoptedStart, gameRoot)
                  && crashTasks().size() == baseline + 8,
              "T34.12b 上一局留下的模组加载错误不能把正常退出判成崩溃");
        writeFileAt(latest, QByteArrayLiteral("ModLoadingException: Mod loading has failed")
                                + QByteArray(4 * 1024 * 1024, ' '));
        check(finishAdopted(4256, adoptedFailInstance, 0, adoptedStart, gameRoot)
                  && crashTasks().size() == baseline + 8,
              "T34.12c 接回只检查实例日志末尾 4 MiB");
        {
            // 选路径期间替换实例日志。只有选完才读取，才能识别这次变化并回退到接回时的尾段。
            ActivityCenterController ledger;
            ledger.tasks()->setHistoryPath(jdk.filePath(QStringLiteral("t34-export.json")));
            const QString destination = jdk.filePath(QStringLiteral("t34-export.log"));
            const QByteArray marker = QByteArrayLiteral("\nT34-retained ") + originalAccount.toUtf8();
            const QByteArray tail = QByteArray(4 * 1024 * 1024 - marker.size(), ' ') + marker;
            const QByteArray original = QByteArrayLiteral("T34-earlier\n") + tail;
            writeFileAt(latest, original);
            bool cancel = true;
            QString exported;
            CrashReportController::Host exportHost;
            exportHost.log = [&](const QString &message) { exported = message; };
            exportHost.chooseLogExportPath = [&](const QString &) {
                if (cancel) return QString();
                writeFileAt(latest, QByteArrayLiteral("T34-replaced"));
                return destination;
            };
            CrashReportController exporter(&ledger, nullptr, nullptr, exportHost);
            CrashReportController::LaunchFacts facts;
            facts.adopted = true;
            facts.instanceId = adoptedFailInstance;
            facts.accountName = originalAccount;
            facts.gameScope = Tasks::currentGameScope();
            facts.startedAtMs = adoptedStart;
            facts.logBytes = original.size();
            const QString key = QString::number(exporter.report(0, -1, false, facts, {}, QString::fromUtf8(tail)));
            exporter.exportFullLog(key);
            check(!QFileInfo::exists(destination) && exported.isEmpty(),
                  "T34.12e 取消日志保存时不写文件也不报成功");
            cancel = false;
            exporter.exportFullLog(key);
            QFile saved(destination);
            const auto body = saved.open(QIODevice::ReadOnly) ? saved.readAll() : QByteArray();
            check(body.contains("T34-retained") && !body.contains(originalAccount.toUtf8()) &&
                      !body.contains("T34-earlier") && !body.contains("T34-replaced") &&
                      body.contains("4 MiB") && exported.contains(QStringLiteral("仅导出日志末尾 4 MiB")) &&
                      !exported.contains(QStringLiteral("完整日志")),
                  "T34.12e 原日志在保存框期间变化，只导出脱敏尾段且成功提示说明范围", exported);
        }
        auto *history = w.findChild<LaunchHistoryController *>();
        check(history != nullptr, "T34.12d 找到启动历史控制器");
        if (history) {
            writeFileAt(latest, QByteArrayLiteral("Missing or unsupported mandatory dependencies:"));
            history->recordStart(adoptedFailInstance, adoptedName, QString(), QuickPlay::Target{}, adoptedStart + 1000);
            check(finishAdopted(4257, adoptedFailInstance, 0, adoptedStart, gameRoot)
                      && crashTasks().size() == baseline + 8,
                  "T34.12d 同一实例有重叠运行时段，不能从共享日志判断是哪一局异常");
            history->recordFinish(adoptedStart + 1000, LaunchHistoryController::resultFor(false, false),
                                  QDateTime::currentMSecsSinceEpoch(), -1, 0);
        }
        QDir(AppPaths::versionDir(adoptedFailInstance)).removeRecursively();

        // ---------- ⑬ 崩溃那一刻界面看不见（收进托盘 / HUD / 「启动后」那三档）⇒ 卡片排队，不丢 ----------
        //
        // 验证工程里卡片默认是被抑制的（main.cpp 里那两行）；这一小节临时放开一次，只量
        // 「排上队没有」，不等人点 —— 摆出来之前就把抑制恢复，队列随即清空。
        if (crashController != nullptr) {
            qunsetenv("WTFML_SUPPRESS_CRASH_DIALOG");
            QCoreApplication::instance()->setProperty("wtfml.suppressCrashDialog", false);
            w.hide();
            QApplication::processEvents();
            // 前提不成立就不往下走：抑制放开之后一张摆得出来的卡片会开嵌套事件循环，没人点就卡住这一节。
            const bool hidden = !crashController->canShowCrashDialog();
            check(hidden, "★ T34.13 界面藏起来 ⇒ 现在摆不了卡片");
            if (hidden) {
                CrashReportController::LaunchFacts hiddenFacts;
                hiddenFacts.instanceId = QStringLiteral("1.199.7-T34藏起来");
                hiddenFacts.instanceName = QStringLiteral("T34藏起来时崩的");
                const Tasks::TaskId hiddenId =
                    crashController->report(0, -1, false, hiddenFacts, QString(), QString());
                QApplication::processEvents();  // report() 里那一发 singleShot(0) 在这一轮排上队
                check(crashController->pendingDialogIds().contains(hiddenId),
                      "★★ T34.13 崩溃那一刻界面看不见 ⇒ 卡片排着队，不丢",
                      QStringLiteral("排队 %1 张").arg(crashController->pendingDialogIds().size()));
            }
            // 单独的任务账本和无覆盖层的宿主，模拟任务详情页选完对话后异步转发。
            ActivityCenterController isolated;
            isolated.tasks()->setHistoryPath(jdk.filePath(QStringLiteral("t34-crash.json")));
            int forwarded = 0;
            bool accept = false;
            CrashReportController::Host host;
            host.askAgent = [&](const QString &, const QString &instance, const QString &, const QString &) {
                ++forwarded;
                return accept && instance == adoptedInstance;
            };
            CrashReportController queue(&isolated, nullptr, nullptr, host);
            CrashReportController::LaunchFacts queued;
            queued.instanceId = adoptedInstance;
            queued.gameScope = Tasks::currentGameScope();
            const auto pending = queue.report(0, -1, false, queued, {}, {});
            const auto key = QString::number(pending);
            QApplication::processEvents();
            check(queue.pendingDialogIds().contains(pending) && queue.requestAgentHandoff(key, [] {}),
                  "T34.13a 选完对话后保留排队卡片直到接收成功");
            QApplication::processEvents();
            check(forwarded == 1 && queue.pendingDialogIds().contains(pending),
                  "T34.13b 智能体拒绝接收时保留排队卡片");
            accept = true;
            check(queue.requestAgentHandoff(key, [] {}), "T34.13c 允许再次交接");
            AppPaths::setMinecraftDir(jdkRoot.path());
            QApplication::processEvents();
            check(forwarded == 1 && !queue.agentHandoff(key).available
                      && queue.pendingDialogIds().contains(pending),
                  "T34.13c 排队后切换目录，不交给同名实例");
            AppPaths::setMinecraftDir(gameRoot);
            check(queue.requestAgentHandoff(key, [] {}), "T34.13d 切回原目录允许重试");
            QApplication::processEvents();
            check(forwarded == 2 && queue.pendingDialogIds().isEmpty(),
                  "T34.13d 接收成功后移除待展示卡片");
            qputenv("WTFML_SUPPRESS_CRASH_DIALOG", QByteArrayLiteral("1"));
            QCoreApplication::instance()->setProperty("wtfml.suppressCrashDialog", true);
            crashController->flushPendingDialogs();
            check(crashController->pendingDialogIds().isEmpty(),
                  "★ T34.13 抑制恢复后队列清空（不会在后面某一节里弹出一张没人点的卡片）");
            // 这一节把主窗口藏起来了：后面的小节要量界面、摆卡片，藏着的窗口会让它们全落空。
            w.show();
            QApplication::processEvents();
        }

        // ---------- ⑭ 内存里没有那笔记录了（重启启动器后读回来的那一行）⇒ 账本那几行也够 ----------
        auto *activity = w.findChild<ActivityCenterController *>();
        if (crashController != nullptr && activity != nullptr) {
            const QString ledgerInstance = QStringLiteral("1.199.8-T34账本");
            const Tasks::TaskId ledgerOnly = activity->begin(
                Tasks::TaskKind::Crash, QStringLiteral("游戏异常退出 / T34账本那一行"),
                ledgerInstance,
                {{QStringLiteral("收集退出信息"), Tasks::TaskStepState::Done, QStringLiteral("-1")}});
            activity->finish(ledgerOnly, false,
                             QStringLiteral("「T34账本那一行」以非 0 退出码结束（-1）。"), false);
            const CrashReportController::AgentHandoff handoff =
                crashController->agentHandoff(QString::number(ledgerOnly));
            check(handoff.available && handoff.instanceId == ledgerInstance
                      && handoff.context.contains(QStringLiteral("以非 0 退出码结束"))
                      && handoff.crashKey.isEmpty(),
                  "★★ T34.14 内存里没有那笔记录 ⇒ 账本上那一行照样能交给智能体（crashKey 空 = 每次另起会话）",
                  handoff.context.left(80));
            const auto beforeOtherRoot = crashIds();
            const bool otherFinished = finishAdopted(4258, ledgerInstance, -1, adoptedStart, jdkRoot.path());
            const auto otherCrash = newCrash(beforeOtherRoot);
            check(otherFinished && otherCrash.targetId == ledgerInstance
                      && otherCrash.gameScope == Tasks::gameScopeFor(jdkRoot.path())
                      && !crashController->agentHandoff(QString::number(otherCrash.id)).available,
                  "T34.14a 跨目录退出仍记入进程启动根，当前同名实例不能接收");
            AppPaths::setMinecraftDir(jdkRoot.path());
            const bool wrongRoot = crashController->agentHandoff(QString::number(ledgerOnly)).available;
            const bool matchingRoot = crashController->agentHandoff(QString::number(otherCrash.id)).available;
            AppPaths::setMinecraftDir(gameRoot);
            check(!wrongRoot && matchingRoot, "T34.14b 账本和内存记录都按启动目录核对");
            const QString reportOnly = QStringLiteral("1.199.10-T34接回报告");
            const auto reportDir = AppPaths::versionDir(reportOnly) + QStringLiteral("/crash-reports");
            QDir().mkpath(reportDir);
            const QString reportName = QStringLiteral("crash-2027-01-01_12.00.00-client.txt");
            const auto known = crashIds();
            writeFileAt(QDir(reportDir).filePath(reportName), QByteArrayLiteral("Crash report"));
            const bool reportFinished = finishAdopted(4259, reportOnly, 0, adoptedStart, gameRoot);
            const auto reportTask = newCrash(known);
            QDir(reportDir).remove(reportName);
            const auto preserved = crashController->agentHandoff(QString::number(reportTask.id));
            check(reportFinished && reportTask.targetId == reportOnly
                      && preserved.crashKey == reportOnly + QLatin1Char('|') + reportName,
                  "T34.14c 接回时认定的报告名在文件变化后仍可用于去重");
            QApplication::processEvents();  // 在恢复弹窗前先处理本项的排队回调
        }

        // ---------- ⑮ 崩溃卡片上点「使用智能体询问」⇒ 二级弹窗；「取消」回到卡片 ----------
        //
        // 卡片那一层现在多接一张二级弹窗（使用已有对话或新建对话）。这里量三件事：那张弹窗
        // 上面写的是哪一句，按「取消」之后是不是真的回到崩溃卡片（卡片重摆一次），以及重摆
        // 回来的那一张能不能只靠**点卡片外面**收掉。
        if (crashController != nullptr) {
            qunsetenv("WTFML_SUPPRESS_CRASH_DIALOG");
            QCoreApplication::instance()->setProperty("wtfml.suppressCrashDialog", false);
            QApplication::processEvents();
            const bool ready = crashController->canShowCrashDialog();
            check(ready, "★ T34.15 界面看得见、覆盖层空着 ⇒ 现在摆得了卡片");
            if (ready) {
                int cardShown = 0;
                int pickerShown = 0;
                QString pickerText;
                bool cardBackAfterCancel = false;
                bool pressedOutsideCard = false;
                auto *driver = new QTimer(qApp);
                QObject::connect(driver, &QTimer::timeout, driver, [&, driver] {
                    InlineMessageBox *box = currentPrompt();
                    if (box == nullptr) return;
                    const bool picker =
                        box->findChild<QPushButton *>(
                            AgentHandoffPicker::newConversationButtonName()) != nullptr;
                    if (picker) {
                        ++pickerShown;
                        recordPrompt(box);
                        pickerText = g_modalText;
                        if (QPushButton *cancel = box->buttonAt(0)) cancel->click();
                        else box->reject();
                        return;
                    }
                    ++cardShown;
                    if (cardShown == 1) {
                        clickPromptButton(1);  // 「使用智能体询问」
                        return;
                    }
                    cardBackAfterCancel = true;
                    // 重摆回来的这一张用**点卡片外面**收掉：这一档只该收起卡片（clickedIndex
                    // 停在 -1 ⇒ 不导出、不转交）。收掉发生在 `execPrompt()` 那层事件循环退出去
                    // 之后，所以断言摆在下面。
                    OverlayHost *host = currentOverlay();
                    if (host == nullptr) {
                        clickPromptButton(2);  // 兜底：找不到覆盖层就点「取消」
                        return;
                    }
                    const QRect cardRect = host->promptCardWidget() != nullptr
                                               ? host->promptCardWidget()->geometry()
                                               : QRect();
                    QPoint pressPoint;
                    for (const QPoint &candidate :
                         {QPoint(4, 4), QPoint(host->width() - 4, 4), QPoint(4, host->height() - 4),
                          QPoint(host->width() - 4, host->height() - 4)}) {
                        if (!cardRect.contains(candidate)) {
                            pressPoint = candidate;
                            break;
                        }
                    }
                    QMouseEvent press(QEvent::MouseButtonPress, QPointF(pressPoint),
                                      QPointF(pressPoint), Qt::LeftButton, Qt::LeftButton,
                                      Qt::NoModifier);
                    QApplication::sendEvent(host, &press);
                    pressedOutsideCard = true;
                });
                driver->start(10);
                // 兜底：万一哪一步没按预期走，别把这一节（和整个可执行文件）卡在嵌套事件循环里。
                auto *guard = new QTimer(qApp);
                guard->setSingleShot(true);
                QObject::connect(guard, &QTimer::timeout, guard, [&, driver] {
                    driver->stop();
                    if (InlineMessageBox *box = currentPrompt()) box->reject();
                });
                guard->start(10000);

                CrashReportController::LaunchFacts cardFacts;
                cardFacts.instanceId = QStringLiteral("1.199.9-T34二级弹窗");
                cardFacts.instanceName = QStringLiteral("T34二级弹窗");
                crashController->report(0, -1, false, cardFacts, QString(), QString());
                QApplication::processEvents();  // report() 里那一发 singleShot(0) 把卡片摆出来
                driver->stop();
                guard->stop();

                check(cardShown == 2 && pickerShown == 1,
                      "★★ T34.15 卡片上点「使用智能体询问」⇒ 摆出二级弹窗；按「取消」后卡片重摆",
                      QStringLiteral("卡片 %1 次 / 二级弹窗 %2 次").arg(cardShown).arg(pickerShown));
                check(pickerText == QStringLiteral("使用已有对话或新建对话"),
                      "★★ T34.15 二级弹窗上面那句是「使用已有对话或新建对话」", pickerText);
                check(cardBackAfterCancel, "★ T34.15 「取消」之后回到上一级（崩溃卡片）");
                check(pressedOutsideCard && currentPrompt() == nullptr,
                      "★★ T34.15 点卡片外面只把卡片收掉（不导出、不转交、不再重摆）",
                      QStringLiteral("点外面 %1 / 卡片 %2 次")
                          .arg(pressedOutsideCard ? 1 : 0)
                          .arg(cardShown));
            }
            qputenv("WTFML_SUPPRESS_CRASH_DIALOG", QByteArrayLiteral("1"));
            QCoreApplication::instance()->setProperty("wtfml.suppressCrashDialog", true);
            crashController->flushPendingDialogs();
            check(crashController->pendingDialogIds().isEmpty(),
                  "★ T34.15 抑制恢复后队列清空");
        }
    }

    TokenStore::clear(TokenStore::microsoftKey());
    TokenStore::clear(TokenStore::minecraftKey());
    TokenStore::clear(TokenStore::accountsKey());
    TokenStore::clear(TokenStore::currentUuidKey());
    check(AccountStore::accounts().isEmpty() && AccountStore::activeUuid().isEmpty(),
          "T34.9 这一节加的账号清干净了");
}

