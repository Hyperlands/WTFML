/**
 * @file AgentPerfToolEngine.cpp
 * @brief `perf.sample` 的规格、取样循环与结果（见 .hpp）。
 */

#include "AgentPerfToolEngine.hpp"

#include "AgentDiagnosticProjection.hpp"

#include <QCoreApplication>
#include <QDateTime>
#include <QJsonArray>
#include <QJsonObject>

#include <utility>

namespace {

QJsonObject objectSchema(const QStringList &required, const QJsonObject &properties) {
    return QJsonObject{{QStringLiteral("type"), QStringLiteral("object")},
                       {QStringLiteral("required"), QJsonArray::fromStringList(required)},
                       {QStringLiteral("properties"), properties},
                       {QStringLiteral("additionalProperties"), false}};
}

QJsonObject secondsField() {
    return QJsonObject{
        {QStringLiteral("type"), QStringLiteral("integer")},
        {QStringLiteral("minimum"), 1},
        {QStringLiteral("maximum"), AgentPerfToolEngine::kMaxSeconds},
        {QStringLiteral("description"), QStringLiteral("Sampling window in seconds (default 10).")}};
}

/// 摘要里那个数（平均/峰值）取不到时给模型一个「—」，别让整句因为一个空值塌掉。
QString percentText(const QJsonObject &stat, const QString &key) {
    if (!stat.contains(key)) return QStringLiteral("—");
    return QString::number(stat.value(key).toDouble(), 'f', 1) + QStringLiteral("%");
}

QString gigabytesText(qint64 bytes) {
    if (bytes <= 0) return QStringLiteral("—");
    return QString::number(double(bytes) / (1024.0 * 1024.0 * 1024.0), 'f', 2) +
           QStringLiteral(" GB");
}

}  // namespace

AgentPerfToolEngine::AgentPerfToolEngine(AgentLauncherHost *host, ContextProvider provider)
    : m_host(host), m_provider(std::move(provider)) {
    m_timer = std::make_unique<QTimer>();
    m_timer->setInterval(kIntervalMs);
    // 上下文挂在定时器上：定时器随引擎销毁时这条连接一起断，不会回调到已销毁的引擎。
    QObject::connect(m_timer.get(), &QTimer::timeout, m_timer.get(), [this] { tick(); });
}

AgentPerfToolEngine::~AgentPerfToolEngine() {
    m_timer.reset();
    m_run.reset();
}

QList<AgentToolSpec> AgentPerfToolEngine::specs() {
    return {AgentToolSpec{
        QStringLiteral("perf.sample"),
        QCoreApplication::translate("AgentPerfToolEngine", "采样游戏进程"),
        QStringLiteral("对会话锁定实例正在运行的游戏进程连续取样（默认 10 秒，最多 60 秒）："  // i18n-ignore
                       "处理器占用（按全部逻辑核归一）、显卡利用率（这个进程各引擎的最大值）、"  // i18n-ignore
                       "工作集与私有内存，另有按秒的平均序列。游戏没在运行回 not_found；"  // i18n-ignore
                       "同一时间只采一次。读不到显卡计数时 gpu.supported 为 false，"  // i18n-ignore
                       "处理器与内存照旧给。它量不出帧数：帧数要玩家在游戏里读。"),  // i18n-ignore
        AgentRisk::ReadOnly,
        objectSchema({}, {{QStringLiteral("seconds"), secondsField()}})}};
}

AgentToolSpec AgentPerfToolEngine::specFor(const QString &internalName) {
    for (const AgentToolSpec &item : specs()) {
        if (item.name == internalName) return item;
    }
    return {};
}

bool AgentPerfToolEngine::isPerfTool(const QString &internalName) {
    return !specFor(internalName).name.isEmpty();
}

QJsonArray AgentPerfToolEngine::schemas() const {
    QJsonArray result;
    for (const AgentToolSpec &item : specs()) {
        result.append(QJsonObject{
            {QStringLiteral("type"), QStringLiteral("function")},
            {QStringLiteral("function"),
             QJsonObject{{QStringLiteral("name"), AgentToolRegistry::wireName(item.name)},
                         {QStringLiteral("description"), item.description},
                         {QStringLiteral("parameters"), item.schema}}}});
    }
    return result;
}

bool AgentPerfToolEngine::handles(const QString &internalName) const {
    return isPerfTool(internalName);
}

bool AgentPerfToolEngine::allowsConcurrentRead(const Agent::ToolCall &) const {
    return m_run == nullptr;
}

AgentToolResult AgentPerfToolEngine::errorResult(Agent::ErrorKind kind, const QString &message,
                                                const QString &errorCode) const {
    AgentToolResult result;
    result.status = AgentToolResult::Status::Error;
    result.summary = message;
    result.error.kind = kind;
    result.error.message = message;
    if (!errorCode.isEmpty()) result.data.insert(QStringLiteral("errorCode"), errorCode);
    return result;
}

AgentToolResult AgentPerfToolEngine::resolveApproval(const QString &approvalId, bool approved) {
    Q_UNUSED(approvalId);
    Q_UNUSED(approved);
    // 只读工具从不弹确认：走到这里说明那张卡早就不是这一层的了。
    return errorResult(Agent::ErrorKind::ToolError,
                       QCoreApplication::translate("AgentPerfToolEngine", "审批请求已失效。"),
                       QStringLiteral("unsupported_operation"));
}

void AgentPerfToolEngine::cancelPending() { finish(true); }

AgentToolResult AgentPerfToolEngine::invoke(const Agent::ToolCall &call) {
    const QString internal = AgentToolRegistry::internalName(call.name);
    const AgentToolSpec spec = specFor(internal);
    if (spec.name.isEmpty()) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentPerfToolEngine", "未知工具。"),
                           QStringLiteral("unsupported_operation"));
    }
    const QJsonObject arguments =
        AgentToolRegistry::stripNullOptionals(spec.schema, call.arguments);
    QString problem;
    if (!AgentToolRegistry::validateArguments(spec, arguments, &problem)) {
        return errorResult(Agent::ErrorKind::ToolError, problem,
                           QStringLiteral("invalid_arguments"));
    }
    if (m_run != nullptr) {
        return errorResult(
            Agent::ErrorKind::ToolError,
            QCoreApplication::translate("AgentPerfToolEngine",
                                        "上一次采样还没结束，等它的结果回来再采。"),
            QStringLiteral("transaction_conflict"));
    }
    if (m_host == nullptr) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentPerfToolEngine",
                                                       "性能采样的宿主未接入。"),
                           QStringLiteral("unsupported_operation"));
    }
    QString contextProblem;
    const AgentToolContext context =
        m_provider != nullptr ? m_provider(&contextProblem) : AgentToolContext{};
    if (context.instanceId.isEmpty()) {
        return errorResult(
            Agent::ErrorKind::ToolError,
            contextProblem.isEmpty()
                ? QCoreApplication::translate("AgentPerfToolEngine", "会话尚未锁定实例。")
                : contextProblem,
            QStringLiteral("missing_required_context"));
    }
    qint64 processId = 0;
    QString hostProblem;
    if (!m_host->runningGameProcess(context.instanceId, &processId, &hostProblem)) {
        return errorResult(
            Agent::ErrorKind::ToolError,
            hostProblem.isEmpty()
                ? QCoreApplication::translate("AgentPerfToolEngine",
                                              "这个实例现在没有正在运行的游戏进程；先启动游戏再采样。")
                : hostProblem,
            QStringLiteral("not_found"));
    }

    const int seconds = qBound(1, arguments.value(QStringLiteral("seconds")).toInt(kDefaultSeconds),
                               kMaxSeconds);
    QString openProblem;
    QString errorCode;
    std::unique_ptr<AgentPerfProbe> probe =
        m_factory ? m_factory(processId, &openProblem, &errorCode)
                  : openAgentPerfProbe(processId, &openProblem, &errorCode);
    if (probe == nullptr) {
        return errorResult(Agent::ErrorKind::ToolError,
                           openProblem.isEmpty()
                               ? QCoreApplication::translate("AgentPerfToolEngine",
                                                             "打不开采样会话。")
                               : openProblem,
                           errorCode.isEmpty() ? QStringLiteral("unknown") : errorCode);
    }

    auto run = std::make_unique<Run>();
    run->call = call;
    run->instanceName = context.instanceName;
    run->seconds = seconds;
    run->probe = std::move(probe);
    run->clock.start();
    m_run = std::move(run);
    m_timer->start();

    AgentToolResult pending;
    pending.status = AgentToolResult::Status::Pending;
    pending.summary = QCoreApplication::translate("AgentPerfToolEngine", "正在采样游戏进程…");
    return pending;
}

void AgentPerfToolEngine::tick() {
    if (m_run == nullptr) {
        m_timer->stop();
        return;
    }
    AgentPerfPoint point;
    QString problem;
    if (!m_run->probe->sample(&point, &problem)) {
        finish(false, problem.isEmpty()
                          ? QCoreApplication::translate("AgentPerfToolEngine", "采样中断。")
                          : problem);
        return;
    }
    point.elapsedMs = int(m_run->clock.elapsed());
    m_run->points.append(point);
    if (point.elapsedMs >= m_run->seconds * 1000) finish(false);
}

void AgentPerfToolEngine::finish(bool cancelled, const QString &problem) {
    if (m_run == nullptr) return;
    m_timer->stop();
    std::unique_ptr<Run> run = std::move(m_run);

    AgentToolResult result;
    if (cancelled) {
        result = errorResult(Agent::ErrorKind::Cancelled,
                             QCoreApplication::translate("AgentPerfToolEngine", "本次采样已取消。"));
    } else if (!problem.isEmpty()) {
        result = errorResult(Agent::ErrorKind::ToolError, problem, QStringLiteral("unknown"));
        result.data.insert(QStringLiteral("samplesCollected"), int(run->points.size()));
    } else {
        QJsonObject data = summarizeAgentPerfPoints(run->points, run->probe->gpuSupported(),
                                                   run->probe->logicalCores());
        data.insert(QStringLiteral("instance"), run->instanceName);
        data.insert(QStringLiteral("seconds"), run->seconds);
        data.insert(QStringLiteral("intervalMs"), kIntervalMs);
        data.insert(QStringLiteral("note"),
                    QStringLiteral("cpu is normalised over all logical cores; gpu is the highest "
                                   "engine utilisation of this process (engines are not summed)."));

        const QJsonObject cpu = data.value(QStringLiteral("cpu")).toObject();
        const QJsonObject gpu = data.value(QStringLiteral("gpu")).toObject();
        const QJsonObject memory = data.value(QStringLiteral("memory")).toObject();
        const QString gpuText =
            gpu.value(QStringLiteral("supported")).toBool()
                ? QCoreApplication::translate("AgentPerfToolEngine", "显卡平均 %1（峰值 %2）")
                      .arg(percentText(gpu, QStringLiteral("avgPercent")),
                           percentText(gpu, QStringLiteral("maxPercent")))
                : QCoreApplication::translate("AgentPerfToolEngine", "显卡计数读不到");
        const QString summary =
            QCoreApplication::translate("AgentPerfToolEngine",
                                        "采样 %1 秒：处理器平均 %2（峰值 %3），%4，工作集峰值 %5")
                .arg(run->seconds)
                .arg(percentText(cpu, QStringLiteral("avgPercent")),
                     percentText(cpu, QStringLiteral("maxPercent")), gpuText,
                     gigabytesText(memory.value(QStringLiteral("workingSetMaxBytes")).toInteger()));

        AgentDiagnosticProjection::Evidence evidence;
        evidence.id = QStringLiteral("E1");
        evidence.kind = QStringLiteral("diagnostic");
        evidence.source = QStringLiteral("perf.sample");
        evidence.capturedAt = QDateTime::currentDateTimeUtc().toString(Qt::ISODate);
        evidence.excerpt = summary;
        data.insert(QStringLiteral("evidence"), QJsonArray{evidence.toJson()});
        data.insert(QStringLiteral("evidenceIds"), QJsonArray{evidence.id});

        result.status = AgentToolResult::Status::Ok;
        result.summary = summary;
        result.data = data;
    }
    if (m_sink) m_sink(run->call, result);
}
