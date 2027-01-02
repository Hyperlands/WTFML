/**
 * @file AgentPerfToolEngine.hpp
 * @brief `perf.sample`：对会话锁定实例**正在运行**的游戏进程连续取样（只读）。
 *
 * 取样本身在 `AgentPerfSampler`（进程句柄 + PDH）；这一层只管参数、宿主（哪个进程）、
 * 定时取样、取消与把结果交给模型。异步：调用当场回 `Pending`，结果经 sink 回来，
 * 采样期间不占主线程（每拍只是几次系统调用）。
 *
 * 同一时间只采一次：上一发没结束时再来一发回 `transaction_conflict`。
 */

#pragma once

#include "AgentLauncherHost.hpp"
#include "AgentPerfSampler.hpp"
#include "AgentTool.hpp"

#include <QElapsedTimer>
#include <QTimer>

#include <functional>
#include <memory>

class AgentPerfToolEngine : public AgentToolEngine {
public:
    using ContextProvider = std::function<AgentToolContext(QString *problem)>;
    using ProbeFactory = std::function<std::unique_ptr<AgentPerfProbe>(
        qint64 processId, QString *problem, QString *errorCode)>;

    static constexpr int kDefaultSeconds = 10;
    static constexpr int kMaxSeconds = 60;
    static constexpr int kIntervalMs = 500;

    explicit AgentPerfToolEngine(AgentLauncherHost *host, ContextProvider provider);
    ~AgentPerfToolEngine() override;

    static QList<AgentToolSpec> specs();
    static bool isPerfTool(const QString &internalName);

    QJsonArray schemas() const override;
    AgentToolResult invoke(const Agent::ToolCall &call) override;
    AgentToolResult resolveApproval(const QString &approvalId, bool approved) override;
    void cancelPending() override;
    bool handles(const QString &internalName) const override;
    void setCompletionSink(AgentToolSink sink) override { m_sink = std::move(sink); }
    /// 单槽：有一发在采时不让同批的其它只读调用与它并发。
    bool allowsConcurrentRead(const Agent::ToolCall &call) const override;

    void setHost(AgentLauncherHost *host) { m_host = host; }
    /// 测试用：换掉真采样（默认 `openAgentPerfProbe`）。
    void setProbeFactoryForTest(ProbeFactory factory) { m_factory = std::move(factory); }

private:
    struct Run {
        Agent::ToolCall call;
        QString instanceName;
        int seconds = kDefaultSeconds;
        QElapsedTimer clock;
        std::unique_ptr<AgentPerfProbe> probe;
        QList<AgentPerfPoint> points;
    };

    static AgentToolSpec specFor(const QString &internalName);
    void tick();
    /// 收尾并交回结果。@p cancelled 为真按取消交回；@p problem 非空按采样中断交回。
    void finish(bool cancelled, const QString &problem = QString());
    AgentToolResult errorResult(Agent::ErrorKind kind, const QString &message,
                                const QString &errorCode = QString()) const;

    AgentLauncherHost *m_host = nullptr;
    ContextProvider m_provider;
    ProbeFactory m_factory;
    std::unique_ptr<Run> m_run;
    std::unique_ptr<QTimer> m_timer;
    AgentToolSink m_sink;
};
