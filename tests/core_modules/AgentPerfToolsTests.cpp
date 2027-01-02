/**
 * @file AgentPerfToolsTests.cpp
 * @brief `perf.sample` 与 `server.overview`：schema 与作用域、采样循环/单槽/取消、摘要的纯函数、
 *        服务端概况的白名单、路径遮挡与 "Can't keep up" 计数。
 *
 * 采样本身用假会话（`AgentPerfProbe` 的假实现）逐格验，不碰真进程；摘要那部分是纯函数，
 * 直接喂采样点。服务端概况在临时目录里真摆一份 `server.properties`、日志与 `mods/`。
 */

#include "Support.hpp"

#include "AgentLauncherTestHost.hpp"

#include "agent/AgentLauncherTools.hpp"
#include "agent/AgentPerfSampler.hpp"
#include "agent/AgentPerfToolEngine.hpp"
#include "agent/AgentTool.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QThread>
#include <QTimer>

#include <memory>
#include <utility>

namespace {

Agent::ToolCall callFor(const QString &name, const QJsonObject &arguments = {}) {
    Agent::ToolCall call;
    call.id = QStringLiteral("call-1");
    call.name = name;
    call.arguments = arguments;
    return call;
}

void writeFile(const QString &path, const QByteArray &bytes) {
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile file(path);
    if (file.open(QIODevice::WriteOnly)) file.write(bytes);
}

bool near(double actual, double expected) { return qAbs(actual - expected) < 0.05; }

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

/// `perf.sample` 的假宿主：只回答「这个实例现在有没有进程在跑」。
class PerfHost final : public AgentLauncherTestHost {
public:
    bool running = true;
    qint64 pid = 4242;
    QString problemText = QStringLiteral("没有在跑。");

    bool runningGameProcess(const QString &instanceId, qint64 *processId,
                            QString *problem) override {
        Q_UNUSED(instanceId);
        if (!running) {
            if (problem != nullptr) *problem = problemText;
            return false;
        }
        if (processId != nullptr) *processId = pid;
        return true;
    }
};

/// 假采样会话：每拍给固定值，也可以按要求失败。拍数记在共享计数里 —— 会话本身在收尾时
/// 就销毁了，测试不能拿着它的裸指针事后去读。
class FakeProbe final : public AgentPerfProbe {
public:
    bool gpu = true;
    bool fail = false;
    std::shared_ptr<int> samples = std::make_shared<int>(0);

    bool sample(AgentPerfPoint *point, QString *problem) override {
        if (fail) {
            if (problem != nullptr) *problem = QStringLiteral("进程没了。");
            return false;
        }
        ++*samples;
        point->cpuPercent = 12.5;
        point->gpuPercent = gpu ? 55.0 : -1.0;
        point->workingSetBytes = 2LL * 1024 * 1024 * 1024;
        point->privateBytes = 3LL * 1024 * 1024 * 1024;
        if (gpu) point->gpuEngines = QStringList{QStringLiteral("3D"), QStringLiteral("Copy")};
        return true;
    }
    bool gpuSupported() const override { return gpu; }
    int logicalCores() const override { return 16; }
};

/// `server.overview` 的假宿主：`supported` 为假时按 `problemText` / `problemCode` 报错。
class ServerFactsHost final : public AgentLauncherTestHost {
public:
    bool supported = true;
    QJsonObject facts;
    QString problemText;
    QString problemCode;

    bool serverFacts(const QString &serverId, QJsonObject *data, QString *problem,
                     QString *errorCode = nullptr) override {
        Q_UNUSED(serverId);
        if (!supported) {
            if (problem != nullptr) *problem = problemText;
            if (errorCode != nullptr) *errorCode = problemCode;
            return false;
        }
        *data = facts;
        return true;
    }
};

/// 起一次采样并等结果回来（`seconds` 秒 + 一拍）。@p onPending 在拿到 Pending 之后、结果回来之前跑。
AgentToolResult sampleOnce(AgentPerfToolEngine *engine, const QJsonObject &arguments,
                           const std::function<void()> &onPending = {}) {
    AgentToolResult delivered;
    bool got = false;
    QEventLoop loop;
    engine->setCompletionSink([&delivered, &got, &loop](const Agent::ToolCall &,
                                                       const AgentToolResult &result) {
        delivered = result;
        got = true;
        loop.quit();
    });
    QTimer::singleShot(8000, &loop, &QEventLoop::quit);
    const AgentToolResult pending = engine->invoke(callFor(QStringLiteral("perf.sample"), arguments));
    if (pending.status == AgentToolResult::Status::Pending) {
        if (onPending) onPending();
        loop.exec();
    }
    if (!got) return pending;
    return delivered;
}

}  // namespace

void runAgentPerfToolsTests() {
    section("perf.sample / server.overview：schema、作用域、采样与摘要");

    // ---------- 摘要的纯函数 ----------
    {
        QList<AgentPerfPoint> points;
        for (int index = 0; index < 4; ++index) {
            AgentPerfPoint point;
            point.elapsedMs = index * 500;
            point.cpuPercent = 10.0 + index;
            point.gpuPercent = 40.0 + index * 10.0;
            point.workingSetBytes = qint64(index + 1) * 1024;
            point.privateBytes = 4096;
            point.gpuEngines = QStringList{QStringLiteral("3D")};
            points.append(point);
        }
        const QJsonObject summary = summarizeAgentPerfPoints(points, true, 16);
        check(summary.value(QStringLiteral("samples")).toInt() == 4 &&
                  summary.value(QStringLiteral("elapsedMs")).toInt() == 1500 &&
                  summary.value(QStringLiteral("logicalCores")).toInt() == 16,
              "perf 摘要：拍数、时长与逻辑核数");
        const QJsonObject cpu = summary.value(QStringLiteral("cpu")).toObject();
        check(cpu.value(QStringLiteral("samples")).toInt() == 4 &&
                  near(cpu.value(QStringLiteral("avgPercent")).toDouble(), 11.5) &&
                  near(cpu.value(QStringLiteral("maxPercent")).toDouble(), 13.0) &&
                  near(cpu.value(QStringLiteral("minPercent")).toDouble(), 10.0),
              "perf 摘要：处理器的平均、峰值与最低值");
        const QJsonObject gpu = summary.value(QStringLiteral("gpu")).toObject();
        check(gpu.value(QStringLiteral("supported")).toBool() &&
                  gpu.value(QStringLiteral("samples")).toInt() == 4 &&
                  near(gpu.value(QStringLiteral("avgPercent")).toDouble(), 55.0) &&
                  near(gpu.value(QStringLiteral("maxPercent")).toDouble(), 70.0) &&
                  gpu.value(QStringLiteral("engines")).toArray().size() == 1,
              "perf 摘要：显卡的平均、峰值与引擎类型（去重）");
        const QJsonObject memory = summary.value(QStringLiteral("memory")).toObject();
        check(memory.value(QStringLiteral("workingSetAvgBytes")).toInteger() == 2560 &&
                  memory.value(QStringLiteral("workingSetMaxBytes")).toInteger() == 4096 &&
                  memory.value(QStringLiteral("privateMaxBytes")).toInteger() == 4096,
              "perf 摘要：工作集的平均与峰值、私有内存的峰值");
        const QJsonArray series = summary.value(QStringLiteral("series")).toArray();
        check(series.size() == 2 &&
                  series.at(0).toObject().value(QStringLiteral("second")).toInt() == 0 &&
                  near(series.at(0).toObject().value(QStringLiteral("cpuPercent")).toDouble(), 10.5) &&
                  near(series.at(0).toObject().value(QStringLiteral("gpuPercent")).toDouble(), 45.0) &&
                  series.at(1).toObject().value(QStringLiteral("second")).toInt() == 1 &&
                  near(series.at(1).toObject().value(QStringLiteral("cpuPercent")).toDouble(), 12.5) &&
                  near(series.at(1).toObject().value(QStringLiteral("gpuPercent")).toDouble(), 65.0),
              "perf 摘要：按秒取平均的序列");
    }
    {
        // 读不到显卡计数：显卡那一格只有 supported 与 samples，处理器与内存照旧。
        QList<AgentPerfPoint> points;
        AgentPerfPoint point;
        point.elapsedMs = 500;
        point.cpuPercent = 30.0;
        point.gpuPercent = -1.0;
        point.workingSetBytes = 1024;
        points.append(point);
        const QJsonObject summary = summarizeAgentPerfPoints(points, false, 8);
        const QJsonObject gpu = summary.value(QStringLiteral("gpu")).toObject();
        check(!gpu.value(QStringLiteral("supported")).toBool() &&
                  gpu.value(QStringLiteral("samples")).toInt() == 0 &&
                  !gpu.contains(QStringLiteral("avgPercent")) &&
                  !gpu.contains(QStringLiteral("engines")) &&
                  summary.value(QStringLiteral("cpu")).toObject()
                      .value(QStringLiteral("avgPercent")).toDouble() == 30.0,
              "perf 摘要：显卡读不到时只报 supported=false，处理器照旧");
        const QJsonObject empty = summarizeAgentPerfPoints({}, true, 4);
        check(empty.value(QStringLiteral("samples")).toInt() == 0 &&
                  empty.value(QStringLiteral("series")).toArray().isEmpty() &&
                  !empty.contains(QStringLiteral("elapsedMs")),
              "perf 摘要：一拍都没有时不编时长");
    }

    // ---------- 注册表与作用域 ----------
    {
        const AgentToolSpec perf = AgentToolRegistry::find(QStringLiteral("perf.sample"));
        check(perf.name == QStringLiteral("perf.sample") && perf.risk == AgentRisk::ReadOnly,
              "perf.sample：登记在注册表里且是只读");
        check(AgentToolRegistry::scopeOf(QStringLiteral("perf.sample")) == AgentToolScope::Instance,
              "perf.sample：作用域是「必须有锁定的客户端实例」");
        const AgentToolSpec server = AgentToolRegistry::find(QStringLiteral("server.overview"));
        check(server.name == QStringLiteral("server.overview") &&
                  server.risk == AgentRisk::ReadOnly &&
                  AgentToolRegistry::scopeOf(QStringLiteral("server.overview")) ==
                      AgentToolScope::Server,
              "server.overview：登记在注册表里、只读、作用域是服务端会话");
        AgentToolAvailability client;
        client.instanceLocked = true;
        AgentToolAvailability serverSession;
        serverSession.serverSession = true;
        check(!AgentToolRegistry::availableInSession(QStringLiteral("server.overview"), client) &&
                  AgentToolRegistry::availableInSession(QStringLiteral("server.overview"),
                                                        serverSession),
              "server.overview：客户端会话不下发、服务端会话下发");
        check(AgentToolRegistry::unavailableGroups(client)
                  .contains(QStringLiteral("server.*")),
              "server.overview：客户端会话里按组报不可用");
        check(AgentToolRegistry::availableInSession(QStringLiteral("perf.sample"), client) &&
                  !AgentToolRegistry::availableInSession(QStringLiteral("perf.sample"),
                                                         serverSession),
              "perf.sample：服务端会话不下发");
        // 模型视图：上限照旧给，minimum 1 写进 description。
        const QJsonObject model = AgentToolRegistry::modelSchema(perf.schema);
        const QJsonObject seconds =
            model.value(QStringLiteral("properties")).toObject()
                .value(QStringLiteral("seconds")).toObject();
        check(seconds.value(QStringLiteral("maximum")).toInt() == AgentPerfToolEngine::kMaxSeconds &&
                  seconds.value(QStringLiteral("description")).toString().contains(
                      QStringLiteral("(min 1)")),
              "perf.sample：模型视图里 seconds 的上限与下限都说得出来");
        check(AgentToolRegistry::toolsWithoutScope().isEmpty(),
              "新增的两个工具都登记了作用域",
              AgentToolRegistry::toolsWithoutScope().join(QStringLiteral(", ")));
    }

    // ---------- 参数与宿主：不到采样那一步就回绝 ----------
    {
        PerfHost host;
        AgentPerfToolEngine engine(&host, [](QString *) { return clientContext(); });
        check(engine.invoke(callFor(QStringLiteral("perf.bogus"))).status ==
                  AgentToolResult::Status::Error,
              "perf.sample：不认的工具名回错误");
        const AgentToolResult tooLong =
            engine.invoke(callFor(QStringLiteral("perf.sample"), QJsonObject{{QStringLiteral("seconds"), 61}}));
        check(tooLong.status == AgentToolResult::Status::Error &&
                  tooLong.data.value(QStringLiteral("errorCode")).toString() ==
                      QStringLiteral("invalid_arguments"),
              "perf.sample：seconds 超过上限回 invalid_arguments");
        const AgentToolResult tooShort =
            engine.invoke(callFor(QStringLiteral("perf.sample"), QJsonObject{{QStringLiteral("seconds"), 0}}));
        check(tooShort.status == AgentToolResult::Status::Error &&
                  tooShort.data.value(QStringLiteral("errorCode")).toString() ==
                      QStringLiteral("invalid_arguments"),
              "perf.sample：seconds 低于下限回 invalid_arguments");

        AgentPerfToolEngine noHost(nullptr, [](QString *) { return clientContext(); });
        check(noHost.invoke(callFor(QStringLiteral("perf.sample")))
                  .data.value(QStringLiteral("errorCode")).toString() ==
                  QStringLiteral("unsupported_operation"),
              "perf.sample：宿主没接上回 unsupported_operation");

        AgentPerfToolEngine noInstance(&host, [](QString *problem) {
            *problem = QStringLiteral("会话尚未锁定实例。");
            return AgentToolContext{};
        });
        const AgentToolResult locked = noInstance.invoke(callFor(QStringLiteral("perf.sample")));
        check(locked.status == AgentToolResult::Status::Error &&
                  locked.data.value(QStringLiteral("errorCode")).toString() ==
                      QStringLiteral("missing_required_context") &&
                  locked.summary.contains(QStringLiteral("会话尚未锁定实例")),
              "perf.sample：没锁实例时把宿主那句话带给模型");

        host.running = false;
        const AgentToolResult notRunning = engine.invoke(callFor(QStringLiteral("perf.sample")));
        check(notRunning.status == AgentToolResult::Status::Error &&
                  notRunning.data.value(QStringLiteral("errorCode")).toString() ==
                      QStringLiteral("not_found") &&
                  notRunning.summary.contains(QStringLiteral("没有在跑")),
              "perf.sample：游戏没在运行时回 not_found 并带宿主的原因");

        engine.setProbeFactoryForTest([](qint64, QString *problem, QString *code) {
            if (problem != nullptr) *problem = QStringLiteral("没有权限读取这个进程。");
            if (code != nullptr) *code = QStringLiteral("permission_denied");
            return std::unique_ptr<AgentPerfProbe>();
        });
        host.running = true;
        const AgentToolResult denied = engine.invoke(callFor(QStringLiteral("perf.sample")));
        check(denied.status == AgentToolResult::Status::Error &&
                  denied.data.value(QStringLiteral("errorCode")).toString() ==
                      QStringLiteral("permission_denied"),
              "perf.sample：打不开采样会话时按宿主的错误码回绝");
    }

    // ---------- 正常一趟：Pending → 单槽 → 结果经 sink 回来 ----------
    {
        PerfHost host;
        AgentPerfToolEngine engine(&host, [](QString *) { return clientContext(); });
        std::shared_ptr<int> samples;
        engine.setProbeFactoryForTest([&samples](qint64 processId, QString *problem, QString *code) {
            if (processId != 4242) {
                if (problem != nullptr) *problem = QStringLiteral("进程号不对。");
                if (code != nullptr) *code = QStringLiteral("not_found");
                return std::unique_ptr<AgentPerfProbe>();
            }
            auto created = std::make_unique<FakeProbe>();
            samples = created->samples;
            return std::unique_ptr<AgentPerfProbe>(std::move(created));
        });
        bool conflictSeen = false;
        bool serialWhileSampling = true;
        const AgentToolResult result = sampleOnce(
            &engine, QJsonObject{{QStringLiteral("seconds"), 1}}, [&engine, &conflictSeen,
                                                              &serialWhileSampling] {
                const AgentToolResult busy = engine.invoke(callFor(QStringLiteral("perf.sample")));
                conflictSeen = busy.status == AgentToolResult::Status::Error &&
                               busy.data.value(QStringLiteral("errorCode")).toString() ==
                                   QStringLiteral("transaction_conflict");
                serialWhileSampling = !engine.allowsConcurrentRead(callFor(QStringLiteral("perf.sample")));
            });
        check(conflictSeen, "perf.sample：上一发没结束时再来一发回 transaction_conflict");
        check(serialWhileSampling, "perf.sample：采样期间不让同批的只读调用并发");
        check(result.status == AgentToolResult::Status::Ok,
              "perf.sample：采样完成并经 sink 交回结果", result.summary);
        const QJsonObject data = result.data;
        check(data.value(QStringLiteral("seconds")).toInt() == 1 &&
                  data.value(QStringLiteral("intervalMs")).toInt() == AgentPerfToolEngine::kIntervalMs &&
                  data.value(QStringLiteral("instance")).toString() == QStringLiteral("我的整合包"),
              "perf.sample：结果带着秒数、间隔与实例名");
        check(samples != nullptr && *samples >= 2 &&
                  data.value(QStringLiteral("samples")).toInt() == *samples &&
                  data.value(QStringLiteral("cpu")).toObject()
                      .value(QStringLiteral("avgPercent")).toDouble() == 12.5 &&
                  data.value(QStringLiteral("gpu")).toObject()
                      .value(QStringLiteral("supported")).toBool(),
              "perf.sample：至少采到两拍，处理器与显卡按采样会话给的值");
        check(data.value(QStringLiteral("evidence")).toArray().size() == 1 &&
                  data.value(QStringLiteral("evidenceIds")).toArray().size() == 1,
              "perf.sample：结果带一条证据与证据 id");
        const QString json = QString::fromUtf8(QJsonDocument(data).toJson(QJsonDocument::Compact));
        check(!json.contains(QStringLiteral("4242")) && !json.contains(QStringLiteral("C:/game")),
              "perf.sample：进程号与本机路径都不进模型输出");
    }

    // ---------- 采样中断：一拍都没采到就失败 ----------
    {
        PerfHost host;
        AgentPerfToolEngine engine(&host, [](QString *) { return clientContext(); });
        engine.setProbeFactoryForTest([](qint64, QString *, QString *) {
            auto probe = std::make_unique<FakeProbe>();
            probe->fail = true;
            return std::unique_ptr<AgentPerfProbe>(std::move(probe));
        });
        const AgentToolResult result = sampleOnce(&engine, {});
        check(result.status == AgentToolResult::Status::Error &&
                  result.summary.contains(QStringLiteral("进程没了")) &&
                  result.data.value(QStringLiteral("samplesCollected")).toInt() == 0,
              "perf.sample：采样中断时如实报错并给已采到的拍数");
    }

    // ---------- 取消：当场交回 Cancelled，槽位放掉 ----------
    {
        PerfHost host;
        AgentPerfToolEngine engine(&host, [](QString *) { return clientContext(); });
        engine.setProbeFactoryForTest([](qint64, QString *, QString *) {
            return std::unique_ptr<AgentPerfProbe>(std::make_unique<FakeProbe>());
        });
        AgentToolResult delivered;
        int deliveries = 0;
        engine.setCompletionSink([&delivered, &deliveries](const Agent::ToolCall &,
                                                          const AgentToolResult &result) {
            delivered = result;
            ++deliveries;
        });
        const AgentToolResult pending = engine.invoke(callFor(QStringLiteral("perf.sample")));
        check(pending.status == AgentToolResult::Status::Pending, "perf.sample：取消前先拿到 Pending");
        engine.cancelPending();
        check(deliveries == 1 && delivered.status == AgentToolResult::Status::Error &&
                  delivered.error.kind == Agent::ErrorKind::Cancelled,
              "perf.sample：取消时交回一条 Cancelled");
        const AgentToolResult again = engine.invoke(callFor(QStringLiteral("perf.sample")));
        check(again.status == AgentToolResult::Status::Pending,
              "perf.sample：取消之后槽位放掉，可以再采");
        engine.cancelPending();
        check(deliveries == 2, "perf.sample：第二次取消也只交回一条");
    }

    // ---------- server.overview：白名单、计数与路径遮挡 ----------
    {
        QTemporaryDir dir;
        const QString root = dir.path();
        writeFile(root + QStringLiteral("/server.properties"),
                  "# comment\n"
                  "view-distance=10\n"
                  "simulation-distance=8\n"
                  "max-players=20\n"
                  "motd=Hello\n"
                  "rcon.password=super-secret\n"
                  "level-seed=12345\n");
        writeFile(root + QStringLiteral("/logs/latest.log"),
                  "[12:00:00] [Server thread/WARN]: Can't keep up! Is the server overloaded? "
                  "Running 2000ms or 40 ticks behind\n"
                  "[12:00:05] [Server thread/INFO]: something else\n"
                  "[12:00:10] [Server thread/WARN]: Can't keep up! Is the server overloaded? "
                  "Running 3500ms or 70 ticks behind\n");
        writeFile(root + QStringLiteral("/mods/a.jar"), QByteArray("x"));
        writeFile(root + QStringLiteral("/mods/b.jar"), QByteArray("x"));
        writeFile(root + QStringLiteral("/mods/c.jar.disabled"), QByteArray("x"));

        ServerFactsHost host;
        host.facts = QJsonObject{
            {QStringLiteral("name"), QStringLiteral("我的服务端")},
            {QStringLiteral("flavor"), QStringLiteral("paper")},
            {QStringLiteral("flavorKnown"), true},
            {QStringLiteral("installed"), true},
            {QStringLiteral("gameVersion"), QStringLiteral("1.21.1")},
            {QStringLiteral("loaderVersion"), QString()},
            {QStringLiteral("buildId"), QStringLiteral("123")},
            {QStringLiteral("port"), 25565},
            {QStringLiteral("eulaAccepted"), true},
            {QStringLiteral("java"), QJsonObject{{QStringLiteral("configured"), true},
                                                 {QStringLiteral("auto"), false}}},
            {QStringLiteral("memory"), QJsonObject{{QStringLiteral("memoryMb"), 4096},
                                                   {QStringLiteral("auto"), false},
                                                   {QStringLiteral("followGlobal"), false}}},
            {QStringLiteral("jvmArguments"),
             QStringLiteral("-XX:+UseG1GC -javaagent:D:\\secret\\agent.jar")},
            {QStringLiteral("note"), QStringLiteral("入口在 D:\\servers\\paper\\paper.jar")},
            {QStringLiteral("restartOnCrash"), false},
            {QStringLiteral("restartMaxAttempts"), 3}};

        AgentToolContext context;
        context.sessionId = QStringLiteral("session-server");
        context.serverId = QStringLiteral("paper-1");
        context.serverPath = root;
        context.instanceName = QStringLiteral("我的服务端");
        AgentLauncherTools tools(&host, [context](QString *) { return context; });

        const AgentToolResult result = tools.invoke(callFor(QStringLiteral("server.overview")));
        check(result.status == AgentToolResult::Status::Ok, "server.overview：服务端会话里自动执行",
              result.summary);
        const QJsonObject data = result.data;
        const QJsonObject server = data.value(QStringLiteral("server")).toObject();
        check(server.value(QStringLiteral("flavor")).toString() == QStringLiteral("paper") &&
                  server.value(QStringLiteral("installed")).toBool() &&
                  server.value(QStringLiteral("gameVersion")).toString() ==
                      QStringLiteral("1.21.1") &&
                  server.value(QStringLiteral("port")).toInt() == 25565 &&
                  server.value(QStringLiteral("memory")).toObject()
                      .value(QStringLiteral("memoryMb")).toInt() == 4096,
              "server.overview：启动器记的那一份按白名单搬过来");
        const QJsonObject properties = data.value(QStringLiteral("properties")).toObject();
        const QJsonObject keys = properties.value(QStringLiteral("keys")).toObject();
        check(properties.value(QStringLiteral("readable")).toBool() &&
                  !properties.value(QStringLiteral("truncated")).toBool() &&
                  keys.value(QStringLiteral("view-distance")).toString() == QStringLiteral("10") &&
                  keys.value(QStringLiteral("simulation-distance")).toString() ==
                      QStringLiteral("8") &&
                  keys.value(QStringLiteral("max-players")).toString() == QStringLiteral("20") &&
                  keys.size() == 3 && properties.value(QStringLiteral("otherKeyCount")).toInt() == 3,
              "server.overview：server.properties 只给性能相关的键，其余只给个数");
        const QJsonObject overload = data.value(QStringLiteral("overload")).toObject();
        check(overload.value(QStringLiteral("available")).toBool() &&
                  !overload.value(QStringLiteral("truncated")).toBool() &&
                  overload.value(QStringLiteral("lines")).toInt() == 2 &&
                  overload.value(QStringLiteral("lastMs")).toInt() == 3500 &&
                  overload.value(QStringLiteral("lastTicks")).toInt() == 70 &&
                  overload.value(QStringLiteral("lastAt")).toString() ==
                      QStringLiteral("12:00:10"),
              "server.overview：Can't keep up 的次数与最后一次落后的毫秒/刻数");
        const QJsonObject content = data.value(QStringLiteral("content")).toObject();
        check(content.value(QStringLiteral("mods")).toInt() == 2 &&
                  content.value(QStringLiteral("disabledMods")).toInt() == 1 &&
                  !content.contains(QStringLiteral("plugins")),
              "server.overview：mods/ 的启用与停用分开数，没有 plugins/ 就不给这一格");
        // 目录不在时连 `mods` 这一格都不给，别让 -1 被读成「零个」。
        QDir(root + QStringLiteral("/mods")).removeRecursively();
        const AgentToolResult withoutMods = tools.invoke(callFor(QStringLiteral("server.overview")));
        check(withoutMods.status == AgentToolResult::Status::Ok &&
                  !withoutMods.data.value(QStringLiteral("content")).toObject().contains(
                      QStringLiteral("mods")),
              "server.overview：mods/ 不在时不给这一格", withoutMods.summary);
        check(server.value(QStringLiteral("jvmArguments")).toString().contains(
                  QStringLiteral("<path>")) &&
                  server.value(QStringLiteral("note")).toString().contains(
                      QStringLiteral("<path>")),
              "server.overview：JVM 参数与备注里的本机路径换成 <path>");
        check(data.value(QStringLiteral("evidence")).toArray().size() == 3 &&
                  data.value(QStringLiteral("evidenceIds")).toArray().size() == 3,
              "server.overview：三块事实各带一条证据");
        const QString json = QString::fromUtf8(QJsonDocument(data).toJson(QJsonDocument::Compact));
        check(!json.contains(QStringLiteral("super-secret")) &&
                  !json.contains(QStringLiteral("level-seed")) &&
                  !json.contains(QStringLiteral("D:\\secret")) &&
                  !json.contains(QStringLiteral("D:\\servers")) &&
                  !json.contains(root),
              "server.overview：密码、种子、本机路径与目录名都不进模型输出");

        // 客户端会话：没有服务端可看。
        AgentLauncherTools clientTools(&host, [](QString *) { return clientContext(); });
        const AgentToolResult noServer = clientTools.invoke(callFor(QStringLiteral("server.overview")));
        check(noServer.status == AgentToolResult::Status::Error &&
                  noServer.data.value(QStringLiteral("errorCode")).toString() ==
                      QStringLiteral("missing_required_context"),
              "server.overview：客户端会话里如实说这个会话没有关联服务端");

        // 宿主不支持 / 服务端不在了：按宿主给的原因与错误码回。
        ServerFactsHost unsupported;
        unsupported.supported = false;
        unsupported.problemText = QStringLiteral("读不到这台服务端的启动器记录。");
        unsupported.problemCode = QStringLiteral("unsupported_operation");
        AgentLauncherTools unsupportedTools(&unsupported, [context](QString *) { return context; });
        check(unsupportedTools.invoke(callFor(QStringLiteral("server.overview")))
                  .data.value(QStringLiteral("errorCode")).toString() ==
                  QStringLiteral("unsupported_operation"),
              "server.overview：宿主不支持时回 unsupported_operation");
        unsupported.problemCode = QStringLiteral("not_found");
        check(unsupportedTools.invoke(callFor(QStringLiteral("server.overview")))
                  .data.value(QStringLiteral("errorCode")).toString() ==
                  QStringLiteral("not_found"),
              "server.overview：服务端不在当前游戏目录时回 not_found");
    }

    // ---------- 真机一趟（要 JDK，默认跳过）----------
    // 设 `WTFML_AGENT_PERF_LIVE=1` 才跑：起一个真 JVM 空转，用真的进程句柄与 PDH 采样。
    if (qEnvironmentVariableIsSet("WTFML_AGENT_PERF_LIVE")) {
        const QString java = QStandardPaths::findExecutable(QStringLiteral("java"));
        check(!java.isEmpty(), "perf.sample 真机：PATH 上要有 java", java);
        QTemporaryDir dir;
        const QString source = dir.filePath(QStringLiteral("Spinner.java"));
        {
            QFile file(source);
            file.open(QIODevice::WriteOnly);
            file.write("public class Spinner {\n"
                       "  public static void main(String[] a) throws Exception {\n"
                       "    long end = System.currentTimeMillis() + 30000;\n"
                       "    long x = 0;\n"
                       "    while (System.currentTimeMillis() < end) { for (int i = 0; i < 100000; i++) x += i; }\n"
                       "    System.out.println(x);\n"
                       "  }\n"
                       "}\n");
        }
        QProcess child;
        child.setProgram(java);
        child.setArguments({source});  // 单文件源码启动，不需要 javac
        child.setProcessChannelMode(QProcess::MergedChannels);
        child.start();
        check(child.waitForStarted(20000), "perf.sample 真机：被测 JVM 起得来", child.errorString());
        QThread::msleep(1500);

        PerfHost host;
        host.pid = child.processId();
        AgentPerfToolEngine engine(&host, [](QString *) { return clientContext(); });
        const AgentToolResult result =
            sampleOnce(&engine, QJsonObject{{QStringLiteral("seconds"), 2}});
        child.kill();
        child.waitForFinished(5000);
        check(result.status == AgentToolResult::Status::Ok, "perf.sample 真机：采样完成", result.summary);
        const QJsonObject data = result.data;
        const QJsonObject cpu = data.value(QStringLiteral("cpu")).toObject();
        check(cpu.value(QStringLiteral("samples")).toInt() >= 2 &&
                  cpu.value(QStringLiteral("avgPercent")).toDouble() > 0.0,
              "perf.sample 真机：处理器占用读得到",
              QString::fromUtf8(QJsonDocument(cpu).toJson(QJsonDocument::Compact)));
        check(data.value(QStringLiteral("memory")).toObject()
                      .value(QStringLiteral("workingSetMaxBytes")).toInteger() > 0,
              "perf.sample 真机：工作集读得到");
        const QJsonObject gpu = data.value(QStringLiteral("gpu")).toObject();
        check(gpu.contains(QStringLiteral("supported")),
              "perf.sample 真机：显卡那一格如实说读不读得到",
              QString::fromUtf8(QJsonDocument(gpu).toJson(QJsonDocument::Compact)));
        check(data.value(QStringLiteral("logicalCores")).toInt() >= 1 &&
                  data.value(QStringLiteral("series")).toArray().size() >= 1,
              "perf.sample 真机：逻辑核数与按秒序列给得出来");
    }
}
