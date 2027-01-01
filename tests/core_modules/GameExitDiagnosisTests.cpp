#include "Support.hpp"

void runGameExitDiagnosisTests() {
    section("ZP1. 退出码写成一句人话（认不出的原样写，不编）");
    check(GameExitDiagnosis::exitDescription(-1073741819)
              == QStringLiteral("0xC0000005（内存访问冲突）"),
          "★ ZP1 访问冲突那几个字是认出来的",
          GameExitDiagnosis::exitDescription(-1073741819));
    check(GameExitDiagnosis::exitDescription(-1073740940)
              == QStringLiteral("0xC0000374（堆损坏）"),
          "ZP1 堆损坏");
    check(GameExitDiagnosis::exitDescription(-1073741515)
              == QStringLiteral("0xC0000135（缺少系统 DLL）"),
          "ZP1 缺 DLL");
    // 十六进制那一截是**由那个已知的码算出来的**（同一件事不写两遍）：`0xC0000006` 是
    // 分页失败，而它的十进制是 -1073741818 —— 差一个数就会指到"访问冲突"上去。
    check(GameExitDiagnosis::exitDescription(-1073741818)
              == QStringLiteral("0xC0000006（内存分页失败）"),
          "★ ZP1 名字和十六进制对得上（不另抄一张表）");
    // 认不出来的**不编**：编一个像样的名字比不写更糟 —— 用户会拿着一个错的名字去搜。
    check(GameExitDiagnosis::exitDescription(1) == QStringLiteral("1"), "★ ZP1 认不出的照原样写");
    check(GameExitDiagnosis::exitDescription(0) == QStringLiteral("0"), "ZP1 零也是原样");

    section("ZP2. 哪些退出算「异常」");
    check(!GameExitDiagnosis::isAbnormal(0, false), "★ ZP2 以 0 正常退出的不算异常");
    check(GameExitDiagnosis::isAbnormal(0, true),
          "★ ZP2 崩了但码正好是 0 **也算**（那种 0 什么都不能证明）");
    check(GameExitDiagnosis::isAbnormal(1, false), "ZP2 非 0 退出码算");
    check(GameExitDiagnosis::isAbnormal(-1073741819, false), "ZP2 负的退出码算");
    // 两个重载必须是同一条判据（上面那个调的就是下面这个）。
    GameExitDiagnosis::Facts abnormalFacts;
    abnormalFacts.exitCode = 7;
    check(GameExitDiagnosis::isAbnormal(abnormalFacts)
              == GameExitDiagnosis::isAbnormal(7, false),
          "★ ZP2 两个重载说的是同一条规则");

    // #151：退出码 0，但本次有加载失败 / 缺前置 / 新崩溃报告特征 → 判为异常；只有旧崩溃报告 → 判为正常。
    GameExitDiagnosis::Facts modFailZero;
    modFailZero.exitCode = 0;
    modFailZero.crashed = false;
    modFailZero.sawModLoadingFailure = true;
    check(GameExitDiagnosis::isAbnormal(modFailZero),
          "★ ZP2 退出码 0 但日志有模组加载失败特征 → 判为异常");

    GameExitDiagnosis::Facts missingDepZero;
    missingDepZero.exitCode = 0;
    missingDepZero.crashed = false;
    missingDepZero.sawMissingDependency = true;
    check(GameExitDiagnosis::isAbnormal(missingDepZero),
          "★ ZP2 退出码 0 但日志有缺前置特征 → 判为异常");

    QTemporaryDir crashDirTemp;
    check(crashDirTemp.isValid(), "ZP2 临时崩溃目录建出来了");
    if (crashDirTemp.isValid()) {
        const QString crashDir = crashDirTemp.path();
        const qint64 startedAtMs = QDateTime::currentMSecsSinceEpoch();
        const QString oldReportPath =
            crashDir + QStringLiteral("/crash-2020-01-01_00.00.00-client.txt");
        QFile oldFile(oldReportPath);
        check(oldFile.open(QIODevice::WriteOnly), "ZP2 写出旧崩溃报告夹具");
        if (oldFile.isOpen()) {
            oldFile.write("---- Minecraft Crash Report ----\n");
            oldFile.setFileTime(QDateTime::fromMSecsSinceEpoch(startedAtMs - 60000),
                                QFileDevice::FileModificationTime);
            oldFile.close();
        }
        check(!GameExitDiagnosis::hasNewCrashReport({crashDir}, 0),
              "★ ZP2 没有本次启动时刻时不认历史崩溃报告");
        check(!GameExitDiagnosis::hasNewCrashReport({crashDir}, startedAtMs),
              "★ ZP2 只有早于本次启动的旧崩溃报告 → 不算新生成");
        GameExitDiagnosis::Facts oldOnlyFacts;
        oldOnlyFacts.exitCode = 0;
        oldOnlyFacts.crashed = false;
        oldOnlyFacts.sawCrashReport =
            GameExitDiagnosis::hasNewCrashReport({crashDir}, startedAtMs);
        check(!GameExitDiagnosis::isAbnormal(oldOnlyFacts),
              "★ ZP2 退出码 0 且只有旧崩溃报告 → 判为正常退出");

        const QString newReportPath =
            crashDir + QStringLiteral("/crash-2026-11-27_00.00.00-client.txt");
        QFile newFile(newReportPath);
        check(newFile.open(QIODevice::WriteOnly), "ZP2 写出新崩溃报告夹具");
        if (newFile.isOpen()) {
            newFile.write("---- Minecraft Crash Report ----\n");
            newFile.setFileTime(QDateTime::fromMSecsSinceEpoch(startedAtMs + 1000),
                                QFileDevice::FileModificationTime);
            newFile.close();
        }
        check(GameExitDiagnosis::hasNewCrashReport({crashDir}, startedAtMs),
              "★ ZP2 本次启动之后新生成的崩溃报告认得出");
        GameExitDiagnosis::Facts newReportFacts;
        newReportFacts.exitCode = 0;
        newReportFacts.crashed = false;
        newReportFacts.sawCrashReport =
            GameExitDiagnosis::hasNewCrashReport({crashDir}, startedAtMs);
        check(GameExitDiagnosis::isAbnormal(newReportFacts),
              "★ ZP2 退出码 0 但本次生成了新崩溃报告 → 判为异常");
    }

    section("ZP3. 一句概括");
    GameExitDiagnosis::Facts facts;
    facts.instanceName = QStringLiteral("我的整合包");
    facts.instanceId = QStringLiteral("1.20.1-forge");
    facts.crashed = true;
    facts.exitCode = -1073741819;
    check(GameExitDiagnosis::summary(facts)
              == QStringLiteral("「我的整合包」崩溃退出（0xC0000005（内存访问冲突））。"),
          "★ ZP3 崩溃那一档说的是「崩溃退出」",
          GameExitDiagnosis::summary(facts));
    facts.crashed = false;
    facts.exitCode = 3;
    check(GameExitDiagnosis::summary(facts) == QStringLiteral("「我的整合包」以非 0 退出码结束（3）。"),
          "★ ZP3 非崩溃那一档说的是「以非 0 退出码结束」",
          GameExitDiagnosis::summary(facts));
    // 名字空着时不留一个空引号（那种「「」以非 0 退出码结束」看着像坏了）。
    GameExitDiagnosis::Facts noName;
    noName.instanceId = QStringLiteral("1.20.1-forge");
    noName.exitCode = 3;
    check(GameExitDiagnosis::summary(noName)
              == QStringLiteral("「1.20.1-forge」以非 0 退出码结束（3）。"),
          "ZP3 显示名空着时用实例 id 顶上");
    noName.instanceId.clear();
    check(GameExitDiagnosis::summary(noName) == QStringLiteral("游戏以非 0 退出码结束（3）。"),
          "★ ZP3 两个名字都没有时不留空引号", GameExitDiagnosis::summary(noName));
    GameExitDiagnosis::Facts modFailSummary;
    modFailSummary.instanceName = QStringLiteral("我的整合包");
    modFailSummary.exitCode = 0;
    modFailSummary.sawModLoadingFailure = true;
    check(GameExitDiagnosis::summary(modFailSummary)
              == QStringLiteral("「我的整合包」模组加载失败并退出（退出码 0）。"),
          "★ ZP3 退出码 0 的模组加载失败不说成「非 0 退出码」",
          GameExitDiagnosis::summary(modFailSummary));

    section("ZP4. 日志里那几句话认得出来");
    check(GameExitDiagnosis::logShowsOutOfMemory(
              QStringLiteral("[21:03:11] [Render thread/ERROR] java.lang.OutOfMemoryError: Java heap space")),
          "ZP4 OutOfMemoryError");
    check(!GameExitDiagnosis::logShowsOutOfMemory(QStringLiteral("一切正常")),
          "ZP4 没有就是没有");
    check(!GameExitDiagnosis::logShowsOutOfMemory(QString()), "ZP4 空串不当成有");
    // 三个加载器各自那句原文；大小写不敏感（有的加载器把整行大写）。
    check(GameExitDiagnosis::logShowsMissingDependency(
              QStringLiteral("Missing or unsupported mandatory dependencies:\n\tMod ID: x")),
          "ZP4 NeoForge / Forge 那句");
    check(GameExitDiagnosis::logShowsMissingDependency(
              QStringLiteral("MISSING OR UNSUPPORTED MANDATORY DEPENDENCIES:")),
          "ZP4 大写也认");
    check(GameExitDiagnosis::logShowsMissingDependency(
              QStringLiteral("Mod 'a' requires any version of mod 'b', which is missing!")),
          "ZP4 Fabric 那句");
    check(!GameExitDiagnosis::logShowsMissingDependency(QStringLiteral("Mod requires any version of fabric-api, installed 0.85")),
          "ZP4 只列出版本要求不等于缺前置");
    check(!GameExitDiagnosis::logShowsMissingDependency(QStringLiteral("Loaded 42 mods")),
          "★ ZP4 没说不许猜（认的是加载器自己那句原文，不是我们按清单猜）");
    check(GameExitDiagnosis::logShowsModLoadingFailure(
              QStringLiteral("net.minecraftforge.fml.ModLoadingException: Mod foo failed to load")),
          "ZP4 Forge ModLoadingException");
    check(GameExitDiagnosis::logShowsModLoadingFailure(
              QStringLiteral("net.neoforged.fml.ModLoadingException: Mod bar has issues")),
          "ZP4 NeoForge ModLoadingException");
    check(GameExitDiagnosis::logShowsModLoadingFailure(
              QStringLiteral("java.lang.Exception: Mod Loading has failed")),
          "ZP4 Forge/NeoForge Mod loading has failed");
    check(GameExitDiagnosis::logShowsModLoadingFailure(
              QStringLiteral("Failed to complete lifecycle event LOAD_REGISTRIES, 1 errors found")),
          "ZP4 Forge Failed to complete lifecycle event");
    check(GameExitDiagnosis::logShowsModLoadingFailure(
              QStringLiteral("net.fabricmc.loader.impl.discovery.ModResolutionException: Incompatible mod set")),
          "ZP4 Fabric ModResolutionException");
    check(!GameExitDiagnosis::logShowsModLoadingFailure(QStringLiteral("[Render thread/INFO]: Loaded 42 mods")),
          "ZP4 正常启动日志不误判为模组加载失败");
    check(GameExitDiagnosis::logShowsCrashReport(
              QStringLiteral("---- Minecraft Crash Report ----\n// Who set us up the TNT?")),
          "ZP4 日志里的崩溃报告头");
    check(GameExitDiagnosis::logShowsCrashReport(
              QStringLiteral("#@!@# Game crashed! Crash report saved to: #@!@# C:/mc/crash.txt")),
          "ZP4 标准 Game crashed 提示");
    check(!GameExitDiagnosis::logShowsCrashReport(QStringLiteral("[Render thread/INFO]: Stopping!")),
          "ZP4 正常退出日志不误判为崩溃报告");

    section("ZP5. 提示那张表：每一条都指着某个字段");
    // ---------------------------------------------------------------------
    // 这一节的底：**"这一趟收到了游戏的输出"**。⑧那一条（没收到输出）在 `logCaptured`
    // 为假时**必然**多说一句，而下面绝大多数判据要量的是别的规则 —— 所以先把它摆成"收到了"，
    // 想验⑧的那两处再单独翻过去（见 ZP5 ⑦/⑧）。
    GameExitDiagnosis::Facts base;
    base.logCaptured = true;

    // ① Java 版本对不上 —— **两个数都非 0 才说话**：只拿到一个的时候分不出"对得上"和
    // "没测出来"，那时候说"版本不匹配"就是猜。
    GameExitDiagnosis::Facts javaMismatch = base;
    javaMismatch.requiredJavaMajor = 21;
    javaMismatch.usedJavaMajor = 17;
    javaMismatch.javaPath = QStringLiteral("D:/Java/jdk17/bin/java.exe");
    const QStringList javaHints = GameExitDiagnosis::hints(javaMismatch);
    check(javaHints.size() == 1 && javaHints.first().contains(QStringLiteral("要求 Java 21"))
              && javaHints.first().contains(QStringLiteral("实际使用的是 Java 17"))
              && javaHints.first().contains(QStringLiteral("D:/Java/jdk17/bin/java.exe")),
          "★ ZP5 ①Java 对不上（两个数都有时说得出来）",
          javaHints.join(QStringLiteral(" | ")));
    GameExitDiagnosis::Facts onlyRequired = javaMismatch;
    onlyRequired.usedJavaMajor = 0;   // 实际用的那个没读出来
    onlyRequired.javaPath.clear();
    check(GameExitDiagnosis::hints(onlyRequired).isEmpty(),
          "★ ZP5 ①只拿到「要什么」时**闭嘴**（那正是猜）");
    GameExitDiagnosis::Facts sameMajor = javaMismatch;
    sameMajor.usedJavaMajor = 21;
    check(GameExitDiagnosis::hints(sameMajor).isEmpty(), "ZP5 ①对得上时也不说话");

    // ② 内存：**超过物理内存**和**接近打满**分开说（前者一定分不到，后者抢起来才不够）。
    GameExitDiagnosis::Facts overMemory = base;
    overMemory.xmxMb = 65536;
    overMemory.totalMemoryMb = 32768;
    const QStringList overHints = GameExitDiagnosis::hints(overMemory);
    check(overHints.size() == 1 && overHints.first().contains(QStringLiteral("65536"))
              && overHints.first().contains(QStringLiteral("设备总内存为 32768 MB")),
          "★ ZP5 ②要的比机器有的还多 ⇒ 一定分不到",
          overHints.join(QStringLiteral(" | ")));
    GameExitDiagnosis::Facts nearMemory = base;
    nearMemory.xmxMb = 28672;   // 32768 的 7/8
    nearMemory.totalMemoryMb = 32768;
    const QStringList nearHints = GameExitDiagnosis::hints(nearMemory);
    check(nearHints.size() == 1 && nearHints.first().contains(QStringLiteral("四分之三")),
          "ZP5 ②占了四分之三以上 ⇒ 另一句（口风不一样）",
          nearHints.join(QStringLiteral(" | ")));
    // 边界：判据是 `xmx * 4 > 总内存 * 3`，所以**正好四分之三不算**"以上"（那一侧是开的）。
    // 24576 / 32768 正好是四分之三 —— 这一档一个字都不该说。
    GameExitDiagnosis::Facts exactlyThreeQuarters = base;
    exactlyThreeQuarters.xmxMb = 24576;
    exactlyThreeQuarters.totalMemoryMb = 32768;
    check(GameExitDiagnosis::hints(exactlyThreeQuarters).isEmpty(),
          "★ ZP5 ②正好四分之三 ⇒ 不算「以上」（边界是开的）");
    GameExitDiagnosis::Facts smallMemory = base;
    smallMemory.xmxMb = 4096;
    smallMemory.totalMemoryMb = 32768;
    check(GameExitDiagnosis::hints(smallMemory).isEmpty(), "ZP5 ②分得很少时不说内存");

    // ③ 日志里那句 OutOfMemoryError —— 比"看着悬"那条更硬（JVM 自己说了）。
    GameExitDiagnosis::Facts oom;
    oom.sawOutOfMemory = true;
    oom.logCaptured = true;
    check(GameExitDiagnosis::hints(oom).size() == 1
              && GameExitDiagnosis::hints(oom).first().contains(QStringLiteral("OutOfMemoryError")),
          "★ ZP5 ③日志里写着 OutOfMemoryError");

    // ④ 缺前置：依据是**加载器自己打的那句**，所以**不报个数**（我们手上确实没有那个数）。
    GameExitDiagnosis::Facts missing;
    missing.sawMissingDependency = true;
    missing.logCaptured = true;
    const QStringList missingHints = GameExitDiagnosis::hints(missing);
    check(missingHints.size() == 1
              && missingHints.first().contains(QStringLiteral("缺少前置模组"))
              && missingHints.first().contains(QStringLiteral("模组页")),
          "★ ZP5 ④缺前置那一条指向模组页",
          missingHints.join(QStringLiteral(" | ")));
    check(!missingHints.first().contains(QStringLiteral("个"))
              || missingHints.first().contains(QStringLiteral("哪一个")),
          "ZP5 ④不编一个数出来");

    GameExitDiagnosis::Facts modFailHint;
    modFailHint.sawModLoadingFailure = true;
    modFailHint.logCaptured = true;
    const QStringList modFailHints = GameExitDiagnosis::hints(modFailHint);
    check(modFailHints.size() == 1 && modFailHints.first().contains(QStringLiteral("模组加载失败")),
          "★ ZP5 ④b 仅模组加载失败时给出对应提示", modFailHints.join(QStringLiteral(" | ")));

    GameExitDiagnosis::Facts crashRepHint;
    crashRepHint.sawCrashReport = true;
    crashRepHint.logCaptured = true;
    const QStringList crashRepHints = GameExitDiagnosis::hints(crashRepHint);
    check(crashRepHints.size() == 1 && crashRepHints.first().contains(QStringLiteral("crash-reports")),
          "★ ZP5 ④c 新生成崩溃报告时提示查看 crash-reports",
          crashRepHints.join(QStringLiteral(" | ")));

    // ⓪ 手动调试崩溃（F3+C）：日志里那句原文认得出，提示要说清"不是游戏/模组坏了"。
    check(GameExitDiagnosis::logShowsManualDebugCrash(
              QStringLiteral("java.lang.Throwable: Manually triggered debug crash")),
          "ZP5 ⓪ 日志里认得出 F3+C 的 manually triggered debug crash");
    GameExitDiagnosis::Facts manualDebug;
    manualDebug.crashed = true;
    manualDebug.exitCode = -1;
    manualDebug.sawManualDebugCrash = true;
    manualDebug.logCaptured = true;
    const QStringList manualHints = GameExitDiagnosis::hints(manualDebug);
    const auto ids = GameExitDiagnosis::missingDependencyIds(QStringLiteral(
        "Mod 'demo' requires version 1.2 or later of fabric-api, which is missing!\n"
        "Mod ID: 'test_lib', Requested by: 'demo', Expected range: '[1,)', Actual version: '[MISSING]'\n"
        "Mod ID: 'older', Requested by: 'demo', Expected range: '[2,)', Actual version: '1'\n"
        "requires any version of mod 'fabric-api', which is missing!\n"
        "requires any version of /home/user/token, which is missing!"));
    check(ids == QStringList{QStringLiteral("fabric-api"), QStringLiteral("test_lib")},
          "ZP5 只提取明确缺失的模组 ID，排除路径、重复和版本不匹配", ids.join(','));
    using GameExitDiagnosis::Recovery;
    auto failure = manualDebug;
    failure.sawOutOfMemory = true;
    check(GameExitDiagnosis::recoveryFor(failure) == Recovery::None &&
              GameExitDiagnosis::hints(failure) == manualHints, "ZP5 手动崩溃不建议改内存");
    failure.sawManualDebugCrash = false;
    check(GameExitDiagnosis::recoveryFor(failure) == Recovery::LaunchSettings, "ZP5 内存不足打开启动设置");
    failure.sawOutOfMemory = false;
    failure.sawModLoadingFailure = true;
    check(GameExitDiagnosis::recoveryFor(failure) == Recovery::History &&
              GameExitDiagnosis::recoveryFor(missing) == Recovery::Mods &&
              GameExitDiagnosis::recoveryFor({}) == Recovery::Diagnosis, "ZP5 区分模组加载、缺前置与原因未明");
    check(manualHints.size() == 1 && manualHints.first().contains(QStringLiteral("F3+C"))
              && manualHints.first().contains(QStringLiteral("不代表")),
          "★ ZP5 ⓪ 手动调试崩溃单独说清是玩家自己触发的",
          manualHints.join(QStringLiteral(" | ")));

    // ⑤ 崩的方式：同一句"坏内存"，**原版和装了加载器的口风不一样**。
    GameExitDiagnosis::Facts vanillaCrash;
    vanillaCrash.crashed = true;
    vanillaCrash.exitCode = -1073741819;
    vanillaCrash.logCaptured = true;
    const QStringList vanillaHints = GameExitDiagnosis::hints(vanillaCrash);
    check(vanillaHints.size() == 1
              && vanillaHints.first().contains(QStringLiteral("驱动")),
          "★ ZP5 ⑤原版崩在坏内存上 ⇒ 指向本机驱动/安全软件",
          vanillaHints.join(QStringLiteral(" | ")));
    GameExitDiagnosis::Facts moddedCrash = vanillaCrash;
    moddedCrash.loaderName = QStringLiteral("Fabric");
    const QStringList moddedHints = GameExitDiagnosis::hints(moddedCrash);
    check(moddedHints.size() == 1 && moddedHints.first().contains(QStringLiteral("模组"))
              && !moddedHints.first().contains(QStringLiteral("驱动")),
          "★ ZP5 ⑤装了加载器 ⇒ 指向模组/前置（不是驱动）",
          moddedHints.join(QStringLiteral(" | ")));

    // ⑥ 加载期就死了：不是"跑到一半崩了"，排查方向差很远（缺运行库 / 被安全软件拦了）。
    GameExitDiagnosis::Facts loadFailure;
    loadFailure.exitCode = -1073741515;
    loadFailure.logCaptured = true;
    const QStringList loadHints = GameExitDiagnosis::hints(loadFailure);
    check(loadHints.size() == 1 && loadHints.first().contains(QStringLiteral("加载阶段")),
          "★ ZP5 ⑥缺 DLL 那一档说的是「进程压根没起来」",
          loadHints.join(QStringLiteral(" | ")));

    // ⑦ 非崩溃、非 0、日志里一条错误都没有 ⇒ 最像"它就是自己退出的"。**只在确实拿到了
    // 日志的情况下说** —— 没开日志开关时"没有错误行"什么都不代表。
    GameExitDiagnosis::Facts quietExit;
    quietExit.exitCode = 1;
    quietExit.logCaptured = true;
    quietExit.errorLineCount = 0;
    const QStringList quietHints = GameExitDiagnosis::hints(quietExit);
    check(quietHints.size() == 1 && quietHints.first().contains(QStringLiteral("是否正常退出")),
          "★ ZP5 ⑦自己退出那一档", quietHints.join(QStringLiteral(" | ")));
    GameExitDiagnosis::Facts quietNoLog = quietExit;
    quietNoLog.logCaptured = false;
    check(GameExitDiagnosis::hints(quietNoLog).size() == 1
              && GameExitDiagnosis::hints(quietNoLog).first().contains(QStringLiteral("未生成日志")),
          "★ ZP5 ⑦没拿到日志时**不说**「自己退出」，改说「没收到输出」",
          GameExitDiagnosis::hints(quietNoLog).join(QStringLiteral(" | ")));

    // ⑧ 什么都没拿到 ⇒ **一个空表**（不是一句"可能有很多原因"）。
    GameExitDiagnosis::Facts nothing;
    nothing.crashed = true;
    nothing.exitCode = -1;   // 认不出来的码
    nothing.logCaptured = false;
    check(GameExitDiagnosis::hints(nothing).size() == 1
              && GameExitDiagnosis::hints(nothing).first().contains(QStringLiteral("未生成日志")),
          "ZP5 ⑧跑到这儿至少会有一句「没收到输出」");

    // 全都有的时候：条数 = 那几条都在，而且**不重复**。
    GameExitDiagnosis::Facts everything;
    everything.crashed = true;
    everything.exitCode = -1073741819;
    everything.requiredJavaMajor = 21;
    everything.usedJavaMajor = 8;
    everything.xmxMb = 65536;
    everything.totalMemoryMb = 16384;
    everything.loaderName = QStringLiteral("Forge");
    everything.logCaptured = true;
    everything.errorLineCount = 3;
    everything.sawOutOfMemory = true;
    everything.sawMissingDependency = true;
    const QStringList all = GameExitDiagnosis::hints(everything);
    check(all.size() == 5,
          "★ ZP5 全都凑齐时五条各说各的（Java / 内存 / OOM / 缺前置 / 崩的方式）",
          QString::number(all.size()));
    QSet<QString> unique;
    for (const QString &hint : all) {
        unique.insert(hint);
    }
    check(unique.size() == all.size(), "ZP5 一条都不重复");
    // 顺序稳定：同一个输入永远同一串话（验证工程和以后的界面都指着这一条）。
    check(GameExitDiagnosis::hints(everything) == all, "★ ZP5 同一份事实永远同一串话");
}

