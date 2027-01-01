#include "Support.hpp"
#include "controllers/ActivityCenterController.hpp"
#include "controllers/DownloadQueueController.hpp"
#include "controllers/ImportController.hpp"
#include "controllers/MainWindowViewData.hpp"
#include "controllers/ResourceInstallController.hpp"
#include <algorithm>
int MwModpackImportChecks(const QDir &versionsDir, MainWindow &window, GlobalJavaSettings * &windowJava, const std::function<void(const QString &)> &pinGlobalJava, const std::function<void()> &unpinGlobalJava) {
    // ------------------------------------------------------------------
    // 这一节驱动的是 MainWindow::applyModpackImport() —— 导入的**执行部分**，
    // 也就是"把清单解析出来、该拦的拦掉、算出安装器要的 Java，然后开始导入"。
    // 它被拆出来单独能调，正是为了这里：上面那一半（QFileDialog → QInputDialog →
    // 确认框）全是模态的，offscreen 上驱动不了，而真会错的判断都在这一半。
    //
    // NOTE: 这一节的每一条都要求"一个字节都没下"（日志里没有「开始导入整合包」、
    // 沙盒里没多出目录）。挡不住的典型样子是"弹了窗、用户点掉了，然后它照样
    // 开始下" —— 那种错从弹窗上完全看不出来。
    {
        QPushButton *importBtn =
            byObjectName<QPushButton>(&window, MainWindowUI::importModpackButtonName());
        check(importBtn != nullptr && importBtn->isEnabled(),
              "AA0 窗口上找得到「导入整合包…」，而且是亮的");

        // 驱动一次。返回值 = "真的开始导入了"；被拦下来时它是 false，而弹窗已经弹过了。
        // zipPath 给一个不存在的路径：被拦下的那几条路**一个字节都不读它**（读它的是
        // ZipUtil，在 onImportModpackClicked() 那一半里）。
        const QString kZip = QStringLiteral("C:/没有这个目录/整合包.zip");
        // `format` 默认 Modrinth（这一节里绝大多数用例都是那一种）；`invokedOut` 是**接线
        // 自检**用的：第四个参数是自定义枚举，Q_ARG 那个类型名和注册名对不上的话
        // invokeMethod **静默返回 false** —— 而那看起来和"这条路被拦住了"一模一样，
        // 下面每一条断言都会假绿。所以调用方拿得到那个标志，并且专门有一条断言钉它。
        const auto tryImport = [&window, &kZip](const QByteArray &json, const QString &name,
                                                ModpackImport::Format format =
                                                    ModpackImport::Format::Modrinth,
                                                bool *invokedOut = nullptr) {
            bool ok = false;
            const bool invoked = QMetaObject::invokeMethod(
                &window, "applyModpackImport", Qt::DirectConnection, Q_RETURN_ARG(bool, ok),
                Q_ARG(QString, kZip), Q_ARG(QString, name), Q_ARG(QByteArray, json),
                Q_ARG(ModpackImport::Format, format));
            if (invokedOut != nullptr) {
                *invokedOut = invoked;
            }
            return invoked && ok;
        };
        // ---- AA 接线自检：这两条必须先绿，不然下面全是假绿 ----
        //
        // NOTE: 这两发也会弹框（`这不是 json` 进哪个解析器都是"读不懂"），所以每一发之前
        // 都要 `dismissNextPrompt()` 排一个 0 毫秒的定时器 —— 不排的话没人去点它，
        // 而那个提示开在嵌套事件循环里，整节会挂在那儿（不是红，是**不动了**）。
        {
            bool modrinthWired = false;
            dismissNextPrompt();
            tryImport(QByteArrayLiteral("这不是 json"), QStringLiteral("新实例"),
                      ModpackImport::Format::Modrinth, &modrinthWired);
            check(modrinthWired,
                  "AA0a invokeMethod 认得这四个参数（不认得就是静默 false，下面全假绿）");
            // 两种格式都要过一遍：Q_DECLARE_METATYPE 的位置写错（放进命名空间里）时，
            // 注册出来的名字是裸的 `Format`，而 Q_ARG 那侧写的是 `ModpackImport::Format`。
            bool curseForgeWired = false;
            dismissNextPrompt();
            tryImport(QByteArrayLiteral("这不是 json"), QStringLiteral("新实例"),
                      ModpackImport::Format::CurseForge, &curseForgeWired);
            check(curseForgeWired, "AA0a CurseForge 那个格式名也认得（同一个注册）");
        }

        // 沙盒里本来有几个版本目录。这一节跑完必须还是这么多 —— 被拦下的导入不该在盘上
        // 留半个实例目录。
        const int dirsBefore =
            QDir(versionsDir).entryList(QDir::Dirs | QDir::NoDotAndDotDot).size();
        const int importsBefore =
            countOccurrences(messagesSnapshot(), QStringLiteral("开始导入整合包"));

        // ---- AA1 一串读不懂的字节 ----
        // 用户随手选了个不是整合包的压缩包，而里面的 modrinth.index.json 是坏的。
        dismissNextPrompt();
        check(!tryImport(QByteArrayLiteral("这不是 json，一个字节都不是"), QStringLiteral("新实例")),
              "AA1 清单读不懂 → 拒绝");
        check(g_modalTitle == QStringLiteral("导入整合包"),
              "AA1 弹的是「导入整合包」", g_modalTitle + QStringLiteral(" / ") + g_modalText);
        check(g_modalWasWarning, "AA1 是警告框（这是一条错误）");
        check(g_modalText.contains(QStringLiteral("无法解析")),
              "AA1 弹窗说清了是这份清单无法解析", g_modalText);

        // ---- AA2 是合法 json，但不是整合包清单 ----
        // 真正会遇到的形态：这个文件叫 modrinth.index.json，但里面是别的东西
        // （比如别人打包时把自己的配置塞了进来）。
        dismissNextPrompt();
        check(!tryImport(QByteArrayLiteral(R"({"hello":"world"})"), QStringLiteral("新实例")),
              "AA2 合法 json 但不是清单 → 拒绝");
        check(g_modalText.contains(QStringLiteral("无法作为整合包清单读取")),
              "AA2 弹窗指出它缺了什么", g_modalText);

        // ---- AA3 是清单，但 files 一条都没有 ----
        dismissNextPrompt();
        check(!tryImport(QByteArrayLiteral(R"({"formatVersion":1,"game":"minecraft",)"
                                           R"("dependencies":{"minecraft":"1.20.1"},"files":[]})"),
                         QStringLiteral("新实例")),
              "AA3 空清单 → 拒绝");
        check(g_modalText.contains(QStringLiteral("整合包清单未列出待下载文件")),
              "AA3 弹窗说的是「一条文件都没有」", g_modalText);

        // 下面三条要走到"加载器 / 名字"那几步，得有一份**读得出来**的清单。
        // 文件那条只放一条（下载地址是个不存在的域名 —— 这几条路都不会去下它）。
        const QByteArray kFabricJson = QByteArrayLiteral(R"({
            "formatVersion": 1,
            "game": "minecraft",
            "versionId": "1.0.0",
            "name": "假整合包",
            "dependencies": {"minecraft": "1.20.1", "fabric-loader": "0.16.14"},
            "files": [{"path": "mods/example.jar",
                       "hashes": {"sha1": "0000000000000000000000000000000000000000"},
                       "downloads": ["https://example.invalid/example.jar"],
                       "fileSize": 1234}]
        })");

        // ---- AA4 Quilt：2.1.4 起客户端可安装/可升级，不再在加载器那一关被拒 ----
        // 这里只钉数据层的判据，不真去下 Quilt：安装链路由 core 的 V9 和实例更新专项覆盖。
        check(ModpackImport::unsupportedLoaderText(ModpackImport::quiltLoaderKey(),
                                                   QStringLiteral("0.20.0")).isEmpty(),
              "AA4 要 Quilt 的包不再被加载器闸门拒绝");

        // ---- AA5 名字建不出目录来（Windows 保留设备名）----
        // 走到这一步说明清单、加载器都过了 —— 这是"只剩名字不对"那条路。
        dismissNextPrompt();
        check(!tryImport(kFabricJson, QStringLiteral("CON")), "AA5 名字叫 CON → 拒绝");
        check(g_modalTitle == QStringLiteral("更换名称") && g_modalWasWarning,
              "AA5 弹的是「换个名字」的警告框",
              g_modalTitle + QStringLiteral(" / ") + g_modalText);
        check(g_modalText.contains(QStringLiteral("保留设备名")),
              "AA5 弹窗说清了为什么这个名字不行", g_modalText);

        // ---- AA6 重名：沙盒里已存在名为 1.18.2 的实例 ----
        // 判据和「重命名」那条路**共用一份**（InstanceFiles::validateRenameTarget）——
        // 这里验的是它真的被调了，而不是"数据层自己又查了一遍"（数据层有意不查，
        // 见 VersionManager::importModpack 的说明）。
        dismissNextPrompt();
        check(!tryImport(kFabricJson, QStringLiteral("1.18.2")), "AA6 撞上已存在的实例名 → 拒绝");
        check(g_modalTitle == QStringLiteral("更换名称") && g_modalWasWarning,
              "AA6 也是「换个名字」的警告框",
              g_modalTitle + QStringLiteral(" / ") + g_modalText);
        check(g_modalText.contains(QStringLiteral("已存在名为")) &&
                  g_modalText.contains(QStringLiteral("1.18.2")),
              "AA6 弹窗指出了撞的是哪一个", g_modalText);
        // 大小写不敏感：磁盘上是 26.3，用户输入 26.3 上面那条已经覆盖；这里补一条
        // "换个大小写也躲不过去"的 —— 同一份判据的规矩。
        dismissNextPrompt();
        check(!tryImport(kFabricJson, QStringLiteral("26.3")), "AA6b 重名判据是同一份（26.3 也拒）");
        check(g_modalText.contains(QStringLiteral("已存在名为")),
              "AA6b 同样说的是「已存在名为」", g_modalText);

        // ---- AA7 要 Forge/NeoForge 的包，而安装器要的 Java 本机给不出来 ----
        // 这一条补的是**另一件**事：Forge/NeoForge 的安装器自己就是个 Java 程序，
        // 所以"这个版本要的 Java"必须在**开始之前**算出来。算不出来的话，用户会等半天
        // 等来一句"下载失败"，永远猜不到该去装个 Java。
        //
        // 做法和 Y3 那条同一套：摆一个 javaVersion=99 的版本 json（99 是没有机器能满足的
        // 要求，于是这条在**任何**机器上离线都能跑绿），再把设置里的 Java 指到一个不存在
        // 的路径上（空路径 = 走 PATH 那份，那条路会原样往下装）。
        const QString kJava99Id = QStringLiteral("1.21.4");
        const QString kJava99Json =
            versionsDir.filePath(kJava99Id + QLatin1Char('/') + kJava99Id +
                                 QStringLiteral(".json"));
        writeFileAt(kJava99Json,
                    QByteArrayLiteral("{\"id\":\"1.21.4\",\"javaVersion\":{\"majorVersion\":99}}"));
        const QByteArray kNeoForgeJson = QByteArrayLiteral(R"({
            "formatVersion": 1,
            "game": "minecraft",
            "versionId": "1.0.0",
            "name": "假整合包",
            "dependencies": {"minecraft": "1.21.4", "neoforge": "21.1.72"},
            "files": [{"path": "mods/example.jar",
                       "hashes": {"sha1": "0000000000000000000000000000000000000000"},
                       "downloads": ["https://example.invalid/example.jar"],
                       "fileSize": 1234}]
        })");
        const QString kBogusJava = QStringLiteral("C:/没有这个目录/java.exe");
        check(windowJava != nullptr && QFile::exists(kJava99Json),
              "AA7 前提：拿得到窗口里那份 Java 设置，假版本目录也摆好了", kJava99Json);
        if (windowJava != nullptr && QFile::exists(kJava99Json)) {
            pinGlobalJava(kBogusJava);
            QApplication::processEvents();
            GlobalJavaSettings probe;
            check(probe.javaPath() == kBogusJava && !probe.autoSelectJava(),
                  "AA7 前提：设置里的 Java 已经指到那份不存在的路径上了（手动档）",
                  probe.javaPath());
            // 前提不成立就**不调** applyModpackImport：空路径那条路会原样往下走去联网。
            if (probe.javaPath() == kBogusJava && !probe.autoSelectJava()) {
                PromptAnswerer javaPrompt({-1});
                javaPrompt.start();
                const bool started = tryImport(kNeoForgeJson, QStringLiteral("导入的新实例"));
                javaPrompt.stop();
                const auto prompt = javaPrompt.answered.value(0);
                check(!started,
                      "AA7 要 Java 99 的 NeoForge 包 → 在开始之前就拒绝");
                check(javaPrompt.answered.size() == 1 &&
                          prompt.title == QStringLiteral("Java 版本过低") && g_modalWasWarning,
                      "AA7 弹的是「Java 版本不够」",
                      prompt.title + QStringLiteral(" / ") + prompt.text);
                check(prompt.text.contains(QStringLiteral("Java 99")) &&
                          prompt.text.contains(QStringLiteral("设置")),
                      "AA7 说清了要哪个 Java、以及该去哪儿指路径", prompt.text);
            }
            // 收拾：Java 翻回「自动」，假版本目录删掉（Y3 也是这么收的）。
            unpinGlobalJava();
            QApplication::processEvents();
            check(windowJava->autoSelectJava(), "AA7 收尾：Java 回到「自动」",
                  windowJava->javaPath());
        }
        QDir(versionsDir.filePath(kJava99Id)).removeRecursively();
        check(!QDir(versionsDir.filePath(kJava99Id)).exists(), "AA7 那个假版本目录删干净了");

        // ---- AA8 「上次没下完的导入」能接着下 ----
        // 真机上这一条是必需的：整合包是几百个文件分着下的，网一断就留下半份，而重名
        // 判据只认目录名 —— 不能接着下的话，用户唯一的办法是"换个名字重导"，也就是把
        // 已经下好的那几百 MB 再下一遍（和「重下=校验 跳过」正好相反）。
        //
        // 判据本体（InstanceFiles::checkImportTargetName）是纯函数，真值表直接钉。
        // 最后两条用 applyModpackImport() 走一遍 —— 验的是"执行那一半也认同一个判据"。
        {
            // 半成品的样子 = 导入写下的那一份薄 json（只有 id / inheritsFrom / type），
            // 没有 wtfml.meta（启动器没做完），顶层也没有客户端 jar。
            const auto makeHalf = [&versionsDir](const QString &id, const QByteArray &json) {
                versionsDir.mkpath(id);
                writeFileAt(versionsDir.filePath(id + QLatin1Char('/') + id +
                                                 QStringLiteral(".json")),
                            json);
            };
            const auto halfJson = [](const QString &id) {
                return QByteArrayLiteral("{\"id\":\"") + id.toUtf8() +
                       QByteArrayLiteral("\",\"inheritsFrom\":\"1.20.1-forge-47.3.33\","
                                         "\"type\":\"release\"}");
            };
            const QString kHalf = QStringLiteral("半成品");
            makeHalf(kHalf, halfJson(kHalf));
            check(InstanceFiles::isUnfinishedImport(kHalf),
                  "AA8 半成品认出来了（没有 meta、没有 jar、json 声明了父版本）");
            QString problem;
            check(InstanceFiles::checkImportTargetName(kHalf, &problem) ==
                      InstanceFiles::ImportNameVerdict::OkResume,
                  "AA8 这个名字可以接着用", problem);
            check(problem.isEmpty(), "AA8 接着下那条路不给用户留一句问题描述");
            check(InstanceFiles::checkImportTargetName(QStringLiteral("全新的实例"), &problem) ==
                      InstanceFiles::ImportNameVerdict::Ok,
                  "AA8 盘上没有的名字照旧是普通导入", problem);

            // ① 有 wtfml.meta = 启动器把这一份做**完**过（导入最后一步写的、装加载器装完
            // 写的、改名也补）→ 那是别人的实例，不许被接着下。
            const QString kDone = QStringLiteral("半成品-做完了");
            makeHalf(kDone, halfJson(kDone));
            writeFileAt(versionsDir.filePath(kDone + QStringLiteral("/wtfml.meta")),
                        QByteArrayLiteral("{\"instanceId\":\"x\"}"));
            check(!InstanceFiles::isUnfinishedImport(kDone),
                  "AA8 有 wtfml.meta 的不算半成品（启动器做完过）");
            check(InstanceFiles::checkImportTargetName(kDone, &problem) ==
                      InstanceFiles::ImportNameVerdict::Taken,
                  "AA8 做完了的那一份仍然拒（不许覆盖用户的实例）", problem);
            check(problem.contains(QStringLiteral("已存在名为")),
                  "AA8 拒的理由还是那句话", problem);

            // ② 顶层有客户端 jar = 这不是整合包导入留下的目录（导入的实例目录里只有薄 json
            // + 下下来的那些文件，主 jar 在原版/加载器那一层）。
            const QString kJar = QStringLiteral("半成品-有jar");
            makeHalf(kJar, halfJson(kJar));
            writeFileAt(versionsDir.filePath(kJar + QLatin1Char('/') + kJar +
                                             QStringLiteral(".jar")),
                        QByteArrayLiteral("stub"));
            check(!InstanceFiles::isUnfinishedImport(kJar), "AA8 顶层有 jar 的不算半成品");
            check(InstanceFiles::checkImportTargetName(kJar, &problem) ==
                      InstanceFiles::ImportNameVerdict::Taken,
                  "AA8 有 jar 的那一份也拒", problem);

            // ③ json 没声明父版本 = 不是导入写下的那份形状（可能是一份手工放进去的
            // 老式实例：自己没有 jar、json 也不继承）。
            const QString kNoParent = QStringLiteral("半成品-没父版本");
            makeHalf(kNoParent, QByteArrayLiteral("{\"id\":\"x\",\"type\":\"release\"}"));
            check(!InstanceFiles::isUnfinishedImport(kNoParent),
                  "AA8 json 不声明父版本的不算半成品");

            // ③b 未完成的普通命名安装（kind == "named"）：isUnfinishedImport() 拦启动，
            // 但整合包导入的 checkImportTargetName() 必须判 Taken，不能把命名安装当成整合包续装。
            const QString kNamedHalf = QStringLiteral("半成品-命名安装");
            versionsDir.mkpath(kNamedHalf);
            writeFileAt(InstanceFiles::importMarkerPath(kNamedHalf),
                        QByteArrayLiteral("{\"attempt\":\"named-1\",\"kind\":\"named\","
                                          "\"startedAt\":\"2026-01-01T00:00:00Z\",\"gameVersion\":\"1.20.1\"}"));
            check(InstanceFiles::isUnfinishedImport(kNamedHalf) &&
                      InstanceFiles::isUnfinishedNamedInstall(kNamedHalf),
                  "AA8 未完成命名安装标记被识别为未完成且 kind 为 named");
            check(InstanceFiles::checkImportTargetName(kNamedHalf, &problem) ==
                      InstanceFiles::ImportNameVerdict::Taken,
                  "AA8 整合包导入不把未完成命名安装当作可续装整合包", problem);

            // ④ 名字本身就不合法的那条路**不查盘**：`..` 这种名字拼出来的路径不可信，
            // 拿它去盘上问"是不是半成品"没有意义。
            check(InstanceFiles::checkImportTargetName(QStringLiteral(".."), &problem) ==
                      InstanceFiles::ImportNameVerdict::Taken,
                  "AA8 名字不合法照旧拒（而且不因为盘上有个同名目录就放行）", problem);

            // ⑤ 执行那一半也认这条口子。用 AA7 那套"Java 99"的套路：Forge/NeoForge 的包
            // 在**开始之前**要算安装器用的 Java，算不出来就停在那儿 —— 于是这一条能
            // 在离线机器上验"名字这一关过了没有"，一个字节都不会下。
            // 判据：弹的是「Java 版本不够」（名字过了）而不是「换个名字」（名字没过）。
            const QString kJava99Id2 = QStringLiteral("1.21.4");
            writeFileAt(versionsDir.filePath(kJava99Id2 + QLatin1Char('/') + kJava99Id2 +
                                             QStringLiteral(".json")),
                        QByteArrayLiteral("{\"id\":\"1.21.4\",\"javaVersion\":"
                                          "{\"majorVersion\":99}}"));
            if (windowJava != nullptr) {
                pinGlobalJava(QStringLiteral("C:/没有这个目录/java.exe"));
                QApplication::processEvents();
                GlobalJavaSettings probe;
                if (probe.javaPath() == QStringLiteral("C:/没有这个目录/java.exe") &&
                    !probe.autoSelectJava()) {
                    PromptAnswerer javaPrompt({-1});
                    javaPrompt.start();
                    const bool started = tryImport(kNeoForgeJson, kHalf);
                    javaPrompt.stop();
                    const auto prompt = javaPrompt.answered.value(0);
                    check(!started,
                          "AA8 半成品的名字 + 要 Java 99 的包 → 停在下一步（没开始导入）");
                    check(javaPrompt.answered.size() == 1 && prompt.title == QStringLiteral("Java 版本过低"),
                          "AA8 执行那一半认这条口子（拦下它的是**下一步**，不是名字）",
                          prompt.title + QStringLiteral(" / ") + prompt.text);
                    // 对照：同一个包撞上**别的**实例名（26.3 是个装好的实例）时，
                    // 名字这一关就该把它拦下来 —— 免得上面那条变成"随便什么都放行"。
                    dismissNextPrompt();
                    check(!tryImport(kNeoForgeJson, QStringLiteral("26.3")),
                          "AA8 对照：同一个包撞上别的实例名 → 拒");
                    check(g_modalTitle == QStringLiteral("更换名称"),
                          "AA8 对照：拒它的是名字那一关",
                          g_modalTitle + QStringLiteral(" / ") + g_modalText);
                }
            }
            QDir(versionsDir.filePath(kJava99Id2)).removeRecursively();
            if (windowJava != nullptr) {
                unpinGlobalJava();
                QApplication::processEvents();
            }

            // 收拾：这一节造的那几个目录一个都不留（AA 收尾要数目录个数）。
            for (const QString &id : {kHalf, kDone, kJar, kNoParent, kNamedHalf}) {
                check(QDir(versionsDir.filePath(id)).removeRecursively(),
                      QStringLiteral("AA8 收尾：清理干净 ") + id);
            }
        }

        // ---- AA9 CurseForge 那一份清单（`manifest.json`）走的是同一个执行函数 ----
        //
        // CurseForge 那一份清单也能装了（有下载地址就装，不是直接拒）。
        // 这一组钉三件事：
        // ① 界面那一半真的按格式分流了（同一个字节串交给 CurseForge 的解析器，不是
        // Modrinth 那个 —— 两个解析器给的原因话说的是**不同的清单文件名**，一眼分得开）；
        // ② CurseForge 那个加载器写法（一个串里带版本）翻译到 Modrinth 那套键之后，
        // 下游那几道闸照旧认（包括"认不出来的加载器"那条 —— 键不能是空串）；
        // ③ **一个字节都不花**：这些用例全停在"换地址"那一步之前，所以离线也能跑
        // （换地址那一发要真网络，验它在 verify 的 ZG7：本机假接口端到端）。
        {
            const auto cfManifest = [](const char *loader) {
                return QByteArrayLiteral("{\"manifestVersion\":1,\"manifestType\":"
                                         "\"minecraftModpack\",\"name\":\"CF 假包\","
                                         "\"version\":\"1.0\",\"minecraft\":{\"version\":"
                                         "\"1.20.1\",\"modLoaders\":[{\"id\":\"") +
                       QByteArray(loader) +
                       QByteArrayLiteral("\",\"primary\":true}]},"
                                         "\"files\":[{\"projectID\":238222,\"fileID\":8971390,"
                                         "\"required\":true}]}");
            };

            // ① 一句读不懂的字节：拦它的是 **CurseForge** 那个解析器 —— 它说的是
            // `manifest.json`（Modrinth 那个会说 `modrinth.index.json`）。这一条就是
            // "格式真的分流了"最直接的证据。
            dismissNextPrompt();
            check(!tryImport(QByteArrayLiteral(R"({"hello":"world"})"), QStringLiteral("新实例"),
                             ModpackImport::Format::CurseForge),
                  "AA9 合法 json 但不是 CF 清单 → 拒");
            check(g_modalTitle == QStringLiteral("导入整合包"),
                  "AA9 弹的还是「导入整合包」", g_modalTitle);
            check(g_modalText.contains(ModpackImport::curseForgeManifestName()) &&
                      !g_modalText.contains(ModpackImport::modrinthIndexName()),
                  "AA9 但这句话是 **CurseForge** 那个解析器说的（它只说 manifest.json）",
                  g_modalText);

            // ② 清单在、一条文件都没有：CF 的包不可能长这样，拒。
            dismissNextPrompt();
            check(!tryImport(QByteArrayLiteral("{\"manifestVersion\":1,\"minecraft\":"
                                               "{\"version\":\"1.20.1\"},\"files\":[]}"),
                             QStringLiteral("新实例"), ModpackImport::Format::CurseForge),
                  "AA9 文件清单是空的 → 拒");
            check(g_modalText.contains(QStringLiteral("整合包清单未列出待下载文件")),
                  "AA9 说清了是清单空的", g_modalText);

            // ③ 加载器那一关认得 CF 那个写法：`quilt-0.20.0` 翻译成 `quilt-loader`。
            // 2.1.4 起 Quilt 已接通，所以这里的结论是"键/版本拆对了、不再拒绝"。
            QString quiltKey;
            QString quiltVersion;
            check(ModpackImport::curseForgeLoaderKey(QStringLiteral("quilt-0.20.0"), &quiltKey,
                                                     &quiltVersion)
                      && quiltKey == ModpackImport::quiltLoaderKey()
                      && quiltVersion == QStringLiteral("0.20.0")
                      && ModpackImport::unsupportedLoaderText(quiltKey, quiltVersion).isEmpty(),
                  "AA9 quilt 的 CF 写法拆成 quilt-loader / 0.20.0，且不再拒绝",
                  quiltKey + QStringLiteral(" / ") + quiltVersion);

            // ④ **认不出来的加载器**：`liteloader` 在 CF 那边是合法的写法。这里最要紧的是
            // 它**不许**被当成"纯原版包"放行 —— 键给了空的 key 就会一路装出一个进得去但
            // 全是原版的实例（模组躺在 mods/ 里没人管），而那一个错不报警。
            dismissNextPrompt();
            check(!tryImport(cfManifest("liteloader-1.12.2"), QStringLiteral("新实例"),
                             ModpackImport::Format::CurseForge),
                  "AA9 liteloader 的 CF 包 → 拒（不许当成纯原版包放行）");
            check(g_modalTitle == QStringLiteral("无法安装此整合包") &&
                      g_modalText.contains(QStringLiteral("liteloader")),
                  "AA9 拦它的话里带着那个加载器的名字", g_modalTitle + QStringLiteral(" / ") +
                                                          g_modalText);

        }

        // ---- AA10 CF 的"换地址"那一发：界面那一半真的发出去了、失败时拦得住 ----
        //
        // 上面 AA9 那几条全停在换地址**之前**（那一步要真网络）。这一条把接口指到本机的假
        // 服务器上（`Launcher/CurseForgeApiBase`：产品从不写这个键，验证工程拿它当口子），
        // 于是**同一段产品代码**在这台机器上就能整条跑完，一个外网包都不发。钉三件事：
        // ① 界面那一半确实调了"换地址"那一发（假服务器上数得到那一次连接）；
        // ② 它失败时**拦得住**：不开始导入、沙盒里不留东西；
        // ③ 弹的是「拿不到文件清单」这个标题 —— 这个标题只有 CF 那一支会弹。
        //
        // NOTE: 地址是 MainWindow **构造那一刻**从 QSettings 读进去的（LauncherSettings 的
        // 构造 + 构造里那句 syncCurseForgeSettings），所以必须"先写 ini、再造窗口"。
        // 这也是为什么这里要另起一个窗口，而不是用上面那个 —— 它早就构造完了。
        {
            OneShotCfErrorApi api;
            check(api.start(), "AA10 本机假接口起来了（起不来这一条就没意义，直接算失败）");
            if (api.server.isListening()) {
                const QString kBaseKey = QStringLiteral("Launcher/CurseForgeApiBase");
                {
                    QSettings sandbox;
                    sandbox.setValue(kBaseKey, api.baseUrl());
                    sandbox.sync();
                }
                {
                    MainWindow cfWindow;
                    cfWindow.show();
                    QApplication::processEvents();

                    // 纯原版的 CF 包（一条 modLoaders 都没有）—— 加载器那一关放行，
                    // 于是这一发一定走到"换地址"，而它注定失败（假接口回 500）。
                    const QByteArray vanillaCf = QByteArrayLiteral(
                        "{\"manifestVersion\":1,\"manifestType\":\"minecraftModpack\","
                        "\"name\":\"CF 纯原版假包\",\"version\":\"1.0\","
                        "\"minecraft\":{\"version\":\"1.20.1\",\"modLoaders\":[]},"
                        "\"files\":[{\"projectID\":238222,\"fileID\":8971390,"
                        "\"required\":true}]}");
                    bool started = true;
                    dismissNextPrompt();
                    const bool invoked = QMetaObject::invokeMethod(
                        &cfWindow, "applyModpackImport", Qt::DirectConnection,
                        Q_RETURN_ARG(bool, started), Q_ARG(QString, kZip),
                        Q_ARG(QString, QStringLiteral("CF 假包-新实例")),
                        Q_ARG(QByteArray, vanillaCf),
                        Q_ARG(ModpackImport::Format, ModpackImport::Format::CurseForge));
                    check(invoked && !started,
                          "AA10 换地址失败 → 导入没开始（不装一个只有加载器的空实例）");
                    check(api.hits >= 1,
                          "AA10 那一发真的发到了我们指的那台机器上（发到别处就说明口子没生效）",
                          QString::number(api.hits));
                    check(g_modalTitle == QStringLiteral("无法获取文件清单"),
                          "AA10 弹的是「拿不到文件清单」（这个标题只有 CF 那一支会弹）",
                          g_modalTitle + QStringLiteral(" / ") + g_modalText);
                    check(g_modalText.contains(QStringLiteral("接口说你没填 key")),
                          "AA10 接口那句原话原样带给了用户（我们不猜它为什么拒）", g_modalText);
                    check(g_modalWasWarning,
                          "AA10 这是会挡住用户操作的那一类 ⇒ 是警告框（不是一句报信）");
                }
                {
                    // 还回去：产品自己从不写这个键，验证工程也不能给它留在沙盒的 ini 里
                    // （下一个跑的人会捡到一个指向本机端口的地址）。
                    QSettings sandbox;
                    sandbox.remove(kBaseKey);
                    sandbox.sync();
                    check(!QSettings().contains(kBaseKey), "AA10 那个口子键还回去了（没留在沙盒里）");
                }
            }
        }

        {
            FakeNetwork api;
            QTemporaryDir packDirectory;
            const QString manifestPath = packDirectory.filePath(QStringLiteral("manifest.json"));
            const QString archivePath = packDirectory.filePath(QStringLiteral("queued-curseforge.zip"));
            writeFileAt(manifestPath, QByteArrayLiteral(R"({
                "manifestVersion":1,"manifestType":"minecraftModpack","name":"Queued pack","version":"1",
                "minecraft":{"version":"1.20.1","modLoaders":[]},"overrides":"overrides",
                "files":[{"projectID":238222,"fileID":8971390,"required":true}]
            })"));
            QString zipError;
            const bool ready = api.start() && ZipUtil::createZip(
                archivePath, {{QStringLiteral("manifest.json"), manifestPath}}, &zipError);
            check(ready, "AA10 排队续用解析结果的夹具已准备", zipError);
            if (ready) {
                QSettings sandbox;
                const QString baseKey = QStringLiteral("Launcher/CurseForgeApiBase");
                const QVariant previous = sandbox.value(baseKey);
                sandbox.setValue(baseKey, api.curseForgeBase());
                sandbox.sync();
                MainWindow cfWindow;
                cfWindow.show();
                QApplication::processEvents();
                auto *overlay = cfWindow.ui()->overlay();
                bool occupiedDuringResolve = false;
                QObject::connect(&api.server, &QTcpServer::newConnection, &cfWindow, [&] {
                    if (!occupiedDuringResolve) occupiedDuringResolve = overlay->openPrompt() != nullptr;
                });
                QTimer closer;
                QObject::connect(&closer, &QTimer::timeout, &cfWindow, [] {
                    if (currentPrompt()) clickPromptButton(2);
                });
                closer.start(20);
                const QString filesApi = QStringLiteral("/v1/mods/files");
                const bool invoked = QMetaObject::invokeMethod(
                    &cfWindow, "importModpackOneClick", Qt::DirectConnection,
                    Q_ARG(QString, archivePath), Q_ARG(QString, QStringLiteral("cf-queued-pack")));
                check(invoked && occupiedDuringResolve && overlay->promptOpen() && api.count(filesApi) == 1,
                      "AA10 CurseForge 清单解析期间出现提示，导入进入等待");
                if (overlay->promptOpen()) overlay->closeOverlay();
                check(pumpUntil([] { return g_modalTitle == QStringLiteral("有文件需要补齐"); }, 3000) &&
                      api.count(filesApi) == 1, "AA10 提示关闭后续用已解析的清单，接口只调用一次",
                      g_modalTitle + QStringLiteral(" / ") + QString::number(api.count(filesApi)));
                if (previous.isValid()) sandbox.setValue(baseKey, previous);
                else sandbox.remove(baseKey);
                sandbox.sync();
            }
        }

        // ---- AA11 已经有一批下载在跑：这时候**拖一个整合包进来** ----
        //
        // 那颗按钮这时候是灰的，可是窗口的拖放**不经过按钮**（用户从资源管理器里把文件
        // 拖进来，走的是 dropEvent）。以前这里当场拒绝；#355 起照常问名字和确认框，
        // 然后排进任务队列 —— 「导入」那一档占用要等排到它才置，两趟不会互相覆盖。
        {
            const int startedBefore = countOccurrences(messagesSnapshot(), QStringLiteral("开始导入整合包"));
            QTemporaryDir dropDir;
            const QString dropManifest = dropDir.filePath(QStringLiteral("modrinth.index.json"));
            const QString dropZip = dropDir.filePath(QStringLiteral("busy-drop.mrpack"));
            writeFileAt(dropManifest, QByteArrayLiteral(R"({"formatVersion":1,"game":"minecraft","versionId":"1",)"
                                                        R"("name":"排队假包","dependencies":{"minecraft":"9.0.355-aa11"},)"
                                                        R"("files":[{"path":"mods/example.jar",)"
                                                        R"("hashes":{"sha1":"0000000000000000000000000000000000000000"},)"
                                                        R"("downloads":["https://example.invalid/example.jar"],"fileSize":1234}]})"));
            QString zipErr;
            check(ZipUtil::createZip(dropZip, {{QStringLiteral("modrinth.index.json"), dropManifest}}, &zipErr),
                  "AA11 前提：测试用 .mrpack 打出来了", zipErr);
            const QString dropName = QStringLiteral("aa11-queued");
            window.seedDownloadInFlightForTest(true);
            const int dirsBeforeDrop =
                QDir(versionsDir).entryList(QDir::Dirs | QDir::NoDotAndDotDot).size();
            QStringList shown;
            QTimer answer;
            QObject::connect(&answer, &QTimer::timeout, &window, [&shown] {
                if (currentPrompt()) {
                    clickPromptButton(0);
                    shown.append(g_modalTitle);
                }
            });
            answer.start(20);
            const bool invoked =
                QMetaObject::invokeMethod(&window, "importModpackFromFile", Qt::DirectConnection,
                                          Q_ARG(QString, dropZip), Q_ARG(QString, dropName));
            answer.stop();
            check(invoked, "AA11 importModpackFromFile 接得上（两个参数都认得）");
            check(shown == QStringList{QStringLiteral("导入整合包"), QStringLiteral("开始导入")},
                  "★★ AA11 下载还没完时拖进来的整合包照常问名字和确认，没有「当前正忙」",
                  shown.join(QStringLiteral(" / ")));
            auto *queueActivity = window.findChild<ActivityCenterController *>();
            auto *queue = window.findChild<DownloadQueueController *>();
            Tasks::TaskId queued = Tasks::invalidTaskId();
            if (queueActivity != nullptr) {
                for (const Tasks::TaskSnapshot &task : queueActivity->tasks()->active()) {
                    if (task.targetId == dropName) queued = task.id;
                }
            }
            check(queued != Tasks::invalidTaskId() && queueActivity != nullptr &&
                      queueActivity->tasks()->snapshot(queued).kind == Tasks::TaskKind::Import &&
                      queueActivity->tasks()->snapshot(queued).state == Tasks::TaskState::Queued,
                  "★★ AA11 确认后排进任务队列，等当前下载结束再开始");
            check(countOccurrences(messagesSnapshot(), QStringLiteral("开始导入整合包")) == startedBefore,
                  "★★ AA11 排队期间一个导入流程都没起");
            check(QDir(versionsDir).entryList(QDir::Dirs | QDir::NoDotAndDotDot).size() ==
                      dirsBeforeDrop,
                  "AA11 沙盒里也没多出半个目录");
            check(queue != nullptr && queued != Tasks::invalidTaskId() && queue->cancelQueued(queued) &&
                      queueActivity->tasks()->snapshot(queued).state == Tasks::TaskState::Cancelled,
                  "AA11 排队中的那一项可以取消（取消后同样没开始）");
            window.seedDownloadInFlightForTest(false);
        }

        // ---- 收尾：这一节一条导入都没真开始过 ----
        check(countOccurrences(messagesSnapshot(), QStringLiteral("开始导入整合包")) == importsBefore,
              "AA 收尾：日志里一次「开始导入整合包」都没有（全是被拦下的）",
              QString::number(importsBefore) + QStringLiteral(" → ") +
                  QString::number(countOccurrences(messagesSnapshot(),
                                                   QStringLiteral("开始导入整合包"))));
        check(importBtn != nullptr && importBtn->isEnabled(),
              "AA 收尾：导入按钮还是亮的（一次都没进忙态）");
        // AA12 GTNH 首启资源预取（2.1.6b）的接线：这几条包都不是已知集合的消费者，
        // 所以预取一条都不该起 —— 既不该凭空多出一条任务，也不该把界面顶进忙态、
        // 更不该在共享 assets 里建出 asset_director。
        {
            const QString overlay = AppPaths::assetsDir() + QStringLiteral("/asset_director");
            const bool overlayBefore = QFileInfo::exists(overlay);
            const int imports = countOccurrences(messagesSnapshot(), QStringLiteral("正在预取"));
            // 它是私有槽（和 repairInstanceFiles 同一条规矩）：验证工程按名字 invoke，
            // 这样接线断了会当场露出来（invokeMethod 返回 false），而不是编译期换一种写法。
            const bool invokedMissing = QMetaObject::invokeMethod(
                &window, "maybePrefetchAssetDirector", Qt::DirectConnection,
                Q_ARG(QString, QStringLiteral("no-such-instance")));
            check(invokedMissing, "AA12 maybePrefetchAssetDirector 接得上（一个 QString 参数）");
            const QStringList existing =
                QDir(versionsDir).entryList(QDir::Dirs | QDir::NoDotAndDotDot);
            if (!existing.isEmpty()) {
                QMetaObject::invokeMethod(&window, "maybePrefetchAssetDirector", Qt::DirectConnection,
                                          Q_ARG(QString, existing.first()));
            }
            check(importBtn != nullptr && importBtn->isEnabled(),
                  "AA12 预取不适用于这个实例时不把界面顶进忙态");
            check(!QFileInfo::exists(overlay) || overlayBefore,
                  "AA12 不适用时连 assets/asset_director 都不会被建出来", overlay);
            check(countOccurrences(messagesSnapshot(), QStringLiteral("正在预取")) == imports,
                  "AA12 不适用时一条“正在预取”的日志都不会写");
        }
        // ---- AA13 下载页一键导入入口与忙态防重入 -------------------------------
        {
            const int startedBefore = countOccurrences(messagesSnapshot(), QStringLiteral("开始导入整合包"));
            window.seedDownloadInFlightForTest(true);
            dismissNextPrompt();
            const bool invoked = QMetaObject::invokeMethod(
                &window, "importModpackOneClick", Qt::DirectConnection, Q_ARG(QString, kZip),
                Q_ARG(QString, QStringLiteral("oneclick-busy-test")));
            check(invoked, "AA13 importModpackOneClick 接得上");
            check(g_modalTitle == QStringLiteral("当前正忙"),
                  "AA13 已有任务在跑时拦截一键导入续接", g_modalTitle);
            check(countOccurrences(messagesSnapshot(), QStringLiteral("开始导入整合包")) == startedBefore,
                  "AA13 被忙态拦截时一个字节都没开始导");
            window.seedDownloadInFlightForTest(false);
        }

        // ---- AA14 一键导入续装不再二次确认；指纹冲突改弹命名框 ---------------
        if (windowJava != nullptr) {
            QTemporaryDir tempPackDir;
            const QByteArray manifestBytes = QByteArrayLiteral(R"({
                "formatVersion": 1,
                "game": "minecraft",
                "versionId": "1.0.0",
                "name": "一键续装假包",
                "dependencies": {"minecraft": "1.21.4", "neoforge": "21.1.72"},
                "files": [{"path": "mods/example.jar",
                           "hashes": {"sha1": "0000000000000000000000000000000000000000"},
                           "downloads": ["https://example.invalid/example.jar"],
                           "fileSize": 1234}]
            })");
            const QString manifestPath = tempPackDir.filePath(QStringLiteral("modrinth.index.json"));
            const QString mrpackPath = tempPackDir.filePath(QStringLiteral("oneclick-resume.mrpack"));
            writeFileAt(manifestPath, manifestBytes);
            QString zipErr;
            const bool zipped = ZipUtil::createZip(
                mrpackPath, {{QStringLiteral("modrinth.index.json"), manifestPath}}, &zipErr);
            check(zipped, "AA14 前提：测试用 .mrpack 打出来了", zipErr);

            const QString kJava99Id3 = QStringLiteral("1.21.4");
            writeFileAt(versionsDir.filePath(kJava99Id3 + QLatin1Char('/') + kJava99Id3 +
                                             QStringLiteral(".json")),
                        QByteArrayLiteral("{\"id\":\"1.21.4\",\"javaVersion\":"
                                          "{\"majorVersion\":99}}"));
            pinGlobalJava(QStringLiteral("C:/没有这个目录/java.exe"));
            QApplication::processEvents();

            const QString fingerprint = InstanceFiles::importManifestFingerprint(manifestBytes);
            const QString kResumeId = QStringLiteral("oneclick-resume-half");
            versionsDir.mkpath(kResumeId);
            writeFileAt(InstanceFiles::importMarkerPath(kResumeId),
                        QStringLiteral("{\"startedAt\":\"2026-01-01T00:00:00Z\",\"manifestSha256\":\"%1\"}")
                            .arg(fingerprint)
                            .toUtf8());

            const QString kMismatchId = QStringLiteral("oneclick-mismatch-half");
            versionsDir.mkpath(kMismatchId);
            writeFileAt(InstanceFiles::importMarkerPath(kMismatchId),
                        QByteArrayLiteral("{\"startedAt\":\"2026-01-01T00:00:00Z\","
                                          "\"manifestSha256\":\"0000000000000000000000000000000000000000000000000000000000000000\"}"));

            GlobalJavaSettings probe;
            if (zipped && probe.javaPath() == QStringLiteral("C:/没有这个目录/java.exe")
                && !probe.autoSelectJava()) {
                const int resumeLogsBefore = countOccurrences(
                    messagesSnapshot(), QStringLiteral("继续安装上次未完成的「%1」").arg(kResumeId));
                g_modalTitle.clear();
                dismissNextPrompt();
                const bool invokedResume = QMetaObject::invokeMethod(
                    &window, "importModpackOneClick", Qt::DirectConnection,
                    Q_ARG(QString, mrpackPath), Q_ARG(QString, kResumeId));
                check(invokedResume, "AA14 OkResume 调用接得上");
                check(g_modalTitle == QStringLiteral("需要 Java 环境"),
                      "AA14 OkResume 不再弹第二次「接着上次的导入」确认框（直接走到下一步）",
                      g_modalTitle + QStringLiteral(" / ") + g_modalText);
                check(countOccurrences(messagesSnapshot(),
                                       QStringLiteral("继续安装上次未完成的「%1」").arg(kResumeId))
                          == resumeLogsBefore + 1,
                      "AA14 OkResume 日志里留下一句继续安装说明");

                g_modalTitle.clear();
                g_modalWasWarning = false;
                dismissNextPrompt();
                const bool invokedMismatch = QMetaObject::invokeMethod(
                    &window, "importModpackOneClick", Qt::DirectConnection,
                    Q_ARG(QString, mrpackPath), Q_ARG(QString, kMismatchId));
                check(invokedMismatch, "AA14 指纹冲突调用接得上");
                check(g_modalTitle == QStringLiteral("已有未完成的安装") && g_modalWasWarning &&
                          g_modalText.contains(QStringLiteral("旧版本")),
                      "AA14 指纹冲突时先给清空旧半成品或改名的选择，不直接报错失败",
                      g_modalTitle + QStringLiteral(" / ") + g_modalText);

                auto *overlay = window.ui()->overlay();
                const bool occupied = overlay->openPrompt() != nullptr;
                check(occupied, "AA14 名称冲突排队前已有提示");
                if (occupied) {
                    auto *activity = window.findChild<ActivityCenterController *>();
                    check(activity != nullptr, "AA14 一键导入的任务中心已连接");
                    const auto first = activity ? activity->begin(Tasks::TaskKind::Import, QStringLiteral("排队导入"))
                                                : Tasks::invalidTaskId();
                    const auto second = activity ? activity->begin(Tasks::TaskKind::Import, QStringLiteral("并发导入"))
                                                 : Tasks::invalidTaskId();
                    g_modalTitle.clear();
                    const bool invokedQueued = QMetaObject::invokeMethod(
                        &window, "importModpackOneClick", Qt::DirectConnection,
                        Q_ARG(QString, mrpackPath), Q_ARG(QString, kMismatchId), Q_ARG(Tasks::TaskId, first));
                    check(invokedQueued && overlay->promptOpen() && g_modalTitle.isEmpty(),
                          "AA14 已有提示时暂缓导入");
                    if (activity && invokedQueued) {
                        const auto waiting = activity->tasks()->snapshot(first);
                        check(waiting.state == Tasks::TaskState::WaitingUser &&
                              waiting.detail.contains(QStringLiteral("关闭当前提示")),
                              "AA14 等待状态展示当前提示占用原因", waiting.detail);
                        check(QMetaObject::invokeMethod(&window, "importModpackOneClick", Qt::DirectConnection,
                                  Q_ARG(QString, mrpackPath), Q_ARG(QString, kMismatchId), Q_ARG(Tasks::TaskId, second)) &&
                                  activity->tasks()->snapshot(second).state == Tasks::TaskState::Failed &&
                                  activity->tasks()->snapshot(first).state == Tasks::TaskState::WaitingUser,
                              "AA14 等待中的导入保留入口，第二次导入不能抢占");
                        activity->markViewed(QString::number(second));
                    }
                    QTimer closer;
                    QStringList shown;
                    QObject::connect(&closer, &QTimer::timeout, &window, [&] {
                        if (currentPrompt()) {
                            clickPromptButton(1);
                            shown.append(g_modalTitle);
                        }
                    });
                    closer.start(20);
                    overlay->closeOverlay();
                    check(pumpUntil([&] { return shown.contains(QStringLiteral("更换名称")) &&
                                                (!activity || !invokedQueued || Tasks::isTerminalState(activity->tasks()->snapshot(first).state)); }, 3000),
                          "AA14 原提示关闭后显示更换名称");
                    check(!activity || !invokedQueued || activity->tasks()->snapshot(first).state == Tasks::TaskState::Cancelled,
                          "AA14 用户关闭更名提示后任务才记为取消");
                    pumpUntil([&] { return !overlay->promptOpen(); }, 1000);
                    closer.stop();
                }

                const bool localOccupied = overlay->openPrompt() != nullptr;
                check(localOccupied, "AA14 本地命名排队前已有提示");
                if (localOccupied) {
                    g_modalTitle.clear();
                    const bool invokedLocal = QMetaObject::invokeMethod(
                        &window, "importModpackFromFile", Qt::DirectConnection,
                        Q_ARG(QString, mrpackPath), Q_ARG(QString, kResumeId));
                    check(invokedLocal && g_modalTitle.isEmpty() && overlay->promptOpen(),
                          "AA14 本地导入的命名提示等待当前提示关闭");
                    QTimer answer;
                    QStringList shown;
                    QObject::connect(&answer, &QTimer::timeout, &window, [&] {
                        if (currentPrompt()) {
                            clickPromptButton(shown.isEmpty() ? 0 : 1);
                            shown.append(g_modalTitle);
                        }
                    });
                    answer.start(20);
                    overlay->closeOverlay();
                    check(pumpUntil([&] { return shown.size() >= 3 && !overlay->promptOpen(); }, 3000) &&
                          shown == QStringList{QStringLiteral("导入整合包"), QStringLiteral("继续上次的导入"),
                                               QStringLiteral("导入整合包")},
                          "AA14 本地导入排队后显示命名及续装提示", shown.join(QStringLiteral(" / ")));
                }

                const bool resourceOccupied = overlay->openPrompt() != nullptr;
                check(resourceOccupied, "AA14 资源页命名排队前已有提示");
                if (resourceOccupied) {
                    ResourceInstallController install(&window);
                    ResourceCatalog::VersionEntry version;
                    version.versionNumber = QStringLiteral("1.0");
                    version.files.append({QStringLiteral("https://example.invalid/fixture.mrpack"),
                                          QStringLiteral("fixture.mrpack")});
                    g_modalTitle.clear();
                    install.install(ResourceCatalog::Kind::Modpack, QStringLiteral("资源页夹具"),
                                    version, ResourceCatalog::Source::Modrinth);
                    check(g_modalTitle.isEmpty() && overlay->promptOpen(),
                          "AA14 资源页安装等待当前提示关闭");
                    dismissNextPrompt();
                    overlay->closeOverlay();
                    check(pumpUntil([] { return g_modalTitle == QStringLiteral("安装整合包"); }, 3000),
                          "AA14 资源页排队后显示命名提示");
                }
            }

            unpinGlobalJava();
            QApplication::processEvents();
            QDir(versionsDir.filePath(kJava99Id3)).removeRecursively();
            QDir(versionsDir.filePath(kResumeId)).removeRecursively();
            QDir(versionsDir.filePath(kMismatchId)).removeRecursively();
        }

        check(QDir(versionsDir).entryList(QDir::Dirs | QDir::NoDotAndDotDot).size() == dirsBefore,
              "AA 收尾：沙盒里没多出目录（被拦下的导入不在盘上留东西）",
              QString::number(dirsBefore) + QStringLiteral(" → ") +
                  QString::number(QDir(versionsDir).entryList(QDir::Dirs |
                                                              QDir::NoDotAndDotDot).size()));
    }
    {
        // ---- #145 AA18 资源页一键装整合包时完成提示使用资源页项目名 ----
        auto *vm = window.findChild<VersionManager *>();
        auto *imports = window.findChild<ImportController *>();
        auto *activity = window.findChild<ActivityCenterController *>();
        check(vm != nullptr && imports != nullptr && activity != nullptr,
              "AA18 前提：VersionManager / ImportController / ActivityCenterController 都找得到");
        if (vm != nullptr && imports != nullptr && activity != nullptr) {
            QTemporaryDir packDir;
            const QString root = packDir.path();
            const QByteArray clientBytes = QByteArrayLiteral("sodium-plus-client");
            const QByteArray modBytes = QByteArrayLiteral("sodium-plus-mod");
            const auto sha1Hex = [](const QByteArray &bytes) {
                return QString::fromLatin1(
                    QCryptographicHash::hash(bytes, QCryptographicHash::Sha1).toHex());
            };
            writeFileAt(root + QStringLiteral("/client.bin"), clientBytes);
            writeFileAt(root + QStringLiteral("/mod.bin"), modBytes);
            const QString baseUrl = QUrl::fromLocalFile(root + QStringLiteral("/base.json")).toString();
            const QString clientUrl = QUrl::fromLocalFile(root + QStringLiteral("/client.bin")).toString();
            const QString modUrl = QUrl::fromLocalFile(root + QStringLiteral("/mod.bin")).toString();
            const QJsonObject baseJson{
                {QStringLiteral("id"), QStringLiteral("1.99.145")},
                {QStringLiteral("type"), QStringLiteral("release")},
                {QStringLiteral("mainClass"), QStringLiteral("net.minecraft.client.main.Main")},
                {QStringLiteral("libraries"), QJsonArray{}},
                {QStringLiteral("downloads"),
                 QJsonObject{{QStringLiteral("client"),
                              QJsonObject{{QStringLiteral("url"), clientUrl},
                                          {QStringLiteral("sha1"), sha1Hex(clientBytes)},
                                          {QStringLiteral("size"), clientBytes.size()}}}}}};
            writeFileAt(root + QStringLiteral("/base.json"), QJsonDocument(baseJson).toJson());
            const QString indexPath = root + QStringLiteral("/index.json");
            writeFileAt(indexPath,
                        QJsonDocument(QJsonObject{
                                          {QStringLiteral("versions"),
                                           QJsonArray{QJsonObject{{QStringLiteral("id"), QStringLiteral("1.99.145")},
                                                                  {QStringLiteral("type"), QStringLiteral("release")},
                                                                  {QStringLiteral("url"), baseUrl}}}}})
                            .toJson());
            const QByteArray manifestBytes = QByteArrayLiteral(R"({
                "formatVersion": 1,
                "game": "minecraft",
                "versionId": "2.4.8",
                "name": "2.4.8",
                "dependencies": {"minecraft": "1.99.145"},
                "files": [{"path": "mods/sodium-plus.jar",
                           "hashes": {"sha1": "__SHA1__"},
                           "downloads": ["__URL__"],
                           "fileSize": __SIZE__}]
            })")
                                                 .replace("__SHA1__", sha1Hex(modBytes).toUtf8())
                                                 .replace("__URL__", modUrl.toUtf8())
                                                 .replace("__SIZE__", QByteArray::number(modBytes.size()));
            const QString manifestPath = root + QStringLiteral("/modrinth.index.json");
            const QString mrpackPath = root + QStringLiteral("/sodium-plus.mrpack");
            writeFileAt(manifestPath, manifestBytes);
            QString zipErr;
            const bool zipped = ZipUtil::createZip(
                mrpackPath, {{QStringLiteral("modrinth.index.json"), manifestPath}}, &zipErr);
            check(zipped, "AA18 前提：测试用 .mrpack 打出来了", zipErr);

            const bool prevMirror = vm->downloads()->useMirror();
            vm->setUseMirror(false);
            vm->setVersionManifestUrlOverride(QUrl::fromLocalFile(indexPath).toString());

            bool manifestReady = false;
            QEventLoop manifestLoop;
            const auto manifestConn = QObject::connect(
                vm, &VersionManager::versionsFetched, &manifestLoop,
                [&](const QStringList &versions) {
                    if (versions.contains(QStringLiteral("1.99.145"))) manifestReady = true;
                    manifestLoop.quit();
                });
            QTimer::singleShot(3000, &manifestLoop, &QEventLoop::quit);
            vm->fetchAvailableVersions();
            manifestLoop.exec();
            QObject::disconnect(manifestConn);
            check(manifestReady, "AA18 前提：本地原版清单 1.99.145 已载入");

            const QString kPackInstanceId = QStringLiteral("Sodium Plus-26.3-Fabric");
            if (zipped && manifestReady) {
                const Tasks::TaskId taskId = activity->begin(
                    Tasks::TaskKind::Import, QStringLiteral("安装整合包 %1").arg(kPackInstanceId),
                    kPackInstanceId);
                bool finished = false;
                bool finishedOk = false;
                QString finishedMsg;
                const auto finishConn = QObject::connect(
                    vm, &VersionManager::versionDownloadFinished, &window,
                    [&](const QString &id, bool ok, const QString &message) {
                        if (id != kPackInstanceId) return;
                        finished = true;
                        finishedOk = ok;
                        finishedMsg = message;
                    });

                g_modalTitle.clear();
                g_modalText.clear();
                auto *overlay = window.ui()->overlay();
                const bool occupied = overlay->openPrompt() != nullptr;
                dismissNextPrompt();
                const ModpackImport::Origin selected{true, QStringLiteral("Sodium Plus"), QStringLiteral("2.4.8a"),
                    QStringLiteral("modrinth"), QStringLiteral("ABC123"), QStringLiteral("DEF456"), {}};
                imports->importModpackOneClick(mrpackPath, kPackInstanceId, taskId, true, QString(),
                                               selected.name, selected);
                check(occupied && activity->tasks()->snapshot(taskId).state == Tasks::TaskState::WaitingUser,
                      "AA18 一键导入排队时保留资源页传入的项目名");
                if (occupied) overlay->closeOverlay();

                QElapsedTimer waitClock;
                waitClock.start();
                while ((!finished || g_modalTitle.isEmpty()) && waitClock.elapsed() < 10000) {
                    QApplication::processEvents(QEventLoop::AllEvents, 20);
                }
                QObject::disconnect(finishConn);

                check(finished && finishedOk &&
                          finishedMsg.contains(QStringLiteral("Sodium Plus")) &&
                          !finishedMsg.contains(QStringLiteral("整合包「2.4.8」")),
                      "#145 AA18 清单 name 为 2.4.8 时，完成消息显示资源页项目名「Sodium Plus」而非「2.4.8」",
                      finishedMsg);
                check(g_modalTitle == QStringLiteral("整合包已安装") &&
                          g_modalText.contains(QStringLiteral("Sodium Plus")) &&
                          !g_modalText.contains(QStringLiteral("整合包「2.4.8」")),
                      "#145 AA18 完成弹窗正文显示「Sodium Plus」而非「整合包「2.4.8」」",
                      g_modalTitle + QStringLiteral(" / ") + g_modalText);
                check(!QDir(versionsDir.filePath(QStringLiteral("1.99.145"))).exists() &&
                          QFileInfo::exists(versionsDir.filePath(
                              kPackInstanceId + QLatin1Char('/') + kPackInstanceId + QStringLiteral(".jar"))),
                      "AA18 整合包单目录输出：不新建原版 1.99.145 目录，实例目录内含同名客户端 JAR");
                QFile packJsonFile(versionsDir.filePath(
                    kPackInstanceId + QLatin1Char('/') + kPackInstanceId + QStringLiteral(".json")));
                const QJsonObject packJson =
                    packJsonFile.open(QIODevice::ReadOnly)
                        ? QJsonDocument::fromJson(packJsonFile.readAll()).object()
                        : QJsonObject();
                packJsonFile.close();
                check(packJson.value(QStringLiteral("clientVersion")).toString() == QStringLiteral("1.99.145") &&
                          !packJson.contains(QStringLiteral("inheritsFrom")) &&
                          !packJson.contains(QStringLiteral("jar")),
                      "AA18 整合包实例 JSON 扁平完整（含 clientVersion，无 inheritsFrom/jar）");
                const auto installed = ModpackImport::Origin::fromJson(
                    vm->versionMeta(kPackInstanceId).value(QStringLiteral("modpack")).toObject());
                check(installed.toJson() == selected.toJson(),
                      "AA18 一键导入排队后仍按选定项目、版本和发行文件写入整合包标记");
            }

            if (OverlayHost *overlay = window.ui()->overlay()) {
                while (overlay->isOpen()) overlay->closeOverlay();
            }
            vm->setVersionManifestUrlOverride(QString());
            vm->setUseMirror(prevMirror);
            QApplication::processEvents();
            QDir(versionsDir.filePath(kPackInstanceId)).removeRecursively();
            QDir(versionsDir.filePath(QStringLiteral("1.99.145"))).removeRecursively();
            window.refreshInstalledVersionsForTest();
            QApplication::processEvents();
        }
    }
    {
        // ---- #150 整合包安装完成后点「查看实例」：跳到新装实例的实例概览页 ----
        const QString kImportedId = QStringLiteral("i150-atm9-pack");
        const QString kDisplayName = QStringLiteral("All the Mods 9 - Test");
        versionsDir.mkpath(kImportedId);
        writeFileAt(versionsDir.filePath(kImportedId + QLatin1Char('/') + kImportedId + QStringLiteral(".jar")),
                    QByteArrayLiteral("stub"));
        writeFileAt(versionsDir.filePath(kImportedId + QLatin1Char('/') + kImportedId + QStringLiteral(".json")),
                    QByteArrayLiteral("{\"id\":\"i150-atm9-pack\",\"type\":\"release\"}"));
        writeFileAt(versionsDir.filePath(kImportedId + QStringLiteral("/wtfml.meta")),
                    QByteArrayLiteral("{\"name\":\"All the Mods 9 - Test\",\"realVersion\":\"1.20.1\","
                                      "\"loaderName\":\"Forge\",\"loaderVersion\":\"47.3.0\"}"));

        QTabWidget *tabs = window.ui()->getTabWidget();
        OverlayHost *overlay = window.ui()->overlay();
        QDialog underPage(&window);
        if (tabs != nullptr && overlay != nullptr) {
            tabs->setCurrentIndex(MainWindowUI::downloadTabIndex());
            overlay->showPage(&underPage, QStringLiteral("资源详情"), MainWindowUI::downloadTabIndex());
            QApplication::processEvents();
        }
        g_modalTitle.clear();
        answerNextPrompt(0);  // 点「查看实例」
        window.simulateModpackImportFinishedForTest(
            kImportedId,
            QStringLiteral("整合包「All the Mods 9」已安装为实例「All the Mods 9 - Test」。"));
        for (int i = 0; i < 6; ++i) {
            QApplication::processEvents();
        }

        check(g_modalTitle == QStringLiteral("整合包已安装"),
              "#150 安装完成弹出「整合包已安装」提示", g_modalTitle);
        check(tabs != nullptr && tabs->currentIndex() == MainWindowUI::instancesTabIndex(),
              "#150 点「查看实例」切到「实例」选项卡",
              tabs != nullptr ? QString::number(tabs->currentIndex()) : QStringLiteral("<null>"));
        QComboBox *combo = window.ui()->getInstalledVersionCombo();
        check(combo != nullptr && combo->currentData().toString() == kImportedId,
              "#150 点「查看实例」选中刚装好的新实例",
              combo != nullptr ? combo->currentData().toString() : QStringLiteral("<null>"));

        InstanceSettingsDialog *shownDialog = nullptr;
        for (auto *candidate : window.findChildren<InstanceSettingsDialog *>()) {
            if (candidate->isVisible()) {
                shownDialog = candidate;
                break;
            }
        }
        check(overlay != nullptr && overlay->pageOpen() && shownDialog != nullptr &&
                  shownDialog->currentPageKey() == InstanceSettingsDialog::overviewCategoryKey() &&
                  overlayHeading(overlay).contains(kDisplayName) && !underPage.isVisible(),
              "★ #150 点「查看实例」打开新装实例的实例概览页（并替换掉原下载详情覆盖页）",
              QStringLiteral("pageOpen=%1 dialog=%2 key=%3 heading=%4")
                  .arg(overlay != nullptr && overlay->pageOpen())
                  .arg(shownDialog != nullptr)
                  .arg(shownDialog != nullptr ? shownDialog->currentPageKey() : QStringLiteral("<null>"))
                  .arg(overlay != nullptr ? overlayHeading(overlay) : QStringLiteral("<null>")));

        if (overlay != nullptr) {
            while (overlay->isOpen()) {
                overlay->closeOverlay();
            }
        }
        QApplication::processEvents();
        QApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QDir(versionsDir.filePath(kImportedId)).removeRecursively();
        window.refreshInstalledVersionsForTest();
        QApplication::processEvents();
    }
    // ---- #197 / 424：补齐框里没有缺项时写明原因与下一步，不摆空列表 ----
    for (const bool withReason : {true, false}) {
        const QString id = QStringLiteral("i424-pack");
        versionsDir.mkpath(id);
        const QString reportPath = versionsDir.filePath(id + QStringLiteral("/wtfml.import-report.json"));
        writeFileAt(reportPath,
                    QByteArrayLiteral("{\"schemaVersion\":1,\"packName\":\"Pack424\",\"complete\":false,\"issues\":[],"
                                      "\"failureReason\":\"") +
                        (withReason ? QStringLiteral("资源索引 17 校验失败 <b>").toUtf8() : QByteArray()) +
                        QByteArrayLiteral("\"}"));
        QString body;
        QStringList buttons;
        QString failureNote;
        bool hasList = true;
        bool finishClicked = false;
        bool finishIsDefault = false;
        QTimer probe;
        QObject::connect(&probe, &QTimer::timeout, &window, [&] {
            InlineMessageBox *box = currentPrompt();
            if (box == nullptr) return;
            auto *title = box->findChild<QLabel *>(InlineMessageBox::titleLabelName());
            if (title == nullptr || !title->text().startsWith(QStringLiteral("补齐："))) return;  // 进度框自己会收
            if (finishClicked) {
                // 「完成安装」失败后回到同一个框，附注写着失败原因。
                if (auto *note = box->findChild<QLabel *>(InlineMessageBox::noteLabelName())) failureNote = note->text();
                probe.stop();
                clickPromptButton(1);
                return;
            }
            finishClicked = true;
            buttons.clear();
            hasList = box->findChild<QListWidget *>(InlineMessageBox::listName()) != nullptr;
            if (auto *label = box->findChild<QLabel *>(InlineMessageBox::textLabelName())) body = label->text();
            int count = 0;
            while (auto *button = box->findChild<QPushButton *>(InlineMessageBox::buttonName(count))) {
                buttons.append(button->text());
                ++count;
            }
            if (auto *finish = box->findChild<QPushButton *>(InlineMessageBox::buttonName(0)))
                finishIsDefault = finish->isDefault();
            clickPromptButton(0);
        });
        probe.start(20);
        QMetaObject::invokeMethod(&window, "importModpackFromFile", Qt::DirectConnection,
                                  Q_ARG(QString, reportPath), Q_ARG(QString, QString()));
        probe.stop();
        check(!hasList, "424 补齐框无缺项时不摆列表");
        check(buttons == QStringList{QStringLiteral("完成安装"), QStringLiteral("关闭")},
              "424 补齐框无缺项时只有「完成安装」「关闭」", buttons.join(QLatin1Char('/')));
        const QString reason = withReason ? QStringLiteral("原因：资源索引 17 校验失败 <b>")
                                          : QStringLiteral("原因：导入时未记录。");
        check(body.startsWith(QStringLiteral("没有需要补齐的文件，但安装尚未完成。")) && body.contains(reason) &&
                  body.contains(QStringLiteral("请使用原整合包重新导入，实例名称仍填「i424-pack」")),
              "424 补齐框无缺项时写明原因与重新导入", body);
        check(failureNote.contains(QStringLiteral("核对未通过，安装仍未完成。")) &&
                  !failureNote.contains(QStringLiteral("本次校验通过")),
              "424 点「完成安装」失败后框留在原地并写出结果", failureNote);
        check(finishIsDefault, "424 两颗按钮时默认按钮是「完成安装」");
        QDir(versionsDir.filePath(id)).removeRecursively();
        QApplication::processEvents();
    }
    // ---- AA20 Java 自动档不问、直接下载（#3）------------------------------------
    //
    // 12-03 实测：本机没有版本要的 Java，一键导入停在一句「需要 Java 环境」上，人不点，
    // 整条安装就那样等了八分钟。改法：Java 设置是**自动档**时不再问，直接下载，下载进度到来
    // 前先把「正在准备 Java N…」写进这条安装任务当前那一步；手动档（用户明确选过 java.exe）
    // 照旧问一句。
    //
    // 这一节不去真下 Java：装的是「本机没有、网上也没有」的 Java 99，然后在下载刚起步时
    // 把任务取消掉。取消位是产品自己接的那一条（任务中心按「取消」不该还在下几百 MB），
    // 所以这里量到的两件事仍然是产品行为：**有没有问**、**任务步骤里写了什么**。
    {
        auto *activity = window.findChild<ActivityCenterController *>();
        auto *imports = window.findChild<ImportController *>();
        check(activity != nullptr && imports != nullptr && windowJava != nullptr,
              "AA20 前提：任务账本 / 导入控制器 / 窗口里那份 Java 设置都找得到");
        QTemporaryDir packDir;
        const QByteArray manifestBytes = QByteArrayLiteral(R"({
            "formatVersion": 1,
            "game": "minecraft",
            "versionId": "1.0.0",
            "name": "自动档下载 Java 的假包",
            "dependencies": {"minecraft": "1.21.4", "neoforge": "21.1.72"},
            "files": [{"path": "mods/example.jar",
                       "hashes": {"sha1": "0000000000000000000000000000000000000000"},
                       "downloads": ["https://example.invalid/example.jar"],
                       "fileSize": 1234}]
        })");
        const QString manifestPath = packDir.filePath(QStringLiteral("modrinth.index.json"));
        const QString mrpackPath = packDir.filePath(QStringLiteral("java-auto.mrpack"));
        writeFileAt(manifestPath, manifestBytes);
        QString zipError;
        const bool zipped = ZipUtil::createZip(
            mrpackPath, {{QStringLiteral("modrinth.index.json"), manifestPath}}, &zipError);
        check(zipped, "AA20 前提：测试用 .mrpack 打出来了", zipError);

        // 「这个版本要 Java 99」：预先放一份版本 json（不清求远端），于是 installerJavaFor()
        // 必然挑不出够新的 Java —— 两条路的分岔就在这一格上。
        const QString kJava99Id = QStringLiteral("1.21.4");
        const QString javaJsonPath =
            versionsDir.filePath(kJava99Id + QLatin1Char('/') + kJava99Id + QStringLiteral(".json"));
        bool javaJsonExisted = false;
        if (!QFileInfo::exists(javaJsonPath)) {
            writeFileAt(javaJsonPath,
                        QByteArrayLiteral("{\"id\":\"1.21.4\",\"javaVersion\":{\"majorVersion\":99}}"));
        } else {
            // 沙盒里本来就有这一份（别的节留下的）：不动它，这一条也不跑。
            javaJsonExisted = true;
        }
        check(!javaJsonExisted, "AA20 前提：1.21.4 的版本 json 是这一节自己摆的（要 Java 99）",
              javaJsonPath);

        // 扫本地 Java 的最后一步是遍历 Program Files（最长 20 秒）。这一节点它到空目录，既
        // 不等它、也不受这台机器上装了什么的影响。跑完还回去。
        const QByteArray savedProgramFiles = qgetenv("ProgramFiles");
        const QByteArray savedProgramFilesX86 = qgetenv("ProgramFiles(x86)");
        const QByteArray savedProgramW6432 = qgetenv("ProgramW6432");
        QTemporaryDir emptyProgramFiles;
        qputenv("ProgramFiles", emptyProgramFiles.path().toUtf8());
        qputenv("ProgramFiles(x86)", emptyProgramFiles.path().toUtf8());
        qputenv("ProgramW6432", emptyProgramFiles.path().toUtf8());

        if (zipped && activity != nullptr && imports != nullptr && windowJava != nullptr) {
            const auto runOneClick = [&](const QString &instanceId, bool expectAuto,
                                         QStringList *notesOut, QStringList *promptsOut) {
                const bool autoMode = windowJava->autoSelectJava();
                check(autoMode == expectAuto,
                      expectAuto ? QStringLiteral("AA20 这一趟是「Java 自动」档")
                                 : QStringLiteral("AA20 这一趟是手动档"),
                      autoMode ? QStringLiteral("自动") : QStringLiteral("手动"));
                const Tasks::TaskId taskId = activity->begin(
                    Tasks::TaskKind::Import, QStringLiteral("安装整合包 %1").arg(instanceId),
                    instanceId, MainWindowViewData::modpackOneClickSteps());
                // 下载页那一趟走到这里时是「第 1 步在跑」（第 0 步已下载完），照它摆。
                activity->tasks()->setStepState(taskId, 0, Tasks::TaskStepState::Done);
                activity->tasks()->setStepState(taskId, 1, Tasks::TaskStepState::Running,
                                                QStringLiteral("整合包文件已下载，正在解析清单…"));
                const QMetaObject::Connection notesLink = QObject::connect(
                    activity->tasks(), &Tasks::TaskManager::taskChanged, &window,
                    [activity, taskId, notesOut](Tasks::TaskId changed) {
                        if (notesOut == nullptr || changed != taskId) return;
                        for (const auto &step : activity->tasks()->snapshot(taskId).steps) {
                            if (!step.note.isEmpty()) notesOut->append(step.note);
                        }
                    });
                // 真弹了框就点最后一颗（「取消」）并记下来 —— 修复被撤掉时这一发会弹框，
                // 不点的话整节挂在这儿（不是红，是不动了）。
                QTimer promptCloser;
                QObject::connect(&promptCloser, &QTimer::timeout, &window, [promptsOut] {
                    if (currentPrompt() == nullptr) return;
                    clickPromptButton(2);
                    if (promptsOut != nullptr) promptsOut->append(g_modalTitle);
                });
                promptCloser.start(20);
                // 下载刚起步就把任务取消：产品该停下来，这一节也不用等一个注定失败的下载。
                QTimer canceller;
                QObject::connect(&canceller, &QTimer::timeout, &window,
                                 [activity, taskId] { activity->tasks()->cancel(taskId); });
                canceller.start(50);
                g_modalTitle.clear();
                g_modalText.clear();
                const bool invoked = QMetaObject::invokeMethod(
                    &window, "importModpackOneClick", Qt::DirectConnection,
                    Q_ARG(QString, mrpackPath), Q_ARG(QString, instanceId),
                    Q_ARG(Tasks::TaskId, taskId));
                canceller.stop();
                promptCloser.stop();
                QObject::disconnect(notesLink);
                QApplication::processEvents();
                return invoked;
            };

            // ① 自动档：不弹「需要 Java 环境」，任务步骤里先写着正在准备 Java 99。
            {
                unpinGlobalJava();  // 「自动」那一档：用户没钉死路径
                QApplication::processEvents();
                QStringList notes;
                QStringList prompts;
                const int javaLogsBefore =
                    countOccurrences(messagesSnapshot(), QStringLiteral("正在下载 Java 99"));
                const bool invoked =
                    runOneClick(QStringLiteral("java-auto-dl"), true, &notes, &prompts);
                check(invoked, "AA20 自动档：一键导入接得上");
                check(!prompts.contains(QStringLiteral("需要 Java 环境")),
                      "AA20 自动档不再问「需要 Java 环境」", prompts.join(QLatin1Char('/')));
                check(!notes.isEmpty() &&
                          std::any_of(notes.cbegin(), notes.cend(), [](const QString &note) {
                              return note.contains(QStringLiteral("正在准备 Java 99"));
                          }),
                      "AA20 自动档把「正在准备 Java 99…」写进了这条安装任务的步骤",
                      notes.join(QLatin1Char('|')));
                check(countOccurrences(messagesSnapshot(), QStringLiteral("正在下载 Java 99")) >
                          javaLogsBefore,
                      "AA20 自动档日志里留下一句正在下载（用户翻日志时看得见）");
            }
            // ② 手动档：照旧问一句（用户明确选过 java.exe，要尊重这个选择）。
            {
                pinGlobalJava(QStringLiteral("C:/没有这个目录/java.exe"));
                QApplication::processEvents();
                QStringList notes;
                QStringList prompts;
                const bool invoked =
                    runOneClick(QStringLiteral("java-manual-dl"), false, &notes, &prompts);
                check(invoked, "AA20 手动档：一键导入接得上");
                check(prompts.contains(QStringLiteral("需要 Java 环境")),
                      "AA20 手动档仍然提示「需要 Java 环境」", prompts.join(QLatin1Char('/')));
                unpinGlobalJava();
            }
            QApplication::processEvents();
        }

        qputenv("ProgramFiles", savedProgramFiles);
        qputenv("ProgramFiles(x86)", savedProgramFilesX86);
        qputenv("ProgramW6432", savedProgramW6432);
        if (!javaJsonExisted) {
            QDir(versionsDir.filePath(kJava99Id)).removeRecursively();
        }
        QApplication::processEvents();
    }
    // ---- AA21 导入收尾：完成文字用玩家起的名字、覆盖文件只写日志、平台 logo 优先 -------
    //
    // 三件事一起量，走的是**同一次真导入**（本地原版清单 + 本地文件地址，一个外网包都不发）：
    // - #8 完成那一句要写「整合包「ATM10」已安装为实例「ATM10」。」，不再拼
    //   「名称-版本-加载器」（`ATM10-1.99.147`）—— 实例列表、确认卡上写的都是那个名字；
    // - #9 「（已解压 N 个覆盖文件）」不进完成弹窗，数量写进日志；
    // - #13 下载页那条路传下来的项目 logo（`coverCacheId`）优先于包里那张 `icon.png`；
    //   没有这个键（本地 zip 导入）时仍用包里的图。
    {
        auto *vm = window.findChild<VersionManager *>();
        auto *imports = window.findChild<ImportController *>();
        check(vm != nullptr && imports != nullptr,
              "AA21 前提：VersionManager / ImportController 都找得到");
        QTemporaryDir packDir;
        const QString root = packDir.path();
        const QByteArray clientBytes = QByteArrayLiteral("atm10-client");
        const QByteArray modBytes = QByteArrayLiteral("atm10-mod");
        const QByteArray overrideBytes = QByteArrayLiteral("[atm10]\nkey=value\n");
        const auto sha1Hex = [](const QByteArray &bytes) {
            return QString::fromLatin1(
                QCryptographicHash::hash(bytes, QCryptographicHash::Sha1).toHex());
        };
        writeFileAt(root + QStringLiteral("/client.bin"), clientBytes);
        writeFileAt(root + QStringLiteral("/mod.bin"), modBytes);
        writeFileAt(root + QStringLiteral("/atm10.toml"), overrideBytes);
        // 包里那张图标是**蓝色**，平台 logo 那张是**红色**：一眼分得出用的是哪一张。
        QImage packIcon(16, 16, QImage::Format_ARGB32);
        packIcon.fill(Qt::blue);
        const QString packIconPath = root + QStringLiteral("/icon.png");
        const bool packIconSaved = packIcon.save(packIconPath, "PNG");
        QImage platformLogo(16, 16, QImage::Format_ARGB32);
        platformLogo.fill(Qt::red);
        const QString platformLogoPath = root + QStringLiteral("/platform-logo.png");
        const bool platformLogoSaved = platformLogo.save(platformLogoPath, "PNG");

        const QString baseUrl = QUrl::fromLocalFile(root + QStringLiteral("/base.json")).toString();
        const QString clientUrl = QUrl::fromLocalFile(root + QStringLiteral("/client.bin")).toString();
        const QString modUrl = QUrl::fromLocalFile(root + QStringLiteral("/mod.bin")).toString();
        const QJsonObject baseJson{
            {QStringLiteral("id"), QStringLiteral("1.99.147")},
            {QStringLiteral("type"), QStringLiteral("release")},
            {QStringLiteral("mainClass"), QStringLiteral("net.minecraft.client.main.Main")},
            {QStringLiteral("libraries"), QJsonArray{}},
            {QStringLiteral("downloads"),
             QJsonObject{{QStringLiteral("client"),
                          QJsonObject{{QStringLiteral("url"), clientUrl},
                                      {QStringLiteral("sha1"), sha1Hex(clientBytes)},
                                      {QStringLiteral("size"), clientBytes.size()}}}}}};
        writeFileAt(root + QStringLiteral("/base.json"), QJsonDocument(baseJson).toJson());
        const QString indexPath = root + QStringLiteral("/index.json");
        writeFileAt(indexPath,
                    QJsonDocument(QJsonObject{
                                      {QStringLiteral("versions"),
                                       QJsonArray{QJsonObject{{QStringLiteral("id"), QStringLiteral("1.99.147")},
                                                              {QStringLiteral("type"), QStringLiteral("release")},
                                                              {QStringLiteral("url"), baseUrl}}}}})
                        .toJson());
        const QByteArray manifestBytes = QByteArrayLiteral(R"({
            "formatVersion": 1,
            "game": "minecraft",
            "versionId": "8.6",
            "name": "ATM10",
            "dependencies": {"minecraft": "1.99.147"},
            "files": [{"path": "mods/atm10.jar",
                       "hashes": {"sha1": "__SHA1__"},
                       "downloads": ["__URL__"],
                       "fileSize": __SIZE__}]
        })")
                                          .replace("__SHA1__", sha1Hex(modBytes).toUtf8())
                                          .replace("__URL__", modUrl.toUtf8())
                                          .replace("__SIZE__", QByteArray::number(modBytes.size()));
        const QString manifestPath = root + QStringLiteral("/modrinth.index.json");
        writeFileAt(manifestPath, manifestBytes);
        const QString mrpackPath = root + QStringLiteral("/atm10.mrpack");
        QString zipErr;
        const bool zipped = packIconSaved && platformLogoSaved &&
                            ZipUtil::createZip(mrpackPath,
                                               {{QStringLiteral("modrinth.index.json"), manifestPath},
                                                {QStringLiteral("overrides/config/atm10.toml"),
                                                 root + QStringLiteral("/atm10.toml")},
                                                {QStringLiteral("overrides/icon.png"), packIconPath}},
                                               &zipErr);
        check(zipped, "AA21 前提：带覆盖文件和包内图标的 .mrpack 打出来了", zipErr);

        const QString platformCoverId = QStringLiteral("AAatm10A");
        const QString platformCoverPath = ResourceStore::iconCachePath(platformCoverId);
        const bool logoCached =
            zipped && !platformCoverPath.isEmpty() &&
            QDir().mkpath(QFileInfo(platformCoverPath).absolutePath()) &&
            QFile::copy(platformLogoPath, platformCoverPath);
        check(logoCached, "AA21 前提：平台 logo 的缓存图摆好了", platformCoverPath);

        const bool prevMirror = vm != nullptr && vm->downloads()->useMirror();
        if (vm != nullptr) {
            vm->setUseMirror(false);
            vm->setVersionManifestUrlOverride(QUrl::fromLocalFile(indexPath).toString());
            bool manifestReady = false;
            QEventLoop manifestLoop;
            const auto manifestConn = QObject::connect(
                vm, &VersionManager::versionsFetched, &manifestLoop,
                [&](const QStringList &versions) {
                    if (versions.contains(QStringLiteral("1.99.147"))) manifestReady = true;
                    manifestLoop.quit();
                });
            QTimer::singleShot(3000, &manifestLoop, &QEventLoop::quit);
            vm->fetchAvailableVersions();
            manifestLoop.exec();
            QObject::disconnect(manifestConn);
            check(manifestReady, "AA21 前提：本地原版清单 1.99.147 已载入");
        }

        // 同一份包装两次：第一次带平台 logo 的钥匙，第二次不带（= 本地 zip 导入那条路）。
        //
        // NOTE: 装完那一刻产品会弹一张**模态**的「整合包已安装」（`InlineMessage::ask`，
        // 查看实例 / 立即启动 / 确定），它开在导入自己的事件循环里。没人点就一直等 ——
        // 所以每一趟都排一个答框的定时器，点最后一颗（「确定」）并记下标题。
        const auto runImport = [&](const QString &instanceId, const QString &coverCacheId,
                                   QString *messageOut, QStringList *promptsOut) {
            if (vm == nullptr || imports == nullptr) return false;
            bool done = false, ok = false;
            QString message;
            const QMetaObject::Connection finishConn = QObject::connect(
                vm, &VersionManager::versionDownloadFinished, &window,
                [&](const QString &id, bool success, const QString &text) {
                    if (id != instanceId) return;
                    done = true;
                    ok = success;
                    message = text;
                });
            if (QFileInfo::exists(AppPaths::versionDir(instanceId))) {
                QDir(AppPaths::versionDir(instanceId)).removeRecursively();
            }
            QTimer promptCloser;
            QObject::connect(&promptCloser, &QTimer::timeout, &window, [promptsOut] {
                InlineMessageBox *box = currentPrompt();
                if (box == nullptr) return;
                int last = 0;
                while (box->findChild<QPushButton *>(InlineMessageBox::buttonName(last + 1)) != nullptr) {
                    ++last;
                }
                clickPromptButton(last);
                if (promptsOut != nullptr) promptsOut->append(g_modalTitle);
            });
            promptCloser.start(20);
            imports->importModpackOneClick(mrpackPath, instanceId, Tasks::invalidTaskId(), true,
                                           coverCacheId, QString());
            const bool settled = pumpUntil([&] { return done; }, 20000);
            promptCloser.stop();
            QObject::disconnect(finishConn);
            QApplication::processEvents();
            if (messageOut != nullptr) *messageOut = message;
            return settled && ok;
        };

        if (zipped && logoCached && vm != nullptr && imports != nullptr) {
            QString message;
            QStringList prompts;
            const bool imported = runImport(QStringLiteral("ATM10"), platformCoverId, &message, &prompts);
            check(imported, "AA21 前提：带平台 logo 的一次导入成功", message);
            check(prompts.contains(QStringLiteral("整合包已安装")),
                  "AA21 前提：装完弹出「整合包已安装」", prompts.join(QLatin1Char('/')));
            // #8 完成文字用玩家起的名字
            check(message.contains(QStringLiteral("实例「ATM10」")),
                  "#8 完成文字写「整合包「ATM10」已安装为实例「ATM10」。」", message);
            check(!message.contains(QStringLiteral("ATM10-1.99.147")),
                  "#8 完成文字不再拼「名称-版本-加载器」", message);
            // #9 「已解压」不进完成弹窗，数量写进日志
            check(!message.contains(QStringLiteral("覆盖文件")),
                  "#9 完成文字里没有「（已解压 N 个覆盖文件）」", message);
            // 这一条要和旧写法分得开：旧文案「（已解压 N 个覆盖文件）」挂在完成那一句后面，
            // 而完成那一句本身也会进日志 —— 只数「已解压」几个字，撤掉修复照样绿。所以认的是
            // **新写的那一整句**（句号结尾、不带括号）。
            check(countOccurrences(messagesSnapshot(), QStringLiteral("已解压 1 个覆盖文件。")) > 0,
                  "#9 解压了几个覆盖文件写进了日志",
                  QString::number(countOccurrences(messagesSnapshot(), QStringLiteral("已解压"))));
            // #13 平台 logo 优先
            const QImage installed(InstanceFiles::modpackCoverPath(QStringLiteral("ATM10")));
            check(!installed.isNull() && installed.pixelColor(8, 8) == Qt::red,
                  "#13 下载页那条路装出来的图标用平台 logo（不是包里那张蓝色 icon.png）",
                  installed.isNull() ? QStringLiteral("<没有图标>")
                                     : installed.pixelColor(8, 8).name());
            // #6 报告里那一格：Modrinth 清单没有建议内存 → 0（有值的那一档在 core 里钉）
            check(ModpackImport::readRecommendedMemoryMb(AppPaths::versionDir(QStringLiteral("ATM10"))) == 0,
                  "#6 Modrinth 包的导入报告里没有建议内存（0 = 不提示）");

            // 收掉「整合包已安装」那张完成提示：它还开着的话，第二次导入会被排进"等提示关掉"
            // 那一队，永远不会开始。
            if (OverlayHost *overlay = window.ui()->overlay()) {
                while (overlay->isOpen()) overlay->closeOverlay();
            }
            QApplication::processEvents();

            QString localMessage;
            QStringList localPrompts;
            const bool localImported =
                runImport(QStringLiteral("ATM10-本地"), QString(), &localMessage, &localPrompts);
            check(localImported, "AA21 前提：不带平台 logo 的一次导入成功", localMessage);
            const QImage localCover(InstanceFiles::modpackCoverPath(QStringLiteral("ATM10-本地")));
            check(!localCover.isNull() && localCover.pixelColor(8, 8) == Qt::blue,
                  "#13 没有平台 logo 时仍用包里的 icon.png（本地 zip 那条路不变）",
                  localCover.isNull() ? QStringLiteral("<没有图标>")
                                      : localCover.pixelColor(8, 8).name());
        }

        if (OverlayHost *overlay = window.ui()->overlay()) {
            while (overlay->isOpen()) overlay->closeOverlay();
        }
        if (vm != nullptr) {
            vm->setVersionManifestUrlOverride(QString());
            vm->setUseMirror(prevMirror);
        }
        QFile::remove(platformCoverPath);
        QFile::remove(platformCoverPath + QStringLiteral(".meta"));
        QApplication::processEvents();
        QDir(versionsDir.filePath(QStringLiteral("ATM10"))).removeRecursively();
        QDir(versionsDir.filePath(QStringLiteral("ATM10-本地"))).removeRecursively();
        QDir(versionsDir.filePath(QStringLiteral("1.99.147"))).removeRecursively();
        window.refreshInstalledVersionsForTest();
        QApplication::processEvents();
    }
    return 0;
}


