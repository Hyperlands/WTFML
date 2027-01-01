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
#include "agent/AgentModGraph.hpp"
#include "agent/AgentModHost.hpp"
#include "agent/AgentModToolEngine.hpp"
#include "agent/AgentRepairTransaction.hpp"
#include "agent/AgentToolError.hpp"
#include "agent/AgentWorkspaceStore.hpp"
#include "agent/AgentTool.hpp"
#include "controllers/AgentModPlatform.hpp"
#include "download/ResourceCatalog.hpp"
#include "net/HttpClient.hpp"
#include "operations/ModDeclarations.hpp"
#include "operations/ModVersionDeclaration.hpp"
#include "util/ZipUtil.hpp"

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
#include <QHostAddress>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QTcpServer>
#include <QTcpSocket>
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
                        QList<bool> *stableOut, QString *problem,
                        QString *errorCode = nullptr) override {
        Q_UNUSED(instanceId);
        Q_UNUSED(loader);
        Q_UNUSED(minecraftVersion);
        Q_UNUSED(problem);
        Q_UNUSED(errorCode);
        if (versionsOut != nullptr) *versionsOut = QStringList{QStringLiteral("0.20.1")};
        if (stableOut != nullptr) *stableOut = QList<bool>{true};
        return true;
    }
    bool upgradeInspect(const QString &instanceId, const QString &targetId,
                        QJsonObject *data, QString *problem) override {
        Q_UNUSED(instanceId);
        Q_UNUSED(targetId);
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
    QString lastVersionSource;
    QStringList versionSources;
    /// `mods.listVersions` / `mods.resolveCompatibleSet` 递下来的目标游戏版本与加载器
    /// （空 = 宿主用实例当前值）。
    QStringList versionListGames;
    QStringList versionListLoaders;
    QHash<QString, QJsonArray> versionListsByProjectSource;
    /// `mods.projectInfo` 的答复（按项目号）。
    QHash<QString, AgentModCompat::ProjectInfo> projectInfos;
    QStringList projectInfoRequests;
    QStringList projectInfoSources;
    int projectInfoCalls = 0;
    bool projectInfoStarts = true;
    QString projectInfoStartProblem = QStringLiteral("平台未接入。");
    bool listModVersions(const QString &instanceId, const QString &projectId,
                         const QString &source, int limit,
                         const VersionListCompletion &done, QString *problem,
                         const QString &gameVersion = QString(),
                         const QString &loader = QString()) override {
        Q_UNUSED(instanceId);
        Q_UNUSED(limit);
        ++versionListCalls;
        versionListProjects.append(projectId);
        versionListGames.append(gameVersion);
        versionListLoaders.append(loader);
        lastVersionSource = source;
        versionSources.append(source);
        if (!versionListStarts) {
            if (problem != nullptr) {
                *problem = versionListStartProblem;
            }
            return false;
        }
        const QJsonArray list = versionListsByProjectSource.contains(projectId + QLatin1Char('|') + source)
                                    ? versionListsByProjectSource.value(projectId + QLatin1Char('|') + source)
                                    : versionListsByProject.contains(projectId)
                                          ? versionListsByProject.value(projectId)
                                          : versionList;
        const QString failure = versionListProblem;
        const int status = versionListStatus;
        queueHops([done, list, failure, status] { done(list, failure, status); }, versionListHops);
        return true;
    }
    bool lookupModProjects(const QString &instanceId, const QString &source,
                           const QStringList &projectIds, const ProjectCompletion &done,
                           QString *problem) override {
        Q_UNUSED(instanceId);
        ++projectInfoCalls;
        projectInfoRequests = projectIds;
        projectInfoSources.append(source);
        if (!projectInfoStarts) {
            if (problem != nullptr) *problem = projectInfoStartProblem;
            return false;
        }
        QList<AgentModCompat::ProjectInfo> infos;
        for (const QString &id : projectIds) {
            AgentModCompat::ProjectInfo info = projectInfos.value(id);
            info.projectId = id;
            if (info.source.isEmpty()) info.source = source;
            if (info.problem.isEmpty() && info.title.isEmpty() && info.slug.isEmpty()) {
                info.problem = QStringLiteral("平台中没有该项目号");
            }
            infos.append(info);
        }
        queue([done, infos] { done(infos, QString()); });
        return true;
    }
    AgentHostModTarget resolvedTarget;
    QHash<QString, AgentHostModTarget> targetsByProject;
    QString resolveProblem;
    int resolveCalls = 0;
    QStringList resolvedProjects;
    QStringList resolveSources;
    QString lastResolveSource;
    QByteArray downloadBody = QByteArrayLiteral("mod-bytes");
    QHash<QString, QByteArray> downloadBodiesByFileName;
    QString missingStagedFileName;
    bool downloadSucceeds = true;
    QString downloadSha1Override;
    int downloadCalls = 0;
    QString stagingPathSeen;
    QString cancelledStagingDir;
    bool repairOk = true;
    int repairCalls = 0;
    QStringList repairChangedFiles;
    bool repairProfileOk = true;
    int repairProfileDeclarationsMissing = 0;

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
    bool supportCurseForgeFingerprint = false;
    QList<AgentModCompat::PlatformEntry> cfFingerprintEntries;
    QString cfFingerprintProblem;
    int cfFingerprintCalls = 0;
    bool supportsCurseForgeFingerprintLookup() const override {
        return supportCurseForgeFingerprint;
    }
    bool lookupCurseForgeModFile(const QString &instanceId, const QString &filePath,
                                 const PlatformCompletion &done, QString *problem) override {
        Q_UNUSED(instanceId);
        Q_UNUSED(filePath);
        if (!supportCurseForgeFingerprint) {
            if (problem != nullptr) problem->clear();
            return false;
        }
        ++cfFingerprintCalls;
        queue([this, done] { done(cfFingerprintEntries, cfFingerprintProblem); });
        return true;
    }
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
                          const QString &source, const ResolveCompletion &done,
                          QString *problem) override {
        Q_UNUSED(instanceId);
        Q_UNUSED(versionId);
        Q_UNUSED(expectedSha1);
        Q_UNUSED(problem);
        ++resolveCalls;
        resolvedProjects.append(projectId);
        resolveSources.append(source);
        lastResolveSource = source;
        AgentHostModTarget target = targetsByProject.value(projectId, resolvedTarget);
        if (target.source.trimmed().isEmpty()) target.source = source;
        const QString failure = resolveProblem;
        queue([done, target, failure] { done(target, failure); });
        return true;
    }
    bool downloadModFile(const AgentHostModTarget &target, const QString &stagingDir,
                         const DownloadCompletion &done, QString *problem) override {
        Q_UNUSED(problem);
        ++downloadCalls;
        const QString path = stagingDir + QLatin1Char('/') + target.fileName;
        const QByteArray body = downloadBodiesByFileName.value(target.fileName, downloadBody);
        if (target.fileName != missingStagedFileName) writeFile(path, body);
        stagingPathSeen = path;
        AgentModHost::DownloadOutcome outcome;
        outcome.ok = downloadSucceeds;
        outcome.stagedPath = path;
        outcome.bytes = body.size();
        outcome.sha1 = downloadSha1Override.isEmpty() ? sha1Of(body) : downloadSha1Override;
        if (!downloadSucceeds) outcome.problem = QStringLiteral("模拟下载失败");
        queue([done, outcome] { done(outcome); });
        return true;
    }
    void cancelModDownload(const QString &stagingDir) override {
        // 保留已经排队的回调，模拟取消到达时后台刚好算完摘要。
        cancelledStagingDir = stagingDir;
    }
    bool repairCoreFiles(const QString &instanceId, const QStringList &flaggedPaths,
                         const RepairCompletion &done, QString *problem) override {
        Q_UNUSED(instanceId);
        Q_UNUSED(flaggedPaths);
        Q_UNUSED(problem);
        ++repairCalls;
        AgentModHost::RepairOutcome outcome;
        outcome.ok = repairOk;
        outcome.changedFiles = repairChangedFiles;
        outcome.profile.ok = repairProfileOk;
        for (int i = 0; i < repairProfileDeclarationsMissing; ++i) {
            outcome.profile.issues.append(
                {QStringLiteral("declaration_missing"),
                 QStringLiteral("net.minecraft:client:1.20.1-20230612.114412:srg"),
                 QStringLiteral("net/minecraft/client/1.20.1-20230612.114412/"
                                "client-1.20.1-20230612.114412-srg.jar")});
        }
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
        check(declaration.requiredDependencies.size() == 1 &&
                  declaration.requiredDependencies.constFirst().id == QStringLiteral("libw") &&
                  declaration.requiredDependencies.constFirst().range == QStringLiteral("[1.0,)"),
              "模组声明：必需依赖带版本区间",
              QString::number(declaration.requiredDependencies.size()));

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

        check(declaration.requiredDependencies.size() == 1 &&
                  declaration.requiredDependencies.constFirst().id == QStringLiteral("libold") &&
                  declaration.requiredDependencies.constFirst().range == QStringLiteral("[1.0]"),
              "模组声明：mcmod.info 的必需依赖带版本区间",
              declaration.requiredDependencies.isEmpty()
                  ? QString()
                  : declaration.requiredDependencies.constFirst().id + QLatin1Char('|') +
                        declaration.requiredDependencies.constFirst().range);
        {
            const QByteArray optionalToml = R"TOML(
modLoader="javafml"
loaderVersion="[47,)"
[[mods]]
modId="optmod"
version="1.0.0"
[[dependencies.optmod]]
    modId="minecraft"
    mandatory=true
    versionRange="[1.20,1.20.2)"
[[dependencies.optmod]]
    modId="optlib"
    mandatory=false
    versionRange="[1.0,)"
[[dependencies.optmod]]
    modId="softlib"
    type="optional"
    versionRange="[1.0,)"
[[dependencies.optmod]]
    modId="hardlib"
    mandatory=true
    versionRange="[2.0,)"
)TOML";
            ModDeclarations::Declaration optDecl;
            QStringList optRequired;
            check(ModDeclarations::parseEntry(QStringLiteral("META-INF/mods.toml"),
                                              optionalToml, &optDecl, &optRequired),
                  "模组声明：可选依赖 toml 解析成功", optDecl.problem);
            check(optRequired == QStringList{QStringLiteral("hardlib")},
                  "模组声明：mandatory=false 与 type=optional 不算必需前置",
                  optRequired.join(QStringLiteral(",")));
            check(optDecl.requiredDependencies.size() == 1 &&
                      optDecl.requiredDependencies.constFirst().id == QStringLiteral("hardlib") &&
                      optDecl.requiredDependencies.constFirst().range == QStringLiteral("[2.0,)"),
                  "模组声明：必需依赖只留 required 并带区间");
        }
        {
            const QByteArray fabricWithRange = R"({"id":"ranged","version":"1.0.0",
                "depends":{"minecraft":">=1.20","fabricloader":">=0.15","libq":">=1.2.3"}})";
            ModDeclarations::Declaration ranged;
            check(ModDeclarations::parseEntry(QStringLiteral("fabric.mod.json"), fabricWithRange,
                                              &ranged),
                  "模组声明：带区间的 Fabric 依赖解析成功", ranged.problem);
            check(ranged.requiredDependencies.size() == 1 &&
                      ranged.requiredDependencies.constFirst().id == QStringLiteral("libq") &&
                      ranged.requiredDependencies.constFirst().range == QStringLiteral(">=1.2.3"),
                  "模组声明：Fabric 依赖区间保留原样");
        }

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

        // 伪加载器依赖不报缺失前置（Fabric jar 放进 Forge 实例时带的内部 id）。
        {
            QList<AgentModCompat::InstalledFile> pseudo{
                installed(QStringLiteral("pseudo.jar"), true, QStringLiteral("pseudo"),
                          {fabricDeclaration(QStringLiteral(">=1.20"))},
                          {QStringLiteral("fabric"), QStringLiteral("fabricloader")})};
            const AgentModCompat::Analysis pseudoAnalysis =
                AgentModCompat::analyzeLocal(pseudo, target);
            check(!hasIssue(pseudoAnalysis, QStringLiteral("missing_dependency")),
                  "兼容判定：fabric/fabricloader 内部 id 不报缺前置");
        }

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
            if (issue.detail.contains(QStringLiteral("平台中没有"))) platformUnknown = true;
        }
        check(!platformUnknown, "平台结果：没问成时不逐文件报“平台没有记录”");
    }

    // ---------------------------------------------------------------- 求解器：已装模组约束
    {
        AgentModSolve::Request request;
        request.gameVersion = QStringLiteral("1.20.1");
        request.loader = QStringLiteral("fabric");
        AgentModSolve::Installed fluidium;
        fluidium.modId = QStringLiteral("fluidium");
        fluidium.fileName = QStringLiteral("fluidium-1.0.jar");
        fluidium.version = QStringLiteral("1.0.0");
        fluidium.depends.append({QStringLiteral("duplicationless"), QStringLiteral(">=1.1.5")});
        request.installed.append(fluidium);
        AgentModSolve::Candidate dup;
        dup.projectId = QStringLiteral("proj-dup");
        dup.modId = QStringLiteral("duplicationless");
        dup.versionId = QStringLiteral("ver-dup-116");
        dup.versionNumber = QStringLiteral("1.1.6");
        dup.source = QStringLiteral("curseforge");
        dup.gameVersions = {QStringLiteral("1.20.1")};
        dup.loaders = {QStringLiteral("fabric")};
        request.candidates.append(dup);
        const AgentModSolve::Solution withCandidate = AgentModSolve::solve(request);
        check(withCandidate.solved, "求解器：已装模组缺的前置有候选时能补齐",
              withCandidate.explanation);
        bool sawInstall = false;
        for (const AgentModSolve::Change &change : withCandidate.changes) {
            if (change.kind == AgentModSolve::ChangeKind::Install &&
                change.modId == QStringLiteral("duplicationless") &&
                change.source == QStringLiteral("curseforge")) {
                sawInstall = true;
            }
        }
        check(sawInstall, "求解器：缺失前置生成 install 变更并带来源");
        check(withCandidate.selectedVersions.value(QStringLiteral("duplicationless")).toString() ==
                  QStringLiteral("1.1.6"),
              "求解器：新装前置写进 selectedVersions");

        AgentModSolve::Request noCandidate = request;
        noCandidate.candidates.clear();
        const AgentModSolve::Solution missing = AgentModSolve::solve(noCandidate);
        check(!missing.solved && !missing.unsatisfiedConstraints.isEmpty(),
              "求解器：缺前置且无候选时如实报告未满足约束");
        bool sawViolation = false;
        for (const AgentModSolve::Violation &violation : missing.unsatisfiedConstraints) {
            if (violation.constraint == QStringLiteral("depends") &&
                violation.from == QStringLiteral("fluidium") &&
                violation.to == QStringLiteral("duplicationless")) {
                sawViolation = true;
            }
        }
        check(sawViolation, "求解器：未满足约束点名已装模组与缺失前置",
              missing.explanation);
    }

    // ---------------------------------------------------------------- 双平台解析（CurseForge）
    {
        QTcpServer server;
        check(server.listen(QHostAddress::LocalHost),
              "双平台解析：本机假接口起来了");
        QList<QByteArray> requestLines;
        bool sawApiKey = false;
        int singleFileStatus = 0;
        bool failAll = false;
        bool dropAll = false;
        bool dropping = false;
        bool dropClockStarted = false;
        bool truncateNextResponse = false;
        QElapsedTimer dropClock;
        const QByteArray entry = QByteArrayLiteral(
            "{\"id\":12345,\"displayName\":\"7.2.9\","
            "\"fileName\":\"etf-7.2.9.jar\",\"fileLength\":123,\"releaseType\":1,"
            "\"fileDate\":\"2026-01-01T00:00:00Z\","
            "\"downloadUrl\":\"https://media.forgecdn.net/files/etf.jar\","
            "\"gameVersions\":[\"1.20.1\",\"Fabric\"],"
            "\"hashes\":[{\"value\":\"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\",\"algo\":1}],"
            "\"dependencies\":[{\"modId\":456,\"relationType\":3}]}");
        const QByteArray listBody = QByteArrayLiteral("{\"data\":[") + entry + "]}";
        const QByteArray singleBody = QByteArrayLiteral("{\"data\":") + entry + "}";
        QObject::connect(&server, &QTcpServer::newConnection, &server, [&] {
            while (auto *socket = server.nextPendingConnection()) {
                QObject::connect(socket, &QTcpSocket::disconnected, socket,
                                 &QObject::deleteLater);
                QObject::connect(socket, &QTcpSocket::readyRead, socket, [&, socket] {
                    if (socket->property("answered").toBool()) return;
                    QByteArray input = socket->property("buffer").toByteArray() +
                                       socket->readAll();
                    socket->setProperty("buffer", input);
                    const int end = input.indexOf("\r\n\r\n");
                    if (end < 0) return;
                    socket->setProperty("answered", true);
                    const QByteArray head = input.left(end);
                    const QByteArray line = head.split('\n').value(0).trimmed();
                    requestLines.append(line);
                    sawApiKey = sawApiKey || head.toLower().contains("x-api-key: test-key");
                    if (dropAll) {
                        socket->abort();
                        return;
                    }
                    if (dropping) {
                        if (!dropClockStarted) {
                            dropClock.start();
                            dropClockStarted = true;
                        }
                        if (dropClock.elapsed() < 300) {
                            socket->abort();
                            return;
                        }
                    }
                    const QByteArray target = line.split(' ').value(1);
                    int status = 200;
                    QByteArray reply = QByteArrayLiteral("{\"error\":\"missing\"}");
                    if (!failAll && target.contains("/mods/1380105/files/12345")) {
                        if (singleFileStatus > 0) {
                            status = singleFileStatus;
                        } else {
                            reply = singleBody;
                        }
                    } else if (!failAll && target.contains("/mods/1380105/files")) {
                        reply = listBody;
                    } else {
                        status = 404;
                    }
                    const qsizetype contentLength = reply.size();
                    if (truncateNextResponse) {
                        truncateNextResponse = false;
                        reply.chop(2);
                    }
                    socket->write("HTTP/1.1 " + QByteArray::number(status) +
                                  (status == 200 ? " OK" : " Error") +
                                  "\r\nContent-Type: application/json\r\nContent-Length: " +
                                  QByteArray::number(contentLength) +
                                  "\r\nConnection: close\r\n\r\n" + reply);
                    socket->disconnectFromHost();
                });
            }
        });
        const QString base =
            QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort());
        const QString listUrl =
            base + QStringLiteral("/mods/1380105/files?gameVersion=1.20.1&modLoaderType=4");

        // 断连错误码与重试：对端持续关闭连接时拿到 RemoteHostClosedError；
        // 300ms 窗口内拒绝后恢复，验证发送层自己等 500ms 后再试成功。
        {
            QNetworkAccessManager direct;
            dropAll = true;
            requestLines.clear();
            const HttpClient::Reply closed = HttpClient::send(
                &direct, QUrl(listUrl), HttpClient::Verb::Get, {}, {}, {}, 5000);
            dropAll = false;
            check(!closed.ok() && closed.status == 0 &&
                      closed.errorCode == int(QNetworkReply::RemoteHostClosedError),
                  "双平台解析：Connection closed 保留 Qt 错误码",
                  QStringLiteral("status=%1 errorCode=%2 error=%3")
                      .arg(closed.status)
                      .arg(closed.errorCode)
                      .arg(closed.networkError));
        }

        AgentModPlatform::VersionQuery versionQuery;
        versionQuery.projectId = QStringLiteral("1380105");
        versionQuery.gameVersion = QStringLiteral("1.20.1");
        versionQuery.loader = QStringLiteral("fabric");
        versionQuery.source = QStringLiteral("curseforge");
        versionQuery.apiBase = base;
        versionQuery.apiKey = QStringLiteral("test-key");
        versionQuery.limit = 10;
        dropping = true;
        dropClockStarted = false;
        requestLines.clear();
        sawApiKey = false;
        QElapsedTimer retryClock;
        retryClock.start();
        const AgentModPlatform::VersionListResult listed =
            AgentModPlatform::listVersions(versionQuery);
        dropping = false;
        const qint64 retryElapsed = retryClock.elapsed();
        check(listed.problem.isEmpty() && listed.source == QStringLiteral("curseforge") &&
                  listed.versions.size() == 1 &&
                  listed.versions.constFirst().versionNumber == QStringLiteral("7.2.9"),
              "双平台解析：CurseForge 版本列表按 source 解析",
              listed.problem);
        bool pathOk = requestLines.size() >= 2 && retryElapsed >= 350;
        for (const QByteArray &line : requestLines) {
            if (!line.contains("/mods/1380105/files") ||
                !line.contains("gameVersion=1.20.1") || !line.contains("modLoaderType=4")) {
                pathOk = false;
            }
        }
        check(pathOk && !sawApiKey,
              "双平台解析：重试保留路径与加载器参数，自定义接口不带官方密钥",
              QStringLiteral("requests=%1 elapsed=%2ms last=%3")
                  .arg(requestLines.size())
                  .arg(retryElapsed)
                  .arg(QString::fromLatin1(requestLines.isEmpty() ? QByteArray()
                                                                  : requestLines.last())));

        requestLines.clear();
        truncateNextResponse = true;
        const AgentModPlatform::VersionListResult recovered =
            AgentModPlatform::listVersions(versionQuery);
        check(requestLines.size() == 2 && recovered.problem.isEmpty() &&
                  recovered.versions.size() == 1,
              "双平台解析：HTTP 200 正文中途断开后重试并读取完整列表", recovered.problem);

        AgentModPlatform::TargetQuery targetQuery;
        targetQuery.projectId = QStringLiteral("1380105");
        targetQuery.versionId = QStringLiteral("12345");
        targetQuery.expectedSha1 = QStringLiteral("aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa");
        targetQuery.gameVersion = QStringLiteral("1.20.1");
        targetQuery.loader = QStringLiteral("fabric");
        targetQuery.source = QStringLiteral("curseforge");
        targetQuery.apiBase = base;
        targetQuery.apiKey = QStringLiteral("test-key");
        requestLines.clear();
        sawApiKey = false;
        const AgentModPlatform::TargetResult target =
            AgentModPlatform::resolveTarget(targetQuery);
        check(target.problem.isEmpty() &&
                  target.target.source == QStringLiteral("curseforge") &&
                  target.target.fileName == QStringLiteral("etf-7.2.9.jar") &&
                  target.target.sha1.size() == 40 &&
                  target.target.url.contains(QStringLiteral("media.forgecdn.net")) &&
                  target.target.requiredProjectIds == QStringList{QStringLiteral("456")} &&
                  requestLines.size() == 1 &&
                  requestLines.constFirst().contains("/mods/1380105/files/12345") &&
                  !sawApiKey,
              "双平台解析：指定 versionId 走单文件接口，不再拉整张版本列表",
              target.problem);

        // 单文件接口 404 时退回版本列表；404 不算瞬时错误，不会重试 404 本身。
        singleFileStatus = 404;
        requestLines.clear();
        const AgentModPlatform::TargetResult fallback =
            AgentModPlatform::resolveTarget(targetQuery);
        singleFileStatus = 0;
        check(fallback.problem.isEmpty() && fallback.target.fileName == QStringLiteral("etf-7.2.9.jar") &&
                  requestLines.size() == 2 &&
                  requestLines.constFirst().contains("/mods/1380105/files/12345") &&
                  requestLines.constLast().contains("/mods/1380105/files?gameVersion=1.20.1"),
              "双平台解析：单文件接口 404 退回完整版本列表",
              fallback.problem);

        // 429 不是"接口没实现"，不退回完整版本列表（否则等于绕过限流再打一发）。
        singleFileStatus = 429;
        requestLines.clear();
        const AgentModPlatform::TargetResult throttled =
            AgentModPlatform::resolveTarget(targetQuery);
        singleFileStatus = 0;
        check(!throttled.problem.isEmpty() &&
                  throttled.problem.contains(QStringLiteral("429")) &&
                  requestLines.size() == 1 &&
                  requestLines.constFirst().contains("/mods/1380105/files/12345"),
              "双平台解析：单文件接口 429 不退回版本列表",
              throttled.problem);

        failAll = true;
        requestLines.clear();
        AgentModPlatform::VersionQuery missingQuery = versionQuery;
        missingQuery.projectId = QStringLiteral("999999");
        const AgentModPlatform::VersionListResult missing =
            AgentModPlatform::listVersions(missingQuery);
        failAll = false;
        check(!missing.problem.isEmpty() && missing.httpStatus == 404 &&
                  requestLines.size() == 1,
              "双平台解析：HTTP 404 不重试，保持原错误",
              missing.problem);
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
                  result.approval.value(QStringLiteral("sessionAllowAvailable")).toBool() &&
                  result.approval.value(QStringLiteral("batchMergeable")).toBool() &&
                  result.approval.value(QStringLiteral("platformNote")).toString().contains(
                      QStringLiteral("SHA-1")),
              "模组工具：解析项目号属于平台查询档，可「本会话允许」且卡上写明只发哈希");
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
                      QStringLiteral("not_found") &&
                  resolveCollector.result.data.value(QStringLiteral("platformHint")).toString() ==
                      QStringLiteral("modrinth_not_found") &&
                  resolveCollector.result.data.value(QStringLiteral("source")).toString() ==
                      QStringLiteral("modrinth"),
              "模组工具：认不出时回 not_found 与 Modrinth 提示，不编项目号",
              resolveCollector.result.summary);
        check(resolveCollector.result.summary.contains(QStringLiteral("resources.search")),
              "模组工具：Modrinth 未认领时提示可用 resources.search 查 CurseForge",
              resolveCollector.result.summary);

        // 显式要 CurseForge：不按 SHA-1 猜，直接指路 resources.search。
        const AgentToolResult cfResolve = resolveEngine.invoke(callFor(
            QStringLiteral("mods.resolveProject"),
            QJsonObject{{QStringLiteral("modId"), QStringLiteral("examplemod")},
                        {QStringLiteral("source"), QStringLiteral("curseforge")}}));
        check(cfResolve.status == AgentToolResult::Status::Error &&
                  cfResolve.data.value(QStringLiteral("platformHint")).toString() ==
                      QStringLiteral("use_resources_search") &&
                  cfResolve.data.value(QStringLiteral("source")).toString() ==
                      QStringLiteral("curseforge"),
              "模组工具：resolveProject 的 CurseForge 分支给出 resources.search 指路",
              cfResolve.summary);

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
    check(collector.result.data.value(QStringLiteral("changedFiles")).toArray().size() == 0 &&
              collector.result.data.value(QStringLiteral("profile")).toObject()
                  .value(QStringLiteral("ok")).toBool() &&
              collector.result.summary.contains(QStringLiteral("未发现可补的文件")) &&
              !collector.result.summary.contains(QStringLiteral("修复完成")),
          "模组工具：空变更时不报修复完成", collector.result.summary);
    {
        modHost.repairChangedFiles = QStringList{QStringLiteral("libraries/a.jar")};
        collector.done = false;
        result = engine.invoke(callFor(QStringLiteral("instance.repairCore")));
        check(result.status == AgentToolResult::Status::ApprovalRequired,
              "模组工具：核心修复再次请求审批");
        engine.resolveApproval(approvalIdOf(result), true);
        check(waitFor(collector), "模组工具：核心修复再次在时限内交付");
        check(collector.result.status == AgentToolResult::Status::Ok &&
                  collector.result.data.value(QStringLiteral("changedFiles")).toArray().size() == 1 &&
                  collector.result.summary.contains(QStringLiteral("修复完成")),
              "模组工具：changedFiles 非空时报告修复完成", collector.result.summary);
        modHost.repairChangedFiles.clear();
    }
    {
        modHost.repairProfileOk = false;
        modHost.repairProfileDeclarationsMissing = 2;
        collector.done = false;
        result = engine.invoke(callFor(QStringLiteral("instance.repairCore")));
        engine.resolveApproval(approvalIdOf(result), true);
        check(waitFor(collector), "模组工具：缺声明核心修复在时限内交付");
        check(collector.result.status == AgentToolResult::Status::Ok &&
                  collector.result.summary.contains(QStringLiteral("未发现可补的文件")) &&
                  collector.result.summary.contains(QStringLiteral("2 项声明缺失")) &&
                  collector.result.data.value(QStringLiteral("nextStep")).toString().contains(
                      QStringLiteral("loader.install")) &&
                  !collector.result.summary.contains(QStringLiteral("修复完成")),
              "模组工具：profile 有缺失时提示 loader.install / loader.attach",
              collector.result.summary);
        modHost.repairProfileOk = true;
        modHost.repairProfileDeclarationsMissing = 0;
    }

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
        check(graphCall.data.value(QStringLiteral("detail")).toString() ==
                  QStringLiteral("summary") &&
                  graphCall.data.value(QStringLiteral("nodes")).isDouble() &&
                  graphCall.data.value(QStringLiteral("edges")).isDouble() &&
                  graphCall.data.value(QStringLiteral("subgraphNodes")).isDouble() &&
                  graphCall.data.value(QStringLiteral("subgraphEdges")).isDouble() &&
                  graphCall.data.value(QStringLiteral("unsatisfiedConstraints")).isArray(),
              "模组工具：dependencyGraph 默认 summary 回计数与未满足约束数组",
              QString::fromUtf8(QJsonDocument(graphCall.data).toJson(QJsonDocument::Compact)));
        check(QJsonDocument(graphCall.data).toJson(QJsonDocument::Compact).size() < 16000,
              "模组工具：dependencyGraph summary 不超过内联上限");

        const AgentToolResult fullGraph = engine.invoke(callFor(
            QStringLiteral("mods.dependencyGraph"),
            QJsonObject{{QStringLiteral("modIds"),
                         QJsonArray{QStringLiteral("examplemod")}},
                        {QStringLiteral("depth"), 2},
                        {QStringLiteral("detail"), QStringLiteral("full")}}));
        check(fullGraph.status == AgentToolResult::Status::Ok &&
                  fullGraph.data.value(QStringLiteral("detail")).toString() ==
                      QStringLiteral("full") &&
                  fullGraph.data.value(QStringLiteral("nodes")).isArray() &&
                  fullGraph.data.value(QStringLiteral("edges")).isArray(),
              "模组工具：dependencyGraph detail=full 返回完整节点与边表",
              fullGraph.summary);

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
        QJsonArray fileHits;
        int fileArtifactLines = 0;
        check(fileList.contains(QLatin1Char('\n')) &&
                  artifacts.searchModel(
                      testContext().sessionId,
                      analysisData.value(QStringLiteral("filesArtifactId")).toString(),
                      QStringLiteral(".jar"), 50, 0, false, &fileHits, &fileArtifactLines) &&
                  fileArtifactLines > 1 && fileHits.size() >= 2,
              "PR3：filesArtifactId 为多行标准 JSON，可被 artifact.search 逐条命中",
              QStringLiteral("lines=%1 hits=%2").arg(fileArtifactLines).arg(fileHits.size()));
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
        // A5：一行只留挑版本要用的六格；文件清单与依赖清单不再整份进上下文。
        QStringList rowKeys = first.keys();
        rowKeys.sort();
        check(rowKeys == QStringList({QStringLiteral("datePublished"),
                                      QStringLiteral("gameVersions"), QStringLiteral("loaders"),
                                      QStringLiteral("sha1"), QStringLiteral("versionId"),
                                      QStringLiteral("versionNumber")}),
              "A5：版本行只留 versionId/版本号/支持版本/加载器/发布日期/sha1",
              rowKeys.join(QLatin1Char(',')));
        check(!QString::fromUtf8(QJsonDocument(versions).toJson(QJsonDocument::Compact))
                   .contains(QStringLiteral("url")),
              "★★★★ 版本列表**不返回下载地址**（地址只在 installFix 里本地解析）");
        check(first.value(QStringLiteral("sha1")).toString() ==
                  QStringLiteral("aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"),
              "A5：主文件哈希提到行顶层", first.value(QStringLiteral("sha1")).toString());

        const int fetched = modHost.versionListCalls;
        const AgentToolResult cached = engine.invoke(callFor(
            QStringLiteral("mods.listVersions"),
            QJsonObject{{QStringLiteral("projectId"), QStringLiteral("proj-example")},
                        {QStringLiteral("limit"), 1},
                        {QStringLiteral("offset"), 1}}));
        check(cached.status == AgentToolResult::Status::Ok &&
                  cached.data.value(QStringLiteral("versions")).toArray().isEmpty() &&
                  modHost.versionListCalls == fetched,
              "模组工具：同一项目改变 limit 或 offset 直接从缓存分页", cached.summary);

        // CurseForge 来源：请求带上 source，结果回显 source，缓存按来源分开。
        modHost.versionList = QJsonArray{
            QJsonObject{{QStringLiteral("versionId"), QStringLiteral("cf-ver-1")},
                        {QStringLiteral("versionNumber"), QStringLiteral("1.0.0")},
                        {QStringLiteral("versionType"), QStringLiteral("release")},
                        {QStringLiteral("gameVersions"), QJsonArray{QStringLiteral("1.20.1")}},
                        {QStringLiteral("loaders"), QJsonArray{QStringLiteral("fabric")}},
                        {QStringLiteral("dependencies"), QJsonArray{}}}};
        modHost.versionSources.clear();
        collector.done = false;
        collector.result = {};
        const AgentToolResult cfListAsked = engine.invoke(callFor(
            QStringLiteral("mods.listVersions"),
            QJsonObject{{QStringLiteral("projectId"), QStringLiteral("1380105")},
                        {QStringLiteral("source"), QStringLiteral("curseforge")}}));
        check(cfListAsked.status == AgentToolResult::Status::ApprovalRequired,
              "模组工具：CurseForge 版本列表也要确认", cfListAsked.summary);
        const AgentToolResult cfListPending =
            engine.resolveApproval(approvalIdOf(cfListAsked), true);
        check(cfListPending.status == AgentToolResult::Status::Pending &&
                  waitFor(collector),
              "模组工具：CurseForge 版本列表在时限内交付");
        check(modHost.versionSources == QStringList{QStringLiteral("curseforge")} &&
                  collector.result.status == AgentToolResult::Status::Ok &&
                  collector.result.data.value(QStringLiteral("source")).toString() ==
                      QStringLiteral("curseforge") &&
                  collector.result.data.value(QStringLiteral("versions")).toArray().size() == 1 &&
                  collector.result.data.value(QStringLiteral("versions")).toArray().at(0)
                          .toObject().value(QStringLiteral("versionId")).toString() ==
                      QStringLiteral("cf-ver-1"),
              "模组工具：listVersions 按 source 查询并在结果回显",
              collector.result.summary);
        modHost.versionList = QJsonArray{};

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
        modHost.versionListStatus = 503;
        modHost.versionListProblem = QStringLiteral("HTTP 503");
        collector.done = false;
        const auto unavailableApproval = engine.invoke(callFor(
            QStringLiteral("mods.listVersions"),
            QJsonObject{{QStringLiteral("projectId"), QStringLiteral("unavailable-project")}}));
        engine.resolveApproval(approvalIdOf(unavailableApproval), true);
        check(waitFor(collector) &&
                  collector.result.data.value(QStringLiteral("errorCode")) ==
                      QLatin1String("network_error") &&
                  collector.result.data.value(QStringLiteral("retryable")).toBool() &&
                  collector.result.error.retryable,
              "模组工具：平台 5xx 失败标为可重试", collector.result.summary);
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
                    {QStringLiteral("source"), QStringLiteral("curseforge")},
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
    check(modHost.lastResolveSource == QStringLiteral("curseforge") &&
              collector.result.data.value(QStringLiteral("source")).toString() ==
                  QStringLiteral("curseforge"),
          "模组工具：installFix 的 source 透传到解析并在结果回显",
          modHost.lastResolveSource);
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

    // 下载已写暂存、校验结果尚未交付时取消。紧接着开始下一次，上一代不得交付。
    modHost.downloadBody = body;
    modHost.downloadSha1Override.clear();
    modHost.stagingPathSeen.clear();
    const auto retryInstall = [&] {
        collector.done = false;
        const auto pending = engine.invoke(callFor(
            QStringLiteral("mods.installFix"),
            QJsonObject{{QStringLiteral("projectId"), QStringLiteral("proj-fixed")},
                        {QStringLiteral("workspaceId"), workspace.id}}));
        engine.resolveApproval(approvalIdOf(pending), true);
    };
    retryInstall();
    for (int i = 0; i < 8 && modHost.stagingPathSeen.isEmpty(); ++i) pumpOneTurn();
    check(!collector.done && QFileInfo::exists(modHost.stagingPathSeen),
          "模组工具：校验结果返回前只写暂存目录");
    engine.cancelPending();
    check(collector.done && collector.result.error.kind == Agent::ErrorKind::Cancelled &&
              modHost.cancelledStagingDir == QFileInfo(modHost.stagingPathSeen).absolutePath() &&
              !QFileInfo::exists(modHost.cancelledStagingDir),
          "模组工具：取消传给同一暂存目录的下载作业，随后清理暂存");
    modHost.resolvedTarget.size = body.size() + 1;
    retryInstall();
    check(waitFor(collector) && collector.result.status == AgentToolResult::Status::Error &&
              collector.result.data.value(QStringLiteral("errorCode")).toString() ==
                  QStringLiteral("integrity_failure") &&
              !QFileInfo::exists(installedPath),
          "模组工具：忽略取消后的旧回调，新作业即使哈希相同也要核对大小", collector.result.summary);
    modHost.resolvedTarget.size = body.size();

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
    check(collector.result.status == AgentToolResult::Status::Error &&
              collector.result.error.retryable &&
              collector.result.data.value(QStringLiteral("retryable")).toBool(),
          "模组工具：前置缺失整批失败并标可重试", collector.result.summary);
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

    // ---------------------------------------------------------------- 自动替换与幂等（M5）
    {
        AgentWorkspaceStore autoWorkspaces;
        AgentWorkspaceRecord autoWorkspace;
        autoWorkspace.id = AgentWorkspaceStore::newId();
        autoWorkspace.sourceInstanceId = testContext().instanceId;
        autoWorkspace.versionId = AgentWorkspaceStore::newVersionId(autoWorkspace.id);
        autoWorkspace.rootPath = autoWorkspaces.workspaceRoot(autoWorkspace.id);
        autoWorkspace.status = QStringLiteral("ready");
        const QString autoMods = autoWorkspace.rootPath + QStringLiteral("/versions/") +
                                 autoWorkspace.versionId + QStringLiteral("/mods");
        QDir().mkpath(autoMods);
        QString autoProblem;
        check(autoWorkspaces.create(autoWorkspace, &autoProblem),
              "自动替换夹具：建工作区", autoProblem);
        AgentRepairTransactionStore autoTransactions;
        AgentRepairTransactionRecord autoRecord;
        autoRecord.id = AgentRepairTransactionStore::newId();
        autoRecord.instanceId = testContext().instanceId;
        autoRecord.workspaceId = autoWorkspace.id;
        autoRecord.state = QStringLiteral("ready");
        autoRecord.scopes = QStringList{QStringLiteral("mods")};
        check(autoTransactions.create(autoRecord, &autoProblem),
              "自动替换夹具：建事务", autoProblem);

        QTemporaryDir jarTemp;
        check(jarTemp.isValid(), "自动替换夹具：临时 JAR 目录");
        const QString oldEtfPath = jarTemp.filePath(QStringLiteral("etf-7.1.0.jar"));
        const QString newEtfPath = jarTemp.filePath(QStringLiteral("etf-7.2.9.jar"));
        const QString emfPath = jarTemp.filePath(QStringLiteral("emf-3.2.2.jar"));
        check(makeFakeJar(oldEtfPath,
                          {{QStringLiteral("fabric.mod.json"),
                            QByteArrayLiteral(R"({"id":"entity_texture_features","version":"7.1.0"})")}}),
              "自动替换夹具：造旧 ETF JAR");
        check(makeFakeJar(newEtfPath,
                          {{QStringLiteral("fabric.mod.json"),
                            QByteArrayLiteral(R"({"id":"entity_texture_features","version":"7.2.9"})")}}),
              "自动替换夹具：造新 ETF JAR");
        check(makeFakeJar(emfPath,
                          {{QStringLiteral("fabric.mod.json"),
                            QByteArrayLiteral(R"({"id":"entity_model_features","version":"3.2.2"})")}}),
              "自动替换夹具：造 EMF JAR");
        const QByteArray oldEtfBytes = [&] {
            QFile f(oldEtfPath);
            return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
        }();
        const QByteArray newEtfBytes = [&] {
            QFile f(newEtfPath);
            return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
        }();
        const QByteArray emfBytes = [&] {
            QFile f(emfPath);
            return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
        }();
        writeFile(autoMods + QStringLiteral("/etf-7.1.0.jar"), oldEtfBytes);

        modHost.targetsByProject.clear();
        modHost.downloadBodiesByFileName.clear();
        modHost.downloadSha1Override.clear();
        modHost.resolveProblem.clear();
        modHost.resolvedTarget = AgentHostModTarget{};
        AgentHostModTarget emfTarget;
        emfTarget.projectId = QStringLiteral("proj-emf");
        emfTarget.versionId = QStringLiteral("ver-emf-322");
        emfTarget.versionNumber = QStringLiteral("3.2.2");
        emfTarget.fileName = QStringLiteral("emf-3.2.2.jar");
        emfTarget.sha1 = sha1Of(emfBytes);
        emfTarget.size = emfBytes.size();
        emfTarget.source = QStringLiteral("modrinth");
        emfTarget.requiredProjectIds = QStringList{QStringLiteral("proj-etf")};
        AgentHostModTarget etfTarget;
        etfTarget.projectId = QStringLiteral("proj-etf");
        etfTarget.versionId = QStringLiteral("ver-etf-729");
        etfTarget.versionNumber = QStringLiteral("7.2.9");
        etfTarget.fileName = QStringLiteral("etf-7.2.9.jar");
        etfTarget.sha1 = sha1Of(newEtfBytes);
        etfTarget.size = newEtfBytes.size();
        etfTarget.source = QStringLiteral("modrinth");
        modHost.targetsByProject.insert(QStringLiteral("proj-emf"), emfTarget);
        modHost.targetsByProject.insert(QStringLiteral("proj-etf"), etfTarget);
        modHost.downloadBodiesByFileName.insert(QStringLiteral("emf-3.2.2.jar"), emfBytes);
        modHost.downloadBodiesByFileName.insert(QStringLiteral("etf-7.2.9.jar"), newEtfBytes);

        Collector autoCollector;
        autoCollector.attach(&engine);
        const auto requestEmf = [&] {
            return engine.invoke(callFor(
                QStringLiteral("mods.installFix"),
                QJsonObject{{QStringLiteral("projectId"), QStringLiteral("proj-emf")},
                            {QStringLiteral("workspaceId"), autoWorkspace.id}}));
        };
        const QString oldEmf = QDir(autoMods).filePath(emfTarget.fileName);
        check(makeFakeJar(oldEmf,
                          {{QStringLiteral("fabric.mod.json"),
                            QByteArrayLiteral(R"({"id":"entity_model_features","version":"3.2.1"})")}}),
              "回滚夹具：写入与新版同名的旧 EMF JAR");
        const auto readOldEmf = [&oldEmf] {
            QFile file(oldEmf);
            return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
        };
        const QByteArray oldEmfBytes = readOldEmf();
        check(!oldEmfBytes.isEmpty() && sha1Of(oldEmfBytes) != emfTarget.sha1,
              "回滚夹具：旧版与新版的哈希不同");

        // 模拟前置下载已确认，随后它的暂存文件消失。主模组已经落盘，旧版的同名路径被占用。
        modHost.missingStagedFileName = etfTarget.fileName;
        const auto interrupted = requestEmf();
        engine.resolveApproval(approvalIdOf(interrupted), true);
        check(waitFor(autoCollector) && autoCollector.result.status == AgentToolResult::Status::Error &&
                  autoCollector.result.summary.contains(etfTarget.fileName),
              "回滚夹具：第二个 JAR 在写入工作区时失败", autoCollector.result.summary);
        check(!oldEmfBytes.isEmpty() && readOldEmf() == oldEmfBytes &&
                  !QFileInfo::exists(QDir(autoMods).filePath(etfTarget.fileName)) &&
                  QDir(QFileInfo(autoMods).absolutePath())
                      .entryList({QStringLiteral(".wtfml-mod-replace-*")}, QDir::Dirs | QDir::Hidden).isEmpty(),
              "回滚：先移除已落盘的新 JAR，再恢复同名旧 JAR，并清理暂存");
        modHost.missingStagedFileName.clear();
        autoCollector.done = false;
        const AgentToolResult autoAsk = requestEmf();
        check(autoAsk.status == AgentToolResult::Status::ApprovalRequired,
              "自动替换：EMF 安装先审批", autoAsk.summary);
        engine.resolveApproval(approvalIdOf(autoAsk), true);
        check(waitFor(autoCollector), "自动替换：安装在时限内交付");
        check(autoCollector.result.status == AgentToolResult::Status::Ok,
              "自动替换：EMF 与自动前置安装成功", autoCollector.result.summary);
        check(QFileInfo::exists(autoMods + QStringLiteral("/emf-3.2.2.jar")) &&
                  QFileInfo::exists(autoMods + QStringLiteral("/etf-7.2.9.jar")) &&
                  !QFileInfo::exists(autoMods + QStringLiteral("/etf-7.1.0.jar")),
              "自动替换：工作区旧的 ETF 7.1 被 7.2.9 替换且没有重复 JAR",
              QDir(autoMods).entryList(QDir::Files, QDir::Name).join(QLatin1Char(',')));
        const QStringList replacedNames = [&autoCollector] {
            QStringList names;
            for (const QJsonValue &v :
                 autoCollector.result.data.value(QStringLiteral("replaced")).toArray()) {
                names.append(v.toString());
            }
            return names;
        }();
        check(replacedNames.contains(QStringLiteral("etf-7.1.0.jar")),
              "自动替换：replaced 列出旧 ETF 文件名", replacedNames.join(QLatin1Char(',')));

        // 重复安装同版本：同哈希进入 skippedExisting / alreadyInstalled，不再写第二个文件也不再发起网络下载。
        const int downloadsBeforeRepeat = modHost.downloadCalls;
        autoCollector.done = false;
        autoCollector.result = {};
        AgentToolResult againAsk = engine.invoke(callFor(
            QStringLiteral("mods.installFix"),
            QJsonObject{{QStringLiteral("projectId"), QStringLiteral("proj-emf")},
                        {QStringLiteral("workspaceId"), autoWorkspace.id}}));
        engine.resolveApproval(approvalIdOf(againAsk), true);
        check(waitFor(autoCollector), "自动替换：重复安装在时限内交付");
        check(autoCollector.result.status == AgentToolResult::Status::Ok &&
                  autoCollector.result.data.value(QStringLiteral("alreadyInstalled")).toBool() &&
                  autoCollector.result.data.value(QStringLiteral("skippedExisting")).toArray().size() == 2 &&
                  modHost.downloadCalls == downloadsBeforeRepeat &&
                  QDir(autoMods).entryList(QDir::Files, QDir::Name).size() == 2,
              "自动替换：重复安装同版本幂等，不产生重复 JAR 且跳过网络下载",
              autoCollector.result.summary);
        autoTransactions.updateState(autoRecord.id, QStringLiteral("rolled_back"), QString(),
                                     &autoProblem);
        autoWorkspaces.remove(autoWorkspace.id, true, &autoProblem);

        // 求解器接上已装声明：fluidium 声明 duplicationless >=1.1.5 未装。
        QTemporaryDir fluidTemp;
        check(fluidTemp.isValid(), "已装约束夹具：临时目录");
        const QString fluidMods = fluidTemp.filePath(QStringLiteral("mods"));
        QDir().mkpath(fluidMods);
        const QString fluidJar = fluidMods + QStringLiteral("/fluidium-1.0.jar");
        check(makeFakeJar(fluidJar,
                          {{QStringLiteral("fabric.mod.json"),
                            QByteArrayLiteral(R"({"id":"fluidium","version":"1.0.0","depends":{"minecraft":">=1.20","duplicationless":">=1.1.5"}})")}}),
              "已装约束夹具：造 fluidium JAR");
        FakeLauncherHost fluidLauncher;
        fluidLauncher.modsDirectoryPath = fluidMods;
        AgentHostModEntry fluidEntry;
        fluidEntry.fileName = QStringLiteral("fluidium-1.0.jar");
        fluidEntry.enabled = true;
        fluidEntry.bytes = QFileInfo(fluidJar).size();
        fluidEntry.path = fluidJar;
        fluidLauncher.modEntries.append(fluidEntry);
        FakeModHost fluidHost;
        fluidHost.versionListsByProject.insert(
            QStringLiteral("proj-dup"),
            QJsonArray{QJsonObject{
                {QStringLiteral("versionId"), QStringLiteral("ver-dup-116")},
                {QStringLiteral("versionNumber"), QStringLiteral("1.1.6")},
                {QStringLiteral("versionType"), QStringLiteral("release")},
                {QStringLiteral("gameVersions"), QJsonArray{QStringLiteral("1.20.1")}},
                {QStringLiteral("loaders"), QJsonArray{QStringLiteral("fabric")}},
                {QStringLiteral("dependencies"), QJsonArray{}}}});
        AgentModToolEngine fluidEngine(&fluidLauncher, &fluidHost,
                                       [](QString *) { return testContext(); },
                                       QCoreApplication::instance());
        Collector fluidCollector;
        fluidCollector.attach(&fluidEngine);
        const AgentToolResult fluidAsk = fluidEngine.invoke(callFor(
            QStringLiteral("mods.resolveCompatibleSet"),
            QJsonObject{{QStringLiteral("source"), QStringLiteral("curseforge")},
                        {QStringLiteral("targets"),
                         QJsonArray{QJsonObject{{QStringLiteral("projectId"),
                                                 QStringLiteral("proj-dup")},
                                                {QStringLiteral("modId"),
                                                 QStringLiteral("duplicationless")}}}}}));
        check(fluidAsk.status == AgentToolResult::Status::ApprovalRequired,
              "已装约束：求解前要确认", fluidAsk.summary);
        fluidEngine.resolveApproval(approvalIdOf(fluidAsk), true);
        check(waitFor(fluidCollector), "已装约束：求解在时限内交付");
        const AgentToolResult fluidResult = fluidCollector.result;
        check(fluidResult.status == AgentToolResult::Status::Ok &&
                  fluidResult.data.value(QStringLiteral("solved")).toBool() &&
                  fluidResult.data.value(QStringLiteral("source")).toString() ==
                      QStringLiteral("curseforge") &&
                  fluidHost.versionSources.contains(QStringLiteral("curseforge")) &&
                  fluidResult.data.value(QStringLiteral("installedConstraintsChecked")).toBool(),
              "已装约束：求解覆盖已装模组声明、透传 source 并标 installedConstraintsChecked",
              fluidResult.summary);
        bool fluidInstall = false;
        for (const QJsonValue &value :
             fluidResult.data.value(QStringLiteral("changes")).toArray()) {
            const QJsonObject change = value.toObject();
            if (change.value(QStringLiteral("kind")).toString() == QStringLiteral("install") &&
                change.value(QStringLiteral("modId")).toString() ==
                    QStringLiteral("duplicationless") &&
                change.value(QStringLiteral("source")).toString() ==
                    QStringLiteral("curseforge")) {
                fluidInstall = true;
            }
        }
        check(fluidInstall, "已装约束：缺失前置出现在 changes 的 install 里",
              QString::fromUtf8(QJsonDocument(fluidResult.data).toJson(QJsonDocument::Compact)));
    }

    // ---------------------------------------------------------------- 自动前置不覆盖本事务改过的文件
    {
        AgentWorkspaceStore keepWorkspaces;
        AgentWorkspaceRecord keepWorkspace;
        keepWorkspace.id = AgentWorkspaceStore::newId();
        keepWorkspace.sourceInstanceId = testContext().instanceId;
        keepWorkspace.versionId = AgentWorkspaceStore::newVersionId(keepWorkspace.id);
        keepWorkspace.rootPath = keepWorkspaces.workspaceRoot(keepWorkspace.id);
        keepWorkspace.status = QStringLiteral("ready");
        const QString keepMods = keepWorkspace.rootPath + QStringLiteral("/versions/") +
                                 keepWorkspace.versionId + QStringLiteral("/mods");
        QDir().mkpath(keepMods);
        QString keepProblem;
        check(keepWorkspaces.create(keepWorkspace, &keepProblem),
              "保留前置夹具：建工作区", keepProblem);

        // 工作区里已经有一份 ETF 7.2.0（上一张计划显式装的），基线里记的是另一个哈希：
        // 也就是「本事务改过这个文件」。
        QTemporaryDir keepJarTemp;
        check(keepJarTemp.isValid(), "保留前置夹具：临时 JAR 目录");
        const QString chosenEtfPath = keepJarTemp.filePath(QStringLiteral("etf-7.2.0.jar"));
        check(makeFakeJar(chosenEtfPath,
                          {{QStringLiteral("fabric.mod.json"),
                            QByteArrayLiteral(R"({"id":"entity_texture_features","version":"7.2.0"})")}}),
              "保留前置夹具：造计划选定的 ETF JAR");
        const QByteArray chosenEtfBytes = [&] {
            QFile f(chosenEtfPath);
            return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
        }();
        writeFile(keepMods + QStringLiteral("/etf-7.2.0.jar"), chosenEtfBytes);

        AgentRepairTransactionStore keepTransactions;
        AgentRepairTransactionRecord keepRecord;
        keepRecord.id = AgentRepairTransactionStore::newId();
        keepRecord.instanceId = testContext().instanceId;
        keepRecord.workspaceId = keepWorkspace.id;
        keepRecord.state = QStringLiteral("ready");
        keepRecord.scopes = QStringList{QStringLiteral("mods")};
        keepRecord.baseline = QJsonObject{
            {QStringLiteral("mods/etf-7.2.0.jar"),
             QString::fromLatin1(QCryptographicHash::hash(QByteArrayLiteral("baseline-bytes"),
                                                          QCryptographicHash::Sha256)
                                     .toHex())}};
        check(keepTransactions.create(keepRecord, &keepProblem),
              "保留前置夹具：建事务", keepProblem);

        const QString mainJarPath = keepJarTemp.filePath(QStringLiteral("emf-3.3.5.jar"));
        const QString depJarPath = keepJarTemp.filePath(QStringLiteral("etf-7.2.10.jar"));
        check(makeFakeJar(mainJarPath,
                          {{QStringLiteral("fabric.mod.json"),
                            QByteArrayLiteral(R"({"id":"entity_model_features","version":"3.3.5"})")}}),
              "保留前置夹具：造主模组 JAR");
        check(makeFakeJar(depJarPath,
                          {{QStringLiteral("fabric.mod.json"),
                            QByteArrayLiteral(R"({"id":"entity_texture_features","version":"7.2.10"})")}}),
              "保留前置夹具：造平台最新版 ETF JAR");
        const QByteArray mainBytes = [&] {
            QFile f(mainJarPath);
            return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
        }();
        const QByteArray depBytes = [&] {
            QFile f(depJarPath);
            return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
        }();

        FakeModHost keepHost;
        AgentHostModTarget keepMain;
        keepMain.projectId = QStringLiteral("proj-keep-emf");
        keepMain.versionId = QStringLiteral("ver-keep-emf");
        keepMain.versionNumber = QStringLiteral("3.3.5");
        keepMain.modId = QStringLiteral("entity_model_features");
        keepMain.fileName = QStringLiteral("emf-3.3.5.jar");
        keepMain.sha1 = sha1Of(mainBytes);
        keepMain.size = mainBytes.size();
        keepMain.source = QStringLiteral("modrinth");
        keepMain.requiredProjectIds = QStringList{QStringLiteral("proj-keep-etf")};
        AgentHostModTarget keepDep;
        keepDep.projectId = QStringLiteral("proj-keep-etf");
        keepDep.versionId = QStringLiteral("ver-keep-etf");
        keepDep.versionNumber = QStringLiteral("7.2.10");
        keepDep.modId = QStringLiteral("entity_texture_features");
        keepDep.fileName = QStringLiteral("etf-7.2.10.jar");
        keepDep.sha1 = sha1Of(depBytes);
        keepDep.size = depBytes.size();
        keepDep.source = QStringLiteral("modrinth");
        keepHost.targetsByProject.insert(QStringLiteral("proj-keep-emf"), keepMain);
        keepHost.targetsByProject.insert(QStringLiteral("proj-keep-etf"), keepDep);
        keepHost.downloadBodiesByFileName.insert(QStringLiteral("emf-3.3.5.jar"), mainBytes);
        keepHost.downloadBodiesByFileName.insert(QStringLiteral("etf-7.2.10.jar"), depBytes);

        FakeLauncherHost keepLauncher;
        AgentModToolEngine keepEngine(&keepLauncher, &keepHost,
                                      [](QString *) { return testContext(); },
                                      QCoreApplication::instance());
        Collector keepCollector;
        keepCollector.attach(&keepEngine);
        const AgentToolResult keepAsk = keepEngine.invoke(callFor(
            QStringLiteral("mods.installFix"),
            QJsonObject{{QStringLiteral("projectId"), QStringLiteral("proj-keep-emf")},
                        {QStringLiteral("workspaceId"), keepWorkspace.id}}));
        check(keepAsk.status == AgentToolResult::Status::ApprovalRequired,
              "保留前置：安装先审批", keepAsk.summary);
        keepEngine.resolveApproval(approvalIdOf(keepAsk), true);
        check(waitFor(keepCollector), "保留前置：安装在时限内交付");
        const QJsonArray skippedDeps =
            keepCollector.result.data.value(QStringLiteral("skippedDependencies")).toArray();
        const QByteArray keptBytes = [&] {
            QFile f(keepMods + QStringLiteral("/etf-7.2.0.jar"));
            return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
        }();
        check(keepCollector.result.status == AgentToolResult::Status::Ok &&
                  skippedDeps.size() == 1 &&
                  skippedDeps.first().toObject().value(QStringLiteral("keptFileName")).toString() ==
                      QStringLiteral("etf-7.2.0.jar") &&
                  !QFileInfo::exists(keepMods + QStringLiteral("/etf-7.2.10.jar")) &&
                  keptBytes == chosenEtfBytes,
              "保留前置：自动前置不覆盖本事务已改过的同 mod id 文件",
              keepCollector.result.summary);
        keepTransactions.updateState(keepRecord.id, QStringLiteral("rolled_back"), QString(),
                                     &keepProblem);
        keepWorkspaces.remove(keepWorkspace.id, true, &keepProblem);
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

    // ---------------------------------------------------------------- Forge Jar-in-Jar、双加载器隔离、模组间版本约束与 CF 指纹回退
    {
        // 1) ModVersionDeclaration 同前缀 Forge 版本区间
        check(ModVersionDeclaration::matches(QJsonValue(QStringLiteral("[1.20-2.16.19,)")),
                                             QStringLiteral("1.20-2.13.45")) ==
                  ModVersionDeclaration::Match::No,
              "版本范围：同前缀 Forge 版本 1.20-2.13.45 不满足 [1.20-2.16.19,)");
        check(ModVersionDeclaration::matches(QJsonValue(QStringLiteral("[1.20-2.16.19,)")),
                                             QStringLiteral("1.20-2.16.26")) ==
                  ModVersionDeclaration::Match::Yes,
              "版本范围：同前缀 Forge 版本 1.20-2.16.26 满足 [1.20-2.16.19,)");
        check(ModVersionDeclaration::matches(QJsonValue(QStringLiteral("[1.20-2.16.19,)")),
                                             QStringLiteral("1.21-2.16.26")) ==
                  ModVersionDeclaration::Match::Unknown,
              "版本范围：不同前缀保守判 Unknown");

        // 2) ModDeclarations 解析 Forge META-INF/jarjar/metadata.json 与 FMLModType
        {
            ModDeclarations::Mod parsedJarJar;
            const QHash<QString, QByteArray> entries{
                {QStringLiteral("META-INF/jarjar/metadata.json"),
                 QByteArrayLiteral(R"({"jars":[{"path":"META-INF/jarjar/kffmod-4.11.0.jar"}]})")},
                {QStringLiteral("META-INF/MANIFEST.MF"),
                 QByteArrayLiteral("Manifest-Version: 1.0\r\nFMLModType: LANGPROVIDER\r\n")}};
            ModDeclarations::parse(QStringLiteral("kotlinforforge-4.11.0-all.jar"), entries, {},
                                   &parsedJarJar);
            check(ModDeclarations::nestedJarEntries(parsedJarJar) ==
                          QStringList{QStringLiteral("META-INF/jarjar/kffmod-4.11.0.jar")} &&
                      parsedJarJar.fmlModType == QStringLiteral("LANGPROVIDER") &&
                      parsedJarJar.problem.isEmpty(),
                  "模组声明：识别 Forge jarjar/metadata.json 与 FMLModType: LANGPROVIDER");
        }

        // 3) AgentModCompat：双加载器 JAR 不泄漏另一加载器的依赖 + 模组间版本约束检查
        {
            ModDeclarations::Mod dualMod;
            const QHash<QString, QByteArray> dualEntries{
                {QStringLiteral("fabric.mod.json"),
                 QByteArrayLiteral(R"({"id":"satisfying_buttons","version":"1.1.2","depends":{"minecraft":"1.20.1","fabric-api":"*"}})")},
                {QStringLiteral("META-INF/mods.toml"),
                 QByteArrayLiteral("[[mods]]\nmodId=\"satisfying_buttons\"\nversion=\"1.1.2\"\n"
                                   "[[dependencies.satisfying_buttons]]\nmodId=\"forge\"\nmandatory=true\nversionRange=\"[47,)\"\n"
                                   "[[dependencies.satisfying_buttons]]\nmodId=\"minecraft\"\nmandatory=true\nversionRange=\"[1.20.1,1.21)\"\n")}};
            ModDeclarations::parse(QStringLiteral("satisfying_buttons-forge-1.1.2.jar"), dualEntries, {}, &dualMod);

            ModDeclarations::Mod esfMod;
            ModDeclarations::parse(
                QStringLiteral("esf-0.8.2.jar"),
                {{QStringLiteral("META-INF/mods.toml"),
                  QByteArrayLiteral("[[mods]]\nmodId=\"entity_sound_features\"\nversion=\"0.8.2\"\n"
                                    "[[dependencies.entity_sound_features]]\nmodId=\"entity_texture_features\"\nmandatory=true\nversionRange=\"[7.2,)\"\n")}},
                {}, &esfMod);

            ModDeclarations::Mod etfMod;
            ModDeclarations::parse(
                QStringLiteral("etf-7.1.jar"),
                {{QStringLiteral("META-INF/mods.toml"),
                  QByteArrayLiteral("[[mods]]\nmodId=\"entity_texture_features\"\nversion=\"7.1\"\n")}},
                {}, &etfMod);

            ModDeclarations::Mod kffMod;
            ModDeclarations::parse(
                QStringLiteral("kotlinforforge-4.11.0-all.jar"),
                {{QStringLiteral("META-INF/MANIFEST.MF"),
                  QByteArrayLiteral("FMLModType: LANGPROVIDER\r\n")}},
                {}, &kffMod);

            auto wrap = [](const QString &name, const ModDeclarations::Mod &decl) {
                AgentModCompat::InstalledFile f;
                f.fileName = name;
                f.enabled = true;
                f.bytes = 1024;
                f.declaration = decl;
                return f;
            };
            AgentModCompat::Target forgeTarget;
            forgeTarget.gameVersion = QStringLiteral("1.20.1");
            forgeTarget.loader = QStringLiteral("forge");
            forgeTarget.loaderVersion = QStringLiteral("47.3.22");
            forgeTarget.javaMajor = 17;

            const AgentModCompat::Analysis analysis = AgentModCompat::analyzeLocal(
                {wrap(QStringLiteral("satisfying_buttons-forge-1.1.2.jar"), dualMod),
                 wrap(QStringLiteral("esf-0.8.2.jar"), esfMod),
                 wrap(QStringLiteral("etf-7.1.jar"), etfMod),
                 wrap(QStringLiteral("kotlinforforge-4.11.0-all.jar"), kffMod)},
                forgeTarget);
            check(!hasIssue(analysis, QStringLiteral("missing_dependency"),
                            QStringLiteral("satisfying_buttons-forge-1.1.2.jar")),
                  "兼容判定：双加载器 JAR 在 Forge 实例下不误报缺 fabric-api");
            check(!hasIssue(analysis, QStringLiteral("unknown"),
                            QStringLiteral("kotlinforforge-4.11.0-all.jar")),
                  "兼容判定：FMLModType: LANGPROVIDER 不误报无模组声明");
            const AgentModCompat::Issue *depMismatch = findIssue(
                analysis, QStringLiteral("incompatible_version"), QStringLiteral("esf-0.8.2.jar"));
            check(depMismatch != nullptr &&
                      depMismatch->detail.contains(QStringLiteral("entity_texture_features")) &&
                      depMismatch->detail.contains(QStringLiteral("[7.2,)")),
                  "兼容判定：模组间前置版本过低直接报 incompatible_version",
                  depMismatch != nullptr ? depMismatch->detail : QString());
        }

        // 4) mods.resolveProject：Modrinth 未命中时自动回退 CurseForge 指纹反查
        {
            QTemporaryDir cfTemp;
            check(cfTemp.isValid(), "CF 指纹夹具：临时目录");
            const QString cfMods = cfTemp.filePath(QStringLiteral("mods"));
            QDir().mkpath(cfMods);
            const QString cfJar = cfMods + QStringLiteral("/citadel_fix-1.2.jar");
            check(makeFakeJar(
                      cfJar,
                      {{QStringLiteral("META-INF/mods.toml"),
                        QByteArrayLiteral("[[mods]]\nmodId=\"citadel_fix\"\nversion=\"1.2\"\n")}}),
                  "CF 指纹夹具：造 citadel_fix JAR");
            FakeLauncherHost cfLauncher;
            cfLauncher.modsDirectoryPath = cfMods;
            AgentHostModEntry cfEntry;
            cfEntry.fileName = QStringLiteral("citadel_fix-1.2.jar");
            cfEntry.enabled = true;
            cfEntry.bytes = QFileInfo(cfJar).size();
            cfEntry.path = cfJar;
            cfLauncher.modEntries.append(cfEntry);
            FakeModHost cfModHost;
            cfModHost.supportCurseForgeFingerprint = true;
            cfModHost.platformEntries = {};  // Modrinth 未命中
            AgentModCompat::PlatformEntry cfHit;
            cfHit.projectId = QStringLiteral("1265931");
            cfHit.versionId = QStringLiteral("6539241");
            cfHit.versionNumber = QStringLiteral("citadel_fix-1.2.jar");
            cfModHost.cfFingerprintEntries = {cfHit};
            AgentModToolEngine cfEngine(&cfLauncher, &cfModHost,
                                        [](QString *p) {
                                            if (p != nullptr) p->clear();
                                            AgentToolContext ctx = testContext();
                                            ctx.permissionMode = AgentPermissionMode::Auto;
                                            return ctx;
                                        },
                                        QCoreApplication::instance());
            Collector cfCollector;
            cfCollector.attach(&cfEngine);
            const AgentToolResult ask = cfEngine.invoke(callFor(
                QStringLiteral("mods.resolveProject"),
                QJsonObject{{QStringLiteral("modId"), QStringLiteral("citadel_fix")}}));
            if (ask.status == AgentToolResult::Status::ApprovalRequired) {
                cfEngine.resolveApproval(approvalIdOf(ask), true);
            }
            check(waitFor(cfCollector), "CF 指纹回退：在时限内交付");
            check(cfCollector.result.status == AgentToolResult::Status::Ok &&
                      cfCollector.result.data.value(QStringLiteral("source")).toString() ==
                          QStringLiteral("curseforge") &&
                      cfCollector.result.data.value(QStringLiteral("matchedBy")).toString() ==
                          QStringLiteral("fingerprint") &&
                      cfCollector.result.data.value(QStringLiteral("projectId")).toString() ==
                          QStringLiteral("1265931") &&
                      cfModHost.cfFingerprintCalls == 1,
                  "CF 指纹回退：Modrinth 未命中时自动按 CurseForge 指纹精确认领项目号",
                  cfCollector.result.summary);
        }
    }

    // ---------------------------------------------------------------- #467：目标版本查询与项目号查询
    {
        // 1) 纯函数：平台要求的前置项目号对不上时，按那个项目可能对应的 mod id 再对一遍
        //    已启用文件提供的 id（含嵌套 JAR）。
        {
            AgentModCompat::InstalledFile modmenu;
            modmenu.fileName = QStringLiteral("modmenu.jar");
            modmenu.enabled = true;
            modmenu.sha1 = QStringLiteral("aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa");
            modmenu.declaration.modId = QStringLiteral("modmenu");
            AgentModCompat::InstalledFile wrapper;
            wrapper.fileName = QStringLiteral("gca_wrapper.jar");
            wrapper.enabled = true;
            wrapper.sha1 = QStringLiteral("bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb");
            wrapper.declaration.modId = QStringLiteral("gca_wrapper");
            wrapper.declaration.embeddedIds = QStringList{QStringLiteral("placeholder-api")};
            wrapper.declaration.providedIds =
                QStringList{QStringLiteral("gca_wrapper"), QStringLiteral("placeholder-api")};
            AgentModCompat::PlatformEntry entry;
            entry.sha1 = modmenu.sha1;
            entry.projectId = QStringLiteral("modmenu-proj");
            entry.requiredProjectIds = QStringList{QStringLiteral("eXts2L7r")};
            AgentModCompat::Target target;
            target.gameVersion = QStringLiteral("1.21.11");
            target.loader = QStringLiteral("fabric");
            const QList<AgentModCompat::InstalledFile> files{modmenu, wrapper};

            AgentModCompat::Analysis withoutIdentities;
            AgentModCompat::applyPlatform(&withoutIdentities, files, {entry}, target, true);
            check(hasIssue(withoutIdentities, QStringLiteral("missing_dependency"),
                           QStringLiteral("modmenu.jar")),
                  "平台前置：项目号对不上且没有身份时照旧报缺前置");

            const QStringList candidates =
                AgentModCompat::projectIdentityCandidates(QStringLiteral("placeholder-api"),
                                                          QStringLiteral("Placeholder API"));
            check(candidates.contains(QStringLiteral("placeholder-api")) &&
                      candidates.contains(QStringLiteral("placeholderapi")),
                  "平台前置：项目身份候选含 slug 与标题的两种归一化",
                  candidates.join(QLatin1Char(',')));

            entry.requiredProjectIdentities.insert(QStringLiteral("eXts2L7r"), candidates);
            AgentModCompat::Analysis withIdentities;
            AgentModCompat::applyPlatform(&withIdentities, files, {entry}, target, true);
            check(!hasIssue(withIdentities, QStringLiteral("missing_dependency"),
                            QStringLiteral("modmenu.jar")),
                  "★★★★ 平台前置：嵌套 JAR 提供的 mod id 算已满足（#467 第 6 条）");

            // 停用文件不加载：它提供的 id 不算已满足。
            AgentModCompat::InstalledFile disabledWrapper = wrapper;
            disabledWrapper.enabled = false;
            AgentModCompat::Analysis disabledAnalysis;
            AgentModCompat::applyPlatform(&disabledAnalysis, {modmenu, disabledWrapper}, {entry},
                                          target, true);
            check(hasIssue(disabledAnalysis, QStringLiteral("missing_dependency"),
                           QStringLiteral("modmenu.jar")),
                  "平台前置：停用文件提供的 id 不算已满足");
        }

        // 2) 工具：目标版本与加载器递给宿主，本地再按目标筛一遍。
        FakeLauncherHost targetLauncher;
        FakeModHost targetHost;
        AgentModToolEngine targetEngine(&targetLauncher, &targetHost,
                                        [](QString *) { return testContext(); },
                                        QCoreApplication::instance());
        Collector targetCollector;
        targetCollector.attach(&targetEngine);

        targetHost.versionList = QJsonArray{
            QJsonObject{{QStringLiteral("versionId"), QStringLiteral("old-1")},
                        {QStringLiteral("versionNumber"), QStringLiteral("1.0.0")},
                        {QStringLiteral("versionType"), QStringLiteral("release")},
                        {QStringLiteral("gameVersions"), QJsonArray{QStringLiteral("1.21.11")}},
                        {QStringLiteral("loaders"), QJsonArray{QStringLiteral("fabric")}},
                        {QStringLiteral("dependencies"), QJsonArray{}}},
            QJsonObject{{QStringLiteral("versionId"), QStringLiteral("new-1")},
                        {QStringLiteral("versionNumber"), QStringLiteral("2.0.0")},
                        {QStringLiteral("versionType"), QStringLiteral("release")},
                        {QStringLiteral("gameVersions"), QJsonArray{QStringLiteral("26.2")}},
                        {QStringLiteral("loaders"), QJsonArray{QStringLiteral("fabric")}},
                        {QStringLiteral("dependencies"), QJsonArray{}}}};
        targetHost.versionListGames.clear();
        targetHost.versionListLoaders.clear();
        const AgentToolResult listAsked = targetEngine.invoke(callFor(
            QStringLiteral("mods.listVersions"),
            QJsonObject{{QStringLiteral("projectId"), QStringLiteral("1vrSzlao")},
                        {QStringLiteral("gameVersion"), QStringLiteral("26.2")},
                        {QStringLiteral("loader"), QStringLiteral("fabric")}}));
        check(listAsked.status == AgentToolResult::Status::ApprovalRequired,
              "目标版本查询：listVersions 带 gameVersion/loader 仍先要确认", listAsked.summary);
        const AgentToolResult listStarted =
            targetEngine.resolveApproval(approvalIdOf(listAsked), true);
        check(listStarted.status == AgentToolResult::Status::Pending && waitFor(targetCollector),
              "目标版本查询：批准后在时限内交付", listStarted.summary);
        const QJsonArray listedVersions =
            targetCollector.result.data.value(QStringLiteral("versions")).toArray();
        check(targetHost.versionListGames == QStringList{QStringLiteral("26.2")} &&
                  targetHost.versionListLoaders == QStringList{QStringLiteral("fabric")},
              "★★★★ 目标版本查询：gameVersion / loader 递到宿主（#467 第 2 条）",
              targetHost.versionListGames.join(QLatin1Char(',')));
        check(listedVersions.size() == 1 &&
                  listedVersions.at(0).toObject().value(QStringLiteral("versionId")).toString() ==
                      QStringLiteral("new-1"),
              "目标版本查询：结果只留目标版本下的发行版",
              QString::number(listedVersions.size()));

        // 缺省：不传就交给宿主按实例当前值问。
        targetCollector.done = false;
        targetCollector.result = {};
        targetHost.versionListGames.clear();
        targetHost.versionListLoaders.clear();
        const AgentToolResult defaultAsked = targetEngine.invoke(callFor(
            QStringLiteral("mods.listVersions"),
            QJsonObject{{QStringLiteral("projectId"), QStringLiteral("default-project")}}));
        targetEngine.resolveApproval(approvalIdOf(defaultAsked), true);
        check(waitFor(targetCollector) &&
                  targetHost.versionListGames == QStringList{QString()} &&
                  targetHost.versionListLoaders == QStringList{QString()},
              "目标版本查询：缺省时宿主用实例当前值",
              targetHost.versionListGames.join(QLatin1Char('|')));

        // 未知加载器被 schema 拒。
        const AgentToolResult badLoader = targetEngine.invoke(callFor(
            QStringLiteral("mods.listVersions"),
            QJsonObject{{QStringLiteral("projectId"), QStringLiteral("p")},
                        {QStringLiteral("loader"), QStringLiteral("optifine")}}));
        check(badLoader.status == AgentToolResult::Status::Error &&
                  badLoader.data.value(QStringLiteral("errorCode")).toString() ==
                      QStringLiteral("invalid_arguments"),
              "目标版本查询：loader 只收 fabric / forge / neoforge / quilt", badLoader.summary);

        // 3) 兼容集求解同样按目标版本问平台、并在结果里回显。
        targetCollector.done = false;
        targetCollector.result = {};
        targetHost.versionListGames.clear();
        targetHost.versionListLoaders.clear();
        targetHost.versionList = QJsonArray{QJsonObject{
            {QStringLiteral("versionId"), QStringLiteral("set-262")},
            {QStringLiteral("versionNumber"), QStringLiteral("2.0.0")},
            {QStringLiteral("versionType"), QStringLiteral("release")},
            {QStringLiteral("gameVersions"), QJsonArray{QStringLiteral("26.2")}},
            {QStringLiteral("loaders"), QJsonArray{QStringLiteral("fabric")}},
            {QStringLiteral("dependencies"), QJsonArray{}}}};
        const AgentToolResult setAsked = targetEngine.invoke(callFor(
            QStringLiteral("mods.resolveCompatibleSet"),
            QJsonObject{{QStringLiteral("targets"),
                         QJsonArray{QJsonObject{{QStringLiteral("projectId"),
                                                 QStringLiteral("proj-a")},
                                                {QStringLiteral("modId"),
                                                 QStringLiteral("moda")}}}},
                        {QStringLiteral("gameVersion"), QStringLiteral("26.2")},
                        {QStringLiteral("loader"), QStringLiteral("fabric")}}));
        check(setAsked.status == AgentToolResult::Status::ApprovalRequired,
              "目标版本查询：resolveCompatibleSet 带目标版本仍先要确认", setAsked.summary);
        const AgentToolResult setStarted =
            targetEngine.resolveApproval(approvalIdOf(setAsked), true);
        check(setStarted.status == AgentToolResult::Status::Pending && waitFor(targetCollector),
              "目标版本查询：求解在时限内交付", setStarted.summary);
        check(targetHost.versionListGames == QStringList{QStringLiteral("26.2")} &&
                  targetHost.versionListLoaders == QStringList{QStringLiteral("fabric")} &&
                  targetCollector.result.data.value(QStringLiteral("gameVersion")).toString() ==
                      QStringLiteral("26.2") &&
                  targetCollector.result.data.value(QStringLiteral("loader")).toString() ==
                      QStringLiteral("fabric"),
              "★★★★ 目标版本查询：resolveCompatibleSet 按目标版本求解并回显（#467 第 2 条）",
              targetCollector.result.summary);

        // 4) 项目号查询：报告里只出现项目号时用它认出是哪个模组。
        AgentModCompat::ProjectInfo placeholder;
        placeholder.title = QStringLiteral("Placeholder API");
        placeholder.slug = QStringLiteral("placeholder-api");
        placeholder.description = QStringLiteral("A tiny API");
        placeholder.loaders = QStringList{QStringLiteral("fabric")};
        placeholder.gameVersions = QStringList{QStringLiteral("1.21.11"), QStringLiteral("26.2")};
        targetHost.projectInfos.insert(QStringLiteral("eXts2L7r"), placeholder);
        targetHost.projectInfoCalls = 0;
        targetCollector.done = false;
        targetCollector.result = {};
        const AgentToolResult infoAsked = targetEngine.invoke(callFor(
            QStringLiteral("mods.projectInfo"),
            QJsonObject{{QStringLiteral("projectIds"),
                         QJsonArray{QStringLiteral("eXts2L7r"), QStringLiteral("1vrSzlao")}}}));
        check(infoAsked.status == AgentToolResult::Status::ApprovalRequired,
              "项目号查询：先要确认（只发项目号）", infoAsked.summary);
        check(targetHost.projectInfoCalls == 0, "项目号查询：出卡时还没发请求");
        const AgentToolResult infoStarted =
            targetEngine.resolveApproval(approvalIdOf(infoAsked), true);
        check(infoStarted.status == AgentToolResult::Status::Pending && waitFor(targetCollector),
              "项目号查询：在时限内交付", infoStarted.summary);
        const QJsonArray projects = targetCollector.result.data.value(QStringLiteral("projects")).toArray();
        const QJsonArray notFound = targetCollector.result.data.value(QStringLiteral("notFound")).toArray();
        check(targetCollector.result.status == AgentToolResult::Status::Ok && projects.size() == 1 &&
                  projects.at(0).toObject().value(QStringLiteral("title")).toString() ==
                      QStringLiteral("Placeholder API") &&
                  projects.at(0).toObject().value(QStringLiteral("slug")).toString() ==
                      QStringLiteral("placeholder-api") &&
                  projects.at(0).toObject().value(QStringLiteral("loaders")).toArray() ==
                      QJsonArray{QStringLiteral("fabric")} &&
                  projects.at(0).toObject().value(QStringLiteral("gameVersions")).toArray().size() == 2 &&
                  notFound.size() == 1 &&
                  notFound.at(0).toObject().value(QStringLiteral("projectId")).toString() ==
                      QStringLiteral("1vrSzlao") &&
                  targetHost.projectInfoRequests ==
                      QStringList{QStringLiteral("eXts2L7r"), QStringLiteral("1vrSzlao")},
              "★★★★ 项目号查询：回标题、slug、支持的加载器与游戏版本（#467 第 3 条）",
              targetCollector.result.summary);
        const AgentToolResult emptyIds = targetEngine.invoke(callFor(
            QStringLiteral("mods.projectInfo"),
            QJsonObject{{QStringLiteral("projectIds"), QJsonArray{}}}));
        check(emptyIds.status == AgentToolResult::Status::Error &&
                  emptyIds.data.value(QStringLiteral("errorCode")).toString() ==
                      QStringLiteral("invalid_arguments"),
              "项目号查询：空 projectIds 被拒", emptyIds.summary);
        targetHost.projectInfoStarts = false;
        const AgentToolResult notWiredAsked = targetEngine.invoke(callFor(
            QStringLiteral("mods.projectInfo"),
            QJsonObject{{QStringLiteral("projectIds"), QJsonArray{QStringLiteral("eXts2L7r")}}}));
        const AgentToolResult notWired =
            targetEngine.resolveApproval(approvalIdOf(notWiredAsked), true);
        check(notWired.status == AgentToolResult::Status::Error &&
                  notWired.data.value(QStringLiteral("errorCode")).toString() ==
                      QStringLiteral("missing_required_context") &&
                  notWired.summary == targetHost.projectInfoStartProblem,
              "项目号查询：平台没接上时照实回宿主的原因", notWired.summary);
        targetHost.projectInfoStarts = true;

        // P2：mods.projectInfo 纳入 isPlatformJob()，本会话允许后同会话同实例不再二次弹卡。
        targetCollector.done = false;
        targetCollector.result = {};
        const AgentToolResult sessionAsked = targetEngine.invoke(callFor(
            QStringLiteral("mods.projectInfo"),
            QJsonObject{{QStringLiteral("projectIds"), QJsonArray{QStringLiteral("eXts2L7r")}}}));
        check(sessionAsked.status == AgentToolResult::Status::ApprovalRequired,
              "P2：mods.projectInfo 首次调用仍弹审批卡", sessionAsked.summary);
        const AgentToolResult sessionStarted =
            targetEngine.resolveSessionApproval(approvalIdOf(sessionAsked));
        check(sessionStarted.status == AgentToolResult::Status::Pending && waitFor(targetCollector),
              "P2：mods.projectInfo 本会话允许后正常执行", sessionStarted.summary);
        targetCollector.done = false;
        targetCollector.result = {};
        const AgentToolResult secondAllowed = targetEngine.invoke(callFor(
            QStringLiteral("mods.projectInfo"),
            QJsonObject{{QStringLiteral("projectIds"), QJsonArray{QStringLiteral("eXts2L7r")}}}));
        check(secondAllowed.status == AgentToolResult::Status::Pending && waitFor(targetCollector),
              "P2：mods.projectInfo 本会话允许后再次调用直接放行不二次弹卡",
              secondAllowed.summary);
    }

    // ---------------------------------------------------------------- Maven 推荐版本、依赖图区间与判据来源
    {
        // citadel_fix 声明 citadel "1.0.0"（裸版本号）：Maven 把它当推荐版本，运行时任何版本都满足；
        // 实际盘上是 citadel 2.6.1，启动也正常。判成「只接受 1.0.0」会报出并不存在的版本不符。
        ModDeclarations::Mod fixer;
        ModDeclarations::parse(
            QStringLiteral("citadel_fix-1.2.jar"),
            {{QStringLiteral("META-INF/mods.toml"),
              QByteArrayLiteral("[[mods]]\nmodId=\"citadel_fix\"\nversion=\"1.2\"\n"
                                "[[dependencies.citadel_fix]]\nmodId=\"citadel\"\nmandatory=true\n"
                                "versionRange=\"1.0.0\"\n")}},
            {}, &fixer);
        ModDeclarations::Mod citadel;
        ModDeclarations::parse(
            QStringLiteral("citadel-2.6.1-1.20.1.jar"),
            {{QStringLiteral("META-INF/mods.toml"),
              QByteArrayLiteral("[[mods]]\nmodId=\"citadel\"\nversion=\"2.6.1\"\n")}},
            {}, &citadel);
        // 带方括号的集合照判：esf 要 etf [7.2,)，盘上是 7.1。
        ModDeclarations::Mod esf;
        ModDeclarations::parse(
            QStringLiteral("esf-0.8.2.jar"),
            {{QStringLiteral("META-INF/mods.toml"),
              QByteArrayLiteral("[[mods]]\nmodId=\"entity_sound_features\"\nversion=\"0.8.2\"\n"
                                "[[dependencies.entity_sound_features]]\n"
                                "modId=\"entity_texture_features\"\nmandatory=true\n"
                                "versionRange=\"[7.2,)\"\n")}},
            {}, &esf);
        ModDeclarations::Mod etf;
        ModDeclarations::parse(
            QStringLiteral("etf-7.1.jar"),
            {{QStringLiteral("META-INF/mods.toml"),
              QByteArrayLiteral("[[mods]]\nmodId=\"entity_texture_features\"\nversion=\"7.1\"\n")}},
            {}, &etf);
        // 声明了但盘上没有的前置。
        ModDeclarations::Mod fluidium;
        ModDeclarations::parse(
            QStringLiteral("fluidium-1.4.0.jar"),
            {{QStringLiteral("META-INF/mods.toml"),
              QByteArrayLiteral("[[mods]]\nmodId=\"fluidium\"\nversion=\"1.20.1-1.4.0\"\n"
                                "[[dependencies.fluidium]]\nmodId=\"duplicationless\"\n"
                                "mandatory=true\nversionRange=\"[1.1.5,)\"\n")}},
            {}, &fluidium);
        // Fabric 声明不走 Maven：裸版本号仍然是精确值。
        ModDeclarations::Mod fabricDependent;
        ModDeclarations::parse(
            QStringLiteral("fabric-dependent-1.0.jar"),
            {{QStringLiteral("fabric.mod.json"),
              QByteArrayLiteral(R"({"id":"fabric_dependent","version":"1.0","depends":{"minecraft":">=1.20","libx":"1.0"}})")}},
            {}, &fabricDependent);
        ModDeclarations::Mod libx;
        ModDeclarations::parse(
            QStringLiteral("libx-2.0.jar"),
            {{QStringLiteral("fabric.mod.json"),
              QByteArrayLiteral(R"({"id":"libx","version":"2.0","depends":{"minecraft":">=1.20"}})")}},
            {}, &libx);

        check(fixer.declarations.size() == 1 && fixer.declarations.constFirst().mavenRanges &&
                  !fabricDependent.declarations.constFirst().mavenRanges,
              "模组声明：只有 mods.toml 的声明按 Maven 区间语法判");

        const auto wrap = [](const QString &name, const ModDeclarations::Mod &decl) {
            AgentModCompat::InstalledFile f;
            f.fileName = name;
            f.enabled = true;
            f.bytes = 1024;
            f.declaration = decl;
            return f;
        };
        AgentModCompat::Target forgeTarget;
        forgeTarget.gameVersion = QStringLiteral("1.20.1");
        forgeTarget.loader = QStringLiteral("forge");
        forgeTarget.loaderVersion = QStringLiteral("47.3.22");
        forgeTarget.javaMajor = 17;

        const QList<AgentModCompat::InstalledFile> files{
            wrap(QStringLiteral("citadel_fix-1.2.jar"), fixer),
            wrap(QStringLiteral("citadel-2.6.1-1.20.1.jar"), citadel),
            wrap(QStringLiteral("esf-0.8.2.jar"), esf),
            wrap(QStringLiteral("etf-7.1.jar"), etf),
            wrap(QStringLiteral("fluidium-1.4.0.jar"), fluidium)};
        const AgentModCompat::Analysis analysis =
            AgentModCompat::analyzeLocal(files, forgeTarget);
        check(!hasIssue(analysis, QStringLiteral("incompatible_version"),
                        QStringLiteral("citadel_fix-1.2.jar")),
              "兼容判定：mods.toml 裸版本号是推荐版本，不报版本不符");
        check(hasIssue(analysis, QStringLiteral("incompatible_version"),
                       QStringLiteral("esf-0.8.2.jar")),
              "兼容判定：带方括号的集合仍然照判版本不符");

        AgentModCompat::Target fabricTarget = forgeTarget;
        fabricTarget.loader = QStringLiteral("fabric");
        const AgentModCompat::Analysis fabricAnalysis = AgentModCompat::analyzeLocal(
            {wrap(QStringLiteral("fabric-dependent-1.0.jar"), fabricDependent),
             wrap(QStringLiteral("libx-2.0.jar"), libx)},
            fabricTarget);
        check(hasIssue(fabricAnalysis, QStringLiteral("incompatible_version"),
                       QStringLiteral("fabric-dependent-1.0.jar")),
              "兼容判定：Fabric 声明的裸版本号仍是精确值");

        // 依赖图：模组间 depends 边带声明区间、三态判定与判据来源。
        const AgentModGraph::Graph graph = AgentModGraph::build(files, forgeTarget);
        const auto edgeOf = [&graph](const QString &from, const QString &to) {
            for (const AgentModGraph::Edge &edge : graph.edges) {
                if (edge.relation == QStringLiteral("depends") && edge.from == from &&
                    edge.to == to) {
                    return edge;
                }
            }
            return AgentModGraph::Edge{};
        };
        const AgentModGraph::Edge recommended = edgeOf(QStringLiteral("citadel_fix"),
                                                        QStringLiteral("citadel"));
        check(recommended.versionRange == QStringLiteral("1.0.0") &&
                  recommended.satisfied == QStringLiteral("yes") &&
                  recommended.source.contains(QStringLiteral("META-INF/mods.toml")) &&
                  recommended.source.contains(QStringLiteral("citadel")),
              "依赖图：推荐版本边带区间原文、判定与声明条目",
              recommended.source);
        const AgentModGraph::Edge mismatch = edgeOf(QStringLiteral("entity_sound_features"),
                                                    QStringLiteral("entity_texture_features"));
        check(mismatch.versionRange == QStringLiteral("[7.2,)") &&
                  mismatch.satisfied == QStringLiteral("no"),
              "依赖图：版本确实不满足的边判 no", mismatch.satisfied);
        const AgentModGraph::Edge missingEdge = edgeOf(QStringLiteral("fluidium"),
                                                       QStringLiteral("duplicationless"));
        check(missingEdge.satisfied == QStringLiteral("no") &&
                  graph.missing.contains(QStringLiteral("duplicationless")),
              "依赖图：声明了但盘上没有的前置判 no 并进 missing");
    }

    // ---------------------------------------------------------------- Part C：版本比较统一与多提供方一致
    {
        const auto semver = ModVersionDeclaration::Syntax::Semver;
        const auto fabric = ModVersionDeclaration::Syntax::Fabric;
        check(ModVersionDeclaration::matches(QJsonValue(QStringLiteral(">=6.3.3")),
                                             QStringLiteral("6.3.3+72073ef09e"), semver) ==
                  ModVersionDeclaration::Match::Yes &&
                  ModVersionDeclaration::matches(QJsonValue(QStringLiteral(">=6.3.3")),
                                                 QStringLiteral("6.3.3+72073ef09e"), fabric) ==
                      ModVersionDeclaration::Match::Yes &&
                  AgentModSolve::rangeMatches(QStringLiteral(">=6.3.3"),
                                              QStringLiteral("6.3.3+72073ef09e")) ==
                      QStringLiteral("yes"),
              "版本比较：构建元数据不参与优先级，6.3.3+72073ef09e 满足 >=6.3.3");
        check(ModVersionDeclaration::matches(QJsonValue(QStringLiteral(">=0.9.4")),
                                             QStringLiteral("0.9.4-beta.1"), fabric) ==
                  ModVersionDeclaration::Match::No &&
                  AgentModSolve::rangeMatches(QStringLiteral(">=0.9.4"),
                                              QStringLiteral("0.9.4-beta.1")) ==
                      QStringLiteral("no"),
              "版本比较：0.9.4-beta.1 仍低于 0.9.4，不满足 >=0.9.4");
        // 预发布下界：0.9.4- 是空预发布下界，连预发布一起算。
        check(ModVersionDeclaration::matches(QJsonValue(QStringLiteral(">=0.9.4-")),
                                             QStringLiteral("0.9.4-beta.1"), fabric) ==
                  ModVersionDeclaration::Match::Yes,
              "版本比较：>=0.9.4- 接受 0.9.4 的预发布");

        // 同一组已装声明：fabric-api 提供 networking 6.3.5，malilib 自带旧版 6.3.3；
        // malilib 声明 >=6.3.3。求解器、依赖图、兼容性分析不能再一边说不满足一边说正常。
        ModDeclarations::Mod malilib;
        ModDeclarations::parse(
            QStringLiteral("malilib-fabric-26.2-0.29.6.jar"),
            {{QStringLiteral("fabric.mod.json"),
              QByteArrayLiteral(R"({"id":"malilib","version":"0.29.6","depends":{"minecraft":"26.2","fabric-networking-api-v1":">=6.3.3"}})")}},
            {}, &malilib);
        if (!malilib.providedIds.contains(QStringLiteral("fabric-networking-api-v1"))) {
            malilib.providedIds.append(QStringLiteral("fabric-networking-api-v1"));
            malilib.providedVersions.insert(QStringLiteral("fabric-networking-api-v1"),
                                            QStringLiteral("6.3.3+72073ef09e"));
        } else {
            malilib.providedVersions.insert(QStringLiteral("fabric-networking-api-v1"),
                                            QStringLiteral("6.3.3+72073ef09e"));
        }
        ModDeclarations::Mod fabricApi;
        ModDeclarations::parse(
            QStringLiteral("fabric-api-0.161.0+26.2.jar"),
            {{QStringLiteral("fabric.mod.json"),
              QByteArrayLiteral(R"({"id":"fabric-api","version":"0.161.1+26.2","depends":{"minecraft":"26.2"}})")}},
            {}, &fabricApi);
        fabricApi.providedIds.append(QStringLiteral("fabric-networking-api-v1"));
        fabricApi.providedVersions.insert(QStringLiteral("fabric-networking-api-v1"),
                                          QStringLiteral("6.3.5+2989c6a09e"));

        AgentModCompat::InstalledFile malilibFile;
        malilibFile.fileName = QStringLiteral("malilib-fabric-26.2-0.29.6.jar");
        malilibFile.enabled = true;
        malilibFile.bytes = 1024;
        malilibFile.declaration = malilib;
        AgentModCompat::InstalledFile fabricApiFile;
        fabricApiFile.fileName = QStringLiteral("fabric-api-0.161.0+26.2.jar");
        fabricApiFile.enabled = true;
        fabricApiFile.bytes = 2048;
        fabricApiFile.declaration = fabricApi;

        AgentModCompat::Target target;
        target.gameVersion = QStringLiteral("26.2");
        target.loader = QStringLiteral("fabric");
        target.loaderVersion = QStringLiteral("0.19.5");
        target.javaMajor = 25;

        const AgentModCompat::Analysis analysis =
            AgentModCompat::analyzeLocal({malilibFile, fabricApiFile}, target);
        bool hasDependencyProblem = false;
        for (const AgentModCompat::Issue &issue : analysis.issues) {
            if (issue.modId == QStringLiteral("malilib") &&
                (issue.type == QStringLiteral("missing_dependency") ||
                 issue.type == QStringLiteral("incompatible_version"))) {
                hasDependencyProblem = true;
            }
        }
        check(!hasDependencyProblem,
              "兼容性分析：多提供方里任一版本满足 >=6.3.3 即不报不满足");

        const AgentModGraph::Graph graph =
            AgentModGraph::build({malilibFile, fabricApiFile}, target);
        bool graphSatisfied = false;
        for (const AgentModGraph::Edge &edge : graph.edges) {
            if (edge.from == QStringLiteral("malilib") &&
                edge.to == QStringLiteral("fabric-networking-api-v1") &&
                edge.relation == QStringLiteral("depends")) {
                graphSatisfied = edge.satisfied == QStringLiteral("yes");
            }
        }
        check(graphSatisfied, "依赖图：多提供方里命中 6.3.5 即判 satisfied=yes");

        AgentModSolve::Request request;
        request.gameVersion = target.gameVersion;
        request.loader = target.loader;
        request.loaderVersion = target.loaderVersion;
        for (int order = 0; order < 2; ++order) {
            AgentModSolve::Installed installedMalilib;
            installedMalilib.modId = QStringLiteral("malilib");
            installedMalilib.version = QStringLiteral("0.29.6");
            installedMalilib.enabled = true;
            installedMalilib.provides = {QStringLiteral("fabric-networking-api-v1")};
            installedMalilib.providedVersions.insert(QStringLiteral("fabric-networking-api-v1"),
                                                     QStringLiteral("6.3.3+72073ef09e"));
            installedMalilib.depends.append({QStringLiteral("fabric-networking-api-v1"),
                                             QStringLiteral(">=6.3.3"), fabric});
            AgentModSolve::Installed installedFabricApi;
            installedFabricApi.modId = QStringLiteral("fabric-api");
            installedFabricApi.version = QStringLiteral("0.161.1+26.2");
            installedFabricApi.enabled = true;
            installedFabricApi.provides = {QStringLiteral("fabric-networking-api-v1")};
            installedFabricApi.providedVersions.insert(QStringLiteral("fabric-networking-api-v1"),
                                                       QStringLiteral("6.3.5+2989c6a09e"));
            request.installed = order == 0
                                    ? QList<AgentModSolve::Installed>{installedMalilib, installedFabricApi}
                                    : QList<AgentModSolve::Installed>{installedFabricApi, installedMalilib};
            request.mayDisable = {QStringLiteral("malilib"), QStringLiteral("fabric-api")};
            const AgentModSolve::Solution solution = AgentModSolve::solve(request);
            check(solution.solved && solution.unsatisfiedConstraints.isEmpty(),
                  order == 0 ? QStringLiteral("求解器：两个提供方按顺序 A 时 >=6.3.3 仍满足")
                             : QStringLiteral("求解器：两个提供方按顺序 B 时 >=6.3.3 仍满足"),
                  solution.explanation);
        }

        // 只有旧版 6.3.3 时仍要如实报不满足（比较器本身没有放宽）。
        AgentModSolve::Request oldOnly;
        oldOnly.gameVersion = target.gameVersion;
        oldOnly.loader = target.loader;
        AgentModSolve::Installed oldMalilib;
        oldMalilib.modId = QStringLiteral("malilib");
        oldMalilib.version = QStringLiteral("0.29.6");
        oldMalilib.enabled = true;
        oldMalilib.provides = {QStringLiteral("fabric-networking-api-v1")};
        oldMalilib.providedVersions.insert(QStringLiteral("fabric-networking-api-v1"),
                                           QStringLiteral("6.3.3+72073ef09e"));
        oldMalilib.depends.append({QStringLiteral("fabric-networking-api-v1"),
                                   QStringLiteral(">=6.3.4"), fabric});
        oldOnly.installed = {oldMalilib};
        const AgentModSolve::Solution oldSolution = AgentModSolve::solve(oldOnly);
        check(!oldSolution.solved && !oldSolution.unsatisfiedConstraints.isEmpty(),
              "求解器：6.3.3+72073ef09e 不满足 >=6.3.4（构建元数据不当作更高）",
              oldSolution.explanation);
    }

    // ---------------------------------------------------------------- PR2：端归属、正文详情、依赖/禁用扩展、JiJ 消误报、嵌套依赖边、工作区复检与 SHA-1 去重保原名
    {
        // 1) ResourceCatalog parseSearch / parseProjects 解析 clientSide / serverSide / body。
        const ResourceCatalog::SearchResult searchRes = ResourceCatalog::parseSearch(QByteArrayLiteral(
            R"({"hits":[{"project_id":"p1","slug":"s1","title":"T1","description":"D1","author":"A","downloads":10,"client_side":"required","server_side":"unsupported","categories":["fabric"],"versions":["1.21.11"]}],"total_hits":1,"offset":0,"limit":10})"));
        check(searchRes.ok && searchRes.hits.size() == 1 &&
                  searchRes.hits.constFirst().clientSide == QStringLiteral("required") &&
                  searchRes.hits.constFirst().serverSide == QStringLiteral("unsupported"),
              "PR2：ResourceCatalog::parseSearch 解析 client_side / server_side");

        const QList<ResourceCatalog::Hit> projHits = ResourceCatalog::parseProjects(QByteArrayLiteral(
            R"([{"id":"p1","slug":"s1","title":"T1","description":"D1","body":"# Hello Mod","client_side":"optional","server_side":"required","downloads":10,"categories":["fabric"],"loaders":["fabric"],"game_versions":["1.21.11"]}])"));
        check(projHits.size() == 1 &&
                  projHits.constFirst().clientSide == QStringLiteral("optional") &&
                  projHits.constFirst().serverSide == QStringLiteral("required") &&
                  projHits.constFirst().body == QStringLiteral("# Hello Mod"),
              "PR2：ResourceCatalog::parseProjects 解析 client_side / server_side / body");

        // 2) ModDeclarations 解析 Fabric / Quilt environment。
        ModDeclarations::Mod envFabric;
        ModDeclarations::parse(
            QStringLiteral("client-only.jar"),
            {{QStringLiteral("fabric.mod.json"),
              QByteArrayLiteral(R"({"id":"clientonly","version":"1.0.0","environment":"client"})")}},
            {}, &envFabric);
        ModDeclarations::Mod envQuilt;
        ModDeclarations::parse(
            QStringLiteral("server-only.jar"),
            {{QStringLiteral("quilt.mod.json"),
              QByteArrayLiteral(R"({"quilt_loader":{"id":"serveronly","version":"1.0.0"},"minecraft":{"environment":"server"}})")}},
            {}, &envQuilt);
        check(envFabric.environment == QStringLiteral("client") &&
                  envQuilt.environment == QStringLiteral("server"),
              "PR2：ModDeclarations::parse 解析 Fabric/Quilt environment");

        // 3) mods.projectInfo 透出 clientSide / serverSide，includeBody 默认 false，开启后脱敏截断。
        FakeLauncherHost pr2Launcher;
        FakeModHost pr2Host;
        AgentModCompat::ProjectInfo info;
        info.title = QStringLiteral("Feature Mod");
        info.slug = QStringLiteral("feature-mod");
        info.description = QStringLiteral("Short desc");
        info.loaders = {QStringLiteral("fabric")};
        info.gameVersions = {QStringLiteral("1.21.11")};
        info.clientSide = QStringLiteral("required");
        info.serverSide = QStringLiteral("optional");
        info.body = QStringLiteral("See C:\\Users\\alice\\secret.txt\ntoken=sk-1234567890abcdefghijklmno\n") +
                    QString(1600, QLatin1Char('A'));
        pr2Host.projectInfos.insert(QStringLiteral("proj-pr2"), info);
        AgentModToolEngine pr2Engine(&pr2Launcher, &pr2Host,
                                     [](QString *) { return testContext(); },
                                     QCoreApplication::instance());
        Collector pr2Collector;
        pr2Collector.attach(&pr2Engine);

        AgentToolResult infoAsk = pr2Engine.invoke(callFor(
            QStringLiteral("mods.projectInfo"),
            QJsonObject{{QStringLiteral("projectIds"), QJsonArray{QStringLiteral("proj-pr2")}}}));
        pr2Engine.resolveApproval(approvalIdOf(infoAsk), true);
        check(waitFor(pr2Collector), "PR2：projectInfo 默认查询交付");
        const QJsonObject noBodyRow =
            pr2Collector.result.data.value(QStringLiteral("projects")).toArray().first().toObject();
        check(noBodyRow.value(QStringLiteral("clientSide")).toString() == QStringLiteral("required") &&
                  noBodyRow.value(QStringLiteral("serverSide")).toString() == QStringLiteral("optional") &&
                  !noBodyRow.contains(QStringLiteral("body")),
              "PR2：projectInfo 透出端归属且默认不返回 body");

        pr2Collector.done = false;
        pr2Collector.result = {};
        infoAsk = pr2Engine.invoke(callFor(
            QStringLiteral("mods.projectInfo"),
            QJsonObject{{QStringLiteral("projectIds"), QJsonArray{QStringLiteral("proj-pr2")}},
                        {QStringLiteral("includeBody"), true}}));
        pr2Engine.resolveApproval(approvalIdOf(infoAsk), true);
        check(waitFor(pr2Collector), "PR2：projectInfo includeBody=true 交付");
        const QJsonObject bodyRow =
            pr2Collector.result.data.value(QStringLiteral("projects")).toArray().first().toObject();
        const QString bodyText = bodyRow.value(QStringLiteral("body")).toString();
        check(bodyRow.value(QStringLiteral("bodyTruncated")).toBool() &&
                  bodyText.size() == 1501 &&
                  bodyText.endsWith(QStringLiteral("…")) &&
                  !bodyText.contains(QStringLiteral("C:\\Users\\alice")),
              "PR2：projectInfo includeBody=true 返回脱敏且截断的 body",
              QString::number(bodyText.size()));

        // 4) mods.listVersions 默认 6 键；includeDependencies=true（含缓存命中）返回 fileName 和 requiredDependencies。
        pr2Host.versionListsByProject.insert(
            QStringLiteral("proj-pr2"),
            QJsonArray{QJsonObject{
                {QStringLiteral("versionId"), QStringLiteral("v1")},
                {QStringLiteral("versionNumber"), QStringLiteral("1.0.0")},
                {QStringLiteral("versionType"), QStringLiteral("release")},
                {QStringLiteral("gameVersions"), QJsonArray{QStringLiteral("1.20.1")}},
                {QStringLiteral("loaders"), QJsonArray{QStringLiteral("fabric")}},
                {QStringLiteral("publishedAt"), QStringLiteral("2026-01-01T00:00:00Z")},
                {QStringLiteral("files"),
                 QJsonArray{QJsonObject{{QStringLiteral("fileName"), QStringLiteral("feature-1.0.0.jar")},
                                        {QStringLiteral("primary"), true},
                                        {QStringLiteral("sha1"), QStringLiteral("1111111111111111111111111111111111111111")}}}},
                {QStringLiteral("dependencies"),
                 QJsonArray{QJsonObject{{QStringLiteral("projectId"), QStringLiteral("dep-a")},
                                        {QStringLiteral("dependencyType"), QStringLiteral("required")}},
                            QJsonObject{{QStringLiteral("projectId"), QStringLiteral("dep-opt")},
                                        {QStringLiteral("dependencyType"), QStringLiteral("optional")}}}}}});
        pr2Collector.done = false;
        pr2Collector.result = {};
        const AgentToolResult verAsk = pr2Engine.invoke(callFor(
            QStringLiteral("mods.listVersions"),
            QJsonObject{{QStringLiteral("projectId"), QStringLiteral("proj-pr2")}}));
        pr2Engine.resolveApproval(approvalIdOf(verAsk), true);
        check(waitFor(pr2Collector), "PR2：listVersions 默认查询交付");
        const QJsonObject compactRow =
            pr2Collector.result.data.value(QStringLiteral("versions")).toArray().first().toObject();
        check(compactRow.size() == 6 && !compactRow.contains(QStringLiteral("requiredDependencies")),
              "PR2：listVersions 默认仍精确只回 6 键");
        const AgentToolResult depVerCached = pr2Engine.invoke(callFor(
            QStringLiteral("mods.listVersions"),
            QJsonObject{{QStringLiteral("projectId"), QStringLiteral("proj-pr2")},
                        {QStringLiteral("includeDependencies"), true}}));
        const QJsonObject depRow =
            depVerCached.data.value(QStringLiteral("versions")).toArray().first().toObject();
        check(depVerCached.status == AgentToolResult::Status::Ok &&
                  depRow.value(QStringLiteral("fileName")).toString() ==
                      QStringLiteral("feature-1.0.0.jar") &&
                  depRow.value(QStringLiteral("requiredDependencies")).toArray() ==
                      QJsonArray{QStringLiteral("dep-a")},
              "PR2：listVersions includeDependencies=true 命中缓存也带 fileName 与 requiredDependencies");

        // 5) mods.resolveProject 只剩禁用文件时列出 disabledFiles，includeDisabled=true 可认领。
        QTemporaryDir disTemp;
        check(disTemp.isValid(), "PR2 禁用认领夹具：临时目录");
        const QString disMods = disTemp.filePath(QStringLiteral("mods"));
        QDir().mkpath(disMods);
        const QString disJar = disMods + QStringLiteral("/onlydis-1.0.jar.disabled");
        check(makeFakeJar(disJar,
                          {{QStringLiteral("fabric.mod.json"),
                            QByteArrayLiteral(R"({"id":"onlydis","version":"1.0.0"})")}}),
              "PR2 禁用认领夹具：造禁用 JAR");
        FakeLauncherHost disLauncher;
        disLauncher.modsDirectoryPath = disMods;
        AgentHostModEntry disEntry;
        disEntry.fileName = QStringLiteral("onlydis-1.0.jar.disabled");
        disEntry.enabled = false;
        disEntry.bytes = QFileInfo(disJar).size();
        disEntry.path = disJar;
        disLauncher.modEntries.append(disEntry);
        FakeModHost disHost;
        AgentModCompat::PlatformEntry disClaim;
        disClaim.projectId = QStringLiteral("proj-onlydis");
        disClaim.versionId = QStringLiteral("ver-onlydis");
        disClaim.versionNumber = QStringLiteral("1.0.0");
        disHost.platformEntries.append(disClaim);
        AgentModToolEngine disEngine(&disLauncher, &disHost,
                                     [](QString *) { return testContext(); },
                                     QCoreApplication::instance());
        const AgentToolResult disRefused = disEngine.invoke(callFor(
            QStringLiteral("mods.resolveProject"),
            QJsonObject{{QStringLiteral("modId"), QStringLiteral("onlydis")}}));
        check(disRefused.status == AgentToolResult::Status::Error &&
                  disRefused.data.value(QStringLiteral("disabledOnly")).toBool() &&
                  disRefused.data.value(QStringLiteral("disabledFiles")).toArray() ==
                      QJsonArray{QStringLiteral("onlydis-1.0.jar.disabled")},
              "PR2：resolveProject 只剩禁用文件时列出 disabledFiles", disRefused.summary);
        Collector disCollector;
        disCollector.attach(&disEngine);
        const AgentToolResult disAsk = disEngine.invoke(callFor(
            QStringLiteral("mods.resolveProject"),
            QJsonObject{{QStringLiteral("modId"), QStringLiteral("onlydis")},
                        {QStringLiteral("includeDisabled"), true}}));
        disEngine.resolveApproval(approvalIdOf(disAsk), true);
        check(waitFor(disCollector) &&
                  disCollector.result.status == AgentToolResult::Status::Ok &&
                  !disCollector.result.data.value(QStringLiteral("enabled")).toBool() &&
                  disCollector.result.data.value(QStringLiteral("projectId")).toString() ==
                      QStringLiteral("proj-onlydis"),
              "PR2：resolveProject includeDisabled=true 可认领禁用文件",
              disCollector.result.summary);

        // 6) JiJ duplicate_mod 消误报：顶层与嵌套库同名不报 duplicate_mod；双顶层仍报。
        AgentModCompat::InstalledFile topPlaceholder;
        topPlaceholder.fileName = QStringLiteral("placeholder-api.jar");
        topPlaceholder.enabled = true;
        topPlaceholder.bytes = 100;
        topPlaceholder.declaration.modId = QStringLiteral("placeholder-api");
        topPlaceholder.declaration.providedIds = {QStringLiteral("placeholder-api")};
        topPlaceholder.declaration.declarations = {fabricDeclaration(QStringLiteral(">=1.20"))};

        AgentModCompat::InstalledFile modmenuWithNested;
        modmenuWithNested.fileName = QStringLiteral("modmenu.jar");
        modmenuWithNested.enabled = true;
        modmenuWithNested.bytes = 100;
        modmenuWithNested.declaration.modId = QStringLiteral("modmenu");
        modmenuWithNested.declaration.providedIds = {QStringLiteral("modmenu"),
                                                     QStringLiteral("placeholder-api")};
        modmenuWithNested.declaration.embeddedIds = {QStringLiteral("placeholder-api")};
        modmenuWithNested.declaration.declarations = {fabricDeclaration(QStringLiteral(">=1.20"))};

        AgentModCompat::Target jijTarget;
        jijTarget.gameVersion = QStringLiteral("1.20.1");
        jijTarget.loader = QStringLiteral("fabric");
        const AgentModCompat::Analysis jijAnalysis =
            AgentModCompat::analyzeLocal({topPlaceholder, modmenuWithNested}, jijTarget);
        check(!hasIssue(jijAnalysis, QStringLiteral("duplicate_mod")),
              "PR2：顶层 mod 与嵌套库同名不报 duplicate_mod");

        // 7) 嵌套 JAR 提取 depends / breaks 并建图、报兼容问题。
        QTemporaryDir wrapTemp;
        check(wrapTemp.isValid(), "PR2 嵌套依赖夹具：临时目录");
        const QString wrapMods = wrapTemp.filePath(QStringLiteral("mods"));
        QDir().mkpath(wrapMods);
        const QString wrapJar = wrapMods + QStringLiteral("/gca-wrapper.jar");
        const QString wrapOuter = QStringLiteral(
            R"({"id":"gca_wrapper","version":"1.0.0","jars":[{"file":"META-INF/jars/gca-inner.jar"}]})");
        const QString wrapInner = QStringLiteral(
            R"({"id":"gca","version":"2.0.0","depends":{"minecraft":">=26.3-","missing-dep":"*"},"breaks":{"bad-mod":"*"}})");
        check(makeNestedFakeJar(wrapJar, wrapOuter,
                                {QStringLiteral("META-INF/jars/gca-inner.jar")},
                                {wrapInner}),
              "PR2 嵌套依赖夹具：造包装器 JAR");
        QString wrapProblem;
        const QHash<QString, ZipUtil::NestedModIds> nestedBatch =
            ZipUtil::readNestedModIdsBatch({wrapJar}, 16, 4ll * 1024 * 1024, &wrapProblem);
        const ZipUtil::NestedModIds wrapFound = nestedBatch.value(wrapJar);
        check(wrapFound.declarations.size() == 1 &&
                  wrapFound.declarations.constFirst().id == QStringLiteral("gca") &&
                  wrapFound.declarations.constFirst().depends.contains(QStringLiteral("missing-dep")) &&
                  wrapFound.declarations.constFirst().breaks.contains(QStringLiteral("bad-mod")),
              "PR2：readNestedModIdsBatch 提取嵌套 JAR 的 game/depends/breaks", wrapProblem);

        AgentHostModFile wrapFile;
        wrapFile.fileName = QStringLiteral("gca-wrapper.jar");
        wrapFile.enabled = true;
        wrapFile.path = wrapJar;
        wrapFile.bytes = QFileInfo(wrapJar).size();
        const QString badModJar = wrapMods + QStringLiteral("/bad-mod.jar");
        check(makeFakeJar(badModJar,
                          {{QStringLiteral("fabric.mod.json"),
                            QByteArrayLiteral(R"({"id":"bad-mod","version":"1.0.0"})")}}),
              "PR2 嵌套依赖夹具：造冲突目标 bad-mod");
        AgentHostModFile badFile;
        badFile.fileName = QStringLiteral("bad-mod.jar");
        badFile.enabled = true;
        badFile.path = badModJar;
        badFile.bytes = QFileInfo(badModJar).size();
        AgentModCompat::Target wrapTarget;
        wrapTarget.gameVersion = QStringLiteral("26.2");
        wrapTarget.loader = QStringLiteral("fabric");
        const AgentModToolEngine::LocalScan wrapScan =
            AgentModToolEngine::scanMods(wrapMods, {wrapFile, badFile}, wrapTarget, 10000, true);
        bool sawNestedMissing = false;
        bool sawNestedGame = false;
        bool sawNestedBreaks = false;
        for (const AgentModCompat::Issue &issue : wrapScan.analysis.issues) {
            if (issue.modId != QStringLiteral("gca")) continue;
            if (issue.type == QStringLiteral("missing_dependency") &&
                issue.detail.contains(QStringLiteral("missing-dep"))) {
                sawNestedMissing = true;
            }
            if (issue.type == QStringLiteral("incompatible_version") &&
                issue.detail.contains(QStringLiteral("26.3-"))) {
                sawNestedGame = true;
            }
            if (issue.type == QStringLiteral("incompatible_version") &&
                issue.detail.contains(QStringLiteral("bad-mod"))) {
                sawNestedBreaks = true;
            }
        }
        check(sawNestedMissing && sawNestedGame && sawNestedBreaks,
              "PR2：嵌套 JAR 的缺前置、MC 版本不兼容与 breaks 均被检出");
        const AgentModGraph::Graph wrapGraph = AgentModGraph::build(wrapScan.files, wrapTarget);
        bool graphNestedDep = false;
        bool graphNestedBreak = false;
        for (const AgentModGraph::Edge &edge : wrapGraph.edges) {
            if (edge.from == QStringLiteral("gca") && edge.to == QStringLiteral("missing-dep") &&
                edge.relation == QStringLiteral("depends")) {
                graphNestedDep = true;
            }
            if (edge.from == QStringLiteral("gca") && edge.to == QStringLiteral("bad-mod") &&
                edge.relation == QStringLiteral("breaks")) {
                graphNestedBreak = true;
            }
        }
        check(graphNestedDep && graphNestedBreak,
              "PR2：依赖图包含嵌套 JAR 的 depends / breaks 边");

        // 8) 工作区静态复检：analyzeCompatibility / dependencyGraph 支持 workspaceId，listIssues 针对工作区翻页。
        AgentWorkspaceStore wsStore;
        AgentWorkspaceRecord wsRec;
        wsRec.id = AgentWorkspaceStore::newId();
        wsRec.sourceInstanceId = testContext().instanceId;
        wsRec.versionId = AgentWorkspaceStore::newVersionId(wsRec.id);
        wsRec.rootPath = wsStore.workspaceRoot(wsRec.id);
        wsRec.status = QStringLiteral("ready");
        const QString wsMods = wsRec.rootPath + QStringLiteral("/versions/") + wsRec.versionId +
                               QStringLiteral("/mods");
        QDir().mkpath(wsMods);
        check(wsStore.create(wsRec, &wrapProblem), "PR2 工作区夹具：建工作区", wrapProblem);
        check(makeFakeJar(wsMods + QStringLiteral("/ws-only.jar"),
                          {{QStringLiteral("fabric.mod.json"),
                            QByteArrayLiteral(R"({"id":"ws_only","version":"1.0.0","environment":"client","depends":{"missing_ws_dep":"*"}})")}}),
              "PR2 工作区夹具：造工作区专属 JAR");
        FakeLauncherHost wsLauncher;  // 源实例为空
        FakeModHost wsModHost;
        AgentModToolEngine wsEngine(&wsLauncher, &wsModHost,
                                    [](QString *) { return testContext(); },
                                    QCoreApplication::instance());
        Collector wsCollector;
        wsCollector.attach(&wsEngine);
        const AgentToolResult wsAnalyze = wsEngine.invoke(callFor(
            QStringLiteral("mods.analyzeCompatibility"),
            QJsonObject{{QStringLiteral("offline"), true},
                        {QStringLiteral("workspaceId"), wsRec.id}}));
        check(wsAnalyze.status == AgentToolResult::Status::Pending && waitFor(wsCollector),
              "PR2：workspaceId 静态分析异步交付", wsAnalyze.summary);
        const QString wsGraphRef = wsCollector.result.data.value(QStringLiteral("graphRef")).toString();
        check(wsCollector.result.status == AgentToolResult::Status::Ok &&
                  wsCollector.result.data.value(QStringLiteral("workspaceId")).toString() == wsRec.id &&
                  wsCollector.result.data.value(QStringLiteral("scanned")).toInt() == 1 &&
                  wsCollector.result.data.value(QStringLiteral("issueTotal")).toInt() >= 1,
              "PR2：analyzeCompatibility(workspaceId) 扫描工作区模组", wsCollector.result.summary);
        const AgentToolResult wsIssues = wsEngine.invoke(callFor(
            QStringLiteral("mods.listIssues"),
            QJsonObject{{QStringLiteral("graphRef"), wsGraphRef}}));
        check(wsIssues.status == AgentToolResult::Status::Ok &&
                  wsIssues.data.value(QStringLiteral("issueTotal")).toInt() >= 1,
              "PR2：listIssues 兼容工作区 graphRef 翻页", wsIssues.summary);
        const AgentToolResult wsGraph = wsEngine.invoke(callFor(
            QStringLiteral("mods.dependencyGraph"),
            QJsonObject{{QStringLiteral("workspaceId"), wsRec.id}}));
        check(wsGraph.status == AgentToolResult::Status::Ok &&
                  wsGraph.data.value(QStringLiteral("workspaceId")).toString() == wsRec.id &&
                  wsGraph.data.value(QStringLiteral("nodeCount")).toInt() == 1,
              "PR2：dependencyGraph(workspaceId) 扫工作区并回显 workspaceId", wsGraph.summary);
        wsStore.remove(wsRec.id, true, &wrapProblem);

        // 9) mods.installFix 按工作区全量 SHA-1 去重保原名 + 保留高/同版本启用自动前置。
        AgentWorkspaceRecord dedupWs;
        dedupWs.id = AgentWorkspaceStore::newId();
        dedupWs.sourceInstanceId = testContext().instanceId;
        dedupWs.versionId = AgentWorkspaceStore::newVersionId(dedupWs.id);
        dedupWs.rootPath = wsStore.workspaceRoot(dedupWs.id);
        dedupWs.status = QStringLiteral("ready");
        const QString dedupMods = dedupWs.rootPath + QStringLiteral("/versions/") +
                                  dedupWs.versionId + QStringLiteral("/mods");
        QDir().mkpath(dedupMods);
        check(wsStore.create(dedupWs, &wrapProblem), "PR2 去重夹具：建工作区", wrapProblem);
        AgentRepairTransactionStore dedupTxStore;
        AgentRepairTransactionRecord dedupTx;
        dedupTx.id = AgentRepairTransactionStore::newId();
        dedupTx.instanceId = testContext().instanceId;
        dedupTx.workspaceId = dedupWs.id;
        dedupTx.state = QStringLiteral("ready");
        dedupTx.scopes = {QStringLiteral("mods")};
        check(dedupTxStore.create(dedupTx, &wrapProblem), "PR2 去重夹具：建事务", wrapProblem);

        QTemporaryDir dedupTemp;
        const QString mainJarSrc = dedupTemp.filePath(QStringLiteral("main-1.0.jar"));
        const QString carpetJarSrc = dedupTemp.filePath(QStringLiteral("carpet-1.4.205.jar"));
        const QString libOldSrc = dedupTemp.filePath(QStringLiteral("lib-1.0.0.jar"));
        const QString libNewSrc = dedupTemp.filePath(QStringLiteral("lib-2.0.0.jar"));
        check(makeFakeJar(mainJarSrc, {{QStringLiteral("fabric.mod.json"),
                                        QByteArrayLiteral(R"({"id":"mainmod","version":"1.0.0"})")}}) &&
                  makeFakeJar(carpetJarSrc, {{QStringLiteral("fabric.mod.json"),
                                              QByteArrayLiteral(R"({"id":"carpet","version":"1.4.205"})")}}) &&
                  makeFakeJar(libOldSrc, {{QStringLiteral("fabric.mod.json"),
                                           QByteArrayLiteral(R"({"id":"sharedlib","version":"1.0.0"})")}}) &&
                  makeFakeJar(libNewSrc, {{QStringLiteral("fabric.mod.json"),
                                           QByteArrayLiteral(R"({"id":"sharedlib","version":"2.0.0"})")}}),
              "PR2 去重夹具：造测试 JAR");
        const auto readBytes = [](const QString &path) {
            QFile f(path);
            return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
        };
        const QByteArray mainJarBytes = readBytes(mainJarSrc);
        const QByteArray carpetBytes = readBytes(carpetJarSrc);
        const QByteArray libOldBytes = readBytes(libOldSrc);
        const QByteArray libNewBytes = readBytes(libNewSrc);
        const QString prefixedCarpet = QStringLiteral("[地毯] fabric-carpet-1.4.205.jar");
        writeFile(dedupMods + QLatin1Char('/') + prefixedCarpet, carpetBytes);
        writeFile(dedupMods + QStringLiteral("/sharedlib-2.0.0.jar"), libNewBytes);

        FakeModHost dedupHost;
        AgentHostModTarget mainT;
        mainT.projectId = QStringLiteral("proj-main");
        mainT.versionId = QStringLiteral("ver-main");
        mainT.versionNumber = QStringLiteral("1.0.0");
        mainT.modId = QStringLiteral("mainmod");
        mainT.fileName = QStringLiteral("main-1.0.jar");
        mainT.sha1 = sha1Of(mainJarBytes);
        mainT.size = mainJarBytes.size();
        mainT.requiredProjectIds = {QStringLiteral("proj-carpet"), QStringLiteral("proj-lib")};
        AgentHostModTarget carpetT;
        carpetT.projectId = QStringLiteral("proj-carpet");
        carpetT.versionId = QStringLiteral("ver-carpet");
        carpetT.versionNumber = QStringLiteral("1.4.205");
        carpetT.modId = QStringLiteral("carpet");
        carpetT.fileName = QStringLiteral("fabric-carpet-1.4.205.jar");
        carpetT.sha1 = sha1Of(carpetBytes);
        carpetT.size = carpetBytes.size();
        AgentHostModTarget libT;
        libT.projectId = QStringLiteral("proj-lib");
        libT.versionId = QStringLiteral("ver-lib");
        libT.versionNumber = QStringLiteral("1.0.0");
        libT.modId = QStringLiteral("sharedlib");
        libT.fileName = QStringLiteral("sharedlib-1.0.0.jar");
        libT.sha1 = sha1Of(libOldBytes);
        libT.size = libOldBytes.size();
        dedupHost.targetsByProject.insert(QStringLiteral("proj-main"), mainT);
        dedupHost.targetsByProject.insert(QStringLiteral("proj-carpet"), carpetT);
        dedupHost.targetsByProject.insert(QStringLiteral("proj-lib"), libT);
        dedupHost.downloadBodiesByFileName.insert(mainT.fileName, mainJarBytes);
        dedupHost.downloadBodiesByFileName.insert(carpetT.fileName, carpetBytes);
        dedupHost.downloadBodiesByFileName.insert(libT.fileName, libOldBytes);

        FakeLauncherHost dedupLauncher;
        AgentModToolEngine dedupEngine(&dedupLauncher, &dedupHost,
                                       [](QString *) { return testContext(); },
                                       QCoreApplication::instance());
        Collector dedupCollector;
        dedupCollector.attach(&dedupEngine);
        const AgentToolResult dedupAsk = dedupEngine.invoke(callFor(
            QStringLiteral("mods.installFix"),
            QJsonObject{{QStringLiteral("projectId"), QStringLiteral("proj-main")},
                        {QStringLiteral("workspaceId"), dedupWs.id}}));
        dedupEngine.resolveApproval(approvalIdOf(dedupAsk), true);
        check(waitFor(dedupCollector), "PR2 去重：安装在时限内交付");
        const QJsonArray skipped =
            dedupCollector.result.data.value(QStringLiteral("skippedDependencies")).toArray();
        bool sawSameSha1 = false;
        bool sawAlreadyInstalled = false;
        for (const QJsonValue &val : skipped) {
            const QJsonObject obj = val.toObject();
            if (obj.value(QStringLiteral("reason")).toString() == QStringLiteral("same_sha1") &&
                obj.value(QStringLiteral("keptFileName")).toString() == prefixedCarpet) {
                sawSameSha1 = true;
            }
            if (obj.value(QStringLiteral("reason")).toString() == QStringLiteral("already_installed") &&
                obj.value(QStringLiteral("keptFileName")).toString() ==
                    QStringLiteral("sharedlib-2.0.0.jar")) {
                sawAlreadyInstalled = true;
            }
        }
        check(dedupCollector.result.status == AgentToolResult::Status::Ok &&
                  dedupHost.downloadCalls == 2 &&
                  QFileInfo::exists(dedupMods + QLatin1Char('/') + prefixedCarpet) &&
                  !QFileInfo::exists(dedupMods + QLatin1Char('/') + carpetT.fileName) &&
                  QFileInfo::exists(dedupMods + QStringLiteral("/sharedlib-2.0.0.jar")) &&
                  !QFileInfo::exists(dedupMods + QStringLiteral("/sharedlib-1.0.0.jar")) &&
                  sawSameSha1 && sawAlreadyInstalled,
              "PR2：installFix 异名同 SHA-1 前置跳过下载保原名，且保留更高版本已装前置",
              dedupCollector.result.summary);

        // 主目标同 SHA-1 异名（未在 replace 中）：跳过下载、保留原名、alreadyInstalled=true。
        const QString prefixedMain = QStringLiteral("[主] main-mod.jar");
        QFile::remove(dedupMods + QLatin1Char('/') + mainT.fileName);
        writeFile(dedupMods + QLatin1Char('/') + prefixedMain, mainJarBytes);
        const int dlBeforeMain = dedupHost.downloadCalls;
        dedupCollector.done = false;
        dedupCollector.result = {};
        const AgentToolResult mainAgainAsk = dedupEngine.invoke(callFor(
            QStringLiteral("mods.installFix"),
            QJsonObject{{QStringLiteral("projectId"), QStringLiteral("proj-main")},
                        {QStringLiteral("workspaceId"), dedupWs.id},
                        {QStringLiteral("installDependencies"), false}}));
        dedupEngine.resolveApproval(approvalIdOf(mainAgainAsk), true);
        check(waitFor(dedupCollector) &&
                  dedupCollector.result.status == AgentToolResult::Status::Ok &&
                  dedupCollector.result.data.value(QStringLiteral("alreadyInstalled")).toBool() &&
                  dedupCollector.result.data.value(QStringLiteral("skippedExisting")).toArray() ==
                      QJsonArray{prefixedMain} &&
                  dedupHost.downloadCalls == dlBeforeMain &&
                  QFileInfo::exists(dedupMods + QLatin1Char('/') + prefixedMain) &&
                  !QFileInfo::exists(dedupMods + QLatin1Char('/') + mainT.fileName),
              "PR2：installFix 主目标异名同 SHA-1 跳过下载并保留原文件名",
              dedupCollector.result.summary);

        dedupTxStore.updateState(dedupTx.id, QStringLiteral("rolled_back"), QString(), &wrapProblem);
        wsStore.remove(dedupWs.id, true, &wrapProblem);
    }

    // ---------------------------------------------------------------- #501：breaks 边按目标判满足度
    {
        ModDeclarations::Mod breaker;
        ModDeclarations::parse(
            QStringLiteral("breaker-1.0.jar"),
            {{QStringLiteral("fabric.mod.json"),
              QByteArrayLiteral(R"({"id":"breaker","version":"1.0.0","depends":{"minecraft":"1.20.1"},)"
                                R"("breaks":{"minecraft":"1.20.1","victim":"<=1.0.0","absent":"*"}})")}},
            {}, &breaker);
        ModDeclarations::Mod victim;
        ModDeclarations::parse(
            QStringLiteral("victim-1.0.0.jar"),
            {{QStringLiteral("fabric.mod.json"),
              QByteArrayLiteral(R"({"id":"victim","version":"1.0.0"})")}},
            {}, &victim);
        const auto wrapFile = [](const QString &fileName, const ModDeclarations::Mod &declaration,
                                 bool enabled) {
            AgentModCompat::InstalledFile file;
            file.fileName = fileName;
            file.enabled = enabled;
            file.bytes = 1024;
            file.declaration = declaration;
            return file;
        };
        AgentModCompat::Target target;
        target.gameVersion = QStringLiteral("1.20.1");
        target.loader = QStringLiteral("fabric");
        const AgentModGraph::Graph graph = AgentModGraph::build(
            {wrapFile(QStringLiteral("breaker-1.0.jar"), breaker, true),
             wrapFile(QStringLiteral("victim-1.0.0.jar"), victim, true)},
            target);
        const auto breaksEdge = [&graph](const QString &to) {
            for (const AgentModGraph::Edge &edge : graph.edges) {
                if (edge.from == QStringLiteral("breaker") &&
                    edge.relation == QStringLiteral("breaks") && edge.to == to) {
                    return edge;
                }
            }
            return AgentModGraph::Edge{};
        };
        const AgentModGraph::Edge game = breaksEdge(QStringLiteral("minecraft"));
        const AgentModGraph::Edge hit = breaksEdge(QStringLiteral("victim"));
        const AgentModGraph::Edge absent = breaksEdge(QStringLiteral("absent"));
        check(game.versionRange == QStringLiteral("1.20.1") &&
                  game.satisfied == QStringLiteral("no"),
              "依赖图：breaks.minecraft 命中实例版本时判 no（冲突成立）", game.satisfied);
        check(hit.versionRange == QStringLiteral("<=1.0.0") &&
                  hit.satisfied == QStringLiteral("no"),
              "依赖图：breaks 命中已装且启用的模组版本时判 no", hit.satisfied);
        check(absent.satisfied == QStringLiteral("yes"),
              "依赖图：breaks 的目标没装时不成立，判 yes", absent.satisfied);
        // 目标只有停用文件：它不加载，冲突不成立。
        const AgentModGraph::Graph disabledGraph = AgentModGraph::build(
            {wrapFile(QStringLiteral("breaker-1.0.jar"), breaker, true),
             wrapFile(QStringLiteral("victim-1.0.0.jar.disabled"), victim, false)},
            target);
        bool victimYes = false;
        for (const AgentModGraph::Edge &edge : disabledGraph.edges) {
            if (edge.from == QStringLiteral("breaker") && edge.to == QStringLiteral("victim") &&
                edge.relation == QStringLiteral("breaks")) {
                victimYes = edge.satisfied == QStringLiteral("yes");
            }
        }
        check(victimYes, "依赖图：breaks 的目标只有停用文件时不成立");
    }

    // ---------------------------------------------------------------- #501：平台结论不把停用文件算成已装
    {
        AgentModCompat::InstalledFile needer;
        needer.fileName = QStringLiteral("needer-1.0.jar");
        needer.enabled = true;
        needer.sha1 = QStringLiteral("dddddddddddddddddddddddddddddddddddddddd");
        needer.declaration.modId = QStringLiteral("needer");
        AgentModCompat::InstalledFile disabled;
        disabled.fileName = QStringLiteral("old-1.0.jar.disabled");
        disabled.enabled = false;
        disabled.sha1 = QStringLiteral("cccccccccccccccccccccccccccccccccccccccc");
        disabled.declaration.modId = QStringLiteral("old");
        AgentModCompat::PlatformEntry oldEntry;
        oldEntry.sha1 = disabled.sha1;
        oldEntry.projectId = QStringLiteral("old-proj");
        oldEntry.gameVersions = QStringList{QStringLiteral("1.19.2")};
        oldEntry.loaders = QStringList{QStringLiteral("forge")};
        AgentModCompat::PlatformEntry neederEntry;
        neederEntry.sha1 = needer.sha1;
        neederEntry.projectId = QStringLiteral("needer-proj");
        neederEntry.requiredProjectIds = QStringList{QStringLiteral("old-proj")};
        AgentModCompat::Target target;
        target.gameVersion = QStringLiteral("1.20.1");
        target.loader = QStringLiteral("fabric");
        AgentModCompat::Analysis analysis;
        AgentModCompat::applyPlatform(&analysis, {needer, disabled}, {oldEntry, neederEntry}, target,
                                      true);
        bool sawDisabledIssue = false;
        bool sawMissingProject = false;
        for (const AgentModCompat::Issue &issue : analysis.issues) {
            if (issue.fileName == QStringLiteral("old-1.0.jar.disabled")) sawDisabledIssue = true;
            if (issue.type == QStringLiteral("missing_dependency") &&
                issue.detail.contains(QStringLiteral("old-proj"))) {
                sawMissingProject = true;
            }
        }
        check(!sawDisabledIssue, "平台结果：停用文件不报版本/加载器警告");
        check(sawMissingProject, "平台结果：停用文件不算已装项目，平台要求的前置照报缺");
    }
}
