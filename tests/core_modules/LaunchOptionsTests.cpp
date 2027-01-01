#include "Support.hpp"
#include "download/AssetNames.hpp"
#include "support/SettingsIsolation.hpp"
#include "util/MemoryBudget.hpp"
#include "launcher/LibraryRules.hpp"

#include <QElapsedTimer>
#include <QThread>

void runLaunchOptionsTests(const QString &sandbox) {
    const QString metaDir = QStringLiteral(REPO_ROOT_PATH) + "/tests/meta";
    const QString settingsDir = sandbox + "/wtfml-launch-options-settings";
    // ---- 低内存判断（启动前那一问） ----
    check(!MemoryBudget::lowMemory(4096, 32768), "MB1 32 GB 可用时 4 GB 堆不提醒");
    check(MemoryBudget::lowMemory(8192, 10000), "MB1 8 GB 堆、10 GB 可用时提醒（留 20% 余量）");
    check(!MemoryBudget::lowMemory(0, 100), "MB1 没设堆（0）时不提醒");
    check(!MemoryBudget::lowMemory(4096, -1), "MB1 问不到可用内存时不提醒（不拿猜的数拦人）");
    check(MemoryBudget::lowMemory(1024, 1024), "MB1 恰好等于可用时也提醒（堆之外还要占）");
    check(!MemoryBudget::lowMemoryFor(4096, 0, 32768), "MB2 没开别的实例时按单份算（32 GB 不提醒）");
    check(MemoryBudget::lowMemoryFor(4096, 5 * 4096, 20000),
          "MB2 五份实例合计 24 GB，对 20 GB 可用时提醒");
    check(!MemoryBudget::lowMemoryFor(4096, 5 * 4096, 65536),
          "MB2 合计 24 GB、可用 64 GB 时不提醒");
    check(MemoryBudget::lowMemoryFor(4096, -100, 32768) == false,
          "MB2 已开合计为负时按 0 处理，不误报");
    check(MemoryBudget::lowPackLaunchMb(8448, 0, 10752) == 8448,
          "MB2 低内存选项采用当前自动堆预算");
    check(MemoryBudget::lowPackLaunchMb(8448, 4096, 10752) == 4352,
          "MB2 低内存选项给已启动实例留预算");
    const int remaining = MemoryBudget::remainingHeapMb(8192, 7168);
    check(remaining == 1024 && MemoryBudget::packHeapLimitMb(13056, remaining) >= 8960 &&
              MemoryBudget::remainingHeapMb(8192, -1) == 8192 &&
              MemoryBudget::remainingHeapMb(8192, 9216) == 0,
          "MB2 已驻留内存计入系统读数，超出上限或无法读取时保守处理");
    check(MemoryBudget::lowMemory(2048, 0) && MemoryBudget::packHeapLimitMb(0, 1024) == 0,
          "MB2 可用量读到零时给出内存警告");
#if defined(Q_OS_WIN) || defined(Q_OS_LINUX)
    check(SystemMemory::processResidentMb(QCoreApplication::applicationPid()) >= 0 &&
              SystemMemory::processResidentMb(0) == -1,
          "MB2 系统可以读取当前进程的物理内存占用");
#endif
    const int lowMb = MemoryBudget::lowPackLaunchMb(768, 0, 1536);
    check(lowMb == 2048 && MemoryBudget::lowMemory(lowMb, 1536),
          "MB2 低内存选项最低 2 GiB，内存不足时仍触发警告");
    const QString pack = sandbox + QStringLiteral("/launch-memory-pack");
    const QString config = pack + QStringLiteral("/config/memorysettings.json");
    const QString mod = pack + QStringLiteral("/mods/memorysettings-1.21-6.0.jar");
    const QByteArray memoryConfig = R"json({
        // Cupboard 写出的客户端阈值
        "minimumClient":{"minimumClient":6000}, /* 单位 MB */
        "maximumClient":{"maximumClient":13000},
        "recommendedMemory":{"memory values":["32000:12000","16000:8000","64000:16000","bad"]},
        "howtolink":{"howtolink":"https://example.invalid/a//b"},
        "disableWarnings":{"disableWarnings":false}
    })json";
    writeFileAt(config, memoryConfig);
    writeFileAt(mod + QStringLiteral(".disabled"), "fixture");
    check(MemoryBudget::modpackMinimumMb(pack) == 0,
          "MB3 模组已禁用时忽略遗留的内存配置");
    writeFileAt(mod, "fixture");
    check(MemoryBudget::modpackMinimumMb(pack) == 6000,
          "MB3 读取 Cupboard 带注释配置中的客户端阈值");
    check(MemoryBudget::modpackHints(pack, 8000).recommendedMb == 8000 &&
              MemoryBudget::modpackHints(pack, 24000).recommendedMb == 10000 &&
              MemoryBudget::modpackHints(pack, 32000).recommendedMb == 12000 &&
              MemoryBudget::modpackHints(pack, 96000).recommendedMb == 13000,
          "MB3 推荐堆按物理内存档插值，并遵守最高客户端堆");
    writeFileAt(config, QByteArray(memoryConfig).replace("false", "true"));
    check(MemoryBudget::modpackMinimumMb(pack) == 0,
          "MB3 关闭模组警告时也跳过启动前提醒");
    writeFileAt(config, QByteArray(memoryConfig).replace("6000", "6000.5"));
    check(MemoryBudget::modpackMinimumMb(pack) == 0,
          "MB3 畸形阈值不触发启动前提醒");
    QDir(settingsDir).removeRecursively();
    QDir().mkpath(settingsDir);

    // 这一节把 QSettings 搬进 settingsDir 验"真落盘"。收尾靠守卫还原成**进来之前的**
    // 默认格式和路径（入口那一套），不再回到 NativeFormat —— 那样后面那些节读写的
    // 就是用户真实设置（#552）。
    const SettingsScopeGuard settingsScope;
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, settingsDir);
    const QString iniPath = settingsDir + QLatin1Char('/') + sandboxIniRelativePath();

    section("ZD1. 三项设置的默认值（全新沙盒）");
    {
        LauncherSettings fresh;
        check(!fresh.showGameLog(), "ZD1 默认不开「显示游戏日志」");
        // 854x480 是**原版自己的默认窗口大小**（1.12.2 的 Main 里那对 defaultsTo(854, 480)）。
        // 钉它是因为这条默认值承担着一个承诺：谁都不动这一项时，启动器发出去的两个参数
        // 就等于游戏本来要用的值 —— 默认这一档不该让任何人的窗口大小变一下。
        check(fresh.gameWindowWidth() == 854 && fresh.gameWindowHeight() == 480,
              "ZD1 默认窗口大小就是原版那个 854x480",
              QStringLiteral("%1x%2").arg(fresh.gameWindowWidth()).arg(fresh.gameWindowHeight()));
        check(fresh.processPriority() == ProcessPriority::Normal,
              "ZD1 默认优先级是 Normal（不是 High —— 猜高的代价是拖慢用户的机器）");
        // NOTE: 「条上那行字」那一项在 UI 问题 #3 里撤掉了（商标固定），这一节不再有它的默认值。
    }

    section("ZD2. 三项跨实例读得回来；手改 ini 也得兜住");
    {
        LauncherSettings settings;
        settings.setShowGameLog(true);
        settings.setGameWindowSize(1280, 720);
        settings.setProcessPriority(ProcessPriority::BelowNormal);

        // 换个实例读：验的是真落了盘，不是留在成员变量里
        LauncherSettings reopened;
        check(reopened.showGameLog(), "ZD2 「显示游戏日志」跨实例读得回来");
        check(reopened.gameWindowWidth() == 1280 && reopened.gameWindowHeight() == 720,
              "ZD2 窗口大小跨实例读得回来",
              QStringLiteral("%1x%2")
                  .arg(reopened.gameWindowWidth())
                  .arg(reopened.gameWindowHeight()));
        check(reopened.processPriority() == ProcessPriority::BelowNormal,
              "ZD2 优先级跨实例读得回来（不是退回 Normal —— 那会让用户以为设置没生效）");

        // 存进去的值也可能是手改的，所以**读回来那一侧也要钳位**：这两个数会原样进游戏
        // 命令行，放一个 0 或者 99999 出去，游戏那边要么当没给、要么拿一个荒唐的窗口。
        {
            QSettings raw;
            raw.setValue(QStringLiteral("Launcher/WindowWidth"), 100);      // 低于下限
            raw.setValue(QStringLiteral("Launcher/WindowHeight"), 99999);  // 高于上限
            raw.setValue(QStringLiteral("Launcher/ProcessPriority"), QStringLiteral("turbo"));
            raw.sync();
        }
        LauncherSettings clamped;
        check(clamped.gameWindowWidth() == LauncherSettings::gameWindowMinWidth(),
              "ZD2 手改成过小的宽度后 load 会钳到下限",
              QString::number(clamped.gameWindowWidth()));
        check(clamped.gameWindowHeight() == LauncherSettings::gameWindowMaxHeight(),
              "ZD2 手改成过大的高度后 load 会钳到上限",
              QString::number(clamped.gameWindowHeight()));
        check(clamped.processPriority() == ProcessPriority::Normal,
              "ZD2 手改成认不出来的优先级后兜到 Normal");

        // setter 那一侧同样钳：界面上是 SpinBox 管着，但 setter 不能假设调用方是界面。
        settings.setGameWindowSize(1, 1);
        check(settings.gameWindowWidth() == LauncherSettings::gameWindowMinWidth() &&
                  settings.gameWindowHeight() == LauncherSettings::gameWindowMinHeight(),
              "ZD2 setter 也钳（1x1 → 下限那一对）",
              QStringLiteral("%1x%2")
                  .arg(settings.gameWindowWidth())
                  .arg(settings.gameWindowHeight()));
        settings.setGameWindowSize(99999, 99999);
        check(settings.gameWindowWidth() == LauncherSettings::gameWindowMaxWidth() &&
                  settings.gameWindowHeight() == LauncherSettings::gameWindowMaxHeight(),
              "ZD2 上限那一侧也钳",
              QStringLiteral("%1x%2")
                  .arg(settings.gameWindowWidth())
                  .arg(settings.gameWindowHeight()));

        check(QFileInfo::exists(iniPath), "ZD2 沙盒那份 ini 真的写出来了", iniPath);
    }

    section("ZD2b. 启动器主窗口大小：默认没记过、跨实例读回、手改 ini 收拾");
    {
        {
            QSettings raw;
            raw.remove(QStringLiteral("Launcher/MainWindowWidth"));
            raw.remove(QStringLiteral("Launcher/MainWindowHeight"));
            raw.sync();
        }
        LauncherSettings fresh;
        check(fresh.mainWindowSize().isEmpty(), "ZD2b 全新沙盒没记过主窗口大小（界面按默认开）",
              QStringLiteral("%1x%2").arg(fresh.mainWindowSize().width()).arg(fresh.mainWindowSize().height()));
        fresh.setMainWindowSize(QSize(1100, 700));
        LauncherSettings reopened;
        check(reopened.mainWindowSize() == QSize(1100, 700), "ZD2b 主窗口大小跨实例读得回来",
              QStringLiteral("%1x%2").arg(reopened.mainWindowSize().width()).arg(reopened.mainWindowSize().height()));
        check(QSettings().value(QStringLiteral("Launcher/MainWindowWidth")).toInt() == 1100 &&
                  QSettings().value(QStringLiteral("Launcher/WindowWidth")).toInt() != 1100,
              "ZD2b 主窗口大小写在 Launcher/MainWindow*，不碰游戏窗口那两项");
        reopened.setMainWindowSize(QSize(0, 500));
        check(reopened.mainWindowSize() == QSize(1100, 700), "ZD2b 空尺寸不记（不把记好的值冲掉）");
        {
            QSettings raw;
            raw.setValue(QStringLiteral("Launcher/MainWindowWidth"), 99999);
            raw.setValue(QStringLiteral("Launcher/MainWindowHeight"), 640);
            raw.sync();
        }
        LauncherSettings huge;
        check(huge.mainWindowSize() == QSize(LauncherSettings::mainWindowMaxExtent(), 640),
              "ZD2b 手改成过大的宽度后 load 截到上限",
              QStringLiteral("%1x%2").arg(huge.mainWindowSize().width()).arg(huge.mainWindowSize().height()));
        {
            QSettings raw;
            raw.setValue(QStringLiteral("Launcher/MainWindowWidth"), QStringLiteral("宽"));
            raw.setValue(QStringLiteral("Launcher/MainWindowHeight"), -5);
            raw.sync();
        }
        LauncherSettings junk;
        check(junk.mainWindowSize().isEmpty(), "ZD2b 手改成认不出来 / 负数后当没记过",
              QStringLiteral("%1x%2").arg(junk.mainWindowSize().width()).arg(junk.mainWindowSize().height()));
        QSettings raw;
        raw.remove(QStringLiteral("Launcher/MainWindowWidth"));
        raw.remove(QStringLiteral("Launcher/MainWindowHeight"));
        raw.sync();
    }

    section("ZD3. 优先级的持久化字符串：五个值往返 + 认不出来兜 Normal");
    {
        // 这几个串是**持久化格式的一部分**：改掉它们，用户盘上已经存好的值就会被当成
        // "认不出来"、静默退回 Normal —— 用户看到的是"设了高，重启又变回正常"。
        const QList<QPair<ProcessPriority, QString>> table = {
            {ProcessPriority::Low, QStringLiteral("low")},
            {ProcessPriority::BelowNormal, QStringLiteral("belowNormal")},
            {ProcessPriority::Normal, QStringLiteral("normal")},
            {ProcessPriority::AboveNormal, QStringLiteral("aboveNormal")},
            {ProcessPriority::High, QStringLiteral("high")},
        };
        QStringList seenKeys;
        for (const auto &row : table) {
            const QString key = LauncherSettings::processPriorityKey(row.first);
            check(key == row.second, QString("ZD3 %1 存进去就是 %2").arg(row.second, row.second),
                  key);
            check(LauncherSettings::processPriorityFromKey(row.second) == row.first,
                  QString("ZD3 %1 读得回来").arg(row.second));
            seenKeys << key;
        }
        // 「两两不同」这条是house rule：枚举到字符串这一层，两个用途共用一个持久化字符串时，
        // 症状是"看起来全绿、界面上却少了一个东西"。
        check(QSet<QString>(seenKeys.begin(), seenKeys.end()).size() == table.size(),
              "ZD3 五个持久化字符串两两不同", seenKeys.join(QStringLiteral(" | ")));

        // 认不出来的值：空串、大小写不对的、彻底没见过的。
        for (const QString &junk : {QString(), QStringLiteral("HIGH"),
                                    QStringLiteral("turbo"), QStringLiteral("0")}) {
            check(LauncherSettings::processPriorityFromKey(junk) == ProcessPriority::Normal,
                  QString("ZD3 认不出来的值（%1）兜到 Normal").arg(junk.isEmpty() ? QStringLiteral("<空>")
                                                                            : junk));
        }
    }

    section("ZD4. 窗口大小真的会进命令行（--width / --height）");
    {
        LauncherManager launcher;
        GlobalJavaSettings jvm;

        const auto countFlag = [](const QStringList &list, const QString &flag) {
            int n = 0;
            for (const QString &a : list) {
                if (a == flag) {
                    ++n;
                }
            }
            return n;
        };
        const auto valueOfFlag = [](const QStringList &list, const QString &flag) {
            const int i = list.indexOf(flag);
            return (i >= 0 && i + 1 < list.size()) ? list.at(i + 1) : QString();
        };

        const QJsonObject modern = loadJson(metaDir + "/1.19.json");
        check(!modern.isEmpty(), "ZD4 前提：读到了 1.19 那份夹具");
#ifdef Q_OS_LINUX
        check(LibraryRules::platformName() == QStringLiteral("linux"),
              "ZD4 Linux 发行版匹配 Mojang 的 linux 平台规则");
        QJsonObject platformFixture = modern;
        QJsonObject arguments = modern.value(QStringLiteral("arguments")).toObject();
        QJsonArray jvmArguments = arguments.value(QStringLiteral("jvm")).toArray();
        jvmArguments.append(QStringLiteral("-Dtest.separator=${classpath_separator}"));
        arguments.insert(QStringLiteral("jvm"), jvmArguments);
        platformFixture.insert(QStringLiteral("arguments"), arguments);
        const auto args = launcher.generateJvmArguments(
            {}, QStringLiteral("1.19"), QStringLiteral("1"), platformFixture, jvm, true, 17);
        const auto cp = valueOfFlag(args, QStringLiteral("-cp"));
        check(cp.split(QDir::listSeparator()).size() > 1 && !cp.contains(QLatin1Char(';')) &&
                  args.contains(QStringLiteral("-Dtest.separator=:")),
              "ZD4 Linux classpath 及 classpath_separator 占位符都使用冒号");
#endif

        {
            const QString indexId = QStringLiteral("34");
            const QByteArray legacy("legacy index fixture");
            const QByteArray updated("updated index fixture");
            const QString legacySha1 = synth::sha1Of(legacy);
            const QString updatedSha1 = synth::sha1Of(updated);
            const QString storedId = AssetNames::storedIndexId(indexId, updatedSha1);
            const QString root = sandbox + QStringLiteral("/launch-shared-index");
            const LaunchRoots roots{root, root, root, root, root, root, root};
            writeFileAt(AssetNames::indexPath(root, indexId), legacy);
            writeFileAt(AssetNames::indexPath(root, storedId), updated);
            const auto launchIndex = [&](const QString &sha1, qsizetype size) {
                QJsonObject json = modern;
                json[QStringLiteral("assetIndex")] = QJsonObject{
                    {QStringLiteral("id"), indexId}, {QStringLiteral("sha1"), sha1},
                    {QStringLiteral("size"), size}};
                const auto args = launcher.generateJvmArguments(
                    {}, QStringLiteral("1.19"), indexId, json, jvm, true, 17,
                    {}, {}, {}, {}, {}, {}, &roots);
                return valueOfFlag(args, QStringLiteral("--assetIndex"));
            };
            check(launchIndex(legacySha1, legacy.size()) == indexId &&
                      launchIndex(updatedSha1, updated.size()) == storedId &&
                      launchIndex({}, 0) == indexId,
                  "ZD4 共用资源索引编号的实例按摘要选择实际文件，无摘要时沿用原编号");
        }

        // ---- (a) 真夹具（那条规则挂在 has_custom_resolution 上，我们传空 feature）----
        {
            // 前提也要钉：这条规则**在夹具里**。夹具哪天换了，红的应该是这一条，
            // 而不是让下面几条悄悄变成"在验一段没人走的代码"。
            bool hasRule = false;
            const QJsonArray game =
                modern.value(QStringLiteral("arguments")).toObject().value(QStringLiteral("game")).toArray();
            for (const QJsonValue &v : game) {
                const QJsonObject entry = v.toObject();
                if (!entry.value(QStringLiteral("rules")).toArray().isEmpty() &&
                    entry.value(QStringLiteral("value")).toArray().contains(
                        QStringLiteral("--width"))) {
                    hasRule = true;
                }
            }
            check(hasRule,
                  "ZD4 前提：1.19 夹具里确实有一条挂在规则上的 --width");
        }

        {
            const QStringList args = launcher.generateJvmArguments(
                QString(), QStringLiteral("1.19"), QStringLiteral("1"), modern, jvm, true, 17,
                QStringList(),                 QString(), QString(),
                GameWindowSettings{GameWindowMode::Windowed, 1280, 720});
            check(countFlag(args, QStringLiteral("--width")) == 1,
                  "ZD4 传了窗口大小 → 命令线上恰好一条 --width",
                  QString::number(countFlag(args, QStringLiteral("--width"))));
            check(countFlag(args, QStringLiteral("--height")) == 1,
                  "ZD4 --height 也恰好一条");
            check(valueOfFlag(args, QStringLiteral("--width")) == QStringLiteral("1280") &&
                      valueOfFlag(args, QStringLiteral("--height")) == QStringLiteral("720"),
                  "ZD4 两个值就是我们给的那一对",
                  valueOfFlag(args, QStringLiteral("--width")) + QStringLiteral("x") +
                      valueOfFlag(args, QStringLiteral("--height")));
        }

        // ---- (b) 没传窗口设置：发的是**原版默认那一对**（854×480）----
        //
        // NOTE: 默认构造就是原版那个默认窗口大小（854×480），所以默认那一趟是**照发**。
        // 两条都对用户是同一件事（游戏开出来还是那个 854×480），但"什么都不发"和"发一对
        // 854×480"在命令行上不是一回事 —— 而 json 自己带的
        // 那对 --width 只在 has_custom_resolution 那类规则成立时才出现，靠它兜底不
        // 可靠，所以这一档我们**明着发**。
        {
            const QStringList args = launcher.generateJvmArguments(
                QString(), QStringLiteral("1.19"), QStringLiteral("1"), modern, jvm, true, 17);
            check(valueOfFlag(args, QStringLiteral("--width")) == QStringLiteral("854") &&
                      valueOfFlag(args, QStringLiteral("--height")) == QStringLiteral("480"),
                  "ZD4 没传窗口设置 → 发的是原版默认那一对（854×480）",
                  valueOfFlag(args, QStringLiteral("--width")) + QStringLiteral("x") +
                      valueOfFlag(args, QStringLiteral("--height")));
        }

        // ---- (b2) 两格不是正数：一条都不发 ----
        //
        // 这是"调用方明确说不给"的那一档。发一个 0
        // 出去的后果是 joptsimple 抛异常、游戏根本起不来 —— 宁可不发。
        {
            const QStringList args = launcher.generateJvmArguments(
                QString(), QStringLiteral("1.19"), QStringLiteral("1"), modern, jvm, true, 17,
                QStringList(), QString(), QString(),
                GameWindowSettings{GameWindowMode::Windowed, 0, 0});
            check(countFlag(args, QStringLiteral("--width")) == 0 &&
                      countFlag(args, QStringLiteral("--height")) == 0,
                  "ZD4 调用方给的是 0×0 → 一条都不发（发一个 0 出去游戏起不来）");
        }

        // ---- (c) 把 json 那一对**写死成别的数字**：还是一条，而且是我们那条 ----
        // 这一条才是真正分得清"谁发的"的那条：json 那条真被丢掉的话，留下的值只可能是
        // 1280；它要是漏出来，值就是 640/480（或者两条 --width）。
        {
            QJsonArray game =
                modern.value(QStringLiteral("arguments")).toObject().value(QStringLiteral("game")).toArray();
            for (int i = 0; i < game.size(); ++i) {
                const QJsonObject entry = game.at(i).toObject();
                if (!entry.value(QStringLiteral("rules")).toArray().isEmpty() &&
                    entry.value(QStringLiteral("value")).toArray().contains(
                        QStringLiteral("--width"))) {
                    QJsonObject literal = entry;
                    QJsonArray literalValue;
                    literalValue << QStringLiteral("--width") << QStringLiteral("640")
                                 << QStringLiteral("--height") << QStringLiteral("480");
                    literal[QStringLiteral("value")] = literalValue;
                    game.replace(i, literal);
                }
            }
            QJsonObject arguments = modern.value(QStringLiteral("arguments")).toObject();
            arguments[QStringLiteral("game")] = game;
            QJsonObject literalJson = modern;
            literalJson[QStringLiteral("arguments")] = arguments;

            const QStringList args = launcher.generateJvmArguments(
                QString(), QStringLiteral("1.19"), QStringLiteral("1"), literalJson, jvm, true, 17,
                QStringList(),                 QString(), QString(),
                GameWindowSettings{GameWindowMode::Windowed, 1280, 720});
            check(countFlag(args, QStringLiteral("--width")) == 1,
                  "ZD4 json 里写死一对 --width 640 时，最终仍只有一条（同一个开关发两次 "
                  "joptsimple 会直接报错退出）",
                  QString::number(countFlag(args, QStringLiteral("--width"))));
            check(valueOfFlag(args, QStringLiteral("--width")) == QStringLiteral("1280"),
                  "ZD4 留下的是**我们**那条（json 里那条被 isVanillaGameArgument 丢掉了）",
                  valueOfFlag(args, QStringLiteral("--width")));
        }

        // ---- (d) 老格式（minecraftArguments）：1.12.2 那一代真机走的就是这条路 ----
        // 1.12.2 的 minecraftArguments 里压根没有 width/height，游戏自己的 main 从 1.6 起
        // 就认 --width/--height（那对 defaultsTo(854, 480) 就是默认窗口大小的出处）。
        {
            const QJsonObject legacy = loadJson(metaDir + "/1.12.2.json");
            const QString legacyArgs = legacy.value(QStringLiteral("minecraftArguments")).toString();
            check(!legacyArgs.isEmpty(),
                  "ZD4 前提：1.12.2 那份夹具确实走老格式的 minecraftArguments");
            // 这条前提才是下面那条断言的用处所在：这份 json **没有**声明窗口大小，所以
            // 命令线上那一对只可能是启动器自己发的（不是 json 那条漏出来了）。
            check(!legacyArgs.contains(QStringLiteral("--width")),
                  "ZD4 前提：而且它自己没声明 --width（那一条就只可能是我们发的）");

            const QStringList args = launcher.generateJvmArguments(
                QString(), QStringLiteral("1.12.2"), QStringLiteral("1"), legacy, jvm, true, 8,
                QStringList(),                 QString(), QString(),
                GameWindowSettings{GameWindowMode::Windowed, 1024, 768});
            check(countFlag(args, QStringLiteral("--width")) == 1 &&
                      valueOfFlag(args, QStringLiteral("--width")) == QStringLiteral("1024"),
                  "ZD4 老格式也发我们那一对",
                  valueOfFlag(args, QStringLiteral("--width")));
        }

        // ---- (e) 老格式且 json 自己带了一对：加进去的必须是**另一对数字** ----
        // 这是 contains("--width") 那个守卫的用处：json 里已经有的话就不能再加一遍。
        // 数字故意取得和我们要发的不同，这样"到底留下谁"是有区别的。
        {
            QJsonObject legacy = loadJson(metaDir + "/1.12.2.json");
            const QString base =
                legacy.value(QStringLiteral("minecraftArguments")).toString();
            legacy[QStringLiteral("minecraftArguments")] =
                base + QStringLiteral(" --width 1280 --height 720");

            const QStringList args = launcher.generateJvmArguments(
                QString(), QStringLiteral("1.12.2"), QStringLiteral("1"), legacy, jvm, true, 8,
                QStringList(),                 QString(), QString(),
                GameWindowSettings{GameWindowMode::Windowed, 1024, 768});
            check(countFlag(args, QStringLiteral("--width")) == 1,
                  "ZD4 json 自带 --width 时不会发第二遍（joptsimple 见重复选项直接退出）",
                  QString::number(countFlag(args, QStringLiteral("--width"))));
            check(valueOfFlag(args, QStringLiteral("--width")) == QStringLiteral("1024"),
                  "ZD4 而且留下的是我们那一对，不是 json 里那个 1280",
                  valueOfFlag(args, QStringLiteral("--width")));
        }

        // ---- (g) default-user-jvm 的 GC：版本推荐优先于启动器档位 ----
        // 26.x 把 ZGC 写在 `arguments.default-user-jvm` 里（Win10 17134 以上）；以前只读
        // `arguments.jvm`，整段丢掉，26.x 于是落回启动器默认的 G1。JDK 25.0.1 的 G1
        // 「按时间回收已提交堆」有已知崩溃（g1HeapRegionManager 断言）——这一条是那件事的回归。
        {
            QJsonObject withDefaults = loadJson(metaDir + "/1.19.json");
            QJsonObject arguments = withDefaults.value(QStringLiteral("arguments")).toObject();
            arguments[QStringLiteral("default-user-jvm")] = QJsonArray{
                QJsonObject{{QStringLiteral("value"),
                             QJsonArray{QStringLiteral("-XX:+UseZGC")}}}};
            withDefaults[QStringLiteral("arguments")] = arguments;
            const QStringList args = launcher.generateJvmArguments(
                QString(), QStringLiteral("1.19"), QStringLiteral("1"), withDefaults, jvm, true, 17);
            check(args.contains(QStringLiteral("-XX:+UseZGC")),
                  "ZD4 default-user-jvm 里推荐的 GC 会进命令行");
            check(!args.contains(QStringLiteral("-XX:+UseG1GC")),
                  "ZD4 版本声明了 GC 之后，启动器默认的 G1 不再跟着发",
                  args.join(QLatin1Char(' ')));
        }
        {
            // 真夹具（26.2）：同一时刻只能命中 default-user-jvm 里那一档 GC。
            const QJsonObject real = loadJson(metaDir + "/26.2.json");
            const QStringList args = launcher.generateJvmArguments(
                QString(), QStringLiteral("26.2"), QStringLiteral("1"), real, jvm, true, 25);
            const int gcFlags = countFlag(args, QStringLiteral("-XX:+UseG1GC")) +
                                countFlag(args, QStringLiteral("-XX:+UseZGC"));
            check(gcFlags == 1,
                  "ZD4 26.2 夹具的 default-user-jvm 只命中一档 GC（ZGC 或旧构建的 G1）",
                  QStringLiteral("G1=%1 ZGC=%2")
                      .arg(countFlag(args, QStringLiteral("-XX:+UseG1GC")))
                      .arg(countFlag(args, QStringLiteral("-XX:+UseZGC"))));
            // PR3：default-user-jvm 的 -Xms2G/-Xmx4G 不应重复出现或覆盖启动器设定。
            EffectiveJavaSettings heapJvm = jvm;
            heapJvm.xms = 1024;
            heapJvm.xmx = 6144;
            const QStringList heapArgs = launcher.generateJvmArguments(
                QString(), QStringLiteral("26.2"), QStringLiteral("1"), real, heapJvm, true, 25);
            const auto flagsStartingWith = [](const QStringList &list, const QString &prefix) {
                QStringList out;
                for (const QString &a : list) {
                    if (a.startsWith(prefix)) out.append(a);
                }
                return out;
            };
            const QStringList xmsList = flagsStartingWith(heapArgs, QStringLiteral("-Xms"));
            const QStringList xmxList = flagsStartingWith(heapArgs, QStringLiteral("-Xmx"));
            check(xmsList == QStringList{QStringLiteral("-Xms1024m")} &&
                      xmxList == QStringList{QStringLiteral("-Xmx6144m")},
                  "PR3：26.2 夹具下堆参数不重复且不被 default-user-jvm 覆盖",
                  QStringLiteral("Xms=%1 Xmx=%2")
                      .arg(xmsList.join(QLatin1Char(',')), xmxList.join(QLatin1Char(','))));
            EffectiveJavaSettings customExtra = heapJvm;
            customExtra.extraJvmArgs = QStringLiteral("-Xms512m -Xmx8G");
            const QStringList extraHeapArgs = launcher.generateJvmArguments(
                QString(), QStringLiteral("26.2"), QStringLiteral("1"), real, customExtra, true, 25);
            check(flagsStartingWith(extraHeapArgs, QStringLiteral("-Xms")) ==
                      QStringList{QStringLiteral("-Xms512m")} &&
                      flagsStartingWith(extraHeapArgs, QStringLiteral("-Xmx")) ==
                      QStringList{QStringLiteral("-Xmx8G")},
                  "PR3：extraJvmArgs 自定义堆参数时跳过启动器默认 -Xms/-Xmx");
            const QStringList versionHeapArgs = launcher.generateJvmArguments(
                QString(), QStringLiteral("26.2"), QStringLiteral("1"), real, heapJvm, true, 25,
                QStringList{QStringLiteral("-Xms1536m"), QStringLiteral("-Xmx5G")});
            check(flagsStartingWith(versionHeapArgs, QStringLiteral("-Xms")) ==
                      QStringList{QStringLiteral("-Xms1536m")} &&
                      flagsStartingWith(versionHeapArgs, QStringLiteral("-Xmx")) ==
                      QStringList{QStringLiteral("-Xmx5G")},
                  "PR3：versionJvmArgs 自定义堆参数时跳过启动器默认 -Xms/-Xmx");
            QJsonObject conflict = real;
            QJsonObject declared = conflict.value("arguments").toObject();
            declared["jvm"] = QJsonArray{"-Xmx9G", "-XX:InitialHeapSize=2G", "-Dkeep=yes"};
            conflict["arguments"] = declared;
            heapJvm.extraJvmArgs = QStringLiteral("-Xmx6G -Dtext=-Xmx8G");
            const auto maxOnly = launcher.generateJvmArguments(
                {}, "26.2", "1", conflict, heapJvm, true, 25, {"-XX:MaxHeapSize=512m"});
            check(flagsStartingWith(maxOnly, "-Xmx").isEmpty() &&
                      maxOnly.contains("-XX:MaxHeapSize=512m") && maxOnly.contains("-Xms512m") &&
                      !maxOnly.contains("-XX:InitialHeapSize=2G") && maxOnly.contains("-Dkeep=yes") &&
                      maxOnly.contains("-Dtext=-Xmx8G"),
                  "PR3 两组版本声明均不覆盖手写上限，自动初始值不超过上限");
            heapJvm.extraJvmArgs = QStringLiteral("-XX:InitialHeapSize=640m");
            const auto minOnly = launcher.generateJvmArguments({}, "26.2", "1", conflict, heapJvm, true, 25);
            check(flagsStartingWith(minOnly, "-Xms").isEmpty() && minOnly.contains("-XX:InitialHeapSize=640m") &&
                      flagsStartingWith(minOnly, "-Xmx") == QStringList{"-Xmx6144m"},
                  "PR3 只写初始值时最大内存仍由设置提供");
        }

        // ---- (h) Java 25 的 G1 兜底：默认档位仍是 g1，但在 25 上关掉那个会崩的特性 ----
        // JDK 25 的「按时间回收已提交堆」在空闲评估时有已知崩溃（g1HeapRegionManager 断言）。
        // 版本自己声明了 GC（26.x 的 ZGC）时走 (g)；没有声明的老版本配 Java 25 时靠这两个参数，
        // 且只在主版本 25 上加（别的 JDK 没有这个选项，发出去会 Unrecognized VM option）。
        {
            const QJsonObject plain = loadJson(metaDir + "/1.19.json");
            const QStringList on25 = launcher.generateJvmArguments(
                QString(), QStringLiteral("1.19"), QStringLiteral("1"), plain, jvm, true, 25);
            check(on25.contains(QStringLiteral("-XX:+UseG1GC")) &&
                      on25.contains(QStringLiteral("-XX:-G1UseTimeBasedHeapSizing")) &&
                      on25.contains(QStringLiteral("-XX:+UnlockDiagnosticVMOptions")),
                  "ZD4 Java 25 + G1 会带上关掉「按时间回收已提交堆」的诊断参数",
                  on25.join(QLatin1Char(' ')));
            const QStringList on21 = launcher.generateJvmArguments(
                QString(), QStringLiteral("1.19"), QStringLiteral("1"), plain, jvm, true, 21);
            check(!on21.contains(QStringLiteral("-XX:-G1UseTimeBasedHeapSizing")) &&
                      on21.contains(QStringLiteral("-XX:+UseG1GC")),
                  "ZD4 Java 21 的 G1 不带那条参数（那个 JDK 不认识它）",
                  on21.join(QLatin1Char(' ')));
        }
        {
            // 版本自己声明了 GC + 也用 UnlockDiagnosticVMOptions（26.3 就是）：撤掉我们的
            // G1 那一串时，版本那份「解锁」不能被一起删掉，否则它的其它诊断参数会起不来。
            QJsonObject withDefaults = loadJson(metaDir + "/1.19.json");
            QJsonObject arguments = withDefaults.value(QStringLiteral("arguments")).toObject();
            arguments[QStringLiteral("default-user-jvm")] = QJsonArray{
                QJsonObject{{QStringLiteral("value"),
                             QJsonArray{QStringLiteral("-XX:+UnlockDiagnosticVMOptions"),
                                        QStringLiteral("-XX:+UseZGC")}}}};
            withDefaults[QStringLiteral("arguments")] = arguments;
            const QStringList args = launcher.generateJvmArguments(
                QString(), QStringLiteral("1.19"), QStringLiteral("1"), withDefaults, jvm, true, 25);
            check(args.contains(QStringLiteral("-XX:+UseZGC")) &&
                      args.contains(QStringLiteral("-XX:+UnlockDiagnosticVMOptions")) &&
                      !args.contains(QStringLiteral("-XX:+UseG1GC")) &&
                      !args.contains(QStringLiteral("-XX:-G1UseTimeBasedHeapSizing")),
                  "ZD4 版本声明了 GC 时撤掉整个 G1 兜底，但保留版本自己的 UnlockDiagnosticVMOptions",
                  args.join(QLatin1Char(' ')));
        }

        // ---- (f) 那两个 resolution_* 占位符真的是填进去的 ----
        // LauncherManager 里填它们是为了**万一**有版本的 minecraftArguments 直接写着
        // `${resolution_width}`（那种拼法见过）：留一个没替换的 ${...} 在命令行上，
        // 游戏拿到的就是一个字面量的 "${resolution_width}"。
        //
        // 这里只能拿一个**我们自己编的**参数名来探（`--wtfmlProbe`）：原版那几个名字
        // （--width/--height）会被 isVanillaGameArgument 连同占位符一起丢掉，那条路正是
        // 上面 (e) 验的。也就是说这条探针验的是"占位符填进去了没有"，不是"原版那条会生效"。
        {
            QJsonObject legacy = loadJson(metaDir + "/1.12.2.json");
            const QString base =
                legacy.value(QStringLiteral("minecraftArguments")).toString();
            legacy[QStringLiteral("minecraftArguments")] =
                base + QStringLiteral(" --wtfmlProbe ${resolution_width}");

            const QStringList args = launcher.generateJvmArguments(
                QString(), QStringLiteral("1.12.2"), QStringLiteral("1"), legacy, jvm, true, 8,
                QStringList(),                 QString(), QString(),
                GameWindowSettings{GameWindowMode::Windowed, 1024, 768});
            const int probeIndex = args.indexOf(QStringLiteral("--wtfmlProbe"));
            check(probeIndex >= 0 && probeIndex + 1 < args.size() &&
                      args.at(probeIndex + 1) == QStringLiteral("1024"),
                  "ZD4 ${resolution_width} 被替换成了我们给的宽度",
                  probeIndex >= 0 && probeIndex + 1 < args.size()
                      ? args.at(probeIndex) + QLatin1Char(' ') + args.at(probeIndex + 1)
                      : QStringLiteral("<没有 --wtfmlProbe 这一条>"));
            // 顺带把"一个 ${...} 都不许漏"钉死：漏一个的症状是游戏拿到一句字面量。
            QString unresolved;
            for (const QString &a : args) {
                if (a.contains(QStringLiteral("${resolution_"))) {
                    unresolved = a;
                    break;
                }
            }
            check(unresolved.isEmpty(),
                  "ZD4 命令线上不留没替换的 ${resolution_*} 占位符", unresolved.left(160));
        }
    }

    section("ZD5. 窗口那三档：代号往返、合成、以及各档发什么参数");
    // ---------------------------------------------------------------------
    // 这一节全是**纯函数**（除了最后那几条 LauncherSettings 的持久化），所以断的是
    // 「哪一档发哪几个参数」这一条契约本身。它和 ZD4 的关系：ZD4 验的是"那些参数最后
    // 有没有真的拼进命令行、会不会和 json 自带的那条打架"，这一节验的是"该发哪几个"。
    {
        // ---- (a) 代号（持久化格式的一部分）往返 ----
        const GameWindowMode modes[] = {GameWindowMode::Windowed, GameWindowMode::Maximized,
                                        GameWindowMode::Fullscreen};
        bool roundTripOk = true;
        QStringList tokens;
        for (GameWindowMode mode : modes) {
            const QString token = gameWindowModeToken(mode);
            tokens << token;
            GameWindowMode back = GameWindowMode::Windowed;
            if (!gameWindowModeFromToken(token, &back) || back != mode) {
                roundTripOk = false;
            }
        }
        check(roundTripOk, "ZD5 三档的代号各自往返得回来", tokens.join(QStringLiteral(",")));
        check(tokens == QStringList({QStringLiteral("windowed"), QStringLiteral("maximized"),
                                     QStringLiteral("fullscreen")}),
              "ZD5 代号就是盘上约定那三个串（改掉它们等于让用户存好的档位静默退回默认）",
              tokens.join(QStringLiteral(",")));
        {
            // 认不出来时**一个字节都不许动 out** —— 调用方是靠"没动"来判断要不要退回兜底值
            // 的。写成"顺手把 out 设成小窗"也能过大多数断言，但那让调用方失去这个判断能力。
            GameWindowMode sentinel = GameWindowMode::Fullscreen;
            check(!gameWindowModeFromToken(QStringLiteral("最大窗口"), &sentinel) &&
                      sentinel == GameWindowMode::Fullscreen,
                  "ZD5 认不出来的代号返回 false，而且不碰 out（调用方自己给兜底）");
            check(!gameWindowModeFromToken(QString(), &sentinel),
                  "ZD5 空串也认不出来");
            check(!gameWindowModeFromToken(QStringLiteral("windowed"), nullptr),
                  "ZD5 out 传空指针时不炸、回 false");
        }

        // ---- (b) meta 里那三个键名（读侧写侧的唯一出处）----
        check(gameWindowModeMetaField() == QStringLiteral("windowMode") &&
                  gameWindowWidthMetaField() == QStringLiteral("windowWidth") &&
                  gameWindowHeightMetaField() == QStringLiteral("windowHeight"),
              "ZD5 meta 里那三个键名是约定的那一个",
              gameWindowModeMetaField() + QStringLiteral("/") + gameWindowWidthMetaField() +
                  QStringLiteral("/") + gameWindowHeightMetaField());

        // ---- (c) meta ↔ 覆盖层：读得出来、写得回去、垃圾当没写 ----
        {
            QJsonObject meta;
            meta[gameWindowModeMetaField()] = QStringLiteral("fullscreen");
            meta[gameWindowWidthMetaField()] = 1920;
            meta[gameWindowHeightMetaField()] = 1080;
            const GameWindowOverride read = gameWindowOverrideFromJson(meta);
            check(read.mode.has_value() && *read.mode == GameWindowMode::Fullscreen &&
                      read.width.value_or(0) == 1920 && read.height.value_or(0) == 1080,
                  "ZD5 三个键都写了 → 三项覆盖都读出来了");
            check(gameWindowOverrideToJson(read) == meta,
                  "ZD5 读出来再写回去，逐键相同（读侧写侧是同一个键名表）");

            // 一半写一半没写：没写的那一半必须是"跟随全局"，不是"0"。
            QJsonObject half;
            half[gameWindowWidthMetaField()] = 1024;
            const GameWindowOverride halfRead = gameWindowOverrideFromJson(half);
            check(!halfRead.mode.has_value(),
                  "ZD5 只写了宽 → 模式那一项没有值（= 跟随全局）");
            check(halfRead.width.has_value() && *halfRead.width == 1024 &&
                      !halfRead.height.has_value(),
                  "ZD5 只写了宽 → 高那一项也没有值（不会被当成 0）");

            // 类型不对/认不出来的，一律当没写。
            QJsonObject junk;
            junk[gameWindowModeMetaField()] = QStringLiteral("最大窗口");
            junk[gameWindowWidthMetaField()] = QStringLiteral("1920");  // 字符串不是数
            junk[gameWindowHeightMetaField()] = 1080.5;                 // 半个像素
            const GameWindowOverride junkRead = gameWindowOverrideFromJson(junk);
            check(!junkRead.mode.has_value() && !junkRead.width.has_value() &&
                      !junkRead.height.has_value(),
                  "ZD5 认不出来的档位 / 字符串宽度 / 小数高度，三样都当没写");

            // 没值的那几项写成 Null（= 删键），这正是「跟随全局」要的结果。
            const QJsonObject empty = gameWindowOverrideToJson(GameWindowOverride());
            check(empty.value(gameWindowModeMetaField()).isNull() &&
                      empty.value(gameWindowWidthMetaField()).isNull() &&
                      empty.value(gameWindowHeightMetaField()).isNull(),
                  "ZD5 一个覆盖都没有时三格都是 Null（updateVersionMeta 把它当删键）");
        }

        // ---- (d) 合成：覆盖压全局，缺的那一项跟随 ----
        {
            GameWindowSettings global;
            global.mode = GameWindowMode::Windowed;
            global.width = 854;
            global.height = 480;

            const GameWindowSettings untouched = resolveGameWindow(global, GameWindowOverride());
            check(untouched.mode == GameWindowMode::Windowed && untouched.width == 854 &&
                      untouched.height == 480,
                  "ZD5 一个键都不覆盖 → 逐项等于全局（加这一档之前的行为）");

            GameWindowOverride partial;
            partial.mode = GameWindowMode::Fullscreen;
            partial.width = 1920;  // 高度故意不给
            const GameWindowSettings merged = resolveGameWindow(global, partial);
            check(merged.mode == GameWindowMode::Fullscreen && merged.width == 1920 &&
                      merged.height == 480,
                  "ZD5 覆盖了模式和宽 → 那两项用覆盖、没覆盖的高跟随全局",
                  QStringLiteral("%1x%2").arg(merged.width).arg(merged.height));

            // 覆盖里的数**要钳位**（meta 是手写的文件，这两个数会原样进命令行）。
            GameWindowOverride wild;
            wild.width = -1920;
            wild.height = 999999;
            const GameWindowSettings clamped = resolveGameWindow(global, wild);
            check(clamped.width == LauncherSettings::gameWindowMinWidth() &&
                      clamped.height == LauncherSettings::gameWindowMaxHeight(),
                  "ZD5 覆盖里的负数/天文数字被钳进合法区间（那两个数会原样进命令行）",
                  QStringLiteral("%1x%2").arg(clamped.width).arg(clamped.height));
        }

        // ---- (e) 各档发什么参数 ----
        {
            const ScreenWorkArea screen{1920, 1040};

            const QStringList windowed = gameWindowArguments(
                GameWindowSettings{GameWindowMode::Windowed, 1280, 720}, screen);
            check(windowed == QStringList({QStringLiteral("--width"), QStringLiteral("1280"),
                                           QStringLiteral("--height"), QStringLiteral("720")}),
                  "ZD5 小窗：只发 --width/--height，不发 --fullscreen",
                  windowed.join(QStringLiteral(" ")));

            const QStringList fullscreen = gameWindowArguments(
                GameWindowSettings{GameWindowMode::Fullscreen, 1280, 720}, screen);
            check(fullscreen.size() == 5 && fullscreen.first() == QStringLiteral("--fullscreen"),
                  "ZD5 全屏：--fullscreen 排在最前面（原版真参数）",
                  fullscreen.join(QStringLiteral(" ")));
            check(fullscreen.contains(QStringLiteral("--width")) &&
                      fullscreen.contains(QStringLiteral("1280")),
                  "ZD5 全屏**照样**发那一对大小（那是 F11 退出全屏后回到多大）",
                  fullscreen.join(QStringLiteral(" ")));

            // 最大化：没有屏幕可量（<= 0 是"调用方没给"的哨兵）时退回用户那两格 ——
            // 宁可开一个用户填过大小的窗口，也不要因为取不到屏幕就发一对 0 出去。
            const QStringList noScreen = gameWindowArguments(
                GameWindowSettings{GameWindowMode::Maximized, 1280, 720}, ScreenWorkArea());
            check(noScreen == QStringList({QStringLiteral("--width"), QStringLiteral("1280"),
                                           QStringLiteral("--height"),
                                           QStringLiteral("720")}),
                  "ZD5 最大化但拿不到屏幕：退回用户填的那一对（不发 0 出去）",
                  noScreen.join(QStringLiteral(" ")));
            check(!noScreen.contains(QStringLiteral("--fullscreen")),
                  "ZD5 最大化**不是**全屏（原版没有最大化参数，见 .hpp 那一节）");

            // 两格不是正数时一条都不发（约定）。
            check(gameWindowArguments(GameWindowSettings{GameWindowMode::Windowed, 0, 0}, screen)
                      .isEmpty(),
                  "ZD5 宽高是 0 → 一条都不发（宁可不发，也不发一个 0）");
            const QStringList onlyFullscreen = gameWindowArguments(
                GameWindowSettings{GameWindowMode::Fullscreen, 0, 0}, screen);
            check(onlyFullscreen == QStringList({QStringLiteral("--fullscreen")}),
                  "ZD5 全屏 + 宽高为 0：只剩 --fullscreen 一条（全屏那一档本身不靠那两个数）",
                  onlyFullscreen.join(QStringLiteral(" ")));
        }

        // ---- (f) 「最大化」要照屏幕工作区算：量不出边框就原样 ----
        {
            const ScreenWorkArea same = maximizedContentSize(ScreenWorkArea{1920, 1040});
            check(same.width <= 1920 && same.width > 0 && same.height <= 1040 && same.height > 0,
                  "ZD5 量不出边框时最多退回工作区原样（不会变成 0 或者负数）",
                  QStringLiteral("%1x%2").arg(same.width).arg(same.height));
            const ScreenWorkArea none = maximizedContentSize(ScreenWorkArea());
            check(none.width == 0 && none.height == 0,
                  "ZD5 没给工作区（哨兵 0）→ 原样返回 0，调用方据此退回用户那两格");
        }

        // ---- (g) 这一档设置存得下来（和 ZD2 那三项同一套）----
        {
            // 先把盘上那份清成默认：这一节排在 ZD2/ZD3 之后，而那两节已经写过别的值了。
            LauncherSettings settings;
            settings.setGameWindowMode(GameWindowMode::Maximized);
            settings.setGameWindowSize(1600, 900);
            LauncherSettings reopened;
            check(reopened.gameWindowMode() == GameWindowMode::Maximized,
                  "ZD5 窗口模式跨实例读得回来");
            check(reopened.gameWindowSettings().mode == GameWindowMode::Maximized &&
                      reopened.gameWindowSettings().width == 1600 &&
                      reopened.gameWindowSettings().height == 900,
                  "ZD5 gameWindowSettings() 把模式和分辨率捆成一份给出来");
            // 手改 ini 成一个认不出来的值 ⇒ 退回默认档（小窗），不猜也不报错。
            {
                QSettings ini(iniPath, QSettings::IniFormat);
                ini.setValue(QStringLiteral("Launcher/WindowMode"), QStringLiteral("最大窗口"));
                ini.sync();
            }
            LauncherSettings afterEdit;
            check(afterEdit.gameWindowMode() == GameWindowMode::Windowed,
                  "ZD5 盘上那个串认不出来 → 退回默认档（小窗 = 加这一档之前的行为）");
        }
    }

    // ---------- ZD6. 两份启动器共用同一份全局设置：各改各的，互不覆盖 ----------
    //
    // 场景（计划里 P0-2 那一半）：装在两个目录的启动器各有自己的数据目录、可以同时开着，
    // 但 `HKCU\Software\WTFML\WTFML` 是同一份。两边启动时各读了一份快照，之后甲只改进程优先级、
    // 乙只改「显示游戏日志」。以前 save() 整份写回 ⇒ 谁后存谁赢，另一项被打回启动时读到
    // 的旧值（用户看到的是"我改的那份没了"）。这里用两个对象造出"两个进程各持一份快照"，
    // 逐项验"对方没动的那一项还在"——两个方向都验，不能只验先写的那一份。
    //
    // NOTE: 这一节靠的是 `LauncherSettings::save()` 只写与 load() 快照不同的项；
    // 整份写回的话下面第一条就会红（probe 念出来是 Normal）。
    section("ZD6. 两份启动器共用全局设置：各改各的，谁也不把对方刚改的那一项打回去");
    {
        // 先把这一节用到的那两项摆回默认（前面的节已经写过别的值）。
        {
            LauncherSettings reset;
            reset.setProcessPriority(ProcessPriority::Normal);
            reset.setShowGameLog(false);
        }

        // 甲、乙都在**任何一次保存之前**读盘 —— 这是整个场景的关键：两份快照都已经
        // 在内存里了，谁也看不见对方之后改的东西。
        LauncherSettings first;    // 第一个安装目录里那份启动器
        LauncherSettings second;   // 第二个安装目录里那份启动器

        first.setProcessPriority(ProcessPriority::High);
        second.setShowGameLog(true);

        LauncherSettings probe;
        check(probe.processPriority() == ProcessPriority::High,
              "★★ ZD6 乙保存它那一项时，没有把甲刚改的优先级打回去",
              QStringLiteral("盘上优先级=%1").arg(static_cast<int>(probe.processPriority())));
        check(probe.showGameLog(),
              "★★ ZD6 甲保存时也没有把乙那一项打回去（两条对称）");

        // 反方向再来一次：甲改另一项、乙改优先级。
        first.setGameWindowSize(1600, 900);
        second.setProcessPriority(ProcessPriority::BelowNormal);
        LauncherSettings probe2;
        check(probe2.gameWindowWidth() == 1600 && probe2.gameWindowHeight() == 900 &&
                  probe2.processPriority() == ProcessPriority::BelowNormal,
              "★★ ZD6 反方向同样互不覆盖",
              QStringLiteral("窗口=%1x%2 优先级=%3")
                  .arg(probe2.gameWindowWidth())
                  .arg(probe2.gameWindowHeight())
                  .arg(static_cast<int>(probe2.processPriority())));

        // 收尾：这一节写过的三项也摆回默认，别给后面的节留值。
        LauncherSettings cleanup;
        cleanup.setProcessPriority(ProcessPriority::Normal);
        cleanup.setShowGameLog(false);
        cleanup.setGameWindowSize(854, 480);
    }

    section("ZD server favorites: independent persistence and endpoint identity");
    {
        LauncherSettings settings;
        check(settings.setServerFavorite(QStringLiteral(" Play.Example.COM "), true), "favorite address saves");
        LauncherSettings reopened;
        check(reopened.isServerFavorite(QStringLiteral("play.example.com")), "favorite survives settings reopen and host case changes");
        check(!reopened.isServerFavorite(QStringLiteral("play.example.com:25565")), "explicit default port retains distinct SRV semantics");
        check(settings.setServerFavorite(QStringLiteral("[2001:0db8:0:0:0:0:0:1]:25566"), true) &&
              settings.isServerFavorite(QStringLiteral("[2001:db8::1]:25566")), "IPv6 notation variants share favorite identity");
        check(!settings.setServerFavorite(QStringLiteral("example.com:0"), true) &&
              !settings.isServerFavorite(QString()), "invalid endpoints cannot become favorites");
        check(!settings.setServerFavorite(QStringLiteral("example.com:"), true) &&
              !settings.setServerFavorite(QStringLiteral("bad host"), true), "malformed address is not silently normalized into a favorite");
        check(settings.setServerFavorite(QStringLiteral("PLAY.EXAMPLE.COM"), false) &&
              settings.setServerFavorite(QStringLiteral("[2001:db8::1]:25566"), false), "favorites can be removed independently");
        LauncherSettings cleared;
        check(!cleared.isServerFavorite(QStringLiteral("play.example.com")) &&
              !cleared.isServerFavorite(QStringLiteral("[2001:db8::1]:25566")), "favorite removal survives reopen");
    }
    {
        const QString blocked = settingsDir + QStringLiteral("/blocked");
        QDir().mkpath(blocked + QLatin1Char('/') + sandboxIniRelativePath());
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, blocked);
        LauncherSettings settings;
        check(!settings.setServerFavorite(QStringLiteral("write-failure.example.com"), true) &&
              !settings.isServerFavorite(QStringLiteral("write-failure.example.com")),
              "failed favorite persistence is rejected without claiming saved state");
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, settingsDir);
    }

    // ---------- ZD7. 落盘瞬时失败要重试，这一次改动不能丢 ----------
    //
    // 病根：QSettings::sync() 在 Windows 上靠 rename 覆盖目标文件，杀毒/管家那类过滤
    // 驱动会把它占住几毫秒、报一次 AccessError。以前 save() 只 sync() 一次，撞上就
    // return —— 这一次改动没落盘，之后读回来还是旧值（用户看到"改了设置，过一会儿
    // 又变回去了"）。现在走 SettingsSyncRetry：最多 4 次、间隔 5/20/50 ms。
    //
    // 造"瞬时"的办法和上面那条"写不进去"一样：在 ini 的那个路径上摆一个同名**目录**
    // （rename 到目录上必然失败），几毫秒后由另一个线程把这个目录删掉 —— 第 2 次（或
    // 第 3 次）尝试就能成，正好是杀毒软件松手那一刻的形状。留的余量是整个 75 ms 退避，
    // 只要那个线程在 75 ms 内跑起来就一定成。
    section("ZD7. 落盘瞬时失败会重试：一次 save() 就能把这次改动写进去");
    {
        const QString transient = settingsDir + QStringLiteral("/transient");
        const QString transientIni = transient + QLatin1Char('/') + sandboxIniRelativePath();
        QDir().mkpath(transientIni);
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, transient);

        // 非 Qt 线程里碰 QtCore 会留下转储（见 CopyInstanceAndWorldTests 里那条），用 QThread。
        // 路径在起线程之前算好，别在那个线程里读 QCoreApplication。
        QThread *release = QThread::create([transientIni] {
            QThread::msleep(10);
            QDir(transientIni).removeRecursively();
        });
        release->start();

        const QString value = QStringLiteral("ZD7-瞬时失败");
        LauncherSettings settings;
        settings.setLastLaunchedVersion(value);
        release->wait();
        delete release;

        // 换一份对象读盘：验的是真落了盘，不是留在成员里。
        LauncherSettings reopened;
        check(reopened.lastLaunchedVersion() == value,
              "ZD7 第 1 次落盘失败后重试成功，这一次改动没丢", reopened.lastLaunchedVersion());
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, settingsDir);
    }

    // ---------- ZD8. 一路失败：不假装写成功，下次改动把上一个值一起补上 ----------
    //
    // 这条钉的是另半边：4 次都失败时**基线不推进**。用户下一次改任意一项，那一发 save()
    // 会连同上次没写进去的那一项一起写 —— 这就是"过一会儿又变回去了"能自愈的那条路。
    section("ZD8. 写盘一直失败：不推进基线，下一次改动能把上次的值补进去");
    {
        const QString dead = settingsDir + QStringLiteral("/dead");
        const QString deadIni = dead + QLatin1Char('/') + sandboxIniRelativePath();
        QDir().mkpath(deadIni);
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, dead);

        LauncherSettings settings;
        QElapsedTimer clock;
        clock.start();
        settings.setLastLaunchedVersion(QStringLiteral("ZD8-没落盘"));
        const qint64 elapsed = clock.elapsed();
        check(LauncherSettings().lastLaunchedVersion() != QStringLiteral("ZD8-没落盘"),
              "ZD8 一直写不进去时不会假装成功（重新读盘还是空的）");
        // 4 次尝试的退避是 5+20+50 = 75 ms；只试一次的实现是几毫秒。
        check(elapsed >= 60,
              "ZD8 失败前确实重试了（4 次尝试、退避共 75 ms）",
              QStringLiteral("%1 ms").arg(elapsed));

        // 松手之后改另一项：上一次没写进去的那一项跟着这一发一起落盘。
        QDir(deadIni).removeRecursively();
        settings.setShowGameLog(true);
        LauncherSettings reopened;
        check(reopened.lastLaunchedVersion() == QStringLiteral("ZD8-没落盘") &&
                  reopened.showGameLog(),
              "ZD8 下一次保存把上次失败的那一项补进去了（基线没有推进）",
              reopened.lastLaunchedVersion());
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, settingsDir);
    }

    // ---------- ZD9. classpathEntries() 与真正发出去的 -cp 是同一份 ----------
    //
    // 诊断侧（智能体 `instance.classpath`）和启动侧一旦各写一份判据，就会出现
    // 「体检说齐了、启动说缺了」；这里钉住两者同源、且顺序与去重一致。
    section("ZD9. classpathEntries() 与 -cp 同源（含只有 name、没有下载地址的库）");
    {
        LauncherManager launcher;
        GlobalJavaSettings jvm;
        const QJsonObject modern = loadJson(metaDir + "/1.19.json");
        check(!modern.isEmpty(), "ZD9 前提：读到了 1.19 那份夹具");
        const QString versionId = QStringLiteral("1.19");

        // 「只有 name、连 url 都没有」的库（OptiFine 那两个就是这种）：classpath 上必须有它，
        // 而下载清单里没有 —— 体检扫不到，只有 classpath 这一层看得见。
        QJsonObject json = modern;
        QJsonArray libs = json.value(QStringLiteral("libraries")).toArray();
        libs.append(QJsonObject{{QStringLiteral("name"),
                                 QStringLiteral("org.example:local-only:1.0")}});
        json.insert(QStringLiteral("libraries"), libs);

        const QStringList args = launcher.generateJvmArguments(
            {}, versionId, QStringLiteral("1"), json, jvm, true, 17);
        const int cpAt = args.lastIndexOf(QStringLiteral("-cp"));
        const QStringList onCommandLine =
            cpAt >= 0 && cpAt + 1 < args.size() ? args.at(cpAt + 1).split(QDir::listSeparator())
                                                : QStringList();
        const QList<ClasspathEntry> entries =
            launcher.classpathEntries(versionId, json);
        QStringList fromTool;
        for (const ClasspathEntry &entry : entries) fromTool << entry.path;

        check(!onCommandLine.isEmpty() && fromTool == onCommandLine,
              "ZD9 classpathEntries() 与 -cp 逐条一致（顺序、去重都一样）",
              QStringLiteral("%1 vs %2").arg(fromTool.size()).arg(onCommandLine.size()));

        bool sawLocalOnly = false;
        for (const ClasspathEntry &entry : entries) {
            if (entry.label != QStringLiteral("org.example:local-only:1.0")) continue;
            sawLocalOnly = true;
            // 路径是 native 分隔符（Windows 上是 `\`），比对前先归一。
            QString normalized = entry.path;
            normalized.replace(QLatin1Char('\\'), QLatin1Char('/'));
            check(entry.kind == QStringLiteral("library") &&
                      normalized.endsWith(
                          QStringLiteral("org/example/local-only/1.0/local-only-1.0.jar")),
                  "ZD9 只有 name 的库也在 classpath 清单里（体检清单里没有它）", entry.path);
        }
        check(sawLocalOnly, "ZD9 classpath 清单里找得到那条只有 name 的库");
        check(!entries.isEmpty() && entries.first().kind == QStringLiteral("clientJar"),
              "ZD9 第一条是客户端 jar", entries.isEmpty() ? QString() : entries.first().path);
    }

    // 收摊：把沙盒删掉，默认格式和路径由 settingsScope 还原成入口那一套 ——
    // 后面那些节仍在本进程的沙盒里，不再切回真实注册表。
    QDir(settingsDir).removeRecursively();
}


