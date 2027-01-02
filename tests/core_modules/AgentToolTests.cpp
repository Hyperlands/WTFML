/**
 * @file AgentToolTests.cpp
 * @brief 文件工具引擎：目录元数据、完整清单确认、读/写审批、拒绝不改盘、对象变化拒绝、
 *        artifact 本地原始存档不可读、schema/路径攻击。
 */

#include "Support.hpp"

#include "agent/AgentArtifactStore.hpp"
#include "agent/AgentBackupIndex.hpp"
#include "agent/AgentCommandTools.hpp"
#include "agent/AgentCompositeToolEngine.hpp"
#include "agent/AgentFileToolEngine.hpp"
#include "agent/AgentGameToolEngine.hpp"
#include "agent/AgentInstanceLock.hpp"
#include "agent/AgentRedaction.hpp"
#include "agent/AgentLauncherTools.hpp"
#include "agent/AgentModToolEngine.hpp"
#include "agent/AgentOperationReportTools.hpp"
#include "agent/AgentPlayToolEngine.hpp"
#include "agent/AgentJfrToolEngine.hpp"
#include "agent/AgentPerfToolEngine.hpp"
#include "agent/AgentRepairToolEngine.hpp"
#include "agent/AgentRepairTransaction.hpp"
#include "agent/AgentSkill.hpp"
#include "agent/AgentSkillToolEngine.hpp"
#include "agent/AgentTestLaunchToolEngine.hpp"
#include "agent/AgentTool.hpp"
#include "agent/AgentWebTools.hpp"
#include "agent/AgentWorkflowEngine.hpp"
#include "agent/AgentWorkspaceStore.hpp"
#include "manage/BackupFiles.hpp"
#include "util/AppPaths.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QSet>
#include <QTemporaryDir>
#include <QTranslator>

#include <functional>

namespace {
Agent::ToolCall callFor(const QString &name, const QJsonObject &arguments) {
    Agent::ToolCall call;
    call.id = QStringLiteral("call-1");
    call.name = name;
    call.arguments = arguments;
    return call;
}
}  // namespace

void runAgentToolTests() {
    QTemporaryDir fixture;
    const QString root = fixture.path() + QStringLiteral("/instance");
    QDir().mkpath(root + QStringLiteral("/config"));
    QFile config(root + QStringLiteral("/config/a.toml"));
    check(config.open(QIODevice::WriteOnly), "工具：造一个配置文件", config.fileName());
    config.write("maxMemory = 4096\n");
    config.close();
    QFile other(root + QStringLiteral("/notes.txt"));
    check(other.open(QIODevice::WriteOnly), "工具：造一个带口令的便签", other.fileName());
    other.write("password=super-secret-value\n");
    other.close();

    // 写前备份落在当前游戏文件夹的 cache/backups/files：指到临时目录，收尾还原。
    const QString originalGameDir = AppPaths::minecraftDir();
    AppPaths::setMinecraftDir(fixture.path());
    struct GameDirGuard {
        QString dir;
        ~GameDirGuard() { AppPaths::setMinecraftDir(dir); }
    } gameDirGuard{originalGameDir};
    AgentArtifactStore artifacts(fixture.path() + QStringLiteral("/artifacts"));
    AgentFileTools files(true);
    const AgentToolContext context{QStringLiteral("s1"), QStringLiteral("inst-1"),
                                   QStringLiteral("实例 1"),
                                   AgentInstanceLocks::gameRootId(fixture.path()), root,
                                   QStringLiteral("api.example.com"), false};
    AgentFileToolEngine engine(&files, &artifacts, [context](QString *) { return context; });

    check(AgentToolRegistry::builtins().size() >= 5, "工具：Stage 1B 注册了文件工具");
    check(AgentToolRegistry::wireName(QStringLiteral("fs.read")) == QStringLiteral("fs_read") &&
              AgentToolRegistry::internalName(QStringLiteral("fs_read")) ==
                  QStringLiteral("fs.read"),
          "工具：内部点号名映射成 OpenAI 允许的线上名");
    for (const AgentToolSpec &spec : AgentToolRegistry::builtins()) {
        const QString wire = AgentToolRegistry::wireName(spec.name);
        check(!wire.contains(QLatin1Char('.')) &&
                  QRegularExpression(QStringLiteral("^[A-Za-z0-9_-]+$")).match(wire).hasMatch(),
              QStringLiteral("工具：线上 function name 合规 %1").arg(wire));
    }
    {
        // #502-4：注册表改成按索引缓存后，线上名 / 内部名 / spec 仍一一对应；没登记的名字照旧原样回。
        QStringList mismatched;
        for (const AgentToolSpec &spec : AgentToolRegistry::builtins()) {
            const QString wire = AgentToolRegistry::wireName(spec.name);
            if (AgentToolRegistry::internalName(wire) != spec.name) mismatched.append(spec.name);
            if (AgentToolRegistry::internalName(spec.name) != spec.name) mismatched.append(spec.name);
            if (AgentToolRegistry::find(wire).name != spec.name) mismatched.append(spec.name);
        }
        check(mismatched.isEmpty(), "#502-4 注册表索引：线上名与内部名一一对应",
              mismatched.join(QStringLiteral(", ")));
        check(AgentToolRegistry::internalName(QStringLiteral("workflow_requestBudget")) ==
                  QStringLiteral("workflow.requestBudget") &&
              AgentToolRegistry::internalName(QStringLiteral("mcp__x__y")) ==
                  QStringLiteral("mcp__x__y") &&
              AgentToolRegistry::find(QStringLiteral("mcp__x__y")).name.isEmpty(),
              "#502-4 注册表索引：执行控制器那两条与 MCP 名字照旧");
    }
    const AgentToolResult wireRead = engine.invoke(callFor(
        QStringLiteral("fs_read"),
        QJsonObject{{QStringLiteral("path"), QStringLiteral("config/a.toml")}}));
    check(wireRead.status == AgentToolResult::Status::ApprovalRequired,
          "工具：模型用线上名 fs_read 也能路由到 fs.read");
    engine.cancelPending();
    QString problem;
    const AgentToolSpec writeSpec = AgentToolRegistry::find(QStringLiteral("fs.write"));
    check(!writeSpec.name.isEmpty(), "工具：fs.write schema 存在");
    check(!AgentToolRegistry::validateArguments(
              writeSpec.schema,
              QJsonObject{{QStringLiteral("path"), QStringLiteral("config/a.toml")},
                          {QStringLiteral("content"), QStringLiteral("x")},
                          {QStringLiteral("unknown"), 1}},
              &problem),
          "工具：schema 拒绝未知字段");
    check(problem.contains(QStringLiteral("Allowed fields")) &&
              problem.contains(QStringLiteral("content")) &&
              problem.contains(QStringLiteral("workspaceId")),
          "工具：未知字段报错列出这个工具收哪些字段", problem);
    check(!AgentToolRegistry::validateArguments(
              writeSpec.schema,
              QJsonObject{{QStringLiteral("path"), QStringLiteral("config/a.toml")}},
              &problem),
          "工具：schema 拒绝缺少必填字段");
    check(engine.invoke(callFor(QStringLiteral("fs.nope"), {})).ok() == false,
          "工具：未知工具报错");

    // A4：未知字段的报错要说清怎么改 —— 最接近的合法字段、这个字段实际属于哪个工具、
    // 以及一份按 schema 生成的「改对后的完整参数」示例。只说「不认这个」模型只能换个写法再撞。
    {
        QString advice;
        check(!AgentToolRegistry::validateArguments(
                  writeSpec.schema,
                  QJsonObject{{QStringLiteral("path"), QStringLiteral("config/a.toml")},
                              {QStringLiteral("content"), QStringLiteral("x")},
                              {QStringLiteral("contents"), QStringLiteral("y")}},
                  &advice),
              "工具：拼错的字段照旧被拒");
        check(advice.contains(QStringLiteral("Did you mean content?")) &&
                  advice.contains(QStringLiteral("Corrected example:")) &&
                  advice.contains(QStringLiteral("workspaceId")),
              "工具：未知字段报错给出最接近的合法字段与改对后的完整参数示例", advice);

        const AgentToolSpec searchSpec = AgentToolRegistry::find(QStringLiteral("logs.search"));
        QString crossProblem;
        check(!searchSpec.name.isEmpty() &&
                  !AgentToolRegistry::validateArguments(
                      searchSpec,
                      QJsonObject{{QStringLiteral("query"), QStringLiteral("mixin")},
                                  {QStringLiteral("contextLines"), 2}},
                      &crossProblem) &&
                  crossProblem.contains(QStringLiteral("artifact.search")) &&
                  crossProblem.contains(QStringLiteral("not of this tool")),
              "工具：把别的工具的字段写进来，报错点名它属于哪个工具", crossProblem);

        const AgentToolSpec javaSpec = AgentToolRegistry::find(QStringLiteral("java.list"));
        QString javaProblem;
        check(!javaSpec.name.isEmpty() &&
                  !AgentToolRegistry::validateArguments(
                      javaSpec, QJsonObject{{QStringLiteral("details"), true}}, &javaProblem) &&
                  javaProblem.contains(QStringLiteral("takes no arguments")),
              "工具：不收参数的工具收到字段时报错说清", javaProblem);

        // 别名：只读/联网读工具直接接受并记一笔，写类工具照旧拒绝。
        const AgentToolSpec rangeSpec = AgentToolRegistry::find(QStringLiteral("logs.readRange"));
        QJsonArray notes;
        const QJsonObject canonical = AgentToolRegistry::canonicalArguments(
            rangeSpec,
            QJsonObject{{QStringLiteral("startLine"), 1}, {QStringLiteral("lines"), 20}}, &notes);
        QString aliasProblem;
        check(canonical.contains(QStringLiteral("lineCount")) &&
                  !canonical.contains(QStringLiteral("lines")) &&
                  canonical.value(QStringLiteral("lineCount")).toInt() == 20 &&
                  notes.size() == 1 &&
                  notes.first().toString().contains(QStringLiteral("lines")) &&
                  AgentToolRegistry::validateArguments(rangeSpec, canonical, &aliasProblem),
              "工具：只读工具接受别名、改回正名并记一笔", aliasProblem);
        QJsonArray bothNotes;
        const QJsonObject keptCanonical = AgentToolRegistry::canonicalArguments(
            rangeSpec,
            QJsonObject{{QStringLiteral("startLine"), 1},
                        {QStringLiteral("lineCount"), 5},
                        {QStringLiteral("lines"), 20}},
            &bothNotes);
        check(keptCanonical.value(QStringLiteral("lineCount")).toInt() == 5 &&
                  !keptCanonical.contains(QStringLiteral("lines")) && bothNotes.size() == 1,
              "工具：正名已经给了时别名丢弃并记一笔");
        AgentToolSpec aliasedWrite = writeSpec;
        aliasedWrite.argAliases = {{QStringLiteral("contents"), QStringLiteral("content")}};
        QJsonArray writeNotes;
        const QJsonObject unchanged = AgentToolRegistry::canonicalArguments(
            aliasedWrite,
            QJsonObject{{QStringLiteral("path"), QStringLiteral("config/a.toml")},
                        {QStringLiteral("content"), QStringLiteral("x")},
                        {QStringLiteral("contents"), QStringLiteral("y")}},
            &writeNotes);
        QString writeAliasProblem;
        check(unchanged.contains(QStringLiteral("contents")) && writeNotes.isEmpty() &&
                  !AgentToolRegistry::validateArguments(aliasedWrite, unchanged,
                                                        &writeAliasProblem) &&
                  writeAliasProblem.contains(QStringLiteral("read-only tools")),
              "工具：写类工具不收别名，照旧拒绝并说清正名", writeAliasProblem);

        // P0：可选字段传 null 视为省略并可剥离；必填字段传 null 仍拒绝；boolean 字段拒字符串。
        const QJsonObject nullArgs{{QStringLiteral("query"), QStringLiteral("Mixin")},
                                   {QStringLiteral("source"), QJsonValue::Null},
                                   {QStringLiteral("before"), QJsonValue::Null}};
        QString nullProblem;
        check(AgentToolRegistry::validateArguments(searchSpec, nullArgs, &nullProblem),
              "P0：可选字段传 null 通过校验", nullProblem);
        const QJsonObject stripped = AgentToolRegistry::stripNullOptionals(searchSpec.schema, nullArgs);
        check(stripped.contains(QStringLiteral("query")) &&
                  !stripped.contains(QStringLiteral("source")) &&
                  !stripped.contains(QStringLiteral("before")),
              "P0：stripNullOptionals 剥离可选 null 字段");
        QString reqNullProblem;
        check(!AgentToolRegistry::validateArguments(
                  searchSpec,
                  QJsonObject{{QStringLiteral("query"), QJsonValue::Null}}, &reqNullProblem),
              "P0：必填字段传 null 仍被拒", reqNullProblem);
        const AgentToolSpec modToggleSpec = AgentToolRegistry::find(QStringLiteral("mods.setEnabled"));
        QString boolProblem;
        check(!AgentToolRegistry::validateArguments(
                  modToggleSpec,
                  QJsonObject{{QStringLiteral("fileName"), QStringLiteral("a.jar")},
                              {QStringLiteral("enabled"), QStringLiteral("true")}},
                  &boolProblem) &&
                  boolProblem.contains(QStringLiteral("boolean")),
              "P0：boolean 字段拒绝字符串 \"true\"", boolProblem);

        // P0：settings.set 布尔/整数 value 归一化为字符串，浮点/对象/null 仍被拒。
        const AgentToolSpec setSpec = AgentToolRegistry::find(QStringLiteral("settings.set"));
        const QJsonObject normBool = AgentToolRegistry::normalizeToolArguments(
            QStringLiteral("settings.set"),
            QJsonObject{{QStringLiteral("key"), QStringLiteral("memory.auto")},
                        {QStringLiteral("value"), true}});
        const QJsonObject normInt = AgentToolRegistry::normalizeToolArguments(
            QStringLiteral("settings.set"),
            QJsonObject{{QStringLiteral("key"), QStringLiteral("memory.xmx")},
                        {QStringLiteral("value"), 6144}});
        const QJsonObject normFloat = AgentToolRegistry::normalizeToolArguments(
            QStringLiteral("settings.set"),
            QJsonObject{{QStringLiteral("key"), QStringLiteral("memory.xmx")},
                        {QStringLiteral("value"), 6144.5}});
        QString setProblem;
        check(normBool.value(QStringLiteral("value")).toString() == QLatin1String("true") &&
                  AgentToolRegistry::validateArguments(setSpec, normBool, &setProblem) &&
                  normInt.value(QStringLiteral("value")).toString() == QLatin1String("6144") &&
                  AgentToolRegistry::validateArguments(setSpec, normInt, &setProblem) &&
                  !AgentToolRegistry::validateArguments(setSpec, normFloat, &setProblem),
              "P0：settings.set 接受 bool/int 归一化，仍拒绝浮点", setProblem);
    }

    const AgentToolResult list =
        engine.invoke(callFor(QStringLiteral("fs.list"),
                              QJsonObject{{QStringLiteral("path"), QStringLiteral(".")}}));
    check(list.status == AgentToolResult::Status::Ok, "工具：fs.list 自动执行", list.summary);
    const QByteArray listJson = QJsonDocument(list.data).toJson();
    check(!listJson.contains("a.toml") && !listJson.contains("notes.txt"),
          "工具：fs.list 不返回文件名", QString::fromUtf8(listJson));
    check(list.data.value(QStringLiteral("files")).toInt() >= 0, "工具：fs.list 返回数量");

    // #290 模型常把路径写成启动器视角的 `versions/<实例名>/…`，而这些工具的根就是实例目录
    // 本身：照原样拼会得到两层 `versions/<实例名>`。只剥根目录自己那一层。
    {
        const AgentFileReadResult direct = files.read(root, QStringLiteral("config/a.toml"), 0);
        const AgentFileReadResult prefixed =
            files.read(root, QStringLiteral("versions/instance/config/a.toml"), 0);
        check(direct.ok && prefixed.ok && prefixed.sha256 == direct.sha256,
              "#290 fs.read：versions/<实例名>/ 前缀剥掉，读到同一份文件",
              prefixed.error.message);
        const AgentFileReadResult other =
            files.read(root, QStringLiteral("versions/other-instance/config/a.toml"), 0);
        check(!other.ok, "#290 fs.read：别的实例名的 versions/ 前缀不剥，照旧读不到");
        const AgentDirMetadata prefixedRoot = files.list(root, QStringLiteral("versions/instance"));
        check(prefixedRoot.exists && prefixedRoot.fileCount == 1 && prefixedRoot.directoryCount == 1,
              "#290 fs.list：versions/<实例名> 本身按实例根处理", prefixedRoot.summary);
        check(AgentFileTools::relativeToInstanceRoot(root, QStringLiteral("versions/instance")) ==
                  QString() &&
                  AgentFileTools::relativeToInstanceRoot(root, QStringLiteral("mods/a.jar")) ==
                      QStringLiteral("mods/a.jar"),
              "#290 路径归一：剥完是空串 = 实例根，别的路径原样");
        // #294-5：根目录带尾斜杠（启动器拼路径时常这么写）、Windows 上大小写不同，都要剥得掉。
        const QString rootWithSlash = root + QStringLiteral("/");
        check(AgentFileTools::relativeToInstanceRoot(rootWithSlash,
                                                     QStringLiteral("versions/instance/config/a.toml")) ==
                  QStringLiteral("config/a.toml"),
              "#294-5 路径归一：根带尾斜杠时照旧剥前缀",
              AgentFileTools::relativeToInstanceRoot(rootWithSlash,
                                                     QStringLiteral("versions/instance/config/a.toml")));
        check(AgentFileTools::relativeToInstanceRoot(root,
                                                     QStringLiteral("versions/INSTANCE/config/a.toml")) ==
                  QStringLiteral("config/a.toml"),
              "#294-5 路径归一：Windows 上大小写不同也剥得掉",
              AgentFileTools::relativeToInstanceRoot(root,
                                                     QStringLiteral("versions/INSTANCE/config/a.toml")));
        check(AgentFileTools::relativeToInstanceRoot(root + QStringLiteral("\\"),
                                                     QStringLiteral("versions/instance")) == QString(),
              "#294-5 路径归一：根带反斜杠尾分隔符时同样认");
    }

    // #303：fs.listNames / fs.list / fs.read 共用一套解析。以前 listNames 自己走一条，
    // 同一个 `versions` 在 fs.list 里成功、在 fs.listNames 里报 not_found。
    {
        AgentWinPath::Info info;
        QString resolved;
        QString problem;
        QString errorCode;
        check(AgentFileTools::resolveInstancePath(root, QStringLiteral("versions/instance"), true,
                                                  &info, &resolved, &problem, &errorCode) &&
                  resolved.isEmpty() && info.isDirectory,
              "★ #303 解析：versions/<实例名> 在四个工具里都当实例根",
              problem);
        check(AgentFileTools::resolveInstancePath(root, QStringLiteral("./config"), true, &info,
                                                  &resolved, &problem, &errorCode) &&
                  (resolved == QStringLiteral("config") ||
                   resolved == QStringLiteral("./config")) &&
                  info.isDirectory,
              "★ #303 解析：前导 ./ 的写法照旧能解析（交回实际解析到的相对路径）",
              resolved);
        check(!AgentFileTools::resolveInstancePath(root, QStringLiteral("versions"), true, &info,
                                                   &resolved, &problem, &errorCode) &&
                  errorCode == QStringLiteral("not_found"),
              "★ #303 解析：游戏目录那一层 versions/ 不在实例根下，回 not_found",
              errorCode);

        // 报错里写清解析到哪个相对路径、相对哪个根。
        const AgentToolResult viaNames = engine.invoke(callFor(
            QStringLiteral("fs.listNames"),
            QJsonObject{{QStringLiteral("path"), QStringLiteral("versions")}}));
        check(viaNames.status == AgentToolResult::Status::Error &&
                  viaNames.summary.contains(QStringLiteral("versions")) &&
                  viaNames.summary.contains(QStringLiteral("锁定实例")) &&
                  viaNames.summary.contains(QStringLiteral("不是游戏目录")),
              "★ #303 fs.listNames：报错写明解析到的相对路径与根",
              viaNames.summary);
        const AgentToolResult viaList = engine.invoke(callFor(
            QStringLiteral("fs.list"),
            QJsonObject{{QStringLiteral("path"), QStringLiteral("versions")}}));
        check(viaList.status == AgentToolResult::Status::Error &&
                  viaList.data.value(QStringLiteral("errorCode")).toString() ==
                      QStringLiteral("not_found") &&
                  viaNames.data.value(QStringLiteral("errorCode")).toString() ==
                      viaList.data.value(QStringLiteral("errorCode")).toString(),
              "★ #303 fs.list 与 fs.listNames：同一个路径给同一个码",
              viaList.summary);

        // 实例目录里真有一份时，列目录与读文件走的是同一个根。
        QDir().mkpath(root + QStringLiteral("/versions/instance"));
        QFile versionJson(root + QStringLiteral("/versions/instance/hyperlands.json"));
        if (versionJson.open(QIODevice::WriteOnly)) {
            versionJson.write("{\"id\":\"hyperlands\"}");
            versionJson.close();
        }
        const AgentToolResult listOk = engine.invoke(callFor(
            QStringLiteral("fs.list"),
            QJsonObject{{QStringLiteral("path"), QStringLiteral("versions/instance")}}));
        check(listOk.status == AgentToolResult::Status::Ok &&
                  listOk.data.value(QStringLiteral("entries")).toInt() >= 1,
              "★ #303 fs.list：实例里的 versions/<实例名> 目录列得出来",
              listOk.summary);
    }

    // #290 进了 schema 的工具都得有引擎认：注册表里登记了、却没有任何引擎 handles() 的名字，
    // 模型看得见却调不动（调用只拿到一句「工具未实现」）。
    {
        const auto context = [](QString *) { return AgentToolContext{}; };
        AgentFileTools files;
        AgentArtifactStore artifacts;
        AgentFileToolEngine fileEngine(&files, &artifacts, context);
        AgentLauncherTools launcherTools(nullptr, context);
        AgentModToolEngine modTools(nullptr, nullptr, context);
        AgentRepairToolEngine repairTools(nullptr, nullptr, context);
        AgentTestLaunchToolEngine testLaunch(nullptr, context);
        AgentWorkflowEngine workflowEngine(nullptr);
        AgentSkillToolEngine skillEngine;
        AgentPlayToolEngine playTools(nullptr);
        // 游戏内提问（#204）：三个 `game.*` 只读工具，宿主没接上时一律报「宿主未接入」。
        AgentGameToolEngine gameTools(nullptr);
        AgentWebTools webTools(nullptr);
        AgentCommandTools commandTools;
        AgentOperationReportTools operationReportTools(nullptr, {});
        // 运行中进程的只读取样（`perf.sample`）与 JFR 录制（`perf.jfr`）。
        AgentPerfToolEngine perfTools(nullptr, context);
        AgentJfrToolEngine jfrTools(nullptr, context);
        const QList<AgentToolEngine *> engines{&fileEngine, &launcherTools, &modTools, &repairTools,
                                              &testLaunch, &workflowEngine, &skillEngine, &playTools,
                                              &gameTools, &webTools, &commandTools,
                                              &operationReportTools, &perfTools, &jfrTools};
        QStringList unhandled;
        for (const AgentToolSpec &spec : AgentToolRegistry::builtins()) {
            bool handled = false;
            for (const AgentToolEngine *engine : engines) {
                if (engine->handles(spec.name)) {
                    handled = true;
                    break;
                }
            }
            if (!handled) unhandled.append(spec.name);
        }
        check(unhandled.isEmpty(), "#290 注册表里的每个工具都有引擎认（未实现的不进 schema）",
              unhandled.join(QStringLiteral(", ")));

        // #317 工具定义压缩：发给模型的那一份去掉纯校验用的长度/下限约束，本地校验照旧用完整
        // schema。逐条查：建模模型视图里没有 maxLength / minLength，也没有 0/1 的 minimum。
        QStringList leaked;
        int fullBytes = 0;
        int modelBytes = 0;
        for (const AgentToolSpec &spec : AgentToolRegistry::builtins()) {
            const QJsonObject full = spec.schema;
            const QJsonObject model = AgentToolRegistry::modelSchema(full);
            fullBytes += int(QJsonDocument(full).toJson(QJsonDocument::Compact).size());
            modelBytes += int(QJsonDocument(model).toJson(QJsonDocument::Compact).size());
            const auto walk = [](const QJsonValue &value, const auto &self) -> QStringList {
                QStringList names;
                if (value.isObject()) {
                    const QJsonObject object = value.toObject();
                    for (auto it = object.begin(); it != object.end(); ++it) {
                        const QString key = it.key();
                        const bool number = it.value().isDouble() &&
                                            (it.value().toDouble() == 0.0 ||
                                             it.value().toDouble() == 1.0);
                        if (key == QStringLiteral("maxLength") ||
                            key == QStringLiteral("minLength") ||
                            (number && (key == QStringLiteral("minimum") ||
                                        key == QStringLiteral("minItems")))) {
                            names.append(key);
                        }
                        names.append(self(it.value(), self));
                    }
                } else if (value.isArray()) {
                    for (const QJsonValue &item : value.toArray()) {
                        names.append(self(item, self));
                    }
                }
                return names;
            };
            const QStringList left = walk(model, walk);
            if (!left.isEmpty()) {
                leaked.append(spec.name + QLatin1Char(':') + left.join(QLatin1Char(',')));
            }
            // 去掉约束不改变模型视图里真正决定怎么填的东西：非空 required 与 enum 原样保留；
            // 空 required 与 additionalProperties: false 属于默认冗余，裁掉（#502-4）。
            const QJsonArray fullRequired = full.value(QStringLiteral("required")).toArray();
            const QJsonArray modelRequired = model.value(QStringLiteral("required")).toArray();
            if (fullRequired.isEmpty()
                    ? model.contains(QStringLiteral("required"))
                    : modelRequired != fullRequired) {
                leaked.append(spec.name + QStringLiteral(":required"));
            }
            if (model.contains(QStringLiteral("additionalProperties")) &&
                !full.value(QStringLiteral("additionalProperties")).toBool(true)) {
                leaked.append(spec.name + QStringLiteral(":additionalProperties"));
            }
        }
        check(leaked.isEmpty(), "#317 模型视图的 schema 不含纯校验约束（maxLength / 0/1 minimum）",
              leaked.join(QStringLiteral(", ")));
        check(modelBytes < fullBytes,
              "#502-4 模型视图比完整 schema 小（约束说明用最短写法，冗余关键字裁掉）",
              QStringLiteral("%1 -> %2 字节").arg(fullBytes).arg(modelBytes));

        // 参数超长时本地校验仍然拒绝 —— 长度上限只是不发给模型，不是取消校验。
        const AgentToolSpec fsReadSpec = AgentToolRegistry::find(QStringLiteral("fs.read"));
        QString tooLongProblem;
        check(fsReadSpec.schema.value(QStringLiteral("properties"))
                  .toObject()
                  .value(QStringLiteral("path"))
                  .toObject()
                  .contains(QStringLiteral("maxLength")),
              "#317 fs.read 完整 schema 里仍有 path 的 maxLength");
        check(!AgentToolRegistry::validateArguments(
                  fsReadSpec.schema,
                  QJsonObject{{QStringLiteral("path"), QString(2000, QLatin1Char('a'))}},
                  &tooLongProblem),
              "#317 参数超长时本地校验仍拒绝（模型视图删了 maxLength 不代表不校验）",
              tooLongProblem);
        check(tooLongProblem.contains(QStringLiteral("maxLength")),
              "#317 超长的拒绝理由点名 maxLength", tooLongProblem);
        // 阶段 C：只说「超了」模型不知道要缩到多少，报错里带上实际长度与上限。
        check(tooLongProblem.contains(QStringLiteral("2000 > 1024")),
              "超长的拒绝理由带实际长度与上限", tooLongProblem);
        // 模型视图不发关键字，但上限数字要说给模型听：写进该字段的 description。
        const QJsonObject modelPath = AgentToolRegistry::modelSchema(fsReadSpec.schema)
                                          .value(QStringLiteral("properties"))
                                          .toObject()
                                          .value(QStringLiteral("path"))
                                          .toObject();
        check(modelPath.value(QStringLiteral("description")).toString().contains(
                  QStringLiteral("1024")),
              "模型视图的 description 写明长度上限",
              modelPath.value(QStringLiteral("description")).toString());
        // 本来就填不满的大上限不写进 description，免得白占上下文。
        const QJsonObject modelContent = AgentToolRegistry::modelSchema(fsReadSpec.schema)
                                             .value(QStringLiteral("properties"))
                                             .toObject()
                                             .value(QStringLiteral("maxBytes"))
                                             .toObject();
        check(!modelContent.contains(QStringLiteral("description")),
              "大上限（1 MB 这类）不写进 description");

        // 复合引擎 `schemas()` 是实际发给模型的那一路：它也必须过滤，且只过滤内置工具
        // （MCP 工具的 schema 由第三方服务器声明，原样下发）。
        AgentCompositeToolEngine composite;
        composite.addEngine(&fileEngine);
        composite.addEngine(&workflowEngine);
        composite.addEngine(&skillEngine);
        int compositeTools = 0;
        QStringList compositeLeaked;
        for (const QJsonValue &value : composite.schemas()) {
            ++compositeTools;
            const QJsonObject parameters = value.toObject()
                                               .value(QStringLiteral("function"))
                                               .toObject()
                                               .value(QStringLiteral("parameters"))
                                               .toObject();
            const std::function<QStringList(const QJsonValue &)> scan =
                [&scan](const QJsonValue &node) -> QStringList {
                QStringList names;
                if (node.isObject()) {
                    const QJsonObject object = node.toObject();
                    for (auto it = object.begin(); it != object.end(); ++it) {
                        if (it.key() == QStringLiteral("maxLength") ||
                            it.key() == QStringLiteral("minLength")) {
                            names.append(it.key());
                        }
                        names.append(scan(it.value()));
                    }
                } else if (node.isArray()) {
                    for (const QJsonValue &item : node.toArray()) names.append(scan(item));
                }
                return names;
            };
            const QStringList left = scan(parameters);
            if (!left.isEmpty()) {
                compositeLeaked.append(value.toObject()
                                           .value(QStringLiteral("function"))
                                           .toObject()
                                           .value(QStringLiteral("name"))
                                           .toString() +
                                       QLatin1Char(':') + left.join(QLatin1Char(',')));
            }
        }
        check(compositeTools > 0 && compositeLeaked.isEmpty(),
              "#317 复合引擎下发的 schema 同样不含 maxLength", compositeLeaked.join(QStringLiteral(", ")));
    }

    const AgentToolResult names = engine.invoke(callFor(
        QStringLiteral("fs.listNames"), QJsonObject{{QStringLiteral("path"), QStringLiteral(".")}}));
    check(names.status == AgentToolResult::Status::ApprovalRequired,
          "工具：fs.listNames 需要审批");
    const QString namesId = names.approval.value(QStringLiteral("approvalId")).toString();
    const AgentToolResult namesDenied = engine.resolveApproval(namesId, false);
    check(namesDenied.status == AgentToolResult::Status::Error &&
              namesDenied.error.kind == Agent::ErrorKind::ApprovalDenied,
          "工具：拒绝完整清单不发送");
    const AgentToolResult namesAgain = engine.invoke(callFor(
        QStringLiteral("fs.listNames"), QJsonObject{{QStringLiteral("path"), QStringLiteral(".")}}));
    const AgentToolResult namesAllowed = engine.resolveApproval(
        namesAgain.approval.value(QStringLiteral("approvalId")).toString(), true);
    check(namesAllowed.ok() &&
              namesAllowed.data.value(QStringLiteral("names")).toString().contains("notes.txt"),
          "工具：允许后返回脱敏文件名清单");

    // 逐次确认时卡上要写明原因（原先 reason 为空，用户切了档也不知道为什么还要确认）。
    {
        const AgentToolResult asked = engine.invoke(callFor(
            QStringLiteral("fs.listNames"), QJsonObject{{QStringLiteral("path"), QStringLiteral(".")}}));
        check(asked.status == AgentToolResult::Status::ApprovalRequired &&
                  !asked.approval.value(QStringLiteral("autoSafeReason")).toString().isEmpty(),
              "工具：逐次确认的卡带拦截原因");
        engine.cancelPending();
    }
    // 自动审批 / 完全访问档（非严格模式）：完整文件名清单直接返回，不再弹卡。
    {
        AgentToolContext fullContext = context;
        fullContext.permissionMode = AgentPermissionMode::Full;
        AgentFileToolEngine fullEngine(&files, &artifacts,
                                       [fullContext](QString *) { return fullContext; });
        const AgentToolResult names = fullEngine.invoke(callFor(
            QStringLiteral("fs.listNames"), QJsonObject{{QStringLiteral("path"), QStringLiteral(".")}}));
        check(names.status == AgentToolResult::Status::Ok &&
                  names.data.value(QStringLiteral("names")).toString().contains("notes.txt"),
              "工具：完全访问档完整文件名清单直接返回", names.summary);
        const AgentToolResult configRead = fullEngine.invoke(callFor(
            QStringLiteral("fs.read"),
            QJsonObject{{QStringLiteral("path"), QStringLiteral("config/a.toml")}}));
        check(configRead.status == AgentToolResult::Status::Ok &&
                  configRead.data.value(QStringLiteral("content")).toString().contains("4096"),
              "工具：完全访问档配置文件读取直接返回", configRead.summary);
        // 严格外发开着时仍逐次确认，并且卡上写明是严格模式。
        AgentToolContext strictContext = fullContext;
        strictContext.strictEgress = true;
        AgentFileToolEngine strictEngine(&files, &artifacts,
                                         [strictContext](QString *) { return strictContext; });
        const AgentToolResult strictNames = strictEngine.invoke(callFor(
            QStringLiteral("fs.listNames"), QJsonObject{{QStringLiteral("path"), QStringLiteral(".")}}));
        check(strictNames.status == AgentToolResult::Status::ApprovalRequired &&
                  strictNames.approval.value(QStringLiteral("autoSafeReason"))
                      .toString()
                      .contains(QStringLiteral("严格")),
              "工具：严格外发压过完全访问档，且卡上写明原因",
              strictNames.approval.value(QStringLiteral("autoSafeReason")).toString());
        strictEngine.cancelPending();
    }

    const AgentToolResult readConfig = engine.invoke(callFor(
        QStringLiteral("fs.read"), QJsonObject{{QStringLiteral("path"), QStringLiteral("config/a.toml")}}));
    check(readConfig.status == AgentToolResult::Status::ApprovalRequired,
          "工具：配置文件读取需要逐次确认");
    const AgentToolResult readConfigAllowed = engine.resolveApproval(
        readConfig.approval.value(QStringLiteral("approvalId")).toString(), true);
    check(readConfigAllowed.ok() &&
              readConfigAllowed.data.value(QStringLiteral("content")).toString().contains("4096"),
          "工具：确认后读取配置");
    check(!readConfigAllowed.data.value(QStringLiteral("fileIdentityToken")).toString().isEmpty(),
          "工具：读结果带身份 token");

    const AgentToolResult readSecret = engine.invoke(callFor(
        QStringLiteral("fs.read"), QJsonObject{{QStringLiteral("path"), QStringLiteral("notes.txt")}}));
    check(readSecret.status == AgentToolResult::Status::ApprovalRequired,
          "工具：其他文本需要确认");
    const AgentToolResult readSecretAllowed = engine.resolveApproval(
        readSecret.approval.value(QStringLiteral("approvalId")).toString(), true);
    check(readSecretAllowed.ok() &&
              !readSecretAllowed.data.value(QStringLiteral("content")).toString().contains(
                  QStringLiteral("super-secret-value")),
          "工具：确认后也只发送脱敏片段");

    QFile big(root + QStringLiteral("/big.txt"));
    check(big.open(QIODevice::WriteOnly), "工具：造一个大文本", big.fileName());
    big.write(QByteArray(20000, 'a'));
    big.close();
    const AgentToolResult bigRead = engine.invoke(callFor(
        QStringLiteral("fs.read"), QJsonObject{{QStringLiteral("path"), QStringLiteral("big.txt")}}));
    const AgentToolResult bigAllowed = engine.resolveApproval(
        bigRead.approval.value(QStringLiteral("approvalId")).toString(), true);
    check(bigAllowed.ok() &&
              !bigAllowed.data.value(QStringLiteral("modelArtifact")).toString().isEmpty(),
          "工具：大文本转成模型可读 artifact，不整段内联");
    check(bigAllowed.data.value(QStringLiteral("content")).toString().toUtf8().size() <= 16 * 1024 + 100,
          "工具：大文本内联部分被截断");
    const QString bigHint = bigAllowed.data.value(QStringLiteral("content")).toString();
    check(bigHint.contains(QStringLiteral("model-readable artifact")) &&
              bigHint.contains(QStringLiteral("redacted")) &&
              !bigHint.contains(QStringLiteral("full content")),
          "工具：artifact 提示说明是本次读取内容、且同样已脱敏");

    QFile credential(root + QStringLiteral("/.env"));
    check(credential.open(QIODevice::WriteOnly), "工具：造一个凭据文件", credential.fileName());
    credential.write("API_KEY=abcdefghijklmnop");
    credential.close();
    const AgentToolResult readCredential = engine.invoke(callFor(
        QStringLiteral("fs.read"), QJsonObject{{QStringLiteral("path"), QStringLiteral(".env")}}));
    check(readCredential.status == AgentToolResult::Status::Blocked,
          "工具：凭据文件硬阻断");

    // fs.list / fs.listNames 的 path 可省略；`.`、`./`、`./config` 都按同一路径处理。
    // 早先只认 "" 和 "."，模型传 `./mods` 就会撞「路径不能包含 . 或 .. 段」。
    {
        const QJsonObject variants[] = {QJsonObject{},
                                        QJsonObject{{QStringLiteral("path"), QStringLiteral(".")}},
                                        QJsonObject{{QStringLiteral("path"), QStringLiteral("./")}},
                                        QJsonObject{{QStringLiteral("path"), QStringLiteral("./config")}}};
        bool allOk = true;
        QStringList seen;
        for (const QJsonObject &arguments : variants) {
            const AgentToolResult result =
                engine.invoke(callFor(QStringLiteral("fs.list"), arguments));
            allOk = allOk && result.ok();
            seen.append(result.summary);
        }
        check(allOk, "工具：fs.list 省略 path、`.`、`./`、`./config` 都成功",
              seen.join(QStringLiteral(" | ")));
    }
    {
        const AgentToolResult missing = engine.invoke(callFor(
            QStringLiteral("fs.list"), QJsonObject{{QStringLiteral("path"), QStringLiteral("mods")}}));
        const QJsonObject missingData = missing.data;
        const QString missingText =
            QString::fromUtf8(QJsonDocument(missingData).toJson(QJsonDocument::Compact));
        check(!missing.ok() && missing.error.kind == Agent::ErrorKind::ToolError &&
                  missingData.value(QStringLiteral("errorCode")).toString() ==
                      QStringLiteral("not_found") &&
                  missing.summary.contains(QStringLiteral("不存在")),
              "工具：目录不存在时报 not_found", missing.summary);
        // 报错里不许出现盘符和主机绝对路径：路径泄露等于把本机目录写进模型上下文。
        check(!missingText.contains(QStringLiteral(":/")) && !missingText.contains(root) &&
                  !missing.summary.contains(root),
              "工具：目录不存在的报错不含盘符或主机绝对路径", missingText);
    }
    {
        const AgentToolResult missingRead = engine.invoke(callFor(
            QStringLiteral("fs.read"), QJsonObject{{QStringLiteral("path"), QStringLiteral("nope.txt")}}));
        check(!missingRead.ok() &&
                  missingRead.data.value(QStringLiteral("errorCode")).toString() ==
                      QStringLiteral("not_found") &&
                  !missingRead.summary.contains(root),
              "工具：文件不存在时报 not_found 且不含绝对路径", missingRead.summary);
    }
    {
        const AgentToolResult dotted = engine.invoke(callFor(
            QStringLiteral("fs.read"), QJsonObject{{QStringLiteral("path"), QStringLiteral("./config/a.toml")}}));
        check(dotted.status == AgentToolResult::Status::ApprovalRequired,
              "工具：fs.read 接受前导 ./ 的相对路径", dotted.summary);
        engine.cancelPending();
    }

    // M2：fs.read 的 offset / tailBytes 边界与互斥校验。
    {
        QFile slice(root + QStringLiteral("/slice.txt"));
        check(slice.open(QIODevice::WriteOnly), "工具：造一个分片读取夹具", slice.fileName());
        slice.write("0123456789");
        slice.close();

        const AgentFileReadResult byOffset = files.read(root, QStringLiteral("slice.txt"), 0, 4, 0);
        check(byOffset.ok && byOffset.offset == 4 && byOffset.bytesRead == 6 &&
                  byOffset.nextOffset == -1 && byOffset.raw == QByteArray("456789"),
              "fs.read：offset 从字节偏移起读到末尾，nextOffset=null",
              QStringLiteral("offset=%1 bytes=%2 next=%3")
                  .arg(byOffset.offset).arg(byOffset.bytesRead).arg(byOffset.nextOffset));
        const AgentFileReadResult byTail = files.read(root, QStringLiteral("slice.txt"), 0, 0, 4);
        check(byTail.ok && byTail.offset == 6 && byTail.bytesRead == 4 &&
                  byTail.nextOffset == -1 && byTail.raw == QByteArray("6789"),
              "fs.read：tailBytes 读文件末尾 N 字节",
              QStringLiteral("offset=%1 bytes=%2").arg(byTail.offset).arg(byTail.bytesRead));
        const AgentFileReadResult tailLarger =
            files.read(root, QStringLiteral("slice.txt"), 0, 0, 100);
        check(tailLarger.ok && tailLarger.offset == 0 && tailLarger.bytesRead == 10 &&
                  tailLarger.nextOffset == -1 && tailLarger.raw == QByteArray("0123456789"),
              "fs.read：tailBytes 大于文件时读整份");
        const AgentFileReadResult chunk = files.read(root, QStringLiteral("slice.txt"), 4, 2, 0);
        check(chunk.ok && chunk.offset == 2 && chunk.bytesRead == 4 && chunk.nextOffset == 6 &&
                  chunk.raw == QByteArray("2345") && chunk.truncated,
              "fs.read：按 maxBytes 切片并给出 nextOffset 续读",
              QStringLiteral("offset=%1 bytes=%2 next=%3")
                  .arg(chunk.offset).arg(chunk.bytesRead).arg(chunk.nextOffset));
        const AgentFileReadResult beyond =
            files.read(root, QStringLiteral("slice.txt"), 4, 20, 0);
        check(beyond.ok && beyond.bytesRead == 0 && beyond.nextOffset == -1 &&
                  beyond.raw.isEmpty(),
              "fs.read：offset 越界读到空内容且 nextOffset=null");
        const AgentFileReadResult both = files.read(root, QStringLiteral("slice.txt"), 0, 4, 4);
        check(!both.ok && both.errorCode == QStringLiteral("invalid_arguments"),
              "fs.read：offset 与 tailBytes 互斥报 invalid_arguments");

        AgentToolContext fullContext = context;
        fullContext.permissionMode = AgentPermissionMode::Full;
        AgentFileToolEngine fullEngine(&files, &artifacts,
                                       [fullContext](QString *) { return fullContext; });
        const AgentToolResult mutual = fullEngine.invoke(callFor(
            QStringLiteral("fs.read"),
            QJsonObject{{QStringLiteral("path"), QStringLiteral("slice.txt")},
                        {QStringLiteral("offset"), 2},
                        {QStringLiteral("tailBytes"), 3}}));
        check(mutual.status == AgentToolResult::Status::Error &&
                  mutual.data.value(QStringLiteral("errorCode")).toString() ==
                      QStringLiteral("invalid_arguments"),
              "fs.read 工具：offset/tailBytes 同时给出报 invalid_arguments", mutual.summary);
        const AgentToolResult toolTail = fullEngine.invoke(callFor(
            QStringLiteral("fs.read"),
            QJsonObject{{QStringLiteral("path"), QStringLiteral("slice.txt")},
                        {QStringLiteral("tailBytes"), 3}}));
        check(toolTail.status == AgentToolResult::Status::Ok &&
                  toolTail.data.value(QStringLiteral("content")).toString() ==
                      QStringLiteral("789") &&
                  toolTail.data.value(QStringLiteral("offset")).toInt() == 7 &&
                  toolTail.data.value(QStringLiteral("bytesRead")).toInt() == 3 &&
                  toolTail.data.value(QStringLiteral("nextOffset")).isNull(),
              "fs.read 工具：tailBytes 返回 offset/bytesRead/nextOffset",
              toolTail.summary);
        const AgentToolResult toolOffset = fullEngine.invoke(callFor(
            QStringLiteral("fs.read"),
            QJsonObject{{QStringLiteral("path"), QStringLiteral("slice.txt")},
                        {QStringLiteral("offset"), 2},
                        {QStringLiteral("maxBytes"), 4}}));
        check(toolOffset.status == AgentToolResult::Status::Ok &&
                  toolOffset.data.value(QStringLiteral("content")).toString() ==
                      QStringLiteral("2345") &&
                  toolOffset.data.value(QStringLiteral("nextOffset")).toInt() == 6,
              "fs.read 工具：offset+maxBytes 返回续读偏移", toolOffset.summary);
        const AgentToolResult negativeOffset = fullEngine.invoke(callFor(
            QStringLiteral("fs.read"),
            QJsonObject{{QStringLiteral("path"), QStringLiteral("slice.txt")},
                        {QStringLiteral("offset"), -1}}));
        check(negativeOffset.status == AgentToolResult::Status::Error &&
                  negativeOffset.data.value(QStringLiteral("errorCode")).toString() ==
                      QStringLiteral("invalid_arguments"),
              "fs.read 工具：负 offset 被 schema 拒");
    }

    const AgentToolResult traversal = engine.invoke(callFor(
        QStringLiteral("fs.list"), QJsonObject{{QStringLiteral("path"), QStringLiteral("../")}}));
    check(!traversal.ok() && traversal.error.kind == Agent::ErrorKind::ToolError,
          "工具：路径穿越被拒绝");
    check(traversal.data.value(QStringLiteral("errorCode")).toString() ==
              QStringLiteral("invalid_arguments"),
          "工具：路径写法的错按 invalid_arguments 回，不按不可重试封口",
          traversal.data.value(QStringLiteral("errorCode")).toString());

    // 写：先读拿到 token/hash，再请求审批；拒绝时一个字节不变。
    const AgentFileReadResult before = files.read(root, QStringLiteral("config/a.toml"), 4096);
    Agent::ToolCall write = callFor(
        QStringLiteral("fs.write"),
        QJsonObject{{QStringLiteral("path"), QStringLiteral("config/a.toml")},
                    {QStringLiteral("content"), QStringLiteral("maxMemory = 8192\n")},
                    {QStringLiteral("expectedSha256"), before.sha256},
                    {QStringLiteral("fileIdentityToken"), before.identityToken}});
    const AgentToolResult writeApproval = engine.invoke(write);
    check(writeApproval.status == AgentToolResult::Status::ApprovalRequired,
          "工具：写操作需要审批");
    check(writeApproval.approval.value(QStringLiteral("diff")).toString().contains("8192"),
          "工具：写审批带 diff");
    // 写入不发出本机（结果只回哈希、字节数、备份号）：kind 记 local，审批卡不显示外发行。
    check(writeApproval.approval.value(QStringLiteral("egress"))
                  .toObject()
                  .value(QStringLiteral("kind"))
                  .toString() == QStringLiteral("local"),
          "工具：写审批的 egress kind 为 local");
    check(engine.resolveApproval(
              writeApproval.approval.value(QStringLiteral("approvalId")).toString(), false)
              .status == AgentToolResult::Status::Error,
          "工具：拒绝写审批");
    QFile unchanged(root + QStringLiteral("/config/a.toml"));
    check(unchanged.open(QIODevice::ReadOnly), "工具：读回被拒写的那一份", unchanged.fileName());
    check(unchanged.readAll() == QByteArray("maxMemory = 4096\n"),
          "工具：拒绝后文件一个字节不变");
    unchanged.close();

    const AgentToolResult writeAllowed = engine.invoke(write);
    const AgentToolResult written = engine.resolveApproval(
        writeAllowed.approval.value(QStringLiteral("approvalId")).toString(), true);
    check(written.ok(), "工具：允许后写入成功", written.summary);
    QFile after(root + QStringLiteral("/config/a.toml"));
    check(after.open(QIODevice::ReadOnly), "工具：读回写入后的文件", after.fileName());
    check(after.readAll() == QByteArray("maxMemory = 8192\n"), "工具：写入内容正确");
    after.close();
    check(!written.data.value(QStringLiteral("backupId")).toString().isEmpty(),
          "工具：写入带写前备份 id");
    check(written.data.value(QStringLiteral("backupDir")).toString().startsWith(
              BackupFiles::backupDir(BackupFiles::Kind::Files)),
          "工具：备份落在启动器备份目录（cache/backups/files）");
    {
        const QList<AgentBackups::Item> listed = AgentBackups::list(QStringLiteral("inst-1"), nullptr);
        QList<BackupFiles::FilePayload> payload;
        check(listed.size() == 1 && listed.constFirst().trigger == AgentBackups::kTriggerWrite &&
                  listed.constFirst().sessionId == QStringLiteral("s1") &&
                  AgentBackups::readFiles(listed.constFirst(), nullptr, &payload) &&
                  payload.size() == 1 &&
                  payload.constFirst().path == QStringLiteral("config/a.toml") &&
                  payload.constFirst().data.isEmpty() &&
                  !payload.constFirst().sourcePath.isEmpty() &&
                  payload.constFirst().size == 17,
              "工具：写前备份可列出（内容走 sourcePath，不整读进内存）");
        if (!payload.isEmpty()) {
            QFile backed(payload.constFirst().sourcePath);
            check(backed.open(QIODevice::ReadOnly) && backed.size() == 17 &&
                      backed.read(17).startsWith("maxMemory ="),
                  "工具：写前备份的文件内容是写入前的原文");
        }
    }
    // 写进修复工作区：不备份（那是副本，备份记原实例 id 会让「恢复」写回原实例）。
    {
        AgentWorkspaceStore workspaces;
        AgentWorkspaceRecord workspace;
        workspace.id = AgentWorkspaceStore::newId();
        workspace.sourceInstanceId = context.instanceId;
        workspace.versionId = AgentWorkspaceStore::newVersionId(workspace.id);
        workspace.rootPath = workspaces.workspaceRoot(workspace.id);
        workspace.status = QStringLiteral("ready");
        const QString copyRoot =
            workspace.rootPath + QStringLiteral("/versions/") + workspace.versionId;
        QDir().mkpath(copyRoot + QStringLiteral("/config"));
        QFile copy(copyRoot + QStringLiteral("/config/a.toml"));
        check(copy.open(QIODevice::WriteOnly), "工具：造工作区里的配置", copy.fileName());
        copy.write("maxMemory = 4096\n");
        copy.close();
        QString problem;
        check(workspaces.create(workspace, &problem), "工具：建测试工作区", problem);
        const AgentFileReadResult inCopy = files.read(copyRoot, QStringLiteral("config/a.toml"), 4096);
        const AgentToolResult askCopy = engine.invoke(callFor(
            QStringLiteral("fs.write"),
            QJsonObject{{QStringLiteral("path"), QStringLiteral("config/a.toml")},
                        {QStringLiteral("content"), QStringLiteral("maxMemory = 2048\n")},
                        {QStringLiteral("expectedSha256"), inCopy.sha256},
                        {QStringLiteral("fileIdentityToken"), inCopy.identityToken},
                        {QStringLiteral("workspaceId"), workspace.id}}));
        const AgentToolResult wroteCopy = engine.resolveApproval(
            askCopy.approval.value(QStringLiteral("approvalId")).toString(), true);
        check(wroteCopy.ok() && wroteCopy.data.value(QStringLiteral("backupId")).toString().isEmpty() &&
                  AgentBackups::list(QStringLiteral("inst-1"), nullptr).size() == 1,
              "工具：写工作区成功且不留备份", wroteCopy.summary);
        QDir(workspace.rootPath).removeRecursively();
    }

    // D2-1：新建文件的那份备份要记下写入内容的 sha1 —— 还原时只删内容没变的，
    // 玩家后来又改过的留着。
    {
        const AgentToolResult askNew = engine.invoke(callFor(
            QStringLiteral("fs.write"),
            QJsonObject{{QStringLiteral("path"), QStringLiteral("config/new.toml")},
                        {QStringLiteral("content"), QStringLiteral("fresh = 1\n")}}));
        check(askNew.status == AgentToolResult::Status::ApprovalRequired,
              "工具：新建文件也要审批");
        const AgentToolResult wroteNew = engine.resolveApproval(
            askNew.approval.value(QStringLiteral("approvalId")).toString(), true);
        check(wroteNew.ok(), "工具：新建文件写入成功", wroteNew.summary);
        const QString newSha1 = QString::fromLatin1(QCryptographicHash::hash(
            QByteArray("fresh = 1\n"), QCryptographicHash::Sha1).toHex());
        AgentBackups::Item item;
        for (const AgentBackups::Item &candidate : AgentBackups::list(QStringLiteral("inst-1"), nullptr)) {
            if (candidate.backupId == wroteNew.data.value(QStringLiteral("backupId")).toString()) {
                item = candidate;
            }
        }
        check(item.added == QStringList{QStringLiteral("config/new.toml")} &&
                  item.addedHashes.value(QStringLiteral("config/new.toml")) == newSha1,
              "★★ D2-1 新建文件的备份记下了写入内容的 sha1", item.addedHashes.keys().join(','));
        QFile playerEdit(root + QStringLiteral("/config/new.toml"));
        check(playerEdit.open(QIODevice::WriteOnly | QIODevice::Truncate),
              "D2-1 玩家后来又改了新建的文件", playerEdit.fileName());
        playerEdit.write("fresh = 2\n");
        playerEdit.close();
        BackupFiles::Manifest safety;
        safety.root = QStringLiteral("files");
        safety.label = QStringLiteral("inst-1");
        safety.sourceInstanceId = QStringLiteral("inst-1");
        const BackupFiles::RestoreResult kept = BackupFiles::restoreFiles(
            root, {}, safety, item.added, item.addedHashes);
        check(kept.ok && kept.keptModified == QStringList{QStringLiteral("config/new.toml")} &&
                  QFileInfo(root + QStringLiteral("/config/new.toml")).isFile(),
              "★★ D2-1 撤销这次写入时保留被玩家改过的新建文件", kept.problem);
    }
    // prepare 之后对象被替换：提交拒绝，不假装成功。
    const AgentFileReadResult snapshot = files.read(root, QStringLiteral("config/a.toml"), 4096);
    const AgentToolResult pending = engine.invoke(callFor(
        QStringLiteral("fs.write"),
        QJsonObject{{QStringLiteral("path"), QStringLiteral("config/a.toml")},
                    {QStringLiteral("content"), QStringLiteral("maxMemory = 16384\n")},
                    {QStringLiteral("expectedSha256"), snapshot.sha256},
                    {QStringLiteral("fileIdentityToken"), snapshot.identityToken}}));
    QFile replaced(root + QStringLiteral("/config/a.toml"));
    check(replaced.open(QIODevice::WriteOnly | QIODevice::Truncate), "工具：外部替换掉文件",
          replaced.fileName());
    replaced.write("maxMemory = 2048\n");
    replaced.close();
    const AgentToolResult rejected = engine.resolveApproval(
        pending.approval.value(QStringLiteral("approvalId")).toString(), true);
    check(!rejected.ok() &&
              (rejected.error.message.contains(QStringLiteral("替换")) ||
               rejected.error.message.contains(QStringLiteral("变化"))),
          "工具：提交前对象变化拒绝写入", rejected.error.message);
    QFile still(root + QStringLiteral("/config/a.toml"));
    check(still.open(QIODevice::ReadOnly), "工具：读回外部写入的那一份", still.fileName());
    check(still.readAll() == QByteArray("maxMemory = 2048\n"),
          "工具：被拒后保留外部写入的内容");

    const AgentToolResult protectedWrite = engine.invoke(callFor(
        QStringLiteral("fs.write"),
        QJsonObject{{QStringLiteral("path"), QStringLiteral("versions/x/a.json")},
                    {QStringLiteral("content"), QStringLiteral("{}")}}));
    check(protectedWrite.status == AgentToolResult::Status::Blocked ||
              protectedWrite.status == AgentToolResult::Status::Error,
          "工具：保护目录写入拒绝");

    // artifact：本地原始存档 id 不能被模型读。
    QString localId;
    artifacts.putLocalRaw(QStringLiteral("s1"), QStringLiteral("secret"), &localId, nullptr);
    const AgentToolResult artifactRead = engine.invoke(callFor(
        QStringLiteral("artifact.read"), QJsonObject{{QStringLiteral("artifactId"), localId}}));
    check(artifactRead.status == AgentToolResult::Status::Blocked ||
              artifactRead.status == AgentToolResult::Status::Error,
          "工具：artifact.read 读不到本地原始存档");
    QString modelId;
    const QString modelText = QStringLiteral("password=abc123456\nok");
    artifacts.putModelReadable(QStringLiteral("s1"), modelText,
                               &modelId, nullptr);
    const AgentToolResult modelRead = engine.invoke(callFor(
        QStringLiteral("artifact.read"), QJsonObject{{QStringLiteral("artifactId"), modelId}}));
    check(modelRead.ok() &&
              !modelRead.data.value(QStringLiteral("content")).toString().contains(
                  QStringLiteral("abc123456")),
          "工具：artifact.read 每次重新脱敏");
    engine.setStrictEgress(true);
    const int firstPageLength = int(AgentRedaction::redact(modelText).text.indexOf(QLatin1Char('\n'))) + 1;
    const AgentToolResult strictArtifact = engine.invoke(callFor(
        QStringLiteral("artifact.read"),
        QJsonObject{{QStringLiteral("artifactId"), modelId},
                    {QStringLiteral("length"), firstPageLength}}));
    check(strictArtifact.status == AgentToolResult::Status::ApprovalRequired &&
              strictArtifact.approval.value(QStringLiteral("target")).toString() == modelId,
          "工具：严格外发模式下 artifact.read 需确认");
    const AgentToolResult strictArtifactApproved = engine.resolveApproval(
        strictArtifact.approval.value(QStringLiteral("approvalId")).toString(), true);
    check(strictArtifactApproved.ok() &&
              strictArtifactApproved.data.value(QStringLiteral("artifactId")).toString() == modelId &&
              strictArtifactApproved.data.value(QStringLiteral("nextOffset")).toInt() == firstPageLength &&
              !strictArtifactApproved.data.value(QStringLiteral("content")).toString().contains(
                  QStringLiteral("abc123456")),
          "工具：严格外发模式下 artifact.read 批准后返回脱敏内容及存档偏移");
    engine.setStrictEgress(false);
    const AgentToolResult lastPage = engine.invoke(callFor(
        QStringLiteral("artifact.read"),
        QJsonObject{{QStringLiteral("artifactId"), modelId},
                    {QStringLiteral("offset"), strictArtifactApproved.data.value(QStringLiteral("nextOffset"))}}));
    check(lastPage.ok() && lastPage.data.value(QStringLiteral("content")).toString() == QStringLiteral("ok") &&
              lastPage.data.value(QStringLiteral("nextOffset")).isNull(),
          "工具：按存档偏移续读，末页没有下一页");

    // ---------- artifact.search：不读本地存档、返回命中行与偏移并脱敏、严格外发需审批 ----------
    {
        const AgentToolResult localSearch = engine.invoke(callFor(
            QStringLiteral("artifact.search"),
            QJsonObject{{QStringLiteral("artifactId"), localId},
                        {QStringLiteral("query"), QStringLiteral("secret")}}));
        check(!localSearch.ok(), "工具：artifact.search 读不到本地原始存档");

        QString logArtId;
        const QString logBody = QStringLiteral(
            "line1: info startup\n"
            "line2: password=abc123456\n"
            "line3: Caused by: InjectionError in citadel_fix.mixins.json\n"
            "line4: tail\n");
        artifacts.putModelReadable(QStringLiteral("s1"), logBody, &logArtId, nullptr);
        const AgentToolResult searchRes = engine.invoke(callFor(
            QStringLiteral("artifact.search"),
            QJsonObject{{QStringLiteral("artifactId"), logArtId},
                        {QStringLiteral("query"), QStringLiteral("citadel_fix")},
                        {QStringLiteral("contextLines"), 1}}));
        check(searchRes.ok() && searchRes.data.value(QStringLiteral("matchCount")).toInt() == 1,
              "工具：artifact.search 精准命中关键词", searchRes.summary);
        const QJsonArray matches = searchRes.data.value(QStringLiteral("matches")).toArray();
        check(matches.size() == 1 &&
                  matches.first().toObject().value(QStringLiteral("line")).toInt() == 3 &&
                  matches.first().toObject().value(QStringLiteral("offset")).toInt() > 0 &&
                  !matches.first().toObject().value(QStringLiteral("context")).toString().contains(
                      QStringLiteral("abc123456")),
              "工具：artifact.search 返回行号、字符偏移且上下文重新脱敏");

        engine.setStrictEgress(true);
        const AgentToolResult strictSearch = engine.invoke(callFor(
            QStringLiteral("artifact.search"),
            QJsonObject{{QStringLiteral("artifactId"), logArtId},
                        {QStringLiteral("query"), QStringLiteral("citadel_fix")}}));
        check(strictSearch.status == AgentToolResult::Status::ApprovalRequired,
              "工具：严格外发模式下 artifact.search 需确认");
        const AgentToolResult strictSearchOk = engine.resolveApproval(
            strictSearch.approval.value(QStringLiteral("approvalId")).toString(), true);
        check(strictSearchOk.ok() &&
                  strictSearchOk.data.value(QStringLiteral("matchCount")).toInt() == 1,
              "工具：严格外发模式下 artifact.search 批准后返回命中结果");
        engine.setStrictEgress(false);

        // 超长单行（整份结果落成一行 JSON 那种）：只回命中处前后一小段，并给出命中的绝对偏移，
        // 不再拿行首 500 个字符充数。
        QString bigArtId;
        QString bigBody = QStringLiteral("{\"pad\":\"") + QString(4000, QLatin1Char('x')) +
                          QStringLiteral("\",\"mixin\":\"quickrefine.mixins.json:"
                                         "Mixin_RefineHandler failed\",\"tail\":\"ok\"}");
        artifacts.putModelReadable(QStringLiteral("s1"), bigBody, &bigArtId, nullptr);
        const AgentToolResult bigSearch = engine.invoke(callFor(
            QStringLiteral("artifact.search"),
            QJsonObject{{QStringLiteral("artifactId"), bigArtId},
                        {QStringLiteral("query"), QStringLiteral("quickrefine.mixins.json")}}));
        const QJsonArray bigMatches = bigSearch.data.value(QStringLiteral("matches")).toArray();
        const QJsonObject bigMatch = bigMatches.isEmpty() ? QJsonObject{}
                                                          : bigMatches.first().toObject();
        check(bigSearch.ok() && bigMatches.size() == 1 &&
                  bigMatch.value(QStringLiteral("text")).toString().contains(
                      QStringLiteral("quickrefine.mixins.json")) &&
                  bigMatch.value(QStringLiteral("text")).toString().size() < 600 &&
                  bigMatch.value(QStringLiteral("matchOffset")).toInt() > 4000,
              "工具：artifact.search 对超长单行只回命中处片段并给出绝对偏移",
              bigSearch.summary);

        // A5：相邻命中的上下文窗口重叠时并成一段（命中在 3、5 行，contextLines=1）。
        QString mergeArtId;
        const QString mergeBody = QStringLiteral(
            "l1 filler\n"
            "l2 filler\n"
            "l3 needle\n"
            "l4 filler\n"
            "l5 needle\n"
            "l6 filler\n");
        artifacts.putModelReadable(QStringLiteral("s1"), mergeBody, &mergeArtId, nullptr);
        const AgentToolResult merged = engine.invoke(callFor(
            QStringLiteral("artifact.search"),
            QJsonObject{{QStringLiteral("artifactId"), mergeArtId},
                        {QStringLiteral("query"), QStringLiteral("needle")},
                        {QStringLiteral("contextLines"), 1}}));
        const QJsonArray mergedMatches = merged.data.value(QStringLiteral("matches")).toArray();
        const QJsonObject mergedFirst =
            mergedMatches.isEmpty() ? QJsonObject{} : mergedMatches.first().toObject();
        check(merged.ok() && mergedMatches.size() == 1 &&
                  mergedFirst.value(QStringLiteral("hits")).toInt() == 2 &&
                  mergedFirst.value(QStringLiteral("hitLines")).toArray() == QJsonArray{3, 5} &&
                  mergedFirst.value(QStringLiteral("lines")).toArray() == QJsonArray{2, 6},
              "A5：相邻命中的上下文窗口重叠时并成一段",
              QString::number(mergedMatches.size()));

        // A5：单次结果受 maxChars 约束，放不下的段给 nextOffset。
        QString wideArtId;
        QString wideBody;
        for (int i = 1; i <= 40; ++i) {
            wideBody += QStringLiteral("line%1 needle ").arg(i) + QString(300, QLatin1Char('x')) +
                        QLatin1Char('\n');
        }
        artifacts.putModelReadable(QStringLiteral("s1"), wideBody, &wideArtId, nullptr);
        const AgentToolResult capped = engine.invoke(callFor(
            QStringLiteral("artifact.search"),
            QJsonObject{{QStringLiteral("artifactId"), wideArtId},
                        {QStringLiteral("query"), QStringLiteral("needle")},
                        {QStringLiteral("contextLines"), 0},
                        {QStringLiteral("maxChars"), 1000}}));
        const QJsonArray cappedMatches = capped.data.value(QStringLiteral("matches")).toArray();
        check(capped.ok() && capped.data.value(QStringLiteral("truncated")).toBool() &&
                  !capped.data.value(QStringLiteral("nextOffset")).isNull() &&
                  cappedMatches.size() >= 1 && cappedMatches.size() < 40,
              "A5：artifact.search 超出 maxChars 时截断并给 nextOffset",
              QString::number(cappedMatches.size()));

        // PR3：artifact.search 支持 offset 续搜（多行与超长单行均能无重复无遗漏遍历）。
        QSet<int> seenMatchOffsets;
        int cursor = 0;
        int pages = 0;
        bool reachedEnd = false;
        while (pages < 40) {
            ++pages;
            const AgentToolResult pageRes = engine.invoke(callFor(
                QStringLiteral("artifact.search"),
                QJsonObject{{QStringLiteral("artifactId"), wideArtId},
                            {QStringLiteral("query"), QStringLiteral("needle")},
                            {QStringLiteral("offset"), cursor},
                            {QStringLiteral("contextLines"), 0},
                            {QStringLiteral("maxChars"), 1000}}));
            if (!pageRes.ok()) break;
            for (const QJsonValue &val : pageRes.data.value(QStringLiteral("matches")).toArray()) {
                const int mOff = val.toObject().value(QStringLiteral("matchOffset")).toInt(-1);
                if (mOff >= 0) seenMatchOffsets.insert(mOff);
            }
            if (!pageRes.data.value(QStringLiteral("truncated")).toBool()) {
                reachedEnd = pageRes.data.value(QStringLiteral("nextOffset")).isNull();
                break;
            }
            cursor = pageRes.data.value(QStringLiteral("nextOffset")).toInt(-1);
            if (cursor < 0) break;
        }
        check(reachedEnd && seenMatchOffsets.size() == 40,
              "PR3：artifact.search 通过 offset=nextOffset 完整遍历全部 40 条命中",
              QStringLiteral("seen=%1 pages=%2 reachedEnd=%3")
                  .arg(seenMatchOffsets.size())
                  .arg(pages)
                  .arg(reachedEnd));

        const AgentToolResult negOffset = engine.invoke(callFor(
            QStringLiteral("artifact.search"),
            QJsonObject{{QStringLiteral("artifactId"), wideArtId},
                        {QStringLiteral("query"), QStringLiteral("needle")},
                        {QStringLiteral("offset"), -1}}));
        check(!negOffset.ok() &&
                  negOffset.data.value(QStringLiteral("errorCode")).toString() ==
                      QStringLiteral("invalid_arguments"),
              "PR3：artifact.search 负数 offset 返回 invalid_arguments", negOffset.summary);
    }

    // ---------- 事务工作区里改已有文件：fs.read 带 workspaceId 拿副本的 token ----------
    {
        AgentWorkspaceStore workspaces;
        AgentWorkspaceRecord workspace;
        workspace.id = AgentWorkspaceStore::newId();
        workspace.sourceInstanceId = context.instanceId;
        workspace.versionId = AgentWorkspaceStore::newVersionId(workspace.id);
        workspace.rootPath = workspaces.workspaceRoot(workspace.id);
        workspace.status = QStringLiteral("ready");
        const QString copyRoot =
            workspace.rootPath + QStringLiteral("/versions/") + workspace.versionId;
        QDir().mkpath(copyRoot + QStringLiteral("/config"));
        QFile copy(copyRoot + QStringLiteral("/config/a.toml"));
        check(copy.open(QIODevice::WriteOnly), "工具：造事务工作区里的配置", copy.fileName());
        copy.write("maxMemory = 4096\n");
        copy.close();
        QString workspaceProblem;
        check(workspaces.create(workspace, &workspaceProblem), "工具：建事务工作区",
              workspaceProblem);
        AgentRepairTransactionStore transactions;
        AgentRepairTransactionRecord record;
        record.id = AgentRepairTransactionStore::newId();
        record.instanceId = context.instanceId;
        record.workspaceId = workspace.id;
        record.state = QStringLiteral("ready");
        record.scopes = {QStringLiteral("config")};
        check(transactions.create(record, &workspaceProblem), "工具：建事务登记",
              workspaceProblem);

        const AgentToolResult askCopyRead = engine.invoke(callFor(
            QStringLiteral("fs.read"),
            QJsonObject{{QStringLiteral("path"), QStringLiteral("config/a.toml")},
                        {QStringLiteral("workspaceId"), workspace.id}}));
        check(askCopyRead.status == AgentToolResult::Status::ApprovalRequired,
              "工具：读工作区副本的配置仍需确认", askCopyRead.summary);
        const AgentToolResult copyRead = engine.resolveApproval(
            askCopyRead.approval.value(QStringLiteral("approvalId")).toString(), true);
        const AgentFileReadResult instanceFile =
            files.read(root, QStringLiteral("config/a.toml"), 4096);
        check(copyRead.ok() &&
                  copyRead.data.value(QStringLiteral("workspaceId")).toString() == workspace.id &&
                  copyRead.data.value(QStringLiteral("fileIdentityToken")).toString() !=
                      instanceFile.identityToken,
              "工具：fs.read 带 workspaceId 读工作区副本，token 属于副本",
              copyRead.data.value(QStringLiteral("fileIdentityToken")).toString());

        // 用副本自己的 token 写工作区：成功。
        const AgentToolResult askCopyWrite = engine.invoke(callFor(
            QStringLiteral("fs.write"),
            QJsonObject{{QStringLiteral("path"), QStringLiteral("config/a.toml")},
                        {QStringLiteral("content"), QStringLiteral("maxMemory = 6144\n")},
                        {QStringLiteral("expectedSha256"),
                         copyRead.data.value(QStringLiteral("sha256")).toString()},
                        {QStringLiteral("fileIdentityToken"),
                         copyRead.data.value(QStringLiteral("fileIdentityToken")).toString()},
                        {QStringLiteral("workspaceId"), workspace.id}}));
        const AgentToolResult copyWritten = engine.resolveApproval(
            askCopyWrite.approval.value(QStringLiteral("approvalId")).toString(), true);
        check(copyWritten.ok(), "工具：用副本 token 写工作区成功", copyWritten.summary);

        // 拿原实例的 token 写工作区：仍是 integrity_failure，并提示带 workspaceId 重读。
        const AgentFileReadResult otherInstance =
            files.read(root, QStringLiteral("config/a.toml"), 4096);
        const AgentToolResult staleWrite = engine.invoke(callFor(
            QStringLiteral("fs.write"),
            QJsonObject{{QStringLiteral("path"), QStringLiteral("config/a.toml")},
                        {QStringLiteral("content"), QStringLiteral("maxMemory = 2048\n")},
                        {QStringLiteral("expectedSha256"), otherInstance.sha256},
                        {QStringLiteral("fileIdentityToken"), otherInstance.identityToken},
                        {QStringLiteral("workspaceId"), workspace.id}}));
        check(staleWrite.status == AgentToolResult::Status::Error &&
                  staleWrite.data.value(QStringLiteral("errorCode")).toString() ==
                      QStringLiteral("integrity_failure") &&
                  staleWrite.summary.contains(QStringLiteral("workspaceId")),
              "工具：原实例的 token 写工作区仍是 integrity_failure，提示带 workspaceId 重读",
              staleWrite.summary);

        // 事务收尾之后那份工作区不再可读。
        check(transactions.updateState(record.id, QStringLiteral("rolled_back"), QString(),
                                       &workspaceProblem),
              "工具：事务收尾夹具", workspaceProblem);
        const AgentToolResult endedRead = engine.invoke(callFor(
            QStringLiteral("fs.read"),
            QJsonObject{{QStringLiteral("path"), QStringLiteral("config/a.toml")},
                        {QStringLiteral("workspaceId"), workspace.id}}));
        check(endedRead.status == AgentToolResult::Status::Error &&
                  endedRead.data.value(QStringLiteral("errorCode")).toString() ==
                      QStringLiteral("transaction_conflict"),
              "工具：不是活动事务的工作区读不到", endedRead.summary);
        QDir(workspace.rootPath).removeRecursively();
    }

    // ---------- 语言策略：工具显示名跟着界面语言，面向模型的说明不翻 ----------
    {
        // 假翻译器：有源文就回 "EN:<源文>"，用来分辨哪些字面量真的走了 translate()。
        class EchoTranslator : public QTranslator {
        public:
            QString translate(const char *, const char *sourceText, const char *, int) const override {
                if (sourceText == nullptr || *sourceText == '\0') return QString();
                return QStringLiteral("EN:") + QString::fromUtf8(sourceText);
            }
        };
        EchoTranslator translator;
        QCoreApplication::installTranslator(&translator);

        bool titlesTranslated = true;
        bool descriptionsUntouched = true;
        QStringList evidence;
        for (const AgentToolSpec &spec : AgentToolRegistry::builtins()) {
            if (!spec.displayName.startsWith(QStringLiteral("EN:"))) {
                titlesTranslated = false;
                evidence.append(spec.name + QStringLiteral("=title:") + spec.displayName);
            }
            if (spec.description.startsWith(QStringLiteral("EN:"))) {
                descriptionsUntouched = false;
                evidence.append(spec.name + QStringLiteral("=description"));
            }
        }
        QCoreApplication::removeTranslator(&translator);
        check(titlesTranslated, "工具：每个工具显示名都走了翻译（跟着界面语言）",
              evidence.join(QLatin1Char(' ')));
        check(descriptionsUntouched, "工具：发给模型的工具说明不走翻译（同一份 schema 一个语言）",
              evidence.join(QLatin1Char(' ')));
        check(evidence.isEmpty(), "工具：显示名/说明的语言分工没有漏项", evidence.join(QLatin1Char(' ')));

        // 技能名与说明也是给用户看的；按同一份假翻译器验一遍。
        QCoreApplication::installTranslator(&translator);
        bool skillNamesTranslated = true;
        bool skillDescriptionsTranslated = true;
        QStringList skillEvidence;
        for (const AgentSkill &skill : AgentSkillRegistry::builtins()) {
            if (!skill.name.startsWith(QStringLiteral("EN:"))) {
                skillNamesTranslated = false;
                skillEvidence.append(skill.id + QStringLiteral("=name:") + skill.name);
            }
            if (!skill.description.startsWith(QStringLiteral("EN:"))) {
                skillDescriptionsTranslated = false;
                skillEvidence.append(skill.id + QStringLiteral("=description"));
            }
        }
        QCoreApplication::removeTranslator(&translator);
        check(skillNamesTranslated, "技能：名字都走了翻译", skillEvidence.join(QLatin1Char(' ')));
        check(skillDescriptionsTranslated, "技能：说明都走了翻译",
              skillEvidence.join(QLatin1Char(' ')));
        check(skillEvidence.isEmpty(), "技能：名字与说明没有漏翻的", skillEvidence.join(QLatin1Char(' ')));
    }

    // ---------- 工具可用性：服务端会话不下发需要客户端实例的工具 ----------
    {
        check(AgentToolRegistry::toolsWithoutScope().isEmpty(),
              "工具：每个内置工具都登记了作用域",
              AgentToolRegistry::toolsWithoutScope().join(QStringLiteral(", ")));

        AgentToolAvailability server;
        server.serverSession = true;
        AgentToolAvailability locked;
        locked.instanceLocked = true;
        const AgentToolAvailability unlocked;
        check(AgentToolRegistry::availableInSession(QStringLiteral("logs.tail"), server) &&
                  AgentToolRegistry::availableInSession(QStringLiteral("crash.readFull"), server) &&
                  AgentToolRegistry::availableInSession(QStringLiteral("diagnostics.crashSnapshot"), server) &&
                  !AgentToolRegistry::availableInSession(QStringLiteral("instance.context"), server) &&
                  !AgentToolRegistry::availableInSession(QStringLiteral("fs.read"), server) &&
                  !AgentToolRegistry::availableInSession(QStringLiteral("repair.begin"), server),
              "工具：服务端会话只留日志与崩溃取证");
        // 没锁实例的普通会话第一次调用会自动锁定，所以什么都不隐藏。
        check(AgentToolRegistry::availableInSession(QStringLiteral("instance.context"), unlocked) &&
                  AgentToolRegistry::availableInSession(QStringLiteral("instance.context"), locked),
              "工具：未锁实例与已锁实例的会话都保留实例工具");

        const QStringList groups = AgentToolRegistry::unavailableGroups(server);
        check(groups.contains(QStringLiteral("fs.*")) && groups.contains(QStringLiteral("mods.*")) &&
                  groups.contains(QStringLiteral("loader.*")) && groups.contains(QStringLiteral("repair.*")) &&
                  !groups.contains(QStringLiteral("logs.*")) && !groups.contains(QStringLiteral("crash.*")) &&
                  !groups.contains(QStringLiteral("resources.*")) && !groups.contains(QStringLiteral("play.*")) &&
                  !groups.contains(QStringLiteral("server.*")),
              "工具：不可用清单按前缀合并，日志、崩溃、平台搜索、play.* 与 server.* 不在其中",
              groups.join(QStringLiteral(", ")));
        // 服务端工具反过来只在服务端会话里下发：客户端会话（锁没锁实例都一样）只藏 server.*。
        check(AgentToolRegistry::unavailableGroups(unlocked) == QStringList{QStringLiteral("server.*")} &&
                  AgentToolRegistry::unavailableGroups(locked) == QStringList{QStringLiteral("server.*")},
              "工具：客户端会话的不可用清单只有服务端工具",
              AgentToolRegistry::unavailableGroups(locked).join(QStringLiteral(", ")));

        const auto context = [](QString *) { return AgentToolContext{}; };
        AgentFileTools files;
        AgentArtifactStore artifacts;
        AgentFileToolEngine fileEngine(&files, &artifacts, context);
        AgentWorkflowEngine workflowEngine(nullptr);
        AgentSkillToolEngine skillEngine;
        const auto namesOf = [](const AgentCompositeToolEngine &engine) {
            QStringList names;
            for (const QJsonValue &value : engine.schemas()) {
                names.append(value.toObject()
                                 .value(QStringLiteral("function"))
                                 .toObject()
                                 .value(QStringLiteral("name"))
                                 .toString());
            }
            return names;
        };
        AgentCompositeToolEngine serverComposite;
        serverComposite.addEngine(&fileEngine);
        serverComposite.addEngine(&workflowEngine);
        serverComposite.addEngine(&skillEngine);
        serverComposite.setAvailabilityProvider([server] { return server; });
        const QStringList serverTools = namesOf(serverComposite);
        check(!serverTools.contains(QStringLiteral("fs_read")) &&
                  !serverTools.contains(QStringLiteral("fs_list")) &&
                  serverTools.contains(QStringLiteral("artifact_read")) &&
                  serverTools.contains(QStringLiteral("workflow_submitPlan")),
              "工具：服务端会话的工具表去掉文件工具、保留 artifact 与工作流工具",
              serverTools.join(QStringLiteral(", ")));

        AgentCompositeToolEngine clientComposite;
        clientComposite.addEngine(&fileEngine);
        clientComposite.addEngine(&workflowEngine);
        clientComposite.addEngine(&skillEngine);
        clientComposite.setAvailabilityProvider([locked] { return locked; });
        check(namesOf(clientComposite).contains(QStringLiteral("fs_read")),
              "工具：锁定实例的会话工具表保留文件工具");

        // 模型硬调一个没下发的工具：当场说清，不走到子引擎、也不弹审批。
        const AgentToolResult refused = serverComposite.invoke(callFor(
            QStringLiteral("fs.read"), QJsonObject{{QStringLiteral("path"), QStringLiteral("config/a.toml")}}));
        check(refused.status == AgentToolResult::Status::Error &&
                  refused.data.value(QStringLiteral("unavailable")).toBool() &&
                  refused.data.value(QStringLiteral("errorCode")).toString() ==
                      QStringLiteral("missing_required_context"),
              "工具：服务端会话硬调实例工具当场拒绝", refused.summary);

        // 游戏内提问那一回合：只答不改，工具表收窄到查游戏、联网、加载手册与上报阻塞。
        AgentToolAvailability inGame;
        inGame.instanceLocked = true;
        inGame.inGameTurn = true;
        check(AgentToolRegistry::availableInSession(QStringLiteral("game.context"), inGame) &&
                  AgentToolRegistry::availableInSession(QStringLiteral("game.perf"), inGame) &&
                  AgentToolRegistry::availableInSession(QStringLiteral("web.search"), inGame) &&
                  AgentToolRegistry::availableInSession(QStringLiteral("skill.load"), inGame) &&
                  AgentToolRegistry::availableInSession(QStringLiteral("workflow.reportBlocked"),
                                                        inGame) &&
                  AgentToolRegistry::availableInSession(QStringLiteral("perf.sample"), inGame) &&
                  !AgentToolRegistry::availableInSession(QStringLiteral("fs.read"), inGame) &&
                  !AgentToolRegistry::availableInSession(QStringLiteral("mods.list"), inGame) &&
                  !AgentToolRegistry::availableInSession(QStringLiteral("play.launch"), inGame) &&
                  !AgentToolRegistry::availableInSession(QStringLiteral("workflow.submitPlan"),
                                                         inGame) &&
                  !AgentToolRegistry::availableInSession(QStringLiteral("mcp__x__y"), inGame),
              "工具：游戏内提问那一回合只留查游戏、联网、加载手册、上报阻塞与进程取样");
        const QStringList inGameGroups = AgentToolRegistry::unavailableGroups(inGame);
        check(inGameGroups.contains(QStringLiteral("fs.*")) &&
                  inGameGroups.contains(QStringLiteral("mods.*")) &&
                  inGameGroups.contains(QStringLiteral("play.*")) &&
                  inGameGroups.contains(QStringLiteral("repair.*")) &&
                  !inGameGroups.contains(QStringLiteral("game.*")) &&
                  !inGameGroups.contains(QStringLiteral("web.*")) &&
                  !inGameGroups.contains(QStringLiteral("skill.*")),
              "工具：游戏内提问那一回合的不可用清单按组合并",
              inGameGroups.join(QStringLiteral(", ")));

        AgentCompositeToolEngine inGameComposite;
        inGameComposite.addEngine(&fileEngine);
        inGameComposite.addEngine(&workflowEngine);
        inGameComposite.addEngine(&skillEngine);
        inGameComposite.setAvailabilityProvider([inGame] { return inGame; });
        const QStringList inGameTools = namesOf(inGameComposite);
        check(!inGameTools.contains(QStringLiteral("fs_read")) &&
                  !inGameTools.contains(QStringLiteral("workflow_submitPlan")) &&
                  inGameTools.contains(QStringLiteral("skill_load")),
              "工具：游戏内提问那一回合的工具表去掉文件与工作流工具、保留 skill.load",
              inGameTools.join(QStringLiteral(", ")));
        const AgentToolResult refusedInGame = inGameComposite.invoke(callFor(
            QStringLiteral("fs.read"), QJsonObject{{QStringLiteral("path"), QStringLiteral("config/a.toml")}}));
        check(refusedInGame.status == AgentToolResult::Status::Error &&
                  refusedInGame.data.value(QStringLiteral("unavailable")).toBool() &&
                  refusedInGame.data.value(QStringLiteral("scope")).toString() ==
                      QStringLiteral("in-game") &&
                  refusedInGame.data.value(QStringLiteral("errorCode")).toString() ==
                      QStringLiteral("unsupported_operation") &&
                  refusedInGame.summary.contains(QStringLiteral("只答不改")),
              "工具：游戏内提问那一回合硬调写工具当场拒绝", refusedInGame.summary);
    }

    // ---------- P1：高频参数别名与 modelSchema 下限说明 ----------
    {
        QJsonArray notes;
        const AgentToolSpec searchSpec = AgentToolRegistry::find(QStringLiteral("logs.search"));
        const QJsonObject expanded = AgentToolRegistry::canonicalArguments(
            searchSpec,
            QJsonObject{{QStringLiteral("query"), QStringLiteral("Mixin")},
                        {QStringLiteral("contextLines"), 2}},
            &notes);
        check(!expanded.contains(QStringLiteral("contextLines")) &&
                  expanded.value(QStringLiteral("before")).toInt(-1) == 2 &&
                  expanded.value(QStringLiteral("after")).toInt(-1) == 2 &&
                  !notes.isEmpty(),
              "P1：logs.search 的 contextLines 自动展开为 before/after");

        const QJsonObject partial = AgentToolRegistry::canonicalArguments(
            searchSpec,
            QJsonObject{{QStringLiteral("query"), QStringLiteral("Mixin")},
                        {QStringLiteral("before"), 5},
                        {QStringLiteral("contextLines"), 2}});
        check(partial.value(QStringLiteral("before")).toInt(-1) == 5 &&
                  partial.value(QStringLiteral("after")).toInt(-1) == 2,
              "P1：logs.search 已给 before 时仅补 after");

        const auto checkAlias = [](const QString &tool, const QString &aliasKey,
                                   const QString &canonKey, const QJsonValue &val) {
            const AgentToolSpec spec = AgentToolRegistry::find(tool);
            const QJsonObject out =
                AgentToolRegistry::canonicalArguments(spec, QJsonObject{{aliasKey, val}});
            return !out.contains(aliasKey) && out.value(canonKey) == val;
        };
        check(checkAlias(QStringLiteral("workflow.amendPlan"), QStringLiteral("steps"),
                         QStringLiteral("planSteps"), QJsonArray{}),
              "P1：workflow.amendPlan 支持 steps 别名");
        check(checkAlias(QStringLiteral("logs.tail"), QStringLiteral("limit"),
                         QStringLiteral("lines"), 50),
              "P1：logs.tail 支持 limit 别名");
        check(checkAlias(QStringLiteral("fs.read"), QStringLiteral("length"),
                         QStringLiteral("maxBytes"), 4096),
              "P1：fs.read 支持 length 别名");
        check(checkAlias(QStringLiteral("artifact.read"), QStringLiteral("maxChars"),
                         QStringLiteral("length"), 2000),
              "P1：artifact.read 支持 maxChars 别名");
        check(checkAlias(QStringLiteral("mods.listVersions"), QStringLiteral("pageSize"),
                         QStringLiteral("limit"), 20),
              "P1：mods.listVersions 支持 pageSize 别名");

        const QJsonObject artSearchModel =
            AgentToolRegistry::modelSchema(AgentToolRegistry::find(QStringLiteral("artifact.search")).schema);
        const QString queryDesc = artSearchModel.value(QStringLiteral("properties")).toObject()
                                      .value(QStringLiteral("query")).toObject()
                                      .value(QStringLiteral("description")).toString();
        const QJsonObject readRangeModel =
            AgentToolRegistry::modelSchema(AgentToolRegistry::find(QStringLiteral("logs.readRange")).schema);
        const QString startLineDesc = readRangeModel.value(QStringLiteral("properties")).toObject()
                                          .value(QStringLiteral("startLine")).toObject()
                                          .value(QStringLiteral("description")).toString();
        const QJsonObject submitPlanModel =
            AgentToolRegistry::modelSchema(AgentToolRegistry::find(QStringLiteral("workflow.submitPlan")).schema);
        const QString stepsDesc = submitPlanModel.value(QStringLiteral("properties")).toObject()
                                      .value(QStringLiteral("steps")).toObject()
                                      .value(QStringLiteral("description")).toString();
        check(queryDesc.contains(QStringLiteral("non-empty")) &&
                  startLineDesc.contains(QStringLiteral("(min 1)")) &&
                  stepsDesc.contains(QStringLiteral("(min 1 item)")),
              "P1：modelSchema 将裁掉的 minLength/minimum/minItems 写进 description（最短写法）",
              queryDesc + QLatin1Char('|') + startLineDesc + QLatin1Char('|') + stepsDesc);
    }
}
