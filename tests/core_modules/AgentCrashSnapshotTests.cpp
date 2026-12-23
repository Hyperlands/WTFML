/**
 * @file AgentCrashSnapshotTests.cpp
 * @brief S5.3 崩溃快照：内嵌规则加载与坏规则跳过、崩溃文本解析、嫌疑模组的角色与置信度、
 *        mixin 配置归属（只认 JAR 声明）。
 *
 * 夹具在 `tests/meta/agent/`，都是脱敏后的结构样本：报告头部写的是编造的模组名，没有账户、
 * 没有真实路径。
 */

#include "Support.hpp"
#include "fakejar.hpp"

#include "agent/AgentCrashSnapshot.hpp"
#include "agent/AgentFabricResolution.hpp"
#include "agent/AgentKnowledgeRules.hpp"
#include "agent/AgentMixinOwnership.hpp"

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMap>
#include <QTemporaryDir>

namespace {

QString fixturePath(const QString &name) {
    return QStringLiteral(REPO_ROOT_PATH) + QStringLiteral("/tests/meta/agent/") + name;
}

QString readFixture(const QString &name) {
    QFile file(fixturePath(name));
    if (!file.open(QIODevice::ReadOnly)) return QString();
    return QString::fromUtf8(file.readAll());
}

QStringList ruleIds(const QJsonObject &snapshot) {
    QStringList ids;
    for (const QJsonValue &value : snapshot.value(QStringLiteral("matchedRules")).toArray()) {
        ids.append(value.toString());
    }
    return ids;
}

QJsonObject suspectFor(const QJsonObject &snapshot, const QString &modId) {
    for (const QJsonValue &value : snapshot.value(QStringLiteral("suspects")).toArray()) {
        const QJsonObject suspect = value.toObject();
        if (suspect.value(QStringLiteral("modId")).toString().compare(modId, Qt::CaseInsensitive) == 0) {
            return suspect;
        }
    }
    return {};
}

QJsonArray recommendedTests(const QJsonObject &snapshot) {
    return snapshot.value(QStringLiteral("recommendedTests")).toArray();
}

AgentCrashSnapshot::Snapshot build(const QString &text,
                                   const QHash<QString, QString> &owners = {},
                                   bool truncated = false) {
    AgentCrashSnapshot::SnapshotInput input;
    input.parsed = AgentCrashSnapshot::parse(text, truncated);
    input.rules = AgentKnowledge::loadCrashRules();
    input.mixinOwners = owners;
    for (const AgentCrashSnapshot::ModEntry &entry : input.parsed.modList) {
        input.modVersions.insert(entry.modId.toLower(), entry.version);
    }
    input.sourceKind = input.parsed.kind;
    input.sourceLabel = QStringLiteral("tests/meta/agent");
    return AgentCrashSnapshot::build(input);
}

bool containsTest(const QJsonObject &snapshot, const QString &name) {
    for (const QJsonValue &value : recommendedTests(snapshot)) {
        if (value.toString() == name) return true;
    }
    return false;
}

}  // namespace

void runAgentCrashSnapshotTests() {
    // ---------------------------------------------------------------- 规则加载
    const AgentKnowledge::CrashRuleSet rules = AgentKnowledge::loadCrashRules();
    check(rules.ok(), "崩溃规则：内嵌 crash_rules.json 能加载", rules.resourceProblem);
    check(rules.problems.isEmpty(), "崩溃规则：内置文件没有坏规则", rules.problems.join(QStringLiteral("; ")));
    check(!rules.version.isEmpty() && rules.version != QStringLiteral("unknown"),
          "崩溃规则：带版本号", rules.version);
    check(rules.rules.size() >= 29, "崩溃规则：覆盖 29 类以上",
          QString::number(rules.rules.size()));
    bool sorted = true;
    for (int i = 1; i < rules.rules.size(); ++i) {
        if (rules.rules.at(i - 1).priority < rules.rules.at(i).priority) sorted = false;
    }
    check(sorted, "崩溃规则：按 priority 从大到小排好");
    const QStringList allowedPhases = AgentKnowledge::phases();
    bool phasesOk = true;
    for (const AgentKnowledge::CrashRule &rule : rules.rules) {
        if (!allowedPhases.contains(rule.phase)) phasesOk = false;
    }
    check(phasesOk, "崩溃规则：每条规则的 phase 都在允许集合里");

    // 坏规则跳过，其余照常加载。
    const QByteArray broken = R"({
        "version": "test",
        "rules": [
            {"id": "GOOD_RULE", "priority": 10, "phase": "runtime",
             "match": ["boom"], "confidence": 0.5, "confidenceBasis": "test",
             "recommendedTests": ["t1"], "suggestedActions": ["a1"]},
            {"id": "GOOD_RULE", "priority": 20, "phase": "runtime",
             "match": ["zzz_duplicate"], "confidence": 0.5, "confidenceBasis": "test"},
            {"id": "bad-id", "priority": 10, "phase": "runtime",
             "match": ["x"], "confidence": 0.5, "confidenceBasis": "test"},
            {"id": "BAD_PHASE", "priority": 10, "phase": "somewhere",
             "match": ["x"], "confidence": 0.5, "confidenceBasis": "test"},
            {"id": "EMPTY_MATCH", "priority": 10, "phase": "runtime",
             "match": [], "confidence": 0.5, "confidenceBasis": "test"},
            {"id": "BAD_CONFIDENCE", "priority": 10, "phase": "runtime",
             "match": ["x"], "confidence": 3.0, "confidenceBasis": "test"}
        ]
    })";
    const AgentKnowledge::CrashRuleSet parsedRules = AgentKnowledge::parseCrashRules(broken);
    check(parsedRules.rules.size() == 1, "崩溃规则：坏规则被跳过，好规则保留",
          QString::number(parsedRules.rules.size()));
    check(parsedRules.problems.size() == 5, "崩溃规则：每条坏规则都记了原因",
          QString::number(parsedRules.problems.size()));
    check(parsedRules.match(QStringLiteral("boom")).size() == 1,
          "崩溃规则：字面量命中");
    check(parsedRules.match(QStringLiteral("BOOM")).size() == 1,
          "崩溃规则：匹配不看大小写");
    check(parsedRules.match(QStringLiteral("zzz_duplicate")).isEmpty(),
          "崩溃规则：重复 id 的第二条不生效");
    check(AgentKnowledge::parseCrashRules(QByteArrayLiteral("not json")).rules.isEmpty(),
          "崩溃规则：坏 JSON 回空规则集");

    // ---------------------------------------------------------------- 夹具：每类一条规则
    struct FixtureCase {
        const char *file;
        const char *ruleId;
        const char *phase;
        const char *action;
    };
    const FixtureCase cases[] = {
        {"forge-mixin-crash.txt", "MIXIN_APPLY_FAILED", "mod_initialization", "check_mod_compatibility"},
        {"fabric-heap-oom.txt", "HEAP_OOM", "runtime", "raise_memory"},
        {"metaspace-oom.log.txt", "METASPACE_OOM", "runtime", "raise_memory"},
        {"direct-buffer-oom.log.txt", "DIRECT_BUFFER_OOM", "runtime", "check_graphics_settings"},
        {"native-thread-oom.log.txt", "NATIVE_THREAD_OOM", "runtime", "check_system_resources"},
        {"java-version-mismatch.log.txt", "JAVA_VERSION_MISMATCH", "startup", "set_java_runtime"},
        {"missing-dependency.log.txt", "MISSING_DEPENDENCY", "mod_initialization", "install_missing_dependency"},
        {"duplicate-mod.log.txt", "DUPLICATE_MOD", "mod_initialization", "disable_duplicate_mod"},
        {"corrupt-mod-jar.log.txt", "CORRUPT_MOD_FILE", "mod_initialization", "reinstall_mod_file"},
        {"config-parse-error.log.txt", "CONFIG_PARSE_ERROR", "config_load", "restore_config_backup"},
        {"hs-err-access-violation.log.txt", "NATIVE_CRASH", "native", "check_graphics_settings"},
        {"world-entity-tick.txt", "ENTITY_TICK_CRASH", "world_load", "check_mod_compatibility"},
    };
    for (const FixtureCase &item : cases) {
        const QString text = readFixture(QString::fromLatin1(item.file));
        check(!text.isEmpty(), QStringLiteral("崩溃夹具：读得到 %1").arg(QString::fromLatin1(item.file)));
        if (text.isEmpty()) continue;
        const AgentCrashSnapshot::Snapshot snapshot = build(text);
        const QJsonObject json = snapshot.json;
        check(ruleIds(json).contains(QString::fromLatin1(item.ruleId)),
              QStringLiteral("崩溃夹具 %1 命中 %2").arg(QString::fromLatin1(item.file),
                                                        QString::fromLatin1(item.ruleId)),
              ruleIds(json).join(QStringLiteral(",")));
        const QString phase =
            json.value(QStringLiteral("crash")).toObject().value(QStringLiteral("phase")).toString();
        check(phase == QString::fromLatin1(item.phase),
              QStringLiteral("崩溃夹具 %1 的阶段是 %2").arg(QString::fromLatin1(item.file),
                                                          QString::fromLatin1(item.phase)),
              phase);
        const QString action = json.value(QStringLiteral("suggestedAction")).toString();
        const QString expectedAction = QString::fromLatin1(item.action);
        check(action == expectedAction,
              QStringLiteral("崩溃夹具 %1 的建议动作是 %2").arg(QString::fromLatin1(item.file),
                                                            expectedAction),
              action);
    }

    // ------------------------------------------------- 规则变体与负样本（防误判）
    // 每条新增/补强规则都要有正样本命中，也不能被相邻的普通日志文案误触发。
    const struct RuleProbe {
        const char *name;
        const char *text;
        const char *ruleId;   // 空表示这条文案不该命中任何规则
    } probes[] = {
        // 正样本：英文、TOML、NeoForge 变体
        {"英文 Java 缺失", "[WTFML] Could not obtain the required Java runtime: version 17",
         "JAVA_RUNTIME_MISSING"},
        {"TOML 解析失败", "Caused by: nightconfig.core.io.ParsingException: Failed to parse "
                          "example-common.toml", "CONFIG_PARSE_ERROR"},
        {"截断的 JAR", "java.util.zip.ZipError: Unexpected end of ZLIB input stream",
         "CORRUPT_MOD_FILE"},
        {"NeoForge 模组加载失败",
         "[main/ERROR] [ne.ne.fm.load.ModLoader/]: Mod loading failures have occurred, see log above",
         "MOD_LOADING_FAILED"},
        {"NeoForge 生命周期事件失败",
         "[main/ERROR] [ne.ne.fm.load.ModLoadingException/]: Failed to complete lifecycle event LOAD_MODS",
         "MOD_LOADING_FAILED"},
        {"F3+C 手动崩溃", "Description: Manually triggered debug crash", "MANUAL_DEBUG_CRASH"},
        {"JVM 非法参数", "Unrecognized VM option 'UseExampleGC'", "JVM_INVALID_ARGS"},
        {"JVM 堆保留失败", "Error: Could not reserve enough space for 8589934592KB object heap",
         "JVM_INVALID_ARGS"},
        {"GLFW 建不出上下文", "GLFW error 65542: WGL: The driver does not appear to support OpenGL",
         "OPENGL_CONTEXT_FAILED"},
        {"模组二进制不兼容",
         "java.lang.NoSuchMethodError: 'void examplelib.api.ExampleApi.register()' in exampleaddon",
         "MOD_BINARY_INCOMPATIBLE"},
        {"存档锁被占用", "SessionLockException: The directory is already locked "
                         "(possibly by other Minecraft instance?)", "WORLD_LOCK_CONFLICT"},
        {"数据包校验失败", "Failed to load datapacks, can't proceed with server load",
         "DATAPACK_LOAD_FAILED"},
        {"世界读取失败", "java.lang.RuntimeException: Exception loading world 'ExampleWorld'",
         "WORLD_LOAD_FAILURE"},
        {"Forge 核心库缺失",
         "Invalid paths argument, contained no existing paths: "
         "[D:\\game\\libraries\\net\\minecraftforge\\forge\\1.20.1-47.3.22\\"
         "forge-1.20.1-47.3.22-client.jar]",
         "LOADER_LIBRARIES_MISSING"},
        // 负样本：字面相近但讲的不是这件事
        {"普通地形加载不算手动崩溃", "Description: Loading terrain", ""},
        {"内存参数不算 JVM 非法参数", "JVM Flags: 3 total; -Xmx4096M -Xms512M -XX:+UseG1GC", ""},
        {"显卡信息不算 OpenGL 失败", "OpenGL vendor: Example GPU\nOpenGL version: 4.6 core", ""},
        {"NoClassDefFoundError 不算二进制不兼容",
         "java.lang.NoClassDefFoundError: examplelib/api/ExampleApi", ""},
        {"存档格式不算锁冲突", "Level storage version: 0x04ABD - Anvil", ""},
        {"已加载数据包不算校验失败", "Loaded 12 datapacks from the data folder", ""},
        {"看着像崩溃报告的标题不算世界读取失败", "Description: Rendering overlay", ""},
    };
    for (const RuleProbe &probe : probes) {
        const AgentCrashSnapshot::Snapshot snapshot = build(QString::fromUtf8(probe.text));
        const QStringList hits = ruleIds(snapshot.json);
        const QString want = QString::fromLatin1(probe.ruleId);
        if (want.isEmpty()) {
            check(hits.isEmpty(), QStringLiteral("崩溃规则负样本：%1 不命中规则")
                                      .arg(QString::fromUtf8(probe.name)),
                  hits.join(QStringLiteral(",")));
        } else {
            check(hits.contains(want), QStringLiteral("崩溃规则变体：%1 命中 %2")
                                           .arg(QString::fromUtf8(probe.name), want),
                  hits.join(QStringLiteral(",")));
        }
    }

    // ---------------------------------------------------------------- Mixin 报告解析
    const QString mixinText = readFixture(QStringLiteral("forge-mixin-crash.txt"));
    const AgentCrashSnapshot::Parsed parsed = AgentCrashSnapshot::parse(mixinText);
    check(parsed.kind == QStringLiteral("crash-report"), "崩溃解析：认出崩溃报告");
    check(parsed.environment.minecraftVersion == QStringLiteral("1.20.1"),
          "崩溃解析：读得到游戏版本", parsed.environment.minecraftVersion);
    check(parsed.environment.loader == QStringLiteral("forge"),
          "崩溃解析：认出 Forge", parsed.environment.loader);
    check(parsed.environment.loaderVersion == QStringLiteral("47.3.0"),
          "崩溃解析：从模组清单取到 Forge 版本", parsed.environment.loaderVersion);
    check(parsed.environment.javaMajor == 17, "崩溃解析：Java 主版本 17",
          QString::number(parsed.environment.javaMajor));
    check(parsed.exception == QStringLiteral("java.lang.RuntimeException"),
          "崩溃解析：顶层异常类型", parsed.exception);
    check(parsed.causeChain.contains(QStringLiteral("org.spongepowered.asm.mixin.throwables.MixinApplyError")),
          "崩溃解析：Caused by 链里有 MixinApplyError");
    check(parsed.causeChain.contains(
              QStringLiteral("org.spongepowered.asm.mixin.injection.throwables.InvalidInjectionException")),
          "崩溃解析：Caused by 链里有 InvalidInjectionException");
    check(parsed.modList.size() == 4, "崩溃解析：Forge Mod List 读到 4 个模组",
          QString::number(parsed.modList.size()));
    bool sawExample = false;
    for (const AgentCrashSnapshot::ModEntry &entry : parsed.modList) {
        if (entry.modId == QStringLiteral("examplemod")) {
            sawExample = true;
            check(entry.version == QStringLiteral("1.2.0"), "崩溃解析：examplemod 版本 1.2.0",
                  entry.version);
            check(entry.fileName.startsWith(QStringLiteral("examplemod-1.2.0.jar")),
                  "崩溃解析：examplemod 文件名", entry.fileName);
        }
    }
    check(sawExample, "崩溃解析：Mod List 里有 examplemod");
    check(parsed.mixinConfigs.contains(QStringLiteral("examplemod.mixins.json")),
          "崩溃解析：抽到 mixin 配置名", parsed.mixinConfigs.join(QStringLiteral(",")));
    check(parsed.suspectedMods.contains(QStringLiteral("examplemod")),
          "崩溃解析：Suspected Mods 拆出 mod id", parsed.suspectedMods.join(QStringLiteral(",")));
    check(parsed.suspectedMods.contains(QStringLiteral("sodium")),
          "崩溃解析：Suspected Mods 里的第二个也拆出来");

    // ---------------------------------------------------------------- 快照：角色与置信度
    const AgentCrashSnapshot::Snapshot mixinSnapshot =
        build(mixinText, {{QStringLiteral("examplemod.mixins"), QStringLiteral("examplemod")}});
    const QJsonObject mixinJson = mixinSnapshot.json;
    check(mixinJson.value(QStringLiteral("source")).toObject().value(QStringLiteral("kind")).toString() ==
              QStringLiteral("crash-report"),
          "崩溃快照：来源类型是崩溃报告");
    const QJsonObject exampleSuspect = suspectFor(mixinJson, QStringLiteral("examplemod"));
    check(!exampleSuspect.isEmpty(), "崩溃快照：examplemod 进嫌疑列表");
    check(exampleSuspect.value(QStringLiteral("role")).toString() == QStringLiteral("candidate"),
          "崩溃快照：有 mixin 配置归属的标 candidate",
          exampleSuspect.value(QStringLiteral("role")).toString());
    const double exampleConfidence = exampleSuspect.value(QStringLiteral("confidence")).toDouble();
    check(exampleConfidence > 0.4, "崩溃快照：有归属证据的置信度高于 0.4",
          QString::number(exampleConfidence));
    check(exampleConfidence <= 0.95, "崩溃快照：置信度封顶 0.95",
          QString::number(exampleConfidence));
    check(exampleSuspect.value(QStringLiteral("confidenceBasis"))
              .toString()
              .contains(QStringLiteral("MIXIN_APPLY_FAILED")),
          "崩溃快照：置信度写明命中规则",
          exampleSuspect.value(QStringLiteral("confidenceBasis")).toString());
    check(exampleSuspect.value(QStringLiteral("confidenceBasis"))
              .toString()
              .contains(QStringLiteral("mixin config")),
          "崩溃快照：置信度写明 mixin 配置归属");
    check(exampleSuspect.value(QStringLiteral("version")).toString() == QStringLiteral("1.2.0"),
          "崩溃快照：嫌疑带版本号",
          exampleSuspect.value(QStringLiteral("version")).toString());
    const QJsonObject sodiumSuspect = suspectFor(mixinJson, QStringLiteral("sodium"));
    check(!sodiumSuspect.isEmpty(), "崩溃快照：Suspected Mods 里的 sodium 也列出（线索）");
    check(sodiumSuspect.value(QStringLiteral("role")).toString() == QStringLiteral("related"),
          "崩溃快照：只被提到的模组标 related",
          sodiumSuspect.value(QStringLiteral("role")).toString());
    check(sodiumSuspect.value(QStringLiteral("confidence")).toDouble() <= 0.4,
          "崩溃快照：只被提到的模组置信度不超过 0.4",
          QString::number(sodiumSuspect.value(QStringLiteral("confidence")).toDouble()));
    check(exampleConfidence > sodiumSuspect.value(QStringLiteral("confidence")).toDouble(),
          "崩溃快照：有归属证据的排在只被提到的前面");
    check(suspectFor(mixinJson, QStringLiteral("anothermod")).isEmpty(),
          "崩溃快照：只在模组清单里的模组不算嫌疑");
    check(containsTest(mixinJson, QStringLiteral("inspect_mixin_ownership")),
          "崩溃快照：Mixin 夹具给 inspect_mixin_ownership");
    check(containsTest(mixinJson, QStringLiteral("bisect_mod_pair")),
          "崩溃快照：Mixin 夹具给 bisect_mod_pair");
    check(mixinJson.value(QStringLiteral("knowledgeVersion")).toString() == rules.version,
          "崩溃快照：带知识版本");
    const QJsonArray mixinEvidence = mixinJson.value(QStringLiteral("evidence")).toArray();
    check(mixinEvidence.size() >= 2, "崩溃快照：报告与 mixin 归属各有一条证据",
          QString::number(mixinEvidence.size()));
    check(mixinEvidence.first().toObject().value(QStringLiteral("id")).toString() ==
              QStringLiteral("E1"),
          "崩溃快照：证据 id 从 E1 开始");
    check(!mixinEvidence.first().toObject().value(QStringLiteral("excerpt")).toString().isEmpty(),
          "崩溃快照：证据带摘录");
    check(!mixinEvidence.first().toObject().contains(QStringLiteral("path")),
          "崩溃快照：证据不带本机路径字段");
    check(mixinJson.value(QStringLiteral("truncated")).toBool() == false,
          "崩溃快照：完整报告不算截断");

    // 读不到 mixin 归属：标 unknown，不按文件名猜模组。
    const AgentCrashSnapshot::Snapshot unresolved = build(mixinText);
    const QJsonObject unknown = suspectFor(unresolved.json, QStringLiteral("unknown"));
    check(!unknown.isEmpty(), "崩溃快照：mixin 配置无归属时给 unknown 嫌疑");
    check(unknown.value(QStringLiteral("role")).toString() == QStringLiteral("related"),
          "崩溃快照：unknown 不算 candidate",
          unknown.value(QStringLiteral("role")).toString());
    check(unknown.value(QStringLiteral("confidence")).toDouble() <= 0.4,
          "崩溃快照：unknown 置信度不超过 0.4");

    // 日志夹具：第一个被提到的模组不是责任模组。
    const QString logText = readFixture(QStringLiteral("latest-mixin.log.txt"));
    const AgentCrashSnapshot::Parsed logParsed = AgentCrashSnapshot::parse(logText);
    check(logParsed.kind == QStringLiteral("game-log"), "崩溃解析：日志夹具认成 game-log",
          logParsed.kind);
    check(logParsed.mixinMods.contains(QStringLiteral("examplemod")),
          "崩溃解析：日志里的 Mixin apply for mod 抽到 mod id",
          logParsed.mixinMods.join(QStringLiteral(",")));
    check(logParsed.modList.size() >= 4, "崩溃解析：日志里的 Loading N mods 清单也读了",
          QString::number(logParsed.modList.size()));
    const AgentCrashSnapshot::Snapshot logSnapshot = build(logText);
    const QJsonObject logSuspect = suspectFor(logSnapshot.json, QStringLiteral("examplemod"));
    check(!logSuspect.isEmpty(), "崩溃快照：日志里点名的模组进嫌疑列表");
    check(logSuspect.value(QStringLiteral("role")).toString() == QStringLiteral("candidate"),
          "崩溃快照：日志里 Mixin apply for mod 标 candidate",
          logSuspect.value(QStringLiteral("role")).toString());
    check(suspectFor(logSnapshot.json, QStringLiteral("sodium")).isEmpty(),
          "崩溃快照：不把日志里先出现的模组标成嫌疑");
    check(suspectFor(logSnapshot.json, QStringLiteral("anothermod")).isEmpty(),
          "崩溃快照：失败区外的模组不进嫌疑列表");

    // 两种内存问题给不同建议。
    const AgentCrashSnapshot::Snapshot heap =
        build(readFixture(QStringLiteral("fabric-heap-oom.txt")));
    const AgentCrashSnapshot::Snapshot direct =
        build(readFixture(QStringLiteral("direct-buffer-oom.log.txt")));
    check(containsTest(heap.json, QStringLiteral("raise_heap_and_retest")),
          "崩溃快照：堆 OOM 给 raise_heap_and_retest");
    check(!containsTest(heap.json, QStringLiteral("inspect_render_backend")),
          "崩溃快照：堆 OOM 不给渲染后端的建议");
    check(containsTest(direct.json, QStringLiteral("inspect_render_backend")),
          "崩溃快照：Direct Buffer OOM 给 inspect_render_backend");
    check(heap.json.value(QStringLiteral("suggestedAction")).toString() ==
              QStringLiteral("raise_memory"),
          "崩溃快照：堆 OOM 的建议动作是 raise_memory");
    check(direct.json.value(QStringLiteral("suggestedAction")).toString() ==
              QStringLiteral("check_graphics_settings"),
          "崩溃快照：Direct Buffer OOM 的建议动作是检查图形设置");

    // 截断标记跟着输入走。
    check(build(mixinText, {}, true).json.value(QStringLiteral("truncated")).toBool(),
          "崩溃快照：输入截断时输出标 truncated");

    // ---------------------------------------------------------------- Forge 核心库缺失：路径归一与缺失列表
    {
        const QString invalid =
            QStringLiteral(
                "[12:00:00] [main/ERROR]: Invalid paths argument, contained no existing paths: ["
                "D:\\game\\libraries\\net\\minecraftforge\\forge\\1.20.1-47.3.22\\"
                "forge-1.20.1-47.3.22-client.jar, "
                "D:\\game\\libraries\\net\\minecraft\\client\\1.20.1-20230612.114412\\"
                "client-1.20.1-20230612.114412-srg.jar, "
                "D:\\game\\libraries\\net\\minecraft\\client\\1.20.1-20230612.114412\\"
                "client-1.20.1-20230612.114412-extra.jar]");
        const AgentCrashSnapshot::Parsed parsed = AgentCrashSnapshot::parse(invalid);
        check(parsed.missingPaths.size() == 3,
              "崩溃解析：Invalid paths argument 拆出 3 个缺失路径",
              parsed.missingPaths.join(QStringLiteral(" | ")));
        bool normalized = !parsed.missingPaths.isEmpty();
        for (const QString &path : parsed.missingPaths) {
            if (path.contains(QStringLiteral("D:")) || path.contains(QStringLiteral("\\")) ||
                path.contains(QStringLiteral("game/"))) {
                normalized = false;
            }
        }
        check(normalized && parsed.missingPaths.constFirst().startsWith(
                                 QStringLiteral("libraries/net/minecraftforge/forge/1.20.1-47.3.22/")),
              "崩溃解析：缺失路径归一成 libraries/ 相对路径且无盘符",
              parsed.missingPaths.join(QStringLiteral(" | ")));
        const AgentCrashSnapshot::Snapshot snapshot = build(invalid);
        check(ruleIds(snapshot.json).contains(QStringLiteral("LOADER_LIBRARIES_MISSING")),
              "崩溃快照：命中 LOADER_LIBRARIES_MISSING",
              ruleIds(snapshot.json).join(QStringLiteral(",")));
        const QJsonArray missing =
            snapshot.json.value(QStringLiteral("crash")).toObject()
                .value(QStringLiteral("missingPaths")).toArray();
        check(missing.size() == 3,
              "崩溃快照：crash.missingPaths 带 3 项",
              QString::number(missing.size()));
        const QString summaryText =
            QString::fromUtf8(QJsonDocument(snapshot.json).toJson(QJsonDocument::Compact));
        check(!summaryText.contains(QStringLiteral("D:\\\\")) &&
                  !summaryText.contains(QStringLiteral("\\\\game\\\\")),
              "崩溃快照：缺失路径不泄露盘符与目录", summaryText.left(260));
    }

    // ---------------------------------------------------------------- mixin 配置归属
    const QHash<QString, QByteArray> fabricDecl{
        {QStringLiteral("fabric.mod.json"),
         QByteArrayLiteral(R"({"id":"examplemod","mixins":["examplemod.mixins.json",{"config":"examplemod.client.mixins.json"}]})")}};
    QList<AgentMixinOwnership::Entry> owners =
        AgentMixinOwnership::fromDeclarations(fabricDecl, QStringLiteral("examplemod-1.2.0.jar"));
    check(owners.size() == 2, "mixin 归属：fabric.mod.json 两种写法都读到",
          QString::number(owners.size()));
    check(owners.value(0).config == QStringLiteral("examplemod.mixins") &&
              owners.value(0).modId == QStringLiteral("examplemod"),
          "mixin 归属：配置名归一化后去 .json",
          owners.value(0).config);
    check(owners.value(1).config == QStringLiteral("examplemod.client.mixins"),
          "mixin 归属：对象写法的 config 也读", owners.value(1).config);

    const QHash<QString, QByteArray> forgeDecl{
        {QStringLiteral("META-INF/mods.toml"),
         QByteArrayLiteral("modLoader=\"javafml\"\nloaderVersion=\"[47,)\"\n[[mods]]\nmodId=\"examplemod\"\n"
                           "version=\"1.2.0\"\n[[mixins]]\nconfig=\"examplemod.mixins.json\"\n"
                           "[[dependencies.examplemod]]\nconfig=\"not-a-mixin.json\"\n")}};
    owners = AgentMixinOwnership::fromDeclarations(forgeDecl, QStringLiteral("examplemod-1.2.0.jar"));
    check(owners.size() == 1 && owners.constFirst().config == QStringLiteral("examplemod.mixins"),
          "mixin 归属：mods.toml 只在 [[mixins]] 段里取 config",
          QString::number(owners.size()));
    check(owners.constFirst().modId == QStringLiteral("examplemod"),
          "mixin 归属：mods.toml 的 modId");

    const QHash<QString, QByteArray> manifestDecl{
        {QStringLiteral("META-INF/MANIFEST.MF"),
         QByteArrayLiteral("Manifest-Version: 1.0\nMixinConfigs: examplemod.mixins.json,examplemod.access\n")}};
    owners = AgentMixinOwnership::fromDeclarations(manifestDecl, QStringLiteral("plain.jar"));
    check(owners.size() == 2, "mixin 归属：MANIFEST 的 MixinConfigs 也读",
          QString::number(owners.size()));
    check(owners.constFirst().modId.isEmpty(), "mixin 归属：读不到 mod id 时留空，不猜");

    check(AgentMixinOwnership::normalizeConfig(QStringLiteral("assets/Example.Mixins.JSON")) ==
              QStringLiteral("example.mixins"),
          "mixin 归属：归一化取文件名、去 .json、转小写",
          AgentMixinOwnership::normalizeConfig(QStringLiteral("assets/Example.Mixins.JSON")));
    check(AgentMixinOwnership::normalizeConfig(QStringLiteral("example.mixin.json")) ==
              QStringLiteral("example.mixin"),
          "mixin 归属：单数 .mixin.json 也归一化",
          AgentMixinOwnership::normalizeConfig(QStringLiteral("example.mixin.json")));

    // 真的读一个 JAR：扫描只认声明，不认文件名。
    QTemporaryDir modsDir;
    check(modsDir.isValid(), "mixin 归属：临时 mods 目录可用");
    const QString jarPath = modsDir.filePath(QStringLiteral("misleading-name-1.0.jar"));
    const bool made = makeFakeJar(jarPath,
                                  {{QStringLiteral("fabric.mod.json"),
                                    QByteArrayLiteral(R"({"id":"realfabricmod","mixins":["realfabricmod.mixins.json"]})")}});
    check(made, "mixin 归属：造出测试 JAR");
    if (made) {
        int skipped = 0;
        QString problem;
        const QList<AgentMixinOwnership::Entry> scanned =
            AgentMixinOwnership::scan(modsDir.path(), 50, &skipped, &problem);
        check(scanned.size() == 1, "mixin 归属：扫到一条声明",
              QString::number(scanned.size()));
        check(scanned.constFirst().modId == QStringLiteral("realfabricmod"),
              "mixin 归属：归属来自声明而不是文件名", scanned.constFirst().modId);
        check(scanned.constFirst().fileName == QStringLiteral("misleading-name-1.0.jar"),
              "mixin 归属：记下是哪个文件");
        check(skipped == 0, "mixin 归属：没有跳过的 JAR", QString::number(skipped));
    }
    int skipped = 0;
    QString problem;
    check(AgentMixinOwnership::scan(modsDir.filePath(QStringLiteral("missing")), 50, &skipped,
                                    &problem)
                  .isEmpty() &&
              !problem.isEmpty(),
          "mixin 归属：目录不存在时回空表并给原因");

    // ---------------------------------------------------------------- Fabric 依赖解析失败
    {
        // 真机那段文本（r138）：Fabric 把"谁要什么、缺什么、怎么补"都写在这几行里。
        const QStringList lines{
            QStringLiteral("[07:15:43] [main/ERROR]: Mod resolution failed"),
            QStringLiteral("[07:15:43] [main/ERROR]: Immediate reason: [HARD_DEP fabric-api "
                           "0.92.2+1.20.1 {depends minecraft @ [26.2,)}, HARD_DEP sodium-extra "
                           "0.5.4 {depends fabricloader @ [>=0.20.1,)}]"),
            QStringLiteral("[07:15:43] [main/ERROR]: Reason: [HARD_DEP fabric-api 0.92.2+1.20.1 "
                           "{depends minecraft @ [26.2,)}]"),
            QStringLiteral("[07:15:43] [main/ERROR]: Fix: add [add:fabric-api 0.92.2+1.20.1], "
                           "remove [remove:sodium-extra 0.5.4]")};
        const QString log = lines.join(QChar(10));  // 换行符用码点写，避开转义

        const AgentFabricResolution::Result parsed = AgentFabricResolution::parse(log);
        check(parsed.detected, "Fabric 解析：认出 Mod resolution failed");
        check(parsed.immediateReason.contains(QStringLiteral("HARD_DEP")),
              "Fabric 解析：拿到 Immediate reason", parsed.immediateReason);
        check(!parsed.problems.isEmpty(), "Fabric 解析：拆出依赖问题条目",
              QStringLiteral("[%1] ir=%2 | reason=%3 | fix=%4")
                  .arg(parsed.problems.size())
                  .arg(parsed.immediateReason.left(120), parsed.reason.left(80),
                       parsed.fixLine.left(80)));
        bool sawHardDep = false;
        bool sawMinecraftTarget = false;
        bool sawLoaderTarget = false;
        for (const AgentFabricResolution::Problem &item : parsed.problems) {
            if (item.relation == QStringLiteral("HARD_DEP")) sawHardDep = true;
            if (item.targetId == QStringLiteral("minecraft") &&
                item.targetConstraint.contains(QStringLiteral("26.2"))) {
                sawMinecraftTarget = true;
            }
            if (item.targetId == QStringLiteral("fabricloader") &&
                item.targetConstraint.contains(QStringLiteral("0.20.1"))) {
                sawLoaderTarget = true;
            }
        }
        check(sawHardDep, "Fabric 解析：relation 认成 HARD_DEP");
        check(sawMinecraftTarget, "Fabric 解析：读出 depends minecraft @ [26.2,)");
        check(sawLoaderTarget, "Fabric 解析：读出 depends fabricloader @ [>=0.20.1,)");
        check(parsed.modIds().contains(QStringLiteral("sodium-extra")),
              "Fabric 解析：涉及模组里有 sodium-extra", parsed.modIds().join(QStringLiteral(",")));
        check(!parsed.modIds().contains(QStringLiteral("minecraft")),
              "Fabric 解析：minecraft / fabricloader 不算模组");
        check(!parsed.fixes.isEmpty(), "Fabric 解析：拆出 Fix 动作",
              QString::number(parsed.fixes.size()));
        check(parsed.requiredIds().contains(QStringLiteral("fabric-api")),
              "Fabric 解析：add 那几条就是要补的",
              parsed.requiredIds().join(QStringLiteral(",")));

        // 进快照：不能再是 phase unknown / matchedRules 空。
        const AgentCrashSnapshot::Snapshot snapshot = build(log);
        const QJsonObject json = snapshot.json;
        check(json.value(QStringLiteral("crash")).toObject().value(QStringLiteral("phase")).toString() ==
                  QStringLiteral("mod_initialization"),
              "Fabric 快照：phase 认成 mod_initialization",
              json.value(QStringLiteral("crash")).toObject().value(QStringLiteral("phase")).toString());
        check(snapshot.matchedRuleIds.contains(QStringLiteral("FABRIC_MOD_RESOLUTION")),
              "Fabric 快照：matchedRules 里有 FABRIC_MOD_RESOLUTION",
              snapshot.matchedRuleIds.join(QStringLiteral(",")));
        const QJsonObject fabric = json.value(QStringLiteral("fabricResolution")).toObject();
        check(fabric.value(QStringLiteral("detected")).toBool(),
              "Fabric 快照：输出里带结构化解析结果");
        const QJsonArray suspects = json.value(QStringLiteral("suspects")).toArray();
        check(!suspects.isEmpty(), "Fabric 快照：给出嫌疑模组",
              QString::number(suspects.size()));
        bool topIsHighConfidence = false;
        if (!suspects.isEmpty()) {
            const QJsonObject first = suspects.at(0).toObject();
            topIsHighConfidence =
                first.value(QStringLiteral("confidence")).toDouble() > 0.6 &&
                first.value(QStringLiteral("role")).toString() != QStringLiteral("related");
        }
        check(topIsHighConfidence, "Fabric 快照：第一条嫌疑是候选而不是只是提到");

        // 没有这段话时不能凭空"识别"。
        const AgentFabricResolution::Result none =
            AgentFabricResolution::parse(QStringLiteral("[main/INFO]: Loading Minecraft 26.2"));
        check(!none.detected && none.problems.isEmpty(),
              "Fabric 解析：没有 Mod resolution failed 就不报");
    }

    // ---------------------------------------------------------------- C1-3：crashKey 统一口径
    {
        const QDateTime exitAt =
            QDateTime::fromString(QStringLiteral("2026-12-03T10:00:00Z"), Qt::ISODate);
        const QString reportKey = AgentCrashSnapshot::crashKey(
            QStringLiteral("inst-1"), QStringLiteral("crash-2026-12-03_10.00.00-client.txt"),
            exitAt);
        check(reportKey == QStringLiteral("inst-1|crash-2026-12-03_10.00.00-client.txt") &&
                  !AgentCrashSnapshot::isExitFallbackKey(reportKey),
              "crashKey：有报告时用 instanceId|reportId", reportKey);

        const QString exitKey =
            AgentCrashSnapshot::crashKey(QStringLiteral("inst-1"), QString(), exitAt);
        check(exitKey ==
                  QStringLiteral("inst-1|exit@%1").arg(exitAt.toUTC().toSecsSinceEpoch()) &&
                  AgentCrashSnapshot::isExitFallbackKey(exitKey),
              "crashKey：无报告时用 instanceId|exit@UTC秒", exitKey);

        check(AgentCrashSnapshot::crashKey(QString(), QStringLiteral("crash-1.txt"), exitAt)
                  .isEmpty(),
              "crashKey：缺实例 id 返回空串");
        check(AgentCrashSnapshot::crashKey(QStringLiteral("inst-1"), QString(), QDateTime())
                  .isEmpty(),
              "crashKey：报告和退出时间都缺时返回空串");
    }

    // ---------------------------------------------------------------- Forge FML 依赖失败结构化解析
    {
        const QString fmlCrash = QStringLiteral(
            "---- Minecraft Crash Report ----\n"
            "Time: 2026-12-19 21:24:37\n"
            "Description: Mod loading error has occurred\n\n"
            "java.lang.Exception: Mod Loading has failed\n"
            "\tat net.minecraftforge.logging.CrashReportExtender.dumpModLoadingCrashReport(CrashReportExtender.java:60)\n\n"
            "-- Head --\n"
            "Thread: Render thread\n"
            "Suspected Mods: NONE\n"
            "-- MOD entity_sound_features --\n"
            "Details:\n"
            "\tMod File: /<path>\n"
            "\tFailure message: Mod entity_sound_features requires entity_texture_features 7.2 or above\n"
            "\t\tCurrently, entity_texture_features is 7.1\n"
            "\tMod Version: 0.8.2\n"
            "-- MOD dummmmmmy --\n"
            "Details:\n"
            "\tMod File: /<path>\n"
            "\tFailure message: Mod dummmmmmy requires moonlight 1.20-2.16.19 or above\n"
            "\t\tCurrently, moonlight is 1.20-2.13.45\n"
            "\tMod Version: 1.20-2.0.11\n"
            "-- MOD fluidium --\n"
            "Details:\n"
            "\tMod File: /<path>\n"
            "\tFailure message: Mod fluidium requires duplicationless 1.1.5 or above\n"
            "\t\tCurrently, duplicationless is not installed\n"
            "\tMod Version: 1.20.1-1.4.0\n"
            "-- System Details --\n"
            "\tMinecraft Version: 1.20.1\n");
        const AgentCrashSnapshot::Parsed fmlParsed = AgentCrashSnapshot::parse(fmlCrash);
        check(fmlParsed.exception == QStringLiteral("java.lang.Exception"),
              "FML 解析：简单类名为 Exception 的 java.lang.Exception 也能识别",
              fmlParsed.exception);
        check(fmlParsed.suspectedMods.isEmpty(),
              "FML 解析：Suspected Mods: NONE 不当成真实模组",
              fmlParsed.suspectedMods.join(QStringLiteral(",")));
        check(fmlParsed.modLoadingFailures.size() == 3,
              "FML 解析：抽齐 3 段 -- MOD xxx -- 失败记录",
              QString::number(fmlParsed.modLoadingFailures.size()));
        if (fmlParsed.modLoadingFailures.size() == 3) {
            check(fmlParsed.modLoadingFailures.at(0).requiredModId ==
                          QStringLiteral("entity_texture_features") &&
                      fmlParsed.modLoadingFailures.at(0).currentVersion == QStringLiteral("7.1"),
                  "FML 解析：结构化抽出前置 id 与当前版本");
            check(fmlParsed.modLoadingFailures.at(1).requiredModId ==
                          QStringLiteral("moonlight") &&
                      fmlParsed.modLoadingFailures.at(1).requiredRange.contains(
                          QStringLiteral("1.20-2.16.19")),
                  "FML 解析：带游戏版本前缀的约束完整保留");
            check(fmlParsed.modLoadingFailures.at(2).requiredModId ==
                          QStringLiteral("duplicationless") &&
                      fmlParsed.modLoadingFailures.at(2).currentVersion ==
                          QStringLiteral("not installed"),
                  "FML 解析：未安装依赖记为 not installed");
        }
        const AgentCrashSnapshot::Snapshot fmlSnapshot = build(fmlCrash);
        const QJsonObject fmlJson = fmlSnapshot.json;
        check(fmlJson.value(QStringLiteral("modLoadingFailures")).toArray().size() == 3,
              "FML 快照：输出结构化 modLoadingFailures 数组");
        check(suspectFor(fmlJson, QStringLiteral("NONE")).isEmpty(),
              "FML 快照：suspects 不含占位词 NONE");
        check(suspectFor(fmlJson, QStringLiteral("entity_texture_features"))
                      .value(QStringLiteral("role"))
                      .toString() == QStringLiteral("candidate"),
              "FML 快照：缺失/过旧的前置进入 candidate 嫌疑列表");
        const QString fmlExcerpt = fmlJson.value(QStringLiteral("evidence"))
                                       .toArray()
                                       .first()
                                       .toObject()
                                       .value(QStringLiteral("excerpt"))
                                       .toString();
        check(fmlExcerpt.contains(QStringLiteral("entity_texture_features")) &&
                  fmlExcerpt.contains(QStringLiteral("duplicationless")),
              "FML 快照：证据摘录直接带出失败约束", fmlExcerpt);
    }

    // ---------------------------------------------------------------- Part C：loaderVersion 尾巴与陈旧报告嫌疑版本
    {
        const QString classpathLog =
            QStringLiteral("[16:03:13] [main/INFO]: Classpath: "
                           "\"C:\\game\\libraries\\net\\fabricmc\\fabric-loader\\0.19.5\\"
                           "fabric-loader-0.19.5.jar\"");
        const AgentCrashSnapshot::Parsed classpathParsed =
            AgentCrashSnapshot::parse(classpathLog);
        check(classpathParsed.environment.loaderVersion == QStringLiteral("0.19.5"),
              "崩溃解析：fabric-loader-0.19.5.jar 的加载器版本不带尾巴的点",
              classpathParsed.environment.loaderVersion);

        const QString staleReport = QStringLiteral(
            "---- Minecraft Crash Report ----\n"
            "Time: 2026-11-27 14:55:21\n"
            "Description: Exception in server tick loop\n\n"
            "java.lang.OutOfMemoryError: Java heap space\n\n"
            "Fabric Mods:\n"
            "\tgca: gugle-carpet-addition 2.12.10-mc26.2+build.105\n"
            "\tsodium: Sodium 0.9.4-beta.1+mc26.2\n"
            "\tfabricloader: Fabric Loader 0.19.5\n");
        const QString currentLog = QStringLiteral(
            "[16:03:13] [main/INFO]: Loading Minecraft 26.2 with Fabric Loader 0.19.5\n"
            "[16:03:13] [main/INFO]: Classpath: "
            "\"C:\\game\\libraries\\net\\fabricmc\\fabric-loader\\0.19.5\\"
            "fabric-loader-0.19.5.jar\"\n"
            "[16:03:13] [main/ERROR]: Mod resolution failed\n"
            "[16:03:13] [main/INFO]: Immediate reason: [HARD_DEP iris 1.11.4+mc26.2 "
            "{depends sodium @ [0.9.x]}, NEG_HARD_DEP sodium 0.9.4+mc26.2 "
            "{breaks iris @ [<=1.11.4]}, ROOT_FORCELOAD_SINGLE iris 1.11.4+mc26.2]\n"
            "[16:03:13] [main/INFO]: Reason: [NEG_HARD_DEP sodium 0.9.4+mc26.2 "
            "{breaks iris @ [<=1.11.4]}, HARD_DEP gca 2.12.7-mc26.3-snapshot-9+build.96 "
            "{depends minecraft @ [>=26.3-]}]\n"
            "net.fabricmc.loader.impl.FormattedException: Some of your mods are incompatible "
            "with the game or each other!\n");
        AgentCrashSnapshot::SnapshotInput input;
        input.parsed = AgentCrashSnapshot::parse(staleReport + QLatin1Char('\n') + currentLog);
        input.rules = AgentKnowledge::loadCrashRules();
        input.sourceKind = QStringLiteral("crash-report");
        input.sourceLabel = QStringLiteral("tests/meta/agent");
        input.reportStale = true;
        input.currentLaunchText = currentLog;
        const AgentCrashSnapshot::Snapshot snapshot = AgentCrashSnapshot::build(input);
        const QJsonObject json = snapshot.json;
        check(json.value(QStringLiteral("environment")).toObject()
                      .value(QStringLiteral("loaderVersion")).toString() ==
                  QStringLiteral("0.19.5"),
              "崩溃快照：environment.loaderVersion 去掉尾巴的点",
              json.value(QStringLiteral("environment")).toObject()
                  .value(QStringLiteral("loaderVersion")).toString());
        check(ruleIds(json).contains(QStringLiteral("FABRIC_MOD_RESOLUTION")) &&
                  !ruleIds(json).contains(QStringLiteral("HEAP_OOM")),
              "崩溃快照：陈旧 OOM 报告不把 HEAP_OOM 混进当前解析失败",
              ruleIds(json).join(QStringLiteral(",")));
        const QJsonObject irisSuspect = suspectFor(json, QStringLiteral("iris"));
        const QJsonObject sodiumSuspect = suspectFor(json, QStringLiteral("sodium"));
        const QJsonObject gcaSuspect = suspectFor(json, QStringLiteral("gca"));
        check(irisSuspect.value(QStringLiteral("version")).toString() ==
                  QStringLiteral("1.11.4+mc26.2") &&
                  sodiumSuspect.value(QStringLiteral("version")).toString() ==
                      QStringLiteral("0.9.4+mc26.2") &&
                  gcaSuspect.value(QStringLiteral("version")).toString() ==
                      QStringLiteral("2.12.7-mc26.3-snapshot-9+build.96"),
              "崩溃快照：suspects 版本按当前启动日志的解析失败重算",
              QStringLiteral("%1 / %2 / %3")
                  .arg(irisSuspect.value(QStringLiteral("version")).toString(),
                       sodiumSuspect.value(QStringLiteral("version")).toString(),
                       gcaSuspect.value(QStringLiteral("version")).toString()));
        const QString irisBasis = irisSuspect.value(QStringLiteral("confidenceBasis")).toString();
        const QString sodiumBasis = sodiumSuspect.value(QStringLiteral("confidenceBasis")).toString();
        const QString gcaBasis = gcaSuspect.value(QStringLiteral("confidenceBasis")).toString();
        check(!irisBasis.isEmpty() && !irisBasis.contains(QStringLiteral("HEAP_OOM")) &&
                  irisBasis.contains(QStringLiteral("FABRIC_MOD_RESOLUTION")) &&
                  !sodiumBasis.contains(QStringLiteral("HEAP_OOM")) &&
                  !gcaBasis.contains(QStringLiteral("HEAP_OOM")),
              "崩溃快照：suspects 的 confidenceBasis 只写当前规则，不混陈旧 OOM",
              QStringLiteral("%1 | %2 | %3").arg(irisBasis, sodiumBasis, gcaBasis));
    }
}
