#include "Support.hpp"
#include "controllers/JavaSettingsController.hpp"
#include "controllers/JavaRuntimeController.hpp"
#include <QSemaphore>
#include <atomic>
#include <memory>
void runJavaManageTests() {
    {
        struct ScanState { QSemaphore started, release; std::atomic<int> calls{0}, done{0}; };
        const auto state = std::make_shared<ScanState>();
        QMainWindow window;
        MainWindowUI ui(&window);
        GlobalJavaSettings settings;
        settings.setAutoSelectJava(false);
        settings.setJavaPath(QStringLiteral("fixture-java17"));
        JavaRuntimeController runtime;
        JavaSettingsController::Host host;
        host.scanJava = [state](const QString &) {
            ++state->calls;
            state->started.release();
            state->release.tryAcquire(1, 3000);
            ++state->done;
            return QMap<int, QString>{{17, QStringLiteral("fixture-java17")}, {8, QStringLiteral("fixture-java8")},
                                      {25, QStringLiteral("fixture-java25")}, {27, QStringLiteral("fixture-java27")},
                                      {21, QStringLiteral("fixture-java21")}};
        };
        int finished = 0;
        bool heartbeat = false;
        auto controller = std::make_unique<JavaSettingsController>(&ui, &settings, &runtime, &window, host);
        QObject::connect(controller.get(), &JavaSettingsController::discoveryFinished, &window, [&] { ++finished; });
        controller->refreshList();
        check(controller->discoveryPending() && state->started.tryAcquire(1, 1000),
              "T26.async 首次扫描已排到后台，刷新立即返回");
        QTimer::singleShot(0, &window, [&] { heartbeat = true; });
        QApplication::processEvents();
        check(heartbeat && finished == 0, "T26.async 扫描尚未返回时界面事件仍可处理");
        controller->refreshList();
        controller->refreshList();
        check(state->calls == 1, "T26.async 重复刷新不重复扫描");
        controller->resetDiscovery();
        state->release.release();
        const auto waitForWorker = [&](int count) {
            QElapsedTimer timer; timer.start();
            while (state->done < count && timer.elapsed() < 3000) {
                QApplication::processEvents(); QThread::msleep(1);
            }
            return state->done >= count;
        };
        check(waitForWorker(1), "T26.async 作废扫描正常退出");
        QApplication::processEvents();
        check(finished == 0 && !controller->discoveryPending(), "T26.async 换目录作废后旧回调不发布结果");
        state->release.release();
        controller->refreshList();
        QElapsedTimer wait;
        wait.start();
        while (controller->discoveryPending() && wait.elapsed() < 3000) {
            QApplication::processEvents(); QThread::msleep(1);
        }
        check(finished == 1 && state->calls == 2, "T26.async 重置后的新扫描可以发布并缓存");
        const auto *combo = ui.getJavaVersionCombo();
        QStringList entries;
        if (combo) {
            for (int i = 0; i < combo->count(); ++i) entries.append(combo->itemData(i).toString());
        }
        const QStringList expected{"__auto__", "fixture-java27", "fixture-java25", "fixture-java21",
                                   "fixture-java17", "fixture-java8", "__browse__", "__manage__"};
        check(combo && entries == expected && combo->currentData().toString() == "fixture-java17" &&
                  settings.javaPath() == "fixture-java17" && !settings.autoSelectJava(),
              "T26 全局 Java 按数字降序，自动置顶、指定和管理置底，保留原选择", entries.join(" | "));
        state->started.tryAcquire(); // 清掉第二轮通知。
        controller->resetDiscovery();
        controller->refreshList();
        check(state->started.tryAcquire(1, 1000), "T26.async 析构验收的扫描正在后台运行");
        controller.reset();
        state->release.release();
        check(waitForWorker(3), "T26.async 控制器销毁后工人可安全结束");
        QApplication::processEvents();
        check(finished == 1, "T26.async 销毁后不向旧页面发布回调");
    }
    const QString originalDir = AppPaths::minecraftDir();
    QTemporaryDir root;
    check(root.isValid(), "T26.0 临时数据根目录建出来了");
    if (!root.isValid()) {
        return;
    }

    QSettings sandbox;
    const QVariant foldersBefore = sandbox.value(QStringLiteral("Launcher/Folders"));
    const QVariant currentBefore = sandbox.value(QStringLiteral("Launcher/CurrentFolder"));
    const QVariant addedBefore = sandbox.value(QStringLiteral("Java/AddedPaths"));
    const QVariant javaPathBefore = sandbox.value(QStringLiteral("Java/Path"));
    const QVariant javaAutoBefore = sandbox.value(QStringLiteral("Java/AutoSelect"));
    const QVariant javaScanDirsBefore = sandbox.value(QStringLiteral("Java/ScanDirs"));
    const QVariant javaDownloadSourceBefore = sandbox.value(QStringLiteral("Java/DownloadSource"));
    const auto restoreSettings = [&] {
        sandbox.setValue(QStringLiteral("Launcher/Folders"), foldersBefore);
        sandbox.setValue(QStringLiteral("Launcher/CurrentFolder"), currentBefore);
        if (addedBefore.isValid()) sandbox.setValue(QStringLiteral("Java/AddedPaths"), addedBefore);
        else sandbox.remove(QStringLiteral("Java/AddedPaths"));
        sandbox.setValue(QStringLiteral("Java/Path"), javaPathBefore);
        sandbox.setValue(QStringLiteral("Java/AutoSelect"), javaAutoBefore);
        sandbox.setValue(QStringLiteral("Java/ScanDirs"), javaScanDirsBefore);
        sandbox.setValue(QStringLiteral("Java/DownloadSource"), javaDownloadSourceBefore);
        sandbox.sync();
        AppPaths::setMinecraftDir(originalDir);
    };
    sandbox.setValue(QStringLiteral("Launcher/Folders"), QStringList({root.path()}));
    sandbox.setValue(QStringLiteral("Launcher/CurrentFolder"), root.path());
    // 那两个 Java 键**删掉**（不是写个假值）：这一节要从"从没配过的用户"那一档出发 ——
    // 「自动」那个默认值唯一量得到的时刻就是它从没被写过的时候。
    sandbox.remove(QStringLiteral("Java/AddedPaths"));
    sandbox.remove(QStringLiteral("Java/Path"));
    sandbox.remove(QStringLiteral("Java/AutoSelect"));
    sandbox.sync();
    AppPaths::setMinecraftDir(root.path());

    // 造一份"装在游戏文件夹里"的运行时。
    //
    // **不摆 java.exe 的真身**：认主版本走的是它旁边那个 release 文件
    // （`JAVA_VERSION="17.0.12"`，见 GlobalJavaSettings::probeJavaMajorVersion），
    // 一个字节都不会去跑它 —— 所以这一步既不需要这台机器上真装着 Java，也不会冷启 JVM。
#ifdef Q_OS_LINUX
    const QString javaPath = QStringLiteral("/bin/java");
#else
    const QString javaPath = QStringLiteral("/bin/java.exe");
#endif
    const auto plantRuntime = [&](int major) {
        const QString dir = root.path() + QStringLiteral("/java/") + QString::number(major);
        QDir().mkpath(dir + QStringLiteral("/bin"));
        QFile exe(dir + javaPath);
        if (exe.open(QIODevice::WriteOnly)) {
            exe.write("fake");
            exe.close();
        }
        QFile release(dir + QStringLiteral("/release"));
        if (release.open(QIODevice::WriteOnly | QIODevice::Text)) {
            release.write(QByteArrayLiteral("JAVA_VERSION=\"") + QByteArray::number(major) +
                          QByteArrayLiteral(".0.12\"\n"));
            release.close();
        }
    };
    // 路径按 `scanLocalJavaVersions()` 那种拼法拼（`dir.absoluteFilePath(subdir +
    // "/bin/java.exe")`）—— 换个拼法（比如手写反斜杠）量出来的是"字符串不一样"，不是产品的事。
    const auto sandboxJava = [&](int major) {
        return QDir(root.path()).absoluteFilePath(
            QStringLiteral("java/%1").arg(major) + javaPath);
    };
    plantRuntime(17);
    const QString java17 = sandboxJava(17);

    {
        MainWindow w;
        w.show();
        QApplication::processEvents();

        MainWindowUI *ui = w.ui();
        OverlayHost *overlay = ui != nullptr ? ui->overlay() : nullptr;
        QTabWidget *tabs = ui != nullptr ? ui->getTabWidget() : nullptr;
        QComboBox *javaCombo = byObjectName<QComboBox>(&w, MainWindowUI::javaVersionComboName());
        check(overlay != nullptr && tabs != nullptr && javaCombo != nullptr,
              "T26.1 覆盖层 / 选项卡 / Java 版本下拉框都在");
        if (overlay == nullptr || tabs == nullptr || javaCombo == nullptr) {
            restoreSettings();
            return;
        }
        check(w.findChild<QPushButton *>(QStringLiteral("javaManageButton")) == nullptr,
              "T26.1 右上角重复的「Java 管理…」按钮已删除");
        check(javaCombo->itemText(0) == QStringLiteral("自动选择"),
              "T26.1 Java 版本下拉框第一项是「自动选择」", javaCombo->itemText(0));
        const int manageIndex = javaCombo->findData(QStringLiteral("__manage__"));
        check(manageIndex >= 0 && javaCombo->itemText(manageIndex) == QStringLiteral("Java 管理…"),
              "T26.1 管理页入口移到了下拉框末尾");

        // 这一页是**整页**，而且开页是**非阻塞**的（`OverlayHost::showPage()`）：点完那颗
        // 按钮 `openJavaManage()` 就返回了。所以量它得自己把事件转起来 —— 下面排的是一发
        // **反复重排**的定时器：哪一轮真看到那一页了再量，量完点页眉上那颗返回箭头收页。
        //
        // NOTE: **不能**用 `QTimer::singleShot(0, …)`：`openJavaManage()` 在切选项卡和
        // 摆页之前还有一句 `enterSyncWait()`，那一句自己会
        // `processEvents(ExcludeUserInputEvents)` —— 排出去的那一发会**在页面摆上
        // 去之前**就跑掉（那时候量到的是"没有这一页"）。
        bool probed = false;
        int ticks = 0;
        QTimer probe;
        probe.setInterval(10);
        QObject::connect(&probe, &QTimer::timeout, [&] {
            if (probed) {
                return;
            }
            ++ticks;
            OverlayHost *host = currentPageOverlay();
            auto *dialog = host != nullptr ? host->findChild<JavaManageDialog *>() : nullptr;
            if (dialog == nullptr) {
                // 兜底：这一页没开出来、屏幕上换成了别的（最可能是"先关掉现在这一页"那条
                // 提示），别把这一跑挂死在那儿。30 下 = 300 ms，够那一页摆上来了。
                if (ticks > 30) {
                    probe.stop();
                    if (OverlayHost *open = currentOverlay(); open != nullptr) {
                        open->closeOverlay();
                    }
                }
                return;
            }
            probed = true;
            probe.stop();

            // 开页后的扫描现在在后台线程跑。先等这一趟把结果灌回来再量四行；等待期间
            // Qt 事件循环照常工作，正是要验证的「界面不冻结」。
            //
            // NOTE: 等待上限给到 60 秒。常见安装位置（Program Files 那一整棵）走
            // `findJavaInRoots()`，它自己的预算是 20 秒；缓存冷的时候这一趟在装了 Android SDK
            // 这类大目录的机器上能跑满预算，等 5 秒只会量到「还没扫完」的半张表。
            QElapsedTimer initialScanWait;
            initialScanWait.start();
            auto *initialDetect =
                byObjectName<QPushButton>(dialog, JavaManageDialog::detectButtonName());
            while (initialDetect != nullptr && !initialDetect->isEnabled() &&
                   initialScanWait.elapsed() < 60000) {
                QApplication::processEvents(QEventLoop::AllEvents, 20);
                QThread::msleep(2);
            }

            // ---------- 页眉 + 左上角那颗返回键 ----------
            check(host->pageTitle() == dialog->titleText() && !dialog->titleText().isEmpty(),
                  "T26.2 页眉上写着「Java 管理」", host->pageTitle());
            auto *back = host->findChild<QPushButton *>(OverlayHost::overlayBackButtonName());
            check(back != nullptr && !back->isHidden(),
                  "★ T26.2 左上角那颗返回键露着 —— 这一页**自己不画**它，用户要的「左上角放一个"
                  "返回键」就是 OverlayHost 白送的那一颗（自己再摆一颗，屏幕上就有两个）");
            check(tabs->currentIndex() == MainWindowUI::settingsTabIndex(),
                  "T26.2 而且选项卡停在设置页上（这一页是从那儿开出来的，切走了它就整个收着）",
                  QStringLiteral("停在第 %1 颗").arg(tabs->currentIndex()));
            if (back != nullptr && host->width() > 0 && host->height() > 0) {
                const QPoint at = back->mapTo(host, QPoint(0, 0));
                check(at.x() < host->width() / 2 && at.y() < host->height() / 2,
                      "T26.2 而且它真在**左上角**（用户原话）",
                      QStringLiteral("(%1, %2)，内容区 %3x%4")
                          .arg(at.x())
                          .arg(at.y())
                          .arg(host->width())
                          .arg(host->height()));
            }

            // ---------- 顶上那一条「自动」 + 四行 ----------
            const QList<int> majors = JavaManageDialog::managedMajors();
            check(majors == QList<int>{25, 21, 17, 11, 8},
                  "T26.3 Java 管理包含 11，从新到旧排列",
                  QStringLiteral("%1 个").arg(majors.size()));
            auto *autoLabel = byObjectName<QLabel>(dialog, JavaManageDialog::autoLabelName());
            auto *autoUse =
                byObjectName<QPushButton>(dialog, JavaManageDialog::autoUseButtonName());
            check(autoLabel != nullptr && autoUse != nullptr,
                  "T26.3 顶上那一行「自动（按版本挑选）」和它那颗「选用」都在");
            check(autoLabel != nullptr &&
                      autoLabel->text() ==
                          JavaManageDialog::autoRowText() + JavaManageDialog::usedMarkText(),
                  "T26.3 这一趟是从「自动」出发的（沙盒里那两个键被删了 ⇒ 读出来就是默认那"
                  "一档），所以「（当前）」记号挂在它身上",
                  autoLabel == nullptr ? QString() : autoLabel->text());

            // 四行各自的三个控件。按**主版本号**去取（不是按下标）——行序将来再怎么挪，
            // 量到的还是那一行。
            QList<QLabel *> rowLabel;
            QList<QPushButton *> rowButton;
            QList<QPushButton *> rowUse;
            bool rowsFound = true;
            for (int major : majors) {
                QLabel *label =
                    byObjectName<QLabel>(dialog, JavaManageDialog::rowLabelName(major));
                QPushButton *button =
                    byObjectName<QPushButton>(dialog, JavaManageDialog::rowButtonName(major));
                QPushButton *use =
                    byObjectName<QPushButton>(dialog, JavaManageDialog::useButtonName(major));
                rowsFound = rowsFound && label != nullptr && button != nullptr && use != nullptr;
                rowLabel.append(label);
                rowButton.append(button);
                rowUse.append(use);
            }
            check(rowsFound,
                  "T26.3 四行各自的「版本：路径」+「选用」+「下载 / 重新下载」都找得到"
                  "（按 objectName 认 —— 那颗按钮的文字跟着装没装变，拿文字当身份会认错）");

            int onScreenMissing = 0;
            for (int i = 0; i < majors.size(); ++i) {
                QLabel *label = rowLabel.at(i);
                QPushButton *button = rowButton.at(i);
                QPushButton *use = rowUse.at(i);
                if (label == nullptr || button == nullptr || use == nullptr) {
                    continue;
                }
                // 装了没有**不能只看按钮文字**（那一格正是我们要验的东西）。所以反过来：
                // 先拿"这一行写的是不是「缺失」"判它装没装，再拿按钮文字 + 「选用」露不露
                // 去核对同一个判断 —— 三个来源对上了，这一行才是自洽的。
                const int major = majors.at(i);
                const bool missing =
                    label->text() == JavaManageDialog::rowText(major, QString());
                if (missing) {
                    ++onScreenMissing;
                }
                check(label->text().startsWith(JavaManageDialog::rowLabelText(major)) &&
                          button->text() == JavaManageDialog::rowButtonText(!missing) &&
                          use->isHidden() == missing,
                      QStringLiteral("T26.3 Java %1 那一行自洽：缺失 ⇒「下载」+ 没有「选用」；"
                                     "装了 ⇒「重新下载」+ 露着「选用」")
                          .arg(major),
                      label->text() + QStringLiteral(" / ") + button->text());
            }

            // 下面几条只看 Java 17 那一行：那一份是**这一节自己摆进沙盒的**
            // （`plantRuntime(17)`），扫盘一定认得出它 —— 另外三行装没装看这台机器，
            // 这一行不看这台机器上的任何东西。
            const int i17 = majors.indexOf(17);
            check(i17 >= 0 && rowLabel.at(i17) != nullptr &&
                      rowLabel.at(i17)->text() == JavaManageDialog::rowText(17, java17),
                  "★★ T26.4 沙盒里那份 Java 17 **认出来了**，而且路径是**原样写出来**的"
                  "（用户原话「Java21: C:\\...」）",
                  i17 < 0 || rowLabel.at(i17) == nullptr ? QString()
                                                         : rowLabel.at(i17)->text());
            check(i17 >= 0 && rowButton.at(i17) != nullptr &&
                      rowButton.at(i17)->text() == JavaManageDialog::rowButtonText(true),
                  "T26.4 装了的那一行，按钮写的是「重新下载」（**不是**「已安装」—— 这一页是"
                  "来**修**东西的：路径在、可那份打不开了，正是用户来这儿的原因）",
                  i17 < 0 || rowButton.at(i17) == nullptr ? QString()
                                                          : rowButton.at(i17)->text());

            // ---------- 「下载所有缺少的 Java」 ----------
            auto *downloadAll =
                byObjectName<QPushButton>(dialog, JavaManageDialog::downloadAllButtonName());
            check(downloadAll != nullptr &&
                      downloadAll->text() == JavaManageDialog::downloadAllText(),
                  "T26.4 「下载所有缺少的 Java」那颗键在，文字就是用户点名的那句",
                  downloadAll == nullptr ? QStringLiteral("<没有这颗键>")
                                         : downloadAll->text());
            check(downloadAll != nullptr && downloadAll->isEnabled() == (onScreenMissing > 0),
                  "T26.4 它亮不亮 = **屏幕上有没有写着「缺失」的行**（两边各算一遍：一边数"
                  "界面上的字，一边读这一页自己的判据 hasMissing()）",
                  QStringLiteral("屏幕上缺 %1 行，按钮 %2")
                      .arg(onScreenMissing)
                      .arg(downloadAll != nullptr && downloadAll->isEnabled()
                               ? QStringLiteral("亮着")
                               : QStringLiteral("灰着")));

            // ---------- 「检测已有 Java」：真的**重新扫盘** ----------
            auto *detect = byObjectName<QPushButton>(dialog, JavaManageDialog::detectButtonName());
            check(detect != nullptr && detect->text() == JavaManageDialog::detectText(),
                  "T26.5 「检测已有 Java」那颗键在，文字就是用户点名的那句",
                  detect == nullptr ? QStringLiteral("<没有这颗键>") : detect->text());

            // 判据只能是**先把盘上改掉、再按这颗键**。只按一下再看"和按之前一样"是假绿 ——
            // 一个什么都不做的实现也长那样。这一按只扫盘：不发请求、不弹窗、不写盘。
            for (int major : majors) {
                if (major != 17) plantRuntime(major);
            }
            if (detect != nullptr) {
                detect->click();
                QElapsedTimer detectionWait;
                detectionWait.start();
                // 「检测已有 Java」按 `refresh=true` 走：常见安装位置那份 120 秒缓存作废，
                // 整棵 Program Files 重扫一遍（预算 20 秒）。等待上限与开页那一趟同口径。
                while (!detect->isEnabled() && detectionWait.elapsed() < 60000) {
                    QApplication::processEvents(QEventLoop::AllEvents, 20);
                    QThread::msleep(2);
                }
            }
            bool allReFound = true;
            QString reFoundDetail;
            for (int major : majors) {
                const int i = majors.indexOf(major);
                const bool ok =
                    i >= 0 && rowLabel.at(i) != nullptr && rowButton.at(i) != nullptr &&
                    rowUse.at(i) != nullptr &&
                    rowLabel.at(i)->text() == JavaManageDialog::rowText(major, sandboxJava(major)) &&
                    rowButton.at(i)->text() == JavaManageDialog::rowButtonText(true) &&
                    !rowUse.at(i)->isHidden();
                if (!ok) {
                    allReFound = false;
                    reFoundDetail = QStringLiteral("Java %1 那一行还是：%2 / %3")
                                        .arg(major)
                                        .arg(i >= 0 && rowLabel.at(i) != nullptr
                                                 ? rowLabel.at(i)->text()
                                                 : QStringLiteral("<没有那一行>"))
                                        .arg(i >= 0 && rowButton.at(i) != nullptr
                                                 ? rowButton.at(i)->text()
                                                 : QString());
                }
            }
            check(allReFound,
                  "★★ T26.5 补齐管理列表的运行时后再按「检测已有 Java」，各行当场变成"
                  "「重新下载」+ 露出「选用」（这一颗键真的重新扫了盘，不是拿开页那一刻那份"
                  "陈旧的扫描结果重画一遍）",
                  reFoundDetail);
            check(!dialog->hasMissing() && downloadAll != nullptr && !downloadAll->isEnabled(),
                  "★★ T26.5 管理列表各版本齐了 ⇒「下载所有缺少的 Java」变灰（一份都不缺时留着它可点，"
                  "就是让用户白点一下）");

            // ---------- 「选用」：这一页也是「选哪份 Java」那把钥匙 ----------
            //
            // Java 管理页的选用按钮和设置页的指定路径都可以改为手动档。
            // —— 这里验它真写进了盘。
            check(autoUse != nullptr && !autoUse->isEnabled(),
                  "T26.6 前提：现在在「自动」档上 ⇒ 它那颗「选用」是**灰的**（已经在用的那一"
                  "档，再点一次什么都不会变 —— 灰而不是藏：这一档确实存在、也确实选得动）");
            const int i21 = majors.indexOf(21);
            const QString java21 = sandboxJava(21);
            if (i21 >= 0 && rowUse.at(i21) != nullptr) {
                rowUse.at(i21)->click();  // 同步：只写设置，不联网
            }
            {
                // 换一个对象读回来（不是读界面、也不是读 MainWindow 里那一份）——
                // 这一条量的是**盘上**记了什么。
                GlobalJavaSettings reread;
                check(!reread.autoSelectJava() && reread.javaPath() == java21,
                      "★★ T26.6 点「Java 21」那一行的「选用」⇒ 盘上记的是「手动指定 + 那条"
                      "路径」（★ 这一条会 point 出改了内存忘了 save() 的那种 bug）",
                      QStringLiteral("AutoSelect=%1 path=%2")
                          .arg(reread.autoSelectJava() ? 1 : 0)
                          .arg(reread.javaPath()));
            }
            check(i21 >= 0 && rowLabel.at(i21) != nullptr &&
                      rowLabel.at(i21)->text() == JavaManageDialog::rowText(21, java21) +
                                                      JavaManageDialog::usedMarkText(),
                  "T26.6 那一行当场挂上「（当前）」记号",
                  i21 < 0 || rowLabel.at(i21) == nullptr ? QString()
                                                         : rowLabel.at(i21)->text());
            check(i21 >= 0 && rowUse.at(i21) != nullptr && !rowUse.at(i21)->isEnabled(),
                  "T26.6 而且已经在用的那一颗「选用」变灰（再点一次什么都不会变）");
            check(autoLabel != nullptr && autoLabel->text() == JavaManageDialog::autoRowText(),
                  "T26.6 「自动」那一行上的记号**摘掉了**（当前那一档只有一条）",
                  autoLabel == nullptr ? QString() : autoLabel->text());
            check(autoUse != nullptr && autoUse->isEnabled(), "T26.6 而它那颗「选用」又能点了");
            check(javaCombo->currentText() == QStringLiteral("Java 21"),
                  "★★ T26.6 设置页下拉框跟着选中「Java 21」（这一页钉的是**全局**那一档，"
                  "不是某一个实例）",
                  javaCombo->currentText());

            // ---------- 再点回「自动」 ----------
            if (autoUse != nullptr) {
                autoUse->click();
            }
            check(i21 >= 0 && rowLabel.at(i21) != nullptr &&
                      rowLabel.at(i21)->text() == JavaManageDialog::rowText(21, java21),
                  "T26.7 点「自动」那一行的「选用」⇒ 记号从 Java 21 挪回上面那条",
                  i21 < 0 || rowLabel.at(i21) == nullptr ? QString()
                                                         : rowLabel.at(i21)->text());
            {
                GlobalJavaSettings reread;
                check(reread.autoSelectJava() && reread.javaPath() == java21,
                      "★★ T26.7 盘上记的是「自动」，而**上次挑中的那条路径原样留着**"
                      "（那是缓存、不是用户钉的 —— 清掉的话每次启动都要重扫一遍本机 Java）",
                      QStringLiteral("AutoSelect=%1 path=%2")
                          .arg(reread.autoSelectJava() ? 1 : 0)
                          .arg(reread.javaPath()));
            }
            check(javaCombo->currentText() == QCoreApplication::translate("JavaSettingsController", "自动选择"),
                  "T26.7 设置页下拉框回到「自动选择」", javaCombo->currentText());
            check(autoLabel != nullptr &&
                      autoLabel->text() ==
                          JavaManageDialog::autoRowText() + JavaManageDialog::usedMarkText(),
                  "T26.7 「（当前）」记号回到「自动」那一条上");

            // 直接从设置页下拉框选一个主版本，不经过管理页，也要写入同一组全局键。
            {
                const int java17Index = javaCombo->findText(QStringLiteral("Java 17"));
                check(java17Index > 0, "T26.7b 下拉框列出了扫描到的 Java 17",
                      QStringLiteral("项数=%1").arg(javaCombo->count()));
                if (java17Index > 0) {
                    javaCombo->setCurrentIndex(java17Index);
                    QApplication::processEvents();
                    GlobalJavaSettings picked;
                    check(!picked.autoSelectJava() && picked.javaPath() == java17 &&
                              javaCombo->currentText() == QStringLiteral("Java 17"),
                          "T26.7b 下拉框选 Java 17 直接写入手动档和对应路径",
                          QStringLiteral("AutoSelect=%1 path=%2 ui=%3")
                              .arg(picked.autoSelectJava() ? 1 : 0)
                              .arg(picked.javaPath(), javaCombo->currentText()));
                    javaCombo->setCurrentIndex(0);
                    QApplication::processEvents();
                    GlobalJavaSettings back;
                    check(back.autoSelectJava() &&
                              javaCombo->currentText() ==
                                  QCoreApplication::translate("JavaSettingsController", "自动选择"),
                          "T26.7b 下拉框选回自动选择，全局恢复自动档");
                }
            }

            // 同一主版本有两份运行时，登记、选用和移除应当相互独立。
            const QString externalRoot = root.path() + QStringLiteral("/tools/jdk-25");
            QDir().mkpath(externalRoot + QStringLiteral("/bin"));
            // 可执行文件名按平台取：Linux 是 `bin/java`，Windows 是 `bin/java.exe`。
            QFile externalExe(externalRoot + javaPath);
            if (externalExe.open(QIODevice::WriteOnly)) {
                externalExe.write("fake");
                externalExe.close();
            }
            // 认主版本只读 release（见 GlobalJavaSettings::probeJavaMajorVersion）：
            // 一个字节都不会去跑那个假 exe，所以这一条不依赖这台机器真装着 Java。
            QFile externalRelease(externalRoot + QStringLiteral("/release"));
            if (externalRelease.open(QIODevice::WriteOnly | QIODevice::Text)) {
                externalRelease.write("JAVA_VERSION=\"25.0.1\"\n");
                externalRelease.close();
            }
            const QString externalJava = externalRoot + javaPath;
            auto *controller = w.findChild<JavaSettingsController *>();
            const int i25 = majors.indexOf(25);
            check(controller != nullptr && i25 >= 0 && rowLabel.at(i25) != nullptr,
                  "T26.8 前提：主窗口里那个 Java 控制器和 Java 25 那一行都在");
            if (controller != nullptr && i25 >= 0 && rowLabel.at(i25) != nullptr) {
                const QString previous = GlobalJavaSettings().javaPath();
                controller->addJava(externalJava);
                const bool added = pumpUntil([&] {
                    return !dialog->isBusy() && GlobalJavaSettings::addedJavaPaths().contains(externalJava);
                }, 60000);
                check(added && GlobalJavaSettings().autoSelectJava() && GlobalJavaSettings().javaPath() == previous &&
                          javaCombo->currentText() ==
                              QCoreApplication::translate("JavaSettingsController", "自动选择"),
                      "T26.8 添加外部 Java 保留自动模式和原路径");
                const auto action = [dialog](const QString &name, const QString &path) -> QPushButton * {
                    for (auto *button : dialog->findChildren<QPushButton *>(name)) {
                        if (!button->isHidden() && button->property("javaPath").toString() == path) return button;
                    }
                    return nullptr;
                };
                auto *other = action(QStringLiteral("javaUsePathButton"), sandboxJava(25));
                if (other) other->click();
                check(other && GlobalJavaSettings().javaPath() == sandboxJava(25) && !other->isEnabled(),
                      "T26.8 同版本的另一条路径仍可单独选用");
                if (rowUse.at(i25)) rowUse.at(i25)->click();
                check(!GlobalJavaSettings().autoSelectJava() && GlobalJavaSettings().javaPath() == externalJava &&
                          rowLabel.at(i25)->text() == JavaManageDialog::rowText(25, externalJava) +
                              JavaManageDialog::usedMarkText(),
                      "T26.8 选用登记的路径后才切换到手动模式", rowLabel.at(i25)->text());

                // 选一条不存在的路径：弹一句、一个字节都不写。
                const QString pathBefore = GlobalJavaSettings().javaPath();
                bool warned = false;
                QTimer dismissWarning;
                dismissWarning.setInterval(10);
                QObject::connect(&dismissWarning, &QTimer::timeout, [&] {
                    if (InlineMessageBox *box = currentPrompt()) {
                        warned = true;
                        box->reject();
                    }
                });
                dismissWarning.start();
                controller->addJava(root.path() + QStringLiteral("/nope") + javaPath);
                const bool sawWarning = pumpUntil([&] { return warned; }, 3000);
                dismissWarning.stop();
                GlobalJavaSettings afterBadPick;
                check(sawWarning && !afterBadPick.autoSelectJava() &&
                          afterBadPick.javaPath() == pathBefore,
                      "★ T26.8 选了一条不存在的路径 ⇒ 弹一句「没选到 java.exe」，盘上仍是"
                      "刚才那条（不许半途改一半）",
                      QStringLiteral("弹了=%1 path=%2")
                          .arg(warned ? 1 : 0)
                          .arg(afterBadPick.javaPath()));
                auto *remove = action(QStringLiteral("javaRemoveButton"), externalJava);
                if (remove) remove->click();
                check(remove && pumpUntil([&] { return !dialog->isBusy(); }, 60000) &&
                          GlobalJavaSettings().autoSelectJava() && GlobalJavaSettings().javaPath().isEmpty() &&
                          GlobalJavaSettings::addedJavaPaths().isEmpty() && QFileInfo::exists(externalJava) &&
                          rowLabel.at(i25)->text() == JavaManageDialog::rowText(25, sandboxJava(25)),
                      "T26.8 移除当前记录恢复自动，外部 Java 文件和同版本候选均保留");
                controller->addJava(externalJava, true);
                controller->useAuto();
                check(pumpUntil([&] { return !dialog->isBusy(); }, 60000) &&
                          GlobalJavaSettings().autoSelectJava(),
                      "T26.8 指定后立即改选自动，异步识别完成时保留新选择");
                controller->addJava(externalJava, true);
                check(pumpUntil([&] { return !dialog->isBusy(); }, 60000) &&
                          !GlobalJavaSettings().autoSelectJava() &&
                          GlobalJavaSettings().javaPath() == externalJava &&
                          javaCombo->currentData().toString() == externalJava,
                      "T26.8 设置页指定 Java 在后台识别后直接选用");
                controller->removeJava(externalJava);
                pumpUntil([&] { return !dialog->isBusy(); }, 60000);
            }

            // ---------- T26.10 下载来源与额外扫描目录的接线 ----------
            if (controller != nullptr) {
                auto *sourceCombo = byObjectName<QComboBox>(
                    dialog, JavaManageDialog::downloadSourceComboName());
                const int zuluIndex = sourceCombo != nullptr
                                          ? sourceCombo->findData(QStringLiteral("zulu"))
                                          : -1;
                if (zuluIndex >= 0) sourceCombo->setCurrentIndex(zuluIndex);
                QApplication::processEvents();
                check(zuluIndex >= 0 &&
                          GlobalJavaSettings().javaDownloadSource() == QStringLiteral("zulu"),
                      "T26.10 下载来源改了立刻落盘",
                      GlobalJavaSettings().javaDownloadSource());
                const int adoptiumIndex = sourceCombo != nullptr
                                              ? sourceCombo->findData(QStringLiteral("adoptium"))
                                              : -1;
                if (adoptiumIndex >= 0) sourceCombo->setCurrentIndex(adoptiumIndex);
                QApplication::processEvents();

                const QString scanRoot = root.path() + QStringLiteral("/tools");
                check(controller->addScanDir(scanRoot),
                      "T26.10 添加一个存在的额外扫描目录");
                GlobalJavaSettings scanRead;
                const QString expectedScan =
                    QFileInfo(scanRoot).canonicalFilePath().isEmpty()
                        ? QFileInfo(scanRoot).absoluteFilePath()
                        : QFileInfo(scanRoot).canonicalFilePath();
                check(scanRead.extraJavaScanDirs().contains(expectedScan),
                      "T26.10 额外扫描目录落盘并读得回来",
                      scanRead.extraJavaScanDirs().join(QStringLiteral(" | ")));
                auto *scanLabel =
                    byObjectName<QLabel>(dialog, JavaManageDialog::scanDirsLabelName());
                check(scanLabel != nullptr && !scanLabel->isHidden() &&
                          scanLabel->text().contains(QStringLiteral("tools")),
                      "T26.10 页面显示刚添加的扫描目录");
                // 增删扫描目录后控制器会按 refresh=true 重扫一遍（常见安装位置那份缓存作废，
                // 预算 20 秒），等待上限与开页那一趟同口径。
                pumpUntil([&] { return !dialog->isBusy(); }, 60000);
                controller->clearScanDirs();
                pumpUntil([&] { return !dialog->isBusy(); }, 60000);
                check(GlobalJavaSettings().extraJavaScanDirs().isEmpty() &&
                          scanLabel != nullptr && scanLabel->isHidden(),
                      "T26.10 清除扫描目录后盘上和页面都空了");
            }

            // ---------- 收页：点左上角那颗返回箭头（就是上面验过的那一颗） ----------
            if (back != nullptr) {
                back->click();
                QApplication::processEvents();
            } else {
                host->dismiss();
            }
        });
        probe.start();
        javaCombo->setCurrentIndex(javaCombo->findData(QStringLiteral("__manage__")));  // 非阻塞：选完就回来了，这一页由覆盖层自己收
        // 开页不再卡在嵌套循环里，所以在这里把事件转起来：等探针真看到那一页（它自己
        // 会量完并点返回箭头收页），再等这一层收干净。
        const bool sawPage = pumpUntil([&] { return probed; }, 5000);
        pumpUntil([&] { return !overlay->isOpen(); }, 5000);
        probe.stop();
        // 这一条是上面一整段的**前提**：没开出来的话里面一条都没跑 —— 那种"全绿"是假的。
        check(sawPage, "T26.2 那颗按钮真的把「Java 管理」那一页开出来了"
                       "（★ 这条要是红了，上面里面所有东西一条都没量到）");
        check(!overlay->isOpen(), "T26.9 点完那颗返回箭头，这一页收干净了");
    }

    restoreSettings();
    check(AppPaths::minecraftDir() == originalDir, "T26.9 数据根目录换回来了");
}

