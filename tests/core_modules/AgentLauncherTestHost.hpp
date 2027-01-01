/**
 * @file AgentLauncherTestHost.hpp
 * @brief 启动器工具用例共用的宿主夹具。
 */

#pragma once

#include "agent/AgentLauncherHost.hpp"

#include <QCoreApplication>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QMetaObject>

#include <utility>

/// 假宿主：只记调用，不碰真盘；每个方法的返回值都能逐格摆。
class AgentLauncherTestHost : public AgentLauncherHost {
public:
    QList<AgentDiagnosticProjection::InstanceFacts> instances;
    StartupDiagnosis::Report startupReport;
    GameExitDiagnosis::Facts exitFacts;
    QList<AgentHostModEntry> modEntries;
    QList<AgentHostBackupRef> backupEntries;
    QList<AgentHostCrashReport> crashEntries;
    QList<AgentHostLogSource> extraLogSources;
    QString logPath;
    QString launcherLogPath;
    QString modsPath;
    bool useIntegrityReport = false;
    VersionIntegrity::Report integrityReport;
    /// `instance.classpath` 的夹具：默认支持、默认空清单；置 false 就是「宿主不支持」。
    bool classpathSupported = true;
    QString classpathProblem;
    QList<AgentHostClasspathEntry> classpathItems;
    bool loaderVersionsStarts = true;
    QString loaderVersionsProblem;
    QString loaderVersionsErrorCode;
    int selectedJavaMajor = 0;
    bool selectJavaStarts = true;
    QString selectJavaProblem;
    QString settingsProblem;
    QJsonObject settingsValues;

    bool created = false;
    bool restored = false;
    /// 还原修复备份时「修复后被改过、未还原」的设置键（夹具用）。
    QStringList restoreSkippedSettings;
    QStringList restoreKeptModified;
    bool renamed = false;
    QString lastSettingKey;
    QJsonValue lastSettingValue;
    QString lastPage;
    /// `upgrade.inspect` 的候选目标夹具（默认空）。
    QJsonArray upgradeTargets;

    bool instanceList(QList<AgentDiagnosticProjection::InstanceFacts> *items,
                      QString *problem) override {
        Q_UNUSED(problem);
        *items = instances;
        return true;
    }
    bool instanceFacts(const QString &instanceId,
                       AgentDiagnosticProjection::InstanceFacts *facts,
                       QString *problem) override {
        Q_UNUSED(problem);
        for (const auto &facts0 : instances) {
            if (facts0.instanceId == instanceId) {
                *facts = facts0;
                return true;
            }
        }
        *facts = instances.value(0);
        return !facts->instanceId.isEmpty();
    }
    bool startupDiagnosis(const QString &instanceId, StartupDiagnosis::Report *report,
                          QString *problem) override {
        Q_UNUSED(instanceId);
        Q_UNUSED(problem);
        *report = startupReport;
        return true;
    }
    bool crashFacts(const QString &instanceId, GameExitDiagnosis::Facts *facts,
                    QStringList *hints, QString *problem) override {
        Q_UNUSED(instanceId);
        Q_UNUSED(problem);
        *facts = exitFacts;
        hints->clear();
        return true;
    }
    bool logTail(const QString &instanceId, int lines, QString *text, QString *relativeSource,
                 QString *problem) override {
        Q_UNUSED(instanceId);
        Q_UNUSED(lines);
        Q_UNUSED(problem);
        if (!logPath.isEmpty()) {
            QFile file(logPath);
            if (file.open(QIODevice::ReadOnly)) {
                *text = QString::fromUtf8(file.readAll());
                *relativeSource = QStringLiteral("versions/1.20.1-Fabric/logs/latest.log");
                return true;
            }
        }
        *text = QStringLiteral("password = hunter2\n[12:00:00] [main/INFO]: 启动完成");
        *relativeSource = QStringLiteral("logs/latest.log");
        return true;
    }
    bool logSources(const QString &instanceId, QList<AgentHostLogSource> *items,
                    QString *problem) override {
        Q_UNUSED(instanceId);
        Q_UNUSED(problem);
        items->clear();
        if (logPath.isEmpty() && launcherLogPath.isEmpty() && extraLogSources.isEmpty()) return true;
        if (!logPath.isEmpty()) {
            AgentHostLogSource source;
            source.key = QStringLiteral("instance");
            source.label = QStringLiteral("versions/1.20.1-Fabric/logs/latest.log");
            source.path = logPath;
            source.bytes = QFileInfo(logPath).size();
            source.modifiedAt = QFileInfo(logPath).lastModified();
            items->append(source);
        }
        if (!launcherLogPath.isEmpty()) {
            AgentHostLogSource source;
            source.key = QStringLiteral("launcher");
            source.label = QStringLiteral("logs/wtfml.log");
            source.path = launcherLogPath;
            source.bytes = QFileInfo(launcherLogPath).size();
            source.modifiedAt = QFileInfo(launcherLogPath).lastModified();
            items->append(source);
        }
        for (const AgentHostLogSource &extra : extraLogSources) items->append(extra);
        return true;
    }
    bool crashReports(const QString &instanceId, QList<AgentHostCrashReport> *items,
                      QString *problem) override {
        Q_UNUSED(instanceId);
        Q_UNUSED(problem);
        items->clear();
        if (!crashEntries.isEmpty()) {
            *items = crashEntries;
            return true;
        }
        AgentHostCrashReport report;
        report.fileName = QStringLiteral("crash-2026-01-01_12.00.00-client.txt");
        report.label = QStringLiteral("versions/1.20.1-Fabric/crash-reports");
        report.modifiedAt = QDateTime::currentDateTimeUtc();
        report.bytes = 1024;
        report.headText = QStringLiteral("java.lang.OutOfMemoryError");
        items->append(report);
        return true;
    }
    bool modsDirectory(const QString &instanceId, QString *path, QString *problem) override {
        Q_UNUSED(instanceId);
        if (modsPath.isEmpty()) {
            if (problem != nullptr) *problem = QStringLiteral("mods 目录不存在。");
            return false;
        }
        if (path != nullptr) *path = modsPath;
        return true;
    }
    bool integrity(const QString &instanceId, VersionIntegrity::Report *report,
                   QString *problem) override {
        Q_UNUSED(instanceId);
        Q_UNUSED(problem);
        if (useIntegrityReport) {
            *report = integrityReport;
            return true;
        }
        *report = VersionIntegrity::Report{};
        report->checked = 100;
        return true;
    }
    bool classpathEntries(const QString &instanceId, QList<AgentHostClasspathEntry> *items,
                          QString *problem) override {
        Q_UNUSED(instanceId);
        if (!classpathSupported) {
            if (problem != nullptr) *problem = classpathProblem;
            return false;
        }
        *items = classpathItems;
        return true;
    }
    bool mods(const QString &instanceId, QList<AgentHostModEntry> *items,
              QString *problem) override {
        Q_UNUSED(instanceId);
        Q_UNUSED(problem);
        *items = modEntries;
        return true;
    }
    bool setModEnabled(const QString &instanceId, const QString &fileName, bool enabled,
                       QString *previous, QString *problem, bool *noopOut = nullptr) override {
        Q_UNUSED(instanceId);
        Q_UNUSED(enabled);
        Q_UNUSED(problem);
        Q_UNUSED(noopOut);
        renamed = true;
        *previous = fileName;
        return true;
    }
    bool settings(AgentHostSettings *settings, QString *problem) override {
        Q_UNUSED(problem);
        settings->values = settingsValues;
        settings->writableKeys = {QStringLiteral("memory.xmx")};
        return true;
    }
    bool applySetting(const QString &key, const QJsonValue &value, QJsonObject *applied,
                      QString *problem) override {
        Q_UNUSED(applied);
        Q_UNUSED(problem);
        lastSettingKey = key;
        lastSettingValue = value;
        return true;
    }
    bool javaVersions(QList<int> *majors, QString *problem) override {
        Q_UNUSED(problem);
        *majors = {8, 17, 21};
        return true;
    }
    bool selectJava(int major, QString *problem) override {
        if (!selectJavaStarts) {
            if (problem != nullptr) *problem = selectJavaProblem;
            return false;
        }
        selectedJavaMajor = major;
        return true;
    }
    bool backups(QList<AgentHostBackupRef> *items, QString *problem) override {
        Q_UNUSED(problem);
        *items = backupEntries;
        return true;
    }
    bool planBackup(const QString &instanceId, const QStringList &scopes,
                    AgentHostBackupPlan *plan, QString *problem) override {
        Q_UNUSED(instanceId);
        Q_UNUSED(problem);
        plan->scope = scopes.join(QStringLiteral("+"));
        plan->relativePaths = {QStringLiteral("config/a.toml")};
        plan->bytes = 128;
        plan->saveLocation = QStringLiteral("backups/maintenance");
        return true;
    }
    bool createBackup(const QString &sessionId, const QString &instanceId,
                      const AgentHostBackupPlan &plan, QString *backupId,
                      QString *problem, QStringList *skipped = nullptr) override {
        Q_UNUSED(sessionId);
        Q_UNUSED(instanceId);
        Q_UNUSED(plan);
        Q_UNUSED(problem);
        Q_UNUSED(skipped);
        created = true;
        *backupId = QStringLiteral("backup-1");
        return true;
    }
    bool restoreBackup(const QString &sessionId, const QString &backupId,
                       QString *preRestoreBackupId, QString *problem,
                       QStringList *skippedSettings = nullptr,
                       QStringList *keptModified = nullptr) override {
        Q_UNUSED(sessionId);
        Q_UNUSED(backupId);
        Q_UNUSED(problem);
        if (skippedSettings != nullptr) *skippedSettings = restoreSkippedSettings;
        if (keptModified != nullptr) *keptModified = restoreKeptModified;
        restored = true;
        *preRestoreBackupId = QStringLiteral("snapshot-1");
        return true;
    }
    QStringList loaderVersionList{QStringLiteral("0.20.1"), QStringLiteral("0.19.5"),
                                  QStringLiteral("0.18.0")};
    QStringList forgeLoaderVersionList{QStringLiteral("47.4.10"), QStringLiteral("47.3.22"),
                                       QStringLiteral("47.3.0")};
    bool loaderStatus(const QString &instanceId, QJsonObject *data, QString *problem) override {
        Q_UNUSED(problem);
        QString loaderName;
        QString loaderVersion;
        QString minecraftVersion;
        for (const auto &item : std::as_const(instances)) {
            if (item.instanceId == instanceId || instances.size() == 1) {
                loaderName = item.loaderName;
                loaderVersion = item.loaderVersion;
                minecraftVersion = item.minecraftVersion;
                break;
            }
        }
        if (loaderName.contains(QStringLiteral("forge"), Qt::CaseInsensitive)) {
            *data = QJsonObject{
                {QStringLiteral("loaderId"), QString()},
                {QStringLiteral("loaderType"), loaderName.toLower()},
                {QStringLiteral("loaderVersion"),
                 loaderVersion.isEmpty() ? QStringLiteral("47.3.22") : loaderVersion},
                {QStringLiteral("minecraftVersion"),
                 minecraftVersion.isEmpty() ? QStringLiteral("1.20.1") : minecraftVersion},
                {QStringLiteral("jsonExists"), true},
                {QStringLiteral("loaderDirExists"), true},
                {QStringLiteral("layout"), QStringLiteral("flat")},
                {QStringLiteral("loaderAvailable"), true}};
            return true;
        }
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
        if (!loaderInstallStarts) {
            if (problem != nullptr) *problem = loaderInstallProblem;
            return false;
        }
        installedLoader = loaderVersion;
        if (loaderInstallFixture) loaderInstallFixture(loaderVersion);
        if (done) {
            done(loaderInstallOk,
                 QStringLiteral("fabric-loader-%1-26.2").arg(loaderVersion),
                 loaderInstallOk ? QString() : loaderInstallProblem);
        }
        return true;
    }
    QString installedLoader;
    std::function<void(const QString &)> loaderInstallFixture;
    bool loaderInstallStarts = true;
    bool loaderInstallOk = true;
    QString loaderInstallProblem;
    bool loaderVersions(const QString &instanceId, const QString &loader,
                        const QString &minecraftVersion, QStringList *versionsOut,
                        QList<bool> *stableOut, QString *problem,
                        QString *errorCode = nullptr) override {
        lastLoaderKind = loader;
        lastLoaderGame = minecraftVersion;
        if (!loaderVersionsStarts) {
            if (problem != nullptr) *problem = loaderVersionsProblem;
            if (errorCode != nullptr) *errorCode = loaderVersionsErrorCode;
            return false;
        }
        QString kind = loader.trimmed().toLower();
        if (kind.isEmpty()) {
            for (const auto &item : std::as_const(instances)) {
                if (item.instanceId == instanceId || instances.size() == 1) {
                    kind = item.loaderName.toLower();
                    break;
                }
            }
        }
        if (kind.isEmpty()) kind = QStringLiteral("fabric");
        lastLoaderKind = kind;
        const QStringList &list = kind.contains(QStringLiteral("forge"))
                                      ? forgeLoaderVersionList
                                      : loaderVersionList;
        if (versionsOut != nullptr) *versionsOut = list;
        if (stableOut != nullptr) {
            stableOut->clear();
            for (int i = 0; i < list.size(); ++i) stableOut->append(i != 1);
        }
        return true;
    }
    QString lastLoaderKind;
    QString lastLoaderGame;

    // ---------- 资源搜索 / 安装（#283 D2-3）----------
    AgentHostResourceSearchResult resourceSearchResult;
    /// 按 `request.source` 分开摆搜索结果（合并源/单源失败用例）。
    QHash<QString, AgentHostResourceSearchResult> resourceSearchBySource;
    AgentHostResourcePreviewResult resourcePreviewResult;
    AgentHostResourceInstallResult resourceInstallResult;
    bool searchStarts = true;
    bool previewStarts = true;
    bool installStarts = true;
    QString searchProblem;
    QString previewProblem;
    QString installProblem;
    QString resourceErrorCode;
    int searchCalls = 0;
    int previewCalls = 0;
    int installCalls = 0;
    QString lastSearchSessionId;
    AgentHostResourceSearchRequest lastSearchRequest;
    QString lastPreviewSessionId;
    AgentHostResourceInstallRequest lastPreviewRequest;
    QString lastInstallSessionId;
    QString lastInstallToken;
    QStringList discardedResourceTokens;

    bool searchResources(const QString &sessionId,
                         const AgentHostResourceSearchRequest &request,
                         const ResourceSearchCompletion &done, QString *problem,
                         QString *errorCode = nullptr) override {
        ++searchCalls;
        lastSearchSessionId = sessionId;
        lastSearchRequest = request;
        if (!searchStarts) {
            if (problem != nullptr) *problem = searchProblem;
            if (errorCode != nullptr) *errorCode = resourceErrorCode;
            return false;
        }
        if (done) {
            done(resourceSearchBySource.contains(request.source)
                     ? resourceSearchBySource.value(request.source)
                     : resourceSearchResult);
        }
        return true;
    }
    bool previewResourceInstall(const QString &sessionId,
                                const AgentHostResourceInstallRequest &request,
                                const ResourcePreviewCompletion &done, QString *problem,
                                QString *errorCode = nullptr) override {
        ++previewCalls;
        lastPreviewSessionId = sessionId;
        lastPreviewRequest = request;
        if (!previewStarts) {
            if (problem != nullptr) *problem = previewProblem;
            if (errorCode != nullptr) *errorCode = resourceErrorCode;
            return false;
        }
        if (done) done(resourcePreviewResult);
        return true;
    }
    bool installResource(const QString &sessionId, const QString &token,
                         const ResourceInstallCompletion &done, QString *problem,
                         QString *errorCode = nullptr) override {
        ++installCalls;
        lastInstallSessionId = sessionId;
        lastInstallToken = token;
        // 丢掉 plan 之后同一个 token 不再认（产品宿主的行为，这里照着挡）。
        if (discardedResourceTokens.contains(token)) {
            if (problem != nullptr) *problem = QStringLiteral("本次安装的内容已失效，请重新发起安装。");
            if (errorCode != nullptr) *errorCode = QStringLiteral("not_found");
            return false;
        }
        if (!installStarts) {
            if (problem != nullptr) *problem = installProblem;
            if (errorCode != nullptr) *errorCode = resourceErrorCode;
            return false;
        }
        if (done) done(resourceInstallResult);
        return true;
    }
    void discardResourcePreview(const QString &token) override {
        discardedResourceTokens.append(token);
    }

    bool upgradeInspect(const QString &instanceId, const QString &targetId,
                        QJsonObject *data, QString *problem) override {
        Q_UNUSED(problem);
        QStringList installed;
        for (const auto &value : upgradeTargets)
            installed.append(value.toObject().value(QStringLiteral("id")).toString());
        qsizetype total = 0;
        const auto ids = selectUpgradeTargetIds(installed, instanceId, targetId, total);
        QJsonArray targets;
        for (const auto &value : upgradeTargets) {
            if (ids.contains(value.toObject().value(QStringLiteral("id")).toString()))
                targets.append(value);
        }
        *data = QJsonObject{{QStringLiteral("targets"), targets}, {QStringLiteral("total"), qint64(total)}};
        return true;
    }

    // ---------- 升级预检（upgrade.preflight）----------
    QJsonObject preflightData{{QStringLiteral("solvable"), true},
                              {QStringLiteral("summary"), QStringLiteral("可解")}};
    QString preflightProblem;
    bool preflightStarts = true;
    QString preflightStartProblem;
    QString preflightStartErrorCode = QStringLiteral("unsupported_operation");
    int preflightCalls = 0;
    int cancelPreflightCalls = 0;
    void cancelUpgradePreflights() override { ++cancelPreflightCalls; }
    QString lastPreflightInstance;
    QString lastPreflightTarget;
    QString lastPreflightGameVersion;
    QString lastPreflightLoader;
    QString lastPreflightLoaderVersion;
    /// 真宿主在工作线程里算完再回主线程：默认排队一轮，测试自己推进事件循环。
    bool preflightSynchronous = false;
    bool upgradePreflight(const QString &instanceId, const QString &targetId,
                          const UpgradePreflightCompletion &done, QString *problem,
                          QString *errorCode = nullptr) override {
        ++preflightCalls;
        lastPreflightInstance = instanceId;
        lastPreflightTarget = targetId;
        lastPreflightGameVersion.clear();
        lastPreflightLoader.clear();
        lastPreflightLoaderVersion.clear();
        if (!preflightStarts) {
            if (problem != nullptr) *problem = preflightStartProblem;
            if (errorCode != nullptr) *errorCode = preflightStartErrorCode;
            return false;
        }
        const QJsonObject data = preflightData;
        const QString failure = preflightProblem;
        QObject *context = QCoreApplication::instance();
        if (context != nullptr && !preflightSynchronous) {
            QMetaObject::invokeMethod(
                context, [done, data, failure] { if (done) done(data, failure); },
                Qt::QueuedConnection);
        } else if (done) {
            done(data, failure);
        }
        return true;
    }
    bool upgradePreflightTarget(const QString &instanceId, const QString &gameVersion,
                                const QString &loader, const QString &loaderVersion,
                                const UpgradePreflightCompletion &done, QString *problem,
                                QString *errorCode = nullptr) override {
        ++preflightCalls;
        lastPreflightInstance = instanceId;
        lastPreflightTarget.clear();
        lastPreflightGameVersion = gameVersion;
        lastPreflightLoader = loader;
        lastPreflightLoaderVersion = loaderVersion;
        if (!preflightStarts) {
            if (problem != nullptr) *problem = preflightStartProblem;
            if (errorCode != nullptr) *errorCode = preflightStartErrorCode;
            return false;
        }
        const QJsonObject data = preflightData;
        const QString failure = preflightProblem;
        QObject *context = QCoreApplication::instance();
        if (context != nullptr && !preflightSynchronous) {
            QMetaObject::invokeMethod(
                context, [done, data, failure] { if (done) done(data, failure); },
                Qt::QueuedConnection);
        } else if (done) {
            done(data, failure);
        }
        return true;
    }
    bool openPage(const QString &page, const QString &instanceId, QString *problem) override {
        Q_UNUSED(instanceId);
        Q_UNUSED(problem);
        lastPage = page;
        return true;
    }
};
