/**
 * @file AgentDiagnosticProjectionTests.cpp
 * @brief 诊断字段白名单投影：允许字段保留、路径/账户/原始路径剔除、空结果不报成功。
 */

#include "Support.hpp"

#include "agent/AgentDiagnosticProjection.hpp"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QStringList>

namespace {

bool jsonContains(const QJsonObject &object, const QString &needle) {
    const QString text = QString::fromUtf8(QJsonDocument(object).toJson(QJsonDocument::Compact));
    return text.contains(needle);
}

QStringList allKeys(const QJsonObject &object) {
    QStringList keys = object.keys();
    for (auto it = object.begin(); it != object.end(); ++it) {
        if (it.value().isObject()) keys += allKeys(it.value().toObject());
    }
    return keys;
}

AgentDiagnosticProjection::InstanceFacts sampleFacts() {
    AgentDiagnosticProjection::InstanceFacts facts;
    facts.instanceId = QStringLiteral("1.20.1-Fabric");
    facts.instanceName = QStringLiteral("我的整合包");
    facts.minecraftVersion = QStringLiteral("1.20.1");
    facts.loaderName = QStringLiteral("Fabric");
    facts.loaderVersion = QStringLiteral("0.15.11");
    facts.requiredJavaMajor = 17;
    facts.usedJavaMajor = 21;
    facts.xmxMb = 4096;
    facts.xmsMb = 1024;
    facts.modCount = 42;
    facts.disabledModCount = 3;
    return facts;
}

}  // namespace

void runAgentDiagnosticProjectionTests() {
    // ---------- 启动诊断 ----------
    StartupDiagnosis::Report report;
    StartupDiagnosis::Finding problem;
    problem.severity = StartupDiagnosis::Severity::Problem;
    problem.title = QStringLiteral("没有指定 Java");
    problem.detail = QStringLiteral("读的是 D:\\mc\\java\\bin\\java.exe");
    problem.hint = QStringLiteral("在实例设置里选一个 Java 21");
    report.findings.append(problem);
    StartupDiagnosis::Finding warning;
    warning.severity = StartupDiagnosis::Severity::Warning;
    warning.title = QStringLiteral("Xmx 偏小");
    warning.detail = QStringLiteral("Xmx 1024 MB，模组 42 个");
    report.findings.append(warning);
    report.problems = 1;
    report.warnings = 1;

    QList<AgentDiagnosticProjection::Evidence> evidence;
    const QJsonObject startup =
        AgentDiagnosticProjection::startup(report, sampleFacts(), &evidence);
    check(AgentDiagnosticProjection::hasContent(startup), "投影：启动诊断有内容");
    check(startup.value(QStringLiteral("problems")).toInt() == 1, "投影：问题计数保留");
    check(startup.value(QStringLiteral("warnings")).toInt() == 1, "投影：提醒计数保留");
    const QJsonArray findings = startup.value(QStringLiteral("findings")).toArray();
    check(findings.size() == 2, "投影：两条发现都留下", QString::number(findings.size()));
    const QJsonObject first = findings.at(0).toObject();
    check(!first.contains(QStringLiteral("detail")), "投影：不把原始 detail 原文塞进发现项");
    check(!first.value(QStringLiteral("code")).toString().isEmpty(), "投影：每条发现带稳定 code");
    check(!jsonContains(startup, QStringLiteral("D:\\mc")), "投影：绝对路径不出现在启动诊断里");
    check(!jsonContains(startup, QStringLiteral("java.exe")), "投影：Java 可执行文件不出现在结果里");
    check(evidence.size() == 2, "投影：每条发现一条证据", QString::number(evidence.size()));
    check(evidence.constFirst().id == QStringLiteral("E1"), "投影：证据 id 从 E1 起");
    check(evidence.constFirst().excerpt.isEmpty(),
          "投影：带本机路径的 detail 整段不进入证据片段");
    check(!evidence.at(1).excerpt.isEmpty(), "投影：不含路径的 detail 保留成证据片段");

    // ---------- 崩溃诊断 ----------
    GameExitDiagnosis::Facts crash;
    crash.crashed = true;
    crash.exitCode = -1073741819;  // 0xC0000005
    crash.instanceId = QStringLiteral("1.20.1-Fabric");
    crash.instanceName = QStringLiteral("我的整合包");
    crash.requiredJavaMajor = 17;
    crash.usedJavaMajor = 8;
    crash.javaPath = QStringLiteral("C:/Program Files/Java/jre8/bin/java.exe");
    crash.xmxMb = 1024;
    crash.xmsMb = 512;
    crash.errorLineCount = 12;
    crash.sawOutOfMemory = true;
    crash.logCaptured = true;
    QStringList hints{QStringLiteral("实际用的 Java 8 低于要求的 17"),
                      QStringLiteral("看 C:\\Users\\张三\\AppData\\Local\\Temp\\hs_err.log")};
    QList<AgentDiagnosticProjection::Evidence> crashEvidence;
    const QJsonObject crashJson =
        AgentDiagnosticProjection::crash(crash, hints, sampleFacts(), &crashEvidence);
    check(crashJson.value(QStringLiteral("crashed")).toBool(), "投影：崩溃标记保留");
    check(crashJson.value(QStringLiteral("exitCode")).toInt() == -1073741819 &&
              crashJson.value(QStringLiteral("exitCodeKnown")).toBool(),
          "投影：退出码保留且标为已知");
    check(crashJson.value(QStringLiteral("sawOutOfMemory")).toBool(),
          "投影：OOM 事实保留");
    check(crashJson.value(QStringLiteral("requiredJavaMajor")).toInt() == 17,
          "投影：要求的 Java 主版本保留");
    check(crashJson.value(QStringLiteral("usedJavaMajor")).toInt() == 8,
          "投影：实际用的 Java 主版本保留");
    const QJsonArray keptHints = crashJson.value(QStringLiteral("hints")).toArray();
    check(keptHints.size() == 1, "投影：含本机路径的提示被丢掉", QString::number(keptHints.size()));
    check(!jsonContains(crashJson, QStringLiteral("Program Files")),
          "投影：Java 路径不出现");
    check(!jsonContains(crashJson, QStringLiteral("张三")), "投影：用户名不出现");
    check(crashEvidence.size() == 1, "投影：崩溃诊断带证据");
    {
        GameExitDiagnosis::Facts unknownExit = crash;
        unknownExit.exitCodeKnown = false;
        unknownExit.exitCode = 0;
        const QJsonObject unknownJson =
            AgentDiagnosticProjection::crash(unknownExit, {}, sampleFacts(), nullptr);
        check(!unknownJson.value(QStringLiteral("exitCodeKnown")).toBool() &&
                  unknownJson.value(QStringLiteral("exitText")).toString() != QStringLiteral("0") &&
                  GameExitDiagnosis::summary(unknownExit).contains(QStringLiteral("退出码未知")),
              "投影：退出码未知时不写成退出码 0",
              GameExitDiagnosis::summary(unknownExit));
    }

    // ---------- 完整性 ----------
    VersionIntegrity::Report integrity;
    integrity.checked = 3120;
    VersionIntegrity::Verdict missing;
    missing.status = VersionIntegrity::Status::Missing;
    missing.label = QStringLiteral("客户端 jar");
    missing.path = QStringLiteral("D:/mc/versions/x/x.jar");
    missing.group = VersionIntegrity::Group::ClientJar;
    integrity.problems.append(missing);
    QList<AgentDiagnosticProjection::Evidence> integrityEvidence;
    const QJsonObject integrityJson =
        AgentDiagnosticProjection::integrity(integrity, sampleFacts(), &integrityEvidence);
    check(integrityJson.value(QStringLiteral("checked")).toInt() == 3120,
          "投影：体检条数保留");
    check(integrityJson.value(QStringLiteral("missing")).toInt() == 1, "投影：缺失计数保留");
    check(!jsonContains(integrityJson, QStringLiteral("D:/mc")), "投影：体检结果不含绝对路径");
    check(integrityJson.value(QStringLiteral("groups")).toArray().size() == 4,
          "投影：四组都列出来");
    {
        VersionIntegrity::Report withProfile = integrity;
        withProfile.profile.ok = false;
        withProfile.profile.issues.append(
            {QStringLiteral("declaration_missing"),
             QStringLiteral("net.minecraft:client:1.20.1-20230612.114412:srg"),
             QStringLiteral("net/minecraft/client/1.20.1-20230612.114412/"
                            "client-1.20.1-20230612.114412-srg.jar")});
        const QJsonObject projected =
            AgentDiagnosticProjection::integrity(withProfile, sampleFacts(), nullptr);
        const QJsonObject profile = projected.value(QStringLiteral("profile")).toObject();
        check(!profile.value(QStringLiteral("ok")).toBool() &&
                  profile.value(QStringLiteral("issues")).toArray().size() == 1 &&
                  !jsonContains(projected, QStringLiteral("D:/mc")),
              "投影：integrity 带 profile 且不含绝对路径");
    }
    {
        // `profile.unknown=true` + `ok=true` = 这一趟**没核对**（Fabric / Quilt 推不出坐标）。
        // 不写这一句，模型会把「没核对」读成「档案没问题」。
        VersionIntegrity::Report unverified = integrity;
        unverified.profile.unknown = true;
        unverified.profile.ok = true;
        const QJsonObject projected =
            AgentDiagnosticProjection::integrity(unverified, sampleFacts(), nullptr);
        check(projected.contains(QStringLiteral("profileNote")),
              "投影：profile 未核对时给出 profileNote");
        VersionIntegrity::Report verified = integrity;
        const QJsonObject plain =
            AgentDiagnosticProjection::integrity(verified, sampleFacts(), nullptr);
        check(!plain.contains(QStringLiteral("profileNote")),
              "投影：核对过的 profile 不带 profileNote");
    }

    // ---------- 空结果 ----------
    StartupDiagnosis::Report empty;
    QList<AgentDiagnosticProjection::Evidence> emptyEvidence;
    const QJsonObject emptyJson =
        AgentDiagnosticProjection::startup(empty, sampleFacts(), &emptyEvidence);
    check(!AgentDiagnosticProjection::hasContent(emptyJson),
          "投影：空诊断不报成功（调用方必须回错误）");
    check(emptyEvidence.isEmpty(), "投影：空诊断没有证据");

    // ---------- 路径/脱敏工具 ----------
    check(AgentDiagnosticProjection::containsLocalPath(QStringLiteral("在 C:\\mc 里")),
          "投影：认得出盘符路径");
    check(AgentDiagnosticProjection::containsLocalPath(QStringLiteral("见 /Users/bob/x")),
          "投影：认得出用户目录");
    check(!AgentDiagnosticProjection::containsLocalPath(
              QStringLiteral("logs/latest.log:120")),
          "投影：相对路径不算本机路径");
    const QString scrubbed = AgentDiagnosticProjection::scrubPaths(
        QStringLiteral("at C:\\Users\\alice\\AppData\\Roaming\\.minecraft\\versions\\foo\\logs\\latest.log:12"));
    check(!scrubbed.contains(QStringLiteral("C:\\")) && !scrubbed.contains(QStringLiteral("AppData")) &&
              !scrubbed.contains(QStringLiteral("latest.log")),
          "投影：scrubPaths 换掉整段盘符路径，不留下目录结构", scrubbed);
    const QString uncScrubbed = AgentDiagnosticProjection::scrubPaths(
        QStringLiteral("读 \\\\server\\share\\secret\\x.log 与 \\\\?\\C:\\Users\\alice\\x.log"));
    check(!uncScrubbed.contains(QStringLiteral("server")) &&
              !uncScrubbed.contains(QStringLiteral("share")) &&
              !uncScrubbed.contains(QStringLiteral("alice")) &&
              !uncScrubbed.contains(QStringLiteral("\\\\?\\")),
          "投影：scrubPaths 覆盖 UNC 与 \\\\?\\ 长路径前缀", uncScrubbed);
    check(scrubbed.contains(QStringLiteral("<path>")), "投影：scrubPaths 留占位符");

    // ---------- 日志字段投影：启动参数、MAC、SID、硬件标识、裸用户名 ----------
    const QString raw = QStringLiteral(
        "Setting user: Alice, launch --accessToken abcdef1234567890 --uuid "
        "069a79f444e94726a5befca90e38aaf5\\n"
        "eth0 01:23:45:67:89:AB, sid S-1-5-21-1111111-2222222-3333333-4444, "
        "HWID=ABC123DEF, MachineGuid: 9f8e7d6c, C:\\\\Users\\\\Alice\\\\x.log");
    const QString projected = AgentDiagnosticProjection::scrubIdentifiers(
        raw, {QStringLiteral("Alice")});
    check(!projected.contains(QStringLiteral("abcdef1234567890")),
          "投影：启动参数里的令牌被遮", projected);
    check(projected.contains(QStringLiteral("--accessToken")),
          "投影：启动参数名保留（看得出是谁在启动）");
    check(!projected.contains(QStringLiteral("069a79f4")) &&
              projected.contains(QStringLiteral("--uuid <redacted>")),
          "投影：启动参数里的 uuid 被遮");
    check(!projected.contains(QStringLiteral("01:23:45:67:89:AB")) &&
              projected.contains(QStringLiteral("<mac>")),
          "投影：MAC 地址被遮");
    check(!projected.contains(QStringLiteral("S-1-5-21-1111111")) &&
              projected.contains(QStringLiteral("<sid>")),
          "投影：Windows SID 被遮");
    check(!projected.contains(QStringLiteral("ABC123DEF")) &&
              !projected.contains(QStringLiteral("9f8e7d6c")) &&
              projected.contains(QStringLiteral("<redacted>")),
          "投影：硬件标识字段被遮");
    check(!projected.contains(QStringLiteral("Alice")) &&
              projected.contains(QStringLiteral("<user>")),
          "投影：点名的账户名换成 <user>");
    check(AgentDiagnosticProjection::scrubIdentifiers(QStringLiteral("bin 目录"),
                                                      {QStringLiteral("bin")}) ==
              QStringLiteral("bin 目录"),
          "投影：短名字不参与整词替换");
    const QString logText =
        AgentDiagnosticProjection::scrubLogText(QStringLiteral("在 C:\\\\Users\\\\bob\\\\a.log 里"));
    check(logText.contains(QStringLiteral("<path>")) && !logText.contains(QStringLiteral("C:\\")),
          "投影：scrubLogText 先换路径再过字段规则", logText);
    check(!AgentDiagnosticProjection::localAccountNames().isEmpty(),
          "投影：本机账户名候选读得到（测试环境至少有一个）");

    // ---------------------------------------------------------------- loader 的模组解析结论
    {
        const QString log = QStringLiteral(
            "[23:52:58] [main/INFO]: Loading Minecraft 26.2 with Fabric Loader 0.19.5\n"
            "[23:52:58] [main/WARN]: Mod resolution failed\n"
            "[23:52:58] [main/INFO]: Immediate reason: [HARD_DEP betterblockentities 1.3.9+mc26.2 "
            "{depends sodium @ [>=0.9.0]}, NEG_HARD_DEP moreculling 1.8.4 {breaks sodium @ [<=0.9.3]}, "
            "ROOT_FORCELOAD_SINGLE moreculling 1.8.4]\n"
            "[23:52:58] [main/INFO]: Reason: [NEG_HARD_DEP moreculling 1.8.4 {breaks sodium @ [<=0.9.3]}, "
            "HARD_DEP gca 2.12.8-mc26.3-snapshot-9+build.97 {depends minecraft @ [>=26.3-]}]\n"
            "[23:52:58] [main/INFO]: Fix: add [], remove [moreculling 1.8.4], replace []\n");
        const AgentDiagnosticProjection::ModResolutionFindings findings =
            AgentDiagnosticProjection::modResolutionFindings(log);
        check(!findings.isEmpty(), "解析结论：三行都抽得到");
        check(findings.firstConflict() ==
                  QStringLiteral("NEG_HARD_DEP moreculling 1.8.4 {breaks sodium @ [<=0.9.3]}"),
              "解析结论：第一条冲突取 Reason 的第一项", findings.firstConflict());
        check(findings.remove == QStringList{QStringLiteral("moreculling 1.8.4")} &&
                  findings.add.isEmpty() && findings.replace.isEmpty(),
              "解析结论：Fix 的 add / remove / replace 各自成列表",
              findings.remove.join(QLatin1Char('|')));
        const QJsonObject json = findings.toJson();
        check(json.value(QStringLiteral("firstConflict")).toString() == findings.firstConflict() &&
                  json.value(QStringLiteral("remove")).toArray().size() == 1,
              "解析结论：toJson 带结论与列表");

        // 真机 12-04 的 `Fix:` 行：版本区间写成 `[0.20.1,∞)`，整行方括号不配平
        // （11 个 `[` 10 个 `]`），嵌套的方括号与逗号都不能把它切碎。
        const QString nested = QStringLiteral(
            "Fix: add [], remove [], replace [[voxy 0.2.19-beta] -> add:voxy 1 ([(-\u221e,\u221e)]), "
            "[fabricloader 0.19.5] -> add:fabricloader 0.20.1 ([[0.20.1,\u221e)])]\n");
        const AgentDiagnosticProjection::ModResolutionFindings nestedFindings =
            AgentDiagnosticProjection::modResolutionFindings(nested);
        check(nestedFindings.replace.size() == 2 &&
                  nestedFindings.replace.constFirst() ==
                      QStringLiteral("[voxy 0.2.19-beta] -> add:voxy 1 ([(-\u221e,\u221e)])") &&
                  nestedFindings.replace.constLast().startsWith(
                      QStringLiteral("[fabricloader 0.19.5] -> add:fabricloader 0.20.1")),
              "解析结论：replace 里的嵌套方括号与逗号不拆，不配平时按行尾收",
              nestedFindings.replace.join(QLatin1Char('|')));
        const auto firstGroup = AgentDiagnosticProjection::modResolutionFindings(
            QStringLiteral("Fix: add [add:fabricloader 0.20.1 ([[0.20.1,\u221e)])], "
                           "remove [oldmod 1.0], replace []"));
        check(firstGroup.add.size() == 1 &&
                  firstGroup.remove == QStringList{QStringLiteral("oldmod 1.0")} &&
                  firstGroup.replace.isEmpty(),
              "解析结论：第一组的半开区间不吞掉后续操作");

        check(nestedFindings.immediateReason.isEmpty() && nestedFindings.reason.isEmpty(),
              "解析结论：没有那两行时留空，不编");

        check(AgentDiagnosticProjection::modResolutionFindings(QString()).isEmpty() &&
                  AgentDiagnosticProjection::modResolutionFindings(
                      QStringLiteral("nothing to see here")).isEmpty(),
              "解析结论：空文本与无关文本都回空结构");
    }

    // ---------------------------------------------------------------- 启动失败信号（M1）
    {
        const QString log = QStringLiteral(
            "[19:47:52] [main/INFO]: ModLauncher running\n"
            "[19:47:58] [main/INFO]: Exception in thread main (normal info, ignored)\n"
            "[Game Error] 落幕曲 Exception in thread \"main\"\n"
            "[Game Error] 落幕曲 java.io.UncheckedIOException: java.io.IOException: "
            "Invalid paths argument, contained no existing paths: "
            "[D:\\WTFtest\\.minecraft\\libraries\\net\\minecraft\\client\\1.20.1-20230612.114412\\client-1.20.1-20230612.114412-srg.jar, "
            "D:\\WTFtest\\.minecraft\\libraries\\net\\minecraft\\client\\1.20.1-20230612.114412\\client-1.20.1-20230612.114412-extra.jar, "
            "D:\\WTFtest\\.minecraft\\libraries\\net\\minecraftforge\\forge\\1.20.1-47.3.22\\forge-1.20.1-47.3.22-client.jar]\n");
        const AgentDiagnosticProjection::LaunchFailureFindings findings =
            AgentDiagnosticProjection::launchFailureFindings(log);
        check(findings.summary.contains(QStringLiteral("核心库缺失")) &&
                  findings.summary.contains(QStringLiteral("Invalid paths argument")) &&
                  findings.summary.contains(QStringLiteral("client-1.20.1-20230612.114412-srg.jar")),
              "失败信号：识别 Invalid paths argument 并给出核心库摘要", findings.summary);
        check(!findings.failureSignals.isEmpty(), "失败信号：至少输出一条 signal");
        const QJsonObject first = findings.failureSignals.first().toObject();
        check(first.value(QStringLiteral("kind")).toString() ==
                  QStringLiteral("missing_loader_libraries"),
              "失败信号：kind=missing_loader_libraries",
              first.value(QStringLiteral("kind")).toString());
        const QJsonArray missingPaths = first.value(QStringLiteral("missingPaths")).toArray();
        check(missingPaths.size() == 3, "失败信号：提取出 3 个缺失路径",
              QString::number(missingPaths.size()));
        const QString signalText = QString::fromUtf8(
            QJsonDocument(findings.failureSignals).toJson(QJsonDocument::Compact));
        check(!signalText.contains(QStringLiteral("D:\\\\")) &&
                  !signalText.contains(QStringLiteral("WTFtest")) &&
                  !signalText.contains(QStringLiteral("Users")),
              "失败信号：信号里不含盘符/本机目录", signalText.left(300));
        check(missingPaths.first().toString().startsWith(QStringLiteral("libraries/net/minecraft/client/")),
              "失败信号：缺失路径归一成 libraries/ 相对路径",
              missingPaths.first().toString());

        const AgentDiagnosticProjection::LaunchFailureFindings clean =
            AgentDiagnosticProjection::launchFailureFindings(QStringLiteral(
                "[12:00:00] [main/INFO]: Loaded 10 advancements\n"
                "[12:00:01] [main/INFO]: Sound engine started\n"));
        check(clean.summary.isEmpty() && clean.failureSignals.isEmpty(),
              "失败信号：正常无异常日志返回空 summary/signals", clean.summary);

        const QString resolutionLog = QStringLiteral(
            "[23:52:58] [main/INFO]: Mod resolution failed\n"
            "[23:52:58] [main/INFO]: Reason: [NEG_HARD_DEP moreculling 1.8.4 {breaks sodium @ [<=0.9.3]}]\n"
            "[23:52:58] [main/INFO]: Fix: add [], remove [moreculling 1.8.4], replace []\n");
        const AgentDiagnosticProjection::LaunchFailureFindings resolution =
            AgentDiagnosticProjection::launchFailureFindings(resolutionLog);
        check(resolution.summary.contains(QStringLiteral("mod_resolution")) == false &&
                  resolution.summary.contains(QStringLiteral("模组解析失败")),
              "失败信号：模组解析冲突生成 mod_resolution 摘要", resolution.summary);
        bool sawModResolution = false;
        for (const QJsonValue &value : resolution.failureSignals) {
            if (value.toObject().value(QStringLiteral("kind")).toString() ==
                QStringLiteral("mod_resolution")) {
                sawModResolution = true;
            }
        }
        check(sawModResolution, "失败信号：模组解析冲突 kind=mod_resolution");

        // 无害可选兼容 WARN 排在致命 Mixin 注入失败之前：摘要必须指向真正的致命错误。
        const QString mixedLog = QStringLiteral(
            "[stdout] [21:27:56] [main/WARN] [mixin/]: Error loading class: "
            "com/simibubi/create/content/fluids/spout/FillingBySpout "
            "(java.lang.ClassNotFoundException: com.simibubi.create.content.fluids.spout.FillingBySpout)\n"
            "[stdout] [21:28:05] [Render thread/ERROR] [ne.mi.fm.ja.FMLModContainer/LOADING]: "
            "Failed to load class com.github.alexthe666.citadel.Citadel\n"
            "org.spongepowered.asm.mixin.transformer.throwables.MixinTransformerError: "
            "An unexpected critical error was encountered\n"
            "Caused by: org.spongepowered.asm.mixin.injection.throwables.InjectionError: "
            "Critical injection failure: in citadel_fix.mixins.json:CitadelUpdateCheckMixin failed injection check\n");
        const AgentDiagnosticProjection::LaunchFailureFindings mixed =
            AgentDiagnosticProjection::launchFailureFindings(mixedLog);
        check(mixed.summary.contains(QStringLiteral("InjectionError")) &&
                  mixed.summary.contains(QStringLiteral("citadel_fix.mixins.json")) &&
                  !mixed.summary.contains(QStringLiteral("FillingBySpout")),
              "失败信号：致命 Mixin/Caused by 异常优先于前面的无害 WARN ClassNotFoundException",
              mixed.summary);

        // 游戏自己报的「classpath 上有文件不存在」是**根因**（后面那句 NoClassDefFoundError
        // 只是症状）：必须单独立一条信号，且路径只留 libraries/ 相对路径或文件名。
        const QString classpathLog = QStringLiteral(
            "[stdout] [16:04:34] [main/WARN]: Class path entries reference missing files: "
            "D:\\WTFtest\\.minecraft\\libraries\\org\\lwjgl\\lwjgl-freetype\\3.4.1\\"
            "lwjgl-freetype-3.4.1.jar, D:\\WTFtest\\.minecraft\\libraries\\org\\example\\local-only\\"
            "1.0\\local-only-1.0.jar\n"
            "[stdout] [16:04:36] [main/INFO]: Loading Minecraft 26.2 with Fabric Loader 0.19.5\n"
            "java.lang.NoClassDefFoundError: org/lwjgl/util/freetype/FreeType\n");
        const AgentDiagnosticProjection::LaunchFailureFindings classpath =
            AgentDiagnosticProjection::launchFailureFindings(classpathLog);
        bool sawClasspath = false;
        QStringList classpathPaths;
        for (const QJsonValue &value : classpath.failureSignals) {
            const QJsonObject signal = value.toObject();
            if (signal.value(QStringLiteral("kind")).toString() !=
                QStringLiteral("classpath_missing")) {
                continue;
            }
            sawClasspath = true;
            for (const QJsonValue &path : signal.value(QStringLiteral("missingPaths")).toArray()) {
                classpathPaths.append(path.toString());
            }
        }
        check(sawClasspath && classpathPaths.size() == 2,
              "失败信号：classpath 缺文件单独立一条 classpath_missing",
              classpathPaths.join(QStringLiteral(" | ")));
        check(classpathPaths.value(0).startsWith(QStringLiteral("libraries/org/lwjgl/lwjgl-freetype/")) &&
                  !classpathPaths.join(QStringLiteral("|")).contains(QStringLiteral("WTFtest")),
              "失败信号：classpath 缺失路径归一成 libraries/ 相对路径",
              classpathPaths.join(QStringLiteral(" | ")));
        check(classpath.summary.contains(QStringLiteral("类路径")),
              "失败信号：摘要优先说 classpath 缺失（根因），不是后面的异常",
              classpath.summary);

        // A6：authlib 401、DNS/连接超时、模组更新检查失败与 Can't ping 归非致命，
        // 既不进 failureSummary，也不否决一次验证。
        const QString noiseLog = QStringLiteral(
            "[12:00:01] [Render thread/ERROR]: Failed to fetch user properties\n"
            "com.mojang.authlib.exceptions.AuthenticationException: 401 Unauthorized\n"
            "[12:00:02] [main/WARN]: java.net.UnknownHostException: sessionserver.mojang.com\n"
            "[12:00:03] [main/WARN]: Failed to check for updates\n"
            "[12:00:04] [main/INFO]: Sound engine started\n");
        const AgentDiagnosticProjection::LaunchFailureFindings noise =
            AgentDiagnosticProjection::launchFailureFindings(noiseLog);
        QStringList noiseKinds;
        for (const QJsonValue &value : noise.nonFatalSignals) {
            noiseKinds.append(value.toObject().value(QStringLiteral("kind")).toString());
        }
        check(noise.failureSignals.isEmpty() && noise.summary.isEmpty(),
              "A6：只有环境噪音时没有致命信号与摘要", noise.summary);
        check(noiseKinds.contains(QStringLiteral("authlib_auth")) &&
                  noiseKinds.contains(QStringLiteral("network")) &&
                  noiseKinds.contains(QStringLiteral("mod_update_check")),
              "A6：authlib / DNS / 更新检查归入 nonFatalSignals", noiseKinds.join(QLatin1Char(',')));

        // 非致命与致命混在一起：摘要只取致命项。
        const QString mixedNoiseLog = QStringLiteral(
            "[12:00:01] [Render thread/ERROR]: Failed to fetch user properties\n"
            "[12:00:02] [main/ERROR] [mixin/]: Mixin apply failed\n"
            "org.spongepowered.asm.mixin.transformer.throwables.MixinApplyError: "
            "examplemod.mixins.json:ExampleMixin\n");
        const AgentDiagnosticProjection::LaunchFailureFindings mixedNoise =
            AgentDiagnosticProjection::launchFailureFindings(mixedNoiseLog);
        check(!mixedNoise.nonFatalSignals.isEmpty() &&
                  mixedNoise.summary.contains(QStringLiteral("MixinApplyError")) &&
                  !mixedNoise.summary.contains(QStringLiteral("user properties")),
              "A6：混在一起时摘要只取致命项", mixedNoise.summary);

        // PR1：MC 26.2 隔离离线启动日志的真实噪音组合（脱敏）：
        // authlib 401 + Realms SignedJWT + pack metadata 降级 WARN 续行 JsonParseException + Xaero 更新检查。
        const QString mc262NoiseLog = QStringLiteral(
            "[stdout] [11:00:00] [main/WARN]: Error loading class: "
            "example/mod/OptionalTarget (java.lang.ClassNotFoundException: example.mod.OptionalTarget)\n"
            "[stdout] [11:00:07] [Download-2/ERROR]: Failed to fetch user properties\n"
            "com.mojang.authlib.exceptions.InvalidCredentialsException: Status: 401\n"
            "Caused by: MinecraftClientHttpException[type=HTTP_ERROR, status=401]\n"
            "[stdout] [11:00:12] [Render thread/WARN]: io exception while checking patreon: Online mod data expired!\n"
            "[stdout] [11:00:12] [Render thread/WARN]: Error reading pack metadata, attempting fallback type\n"
            "com.google.gson.JsonParseException: Pack declares support for version newer than 64\n"
            "[stdout] [11:00:13] [Download-2/INFO]: Could not authorize you against Realms server: "
            "java.lang.RuntimeException: Failed to parse into SignedJWT: 0\n"
            "[stdout] [11:00:13] [Download-2/ERROR]: Failed to fetch Realms feature flags\n"
            "com.mojang.realmsclient.exception.RealmsServiceException: Realms authentication error with message "
            "'java.lang.RuntimeException: Failed to parse into SignedJWT: 0'\n"
            "[stdout] [11:00:15] [Render thread/ERROR]: io exception while checking versions: Online mod data expired!\n"
            "[stdout] [11:00:15] [Render thread/INFO]: Sound engine started\n"
            "[stdout] [11:00:18] [Download-2/ERROR]: Couldn't connect to realms\n"
            "com.mojang.realmsclient.exception.RealmsServiceException: Realms authentication error with message "
            "'java.lang.RuntimeException: Failed to parse into SignedJWT: 0'\n");
        const AgentDiagnosticProjection::LaunchFailureFindings mc262Noise =
            AgentDiagnosticProjection::launchFailureFindings(mc262NoiseLog);
        QStringList mc262NoiseKinds;
        for (const QJsonValue &value : mc262Noise.nonFatalSignals) {
            mc262NoiseKinds.append(value.toObject().value(QStringLiteral("kind")).toString());
        }
        check(mc262Noise.failureSignals.isEmpty() && mc262Noise.summary.isEmpty(),
              "PR1：MC 26.2 离线噪音（Realms/pack metadata/更新检查/authlib）不进 failureSignals",
              mc262Noise.summary);
        check(mc262NoiseKinds.contains(QStringLiteral("authlib_auth")) &&
                  mc262NoiseKinds.contains(QStringLiteral("mod_update_check")) &&
                  mc262NoiseKinds.contains(QStringLiteral("realms_auth")),
              "PR1：authlib_auth / mod_update_check / realms_auth 归入 nonFatalSignals",
              mc262NoiseKinds.join(QLatin1Char(',')));

        // PR1：噪音块之后紧跟致命 MixinApplyError 或 [INFO] 后的裸异常仍会被挑出。
        const QString mc262ThenFatal = mc262NoiseLog + QStringLiteral(
            "[stdout] [11:00:19] [main/ERROR] [mixin/]: Mixin apply failed\n"
            "org.spongepowered.asm.mixin.transformer.throwables.MixinApplyError: "
            "examplemod.mixins.json:ExampleMixin\n");
        const AgentDiagnosticProjection::LaunchFailureFindings fatalAfterNoise =
            AgentDiagnosticProjection::launchFailureFindings(mc262ThenFatal);
        check(fatalAfterNoise.summary.contains(QStringLiteral("MixinApplyError")),
              "PR1：噪音后的致命异常不被吞掉", fatalAfterNoise.summary);

        const QString infoThenBareException = mc262NoiseLog + QStringLiteral(
            "[stdout] [11:00:19] [main/INFO]: Starting game loop\n"
            "java.lang.IllegalStateException: unexpected crash after info\n");
        const AgentDiagnosticProjection::LaunchFailureFindings bareAfterInfo =
            AgentDiagnosticProjection::launchFailureFindings(infoThenBareException);
        check(bareAfterInfo.summary.contains(QStringLiteral("IllegalStateException")),
              "PR1：INFO 日志头会重置噪音块状态，后续裸异常仍被捕获", bareAfterInfo.summary);
    }

    // ---------- Bug 6：自动内存实时估算标记 ----------
    {
        AgentDiagnosticProjection::InstanceFacts autoFacts = sampleFacts();
        autoFacts.autoMemory = true;
        const QJsonObject autoJson = autoFacts.toJson();
        check(autoJson.value(QStringLiteral("memorySource")).toString() ==
                  QStringLiteral("auto_live_estimate") &&
                  !autoJson.value(QStringLiteral("memoryNote")).toString().isEmpty(),
              "投影：autoMemory=true 输出 auto_live_estimate 与 memoryNote");

        AgentDiagnosticProjection::InstanceFacts manualFacts = sampleFacts();
        manualFacts.autoMemory = false;
        const QJsonObject manualJson = manualFacts.toJson();
        check(manualJson.value(QStringLiteral("memorySource")).toString() ==
                  QStringLiteral("manual") &&
                  !manualJson.contains(QStringLiteral("memoryNote")),
              "投影：autoMemory=false 输出 manual 且不附 memoryNote");
    }
}
