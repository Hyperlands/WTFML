/**
 * @file AgentModTests.cpp
 * @brief S5.4：本地声明解析、兼容性判定、模组工具的审批/异步交付/失败不改工作区。
 */

#include "Support.hpp"
#include "fakejar.hpp"

#include "agent/AgentApprovalPolicy.hpp"
#include "agent/AgentArtifactStore.hpp"
#include "agent/AgentLauncherHost.hpp"
#include "agent/AgentModCompat.hpp"
#include "agent/AgentModHost.hpp"
#include "agent/AgentModToolEngine.hpp"
#include "agent/AgentRepairTransaction.hpp"
#include "agent/AgentToolError.hpp"
#include "agent/AgentWorkspaceStore.hpp"
#include "agent/AgentTool.hpp"
#include "operations/ModDeclarations.hpp"
#include "operations/ModVersionDeclaration.hpp"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QElapsedTimer>
#include <QEvent>
#include <QEventLoop>
#include <QFile>
#include <QHash>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QThread>

#ifdef Q_OS_WIN
#include <windows.h>
#endif

namespace {

Agent::ToolCall callFor(const QString &name, const QJsonObject &arguments = {}) {
    Agent::ToolCall call;
    call.id = QStringLiteral("call-mod");
    call.name = name;
    call.arguments = arguments;
    return call;
}

void writeFile(const QString &path, const QByteArray &bytes) {
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile file(path);
    if (file.open(QIODevice::WriteOnly)) file.write(bytes);
}

QString sha1Of(const QByteArray &bytes) {
    return QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha1).toHex());
}

/// 一个 PowerShell 进程造出“带嵌套 JAR 的外层包”：内层包在内存里拼好再写进外层条目。
///
/// 逐个起进程（`makeFakeJar` 调 24 次）会把这条用例拖到几十秒，所以自己拼一个脚本。
bool makeNestedFakeJar(const QString &jarPath, const QString &outerDeclaration,
                       const QStringList &innerEntries, const QStringList &innerDeclarations) {
    if (innerEntries.size() != innerDeclarations.size()) return false;
    QString quotedNames;
    QString quotedJson;
    for (int index = 0; index < innerEntries.size(); ++index) {
        if (index > 0) {
            quotedNames += QLatin1Char(',');
            quotedJson += QLatin1Char(',');
        }
        quotedNames += QLatin1Char('\'') + innerEntries.at(index) + QLatin1Char('\'');
        quotedJson += QLatin1Char('\'') + innerDeclarations.at(index) + QLatin1Char('\'');
    }
    const QString scriptText = QStringLiteral(R"PS($ErrorActionPreference='Stop'
Add-Type -AssemblyName System.IO.Compression
Add-Type -AssemblyName System.IO.Compression.FileSystem
[IO.File]::Delete('%1')
$outer=[IO.Compression.ZipFile]::Open('%1','Create')
$innerNames=@(%2)
$innerJsons=@(%3)
for($i=0;$i -lt $innerNames.Count;$i++){
 $ms=[IO.MemoryStream]::new()
 $z=[IO.Compression.ZipArchive]::new($ms,[IO.Compression.ZipArchiveMode]::Create,$true)
 $e=$z.CreateEntry('fabric.mod.json'); $s=$e.Open()
 $b=[Text.Encoding]::UTF8.GetBytes($innerJsons[$i]); $s.Write($b,0,$b.Length); $s.Close()
 $z.Dispose(); $data=$ms.ToArray(); $ms.Dispose()
 $entry=$outer.CreateEntry($innerNames[$i]); $stream=$entry.Open()
 $stream.Write($data,0,$data.Length); $stream.Close()
}
$decl=[Text.Encoding]::UTF8.GetBytes('%4')
$entry=$outer.CreateEntry('fabric.mod.json'); $stream=$entry.Open()
$stream.Write($decl,0,$decl.Length); $stream.Close()
$outer.Dispose()
)PS")
                                  .arg(psQuote(QDir::toNativeSeparators(jarPath)), quotedNames,
                                       quotedJson, outerDeclaration);
    QTemporaryDir scriptDir;
    if (!scriptDir.isValid()) return false;
    const QString scriptPath = scriptDir.filePath(QStringLiteral("mk-nested.ps1"));
    QFile script(scriptPath);
    if (!script.open(QIODevice::WriteOnly | QIODevice::Text)) return false;
    script.write(scriptText.toUtf8());
    script.close();
    QDir().mkpath(QFileInfo(jarPath).absolutePath());
    QProcess process;
    process.start(QStringLiteral("powershell"),
                  {QStringLiteral("-NoProfile"), QStringLiteral("-NonInteractive"),
                   QStringLiteral("-ExecutionPolicy"), QStringLiteral("Bypass"),
                   QStringLiteral("-File"), QDir::toNativeSeparators(scriptPath)});
    if (!process.waitForFinished(120000)) {
        process.kill();
        return false;
    }
    return process.exitStatus() == QProcess::NormalExit && process.exitCode() == 0 &&
           QFile::exists(jarPath);
}

/// 一个 PowerShell 进程造出**两层嵌套**的包：外层声明 `mid.jar`，`mid.jar` 自己再声明 `deep.jar`。
/// 深度 2 那条路以前把更深一层的条目排进队列、随后把上一层 `ZipArchive` Dispose 掉，
/// 于是更深一层永远读不出来（异常被吞掉）—— 嵌套提供表停在第一层。
bool makeDeepNestedFakeJar(const QString &jarPath) {
    const QString scriptText = QStringLiteral(R"PS($ErrorActionPreference='Stop'
Add-Type -AssemblyName System.IO.Compression
Add-Type -AssemblyName System.IO.Compression.FileSystem
[IO.File]::Delete('%1')
function New-ZipBytes([string]$decl,[string]$entryName,[byte[]]$payload){
 $ms=[IO.MemoryStream]::new()
 $z=[IO.Compression.ZipArchive]::new($ms,[IO.Compression.ZipArchiveMode]::Create,$true)
 $e=$z.CreateEntry('fabric.mod.json'); $s=$e.Open()
 $b=[Text.Encoding]::UTF8.GetBytes($decl); $s.Write($b,0,$b.Length); $s.Close()
 if($entryName -and $payload){
  $e2=$z.CreateEntry($entryName); $s2=$e2.Open(); $s2.Write($payload,0,$payload.Length); $s2.Close()
 }
 $z.Dispose(); $data=$ms.ToArray(); $ms.Dispose(); return $data
}
$deep=New-ZipBytes '{"id":"deep-module","version":"1.0.0"}' '' $null
$mid=New-ZipBytes '{"id":"mid-module","version":"1.0.0","jars":[{"file":"META-INF/jars/deep.jar"}]}' 'META-INF/jars/deep.jar' $deep
$outer=[IO.Compression.ZipFile]::Open('%1','Create')
$entry=$outer.CreateEntry('META-INF/jars/mid.jar'); $stream=$entry.Open()
$stream.Write($mid,0,$mid.Length); $stream.Close()
$decl=[Text.Encoding]::UTF8.GetBytes('{"id":"outer-deep","version":"1.0.0","jars":[{"file":"META-INF/jars/mid.jar"}]}')
$entry=$outer.CreateEntry('fabric.mod.json'); $stream=$entry.Open()
$stream.Write($decl,0,$decl.Length); $stream.Close()
$outer.Dispose()
)PS")
                                  .arg(psQuote(QDir::toNativeSeparators(jarPath)));
    QTemporaryDir scriptDir;
    if (!scriptDir.isValid()) return false;
    const QString scriptPath = scriptDir.filePath(QStringLiteral("mk-deep-nested.ps1"));
    QFile script(scriptPath);
    if (!script.open(QIODevice::WriteOnly | QIODevice::Text)) return false;
    script.write(scriptText.toUtf8());
    script.close();
    QDir().mkpath(QFileInfo(jarPath).absolutePath());
    QProcess process;
    process.start(QStringLiteral("powershell"),
                  {QStringLiteral("-NoProfile"), QStringLiteral("-NonInteractive"),
                   QStringLiteral("-ExecutionPolicy"), QStringLiteral("Bypass"),
                   QStringLiteral("-File"), QDir::toNativeSeparators(scriptPath)});
    if (!process.waitForFinished(120000)) {
        process.kill();
        return false;
    }
    return process.exitStatus() == QProcess::NormalExit && process.exitCode() == 0 &&
           QFile::exists(jarPath);
}

ModDeclarations::Declaration fabricDeclaration(const QString &game, const QString &java = QString()) {
    ModDeclarations::Declaration declaration;
    declaration.loader = ModDeclarations::Loader::Fabric;
    declaration.basis = QStringLiteral("fabric.mod.json / depends.minecraft");
    declaration.game = game;
    if (!java.isEmpty()) declaration.javaRange = java;
    return declaration;
}

AgentModCompat::InstalledFile installed(const QString &fileName, bool enabled,
                                        const QString &modId,
                                        const QList<ModDeclarations::Declaration> &declarations,
                                        const QStringList &requiredModIds = {},
                                        const QString &readProblem = QString()) {
    AgentModCompat::InstalledFile file;
    file.fileName = fileName;
    file.enabled = enabled;
    file.bytes = 1024;
    file.sha1 = QStringLiteral("sha1-%1").arg(fileName);
    file.readProblem = readProblem;
    file.declaration.fileName = fileName;
    file.declaration.modId = modId;
    file.declaration.declarations = declarations;
    file.declaration.requiredModIds = requiredModIds;
    return file;
}

const AgentModCompat::Issue *findIssue(const AgentModCompat::Analysis &analysis,
                                       const QString &type, const QString &fileName) {
    for (const AgentModCompat::Issue &issue : analysis.issues) {
        if (issue.type == type && (fileName.isEmpty() || issue.fileName == fileName)) return &issue;
    }
    return nullptr;
}

bool hasIssue(const AgentModCompat::Analysis &analysis, const QString &type,
              const QString &fileName = QString()) {
    return findIssue(analysis, type, fileName) != nullptr;
}

// ---------------------------------------------------------------- 假宿主

class FakeLauncherHost final : public AgentLauncherHost {
public:
    QList<AgentHostModEntry> modEntries;
    QString modsDirectoryPath;
    /// `mods()` 被调了几次。`mods.listIssues` 翻页只列一次目录（核对清单指纹），
    /// 不取 mods 目录、不解析 jar，所以 `modsDirectoryCalls` 不该涨。
    int modsCalls = 0;
    int modsDirectoryCalls = 0;

    bool instanceList(QList<AgentDiagnosticProjection::InstanceFacts> *items,
                      QString *problem) override {
        Q_UNUSED(problem);
        items->clear();
        return true;
    }
    bool instanceFacts(const QString &instanceId,
                       AgentDiagnosticProjection::InstanceFacts *facts,
                       QString *problem) override {
        Q_UNUSED(problem);
        facts->instanceId = instanceId;
        facts->instanceName = QStringLiteral("测试实例");
        facts->minecraftVersion = QStringLiteral("1.20.1");
        facts->loaderName = QStringLiteral("Fabric");
        facts->loaderVersion = QStringLiteral("0.15.11");
        facts->usedJavaMajor = 17;
        return true;
    }
    bool startupDiagnosis(const QString &instanceId, StartupDiagnosis::Report *report,
                          QString *problem) override {
        Q_UNUSED(instanceId);
        Q_UNUSED(report);
        Q_UNUSED(problem);
        return true;
    }
    bool crashFacts(const QString &instanceId, GameExitDiagnosis::Facts *facts,
                    QStringList *hints, QString *problem) override {
        Q_UNUSED(instanceId);
        Q_UNUSED(facts);
        Q_UNUSED(hints);
        Q_UNUSED(problem);
        return true;
    }
    bool logTail(const QString &instanceId, int lines, QString *text, QString *relativeSource,
                 QString *problem) override {
        Q_UNUSED(instanceId);
        Q_UNUSED(lines);
        Q_UNUSED(text);
        Q_UNUSED(relativeSource);
        Q_UNUSED(problem);
        return false;
    }
    bool logSources(const QString &instanceId, QList<AgentHostLogSource> *items,
                    QString *problem) override {
        Q_UNUSED(instanceId);
        Q_UNUSED(items);
        Q_UNUSED(problem);
        return true;
    }
    bool crashReports(const QString &instanceId, QList<AgentHostCrashReport> *items,
                      QString *problem) override {
        Q_UNUSED(instanceId);
        Q_UNUSED(problem);
        items->clear();
        return true;
    }
    bool modsDirectory(const QString &instanceId, QString *path, QString *problem) override {
        Q_UNUSED(instanceId);
        ++modsDirectoryCalls;
        if (modsDirectoryPath.isEmpty()) {
            if (problem != nullptr) *problem = QStringLiteral("mods 目录不存在。");
            return false;
        }
        *path = modsDirectoryPath;
        return true;
    }
    bool integrity(const QString &instanceId, VersionIntegrity::Report *report,
                   QString *problem) override {
        Q_UNUSED(instanceId);
        Q_UNUSED(report);
        Q_UNUSED(problem);
        return true;
    }
    bool mods(const QString &instanceId, QList<AgentHostModEntry> *items,
              QString *problem) override {
        Q_UNUSED(instanceId);
        ++modsCalls;
        Q_UNUSED(problem);
        *items = modEntries;
        return true;
    }
    bool setModEnabled(const QString &instanceId, const QString &fileName, bool enabled,
                       QString *previous, QString *problem, bool *noopOut = nullptr) override {
        Q_UNUSED(instanceId);
        Q_UNUSED(fileName);
        Q_UNUSED(enabled);
        Q_UNUSED(previous);
        Q_UNUSED(problem);
        Q_UNUSED(noopOut);
        return false;
    }
    bool settings(AgentHostSettings *settings, QString *problem) override {
        Q_UNUSED(problem);
        settings->values = QJsonObject{};
        return true;
    }
    bool applySetting(const QString &key, const QJsonValue &value, QJsonObject *applied,
                      QString *problem) override {
        Q_UNUSED(key);
        Q_UNUSED(value);
        Q_UNUSED(applied);
        Q_UNUSED(problem);
        return false;
    }
    bool javaVersions(QList<int> *majors, QString *problem) override {
        Q_UNUSED(problem);
        majors->clear();
        return true;
    }
    bool backups(QList<AgentHostBackupRef> *items, QString *problem) override {
        Q_UNUSED(problem);
        items->clear();
        return true;
    }
    bool planBackup(const QString &instanceId, const QStringList &scopes,
                    AgentHostBackupPlan *plan, QString *problem) override {
        Q_UNUSED(instanceId);
        Q_UNUSED(scopes);
        Q_UNUSED(plan);
        Q_UNUSED(problem);
        return false;
    }
    bool createBackup(const QString &sessionId, const QString &instanceId,
                      const AgentHostBackupPlan &plan, QString *backupId,
                      QString *problem, QStringList *skipped = nullptr) override {
        Q_UNUSED(sessionId);
        Q_UNUSED(instanceId);
        Q_UNUSED(plan);
        Q_UNUSED(backupId);
        Q_UNUSED(problem);
        Q_UNUSED(skipped);
        return false;
    }
    bool restoreBackup(const QString &sessionId, const QString &backupId,
                       QString *preRestoreBackupId, QString *problem,
                       QStringList *skippedSettings = nullptr,
                       QStringList *keptModified = nullptr) override {
        Q_UNUSED(sessionId);
        Q_UNUSED(backupId);
        Q_UNUSED(preRestoreBackupId);
        Q_UNUSED(problem);
        Q_UNUSED(skippedSettings);
        Q_UNUSED(keptModified);
        return false;
    }
    bool loaderStatus(const QString &instanceId, QJsonObject *data, QString *problem) override {
        Q_UNUSED(instanceId);
        Q_UNUSED(problem);
        *data = QJsonObject{{QStringLiteral("loaderId"), QStringLiteral("fabric-loader-0.19.5-26.2")},
                            {QStringLiteral("loaderType"), QStringLiteral("fabric")},
                            {QStringLiteral("loaderVersion"), QStringLiteral("0.19.5")},
                            {QStringLiteral("minecraftVersion"), QStringLiteral("26.2")},
                            {QStringLiteral("jsonExists"), true},
                            {QStringLiteral("loaderDirExists"), true}};
        return true;
    }
    bool installLoaderVersion(const QString &minecraftVersion, const QString &loaderKind,
                              const QString &loaderVersion, const LoaderInstallCompletion &done,
                              QString *problem) override {
        Q_UNUSED(minecraftVersion);
        Q_UNUSED(loaderKind);
        Q_UNUSED(problem);
        installedLoader = loaderVersion;
        if (done) done(true, QStringLiteral("fabric-loader-%1-26.2").arg(loaderVersion), QString());
        return true;
    }
    QString installedLoader;
    bool loaderVersions(const QString &instanceId, const QString &loader,
                        const QString &minecraftVersion, QStringList *versionsOut,
                        QList<bool> *stableOut, QString *problem) override {
        Q_UNUSED(instanceId);
        Q_UNUSED(loader);
        Q_UNUSED(minecraftVersion);
        Q_UNUSED(problem);
        if (versionsOut != nullptr) *versionsOut = QStringList{QStringLiteral("0.20.1")};
        if (stableOut != nullptr) *stableOut = QList<bool>{true};
        return true;
    }
    bool upgradeInspect(const QString &instanceId, QJsonObject *data, QString *problem) override {
        Q_UNUSED(instanceId);
        Q_UNUSED(problem);
        *data = QJsonObject{};
        return true;
    }
    bool openPage(const QString &page, const QString &instanceId, QString *problem) override {
        Q_UNUSED(page);
        Q_UNUSED(instanceId);
        Q_UNUSED(problem);
        return false;
    }
};

class FakeModHost final : public AgentModHost {
public:
    QList<AgentModCompat::PlatformEntry> platformEntries;
    QString platformProblem;
    QStringList platformSha1s;
    int platformCalls = 0;
    QJsonArray versionList;
    /// 按项目号分开的候选版本表；某个项目不在这里时退回 `versionList`。
    QHash<QString, QJsonArray> versionListsByProject;
    /// 平台结果延后几轮事件循环再回调：真宿主经 `QtConcurrent` + `invokeMethod` 是多跳投递的。
    int versionListHops = 1;
    /// 为假时模拟"这次查询没能开始"（平台没接入、参数不全）；`versionListStartProblem`
    /// 是宿主写下的原因，引擎要照实回给模型（#240）。
    bool versionListStarts = true;
    QString versionListStartProblem = QStringLiteral("缺少项目号。");
    QString versionListProblem;
    int versionListCalls = 0;
    int versionListStatus = 200;
    QStringList versionListProjects;
    bool listModVersions(const QString &instanceId, const QString &projectId, int limit,
                         const VersionListCompletion &done, QString *problem) override {
        Q_UNUSED(instanceId);
        Q_UNUSED(limit);
        ++versionListCalls;
        versionListProjects.append(projectId);
        if (!versionListStarts) {
            if (problem != nullptr) {
                *problem = versionListStartProblem;
            }
            return false;
        }
        const QJsonArray list = versionListsByProject.contains(projectId)
                                    ? versionListsByProject.value(projectId)
                                    : versionList;
        const QString failure = versionListProblem;
        const int status = versionListStatus;
        queueHops([done, list, failure, status] { done(list, failure, status); }, versionListHops);
        return true;
    }
    AgentHostModTarget resolvedTarget;
    QString resolveProblem;
    int resolveCalls = 0;
    QStringList resolvedProjects;
    QByteArray downloadBody = QByteArrayLiteral("mod-bytes");
    bool downloadSucceeds = true;
    QString downloadSha1Override;
    int downloadCalls = 0;
    QString stagingPathSeen;
    bool repairOk = true;
    int repairCalls = 0;

    static void queue(const std::function<void()> &work) {
        QObject *context = QCoreApplication::instance();
        if (context == nullptr) {
            work();
            return;
        }
        QMetaObject::invokeMethod(context, work, Qt::QueuedConnection);
    }

    /// 延后 `hops` 轮事件循环再执行（每一轮都是独立投递）。
    static void queueHops(const std::function<void()> &work, int hops) {
        if (hops <= 1) {
            queue(work);
            return;
        }
        queue([work, hops] { queueHops(work, hops - 1); });
    }

    /// 同上：为假时这次平台查询没能开始，`platformStartProblem` 是宿主写下的原因。
    bool platformStarts = true;
    QString platformStartProblem;
    bool lookupModPlatform(const QString &instanceId, const QString &gameVersion,
                           const QString &loaderVersion, const QString &loader,
                           const QStringList &sha1s, const PlatformCompletion &done,
                           QString *problem) override {
        Q_UNUSED(instanceId);
        Q_UNUSED(gameVersion);
        Q_UNUSED(loaderVersion);
        Q_UNUSED(loader);
        if (!platformStarts) {
            if (problem != nullptr) *problem = platformStartProblem;
            return false;
        }
        ++platformCalls;
        platformSha1s = sha1s;
        queue([this, done] { done(platformEntries, platformProblem); });
        return true;
    }
    bool resolveModTarget(const QString &instanceId, const QString &projectId,
                          const QString &versionId, const QString &expectedSha1,
                          const ResolveCompletion &done, QString *problem) override {
        Q_UNUSED(instanceId);
        Q_UNUSED(versionId);
        Q_UNUSED(expectedSha1);
        Q_UNUSED(problem);
        ++resolveCalls;
        resolvedProjects.append(projectId);
        const AgentHostModTarget target = resolvedTarget;
        const QString failure = resolveProblem;
        queue([done, target, failure] { done(target, failure); });
        return true;
    }
    bool downloadModFile(const AgentHostModTarget &target, const QString &stagingDir,
                         const DownloadCompletion &done, QString *problem) override {
        Q_UNUSED(problem);
        ++downloadCalls;
        const QString path = stagingDir + QLatin1Char('/') + target.fileName;
        writeFile(path, downloadBody);
        stagingPathSeen = path;
        AgentModHost::DownloadOutcome outcome;
        outcome.ok = downloadSucceeds;
        outcome.stagedPath = path;
        outcome.bytes = downloadBody.size();
        outcome.sha1 = downloadSha1Override.isEmpty() ? sha1Of(downloadBody) : downloadSha1Override;
        if (!downloadSucceeds) outcome.problem = QStringLiteral("模拟下载失败");
        queue([done, outcome] { done(outcome); });
        return true;
    }
    bool repairCoreFiles(const QString &instanceId, const QStringList &flaggedPaths,
                         const RepairCompletion &done, QString *problem) override {
        Q_UNUSED(instanceId);
        Q_UNUSED(flaggedPaths);
        Q_UNUSED(problem);
        ++repairCalls;
        AgentModHost::RepairOutcome outcome;
        outcome.ok = repairOk;
        if (!repairOk) outcome.problem = QStringLiteral("模拟修复失败");
        queue([done, outcome] { done(outcome); });
        return true;
    }
};

/// 假测试启动：崩不崩由工作区里当时启用的 `bad.jar` 决定；顺手把 config 弄脏，
/// 用来验证二分每轮会重置、结束后会恢复基线。
class FakeLaunchHost final : public AgentLaunchHost {
public:
    int launches = 0;
    QString lastWorkspaceId;
    QList<QStringList> enabledHistory;

    bool startTestLaunch(const QString &instanceId, const QString &workspaceId,
                         const AgentTestLaunchOptions &options, const Completion &done,
                         QString *problem) override {
        Q_UNUSED(instanceId);
        Q_UNUSED(options);
        Q_UNUSED(problem);
        AgentWorkspaceStore store;
        AgentWorkspaceRecord record;
        if (!store.load(workspaceId, &record, nullptr)) return false;
        ++launches;
        lastWorkspaceId = workspaceId;
        const QString moduleRoot = record.rootPath + QStringLiteral("/versions/") +
                                   record.versionId;
        QDir mods(moduleRoot + QStringLiteral("/mods"));
        QStringList enabled;
        for (const QFileInfo &file : mods.entryInfoList({QStringLiteral("*.jar")}, QDir::Files)) {
            enabled.append(file.fileName());
        }
        enabledHistory.append(enabled);
        QFile config(moduleRoot + QStringLiteral("/config/a.txt"));
        if (config.open(QIODevice::WriteOnly)) config.write("dirty-from-game");
        AgentTestLaunchSummary summary;
        summary.ok = false;
        summary.launchId = QStringLiteral("launch-%1").arg(launches);
        summary.workspaceId = workspaceId;
        summary.workspaceKept = true;
        AgentTestLaunchRunResult run;
        run.processStarted = true;
        run.crashed = enabled.contains(QStringLiteral("bad.jar"));
        run.exitCode = run.crashed ? -1 : 0;
        run.milestoneReached = !run.crashed;
        run.startupPhase = run.crashed ? QStringLiteral("crashed") : QStringLiteral("main_menu");
        run.detail = run.crashed ? QStringLiteral("模拟崩溃") : QStringLiteral("到主菜单");
        summary.runs.append(run);
        QObject *context = QCoreApplication::instance();
        if (context != nullptr) {
            QMetaObject::invokeMethod(context, [done, summary] { done(summary); },
                                      Qt::QueuedConnection);
        } else {
            done(summary);
        }
        return true;
    }
    void cancelTestLaunch() override {}
};

AgentToolContext testContext(bool strict = false) {
    AgentToolContext context;
    context.sessionId = QStringLiteral("session-mod");
    context.instanceId = QStringLiteral("1.20.1-fabric");
    context.instanceName = QStringLiteral("测试实例");
    context.strictEgress = strict;
    return context;
}

struct Collector {
    bool done = false;
    AgentToolResult result;
    Agent::ToolCall call;
    void attach(AgentModToolEngine *engine) {
        engine->setCompletionSink([this](const Agent::ToolCall &call, const AgentToolResult &result) {
            this->call = call;
            this->result = result;
            this->done = true;
        });
    }
};

bool waitFor(Collector &collector, int timeoutMs = 8000) {
    QElapsedTimer timer;
    timer.start();
    while (!collector.done && timer.elapsed() < timeoutMs) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        QThread::msleep(5);
    }
    return collector.done;
}

/// 只推进一轮**已经**投递的事件：这一轮里新投递的留到下一轮。
void pumpOneTurn() { QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall); }

/// 把刚失效的栈帧盖掉。修复前候选列表是 `startResolveSet` 栈上的局部变量，
/// 回调回来时它已经析构；盖一遍栈，那块内存就不会"碰巧还是旧值"。
int burnStack(int depth) {
    volatile char pad[4096];
    for (int i = 0; i < 4096; i += 64) pad[i] = static_cast<char>(0x5a);
    if (depth > 0) return burnStack(depth - 1) + pad[0];
    return pad[0];
}

QString approvalIdOf(const AgentToolResult &result) {
    return result.approval.value(QStringLiteral("approvalId")).toString();
}

}  // namespace

void runAgentModTests() {
    // ---------------------------------------------------------------- 风险等级与审批
    {
        const AgentToolSpec analyze =
            AgentToolRegistry::find(QStringLiteral("mods.analyzeCompatibility"));
        const AgentToolSpec verify =
            AgentToolRegistry::find(QStringLiteral("mods.verifyFiles"));
        const AgentToolSpec install = AgentToolRegistry::find(QStringLiteral("mods.installFix"));
        const AgentToolSpec repair =
            AgentToolRegistry::find(QStringLiteral("instance.repairCore"));
        check(!analyze.name.isEmpty() && !verify.name.isEmpty() && !install.name.isEmpty() &&
                  !repair.name.isEmpty(),
              "模组工具：四个工具都注册了 schema");
        check(analyze.risk == AgentRisk::NetworkRead && verify.risk == AgentRisk::NetworkRead,
              "模组工具：分析/校验声明成 NetworkRead（平台查询走工具自己的审批）");
        check(install.risk == AgentRisk::Write, "模组工具：installFix 是写风险");
        check(repair.risk == AgentRisk::Destructive, "模组工具：repairCore 是破坏性风险");
        const AgentToolSpec bisect = AgentToolRegistry::find(QStringLiteral("mods.bisect"));
        check(!bisect.name.isEmpty(), "模组工具：mods.bisect 注册了 schema");
        check(bisect.risk == AgentRisk::Command, "模组工具：bisect 是执行游戏风险");
        check(AgentApprovalPolicy::decide(QStringLiteral("mods.bisect"), bisect.risk, false) ==
                  AgentApprovalPolicy::Decision::PerAction,
              "模组工具：bisect 每次计划审批");
        check(AgentApprovalPolicy::decide(QStringLiteral("mods.installFix"), install.risk, false) ==
                  AgentApprovalPolicy::Decision::PerAction,
              "模组工具：installFix 逐次审批");
        check(AgentApprovalPolicy::decide(QStringLiteral("instance.repairCore"), repair.risk,
                                          false) == AgentApprovalPolicy::Decision::PerAction,
              "模组工具：repairCore 逐次审批");
        check(AgentApprovalPolicy::decide(QStringLiteral("mods.analyzeCompatibility"),
                                          analyze.risk, false) ==
                  AgentApprovalPolicy::Decision::Auto,
              "模组工具：本地分析与平台查询的确认由工具自己的审批卡负责");
    }

    // ---------------------------------------------------------------- 声明解析
    {
        const QByteArray fabric = R"({
            "id": "examplemod", "name": "Example Mod", "version": "1.2.0",
            "depends": {"minecraft": ">=1.20 <1.21", "fabricloader": ">=0.15", "java": ">=17",
                        "libx": "*"},
            "breaks": {"minecraft": "1.19.2"}
        })";
        ModDeclarations::Declaration declaration;
        QStringList requiredMods;
        QStringList requiredLoaders;
        check(ModDeclarations::parseEntry(QStringLiteral("fabric.mod.json"), fabric, &declaration,
                                          &requiredMods, &requiredLoaders),
              "模组声明：fabric.mod.json 解析成功", declaration.problem);
        check(declaration.loader == ModDeclarations::Loader::Fabric, "模组声明：认出 Fabric");
        check(declaration.game.toString() == QStringLiteral(">=1.20 <1.21"),
              "模组声明：读到 depends.minecraft", declaration.game.toString());
        check(declaration.javaRange.toString() == QStringLiteral(">=17"),
              "模组声明：读到 depends.java", declaration.javaRange.toString());
        check(requiredMods == QStringList{QStringLiteral("libx")},
              "模组声明：required 前置只留模组", requiredMods.join(QStringLiteral(",")));
        check(requiredLoaders.contains(QStringLiteral("fabricloader")),
              "模组声明：加载器单独记", requiredLoaders.join(QStringLiteral(",")));

        const QByteArray quilt = R"({
            "quilt_loader": {"id": "quiltmod", "version": "2.0.0",
                             "metadata": {"name": "Quilt Mod"}},
            "depends": [{"id": "minecraft", "versions": ">=1.20"},
                        {"id": "quilt_loader", "versions": ">=0.20"},
                        {"id": "libz", "versions": "*"}]
        })";
        ModDeclarations::Declaration quiltDeclaration;
        requiredMods.clear();
        check(ModDeclarations::parseEntry(QStringLiteral("quilt.mod.json"), quilt, &quiltDeclaration,
                                          &requiredMods),
              "模组声明：quilt.mod.json 解析成功", quiltDeclaration.problem);
        check(quiltDeclaration.game.toString() == QStringLiteral(">=1.20"),
              "模组声明：Quilt 的 minecraft 范围", quiltDeclaration.game.toString());
        check(requiredMods == QStringList{QStringLiteral("libz")},
              "模组声明：Quilt 的模组前置", requiredMods.join(QStringLiteral(",")));

        const QByteArray toml = R"TOML(
modLoader="javafml"
loaderVersion="[47,)"
[[mods]]
modId="forgeexample"
version="3.1.0"
displayName="Forge Example"
[[dependencies.forgeexample]]
    modId="minecraft"
    mandatory=true
    versionRange="[1.20,1.20.2)"
    ordering="NONE"
    side="BOTH"
[[dependencies.forgeexample]]
    modId="forge"
    mandatory=true
    versionRange="[47,)"
    ordering="NONE"
    side="BOTH"
[[dependencies.forgeexample]]
    modId="libw"
    mandatory=true
    versionRange="[1.0,)"
    ordering="NONE"
    side="BOTH"
)TOML";
        ModDeclarations::Mod parsedMod;
        check(ModDeclarations::parseEntry(QStringLiteral("META-INF/mods.toml"), toml, &declaration),
              "模组声明：mods.toml 解析成功", declaration.problem);
        check(declaration.loader == ModDeclarations::Loader::Forge, "模组声明：认出 Forge");
        check(declaration.game.toString() == QStringLiteral("[1.20,1.20.2)"),
              "模组声明：toml 的 minecraft 范围", declaration.game.toString());
        requiredMods.clear();
        ModDeclarations::parseEntry(QStringLiteral("META-INF/mods.toml"), toml, &declaration,
                                    &requiredMods);
        check(requiredMods == QStringList{QStringLiteral("libw")},
              "模组声明：toml 的 required 前置", requiredMods.join(QStringLiteral(",")));
        QHash<QString, QByteArray> entries{{QStringLiteral("META-INF/mods.toml"), toml}};
        QHash<QString, QString> problems;
        ModDeclarations::parse(QStringLiteral("forgeexample-3.1.0.jar"), entries, problems,
                               &parsedMod);
        check(parsedMod.modId == QStringLiteral("forgeexample"), "模组声明：toml 的 modId",
              parsedMod.modId);
        check(parsedMod.version == QStringLiteral("3.1.0"), "模组声明：toml 的版本",
              parsedMod.version);
        check(parsedMod.name == QStringLiteral("Forge Example"), "模组声明：toml 的显示名",
              parsedMod.name);

        const QByteArray legacy = R"LEGACY([{"modid":"oldmod","name":"Old","version":"1.0",
                                     "acceptedMinecraftVersions":"[1.12,1.13)",
                                     "requiredMods":["libold@[1.0]","forge"]}])LEGACY";
        requiredMods.clear();
        check(ModDeclarations::parseEntry(QStringLiteral("mcmod.info"), legacy, &declaration,
                                          &requiredMods),
              "模组声明：mcmod.info 解析成功", declaration.problem);
        check(declaration.game.toString() == QStringLiteral("[1.12,1.13)"),
              "模组声明：mcmod.info 的版本范围", declaration.game.toString());
        check(requiredMods == QStringList{QStringLiteral("libold")},
              "模组声明：mcmod.info 的 requiredMods 去掉 @ 范围",
              requiredMods.join(QStringLiteral(",")));

        ModDeclarations::Mod empty;
        check(!ModDeclarations::parseEntry(QStringLiteral("fabric.mod.json"),
                                           QByteArrayLiteral("not json"), &declaration) &&
                  !declaration.problem.isEmpty(),
              "模组声明：坏 JSON 给原因");
        entries.clear();
        ModDeclarations::parse(QStringLiteral("x.jar"), entries, problems, &empty);
        check(!empty.problem.isEmpty(), "模组声明：没有声明文件时记问题");
    }

    // ---------------------------------------------------------------- 兼容性判定
    {
        AgentModCompat::Target target;
        target.gameVersion = QStringLiteral("1.20.1");
        target.loader = QStringLiteral("forge");
        target.loaderVersion = QStringLiteral("47.3.0");
        target.javaMajor = 17;
        QList<AgentModCompat::InstalledFile> files{
            installed(QStringLiteral("examplemod-1.2.0.jar"), true, QStringLiteral("examplemod"),
                      {fabricDeclaration(QStringLiteral(">=1.20"))})};
        const AgentModCompat::Analysis analysis = AgentModCompat::analyzeLocal(files, target);
        check(hasIssue(analysis, QStringLiteral("loader_mismatch")),
              "兼容判定：Fabric 模组装进 Forge 实例报 loader_mismatch");
        check(analysis.unknownCount == 0, "兼容判定：加载器不匹配不算 unknown",
              QString::number(analysis.unknownCount));

        AgentModCompat::Target quiltTarget = target;
        quiltTarget.loader = QStringLiteral("quilt");
        const AgentModCompat::Analysis quiltAnalysis =
            AgentModCompat::analyzeLocal(files, quiltTarget);
        check(!hasIssue(quiltAnalysis, QStringLiteral("loader_mismatch")),
              "兼容判定：Quilt 实例能加载 Fabric 模组");

        AgentModCompat::Target forgeTarget = target;
        QList<AgentModCompat::InstalledFile> forgeFiles{
            installed(QStringLiteral("examplemod.jar"), true, QStringLiteral("examplemod"),
                      {fabricDeclaration(QStringLiteral(">=1.19 <1.20"), QStringLiteral(">=21"))})};
        forgeTarget.loader = QStringLiteral("fabric");
        const AgentModCompat::Analysis incompatible =
            AgentModCompat::analyzeLocal(forgeFiles, forgeTarget);
        check(hasIssue(incompatible, QStringLiteral("incompatible_version")),
              "兼容判定：游戏版本范围不满足报 incompatible_version");
        check(hasIssue(incompatible, QStringLiteral("incompatible_version")) &&
                  findIssue(incompatible, QStringLiteral("incompatible_version"), QString())
                          ->detail.contains(QStringLiteral("Minecraft")),
              "兼容判定：说明是哪一段范围不满足");

        QList<AgentModCompat::InstalledFile> javaFiles{
            installed(QStringLiteral("needs21.jar"), true, QStringLiteral("needs21"),
                      {fabricDeclaration(QStringLiteral(">=1.20"), QStringLiteral(">=21"))})};
        const AgentModCompat::Analysis javaAnalysis =
            AgentModCompat::analyzeLocal(javaFiles, forgeTarget);
        bool sawJava = false;
        for (const AgentModCompat::Issue &issue : javaAnalysis.issues) {
            if (issue.type == QStringLiteral("incompatible_version") &&
                issue.detail.contains(QStringLiteral("Java"))) {
                sawJava = true;
            }
        }
        check(sawJava, "兼容判定：Java 范围不满足报 incompatible_version");

        QList<AgentModCompat::InstalledFile> missing{
            installed(QStringLiteral("a.jar"), true, QStringLiteral("a"),
                      {fabricDeclaration(QStringLiteral(">=1.20"))},
                      {QStringLiteral("libx"), QStringLiteral("liby")}),
            installed(QStringLiteral("liby.jar.disabled"), false, QStringLiteral("liby"),
                      {fabricDeclaration(QStringLiteral(">=1.20"))})};
        const AgentModCompat::Analysis missingAnalysis =
            AgentModCompat::analyzeLocal(missing, forgeTarget);
        const AgentModCompat::Issue *notInstalled =
            findIssue(missingAnalysis, QStringLiteral("missing_dependency"), QStringLiteral("a.jar"));
        check(notInstalled != nullptr, "兼容判定：缺前置报 missing_dependency");
        if (notInstalled != nullptr) {
            check(notInstalled->detail.contains(QStringLiteral("libx")) &&
                      notInstalled->detail.contains(QStringLiteral("未安装")),
                  "兼容判定：说明缺的是哪个前置", notInstalled->detail);
        }
        bool sawDisabledOnly = false;
        for (const AgentModCompat::Issue &issue : missingAnalysis.issues) {
            if (issue.type == QStringLiteral("missing_dependency") &&
                issue.detail.contains(QStringLiteral("liby")) &&
                issue.detail.contains(QStringLiteral("停用"))) {
                sawDisabledOnly = true;
            }
        }
        check(sawDisabledOnly, "兼容判定：只有停用文件时说明这一点");

        QList<AgentModCompat::InstalledFile> duplicates{
            installed(QStringLiteral("x-1.0.jar"), true, QStringLiteral("x"),
                      {fabricDeclaration(QStringLiteral(">=1.20"))}),
            installed(QStringLiteral("x-2.0.jar"), true, QStringLiteral("x"),
                      {fabricDeclaration(QStringLiteral(">=1.20"))})};
        const AgentModCompat::Analysis duplicateAnalysis =
            AgentModCompat::analyzeLocal(duplicates, forgeTarget);
        check(hasIssue(duplicateAnalysis, QStringLiteral("duplicate_mod")),
              "兼容判定：同一个 mod id 两个文件报 duplicate_mod");

        QList<AgentModCompat::InstalledFile> corrupt{
            installed(QStringLiteral("broken.jar"), true, QStringLiteral("broken"), {},
                      {}, QStringLiteral("invalid LOC header"))};
        const AgentModCompat::Analysis corruptAnalysis =
            AgentModCompat::analyzeLocal(corrupt, forgeTarget);
        check(hasIssue(corruptAnalysis, QStringLiteral("corrupt_file")),
              "兼容判定：读不动 JAR 报 corrupt_file");

        QList<AgentModCompat::InstalledFile> unknown{
            installed(QStringLiteral("nodecl.jar"), true, QString(), {})};
        const AgentModCompat::Analysis unknownAnalysis =
            AgentModCompat::analyzeLocal(unknown, forgeTarget);
        check(hasIssue(unknownAnalysis, QStringLiteral("unknown")) &&
                  unknownAnalysis.unknownCount == 1,
              "兼容判定：没有声明报 unknown");

        // 平台结果：版本只支持 1.19、加载器不对、缺必需前置。
        AgentModCompat::Analysis platformAnalysis =
            AgentModCompat::analyzeLocal(files, forgeTarget);
        AgentModCompat::PlatformEntry entry;
        entry.sha1 = QStringLiteral("sha1-examplemod-1.2.0.jar");
        entry.projectId = QStringLiteral("proj-example");
        entry.versionNumber = QStringLiteral("1.2.0");
        entry.gameVersions = QStringList{QStringLiteral("1.19.2")};
        entry.loaders = QStringList{QStringLiteral("fabric")};
        entry.requiredProjectIds = QStringList{QStringLiteral("proj-lib")};
        AgentModCompat::applyPlatform(&platformAnalysis, files, {entry}, target, true);
        bool sawGame = false;
        bool sawLoader = false;
        bool sawProject = false;
        for (const AgentModCompat::Issue &issue : platformAnalysis.issues) {
            if (issue.detail.contains(QStringLiteral("1.19.2"))) sawGame = true;
            if (issue.type == QStringLiteral("loader_mismatch") &&
                issue.detail.contains(QStringLiteral("平台"))) {
                sawLoader = true;
            }
            if (issue.type == QStringLiteral("missing_dependency") &&
                issue.detail.contains(QStringLiteral("proj-lib"))) {
                sawProject = true;
            }
        }
        check(sawGame, "平台结果：版本不匹配写进 incompatible_version");
        check(sawLoader, "平台结果：加载器不匹配写进 loader_mismatch");
        check(sawProject, "平台结果：平台必需前置不在已装清单报 missing_dependency");

        AgentModCompat::Analysis incomplete =
            AgentModCompat::analyzeLocal(files, forgeTarget);
        AgentModCompat::applyPlatform(&incomplete, files, {}, target, false);
        bool platformUnknown = false;
        for (const AgentModCompat::Issue &issue : incomplete.issues) {
            if (issue.detail.contains(QStringLiteral("平台没有"))) platformUnknown = true;
        }
        check(!platformUnknown, "平台结果：没问成时不逐文件报“平台没有记录”");
    }

    // ---------------------------------------------------------------- 工具：假宿主
    QTemporaryDir temp;
    check(temp.isValid(), "模组工具：临时目录可建");
    if (!temp.isValid()) return;

    const QString modsDir = temp.filePath(QStringLiteral("mods"));
    QDir().mkpath(modsDir);
    const QString goodJar = modsDir + QStringLiteral("/examplemod-1.2.0.jar");
    const bool madeGood = makeFakeJar(
        goodJar,
        {{QStringLiteral("fabric.mod.json"),
          QByteArrayLiteral(R"({"id":"examplemod","name":"Example Mod","version":"1.2.0",
                                "depends":{"minecraft":">=1.20","fabricloader":">=0.15","java":">=17"}})")}});
    check(madeGood, "模组工具：造出测试 JAR");
    const QString brokenJar = modsDir + QStringLiteral("/broken.jar");
    writeFile(brokenJar, QByteArrayLiteral("this is not a zip"));

    FakeLauncherHost launcher;
    launcher.modsDirectoryPath = modsDir;
    AgentHostModEntry goodEntry;
    goodEntry.fileName = QStringLiteral("examplemod-1.2.0.jar");
    goodEntry.enabled = true;
    goodEntry.bytes = QFileInfo(goodJar).size();
    goodEntry.path = goodJar;
    launcher.modEntries.append(goodEntry);
    AgentHostModEntry brokenEntry;
    brokenEntry.fileName = QStringLiteral("broken.jar");
    brokenEntry.enabled = true;
    brokenEntry.bytes = QFileInfo(brokenJar).size();
    brokenEntry.path = brokenJar;
    launcher.modEntries.append(brokenEntry);

    FakeModHost modHost;
    // R8 那一段用一个**函数作用域**的引擎与 collector：块内声明的会被排队的回调引用到，
    // 块一结束就是悬空引用（真机上表现为后面用例读到乱七八糟的 summary）。
    Collector resolveCollector;
    AgentModToolEngine resolveEngine(&launcher, &modHost,
                                     [](QString *) { return testContext(); },
                                     QCoreApplication::instance());
    resolveCollector.attach(&resolveEngine);

    AgentModToolEngine engine(&launcher, &modHost,
                              [](QString *) { return testContext(); },
                              QCoreApplication::instance());
    Collector collector;
    collector.attach(&engine);

    // 本地分析：offline=true 不问平台。
    AgentToolResult result = engine.invoke(
        callFor(QStringLiteral("mods.analyzeCompatibility"),
                QJsonObject{{QStringLiteral("offline"), true}}));
    check(result.status == AgentToolResult::Status::Pending, "模组工具：兼容分析是异步工具",
          result.summary);
    check(waitFor(collector), "模组工具：兼容分析在时限内交付");
    check(collector.result.status == AgentToolResult::Status::Ok,
          "模组工具：离线兼容分析成功", collector.result.summary);
    check(collector.result.data.value(QStringLiteral("scanned")).toInt() == 2,
          "模组工具：扫到 2 个文件");
    check(modHost.platformCalls == 0, "模组工具：offline=true 不发平台请求");
    const QJsonArray issues = collector.result.data.value(QStringLiteral("issues")).toArray();
    bool sawCorrupt = false;
    for (const QJsonValue &value : issues) {
        if (value.toObject().value(QStringLiteral("type")).toString() ==
            QStringLiteral("corrupt_file")) {
            sawCorrupt = true;
        }
    }
    check(sawCorrupt, "模组工具：坏 JAR 报 corrupt_file");
    check(!QString::fromUtf8(QJsonDocument(collector.result.data).toJson(QJsonDocument::Compact))
               .contains(modsDir),
          "模组工具：工具输出不含本机路径");

    // 平台查询：第一次要确认；拒绝后一个请求都不发。
    collector.done = false;
    result = engine.invoke(callFor(QStringLiteral("mods.analyzeCompatibility")));
    check(result.status == AgentToolResult::Status::ApprovalRequired,
          "模组工具：首次平台查询要确认");
    check(result.approval.value(QStringLiteral("egress")).toObject().value(QStringLiteral("kind")).toString() ==
              QStringLiteral("platform-query"),
          "模组工具：审批卡写明是平台查询");
    const AgentToolResult denied = engine.resolveApproval(approvalIdOf(result), false);
    check(denied.error.kind == Agent::ErrorKind::ApprovalDenied,
          "模组工具：拒绝平台查询");
    check(modHost.platformCalls == 0, "模组工具：拒绝后一个平台请求都没发");

    // 批准后发请求，结果合并。
    modHost.platformEntries.clear();
    collector.done = false;
    result = engine.invoke(callFor(QStringLiteral("mods.analyzeCompatibility")));
    check(result.status == AgentToolResult::Status::ApprovalRequired,
          "模组工具：同一实例再次确认前仍要审批");
    const AgentToolResult approved = engine.resolveApproval(approvalIdOf(result), true);
    check(approved.status == AgentToolResult::Status::Pending,
          "模组工具：批准后进入异步平台查询");
    check(waitFor(collector), "模组工具：平台查询结果在时限内交付");
    check(collector.result.status == AgentToolResult::Status::Ok,
          "模组工具：带平台的兼容分析成功", collector.result.summary);
    check(modHost.platformCalls == 1, "模组工具：发了一次平台查询",
          QString::number(modHost.platformCalls));
    check(collector.result.data.value(QStringLiteral("platform"))
              .toObject()
              .value(QStringLiteral("complete"))
              .toBool(),
          "模组工具：平台查询完成标记");
    check(collector.result.data.value(QStringLiteral("platform"))
              .toObject()
              .value(QStringLiteral("entries"))
              .toInt() == 0,
          "模组工具：平台没认出文件时不编条目");

    // 非严格模式：同一实例第二次不再审批。
    collector.done = false;
    result = engine.invoke(callFor(QStringLiteral("mods.analyzeCompatibility")));
    check(result.status == AgentToolResult::Status::Pending,
          "模组工具：同一实例已确认过，不再弹审批");
    check(waitFor(collector), "模组工具：第二次平台查询在时限内交付");
    engine.cancelPending();

    // 切换会话后不沿用上一会话的平台查询批准。
    {
        QString activeSession = QStringLiteral("session-a");
        AgentModToolEngine sessionEngine(
            &launcher, &modHost,
            [&activeSession](QString *) {
                AgentToolContext ctx = testContext(false);
                ctx.sessionId = activeSession;
                return ctx;
            },
            QCoreApplication::instance());
        Collector sessionCollector;
        sessionCollector.attach(&sessionEngine);
        const AgentToolResult first =
            sessionEngine.invoke(callFor(QStringLiteral("mods.analyzeCompatibility")));
        check(first.status == AgentToolResult::Status::ApprovalRequired,
              "模组工具：会话 A 首次平台查询要确认");
        const AgentToolResult firstApproved =
            sessionEngine.resolveApproval(approvalIdOf(first), true);
        check(firstApproved.status == AgentToolResult::Status::Pending &&
                  waitFor(sessionCollector),
              "模组工具：会话 A 批准后完成平台查询");
        sessionCollector.done = false;
        const AgentToolResult sameSession =
            sessionEngine.invoke(callFor(QStringLiteral("mods.analyzeCompatibility")));
        check(sameSession.status == AgentToolResult::Status::Pending &&
                  waitFor(sessionCollector),
              "模组工具：会话 A 同实例再次调用不再弹审批");
        activeSession = QStringLiteral("session-b");
        const AgentToolResult otherSession =
            sessionEngine.invoke(callFor(QStringLiteral("mods.analyzeCompatibility")));
        check(otherSession.status == AgentToolResult::Status::ApprovalRequired,
              "模组工具：切换到会话 B 后同实例仍须重新确认");
        sessionEngine.cancelPending();
    }

    // R8：按哈希认领项目号 —— 本地先按 mod id 找到文件，再把 SHA-1 发给平台。
    // 这一段用独立的 collector：共用那个会被上一段还没送完的异步结果串到。
    {
        modHost.platformEntries.clear();
        AgentModCompat::PlatformEntry claimed;
        claimed.sha1 = QString();
        claimed.projectId = QStringLiteral("proj-example");
        claimed.versionId = QStringLiteral("ver-example");
        claimed.versionNumber = QStringLiteral("1.2.0");
        modHost.platformEntries.append(claimed);
        modHost.platformProblem.clear();
        result = resolveEngine.invoke(callFor(QStringLiteral("mods.resolveProject"),
                                       QJsonObject{{QStringLiteral("modId"),
                                                    QStringLiteral("examplemod")}}));
        check(result.status == AgentToolResult::Status::ApprovalRequired,
              "模组工具：解析项目号前要确认（只发哈希）");
        check(result.approval.value(QStringLiteral("approvalTier")).toString() ==
                      QStringLiteral("platform_query") &&
                  !result.approval.value(QStringLiteral("sessionAllowAvailable")).toBool(),
              "模组工具：解析项目号属于平台查询档，不给「本会话允许」");
        const int callsBeforeResolve = modHost.platformCalls;
        const AgentToolResult resolving = resolveEngine.resolveApproval(approvalIdOf(result), true);
        check(resolving.status == AgentToolResult::Status::Pending,
              "模组工具：批准后进入异步认领");
        check(waitFor(resolveCollector), "模组工具：认领在时限内交付");
        check(resolveCollector.result.status == AgentToolResult::Status::Ok,
              "模组工具：认领成功", resolveCollector.result.summary);
        check(resolveCollector.result.data.value(QStringLiteral("projectId")).toString() ==
                      QStringLiteral("proj-example") &&
                  resolveCollector.result.data.value(QStringLiteral("matchedBy")).toString() ==
                      QStringLiteral("sha1"),
              "模组工具：按 SHA-1 认领，不按名字猜");
        check(modHost.platformCalls == callsBeforeResolve + 1 && modHost.platformSha1s.size() == 1 &&
                  modHost.platformSha1s.first().size() == 40,
              "模组工具：只把这一个文件的 SHA-1 发出去");

        // 认不出：明确说没认出，不给一个猜的项目号。
        modHost.platformEntries.clear();
        modHost.platformProblem = QStringLiteral("no match");
        resolveCollector.done = false;
        result = resolveEngine.invoke(callFor(QStringLiteral("mods.resolveProject"),
                                       QJsonObject{{QStringLiteral("modId"),
                                                    QStringLiteral("examplemod")}}));
        const AgentToolResult unknownProject =
            resolveEngine.resolveApproval(approvalIdOf(result), true);
        check(unknownProject.status == AgentToolResult::Status::Pending &&
                  waitFor(resolveCollector),
              "模组工具：认不出也要有终态");
        check(resolveCollector.result.status == AgentToolResult::Status::Error &&
                  resolveCollector.result.data.value(QStringLiteral("errorCode")).toString() ==
                      QStringLiteral("not_found"),
              "模组工具：认不出时回 not_found，不编项目号", resolveCollector.result.summary);

        // mods/ 里没有这个 id：本地就拒，不发请求。
        const int callsBeforeMissing = modHost.platformCalls;
        result = resolveEngine.invoke(callFor(QStringLiteral("mods.resolveProject"),
                                       QJsonObject{{QStringLiteral("modId"),
                                                    QStringLiteral("ghost-mod")}}));
        check(result.status == AgentToolResult::Status::Error &&
                  result.data.value(QStringLiteral("errorCode")).toString() ==
                      QStringLiteral("not_found"),
              "模组工具：本地找不到该 mod id 时直接说 not_found", result.summary);
        check(modHost.platformCalls == callsBeforeMissing,
              "模组工具：本地就失败的没有发平台请求");
    }

    // R9：求解兼容版本集 —— 候选来自平台、约束判定在本地纯函数里。
    {
        modHost.versionList = QJsonArray{
            QJsonObject{{QStringLiteral("versionId"), QStringLiteral("sodium-0.9.2")},
                        {QStringLiteral("versionNumber"), QStringLiteral("0.9.2")},
                        {QStringLiteral("versionType"), QStringLiteral("release")},
                        {QStringLiteral("gameVersions"), QJsonArray{QStringLiteral("1.20.1")}},
                        {QStringLiteral("loaders"), QJsonArray{QStringLiteral("fabric")}},
                        {QStringLiteral("dependencies"), QJsonArray{}}}};
        resolveCollector.done = false;
        result = resolveEngine.invoke(callFor(
            QStringLiteral("mods.resolveCompatibleSet"),
            QJsonObject{{QStringLiteral("targets"),
                         QJsonArray{QJsonObject{{QStringLiteral("projectId"),
                                                 QStringLiteral("proj-sodium")},
                                                {QStringLiteral("modId"),
                                                 QStringLiteral("sodium")}}}}}));
        check(result.status == AgentToolResult::Status::ApprovalRequired,
              "模组工具：求解前要确认（要拉候选版本）");
        check(result.approval.value(QStringLiteral("approvalTier")).toString() ==
                  QStringLiteral("platform_query"),
              "模组工具：求解属于平台查询档");
        const AgentToolResult solving = resolveEngine.resolveApproval(approvalIdOf(result), true);
        check(solving.status == AgentToolResult::Status::Pending,
              "模组工具：批准后进入异步求解");
        check(waitFor(resolveCollector), "模组工具：求解在时限内交付");
        check(resolveCollector.result.status == AgentToolResult::Status::Ok,
              "模组工具：求解成功", resolveCollector.result.summary);
        const QJsonObject solution = resolveCollector.result.data;
        check(solution.value(QStringLiteral("solved")).toBool() &&
                  solution.value(QStringLiteral("verificationRequired")).toBool(),
              "模组工具：方案标明仍需验证");
        check(!solution.value(QStringLiteral("selectedVersions"))
                   .toObject()
                   .value(QStringLiteral("sodium"))
                   .toString()
                   .isEmpty(),
              "模组工具：方案里给出选定的版本号");
        check(solution.contains(QStringLiteral("changes")) &&
                  solution.contains(QStringLiteral("disabledMods")) &&
                  solution.contains(QStringLiteral("unsatisfiedConstraints")),
              "模组工具：方案带变更、禁用与未满足约束三份字段");

        // 实例版本认不出来时直接拒，不去拉候选。
        resolveEngine.cancelPending();
    }

    // #221 第 1 项：宿主把候选回调延后两次事件循环再送回来。
    // 候选列表不能是调用方栈上的局部变量——回来时那一帧早就析构了。
    {
        modHost.versionListHops = 2;
        modHost.versionList = QJsonArray{
            QJsonObject{{QStringLiteral("versionId"), QStringLiteral("ver-hop-1")},
                        {QStringLiteral("versionNumber"), QStringLiteral("1.0.0")},
                        {QStringLiteral("versionType"), QStringLiteral("release")},
                        {QStringLiteral("gameVersions"), QJsonArray{QStringLiteral("1.20.1")}},
                        {QStringLiteral("loaders"), QJsonArray{QStringLiteral("fabric")}},
                        {QStringLiteral("dependencies"), QJsonArray{}}}};
        modHost.versionListProjects.clear();
        resolveCollector.done = false;
        result = resolveEngine.invoke(callFor(
            QStringLiteral("mods.resolveCompatibleSet"),
            QJsonObject{{QStringLiteral("targets"),
                         QJsonArray{QJsonObject{{QStringLiteral("projectId"),
                                                 QStringLiteral("proj-sodium")},
                                                {QStringLiteral("modId"),
                                                 QStringLiteral("sodium")}},
                                    QJsonObject{{QStringLiteral("projectId"),
                                                 QStringLiteral("proj-modmenu")},
                                                {QStringLiteral("modId"),
                                                 QStringLiteral("modmenu")}}}}}));
        check(result.status == AgentToolResult::Status::ApprovalRequired,
              "模组工具：两跳用例先要确认");
        const AgentToolResult hopPending = resolveEngine.resolveApproval(approvalIdOf(result), true);
        check(hopPending.status == AgentToolResult::Status::Pending,
              "模组工具：批准后进入异步求解（两跳）");
        // 只放一轮事件，再把刚失效的栈帧盖掉：修复前候选列表正躺在那块内存里。
        pumpOneTurn();
        burnStack(16);
        check(waitFor(resolveCollector), "模组工具：两跳回调的求解在时限内交付");
        check(resolveCollector.result.status == AgentToolResult::Status::Ok,
              "模组工具：两跳回调后仍然求得方案", resolveCollector.result.summary);
        check(resolveCollector.result.data.value(QStringLiteral("candidateCount")).toInt() == 2,
              "模组工具：两个目标各收进一个候选",
              QString::number(
                  resolveCollector.result.data.value(QStringLiteral("candidateCount")).toInt()));
        check(modHost.versionListProjects.size() == 2,
              "模组工具：两个项目都查了候选",
              QString::number(modHost.versionListProjects.size()));
        modHost.versionListHops = 1;
        modHost.versionList = QJsonArray{};
    }

    // #221 第 2 项：候选的 depends / breaks 是 Modrinth 项目号（8 位 base62），
    // 已装模组按 mod id 与 provides 登记，两边要在一个命名空间里比。
    {
        modHost.versionList = QJsonArray{};
        modHost.versionListsByProject.clear();
        const QString fabricApiId = QStringLiteral("P7dR8mSH");
        modHost.versionListsByProject.insert(
            QStringLiteral("proj-xyzwidgets"),
            QJsonArray{QJsonObject{
                {QStringLiteral("versionId"), QStringLiteral("ver-widgets-1")},
                {QStringLiteral("versionNumber"), QStringLiteral("2.0.0")},
                {QStringLiteral("versionType"), QStringLiteral("release")},
                {QStringLiteral("gameVersions"), QJsonArray{QStringLiteral("1.20.1")}},
                {QStringLiteral("loaders"), QJsonArray{QStringLiteral("fabric")}},
                {QStringLiteral("dependencies"),
                 QJsonArray{QJsonObject{{QStringLiteral("projectId"), fabricApiId},
                                        {QStringLiteral("versionId"), QString()},
                                        {QStringLiteral("dependencyType"),
                                         QStringLiteral("required")}}}}}});
        modHost.versionListsByProject.insert(
            fabricApiId, QJsonArray{QJsonObject{
                            {QStringLiteral("versionId"), QStringLiteral("ver-fapi-1")},
                            {QStringLiteral("versionNumber"), QStringLiteral("0.92.2")},
                            {QStringLiteral("versionType"), QStringLiteral("release")},
                            {QStringLiteral("gameVersions"),
                             QJsonArray{QStringLiteral("1.20.1")}},
                            {QStringLiteral("loaders"), QJsonArray{QStringLiteral("fabric")}},
                            {QStringLiteral("dependencies"), QJsonArray{}}}});

        // 2a：前置的项目号也在 targets 里 —— 换成 mod id 之后应当满足。
        resolveCollector.done = false;
        result = resolveEngine.invoke(callFor(
            QStringLiteral("mods.resolveCompatibleSet"),
            QJsonObject{{QStringLiteral("targets"),
                         QJsonArray{QJsonObject{{QStringLiteral("projectId"),
                                                 QStringLiteral("proj-xyzwidgets")},
                                                {QStringLiteral("modId"),
                                                 QStringLiteral("xyzwidgets")}},
                                    QJsonObject{{QStringLiteral("projectId"), fabricApiId},
                                                {QStringLiteral("modId"),
                                                 QStringLiteral("fabric-api")}}}}}));
        check(result.status == AgentToolResult::Status::ApprovalRequired,
              "模组工具：项目号映射用例先要确认");
        const AgentToolResult mappedPending = resolveEngine.resolveApproval(approvalIdOf(result), true);
        check(mappedPending.status == AgentToolResult::Status::Pending,
              "模组工具：批准后进入异步求解（项目号映射）");
        check(waitFor(resolveCollector), "模组工具：项目号映射的求解在时限内交付");
        check(resolveCollector.result.status == AgentToolResult::Status::Ok &&
                  resolveCollector.result.data.value(QStringLiteral("solved")).toBool(),
              "模组工具：依赖项目号换成 mod id 后判为满足，不报缺前置",
              resolveCollector.result.summary);
        check(resolveCollector.result.data.value(QStringLiteral("selectedVersions"))
                  .toObject()
                  .value(QStringLiteral("fabric-api"))
                  .toString() == QStringLiteral("0.92.2"),
              "模组工具：方案里给出前置选定的版本");

        // 2b：项目号换成 mod id 换不出来 —— 记 unknown_mapping，不判缺前置。
        modHost.versionListsByProject.insert(
            QStringLiteral("proj-solo"),
            QJsonArray{QJsonObject{
                {QStringLiteral("versionId"), QStringLiteral("ver-solo-1")},
                {QStringLiteral("versionNumber"), QStringLiteral("1.1.0")},
                {QStringLiteral("versionType"), QStringLiteral("release")},
                {QStringLiteral("gameVersions"), QJsonArray{QStringLiteral("1.20.1")}},
                {QStringLiteral("loaders"), QJsonArray{QStringLiteral("fabric")}},
                {QStringLiteral("dependencies"),
                 QJsonArray{QJsonObject{{QStringLiteral("projectId"), fabricApiId},
                                        {QStringLiteral("versionId"), QString()},
                                        {QStringLiteral("dependencyType"),
                                         QStringLiteral("required")}}}}}});
        resolveCollector.done = false;
        result = resolveEngine.invoke(callFor(
            QStringLiteral("mods.resolveCompatibleSet"),
            QJsonObject{{QStringLiteral("targets"),
                         QJsonArray{QJsonObject{{QStringLiteral("projectId"),
                                                 QStringLiteral("proj-solo")},
                                                {QStringLiteral("modId"),
                                                 QStringLiteral("solo-mod")}}}}}));
        check(result.status == AgentToolResult::Status::ApprovalRequired,
              "模组工具：换不出项目号的用例先要确认");
        const AgentToolResult unknownPending = resolveEngine.resolveApproval(approvalIdOf(result), true);
        check(unknownPending.status == AgentToolResult::Status::Pending,
              "模组工具：批准后进入异步求解（换不出项目号）");
        check(waitFor(resolveCollector), "模组工具：换不出项目号的求解在时限内交付");
        check(resolveCollector.result.status == AgentToolResult::Status::Ok &&
                  resolveCollector.result.data.value(QStringLiteral("solved")).toBool(),
              "模组工具：换不出 mod id 的项目号不判缺前置",
              resolveCollector.result.summary);
        const QJsonArray unknownMapping =
            resolveCollector.result.data.value(QStringLiteral("unknownMapping")).toArray();
        bool sawUnknown = false;
        for (const QJsonValue &value : unknownMapping) {
            if (value.toObject().value(QStringLiteral("projectId")).toString() == fabricApiId) {
                sawUnknown = true;
            }
        }
        check(sawUnknown, "模组工具：换不出 mod id 的项目号记进 unknown_mapping",
              QString::fromUtf8(QJsonDocument(unknownMapping).toJson(QJsonDocument::Compact)));
        check(resolveCollector.result.data.value(QStringLiteral("unsatisfiedConstraints"))
                  .toArray()
                  .isEmpty(),
              "模组工具：unknown_mapping 不写成未满足约束");

        // 2c：目标模组在目标版本下没有可用候选 —— 照常判无解，错误码是 no_solution。
        modHost.versionListsByProject.insert(
            QStringLiteral("proj-alpha"),
            QJsonArray{QJsonObject{
                {QStringLiteral("versionId"), QStringLiteral("ver-alpha-1")},
                {QStringLiteral("versionNumber"), QStringLiteral("1.0.0")},
                {QStringLiteral("versionType"), QStringLiteral("release")},
                {QStringLiteral("gameVersions"), QJsonArray{QStringLiteral("1.19.4")}},
                {QStringLiteral("loaders"), QJsonArray{QStringLiteral("fabric")}},
                {QStringLiteral("dependencies"), QJsonArray{}}}});
        resolveCollector.done = false;
        result = resolveEngine.invoke(callFor(
            QStringLiteral("mods.resolveCompatibleSet"),
            QJsonObject{{QStringLiteral("targets"),
                         QJsonArray{QJsonObject{{QStringLiteral("projectId"),
                                                 QStringLiteral("proj-alpha")},
                                                {QStringLiteral("modId"),
                                                 QStringLiteral("alpha-mod")}}}}}));
        check(result.status == AgentToolResult::Status::ApprovalRequired,
              "模组工具：无解用例先要确认");
        const AgentToolResult noSolutionPending =
            resolveEngine.resolveApproval(approvalIdOf(result), true);
        check(noSolutionPending.status == AgentToolResult::Status::Pending,
              "模组工具：批准后进入异步求解（无解）");
        check(waitFor(resolveCollector), "模组工具：无解的求解在时限内交付");
        check(resolveCollector.result.status == AgentToolResult::Status::Error,
              "模组工具：没有可用候选时报无解", resolveCollector.result.summary);
        const AgentToolError::Info noSolution =
            AgentToolError::describe(resolveCollector.result);
        check(noSolution.key == QStringLiteral("no_solution"),
              "模组工具：无解回 no_solution（换候选可以重试），不用终止性的错误码",
              noSolution.key);
        check(noSolution.retryable && !noSolution.terminal,
              "模组工具：no_solution 可重试且不是终结");
        check(!resolveCollector.result.data.value(QStringLiteral("unsatisfiedConstraints"))
                   .toArray()
                   .isEmpty(),
              "模组工具：无解时附上未满足的约束");

        // 2d：候选查询没能开始 —— 不是可重试的网络错。
        modHost.versionListStarts = false;
        resolveCollector.done = false;
        result = resolveEngine.invoke(callFor(
            QStringLiteral("mods.resolveCompatibleSet"),
            QJsonObject{{QStringLiteral("targets"),
                         QJsonArray{QJsonObject{{QStringLiteral("projectId"),
                                                 QStringLiteral("proj-alpha")},
                                                {QStringLiteral("modId"),
                                                 QStringLiteral("alpha-mod")}}}}}));
        check(result.status == AgentToolResult::Status::ApprovalRequired,
              "模组工具：查询没能开始的用例先要确认");
        const AgentToolResult notStartedPending =
            resolveEngine.resolveApproval(approvalIdOf(result), true);
        check(notStartedPending.status == AgentToolResult::Status::Pending &&
                  waitFor(resolveCollector),
              "模组工具：查询没能开始时也有终态");
        check(resolveCollector.result.data.value(QStringLiteral("errorCode")).toString() ==
                  QStringLiteral("missing_required_context"),
              "模组工具：候选查询没能开始回 missing_required_context",
              resolveCollector.result.data.value(QStringLiteral("errorCode")).toString());
        check(!AgentToolError::describe(resolveCollector.result).retryable,
              "模组工具：missing_required_context 不当作可重试");
        modHost.versionListStarts = true;
    }

    // 严格模式：每次都确认。
    AgentModToolEngine strictEngine(&launcher, &modHost,
                                    [](QString *) { return testContext(true); },
                                    QCoreApplication::instance());
    result = strictEngine.invoke(callFor(QStringLiteral("mods.analyzeCompatibility")));
    check(result.status == AgentToolResult::Status::ApprovalRequired,
          "模组工具：严格模式下平台查询每次都确认");
    strictEngine.cancelPending();

    // 文件校验：本地结果带 sha1 与损坏标记。
    const int platformCallsBeforeVerify = modHost.platformCalls;
    collector.done = false;
    result = engine.invoke(callFor(QStringLiteral("mods.verifyFiles")));
    check(result.status == AgentToolResult::Status::Pending, "模组工具：文件校验是异步工具");
    check(waitFor(collector), "模组工具：文件校验在时限内交付");
    check(collector.result.status == AgentToolResult::Status::Ok,
          "模组工具：文件校验成功", collector.result.summary);
    check(collector.result.data.value(QStringLiteral("corrupt")).toInt() == 1,
          "模组工具：校验数出 1 个损坏文件",
          QString::number(collector.result.data.value(QStringLiteral("corrupt")).toInt()));
    const QJsonArray verifiedFiles = collector.result.data.value(QStringLiteral("files")).toArray();
    bool sawSha1 = false;
    for (const QJsonValue &value : verifiedFiles) {
        const QJsonObject file = value.toObject();
        if (file.value(QStringLiteral("fileName")).toString() ==
                QStringLiteral("examplemod-1.2.0.jar") &&
            file.value(QStringLiteral("sha1")).toString().size() == 40) {
            sawSha1 = true;
        }
    }
    check(sawSha1, "模组工具：校验结果带 SHA-1");
    check(modHost.platformCalls == platformCallsBeforeVerify,
          "模组工具：platform=false 时校验不发平台请求");

    // ---------------------------------------------------------------- 核心文件修复
    modHost.resolveProblem.clear();
    collector.done = false;
    result = engine.invoke(callFor(QStringLiteral("instance.repairCore")));
    check(result.status == AgentToolResult::Status::ApprovalRequired,
          "模组工具：核心修复每次审批");
    const AgentToolResult repairApproved = engine.resolveApproval(approvalIdOf(result), true);
    check(repairApproved.status == AgentToolResult::Status::Pending,
          "模组工具：批准后开始修核心文件");
    check(waitFor(collector), "模组工具：核心修复在时限内交付");
    check(collector.result.status == AgentToolResult::Status::Ok,
          "模组工具：核心修复成功", collector.result.summary);
    check(modHost.repairCalls == 1, "模组工具：宿主被要求修核心文件");

    // ---------------------------------------------------------------- 依赖图
    {
        const AgentToolResult graphCall = engine.invoke(
            callFor(QStringLiteral("mods.dependencyGraph"),
                    QJsonObject{{QStringLiteral("modIds"),
                                 QJsonArray{QStringLiteral("examplemod")}},
                                {QStringLiteral("depth"), 2}}));
        check(graphCall.status == AgentToolResult::Status::Ok,
              "模组工具：mods.dependencyGraph 只读执行", graphCall.summary);
        check(graphCall.data.value(QStringLiteral("graphRef")).toString().startsWith(
                  QStringLiteral("graph-")),
              "模组工具：图带 graphRef",
              graphCall.data.value(QStringLiteral("graphRef")).toString());
        check(!graphCall.data.value(QStringLiteral("graphHash")).toString().isEmpty(),
              "模组工具：图带清单指纹");
        check(graphCall.data.value(QStringLiteral("nodeCount")).toInt() >= 1,
              "模组工具：图里有节点",
              QString::number(graphCall.data.value(QStringLiteral("nodeCount")).toInt()));

        const int directoryReads = launcher.modsDirectoryCalls;
        const auto subgraph = engine.invoke(callFor(
            QStringLiteral("mods.dependencyGraph"),
            {{QStringLiteral("depth"), 3},
             {QStringLiteral("graphRef"), graphCall.data.value(QStringLiteral("graphRef"))}}));
        check(subgraph.status == AgentToolResult::Status::Ok &&
                  launcher.modsDirectoryCalls == directoryReads,
              "模组工具：清单未变时筛选子图直接复用解析结果", subgraph.summary);

        // 指纹变旧：拿一个假的 graphRef 来问，必须拒绝而不是拿旧图凑合。
        const AgentToolResult stale = engine.invoke(
            callFor(QStringLiteral("mods.dependencyGraph"),
                    QJsonObject{{QStringLiteral("graphRef"), QStringLiteral("graph-deadbeef0000")}}));
        check(stale.status == AgentToolResult::Status::Error &&
                  stale.summary.contains(QStringLiteral("过期")),
              "模组工具：旧 graphRef 被拒", stale.summary);

        // 严格外发模式：mods.dependencyGraph 须先确认，批准后返回图数据。
        AgentModToolEngine strictGraphEngine(&launcher, &modHost,
                                             [](QString *) { return testContext(true); },
                                             QCoreApplication::instance());
        const AgentToolResult strictGraph = strictGraphEngine.invoke(
            callFor(QStringLiteral("mods.dependencyGraph"),
                    QJsonObject{{QStringLiteral("modIds"),
                                 QJsonArray{QStringLiteral("examplemod")}},
                                {QStringLiteral("depth"), 2}}));
        check(strictGraph.status == AgentToolResult::Status::ApprovalRequired,
              "模组工具：严格外发模式下 mods.dependencyGraph 需确认", strictGraph.summary);
        const AgentToolResult strictGraphApproved =
            strictGraphEngine.resolveApproval(approvalIdOf(strictGraph), true);
        check(strictGraphApproved.status == AgentToolResult::Status::Ok &&
                  strictGraphApproved.data.value(QStringLiteral("graphRef")).toString().startsWith(
                      QStringLiteral("graph-")) &&
                  strictGraphApproved.data.value(QStringLiteral("nodeCount")).toInt() >= 1,
              "模组工具：严格外发模式下 mods.dependencyGraph 批准后返回依赖图",
              strictGraphApproved.summary);
    }

    // ---------------------------------------------------------------- 问题列表：排序去重 + 分页
    {
        // 纯函数：排序（problem → warning → info）、去重、证据并集。
        const auto issue = [](const QString &type, const QString &severity, const QString &modId,
                              const QString &fileName, const QString &detail,
                              const QStringList &evidence) {
            AgentModCompat::Issue item;
            item.type = type;
            item.severity = severity;
            item.modId = modId;
            item.fileName = fileName;
            item.detail = detail;
            item.evidence = evidence;
            return item;
        };
        const QJsonArray merged = AgentModToolEngine::mergeIssues(
            {issue(QStringLiteral("missing_dependency"), QStringLiteral("warning"),
                   QStringLiteral("m1"), QStringLiteral("b.jar"), QStringLiteral("缺 x"),
                   {QStringLiteral("b")}),
             issue(QStringLiteral("missing_dependency"), QStringLiteral("warning"),
                   QStringLiteral("m1"), QStringLiteral("a.jar"), QStringLiteral("缺 x"),
                   {QStringLiteral("a"), QStringLiteral("c")}),
             issue(QStringLiteral("corrupt_file"), QStringLiteral("problem"), QString(),
                   QStringLiteral("c.jar"), QStringLiteral("读不动"), {}),
             issue(QStringLiteral("unknown"), QStringLiteral("info"), QString(),
                   QStringLiteral("d.jar"), QStringLiteral("没有声明"), {})});
        check(merged.size() == 3, "问题列表：按去重键合并成三条",
              QString::number(merged.size()));
        check(merged.at(0).toObject().value(QStringLiteral("severity")).toString() ==
                      QStringLiteral("problem") &&
                  merged.at(1).toObject().value(QStringLiteral("severity")).toString() ==
                      QStringLiteral("warning") &&
                  merged.at(2).toObject().value(QStringLiteral("severity")).toString() ==
                      QStringLiteral("info"),
              "问题列表：problem → warning → info 排序");
        const QJsonObject mergedWarn = merged.at(1).toObject();
        check(mergedWarn.value(QStringLiteral("occurrences")).toInt() == 2,
              "问题列表：合并条数写进 occurrences",
              QString::number(mergedWarn.value(QStringLiteral("occurrences")).toInt()));
        check(mergedWarn.value(QStringLiteral("fileNames")).toArray() ==
                  QJsonArray{QStringLiteral("b.jar"), QStringLiteral("a.jar")},
              "问题列表：多个文件合并后带 fileNames");
        check(mergedWarn.value(QStringLiteral("evidenceBasis")).toArray() ==
                  QJsonArray{QStringLiteral("b"), QStringLiteral("a"), QStringLiteral("c")},
              "问题列表：evidenceBasis 取并集、保持先后顺序",
              QString::fromUtf8(QJsonDocument(mergedWarn.value(QStringLiteral("evidenceBasis"))
                                                  .toArray())
                                    .toJson(QJsonDocument::Compact)));
    }
    {
        // 25 条去重后的问题（两组重复、三种严重度）：分析只回前 20 条，其余用 mods.listIssues 翻页。
        QTemporaryDir manyTemp;
        check(manyTemp.isValid(), "问题分页：临时目录可建");
        const QString manyDir = manyTemp.filePath(QStringLiteral("mods"));
        QDir().mkpath(manyDir);
        FakeLauncherHost manyLauncher;
        manyLauncher.modsDirectoryPath = manyDir;
        const auto addJar = [&](const QString &name, const QByteArray &fabricJson) {
            const QString path = manyDir + QLatin1Char('/') + name;
            check(makeFakeJar(path, {{QStringLiteral("fabric.mod.json"), fabricJson}}),
                  "问题分页：造出测试 JAR", name);
            AgentHostModEntry entry;
            entry.fileName = name;
            entry.enabled = true;
            entry.bytes = QFileInfo(path).size();
            entry.path = path;
            manyLauncher.modEntries.append(entry);
        };
        // 第一组重复：同一个 mod id 的两份 jar，同样的游戏版本声明 → 合并成一条 incompatible_version。
        addJar(QStringLiteral("dupe-a.jar"),
               QByteArrayLiteral(R"({"id":"dupe-mod","version":"1.0.0",
                                     "depends":{"minecraft":"<1.19"}})"));
        addJar(QStringLiteral("dupe-b.jar"),
               QByteArrayLiteral(R"({"id":"dupe-mod","version":"1.0.0",
                                     "depends":{"minecraft":"<1.19"}})"));
        // 第二组重复：同一个 mod id 的两份 jar，同样的缺失前置 → 合并成一条 missing_dependency。
        addJar(QStringLiteral("dupe2-a.jar"),
               QByteArrayLiteral(R"({"id":"dupe2","version":"1.0.0",
                                     "depends":{"minecraft":">=1.20","libs2":"*"}})"));
        addJar(QStringLiteral("dupe2-b.jar"),
               QByteArrayLiteral(R"({"id":"dupe2","version":"1.0.0",
                                     "depends":{"minecraft":">=1.20","libs2":"*"}})"));
        // 一条 warning：同一个 id 的两份文件都停用。只造这一条，别的 jar 各带自己的问题。
        const auto addDisabledJar = [&](const QString &name) {
            const QString path = manyDir + QLatin1Char('/') + name;
            check(makeFakeJar(path, {{QStringLiteral("fabric.mod.json"),
                                      QByteArrayLiteral(R"({"id":"dupe-off","version":"1.0.0"})")}}),
                  "问题分页：造出停用的测试 JAR", name);
            AgentHostModEntry entry;
            entry.fileName = name;
            entry.enabled = false;
            entry.bytes = QFileInfo(path).size();
            entry.path = path;
            manyLauncher.modEntries.append(entry);
        };
        addDisabledJar(QStringLiteral("off-a.jar"));
        addDisabledJar(QStringLiteral("off-b.jar"));
        // 一条 info：zip 是好的，但没有可识别的模组声明。
        const QString bareJar = manyDir + QStringLiteral("/nodecl.jar");
        check(makeFakeJar(bareJar, {{QStringLiteral("data/x.txt"), QByteArrayLiteral("x")}}),
              "问题分页：造出没有声明的 JAR");
        {
            AgentHostModEntry entry;
            entry.fileName = QStringLiteral("nodecl.jar");
            entry.enabled = true;
            entry.bytes = QFileInfo(bareJar).size();
            entry.path = bareJar;
            manyLauncher.modEntries.append(entry);
        }
        // 一个坏文件：读不出 zip。
        const QString brokenJar = manyDir + QStringLiteral("/broken.jar");
        writeFile(brokenJar, QByteArrayLiteral("this is not a zip"));
        {
            AgentHostModEntry entry;
            entry.fileName = QStringLiteral("broken.jar");
            entry.enabled = true;
            entry.bytes = QFileInfo(brokenJar).size();
            entry.path = brokenJar;
            manyLauncher.modEntries.append(entry);
        }
        // 其余 problem 由三个"多问题" jar 凑齐：每个带 Java 版本声明 + 若干缺失前置。
        addJar(QStringLiteral("multi-a.jar"),
               QByteArrayLiteral(R"({"id":"multi-a","version":"1.0.0",
                                     "depends":{"minecraft":">=1.20","java":">=21",
                                                "lib-a":"*","lib-b":"*","lib-c":"*","lib-d":"*"}})"));
        addJar(QStringLiteral("multi-b.jar"),
               QByteArrayLiteral(R"({"id":"multi-b","version":"1.0.0",
                                     "depends":{"minecraft":">=1.20","java":">=21",
                                                "lib-e":"*","lib-f":"*","lib-g":"*","lib-h":"*"}})"));
        addJar(QStringLiteral("multi-c.jar"),
               QByteArrayLiteral(R"({"id":"multi-c","version":"1.0.0",
                                     "depends":{"minecraft":">=1.20","java":">=21",
                                                "lib-i":"*","lib-j":"*","lib-k":"*","lib-m":"*"}})"));
        addJar(QStringLiteral("multi-d.jar"),
               QByteArrayLiteral(R"({"id":"multi-d","version":"1.0.0",
                                     "depends":{"minecraft":">=1.20",
                                                "lib-n":"*","lib-o":"*","lib-p":"*"}})"));

        FakeModHost manyModHost;
        // 实例号可变：用来验证"换了实例，同一个 graphRef 不作数"。
        QString manyInstanceId = testContext().instanceId;
        AgentModToolEngine manyEngine(&manyLauncher, &manyModHost,
                                      [&manyInstanceId](QString *) {
                                          AgentToolContext context = testContext();
                                          context.instanceId = manyInstanceId;
                                          return context;
                                      },
                                      QCoreApplication::instance());
        QTemporaryDir artifactRoot;
        check(artifactRoot.isValid(), "兼容性分析：artifact 测试目录可用");
        AgentArtifactStore artifacts(artifactRoot.path());
        manyEngine.setArtifactStore(&artifacts);
        Collector manyCollector;
        manyCollector.attach(&manyEngine);
        const AgentToolResult started = manyEngine.invoke(
            callFor(QStringLiteral("mods.analyzeCompatibility"),
                    QJsonObject{{QStringLiteral("offline"), true}}));
        check(started.status == AgentToolResult::Status::Pending,
              "问题分页：兼容分析是异步工具", started.summary);
        check(waitFor(manyCollector), "问题分页：分析在时限内交付");
        check(manyCollector.result.status == AgentToolResult::Status::Ok,
              "问题分页：分析成功", manyCollector.result.summary);
        const QJsonObject analysisData = manyCollector.result.data;
        const QJsonObject counts = analysisData.value(QStringLiteral("counts")).toObject();
        check(counts.value(QStringLiteral("problem")).toInt() +
                  counts.value(QStringLiteral("warning")).toInt() +
                  counts.value(QStringLiteral("info")).toInt() == 25,
              "问题分页：分类计数与去重后的总数一致");
        QString fileList;
        check(!analysisData.contains(QStringLiteral("files")) &&
                  artifacts.readModel(testContext().sessionId,
                                      analysisData.value(QStringLiteral("filesArtifactId")).toString(),
                                      0, 32000, &fileList) &&
                  QJsonDocument::fromJson(fileList.toUtf8()).array().size() ==
                      manyLauncher.modEntries.size(),
              "兼容性分析：正文保留问题，完整文件清单可从 artifact 读取");
        const QJsonArray firstPage = analysisData.value(QStringLiteral("issues")).toArray();
        check(firstPage.size() == 20, "问题分页：分析只回前 20 条",
              QString::number(firstPage.size()));
        check(analysisData.value(QStringLiteral("issueTotal")).toInt() == 25,
              "问题分页：issueTotal 是去重后的总数",
              QString::number(analysisData.value(QStringLiteral("issueTotal")).toInt()));
        check(analysisData.value(QStringLiteral("nextOffset")).toInt() == 20,
              "问题分页：还有下一页时 nextOffset 是 20",
              QString::number(analysisData.value(QStringLiteral("nextOffset")).toInt()));
        bool allProblem = true;
        for (const QJsonValue &value : firstPage) {
            if (value.toObject().value(QStringLiteral("severity")).toString() !=
                QStringLiteral("problem")) {
                allProblem = false;
            }
        }
        check(allProblem, "问题分页：前 20 条都是 problem（严重度排序在前）");
        const QString graphRef = analysisData.value(QStringLiteral("graphRef")).toString();
        check(graphRef.startsWith(QStringLiteral("graph-")),
              "问题分页：分析给出 graphRef", graphRef);

        // 合并过的那两条：fileNames 去重、occurrences 记合并条数、evidenceBasis 还在。
        bool sawMergedVersion = false;
        bool sawMergedDependency = false;
        for (const QJsonValue &value : firstPage) {
            const QJsonObject item = value.toObject();
            const QString type = item.value(QStringLiteral("type")).toString();
            const QStringList names = [&item] {
                QStringList list;
                for (const QJsonValue &name : item.value(QStringLiteral("fileNames")).toArray()) {
                    list.append(name.toString());
                }
                return list;
            }();
            if (type == QStringLiteral("incompatible_version") &&
                item.value(QStringLiteral("modId")).toString() == QStringLiteral("dupe-mod")) {
                sawMergedVersion =
                    item.value(QStringLiteral("occurrences")).toInt() == 2 &&
                    names.size() == 2 && names.contains(QStringLiteral("dupe-a.jar")) &&
                    names.contains(QStringLiteral("dupe-b.jar")) &&
                    !item.value(QStringLiteral("evidenceBasis")).toArray().isEmpty();
            }
            if (type == QStringLiteral("missing_dependency") &&
                item.value(QStringLiteral("modId")).toString() == QStringLiteral("dupe2")) {
                sawMergedDependency =
                    item.value(QStringLiteral("occurrences")).toInt() == 2 && names.size() == 2 &&
                    item.value(QStringLiteral("evidenceBasis")).toArray() ==
                        QJsonArray{QStringLiteral("libs2")};
            }
        }
        check(sawMergedVersion, "问题分页：重复的 incompatible_version 合并成一条并带证据");
        check(sawMergedDependency, "问题分页：重复的 missing_dependency 合并成一条并带证据");

        // 第二页：剩下的 5 条，nextOffset 为 null。
        // 翻页只列一次目录（`mods()`），不取 mods 目录、不解析 jar。
        const int modsCallsBefore = manyLauncher.modsCalls;
        const int dirCallsBefore = manyLauncher.modsDirectoryCalls;
        const AgentToolResult secondPage = manyEngine.invoke(callFor(
            QStringLiteral("mods.listIssues"),
            QJsonObject{{QStringLiteral("graphRef"), graphRef},
                        {QStringLiteral("offset"), 20}}));
        check(secondPage.status == AgentToolResult::Status::Ok,
              "问题分页：mods.listIssues 只读执行", secondPage.summary);
        const QJsonArray rest = secondPage.data.value(QStringLiteral("issues")).toArray();
        check(rest.size() == 5, "问题分页：offset=20 取到剩下的 5 条",
              QString::number(rest.size()));
        check(secondPage.summary.contains(QStringLiteral("设为 0")),
              "问题分页：较短的后续页提示默认从首页读取");
        check(secondPage.data.value(QStringLiteral("issueTotal")).toInt() == 25,
              "问题分页：第二页同样给 issueTotal");
        check(secondPage.data.value(QStringLiteral("nextOffset")).isNull(),
              "问题分页：没有下一页时 nextOffset 是 null");
        check(secondPage.data.value(QStringLiteral("graphRef")).toString() == graphRef,
              "问题分页：返回同一个 graphRef");
        bool sawWarning = false;
        bool sawInfo = false;
        for (const QJsonValue &value : rest) {
            if (value.toObject().value(QStringLiteral("severity")).toString() ==
                QStringLiteral("warning")) {
                sawWarning = true;
            }
            if (value.toObject().value(QStringLiteral("severity")).toString() ==
                QStringLiteral("info")) {
                sawInfo = true;
            }
        }
        check(sawWarning && sawInfo, "问题分页：后一页带 warning 与 info（三种严重度都在）");
        check(secondPage.summary.contains(QStringLiteral("本页 5 条")) &&
                  secondPage.summary.contains(QStringLiteral("共 25 条")),
              "问题分页：摘要给本页条数与总数，不带从 0 起的偏移量", secondPage.summary);
        check(manyLauncher.modsCalls == modsCallsBefore + 1 &&
                  manyLauncher.modsDirectoryCalls == dirCallsBefore,
              "问题分页：翻页只列一次目录，不重新扫盘扫 jar",
              QStringLiteral("mods=%1 dir=%2")
                  .arg(manyLauncher.modsCalls - modsCallsBefore)
                  .arg(manyLauncher.modsDirectoryCalls - dirCallsBefore));

        // 过期 / 不存在的 graphRef：报作废，让人重新分析。
        const AgentToolResult staleIssues = manyEngine.invoke(callFor(
            QStringLiteral("mods.listIssues"),
            QJsonObject{{QStringLiteral("graphRef"), QStringLiteral("graph-deadbeef0000")}}));
        check(staleIssues.status == AgentToolResult::Status::Error &&
                  staleIssues.summary.contains(QStringLiteral("过期")),
              "问题分页：过期 graphRef 被拒并让人重新分析", staleIssues.summary);
        check(manyLauncher.modsCalls == modsCallsBefore + 1 &&
                  manyLauncher.modsDirectoryCalls == dirCallsBefore,
              "问题分页：graphRef 对不上时直接拒绝，一个目录都不列");

        // 分析之后模组清单变了：同一个 graphRef 也必须报过期，不能拿旧问题当现状。
        AgentHostModEntry lateEntry;
        lateEntry.fileName = QStringLiteral("late.jar");
        lateEntry.enabled = true;
        lateEntry.bytes = 4096;
        lateEntry.path = manyDir + QStringLiteral("/late.jar");
        manyLauncher.modEntries.append(lateEntry);
        const AgentToolResult grownIssues = manyEngine.invoke(callFor(
            QStringLiteral("mods.listIssues"),
            QJsonObject{{QStringLiteral("graphRef"), graphRef},
                        {QStringLiteral("offset"), 20}}));
        check(grownIssues.status == AgentToolResult::Status::Error &&
                  grownIssues.summary.contains(QStringLiteral("问题列表已过期或不存在")),
              "问题分页：分析后新增模组，原 graphRef 翻页报过期", grownIssues.summary);
        manyLauncher.modEntries.removeLast();
        // 清单回到分析时那份：同一个 graphRef 又能翻页（作废只因清单变了，不是一次性的）。
        const AgentToolResult backToNormal = manyEngine.invoke(callFor(
            QStringLiteral("mods.listIssues"),
            QJsonObject{{QStringLiteral("graphRef"), graphRef},
                        {QStringLiteral("offset"), 20}}));
        check(backToNormal.status == AgentToolResult::Status::Ok &&
                  backToNormal.data.value(QStringLiteral("issues")).toArray().size() == 5,
              "问题分页：清单恢复原样后同一 graphRef 仍能翻页", backToNormal.summary);

        // 删掉一个模组同样算清单变了。
        const AgentHostModEntry droppedEntry = manyLauncher.modEntries.takeLast();
        const AgentToolResult shrunkIssues = manyEngine.invoke(callFor(
            QStringLiteral("mods.listIssues"),
            QJsonObject{{QStringLiteral("graphRef"), graphRef}}));
        check(shrunkIssues.status == AgentToolResult::Status::Error &&
                  shrunkIssues.summary.contains(QStringLiteral("问题列表已过期或不存在")),
              "问题分页：分析后删掉模组，原 graphRef 报过期", shrunkIssues.summary);
        manyLauncher.modEntries.append(droppedEntry);

        // 启用状态变了也算清单变了。
        manyLauncher.modEntries.last().enabled = false;
        const AgentToolResult toggledIssues = manyEngine.invoke(callFor(
            QStringLiteral("mods.listIssues"),
            QJsonObject{{QStringLiteral("graphRef"), graphRef}}));
        check(toggledIssues.status == AgentToolResult::Status::Error &&
                  toggledIssues.summary.contains(QStringLiteral("问题列表已过期或不存在")),
              "问题分页：分析后启停变了，原 graphRef 报过期", toggledIssues.summary);
        manyLauncher.modEntries.last().enabled = true;

        // 换了实例：清单一样也不能拿旧缓存翻页（问题列表是绑实例分析的）。
        manyInstanceId = QStringLiteral("1.20.1-fabric-other");
        const AgentToolResult otherInstanceIssues = manyEngine.invoke(callFor(
            QStringLiteral("mods.listIssues"),
            QJsonObject{{QStringLiteral("graphRef"), graphRef}}));
        check(otherInstanceIssues.status == AgentToolResult::Status::Error &&
                  otherInstanceIssues.summary.contains(QStringLiteral("问题列表已过期或不存在")),
              "问题分页：换了实例，原 graphRef 报过期", otherInstanceIssues.summary);
        manyInstanceId = testContext().instanceId;
        const AgentToolResult sameInstanceIssues = manyEngine.invoke(callFor(
            QStringLiteral("mods.listIssues"),
            QJsonObject{{QStringLiteral("graphRef"), graphRef}}));
        check(sameInstanceIssues.status == AgentToolResult::Status::Ok,
              "问题分页：回到原实例仍能翻页", sameInstanceIssues.summary);

        // 严格外发模式：mods.listIssues 须先确认，批准后返回分页问题。
        AgentModToolEngine strictIssuesEngine(&manyLauncher, &manyModHost,
                                              [](QString *) { return testContext(true); },
                                              QCoreApplication::instance());
        Collector strictIssuesCollector;
        strictIssuesCollector.attach(&strictIssuesEngine);
        const AgentToolResult strictAnalyzed = strictIssuesEngine.invoke(
            callFor(QStringLiteral("mods.analyzeCompatibility"),
                    QJsonObject{{QStringLiteral("offline"), true}}));
        check(strictAnalyzed.status == AgentToolResult::Status::Pending &&
                  waitFor(strictIssuesCollector) &&
                  strictIssuesCollector.result.status == AgentToolResult::Status::Ok,
              "问题分页：严格外发下离线分析生成缓存");
        const QString strictGraphRef =
            strictIssuesCollector.result.data.value(QStringLiteral("graphRef")).toString();
        const AgentToolResult strictPage = strictIssuesEngine.invoke(callFor(
            QStringLiteral("mods.listIssues"),
            QJsonObject{{QStringLiteral("graphRef"), strictGraphRef},
                        {QStringLiteral("offset"), 20}}));
        check(strictPage.status == AgentToolResult::Status::ApprovalRequired,
              "问题分页：严格外发模式下 mods.listIssues 需确认", strictPage.summary);
        const AgentToolResult strictPageApproved =
            strictIssuesEngine.resolveApproval(approvalIdOf(strictPage), true);
        check(strictPageApproved.status == AgentToolResult::Status::Ok &&
                  strictPageApproved.data.value(QStringLiteral("issues")).toArray().size() == 5 &&
                  strictPageApproved.data.value(QStringLiteral("issueTotal")).toInt() == 25,
              "问题分页：严格外发模式下 mods.listIssues 批准后返回剩余条目",
              strictPageApproved.summary);
    }

    // ---------------------------------------------------------------- 版本列表（不含下载地址）
    {
        modHost.versionList = QJsonArray{
            QJsonObject{{QStringLiteral("versionId"), QStringLiteral("ver-2")},
                        {QStringLiteral("versionNumber"), QStringLiteral("2.0.0")},
                        {QStringLiteral("files"),
                         QJsonArray{QJsonObject{{QStringLiteral("fileName"),
                                                 QStringLiteral("example-2.0.0.jar")},
                                                {QStringLiteral("primary"), true},
                                                {QStringLiteral("sha1"),
                                                 QStringLiteral("aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa")}}}},
                        {QStringLiteral("dependencies"),
                         QJsonArray{QJsonObject{{QStringLiteral("projectId"),
                                                 QStringLiteral("required-lib")},
                                                {QStringLiteral("dependencyType"),
                                                 QStringLiteral("required")}}}}}};
        collector.done = false;
        collector.result = {};
        AgentToolResult listed = engine.invoke(callFor(
            QStringLiteral("mods.listVersions"),
            QJsonObject{{QStringLiteral("projectId"), QStringLiteral("proj-example")}}));
        check(listed.status == AgentToolResult::Status::ApprovalRequired,
              "模组工具：查版本列表要确认", listed.summary);
        listed = engine.resolveApproval(approvalIdOf(listed), true);
        check(listed.status == AgentToolResult::Status::Pending,
              "模组工具：批准后进入异步查询", listed.summary);
        check(waitFor(collector), "模组工具：版本列表在时限内交付");
        check(collector.result.status == AgentToolResult::Status::Ok,
              "模组工具：版本列表成功", collector.result.summary);
        const QJsonArray versions =
            collector.result.data.value(QStringLiteral("versions")).toArray();
        check(versions.size() == 1, "模组工具：回一条版本",
              QString::number(versions.size()));
        const QJsonObject first = versions.at(0).toObject();
        check(first.value(QStringLiteral("versionId")).toString() == QStringLiteral("ver-2"),
              "模组工具：版本 id 原样给出");
        const QJsonObject file = first.value(QStringLiteral("files")).toArray().at(0).toObject();
        check(!file.contains(QStringLiteral("url")),
              "★★★★ 版本列表**不返回下载地址**（地址只在 installFix 里本地解析）");
        check(file.value(QStringLiteral("primary")).toBool() &&
                  !file.value(QStringLiteral("sha1")).toString().isEmpty(),
              "模组工具：文件带主文件标记与哈希");
        const QJsonObject dep = first.value(QStringLiteral("dependencies")).toArray().at(0).toObject();
        check(dep.value(QStringLiteral("dependencyType")).toString() == QStringLiteral("required"),
              "模组工具：依赖带类型");

        const int fetched = modHost.versionListCalls;
        const AgentToolResult cached = engine.invoke(callFor(
            QStringLiteral("mods.listVersions"),
            QJsonObject{{QStringLiteral("projectId"), QStringLiteral("proj-example")},
                        {QStringLiteral("limit"), 1},
                        {QStringLiteral("cursor"), QStringLiteral("1")}}));
        check(cached.status == AgentToolResult::Status::Ok &&
                  cached.data.value(QStringLiteral("versions")).toArray().isEmpty() &&
                  modHost.versionListCalls == fetched,
              "模组工具：同一项目改变 limit 或 cursor 直接从缓存分页", cached.summary);

        modHost.versionListStatus = 404;
        modHost.versionListProblem = QStringLiteral("HTTP 404");
        modHost.versionListsByProject.insert(QStringLiteral("missing-project"), QJsonArray{});
        collector.done = false;
        const auto missingApproval = engine.invoke(callFor(
            QStringLiteral("mods.listVersions"),
            {{QStringLiteral("projectId"), QStringLiteral("missing-project")}}));
        engine.resolveApproval(approvalIdOf(missingApproval), true);
        check(waitFor(collector) &&
                  collector.result.data.value(QStringLiteral("errorCode")) ==
                      QLatin1String("invalid_arguments"),
              "模组工具：平台 404 提示更正项目参数", collector.result.summary);
        modHost.versionListStatus = 200;
        modHost.versionListProblem.clear();

        // #240：「无法开始查询版本列表」不是宿主的真实原因。宿主写明的原因要照实回给模型，
        // 模型才分得清"版本认不出"和"网络没通"。
        modHost.versionListStarts = false;
        modHost.versionListStartProblem =
            QStringLiteral("实例的 Minecraft 版本来源互相矛盾，已停止查询版本列表。");
        const AgentToolResult notStartedApproval = engine.invoke(callFor(
            QStringLiteral("mods.listVersions"),
            QJsonObject{{QStringLiteral("projectId"), QStringLiteral("not-started")}}));
        check(notStartedApproval.status == AgentToolResult::Status::ApprovalRequired,
              "模组工具：查询没能开始的用例仍先要确认", notStartedApproval.summary);
        const AgentToolResult notStarted =
            engine.resolveApproval(approvalIdOf(notStartedApproval), true);
        check(notStarted.status == AgentToolResult::Status::Error,
              "模组工具：查询没能开始时是一次错误结果", notStarted.summary);
        check(notStarted.summary == modHost.versionListStartProblem,
              "模组工具：重用宿主写下的原因，不换成笼统的一句", notStarted.summary);
        check(notStarted.error.message == modHost.versionListStartProblem &&
                  !notStarted.summary.contains(QStringLiteral("无法开始查询版本列表")),
              "模组工具：错误正文同样照实", notStarted.error.message);
        // 宿主什么也没说时仍给一句兜底，不把空串当结果交出去。
        modHost.versionListStartProblem.clear();
        const AgentToolResult noReasonApproval = engine.invoke(callFor(
            QStringLiteral("mods.listVersions"),
            QJsonObject{{QStringLiteral("projectId"), QStringLiteral("not-started")}}));
        const AgentToolResult noReason =
            engine.resolveApproval(approvalIdOf(noReasonApproval), true);
        check(noReasonApproval.status == AgentToolResult::Status::ApprovalRequired,
              "模组工具：兜底文案的用例也先要确认", noReasonApproval.summary);
        check(noReason.status == AgentToolResult::Status::Error &&
                  noReason.summary == QStringLiteral("无法开始查询版本列表。"),
              "模组工具：宿主没写原因时保留兜底文案", noReason.summary);
        modHost.versionListStarts = true;
    }

    // #240：按哈希认领与候选求解的"没能开始"同样回宿主的原因。
    {
        modHost.platformStarts = false;
        modHost.platformStartProblem =
            QStringLiteral("无法识别此实例的 Minecraft 版本，已停止解析下载地址。");
        const AgentToolResult claimNotStarted = resolveEngine.invoke(callFor(
            QStringLiteral("mods.resolveProject"),
            QJsonObject{{QStringLiteral("modId"), QStringLiteral("examplemod")}}));
        check(claimNotStarted.status == AgentToolResult::Status::ApprovalRequired,
              "模组工具：认领没能开始前仍先要确认", claimNotStarted.summary);
        const AgentToolResult claimNotStartedDone =
            resolveEngine.resolveApproval(approvalIdOf(claimNotStarted), true);
        check(claimNotStartedDone.status == AgentToolResult::Status::Error &&
                  claimNotStartedDone.summary == modHost.platformStartProblem,
              "模组工具：认领没能开始时回宿主的原因", claimNotStartedDone.summary);

        // 候选求解：同一句原因要进求解的错误结果，而不是「无法开始查询可用版本」。
        modHost.versionListStarts = false;
        modHost.versionListStartProblem =
            QStringLiteral("实例的 Minecraft 版本来源互相矛盾，已停止查询版本列表。");
        resolveCollector.done = false;
        const AgentToolResult solveNotStarted = resolveEngine.invoke(callFor(
            QStringLiteral("mods.resolveCompatibleSet"),
            QJsonObject{{QStringLiteral("targets"),
                         QJsonArray{QJsonObject{{QStringLiteral("projectId"),
                                                 QStringLiteral("proj-sodium")},
                                                {QStringLiteral("modId"),
                                                 QStringLiteral("sodium")}}}}}));
        check(solveNotStarted.status == AgentToolResult::Status::ApprovalRequired,
              "模组工具：候选求解没能开始前仍先要确认");
        const AgentToolResult solveNotStartedDone =
            resolveEngine.resolveApproval(approvalIdOf(solveNotStarted), true);
        check(solveNotStartedDone.status == AgentToolResult::Status::Pending &&
                  waitFor(resolveCollector),
              "模组工具：候选求解没能开始时也有终态");
        check(resolveCollector.result.status == AgentToolResult::Status::Error &&
                  resolveCollector.result.summary == modHost.versionListStartProblem,
              "模组工具：候选求解没能开始时回宿主的原因",
              resolveCollector.result.summary);
        modHost.versionListStarts = true;
        modHost.versionListStartProblem.clear();
        modHost.platformStarts = true;
        modHost.platformStartProblem.clear();
    }

    // ---------------------------------------------------------------- 安装修复
    AgentWorkspaceStore workspaces;
    AgentWorkspaceRecord workspace;
    workspace.id = AgentWorkspaceStore::newId();
    workspace.sourceInstanceId = testContext().instanceId;
    workspace.versionId = AgentWorkspaceStore::newVersionId(workspace.id);
    workspace.rootPath = workspaces.workspaceRoot(workspace.id);
    workspace.status = QStringLiteral("ready");
    QDir().mkpath(workspace.rootPath + QStringLiteral("/versions/") + workspace.versionId +
                  QStringLiteral("/mods"));
    QString problem;
    check(workspaces.create(workspace, &problem), "模组工具：建测试工作区", problem);
    AgentRepairTransactionStore transactions;
    AgentRepairTransactionRecord record;
    record.id = AgentRepairTransactionStore::newId();
    record.instanceId = testContext().instanceId;
    record.workspaceId = workspace.id;
    record.state = QStringLiteral("ready");
    record.scopes = QStringList{QStringLiteral("mods")};
    check(transactions.create(record, &problem), "模组工具：建测试事务", problem);

    // 没有事务时拒绝。
    result = engine.invoke(callFor(
        QStringLiteral("mods.installFix"),
        QJsonObject{{QStringLiteral("projectId"), QStringLiteral("proj-fixed")},
                    {QStringLiteral("workspaceId"), QStringLiteral("ws-unknown")}}));
    check(result.status == AgentToolResult::Status::Error,
          "模组工具：未知工作区时拒绝安装");
    check(result.data.value(QStringLiteral("errorCode")).toString() ==
              QStringLiteral("not_found"),
          "阶段 C：未知工作区报 not_found（不是一律 unknown）",
          result.data.value(QStringLiteral("errorCode")).toString());

    const QByteArray body = QByteArrayLiteral("fixed-mod-bytes");
    modHost.resolvedTarget.projectId = QStringLiteral("proj-fixed");
    modHost.resolvedTarget.versionId = QStringLiteral("ver-1");
    modHost.resolvedTarget.versionNumber = QStringLiteral("1.2.1");
    modHost.resolvedTarget.fileName = QStringLiteral("fixedmod-1.2.1.jar");
    modHost.resolvedTarget.url = QStringLiteral("https://cdn.example.invalid/fixedmod.jar");
    modHost.resolvedTarget.sha1 = sha1Of(body);
    modHost.resolvedTarget.size = body.size();
    modHost.downloadBody = body;
    modHost.downloadSha1Override.clear();
    modHost.resolveCalls = 0;
    modHost.downloadCalls = 0;
    collector.done = false;
    result = engine.invoke(callFor(
        QStringLiteral("mods.installFix"),
        QJsonObject{{QStringLiteral("projectId"), QStringLiteral("proj-fixed")},
                    {QStringLiteral("versionId"), QStringLiteral("ver-1")},
                    {QStringLiteral("expectedSha1"), sha1Of(body)},
                    {QStringLiteral("workspaceId"), workspace.id}}));
    check(result.status == AgentToolResult::Status::ApprovalRequired,
          "模组工具：安装修复每次审批");
    const AgentToolResult installApproved =
        engine.resolveApproval(approvalIdOf(result), true);
    check(installApproved.status == AgentToolResult::Status::Pending,
          "模组工具：批准后开始解析与下载");
    check(waitFor(collector), "模组工具：安装修复在时限内交付");
    check(collector.result.status == AgentToolResult::Status::Ok,
          "模组工具：安装修复成功", collector.result.summary);
    check(modHost.resolveCalls == 1 && modHost.downloadCalls == 1,
          "模组工具：解析一次、下载一次");
    const QString installedPath = workspace.rootPath + QStringLiteral("/versions/") +
                                  workspace.versionId +
                                  QStringLiteral("/mods/fixedmod-1.2.1.jar");
    check(QFileInfo::exists(installedPath), "模组工具：文件写进了工作区 mods/");
    {
        QFile installedFile(installedPath);
        check(installedFile.open(QIODevice::ReadOnly) && installedFile.readAll() == body,
              "模组工具：工作区文件内容与下载一致");
    }
    check(collector.result.data.value(QStringLiteral("transactionId")).toString() == record.id,
          "模组工具：报告里带事务 id");

    // 哈希不一致：整批失败，工作区不变。
    check(QDir(workspace.rootPath + QStringLiteral("/versions/") + workspace.versionId +
               QStringLiteral("/mods"))
              .removeRecursively(),
          "模组工具：清掉工作区里的旧文件");
    modHost.downloadBody = QByteArrayLiteral("other-bytes");
    modHost.downloadSha1Override = QStringLiteral("0000000000000000000000000000000000000000");
    collector.done = false;
    result = engine.invoke(callFor(
        QStringLiteral("mods.installFix"),
        QJsonObject{{QStringLiteral("projectId"), QStringLiteral("proj-fixed")},
                    {QStringLiteral("workspaceId"), workspace.id}}));
    check(result.status == AgentToolResult::Status::ApprovalRequired,
          "模组工具：第二次安装同样审批");
    engine.resolveApproval(approvalIdOf(result), true);
    check(waitFor(collector), "模组工具：哈希不一致时在时限内交付失败");
    check(collector.result.status == AgentToolResult::Status::Error,
          "模组工具：哈希不一致整批失败", collector.result.summary);
    check(!QFileInfo::exists(workspace.rootPath + QStringLiteral("/versions/") +
                             workspace.versionId +
                             QStringLiteral("/mods/fixedmod-1.2.1.jar")),
          "模组工具：失败时工作区没有这个文件");

    // 缺前置在平台找不到时整批停止。
    modHost.downloadBody = body;
    modHost.downloadSha1Override.clear();
    modHost.resolvedTarget.sha1 = sha1Of(body);
    modHost.resolveProblem = QStringLiteral("平台找不到这个前置");
    collector.done = false;
    result = engine.invoke(callFor(
        QStringLiteral("mods.installFix"),
        QJsonObject{{QStringLiteral("projectId"), QStringLiteral("proj-fixed")},
                    {QStringLiteral("workspaceId"), workspace.id}}));
    engine.resolveApproval(approvalIdOf(result), true);
    check(waitFor(collector), "模组工具：前置缺失时在时限内交付失败");
    check(collector.result.status == AgentToolResult::Status::Error,
          "模组工具：前置缺失整批失败", collector.result.summary);
    check(!QFileInfo::exists(workspace.rootPath + QStringLiteral("/versions/") +
                             workspace.versionId +
                             QStringLiteral("/mods/fixedmod-1.2.1.jar")),
          "模组工具：前置失败时工作区没有这个文件");

    // 事务活动期间拒绝核心修复。
    result = engine.invoke(callFor(QStringLiteral("instance.repairCore")));
    check(result.status == AgentToolResult::Status::Error,
          "模组工具：事务活动期间拒绝核心修复", result.summary);
    check(result.data.value(QStringLiteral("errorCode")).toString() ==
              QStringLiteral("transaction_conflict"),
          "阶段 C：事务占用时核心修复报 transaction_conflict",
          result.data.value(QStringLiteral("errorCode")).toString());

    // 阶段 C：工作区属于已回滚的事务时报 transaction_conflict，并说清是哪个事务、什么状态。
    {
        AgentWorkspaceStore endedWorkspaces;
        AgentWorkspaceRecord endedWorkspace;
        endedWorkspace.id = AgentWorkspaceStore::newId();
        endedWorkspace.sourceInstanceId = testContext().instanceId;
        endedWorkspace.versionId = AgentWorkspaceStore::newVersionId(endedWorkspace.id);
        endedWorkspace.rootPath = endedWorkspaces.workspaceRoot(endedWorkspace.id);
        endedWorkspace.status = QStringLiteral("ready");
        QDir().mkpath(endedWorkspace.rootPath + QStringLiteral("/versions/") +
                      endedWorkspace.versionId + QStringLiteral("/mods"));
        QString endedProblem;
        check(endedWorkspaces.create(endedWorkspace, &endedProblem),
              "阶段 C 夹具：建一个已回滚的工作区", endedProblem);
        AgentRepairTransactionStore endedTransactions;
        AgentRepairTransactionRecord endedRecord;
        endedRecord.id = AgentRepairTransactionStore::newId();
        endedRecord.instanceId = testContext().instanceId;
        endedRecord.workspaceId = endedWorkspace.id;
        endedRecord.state = QStringLiteral("ready");
        endedRecord.scopes = QStringList{QStringLiteral("mods")};
        check(endedTransactions.create(endedRecord, &endedProblem),
              "阶段 C 夹具：建一个已回滚的事务", endedProblem);
        check(endedTransactions.updateState(endedRecord.id, QStringLiteral("rolled_back"),
                                            QString(), &endedProblem),
              "阶段 C 夹具：事务回滚", endedProblem);
        const AgentToolResult stale = engine.invoke(callFor(
            QStringLiteral("mods.installFix"),
            QJsonObject{{QStringLiteral("projectId"), QStringLiteral("proj-fixed")},
                        {QStringLiteral("workspaceId"), endedWorkspace.id}}));
        check(stale.status == AgentToolResult::Status::Error &&
                  stale.data.value(QStringLiteral("errorCode")).toString() ==
                      QStringLiteral("transaction_conflict") &&
                  stale.summary.contains(endedRecord.id) &&
                  stale.summary.contains(QStringLiteral("rolled_back")) &&
                  stale.summary.contains(QStringLiteral("repair.begin")),
              "阶段 C：已回滚的工作区报 transaction_conflict，并点明事务 id 与状态",
              stale.summary);
        endedWorkspaces.remove(endedWorkspace.id, true, &endedProblem);
    }

    // ---------------------------------------------------------------- 依赖感知二分
    {
        const QString bisectRoot = workspace.rootPath + QStringLiteral("/versions/") +
                                   workspace.versionId;
        QDir(bisectRoot + QStringLiteral("/mods")).mkpath(QStringLiteral("."));
        QDir(bisectRoot + QStringLiteral("/config")).mkpath(QStringLiteral("."));
        const bool madeGood2 = makeFakeJar(
            bisectRoot + QStringLiteral("/mods/good.jar"),
            {{QStringLiteral("fabric.mod.json"),
              QByteArrayLiteral(R"({"id":"goodmod","version":"1.0.0",
                                    "depends":{"minecraft":">=1.20"}})")}});
        const bool madeLib = makeFakeJar(
            bisectRoot + QStringLiteral("/mods/lib.jar"),
            {{QStringLiteral("fabric.mod.json"),
              QByteArrayLiteral(R"({"id":"libmod","version":"1.0.0",
                                    "depends":{"minecraft":">=1.20"}})")}});
        const bool madeBad = makeFakeJar(
            bisectRoot + QStringLiteral("/mods/bad.jar"),
            {{QStringLiteral("fabric.mod.json"),
              QByteArrayLiteral(R"({"id":"badjarmod","version":"1.0.0",
                                    "depends":{"minecraft":">=1.20","libmod":"*"}})")}});
        check(madeGood2 && madeLib && madeBad, "二分：造出工作区里的测试 JAR");
        writeFile(bisectRoot + QStringLiteral("/config/a.txt"), QByteArrayLiteral("baseline"));
        writeFile(bisectRoot + QStringLiteral("/options.txt"), QByteArrayLiteral("fov:70"));

        FakeLaunchHost launchHost;
        AgentModToolEngine bisectEngine(&launcher, &modHost,
                                        [](QString *) { return testContext(); },
                                        QCoreApplication::instance(), &launchHost);
        Collector bisectCollector;
        bisectCollector.attach(&bisectEngine);
        AgentToolResult bisectResult = bisectEngine.invoke(callFor(
            QStringLiteral("mods.bisect"),
            QJsonObject{{QStringLiteral("workspaceId"), workspace.id},
                        {QStringLiteral("prioritizedCandidates"),
                         QJsonArray{QStringLiteral("badjarmod")}},
                        {QStringLiteral("maxLaunches"), 8},
                        {QStringLiteral("repeatPerCandidate"), 2},
                        {QStringLiteral("timeoutSeconds"), 30}}));
        check(bisectResult.status == AgentToolResult::Status::ApprovalRequired,
              "二分工具：每次计划都要审批");
        const AgentToolResult bisectApproved =
            bisectEngine.resolveApproval(approvalIdOf(bisectResult), true);
        check(bisectApproved.status == AgentToolResult::Status::Pending,
              "二分工具：批准后进入异步二分");
        check(waitFor(bisectCollector, 30000), "二分工具：在时限内交付");
        check(bisectCollector.result.status == AgentToolResult::Status::Ok,
              "二分工具：执行成功", bisectCollector.result.summary);
        const QJsonObject bisectData = bisectCollector.result.data;
        check(bisectData.value(QStringLiteral("result")).toString() == QStringLiteral("single"),
              "二分工具：定位到单个问题模组",
              bisectData.value(QStringLiteral("result")).toString());
        const QJsonArray culprits = bisectData.value(QStringLiteral("culprits")).toArray();
        check(culprits.size() == 1 &&
                  culprits.first().toString() == QStringLiteral("badjarmod"),
              "二分工具：culprit 是 badjarmod",
              QString::fromUtf8(QJsonDocument(culprits).toJson(QJsonDocument::Compact)));
        const QJsonArray minimal = bisectData.value(QStringLiteral("minimalSet")).toArray();
        bool minimalHasBad = false;
        bool minimalHasLib = false;
        for (const QJsonValue &value : minimal) {
            if (value.toString() == QStringLiteral("bad.jar")) minimalHasBad = true;
            if (value.toString() == QStringLiteral("lib.jar")) minimalHasLib = true;
        }
        check(minimalHasBad, "二分工具：minimalSet 有 bad.jar");
        check(minimalHasLib, "二分工具：minimalSet 带着依赖 lib.jar");
        check(bisectData.value(QStringLiteral("launches")).toInt() <= 8,
              "二分工具：启动次数在预算内",
              QString::number(bisectData.value(QStringLiteral("launches")).toInt()));
        check(launchHost.launches == bisectData.value(QStringLiteral("launches")).toInt() &&
                  launchHost.launches > 0,
              "二分工具：宿主真的被要求启动", QString::number(launchHost.launches));
        check(launchHost.lastWorkspaceId == workspace.id,
              "二分工具：启动用的是事务工作区");
        check(bisectData.value(QStringLiteral("workspaceRestored")).toBool(),
              "二分工具：报告写明工作区已恢复");
        check(bisectData.value(QStringLiteral("evidence")).toArray().size() ==
                  bisectData.value(QStringLiteral("launches")).toInt(),
              "二分工具：每轮启动都有证据");
        // 结束态：模组名恢复成全部启用，config/options 回到基线，暂存目录不残留。
        check(QFileInfo::exists(bisectRoot + QStringLiteral("/mods/bad.jar")) &&
                  QFileInfo::exists(bisectRoot + QStringLiteral("/mods/lib.jar")) &&
                  QFileInfo::exists(bisectRoot + QStringLiteral("/mods/good.jar")),
              "二分工具：启停状态恢复成基线");
        QFile configAfter(bisectRoot + QStringLiteral("/config/a.txt"));
        check(configAfter.open(QIODevice::ReadOnly) &&
                  configAfter.readAll() == QByteArrayLiteral("baseline"),
              "二分工具：config/ 恢复到基线");
        QFile optionsAfter(bisectRoot + QStringLiteral("/options.txt"));
        check(optionsAfter.open(QIODevice::ReadOnly) &&
                  optionsAfter.readAll() == QByteArrayLiteral("fov:70"),
              "二分工具：options.txt 恢复到基线");

        // 没有工作区时拒绝。
        bisectResult = bisectEngine.invoke(callFor(
            QStringLiteral("mods.bisect"),
            QJsonObject{{QStringLiteral("workspaceId"), QStringLiteral("ws-missing")}}));
        check(bisectResult.status == AgentToolResult::Status::Error,
              "二分工具：没有事务工作区时拒绝");
    }

    // 清理：事务标成完成，免得留下活动事务影响后面的用例。
    transactions.updateState(record.id, QStringLiteral("committed"), QString(), &problem);
    workspaces.remove(workspace.id, true, &problem);

    // ---------------------------------------------------------------- replace：换版本只占一步（#298）
    {
        AgentWorkspaceStore replaceWorkspaces;
        AgentWorkspaceRecord replaceWorkspace;
        replaceWorkspace.id = AgentWorkspaceStore::newId();
        replaceWorkspace.sourceInstanceId = testContext().instanceId;
        replaceWorkspace.versionId = AgentWorkspaceStore::newVersionId(replaceWorkspace.id);
        replaceWorkspace.rootPath = replaceWorkspaces.workspaceRoot(replaceWorkspace.id);
        replaceWorkspace.status = QStringLiteral("ready");
        const QString replaceMods = replaceWorkspace.rootPath + QStringLiteral("/versions/") +
                                    replaceWorkspace.versionId + QStringLiteral("/mods");
        QDir().mkpath(replaceMods);
        QString replaceProblem;
        check(replaceWorkspaces.create(replaceWorkspace, &replaceProblem),
              "replace 夹具：建工作区", replaceProblem);
        AgentRepairTransactionStore replaceTransactions;
        AgentRepairTransactionRecord replaceRecord;
        replaceRecord.id = AgentRepairTransactionStore::newId();
        replaceRecord.instanceId = testContext().instanceId;
        replaceRecord.workspaceId = replaceWorkspace.id;
        replaceRecord.state = QStringLiteral("ready");
        replaceRecord.scopes = QStringList{QStringLiteral("mods")};
        check(replaceTransactions.create(replaceRecord, &replaceProblem),
              "replace 夹具：建事务", replaceProblem);

        const QByteArray body = QByteArrayLiteral("replace-mod-bytes");
        modHost.resolvedTarget.projectId = QStringLiteral("proj-replace");
        modHost.resolvedTarget.versionId = QStringLiteral("ver-2");
        modHost.resolvedTarget.versionNumber = QStringLiteral("2.0.0");
        modHost.resolvedTarget.fileName = QStringLiteral("newmod-2.0.0.jar");
        modHost.resolvedTarget.url = QStringLiteral("https://cdn.example.invalid/newmod.jar");
        modHost.resolvedTarget.sha1 = sha1Of(body);
        modHost.resolvedTarget.size = body.size();
        modHost.downloadBody = body;
        modHost.downloadSha1Override.clear();
        modHost.resolveProblem.clear();

        // 写错的名字在弹审批之前就拒。
        AgentToolResult bad = engine.invoke(callFor(
            QStringLiteral("mods.installFix"),
            QJsonObject{{QStringLiteral("projectId"), QStringLiteral("proj-replace")},
                        {QStringLiteral("workspaceId"), replaceWorkspace.id},
                        {QStringLiteral("replace"),
                         QJsonArray{QStringLiteral("../outside.jar")}}}));
        check(bad.status == AgentToolResult::Status::Error &&
                  bad.data.value(QStringLiteral("errorCode")).toString() ==
                      QStringLiteral("invalid_arguments"),
              "replace：带路径分隔符的名字在校验期就拒", bad.summary);

        // 旧文件 + 一个不存在的东西 + 刚装上的那份（不许把自己删掉）。
        writeFile(replaceMods + QStringLiteral("/oldmod-1.0.0.jar"),
                  QByteArrayLiteral("old-bytes"));
        writeFile(replaceMods + QStringLiteral("/oldmod-1.0.0.jar.disabled"),
                  QByteArrayLiteral("old-disabled-bytes"));
#ifdef Q_OS_WIN
        const auto blockedPath = QDir::toNativeSeparators(
            replaceMods + QStringLiteral("/oldmod-1.0.0.jar.disabled"));
        const HANDLE held = CreateFileW(reinterpret_cast<LPCWSTR>(blockedPath.utf16()),
                                        GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        check(held != INVALID_HANDLE_VALUE, "replace 夹具可占用第二个旧文件");
        if (held != INVALID_HANDLE_VALUE) {
            Collector failedCollector;
            failedCollector.attach(&engine);
            const auto blockedCard = engine.invoke(callFor(
                QStringLiteral("mods.installFix"),
                {{QStringLiteral("projectId"), QStringLiteral("proj-replace")},
                 {QStringLiteral("versionId"), QStringLiteral("ver-2")},
                 {QStringLiteral("expectedSha1"), sha1Of(body)},
                 {QStringLiteral("workspaceId"), replaceWorkspace.id},
                 {QStringLiteral("replace"), QJsonArray{QStringLiteral("oldmod-1.0.0.jar"),
                                                         QStringLiteral("oldmod-1.0.0.jar.disabled")}}}));
            const auto started = engine.resolveApproval(approvalIdOf(blockedCard), true);
            check(started.status == AgentToolResult::Status::Pending && waitFor(failedCollector) &&
                      failedCollector.result.status == AgentToolResult::Status::Error,
                  "replace：第二个旧文件被占用时失败", failedCollector.result.summary);
            CloseHandle(held);
            check(QFileInfo::exists(replaceMods + QStringLiteral("/oldmod-1.0.0.jar")) &&
                      QFileInfo::exists(replaceMods + QStringLiteral("/oldmod-1.0.0.jar.disabled")) &&
                      !QFileInfo::exists(replaceMods + QStringLiteral("/newmod-2.0.0.jar")),
                  "replace：失败后两份旧文件仍在且没有遗留新文件");
        }
#endif
        Collector replaceCollector;
        replaceCollector.attach(&engine);
        AgentToolResult asked = engine.invoke(callFor(
            QStringLiteral("mods.installFix"),
            QJsonObject{{QStringLiteral("projectId"), QStringLiteral("proj-replace")},
                        {QStringLiteral("versionId"), QStringLiteral("ver-2")},
                        {QStringLiteral("expectedSha1"), sha1Of(body)},
                        {QStringLiteral("workspaceId"), replaceWorkspace.id},
                        {QStringLiteral("replace"),
                         QJsonArray{QStringLiteral("oldmod-1.0.0.jar"),
                                    QStringLiteral("oldmod-1.0.0.jar.disabled"),
                                    QStringLiteral("newmod-2.0.0.jar"),
                                    QStringLiteral("ghost.jar")}}}));
        check(asked.status == AgentToolResult::Status::ApprovalRequired,
              "replace：安装仍要审批", asked.summary);
        const AgentToolResult approved = engine.resolveApproval(approvalIdOf(asked), true);
        check(approved.status == AgentToolResult::Status::Pending &&
                  waitFor(replaceCollector),
              "replace：安装在时限内交付");
        check(replaceCollector.result.status == AgentToolResult::Status::Ok,
              "replace：安装成功", replaceCollector.result.summary);
        check(QFileInfo::exists(replaceMods + QStringLiteral("/newmod-2.0.0.jar")),
              "★★★★ replace：新版本写进了工作区");
        check(!QFileInfo::exists(replaceMods + QStringLiteral("/oldmod-1.0.0.jar")) &&
                  !QFileInfo::exists(replaceMods + QStringLiteral("/oldmod-1.0.0.jar.disabled")),
              "★★★★ replace：列出的旧文件（含 .disabled）都删掉了");
        check(replaceCollector.result.data.value(QStringLiteral("replaced")).toArray().size() == 2,
              "replace：结果里报出删了哪几个");
        const QJsonArray skipped =
            replaceCollector.result.data.value(QStringLiteral("replaceSkipped")).toArray();
        check(skipped.size() == 2 &&
                  skipped.at(0).toString() == QStringLiteral("newmod-2.0.0.jar"),
              "★★★★ replace：刚装的那份与不存在的文件跳过，不删",
              skipped.at(0).toString());
        replaceTransactions.updateState(replaceRecord.id, QStringLiteral("rolled_back"),
                                        QString(), &replaceProblem);
        replaceWorkspaces.remove(replaceWorkspace.id, true, &replaceProblem);
    }

    // ---------------------------------------------------------------- 禁用文件不参与哈希认领（#298）
    {
        QTemporaryDir disabledTemp;
        check(disabledTemp.isValid(), "禁用夹具：临时目录可建");
        if (disabledTemp.isValid()) {
            const QString disabledModsDir = disabledTemp.filePath(QStringLiteral("mods"));
            QDir().mkpath(disabledModsDir);
            const QString enabledJar = disabledModsDir + QStringLiteral("/dupe-2.0.0.jar");
            const QString disabledJar = disabledModsDir + QStringLiteral("/dupe-1.0.0.jar.disabled");
            const bool madeEnabled = makeFakeJar(
                enabledJar,
                {{QStringLiteral("fabric.mod.json"),
                  QByteArrayLiteral(R"({"id":"dupe","name":"Dupe","version":"2.0.0",
                                        "depends":{"minecraft":">=1.20","fabricloader":">=0.15"}})")}});
            const bool madeDisabled = makeFakeJar(
                disabledJar,
                {{QStringLiteral("fabric.mod.json"),
                  QByteArrayLiteral(R"({"id":"dupe","name":"Dupe","version":"1.0.0",
                                        "depends":{"minecraft":">=1.20","fabricloader":">=0.15"}})")}});
            check(madeEnabled && madeDisabled, "禁用夹具：两份同 id 的 jar（一启用一禁用）");

            FakeLauncherHost disabledLauncher;
            disabledLauncher.modsDirectoryPath = disabledModsDir;
            AgentHostModEntry enabledEntry;
            enabledEntry.fileName = QStringLiteral("dupe-2.0.0.jar");
            enabledEntry.enabled = true;
            enabledEntry.bytes = QFileInfo(enabledJar).size();
            enabledEntry.path = enabledJar;
            disabledLauncher.modEntries.append(enabledEntry);
            AgentHostModEntry disabledEntry;
            disabledEntry.fileName = QStringLiteral("dupe-1.0.0.jar.disabled");
            disabledEntry.enabled = false;
            disabledEntry.bytes = QFileInfo(disabledJar).size();
            disabledEntry.path = disabledJar;
            disabledLauncher.modEntries.append(disabledEntry);

            FakeModHost disabledHost;
            AgentModToolEngine disabledEngine(&disabledLauncher, &disabledHost,
                                              [](QString *) { return testContext(); },
                                              QCoreApplication::instance());
            Collector disabledCollector;
            disabledCollector.attach(&disabledEngine);

            // 兼容分析：禁用数单独报。
            disabledEngine.invoke(callFor(QStringLiteral("mods.analyzeCompatibility"),
                                          QJsonObject{{QStringLiteral("offline"), true}}));
            check(waitFor(disabledCollector), "禁用夹具：分析在时限内交付");
            check(disabledCollector.result.data.value(QStringLiteral("disabledCount")).toInt() == 1 &&
                      disabledCollector.result.data.value(QStringLiteral("enabledCount")).toInt() == 1,
                  "★★★★ 兼容分析：禁用与启用分开报数",
                  disabledCollector.result.data.value(QStringLiteral("disabledCount")).toString());

            // 按 mod id 认：跳过禁用的那份，认到启用那份的哈希。
            AgentModCompat::PlatformEntry claimed;
            claimed.projectId = QStringLiteral("proj-dupe");
            claimed.versionId = QStringLiteral("ver-dupe");
            claimed.versionNumber = QStringLiteral("2.0.0");
            disabledHost.platformEntries.clear();
            disabledHost.platformEntries.append(claimed);
            disabledHost.platformProblem.clear();
            disabledCollector.done = false;
            AgentToolResult asked = disabledEngine.invoke(
                callFor(QStringLiteral("mods.resolveProject"),
                        QJsonObject{{QStringLiteral("modId"), QStringLiteral("dupe")}}));
            check(asked.status == AgentToolResult::Status::ApprovalRequired,
                  "禁用夹具：解析要审批", asked.summary);
            disabledEngine.resolveApproval(approvalIdOf(asked), true);
            check(waitFor(disabledCollector), "禁用夹具：认领在时限内交付");
            check(disabledCollector.result.status == AgentToolResult::Status::Ok &&
                      disabledCollector.result.data.value(QStringLiteral("fileName")).toString() ==
                          QStringLiteral("dupe-2.0.0.jar") &&
                      disabledCollector.result.data.value(QStringLiteral("enabled")).toBool(),
                  "★★★★ 按 mod id 认领时跳过禁用文件，认到启用的那份",
                  disabledCollector.result.data.value(QStringLiteral("fileName")).toString());

            // 只剩禁用的一份：明确说“只有已禁用的”，不发请求。
            FakeLauncherHost onlyDisabledLauncher;
            onlyDisabledLauncher.modsDirectoryPath = disabledModsDir;
            onlyDisabledLauncher.modEntries.append(disabledEntry);
            FakeModHost onlyDisabledHost;
            AgentModToolEngine onlyDisabledEngine(&onlyDisabledLauncher, &onlyDisabledHost,
                                                  [](QString *) { return testContext(); },
                                                  QCoreApplication::instance());
            const int callsBefore = onlyDisabledHost.platformCalls;
            const AgentToolResult onlyDisabled = onlyDisabledEngine.invoke(
                callFor(QStringLiteral("mods.resolveProject"),
                        QJsonObject{{QStringLiteral("modId"), QStringLiteral("dupe")}}));
            check(onlyDisabled.status == AgentToolResult::Status::Error &&
                      onlyDisabled.data.value(QStringLiteral("disabledOnly")).toBool() &&
                      onlyDisabledHost.platformCalls == callsBefore,
                  "★★★★ 只有禁用文件时回 disabledOnly，不发平台请求", onlyDisabled.summary);
        }
    }

    // ---------------------------------------------------------------- 嵌套 JAR：整批一次读完
    {
        QTemporaryDir nestedTemp;
        check(nestedTemp.isValid(), "嵌套夹具：临时目录可建");
        if (!nestedTemp.isValid()) return;
        const QString nestedModsDir = nestedTemp.filePath(QStringLiteral("mods"));
        QDir().mkpath(nestedModsDir);

        // 外层包声明 24 个嵌套 JAR（fabric-api 那个量级），每个内层带自己的 id；
        // 另一个模组 require 其中第 20 个 —— 只读前 8 个的话它会被报成“缺前置”。
        // 整份外层包**一个** PowerShell 进程造出来（内层包在内存里拼），不逐个起进程。
        const int nestedCount = 24;
        QStringList innerEntries;
        QStringList innerDeclarations;
        QJsonArray declaredJars;
        for (int index = 0; index < nestedCount; ++index) {
            const QString entry = QStringLiteral("META-INF/jars/nested-%1.jar").arg(index);
            innerEntries.append(entry);
            innerDeclarations.append(
                QStringLiteral(R"({"id":"nested-module-%1","version":"1.0.%1"})").arg(index));
            declaredJars.append(QJsonObject{{QStringLiteral("file"), entry}});
        }
        const QString outerDeclaration =
            QString::fromUtf8(QJsonDocument(QJsonObject{{QStringLiteral("id"), QStringLiteral("outer-api")},
                                                        {QStringLiteral("version"), QStringLiteral("1.0.0")},
                                                        {QStringLiteral("jars"), declaredJars}})
                                  .toJson(QJsonDocument::Compact));
        const QString outerJar = nestedModsDir + QStringLiteral("/outer-api-1.0.0.jar");
        check(makeNestedFakeJar(outerJar, outerDeclaration, innerEntries, innerDeclarations),
              "嵌套夹具：一个进程造出带 24 个嵌套 JAR 的外层包");

        const QString consumerJar = nestedModsDir + QStringLiteral("/consumer-1.0.0.jar");
        check(makeFakeJar(
                  consumerJar,
                  {{QStringLiteral("fabric.mod.json"),
                    QByteArrayLiteral(R"({"id":"consumer","version":"1.0.0",)"
                                      R"("depends":{"minecraft":">=1.20","nested-module-20":">=1.0.0"}})")}}),
              "嵌套夹具：造一个 require 第 20 个嵌套模块的模组");

        QList<AgentHostModFile> modFiles;
        AgentHostModFile outer;
        outer.fileName = QStringLiteral("outer-api-1.0.0.jar");
        outer.enabled = true;
        outer.path = outerJar;
        outer.bytes = QFileInfo(outerJar).size();
        modFiles.append(outer);
        AgentHostModFile consumer;
        consumer.fileName = QStringLiteral("consumer-1.0.0.jar");
        consumer.enabled = true;
        consumer.path = consumerJar;
        consumer.bytes = QFileInfo(consumerJar).size();
        modFiles.append(consumer);

        AgentModCompat::Target target;
        target.gameVersion = QStringLiteral("1.20.1");
        target.loader = QStringLiteral("fabric");
        target.loaderVersion = QStringLiteral("0.15.11");
        target.javaMajor = 17;

        const AgentModToolEngine::LocalScan scan =
            AgentModToolEngine::scanMods(nestedModsDir, modFiles, target, 20000,
                                         /*expandNested=*/true);
        bool sawMissing = false;
        for (const AgentModCompat::Issue &issue : scan.analysis.issues) {
            if (issue.type == QStringLiteral("missing_dependency") &&
                issue.detail.contains(QStringLiteral("nested-module-20"))) {
                sawMissing = true;
            }
        }
        check(!sawMissing, "★★★★ 嵌套 JAR：第 20 个子模块也算提供，不再报假缺前置");
        bool sawEmbedded = false;
        for (const AgentModCompat::InstalledFile &file : scan.files) {
            if (file.declaration.modId != QStringLiteral("outer-api")) continue;
            sawEmbedded = file.declaration.embeddedIds.contains(QStringLiteral("nested-module-20"));
        }
        check(sawEmbedded, "★★★★ 嵌套 JAR：外层声明的 embeddedIds 补齐了");

        // `mods.resolveProject` 按嵌套 id 认：matchedVia=embedded，且重复副本全部报出来。
        FakeLauncherHost nestedLauncher;
        nestedLauncher.modsDirectoryPath = nestedModsDir;
        for (const AgentHostModFile &file : modFiles) {
            AgentHostModEntry entry;
            entry.fileName = file.fileName;
            entry.enabled = true;
            entry.path = file.path;
            entry.bytes = file.bytes;
            nestedLauncher.modEntries.append(entry);
        }
        // 再放一份同 id 的重复副本。
        const QString dupeJar = nestedModsDir + QStringLiteral("/outer-api-1.0.0-copy.jar");
        QFile::copy(outerJar, dupeJar);
        AgentHostModEntry dupeEntry;
        dupeEntry.fileName = QStringLiteral("outer-api-1.0.0-copy.jar");
        dupeEntry.enabled = true;
        dupeEntry.path = dupeJar;
        dupeEntry.bytes = QFileInfo(dupeJar).size();
        nestedLauncher.modEntries.append(dupeEntry);

        FakeModHost nestedHost;
        AgentModCompat::PlatformEntry claimed;
        claimed.projectId = QStringLiteral("proj-nested");
        claimed.versionId = QStringLiteral("ver-nested");
        claimed.versionNumber = QStringLiteral("1.0.0");
        nestedHost.platformEntries.append(claimed);
        AgentModToolEngine nestedEngine(&nestedLauncher, &nestedHost,
                                        [](QString *) { return testContext(); },
                                        QCoreApplication::instance());
        Collector nestedCollector;
        nestedCollector.attach(&nestedEngine);
        const AgentToolResult nestedAsked = nestedEngine.invoke(
            callFor(QStringLiteral("mods.resolveProject"),
                    QJsonObject{{QStringLiteral("modId"), QStringLiteral("nested-module-20")}}));
        check(nestedAsked.status == AgentToolResult::Status::ApprovalRequired,
              "嵌套夹具：按嵌套 id 解析要审批", nestedAsked.summary);
        nestedEngine.resolveApproval(approvalIdOf(nestedAsked), true);
        check(waitFor(nestedCollector), "嵌套夹具：认领在时限内交付");
        check(nestedCollector.result.status == AgentToolResult::Status::Ok &&
                  nestedCollector.result.data.value(QStringLiteral("matchedVia")).toString() ==
                      QStringLiteral("embedded"),
              "★★★★ mods.resolveProject：嵌套 id 认得上（matchedVia=embedded）",
              nestedCollector.result.summary);
        check(nestedCollector.result.data.value(QStringLiteral("duplicateFiles")).toArray().size() ==
                  1,
              "★★★★ mods.resolveProject：同 id 的重复副本全部报出来",
              QString::number(nestedCollector.result.data.value(QStringLiteral("duplicateFiles"))
                                  .toArray().size()));
    }

    // ---------------------------------------------------------------- 嵌套深度 2：更深一层也要读出来
    {
        QTemporaryDir deepTemp;
        check(deepTemp.isValid(), "深嵌套夹具：临时目录可建");
        if (deepTemp.isValid()) {
            const QString deepModsDir = deepTemp.filePath(QStringLiteral("mods"));
            QDir().mkpath(deepModsDir);
            const QString outerJar = deepModsDir + QStringLiteral("/outer-deep-1.0.0.jar");
            check(makeDeepNestedFakeJar(outerJar), "深嵌套夹具：造出两层嵌套的外层包");
            const QString consumerJar = deepModsDir + QStringLiteral("/deep-consumer-1.0.0.jar");
            check(makeFakeJar(
                      consumerJar,
                      {{QStringLiteral("fabric.mod.json"),
                        QByteArrayLiteral(R"({"id":"deep-consumer","version":"1.0.0",)"
                                          R"("depends":{"minecraft":">=1.20","deep-module":">=1.0.0"}})")}}) ,
                  "深嵌套夹具：造一个 require 第二层嵌套模块的模组");

            QList<AgentHostModFile> deepFiles;
            AgentHostModFile outer;
            outer.fileName = QStringLiteral("outer-deep-1.0.0.jar");
            outer.enabled = true;
            outer.path = outerJar;
            outer.bytes = QFileInfo(outerJar).size();
            deepFiles.append(outer);
            AgentHostModFile consumer;
            consumer.fileName = QStringLiteral("deep-consumer-1.0.0.jar");
            consumer.enabled = true;
            consumer.path = consumerJar;
            consumer.bytes = QFileInfo(consumerJar).size();
            deepFiles.append(consumer);

            AgentModCompat::Target target;
            target.gameVersion = QStringLiteral("1.20.1");
            target.loader = QStringLiteral("fabric");
            target.loaderVersion = QStringLiteral("0.15.11");
            target.javaMajor = 17;

            const AgentModToolEngine::LocalScan scan =
                AgentModToolEngine::scanMods(deepModsDir, deepFiles, target, 20000,
                                             /*expandNested=*/true);
            bool sawDeep = false;
            for (const AgentModCompat::InstalledFile &file : scan.files) {
                if (file.declaration.modId != QStringLiteral("outer-deep")) continue;
                sawDeep = file.declaration.embeddedIds.contains(QStringLiteral("deep-module")) &&
                          file.declaration.embeddedIds.contains(QStringLiteral("mid-module"));
            }
            check(sawDeep, "★★★★ 嵌套深度 2：第二层嵌套 JAR 的 id 也读得出来");
            bool sawMissing = false;
            for (const AgentModCompat::Issue &issue : scan.analysis.issues) {
                if (issue.type == QStringLiteral("missing_dependency") &&
                    issue.detail.contains(QStringLiteral("deep-module"))) {
                    sawMissing = true;
                }
            }
            check(!sawMissing, "★★★★ 嵌套深度 2：第二层模块算提供，不再报假缺前置");
        }
    }
}
