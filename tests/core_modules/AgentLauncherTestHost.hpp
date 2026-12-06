/**
 * @file AgentLauncherTestHost.hpp
 * @brief 启动器工具用例共用的宿主夹具。
 */

#pragma once

#include "agent/AgentLauncherHost.hpp"

#include <QFile>
#include <QFileInfo>
#include <QJsonArray>

/// 假宿主：只记调用，不碰真盘；每个方法的返回值都能逐格摆。
class AgentLauncherTestHost : public AgentLauncherHost {
public:
    QList<AgentDiagnosticProjection::InstanceFacts> instances;
    StartupDiagnosis::Report startupReport;
    GameExitDiagnosis::Facts exitFacts;
    QList<AgentHostModEntry> modEntries;
    QList<AgentHostBackupRef> backupEntries;
    QList<AgentHostCrashReport> crashEntries;
    QString logPath;
    QString modsPath;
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
        if (logPath.isEmpty()) return true;
        AgentHostLogSource source;
        source.key = QStringLiteral("instance");
        source.label = QStringLiteral("versions/1.20.1-Fabric/logs/latest.log");
        source.path = logPath;
        source.bytes = QFileInfo(logPath).size();
        source.modifiedAt = QFileInfo(logPath).lastModified();
        items->append(source);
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
        report->checked = 100;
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
                        QList<bool> *stableOut, QString *problem) override {
        Q_UNUSED(instanceId);
        Q_UNUSED(problem);
        lastLoaderKind = loader;
        lastLoaderGame = minecraftVersion;
        if (versionsOut != nullptr) *versionsOut = loaderVersionList;
        if (stableOut != nullptr) {
            stableOut->clear();
            for (int i = 0; i < loaderVersionList.size(); ++i) stableOut->append(i != 1);
        }
        return true;
    }
    QString lastLoaderKind;
    QString lastLoaderGame;

    // ---------- 资源搜索 / 安装（#283 D2-3）----------
    AgentHostResourceSearchResult resourceSearchResult;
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
        if (done) done(resourceSearchResult);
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
            if (problem != nullptr) *problem = QStringLiteral("这次安装的内容已经失效，请重新发起安装。");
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

    bool upgradeInspect(const QString &instanceId, QJsonObject *data, QString *problem) override {
        Q_UNUSED(instanceId);
        Q_UNUSED(problem);
        *data = QJsonObject{{QStringLiteral("targets"), QJsonArray{}}};
        return true;
    }
    bool openPage(const QString &page, const QString &instanceId, QString *problem) override {
        Q_UNUSED(instanceId);
        Q_UNUSED(problem);
        lastPage = page;
        return true;
    }
};
