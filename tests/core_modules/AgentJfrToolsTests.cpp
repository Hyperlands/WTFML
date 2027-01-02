/**
 * @file AgentJfrToolsTests.cpp
 * @brief `perf.jfr`：schema 与作用域、诊断命令开关、审批卡、四步录制、异常计数与清理。
 *
 * 进程执行与等待都换成假的（`setRunnerForTest` / `setWaiterForTest`），不碰真游戏、不留录制文件；
 * 计数那部分是纯函数（`AgentJfrToolEngine::summarize`），直接喂 `jfr print --json` 的形状。
 */

#include "Support.hpp"

#include "AgentLauncherTestHost.hpp"

#include "agent/AgentApprovalPolicy.hpp"
#include "agent/AgentJfrToolEngine.hpp"
#include "agent/AgentSettings.hpp"
#include "agent/AgentTool.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QStandardPaths>
#include <QStringList>
#include <QTemporaryDir>
#include <QThread>

#include <functional>

namespace {

Agent::ToolCall jfrCall(const QJsonObject &arguments = {}) {
    Agent::ToolCall call;
    call.id = QStringLiteral("call-jfr");
    call.name = QStringLiteral("perf.jfr");
    call.arguments = arguments;
    return call;
}

AgentToolContext clientContext() {
    AgentToolContext context;
    context.sessionId = QStringLiteral("session-1");
    context.instanceId = QStringLiteral("1.20.1-Fabric");
    context.instanceName = QStringLiteral("我的整合包");
    context.gameRootId = QStringLiteral("root-1");
    context.rootPath = QStringLiteral("C:/game/versions/1.20.1-Fabric");
    context.providerHost = QStringLiteral("api.example.com");
    return context;
}

/// 假宿主：进程在不在、jcmd / jfr 找不找得到都能逐格摆。
class JfrHost final : public AgentLauncherTestHost {
public:
    bool running = true;
    qint64 pid = 4242;
    bool toolsFound = true;
    QString problemText;
    /// `jfrTools()` 回的路径；真机那一趟换成 PATH 上真的 jcmd / jfr。
    QString jcmd = QStringLiteral("C:/Java/bin/jcmd.exe");
    QString jfr = QStringLiteral("C:/Java/bin/jfr.exe");

    bool runningGameProcess(const QString &instanceId, qint64 *processId,
                            QString *problem) override {
        Q_UNUSED(instanceId);
        if (!running) {
            if (problem != nullptr) *problem = QStringLiteral("没有在跑。");
            return false;
        }
        if (processId != nullptr) *processId = pid;
        return true;
    }

    bool jfrTools(const QString &instanceId, QString *jcmdPath, QString *jfrPath,
                  QString *problem) override {
        Q_UNUSED(instanceId);
        if (!toolsFound) {
            if (problem != nullptr) *problem = QStringLiteral("JRE 不带 jcmd 与 jfr。");
            return false;
        }
        if (jcmdPath != nullptr) *jcmdPath = jcmd;
        if (jfrPath != nullptr) *jfrPath = jfr;
        return true;
    }
};

/// 一条 `jdk.JavaExceptionThrow` 事件：先 JDK 构造帧，再给若干应用帧。
/// `thrownClass` 按 `jfr print --json` 的真实形状给（一个带 `name` 的对象）。
QJsonObject throwEvent(const QString &thrownClass, const QJsonArray &frames) {
    return QJsonObject{
        {QStringLiteral("type"), QStringLiteral("jdk.JavaExceptionThrow")},
        {QStringLiteral("values"),
         QJsonObject{{QStringLiteral("thrownClass"),
                      QJsonObject{{QStringLiteral("name"), thrownClass}}},
                     {QStringLiteral("message"), QStringLiteral("boom")},
                     {QStringLiteral("stackTrace"),
                      QJsonObject{{QStringLiteral("truncated"), false},
                                  {QStringLiteral("frames"), frames}}}}}};
}

QJsonObject frame(const QString &type, const QString &name, int line) {
    return QJsonObject{
        {QStringLiteral("method"),
         QJsonObject{{QStringLiteral("type"), QJsonObject{{QStringLiteral("name"), type}}},
                     {QStringLiteral("name"), name}}},
        {QStringLiteral("lineNumber"), line}};
}

QByteArray recordingJson(const QJsonArray &events) {
    return QJsonDocument(QJsonObject{{QStringLiteral("recording"),
                                      QJsonObject{{QStringLiteral("events"), events}}}})
        .toJson(QJsonDocument::Compact);
}

/// 假执行器：按命令行里的关键字回话，并记下每一条命令。
struct FakeRunner {
    QStringList commands;
    QStringList files;
    int startExit = 0;
    int dumpExit = 0;
    int stopExit = 0;
    int printExit = 0;
    QByteArray printOutput;
    bool createDumpFile = true;
    /// 打印那一步不回调：用来验「卡在最后一步时取消」。
    bool hangOnPrint = false;

    AgentJfrToolEngine::Runner runner() {
        return [this](const QString &program, const QStringList &arguments, int,
                      const std::function<void(bool, int, const QByteArray &)> &done) {
            commands.append(QFileInfo(program).fileName() + QLatin1Char(' ') +
                            arguments.join(QLatin1Char(' ')));
            if (arguments.contains(QStringLiteral("JFR.start"))) {
                done(true, startExit, QByteArray("Started recording 1."));
                return;
            }
            if (arguments.contains(QStringLiteral("JFR.dump"))) {
                for (const QString &argument : arguments) {
                    if (!argument.startsWith(QStringLiteral("filename="))) continue;
                    const QString path = argument.mid(9);
                    files.append(path);
                    if (createDumpFile) {
                        QFile file(path);
                        if (file.open(QIODevice::WriteOnly)) file.write("jfr");
                    }
                }
                done(true, dumpExit, QByteArray("Dumped recording."));
                return;
            }
            if (arguments.contains(QStringLiteral("JFR.stop"))) {
                done(true, stopExit, QByteArray("Stopped recording."));
                return;
            }
            if (hangOnPrint) return;
            done(true, printExit, printOutput);
        };
    }
};

}  // namespace

void runAgentJfrToolsTests() {
    section("perf.jfr：schema、开关、审批、四步录制与异常计数");

    // ---------- 计数：纯函数 ----------
    {
        const QJsonArray frames{
            frame(QStringLiteral("java/lang/Throwable"), QStringLiteral("<init>"), 286),
            frame(QStringLiteral("java/lang/Exception"), QStringLiteral("<init>"), 45),
            frame(QStringLiteral("net/minecraft/world/entity/Mob"), QStringLiteral("tick"), 12),
            frame(QStringLiteral("com/example/armor/Lookup"), QStringLiteral("byName"), 77)};
        const QJsonArray jdkOnly{frame(QStringLiteral("java/lang/Throwable"),
                                       QStringLiteral("<init>"), 286),
                                 frame(QStringLiteral("java/util/HashMap"),
                                       QStringLiteral("get"), 3)};
        const QJsonArray events{
            throwEvent(QStringLiteral("java.lang.IllegalStateException"), frames),
            throwEvent(QStringLiteral("java.lang.IllegalStateException"), frames),
            throwEvent(QStringLiteral("java.lang.NullPointerException"), jdkOnly),
            QJsonObject{{QStringLiteral("type"), QStringLiteral("jdk.ExecutionSample")},
                        {QStringLiteral("values"), QJsonObject{}}}};
        const QJsonObject summary = AgentJfrToolEngine::summarize(recordingJson(events), 10, false);
        check(summary.value(QStringLiteral("events")).toObject()
                      .value(QStringLiteral("total")).toInt() == 4 &&
                  summary.value(QStringLiteral("events")).toObject()
                      .value(QStringLiteral("javaExceptionThrow")).toInt() == 3,
              "perf.jfr 计数：只数异常事件，别的事件不进来");
        check(qAbs(summary.value(QStringLiteral("perSecond")).toDouble() - 0.3) < 0.05,
              "perf.jfr 计数：每秒次数按窗口秒数算");
        const QJsonArray byClass = summary.value(QStringLiteral("byClass")).toArray();
        check(byClass.size() == 2 &&
                  byClass.at(0).toObject().value(QStringLiteral("class")).toString() ==
                      QStringLiteral("java.lang.IllegalStateException") &&
                  byClass.at(0).toObject().value(QStringLiteral("count")).toInt() == 2,
              "perf.jfr 计数：按异常类计数，多的在前（类名取自 thrownClass.name，斜杠换点号）");
        const QJsonArray bySite = summary.value(QStringLiteral("byThrowSite")).toArray();
        check(bySite.size() == 2 &&
                  bySite.at(0).toObject().value(QStringLiteral("site")).toString() ==
                      QStringLiteral("net.minecraft.world.entity.Mob.tick(12)") &&
                  bySite.at(0).toObject().value(QStringLiteral("count")).toInt() == 2,
              "perf.jfr 计数：抛出点取栈里第一个不是 JDK 的帧");
        check(bySite.at(1).toObject().value(QStringLiteral("site")).toString() ==
                  QStringLiteral("java.lang.Throwable.<init>(286)"),
              "perf.jfr 计数：全是 JDK 帧时退回最外面那一帧");
        check(bySite.at(0).toObject().value(QStringLiteral("classes")).toArray().size() == 1,
              "perf.jfr 计数：抛出点那一行带着它见过的异常类");
        check(!summary.value(QStringLiteral("truncated")).toBool(),
              "perf.jfr 计数：没截断时如实标 false");
        check(AgentJfrToolEngine::summarize(QByteArray("not json"), 10, false).isEmpty(),
              "perf.jfr 计数：解析不了回空对象");
        const QJsonObject empty = AgentJfrToolEngine::summarize(recordingJson({}), 5, true);
        check(empty.value(QStringLiteral("events")).toObject()
                      .value(QStringLiteral("javaExceptionThrow")).toInt() == 0 &&
                  empty.value(QStringLiteral("byClass")).toArray().isEmpty() &&
                  empty.value(QStringLiteral("truncated")).toBool(),
              "perf.jfr 计数：一帧没有时各表为空，截断标记照给");
    }

    // ---------- 注册表与作用域 ----------
    {
        const AgentToolSpec spec = AgentToolRegistry::find(QStringLiteral("perf.jfr"));
        check(spec.name == QStringLiteral("perf.jfr") && spec.risk == AgentRisk::Command,
              "perf.jfr：登记在注册表里，风险档是命令");
        check(AgentToolRegistry::scopeOf(QStringLiteral("perf.jfr")) == AgentToolScope::Instance,
              "perf.jfr：作用域是「必须有锁定的客户端实例」");
        AgentToolAvailability server;
        server.serverSession = true;
        AgentToolAvailability client;
        client.instanceLocked = true;
        check(!AgentToolRegistry::availableInSession(QStringLiteral("perf.jfr"), server) &&
                  AgentToolRegistry::availableInSession(QStringLiteral("perf.jfr"), client),
              "perf.jfr：服务端会话不下发");
        const QJsonObject model = AgentToolRegistry::modelSchema(spec.schema);
        check(model.value(QStringLiteral("properties")).toObject()
                  .value(QStringLiteral("seconds")).toObject()
                  .value(QStringLiteral("maximum")).toInt() == AgentJfrToolEngine::kMaxSeconds,
              "perf.jfr：模型视图里 seconds 的上限给得出来");
        check(AgentToolRegistry::toolsWithoutScope().isEmpty(),
              "perf.jfr：登记了作用域",
              AgentToolRegistry::toolsWithoutScope().join(QStringLiteral(", ")));
        // 三档都逐次确认：底线清单。
        Agent::ToolCall call = jfrCall();
        check(AgentApprovalPolicy::alwaysConfirm(call),
              "perf.jfr：属于底线清单，三档都要逐次确认");
    }

    // ---------- 开关、上下文与宿主：不到审批那一步就回绝 ----------
    {
        JfrHost host;
        AgentJfrToolEngine engine(&host, [](QString *) { return clientContext(); });
        AgentSettings::setDiagnoseCommandsEnabled(false);
        const AgentToolResult off = engine.invoke(jfrCall());
        check(off.status == AgentToolResult::Status::Error &&
                  off.summary.contains(QStringLiteral("默认关闭")),
              "perf.jfr：诊断命令关着时拒绝执行", off.summary);
        AgentSettings::setDiagnoseCommandsEnabled(true);

        const AgentToolResult tooLong =
            engine.invoke(jfrCall(QJsonObject{{QStringLiteral("seconds"), 61}}));
        check(tooLong.status == AgentToolResult::Status::Error &&
                  tooLong.data.value(QStringLiteral("errorCode")).toString() ==
                      QStringLiteral("invalid_arguments"),
              "perf.jfr：seconds 超过上限回 invalid_arguments");
        check(engine.invoke(jfrCall(QJsonObject{{QStringLiteral("nope"), 1}})).status ==
                  AgentToolResult::Status::Error,
              "perf.jfr：不认的字段被拒绝");

        AgentJfrToolEngine noHost(nullptr, [](QString *) { return clientContext(); });
        check(noHost.invoke(jfrCall()).data.value(QStringLiteral("errorCode")).toString() ==
                  QStringLiteral("unsupported_operation"),
              "perf.jfr：宿主没接上回 unsupported_operation");

        AgentJfrToolEngine noInstance(&host, [](QString *problem) {
            *problem = QStringLiteral("会话尚未锁定实例。");
            return AgentToolContext{};
        });
        check(noInstance.invoke(jfrCall())
                  .data.value(QStringLiteral("errorCode")).toString() ==
                  QStringLiteral("missing_required_context"),
              "perf.jfr：没锁实例时回 missing_required_context");

        host.running = false;
        const AgentToolResult notRunning = engine.invoke(jfrCall());
        check(notRunning.status == AgentToolResult::Status::Error &&
                  notRunning.data.value(QStringLiteral("errorCode")).toString() ==
                      QStringLiteral("not_found") &&
                  notRunning.summary.contains(QStringLiteral("没有在跑")),
              "perf.jfr：游戏没在运行时回 not_found");
        host.running = true;

        host.toolsFound = false;
        const AgentToolResult noTools = engine.invoke(jfrCall());
        check(noTools.status == AgentToolResult::Status::Error &&
                  noTools.summary.contains(QStringLiteral("JRE 不带")),
              "perf.jfr：找不到 jcmd / jfr 时把宿主的原因带给模型", noTools.summary);
        host.toolsFound = true;
        engine.cancelPending();
    }

    // ---------- 审批卡 ----------
    {
        JfrHost host;
        AgentJfrToolEngine engine(&host, [](QString *) { return clientContext(); });
        AgentSettings::setDiagnoseCommandsEnabled(true);
        const AgentToolResult asked = engine.invoke(jfrCall());
        const QString approvalId = asked.approval.value(QStringLiteral("approvalId")).toString();
        check(asked.status == AgentToolResult::Status::ApprovalRequired && !approvalId.isEmpty(),
              "perf.jfr：先出审批卡");
        const QString preview = asked.approval.value(QStringLiteral("preview")).toString();
        check(preview.contains(QStringLiteral("JFR.start")) &&
                  preview.contains(QStringLiteral("JFR.dump")) &&
                  preview.contains(QStringLiteral("JFR.stop")) &&
                  preview.contains(QStringLiteral("jdk.JavaExceptionThrow")) &&
                  preview.contains(QStringLiteral("等待 10 秒")),
              "perf.jfr：审批卡上四步命令行与等待秒数都写出来", preview);
        check(engine.resolveApproval(QStringLiteral("nope"), true).status ==
                  AgentToolResult::Status::Error,
              "perf.jfr：过期的审批 id 直接报失效");
        const AgentToolResult denied = engine.resolveApproval(approvalId, false);
        check(denied.status == AgentToolResult::Status::Error &&
                  denied.error.kind == Agent::ErrorKind::ApprovalDenied &&
                  denied.data.value(QStringLiteral("denied")).toBool(),
              "perf.jfr：拒绝后不执行");
        check(engine.invoke(jfrCall()).status == AgentToolResult::Status::ApprovalRequired,
              "perf.jfr：拒绝之后可以再申请");
        engine.cancelPending();
    }

    // ---------- 正常一趟：四步按顺序跑，结果经 sink 回来，录制文件删掉 ----------
    {
        JfrHost host;
        FakeRunner fake;
        fake.printOutput = recordingJson(QJsonArray{
            throwEvent(QStringLiteral("java.lang.IllegalStateException"),
                       QJsonArray{frame(QStringLiteral("java/lang/Throwable"),
                                        QStringLiteral("<init>"), 286),
                                   frame(QStringLiteral("com/example/armor/Lookup"),
                                         QStringLiteral("byName"), 77)}),
            throwEvent(QStringLiteral("java.lang.IllegalStateException"),
                       QJsonArray{frame(QStringLiteral("com/example/armor/Lookup"),
                                        QStringLiteral("byName"), 77)})});
        AgentJfrToolEngine engine(&host, [](QString *) { return clientContext(); });
        engine.setRunnerForTest(fake.runner());
        engine.setWaiterForTest([](int, const std::function<void()> &done) { done(); });
        AgentSettings::setDiagnoseCommandsEnabled(true);
        AgentToolResult delivered;
        int deliveries = 0;
        engine.setCompletionSink([&](const Agent::ToolCall &, const AgentToolResult &result) {
            delivered = result;
            ++deliveries;
        });

        const AgentToolResult asked =
            engine.invoke(jfrCall(QJsonObject{{QStringLiteral("seconds"), 5}}));
        const AgentToolResult pending =
            engine.resolveApproval(asked.approval.value(QStringLiteral("approvalId")).toString(), true);
        check(pending.status == AgentToolResult::Status::Pending, "perf.jfr：批准后先回 Pending");
        check(deliveries == 1 && delivered.status == AgentToolResult::Status::Ok,
              "perf.jfr：四步跑完经 sink 交回结果", delivered.summary);
        check(fake.commands.size() == 4 &&
                  fake.commands.at(0).startsWith(QStringLiteral("jcmd.exe")) &&
                  fake.commands.at(0).contains(QStringLiteral("JFR.start")) &&
                  fake.commands.at(1).contains(QStringLiteral("JFR.dump")) &&
                  fake.commands.at(2).contains(QStringLiteral("JFR.stop")) &&
                  fake.commands.at(3).startsWith(QStringLiteral("jfr.exe")) &&
                  fake.commands.at(3).contains(QStringLiteral("jdk.JavaExceptionThrow")),
              "perf.jfr：启录、导出、停录、打印四步按顺序跑",
              fake.commands.join(QStringLiteral(" | ")));
        check(delivered.data.value(QStringLiteral("seconds")).toInt() == 5 &&
                  delivered.data.value(QStringLiteral("events")).toObject()
                      .value(QStringLiteral("javaExceptionThrow")).toInt() == 2 &&
                  delivered.data.value(QStringLiteral("byThrowSite")).toArray().size() == 1 &&
                  delivered.data.value(QStringLiteral("untrusted")).toBool(),
              "perf.jfr：结果带窗口秒数、异常计数与不可信标记");
        check(delivered.data.value(QStringLiteral("evidence")).toArray().size() == 1 &&
                  delivered.data.value(QStringLiteral("evidenceIds")).toArray().size() == 1,
              "perf.jfr：结果带一条证据");
        const QString json =
            QString::fromUtf8(QJsonDocument(delivered.data).toJson(QJsonDocument::Compact));
        check(!json.contains(QStringLiteral("4242")) && !json.contains(QStringLiteral("C:/Java")) &&
                  !json.contains(QStringLiteral("wtfml-jfr-")),
              "perf.jfr：进程号、工具路径与录制文件路径都不进模型输出");
        check(fake.files.size() == 1 && !QFileInfo::exists(fake.files.constFirst()),
              "perf.jfr：录制文件分析完就删");
        // 槽位放掉：可以再录。
        check(engine.invoke(jfrCall()).status == AgentToolResult::Status::ApprovalRequired,
              "perf.jfr：录完之后可以再申请");
        engine.cancelPending();
    }

    // ---------- 失败与取消 ----------
    {
        JfrHost host;
        AgentSettings::setDiagnoseCommandsEnabled(true);
        const auto runOnce = [&host](const std::function<void(FakeRunner &)> &tweak,
                                     AgentToolResult *out) {
            FakeRunner fake;
            tweak(fake);
            AgentJfrToolEngine engine(&host, [](QString *) { return clientContext(); });
            engine.setRunnerForTest(fake.runner());
            engine.setWaiterForTest([](int, const std::function<void()> &done) { done(); });
            AgentToolResult delivered;
            engine.setCompletionSink([&delivered](const Agent::ToolCall &,
                                                  const AgentToolResult &result) {
                delivered = result;
            });
            const AgentToolResult asked = engine.invoke(jfrCall());
            engine.resolveApproval(asked.approval.value(QStringLiteral("approvalId")).toString(),
                                   true);
            *out = delivered;
            return fake;
        };

        AgentToolResult result;
        FakeRunner failedStart =
            runOnce([](FakeRunner &fake) { fake.startExit = 1; }, &result);
        check(result.status == AgentToolResult::Status::Error &&
                  result.summary.contains(QStringLiteral("录制没能开始")) &&
                  failedStart.commands.size() == 1,
              "perf.jfr：启录失败就停在这一步", result.summary);

        FakeRunner failedDump =
            runOnce([](FakeRunner &fake) { fake.dumpExit = 1; }, &result);
        check(result.status == AgentToolResult::Status::Error &&
                  result.summary.contains(QStringLiteral("导出失败")) &&
                  failedDump.commands.size() == 3 &&
                  failedDump.commands.constLast().contains(QStringLiteral("JFR.stop")),
              "perf.jfr：导出失败也把录制停掉再报错", result.summary);

        FakeRunner badPrint = runOnce(
            [](FakeRunner &fake) { fake.printOutput = QByteArray("not json"); }, &result);
        check(result.status == AgentToolResult::Status::Error &&
                  result.summary.contains(QStringLiteral("解析不了")) &&
                  !QFileInfo::exists(badPrint.files.constFirst()),
              "perf.jfr：打印结果解析不了时如实报错并删掉录制文件", result.summary);
    }
    {
        // 取消：卡在最后一步（打印）时取消，要能收掉并把已经导出的录制文件删掉。
        JfrHost host;
        FakeRunner fake;
        fake.hangOnPrint = true;
        AgentJfrToolEngine engine(&host, [](QString *) { return clientContext(); });
        engine.setRunnerForTest(fake.runner());
        engine.setWaiterForTest([](int, const std::function<void()> &done) { done(); });
        AgentSettings::setDiagnoseCommandsEnabled(true);
        AgentToolResult delivered;
        int deliveries = 0;
        engine.setCompletionSink([&](const Agent::ToolCall &, const AgentToolResult &result) {
            delivered = result;
            ++deliveries;
        });
        const AgentToolResult asked = engine.invoke(jfrCall());
        engine.resolveApproval(asked.approval.value(QStringLiteral("approvalId")).toString(), true);
        check(deliveries == 0 && fake.files.size() == 1,
              "perf.jfr：卡在打印那一步时还没有结果，录制文件已经导出");
        const AgentToolResult busy = engine.invoke(jfrCall());
        check(busy.status == AgentToolResult::Status::Error &&
                  busy.data.value(QStringLiteral("errorCode")).toString() ==
                      QStringLiteral("transaction_conflict"),
              "perf.jfr：上一段没结束时再来一发回 transaction_conflict");
        engine.cancelPending();
        check(deliveries == 1 && delivered.error.kind == Agent::ErrorKind::Cancelled,
              "perf.jfr：取消时交回一条 Cancelled");
        check(fake.files.size() == 1 && !QFileInfo::exists(fake.files.constFirst()),
              "perf.jfr：取消也把录制文件删掉");
        // 取消之后槽位放掉。
        check(engine.invoke(jfrCall()).status == AgentToolResult::Status::ApprovalRequired,
              "perf.jfr：取消之后可以再申请");
        engine.cancelPending();
    }

    // ---------- 真机一趟（要 JDK，默认跳过）----------
    // 设 `WTFML_AGENT_JFR_LIVE=1` 才跑：起一个真 JVM 不停抛异常，用真的 jcmd / jfr 走完四步。
    if (qEnvironmentVariableIsSet("WTFML_AGENT_JFR_LIVE")) {
        const QString java = QStandardPaths::findExecutable(QStringLiteral("java"));
        const QString jcmd = QStandardPaths::findExecutable(QStringLiteral("jcmd"));
        const QString jfr = QStandardPaths::findExecutable(QStringLiteral("jfr"));
        check(!java.isEmpty() && !jcmd.isEmpty() && !jfr.isEmpty(),
              "perf.jfr 真机：PATH 上要有 java / jcmd / jfr", java + QLatin1Char(' ') + jcmd);
        QTemporaryDir dir;
        const QString source = dir.filePath(QStringLiteral("Thrower.java"));
        {
            QFile file(source);
            file.open(QIODevice::WriteOnly);
            file.write("public class Thrower {\n"
                       "  static void inner(int i) { if (i % 2 == 0) throw new IllegalStateException(\"boom\"); }\n"
                       "  static void outer(int i) { try { inner(i); } catch (RuntimeException e) { } }\n"
                       "  public static void main(String[] a) throws Exception {\n"
                       "    long end = System.currentTimeMillis() + 30000;\n"
                       "    for (int i = 0; System.currentTimeMillis() < end; i++) { outer(i); Thread.sleep(1); }\n"
                       "  }\n"
                       "}\n");
        }
        QProcess child;
        child.setProgram(java);
        child.setArguments({source});  // 单文件源码启动，不需要 javac
        child.setProcessChannelMode(QProcess::MergedChannels);
        child.start();
        check(child.waitForStarted(20000), "perf.jfr 真机：被测 JVM 起得来", child.errorString());
        QThread::msleep(3000);

        JfrHost host;
        host.pid = child.processId();
        host.jcmd = jcmd;
        host.jfr = jfr;
        AgentJfrToolEngine engine(&host, [](QString *) { return clientContext(); });
        AgentSettings::setDiagnoseCommandsEnabled(true);
        AgentToolResult delivered;
        int deliveries = 0;
        engine.setCompletionSink([&](const Agent::ToolCall &, const AgentToolResult &result) {
            delivered = result;
            ++deliveries;
        });
        const AgentToolResult asked =
            engine.invoke(jfrCall(QJsonObject{{QStringLiteral("seconds"), 2}}));
        check(asked.status == AgentToolResult::Status::ApprovalRequired, "perf.jfr 真机：出审批卡");
        engine.resolveApproval(asked.approval.value(QStringLiteral("approvalId")).toString(), true);
        for (int i = 0; i < 400 && deliveries == 0; ++i) {
            QCoreApplication::processEvents();
            QThread::msleep(50);
        }
        child.kill();
        child.waitForFinished(5000);
        check(deliveries == 1 && delivered.status == AgentToolResult::Status::Ok,
              "perf.jfr 真机：四步跑完并交回结果", delivered.summary);
        const QJsonObject data = delivered.data;
        const int thrown = data.value(QStringLiteral("events")).toObject()
                               .value(QStringLiteral("javaExceptionThrow")).toInt();
        check(thrown > 0 && data.value(QStringLiteral("byThrowSite")).toArray().size() > 0,
              "perf.jfr 真机：真录到异常并认出抛出点",
              QString::fromUtf8(QJsonDocument(data).toJson(QJsonDocument::Compact)).left(600));
        // JVM 自己启动时也会抛几类别的，数量很少：认「最多的那一类是我们抛的那个」。
        const QJsonArray classes = data.value(QStringLiteral("byClass")).toArray();
        check(!classes.isEmpty() &&
                  classes.at(0).toObject().value(QStringLiteral("class")).toString() ==
                      QStringLiteral("java.lang.IllegalStateException") &&
                  classes.at(0).toObject().value(QStringLiteral("count")).toInt() > 100,
              "perf.jfr 真机：按异常类也认得出来",
              QString::fromUtf8(QJsonDocument(data.value(QStringLiteral("byClass")).toArray())
                                    .toJson(QJsonDocument::Compact)));
        const QJsonArray sites = data.value(QStringLiteral("byThrowSite")).toArray();
        check(sites.at(0).toObject().value(QStringLiteral("site")).toString().contains(
                  QStringLiteral("Thrower.inner")),
              "perf.jfr 真机：抛出点是那个循环里的 inner",
              sites.at(0).toObject().value(QStringLiteral("site")).toString());
    }
}
