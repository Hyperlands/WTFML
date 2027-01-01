#include "Support.hpp"
#include "ListRowDelegate.hpp"
#include "controllers/ActivityCenterController.hpp"
#include "controllers/ServerSettingsController.hpp"
#include "controllers/ServerConsoleController.hpp"
#include "ServerConsolePage.hpp"
#include "GameLogWindow.hpp"
#include "ToggleSwitch.hpp"
#include <QPlainTextEdit>
#include <QTextBlock>
#include <QTextBlockFormat>
#include <cstdio>
#include "controllers/ServerWorkspaceController.hpp"
#include "controllers/UpgradeAssessment.hpp"
#include "download/ResourceStore.hpp"
#include "manage/InstanceIconLookup.hpp"
#include "WorldSettingsPage.hpp"
#include "manage/WorldFiles.hpp"
#include "manage/VersionManager.hpp"
#include "util/FileRename.hpp"
#include <QCryptographicHash>
#include <QDeadlineTimer>
#include <QSaveFile>
#include <QThread>
#include <QTcpServer>
#include <QTcpSocket>
#ifdef Q_OS_WIN
#include <qt_windows.h>
#include <io.h>
#elif defined(Q_OS_LINUX)
#include <fcntl.h>
#endif

void runServerSettingsPageTests() {
    const QString originalDir = AppPaths::minecraftDir();
    QTemporaryDir root;
    check(root.isValid(), "T42 前提：拿得到一个临时的数据根目录");
    // 数据根目录**两头都要改**（理由见 T39/T40）：`MainWindow` 构造里会拿盘上那个「当前
    // 游戏文件夹」再把 AppPaths 改一次。收尾**逐字还原**那两个键。
    QSettings sandbox;
    const QVariant foldersBefore = sandbox.value(QStringLiteral("Launcher/Folders"));
    const QVariant currentBefore = sandbox.value(QStringLiteral("Launcher/CurrentFolder"));
    sandbox.setValue(QStringLiteral("Launcher/Folders"), QStringList({root.path()}));
    sandbox.setValue(QStringLiteral("Launcher/CurrentFolder"), root.path());
    sandbox.sync();
    AppPaths::setMinecraftDir(root.path());

    // ---------- 盘上摆一个服务端（判据层直接摆，不经过界面）----------
    const QString serverId = QStringLiteral("我的服务端");
    ServerModel::Info info;
    info.name = serverId;
    info.flavor = ServerInstall::Flavor::Vanilla;
    info.flavorKnown = true;
    info.gameVersion = QStringLiteral("1.20.1");
    info.javaPath = QCoreApplication::applicationFilePath();
    QString problem;
    check(ServerRegistry::createServer(serverId, info, &problem),
          "T42 前提：盘上摆了一个服务端", problem);
    const QString serverDir = AppPaths::serverDir(serverId);
    // 服端单独启动需要版本声明，用本地夹具覆盖，避免测试访问版本清单。
    const QString versionDir = AppPaths::versionDir(info.gameVersion);
    QDir().mkpath(versionDir);
    QFile versionJson(QDir(versionDir).filePath(info.gameVersion + QStringLiteral(".json")));
    if (versionJson.open(QIODevice::WriteOnly))
        versionJson.write(R"({"id":"1.20.1","javaVersion":{"majorVersion":17}})");
    versionJson.close();
    {
        QFile jar(serverDir + QStringLiteral("/server.jar"));
        if (jar.open(QIODevice::WriteOnly)) {
            jar.close();
        }
    }
    // 世界目录（备份那一段要它真在盘上）+ 一份带注释的 server.properties。
    QDir().mkpath(serverDir + QStringLiteral("/world"));
    {
        QFile levelDat(serverDir + QStringLiteral("/world/level.dat"));
        if (levelDat.open(QIODevice::WriteOnly)) {
            levelDat.write(QByteArray::fromHex("0a00000a0004446174610800094c6576656c4e616d650004546573740000"));
            levelDat.close();
        }
    }
    const QString originalProps = QStringLiteral("#Minecraft server properties\n"
                                                "motd=欢迎来到我的服务端\n"
                                                "server-port=25565\n"
                                                "online-mode=false\n"
                                                "level-name=world\n"
                                                "accepts-transfers=false\n"
                                                "custom-plugin-option=untouched\n"
                                                "view-distance=10\n");
    {
        QFile props(ServerRegistry::propertiesPath(serverId));
        if (props.open(QIODevice::WriteOnly)) {
            props.write(originalProps.toUtf8());
            props.close();
        }
    }
    const auto propsTextOnDisk = [&serverId]() {
        QFile file(ServerRegistry::propertiesPath(serverId));
        if (!file.open(QIODevice::ReadOnly)) {
            return QString();
        }
        return QString::fromUtf8(file.readAll());
    };
    {
        ServerSettingsController controller;
        QString worldProblem;
        check(controller.createWorld(serverId, QStringLiteral("pending-world"), &worldProblem) &&
                  controller.worlds(serverId).contains(QStringLiteral("pending-world")) &&
                  !QFileInfo::exists(QDir(serverDir).filePath(QStringLiteral("pending-world/level.dat"))) &&
                  controller.worldName(serverId) == QStringLiteral("world"),
              "服务端世界：新建世界进入列表，首次启动前不生成 level.dat", worldProblem);
        check(!controller.createWorld(serverId, QStringLiteral("world"), &worldProblem),
              "服务端世界：创建同名目录会拒绝并保留现有存档", worldProblem);
        const auto before = controller.readRaw(serverId);
        const auto external = before + QStringLiteral("#external-change\n");
        QFile file(ServerRegistry::propertiesPath(serverId));
        check(file.open(QIODevice::WriteOnly) && file.write(external.toUtf8()) == external.toUtf8().size(), "T42 external properties fixture is written");
        file.close();
        const auto refused = controller.save(serverId, before, {{"motd", "should-not-overwrite"}});
        check(!refused.ok && propsTextOnDisk() == external && refused.problem.contains(QStringLiteral("其它程序")),
            "T42 stale properties editor refuses to overwrite external changes");
        check(file.open(QIODevice::WriteOnly) && file.write(originalProps.toUtf8()) == originalProps.toUtf8().size(), "T42 original properties restored for subsequent UI checks");
    }

    FakeLookupApi modApi;
    check(modApi.start(), "T42 服务端模组来源使用本地接口");
    const QString modrinthKey = QStringLiteral("Launcher/ModrinthApiBase");
    const QString curseForgeKey = QStringLiteral("Launcher/CurseForgeApiBase");
    const auto oldModrinth = sandbox.value(modrinthKey);
    const auto oldCurseForge = sandbox.value(curseForgeKey);
    sandbox.setValue(modrinthKey, modApi.modrinthBase());
    sandbox.setValue(curseForgeKey, modApi.curseForgeBase());
    sandbox.sync();
    MainWindow w;
    auto *initialServers = w.findChild<QTreeWidget *>(MainWindowUI::serverListName());
    check(initialServers && initialServers->topLevelItemCount() == 0,
          "服务端目录延后到切换服务端模式时扫描");
    w.show();
    if (auto *tabs = w.findChild<QTabWidget *>(MainWindowUI::tabWidgetName()))
        tabs->setCurrentIndex(MainWindowUI::instancesTabIndex());
    if (auto *serverMode = w.findChild<QPushButton *>(MainWindowUI::instanceModeButtonName(
            MainWindowUI::InstanceMode::Server))) serverMode->click();
    QApplication::processEvents();
    auto *runningFilter = w.findChild<QPushButton *>(MainWindowUI::serverFilterButtonName(
        MainWindowUI::ServerFilterButton::Running));
    auto *serverList = w.findChild<QTreeWidget *>(MainWindowUI::serverListName());
    const auto serverRow = [serverList] { return serverList ? serverList->topLevelItem(0) : nullptr; };
    check(runningFilter && serverRow(), "服务端运行状态筛选和列表行都存在");
    const QString jarPath = QDir(serverDir).filePath(QStringLiteral("server.jar"));
    const QString movedJar = jarPath + QStringLiteral(".fixture");
    const bool jarMoved = QFile::rename(jarPath, movedJar);
    if (jarMoved) {
        QMetaObject::invokeMethod(&w, "openServerSettingsPage", Qt::DirectConnection,
                                  Q_ARG(QString, serverId));
        auto *page = w.findChild<ServerSettingsPage *>();
        auto *action = page ? page->findChild<QPushButton *>(QStringLiteral("serverSettingsStart")) : nullptr;
        check(action && action->text() == MainWindowUI::serverRepairText() && action->isEnabled(),
              "服务端缺少主 JAR 时设置页页眉显示修复");
        w.ui()->overlay()->dismiss();
        check(QFile::rename(movedJar, jarPath), "restore server launch fixture");
    }
    check(jarMoved, "move fixture JAR out of the server launch candidates");
    {
        QFile script(QDir(serverDir).filePath(QStringLiteral("start.bat")));
        const QByteArray body = QByteArrayLiteral("runtime/bin/java.exe -Xmx3G -jar server.jar nogui\r\n");
        check(script.open(QIODevice::WriteOnly) && script.write(body) == body.size(),
              "T42 写入带独立 Java 路径的服务端脚本");
    }
    if (runningFilter) runningFilter->click();
    check(runningFilter && runningFilter->isChecked() && serverRow() && serverRow()->isHidden(),
          "运行中筛选会隐藏已停止的服务端");

    bool pageSeen = false;
    QTimer::singleShot(0, [&pageSeen, &serverId, &serverDir, &originalProps, &propsTextOnDisk, &w, serverRow] {
        OverlayHost *host = currentPageOverlay();
        if (host == nullptr) {
            return;
        }
        auto *page = host->findChild<ServerSettingsPage *>();
        if (page == nullptr) {
            return;
        }
        pageSeen = true;

        auto *title = page->findChild<QLabel *>(MainWindowUI::serverSettingsTitleName());
        auto *sections =
            page->findChild<QTreeWidget *>(MainWindowUI::serverSettingsSectionListName());
        auto *stack = page->findChild<QStackedWidget *>(MainWindowUI::serverSettingsStackName());
        auto *save = page->findChild<QPushButton *>(MainWindowUI::serverSettingsSaveButtonName());
        auto *revert = page->findChild<QPushButton *>(MainWindowUI::serverSettingsRevertButtonName());
        auto *saveNote = page->findChild<QLabel *>(MainWindowUI::serverSettingsSaveNoteName());
        auto *backupNow =
            page->findChild<QPushButton *>(MainWindowUI::serverSettingsBackupNowButtonName());
        auto *backupList =
            page->findChild<QTreeWidget *>(MainWindowUI::serverSettingsBackupListName());
        auto *checkSummary =
            page->findChild<QLabel *>(MainWindowUI::serverSettingsCheckSummaryName());
        auto *checkList =
            page->findChild<QTreeWidget *>(MainWindowUI::serverSettingsCheckListName());
        auto *rawEdit =
            page->findChild<QPlainTextEdit *>(MainWindowUI::serverSettingsRawEditName());
        const auto textFieldOf = [page](const QString &key) {
            return page->findChild<QLineEdit *>(MainWindowUI::serverSettingsFieldName(key));
        };
        const auto numberFieldOf = [page](const QString &key) {
            return page->findChild<QSpinBox *>(MainWindowUI::serverSettingsFieldName(key));
        };
        const bool wired = title != nullptr && sections != nullptr && stack != nullptr &&
                           save != nullptr && saveNote != nullptr && backupNow != nullptr &&
                           backupList != nullptr && checkSummary != nullptr &&
                           checkList != nullptr && rawEdit != nullptr
                           && textFieldOf(QStringLiteral("motd")) != nullptr
                           && numberFieldOf(QStringLiteral("server-port")) != nullptr;
        check(wired, "★ T42.0 前提：那一页整页开出来了，表单 / 原始文本 / 备份 / 体检四样都找得到");
        if (!wired) {
            if (auto *back =
                    host->findChild<QPushButton *>(OverlayHost::overlayBackButtonName())) {
                back->click();
            }
            return;
        }

        // ---------- ① 顶上说的是谁 + 表单起手摆的是盘上那一份 ----------
        using Section = ServerSettingsPage::Section;
        const auto selectSection = [sections](Section section) {
            for (QTreeWidgetItemIterator it(sections); *it; ++it) {
                if ((*it)->data(0, Qt::UserRole).toInt() == static_cast<int>(section)) {
                    sections->setCurrentItem(*it);
                    return;
                }
            }
        };
        check(title->text() == serverId && sections->topLevelItemCount() == 6 &&
                  stack->count() == static_cast<int>(Section::Count) && page->section() == Section::Overview,
              "★ T42.1 顶上那行字是**用户认得的那一个名字**，左栏四页摆齐了",
              title->text());
        const QString scriptJava = QDir::toNativeSeparators(QStringLiteral("runtime/bin/java.exe"));
        bool showsScriptJava = false;
        for (const auto *label : page->findChildren<QLabel *>()) {
            if (label->textFormat() == Qt::PlainText && label->text() == scriptJava) showsScriptJava = true;
        }
        check(showsScriptJava && page->launchSettings().javaPath == QCoreApplication::applicationFilePath()
                  && ServerRegistry::readMeta(serverId).javaPath == QCoreApplication::applicationFilePath(),
              "T42.1 概览以纯文本展示脚本中的 Java 路径，保留原有启动设置");
        check(textFieldOf(QStringLiteral("motd"))->text() == QStringLiteral("欢迎来到我的服务端")
                  && numberFieldOf(QStringLiteral("server-port"))->value() == 25565,
              "★★ T42.1 表单起手摆的就是盘上那份 `server.properties` 里写的（不是表的缺省值）",
              QStringLiteral("motd=「%1」 port=%2")
                  .arg(textFieldOf(QStringLiteral("motd"))->text())
                  .arg(numberFieldOf(QStringLiteral("server-port"))->value()));
        check(!save->isEnabled() &&
                  saveNote->text() == MainWindowUI::serverSettingsCleanNote(),
              "★ T42.1 刚开页 = 什么都没改 ⇒ 「保存」点不动、那行小字是「没有改动」",
              saveNote->text());

        {
            const QString latest = serverDir + QStringLiteral("/logs/latest.log");
            QDir().mkpath(serverDir + QStringLiteral("/logs"));
            QDir().mkpath(serverDir + QStringLiteral("/crash-reports"));
            writeFileAt(latest, "latest 192.0.2.10 token=private-value\n");
            writeFileAt(serverDir + QStringLiteral("/logs/previous.log"), "previous 192.0.2.11\n");
            writeFileAt(serverDir + QStringLiteral("/logs/ignore.properties"), "token=should-not-read\n");
            writeFileAt(serverDir + QStringLiteral("/crash-reports/test.txt"), "stacktrace\n");
            selectSection(Section::Logs);
            auto *choices = page->findChild<QComboBox *>(QStringLiteral("serverLogChoices"));
            auto *preview = page->findChild<QPlainTextEdit *>(QStringLiteral("serverLogPreview"));
            auto *exportLog = page->findChild<QPushButton *>(QStringLiteral("serverLogExport"));
            const bool loaded = choices && preview && exportLog && pumpUntil([&] {
                return exportLog->isEnabled() && preview->toPlainText().contains(QStringLiteral("latest"));
            }, 5000);
            check(loaded && choices->currentText() == QStringLiteral("logs/latest.log")
                      && choices->findText(QStringLiteral("logs/ignore.properties")) < 0
                      && !preview->toPlainText().contains(QStringLiteral("192.0.2.10"))
                      && !preview->toPlainText().contains(QStringLiteral("private-value")),
                  "T42 默认展示已脱敏的最新日志，仅列出日志和崩溃报告");
            if (loaded) {
                choices->setCurrentText(QStringLiteral("logs/previous.log"));
                check(!exportLog->isEnabled() && pumpUntil([&] {
                    return exportLog->isEnabled() && preview->toPlainText().contains(QStringLiteral("previous"));
                }, 5000) && !preview->toPlainText().contains(QStringLiteral("192.0.2.11")),
                      "T42 读取历史日志时禁用导出，完成后只显示脱敏文本");
                choices->setCurrentText(QStringLiteral("logs/latest.log"));
                choices->setCurrentText(QStringLiteral("crash-reports/test.txt"));
                check(pumpUntil([&] { return preview->toPlainText() == QStringLiteral("stacktrace"); }, 5000),
                      "T42 快速选择崩溃报告不会串入上一份日志");
                QFile file(latest);
                check(file.open(QIODevice::ReadOnly) && file.readAll().contains("private-value"),
                      "T42 脱敏不改写原始日志");
                const QString warning = QStringLiteral("[16:02:56] [Server thread/WARN] [test]: warning");
                const QString failure = QStringLiteral("[16:02:57] [Server thread/FATAL] [test]: failure");
                const QString sample = warning + QStringLiteral("\n    at org.example.Server.run\n") + failure;
                page->setLogText(sample, true);
                const auto firstLine = preview->document()->firstBlock();
                const bool colors = QSettings().value(QStringLiteral("Look/LogColors"), true).toBool();
                check(preview->toPlainText() == sample && preview->isReadOnly()
                          && preview->lineWrapMode() == QPlainTextEdit::NoWrap
                          && firstLine.blockFormat().background() == firstLine.next().blockFormat().background()
                          && (!colors || firstLine.next().next().blockFormat().background().color()
                              == GameLogWindow::levelBackground(GameLogWindow::LogLevel::Fatal, preview->palette())),
                      "T42 日志按级别着色，堆栈继承上一行级别，原文和缩进保留");
                const QString large = (warning + QLatin1Char('\n') + failure + QLatin1Char('\n')).repeated(4000);
                QElapsedTimer timer;
                timer.start();
                page->setLogText(large, true);
                const qint64 initialMs = timer.elapsed();
                const bool partial = preview->blockCount() < 8000;
                const bool complete = pumpUntil([&] { return preview->blockCount() == 8001; }, 8000);
                std::printf("Server log 8000 lines: initial ms %lld total ms %lld\n",
                            static_cast<long long>(initialMs), static_cast<long long>(timer.elapsed()));
                check(partial && complete && preview->toPlainText() == large,
                      "T42 大日志分批渲染且完整保留换行");
                page->setLogText(large, true);
                page->setLogText(warning, true);
                QApplication::processEvents();
                check(preview->toPlainText() == warning && exportLog->isEnabled(),
                      "T42 中途改选后不再插入前一份日志");
            }
        }
        selectSection(Section::Launch);
        auto *jvm = page->findChild<QPlainTextEdit *>(QStringLiteral("serverSettingsJvm"));
        auto *saveLaunch = save;
        if (jvm && saveLaunch) {
            jvm->setPlainText(QStringLiteral("-Dtemporary=true"));
            selectSection(Section::Overview);
            check(save->isEnabled() && revert && revert->isEnabled() && page->hasPendingChanges(),
                  "T42 启动设置切页后共享保存和放弃操作");
            if (revert) revert->click();
            check(!page->hasPendingChanges() && jvm->toPlainText().isEmpty(), "T42 放弃修改会恢复启动参数");
            selectSection(Section::Launch);
            jvm->setPlainText(QStringLiteral("-Dwtfml.test=1\n-Dsecond=true"));
            saveLaunch->click();
        }
        check(jvm && saveLaunch && ServerRegistry::readMeta(serverId).jvmArguments == QStringLiteral("-Dwtfml.test=1\n-Dsecond=true") &&
                  propsTextOnDisk() == originalProps,
              "T42 JVM 参数写入服务端启动记录，保留 server.properties");

        auto *javaCombo = page->findChild<QComboBox *>(QStringLiteral("serverSettingsJavaCombo"));
        auto *javaEdit = page->findChild<QLineEdit *>(QStringLiteral("serverSettingsJava"));
        if (javaCombo && javaEdit && saveLaunch) {
            const auto original = page->launchSettings();
            const QString custom = QStringLiteral("D:/custom/bin/java.exe");
            const QString second = QStringLiteral("D:/other/bin/java.exe");
            javaEdit->selectAll();
            javaEdit->insert(custom);
            const QString first = QStringLiteral("D:/first/bin/java.exe");
            page->setJavaRuntimeChoices({{21, {first, second}}, {8, {"D:/java8/bin/java.exe"}},
                                         {27, {"D:/java27/bin/java.exe"}}});
            check(page->launchSettings().javaPath == custom && javaCombo->count() == 7 &&
                      javaCombo->currentIndex() == 6 && javaCombo->itemText(2) == "Java 27" &&
                      javaCombo->itemData(3) == first && javaCombo->itemData(4) == second &&
                      javaCombo->itemText(5) == "Java 8",
                  "T42 服务端 Java 按数字降序，保留同版本路径顺序和末尾自定义选择");
            javaCombo->setCurrentIndex(javaCombo->findData(second));
            check(page->launchSettings().javaPath == second, "T42 服务端按完整路径选用 Java");
            javaCombo->setCurrentIndex(1);
            saveLaunch->click();
            const auto autoInfo = ServerRegistry::readMeta(serverId);
            check(autoInfo.autoJava && autoInfo.javaPath.isEmpty(), "T42 服务端可单独开启自动选择 Java");
            javaCombo->setCurrentIndex(0);
            saveLaunch->click();
            const auto inherited = ServerRegistry::readMeta(serverId);
            check(inherited.javaPath.isEmpty() && !inherited.autoJava, "T42 服务端可重新跟随全局 Java");
            page->setLaunchSettings(original);
        } else {
            check(false, "T42 服务端 Java 支持选择和输入");
        }

        auto *consoleMode = page->findChild<QComboBox *>(QStringLiteral("serverConsoleMode"));
        auto *memoryMode = page->findChild<QComboBox *>(QStringLiteral("serverMemoryMode"));
        auto *memory = page->findChild<QSpinBox *>(QStringLiteral("serverSettingsMemory"));
        if (consoleMode && memoryMode && memory && saveLaunch) {
            check(memoryMode->currentIndex() == 3 && memory->value() == 3072 && !memory->isEnabled() &&
                      page->launchSettings().scriptMemory && !ServerRegistry::readMeta(serverId).followGlobalMemory,
                  "T42 旧服务端未指定内存，单独保存 Java 和 JVM 参数仍沿用启动脚本");
#ifdef Q_OS_WIN
            consoleMode->setCurrentIndex(2);
#else
            check(consoleMode->count() == 2, "T42 Linux 仅提供跟随全局和内置控制台");
            consoleMode->setCurrentIndex(0);
#endif
            memoryMode->setCurrentIndex(1);
            saveLaunch->click();
            const auto automatic = ServerRegistry::readMeta(serverId);
#ifdef Q_OS_WIN
            check(automatic.usesNativeConsole(false), "T42 服务端单独选择原生控制台");
#else
            check(!automatic.usesNativeConsole(false), "T42 Linux 自动内存不启用 Windows 原生控制台");
#endif
            check(automatic.autoMemory && automatic.memoryMb == 0 &&
                      !memory->isEnabled() && propsTextOnDisk() == originalProps,
                  "T42 服务端单独选择自动内存");
            consoleMode->setCurrentIndex(1);
            memoryMode->setCurrentIndex(2);
            memory->setValue(512);
            saveLaunch->click();
            const auto manual = ServerRegistry::readMeta(serverId);
            check(!manual.usesNativeConsole(true) && !manual.autoMemory && manual.memoryMb == 512 && memory->isEnabled(),
                  "T42 全局原生时仍能单独使用内置控制台和手动内存");
            consoleMode->setCurrentIndex(0);
            memoryMode->setCurrentIndex(0);
            saveLaunch->click();
            const auto inherited = ServerRegistry::readMeta(serverId);
            check(inherited.usesNativeConsole(true) && !inherited.usesNativeConsole(false) &&
                      !inherited.autoMemory && inherited.memoryMb == 0 && inherited.followGlobalMemory &&
                      !inherited.usesScriptMemory(3LL << 30), "T42 显式跟随全局可覆盖脚本最大内存");
            memoryMode->setCurrentIndex(3);
            saveLaunch->click();
            const auto script = ServerRegistry::readMeta(serverId);
            check(!script.followGlobalMemory && script.usesScriptMemory(3LL << 30) && memory->value() == 3072 &&
                      !page->launchSettingsChanged(), "T42 可重新保存为沿用启动脚本");
        } else {
            check(false, "T42 native console preference is available in launch settings");
        }

        {
            const QString packs = serverDir + QStringLiteral("/world/datapacks");
            QDir().mkpath(packs);
            writeFileAt(packs + QStringLiteral("/disabled.zip.disabled"), "disabled");
            writeFileAt(packs + QStringLiteral("/not-a-pack.jar"), "wrong format");
            selectSection(Section::Content);
            auto *files = page->contentFilesPage();
            check(files && files->directory() == packs && !files->canFilterUpdates() &&
                      files->list()->count() == 1 && files->list()->item(0)->checkState() == Qt::Unchecked,
                  "T42 直接打开数据包页使用启动世界，只列出 ZIP，保留禁用状态");
            QTemporaryDir shared;
            if (shared.isValid()) {
                const auto source = shared.filePath(QStringLiteral("friends.zip"));
                const auto target = packs + QStringLiteral("/friends.zip");
                writeFileAt(source, "friends");
                PromptAnswerer messages({0, 0});
                messages.start();
                check(dropFilesOn(page, {source}) && QFileInfo::exists(source) && QFileInfo::exists(target) &&
                          files && files->list()->count() == 2,
                      "T42 将 ZIP 拖进所选世界的数据包列表会复制文件，保留来源");
                writeFileAt(source, "changed");
                QFile copied(target);
                check(dropFilesOn(page, {source}) && copied.open(QIODevice::ReadOnly) &&
                          copied.readAll() == QByteArrayLiteral("friends"), "T42 拖入同名数据包不替换原文件");
                messages.stop();
            }
        }
        const QString secondWorld = QDir(serverDir).filePath(QStringLiteral("second-world"));
        QDir().mkpath(secondWorld);
        QFile secondLevel(QDir(secondWorld).filePath(QStringLiteral("level.dat")));
        if (secondLevel.open(QIODevice::WriteOnly)) secondLevel.close();
        selectSection(Section::Backups);
        auto *worldSelector = page->findChild<QComboBox *>(QStringLiteral("serverSettingsWorldSelector"));
        auto *activateWorld = page->findChild<QPushButton *>(QStringLiteral("serverSettingsActivateWorld"));
        auto *addWorld = page->findChild<QPushButton *>(QStringLiteral("serverSettingsAddWorld"));
        check(addWorld && addWorld->isVisible() && addWorld->isEnabled() &&
                  worldSelector && worldSelector->findData(QStringLiteral("pending-world")) >= 0,
              "服务端世界：添加入口与待生成的世界显示在世界选择栏");
        {
            FakeResourceApi api;
            check(api.start(), "服务端升级：本地版本接口启动");
            api.filesBody = QJsonDocument(QJsonArray{QJsonObject{
                {"id", "api-target"}, {"version_number", "2.0"}, {"version_type", "release"},
                {"game_versions", QJsonArray{"1.21.1"}}, {"loaders", QJsonArray{"fabric"}},
                {"files", QJsonArray{QJsonObject{
                    {"url", api.baseUrl() + "/fabric-api.jar"}, {"filename", "fabric-api.jar"},
                    {"primary", true}, {"size", 64},
                    {"hashes", QJsonObject{{"sha1", QString(40, QLatin1Char('a'))}}}}}}}})
                .toJson(QJsonDocument::Compact);
            ResourceStore store;
            store.setModrinthApiBaseOverride(api.baseUrl());
            InstanceIconLookup::Options identity;
            identity.modrinthApiBaseOverride = api.baseUrl();
            QElapsedTimer wait;
            wait.start();
            QTimer answer;
            answer.setInterval(10);
            QObject::connect(&answer, &QTimer::timeout, &answer, [&] {
                if (auto *prompt = currentPrompt()) {
                    if (prompt->buttonAt(0)->isEnabled()) prompt->buttonAt(0)->click();
                    else if (wait.elapsed() > 10000) prompt->reject();
                }
            });
            answer.start();
            auto plan = UpgradeAssessment::reviewServerMods(
                w.ui()->overlay(), &store, serverDir, serverId, QStringLiteral("1.21.1"),
                QStringLiteral("fabric"), {}, {}, identity);
            answer.stop();
            const auto references = UpgradeAssessment::replacementReferences(plan.replace, plan.replacements,
                                                                             nullptr, nullptr);
            check(plan.accepted && api.filesHits == 1 && references.size() == 1 &&
                      references.first().versionId == QStringLiteral("api-target") &&
                      !QFileInfo::exists(QDir(serverDir).filePath(QStringLiteral("mods/fabric-api.jar"))),
                  "服务端升级：Fabric API 确认锁定目标版本，评估期间源服务端未写入");
        }
        auto *worldEditor = page->worldEditor();
        worldEditor->setFileEditingOpen(true);
        auto *worldNameEdit = worldEditor->findChild<QLineEdit *>(WorldSettingsPage::nameEditName());
        check(worldNameEdit && worldNameEdit->text() == QStringLiteral("Test"),
              "T42 服务端世界使用客户端存档编辑器读取 level.dat");
        if (worldNameEdit && worldNameEdit->text() == QStringLiteral("Test")) {
            worldNameEdit->setText(QStringLiteral("Server test world"));
            {
                PromptAnswerer prompts({0});
                prompts.start();
                worldEditor->saveButton()->click();
            }
            WorldFiles::LevelData savedWorld;
            check(WorldFiles::readLevelData(QDir(serverDir).filePath(QStringLiteral("world")), &savedWorld) &&
                      savedWorld.info.levelName == QStringLiteral("Server test world") &&
                      propsTextOnDisk() == originalProps,
                  "T42 服务端存档编辑保存 level.dat，保留启动世界配置");
        }
        if (worldSelector) worldSelector->setCurrentIndex(worldSelector->findData(QStringLiteral("second-world")));
        check(worldSelector && page->selectedWorld() == QStringLiteral("second-world") &&
                  ServerRegistry::readProperties(serverId).value(QStringLiteral("level-name")) == QStringLiteral("world"),
              "T42 浏览另一个存档不会改动启动世界");
        if (activateWorld && worldSelector && revert) {
            activateWorld->click();
            selectSection(Section::RawText);
            check(rawEdit->toPlainText().contains(QStringLiteral("level-name=second-world")) &&
                      !propsTextOnDisk().contains(QStringLiteral("level-name=second-world")),
                  "T42 启动世界与原始文本共用待保存的配置");
            revert->click();
            worldSelector->setCurrentIndex(worldSelector->findData(QStringLiteral("world")));
        }
        selectSection(Section::Common);
        const auto transferToggle = [page] {
            return page->findChild<ToggleSwitch *>(MainWindowUI::serverSettingsFieldName(QStringLiteral("accepts-transfers")));
        };
        auto *extra = transferToggle();
        check(extra && !extra->isChecked() && extra->accessibleName() == QStringLiteral("接受转服")
                  && !extra->accessibleDescription().isEmpty() && textFieldOf(QStringLiteral("custom-plugin-option")),
              "T42 已知额外属性有中文开关和说明，第三方属性仍可编辑");

        // ---------- ② 表单改一格 → 保存带亮 → 保存 → 盘上只动了那一行 ----------
        textFieldOf(QStringLiteral("motd"))->setText(QStringLiteral("新的说明"));
        page->serverNameChanged(QStringLiteral("临时名称"));
        check(title->text() == QStringLiteral("临时名称") &&
                  textFieldOf(QStringLiteral("motd"))->text() == QStringLiteral("新的说明"),
              "T42 改名不覆盖尚未保存的属性");
        page->serverNameChanged(serverId);
        check(save->isEnabled() &&
                  saveNote->text() == MainWindowUI::serverSettingsDirtyFieldsNote(1),
              "★★ T42.2 改了一格 ⇒ 「保存」亮了、小字说的是「已修改 1 项」（那几句话是产品"
              "措辞，只有翻译点那一个出处）",
              saveNote->text());
        save->click();
        QApplication::processEvents();
        const QString afterSave = propsTextOnDisk();
        // 写盘那一侧按 Java Properties 的规矩把非 ASCII 转成大写四位的 `\uXXXX`
        // （R9：服务端按 ISO-8859-1 读这份文件，原样写 UTF-8 在游戏里是乱码），
        // 所以这里量的是**转义后**的那一行。
        check(afterSave.contains(QStringLiteral("motd=\\u65B0\\u7684\\u8BF4\\u660E")) &&
                  afterSave.contains(QStringLiteral("#Minecraft server properties")) &&
                  afterSave.contains(QStringLiteral("view-distance=10")) &&
                  !afterSave.contains(QStringLiteral("欢迎来到我的服务端")),
              "★★★ T42.2 保存之后盘上那一份**只动了 motd 那一行**：注释、别的键、键的顺序"
              "都照旧（「用户那份 + 他改的那几项」，不是我们重新生成的一份；非 ASCII 按 "
              "Java Properties 转义成正体的 `\\uXXXX`）",
              afterSave);
        check(saveNote->text() == MainWindowUI::serverSettingsSavedNote() &&
                  !save->isEnabled(),
              "★★ T42.2 存完那一行小字换成「已保存」、按钮又灭了（按过就没了）",
              saveNote->text());
        extra = transferToggle();
        if (extra) extra->setChecked(true);

        // ---------- ③ 切到「原始文本」：表单那笔改动**已经合进文本**了 ----------
        // 这一步量的是"两页看到的不是两份东西"（见 `mergeServerSettingsEdits`）。
        selectSection(Section::RawText);
        QApplication::processEvents();
        check(stack->currentIndex() == static_cast<int>(ServerSettingsPage::Section::RawText) &&
                  rawEdit->toPlainText() == QString(afterSave).replace(
                      QStringLiteral("accepts-transfers=false"), QStringLiteral("accepts-transfers=true")),
              "★★★ T42.3 切到「原始文本」⇒ 文本框里就是**刚存下去的那一份**（表单那笔改动"
              "早合进来了 —— 用户马上要看的正是「我改完之后这份文件长什么样」）",
              rawEdit->toPlainText());

        // ---------- ④ 在文本框里改一行 → 保存 → 整份写回去 ----------
        rawEdit->setPlainText(rawEdit->toPlainText() + QStringLiteral("pvp=false\n"));
        check(save->isEnabled() &&
                  saveNote->text() == MainWindowUI::serverSettingsDirtyRawNote(),
              "★★ T42.4 动了文本框 ⇒ 保存带说的是「原始文本动过」（不是「改过 N 项」）",
              saveNote->text());
        save->click();
        QApplication::processEvents();
        const QString afterRaw = propsTextOnDisk();
        check(afterRaw.contains(QStringLiteral("pvp=false")) &&
                  afterRaw.contains(QStringLiteral("accepts-transfers=true")) &&
                  afterRaw.contains(QStringLiteral("motd=\\u65B0\\u7684\\u8BF4\\u660E")),
              "★★★ T42.4 文本框里加的那一行真的写下去了（保存写回去的就是**这一份原文**；"
              "中文以 `\\uXXXX` 的样子放在原文里 —— 游戏按 ISO-8859-1 读）",
              afterRaw);

        // ---------- ⑤ 切回表单：按新那份重摆，基线也跟着换 ----------
        selectSection(Section::Common);
        QApplication::processEvents();
        check(stack->currentIndex() == static_cast<int>(ServerSettingsPage::Section::Common) &&
                  textFieldOf(QStringLiteral("motd"))->text() == QStringLiteral("新的说明") &&
                  !save->isEnabled(),
              "★★ T42.5 切回表单 ⇒ 按盘上那份重摆、而且**基线也重设到它**（不是「改过」）",
              textFieldOf(QStringLiteral("motd"))->text());

        // ---------- ⑥ 「立即备份」→ 盘上真多一个 zip → 这一列跟着多一行 ----------
        const QString backupDir = BackupFiles::backupDir(BackupFiles::Kind::World);
        const auto zipCount = [&backupDir]() {
            return QDir(backupDir).entryList(QStringList{QStringLiteral("*.zip")}, QDir::Files).size();
        };
        const int zipsBefore = zipCount();
        PromptAnswerer answerer({0});
        answerer.start();
        backupNow->click();
        const bool wrote = pumpUntil(
            [&zipCount, &zipsBefore, backupList]() {
                return zipCount() > zipsBefore && backupList->topLevelItemCount() > 0;
            },
            60000);
        // 收尾那一下的账（那一页重摆过了）已经在上面那两条 `pumpUntil` 里做完了，这里只把
        // 定时器停掉，别让它接着往后点别的框。
        answerer.stop();
        check(wrote, "★★★ T42.6 按「立即备份」⇒ 备份目录里真多一个 zip，而且这一列当场多了"
                     "一行（收尾那一下会把这一页重摆一遍）",
              QStringLiteral("zip %1 → %2 / 列 %3 行")
                  .arg(zipsBefore)
                  .arg(zipCount())
                  .arg(backupList->topLevelItemCount()));
        check(answerer.answered.size() == 1
                  && answerer.answered.first().title.contains(QStringLiteral("备份")),
              "★★ T42.6 打完那一下**当面说了一句**（一张阻塞的「备份完成」卡片 —— 后台那一趟"
              "跑完时从嵌套循环里弹出来的）",
              QStringLiteral("%1 条：%2")
                  .arg(answerer.answered.size())
                  .arg(answerer.answered.isEmpty() ? QString()
                                                   : answerer.answered.first().title));
        if (wrote) {
            check(backupList->topLevelItem(0)->text(0).contains(QStringLiteral("-")) &&
                      !backupList->topLevelItem(0)->data(0, Qt::UserRole).toString().isEmpty(),
                  "★ T42.6 那一行的身份（userData）是盘上那个 zip 的路径 —— 认路径不认那行字",
                  backupList->topLevelItem(0)->data(0, Qt::UserRole).toString());
        }

        // ---------- ⑦ 体检单是 `ServerCheck` 现算的 ----------
        check(checkList->topLevelItemCount() == 0, "T42 未进诊断页时不触发体检");
        selectSection(Section::Check);
        check(pumpUntil([checkList] { return checkList->topLevelItemCount() >= 1; }, 5000) &&
                  !checkSummary->text().isEmpty(),
              "★★ T42.7 体检那一页有总括那句话、单子上也有条目（台词和条目都是 `ServerCheck` "
              "按盘上那些事实现算的）",
              QStringLiteral("总括「%1」/ %2 条")
                  .arg(checkSummary->text())
                  .arg(checkList->topLevelItemCount()));
        // 备份完再来一趟：世界备份那一格不再是 0 —— 体检的原料确实跟着盘走。
        check(checkSummary->text().contains(QStringLiteral("项")),
              "★ T42.7 总括那句是 `summaryText()` 的形态（N 项要处理 · N 项提醒 · N 项说明）",
              checkSummary->text());

        // ---------- ⑧ 玩家名单：四份文件、加一个 / 拿掉一个都真写盘 ----------
        {
            auto *playerNote =
                page->findChild<QLabel *>(MainWindowUI::serverSettingsPlayerNoteName());
            auto *playerCombo = page->findChild<QComboBox *>(QStringLiteral("serverSettingsPlayerSelector"));
            auto *playerTree =
                page->findChild<QTreeWidget *>(MainWindowUI::serverSettingsPlayerTreeName());
            auto *playerAdd = page->findChild<QPushButton *>(
                MainWindowUI::serverSettingsPlayerAddButtonName());
            auto *playerRemove = page->findChild<QPushButton *>(
                MainWindowUI::serverSettingsPlayerRemoveButtonName());
            const bool playersWired =
                playerNote != nullptr && playerCombo != nullptr && playerTree != nullptr
                && playerAdd != nullptr && playerRemove != nullptr;
            check(playersWired,
                  "★ T42.10 玩家名单那一块整块找得到（下拉框 / 名单 / 两颗按钮 / 那行小字）");
            if (playersWired) {
                selectSection(Section::Players);
                QApplication::processEvents();
                check(stack->currentIndex()
                              == static_cast<int>(ServerSettingsPage::Section::Players)
                          && playerCombo->count()
                                 == MainWindowUI::serverSettingsPlayerListCount(),
                      "★ T42.10 切到玩家那一页：四份名单都在那个下拉框里"
                      "（`serverSettingsPlayerListCount()` 是上限）",
                      QString::number(playerCombo->count()));
                bool comboOk = true;
                QStringList comboTitles;
                for (int i = 0; i < playerCombo->count(); ++i) {
                    comboTitles << playerCombo->itemText(i);
                    if (playerCombo->itemText(i)
                        != MainWindowUI::serverSettingsPlayerListTitle(i)) {
                        comboOk = false;
                    }
                }
                check(comboOk,
                      "★ T42.10 下拉框里那几格的字就是唯一出处里那几个名字（**那个下标**"
                      "就是 `ServerPlayers::List` 的下标）",
                      comboTitles.join(QStringLiteral(" / ")));
                check(playerTree->topLevelItemCount() == 0 && !playerRemove->isEnabled()
                          && playerAdd->isEnabled() && !playerNote->text().isEmpty(),
                      "★ T42.10 夹具里白名单还是空的 ⇒ 一棵 0 行的树、「移除…」灰着、"
                      "「加一个人…」亮着、那行小字说着这是哪份文件",
                      playerNote->text());
                const QDir serverDir(ServerRegistry::describe(serverId).dirPath);
                const QString listPath = serverDir.filePath(QStringLiteral("whitelist.json"));
                const QByteArray damaged = QByteArrayLiteral("[{\"name\":\"Alex\"}\n{\"name\":\"Steve\"}]");
                writeFileAt(listPath, damaged);
                auto *reload = page->findChild<QPushButton *>(QStringLiteral("serverPlayersRefresh"));
                if (reload) reload->click();
                QFile listFile(listPath);
                check(reload && !playerAdd->isEnabled() && !playerRemove->isEnabled()
                          && playerNote->text().contains(QStringLiteral("逗号"))
                          && listFile.open(QIODevice::ReadOnly) && listFile.readAll() == damaged,
                      "T42 损坏的名单保留原文件并锁住编辑");
                listFile.close();
                writeFileAt(listPath, QByteArrayLiteral("[]"));
                if (reload) reload->click();
                check(playerAdd->isEnabled(), "T42 名单修好后刷新即可添加");
                const auto readList = [&serverDir](ServerPlayers::List list) {
                    QFile file(serverDir.filePath(ServerPlayers::fileName(list)));
                    if (!file.open(QIODevice::ReadOnly)) {
                        return ServerPlayers::Content{};
                    }
                    return ServerPlayers::parse(list, file.readAll());
                };
                // 加一个人：那一问是**阻塞**的（`InlineMessage::getText` 自己转一层嵌套
                // 事件循环），所以答它那一发只能摆在点按钮**之前**（同 T27.6 那支笔）。
                QTimer::singleShot(0, [] {
                    InlineMessageBox *input = currentPrompt();
                    if (input == nullptr) {
                        return;
                    }
                    if (auto *edit =
                            input->findChild<QLineEdit *>(InlineMessageBox::lineEditName())) {
                        edit->setText(QStringLiteral("alex"));
                    }
                    if (auto *ok =
                            input->findChild<QPushButton *>(InlineMessageBox::buttonName(0))) {
                        ok->click();
                    } else {
                        input->close();
                    }
                });
                playerAdd->click();
                QApplication::processEvents();
                const ServerPlayers::Content afterAdd =
                    readList(ServerPlayers::List::Whitelist);
                check(afterAdd.ok && afterAdd.entries.size() == 1
                          && afterAdd.entries.first().name == QStringLiteral("alex")
                          && afterAdd.entries.first().uuid
                                 == ServerPlayers::offlineUuid(QStringLiteral("alex")),
                      "★★★ T42.10 「加一个人」⇒ 盘上 `whitelist.json` 真多一条，uuid 就是"
                      "离线 UUID（离线服务端直接认得出这人）",
                      afterAdd.entries.isEmpty() ? QStringLiteral("(空)")
                                                 : afterAdd.entries.first().uuid);
                check(playerTree->topLevelItemCount() == 1
                          && playerTree->topLevelItem(0)->text(0).contains(
                              QStringLiteral("alex")),
                      "★ T42.10 这一列当场多了一行（收尾那一下把这一页重摆了）",
                      QString::number(playerTree->topLevelItemCount()));
                playerTree->setCurrentItem(playerTree->topLevelItem(0));
                QApplication::processEvents();
                check(playerRemove->isEnabled(),
                      "★ T42.10 选中一行 ⇒ 「移除…」亮起来（一颗都没选的时候它点不动）");
                QTimer::singleShot(0, [] {
                    InlineMessageBox *box = currentPrompt();
                    if (box == nullptr) {
                        return;
                    }
                    if (auto *yes =
                            box->findChild<QPushButton *>(InlineMessageBox::buttonName(0))) {
                        yes->click();
                    } else {
                        box->close();
                    }
                });
                playerRemove->click();
                QApplication::processEvents();
                const ServerPlayers::Content afterRemove =
                    readList(ServerPlayers::List::Whitelist);
                check(afterRemove.ok && afterRemove.entries.isEmpty()
                          && playerTree->topLevelItemCount() == 0,
                      "★★★ T42.10 「移除」⇒ 盘上那一条真没了、这一列也回到 0 行"
                      "（问过一句才动手）",
                      QString::number(afterRemove.entries.size()));
            }
        }

        // ---------- ⑨ 服务端起 / 停：正开着的这一页跟着翻状态与只读闸 ----------
        {
            auto *statusLabel =
                page->findChild<QLabel *>(MainWindowUI::serverSettingsStatusName());
            auto *workspace = w.findChild<ServerWorkspaceController *>();
            check(statusLabel != nullptr && workspace != nullptr,
                  "T42.11 前提：顶上那行状态和服务端工作区都找得到");
            if (statusLabel != nullptr && workspace != nullptr) {
                selectSection(Section::Common);
                QApplication::processEvents();
                // 改一格、**不保存**：下面要证明"只翻状态"不会把没保存的改动冲掉。
                textFieldOf(QStringLiteral("motd"))->setText(QStringLiteral("还没保存的说明"));
                ServerRun::ServerProcess *process = workspace->ensureProcess(serverId);
                QTemporaryDir serverRunDir;
                process->start(serverId, serverRunDir.path(),
                               QCoreApplication::applicationFilePath(),
                               {QStringLiteral("--fake-server"), QStringLiteral("normal")}, 4000);
                const auto *runningExtra = transferToggle();
                check(worldSelector && !worldSelector->isEnabled() && !worldEditor->isEnabled() &&
                          rawEdit->isReadOnly() && runningExtra && !runningExtra->isEnabled(),
                      "T42 进程进入启动中即锁定世界选择、存档编辑和全部属性");
                const bool running = pumpUntil(
                    [process] { return process->status() == ServerModel::Status::Running; }, 20000);
                check(running, "T42.11 前提：假服务端起来了（没起来后面那几条没有意义）",
                      ServerModel::statusName(process->status()));
                check(serverRow() && !serverRow()->isHidden(), "服务端启动后自动进入运行中筛选结果");
                check(statusLabel->text() == ServerModel::statusName(ServerModel::Status::Running),
                      "★★★ T42.11 服务端一起来，正开着这一页顶上的状态**当场**翻成「运行中」"
                      "（以前要等重开这一页才看得见）",
                      statusLabel->text());
                check(!textFieldOf(QStringLiteral("motd"))->isEnabled() && !save->isEnabled(),
                      "★★ T42.11 在跑 ⇒ 整页只读、保存点不动（它退出时会把自己内存里那份"
                      "`server.properties` 写回盘上）");
                check(textFieldOf(QStringLiteral("motd"))->text()
                          == QStringLiteral("还没保存的说明"),
                      "★★★ T42.11 只翻状态、不重摆表单 ⇒ 用户还没保存的那一格原样还在");
                process->requestStop();
                const bool stopped =
                    pumpUntil([process] { return !process->isRunning(); }, 20000);
                check(stopped, "T42.11 前提：假服务端停下来了",
                      ServerModel::statusName(process->status()));
                check(serverRow() && serverRow()->isHidden(), "服务端停止后自动退出运行中筛选结果");
                check(statusLabel->text() == ServerModel::statusName(process->status()),
                      "★★ T42.11 停下来之后状态那行也跟着翻回去", statusLabel->text());
                check(textFieldOf(QStringLiteral("motd"))->isEnabled(),
                      "★★ T42.11 停了 ⇒ 这一页又能改");
                check(worldSelector && worldSelector->isEnabled() && worldEditor->isEnabled() && !rawEdit->isReadOnly(),
                      "T42 服务端停止后恢复世界和配置编辑");
            }
        }

        auto *versions = w.findChild<VersionManager *>();
        QFile manifest(QDir(serverDir).filePath(QStringLiteral("upgrade-test-manifest.json")));
        const QByteArray manifestData = R"({"versions":[
          {"id":"preview-fixture","type":"snapshot","url":"https://example.invalid/upgrade-preview.json"},
          {"id":"1.21.5-test","type":"release","url":"https://example.invalid/upgrade-new.json"},
          {"id":"1.20.1","type":"release","url":"https://example.invalid/upgrade-current.json"}
        ]})";
        const bool manifestReady = manifest.open(QIODevice::WriteOnly)
                                   && manifest.write(manifestData) == manifestData.size();
        manifest.close();
        check(versions && manifestReady, "Server upgrade catalog has a local version manifest");
        if (versions && manifestReady) {
            versions->setVersionManifestUrlOverride(QUrl::fromLocalFile(manifest.fileName()).toString());
            versions->fetchAvailableVersions();
            check(pumpUntil([versions] { return versions->availableVersions().contains(QStringLiteral("1.21.5-test")); }, 4000),
                  "Server upgrade receives the local manifest through the version manager");
            selectSection(Section::Upgrade);
            auto *game = page->findChild<QComboBox *>(QStringLiteral("serverUpgradeGame"));
            check(game && pumpUntil([game] { return game->findText(QStringLiteral("1.21.5-test")) >= 0; }, 4000)
                       && page->upgradeVersion() == QStringLiteral("1.20.1") && !game->isEditable(),
                  "Entering the server upgrade page populates a dropdown with the current version selected",
                  QStringLiteral("target=%1 choices=%2").arg(page->upgradeVersion()).arg(game ? game->count() : 0));
            if (game) game->setCurrentIndex(game->findText(QStringLiteral("1.21.5-test")));
            check(page->upgradeVersion() == QStringLiteral("1.21.5-test"),
                  "Selecting the game version updates the actual upgrade target without typing");
            auto *snapshots = page->findChild<QAbstractButton *>(QStringLiteral("serverUpgradeShowSnapshots"));
            if (game && snapshots) {
                const auto preview = QStringLiteral("preview-fixture");
                check(!snapshots->isChecked() && game->findText(preview) == -1,
                      "Server upgrade hides manifest snapshots by default");
                snapshots->setChecked(true);
                check(game->findText(preview) >= 0 && page->upgradeVersion() == QStringLiteral("1.21.5-test"),
                      "Showing snapshots preserves the selected release");
                game->setCurrentIndex(game->findText(preview));
                snapshots->setChecked(false);
                check(game->findText(preview) == -1 && page->upgradeVersion().isEmpty(),
                      "Hiding snapshots clears the selected server preview");
            } else {
                check(false, "Server upgrade exposes the snapshot control");
            }
            versions->setVersionManifestUrlOverride({});
        }

        // ---------- ⑩ 收页 ----------
        if (auto *back = host->findChild<QPushButton *>(OverlayHost::overlayBackButtonName())) {
            PromptAnswerer keepDraft({2});
            keepDraft.start();
            back->click();
            keepDraft.stop();
            check(keepDraft.answered.size() == 1 && page->hasPendingChanges() &&
                      textFieldOf(QStringLiteral("motd"))->text() == QStringLiteral("还没保存的说明"),
                  "T42 返回时继续编辑会保留未保存的内容");
            if (revert) revert->click();
            back->click();  // 返回箭头 = reject（见 OverlayHost::showPage）
        }
    });
    QMetaObject::invokeMethod(&w, "openServerSettingsPage", Qt::DirectConnection,
                              Q_ARG(QString, serverId));
    QApplication::processEvents();
    if (runningFilter && runningFilter->isChecked()) runningFilter->click();

    check(pageSeen, "★★ T42.0 点出来的是那一页（`openServerSettingsPage` 经元对象系统驱动）");
    check(currentOverlay() == nullptr, "★ T42.8 按返回箭头 ⇒ 那一页收掉了（没卡在嵌套循环里）");
    // 收页之后盘上那份文件还在（这一节写的是真盘）。
    check(propsTextOnDisk().contains(QStringLiteral("pvp=false")),
          "★ T42.8 收页之后盘上那份 `server.properties` 还是改过的那一份");

    // 用服务端列表的实际启动入口，让假 Java 等到测试发来就绪信号。
    auto *tree = w.findChild<QTreeWidget *>(MainWindowUI::serverListName());
    auto *delegate = tree ? qobject_cast<ListRowDelegate *>(tree->itemDelegate()) : nullptr;
    auto *workspace = w.findChild<ServerWorkspaceController *>();
    auto *activity = w.findChild<ActivityCenterController *>();
    const QModelIndex row = tree ? tree->model()->index(0, 0) : QModelIndex();
    const bool startFixtureReady = delegate && workspace && activity &&
        row.data(Qt::UserRole).toString() == serverId && ServerRegistry::acceptEula(serverId);
    check(startFixtureReady, "T42.12 服务端列表有一份已同意 EULA 的启动夹具");
    if (startFixtureReady) {
        // **每次点击之前重新找那一行**。服务端启停会让 `refreshServerList()` 把整棵树
        // `clear()` 掉再重建 ⇒ 上面那个 `row`（以及任何存下来的 QModelIndex）到那时指向的
        // `QTreeWidgetItem` 已经释放；接的人第一句 `index.data(Qt::UserRole)` 就在读那块
        // 内存。多数时候没崩只是因为那块内存还没被别人用走（2026-11-28 在 ctest 里崩过一次：
        // `mw_check.exe.45268.dmp`，`0xc0000005`，栈在 `QModelIndex::data` → `QTreeModel::data`）。
        const auto serverIndex = [&] {
            for (int i = 0; i < tree->topLevelItemCount(); ++i) {
                if (QTreeWidgetItem *item = tree->topLevelItem(i);
                    item->data(0, Qt::UserRole).toString() == serverId) {
                    return tree->indexFromItem(item);
                }
            }
            return QModelIndex();
        };
        const auto toggleServer = [&] {
            const QModelIndex current = serverIndex();
            if (current.isValid()) {
                delegate->actionTriggered(current, ListRowDelegate::Action::Launch);
            } else {
                check(false, "T42.12 服务端列表里找不到那个服务端的那一行");
            }
        };
        auto *tasks = activity->tasks();
        const auto activeLaunch = [&] {
            for (const auto &task : tasks->active()) {
                if (task.kind == Tasks::TaskKind::ServerLaunch && task.targetId == serverId) {
                    return task.id;
                }
            }
            return Tasks::invalidTaskId();
        };
        toggleServer();
        auto *process = workspace->process(serverId);
        const auto readyTask = activeLaunch();
        // 已停止的状态帧可能先于退出帧到达。等托管通道与服务端目录锁都释放后再点下一次启动。
        const auto stopped = [&] {
            return process && !process->isRunning() && !process->isManaged()
                && !ServerRun::ServerProcess::managedSessionExists(serverDir)
                && !workspace->isExternalRunning(serverId) && !ServerRegistry::worldLockedExternally(serverId)
                && activeLaunch() == Tasks::invalidTaskId() && ListRowDelegate::launchEnabled(serverIndex());
        };
        check(readyTask != Tasks::invalidTaskId() && process &&
                  process->status() == ServerModel::Status::Starting &&
                  !ListRowDelegate::launchEnabled(serverIndex()) &&
                  serverIndex().data(ListRowDelegate::LaunchTextRole).toString() ==
                      ServerModel::statusName(ServerModel::Status::Starting) &&
                  tasks->snapshot(readyTask).detail.contains(QStringLiteral("就绪")),
              "T42.12 服务端尚未就绪时，任务中心显示启动任务");
        if (process && process->isRunning()) {
            check(process->sendCommand(QStringLiteral("ready")) && pumpUntil([&] {
                      return tasks->snapshot(readyTask).state == Tasks::TaskState::Succeeded;
                  }, 5000), "T42.12 收到服务端就绪信号才标记成功");
            bool releasedAtExit = false;
            QObject monitor;
            QObject::connect(process, &ServerRun::ServerProcess::exited, &monitor, [&](const QString &id, int) {
                if (id == serverId)
                    releasedAtExit = !process->isManaged() && !ServerRun::ServerProcess::managedSessionExists(serverDir);
            });
            toggleServer();
            check(pumpUntil(stopped, 8000) &&
                      tasks->snapshot(readyTask).state == Tasks::TaskState::Succeeded,
                  "T42.12 停服后启动任务继续保留成功记录");
            check(releasedAtExit, "T42.12 收到停服退出通知时托管通道和目录锁已释放");
        }
        if (stopped()) {
            toggleServer();
            const auto cancelledTask = activeLaunch();
            toggleServer();
            check(cancelledTask != Tasks::invalidTaskId() && process->status() == ServerModel::Status::Starting &&
                      !ListRowDelegate::launchEnabled(serverIndex()),
                  "T42.12 服务端启动中禁用列表按钮");
            if (auto *consoles = w.findChild<ServerConsoleController *>()) {
                consoles->open(serverId);
                // 控制台没有主窗（见 `ServerConsoleController::open()`），所以它不是 `w` 的孩子，
                // 得从顶层窗里挑。
                ServerConsolePage *console = nullptr;
                for (QWidget *top : QApplication::topLevelWidgets()) {
                    if (auto *candidate = qobject_cast<ServerConsolePage *>(top)) {
                        console = candidate;
                        break;
                    }
                }
                check(console != nullptr && console->isWindow() && console->parentWidget() == nullptr &&
                          !console->windowFlags().testFlag(Qt::WindowStaysOnTopHint),
                      "T42.13 服务端控制台是没有主的顶层窗（有主的窗在 Windows 上永远压在主窗上面）");
                if (console != nullptr) {
                    if (auto *stop = console->findChild<QPushButton *>(MainWindowUI::serverConsoleStopButtonName())) {
                        stop->click();
                    }
                    console->close();
                }
            }
            check(pumpUntil([&] {
                      return cancelledTask != Tasks::invalidTaskId() && stopped() &&
                             tasks->snapshot(cancelledTask).state == Tasks::TaskState::Cancelled;
                  }, 8000), "T42.12 启动期间主动停止，任务记为已取消");
        }
        if (stopped()) {
            toggleServer();
            const auto failedTask = activeLaunch();
            bool offeredAgent = false;
            QTimer dismiss;
            QObject::connect(&dismiss, &QTimer::timeout, [&] {
                if (auto *prompt = currentPrompt()) {
                    auto *ask = prompt->buttonAt(1);
                    offeredAgent = ask && ask->text() == MainWindowUI::taskDetailAskAgentText();
                    if (auto *button = offeredAgent ? ask : prompt->buttonAt(0)) button->click();
                }
            });
            dismiss.start(25);
            check(failedTask != Tasks::invalidTaskId() && process->sendCommand(QStringLiteral("exit-before-ready")) && pumpUntil([&] {
                      const auto task = tasks->snapshot(failedTask);
                      return task.state == Tasks::TaskState::Failed &&
                             task.errorSummary.contains(QStringLiteral("退出码 0"));
                  }, 5000), "T42.12 未就绪便退出，退出码为 0 也记为启动失败");
            auto *tabs = w.findChild<QTabWidget *>(MainWindowUI::tabWidgetName());
            check(tabs && pumpUntil([&] {
                      return offeredAgent && tabs->currentIndex() == MainWindowUI::agentTabIndex();
                  }, 5000), "服务端异常退出弹窗可进入智能体");
            // 夹具没有配置模型，进入智能体会打开设置页。先在所属选项卡关闭它。
            if (w.ui()->overlay()->pageOpen()) w.ui()->overlay()->dismiss();
            check(!w.ui()->overlay()->isOpen(), "T42 返回服务端列表前已退出智能体设置");
        }
    }

    // 用真 jar 里的单色图片验证图标来源。禁用文件也能反查，但不参与更新。
    {
        auto modServer = info;
        modServer.name = QStringLiteral("T42-Fabric");
        modServer.flavor = ServerInstall::Flavor::Fabric;
        const auto id = modServer.name;
        const auto folder = AppPaths::serverDir(id);
        const auto jar = folder + QStringLiteral("/mods/renamed.jar.disabled");
        const auto manifest = root.filePath(QStringLiteral("fabric.mod.json"));
        const auto png = root.filePath(QStringLiteral("embedded.png"));
        writeFileAt(manifest, R"({"icon":"assets/logo.png"})");
        QImage icon(16, 16, QImage::Format_RGB32);
        const QColor color(19, 187, 81);
        icon.fill(color);
        ModpackExport::FileHashes hashes;
        const bool ready = ServerRegistry::createServer(id, modServer, &problem) &&
            QDir().mkpath(QFileInfo(jar).absolutePath()) && icon.save(png) &&
            ZipUtil::createZip(jar, {{QStringLiteral("fabric.mod.json"), manifest},
                                     {QStringLiteral("assets/logo.png"), png}}) &&
            ModpackExport::hashFile(jar, true, &hashes, &problem);
        check(ready, "T42 服务端模组文件及内嵌图标生成成功", problem);
        if (ready) {
            writeFileAt(folder + QStringLiteral("/server.jar"), "server");
            modApi.modrinthReply = QJsonDocument(QJsonObject{{hashes.sha1, QJsonObject{
                {"id", "v42"}, {"project_id", "T42Mod"}, {"version_number", "1.0"},
                {"files", QJsonArray{QJsonObject{{"hashes", QJsonObject{{"sha1", hashes.sha1}, {"sha512", hashes.sha512}}},
                    {"filename", "original.jar"}, {"url", "https://cdn.modrinth.com/data/original.jar"},
                    {"size", QFileInfo(jar).size()}}}}}}}).toJson(QJsonDocument::Compact);
            modApi.modrinthProjectsReply = R"([{"id":"T42Mod","slug":"test","title":"Server Mod"}])";
            modApi.curseForgeReply = R"({"data":{"exactMatches":[]}})";
            if (auto *tabs = w.findChild<QTabWidget *>(MainWindowUI::tabWidgetName()))
                tabs->setCurrentIndex(MainWindowUI::instancesTabIndex());
            QApplication::processEvents();
            QMetaObject::invokeMethod(&w, "openServerSettingsPage", Qt::DirectConnection, Q_ARG(QString, id));
            auto *page = w.ui()->overlay()->findChild<ServerSettingsPage *>();
            auto *files = page && page->isVisible() ? page->contentFilesPage() : nullptr;
            check(files != nullptr, "T42 服务端模组列表已创建");
            if (files) {
                auto *sections = page->findChild<QTreeWidget *>(MainWindowUI::serverSettingsSectionListName());
                if (sections) {
                    const auto mods = sections->findItems(MainWindowUI::serverSettingsContentKindTitle(0),
                                                          Qt::MatchExactly | Qt::MatchRecursive);
                    if (mods.size() == 1 && !mods.first()->isHidden()) sections->setCurrentItem(mods.first());
                }
                const auto expected = QFileInfo(jar).absolutePath();
                check(files->directory() == expected && files->isVisible(),
                      "T42 从其他服务端转到 Fabric 模组页，显示当前服务端的 mods 目录",
                      QStringLiteral("expected=%1 dir=%2").arg(expected, files->directory()));
                const auto row = [files]() -> QListWidgetItem * {
                    return files->list()->count() == 1 ? files->list()->item(0) : nullptr;
                };
                const auto embedded = [row, color] {
                    if (!row()) return false;
                    const auto image = row()->data(Qt::DecorationRole).value<QPixmap>().toImage();
                    return !image.isNull() && image.pixelColor(image.rect().center()) == color;
                };
                const auto details = [&] {
                    return QStringLiteral("dir=%1 rows=%2 state=%3 icon=%4 note=%5 hits=%6/%7/%8")
                        .arg(files->directory()).arg(files->list()->count())
                        .arg(row() ? int(row()->checkState()) : -1).arg(embedded())
                        .arg(row() ? row()->data(Qt::AccessibleDescriptionRole).toString() : QString())
                        .arg(modApi.count("modrinth-version-files")).arg(modApi.count("modrinth-projects"))
                        .arg(modApi.count("curseforge-fingerprints"));
                };
                const bool identified = pumpUntil([&] {
                    return embedded() && row()->checkState() == Qt::Unchecked &&
                        row()->data(Qt::AccessibleDescriptionRole).toString().contains(
                            QStringLiteral("Modrinth · Server Mod"));
                }, 6000);
                check(identified, "T42 服务端禁用模组按文件内容识别来源，并显示包内图标", details());
                files->refresh();
                check(embedded() && modApi.count("modrinth-version-files") == 1 &&
                    modApi.count("modrinth-version-files-update") == 0 && modApi.count("modrinth-project-version") == 0,
                    "T42 相同清单刷新不重复反查，也不为禁用文件请求更新", details());
                const auto readBytes = [](const QString &path) {
                    QFile file(path);
                    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray{};
                };
                const auto originalBytes = readBytes(jar);
                // 图标读取和 Windows 文件扫描可能短暂占用 JAR。确认夹具已成功换版，
                // 再核对更新逻辑，避免把夹具写失败当作更新确认已放行。
                const auto replaceFixture = [&readBytes](const QString &path, const QByteArray &data) {
                    QDeadlineTimer deadline(2000);
                    QString error;
                    do {
                        QSaveFile file(path);
                        if (file.open(QIODevice::WriteOnly) && file.write(data) == data.size()
                            && file.commit() && readBytes(path) == data) return true;
                        error = file.errorString();
                        QThread::msleep(15);
                    } while (!deadline.hasExpired());
                    check(false, "T42 未能替换并读回模组夹具", path + QStringLiteral(" — ") + error);
                    return false;
                };
                const auto originalLookup = modApi.modrinthReply;
                modApi.modrinthReply = "{}";
                replaceFixture(jar, QByteArrayLiteral("replacement"));
                files->refresh();
                const bool replaced = pumpUntil([&] { return modApi.count("curseforge-fingerprints") >= 2; }, 6000);
                check(replaced
                      && row() && !embedded() &&
                      !row()->data(Qt::AccessibleDescriptionRole).toString().contains(QStringLiteral("Modrinth")),
                      "T42 同路径更换文件后重新识别，旧图标和旧来源清除", details());

                // 对同一份 JAR 走真实的列表选择、批量开关、更新确认和本地下载。
                const QString enabled = expected + QStringLiteral("/renamed.jar");
                const QString upstream = expected + QStringLiteral("/upstream-2.jar");
                const auto nextJar = root.filePath(QStringLiteral("t42-upstream-2.jar"));
                writeFileAt(manifest, R"({"id":"t42","version":"2.0","icon":"assets/logo.png"})");
                check(ZipUtil::createZip(nextJar, {{QStringLiteral("fabric.mod.json"), manifest},
                                                   {QStringLiteral("assets/logo.png"), png}}),
                      "T42 生成新版模组下载夹具");
                const auto nextBytes = readBytes(nextJar);
                const auto digest = QString::fromLatin1(QCryptographicHash::hash(nextBytes, QCryptographicHash::Sha1).toHex());
                QByteArray served(nextBytes.size(), '!');
                int downloads = 0;
                std::function<void()> beforeReply;
                QTcpServer cdn;
                check(cdn.listen(QHostAddress::LocalHost, 0), "T42 服务端模组下载使用本地接口");
                QObject::connect(&cdn, &QTcpServer::newConnection, &cdn, [&] {
                    while (auto *socket = cdn.nextPendingConnection()) {
                        QObject::connect(socket, &QTcpSocket::readyRead, socket, [&, socket] {
                            socket->readAll();
                            ++downloads;
                            if (beforeReply) beforeReply();
                            socket->write("HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Length: " +
                                          QByteArray::number(served.size()) + "\r\n\r\n" + served);
                            socket->disconnectFromHost();
                        });
                    }
                });
                const QJsonObject release{
                    {"id", "v43"}, {"project_id", "T42Mod"}, {"version_number", "2.0"},
                    {"date_published", "2026-11-01T00:00:00Z"}, {"version_type", "release"},
                    {"game_versions", QJsonArray{"1.20.1"}}, {"loaders", QJsonArray{"fabric"}},
                    {"files", QJsonArray{QJsonObject{
                        {"hashes", QJsonObject{{"sha1", digest}}}, {"filename", "upstream-2.jar"},
                        {"primary", true}, {"size", nextBytes.size()},
                        {"url", QStringLiteral("http://127.0.0.1:%1/upstream-2.jar").arg(cdn.serverPort())}}}}};
                modApi.modrinthReply = originalLookup;
                modApi.modrinthVersionFilesUpdateReply =
                    QJsonDocument(QJsonObject{{hashes.sha1, release}}).toJson(QJsonDocument::Compact);
                replaceFixture(jar, originalBytes);
                files->refresh();
                using Action = InstanceFilesPage::SelectionAction;
                const auto action = [files](Action which) { return files->selectionButtonAt(int(which)); };
                const auto click = [&](Action which) {
                    if (row()) row()->setSelected(true);
                    if (auto *button = action(which); button && button->isEnabled()) button->click();
                };
                // 点开关后的警告也在嵌套事件循环里，先安排应答，失败时直接打印原文。
                const auto toggle = [&](Action which, bool expectBusy = false, QTimer *release = nullptr) {
                    PromptAnswerer prompts({0});
                    prompts.start();
                    click(which);
                    if (release) {
                        check(release->isActive() && prompts.answered.isEmpty() && QFileInfo::exists(jar),
                              "T42 临时占用时点击立即返回，等待期间不嵌套处理事件");
                    }
                    const auto wanted = which == Action::Enable ? enabled : jar;
                    const bool complete = pumpUntil([&] {
                        return !prompts.answered.isEmpty() || (!expectBusy && QFileInfo::exists(wanted));
                    }, 4000);
                    prompts.stop();
                    const auto first = prompts.answered.value(0);
                    const auto message = first.title + QLatin1Char(' ') + first.text + QLatin1Char(' ') + first.note;
                    if (expectBusy) {
                        check(prompts.answered.size() == 1 && first.title.contains(QStringLiteral("0 / 1"))
                                  && first.text.contains(QStringLiteral("renamed.jar")),
                              "T42 持续占用时提示改名失败和文件名", message);
                    } else {
                        check(complete && prompts.answered.isEmpty(), "T42 切换模组状态没有意外提示", message);
                    }
                };
#ifdef Q_OS_WIN
                // 允许后台读写，但不给 FILE_SHARE_DELETE，模拟扫描 JAR 时的改名冲突。
                const auto hold = [](const QString &path) {
                    return CreateFileW(QDir::toNativeSeparators(path).toStdWString().c_str(), GENERIC_READ,
                                       FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                                       FILE_ATTRIBUTE_NORMAL, nullptr);
                };
                const HANDLE brief = hold(jar);
                check(brief != INVALID_HANDLE_VALUE, "T42 启用前临时占用禁用的 JAR");
                {
                    const auto from = root.filePath(QStringLiteral("t42-staging/update.jar"));
                    const auto to = root.filePath(QStringLiteral("t42-live/update.jar"));
                    const auto payload = QByteArrayLiteral("release");
                    FileRename::Move publish{from, to};
                    check(writeFileAt(from, payload) && QDir().mkpath(QFileInfo(to).absolutePath()) &&
                              publish.remember() && !publish.attempt() && publish.moved &&
                              readBytes(to) == payload && !QFileInfo::exists(from),
                          "T42 更新暂存目录中的文件可按已核对的身份跨目录发布", publish.problem);
                    FileRename::Move restore{to, from};
                    check(restore.remember() && writeFileAt(from, "external") && !restore.attempt() && !restore.moved &&
                              readBytes(to) == payload && readBytes(from) == QByteArrayLiteral("external"),
                          "T42 回滚重试期间出现同名文件时保留两份内容");
                }
                QTimer releaseJar;
                releaseJar.setSingleShot(true);
                QObject::connect(&releaseJar, &QTimer::timeout, &releaseJar, [brief] {
                    if (brief != INVALID_HANDLE_VALUE) CloseHandle(brief);
                });
                releaseJar.start(250);
                toggle(Action::Enable, false, &releaseJar);
                if (releaseJar.isActive()) {
                    releaseJar.stop();
                    if (brief != INVALID_HANDLE_VALUE) CloseHandle(brief);
                }
#else
                toggle(Action::Enable);
#endif
                check(!QFileInfo::exists(jar) && readBytes(enabled) == originalBytes,
                      "T42 批量启用移除禁用后缀，保留原文件内容");
#ifdef Q_OS_WIN
                const HANDLE busy = hold(enabled);
                check(busy != INVALID_HANDLE_VALUE, "T42 禁用前持续占用启用的 JAR");
                if (busy != INVALID_HANDLE_VALUE) {
                    QElapsedTimer elapsed;
                    elapsed.start();
                    toggle(Action::Disable, true);
                    CloseHandle(busy);
                    check(elapsed.elapsed() >= 1000 && elapsed.elapsed() < 5000 &&
                              readBytes(enabled) == originalBytes && !QFileInfo::exists(jar),
                          "T42 持续占用时限时返回且原模组不变", QString::number(elapsed.elapsed()));
                }
#endif
                toggle(Action::Disable);
                check(!QFileInfo::exists(enabled) && readBytes(jar) == originalBytes,
                      "T42 批量禁用只给选中的模组加后缀");
                const auto occupied = root.filePath(QStringLiteral("occupied.jar"));
                const auto other = QByteArrayLiteral("different");
                check(writeFileAt(occupied, other) && !FileRename::moveNoReplace(jar, occupied)
                          && readBytes(jar) == originalBytes && readBytes(occupied) == other,
                      "T42 改名遇到同名目标时原件和目标内容均保留");
                toggle(Action::Enable);
                const auto readyToUpdate = [&] {
                    return pumpUntil([&] {
                        if (!row()) return false;
                        row()->setSelected(true);
                        return action(Action::Update) && action(Action::Update)->isEnabled();
                    }, 10000);
                };
                const bool available = readyToUpdate();
                check(available, "T42 启用后自动查询新版本并激活批量更新", details());
                if (available) {
                    PromptAnswerer cancel({1});
                    QString differences;
                    cancel.prepareFirstAnswer = [&] {
                        auto *text = currentPrompt()->findChild<QPlainTextEdit *>(QStringLiteral("modUpdateDifferenceText"));
                        if (text && text->isVisible()) differences = text->toPlainText();
                        return true;
                    };
                    cancel.start();
                    click(Action::Update);
                    cancel.stop();
                    check(cancel.answered.size() == 1 && cancel.answered.first().text.contains(id)
                              && differences.contains(QStringLiteral("renamed.jar"))
                              && differences.contains(QStringLiteral("2.0"))
                              && downloads == 0 && readBytes(enabled) == originalBytes,
                          "T42 更新预览列出所选服务端、模组和目标版本，取消不下载");

                    // 确认框保持打开时外部更换文件。旧计划必须在请求下载前作废。
                    const QByteArray external = QByteArrayLiteral("T42-external-change");
                    PromptAnswerer stale({0, 0});
                    stale.prepareFirstAnswer = [&] {
                        const bool written = stale.answered.first().title == QStringLiteral("更新服务端模组")
                            && replaceFixture(enabled, external);
                        check(written, "T42 先在更新确认框打开期间写入并回读外部修改");
                        return written;
                    };
                    stale.start();
                    click(Action::Update);
                    stale.stop();
                    check(stale.answered.size() == 2 && stale.answered.last().title == QStringLiteral("更新清单已变化")
                              && downloads == 0 && readBytes(enabled) == external,
                          "T42 确认期间文件已更换时拒绝旧更新方案，外部修改保留", stale.answered.value(1).text);
                    replaceFixture(enabled, originalBytes);
                    files->refresh();
                    check(readyToUpdate(), "T42 恢复原模组后可重新检测可用版本", details());

                    const int beforeBroken = downloads;
                    PromptAnswerer rejectBroken({0, 0});
                    rejectBroken.start();
                    click(Action::Update);
                    const bool failed = pumpUntil([&] { return rejectBroken.answered.size() >= 2; }, 20000);
                    rejectBroken.stop();
                    check(failed && rejectBroken.answered.value(1).title == QStringLiteral("更新失败")
                              && downloads > beforeBroken && readBytes(enabled) == originalBytes && !QFileInfo::exists(upstream),
                          "T42 新版大小正确但哈希不符时，服务端原模组保留且没有额外副本", rejectBroken.answered.value(1).text);
                    if (failed) {
                        served = nextBytes;
#if defined(Q_OS_WIN) || (defined(Q_OS_LINUX) && defined(F_OFD_SETLK))
                        // 通过预检后才在下载回包前模拟外部开服，确认暂存文件不会覆盖运行中的模组。
                        if (readyToUpdate()) {
                            writeFileAt(folder + QStringLiteral("/server.properties"), "level-name=world\n");
                            QFile lock(folder + QStringLiteral("/world/session.lock"));
                            writeFileAt(lock.fileName(), QByteArrayLiteral("lock"));
                            bool locked = false;
                            beforeReply = [&] {
                                if (lock.isOpen() || !lock.open(QIODevice::ReadWrite | QIODevice::ExistingOnly)) return;
#ifdef Q_OS_WIN
                                OVERLAPPED offset{};
                                locked = LockFileEx(reinterpret_cast<HANDLE>(_get_osfhandle(lock.handle())),
                                    LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &offset);
#else
                                struct flock range{};
                                range.l_type = F_WRLCK;
                                range.l_whence = SEEK_SET;
                                locked = fcntl(lock.handle(), F_OFD_SETLK, &range) == 0;
#endif
                            };
                            PromptAnswerer busy({0, 0});
                            busy.start();
                            click(Action::Update);
                            const bool stopped = pumpUntil([&] { return busy.answered.size() >= 2; }, 20000);
                            busy.stop();
                            beforeReply = {};
                            lock.close();
                            check(locked && stopped && busy.answered.last().text.contains(MainWindowUI::serverSettingsRunningNote())
                                      && readBytes(enabled) == originalBytes && !QFileInfo::exists(upstream),
                                  "T42 下载过程中外部开服，发布前发现世界锁并保留原模组");
                        } else check(false, "T42 服务端仍可重试以验证下载过程中外部开服");
#endif
                        const bool retriable = readyToUpdate();
                        check(retriable, "T42 校验失败后允许重新选择更新", details());
                        if (retriable) {
                            PromptAnswerer accept({0});
                            accept.start();
                            click(Action::Update);
                            const bool installed = pumpUntil([&] { return readBytes(enabled) == nextBytes; }, 20000);
                            accept.stop();
                            check(installed && !QFileInfo::exists(upstream) && !QFileInfo::exists(jar),
                                  "T42 校验通过后以本地原名更新，服务端不会同时加载新旧两份模组");
                        }
                    }
                }
            }
            w.ui()->overlay()->dismiss();
        }
    }
    {
        auto pluginServer = info;
        pluginServer.name = QStringLiteral("T42-Paper");
        pluginServer.flavor = ServerInstall::Flavor::Paper;
        const auto id = pluginServer.name;
        const auto folder = AppPaths::serverDir(id);
        const auto plugins = folder + QStringLiteral("/plugins");
        const bool created = ServerRegistry::createServer(id, pluginServer, &problem) && QDir().mkpath(plugins);
        check(created, "T42 创建插件服务端", problem);
        if (created) {
            writeFileAt(folder + QStringLiteral("/server.jar"), "server");
            writeFileAt(plugins + QStringLiteral("/example.jar.disabled"), "disabled");
            writeFileAt(plugins + QStringLiteral("/config.yml"), "ignored");
            QMetaObject::invokeMethod(&w, "openServerSettingsPage", Qt::DirectConnection, Q_ARG(QString, id));
            auto *page = w.ui()->overlay()->findChild<ServerSettingsPage *>();
            auto *sections = page ? page->findChild<QTreeWidget *>(MainWindowUI::serverSettingsSectionListName()) : nullptr;
            if (sections) {
                const auto pages = sections->findItems(MainWindowUI::serverSettingsContentKindTitle(2),
                                                        Qt::MatchExactly | Qt::MatchRecursive);
                if (pages.size() == 1 && !pages.first()->isHidden()) sections->setCurrentItem(pages.first());
            }
            auto *files = page ? page->contentFilesPage() : nullptr;
            check(files && files->directory() == plugins && !files->canFilterUpdates() && files->batchMode() &&
                      files->list()->count() == 1 && files->list()->item(0)->checkState() == Qt::Unchecked,
                  "T42 切换到插件服仅列出插件 JAR，清除模组更新状态");
            w.ui()->overlay()->dismiss();
        }
    }
    {
        auto legacy = info;
        legacy.name = QStringLiteral("T42-Vanilla1122");
        legacy.gameVersion = QStringLiteral("1.12.2");
        const QString id = legacy.name;
        const bool created = ServerRegistry::createServer(id, legacy, &problem);
        check(created, "T42 在隔离目录创建 1.12.2 配置", problem);
        if (created) {
            writeFileAt(AppPaths::serverDir(id) + QStringLiteral("/server.jar"), "server");
            const auto path = ServerRegistry::propertiesPath(id);
            writeFileAt(path, "#legacy\r\ndifficulty=1\r\ngamemode=0\nlevel-type=DEFAULT");
            QMetaObject::invokeMethod(&w, "openServerSettingsPage", Qt::DirectConnection, Q_ARG(QString, id));
            auto *page = w.ui()->overlay()->findChild<ServerSettingsPage *>();
            auto *save = page ? page->findChild<QPushButton *>(MainWindowUI::serverSettingsSaveButtonName()) : nullptr;
            const auto choice = [page](const QString &key) {
                return page ? page->findChild<QComboBox *>(MainWindowUI::serverSettingsFieldName(key)) : nullptr;
            };
            auto *difficulty = choice(QStringLiteral("difficulty"));
            auto *mode = choice(QStringLiteral("gamemode"));
            check(save && difficulty && mode && difficulty->currentIndex() == 1 && mode->currentIndex() == 0 &&
                      difficulty->currentData() == QStringLiteral("1") && mode->currentData() == QStringLiteral("0") &&
                      !page->hasPendingChanges(), "T42 1.12.2 难度与模式按数字读入，打开设置不产生修改");
            if (save && difficulty && mode) {
                page->setSection(ServerSettingsPage::Section::Common);
                difficulty->setCurrentIndex(3);
                mode->setCurrentIndex(1);
                save->click();
                const QByteArray expected("#legacy\r\ndifficulty=3\r\ngamemode=1\nlevel-type=DEFAULT");
                QFile file(path);
                check(file.open(QIODevice::ReadOnly) && file.readAll() == expected && !page->hasPendingChanges(),
                      "T42 1.12.2 表单保存只改两个数字，保留混合行尾与其他属性");
                file.close();
                const auto external = expected + QByteArrayLiteral("\n#external");
                writeFileAt(path, external);
                page->actionRequested(QStringLiteral("fix-values"));
                page->setFieldValue(QStringLiteral("motd"), QStringLiteral("local"));
                PromptAnswerer conflict({0});
                conflict.start();
                save->click();
                conflict.stop();
                check(conflict.answered.size() == 1 && page->hasPendingChanges() &&
                          file.open(QIODevice::ReadOnly) && file.readAll() == external,
                      "T42 恢复默认值不会重置外部修改检查，保存冲突时两份改动都保留");
                if (auto *revert = page->findChild<QPushButton *>(MainWindowUI::serverSettingsRevertButtonName()))
                    revert->click();
            }
            w.ui()->overlay()->dismiss();
        }
    }
    if (workspace) {
        auto *consoles = w.findChild<ServerConsoleController *>();
        auto *server = workspace->ensureProcess(serverId);
        server->start(serverId, serverDir, QCoreApplication::applicationFilePath(),
                      {QStringLiteral("--fake-server"), QStringLiteral("never")}, 200);
        const bool ready = pumpUntil([&] { return server->status() == ServerModel::Status::Running; }, 5000);
        if (consoles && ready) consoles->open(serverId);
        QPointer<ServerConsolePage> console;
        for (QWidget *window : QApplication::topLevelWidgets()) {
            if (auto *page = qobject_cast<ServerConsolePage *>(window); page && page->isVisible()) {
                console = page;
                break;
            }
        }
        check(ready && console && server->requestStop() &&
                  pumpUntil([&] { return server->forceKillAllowed(); }, 3000),
              "T42 服务端超出保存宽限期后允许请求强制结束");
        if (console && server->forceKillAllowed()) {
            w.hide();
            PromptAnswerer cancel({1});
            cancel.start();
            console->forceKillRequested();
            cancel.stop();
            check(w.isVisible() && cancel.answered.size() == 1 && cancel.answered.first().defaultButton == 1 &&
                      server->isRunning() && !server->wasForceKilled(),
                  "T42 从独立控制台强制结束会唤回主窗，默认取消且保留服务端");
            PromptAnswerer confirm({0});
            confirm.start();
            if (console) console->forceKillRequested();
            confirm.stop();
            check(confirm.answered.size() == 1 && pumpUntil([&] { return !server->isRunning(); }, 5000) &&
                      server->wasForceKilled(), "T42 明确确认后才结束同一服务端");
        }
        if (server->isRunning()) {
            server->forceKill();
            pumpUntil([&] { return !server->isRunning(); }, 5000);
        }
        if (consoles) consoles->closeAll();
    }
    w.close();
    QApplication::processEvents();
    if (oldModrinth.isValid()) sandbox.setValue(modrinthKey, oldModrinth);
    else sandbox.remove(modrinthKey);
    if (oldCurseForge.isValid()) sandbox.setValue(curseForgeKey, oldCurseForge);
    else sandbox.remove(curseForgeKey);
    sandbox.setValue(QStringLiteral("Launcher/Folders"), foldersBefore);
    sandbox.setValue(QStringLiteral("Launcher/CurrentFolder"), currentBefore);
    sandbox.sync();
    AppPaths::setMinecraftDir(originalDir);
    check(AppPaths::minecraftDir() == originalDir, "T42.9 数据根目录换回来了");
}

