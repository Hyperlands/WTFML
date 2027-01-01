/**
 * @file AgentTestLaunchRunner.cpp
 * @brief 智能体测试启动的实现（见 .hpp）。
 */

#include "AgentTestLaunchRunner.hpp"

#include "AgentWorkspaceSeed.hpp"

#include "agent/AgentArtifactStore.hpp"
#include "agent/AgentDiagnosticProjection.hpp"
#include "agent/AgentRepairTransaction.hpp"

#include "MainWindow.hpp"
#include "JvmMemoryArgs.hpp"

#include "agent/AgentPaths.hpp"
#include "auth/AccountStore.hpp"
#include "launcher/LauncherManager.hpp"
#include "launcher/QuickPlay.hpp"
#include "manage/InstanceFiles.hpp"
#include "manage/VersionManager.hpp"
#include "settings/EffectiveJavaSettings.hpp"
#include "settings/GameWindowSettings.hpp"
#include "settings/GlobalJavaSettings.hpp"
#include "settings/LauncherSettings.hpp"
#include "util/AppPaths.hpp"

#include <QCoreApplication>
#include <QDebug>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QJsonArray>
#include <QProcess>
#include <QPointer>
#include <QRegularExpression>
#include <QScreen>
#include <QStandardPaths>
#include <QStorageInfo>
#include <QTimer>
#include <QUuid>
#include <QScopeGuard>
#include <QtConcurrent>

// Linux 移植：此分支只在 Windows 目标或指定的 Windows 工具链启用。
#ifdef Q_OS_WIN
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
// Linux 移植：此头文件来自 Windows SDK，Linux 目标应使用独立平台实现。
#  include <windows.h>
#endif

namespace {

constexpr int kPollMs = 500;
constexpr int kStartTimeoutMs = 5000;
constexpr int kLaunchLogReadLimit = 512 * 1024;
constexpr int kLaunchLogTailLines = 60;
constexpr int kLaunchFailureContextChars = 4000;
constexpr qint64 kWorkspaceLimitBytes = 16LL * 1024 * 1024 * 1024;
constexpr qint64 kWorkspaceHeadroomBytes = 1024LL * 1024 * 1024;

QString newLaunchId() {
    return QStringLiteral("launch-") + QUuid::createUuid().toString(QUuid::WithoutBraces).left(8);
}

QString assetIndexFor(const QJsonObject &json) {
    QString index = json.value(QStringLiteral("assetIndex")).toObject()
                        .value(QStringLiteral("id")).toString();
    if (index.isEmpty()) index = QStringLiteral("29");
    return index;
}

QStringList unsafeJvmOptions(const QString &text) {
    QStringList found;
    const QStringList parts = text.split(QRegularExpression(QStringLiteral("\\s+")),
                                         Qt::SkipEmptyParts);
    for (const QString &part : parts) {
        const QString lower = part.toLower();
        if (lower.startsWith(QStringLiteral("-javaagent")) ||
            lower.startsWith(QStringLiteral("-agentlib")) ||
            lower.startsWith(QStringLiteral("-agentpath")) ||
            lower.startsWith(QStringLiteral("-xbootclasspath"))) {
            found.append(part);
        }
    }
    return found;
}

QStringList linesOf(const QString &text) {
    return text.split(QLatin1Char('\n'), Qt::SkipEmptyParts);
}

}  // namespace

AgentTestLaunchRunner::AgentTestLaunchRunner(MainWindow *owner, QObject *parent)
    : QObject(parent), m_owner(owner), m_store() {
    m_pollTimer = new QTimer(this);
    m_pollTimer->setInterval(kPollMs);
    connect(m_pollTimer, &QTimer::timeout, this, &AgentTestLaunchRunner::poll);

    m_timeoutTimer = new QTimer(this);
    m_timeoutTimer->setSingleShot(true);
    connect(m_timeoutTimer, &QTimer::timeout, this, [this] {
        if (!m_active || m_runFinished) return;
        evaluate();
        if (m_active && !m_runFinished && m_phase != QStringLiteral("crashed")) {
            m_detail = QCoreApplication::translate("AgentTestLaunchRunner", "测试启动超时。");
            finishRun(false, QStringLiteral("timed_out"), m_detail);
        }
    });

    m_startTimer = new QTimer(this);
    m_startTimer->setSingleShot(true);
    m_startTimer->setInterval(kStartTimeoutMs);
    connect(m_startTimer, &QTimer::timeout, this, [this] {
        if (!m_active || m_runFinished || m_processStarted) return;
        m_detail = QCoreApplication::translate("AgentTestLaunchRunner", "java 进程没有在 %1 秒内启动。").arg(kStartTimeoutMs / 1000);
        finishRun(false, QStringLiteral("not_started"), m_detail);
    });
}

AgentTestLaunchRunner::~AgentTestLaunchRunner() {
    cancel();
    for (QFutureWatcher<Prepared> *watcher : m_prepareWatchers) {
        watcher->waitForFinished();
    }
}

QString AgentTestLaunchRunner::workspaceVersionDir() const {
    return m_workspaceRoot + QStringLiteral("/versions/") + m_versionId;
}

QStringList AgentTestLaunchRunner::crashReportNames() const {
    QStringList names;
    const QStringList dirs{workspaceVersionDir() + QStringLiteral("/crash-reports"),
                           m_workspaceRoot + QStringLiteral("/crash-reports")};
    for (const QString &dir : dirs) {
        const QStringList files =
            QDir(dir).entryList(QStringList{QStringLiteral("*.txt")}, QDir::Files, QDir::Name);
        for (const QString &file : files) names.append(dir + QLatin1Char('/') + file);
    }
    return names;
}

QStringList AgentTestLaunchRunner::hsErrNames() const {
    const QString dir = workspaceVersionDir();
    const QStringList files =
        QDir(dir).entryList(QStringList{QStringLiteral("hs_err_pid*.log")}, QDir::Files, QDir::Name);
    QStringList names;
    for (const QString &file : files) names.append(dir + QLatin1Char('/') + file);
    return names;
}

bool AgentTestLaunchRunner::unsafeJvmArgs() const {
    return !unsafeJvmOptions(m_javaSettings.extraJvmArgs).isEmpty() ||
           !unsafeJvmOptions(m_versionJvmArgs.join(QLatin1Char(' '))).isEmpty();
}

void AgentTestLaunchRunner::appendLog(const QString &text) {
    if (text.isEmpty()) return;
    const QString dir = m_store.logsDir(m_workspaceId);
    QDir().mkpath(dir);
    QFile file(dir + QLatin1Char('/') + m_launchId + QStringLiteral(".log"));
    if (file.open(QIODevice::WriteOnly | QIODevice::Append)) {
        file.write(text.toUtf8());
    }
}

void AgentTestLaunchRunner::addCrashTrigger(const QString &trigger) {
    if (trigger.isEmpty() || m_crashTriggers.contains(trigger)) return;
    m_crashTriggers.append(trigger);
}

void AgentTestLaunchRunner::feedLine(const QString &raw) {
    const QString line = raw.trimmed();
    if (line.isEmpty()) return;
    if (AgentTestLaunchMilestones::isCrashLine(line)) {
        m_crashed = true;
        addCrashTrigger(QStringLiteral("crash_log_line"));
        if (m_detail.isEmpty()) m_detail = line.left(400);
    }
    if (AgentTestLaunchMilestones::isMainMenuLine(line)) m_mainMenu = true;
    if (AgentTestLaunchMilestones::isWorldLoadedLine(line)) m_worldLoaded = true;
}

void AgentTestLaunchRunner::consumeLatestLog() {
    QFile file(m_logPath);
    if (!file.open(QIODevice::ReadOnly)) return;
    const qint64 size = file.size();
    if (size < m_logOffset) {
        m_logOffset = 0;
        m_logPartial.clear();
    }
    if (size == m_logOffset) return;
    file.seek(m_logOffset);
    const QByteArray bytes = file.read(size - m_logOffset);
    m_logOffset = size;
    QString text = QString::fromUtf8(bytes);
    text.replace(QStringLiteral("\r\n"), QStringLiteral("\n"));
    text.replace(QLatin1Char('\r'), QLatin1Char('\n'));
    m_logPartial += text;
    const int last = m_logPartial.lastIndexOf(QLatin1Char('\n'));
    if (last < 0) return;
    const QString complete = m_logPartial.left(last);
    m_logPartial = m_logPartial.mid(last + 1);
    for (const QString &line : linesOf(complete)) feedLine(line);
}

void AgentTestLaunchRunner::checkCrashReports() {
    // 只认基线之外的**新增或变更**文件：工作区里带进来的旧报告不算本次崩溃。
    const auto inspect = [this](const QString &path, bool crashReport) {
        const QFileInfo info(path);
        const CrashFileStamp stamp{info.size(), info.lastModified().toMSecsSinceEpoch()};
        const auto known = m_crashBaseline.constFind(path);
        const bool unchanged = known != m_crashBaseline.constEnd() && known->size == stamp.size &&
                               known->mtimeMs == stamp.mtimeMs;
        const QString name = info.fileName();
        if (unchanged) {
            if (!m_preExistingCrashFiles.contains(name)) m_preExistingCrashFiles.append(name);
            return;
        }
        if (m_flaggedCrashFiles.contains(path)) return;
        m_flaggedCrashFiles.insert(path);
        m_crashed = true;
        addCrashTrigger(crashReport ? QStringLiteral("new_crash_report")
                                    : QStringLiteral("new_hs_err_pid"));
        if (crashReport) m_newCrashReport = true;
        if (m_detail.isEmpty()) {
            m_detail = crashReport ? QCoreApplication::translate("AgentTestLaunchRunner", "出现新的崩溃报告。")
                                   : QCoreApplication::translate("AgentTestLaunchRunner", "出现 hs_err_pid 日志。");
        }
    };
    for (const QString &name : crashReportNames()) inspect(name, true);
    for (const QString &name : hsErrNames()) inspect(name, false);
}

bool AgentTestLaunchRunner::targetReached() const {
    if (m_options.milestone == QStringLiteral("process_started")) return m_processStarted;
    if (m_options.milestone == QStringLiteral("world_loaded")) return m_worldLoaded;
    return m_mainMenu;
}

void AgentTestLaunchRunner::onProcessOutput(bool error) {
    if (m_process == nullptr) return;
    const QByteArray bytes = error ? m_process->readAllStandardError()
                                   : m_process->readAllStandardOutput();
    if (bytes.isEmpty()) return;
    const QString text = QString::fromUtf8(bytes);
    appendLog((error ? QStringLiteral("[stderr] ") : QStringLiteral("[stdout] ")) + text);
    for (const QString &line : linesOf(text)) feedLine(line);
}

void AgentTestLaunchRunner::onProcessStarted() {
    if (!m_active || m_runFinished) return;
    m_startTimer->stop();
    m_processStarted = true;
    m_phase = QStringLiteral("starting");
    appendLog(QStringLiteral("java 进程已启动（PID %1）。\n").arg(m_process->processId()));  // i18n-ignore
}

void AgentTestLaunchRunner::beginRun() {
    if (!m_active) return;
    // 准备工作区或重复试启动期间，最后一个已验证账号可能已被移除。
    if (const QString restriction = AccountStore::offlineRestriction(); !restriction.isEmpty()) {
        finishAll(restriction);
        return;
    }
    m_runFinished = false;
    m_processStarted = false;
    m_crashed = false;
    m_newCrashReport = false;
    m_mainMenu = false;
    m_worldLoaded = false;
    m_settled = false;
    m_reachedAtMs = 0;
    m_phase = QStringLiteral("starting");
    m_detail.clear();
    m_logPartial.clear();
    m_flaggedCrashFiles.clear();
    m_preExistingCrashFiles.clear();
    m_crashTriggers.clear();
    m_crashBaseline.clear();
    for (const QString &path : crashReportNames() + hsErrNames()) {
        const QFileInfo info(path);
        m_crashBaseline.insert(path, CrashFileStamp{info.size(),
                                                    info.lastModified().toMSecsSinceEpoch()});
    }
    m_logRefs.clear();
    m_runStartMs = QDateTime::currentMSecsSinceEpoch();

    m_javaPath = m_javaSettings.javaPath;
    if (m_javaPath.isEmpty()) {
        m_javaPath = QStandardPaths::findExecutable(QStringLiteral("java"));
    }
    if (m_javaPath.isEmpty()) {
        finishRun(false, QStringLiteral("not_started"), QCoreApplication::translate("AgentTestLaunchRunner", "找不到 Java 可执行文件。"));
        return;
    }

    m_logPath = workspaceVersionDir() + QStringLiteral("/logs/latest.log");
    m_logOffset = QFileInfo(m_logPath).size();

// Linux 移植：此分支只在 Windows 目标或指定的 Windows 工具链启用。
#ifdef Q_OS_WIN
    const auto reportJobFailure = [this] {
        const DWORD error = GetLastError();
        qWarning() << "Test launch process job setup failed:" << error;
        finishRun(false, QStringLiteral("not_started"),
                  QCoreApplication::translate("AgentTestLaunchRunner", "测试启动的进程清理配置失败。重启启动器后重试。"));
    };
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    m_jobHandle = job;
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (job == nullptr ||
        !SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits))) {
        reportJobFailure();
        return;
    }
    SIZE_T attributeBytes = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attributeBytes);
    QByteArray storage(qsizetype(attributeBytes), Qt::Uninitialized);
    auto *attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
    if (attributeBytes == 0 || !InitializeProcThreadAttributeList(attributes, 1, 0, &attributeBytes)) {
        reportJobFailure();
        return;
    }
    const auto releaseAttributes = qScopeGuard([attributes] { DeleteProcThreadAttributeList(attributes); });
    if (!UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_JOB_LIST, &job,
                                   sizeof(job), nullptr, nullptr)) {
        reportJobFailure();
        return;
    }
#endif

    m_process = new QProcess(this);
    m_process->setProgram(m_javaPath);
    m_process->setArguments(m_args);
    m_process->setWorkingDirectory(workspaceVersionDir());
    m_process->setProcessChannelMode(QProcess::SeparateChannels);
// Linux 移植：此分支只在 Windows 目标或指定的 Windows 工具链启用。
#ifdef Q_OS_WIN
    // 在 Java 执行任何代码之前加入 Job，覆盖刚启动就创建的子进程。
    STARTUPINFOEXW startup{};
    startup.lpAttributeList = attributes;
    // Linux 移植：此调用使用 Windows 可执行程序或专用进程接口，Linux 需选择对应平台实现。
    m_process->setCreateProcessArgumentsModifier([&startup](QProcess::CreateProcessArguments *arguments) {
        startup.StartupInfo = *arguments->startupInfo;
        startup.StartupInfo.cb = sizeof(startup);
        arguments->startupInfo = &startup.StartupInfo;
        arguments->flags |= EXTENDED_STARTUPINFO_PRESENT;
    });
#endif
    connect(m_process, &QProcess::started, this, &AgentTestLaunchRunner::onProcessStarted);
    connect(m_process, &QProcess::readyReadStandardOutput, this,
            [this] { onProcessOutput(false); });
    connect(m_process, &QProcess::readyReadStandardError, this,
            [this] { onProcessOutput(true); });
    connect(m_process, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this,
            [this](int exitCode, QProcess::ExitStatus status) {
                if (m_runFinished) return;
                const bool abnormal = status == QProcess::CrashExit || exitCode != 0;
                if (abnormal) {
                    m_crashed = true;
                    addCrashTrigger(QStringLiteral("abnormal_exit"));
                    if (m_detail.isEmpty()) {
                        m_detail = QCoreApplication::translate("AgentTestLaunchRunner", "java 进程异常退出（退出码 %1）。").arg(exitCode);
                    }
                }
                m_processStarted = true;
                consumeLatestLog();
                checkCrashReports();
                if (m_options.expectCrash && m_crashed) {
                    finishRun(true, QStringLiteral("crashed"), m_detail);
                } else {
                    const bool reached = targetReached();
                    const bool settled = reached && m_reachedAtMs > 0 &&
                                         QDateTime::currentMSecsSinceEpoch() - m_reachedAtMs >=
                                             qint64(m_options.settleSeconds) * 1000;
                    finishRun(settled && !m_crashed, settled ? QStringLiteral("stable")
                                                             : QStringLiteral("exited"),
                              settled ? QString() : QCoreApplication::translate("AgentTestLaunchRunner", "进程在达到观察窗口前退出。"));
                }
            });
    connect(m_process, &QProcess::errorOccurred, this, [this](QProcess::ProcessError) {
        if (m_runFinished) return;
        m_detail = QCoreApplication::translate("AgentTestLaunchRunner", "启动游戏进程失败：%1").arg(m_process->errorString());
        finishRun(false, QStringLiteral("not_started"), m_detail);
    });

    appendLog(QStringLiteral("启动测试进程：%1\n参数：%2\n").arg(m_javaPath,  // i18n-ignore
                                                              m_args.join(QLatin1Char(' '))));
    m_startTimer->start();
    m_pollTimer->start();
    m_timeoutTimer->start(m_options.timeoutSeconds * 1000);
    QPointer<QProcess> process(m_process);
    process->start();
// Linux 移植：此分支只在 Windows 目标或指定的 Windows 工具链启用。
#ifdef Q_OS_WIN
    // Linux 移植：此调用使用 Windows 可执行程序或专用进程接口，Linux 需选择对应平台实现。
    if (process != nullptr) process->setCreateProcessArgumentsModifier({});
#endif
}

void AgentTestLaunchRunner::poll() {
    if (!m_active || m_runFinished) return;
    consumeLatestLog();
    checkCrashReports();
    evaluate();
}

void AgentTestLaunchRunner::evaluate() {
    if (!m_active || m_runFinished) return;

    if (m_options.expectCrash && m_crashed) {
        finishRun(true, QStringLiteral("crashed"), m_detail);
        return;
    }

    if (targetReached()) {
        if (m_reachedAtMs == 0) {
            m_reachedAtMs = QDateTime::currentMSecsSinceEpoch();
            m_phase = m_options.milestone;
        }
        const qint64 observed = QDateTime::currentMSecsSinceEpoch() - m_reachedAtMs;
        if (!m_options.expectCrash && observed >= qint64(m_options.settleSeconds) * 1000) {
            m_settled = true;
            finishRun(true, m_options.milestone, QString());
            return;
        }
    }

    if (m_runStartMs > 0 &&
        QDateTime::currentMSecsSinceEpoch() - m_runStartMs >=
            qint64(m_options.timeoutSeconds) * 1000) {
        addCrashTrigger(QStringLiteral("timed_out"));
        m_detail = QCoreApplication::translate("AgentTestLaunchRunner", "测试启动超时。");
        finishRun(false, QStringLiteral("timed_out"), m_detail);
    }
}

void AgentTestLaunchRunner::stopProcess(const std::function<void()> &done) {
    QProcess *process = m_process;
    m_process = nullptr;
    if (process != nullptr) process->disconnect(this);
// Linux 移植：此分支只在 Windows 目标或指定的 Windows 工具链启用。
#ifdef Q_OS_WIN
    if (m_jobHandle != nullptr) {
        TerminateJobObject(HANDLE(m_jobHandle), 1);
        CloseHandle(HANDLE(m_jobHandle));
        m_jobHandle = nullptr;
    }
#endif
    if (process == nullptr || process->state() == QProcess::NotRunning) {
        if (process != nullptr) process->deleteLater();
        if (done) done();
        return;
    }
    // 等系统报告退出再销毁，避免 QProcess 析构在界面线程同步等进程。
    connect(process, &QProcess::stateChanged, this, [process, done](QProcess::ProcessState state) {
        if (state != QProcess::NotRunning) return;
        process->deleteLater();
        if (done) done();
    });
    connect(process, &QProcess::started, process, &QProcess::kill);
    process->kill();
}

void AgentTestLaunchRunner::finishRun(bool ok, const QString &phase, const QString &detail) {
    Q_UNUSED(ok);
    if (!m_active || m_runFinished) return;
    m_runFinished = true;
    m_pollTimer->stop();
    m_timeoutTimer->stop();
    m_startTimer->stop();
    if (m_process != nullptr) {
        onProcessOutput(false);
        onProcessOutput(true);
    }
    consumeLatestLog();
    checkCrashReports();

    AgentTestLaunchRunResult run;
    run.processStarted = m_processStarted;
    run.exitCode = m_process != nullptr ? m_process->exitCode() : -1;
    run.crashed = m_crashed;
    run.timedOut = phase == QStringLiteral("timed_out");
    run.milestoneReached = targetReached();
    run.newCrashReport = m_newCrashReport;
    run.preExistingCrashFiles = m_preExistingCrashFiles;
    run.crashTriggers = m_crashTriggers;
    if (run.timedOut && !run.crashTriggers.contains(QStringLiteral("timed_out"))) {
        run.crashTriggers.append(QStringLiteral("timed_out"));
    }
    run.stoppedAfterSettle = m_settled;
    run.startupPhase = phase;
    run.durationMs = m_runStartMs > 0
                         ? QDateTime::currentMSecsSinceEpoch() - m_runStartMs
                         : 0;
    run.detail = detail.isEmpty() ? m_detail : detail;
    run.logRefs = {m_launchId + QStringLiteral("/latest.log"),
                   m_launchId + QStringLiteral(".log")};
    // 把日志尾直接摆进结果里（已脱敏）：模型不必再去猜工作区路径。
    {
        auto readTailText = [](const QString &path) {
            QFile file(path);
            if (!file.open(QIODevice::ReadOnly)) return QString();
            file.seek(qMax<qint64>(0, file.size() - kLaunchLogReadLimit));
            return QString::fromUtf8(file.readAll());
        };
        const QString capturedPath =
            m_store.logsDir(m_workspaceId) + QLatin1Char('/') + m_launchId + QStringLiteral(".log");
        const QString mergedRaw =
            mergeTestLaunchLog(readTailText(capturedPath), readTailText(m_logPath));
        const AgentDiagnosticProjection::LaunchFailureFindings failure =
            AgentDiagnosticProjection::launchFailureFindings(mergedRaw);
        run.failureSummary = failure.summary;
        run.failureSignals = failure.failureSignals;
        run.nonFatalSignals = failure.nonFatalSignals;
        const QString text = AgentDiagnosticProjection::scrubLogText(mergedRaw);
        const QStringList lines = text.split(QChar(10));
        const int tailStart = qMax(0, int(lines.size()) - kLaunchLogTailLines);
        QString logTail = lines.mid(tailStart).join(QChar(10));
        // 失败原因往往在日志前半段（异常行 + 头 7 行），别让最后 60 行把它盖掉：
        // 在尾部之外时保留失败行前最多 4000 字符的上下文。
        if (tailStart > 0 && !failure.failureSignals.isEmpty()) {
            int anchorLine = -1;
            for (const QJsonValue &value : failure.failureSignals) {
                const QString excerpt = value.toObject()
                                            .value(QStringLiteral("excerpt"))
                                            .toString()
                                            .section(QLatin1Char('\n'), 0, 0)
                                            .trimmed();
                if (excerpt.size() < 12) continue;
                const QString needle = excerpt.left(80);
                for (int i = 0; i < tailStart; ++i) {
                    if (lines.at(i).contains(needle)) {
                        anchorLine = i;
                        break;
                    }
                }
                if (anchorLine >= 0) break;
            }
            if (anchorLine < 0) {
                for (int i = 0; i < tailStart; ++i) {
                    if (lines.at(i).contains(QStringLiteral("Invalid paths argument"))) {
                        anchorLine = i;
                        break;
                    }
                }
            }
            if (anchorLine >= 0) {
                int endPos = 0;
                for (int i = 0; i <= anchorLine && i < lines.size(); ++i) {
                    endPos += int(lines.at(i).size()) + 1;
                }
                endPos = qMin(endPos, int(text.size()));
                const int startPos = qMax(0, endPos - kLaunchFailureContextChars);
                const QString context = text.mid(startPos, endPos - startPos).trimmed();
                if (!context.isEmpty()) {
                    logTail = context + QStringLiteral("\n...\n") + logTail;
                }
            }
        }
        run.logTail = logTail;
        if (!m_sessionId.isEmpty() && !text.isEmpty()) {
            AgentArtifactStore artifacts;
            QString artifactId;
            QString artifactProblem;
            if (artifacts.putModelReadable(m_sessionId, text, &artifactId, &artifactProblem)) {
                run.logArtifactId = artifactId;
            }
        }
    }
    m_runs.append(run);

    stopProcess([this, cancelFlag = m_cancelFlag] {
        if (cancelFlag->load()) return;
        if (m_runs.size() >= m_options.repeat) {
            finishAll(QString());
            return;
        }
        QTimer::singleShot(250, this, [this, cancelFlag] {
            if (cancelFlag->load()) return;
            m_launchId = newLaunchId();
            beginRun();
        });
    });
}

void AgentTestLaunchRunner::finishAll(const QString &problem) {
    if (!m_active) return;
    if (m_starting) {
        QTimer::singleShot(0, this, [this, problem, cancelFlag = m_cancelFlag] {
            if (!cancelFlag->load()) finishAll(problem);
        });
        return;
    }
    AgentTestLaunchSummary summary;
    summary.launchId = m_launchId;
    summary.workspaceId = m_workspaceId;
    summary.workspaceKept = true;
    summary.runs = m_runs;
    summary.problem = problem;
    summary.testAccountMode = QStringLiteral("offline_dummy");
    summary.ok = problem.isEmpty() && !m_runs.isEmpty();
    for (const AgentTestLaunchRunResult &run : m_runs) {
        // 里程碑达成 + 无本次新增崩溃 + 未超时 + 退出码 0 或由我们正常停机。
        // 旧 `hs_err` / 崩溃报告已由基线排除（checkCrashReports），不会再把跑通的一轮判成崩溃。
        const bool cleanStop = run.exitCode == 0 || run.stoppedAfterSettle;
        const bool runOk = m_options.expectCrash
                               ? (run.crashed && !run.timedOut)
                               : (run.milestoneReached && !run.crashed && !run.timedOut &&
                                  cleanStop);
        if (!runOk) summary.ok = false;
    }
    m_store.updateStatus(m_workspaceId, summary.ok ? QStringLiteral("done")
                                                   : QStringLiteral("failed"));
    // 临时工作区（这次调用自己建的、没给 workspaceId）用完即删：只删物理目录，登记与
    // `logsDir` 下的运行日志留着，模型还能凭 `logArtifactId` / `logRefs` 读那一次启动的日志。
    // 有事务绑定的工作区、或显式 keepWorkspace 时照旧留着。
    if (m_ephemeral && !m_options.keepWorkspace && !m_workspaceId.isEmpty()) {
        QString cleanupProblem;
        if (m_store.removeWorkspaceTree(m_workspaceId, &cleanupProblem)) {
            summary.workspaceKept = false;
            m_store.updateStatus(m_workspaceId, QStringLiteral("cleaned"), nullptr);
        }
    }
    m_active = false;
    const AgentLaunchHost::Completion done = m_done;
    m_done = {};
    if (done) done(summary);
}

bool AgentTestLaunchRunner::start(const QString &instanceId, const QString &workspaceId,
                                  const AgentTestLaunchOptions &options,
                                  const AgentLaunchHost::Completion &done, QString *problem) {
    if (m_active) {
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentTestLaunchRunner", "已有一个测试启动在运行。");
        return false;
    }
    if (m_owner == nullptr) {
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentTestLaunchRunner", "主窗口未接入。");
        return false;
    }
    // 隔离工作区的试启动使用独立的离线身份，也遵循离线账号的地区规则。
    if (const QString restriction = AccountStore::offlineRestriction(); !restriction.isEmpty()) {
        if (problem != nullptr) *problem = restriction;
        return false;
    }
    if (instanceId.isEmpty() || !QDir(AppPaths::versionDir(instanceId)).exists()) {
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentTestLaunchRunner", "实例目录不存在。");
        return false;
    }
    if (m_owner->m_launcherManager->isVersionRunning(instanceId)) {
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentTestLaunchRunner", "该实例正在运行，无法同时进行测试启动。");
        return false;
    }

    m_active = true;
    m_starting = true;
    const auto startingGuard = qScopeGuard([this] { m_starting = false; });
    m_runs.clear();
    m_instanceId = instanceId;
    m_workspaceId.clear();
    m_options = options;
    m_sessionId = options.sessionId;
    m_done = done;
    m_launchId = newLaunchId();
    m_cancelFlag = std::make_shared<std::atomic_bool>(false);

    m_versionJson = m_owner->m_versionManager->runtimeVersionJson(instanceId);
    if (m_versionJson.isEmpty()) {
        finishAll(QCoreApplication::translate("AgentTestLaunchRunner", "无法读取实例的 version.json。"));
        return true;
    }
    const JavaSettingsOverride override = m_owner->javaOverrideForLaunch(instanceId);
    // 事务里暂存的设置（`settings.set` 提交前只记 {old,new}，不改全局）要在这次验证里生效：
    // 不盖的话验证仍拿旧的内存 / JVM 参数 / Java 路径启动，把本来有效的修复判成没修好。
    // 盖在全局那一层再走与真启动相同的合成与内存重算，验证结果才等于提交后真启动的那一套。
    EffectiveJavaSettings globalJava = m_owner->m_javaSettings->effective();
    bool allowAutoSelect = m_owner->m_javaSettings->autoSelectJava();
    if (!workspaceId.isEmpty()) {
        AgentRepairTransactionStore transactions;
        AgentRepairTransactionRecord transaction;
        if (transactions.loadByWorkspace(workspaceId, &transaction, nullptr) &&
            transaction.active()) {
            applyStagedJavaSettings(transaction.settings, &globalJava, &allowAutoSelect);
        }
    }
    globalJava.autoJava = allowAutoSelect;
    m_javaSettings = resolveJavaSettings(globalJava, override);
    allowAutoSelect = m_javaSettings.autoJava;
    m_owner->resolveMemoryForLaunch(instanceId, m_javaSettings, override);
    const auto conflict = JvmMemoryArgs::conflictReason(m_javaSettings.xms, m_javaSettings.xmx);
    if (!conflict.isEmpty()) {
        finishAll(conflict);
        return true;
    }
    m_versionJvmArgs = m_owner->m_versionManager->versionJvmArgs(instanceId);
    if (unsafeJvmArgs()) {
        finishAll(QCoreApplication::translate("AgentTestLaunchRunner", "实例的 JVM 参数包含能加载本地代码的选项（-javaagent/-agentlib 等），"
                                 "测试启动拒绝执行。"));
        return true;
    }

    m_ephemeral = workspaceId.isEmpty();
    if (m_ephemeral) {
        m_workspaceId = AgentWorkspaceStore::newId();
        m_versionId = AgentWorkspaceStore::newVersionId(m_workspaceId);
        AgentWorkspaceRecord record;
        record.id = m_workspaceId;
        record.sourceInstanceId = instanceId;
        record.sessionId = m_sessionId;
        record.versionId = m_versionId;
        record.rootPath = m_store.workspaceRoot(m_workspaceId);
        record.status = QStringLiteral("copying");
        QString storeProblem;
        if (!m_store.create(record, &storeProblem)) {
            finishAll(storeProblem);
            return true;
        }
        m_workspaceRoot = record.rootPath;
    } else {
        AgentWorkspaceRecord record;
        QString storeProblem;
        if (!m_store.load(workspaceId, &record, &storeProblem) ||
            record.sourceInstanceId != instanceId) {
            finishAll(storeProblem.isEmpty() ? QCoreApplication::translate("AgentTestLaunchRunner", "工作区与当前实例不匹配。")
                                             : storeProblem);
            return true;
        }
        m_workspaceId = workspaceId;
        m_versionId = record.versionId;
        m_workspaceRoot = record.rootPath;
    }

    m_sourceDir = AppPaths::versionDir(instanceId);
    m_sourceJar = InstanceFiles::jarPath(instanceId);
    m_gameRoot = AppPaths::minecraftDir();
    m_librariesDir = AppPaths::libraryDir();
    m_assetsDir = AppPaths::assetsDir();
    const QJsonObject versionJson = m_versionJson;
    const QString sourceDir = m_sourceDir;
    const QString sourceInstance = instanceId;
    const QString workspaceRoot = m_workspaceRoot;
    const QString versionId = m_versionId;
    const bool copyNeeded = m_ephemeral;
    m_requiredJavaMajor = MainWindow::requiredJavaMajor(instanceId, versionJson);
    const int javaMajor = m_requiredJavaMajor;
    const QString component = versionJson.value(QStringLiteral("javaVersion"))
                                  .toObject()
                                  .value(QStringLiteral("component"))
                                  .toString();
    VersionManager *versions = m_owner->m_versionManager;
    GlobalJavaSettings *javaStore = m_owner->m_javaSettings;
    const EffectiveJavaSettings initialJava = m_javaSettings;
    const std::shared_ptr<std::atomic_bool> cancelFlag = m_cancelFlag;

    auto *watcher = new QFutureWatcher<Prepared>(this);
    m_prepareWatchers.append(watcher);
    connect(watcher, &QFutureWatcher<Prepared>::finished, this, [this, watcher, cancelFlag] {
        m_prepareWatchers.removeOne(watcher);
        watcher->deleteLater();
        if (!cancelFlag->load()) onPrepared(watcher->result());
    });
    watcher->setFuture(QtConcurrent::run([=] {
        Prepared prepared;
        prepared.java = initialJava;
        if (cancelFlag->load()) return prepared;
        QString prepareProblem;
        if (copyNeeded) {
            qint64 sourceBytes = 0;
            QDirIterator it(sourceDir, QDir::Files | QDir::Hidden | QDir::System,
                            QDirIterator::Subdirectories);
            while (it.hasNext()) {
                it.next();
                sourceBytes += it.fileInfo().size();
                if (sourceBytes > kWorkspaceLimitBytes) break;
            }
            if (sourceBytes > kWorkspaceLimitBytes) {
                prepared.problem = QCoreApplication::translate("AgentTestLaunchRunner", "实例超过 16 GB 工作区上限，改用只读诊断。");
                return prepared;
            }
            const QStorageInfo storage(workspaceRoot);
            if (storage.isValid() && storage.bytesAvailable() <
                                          sourceBytes + kWorkspaceHeadroomBytes) {
                prepared.problem = QCoreApplication::translate("AgentTestLaunchRunner", "工作区所在磁盘空间不足。");
                return prepared;
            }
            if (!versions->copyInstanceFrom(sourceDir, sourceInstance, workspaceRoot, versionId,
                                            &prepareProblem)) {
                prepared.problem = prepareProblem;
                return prepared;
            }
            // 播种进来的旧日志与崩溃报告不属于本次运行：先清掉，崩溃判据与日志读取都只认本次。
            AgentWorkspaceSeed::pruneRuntimeNoise(
                workspaceRoot + QStringLiteral("/versions/") + versionId);
        }
        if (!QDir(workspaceRoot + QStringLiteral("/versions/") + versionId).exists()) {
            prepared.problem = QCoreApplication::translate("AgentTestLaunchRunner", "未能创建工作区实例目录。");
            return prepared;
        }
        if (cancelFlag->load()) return prepared;
        QString javaProblem;
        if (!javaStore->ensureJavaForVersion(prepared.java, javaMajor, component, allowAutoSelect,
                                             &javaProblem, false, false, {}, cancelFlag.get())) {
            prepared.problem = javaProblem.isEmpty() ? QCoreApplication::translate("AgentTestLaunchRunner", "找不到可用的 Java。")
                                                     : javaProblem;
            return prepared;
        }
        if (cancelFlag->load()) return prepared;
        prepared.ok = true;
        return prepared;
    }));
    return true;
}

void AgentTestLaunchRunner::onPrepared(const Prepared &prepared) {
    if (!m_active) return;
    if (!prepared.ok) {
        m_store.updateStatus(m_workspaceId, QStringLiteral("failed"));
        finishAll(prepared.problem);
        return;
    }
    m_javaSettings = prepared.java;
    m_store.updateStatus(m_workspaceId, QStringLiteral("ready"));

    LaunchRoots roots;
    roots.gameRoot = m_gameRoot;
    roots.versionDir = workspaceVersionDir();
    roots.librariesDir = m_librariesDir;
    roots.assetsDir = m_assetsDir;
    roots.nativesDir = roots.versionDir + QStringLiteral("/natives");
    roots.jarPath = m_sourceJar;
    roots.siblingJarDir = roots.versionDir;

    QuickPlay::Target quickPlay;
    if (!m_options.quickPlayWorld.isEmpty()) {
        const QString worldDir =
            roots.versionDir + QStringLiteral("/saves/") + m_options.quickPlayWorld;
        if (!QDir(worldDir).exists()) {
            finishAll(QCoreApplication::translate("AgentTestLaunchRunner", "工作区中没有世界 %1。").arg(m_options.quickPlayWorld));
            return;
        }
        if (!QuickPlay::supports(m_versionJson, QuickPlay::Kind::Singleplayer)) {
            finishAll(QCoreApplication::translate("AgentTestLaunchRunner", "该版本不支持 --quickPlaySingleplayer。"));
            return;
        }
        quickPlay.kind = QuickPlay::Kind::Singleplayer;
        quickPlay.value = m_options.quickPlayWorld;
    }

    GameWindowSettings window = m_owner->m_settings->gameWindowSettings();
    window = resolveGameWindow(
        window, gameWindowOverrideFromJson(
                    m_owner->m_versionManager->versionMeta(m_instanceId)));
    ScreenWorkArea screen;
    if (const QScreen *primary = QGuiApplication::primaryScreen()) {
        const QRect available = primary->availableGeometry();
        screen.width = available.width();
        screen.height = available.height();
    }
    m_args = m_owner->m_launcherManager->generateJvmArguments(
        QStringLiteral("0"), m_instanceId, assetIndexFor(m_versionJson), m_versionJson,
        m_javaSettings, true, m_requiredJavaMajor, m_versionJvmArgs,
        QStringLiteral("WTFML-Test"), QString(), window, screen, quickPlay, &roots);
    if (m_args.isEmpty()) {
        finishAll(QCoreApplication::translate("AgentTestLaunchRunner", "未能生成启动参数。"));
        return;
    }
    m_store.updateStatus(m_workspaceId, QStringLiteral("running"));
    m_launchId = newLaunchId();
    beginRun();
}

void AgentTestLaunchRunner::cancel() {
    if (!m_active) return;
    m_active = false;
    if (m_cancelFlag) m_cancelFlag->store(true);
    if (m_pollTimer) m_pollTimer->stop();
    if (m_timeoutTimer) m_timeoutTimer->stop();
    if (m_startTimer) m_startTimer->stop();
    stopProcess();
    if (!m_workspaceId.isEmpty()) {
        m_store.updateStatus(m_workspaceId, QStringLiteral("cancelled"));
    }
    m_done = {};
}
