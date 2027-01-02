/**
 * @file AgentJfrToolEngine.hpp
 * @brief `perf.jfr`：对正在运行的游戏进程录一段 JFR，数清这段时间抛了多少异常、都是谁抛的。
 *
 * 做法固定四步（`jcmd` 启录 → 等 N 秒 → `jcmd` 导出 → `jcmd` 停录），再由 `jfr print --json`
 * 只把 `jdk.JavaExceptionThrow` 事件打成 JSON，本地按「异常类」与「抛出的那一帧」两份计数。
 * 启动器不解析 `.jfr` 二进制，也不把录制文件留在盘上：分析完就删。
 *
 * 风险档是 `Command`：每次调用都要审批（底线清单，三档都一样），并且只在设置里打开
 * 「允许诊断命令」时才下发。进程号、临时文件路径与命令行都不进模型输出。
 */

#pragma once

#include "AgentLauncherHost.hpp"
#include "AgentTool.hpp"

#include <QByteArray>
#include <QJsonObject>
#include <QObject>
#include <QString>
#include <QStringList>

#include <functional>
#include <memory>

class QProcess;
class QTimer;

class AgentJfrToolEngine : public QObject, public AgentToolEngine {
    Q_OBJECT

public:
    using ContextProvider = std::function<AgentToolContext(QString *problem)>;
    /// 跑一条命令；`done(ok, exitCode, output)` 只调一次。测试用假的换掉真进程。
    using Runner = std::function<void(const QString &program, const QStringList &arguments,
                                      int timeoutMs,
                                      const std::function<void(bool, int, const QByteArray &)> &done)>;
    /// 等一段时间再回调（主线程定时器）。测试用假的换掉。
    using Waiter = std::function<void(int ms, const std::function<void()> &done)>;

    static constexpr int kDefaultSeconds = 10;
    static constexpr int kMaxSeconds = 60;
    /// `jfr print` 的输出上限：超了就掐掉并如实标 `truncated`（异常风暴时 JSON 会很大）。
    static constexpr int kMaxOutputBytes = 32 * 1024 * 1024;
    /// 两份计数各给前这么多条。
    static constexpr int kTopEntries = 20;
    static constexpr int kStartTimeoutMs = 20000;
    static constexpr int kDumpTimeoutMs = 30000;
    static constexpr int kStopTimeoutMs = 20000;
    static constexpr int kPrintTimeoutMs = 120000;

    explicit AgentJfrToolEngine(AgentLauncherHost *host, ContextProvider provider,
                                QObject *parent = nullptr);
    ~AgentJfrToolEngine() override;

    static QList<AgentToolSpec> specs();
    static bool isJfrTool(const QString &internalName);
    /// 纯函数：把一份 `jfr print --json` 的输出压成给模型的那份摘要。解析不了回空对象。
    static QJsonObject summarize(const QByteArray &json, int seconds, bool truncated);

    QJsonArray schemas() const override;
    AgentToolResult invoke(const Agent::ToolCall &call) override;
    AgentToolResult resolveApproval(const QString &approvalId, bool approved) override;
    void cancelPending() override;
    bool handles(const QString &internalName) const override;
    void setCompletionSink(AgentToolSink sink) override { m_sink = std::move(sink); }
    /// 单槽：录制期间不与同批的其它调用并发。
    bool allowsConcurrentRead(const Agent::ToolCall &) const override { return false; }

    void setHost(AgentLauncherHost *host) { m_host = host; }
    void setRunnerForTest(Runner runner) { m_runner = std::move(runner); }
    void setWaiterForTest(Waiter waiter) { m_waiter = std::move(waiter); }

private:
    enum class Step { Start, Wait, Dump, Stop, Print };

    struct Run {
        Agent::ToolCall call;
        QString instanceName;
        qint64 processId = 0;
        int seconds = kDefaultSeconds;
        QString jcmd;
        QString jfr;
        QString file;
        Step step = Step::Start;
        bool cancelled = false;
    };

    struct Approval {
        Agent::ToolCall call;
        AgentToolContext context;
        QString instanceName;
        qint64 processId = 0;
        int seconds = kDefaultSeconds;
        QString jcmd;
        QString jfr;
        QString file;
    };

    void begin(std::unique_ptr<Run> run);
    void runStep();
    void onStepDone(bool ok, int exitCode, const QByteArray &output, bool truncated);
    void finish(const AgentToolResult &result);
    void cleanup();
    void startProcess(const QString &program, const QStringList &arguments, int timeoutMs,
                      const std::function<void(bool, int, const QByteArray &, bool)> &done);
    void wait(int ms, const std::function<void()> &done);
    AgentToolResult errorResult(Agent::ErrorKind kind, const QString &message,
                                const QString &errorCode = QString()) const;
    /// 一步的命令行（给审批卡看；不进模型输出）。
    static QString commandLine(const QString &program, const QStringList &arguments);

    AgentLauncherHost *m_host = nullptr;
    ContextProvider m_provider;
    Runner m_runner;
    Waiter m_waiter;
    std::unique_ptr<Run> m_run;
    QHash<QString, Approval> m_approvals;
    QProcess *m_process = nullptr;
    QTimer *m_timer = nullptr;
    QTimer *m_waitTimer = nullptr;
    AgentToolSink m_sink;
};
