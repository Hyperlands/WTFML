/**
 * @file AgentTestLaunchRunner.hpp
 * @brief 智能体测试启动的产品实现：建工作区、挑 Java、起 QProcess、等里程碑、收进程树。
 *
 * 只在 `src/controllers/` 用，认识 MainWindow / VersionManager / GlobalJavaSettings；
 * `src/agent/` 只认 `AgentLaunchHost` 接口。复制与 Java 探测在后台线程，进程和日志轮询
 * 在主线程；不登记用户会话、不弹日志窗、不写最近启动。
 */

#pragma once

#include "agent/AgentLaunchHost.hpp"
#include "agent/AgentTestLaunch.hpp"
#include "agent/AgentWorkspaceStore.hpp"
#include "settings/EffectiveJavaSettings.hpp"

#include <QJsonObject>
#include <QFutureWatcher>
#include <QHash>
#include <QList>
#include <QObject>
#include <QSet>
#include <QString>
#include <QStringList>

#include <atomic>
#include <functional>
#include <memory>

class MainWindow;
class QProcess;
class QTimer;

class AgentTestLaunchRunner : public QObject {
public:
    explicit AgentTestLaunchRunner(MainWindow *owner, QObject *parent = nullptr);
    ~AgentTestLaunchRunner() override;

    bool start(const QString &instanceId, const QString &workspaceId,
               const AgentTestLaunchOptions &options, const AgentLaunchHost::Completion &done,
               QString *problem);
    void cancel();

private:
    struct Prepared {
        bool ok = false;
        QString problem;
        EffectiveJavaSettings java;
    };

    /// 崩溃报告 / hs_err 的基线指纹：跑之前就存在的文件按它认，跑之中新增或变更的才算崩溃。
    struct CrashFileStamp {
        qint64 size = -1;
        qint64 mtimeMs = -1;
    };

    void onPrepared(const Prepared &prepared);
    void beginRun();
    void onProcessStarted();
    void onProcessOutput(bool error);
    void poll();
    void consumeLatestLog();
    void checkCrashReports();
    void evaluate();
    void finishRun(bool ok, const QString &phase, const QString &detail);
    void finishAll(const QString &problem);
    void stopProcess(const std::function<void()> &done = {});
    void appendLog(const QString &text);
    void feedLine(const QString &line);
    void addCrashTrigger(const QString &trigger);
    QString workspaceVersionDir() const;
    bool targetReached() const;
    bool unsafeJvmArgs() const;
    QStringList crashReportNames() const;
    QStringList hsErrNames() const;

    MainWindow *m_owner = nullptr;
    AgentWorkspaceStore m_store;
    bool m_active = false;
    bool m_starting = false;
    bool m_ephemeral = false;
    QString m_instanceId;
    QString m_workspaceId;
    QString m_versionId;
    QString m_sourceDir;
    QString m_sourceJar;
    QString m_gameRoot;
    QString m_librariesDir;
    QString m_assetsDir;
    QString m_workspaceRoot;
    QString m_launchId;
    AgentTestLaunchOptions m_options;
    /// 会话 id：日志 artifact 落到哪个会话目录（空 = 不写 artifact）。
    QString m_sessionId;
    AgentLaunchHost::Completion m_done;
    QList<AgentTestLaunchRunResult> m_runs;
    QJsonObject m_versionJson;
    int m_requiredJavaMajor = 0;
    EffectiveJavaSettings m_javaSettings;
    QStringList m_versionJvmArgs;
    QStringList m_args;
    QString m_javaPath;
    QString m_logPath;
    qint64 m_logOffset = 0;
    bool m_processStarted = false;
    bool m_crashed = false;
    bool m_newCrashReport = false;
    bool m_mainMenu = false;
    bool m_worldLoaded = false;
    bool m_settled = false;
    QString m_phase = QStringLiteral("not_started");
    QString m_detail;
    QStringList m_logRefs;
    qint64 m_runStartMs = 0;
    qint64 m_reachedAtMs = 0;
    QProcess *m_process = nullptr;
    QTimer *m_pollTimer = nullptr;
    QTimer *m_timeoutTimer = nullptr;
    QTimer *m_startTimer = nullptr;
    void *m_jobHandle = nullptr;
    QHash<QString, CrashFileStamp> m_crashBaseline;  ///< 路径 → 跑之前的指纹
    QStringList m_preExistingCrashFiles;             ///< 基线内未变的文件名（给模型看）
    QSet<QString> m_flaggedCrashFiles;               ///< 本次已记为新增/变更的路径
    QStringList m_crashTriggers;                     ///< 本轮触发失败/崩溃判定的来源
    std::shared_ptr<std::atomic_bool> m_cancelFlag;
    bool m_runFinished = false;
    QString m_logPartial;
    QList<QFutureWatcher<Prepared> *> m_prepareWatchers;
};
