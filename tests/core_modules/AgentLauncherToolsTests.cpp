/**
 * @file AgentLauncherToolsTests.cpp
 * @brief 启动器工具：只读自动、完整清单/写操作审批、拒绝不改状态、诊断结果经投影、
 *        `settings.get` 不外发路径、备份创建/恢复走审批。
 */

#include "Support.hpp"

#include "AgentLauncherTestHost.hpp"

#include "agent/AgentArtifactStore.hpp"
#include "agent/AgentBackupIndex.hpp"
#include "agent/AgentRepairCases.hpp"
#include "agent/AgentRepairTransaction.hpp"
#include "agent/AgentSettings.hpp"
#include "agent/AgentLauncherTools.hpp"
#include "agent/AgentRepairTransaction.hpp"
#include "agent/AgentWorkspaceStore.hpp"
#include "agent/AgentTool.hpp"
#include "agent/AgentToolError.hpp"
#include "manage/InstanceFiles.hpp"
#include "manage/InstanceMetaFile.hpp"
#include "manage/LaunchHistory.hpp"
#include "settings/GlobalJavaSettings.hpp"
#include "util/AppPaths.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QThread>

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

QByteArray readFile(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

AgentToolContext contextFor() {
    AgentToolContext context;
    context.sessionId = QStringLiteral("session-1");
    context.instanceId = QStringLiteral("1.20.1-Fabric");
    context.instanceName = QStringLiteral("我的整合包");
    context.gameRootId = QStringLiteral("root-1");
    context.rootPath = QStringLiteral("C:/game/versions/1.20.1-Fabric");
    context.providerHost = QStringLiteral("api.example.com");
    return context;
}

QString approvalIdOf(const AgentToolResult &result) {
    return result.approval.value(QStringLiteral("approvalId")).toString();
}

/// 读真盘的加载器状态夹具：默认那个假宿主只回一份固定状态，认不出扁平实例，
/// `loader.verify` / `loader.attach` 的判据就无从验起。
class DiskLoaderHost : public AgentLauncherTestHost {
public:
    bool loaderStatus(const QString &instanceId, QJsonObject *data, QString *problem) override {
        Q_UNUSED(problem);
        const QString jsonPath = InstanceFiles::jsonPath(instanceId);
        QFile file(jsonPath);
        const bool jsonExists = file.open(QIODevice::ReadOnly);
        const QJsonObject object =
            jsonExists ? QJsonDocument::fromJson(file.readAll()).object() : QJsonObject{};
        const QString loaderId = object.value(QStringLiteral("inheritsFrom")).toString();
        QString kind;
        QString version;
        QString minecraftVersion = object.value(QStringLiteral("clientVersion")).toString();
        for (const QJsonValue &value : object.value(QStringLiteral("libraries")).toArray()) {
            const QStringList parts =
                value.toObject().value(QStringLiteral("name")).toString().split(QLatin1Char(':'));
            if (parts.size() >= 3 && parts.at(1) == QStringLiteral("fabric-loader")) {
                kind = QStringLiteral("fabric");
                version = parts.at(2);
            }
        }
        // 真实宿主的 `factsFor()` 在 json 缺失时还会读 `wtfml.meta`；夹具照做，
        // 否则测不到「档案没了但 meta 里还记着同版本」那条被旧幂等判据吞掉的路径。
        if (!jsonExists) {
            const QJsonObject meta = InstanceMetaFile::read(AppPaths::versionMetaPath(instanceId));
            const QString metaName = meta.value(QStringLiteral("loaderName")).toString().trimmed();
            if (kind.isEmpty() && !metaName.isEmpty()) {
                kind = metaName.toLower();
            }
            if (version.isEmpty()) {
                version = meta.value(QStringLiteral("loaderVersion")).toString().trimmed();
            }
            if (minecraftVersion.isEmpty()) {
                minecraftVersion = meta.value(QStringLiteral("realVersion")).toString().trimmed();
            }
        }
        const QString layout = !jsonExists              ? QStringLiteral("vanilla")
                               : !loaderId.isEmpty()     ? QStringLiteral("inherited")
                               : !kind.isEmpty()         ? QStringLiteral("flat")
                                                         : QStringLiteral("vanilla");
        const bool loaderDirExists =
            !loaderId.isEmpty() && QFileInfo::exists(AppPaths::versionDir(loaderId));
        const bool loaderAvailable =
            jsonExists && (layout == QStringLiteral("flat")       ? !kind.isEmpty()
                           : layout == QStringLiteral("inherited") ? loaderDirExists
                                                                  : false);
        QString relativeJson = QDir(AppPaths::minecraftDir()).relativeFilePath(jsonPath);
        relativeJson.replace(QLatin1Char('\\'), QLatin1Char('/'));
        *data = QJsonObject{
            {QStringLiteral("instanceId"), instanceId},
            {QStringLiteral("loaderId"), loaderId},
            {QStringLiteral("loaderType"), kind},
            {QStringLiteral("loaderVersion"), version},
            {QStringLiteral("minecraftVersion"), minecraftVersion},
            {QStringLiteral("relativeJsonPath"), relativeJson},
            {QStringLiteral("jsonExists"), jsonExists},
            {QStringLiteral("loaderDirExists"), loaderDirExists},
            {QStringLiteral("layout"), layout},
            {QStringLiteral("loaderAvailable"), loaderAvailable}};
        return true;
    }
};

}  // namespace

void runAgentLauncherToolsTests() {
    AgentLauncherTestHost host;
    AgentDiagnosticProjection::InstanceFacts facts;
    facts.instanceId = QStringLiteral("1.20.1-Fabric");
    facts.instanceName = QStringLiteral("我的整合包");
    facts.minecraftVersion = QStringLiteral("1.20.1");
    facts.loaderName = QStringLiteral("Fabric");
    facts.modCount = 2;
    host.instances.append(facts);

    StartupDiagnosis::Finding finding;
    finding.severity = StartupDiagnosis::Severity::Problem;
    finding.title = QStringLiteral("没有指定 Java");
    finding.detail = QStringLiteral("读的是 D:\\mc\\java\\bin\\java.exe");
    host.startupReport.findings.append(finding);
    host.startupReport.problems = 1;

    AgentHostModEntry mod;
    mod.fileName = QStringLiteral("sodium.jar");
    mod.enabled = true;
    mod.bytes = 1024;
    host.modEntries.append(mod);
    AgentHostModEntry disabled;
    disabled.fileName = QStringLiteral("old.jar.disabled");
    disabled.enabled = false;
    host.modEntries.append(disabled);

    AgentHostBackupRef backup;
    backup.backupId = QStringLiteral("backup-1");
    backup.owner = QStringLiteral("agent");
    backup.label = QStringLiteral("backup.create：config");
    backup.instanceId = QStringLiteral("1.20.1-Fabric");
    host.backupEntries.append(backup);
    AgentHostBackupRef foreign = backup;
    foreign.backupId = QStringLiteral("backup-other");
    foreign.instanceId = QStringLiteral("1.21-Vanilla");
    host.backupEntries.append(foreign);
    AgentHostBackupRef launcherZip = backup;
    launcherZip.backupId = QStringLiteral("launcher-zip");
    launcherZip.owner = QStringLiteral("launcher");
    launcherZip.restorable = false;
    host.backupEntries.append(launcherZip);

    host.settingsValues = QJsonObject{{QStringLiteral("memory.xmx"), 4096},
                                      {QStringLiteral("java.path"),
                                       QStringLiteral("C:/Java/bin/java.exe")}};

    AgentLauncherTools tools(&host, [](QString *) { return contextFor(); });
    /// 只读会话那一把：`loader.inspect` 要如实说“装不了”。
    AgentLauncherTools readOnlyTools(&host, [](QString *) {
        AgentToolContext context = contextFor();
        context.readOnly = true;
        return context;
    });

    // ---------- 只读：实例清单 ----------
    AgentToolResult result = tools.invoke(callFor(QStringLiteral("instance.list")));
    check(result.status == AgentToolResult::Status::Ok, "启动器工具：instance.list 默认自动执行");
    check(result.data.value(QStringLiteral("count")).toInt() == 1, "启动器工具：instance.list 给总数");
    check(!result.data.contains(QStringLiteral("instances")),
          "启动器工具：instance.list 默认不带名称清单");

    result = tools.invoke(callFor(QStringLiteral("instance.list"),
                                 QJsonObject{{QStringLiteral("detail"), QStringLiteral("full")}}));
    check(result.status == AgentToolResult::Status::ApprovalRequired,
          "启动器工具：完整实例清单要逐次确认");
    {
        const QString approvalId = approvalIdOf(result);
        const AgentToolResult resolved = tools.resolveApproval(approvalId, false);
        check(resolved.error.kind == Agent::ErrorKind::ApprovalDenied,
              "启动器工具：拒绝完整清单后不交付数据");
    }
    result = tools.invoke(callFor(QStringLiteral("instance.list"),
                                 QJsonObject{{QStringLiteral("detail"), QStringLiteral("full")}}));
    {
        const QString approvalId = approvalIdOf(result);
        const AgentToolResult resolved = tools.resolveApproval(approvalId, true);
        check(resolved.status == AgentToolResult::Status::Ok,
              "启动器工具：批准后才交付完整清单");
        check(resolved.data.value(QStringLiteral("instances")).toArray().size() == 1,
              "启动器工具：批准后清单里有那一项");
    }

    // ---------- 未锁定实例 ----------
    AgentLauncherTools noLock(&host, [](QString *) { return AgentToolContext{}; });
    result = noLock.invoke(callFor(QStringLiteral("instance.context")));
    check(result.status == AgentToolResult::Status::Error, "启动器工具：未锁定实例时拒绝");
    check(result.data.value(QStringLiteral("needsInstanceLock")).toBool(),
          "启动器工具：回 NeedsInstanceLock 标记");

    // ---------- 自动内存实时估算口径 ----------
    {
        const AgentDiagnosticProjection::InstanceFacts saved = host.instances.first();
        host.instances[0].autoMemory = true;
        host.instances[0].xmxMb = 5888;
        host.instances[0].xmsMb = 1280;
        const AgentToolResult autoCtx = tools.invoke(callFor(QStringLiteral("instance.context")));
        check(autoCtx.status == AgentToolResult::Status::Ok &&
                  autoCtx.data.value(QStringLiteral("memorySource")).toString() ==
                      QStringLiteral("auto_live_estimate") &&
                  !autoCtx.data.value(QStringLiteral("memoryNote")).toString().isEmpty() &&
                  autoCtx.summary.contains(QStringLiteral("自动内存估算")),
              "启动器工具：instance.context 在自动内存下标注实时估算", autoCtx.summary);

        host.instances[0].autoMemory = false;
        host.instances[0].xmxMb = 4096;
        host.instances[0].xmsMb = 1024;
        const AgentToolResult manualCtx = tools.invoke(callFor(QStringLiteral("instance.context")));
        check(manualCtx.status == AgentToolResult::Status::Ok &&
                  manualCtx.data.value(QStringLiteral("memorySource")).toString() ==
                      QStringLiteral("manual") &&
                  !manualCtx.data.contains(QStringLiteral("memoryNote")) &&
                  !manualCtx.summary.contains(QStringLiteral("自动内存估算")) &&
                  manualCtx.summary.contains(QStringLiteral("Xmx 4096 MB")),
              "启动器工具：instance.context 在手动内存下输出 manual 且不含实时估算提示",
              manualCtx.summary);
        host.instances[0] = saved;
    }

    // ---------- 诊断投影 ----------
    result = tools.invoke(callFor(QStringLiteral("diagnostics.startup")));
    check(result.status == AgentToolResult::Status::Ok, "启动器工具：启动诊断自动执行");
    const QString startupText = QString::fromUtf8(
        QJsonDocument(result.data).toJson(QJsonDocument::Compact));
    check(!startupText.contains(QStringLiteral("D:\\mc")), "启动器工具：诊断结果不含本机路径");
    check(result.data.value(QStringLiteral("evidence")).toArray().size() == 1,
          "启动器工具：诊断带一条证据");

    // ---------- 日志：自动执行 + 凭据遮挡 ----------
    result = tools.invoke(callFor(QStringLiteral("logs.tail"), QJsonObject{{QStringLiteral("lines"), 20}}));
    check(result.status == AgentToolResult::Status::Ok, "启动器工具：日志结尾自动执行");
    const QString logContent = result.data.value(QStringLiteral("content")).toString();
    check(!logContent.contains(QStringLiteral("hunter2")), "启动器工具：日志里的口令被遮挡");
    check(result.data.value(QStringLiteral("autoReadNotice")).toBool(),
          "启动器工具：自动读取带“可能发送给模型服务”的告知");

    // 服务端异常退出没有客户端实例锁：日志工具按 serverPath 读自己的 logs/latest.log。
    {
        QTemporaryDir serverRoot;
        QDir().mkpath(serverRoot.filePath(QStringLiteral("logs")));
        QFile serverLog(serverRoot.filePath(QStringLiteral("logs/latest.log")));
        check(serverLog.open(QIODevice::WriteOnly), "启动器工具：写服务端日志夹具");
        serverLog.write("[12:00:00] [Server thread/INFO]: Starting minecraft server\n"
                        "[12:00:01] [Server thread/ERROR]: server side failure\n");
        serverLog.close();
        AgentToolContext serverContext = contextFor();
        serverContext.instanceId.clear();
        serverContext.instanceName.clear();
        serverContext.serverId = QStringLiteral("Server1");
        serverContext.serverPath = serverRoot.path();
        AgentLauncherTools serverTools(&host, [serverContext](QString *) { return serverContext; });
        const AgentToolResult serverTail = serverTools.invoke(
            callFor(QStringLiteral("logs.tail"), QJsonObject{{QStringLiteral("lines"), 5}}));
        check(serverTail.status == AgentToolResult::Status::Ok &&
                  serverTail.data.value(QStringLiteral("content")).toString().contains(
                      QStringLiteral("server side failure")),
              "启动器工具：服务端日志按 serverPath 读取，不依赖客户端实例锁",
              serverTail.summary);
        // P0：服务端返回的 resolvedSource ("latest") 与 "server/<file>" 可原样传回 source。
        const QString resolvedServerSource =
            serverTail.data.value(QStringLiteral("resolvedSource")).toString();
        check(resolvedServerSource == QStringLiteral("latest"),
              "P0：服务端 logs.tail 返回 resolvedSource=latest", resolvedServerSource);
        const AgentToolResult serverRange = serverTools.invoke(callFor(
            QStringLiteral("logs.readRange"),
            QJsonObject{{QStringLiteral("source"), resolvedServerSource},
                        {QStringLiteral("startLine"), 1},
                        {QStringLiteral("lineCount"), 5}}));
        check(serverRange.status == AgentToolResult::Status::Ok &&
                  serverRange.data.value(QStringLiteral("resolvedSource")).toString() ==
                      QStringLiteral("latest"),
              "P0：服务端 logs.readRange 接受 source=latest", serverRange.summary);
        QFile oldServerLog(serverRoot.filePath(QStringLiteral("logs/2026-12-01.log")));
        if (oldServerLog.open(QIODevice::WriteOnly)) {
            oldServerLog.write("[12:00:00] [Server thread/INFO]: archived server log line\n");
            oldServerLog.close();
        }
        const AgentToolResult serverSearch = serverTools.invoke(callFor(
            QStringLiteral("logs.search"),
            QJsonObject{{QStringLiteral("source"), QStringLiteral("server/2026-12-01.log")},
                        {QStringLiteral("query"), QStringLiteral("archived server log")}}));
        check(serverSearch.status == AgentToolResult::Status::Ok &&
                  serverSearch.data.value(QStringLiteral("totalMatches")).toInt() == 1,
              "P0：服务端 logs.search 接受 source=server/<file>", serverSearch.summary);
        const AgentToolResult badServerSource = serverTools.invoke(callFor(
            QStringLiteral("logs.search"),
            QJsonObject{{QStringLiteral("source"), QStringLiteral("server/../secret")},
                        {QStringLiteral("query"), QStringLiteral("x")}}));
        check(badServerSource.status == AgentToolResult::Status::Error &&
                  badServerSource.data.value(QStringLiteral("errorCode")).toString() ==
                      QStringLiteral("invalid_arguments"),
              "P0：服务端非法 source 仍被拒", badServerSource.summary);
        const auto serverSnapshot = serverTools.invoke(callFor(QStringLiteral("diagnostics.crashSnapshot")));
        check(serverSnapshot.status == AgentToolResult::Status::Ok &&
                  serverSnapshot.data.value(QStringLiteral("serverId")).toString() == serverContext.serverId,
              "启动器工具：服务端崩溃快照可从服务端日志取证", serverSnapshot.summary);
        QDir().mkpath(serverRoot.filePath(QStringLiteral("crash-reports")));
        QFile report(serverRoot.filePath(QStringLiteral("crash-reports/crash-server.txt")));
        if (report.open(QIODevice::WriteOnly)) report.write("Description: server crash fixture");
        report.close();
        const auto reportList = serverTools.invoke(callFor(QStringLiteral("crash.list")));
        check(reportList.status == AgentToolResult::Status::Ok &&
                  reportList.data.value(QStringLiteral("count")).toInt() == 1,
              "启动器工具：服务端崩溃报告来自自己的目录");
    }

    // ---------- 崩溃报告清单 ----------
    result = tools.invoke(callFor(QStringLiteral("crash.list")));
    check(result.status == AgentToolResult::Status::Ok, "启动器工具：崩溃报告概况自动执行");
    result = tools.invoke(callFor(QStringLiteral("crash.list"),
                                  QJsonObject{{QStringLiteral("detail"), QStringLiteral("full")}}));
    check(result.status == AgentToolResult::Status::ApprovalRequired,
          "启动器工具：崩溃报告文件名清单要确认");
    tools.cancelPending();

    // ---------- 类路径：只读，逐条给在不在 ----------
    {
        AgentHostClasspathEntry present;
        present.relativePath = QStringLiteral("libraries/org/lwjgl/lwjgl/3.4.1/lwjgl-3.4.1.jar");
        present.kind = QStringLiteral("library");
        present.label = QStringLiteral("org.lwjgl:lwjgl:3.4.1");
        present.exists = true;
        AgentHostClasspathEntry missing;
        missing.relativePath =
            QStringLiteral("libraries/org/lwjgl/lwjgl-freetype/3.4.1/lwjgl-freetype-3.4.1.jar");
        missing.kind = QStringLiteral("library");
        missing.label = QStringLiteral("org.lwjgl:lwjgl-freetype:3.4.1");
        missing.exists = false;
        AgentHostClasspathEntry clientJar;
        clientJar.relativePath = QStringLiteral("versions/1.20.1-Fabric/1.20.1-Fabric.jar");
        clientJar.kind = QStringLiteral("clientJar");
        clientJar.label = QStringLiteral("1.20.1-Fabric.jar");
        clientJar.exists = true;
        host.classpathItems = {present, missing, clientJar};

        result = tools.invoke(callFor(QStringLiteral("instance.classpath")));
        check(result.status == AgentToolResult::Status::Ok,
              "启动器工具：instance.classpath 只读自动执行");
        check(result.data.value(QStringLiteral("checked")).toInt() == 3 &&
                  result.data.value(QStringLiteral("missingCount")).toInt() == 1,
              "启动器工具：instance.classpath 给条目数与缺失数",
              QString::number(result.data.value(QStringLiteral("checked")).toInt()));
        const QJsonArray missingPaths = result.data.value(QStringLiteral("missing")).toArray();
        check(missingPaths.size() == 1 &&
                  missingPaths.first().toString().contains(QStringLiteral("lwjgl-freetype")),
              "启动器工具：instance.classpath 点名缺失的那一条（相对路径）",
              missingPaths.first().toString());
        const QJsonArray entries = result.data.value(QStringLiteral("entries")).toArray();
        check(entries.size() == 3 &&
                  entries.first().toObject().value(QStringLiteral("kind")).toString() ==
                      QStringLiteral("library") &&
                  entries.first().toObject().value(QStringLiteral("exists")).toBool(),
              "启动器工具：instance.classpath 逐条给 kind / exists");
        const QString text = QString::fromUtf8(
            QJsonDocument(result.data).toJson(QJsonDocument::Compact));
        check(!text.contains(QStringLiteral("C:")) && !text.contains(QStringLiteral("Users")),
              "启动器工具：instance.classpath 不外发盘符与本机目录", text.left(200));

        host.classpathSupported = false;
        host.classpathProblem = QStringLiteral("当前宿主不支持读取类路径。");
        result = tools.invoke(callFor(QStringLiteral("instance.classpath")));
        check(result.status == AgentToolResult::Status::Error &&
                  result.data.value(QStringLiteral("errorCode")).toString() ==
                      QStringLiteral("unsupported_operation"),
              "启动器工具：宿主不支持时 instance.classpath 报 unsupported_operation",
              result.summary);
        host.classpathSupported = true;
        host.classpathProblem.clear();

        // PR3：无缺失条目时默认 summary 省略 entries 并回 kindCounts；detail=full 返回完整 entries。
        host.classpathItems = {present, clientJar};
        const AgentToolResult slimCp = tools.invoke(callFor(QStringLiteral("instance.classpath")));
        check(slimCp.status == AgentToolResult::Status::Ok &&
                  slimCp.data.value(QStringLiteral("missingCount")).toInt() == 0 &&
                  slimCp.data.value(QStringLiteral("detail")).toString() ==
                      QStringLiteral("summary") &&
                  slimCp.data.value(QStringLiteral("entriesOmitted")).toBool() &&
                  !slimCp.data.contains(QStringLiteral("entries")) &&
                  slimCp.data.value(QStringLiteral("kindCounts")).toObject()
                          .value(QStringLiteral("library")).toInt() == 1 &&
                  slimCp.data.value(QStringLiteral("kindCounts")).toObject()
                          .value(QStringLiteral("clientJar")).toInt() == 1,
              "PR3：instance.classpath 无缺失时默认省略 entries 并返回 kindCounts", slimCp.summary);
        const AgentToolResult fullCp = tools.invoke(callFor(
            QStringLiteral("instance.classpath"),
            QJsonObject{{QStringLiteral("detail"), QStringLiteral("full")}}));
        check(fullCp.status == AgentToolResult::Status::Ok &&
                  fullCp.data.value(QStringLiteral("detail")).toString() ==
                      QStringLiteral("full") &&
                  !fullCp.data.value(QStringLiteral("entriesOmitted")).toBool() &&
                  fullCp.data.value(QStringLiteral("entries")).toArray().size() == 2,
              "PR3：instance.classpath detail=full 返回完整 entries", fullCp.summary);
        host.classpathItems.clear();
    }

    // ---------- 模组：概况自动、清单确认 ----------
    result = tools.invoke(callFor(QStringLiteral("mods.list")));
    check(result.status == AgentToolResult::Status::Ok, "启动器工具：模组概况自动执行");
    check(result.data.value(QStringLiteral("enabled")).toInt() == 1,
          "启动器工具：模组启用数正确");
    check(result.data.value(QStringLiteral("disabled")).toInt() == 1,
          "启动器工具：模组停用数正确");
    check(!result.data.contains(QStringLiteral("names")), "启动器工具：概况不带文件名");
    result = tools.invoke(callFor(QStringLiteral("mods.list"),
                                  QJsonObject{{QStringLiteral("detail"), QStringLiteral("full")}}));
    check(result.status == AgentToolResult::Status::ApprovalRequired,
          "启动器工具：完整模组文件名要确认");
    tools.cancelPending();

    // ---------- 模组启停：必须审批，拒绝不改盘 ----------
    host.renamed = false;
    result = tools.invoke(callFor(QStringLiteral("mods.setEnabled"),
                                  QJsonObject{{QStringLiteral("fileName"), QStringLiteral("sodium.jar")},
                                              {QStringLiteral("enabled"), false}}));
    check(result.status == AgentToolResult::Status::ApprovalRequired,
          "启动器工具：启停模组要审批");
    check(result.approval.value(QStringLiteral("egress"))
                  .toObject()
                  .value(QStringLiteral("kind"))
                  .toString() == QStringLiteral("local"),
          "启动器工具：写类审批的 egress kind 为 local");
    {
        const AgentToolResult denied = tools.resolveApproval(approvalIdOf(result), false);
        check(denied.error.kind == Agent::ErrorKind::ApprovalDenied, "启动器工具：拒绝启停");
        check(!host.renamed, "启动器工具：拒绝后没有改任何文件");
    }
    result = tools.invoke(callFor(QStringLiteral("mods.setEnabled"),
                                  QJsonObject{{QStringLiteral("fileName"), QStringLiteral("sodium.jar")},
                                              {QStringLiteral("enabled"), false}}));
    {
        const AgentToolResult approved = tools.resolveApproval(approvalIdOf(result), true);
        check(approved.status == AgentToolResult::Status::Ok, "启动器工具：批准后执行启停");
        check(host.renamed, "启动器工具：批准后宿主被调用");
    }
    result = tools.invoke(callFor(QStringLiteral("mods.setEnabled"),
                                  QJsonObject{{QStringLiteral("fileName"), QStringLiteral("sodium.jar")},
                                              {QStringLiteral("enabled"), true}}));
    // 已经是目标状态：回 Ok + noop，不再当错误。重复启停（计划里的重复步骤、
    // 失败后重试）不应该让模型以为“没改成功”而去换写法重试。
    check(result.status == AgentToolResult::Status::Ok &&
              result.data.value(QStringLiteral("noop")).toBool(),
          "启动器工具：状态没变时回 Ok + noop（已经是启用）", result.summary);

    // ---------- 回归：工作区里重新启用模组必须回到 `.jar`（r138 的 `.jar.dis` 事故） ----------
    {
        AgentWorkspaceStore workspaces;
        AgentWorkspaceRecord workspace;
        workspace.id = AgentWorkspaceStore::newId();
        workspace.sourceInstanceId = contextFor().instanceId;
        workspace.versionId = AgentWorkspaceStore::newVersionId(workspace.id);
        workspace.rootPath = workspaces.workspaceRoot(workspace.id);
        workspace.status = QStringLiteral("ready");
        const QString modsInWorkspace = workspace.rootPath + QStringLiteral("/versions/") +
                                        workspace.versionId + QStringLiteral("/mods");
        QDir().mkpath(modsInWorkspace);
        const QString disabledPath = modsInWorkspace + QStringLiteral("/sodium.jar.disabled");
        QFile disabled(disabledPath);
        const bool made = disabled.open(QIODevice::WriteOnly);
        if (made) disabled.write("jar");
        disabled.close();
        QString problem;
        const bool created = made && workspaces.create(workspace, &problem);
        check(created, "启动器工具：建一个带 `.jar.disabled` 的工作区", problem);
        // 启停只许落在**活动事务**的工作区里：旧计划的 `$from` 引用会指到已回滚的那一份。
        AgentRepairTransactionStore transactions;
        AgentRepairTransactionRecord record;
        record.id = AgentRepairTransactionStore::newId();
        record.instanceId = contextFor().instanceId;
        record.workspaceId = workspace.id;
        record.state = QStringLiteral("ready");
        record.scopes = QStringList{QStringLiteral("mods")};
        check(created && transactions.create(record, &problem),
              "启动器工具：给这个工作区开一个活动事务", problem);
        if (created) {
            AgentToolResult toggle = tools.invoke(callFor(
                QStringLiteral("mods.setEnabled"),
                QJsonObject{{QStringLiteral("fileName"), QStringLiteral("sodium.jar.disabled")},
                            {QStringLiteral("enabled"), true},
                            {QStringLiteral("workspaceId"), workspace.id}}));
            check(toggle.status == AgentToolResult::Status::ApprovalRequired,
                  "启动器工具：工作区启停也要审批", toggle.summary);
            toggle = tools.resolveApproval(approvalIdOf(toggle), true);
            check(toggle.status == AgentToolResult::Status::Ok,
                  "启动器工具：工作区里重新启用模组", toggle.summary);
            check(QFileInfo::exists(modsInWorkspace + QStringLiteral("/sodium.jar")),
                  "★★★★ 启用之后文件名回到 `.jar`（不是 `.jar.dis`）");
            check(!QFileInfo::exists(modsInWorkspace + QStringLiteral("/sodium.jar.dis")),
                  "★★★★ 不会留下 `.jar.dis` 这种残缺文件名");
            check(toggle.data.value(QStringLiteral("fileName")).toString() ==
                      QStringLiteral("sodium.jar"),
                  "启动器工具：结果里写的是新文件名",
                  toggle.data.value(QStringLiteral("fileName")).toString());

            // 事务收尾之后同一个工作区不能再改：报 transaction_conflict，而不是一条指向
            // 文件名的 not_found（#295）。
            check(transactions.updateState(record.id, QStringLiteral("rolled_back"),
                                           QStringLiteral("测试收尾"), &problem),
                  "启动器工具：事务回滚落盘", problem);
            const AgentToolResult afterRollback = tools.invoke(callFor(
                QStringLiteral("mods.setEnabled"),
                QJsonObject{{QStringLiteral("fileName"), QStringLiteral("sodium.jar")},
                            {QStringLiteral("enabled"), false},
                            {QStringLiteral("workspaceId"), workspace.id}}));
            check(afterRollback.status == AgentToolResult::Status::Error &&
                      afterRollback.data.value(QStringLiteral("errorCode")).toString() ==
                          QStringLiteral("transaction_conflict"),
                  "★★★★ 事务已回滚的工作区不能再启停（transaction_conflict）",
                  afterRollback.summary);
            check(approvalIdOf(afterRollback).isEmpty(),
                  "启动器工具：这种拒绝不产生待审批卡");
            workspaces.cleanup(workspace.id, nullptr);
        }
    }

    // ---------- mods.remove：只删事务工作区里的副本（#298） ----------
    {
        AgentWorkspaceStore workspaces;
        AgentWorkspaceRecord workspace;
        workspace.id = AgentWorkspaceStore::newId();
        workspace.sourceInstanceId = contextFor().instanceId;
        workspace.versionId = AgentWorkspaceStore::newVersionId(workspace.id);
        workspace.rootPath = workspaces.workspaceRoot(workspace.id);
        workspace.status = QStringLiteral("ready");
        const QString modsInWorkspace = workspace.rootPath + QStringLiteral("/versions/") +
                                        workspace.versionId + QStringLiteral("/mods");
        QDir().mkpath(modsInWorkspace);
        QString problem;
        const bool created = workspaces.create(workspace, &problem);
        check(created, "启动器工具：建一个 mods.remove 的工作区", problem);
        AgentRepairTransactionStore transactions;
        AgentRepairTransactionRecord record;
        record.id = AgentRepairTransactionStore::newId();
        record.instanceId = contextFor().instanceId;
        record.workspaceId = workspace.id;
        record.state = QStringLiteral("ready");
        record.scopes = QStringList{QStringLiteral("mods")};
        check(created && transactions.create(record, &problem),
              "启动器工具：给 mods.remove 开一个活动事务", problem);
        if (created) {
            writeFile(modsInWorkspace + QStringLiteral("/old.jar"), QByteArrayLiteral("jar"));
            writeFile(modsInWorkspace + QStringLiteral("/stale.jar.disabled"),
                      QByteArrayLiteral("jar"));

            // 不带 workspaceId：只删工作区，没有就拒。
            const AgentToolResult noWorkspace = tools.invoke(callFor(
                QStringLiteral("mods.remove"),
                QJsonObject{{QStringLiteral("fileName"), QStringLiteral("old.jar")}}));
            check(noWorkspace.status == AgentToolResult::Status::Error &&
                      noWorkspace.data.value(QStringLiteral("errorCode")).toString() ==
                          QStringLiteral("invalid_arguments"),
                  "★★★★ mods.remove 不带 workspaceId 时拒绝", noWorkspace.summary);

            // 后缀不对：拒。
            const AgentToolResult badSuffix = tools.invoke(callFor(
                QStringLiteral("mods.remove"),
                QJsonObject{{QStringLiteral("fileName"), QStringLiteral("old.zip")},
                            {QStringLiteral("workspaceId"), workspace.id}}));
            check(badSuffix.status == AgentToolResult::Status::Error &&
                      badSuffix.data.value(QStringLiteral("errorCode")).toString() ==
                          QStringLiteral("invalid_arguments"),
                  "mods.remove 只收 .jar / .jar.disabled", badSuffix.summary);

            // 工作区里没有这个文件：not_found，不弹卡。
            const AgentToolResult missing = tools.invoke(callFor(
                QStringLiteral("mods.remove"),
                QJsonObject{{QStringLiteral("fileName"), QStringLiteral("ghost.jar")},
                            {QStringLiteral("workspaceId"), workspace.id}}));
            check(missing.status == AgentToolResult::Status::Error &&
                      missing.data.value(QStringLiteral("errorCode")).toString() ==
                          QStringLiteral("not_found") &&
                      approvalIdOf(missing).isEmpty(),
                  "mods.remove 找不到文件时回 not_found，不弹卡", missing.summary);

            // 真删：审批后文件从工作区消失。
            AgentToolResult asked = tools.invoke(callFor(
                QStringLiteral("mods.remove"),
                QJsonObject{{QStringLiteral("fileName"), QStringLiteral("old.jar")},
                            {QStringLiteral("workspaceId"), workspace.id}}));
            check(asked.status == AgentToolResult::Status::ApprovalRequired,
                  "mods.remove 要审批", asked.summary);
            const AgentToolResult removed = tools.resolveApproval(approvalIdOf(asked), true);
            check(removed.status == AgentToolResult::Status::Ok &&
                      removed.data.value(QStringLiteral("removed")).toBool() &&
                      !QFileInfo::exists(modsInWorkspace + QStringLiteral("/old.jar")),
                  "★★★★ mods.remove 删掉工作区里的文件", removed.summary);

            asked = tools.invoke(callFor(
                QStringLiteral("mods.remove"),
                QJsonObject{{QStringLiteral("fileName"), QStringLiteral("stale.jar.disabled")},
                            {QStringLiteral("workspaceId"), workspace.id}}));
            const AgentToolResult removedDisabled =
                tools.resolveApproval(approvalIdOf(asked), true);
            check(removedDisabled.status == AgentToolResult::Status::Ok &&
                      !QFileInfo::exists(modsInWorkspace +
                                         QStringLiteral("/stale.jar.disabled")),
                  "mods.remove 也收 .jar.disabled", removedDisabled.summary);

            // 事务收尾后不能再删。
            check(transactions.updateState(record.id, QStringLiteral("rolled_back"),
                                           QStringLiteral("测试收尾"), &problem),
                  "mods.remove：事务回滚落盘", problem);
            const AgentToolResult afterRollback = tools.invoke(callFor(
                QStringLiteral("mods.remove"),
                QJsonObject{{QStringLiteral("fileName"), QStringLiteral("stale.jar")},
                            {QStringLiteral("workspaceId"), workspace.id}}));
            check(afterRollback.status == AgentToolResult::Status::Error &&
                      afterRollback.data.value(QStringLiteral("errorCode")).toString() ==
                          QStringLiteral("transaction_conflict"),
                  "★★★★ 事务已回滚的工作区不能再删（transaction_conflict）",
                  afterRollback.summary);
            workspaces.cleanup(workspace.id, nullptr);
        }
    }

    // ---------- 加载器：列版本 / 检查升级（只读、不装） ----------
    {
        AgentToolResult listed = tools.invoke(callFor(QStringLiteral("loader.listVersions"),
                                                      QJsonObject{{QStringLiteral("loader"),
                                                                   QStringLiteral("fabric")}}));
        check(listed.status == AgentToolResult::Status::Ok, "启动器工具：loader.listVersions 可读",
              listed.summary);
        check(listed.data.value(QStringLiteral("count")).toInt() == 3,
              "启动器工具：列出 3 个加载器版本",
              QString::number(listed.data.value(QStringLiteral("count")).toInt()));
        check(listed.data.value(QStringLiteral("newest")).toString() == QStringLiteral("0.20.1"),
              "启动器工具：最新版本是新到旧的第一条",
              listed.data.value(QStringLiteral("newest")).toString());

        AgentToolResult inspected = tools.invoke(callFor(
            QStringLiteral("loader.inspect"),
            QJsonObject{{QStringLiteral("targetVersion"), QStringLiteral("0.20.1")}}));
        check(inspected.status == AgentToolResult::Status::Ok, "启动器工具：loader.inspect 可读",
              inspected.summary);
        check(inspected.data.value(QStringLiteral("available")).toBool(),
              "启动器工具：0.20.1 在可用列表里");
        // 可写会话里如实说“能装”，并给出下一步；只读会话才说装不了、缺哪个能力。
        check(inspected.data.value(QStringLiteral("canInstall")).toBool() &&
                  !inspected.data.contains(QStringLiteral("requiredCapability")) &&
                  inspected.data.value(QStringLiteral("note")).toString().contains(
                      QStringLiteral("loader.install")),
              "★★★★ loader.inspect：可写会话如实说能装并给下一步",
              inspected.data.value(QStringLiteral("note")).toString());

        AgentToolResult readOnlyInspected = readOnlyTools.invoke(callFor(
            QStringLiteral("loader.inspect"),
            QJsonObject{{QStringLiteral("targetVersion"), QStringLiteral("0.20.1")}}));
        check(!readOnlyInspected.data.value(QStringLiteral("canInstall")).toBool() &&
                  readOnlyInspected.data.value(QStringLiteral("requiredCapability")).toString() ==
                      QStringLiteral("loader.install"),
              "★★★★ loader.inspect：只读会话如实说装不了、缺哪个能力");

        AgentToolResult missing = tools.invoke(callFor(
            QStringLiteral("loader.inspect"),
            QJsonObject{{QStringLiteral("targetVersion"), QStringLiteral("9.9.9")}}));
        check(missing.status == AgentToolResult::Status::Ok &&
                  !missing.data.value(QStringLiteral("available")).toBool() &&
                  !missing.data.value(QStringLiteral("canInstall")).toBool(),
              "启动器工具：不存在的版本如实报不可用、装不了");
    }

    // ---------- 新旧判断：按列表索引位置比，不做字符串大小比较 ----------
    {
        AgentLauncherTestHost versionedHost;
        AgentDiagnosticProjection::InstanceFacts versioned;
        versioned.instanceId = QStringLiteral("1.20.1-Fabric");
        versioned.minecraftVersion = QStringLiteral("1.20.1");
        versioned.loaderName = QStringLiteral("Fabric");
        versioned.loaderVersion = QStringLiteral("0.19.5");
        versionedHost.instances.append(versioned);
        AgentLauncherTools versionedTools(&versionedHost, [](QString *) { return contextFor(); });
        const AgentToolResult newer = versionedTools.invoke(callFor(
            QStringLiteral("loader.inspect"),
            QJsonObject{{QStringLiteral("targetVersion"), QStringLiteral("0.20.1")}}));
        check(newer.data.value(QStringLiteral("isNewerKnown")).toBool() &&
                  newer.data.value(QStringLiteral("isNewer")).toBool(),
              "★★★★ loader.inspect：0.20.1 比当前 0.19.5 新");
        const AgentToolResult older = versionedTools.invoke(callFor(
            QStringLiteral("loader.inspect"),
            QJsonObject{{QStringLiteral("targetVersion"), QStringLiteral("0.18.0")}}));
        check(older.data.value(QStringLiteral("isNewerKnown")).toBool() &&
                  !older.data.value(QStringLiteral("isNewer")).toBool(),
              "★★★★ loader.inspect：0.18.0 比当前 0.19.5 旧");
        const AgentToolResult unknown = versionedTools.invoke(callFor(
            QStringLiteral("loader.inspect"),
            QJsonObject{{QStringLiteral("targetVersion"), QStringLiteral("9.9.9")}}));
        check(!unknown.data.value(QStringLiteral("isNewerKnown")).toBool(),
              "loader.inspect：目标不在列表里时不装懂，比不了新旧");
    }

    // ---------- M4：扁平 Forge 识别、java.list / java.select、超时错误码 ----------
    {
        AgentLauncherTestHost forgeHost;
        AgentDiagnosticProjection::InstanceFacts forge;
        forge.instanceId = QStringLiteral("1.20.1-forge-flat");
        forge.instanceName = QStringLiteral("扁平 Forge");
        forge.minecraftVersion = QStringLiteral("1.20.1");
        forge.loaderName = QStringLiteral("Forge");
        forge.loaderVersion = QStringLiteral("47.3.22");
        forgeHost.instances.append(forge);
        AgentLauncherTools forgeTools(&forgeHost, [](QString *) {
            AgentToolContext context = contextFor();
            context.instanceId = QStringLiteral("1.20.1-forge-flat");
            context.instanceName = QStringLiteral("扁平 Forge");
            return context;
        });
        const AgentToolResult inspected = forgeTools.invoke(callFor(QStringLiteral("loader.inspect")));
        const QString targetVersion =
            inspected.data.value(QStringLiteral("targetVersion")).toString();
        check(inspected.status == AgentToolResult::Status::Ok &&
                  inspected.data.value(QStringLiteral("available")).toBool() &&
                  targetVersion.startsWith(QStringLiteral("47.")) &&
                  !targetVersion.contains(QStringLiteral("0.20.1")),
              "★★★★ 扁平 Forge 实例 loader.inspect 返回 Forge 版本列表",
              targetVersion);
        check(inspected.data.value(QStringLiteral("note")).toString().contains(
                  QStringLiteral("profile")),
              "loader.inspect：扁平 Forge 提示 loader.install 可补自包含 profile",
              inspected.data.value(QStringLiteral("note")).toString());

        const AgentToolResult javaListed = tools.invoke(callFor(QStringLiteral("java.list")));
        const QJsonArray details =
            javaListed.data.value(QStringLiteral("details")).toArray();
        bool detailsOk = details.size() == 3;
        for (const QJsonValue &value : details) {
            const QJsonObject item = value.toObject();
            if (!item.contains(QStringLiteral("major")) ||
                !item.value(QStringLiteral("available")).toBool() ||
                !item.contains(QStringLiteral("autoSelected"))) {
                detailsOk = false;
            }
        }
        check(javaListed.status == AgentToolResult::Status::Ok &&
                  javaListed.data.value(QStringLiteral("majors")).toArray().size() == 3 && detailsOk,
              "java.list：majors 不变、details 带 major/available/autoSelected");

        const AgentToolResult badSelect = tools.invoke(callFor(
            QStringLiteral("java.select"), QJsonObject{{QStringLiteral("major"), 99}}));
        check(badSelect.status == AgentToolResult::Status::Error &&
                  badSelect.data.value(QStringLiteral("errorCode")).toString() ==
                      QStringLiteral("invalid_arguments") &&
                  approvalIdOf(badSelect).isEmpty() && host.selectedJavaMajor == 0,
              "java.select：未知主版本报 invalid_arguments，不出卡也不写设置",
              badSelect.summary);

        host.selectedJavaMajor = 0;
        const AgentToolResult selectCard = tools.invoke(callFor(
            QStringLiteral("java.select"), QJsonObject{{QStringLiteral("major"), 17}}));
        check(selectCard.status == AgentToolResult::Status::ApprovalRequired,
              "java.select：选择主版本要审批", selectCard.summary);
        const AgentToolResult selected = tools.resolveApproval(approvalIdOf(selectCard), true);
        const QString selectedText = QString::fromUtf8(
            QJsonDocument(selected.data).toJson(QJsonDocument::Compact));
        check(selected.status == AgentToolResult::Status::Ok &&
                  selected.data.value(QStringLiteral("selected")).toInt() == 17 &&
                  selected.data.value(QStringLiteral("ok")).toBool() &&
                  host.selectedJavaMajor == 17 && !selectedText.contains(QStringLiteral("java.exe")) &&
                  !selectedText.contains(QStringLiteral("C:")),
              "java.select：批准后写入并只回主版本，不返回路径", selectedText);

        host.loaderVersionsStarts = false;
        host.loaderVersionsProblem = QStringLiteral("获取加载器版本列表超时（35 秒）。");
        host.loaderVersionsErrorCode = QStringLiteral("timeout");
        const AgentToolResult timeout = tools.invoke(callFor(
            QStringLiteral("loader.listVersions"),
            QJsonObject{{QStringLiteral("loader"), QStringLiteral("fabric")}}));
        check(timeout.status == AgentToolResult::Status::Error &&
                  timeout.data.value(QStringLiteral("errorCode")).toString() ==
                      QStringLiteral("timeout") &&
                  AgentToolError::describe(timeout).retryable,
              "loader.listVersions：超时错误码 timeout 且可重试", timeout.summary);
        host.loaderVersionsStarts = true;
        host.loaderVersionsProblem.clear();
        host.loaderVersionsErrorCode.clear();
    }

    // ---------- M3：陈旧崩溃报告、profile 与未知退出码 ----------
    {
        const QString previousDir = AppPaths::minecraftDir();
        QTemporaryDir staleDir;
        AppPaths::setMinecraftDir(staleDir.path());
        AgentLauncherTestHost staleHost;
        AgentDiagnosticProjection::InstanceFacts staleFacts;
        staleFacts.instanceId = QStringLiteral("1.20.1-Fabric");
        staleFacts.instanceName = QStringLiteral("我的整合包");
        staleFacts.minecraftVersion = QStringLiteral("1.20.1");
        staleFacts.loaderName = QStringLiteral("Forge");
        staleFacts.loaderVersion = QStringLiteral("47.3.22");
        staleHost.instances.append(staleFacts);

        const QString reportPath = staleDir.filePath(QStringLiteral("crash-reports/crash-old.txt"));
        writeFile(reportPath,
                  QByteArrayLiteral("---- Minecraft Crash Report ----\n"
                                    "Description: old mod crash\n"
                                    "java.lang.RuntimeException: old failure\n"));
        AgentHostCrashReport oldReport;
        oldReport.fileName = QStringLiteral("crash-old.txt");
        oldReport.path = reportPath;
        oldReport.label = QStringLiteral("crash-reports/crash-old.txt");
        oldReport.modifiedAt = QDateTime::fromString(QStringLiteral("2026-01-01T12:00:00Z"), Qt::ISODate);
        oldReport.bytes = QFileInfo(reportPath).size();
        staleHost.crashEntries.append(oldReport);
        const QString launcherPath = staleDir.filePath(QStringLiteral("logs/wtfml.log"));
        writeFile(launcherPath,
                  QByteArrayLiteral(
                      "[12:00:00] [main/ERROR]: Invalid paths argument, contained no existing paths: "
                      "[C:\\game\\libraries\\net\\minecraftforge\\forge\\1.20.1-47.3.22\\"
                      "forge-1.20.1-47.3.22-client.jar, "
                      "C:\\game\\libraries\\net\\minecraft\\client\\1.20.1-20230612.114412\\"
                      "client-1.20.1-20230612.114412-srg.jar, "
                      "C:\\game\\libraries\\net\\minecraft\\client\\1.20.1-20230612.114412\\"
                      "client-1.20.1-20230612.114412-extra.jar]\n"));
        staleHost.launcherLogPath = launcherPath;
        LaunchHistory::Record recent;
        recent.instanceId = QStringLiteral("1.20.1-Fabric");
        recent.instanceName = QStringLiteral("我的整合包");
        recent.startedAt = QDateTime::fromString(QStringLiteral("2026-12-15T10:00:00Z"), Qt::ISODate);
        recent.result = LaunchHistory::Result::Crash;
        recent.exitCode = -1073741819;
        check(LaunchHistory::save(LaunchHistory::historyPath(), {recent}),
              "M3 夹具：写入最近一次启动记录");
        AgentLauncherTools staleTools(&staleHost, [](QString *) { return contextFor(); });
        const AgentToolResult snapshot =
            staleTools.invoke(callFor(QStringLiteral("diagnostics.crashSnapshot")));
        const QJsonObject snapshotData = snapshot.data;
        QStringList staleReasons;
        for (const QJsonValue &value : snapshotData.value(QStringLiteral("staleReasons")).toArray()) {
            staleReasons.append(value.toString());
        }
        const QJsonObject latestLaunch = snapshotData.value(QStringLiteral("latestLaunch")).toObject();
        const QJsonObject crash = snapshotData.value(QStringLiteral("crash")).toObject();
        check(snapshot.status == AgentToolResult::Status::Ok &&
                  snapshotData.value(QStringLiteral("staleCrashReport")).toBool() &&
                  staleReasons.contains(QStringLiteral("latest_launch_newer_than_report")),
              "★★★★ 旧崩溃报告被标成陈旧并说明原因", staleReasons.join(QStringLiteral(",")));
        check(latestLaunch.value(QStringLiteral("exitCodeKnown")).toBool() &&
                  latestLaunch.value(QStringLiteral("exitCode")).toInt() == -1073741819 &&
                  latestLaunch.value(QStringLiteral("logSource")).toString() == QStringLiteral("launcher") &&
                  latestLaunch.value(QStringLiteral("summary")).toString().contains(
                      QStringLiteral("核心库缺失")),
              "★★★★ latestLaunch 带最近启动、退出码与最新失败摘要",
              QString::fromUtf8(QJsonDocument(latestLaunch).toJson(QJsonDocument::Compact)));
        bool sawLoaderRule = false;
        for (const QJsonValue &value : snapshotData.value(QStringLiteral("matchedRules")).toArray()) {
            if (value.toString() == QStringLiteral("LOADER_LIBRARIES_MISSING")) sawLoaderRule = true;
        }
        check(sawLoaderRule && crash.value(QStringLiteral("missingPaths")).toArray().size() == 3,
              "★★★★ 陈旧快照合并最新启动失败：命中 LOADER_LIBRARIES_MISSING，missingPaths 3 项",
              QString::number(crash.value(QStringLiteral("missingPaths")).toArray().size()));
        check(snapshotData.value(QStringLiteral("suggestedAction")).toString() ==
                  QStringLiteral("check_latest_launch_log") &&
                  snapshot.summary.contains(QStringLiteral("最新启动日志")),
              "陈旧快照提示以最新启动日志为准", snapshot.summary);

        // #501：陈旧报告只当历史 —— 异常、栈帧与 mixin 归属扫描都按最新启动日志，不带旧报告的字段。
        const QString staleMods = staleDir.filePath(QStringLiteral("mods"));
        const bool madeNewMod = makeFakeJar(
            staleMods + QStringLiteral("/newmod-1.0.jar"),
            {{QStringLiteral("fabric.mod.json"),
              QByteArrayLiteral(R"({"id":"newmod","mixins":["newmod.mixins.json"]})")}});
        check(madeNewMod, "#501 夹具：造出声明 newmod.mixins.json 的模组 JAR");
        writeFile(launcherPath,
                  QByteArrayLiteral(
                      "[12:00:00] [main/ERROR]: org.spongepowered.asm.mixin.throwables."
                      "MixinApplyError: Error applying mixin newmod.mixins.json:NewMixin from mod newmod\n"
                      "[12:00:00] [main/ERROR]: \tat org.spongepowered.asm.mixin.transformer."
                      "MixinProcessor.applyMixins(MixinProcessor.java:392)\n"));
        staleHost.modsPath = staleMods;
        const AgentToolResult fromLog =
            staleTools.invoke(callFor(QStringLiteral("diagnostics.crashSnapshot")));
        const QJsonObject fromLogCrash = fromLog.data.value(QStringLiteral("crash")).toObject();
        check(fromLog.status == AgentToolResult::Status::Ok &&
                  fromLogCrash.value(QStringLiteral("exception")).toString() ==
                      QStringLiteral("org.spongepowered.asm.mixin.throwables.MixinApplyError") &&
                  fromLogCrash.value(QStringLiteral("stackFrameCount")).toInt() == 1,
              "#501：陈旧快照的异常与栈帧取最新启动日志，不带旧报告的 RuntimeException",
              fromLogCrash.value(QStringLiteral("exception")).toString());
        bool sawNewMod = false;
        for (const QJsonValue &value : fromLog.data.value(QStringLiteral("suspects")).toArray()) {
            const QJsonObject suspect = value.toObject();
            if (suspect.value(QStringLiteral("modId")).toString() == QStringLiteral("newmod") &&
                suspect.value(QStringLiteral("role")).toString() == QStringLiteral("candidate")) {
                sawNewMod = true;
            }
        }
        check(sawNewMod, "#501：Mixin 归属扫描按最新启动日志点名的配置，newmod 进候选嫌疑",
              QString::fromUtf8(
                  QJsonDocument(fromLog.data.value(QStringLiteral("suspects")).toArray())
                      .toJson(QJsonDocument::Compact)));
        staleHost.modsPath.clear();
        writeFile(launcherPath,
                  QByteArrayLiteral(
                      "[12:00:00] [main/ERROR]: Invalid paths argument, contained no existing paths: "
                      "[C:\\game\\libraries\\net\\minecraftforge\\forge\\1.20.1-47.3.22\\"
                      "forge-1.20.1-47.3.22-client.jar, "
                      "C:\\game\\libraries\\net\\minecraft\\client\\1.20.1-20230612.114412\\"
                      "client-1.20.1-20230612.114412-srg.jar, "
                      "C:\\game\\libraries\\net\\minecraft\\client\\1.20.1-20230612.114412\\"
                      "client-1.20.1-20230612.114412-extra.jar]\n"));

        GameExitDiagnosis::Facts unknownExit;
        unknownExit.crashed = true;
        unknownExit.exitCode = 0;
        unknownExit.exitCodeKnown = false;
        staleHost.exitFacts = unknownExit;
        const AgentToolResult crashDiag = staleTools.invoke(callFor(QStringLiteral("diagnostics.crash")));
        check(crashDiag.status == AgentToolResult::Status::Ok &&
                  !crashDiag.data.value(QStringLiteral("exitCodeKnown")).toBool() &&
                  crashDiag.summary.contains(QStringLiteral("退出码未知")) &&
                  !crashDiag.summary.contains(QStringLiteral("退出码 0")),
              "diagnostics.crash：未知退出码不写成退出码 0", crashDiag.summary);

        staleHost.useIntegrityReport = true;
        staleHost.integrityReport = VersionIntegrity::Report{};
        staleHost.integrityReport.checked = 10;
        staleHost.integrityReport.profile.ok = false;
        staleHost.integrityReport.profile.issues.append(
            {QStringLiteral("declaration_missing"),
             QStringLiteral("net.minecraft:client:1.20.1-20230612.114412:srg"),
             QStringLiteral("net/minecraft/client/1.20.1-20230612.114412/"
                            "client-1.20.1-20230612.114412-srg.jar")});
        const AgentToolResult integrity =
            staleTools.invoke(callFor(QStringLiteral("instance.integrity")));
        check(integrity.status == AgentToolResult::Status::Ok &&
                  !integrity.data.value(QStringLiteral("profile")).toObject()
                       .value(QStringLiteral("ok")).toBool() &&
                  integrity.data.value(QStringLiteral("profile")).toObject()
                          .value(QStringLiteral("issues")).toArray().size() == 1 &&
                  integrity.summary.contains(QStringLiteral("profile")),
              "instance.integrity：返回 profile 问题并写进摘要", integrity.summary);

        const QString mismatchPath = staleDir.filePath(QStringLiteral("crash-reports/crash-mismatch.txt"));
        writeFile(mismatchPath,
                  QByteArrayLiteral("--gameDir C:\\game\\versions\\other-instance\n"));
        AgentHostCrashReport mismatchReport = oldReport;
        mismatchReport.fileName = QStringLiteral("crash-mismatch.txt");
        mismatchReport.path = mismatchPath;
        mismatchReport.label = QStringLiteral("crash-reports/crash-mismatch.txt");
        mismatchReport.modifiedAt = QDateTime::fromString(QStringLiteral("2026-12-16T12:00:00Z"), Qt::ISODate);
        staleHost.crashEntries = {mismatchReport};
        const AgentToolResult mismatch =
            staleTools.invoke(callFor(QStringLiteral("diagnostics.crashSnapshot")));
        QStringList mismatchReasons;
        for (const QJsonValue &value : mismatch.data.value(QStringLiteral("staleReasons")).toArray()) {
            mismatchReasons.append(value.toString());
        }
        const QString mismatchText =
            QString::fromUtf8(QJsonDocument(mismatch.data).toJson(QJsonDocument::Compact));
        check(mismatch.status == AgentToolResult::Status::Ok &&
                  mismatch.data.value(QStringLiteral("staleCrashReport")).toBool() &&
                  mismatchReasons.contains(QStringLiteral("report_game_dir_mismatch")),
              "旧报告的 --gameDir 指向别的实例时标陈旧",
              mismatchReasons.join(QStringLiteral(",")));
        // B1：报告属于哪个实例直接报出来（只给实例 id，不给盘上路径）。
        QStringList mismatchNextTools;
        for (const QJsonValue &value : mismatch.data.value(QStringLiteral("nextTools")).toArray()) {
            mismatchNextTools.append(value.toString());
        }
        check(mismatch.data.value(QStringLiteral("reportInstanceId")).toString() ==
                      QStringLiteral("other-instance") &&
                  !mismatch.data.value(QStringLiteral("matchesLockedInstance")).toBool() &&
                  mismatch.data.value(QStringLiteral("reportAgeHours")).isDouble() &&
                  mismatch.data.value(QStringLiteral("reportAgeHours")).toDouble() >= 0.0 &&
                  !mismatchText.contains(QStringLiteral("--gameDir")),
              "B1：快照报出报告所属实例、是否属于锁定实例与报告年龄，不回显盘上路径",
              mismatchText);
        check(mismatch.data.value(QStringLiteral("suspects")).toArray().isEmpty() &&
                  mismatch.data.value(QStringLiteral("recommendedTests")).toArray().isEmpty() &&
                  mismatchNextTools == QStringList{QStringLiteral("logs.tail"),
                                                   QStringLiteral("instance.testLaunch")},
              "B1：报告不属于锁定实例时清空嫌疑与建议验证，直接给 logs.tail + instance.testLaunch",
              mismatchNextTools.join(QStringLiteral(",")));

        // B1：快照的 latestLaunch 与 logs.tail 共用 A6 的致命/非致命分类 —— authlib 401 不算失败。
        writeFile(launcherPath,
                  QByteArrayLiteral("[12:00:01] [Render thread/ERROR]: Failed to fetch user properties\n"
                                    "com.mojang.authlib.exceptions.AuthenticationException: 401 Unauthorized\n"));
        staleHost.crashEntries = {oldReport};
        const AgentToolResult noise =
            staleTools.invoke(callFor(QStringLiteral("diagnostics.crashSnapshot")));
        const QJsonObject noiseLaunch = noise.data.value(QStringLiteral("latestLaunch")).toObject();
        check(noise.status == AgentToolResult::Status::Ok &&
                  noiseLaunch.value(QStringLiteral("failureSignals")).toArray().isEmpty() &&
                  !noiseLaunch.value(QStringLiteral("nonFatalSignals")).toArray().isEmpty(),
              "B1：最新启动只有 authlib 401 噪音时不进 failureSignals",
              QString::fromUtf8(QJsonDocument(noiseLaunch).toJson(QJsonDocument::Compact)));
        const AgentToolResult noiseTail = staleTools.invoke(callFor(
            QStringLiteral("logs.tail"),
            QJsonObject{{QStringLiteral("source"), QStringLiteral("launcher")}}));
        check(noiseTail.status == AgentToolResult::Status::Ok &&
                  noiseTail.data.value(QStringLiteral("failureSignals")).toArray().isEmpty() &&
                  !noiseTail.data.value(QStringLiteral("nonFatalSignals")).toArray().isEmpty(),
              "B1：logs.tail 与快照共用同一份致命/非致命分类",
              QString::fromUtf8(QJsonDocument(noiseTail.data).toJson(QJsonDocument::Compact)));

        // B1 修补一：报告点到多个实例、其中一个就是锁定实例时，报锁定实例的 id。
        const QString multiPath = staleDir.filePath(QStringLiteral("crash-reports/crash-multi.txt"));
        writeFile(multiPath,
                  QByteArrayLiteral("--gameDir C:\\game\\versions\\other-instance\n"
                                    "--gameDir C:\\game\\versions\\1.20.1-Fabric\n"));
        AgentHostCrashReport multiReport = oldReport;
        multiReport.fileName = QStringLiteral("crash-multi.txt");
        multiReport.path = multiPath;
        multiReport.label = QStringLiteral("crash-reports/crash-multi.txt");
        multiReport.modifiedAt =
            QDateTime::fromString(QStringLiteral("2026-12-16T12:00:00Z"), Qt::ISODate);
        staleHost.crashEntries = {multiReport};
        const AgentToolResult multi =
            staleTools.invoke(callFor(QStringLiteral("diagnostics.crashSnapshot")));
        check(multi.status == AgentToolResult::Status::Ok &&
                  multi.data.value(QStringLiteral("matchesLockedInstance")).toBool() &&
                  multi.data.value(QStringLiteral("reportInstanceId")).toString() ==
                      QStringLiteral("1.20.1-Fabric"),
              "B1：报告点到多个实例且其中一个是锁定实例时，报锁定实例的 id",
              QString::fromUtf8(QJsonDocument(multi.data).toJson(QJsonDocument::Compact)));

        // B1 修补二：启动记录丢了也照样给最新启动日志的结论，不再塞空对象。
        writeFile(launcherPath,
                  QByteArrayLiteral(
                      "[12:00:00] [main/ERROR]: Invalid paths argument, contained no existing paths: "
                      "[C:\\game\\libraries\\net\\minecraftforge\\forge\\1.20.1-47.3.22\\"
                      "forge-1.20.1-47.3.22-client.jar]\n"));
        check(LaunchHistory::save(LaunchHistory::historyPath(), {}),
              "B1 夹具：清空启动记录");
        staleHost.crashEntries = {mismatchReport};
        const AgentToolResult noRecord =
            staleTools.invoke(callFor(QStringLiteral("diagnostics.crashSnapshot")));
        const QJsonObject noRecordLaunch =
            noRecord.data.value(QStringLiteral("latestLaunch")).toObject();
        check(noRecord.status == AgentToolResult::Status::Ok &&
                  !noRecord.data.value(QStringLiteral("matchesLockedInstance")).toBool() &&
                  !noRecordLaunch.isEmpty() &&
                  noRecordLaunch.value(QStringLiteral("startedAt")).isNull() &&
                  !noRecordLaunch.value(QStringLiteral("exitCodeKnown")).toBool() &&
                  noRecordLaunch.value(QStringLiteral("logSource")).toString() ==
                      QStringLiteral("launcher") &&
                  !noRecordLaunch.value(QStringLiteral("failureSignals")).toArray().isEmpty() &&
                  noRecord.data.value(QStringLiteral("suggestedAction")).toString() ==
                      QStringLiteral("check_latest_launch_log"),
              "B1：没有启动记录时照样给最新启动日志的结论，startedAt 为 null",
              QString::fromUtf8(QJsonDocument(noRecordLaunch).toJson(QJsonDocument::Compact)));

        // 启动记录、最新日志与退出事实都拿不到：不塞空壳 latestLaunch，也不给那条 suggestedAction。
        class NoLaunchFactsHost : public AgentLauncherTestHost {
        public:
            bool logSources(const QString &instanceId, QList<AgentHostLogSource> *items,
                            QString *problem) override {
                Q_UNUSED(instanceId);
                Q_UNUSED(items);
                if (problem != nullptr) *problem = QStringLiteral("没有日志来源。");
                return false;
            }
            bool crashFacts(const QString &instanceId, GameExitDiagnosis::Facts *facts,
                            QStringList *hints, QString *problem) override {
                Q_UNUSED(instanceId);
                Q_UNUSED(facts);
                if (hints != nullptr) hints->clear();
                if (problem != nullptr) *problem = QStringLiteral("没有退出事实。");
                return false;
            }
        };
        NoLaunchFactsHost noFactsHost;
        noFactsHost.instances = staleHost.instances;
        noFactsHost.crashEntries = {mismatchReport};
        AgentLauncherTools noFactsTools(&noFactsHost, [](QString *) { return contextFor(); });
        const AgentToolResult noFacts =
            noFactsTools.invoke(callFor(QStringLiteral("diagnostics.crashSnapshot")));
        check(noFacts.status == AgentToolResult::Status::Ok &&
                  noFacts.data.value(QStringLiteral("staleCrashReport")).toBool() &&
                  !noFacts.data.contains(QStringLiteral("latestLaunch")) &&
                  noFacts.data.value(QStringLiteral("suggestedAction")).toString() !=
                      QStringLiteral("check_latest_launch_log"),
              "B1：启动记录、最新日志与退出事实都拿不到时不给空壳 latestLaunch",
              QString::fromUtf8(QJsonDocument(noFacts.data).toJson(QJsonDocument::Compact)));

        // B1 复核：认不出这份报告属于哪个实例时不能判成「属于别的实例」—— 清空嫌疑、把模型
        // 引向 logs.tail 的代价，比多花一步确认大得多。认不出的三种形状各来一条。
        const auto snapshotOf = [&](const QString &fileName, const QByteArray &body) {
            const QString path = staleDir.filePath(QStringLiteral("crash-reports/") + fileName);
            writeFile(path, body);
            AgentHostCrashReport report;
            report.fileName = fileName;
            report.path = path;
            report.label = QStringLiteral("crash-reports/") + fileName;
            report.modifiedAt =
                QDateTime::fromString(QStringLiteral("2026-12-17T12:00:00Z"), Qt::ISODate);
            report.bytes = QFileInfo(path).size();
            staleHost.crashEntries = {report};
            return staleTools.invoke(callFor(QStringLiteral("diagnostics.crashSnapshot")));
        };

        const AgentToolResult alias = snapshotOf(
            QStringLiteral("crash-alias.txt"),
            QByteArrayLiteral("--gameDir C:\\MC\\.minecraft\\versions\\.wtfml\\cache\\ascii\\"
                              "ab12cd\\game\n"));
        check(alias.status == AgentToolResult::Status::Ok &&
                  alias.data.value(QStringLiteral("matchesLockedInstance")).toBool() &&
                  alias.data.value(QStringLiteral("reportInstanceId")).toString().isEmpty() &&
                  !alias.data.contains(QStringLiteral("nextTools")) &&
                  !alias.summary.contains(QStringLiteral("不属于锁定的实例")),
              "B1：--gameDir 指向 Java 8 的 ASCII 别名时认不出实例，不判成别的实例",
              alias.summary);

        const AgentToolResult workspace = snapshotOf(
            QStringLiteral("crash-workspace.txt"),
            QByteArrayLiteral("--gameDir C:\\MC\\.minecraft\\versions\\.wtfml\\cache\\"
                              "agent-workspaces\\tx1\\versions\\1.20.1-Fabric\n"));
        check(workspace.status == AgentToolResult::Status::Ok &&
                  workspace.data.value(QStringLiteral("matchesLockedInstance")).toBool() &&
                  workspace.data.value(QStringLiteral("reportInstanceId")).toString() ==
                      QStringLiteral("1.20.1-Fabric"),
              "B1：智能体工作区的 --gameDir 认得出锁定实例", workspace.summary);

        const AgentToolResult spaced = snapshotOf(
            QStringLiteral("crash-spaced.txt"),
            QByteArrayLiteral("--gameDir \"C:\\game\\versions\\Other Pack\"\n"));
        check(spaced.status == AgentToolResult::Status::Ok &&
                  !spaced.data.value(QStringLiteral("matchesLockedInstance")).toBool() &&
                  spaced.data.value(QStringLiteral("reportInstanceId")).toString() ==
                      QStringLiteral("Other Pack") &&
                  spaced.data.value(QStringLiteral("suspects")).toArray().isEmpty() &&
                  spaced.data.value(QStringLiteral("recommendedTests")).toArray().isEmpty(),
              "B1：带空格的实例名整段读全，报告属于别的实例照样判出来", spaced.summary);

        const AgentToolResult textOnly = snapshotOf(
            QStringLiteral("crash-text.txt"),
            QByteArrayLiteral("---- Minecraft Crash Report ----\n"
                              "Description: see E:\\MC\\.minecraft\\versions\\other-instance\\"
                              "crash-reports\\crash-old.txt\n"));
        check(textOnly.status == AgentToolResult::Status::Ok &&
                  !textOnly.data.value(QStringLiteral("matchesLockedInstance")).toBool() &&
                  textOnly.data.value(QStringLiteral("reportInstanceId")).toString() ==
                      QStringLiteral("other-instance"),
              "B1：正文里读得全的 versions/<id> 照样判出别的实例", textOnly.summary);

        const AgentToolResult cut = snapshotOf(
            QStringLiteral("crash-cut.txt"),
            QByteArrayLiteral("---- Minecraft Crash Report ----\n"
                              "Description: stale copy in E:\\MC\\.minecraft\\versions\\"
                              "other-instance was left behind\n"));
        check(cut.status == AgentToolResult::Status::Ok &&
                  cut.data.value(QStringLiteral("matchesLockedInstance")).toBool() &&
                  cut.data.value(QStringLiteral("reportInstanceId")).toString().isEmpty() &&
                  !cut.data.contains(QStringLiteral("nextTools")),
              "B1：正文里的 id 被空格截断时认不出，不拿半个 id 判成别的实例", cut.summary);
        AppPaths::setMinecraftDir(previousDir);
    }

    // ---------- #303：装完核对撞上扁平版本目录时回可行动的 invalid_arguments ----------
    {
        const QString previousDir = AppPaths::minecraftDir();
        QTemporaryDir flatFixture;
        AppPaths::setMinecraftDir(flatFixture.path());
        const QString flatId = QStringLiteral("fabric-loader-0.18.0-26.2");
        QDir().mkpath(AppPaths::versionDir(flatId));
        // 残缺的扁平目录：只有 id 与 mainClass（没有 libraries / clientVersion / 客户端 jar）。
        // 那是“装一半就停了”的形状，核对必须不过。
        writeFile(AppPaths::versionJsonPath(flatId),
                  QByteArrayLiteral(R"({"id":"fabric-loader-0.18.0-26.2","mainClass":"x"})"));

        host.installedLoader.clear();
        AgentToolResult installCard = tools.invoke(callFor(
            QStringLiteral("loader.install"),
            QJsonObject{{QStringLiteral("loader"), QStringLiteral("fabric")},
                        {QStringLiteral("loaderVersion"), QStringLiteral("0.18.0")}}));
        check(installCard.status == AgentToolResult::Status::ApprovalRequired,
              "★ loader.install 照常出卡", installCard.summary);
        const AgentToolResult brokenResult =
            tools.resolveApproval(approvalIdOf(installCard), true);
        check(brokenResult.status == AgentToolResult::Status::Error &&
                  brokenResult.data.value(QStringLiteral("errorCode")).toString() ==
                      QStringLiteral("integrity_failure"),
              "★ loader.install：残缺的扁平目录如实报核对失败", brokenResult.summary);
        check(QFileInfo::exists(AppPaths::versionJsonPath(flatId)),
              "★ loader.install：不是本次新建的目录，原样留着不删");

        // 本次装出来的**完整**扁平目录（自带客户端与库）算装好，layout=flat。
        const QString target = QStringLiteral("fabric-loader-0.20.1-26.2");
        const auto writeFlat = [&](const QString &) {
            QDir().mkpath(AppPaths::versionDir(target));
            writeFile(AppPaths::versionJsonPath(target),
                      QByteArrayLiteral(
                          R"({"id":"fabric-loader-0.20.1-26.2",)"
                          R"("mainClass":"net.fabricmc.loader.impl.launch.knot.KnotClient",)"
                          R"("clientVersion":"26.2",)"
                          R"("libraries":[{"name":"net.fabricmc:fabric-loader:0.20.1"}]})"));
            writeFile(AppPaths::versionJarPath(target), QByteArrayLiteral("client-jar-bytes"));
            writeFile(AppPaths::versionMetaPath(target),
                      QByteArrayLiteral(R"({"loaderName":"Fabric","loaderVersion":"0.20.1",)"
                                        R"("realVersion":"26.2","schemaVersion":1})"));
        };
        host.loaderInstallFixture = writeFlat;
        const AgentToolResult flatCard = tools.invoke(callFor(
            QStringLiteral("loader.install"),
            QJsonObject{{QStringLiteral("loader"), QStringLiteral("fabric")},
                        {QStringLiteral("loaderVersion"), QStringLiteral("0.20.1")}}));
        const AgentToolResult flatResult = tools.resolveApproval(approvalIdOf(flatCard), true);
        host.loaderInstallFixture = {};
        check(flatResult.status == AgentToolResult::Status::Ok &&
                  flatResult.data.value(QStringLiteral("layout")).toString() ==
                      QStringLiteral("flat") &&
                  flatResult.data.value(QStringLiteral("verified")).toBool() &&
                  flatResult.data.value(QStringLiteral("loaderId")).toString() == target &&
                  flatResult.data.value(QStringLiteral("installedLoaderId")).toString() == target &&
                  flatResult.data.value(QStringLiteral("nextStep")).toString().contains(
                      QStringLiteral("loader.attach")) &&
                  flatResult.data.value(QStringLiteral("nextStep")).toString().contains(
                      QStringLiteral("对同一版本执行 attach 不会产生改动")),
              "★★★★ loader.install：完整的扁平自包含目录算装好，并报 layout=flat 与两个 id 字段",
              flatResult.summary);
        QDir(AppPaths::versionDir(target)).removeRecursively();

        const auto writeIncomplete = [&](const QString &) {
            QDir().mkpath(AppPaths::versionDir(target));
            QFile json(AppPaths::versionJsonPath(target));
            check(json.open(QIODevice::WriteOnly), "#303 缺库版本夹具可写");
            json.write(R"({"id":"fabric-loader-0.20.1-26.2","inheritsFrom":"26.2","libraries":[{"path":"missing/library.jar"}]})");
        };
        const auto attempt = [&] {
            const AgentToolResult card = tools.invoke(callFor(
                QStringLiteral("loader.install"),
                QJsonObject{{QStringLiteral("loader"), QStringLiteral("fabric")},
                            {QStringLiteral("loaderVersion"), QStringLiteral("0.20.1")}}));
            return tools.resolveApproval(approvalIdOf(card), true);
        };
        host.loaderInstallFixture = writeIncomplete;
        const auto fresh = attempt();
        host.loaderInstallFixture = {};
        check(fresh.data.value(QStringLiteral("removedVersionDir")).toString() == target &&
                  !QFileInfo::exists(AppPaths::versionDir(target)),
              "#303 本次新建且缺库的派生版本会清理", fresh.summary);
        writeIncomplete(QString());
        const auto existing = attempt();
        check(existing.data.value(QStringLiteral("removedVersionDir")).isUndefined() &&
                  QFileInfo::exists(AppPaths::versionJsonPath(target)),
              "#303 安装前已存在的目录保留", existing.summary);
        AppPaths::setMinecraftDir(previousDir);
    }

    // ---------- 钉死版本的 loader.install 不查可用列表 ----------
    //
    // 起因是一次真机会话：官方 maven 连不上，`loader.inspect` / `loader.listVersions` /
    // `loader.install` 四发全部 30 秒超时，而修复本身（装一个钉死版本的加载器目录）并不需要
    // 那份列表。现在钉死版本直接进安装，列表只留给「列版本 / 比新旧」。
    {
        AgentLauncherTestHost pinnedHost;
        AgentDiagnosticProjection::InstanceFacts pinned;
        pinned.instanceId = QStringLiteral("1.20.1-forge-flat");
        pinned.instanceName = QStringLiteral("扁平 Forge");
        pinned.minecraftVersion = QStringLiteral("1.20.1");
        pinned.loaderName = QStringLiteral("Forge");
        pinned.loaderVersion = QStringLiteral("47.3.22");
        pinnedHost.instances.append(pinned);
        AgentLauncherTools pinnedTools(&pinnedHost, [](QString *) {
            AgentToolContext context = contextFor();
            context.instanceId = QStringLiteral("1.20.1-forge-flat");
            context.instanceName = QStringLiteral("扁平 Forge");
            return context;
        });
        // 列表拉不到时照常出卡，而且一次都没问列表（`lastLoaderKind` 只在 loaderVersions 里写）。
        pinnedHost.loaderVersionsStarts = false;
        pinnedHost.loaderVersionsProblem =
            QStringLiteral("无法获取 Forge 1.20.1 的版本列表（Operation canceled）。");
        pinnedHost.loaderVersionsErrorCode = QStringLiteral("network_error");
        const AgentToolResult card = pinnedTools.invoke(callFor(
            QStringLiteral("loader.install"),
            QJsonObject{{QStringLiteral("loader"), QStringLiteral("forge")},
                        {QStringLiteral("loaderVersion"), QStringLiteral("47.3.22")}}));
        check(card.status == AgentToolResult::Status::ApprovalRequired &&
                  pinnedHost.lastLoaderKind.isEmpty(),
              "★★★★ loader.install：可用列表拉不到也照常出卡，且一次都没问列表", card.summary);

        // 版本号会落成目录名（`versions/1.20.1-forge-<版本号>/`）：带路径分隔符的必须在这里
        // 就挡住，不出卡、不碰盘。
        const AgentToolResult bad = pinnedTools.invoke(callFor(
            QStringLiteral("loader.install"),
            QJsonObject{{QStringLiteral("loader"), QStringLiteral("forge")},
                        {QStringLiteral("loaderVersion"), QStringLiteral("../../evil")}}));
        check(bad.status == AgentToolResult::Status::Error &&
                  bad.data.value(QStringLiteral("errorCode")).toString() ==
                      QStringLiteral("invalid_arguments") &&
                  approvalIdOf(bad).isEmpty(),
              "★★★★ loader.install：版本号带路径分隔符时报 invalid_arguments，不出卡", bad.summary);
    }

    // ---------- 扁平实例切加载器：整份换核心 + 同步 meta + 回滚整份还原 ----------
    {
        const QString previousDir = AppPaths::minecraftDir();
        QTemporaryDir flatFixture;
        AppPaths::setMinecraftDir(flatFixture.path());
        const QString instanceId = QStringLiteral("1.20.1-Fabric");
        const QString loaderId = QStringLiteral("fabric-loader-0.20.1-26.2");
        QDir().mkpath(AppPaths::versionDir(instanceId));
        QDir().mkpath(AppPaths::versionDir(loaderId));
        const QByteArray oldJson = QByteArrayLiteral(
            R"({"id":"1.20.1-Fabric","mainClass":"net.fabricmc.loader.impl.launch.knot.KnotClient",)"
            R"("clientVersion":"26.2","customField":"keep-me",)"
            R"("arguments":{"default-user-jvm":[{"value":["-Xmx4G"]}],"game":["--username"]},)"
            R"("libraries":[{"name":"net.fabricmc:fabric-loader:0.19.5"}]})");
        const QByteArray oldMeta = QByteArrayLiteral(
            R"({"instanceId":"uuid-1","loaderName":"Fabric","loaderVersion":"0.19.5",)"
            R"("realVersion":"26.2","schemaVersion":1})");
        const QByteArray oldJar = QByteArrayLiteral("old-client-jar");
        writeFile(AppPaths::versionJsonPath(instanceId), oldJson);
        writeFile(AppPaths::versionMetaPath(instanceId), oldMeta);
        writeFile(AppPaths::versionJarPath(instanceId), oldJar);
        writeFile(AppPaths::versionJsonPath(loaderId),
                  QByteArrayLiteral(
                      R"({"id":"fabric-loader-0.20.1-26.2",)"
                      R"("mainClass":"net.fabricmc.loader.impl.launch.knot.KnotClient",)"
                      R"("clientVersion":"26.2",)"
                      R"("arguments":{"game":["--username","${auth_player_name}"]},)"
                      R"("libraries":[{"name":"net.fabricmc:fabric-loader:0.20.1"}]})"));
        writeFile(AppPaths::versionJarPath(loaderId), oldJar);
        writeFile(AppPaths::versionMetaPath(loaderId),
                  QByteArrayLiteral(R"({"loaderName":"Fabric","loaderVersion":"0.20.1",)"
                                    R"("realVersion":"26.2","schemaVersion":1})"));

        DiskLoaderHost diskHost;
        AgentLauncherTools diskTools(&diskHost, [](QString *) { return contextFor(); });

        // 切之前：loader.verify 认得出扁平实例与真实版本号。
        const AgentToolResult before = diskTools.invoke(callFor(
            QStringLiteral("loader.verify"),
            QJsonObject{{QStringLiteral("expectLoaderVersion"), QStringLiteral("0.19.5")}}));
        check(before.status == AgentToolResult::Status::Ok &&
                  before.data.value(QStringLiteral("layout")).toString() == QStringLiteral("flat") &&
                  before.data.value(QStringLiteral("loaderAvailable")).toBool() &&
                  before.data.value(QStringLiteral("matches")).toBool(),
              "★★★★ loader.verify：扁平实例认得出加载器与版本（不再报“没有可用目录”）",
              before.summary);

        const AgentToolResult attachCard = diskTools.invoke(
            callFor(QStringLiteral("loader.attach"), QJsonObject{{QStringLiteral("loaderId"), loaderId}}));
        check(attachCard.status == AgentToolResult::Status::ApprovalRequired,
              "loader.attach 照常出卡", attachCard.summary);
        const AgentToolResult attached = diskTools.resolveApproval(approvalIdOf(attachCard), true);
        check(attached.status == AgentToolResult::Status::Ok &&
                  attached.data.value(QStringLiteral("changed")).toBool() &&
                  attached.data.value(QStringLiteral("layout")).toString() == QStringLiteral("flat"),
              "★★★★ loader.attach：扁平实例走整份换核心", attached.summary);

        const QByteArray newJson = readFile(AppPaths::versionJsonPath(instanceId));
        check(newJson.contains("net.fabricmc:fabric-loader:0.20.1") &&
                  !newJson.contains("0.19.5") && !newJson.contains("inheritsFrom"),
              "★★★★ loader.attach：旧加载器坐标被彻底换掉，不留 inheritsFrom");
        check(newJson.contains("keep-me") && newJson.contains("-Xmx4G"),
              "★★★★ loader.attach：非核心自定义字段与用户 JVM 参数原样保留");
        const QByteArray newMeta = readFile(AppPaths::versionMetaPath(instanceId));
        check(newMeta.contains("uuid-1") && newMeta.contains("0.20.1"),
              "★★★★ loader.attach：wtfml.meta 的加载器版本换了，instanceId 保留");

        const AgentToolResult after = diskTools.invoke(callFor(
            QStringLiteral("loader.verify"),
            QJsonObject{{QStringLiteral("expectLoaderVersion"), QStringLiteral("0.20.1")}}));
        check(after.data.value(QStringLiteral("matches")).toBool(),
              "★★★★ loader.verify：切完之后 matches=true", after.summary);

        // 已经是目标版本：幂等，不再重写。
        const AgentToolResult again = diskTools.invoke(
            callFor(QStringLiteral("loader.attach"), QJsonObject{{QStringLiteral("loaderId"), loaderId}}));
        check(again.status == AgentToolResult::Status::Ok &&
                  !again.data.value(QStringLiteral("changed")).toBool(),
              "★★★★ loader.attach：扁平实例已是目标版本时幂等成功", again.summary);

        // 回滚：三份一起还原。
        const AgentToolResult rollbackCard =
            diskTools.invoke(callFor(QStringLiteral("loader.rollback")));
        check(rollbackCard.status == AgentToolResult::Status::ApprovalRequired,
              "loader.rollback 照常出卡", rollbackCard.summary);
        const AgentToolResult rolled = diskTools.resolveApproval(approvalIdOf(rollbackCard), true);
        check(rolled.status == AgentToolResult::Status::Ok, "★★★★ loader.rollback：回滚成功",
              rolled.summary);
        check(readFile(AppPaths::versionJsonPath(instanceId)) == oldJson,
              "★★★★ loader.rollback：版本 json 逐字节还原");
        check(readFile(AppPaths::versionMetaPath(instanceId)) == oldMeta,
              "★★★★ loader.rollback：wtfml.meta 逐字节还原");
        AppPaths::setMinecraftDir(previousDir);
    }

    // ---------- 扁平实例挂到**继承型**加载器目录：清掉旧核心，写成干净的薄壳 json ----------
    // 源是扁平、目标是继承型时不能整份换核心（那会剥掉目标的 inheritsFrom、丢掉整个原版库链），
    // 但也不能只改 id / inheritsFrom —— 源里那套旧 libraries 会靠「子赢」规则盖住目标加载器。
    {
        const QString previousDir = AppPaths::minecraftDir();
        QTemporaryDir thinFixture;
        AppPaths::setMinecraftDir(thinFixture.path());
        const QString instanceId = QStringLiteral("flat-to-thin");
        const QString loaderId = QStringLiteral("fabric-loader-0.20.1-26.2");
        QDir().mkpath(AppPaths::versionDir(instanceId));
        QDir().mkpath(AppPaths::versionDir(loaderId));
        const QByteArray oldJson = QByteArrayLiteral(
            R"({"id":"flat-to-thin","mainClass":"net.fabricmc.loader.impl.launch.knot.KnotClient",)"
            R"("clientVersion":"26.2","customField":"keep-me",)"
            R"("arguments":{"default-user-jvm":[{"value":["-Xmx4G"]}],"game":["--username"]},)"
            R"("libraries":[{"name":"net.fabricmc:fabric-loader:0.19.5"}]})");
        const QByteArray oldMeta = QByteArrayLiteral(
            R"({"instanceId":"uuid-thin","loaderName":"Fabric","loaderVersion":"0.19.5",)"
            R"("realVersion":"26.2","schemaVersion":1})");
        writeFile(AppPaths::versionJsonPath(instanceId), oldJson);
        writeFile(AppPaths::versionMetaPath(instanceId), oldMeta);
        // 目标是继承型薄壳目录：inheritsFrom 指向原版，库链靠它。
        writeFile(AppPaths::versionJsonPath(loaderId),
                  QByteArrayLiteral(
                      R"({"id":"fabric-loader-0.20.1-26.2","inheritsFrom":"26.2","type":"release",)"
                      R"("libraries":[{"name":"net.fabricmc:fabric-loader:0.20.1"}]})"));
        writeFile(AppPaths::versionMetaPath(loaderId),
                  QByteArrayLiteral(R"({"loaderName":"Fabric","loaderVersion":"0.20.1",)"
                                    R"("realVersion":"26.2","schemaVersion":1})"));

        DiskLoaderHost thinHost;
        AgentToolContext thinContext = contextFor();
        thinContext.instanceId = instanceId;
        thinContext.rootPath = AppPaths::versionDir(instanceId);
        AgentLauncherTools thinTools(&thinHost, [thinContext](QString *) { return thinContext; });
        const AgentToolResult card = thinTools.invoke(
            callFor(QStringLiteral("loader.attach"), QJsonObject{{QStringLiteral("loaderId"), loaderId}}));
        check(card.status == AgentToolResult::Status::ApprovalRequired, "薄壳挂载：loader.attach 出卡",
              card.summary);
        const AgentToolResult attached = thinTools.resolveApproval(approvalIdOf(card), true);
        check(attached.status == AgentToolResult::Status::Ok &&
                  attached.data.value(QStringLiteral("layout")).toString() ==
                      QStringLiteral("inherited"),
              "★★★★ loader.attach：扁平实例挂继承型目录写成薄壳 json", attached.summary);
        const QByteArray newJson = readFile(AppPaths::versionJsonPath(instanceId));
        check(newJson.contains("\"inheritsFrom\": \"fabric-loader-0.20.1-26.2\"") ||
                  newJson.contains("\"inheritsFrom\":\"fabric-loader-0.20.1-26.2\""),
              "★★★★ loader.attach：薄壳 json 的 inheritsFrom 指向目标目录", newJson.left(200));
        check(!newJson.contains("0.19.5") && !newJson.contains("KnotClient") &&
                  !newJson.contains("\"libraries\""),
              "★★★★ loader.attach：源里那套旧核心（libraries / mainClass）一个不剩");
        check(newJson.contains("keep-me") && newJson.contains("-Xmx4G"),
              "★★★★ loader.attach：非核心自定义字段与用户 JVM 参数原样保留");
        check(readFile(AppPaths::versionMetaPath(instanceId)).contains("0.20.1"),
              "★★★★ loader.attach：wtfml.meta 的加载器版本换成目标的");

        const AgentToolResult rollbackCard = thinTools.invoke(callFor(QStringLiteral("loader.rollback")));
        const AgentToolResult rolled = thinTools.resolveApproval(approvalIdOf(rollbackCard), true);
        check(rolled.status == AgentToolResult::Status::Ok &&
                  readFile(AppPaths::versionJsonPath(instanceId)) == oldJson &&
                  readFile(AppPaths::versionMetaPath(instanceId)) == oldMeta,
              "★★★★ loader.rollback：薄壳化之后逐字节还原", rolled.summary);
        AppPaths::setMinecraftDir(previousDir);
    }

    // ---------- 改名实例（目录 hyperlands、json 海波篮子.json）：按解析到的 json 核对与切换 ----------
    {
        const QString previousDir = AppPaths::minecraftDir();
        QTemporaryDir renamedFixture;
        AppPaths::setMinecraftDir(renamedFixture.path());
        const QString instanceId = QStringLiteral("hyperlands");
        const QString jsonName = QStringLiteral("海波篮子.json");
        const QString loaderId = QStringLiteral("fabric-loader-0.19.5-26.2");
        QDir().mkpath(AppPaths::versionDir(instanceId));
        QDir().mkpath(AppPaths::versionDir(loaderId));
        const QString instanceJson = AppPaths::versionDir(instanceId) + QLatin1Char('/') + jsonName;
        const QByteArray renamedJson = QByteArrayLiteral(
            R"({"id":"海波篮子","mainClass":"net.fabricmc.loader.impl.launch.knot.KnotClient",)"
            R"("clientVersion":"26.2","customField":"keep-me",)"
            R"("libraries":[{"name":"net.fabricmc:fabric-loader:0.19.5"}]})");
        writeFile(instanceJson, renamedJson);
        writeFile(AppPaths::versionMetaPath(instanceId),
                  QByteArrayLiteral(R"({"instanceId":"uuid-renamed","loaderName":"Fabric",)"
                                    R"("loaderVersion":"0.19.5","realVersion":"26.2",)"
                                    R"("schemaVersion":1})"));
        writeFile(InstanceFiles::jsonPath(loaderId),
                  QByteArrayLiteral(
                      R"({"id":"fabric-loader-0.19.5-26.2",)"
                      R"("mainClass":"net.fabricmc.loader.impl.launch.knot.KnotClient",)"
                      R"("clientVersion":"26.2",)"
                      R"("libraries":[{"name":"net.fabricmc:fabric-loader:0.19.5"}]})"));

        DiskLoaderHost renamedHost;
        AgentToolContext renamedContext = contextFor();
        renamedContext.instanceId = instanceId;
        renamedContext.rootPath = AppPaths::versionDir(instanceId);
        AgentLauncherTools renamedTools(&renamedHost,
                                        [renamedContext](QString *) { return renamedContext; });

        const AgentToolResult before = renamedTools.invoke(callFor(
            QStringLiteral("loader.verify"),
            QJsonObject{{QStringLiteral("expectLoaderVersion"), QStringLiteral("0.19.5")}}));
        check(before.status == AgentToolResult::Status::Ok &&
                  before.data.value(QStringLiteral("jsonExists")).toBool() &&
                  before.data.value(QStringLiteral("loaderAvailable")).toBool() &&
                  before.data.value(QStringLiteral("matches")).toBool() &&
                  before.data.value(QStringLiteral("layout")).toString() == QStringLiteral("flat") &&
                  before.data.value(QStringLiteral("relativeJsonPath")).toString() ==
                      QStringLiteral("versions/hyperlands/海波篮子.json"),
              "★★★★ 改名实例 loader.verify：按解析到的 json 核对，jsonExists/loaderAvailable/matches 全真",
              before.summary);

        const AgentToolResult mismatch = renamedTools.invoke(callFor(
            QStringLiteral("loader.verify"),
            QJsonObject{{QStringLiteral("expectLoaderVersion"), QStringLiteral("0.20.1")}}));
        check(mismatch.status == AgentToolResult::Status::Ok &&
                  mismatch.data.value(QStringLiteral("loaderAvailable")).toBool() &&
                  !mismatch.data.value(QStringLiteral("matches")).toBool() &&
                  mismatch.summary.contains(QStringLiteral("版本不符")),
              "★★★★ 改名实例 loader.verify：档案在但版本不符时 matches=false 且摘要点名版本不符",
              mismatch.summary);

        // 档案可用且版本相同时 attach 仍是空操作，不重写 json。
        const AgentToolResult same = renamedTools.invoke(
            callFor(QStringLiteral("loader.attach"), QJsonObject{{QStringLiteral("loaderId"), loaderId}}));
        check(same.status == AgentToolResult::Status::Ok &&
                  !same.data.value(QStringLiteral("changed")).toBool() &&
                  readFile(instanceJson) == renamedJson,
              "★★★★ 改名实例 loader.attach：档案可用且版本相同时 changed=false",
              same.summary);
        check(QDir(AppPaths::versionDir(instanceId))
                      .entryList({QStringLiteral("*.json")}, QDir::Files)
                      .size() == 1,
              "★★★★ 改名实例 loader.attach：没有另起一份 <实例名>.json，目录里仍只有一份 json");

        // 真正切换版本：替换的是 海波篮子.json，而不是新写一份 hyperlands.json。
        const QString newerLoaderId = QStringLiteral("fabric-loader-0.20.1-26.2");
        QDir().mkpath(AppPaths::versionDir(newerLoaderId));
        writeFile(InstanceFiles::jsonPath(newerLoaderId),
                  QByteArrayLiteral(
                      R"({"id":"fabric-loader-0.20.1-26.2",)"
                      R"("mainClass":"net.fabricmc.loader.impl.launch.knot.KnotClient",)"
                      R"("clientVersion":"26.2",)"
                      R"("libraries":[{"name":"net.fabricmc:fabric-loader:0.20.1"}]})"));
        const AgentToolResult switchCard = renamedTools.invoke(
            callFor(QStringLiteral("loader.attach"),
                    QJsonObject{{QStringLiteral("loaderId"), newerLoaderId}}));
        check(switchCard.status == AgentToolResult::Status::ApprovalRequired,
              "改名实例 loader.attach 换版本：照常出卡", switchCard.summary);
        const AgentToolResult switched =
            renamedTools.resolveApproval(approvalIdOf(switchCard), true);
        check(switched.status == AgentToolResult::Status::Ok &&
                  switched.data.value(QStringLiteral("changed")).toBool() &&
                  switched.data.value(QStringLiteral("jsonPath")).toString() ==
                      QStringLiteral("versions/hyperlands/海波篮子.json"),
              "★★★★ 改名实例 loader.attach：替换解析到的 海波篮子.json", switched.summary);
        check(readFile(instanceJson).contains("fabric-loader:0.20.1") &&
                  !QFileInfo::exists(AppPaths::versionDir(instanceId) +
                                     QStringLiteral("/hyperlands.json")) &&
                  QDir(AppPaths::versionDir(instanceId))
                          .entryList({QStringLiteral("*.json")}, QDir::Files)
                          .size() == 1,
              "★★★★ 改名实例 loader.attach：目录里仍只有 海波篮子.json，没有另起 <实例名>.json");
        const AgentToolResult afterSwitch = renamedTools.invoke(callFor(
            QStringLiteral("loader.verify"),
            QJsonObject{{QStringLiteral("expectLoaderVersion"), QStringLiteral("0.20.1")}}));
        check(afterSwitch.data.value(QStringLiteral("matches")).toBool(),
              "★★★★ 改名实例 loader.attach 换版本后 loader.verify matches=true",
              afterSwitch.summary);
        AppPaths::setMinecraftDir(previousDir);
    }

    // ---------- 档案缺失但 meta 记着同版本：attach 不能当空操作吞掉，要真把 json 写回来 ----------
    {
        const QString previousDir = AppPaths::minecraftDir();
        QTemporaryDir missingFixture;
        AppPaths::setMinecraftDir(missingFixture.path());
        const QString instanceId = QStringLiteral("hyperlands");
        const QString loaderId = QStringLiteral("fabric-loader-0.19.5-26.2");
        QDir().mkpath(AppPaths::versionDir(instanceId));
        QDir().mkpath(AppPaths::versionDir(loaderId));
        writeFile(AppPaths::versionMetaPath(instanceId),
                  QByteArrayLiteral(R"({"instanceId":"uuid-missing","loaderName":"Fabric",)"
                                    R"("loaderVersion":"0.19.5","realVersion":"26.2",)"
                                    R"("schemaVersion":1})"));
        writeFile(InstanceFiles::jsonPath(loaderId),
                  QByteArrayLiteral(
                      R"({"id":"fabric-loader-0.19.5-26.2",)"
                      R"("mainClass":"net.fabricmc.loader.impl.launch.knot.KnotClient",)"
                      R"("clientVersion":"26.2",)"
                      R"("libraries":[{"name":"net.fabricmc:fabric-loader:0.19.5"}]})"));

        DiskLoaderHost missingHost;
        AgentToolContext missingContext = contextFor();
        missingContext.instanceId = instanceId;
        missingContext.rootPath = AppPaths::versionDir(instanceId);
        AgentLauncherTools missingTools(&missingHost,
                                        [missingContext](QString *) { return missingContext; });

        const AgentToolResult before = missingTools.invoke(callFor(
            QStringLiteral("loader.verify"),
            QJsonObject{{QStringLiteral("expectLoaderVersion"), QStringLiteral("0.19.5")}}));
        check(before.status == AgentToolResult::Status::Ok &&
                  !before.data.value(QStringLiteral("jsonExists")).toBool() &&
                  !before.data.value(QStringLiteral("loaderAvailable")).toBool() &&
                  !before.data.value(QStringLiteral("matches")).toBool() &&
                  before.summary.contains(QStringLiteral("缺失")),
              "★★★★ 档案缺失 loader.verify：matches 不因 meta 里的同版本号而误报为真",
              before.summary);

        const AgentToolResult card = missingTools.invoke(
            callFor(QStringLiteral("loader.attach"), QJsonObject{{QStringLiteral("loaderId"), loaderId}}));
        check(card.status == AgentToolResult::Status::ApprovalRequired,
              "★★★★ 档案缺失 loader.attach：不再因 meta 同版本回到 changed=false，照常出卡",
              card.summary);
        const AgentToolResult attached = missingTools.resolveApproval(approvalIdOf(card), true);
        check(attached.status == AgentToolResult::Status::Ok &&
                  attached.data.value(QStringLiteral("changed")).toBool() &&
                  attached.data.value(QStringLiteral("jsonPath")).toString() ==
                      QStringLiteral("versions/hyperlands/hyperlands.json"),
              "★★★★ 档案缺失 loader.attach：真写回版本 json，changed=true", attached.summary);
        const AgentToolResult after = missingTools.invoke(callFor(
            QStringLiteral("loader.verify"),
            QJsonObject{{QStringLiteral("expectLoaderVersion"), QStringLiteral("0.19.5")}}));
        check(after.status == AgentToolResult::Status::Ok &&
                  after.data.value(QStringLiteral("jsonExists")).toBool() &&
                  after.data.value(QStringLiteral("loaderAvailable")).toBool() &&
                  after.data.value(QStringLiteral("matches")).toBool(),
              "★★★★ 档案缺失 loader.attach 之后 loader.verify 通过", after.summary);
        AppPaths::setMinecraftDir(previousDir);
    }

    // ---------- 原版实例：verify 摘要写原版，不写“没有可用的加载器目录” ----------
    {
        const QString previousDir = AppPaths::minecraftDir();
        QTemporaryDir vanillaFixture;
        AppPaths::setMinecraftDir(vanillaFixture.path());
        const QString instanceId = QStringLiteral("vanilla-instance");
        QDir().mkpath(AppPaths::versionDir(instanceId));
        writeFile(InstanceFiles::jsonPath(instanceId),
                  QByteArrayLiteral(R"({"id":"vanilla-instance","clientVersion":"26.2"})"));
        DiskLoaderHost vanillaHost;
        AgentToolContext vanillaContext = contextFor();
        vanillaContext.instanceId = instanceId;
        vanillaContext.rootPath = AppPaths::versionDir(instanceId);
        AgentLauncherTools vanillaTools(&vanillaHost,
                                        [vanillaContext](QString *) { return vanillaContext; });
        const AgentToolResult verified = vanillaTools.invoke(callFor(
            QStringLiteral("loader.verify"),
            QJsonObject{{QStringLiteral("expectLoaderVersion"), QStringLiteral("0.19.5")}}));
        check(verified.status == AgentToolResult::Status::Ok &&
                  verified.data.value(QStringLiteral("layout")).toString() ==
                      QStringLiteral("vanilla") &&
                  !verified.data.value(QStringLiteral("loaderAvailable")).toBool() &&
                  !verified.data.value(QStringLiteral("matches")).toBool() &&
                  verified.summary.contains(QStringLiteral("原版")),
              "★★★★ 原版实例 loader.verify：摘要写原版，matches=false", verified.summary);
        AppPaths::setMinecraftDir(previousDir);
    }

    // ---------- 设置：读不外发路径、写要审批 ----------
    result = tools.invoke(callFor(QStringLiteral("settings.get")));
    check(result.status == AgentToolResult::Status::Ok, "启动器工具：settings.get 自动执行");
    const QJsonObject values = result.data.value(QStringLiteral("values")).toObject();
    check(!values.contains(QStringLiteral("java.path")), "启动器工具：settings.get 不返回 java.path");
    check(values.value(QStringLiteral("memory.xmx")).toInt() == 4096,
          "启动器工具：settings.get 返回非路径字段");

    host.lastSettingKey.clear();
    result = tools.invoke(callFor(QStringLiteral("settings.set"),
                                  QJsonObject{{QStringLiteral("key"), QStringLiteral("memory.xmx")},
                                              {QStringLiteral("value"), QStringLiteral("6144")}}));
    check(result.status == AgentToolResult::Status::ApprovalRequired,
          "启动器工具：settings.set 要审批");
    check(result.approval.value(QStringLiteral("summary")).toString().contains(QStringLiteral("6144")),
          "启动器工具：审批卡写出新值");
    {
        const AgentToolResult approved = tools.resolveApproval(approvalIdOf(result), true);
        check(approved.status == AgentToolResult::Status::Ok, "启动器工具：批准后写入设置");
        check(host.lastSettingKey == QStringLiteral("memory.xmx"), "启动器工具：写入的是那个键");
        check(host.lastSettingValue.toInt() == 6144, "启动器工具：写入的是新值");
    }
    result = tools.invoke(callFor(QStringLiteral("settings.set"),
                                  QJsonObject{{QStringLiteral("key"), QStringLiteral("world.root")},
                                              {QStringLiteral("value"), QStringLiteral("x")}}));
    check(result.status == AgentToolResult::Status::Error, "启动器工具：白名单外的设置键被拒");
    result = tools.invoke(callFor(QStringLiteral("settings.set"),
                                  QJsonObject{{QStringLiteral("key"), QStringLiteral("memory.xmx")},
                                              {QStringLiteral("value"), QStringLiteral("12")}}));
    check(result.status == AgentToolResult::Status::Error, "启动器工具：不合理的内存值被拒");
    check(result.data.value(QStringLiteral("errorCode")).toString() ==
              QStringLiteral("invalid_arguments"),
          "启动器工具：settings.set 非法值的错误码是 invalid_arguments",
          result.data.value(QStringLiteral("errorCode")).toString());
    result = tools.invoke(callFor(QStringLiteral("settings.set"),
                                  QJsonObject{{QStringLiteral("key"), QStringLiteral("memory.xmx")},
                                              {QStringLiteral("value"), QStringLiteral("not-a-number")}}));
    check(result.status == AgentToolResult::Status::Error &&
              result.data.value(QStringLiteral("errorCode")).toString() ==
                  QStringLiteral("invalid_arguments"),
          "启动器工具：settings.set 非数字同样是 invalid_arguments",
          result.data.value(QStringLiteral("errorCode")).toString());

    // 事务里改一个宿主读不到当前值的键（生产上 `java.path` 只写不读）：没有旧值可回放，
    // 当场拒，连审批卡都不该出现 —— 否则用户批了也只会得到「已提交但没生效」。
    host.lastSettingKey.clear();
    result = tools.invoke(callFor(QStringLiteral("settings.set"),
                                  QJsonObject{{QStringLiteral("key"), QStringLiteral("launch.showGameLog")},
                                              {QStringLiteral("value"), QStringLiteral("true")},
                                              {QStringLiteral("workspaceId"), QStringLiteral("ws-unreadable")}}));
    check(result.status == AgentToolResult::Status::Error &&
              result.data.value(QStringLiteral("errorCode")).toString() ==
                  QStringLiteral("unsupported_operation"),
          "启动器工具：事务里读不到原值的设置键被拒（unsupported_operation）",
          result.data.value(QStringLiteral("errorCode")).toString());
    check(approvalIdOf(result).isEmpty() && host.lastSettingKey.isEmpty(),
          "启动器工具：这种拒绝不产生待审批卡，也没写任何设置");

    // 找不到模组：盘上确实没有这个文件，换参数才可能成功，不是参数写错。
    result = tools.invoke(callFor(QStringLiteral("mods.setEnabled"),
                                  QJsonObject{{QStringLiteral("fileName"),
                                               QStringLiteral("missing.jar")},
                                              {QStringLiteral("enabled"), false}}));
    check(result.status == AgentToolResult::Status::Error &&
              result.data.value(QStringLiteral("errorCode")).toString() ==
                  QStringLiteral("not_found"),
          "启动器工具：mods.setEnabled 找不到模组的错误码是 not_found",
          result.data.value(QStringLiteral("errorCode")).toString());

    // ---------- 备份 ----------
    result = tools.invoke(callFor(QStringLiteral("backup.list")));
    check(result.status == AgentToolResult::Status::Ok, "启动器工具：backup.list 自动执行");
    check(result.data.value(QStringLiteral("count")).toInt() == 3, "启动器工具：列出备份条数");
    check(result.data.value(QStringLiteral("backups")).toArray().at(0).toObject()
                  .value(QStringLiteral("instanceId")).toString() == QStringLiteral("1.20.1-Fabric"),
          "启动器工具：备份列表带来源实例");

    host.created = false;
    result = tools.invoke(callFor(QStringLiteral("backup.create"),
                                  QJsonObject{{QStringLiteral("reason"), QStringLiteral("改配置前")}}));
    check(result.status == AgentToolResult::Status::ApprovalRequired,
          "启动器工具：backup.create 必须审批");
    {
        const AgentToolResult denied = tools.resolveApproval(approvalIdOf(result), false);
        check(denied.error.kind == Agent::ErrorKind::ApprovalDenied, "启动器工具：拒绝备份");
        check(!host.created, "启动器工具：拒绝后没有创建备份");
    }
    result = tools.invoke(callFor(QStringLiteral("backup.create"),
                                  QJsonObject{{QStringLiteral("reason"), QStringLiteral("改配置前")}}));
    {
        const AgentToolResult approved = tools.resolveApproval(approvalIdOf(result), true);
        check(approved.status == AgentToolResult::Status::Ok, "启动器工具：批准后创建备份");
        check(host.created, "启动器工具：宿主被要求创建备份");
        check(approved.data.value(QStringLiteral("owner")).toString() == QStringLiteral("agent"),
              "启动器工具：备份 owner=agent");
    }

    host.restored = false;
    result = tools.invoke(callFor(QStringLiteral("backup.restore"),
                                  QJsonObject{{QStringLiteral("backupId"), QStringLiteral("backup-1")}}));
    check(result.status == AgentToolResult::Status::ApprovalRequired,
          "启动器工具：backup.restore 必须审批");
    {
        const AgentToolResult approved = tools.resolveApproval(approvalIdOf(result), true);
        check(approved.status == AgentToolResult::Status::Ok, "启动器工具：批准后恢复");
        check(host.restored, "启动器工具：宿主被要求恢复");
        check(approved.data.value(QStringLiteral("preRestoreBackupId")).toString() ==
                  QStringLiteral("snapshot-1"),
              "启动器工具：恢复前留了快照");
    }
    // C2-3：修复备份里「修复后被改过」的设置不覆盖，结果里如实列出（「撤销刚才的修复」走这条）。
    {
        host.restoreSkippedSettings = QStringList{QStringLiteral("memory.xmx")};
        const AgentToolResult restore = tools.invoke(
            callFor(QStringLiteral("backup.restore"),
                    QJsonObject{{QStringLiteral("backupId"), QStringLiteral("backup-1")}}));
        const AgentToolResult approved = tools.resolveApproval(approvalIdOf(restore), true);
        check(approved.status == AgentToolResult::Status::Ok &&
                  approved.summary.contains(QStringLiteral("未还原")) &&
                  approved.data.value(QStringLiteral("settingsSkipped")).toArray() ==
                      QJsonArray{QStringLiteral("memory.xmx")},
              "★★ C2-3 还原修复备份：被改过的设置列进「未还原」", approved.summary);
        host.restoreSkippedSettings.clear();
    }
    // D2-1：安装/修复后又被改过、因此留着没删的文件，结果里要说出来（三种备份通用）。
    {
        host.restoreKeptModified = QStringList{QStringLiteral("mods/jei.jar")};
        const AgentToolResult restore = tools.invoke(
            callFor(QStringLiteral("backup.restore"),
                    QJsonObject{{QStringLiteral("backupId"), QStringLiteral("backup-1")}}));
        const AgentToolResult approved = tools.resolveApproval(approvalIdOf(restore), true);
        check(approved.status == AgentToolResult::Status::Ok &&
                  approved.summary.contains(
                      QStringLiteral("以下文件在安装或修复后被改动过或无法确认，已保留：mods/jei.jar")) &&
                  approved.data.value(QStringLiteral("keptModified")).toArray() ==
                      QJsonArray{QStringLiteral("mods/jei.jar")},
              "★★ D2-1 backup.restore 结果里列出保留的文件", approved.summary);
        host.restoreKeptModified.clear();
    }
    result = tools.invoke(callFor(QStringLiteral("backup.restore"),
                                  QJsonObject{{QStringLiteral("backupId"), QStringLiteral("nope")}}));
    check(result.status == AgentToolResult::Status::Error, "启动器工具：未知备份 id 被拒");
    check(result.data.value(QStringLiteral("errorCode")).toString() == QStringLiteral("not_found"),
          "启动器工具：backup.restore 备份不存在的错误码是 not_found",
          result.data.value(QStringLiteral("errorCode")).toString());
    host.restored = false;
    result = tools.invoke(callFor(QStringLiteral("backup.restore"),
                                  QJsonObject{{QStringLiteral("backupId"), QStringLiteral("backup-other")}}));
    check(result.status == AgentToolResult::Status::Error && !host.restored,
          "启动器工具：别的实例的备份不审批、直接拒绝", result.summary);
    result = tools.invoke(callFor(QStringLiteral("backup.restore"),
                                  QJsonObject{{QStringLiteral("backupId"), QStringLiteral("launcher-zip")}}));
    check(result.status == AgentToolResult::Status::Error && !host.restored,
          "启动器工具：启动器自己的 zip 备份不由智能体恢复", result.summary);

    // ---------- 只读检查与打开页面 ----------
    result = tools.invoke(callFor(QStringLiteral("upgrade.inspect")));
    check(result.status == AgentToolResult::Status::Ok, "启动器工具：upgrade.inspect 只读自动");

    // A5：默认每个目标只回四格；兼容性说明只在 detail=full 或点名 targetId 时给。
    {
        const auto target = [](const QString &id, const QString &text) {
            return QJsonObject{{QStringLiteral("id"), id},
                               {QStringLiteral("name"), id + QStringLiteral("-name")},
                               {QStringLiteral("gameVersion"), QStringLiteral("1.21.1")},
                               {QStringLiteral("loaderName"), QStringLiteral("fabric")},
                               {QStringLiteral("loaderVersion"), QStringLiteral("0.15.0")},
                               {QStringLiteral("compatibility"), QStringLiteral("compatible")},
                               {QStringLiteral("compatibilityText"), text}};
        };
        host.upgradeTargets = QJsonArray{target(QStringLiteral("t-1"), QStringLiteral("说明一")),
                                        target(QStringLiteral("t-2"), QStringLiteral("说明二"))};
        const AgentToolResult slim = tools.invoke(callFor(QStringLiteral("upgrade.inspect")));
        const QJsonArray slimTargets = slim.data.value(QStringLiteral("targets")).toArray();
        QStringList slimKeys = slimTargets.at(0).toObject().keys();
        slimKeys.sort();
        check(slim.status == AgentToolResult::Status::Ok &&
                  slim.data.value(QStringLiteral("detail")).toString() ==
                      QStringLiteral("summary") &&
                  slimTargets.size() == 2 &&
                  slimKeys == QStringList({QStringLiteral("compatibility"),
                                           QStringLiteral("gameVersion"), QStringLiteral("id"),
                                           QStringLiteral("loaderName")}),
              "A5：upgrade.inspect 默认只回 id/游戏版本/加载器/兼容性代码",
              slimKeys.join(QLatin1Char(',')));
        const AgentToolResult full = tools.invoke(callFor(
            QStringLiteral("upgrade.inspect"),
            QJsonObject{{QStringLiteral("detail"), QStringLiteral("full")}}));
        check(full.status == AgentToolResult::Status::Ok &&
                  full.data.value(QStringLiteral("targets")).toArray().at(0).toObject()
                          .value(QStringLiteral("compatibilityText")).toString() ==
                      QStringLiteral("说明一"),
              "A5：detail=full 才给兼容性说明");
        const AgentToolResult one = tools.invoke(callFor(
            QStringLiteral("upgrade.inspect"),
            QJsonObject{{QStringLiteral("targetId"), QStringLiteral("t-2")}}));
        check(one.status == AgentToolResult::Status::Ok &&
                  one.data.value(QStringLiteral("targets")).toArray().size() == 1 &&
                  one.data.value(QStringLiteral("targets")).toArray().at(0).toObject()
                          .value(QStringLiteral("compatibilityText")).toString() ==
                      QStringLiteral("说明二"),
              "A5：targetId 只回那一个目标并带说明");
        const AgentToolResult missing = tools.invoke(callFor(
            QStringLiteral("upgrade.inspect"),
            QJsonObject{{QStringLiteral("targetId"), QStringLiteral("nope")}}));
        check(missing.status == AgentToolResult::Status::Error &&
                  missing.data.value(QStringLiteral("errorCode")).toString() ==
                      QStringLiteral("not_found") &&
                  missing.data.value(QStringLiteral("targetScope")).toString() ==
                      QStringLiteral("installed_local_instances") &&
                  missing.summary.contains(QStringLiteral("gameVersion")),
              "A5：本地未找到 targetId 时指引直接用版本参数预检", missing.summary);
        for (int i = 3; i <= 41; ++i)
            host.upgradeTargets.append(target(QStringLiteral("t-%1").arg(i), QStringLiteral("可选")));
        const auto limited = tools.invoke(callFor(QStringLiteral("upgrade.inspect")));
        check(limited.data.value(QStringLiteral("targets")).toArray().size() == 40 &&
                  limited.data.value(QStringLiteral("truncated")).toBool() &&
                  limited.data.value(QStringLiteral("total")).toInt() == 41 &&
                  limited.data.value(QStringLiteral("targetScope")).toString() ==
                      QStringLiteral("installed_local_instances") &&
                  limited.data.value(QStringLiteral("executionPath")).toString().contains(
                      QStringLiteral("upgrade.preflight")),
              "升级检查标记本地实例列表截断，提示另有按版本预检的入口", limited.summary);
        const auto exact = tools.invoke(callFor(
            QStringLiteral("upgrade.inspect"),
            QJsonObject{{QStringLiteral("targetId"), QStringLiteral("t-41")}}));
        const auto selected = exact.data.value(QStringLiteral("targets")).toArray();
        check(exact.status == AgentToolResult::Status::Ok && selected.size() == 1 &&
                  selected.at(0).toObject().value(QStringLiteral("id")).toString() == QStringLiteral("t-41") &&
                  !exact.data.value(QStringLiteral("truncated")).toBool(true),
              "精确查询已安装目标可找到前 40 项之后的实例", exact.summary);
        host.upgradeTargets = QJsonArray{};
    }
    result = tools.invoke(callFor(QStringLiteral("launcher.openPage"),
                                  QJsonObject{{QStringLiteral("page"), QStringLiteral("logs")}}));
    check(result.status == AgentToolResult::Status::Ok, "启动器工具：openPage 打开页面");
    check(host.lastPage == QStringLiteral("logs"), "启动器工具：页面名传到宿主");
    result = tools.invoke(callFor(QStringLiteral("launcher.openPage"),
                                  QJsonObject{{QStringLiteral("page"), QStringLiteral("settings")}}));
    check(result.status == AgentToolResult::Status::Error,
          "启动器工具：未知页面被 schema 拒绝");
    result = tools.invoke(callFor(QStringLiteral("upgrade.openWizard")));
    check(result.status == AgentToolResult::Status::Ok &&
              result.data.value(QStringLiteral("page")).toString() == QStringLiteral("upgrade"),
          "启动器工具：upgrade.openWizard 打开升级向导", result.summary);
    check(host.lastPage == QStringLiteral("upgrade"),
          "启动器工具：upgrade.openWizard 传给宿主 upgrade");

    // ---------- 升级预检（#467）----------
    {
        result = tools.invoke(callFor(QStringLiteral("upgrade.preflight")));
        check(result.status == AgentToolResult::Status::Error &&
                  result.data.value(QStringLiteral("errorCode")).toString() ==
                      QStringLiteral("invalid_arguments"),
              "启动器工具：upgrade.preflight 缺 targetId 被 schema 拒绝", result.summary);
        result = tools.invoke(callFor(QStringLiteral("upgrade.preflight"),
                                      QJsonObject{{QStringLiteral("targetId"), QStringLiteral("x")},
                                                  {QStringLiteral("extra"), 1}}));
        check(result.status == AgentToolResult::Status::Error &&
                  result.data.value(QStringLiteral("errorCode")).toString() ==
                      QStringLiteral("invalid_arguments"),
              "启动器工具：upgrade.preflight 不收多余参数", result.summary);

        QList<AgentToolResult> delivered;
        tools.setCompletionSink(
            [&delivered](const Agent::ToolCall &, const AgentToolResult &result) {
                delivered.append(result);
            });
        const int callsBefore = host.preflightCalls;
        result = tools.invoke(callFor(
            QStringLiteral("upgrade.preflight"),
            QJsonObject{{QStringLiteral("targetId"), QStringLiteral("26.2-fabric")}}));
        check(result.status == AgentToolResult::Status::ApprovalRequired,
              "启动器工具：upgrade.preflight 逐项确认档先出卡", result.summary);
        check(host.preflightCalls == callsBefore,
              "启动器工具：upgrade.preflight 出卡时还没发平台查询");
        const AgentToolResult started = tools.resolveApproval(approvalIdOf(result), true);
        check(started.status == AgentToolResult::Status::Pending,
              "启动器工具：upgrade.preflight 批准后开始预检", started.summary);
        QElapsedTimer clock;
        clock.start();
        while (delivered.isEmpty() && clock.elapsed() < 5000) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
            QThread::msleep(5);
        }
        check(delivered.size() == 1 &&
                  delivered.constLast().status == AgentToolResult::Status::Ok &&
                  delivered.constLast().data.value(QStringLiteral("solvable")).toBool(),
              "启动器工具：upgrade.preflight 结果经 sink 回来",
              delivered.isEmpty() ? QString() : delivered.constLast().summary);
        check(host.preflightCalls == callsBefore + 1 &&
                  host.lastPreflightInstance == QStringLiteral("1.20.1-Fabric") &&
                  host.lastPreflightTarget == QStringLiteral("26.2-fabric"),
              "启动器工具：upgrade.preflight 锁定实例与 targetId 传到宿主",
              host.lastPreflightTarget);
        const QString preflightText =
            QString::fromUtf8(QJsonDocument(delivered.constLast().data).toJson(QJsonDocument::Compact));
        check(preflightText.contains(QStringLiteral("platform-query")),
              "启动器工具：upgrade.preflight 结果带平台查询的外发说明");

        // 拒绝：一次平台查询都不发。
        delivered.clear();
        result = tools.invoke(callFor(
            QStringLiteral("upgrade.preflight"),
            QJsonObject{{QStringLiteral("targetId"), QStringLiteral("26.2-fabric")}}));
        const AgentToolResult denied = tools.resolveApproval(approvalIdOf(result), false);
        check(denied.error.kind == Agent::ErrorKind::ApprovalDenied &&
                  host.preflightCalls == callsBefore + 1 && delivered.isEmpty(),
              "启动器工具：upgrade.preflight 拒绝后不发平台查询");

        // 自动审批档：不出卡，直接跑。
        AgentLauncherTools autoTools(&host, [](QString *) {
            AgentToolContext context = contextFor();
            context.permissionMode = AgentPermissionMode::Auto;
            return context;
        });
        QList<AgentToolResult> autoDelivered;
        autoTools.setCompletionSink(
            [&autoDelivered](const Agent::ToolCall &, const AgentToolResult &result) {
                autoDelivered.append(result);
            });
        host.preflightSynchronous = true;
        const AgentToolResult autoResult = autoTools.invoke(callFor(
            QStringLiteral("upgrade.preflight"),
            QJsonObject{{QStringLiteral("targetId"), QStringLiteral("26.2-fabric")}}));
        host.preflightSynchronous = false;
        check(autoResult.status == AgentToolResult::Status::Pending &&
                  autoDelivered.size() == 1 &&
                  autoDelivered.constLast().status == AgentToolResult::Status::Ok,
              "启动器工具：upgrade.preflight 自动审批档不出卡",
              autoDelivered.isEmpty() ? QString() : autoDelivered.constLast().summary);

        // 宿主没接：如实回 unsupported_operation，不假装算过。
        host.preflightStarts = false;
        host.preflightStartProblem = QStringLiteral("升级预检尚未就绪。");
        result = tools.invoke(callFor(
            QStringLiteral("upgrade.preflight"),
            QJsonObject{{QStringLiteral("targetId"), QStringLiteral("26.2-fabric")}}));
        const AgentToolResult notWired = tools.resolveApproval(approvalIdOf(result), true);
        check(notWired.status == AgentToolResult::Status::Error &&
                  notWired.data.value(QStringLiteral("errorCode")).toString() ==
                      QStringLiteral("unsupported_operation"),
              "启动器工具：upgrade.preflight 宿主没接时回 unsupported_operation",
              notWired.summary);
        host.preflightStartErrorCode = QStringLiteral("not_found");
        host.preflightStartProblem = QStringLiteral("未安装");
        const auto missingId = autoTools.invoke(callFor(
            QStringLiteral("upgrade.preflight"),
            QJsonObject{{QStringLiteral("targetId"), QStringLiteral("26.3-Fabric 0.20.1")}}));
        check(missingId.status == AgentToolResult::Status::Error &&
                  missingId.data.value(QStringLiteral("errorCode")).toString() == QStringLiteral("not_found") &&
                  missingId.data.value(QStringLiteral("targetScope")).toString() ==
                      QStringLiteral("installed_local_instances") &&
                  missingId.summary.contains(QStringLiteral("gameVersion")) &&
                  missingId.summary.contains(QStringLiteral("loaderVersion")),
              "升级预检的本地 ID 缺失只说明本地查询失败，并提示用报告中的目标参数", missingId.summary);
        const int attempts = host.preflightCalls;
        const auto ambiguous = autoTools.invoke(callFor(
            QStringLiteral("upgrade.preflight"),
            QJsonObject{{QStringLiteral("targetId"), QStringLiteral("26.3-Fabric 0.20.1")},
                        {QStringLiteral("gameVersion"), QStringLiteral("26.3")}}));
        check(ambiguous.status == AgentToolResult::Status::Error &&
                  ambiguous.data.value(QStringLiteral("errorCode")).toString() ==
                      QStringLiteral("invalid_arguments") && host.preflightCalls == attempts,
              "混传本地 ID 与游戏版本时拒绝静默选用其中一个", ambiguous.summary);
        host.preflightStartErrorCode = QStringLiteral("unsupported_operation");
        host.preflightStartProblem.clear();
        host.preflightStarts = true;

        // 平台那一趟失败：结果经 sink 回来，带宿主给的错误码。
        host.preflightProblem = QStringLiteral("平台查询失败。");
        delivered.clear();
        result = tools.invoke(callFor(
            QStringLiteral("upgrade.preflight"),
            QJsonObject{{QStringLiteral("targetId"), QStringLiteral("26.2-fabric")}}));
        tools.resolveApproval(approvalIdOf(result), true);
        clock.restart();
        while (delivered.isEmpty() && clock.elapsed() < 5000) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
            QThread::msleep(5);
        }
        check(delivered.size() == 1 &&
                  delivered.constLast().status == AgentToolResult::Status::Error,
              "启动器工具：upgrade.preflight 失败也经 sink 回来",
              delivered.isEmpty() ? QString() : delivered.constLast().summary);
        host.preflightProblem.clear();

        // 原地升级预检：无需 targetId，直接传 gameVersion + loader（及 loaderVersion）。
        delivered.clear();
        host.preflightSynchronous = true;
        const AgentToolResult inplaceResult = autoTools.invoke(callFor(
            QStringLiteral("upgrade.preflight"),
            QJsonObject{{QStringLiteral("gameVersion"), QStringLiteral("26.3")},
                        {QStringLiteral("loader"), QStringLiteral("fabric")},
                        {QStringLiteral("loaderVersion"), QStringLiteral("0.20.1")}}));
        check(inplaceResult.status == AgentToolResult::Status::Pending &&
                  autoDelivered.size() == 2 &&
                  autoDelivered.constLast().status == AgentToolResult::Status::Ok &&
                  host.lastPreflightTarget.isEmpty() &&
                  host.lastPreflightGameVersion == QStringLiteral("26.3") &&
                  host.lastPreflightLoader == QStringLiteral("fabric") &&
                  host.lastPreflightLoaderVersion == QStringLiteral("0.20.1"),
              "启动器工具：upgrade.preflight 支持原地升级目标（gameVersion + loader）");
        // 省略 loader 时沿用锁定实例的加载器。
        const AgentToolResult defaultLoaderResult = autoTools.invoke(callFor(
            QStringLiteral("upgrade.preflight"),
            QJsonObject{{QStringLiteral("gameVersion"), QStringLiteral("26.2")}}));
        host.preflightSynchronous = false;
        check(defaultLoaderResult.status == AgentToolResult::Status::Pending &&
                  host.lastPreflightGameVersion == QStringLiteral("26.2") &&
                  !host.lastPreflightLoader.isEmpty(),
              "启动器工具：upgrade.preflight 省略 loader 时沿用锁定实例加载器",
              host.lastPreflightLoader);
        check(!tools.allowsConcurrentRead(callFor(QStringLiteral("upgrade.preflight"))) &&
                  tools.allowsConcurrentRead(callFor(QStringLiteral("upgrade.inspect"))),
              "启动器工具：upgrade.preflight 禁止同批并发，其他只读工具仍允许并发");
        const int cancelsBefore = host.cancelPreflightCalls;
        tools.cancelPending();
        check(host.cancelPreflightCalls == cancelsBefore + 1,
              "启动器工具：cancelPending 调用宿主 cancelUpgradePreflights");
        tools.setCompletionSink(nullptr);
    }

    // ---------- S5.3: 崩溃快照 / 日志检索 ----------
    QTemporaryDir snapshotDir;
    check(snapshotDir.isValid(), "启动器工具：S5.3 临时目录可用");
    if (snapshotDir.isValid()) {
        const QString logPath = snapshotDir.filePath(QStringLiteral("latest.log"));
        {
            QFile file(logPath);
            check(file.open(QIODevice::WriteOnly), "启动器工具：写日志夹具");
            file.write(QStringLiteral("[12:00:00] [main/INFO]: Loading 3 mods:\n"
                                      "[12:00:00] [main/INFO]: - examplemod 1.2.0\n"
                                      "[12:00:01] [main/INFO]: password = hunter2\n"
                                      "[12:00:02] [main/ERROR]: Mixin apply for mod examplemod failed "
                                      "examplemod.mixins.json:ExampleMixin\n")
                           .toUtf8());
            file.close();
        }
        host.logPath = logPath;
        const QString reportId = QStringLiteral("crash-2026-01-01_12.00.00-client.txt");
        const QString crashPath = snapshotDir.filePath(reportId);
        {
            QFile file(crashPath);
            check(file.open(QIODevice::WriteOnly), "启动器工具：写崩溃报告夹具");
            file.write(QStringLiteral("---- Minecraft Crash Report ----\n"
                                      "// Oops.\n"
                                      "\n"
                                      "Time: 2026-01-01 12:00:00\n"
                                      "Description: Mod loading failed\n"
                                      "\n"
                                      "java.lang.RuntimeException: Failed to load mod file examplemod-1.2.0.jar\n"
                                      "\tat cpw.mods.modlauncher.LaunchServiceHandlerDecorator.launch(LaunchServiceHandlerDecorator.java:39)\n"
                                      "Caused by: org.spongepowered.asm.mixin.throwables.MixinApplyError: "
                                      "Error applying mixin examplemod.mixins.json:ExampleMixin from mod examplemod\n"
                                      "\tat org.spongepowered.asm.mixin.transformer.MixinProcessor.applyMixins(MixinProcessor.java:392)\n"
                                      "\n"
                                      "-- System Details --\n"
                                      "Details:\n"
                                      "\tMinecraft Version: 1.20.1\n"
                                      "\tJava Version: 17.0.8, Microsoft\n"
                                      "\tMemory: 2147483648 bytes (2048 MiB) up to 4294967296 bytes (4096 MiB)\n"
                                      "\tSuspected Mods: examplemod (Example Mod 1.2.0)\n"
                                      "\tMod List: \n"
                                      "\t\texamplemod-1.2.0.jar |Example Mod |examplemod |1.2.0 |DONE |Manifest: NOSIGNATURE\n"
                                      "\tLevel spawn location: World: (0,64,0) in C:\\\\Users\\\\player\\\\saves\\\\world\n")
                           .toUtf8());
            file.close();
        }
        AgentHostCrashReport hostReport;
        hostReport.fileName = reportId;
        hostReport.path = crashPath;
        hostReport.label = QStringLiteral("versions/1.20.1-Fabric/crash-reports");
        hostReport.modifiedAt = QDateTime::currentDateTimeUtc();
        hostReport.bytes = QFileInfo(crashPath).size();
        host.crashEntries.append(hostReport);

        // 日志检索：自动执行、带行号、遮凭据。
        result = tools.invoke(callFor(QStringLiteral("logs.search"),
                                      QJsonObject{{QStringLiteral("query"), QStringLiteral("mixin")}}));
        check(result.status == AgentToolResult::Status::Ok, "启动器工具：logs.search 自动执行",
              result.summary);
        check(result.data.value(QStringLiteral("totalMatches")).toInt() == 1,
              "启动器工具：logs.search 命中 1 处");
        check(result.data.value(QStringLiteral("resolvedSource")).toString() ==
                  QStringLiteral("instance"),
              "启动器工具：logs.search 返回 resolvedSource（续读要原样传回 source）",
              result.data.value(QStringLiteral("resolvedSource")).toString());
        const QJsonArray searchMatches = result.data.value(QStringLiteral("matches")).toArray();
        check(searchMatches.size() == 1 &&
                  searchMatches.first().toObject().value(QStringLiteral("line")).toInt() == 4,
              "启动器工具：logs.search 带行号");
        result = tools.invoke(callFor(QStringLiteral("logs.search"),
                                      QJsonObject{{QStringLiteral("query"), QStringLiteral("password")},
                                                  {QStringLiteral("before"), 1}}));
        const QString searchText =
            QString::fromUtf8(QJsonDocument(result.data).toJson(QJsonDocument::Compact));
        check(!searchText.contains(QStringLiteral("hunter2")),
              "启动器工具：日志搜索里的口令被遮挡");
        result = tools.invoke(callFor(QStringLiteral("logs.search")));
        check(result.status == AgentToolResult::Status::Error,
              "启动器工具：logs.search 缺 query 被 schema 拒");
        result = tools.invoke(callFor(QStringLiteral("logs.search"),
                                      QJsonObject{{QStringLiteral("query"), QStringLiteral("x")},
                                                  {QStringLiteral("source"), QStringLiteral("nope")}}));
        check(result.status == AgentToolResult::Status::Error,
              "启动器工具：logs.search 的 source 只认枚举值");
        check(result.summary.contains(QStringLiteral("auto")) &&
                  result.summary.contains(QStringLiteral("launcher")),
              "启动器工具：source 枚举报错列出可选键", result.summary);
        // 别把日志来源标签当键传回来：硬造一个合法枚举但实例没有的来源，报错要说可用哪些键。
        result = tools.invoke(callFor(QStringLiteral("logs.search"),
                                      QJsonObject{{QStringLiteral("query"), QStringLiteral("x")},
                                                  {QStringLiteral("source"), QStringLiteral("launcher")}}));
        check(result.status == AgentToolResult::Status::Error &&
                  result.data.value(QStringLiteral("errorCode")).toString() ==
                      QStringLiteral("not_found") &&
                  result.summary.contains(QStringLiteral("instance")),
              "启动器工具：没有的日志来源报 not_found 并列出可用键", result.summary);

        // M2：logs.tail 支持 source / resolvedSource / availableSources；
        // logs.search source=auto 在首源 0 命中时继续查 launcher 源。
        {
            const QString launcherPath = snapshotDir.filePath(QStringLiteral("launcher.log"));
            {
                QFile file(launcherPath);
                check(file.open(QIODevice::WriteOnly), "启动器工具：写启动器日志夹具");
                file.write(QStringLiteral(
                    "[Game Error] java.io.UncheckedIOException: java.io.IOException: "
                    "Invalid paths argument, contained no existing paths: "
                    "[C:\\game\\libraries\\net\\minecraft\\client\\client-1.20.1-srg.jar]\n").toUtf8());
            }
            AgentHostLogSource extra;
            extra.key = QStringLiteral("launcher");
            extra.label = QStringLiteral("logs/wtfml.log");
            extra.path = launcherPath;
            extra.bytes = QFileInfo(launcherPath).size();
            extra.modifiedAt = QFileInfo(launcherPath).lastModified();
            host.extraLogSources = {extra};

            AgentToolResult tailLauncher = tools.invoke(
                callFor(QStringLiteral("logs.tail"),
                        QJsonObject{{QStringLiteral("source"), QStringLiteral("launcher")},
                                    {QStringLiteral("lines"), 80}}));
            check(tailLauncher.status == AgentToolResult::Status::Ok &&
                      tailLauncher.data.value(QStringLiteral("resolvedSource")).toString() ==
                          QStringLiteral("launcher") &&
                      tailLauncher.data.value(QStringLiteral("source")).toString() ==
                          QStringLiteral("logs/wtfml.log") &&
                      tailLauncher.data.value(QStringLiteral("content")).toString().contains(
                          QStringLiteral("Invalid paths argument")),
                  "启动器工具：logs.tail 按 source 选 launcher 并回 resolvedSource",
                  tailLauncher.summary);
            const QJsonArray available =
                tailLauncher.data.value(QStringLiteral("availableSources")).toArray();
            check(available.contains(QJsonValue(QStringLiteral("instance"))) &&
                      available.contains(QJsonValue(QStringLiteral("launcher"))),
                  "启动器工具：logs.tail 返回 availableSources",
                  QString::fromUtf8(QJsonDocument(available).toJson(QJsonDocument::Compact)));

            AgentToolResult autoSearch = tools.invoke(
                callFor(QStringLiteral("logs.search"),
                        QJsonObject{{QStringLiteral("query"), QStringLiteral("Invalid paths")},
                                    {QStringLiteral("source"), QStringLiteral("auto")}}));
            check(autoSearch.status == AgentToolResult::Status::Ok &&
                      autoSearch.data.value(QStringLiteral("resolvedSource")).toString() ==
                          QStringLiteral("launcher") &&
                      autoSearch.data.value(QStringLiteral("totalMatches")).toInt() == 1,
                  "启动器工具：logs.search auto 首源 0 命中后命中 launcher 源",
                  autoSearch.summary);
            const QJsonArray searched =
                autoSearch.data.value(QStringLiteral("searchedSources")).toArray();
            check(searched.size() == 2 &&
                      searched.at(0).toObject().value(QStringLiteral("key")).toString() ==
                          QStringLiteral("instance") &&
                      searched.at(0).toObject().value(QStringLiteral("totalMatches")).toInt() == 0 &&
                      searched.at(1).toObject().value(QStringLiteral("key")).toString() ==
                          QStringLiteral("launcher") &&
                      searched.at(1).toObject().value(QStringLiteral("totalMatches")).toInt() == 1,
                  "启动器工具：logs.search auto 的 searchedSources 列出扫描过的源",
                  QString::fromUtf8(QJsonDocument(searched).toJson(QJsonDocument::Compact)));

            AgentToolResult explicitSearch = tools.invoke(
                callFor(QStringLiteral("logs.search"),
                        QJsonObject{{QStringLiteral("query"), QStringLiteral("Invalid paths")},
                                    {QStringLiteral("source"), QStringLiteral("instance")}}));
            check(explicitSearch.data.value(QStringLiteral("resolvedSource")).toString() ==
                          QStringLiteral("instance") &&
                      explicitSearch.data.value(QStringLiteral("searchedSources")).toArray().size() == 1,
                  "启动器工具：logs.search 显式 source 只查该源");

            AgentToolResult readRange = tools.invoke(
                callFor(QStringLiteral("logs.readRange"),
                        QJsonObject{{QStringLiteral("startLine"), 1},
                                    {QStringLiteral("lineCount"), 1}}));
            check(readRange.data.value(QStringLiteral("availableSources")).toArray().contains(
                      QJsonValue(QStringLiteral("instance"))),
                  "启动器工具：logs.readRange 返回 availableSources");
            host.extraLogSources.clear();
        }

        // 严格模式下日志读取要逐次确认，拒绝后不给内容。
        tools.setStrictEgress(true);
        result = tools.invoke(callFor(QStringLiteral("logs.search"),
                                      QJsonObject{{QStringLiteral("query"), QStringLiteral("mixin")}}));
        check(result.status == AgentToolResult::Status::ApprovalRequired,
              "启动器工具：严格模式下日志搜索要确认");
        {
            const AgentToolResult denied = tools.resolveApproval(approvalIdOf(result), false);
            check(denied.error.kind == Agent::ErrorKind::ApprovalDenied,
                  "启动器工具：拒绝后不给搜索结果");
        }
        tools.setStrictEgress(false);

        // 按行读取。
        result = tools.invoke(callFor(QStringLiteral("logs.readRange"),
                                      QJsonObject{{QStringLiteral("startLine"), 2},
                                                  {QStringLiteral("lineCount"), 2}}));
        check(result.status == AgentToolResult::Status::Ok, "启动器工具：logs.readRange 自动执行",
              result.summary);
        check(result.data.value(QStringLiteral("firstLine")).toInt() == 2 &&
                  result.data.value(QStringLiteral("lastLine")).toInt() == 3,
              "启动器工具：logs.readRange 回行号范围");
        check(result.data.value(QStringLiteral("totalLines")).toInt() == 4,
              "启动器工具：logs.readRange 回总行数");
        check(result.data.value(QStringLiteral("nextStartLine")).toInt() == 4 &&
                  result.data.value(QStringLiteral("resolvedSource")).toString() ==
                      QStringLiteral("instance") &&
                  result.data.value(QStringLiteral("source")).toString() ==
                      QStringLiteral("versions/1.20.1-Fabric/logs/latest.log"),
              "启动器工具：logs.readRange 返回续读行号、来源键与相对标签");
        check(!result.data.value(QStringLiteral("evidence")).toArray().isEmpty() &&
                  !QJsonDocument(result.data).toJson(QJsonDocument::Compact).contains("hunter2"),
              "启动器工具：日志分页保留脱敏证据");
        // A3：结果写明这次为什么停（truncatedBy）并给出续读参数（suggestedNext）。
        check(result.data.value(QStringLiteral("truncatedBy")).toString() ==
                  QStringLiteral("line_count") &&
                  result.data.value(QStringLiteral("suggestedNext"))
                      .toObject()
                      .value(QStringLiteral("startLine"))
                      .toInt() == 4,
              "启动器工具：logs.readRange 读满请求行数时标 line_count 并给 suggestedNext",
              result.data.value(QStringLiteral("truncatedBy")).toString());
        result = tools.invoke(callFor(QStringLiteral("logs.readRange"),
                                      QJsonObject{{QStringLiteral("startLine"), 2},
                                                  {QStringLiteral("lineCount"), 10}}));
        check(result.status == AgentToolResult::Status::Ok &&
                  result.data.value(QStringLiteral("truncatedBy")).toString() ==
                      QStringLiteral("eof") &&
                  result.data.value(QStringLiteral("nextStartLine")).isNull() &&
                  result.data.value(QStringLiteral("suggestedNext")).isNull(),
              "启动器工具：logs.readRange 读到文件末尾时标 eof 且没有下一页", result.summary);

        // A3：maxChars 不再被夹在默认值 4096 上 —— 100 行 × 约 240 字符一次读完；
        //     旧上限只会给回前二十行左右，模型得连发好几页。
        {
            const QString widePath = snapshotDir.filePath(QStringLiteral("wide.log"));
            {
                QFile file(widePath);
                check(file.open(QIODevice::WriteOnly), "启动器工具：写宽行日志夹具");
                for (int i = 1; i <= 100; ++i) {
                    file.write(QStringLiteral("[12:00:00] [main/INFO]: wide line %1 %2\n")
                                   .arg(i, 3)
                                   .arg(QString(200, QLatin1Char('a')))
                                   .toUtf8());
                }
                file.close();
            }
            AgentHostLogSource wide;
            wide.key = QStringLiteral("shared");
            wide.label = QStringLiteral("logs/wide.log");
            wide.path = widePath;
            wide.bytes = QFileInfo(widePath).size();
            wide.modifiedAt = QFileInfo(widePath).lastModified();
            host.extraLogSources = {wide};

            const AgentToolResult wideRange = tools.invoke(
                callFor(QStringLiteral("logs.readRange"),
                        QJsonObject{{QStringLiteral("source"), QStringLiteral("shared")},
                                    {QStringLiteral("startLine"), 1},
                                    {QStringLiteral("lineCount"), 100},
                                    {QStringLiteral("maxChars"), 60000}}));
            check(wideRange.status == AgentToolResult::Status::Ok &&
                      wideRange.data.value(QStringLiteral("lines")).toArray().size() == 100 &&
                      wideRange.data.value(QStringLiteral("truncatedBy")).toString() ==
                          QStringLiteral("eof"),
                  "启动器工具：logs.readRange 的 maxChars 可以超过 4096，一次读完 100 行",
                  wideRange.summary);
            // 默认预算是 16000（#499 第 4 项）：不写 maxChars 时仍按预算截断，并说清是预算卡住的。
            const AgentToolResult defaultBudget = tools.invoke(
                callFor(QStringLiteral("logs.readRange"),
                        QJsonObject{{QStringLiteral("source"), QStringLiteral("shared")},
                                    {QStringLiteral("startLine"), 1},
                                    {QStringLiteral("lineCount"), 100}}));
            check(defaultBudget.status == AgentToolResult::Status::Ok &&
                      defaultBudget.data.value(QStringLiteral("lines")).toArray().size() < 100 &&
                      defaultBudget.data.value(QStringLiteral("truncatedBy")).toString() ==
                          QStringLiteral("char_budget") &&
                      defaultBudget.data.value(QStringLiteral("suggestedNext"))
                          .toObject()
                          .value(QStringLiteral("maxChars"))
                          .toInt() > 4096,
                  "启动器工具：不写 maxChars 时按默认预算截断、标 char_budget 并给出更大的续读预算",
                  defaultBudget.summary);

            // logs.search：countOnly 只回命中总数；maxChars 收紧后超出部分只计数。
            const AgentToolResult countOnly = tools.invoke(
                callFor(QStringLiteral("logs.search"),
                        QJsonObject{{QStringLiteral("query"), QStringLiteral("wide line")},
                                    {QStringLiteral("source"), QStringLiteral("shared")},
                                    {QStringLiteral("countOnly"), true}}));
            check(countOnly.status == AgentToolResult::Status::Ok &&
                      countOnly.data.value(QStringLiteral("matches")).toArray().isEmpty() &&
                      countOnly.data.value(QStringLiteral("totalMatches")).toInt() == 100 &&
                      countOnly.data.value(QStringLiteral("countOnly")).toBool(),
                  "启动器工具：logs.search countOnly 只回命中总数", countOnly.summary);
            const AgentToolResult tight = tools.invoke(
                callFor(QStringLiteral("logs.search"),
                        QJsonObject{{QStringLiteral("query"), QStringLiteral("wide line")},
                                    {QStringLiteral("source"), QStringLiteral("shared")},
                                    {QStringLiteral("maxChars"), 1000}}));
            check(tight.status == AgentToolResult::Status::Ok &&
                      tight.data.value(QStringLiteral("truncated")).toBool() &&
                      tight.data.value(QStringLiteral("totalMatches")).toInt() == 100 &&
                      tight.data.value(QStringLiteral("matches")).toArray().size() < 50,
                  "启动器工具：logs.search 的 maxChars 收紧后超出部分只计数", tight.summary);
            host.extraLogSources.clear();
        }

        tools.setStrictEgress(true);
        result = tools.invoke(callFor(QStringLiteral("logs.readRange"),
                                      QJsonObject{{QStringLiteral("startLine"), 2},
                                                  {QStringLiteral("lineCount"), 2}}));
        check(result.status == AgentToolResult::Status::ApprovalRequired && result.data.isEmpty(),
              "启动器工具：严格模式首读需确认");
        const AgentToolResult approvedPage = tools.resolveApproval(approvalIdOf(result), true);
        check(approvedPage.status == AgentToolResult::Status::Ok &&
                  approvedPage.data.value(QStringLiteral("nextStartLine")).toInt() == 4,
              "启动器工具：确认后收到日志续读行号");
        const QJsonObject continuation{
            {QStringLiteral("startLine"), approvedPage.data.value(QStringLiteral("nextStartLine"))},
            {QStringLiteral("source"), approvedPage.data.value(QStringLiteral("resolvedSource"))}};
        result = tools.invoke(callFor(QStringLiteral("logs.readRange"), continuation));
        check(result.status == AgentToolResult::Status::ApprovalRequired && result.data.isEmpty(),
              "启动器工具：严格模式续读仍需确认");
        const AgentToolResult deniedPage = tools.resolveApproval(approvalIdOf(result), false);
        check(deniedPage.error.kind == Agent::ErrorKind::ApprovalDenied &&
                  deniedPage.data == QJsonObject{{QStringLiteral("denied"), true}},
              "启动器工具：拒绝后只返回拒绝标记");
        tools.setStrictEgress(false);

        result = tools.invoke(callFor(QStringLiteral("logs.readRange"),
                                      QJsonObject{{QStringLiteral("startLine"), 0}}));
        check(result.status == AgentToolResult::Status::Error,
              "启动器工具：logs.readRange 拒绝 startLine=0");
        result = tools.invoke(callFor(QStringLiteral("logs.readRange"),
                                      QJsonObject{{QStringLiteral("startLine"), 40}}));
        check(result.status == AgentToolResult::Status::Ok &&
                  result.data.value(QStringLiteral("truncated")).toBool() &&
                  result.data.value(QStringLiteral("nextStartLine")).isNull(),
              "启动器工具：越界读取标截断与末尾");

        const QString pagedLogPath = snapshotDir.filePath(QStringLiteral("paged.log"));
        host.logPath = pagedLogPath;
        {
            QFile file(host.logPath);
            check(file.open(QIODevice::WriteOnly), "启动器工具：写分页日志夹具");
            file.write(QByteArrayLiteral("tick\n").repeated(501));
            const QByteArray wideLine = QByteArray(4000, 'x') + '\n';
            file.write(wideLine.repeated(66));
        }
        result = tools.invoke(callFor(QStringLiteral("logs.readRange"),
                                      QJsonObject{{QStringLiteral("startLine"), 1}}));
        check(result.status == AgentToolResult::Status::Ok &&
                  result.data.value(QStringLiteral("lines")).toArray().size() == 50 &&
                  result.data.value(QStringLiteral("nextStartLine")).toInt() == 51,
              "启动器工具：日志默认读 50 行");
        result = tools.invoke(callFor(QStringLiteral("logs.readRange"),
                                      QJsonObject{{QStringLiteral("startLine"), 1},
                                                  {QStringLiteral("lineCount"), 500}}));
        check(result.status == AgentToolResult::Status::Ok &&
                  result.data.value(QStringLiteral("lines")).toArray().size() == 500 &&
                  result.data.value(QStringLiteral("nextStartLine")).toInt() == 501,
              "启动器工具：日志可显式读 500 行");
        result = tools.invoke(callFor(QStringLiteral("logs.readRange"),
                                      QJsonObject{{QStringLiteral("startLine"), 1},
                                                  {QStringLiteral("lineCount"), 501}}));
        check(result.status == AgentToolResult::Status::Error,
              "启动器工具：日志读取拒绝超过 500 行");
        // 默认预算已经提到 16000（#499 第 4 项）：这里显式给 4096，钉的是「预算卡住时从实际末行的
        // 下一行继续」这条判据，不是默认值。
        result = tools.invoke(callFor(QStringLiteral("logs.readRange"),
                                      QJsonObject{{QStringLiteral("startLine"), 502},
                                                  {QStringLiteral("lineCount"), 66},
                                                  {QStringLiteral("maxChars"), 4096}}));
        const int nextLine = result.data.value(QStringLiteral("nextStartLine")).toInt();
        check(result.status == AgentToolResult::Status::Ok &&
                  result.data.value(QStringLiteral("truncated")).toBool() &&
                  result.data.value(QStringLiteral("lastLine")).toInt() == 502 && nextLine == 503,
              "启动器工具：字符预算截断后从实际末行的下一行继续");
        result = tools.invoke(callFor(QStringLiteral("logs.readRange"),
                                      QJsonObject{{QStringLiteral("startLine"), nextLine},
                                                  {QStringLiteral("maxChars"), 100}}));
        // 首行超出 maxChars 时返回截断前缀、标 truncatedLine，且 nextStartLine 前进到下一行（不原地打转）。
        const QString firstPrefix = result.data.value(QStringLiteral("lines"))
                                        .toArray()
                                        .first()
                                        .toObject()
                                        .value(QStringLiteral("text"))
                                        .toString();
        check(result.status == AgentToolResult::Status::Ok &&
                  result.data.value(QStringLiteral("truncatedLine")).toBool() &&
                  result.data.value(QStringLiteral("nextStartLine")).toInt() == nextLine + 1 &&
                  firstPrefix.size() == 100,
              "启动器工具：首行超 maxChars 时返回截断前缀、标 truncatedLine 且 nextStartLine 前进到下一行",
              QStringLiteral("next=%1")
                  .arg(result.data.value(QStringLiteral("nextStartLine")).toInt()));

        // #213：首行 10000 字符（超过这次显式给的 4096 预算）时，续读前进到第 2 行。
        host.logPath = snapshotDir.filePath(QStringLiteral("ten-k-first.log"));
        {
            QFile file(host.logPath);
            check(file.open(QIODevice::WriteOnly), "启动器工具：写首行 10000 字符日志夹具");
            file.write(QByteArray(10000, 'a'));
            file.write("\n");
            file.write(QByteArray("[12:00:01] [main/INFO]: second line after 10000 chars ") +
                       QByteArray(120, 'b') + "\n");
        }
        result = tools.invoke(callFor(QStringLiteral("logs.readRange"),
                                      QJsonObject{{QStringLiteral("startLine"), 1},
                                                  {QStringLiteral("maxChars"), 4096}}));
        check(result.status == AgentToolResult::Status::Ok &&
                  result.data.value(QStringLiteral("truncatedLine")).toBool() &&
                  result.data.value(QStringLiteral("lines")).toArray().size() == 1 &&
                  result.data.value(QStringLiteral("nextStartLine")).toInt() == 2,
              "#213 启动器工具：首行 10000 字符被截断后标 truncatedLine 并给出 nextStartLine=2",
              QStringLiteral("next=%1")
                  .arg(result.data.value(QStringLiteral("nextStartLine")).toInt()));
        result = tools.invoke(callFor(QStringLiteral("logs.readRange"),
                                      QJsonObject{{QStringLiteral("startLine"),
                                                   result.data.value(QStringLiteral("nextStartLine")).toInt()}}));
        check(result.status == AgentToolResult::Status::Ok &&
                  result.data.value(QStringLiteral("firstLine")).toInt() == 2 &&
                  result.data.value(QStringLiteral("lines"))
                      .toArray()
                      .first()
                      .toObject()
                      .value(QStringLiteral("text"))
                      .toString()
                      .startsWith(QStringLiteral("[12:00:01] [main/INFO]: second line after 10000 chars")) &&
                  result.data.value(QStringLiteral("nextStartLine")).isNull(),
              "#213 启动器工具：首行 10000 字符时续读能前进到第 2 行");

        // maxChars=1 且首个字符是代理对：不能返回空行、也不能跳过这一行。
        host.logPath = snapshotDir.filePath(QStringLiteral("surrogate.log"));
        {
            QFile file(host.logPath);
            check(file.open(QIODevice::WriteOnly), "启动器工具：写代理对日志夹具");
            // 首个字符是 4 字节 UTF-8（一个代理对），后面还有内容。
            QByteArray bytes = QByteArray::fromHex("F09F9880");  // 一个 4 字节 UTF-8 字符
            bytes += "tail\nsecond\n";
            file.write(bytes);
        }
        result = tools.invoke(callFor(QStringLiteral("logs.readRange"),
                                      QJsonObject{{QStringLiteral("startLine"), 1},
                                                  {QStringLiteral("maxChars"), 1}}));
        check(result.status == AgentToolResult::Status::Ok &&
                  result.data.value(QStringLiteral("truncatedLine")).toBool() &&
                  result.data.value(QStringLiteral("nextStartLine")).toInt() == 1,
              "启动器工具：maxChars=1 遇代理对时停在第 1 行等续页，不跳行",
              QStringLiteral("next=%1 lines=%2")
                  .arg(result.data.value(QStringLiteral("nextStartLine")).toInt())
                  .arg(result.data.value(QStringLiteral("lines")).toArray().size()));
        host.logPath = pagedLogPath;
        result = tools.invoke(callFor(QStringLiteral("logs.readRange"),
                                      QJsonObject{{QStringLiteral("startLine"), 567}}));
        check(result.status == AgentToolResult::Status::Ok &&
                  result.data.value(QStringLiteral("lastLine")).toInt() == 567 &&
                  result.data.value(QStringLiteral("indexComplete")).toBool() &&
                  result.data.value(QStringLiteral("nextStartLine")).isNull(),
              "启动器工具：读到末行后续读行号为空",
              QStringLiteral("last=%1 complete=%2 next=%3 total=%4")
                  .arg(result.data.value(QStringLiteral("lastLine")).toInt())
                  .arg(result.data.value(QStringLiteral("indexComplete")).toBool())
                  .arg(result.data.value(QStringLiteral("nextStartLine")).toInt(-1))
                  .arg(result.data.value(QStringLiteral("totalLines")).toInt()));
        host.logPath = logPath;

        // 崩溃快照：默认最新一份报告。
        result = tools.invoke(callFor(QStringLiteral("diagnostics.crashSnapshot")));
        check(result.status == AgentToolResult::Status::Ok, "启动器工具：crashSnapshot 自动执行",
              result.summary);
        const QJsonObject crash = result.data.value(QStringLiteral("crash")).toObject();
        check(crash.value(QStringLiteral("phase")).toString() == QStringLiteral("mod_initialization"),
              "启动器工具：crashSnapshot 给出崩溃阶段",
              crash.value(QStringLiteral("phase")).toString());
        check(crash.value(QStringLiteral("exception")).toString() ==
                  QStringLiteral("java.lang.RuntimeException"),
              "启动器工具：crashSnapshot 给出顶层异常",
              crash.value(QStringLiteral("exception")).toString());
        bool sawMixinRule = false;
        for (const QJsonValue &value : result.data.value(QStringLiteral("matchedRules")).toArray()) {
            if (value.toString() == QStringLiteral("MIXIN_APPLY_FAILED")) sawMixinRule = true;
        }
        check(sawMixinRule, "启动器工具：crashSnapshot 命中 Mixin 规则");
        const QJsonArray snapshotSuspects = result.data.value(QStringLiteral("suspects")).toArray();
        check(!snapshotSuspects.isEmpty(), "启动器工具：crashSnapshot 给出嫌疑模组");
        const QString environmentLoader = result.data.value(QStringLiteral("environment"))
                                              .toObject()
                                              .value(QStringLiteral("loader"))
                                              .toString();
        check(environmentLoader == QStringLiteral("forge"),
              "启动器工具：crashSnapshot 的环境来自报告", environmentLoader);
        check(result.data.value(QStringLiteral("evidence")).toArray().size() >= 1,
              "启动器工具：crashSnapshot 带证据");
        const QString snapshotText =
            QString::fromUtf8(QJsonDocument(result.data).toJson(QJsonDocument::Compact));
        check(!snapshotText.contains(QStringLiteral("C:\\\\Users")),
              "启动器工具：crashSnapshot 不含本机路径");
        const QString snapshotSignature =
            result.data.value(QStringLiteral("signature")).toString();
        check(!snapshotSignature.isEmpty() && snapshotSignature.startsWith(QStringLiteral("crash:")),
              "启动器工具：crashSnapshot 给出症状键", snapshotSignature);
        check(!result.data.contains(QStringLiteral("priorCases")),
              "启动器工具：病例库关闭时不给历史病例");
        result = tools.invoke(callFor(QStringLiteral("diagnostics.crashSnapshot"),
                                      QJsonObject{{QStringLiteral("reportId"),
                                                   QStringLiteral("nope.txt")}}));
        check(result.status == AgentToolResult::Status::Error,
              "启动器工具：未知 reportId 被拒");

        // 病例库打开：同签名的历史病例按本地排序回来，只有动作标签与结果，没有路径明细。
        AgentSettings::setRepairCasesEnabled(true);
        {
            AgentRepairCase::Store cases;
            AgentRepairCase::Case item;
            item.signature = snapshotSignature;
            item.actions = {QStringLiteral("file:disabled:mods")};
            item.files = {QStringLiteral("mods/example-1.0.jar.disabled")};
            item.outcome = QStringLiteral("verified");
            item.verified = true;
            QString caseProblem;
            check(cases.record(item, &caseProblem), "启动器工具：病例落进沙盒", caseProblem);
        }
        result = tools.invoke(callFor(QStringLiteral("diagnostics.crashSnapshot")));
        const QJsonArray prior = result.data.value(QStringLiteral("priorCases")).toArray();
        check(prior.size() == 1, "启动器工具：同签名的历史病例回来了",
              QString::number(prior.size()));
        const QJsonObject priorCase = prior.isEmpty() ? QJsonObject() : prior.first().toObject();
        check(priorCase.value(QStringLiteral("actions")).toArray().size() == 1 &&
                  priorCase.value(QStringLiteral("successes")).toInt() == 1,
              "启动器工具：历史病例带动作和成功次数");
        const QString priorText =
            QString::fromUtf8(QJsonDocument(priorCase).toJson(QJsonDocument::Compact));
        check(!priorCase.contains(QStringLiteral("files")) &&
                  !priorText.contains(QStringLiteral("example-1.0")),
              "启动器工具：历史病例不带相对路径明细", priorText);
        AgentSettings::setRepairCasesEnabled(false);
        AgentRepairCase::Store().clear(nullptr);

        // 崩溃报告全文：只回分段摘要，原文进 artifact 且已脱敏。
        result = tools.invoke(callFor(QStringLiteral("crash.readFull"),
                                      QJsonObject{{QStringLiteral("reportId"), reportId}}));
        check(result.status == AgentToolResult::Status::Ok, "启动器工具：crash.readFull 自动执行",
              result.summary);
        const QString artifactId = result.data.value(QStringLiteral("artifactId")).toString();
        check(!artifactId.isEmpty(), "启动器工具：crash.readFull 存了 artifact");
        check(!result.data.value(QStringLiteral("segments")).toArray().isEmpty(),
              "启动器工具：crash.readFull 给分段目录");
        check(result.data.value(QStringLiteral("totalLines")).toInt() > 5,
              "启动器工具：crash.readFull 回总行数");
        const QString fullText =
            QString::fromUtf8(QJsonDocument(result.data).toJson(QJsonDocument::Compact));
        check(!fullText.contains(QStringLiteral("C:\\\\Users")),
              "启动器工具：crash.readFull 的输出不含本机路径");
        if (!artifactId.isEmpty()) {
            AgentArtifactStore store;
            QString stored;
            QString storeProblem;
            check(store.readModel(QStringLiteral("session-1"), artifactId, 0, 100000, &stored,
                                  &storeProblem),
                  "启动器工具：crash.readFull 的 artifact 读得回来", storeProblem);
            check(stored.contains(QStringLiteral("MixinApplyError")),
                  "启动器工具：artifact 里有报告原文");
            check(!stored.contains(QStringLiteral("C:\\\\Users")),
                  "启动器工具：artifact 里的本机路径已换掉");
        }
        result = tools.invoke(callFor(QStringLiteral("crash.readFull")));
        check(result.status == AgentToolResult::Status::Error,
              "启动器工具：crash.readFull 必须给 reportId");
        host.crashEntries.clear();
    }

    // ---------- memory.suggest：系统内存经宿主取，建议值按注入的内存量算 ----------
    {
        // 以前这里直接读真机内存，同一个用例换台机器就换一个建议值。改成经宿主取之后，
        // 夹具注入什么就算什么；这个假宿主只覆盖 systemMemory()，其余照旧。
        class MemoryHost final : public AgentLauncherTestHost {
        public:
            SystemMemory::Usage usage{16384, 12288};
            SystemMemory::Usage systemMemory() const override { return usage; }
        };
        MemoryHost memoryHost;
        AgentDiagnosticProjection::InstanceFacts memoryFacts;
        memoryFacts.instanceId = contextFor().instanceId;
        memoryFacts.modCount = 0;
        memoryHost.instances.append(memoryFacts);
        AgentLauncherTools memoryTools(&memoryHost, [](QString *) { return contextFor(); });

        const AgentToolResult suggested =
            memoryTools.invoke(callFor(QStringLiteral("memory.suggest")));
        check(suggested.status == AgentToolResult::Status::Ok,
              "启动器工具：memory.suggest 自动执行", suggested.summary);
        check(suggested.data.value(QStringLiteral("totalMb")).toInteger() == 16384 &&
                  suggested.data.value(QStringLiteral("availableMb")).toInteger() == 12288,
              "启动器工具：memory.suggest 的内存读数来自宿主，不是真机",
              QString::fromUtf8(QJsonDocument(suggested.data).toJson(QJsonDocument::Compact)));
        const int expectedXmx = GlobalJavaSettings::suggestXmxMb(16384, 12288, 0);
        check(suggested.data.value(QStringLiteral("suggestedXmxMb")).toInt() == expectedXmx,
              "启动器工具：memory.suggest 按注入的内存算建议值",
              QStringLiteral("got %1 want %2")
                  .arg(suggested.data.value(QStringLiteral("suggestedXmxMb")).toInt())
                  .arg(expectedXmx));

        // 换一个注入值，建议值跟着变：证明这条路上没有偷偷读真机。
        memoryHost.usage = SystemMemory::Usage{32768, 24576};
        const AgentToolResult bigger =
            memoryTools.invoke(callFor(QStringLiteral("memory.suggest")));
        check(bigger.data.value(QStringLiteral("suggestedXmxMb")).toInt() ==
                  GlobalJavaSettings::suggestXmxMb(32768, 24576, 0) &&
                  bigger.data.value(QStringLiteral("suggestedXmxMb")).toInt() > expectedXmx,
              "启动器工具：宿主内存变了建议值跟着变",
              QStringLiteral("%1 -> %2")
                  .arg(expectedXmx)
                  .arg(bigger.data.value(QStringLiteral("suggestedXmxMb")).toInt()));
    }

    // ---------- resources.search / resources.install（#283 D2-3 / D2-5a）----------
    {
        const AgentToolSpec searchSpec = AgentToolRegistry::find(QStringLiteral("resources.search"));
        const AgentToolSpec installSpec =
            AgentToolRegistry::find(QStringLiteral("resources.install"));
        check(searchSpec.description.contains(QStringLiteral("锁定实例")) &&
                  searchSpec.description.contains(QStringLiteral("不含下载地址")),
              "启动器工具：resources.search 说明写清实例范围与不含下载地址",
              searchSpec.description);
        // #317 工具定义压缩后描述变短，但「装进锁定实例 / 只新增 / 换版本走 mods.installFix /
        // 结果带 backupId」这几条约束仍要写明；审批说明不再写进描述（模型视图不背审批矩阵）。
        check(installSpec.description.contains(QStringLiteral("锁定实例")) &&
                  installSpec.description.contains(QStringLiteral("只新增文件")) &&
                  installSpec.description.contains(QStringLiteral("mods.installFix")) &&
                  installSpec.description.contains(QStringLiteral("backupId")),
              "启动器工具：resources.install 说明写清实例范围、只新增、修复改用 mods.installFix 与 backupId",
              installSpec.description);

        QList<AgentToolResult> delivered;
        tools.setCompletionSink(
            [&delivered](const Agent::ToolCall &, const AgentToolResult &result) {
                delivered.append(result);
            });
        AgentHostResourceHit hit;
        hit.source = QStringLiteral("modrinth");
        hit.projectId = QStringLiteral("sodium");
        hit.title = QStringLiteral("Sodium");
        hit.summary = QStringLiteral("现代渲染优化");
        hit.downloads = 1234;
        hit.installedKnown = true;
        hit.installed = true;
        host.resourceSearchResult = AgentHostResourceSearchResult{};
        host.resourceSearchResult.ok = true;
        host.resourceSearchResult.hits.append(hit);
        host.searchCalls = 0;

        AgentToolResult result = tools.invoke(callFor(
            QStringLiteral("resources.search"),
            QJsonObject{{QStringLiteral("kind"), QStringLiteral("mod")},
                        {QStringLiteral("query"), QStringLiteral("sodium")}}));
        check(result.status == AgentToolResult::Status::Pending,
              "启动器工具：resources.search 先回 Pending（平台查询是异步的）");
        check(delivered.size() == 1 &&
                  delivered.constLast().status == AgentToolResult::Status::ApprovalRequired,
              "启动器工具：resources.search 首次平台查询要确认",
              delivered.isEmpty() ? QString() : delivered.constLast().summary);
        const AgentToolResult searchCard = delivered.constLast();
        check(searchCard.approval.value(QStringLiteral("sessionAllowAvailable")).toBool(),
              "启动器工具：resources.search 卡片给「本会话允许」");
        const QString searchApprovalId =
            searchCard.approval.value(QStringLiteral("approvalId")).toString();
        const AgentToolResult searchAllowed = tools.resolveSessionApproval(searchApprovalId);
        check(searchAllowed.status == AgentToolResult::Status::Ok,
              "启动器工具：resources.search 会话放行后交付结果");
        const QJsonArray searchRows =
            searchAllowed.data.value(QStringLiteral("results")).toArray();
        check(searchRows.size() == 1 &&
                  searchRows.at(0).toObject().value(QStringLiteral("projectId")).toString() ==
                      QStringLiteral("sodium") &&
                  searchRows.at(0).toObject().value(QStringLiteral("installed")).toBool(),
              "启动器工具：resources.search 只回项目号/标题/简介/下载量/已装",
              QString::fromUtf8(QJsonDocument(searchAllowed.data).toJson(QJsonDocument::Compact)));
        const QString searchText = QString::fromUtf8(
            QJsonDocument(searchAllowed.data).toJson(QJsonDocument::Compact));
        check(!searchText.contains(QStringLiteral("http")),
              "启动器工具：resources.search 结果不含地址", searchText);

        delivered.clear();
        result = tools.invoke(callFor(
            QStringLiteral("resources.search"),
            QJsonObject{{QStringLiteral("kind"), QStringLiteral("mod")},
                        {QStringLiteral("query"), QStringLiteral("sodium")}}));
        check(result.status == AgentToolResult::Status::Pending && delivered.size() == 1 &&
                  delivered.constLast().status == AgentToolResult::Status::Ok,
              "启动器工具：resources.search 同一会话同一实例不再询问",
              delivered.isEmpty() ? QString() : delivered.constLast().summary);

        // 不传 source：两源都搜，标题去重、下载量降序，保留来源与 alsoOn。
        {
            AgentHostResourceHit shared = hit;
            shared.source = QStringLiteral("modrinth");
            shared.projectId = QStringLiteral("sodium-mr");
            shared.title = QStringLiteral("Sodium");
            shared.downloads = 200;
            AgentHostResourceHit sameOnCf = shared;
            sameOnCf.source = QStringLiteral("curseforge");
            sameOnCf.projectId = QStringLiteral("999");
            sameOnCf.downloads = 50;
            AgentHostResourceHit cfOnly;
            cfOnly.source = QStringLiteral("curseforge");
            cfOnly.projectId = QStringLiteral("1380105");
            cfOnly.title = QStringLiteral("Duplicationless");
            cfOnly.summary = QStringLiteral("CurseForge only");
            cfOnly.downloads = 30;
            AgentHostResourceSearchResult mr;
            mr.ok = true;
            mr.hits = {shared};
            AgentHostResourceSearchResult cf;
            cf.ok = true;
            cf.hits = {sameOnCf, cfOnly};
            host.resourceSearchBySource.insert(QStringLiteral("modrinth"), mr);
            host.resourceSearchBySource.insert(QStringLiteral("curseforge"), cf);
            host.searchCalls = 0;
            delivered.clear();
            result = tools.invoke(callFor(
                QStringLiteral("resources.search"),
                QJsonObject{{QStringLiteral("kind"), QStringLiteral("mod")},
                            {QStringLiteral("query"), QStringLiteral("sodium")}}));
            check(result.status == AgentToolResult::Status::Pending && delivered.size() == 1 &&
                      delivered.constLast().status == AgentToolResult::Status::Ok,
                  "启动器工具：不传 source 时合并两源搜索", delivered.isEmpty() ? QString() : delivered.constLast().summary);
            const AgentToolResult merged = delivered.constLast();
            const QJsonArray mergedRows = merged.data.value(QStringLiteral("results")).toArray();
            check(host.searchCalls == 2 &&
                      merged.data.value(QStringLiteral("searchedSources")).toArray() ==
                          QJsonArray{QStringLiteral("modrinth"), QStringLiteral("curseforge")},
                  "启动器工具：默认合并源按两源各发一次并列出 searchedSources",
                  QString::number(host.searchCalls));
            check(mergedRows.size() == 2 &&
                      mergedRows.at(0).toObject().value(QStringLiteral("title")).toString() ==
                          QStringLiteral("Sodium") &&
                      mergedRows.at(0).toObject().value(QStringLiteral("source")).toString() ==
                          QStringLiteral("modrinth") &&
                      mergedRows.at(0).toObject().value(QStringLiteral("alsoOn")).toArray() ==
                          QJsonArray{QStringLiteral("curseforge")} &&
                      mergedRows.at(1).toObject().value(QStringLiteral("source")).toString() ==
                          QStringLiteral("curseforge") &&
                      mergedRows.at(1).toObject().value(QStringLiteral("projectId")).toString() ==
                          QStringLiteral("1380105"),
                  "启动器工具：两源合并去重并按下载量排序",
                  QString::fromUtf8(QJsonDocument(mergedRows).toJson(QJsonDocument::Compact)));
            check(!merged.data.contains(QStringLiteral("partial")),
                  "启动器工具：两源都成功时不带 partial");

            // 一个源失败：仍返回另一源结果，带 partial 与 failedSources。
            cf.ok = false;
            cf.error = QStringLiteral("CurseForge 暂时不可用");
            host.resourceSearchBySource.insert(QStringLiteral("curseforge"), cf);
            delivered.clear();
            tools.invoke(callFor(
                QStringLiteral("resources.search"),
                QJsonObject{{QStringLiteral("kind"), QStringLiteral("mod")},
                            {QStringLiteral("query"), QStringLiteral("sodium")}}));
            check(delivered.size() == 1 &&
                      delivered.constLast().status == AgentToolResult::Status::Ok &&
                      delivered.constLast().data.value(QStringLiteral("partial")).toBool() &&
                      delivered.constLast().data.value(QStringLiteral("failedSources")).toArray() ==
                          QJsonArray{QStringLiteral("curseforge")} &&
                      delivered.constLast().data.value(QStringLiteral("results")).toArray().size() == 1 &&
                      delivered.constLast().summary.contains(QStringLiteral("CurseForge 未返回")),
                  "启动器工具：单源失败返回另一源结果并标 partial",
                  delivered.isEmpty() ? QString() : delivered.constLast().summary);

            // 显式 source=curseforge：只搜这一家，行为不变；透出 clientSide / serverSide。
            cf.ok = true;
            cf.hits[0].clientSide = QStringLiteral("required");
            cf.hits[0].serverSide = QStringLiteral("unsupported");
            host.resourceSearchBySource.insert(QStringLiteral("curseforge"), cf);
            host.searchCalls = 0;
            delivered.clear();
            tools.invoke(callFor(
                QStringLiteral("resources.search"),
                QJsonObject{{QStringLiteral("kind"), QStringLiteral("mod")},
                            {QStringLiteral("query"), QStringLiteral("duplicationless")},
                            {QStringLiteral("source"), QStringLiteral("curseforge")}}));
            const QJsonObject firstCfRow =
                delivered.constLast().data.value(QStringLiteral("results")).toArray().first().toObject();
            check(host.searchCalls == 1 &&
                      host.lastSearchRequest.source == QStringLiteral("curseforge") &&
                      delivered.size() == 1 &&
                      delivered.constLast().status == AgentToolResult::Status::Ok &&
                      delivered.constLast().data.value(QStringLiteral("results")).toArray().size() == 2 &&
                      delivered.constLast().data.value(QStringLiteral("searchedSources")).toArray() ==
                          QJsonArray{QStringLiteral("curseforge")} &&
                      firstCfRow.value(QStringLiteral("clientSide")).toString() ==
                          QStringLiteral("required") &&
                      firstCfRow.value(QStringLiteral("serverSide")).toString() ==
                          QStringLiteral("unsupported"),
                  "启动器工具：显式 source 只查询指定平台并透出 clientSide/serverSide");
            host.resourceSearchBySource.clear();
        }

        // 安装：卡片行按类型/版本/前置/大小/来源/已存在排列；不带地址。
        host.resourcePreviewResult = AgentHostResourcePreviewResult{};
        host.resourcePreviewResult.ok = true;
        host.resourcePreviewResult.token = QStringLiteral("plan-1");
        host.resourcePreviewResult.title = QStringLiteral("Sodium");
        host.resourcePreviewResult.versionNumber = QStringLiteral("0.5.8");
        host.resourcePreviewResult.kind = QStringLiteral("mod");
        host.resourcePreviewResult.source = QStringLiteral("modrinth");
        host.resourcePreviewResult.dependencies = {
            {QStringLiteral("Fabric API"), QStringLiteral("0.92.2")},
            {QStringLiteral("Cloth Config"), QStringLiteral("15.0.140")}};
        host.resourcePreviewResult.totalSize = 2048;
        host.resourcePreviewResult.skippedFileCount = 1;
        host.resourceInstallResult = AgentHostResourceInstallResult{};
        host.resourceInstallResult.ok = true;
        host.resourceInstallResult.title = QStringLiteral("Sodium");
        host.resourceInstallResult.versionNumber = QStringLiteral("0.5.8");
        host.resourceInstallResult.backupId = QStringLiteral("backup-res-1");
        host.resourceInstallResult.files = {QStringLiteral("mods/sodium.jar"),
                                            QStringLiteral("mods/fabric-api.jar")};
        host.resourceInstallResult.dependencies = host.resourcePreviewResult.dependencies;
        host.resourceInstallResult.needsRestart = true;
        host.previewCalls = 0;
        host.installCalls = 0;

        delivered.clear();
        result = tools.invoke(callFor(
            QStringLiteral("resources.install"),
            QJsonObject{{QStringLiteral("kind"), QStringLiteral("mod")},
                        {QStringLiteral("projectId"), QStringLiteral("sodium")}}));
        check(result.status == AgentToolResult::Status::Pending && delivered.size() == 1 &&
                  delivered.constLast().status == AgentToolResult::Status::ApprovalRequired,
              "启动器工具：resources.install 出卡前先向宿主预览");
        const AgentToolResult installCard = delivered.constLast();
        const QJsonObject request = installCard.approval;
        check(request.value(QStringLiteral("displayName")).toString() ==
                  QStringLiteral("安装资源") &&
                  request.value(QStringLiteral("approveText")).toString() ==
                      QStringLiteral("安装") &&
                  request.value(QStringLiteral("denyText")).toString() == QStringLiteral("取消"),
              "启动器工具：安装卡显示名与按钮是定稿句");
        check(request.value(QStringLiteral("backupHint")).toString() ==
                  QStringLiteral("只新增文件，不覆盖已有文件；安装后可撤销。"),
              "启动器工具：安装卡底注是定稿句");
        check(request.value(QStringLiteral("summary")).toString() ==
                  QStringLiteral("将「Sodium」0.5.8 安装到「我的整合包」。"),
              "启动器工具：安装卡摘要是定稿句",
              request.value(QStringLiteral("summary")).toString());
        const QJsonArray rows = request.value(QStringLiteral("rows")).toArray();
        QStringList keys;
        for (const QJsonValue &value : rows) {
            keys.append(value.toObject().value(QStringLiteral("key")).toString());
        }
        check(keys == QStringList({QStringLiteral("kind"), QStringLiteral("version"),
                                   QStringLiteral("dependencies"), QStringLiteral("size"),
                                   QStringLiteral("source"), QStringLiteral("existing")}),
              "启动器工具：安装卡行的顺序是类型/版本/前置/大小/来源/已存在",
              keys.join(','));
        check(rows.at(2).toObject().value(QStringLiteral("value")).toString() ==
                  QStringLiteral("Fabric API 0.92.2、Cloth Config 15.0.140"),
              "启动器工具：前置行逐个写名称与版本号",
              rows.at(2).toObject().value(QStringLiteral("value")).toString());
        check(request.value(QStringLiteral("preview")).toString().contains(
                  QStringLiteral("下载大小｜")) &&
                  request.value(QStringLiteral("preview")).toString().contains(
                      QStringLiteral("已存在｜1 个同名文件，不重复下载")),
              "启动器工具：现有卡片靠 preview 显示「标签｜值」",
              request.value(QStringLiteral("preview")).toString());
        const QString cardText =
            QString::fromUtf8(QJsonDocument(request).toJson(QJsonDocument::Compact));
        check(!cardText.contains(QStringLiteral("http")),
              "启动器工具：审批请求里没有下载地址", cardText);

        delivered.clear();
        const AgentToolResult installing =
            tools.resolveApproval(installCard.approval.value(QStringLiteral("approvalId")).toString(),
                                  true);
        check(installing.status == AgentToolResult::Status::Pending &&
                  host.installCalls == 1 &&
                  host.lastInstallToken == QStringLiteral("plan-1") &&
                  delivered.size() == 1,
              "启动器工具：批准后按同一个 token 让宿主开始下载");
        const AgentToolResult installed = delivered.constLast();
        check(installed.status == AgentToolResult::Status::Ok &&
                  installed.summary ==
                      QStringLiteral("已安装「Sodium」0.5.8 及 2 个前置，共 2 个文件。可在实例设置"
                                     "「备份与操作」页的「从快照恢复…」中撤销，也可以让智能体撤销"
                                     "这次安装。重新启动游戏后生效。"),
              "启动器工具：安装成功的结果行是定稿句",
              installed.summary);
        check(installed.data.value(QStringLiteral("backupId")).toString() ==
                  QStringLiteral("backup-res-1") &&
                  installed.data.value(QStringLiteral("files")).toArray().size() == 2 &&
                  installed.data.value(QStringLiteral("dependencies")).toArray().size() == 2,
              "启动器工具：安装结果带 backupId / files / dependencies");
        const QString installedText =
            QString::fromUtf8(QJsonDocument(installed.data).toJson(QJsonDocument::Compact));
        check(!installedText.contains(QStringLiteral("http")),
              "启动器工具：给模型的结果里没有下载地址", installedText);

        // 无前置：卡片上没有「前置」行。
        host.resourcePreviewResult.dependencies.clear();
        delivered.clear();
        result = tools.invoke(callFor(
            QStringLiteral("resources.install"),
            QJsonObject{{QStringLiteral("kind"), QStringLiteral("mod")},
                        {QStringLiteral("projectId"), QStringLiteral("sodium")}}));
        const QJsonArray noDependencyRows =
            delivered.constLast().approval.value(QStringLiteral("rows")).toArray();
        bool hasDependencyRow = false;
        for (const QJsonValue &value : noDependencyRows) {
            if (value.toObject().value(QStringLiteral("key")).toString() ==
                QStringLiteral("dependencies")) {
                hasDependencyRow = true;
            }
        }
        check(!hasDependencyRow, "启动器工具：没有前置时不出「前置」行");
        tools.cancelPending();

        // 参数校验：非法参数在工具层拒绝，宿主一次不被调用。
        host.previewCalls = 0;
        const QList<QJsonObject> invalidInstallArgs{
            {{QStringLiteral("kind"), QStringLiteral("mod")},
             {QStringLiteral("projectId"), QStringLiteral("sodium")},
             {QStringLiteral("query"), QStringLiteral("sodium")}},
            {{QStringLiteral("kind"), QStringLiteral("modpack")},
             {QStringLiteral("projectId"), QStringLiteral("sodium")}},
            {{QStringLiteral("kind"), QStringLiteral("mod")},
             {QStringLiteral("projectId"), QStringLiteral("sodium")},
             {QStringLiteral("limit"), 11}}};
        for (const QJsonObject &arguments : invalidInstallArgs) {
            result = tools.invoke(callFor(QStringLiteral("resources.install"), arguments));
            check(result.status == AgentToolResult::Status::Error &&
                      result.data.value(QStringLiteral("errorCode")).toString() ==
                          QStringLiteral("invalid_arguments"),
                  "启动器工具：resources.install 非法参数被工具层拒绝",
                  QString::fromUtf8(QJsonDocument(arguments).toJson(QJsonDocument::Compact)));
        }
        check(host.previewCalls == 0, "启动器工具：非法参数没有调宿主");

        // 无锁定实例：宿主回 no_instance，工具把码原样交回模型。
        host.resourcePreviewResult = AgentHostResourcePreviewResult{};
        host.resourcePreviewResult.errorCode = QStringLiteral("no_instance");
        host.resourcePreviewResult.error = QStringLiteral("请先在对话中选择实例。");
        delivered.clear();
        result = tools.invoke(callFor(
            QStringLiteral("resources.install"),
            QJsonObject{{QStringLiteral("kind"), QStringLiteral("mod")},
                        {QStringLiteral("projectId"), QStringLiteral("sodium")}}));
        check(delivered.size() == 1 &&
                  delivered.constLast().data.value(QStringLiteral("errorCode")).toString() ==
                      QStringLiteral("no_instance") &&
                  delivered.constLast().summary == QStringLiteral("请先在对话中选择实例。"),
              "启动器工具：没有锁定实例回 no_instance",
              delivered.isEmpty() ? QString() : delivered.constLast().summary);

        // 拒绝：宿主的 plan 丢掉；同一个 token 再用不认。
        host.resourcePreviewResult = AgentHostResourcePreviewResult{};
        host.resourcePreviewResult.ok = true;
        host.resourcePreviewResult.token = QStringLiteral("plan-deny");
        host.resourcePreviewResult.title = QStringLiteral("Sodium");
        host.resourcePreviewResult.versionNumber = QStringLiteral("0.5.8");
        host.resourcePreviewResult.kind = QStringLiteral("mod");
        host.resourcePreviewResult.source = QStringLiteral("modrinth");
        host.discardedResourceTokens.clear();
        delivered.clear();
        result = tools.invoke(callFor(
            QStringLiteral("resources.install"),
            QJsonObject{{QStringLiteral("kind"), QStringLiteral("mod")},
                        {QStringLiteral("projectId"), QStringLiteral("sodium")}}));
        const AgentToolResult denyCard = delivered.constLast();
        tools.resolveApproval(
            denyCard.approval.value(QStringLiteral("approvalId")).toString(), false);
        check(host.discardedResourceTokens.contains(QStringLiteral("plan-deny")),
              "启动器工具：拒绝后把宿主里的 plan 丢掉");
        QString denyProblem;
        QString denyCode;
        check(!host.installResource(QStringLiteral("session-1"), QStringLiteral("plan-deny"),
                                    {}, &denyProblem, &denyCode),
              "启动器工具：丢掉之后同一个 token 不再可用");

        // 撤销备份：真的 AgentBackups、临时数据目录。
        const QString previousGameDir = AppPaths::minecraftDir();
        QTemporaryDir backupFixture;
        AppPaths::setMinecraftDir(backupFixture.path());
        QString resourceBackupId;
        QString backupProblem;
        const QStringList added{QStringLiteral("mods/sodium.jar"),
                                QStringLiteral("mods/fabric-api.jar")};
        const QHash<QString, QString> addedHashes{
            {QStringLiteral("mods/sodium.jar"), BackupFiles::sha1Of(QByteArray("sodium"))},
            {QStringLiteral("mods/fabric-api.jar"),
             BackupFiles::sha1Of(QByteArray("fabric-api"))}};
        check(AgentBackups::writeResourceInstall(QStringLiteral("inst-res"),
                                                 QStringLiteral("session-1"),
                                                 QStringLiteral("我的会话"),
                                                 QStringLiteral("Sodium"), added, addedHashes,
                                                 &resourceBackupId, &backupProblem),
              "启动器工具：安装后写一份撤销备份", backupProblem);
        const QList<AgentBackups::Item> items =
            AgentBackups::list(QStringLiteral("inst-res"), nullptr);
        bool foundResourceBackup = false;
        for (const AgentBackups::Item &item : items) {
            if (item.backupId != resourceBackupId) continue;
            foundResourceBackup =
                item.trigger == AgentBackups::kTriggerResourceInstall &&
                item.paths.isEmpty() && item.added == added &&
                item.addedHashes == addedHashes && item.title == QStringLiteral("Sodium");
        }
        check(foundResourceBackup,
              "启动器工具：撤销备份 trigger=resources.install，added 与 addedHashes 对得上");
        AppPaths::setMinecraftDir(previousGameDir);
    }

    // ---------- resources.install 的失败、取消与撤销（#283 D2-3 R5）----------
    {
        QList<AgentToolResult> delivered;
        tools.setCompletionSink(
            [&delivered](const Agent::ToolCall &, const AgentToolResult &result) {
                delivered.append(result);
            });
        const auto installWithCard = [&](const QString &token,
                                         const AgentHostResourceInstallResult &install) {
            host.resourcePreviewResult = AgentHostResourcePreviewResult{};
            host.resourcePreviewResult.ok = true;
            host.resourcePreviewResult.token = token;
            host.resourcePreviewResult.title = QStringLiteral("Sodium");
            host.resourcePreviewResult.versionNumber = QStringLiteral("0.5.8");
            host.resourcePreviewResult.kind = QStringLiteral("mod");
            host.resourcePreviewResult.source = QStringLiteral("modrinth");
            host.resourceInstallResult = install;
            delivered.clear();
            tools.invoke(callFor(QStringLiteral("resources.install"),
                                 QJsonObject{{QStringLiteral("kind"), QStringLiteral("mod")},
                                             {QStringLiteral("projectId"),
                                              QStringLiteral("sodium")}}));
            const AgentToolResult card = delivered.constLast();
            tools.resolveApproval(
                card.approval.value(QStringLiteral("approvalId")).toString(), true);
            return delivered.constLast();
        };

        // 撤销备份写失败：文件留着、不回滚，整句列出装进去的文件。
        AgentHostResourceInstallResult backupFailed;
        backupFailed.ok = true;
        backupFailed.title = QStringLiteral("Sodium");
        backupFailed.versionNumber = QStringLiteral("0.5.8");
        backupFailed.backupError = QStringLiteral("磁盘已满");
        backupFailed.files = {QStringLiteral("mods/a.jar"), QStringLiteral("mods/b.jar")};
        const AgentToolResult backupResult =
            installWithCard(QStringLiteral("plan-backup"), backupFailed);
        check(backupResult.status == AgentToolResult::Status::Ok &&
                  backupResult.summary ==
                      QStringLiteral("已安装「Sodium」0.5.8，但未能记录撤销信息（磁盘已满）。"
                                     "如需移除，请手动删除：mods/a.jar、mods/b.jar"),
              "★ 启动器工具：撤销备份写失败时整句如实回报", backupResult.summary);

        // 用户取消。
        AgentHostResourceInstallResult cancelled;
        cancelled.cancelled = true;
        const AgentToolResult cancelResult =
            installWithCard(QStringLiteral("plan-cancel"), cancelled);
        check(cancelResult.status == AgentToolResult::Status::Error &&
                  cancelResult.summary == QStringLiteral("安装已取消。"),
              "★ 启动器工具：取消后结果行是「安装已取消。」", cancelResult.summary);

        // 下载失败：错误句后接「未留下任何文件。」。
        AgentHostResourceInstallResult downloadFailed;
        downloadFailed.error = QStringLiteral("文件下载失败：xxx。");
        const AgentToolResult failedResult =
            installWithCard(QStringLiteral("plan-fail"), downloadFailed);
        check(failedResult.status == AgentToolResult::Status::Error &&
                  failedResult.summary == QStringLiteral("文件下载失败：xxx。未留下任何文件。"),
              "★ 启动器工具：下载失败时接「未留下任何文件。」", failedResult.summary);

        // 同项目已装：直接回模型，带盘上那一份的文件名，不出卡。
        host.resourcePreviewResult = AgentHostResourcePreviewResult{};
        host.resourcePreviewResult.errorCode = QStringLiteral("already_installed");
        host.resourcePreviewResult.error = QStringLiteral("这个项目已经装过了。");
        host.resourcePreviewResult.installedFile = QStringLiteral("mods/sodium-0.5.8.jar");
        host.installCalls = 0;
        delivered.clear();
        tools.invoke(callFor(QStringLiteral("resources.install"),
                             QJsonObject{{QStringLiteral("kind"), QStringLiteral("mod")},
                                         {QStringLiteral("projectId"), QStringLiteral("sodium")}}));
        check(delivered.size() == 1 &&
                  delivered.constLast().status == AgentToolResult::Status::Error &&
                  delivered.constLast().data.value(QStringLiteral("errorCode")).toString() ==
                      QStringLiteral("already_installed") &&
                  delivered.constLast().data.value(QStringLiteral("installedFile")).toString() ==
                      QStringLiteral("mods/sodium-0.5.8.jar") &&
                  host.installCalls == 0,
              "★ 启动器工具：同项目已装回 already_installed 与 installedFile，不出卡也没开始下载",
              delivered.isEmpty() ? QString()
                                  : QString::fromUtf8(QJsonDocument(delivered.constLast().data)
                                                          .toJson(QJsonDocument::Compact)));

        // 无界面依赖检查无法确认：失败结果带 reason / suggestion / unverified。
        host.resourcePreviewResult = AgentHostResourcePreviewResult{};
        host.resourcePreviewResult.errorCode = QStringLiteral("dependency_unverified");
        host.resourcePreviewResult.error = QStringLiteral("无法确认实例中已安装的模组是否包含前置：dep-1。");
        host.resourcePreviewResult.suggestion =
            QStringLiteral("可用 installDependencies=false 只装本体，或先在实例文件页核对已安装模组。");
        host.resourcePreviewResult.unverified = QStringList{QStringLiteral("dep-1")};
        delivered.clear();
        tools.invoke(callFor(QStringLiteral("resources.install"),
                             QJsonObject{{QStringLiteral("kind"), QStringLiteral("mod")},
                                         {QStringLiteral("projectId"), QStringLiteral("sodium")}}));
        check(delivered.size() == 1 &&
                  delivered.constLast().status == AgentToolResult::Status::Error &&
                  delivered.constLast().data.value(QStringLiteral("errorCode")).toString() ==
                      QStringLiteral("dependency_unverified") &&
                  !delivered.constLast().data.value(QStringLiteral("reason")).toString().isEmpty() &&
                  delivered.constLast().data.value(QStringLiteral("suggestion")).toString() ==
                      host.resourcePreviewResult.suggestion &&
                  delivered.constLast().data.value(QStringLiteral("unverified")).toArray() ==
                      QJsonArray{QStringLiteral("dep-1")},
              "★ 启动器工具：dependency_unverified 带 reason/suggestion/unverified",
              delivered.isEmpty() ? QString()
                                  : QString::fromUtf8(QJsonDocument(delivered.constLast().data)
                                                          .toJson(QJsonDocument::Compact)));

        // 卡片还挂着时会话结束：宿主里的 plan 一并丢掉。
        host.resourcePreviewResult = AgentHostResourcePreviewResult{};
        host.resourcePreviewResult.ok = true;
        host.resourcePreviewResult.token = QStringLiteral("plan-pending");
        host.resourcePreviewResult.title = QStringLiteral("Sodium");
        host.resourcePreviewResult.versionNumber = QStringLiteral("0.5.8");
        host.resourcePreviewResult.kind = QStringLiteral("mod");
        host.resourcePreviewResult.source = QStringLiteral("modrinth");
        host.discardedResourceTokens.clear();
        delivered.clear();
        tools.invoke(callFor(QStringLiteral("resources.install"),
                             QJsonObject{{QStringLiteral("kind"), QStringLiteral("mod")},
                                         {QStringLiteral("projectId"), QStringLiteral("sodium")}}));
        check(delivered.constLast().status == AgentToolResult::Status::ApprovalRequired,
              "★ 启动器工具：卡片挂着时还没有开始下载", delivered.constLast().summary);
        tools.cancelPending();
        check(host.discardedResourceTokens.contains(QStringLiteral("plan-pending")),
              "★ 启动器工具：出卡后 cancelPending 把宿主里的 plan 丢掉");

        // 真文件撤销：临时游戏目录里放两个装进去的文件，撤销后两个都不在。
        const QString previousGameDir = AppPaths::minecraftDir();
        QTemporaryDir restoreFixture;
        AppPaths::setMinecraftDir(restoreFixture.path());
        const QString restoreInstance = QStringLiteral("inst-restore");
        const QString restoreDir = AppPaths::versionDir(restoreInstance);
        QDir().mkpath(restoreDir + QStringLiteral("/mods"));
        const QHash<QString, QString> restoreHashes{
            {QStringLiteral("mods/sodium.jar"), BackupFiles::sha1Of(QByteArray("sodium"))},
            {QStringLiteral("mods/fabric-api.jar"),
             BackupFiles::sha1Of(QByteArray("fabric-api"))}};
        QFile sodiumFile(restoreDir + QStringLiteral("/mods/sodium.jar"));
        check(sodiumFile.open(QIODevice::WriteOnly) && sodiumFile.write("sodium") == 6,
              "★ 造一个装进去的文件", sodiumFile.fileName());
        sodiumFile.close();
        QFile fabricFile(restoreDir + QStringLiteral("/mods/fabric-api.jar"));
        check(fabricFile.open(QIODevice::WriteOnly) && fabricFile.write("fabric-api") == 10,
              "★ 造第二个装进去的文件", fabricFile.fileName());
        fabricFile.close();
        QString restoreBackupId;
        QString restoreProblem;
        const QStringList restoreAdded{QStringLiteral("mods/sodium.jar"),
                                       QStringLiteral("mods/fabric-api.jar")};
        check(AgentBackups::writeResourceInstall(
                  restoreInstance, QStringLiteral("session-1"), QStringLiteral("我的会话"),
                  QStringLiteral("Sodium"), restoreAdded, restoreHashes, &restoreBackupId,
                  &restoreProblem),
              "★ 启动器工具：真目录里写得出撤销备份", restoreProblem);
        AgentBackups::Item restoreItem;
        for (const AgentBackups::Item &candidate : AgentBackups::list(restoreInstance, nullptr)) {
            if (candidate.backupId == restoreBackupId) restoreItem = candidate;
        }
        BackupFiles::Manifest safety;
        safety.root = QStringLiteral("files");
        safety.label = restoreInstance;
        safety.sourceInstanceId = restoreInstance;
        const BackupFiles::RestoreResult undone = BackupFiles::restoreFiles(
            restoreDir, {}, safety, restoreItem.added, restoreItem.addedHashes);
        check(undone.ok &&
                  !QFileInfo::exists(restoreDir + QStringLiteral("/mods/sodium.jar")) &&
                  !QFileInfo::exists(restoreDir + QStringLiteral("/mods/fabric-api.jar")) &&
                  undone.keptModified.isEmpty(),
              "★★ 启动器工具：装完没改过的文件按撤销备份真删掉", undone.problem);
        AppPaths::setMinecraftDir(previousGameDir);
    }

    // ---------- schema / 未知参数 ----------
    result = tools.invoke(callFor(QStringLiteral("diagnostics.startup"),
                                  QJsonObject{{QStringLiteral("instanceId"), QStringLiteral("other")}}));
    check(result.status == AgentToolResult::Status::Error,
          "启动器工具：模型传入 instanceId 被拒（只认会话锁定）");
    result = tools.invoke(callFor(QStringLiteral("no.such.tool")));
    check(result.status == AgentToolResult::Status::Error, "启动器工具：未知工具被拒");

    // ---------- resources.install 不直写原实例（#299）----------
    {
        // 实例 id 用一个没人用过的：同一次运行里别的用例可能给「1.20.1-Fabric」留了事务记录。
        const auto contextFor299 = [] {
            AgentToolContext context = contextFor();
            context.instanceId = QStringLiteral("inst-299");
            return context;
        };
        const QJsonObject installArgs{{QStringLiteral("kind"), QStringLiteral("mod")},
                                     {QStringLiteral("projectId"), QStringLiteral("sodium")}};
        host.resourcePreviewResult = AgentHostResourcePreviewResult{};
        host.resourcePreviewResult.ok = true;
        host.resourcePreviewResult.token = QStringLiteral("plan-299");
        host.resourcePreviewResult.title = QStringLiteral("Sodium");
        host.resourcePreviewResult.versionNumber = QStringLiteral("0.5.8");
        host.resourcePreviewResult.kind = QStringLiteral("mod");
        host.resourcePreviewResult.source = QStringLiteral("modrinth");
        host.resourceInstallResult = AgentHostResourceInstallResult{};
        host.resourceInstallResult.ok = true;
        host.resourceInstallResult.files = {QStringLiteral("mods/sodium.jar")};
        host.discardedResourceTokens.clear();
        // 没有活动事务：照常出卡；事务在出卡之后才开，批准时再拦一次。
        QList<AgentToolResult> delivered;
        AgentLauncherTools mainTools(&host, [contextFor299](QString *) { return contextFor299(); });
        mainTools.setCompletionSink(
            [&delivered](const Agent::ToolCall &, const AgentToolResult &result) {
                delivered.append(result);
            });
        mainTools.invoke(callFor(QStringLiteral("resources.install"), installArgs));
        const AgentToolResult card = delivered.constLast();
        check(card.status == AgentToolResult::Status::ApprovalRequired,
              "★ resources.install：主入口、没有事务时照常出卡", card.summary);

        AgentRepairTransactionStore transactions;
        AgentRepairTransactionRecord record;
        record.id = AgentRepairTransactionStore::newId();
        record.instanceId = QStringLiteral("inst-299");
        record.workspaceId = QStringLiteral("ws-299");
        record.state = QStringLiteral("ready");
        record.scopes = {QStringLiteral("mods")};
        QString problem;
        check(transactions.create(record, &problem), "★ resources.install：造一条活动事务",
              problem);

        const int installBefore = host.installCalls;
        const AgentToolResult blockedAtApproval = mainTools.resolveApproval(
            card.approval.value(QStringLiteral("approvalId")).toString(), true);
        check(blockedAtApproval.status == AgentToolResult::Status::Error &&
                  blockedAtApproval.data.value(QStringLiteral("errorCode")).toString() ==
                      QStringLiteral("transaction_conflict") &&
                  host.installCalls == installBefore &&
                  host.discardedResourceTokens.contains(QStringLiteral("plan-299")),
              "★ resources.install：出卡后事务开起来了，批准时拒绝且丢掉 plan",
              blockedAtApproval.summary);

        // (3) 事务开着时再发起：出卡前就拒。
        const int previewAtCall = host.previewCalls;
        const AgentToolResult blocked =
            mainTools.invoke(callFor(QStringLiteral("resources.install"), installArgs));
        check(blocked.status == AgentToolResult::Status::Error &&
                  blocked.data.value(QStringLiteral("errorCode")).toString() ==
                      QStringLiteral("transaction_conflict") &&
                  blocked.summary.contains(record.id) &&
                  blocked.summary.contains(QStringLiteral("mods.installFix")) &&
                  host.previewCalls == previewAtCall,
              "★ resources.install：修复事务进行中出卡前就回 transaction_conflict",
              blocked.summary);

        check(transactions.updateState(record.id, QStringLiteral("rolled_back"), QString(),
                                       &problem),
              "★ resources.install：收尾事务夹具", problem);

        // 宿主那边用的码是 `transaction_active`：交给模型的必须是标准码，否则会被归成 unknown 封口。
        // 这里换一个没有事务的实例，让工具层的前置闸放行、走到宿主。
        host.previewStarts = false;
        host.previewProblem = QStringLiteral("此实例正在修复，安装请在修复结束后进行；"
                                             "修复中补装模组请用 mods.installFix。");
        host.resourceErrorCode = QStringLiteral("transaction_active");
        QList<AgentToolResult> mapped;
        AgentLauncherTools mappedTools(&host, [](QString *) {
            AgentToolContext context = contextFor();
            context.instanceId = QStringLiteral("inst-299-map");
            return context;
        });
        mappedTools.setCompletionSink(
            [&mapped](const Agent::ToolCall &, const AgentToolResult &result) {
                mapped.append(result);
            });
        const AgentToolResult mappedResult =
            mappedTools.invoke(callFor(QStringLiteral("resources.install"), installArgs));
        check(mappedResult.status == AgentToolResult::Status::Error &&
                  mappedResult.data.value(QStringLiteral("errorCode")).toString() ==
                      QStringLiteral("transaction_conflict"),
              "★ resources.install：宿主回 transaction_active 时对模型统一成 transaction_conflict",
              mappedResult.data.value(QStringLiteral("errorCode")).toString() +
                  QLatin1Char(' ') + mappedResult.summary);
        host.previewStarts = true;
        host.resourceErrorCode.clear();
        host.previewProblem.clear();
    }

    // ---------- P1：会话级工具豁免实例锁、正常诊断返回 Ok、logs.search contextLines ----------
    {
        // 1. 有 sessionId 但无实例锁：会话级工具全部成功，实例级工具仍被拒；无 sessionId 均被拒。
        AgentLauncherTools unlockedSessionTools(&host, [](QString *problem) {
            if (problem != nullptr) *problem = QStringLiteral("NeedsInstanceLock");
            AgentToolContext context;
            context.sessionId = QStringLiteral("s-p1-unlocked");
            return context;
        });
        for (const QString &tool : {QStringLiteral("instance.list"),
                                    QStringLiteral("settings.get"),
                                    QStringLiteral("java.list"),
                                    QStringLiteral("memory.suggest"),
                                    QStringLiteral("backup.list")}) {
            const AgentToolResult res = unlockedSessionTools.invoke(callFor(tool));
            check(res.status == AgentToolResult::Status::Ok,
                  "P1：无实例锁但有会话时，会话级工具仍可正常执行",
                  tool + QLatin1Char(' ') + res.summary);
        }
        check(unlockedSessionTools.invoke(callFor(QStringLiteral("instance.context"))).status ==
                  AgentToolResult::Status::Error &&
                  unlockedSessionTools.invoke(callFor(QStringLiteral("mods.list"))).status ==
                      AgentToolResult::Status::Error,
              "P1：无实例锁时实例级工具仍被拒");
        AgentLauncherTools emptySessionTools(&host, [](QString *problem) {
            if (problem != nullptr) *problem = QStringLiteral("NeedsInstanceLock");
            return AgentToolContext{};
        });
        check(emptySessionTools.invoke(callFor(QStringLiteral("instance.list"))).status ==
                  AgentToolResult::Status::Error,
              "P1：sessionId 为空时 instance.list 仍被拒");

        // 2. 启动诊断 0 问题 0 提醒返回 Ok + abnormal=false + 证据。
        AgentLauncherTestHost cleanHost = host;
        cleanHost.startupReport = StartupDiagnosis::Report{};
        AgentLauncherTools cleanTools(&cleanHost, [](QString *) { return contextFor(); });
        const AgentToolResult cleanStartup =
            cleanTools.invoke(callFor(QStringLiteral("diagnostics.startup")));
        check(cleanStartup.status == AgentToolResult::Status::Ok &&
                  cleanStartup.data.contains(QStringLiteral("abnormal")) &&
                  !cleanStartup.data.value(QStringLiteral("abnormal")).toBool() &&
                  !cleanStartup.data.value(QStringLiteral("evidence")).toArray().isEmpty(),
              "P1：diagnostics.startup 无问题时返回 Ok 与 abnormal=false",
              cleanStartup.summary);

        // 3. 崩溃诊断在正常退出时返回 Ok + abnormal=false + crashDetected=false + 证据。
        cleanHost.exitFacts = GameExitDiagnosis::Facts{};
        const AgentToolResult cleanCrash =
            cleanTools.invoke(callFor(QStringLiteral("diagnostics.crash")));
        check(cleanCrash.status == AgentToolResult::Status::Ok &&
                  !cleanCrash.data.value(QStringLiteral("abnormal")).toBool() &&
                  !cleanCrash.data.value(QStringLiteral("crashDetected")).toBool() &&
                  !cleanCrash.data.value(QStringLiteral("evidence")).toArray().isEmpty(),
              "P1：diagnostics.crash 正常退出时返回 Ok 与 crashDetected=false",
              cleanCrash.summary);

        // 4. logs.search 直接传 contextLines 别名可成功调用。
        const AgentToolResult searchAlias = tools.invoke(callFor(
            QStringLiteral("logs.search"),
            QJsonObject{{QStringLiteral("query"), QStringLiteral("INFO")},
                        {QStringLiteral("contextLines"), 2}}));
        check(searchAlias.status == AgentToolResult::Status::Ok,
              "P1：logs.search 直接传 contextLines 别名可正常执行", searchAlias.summary);
    }
}
