/**
 * @file AgentJfrToolEngine.cpp
 * @brief `perf.jfr` 的规格、审批、四步录制与异常计数（见 .hpp）。
 */

#include "AgentJfrToolEngine.hpp"

#include "AgentApprovalPolicy.hpp"
#include "AgentDiagnosticProjection.hpp"
#include "AgentSettings.hpp"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QProcess>
#include <QSet>
#include <QStandardPaths>
#include <QTimer>
#include <QUuid>

#include <algorithm>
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
        {QStringLiteral("maximum"), AgentJfrToolEngine::kMaxSeconds},
        {QStringLiteral("description"),
         QStringLiteral("Recording length in seconds (default 10).")}};
}

QJsonObject commandEgress() {
    return QJsonObject{
        {QStringLiteral("kind"), QStringLiteral("command")},
        {QStringLiteral("decision"), QStringLiteral("confirm")},
        {QStringLiteral("reason"),
         QCoreApplication::translate("AgentJfrToolEngine", "命令输出会发送至当前模型服务。")},
        {QStringLiteral("redactionHits"), 0}};
}

/// 异常类名：`jfr print --json` 里 `thrownClass` 是一个对象（`{"name": "java/lang/…", …}`），
/// 旧一点的输出是字符串；两种都认，换回点号写法。
QString thrownClassName(const QJsonValue &value) {
    QString name = value.isObject()
                       ? value.toObject().value(QStringLiteral("name")).toString()
                       : value.toString();
    name.replace(QLatin1Char('/'), QLatin1Char('.'));
    return name;
}

/// JFR 里的类名是 `java/lang/Throwable` 这种斜杠写法；换回点号。
bool isJdkClass(const QString &type) {
    return type.startsWith(QLatin1String("java/")) || type.startsWith(QLatin1String("javax/")) ||
           type.startsWith(QLatin1String("jdk/")) || type.startsWith(QLatin1String("sun/")) ||
           type.startsWith(QLatin1String("com/sun/"));
}

QString frameLabel(const QString &type, const QString &name, int line) {
    QString label = type;
    label.replace(QLatin1Char('/'), QLatin1Char('.'));
    if (!name.isEmpty()) {
        label += QLatin1Char('.') + name;
    }
    if (line > 0) label += QStringLiteral("(%1)").arg(line);
    return label;
}

/// 抛异常的那一帧：栈里第一个不是 JDK 的帧（异常一般在 JDK 里构造，模组的帧在后面）。
/// 全是 JDK 帧时退回最外面那一帧。
QString throwSite(const QJsonObject &stackTrace) {
    const QJsonArray frames = stackTrace.value(QStringLiteral("frames")).toArray();
    QString fallback;
    for (const QJsonValue &value : frames) {
        const QJsonObject frame = value.toObject();
        const QJsonObject method = frame.value(QStringLiteral("method")).toObject();
        const QString type =
            method.value(QStringLiteral("type")).toObject().value(QStringLiteral("name")).toString();
        const QString name = method.value(QStringLiteral("name")).toString();
        if (type.isEmpty() && name.isEmpty()) continue;
        const QString label = frameLabel(type, name, frame.value(QStringLiteral("lineNumber")).toInt());
        if (fallback.isEmpty()) fallback = label;
        if (!isJdkClass(type)) return label;
    }
    return fallback.isEmpty() ? QStringLiteral("（没有栈帧）") : fallback;  // i18n-ignore
}

/// 计数表 → 前 N 条：多的在前，同数按名字。
QJsonArray topEntries(const QHash<QString, int> &counts, int limit,
                      const QHash<QString, QSet<QString>> *classes = nullptr) {
    QList<QPair<int, QString>> rows;
    rows.reserve(counts.size());
    for (auto it = counts.constBegin(); it != counts.constEnd(); ++it) {
        rows.append({it.value(), it.key()});
    }
    std::sort(rows.begin(), rows.end(), [](const QPair<int, QString> &left,
                                           const QPair<int, QString> &right) {
        if (left.first != right.first) return left.first > right.first;
        return left.second < right.second;
    });
    QJsonArray out;
    for (int i = 0; i < rows.size() && i < limit; ++i) {
        QJsonObject row{{QStringLiteral("count"), rows.at(i).first}};
        if (classes == nullptr) {
            row.insert(QStringLiteral("class"), rows.at(i).second);
        } else {
            row.insert(QStringLiteral("site"), rows.at(i).second);
            QJsonArray names;
            const QSet<QString> set = classes->value(rows.at(i).second);
            QStringList sorted(set.constBegin(), set.constEnd());
            sorted.sort();
            for (const QString &name : sorted) names.append(name);
            row.insert(QStringLiteral("classes"), names);
        }
        out.append(row);
    }
    return out;
}

}  // namespace

AgentJfrToolEngine::AgentJfrToolEngine(AgentLauncherHost *host, ContextProvider provider,
                                       QObject *parent)
    : QObject(parent), m_host(host), m_provider(std::move(provider)) {}

AgentJfrToolEngine::~AgentJfrToolEngine() { cleanup(); }

QList<AgentToolSpec> AgentJfrToolEngine::specs() {
    return {AgentToolSpec{
        QStringLiteral("perf.jfr"),
        QCoreApplication::translate("AgentJfrToolEngine", "录制并数异常"),
        QStringLiteral("对会话锁定实例正在运行的游戏进程录一段 JFR（默认 10 秒，最多 60 秒），"  // i18n-ignore
                       "只取 jdk.JavaExceptionThrow 事件：这段时间抛了多少异常、每种异常多少次、"  // i18n-ignore
                       "是哪些代码位置抛的。用来找「处理器在白干活」的那类问题（每帧抛几千次异常）。"  // i18n-ignore
                       "需要这一趟用的 Java 带 jcmd 与 jfr（JRE 没有）；每次都要审批。"  // i18n-ignore
                       "录制文件只在临时目录放一下，分析完就删。"),  // i18n-ignore
        AgentRisk::Command,
        objectSchema({}, {{QStringLiteral("seconds"), secondsField()}})}};
}

bool AgentJfrToolEngine::isJfrTool(const QString &internalName) {
    return internalName == QStringLiteral("perf.jfr");
}

QJsonArray AgentJfrToolEngine::schemas() const {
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

bool AgentJfrToolEngine::handles(const QString &internalName) const {
    return isJfrTool(internalName);
}

AgentToolResult AgentJfrToolEngine::errorResult(Agent::ErrorKind kind, const QString &message,
                                                const QString &errorCode) const {
    AgentToolResult result;
    result.status = AgentToolResult::Status::Error;
    result.summary = message;
    result.error.kind = kind;
    result.error.message = message;
    if (!errorCode.isEmpty()) result.data.insert(QStringLiteral("errorCode"), errorCode);
    return result;
}

QString AgentJfrToolEngine::commandLine(const QString &program, const QStringList &arguments) {
    return QStringLiteral("%1 %2")
        .arg(QDir::toNativeSeparators(program), arguments.join(QLatin1Char(' ')));
}

AgentToolResult AgentJfrToolEngine::invoke(const Agent::ToolCall &call) {
    const QString internal = AgentToolRegistry::internalName(call.name);
    if (!isJfrTool(internal)) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentJfrToolEngine", "未知工具。"),
                           QStringLiteral("unsupported_operation"));
    }
    const AgentToolSpec spec = specs().constFirst();
    const QJsonObject arguments =
        AgentToolRegistry::stripNullOptionals(spec.schema, call.arguments);
    QString problem;
    if (!AgentToolRegistry::validateArguments(spec, arguments, &problem)) {
        return errorResult(Agent::ErrorKind::ToolError, problem,
                           QStringLiteral("invalid_arguments"));
    }
    if (!AgentSettings::diagnoseCommandsEnabled()) {
        return errorResult(
            Agent::ErrorKind::ToolError,
            QCoreApplication::translate("AgentJfrToolEngine",
                                        "诊断命令默认关闭，需先在智能体设置中开启「允许诊断命令」。"),
            QStringLiteral("unsupported_operation"));
    }
    if (m_run != nullptr) {
        return errorResult(
            Agent::ErrorKind::ToolError,
            QCoreApplication::translate("AgentJfrToolEngine",
                                        "上一段录制还没结束，等它的结果回来再录。"),
            QStringLiteral("transaction_conflict"));
    }
    if (m_host == nullptr) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentJfrToolEngine",
                                                       "性能录制的宿主未接入。"),
                           QStringLiteral("unsupported_operation"));
    }
    QString contextProblem;
    const AgentToolContext context =
        m_provider != nullptr ? m_provider(&contextProblem) : AgentToolContext{};
    if (context.instanceId.isEmpty()) {
        return errorResult(
            Agent::ErrorKind::ToolError,
            contextProblem.isEmpty()
                ? QCoreApplication::translate("AgentJfrToolEngine", "会话尚未锁定实例。")
                : contextProblem,
            QStringLiteral("missing_required_context"));
    }
    qint64 processId = 0;
    QString hostProblem;
    if (!m_host->runningGameProcess(context.instanceId, &processId, &hostProblem)) {
        return errorResult(
            Agent::ErrorKind::ToolError,
            hostProblem.isEmpty()
                ? QCoreApplication::translate("AgentJfrToolEngine",
                                              "这个实例现在没有正在运行的游戏进程；先启动游戏再录制。")
                : hostProblem,
            QStringLiteral("not_found"));
    }
    QString jcmd;
    QString jfr;
    if (!m_host->jfrTools(context.instanceId, &jcmd, &jfr, &hostProblem)) {
        return errorResult(
            Agent::ErrorKind::ToolError,
            hostProblem.isEmpty()
                ? QCoreApplication::translate("AgentJfrToolEngine", "找不到 jcmd 与 jfr。")
                : hostProblem,
            QStringLiteral("not_found"));
    }

    const int seconds =
        qBound(1, arguments.value(QStringLiteral("seconds")).toInt(kDefaultSeconds), kMaxSeconds);
    const QString file =
        QDir(QStandardPaths::writableLocation(QStandardPaths::TempLocation))
            .filePath(QStringLiteral("wtfml-jfr-%1.jfr")
                          .arg(QUuid::createUuid().toString(QUuid::WithoutBraces)));
    const QString pid = QString::number(processId);

    Approval approval;
    approval.call = call;
    approval.context = context;
    approval.instanceName = context.instanceName;
    approval.processId = processId;
    approval.seconds = seconds;
    approval.jcmd = jcmd;
    approval.jfr = jfr;
    approval.file = file;

    const QStringList preview{
        commandLine(jcmd, {pid, QStringLiteral("JFR.start"), QStringLiteral("name=wtfml"),
                           QStringLiteral("settings=default"), QStringLiteral("maxsize=64m")}),
        QCoreApplication::translate("AgentJfrToolEngine", "等待 %1 秒").arg(seconds),
        commandLine(jcmd, {pid, QStringLiteral("JFR.dump"), QStringLiteral("name=wtfml"),
                           QStringLiteral("filename=%1").arg(QDir::toNativeSeparators(file))}),
        commandLine(jcmd, {pid, QStringLiteral("JFR.stop"), QStringLiteral("name=wtfml")}),
        commandLine(jfr, {QStringLiteral("print"), QStringLiteral("--json"),
                          QStringLiteral("--events"), QStringLiteral("jdk.JavaExceptionThrow"),
                          QStringLiteral("--stack-depth"), QStringLiteral("12"),
                          QDir::toNativeSeparators(file)})};
    const QString approvalId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    m_approvals.insert(approvalId, approval);

    const QString summary =
        QCoreApplication::translate("AgentJfrToolEngine", "录制 %1 秒并统计抛出的异常").arg(seconds);
    QJsonObject request = AgentApprovalPolicy::request(
        call.name, QCoreApplication::translate("AgentJfrToolEngine", "录制并数异常"),
        QStringLiteral("perf.jfr"), summary, preview.join(QLatin1Char('\n')), QString(),
        QCoreApplication::translate("AgentJfrToolEngine",
                                    "只录异常事件；超时或取消会结束进程，录制文件用完即删。"),
        commandEgress());
    request.insert(QStringLiteral("approvalId"), approvalId);
    AgentToolResult result;
    result.status = AgentToolResult::Status::ApprovalRequired;
    result.summary = summary;
    result.approval = request;
    return result;
}

AgentToolResult AgentJfrToolEngine::resolveApproval(const QString &approvalId, bool approved) {
    if (!m_approvals.contains(approvalId)) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentJfrToolEngine", "审批请求已失效。"),
                           QStringLiteral("unsupported_operation"));
    }
    const Approval approval = m_approvals.take(approvalId);
    if (!approved) {
        AgentToolResult denied = errorResult(
            Agent::ErrorKind::ApprovalDenied,
            QCoreApplication::translate("AgentJfrToolEngine", "用户已拒绝执行此命令。"));
        denied.data.insert(QStringLiteral("denied"), true);
        return denied;
    }
    if (m_run != nullptr) {
        return errorResult(
            Agent::ErrorKind::ToolError,
            QCoreApplication::translate("AgentJfrToolEngine", "上一段录制还没结束。"),
            QStringLiteral("transaction_conflict"));
    }
    auto run = std::make_unique<Run>();
    run->call = approval.call;
    run->instanceName = approval.instanceName;
    run->processId = approval.processId;
    run->seconds = approval.seconds;
    run->jcmd = approval.jcmd;
    run->jfr = approval.jfr;
    run->file = approval.file;
    begin(std::move(run));

    AgentToolResult pending;
    pending.status = AgentToolResult::Status::Pending;
    pending.summary = QCoreApplication::translate("AgentJfrToolEngine", "正在录制并统计异常…");
    return pending;
}

void AgentJfrToolEngine::begin(std::unique_ptr<Run> run) {
    m_run = std::move(run);
    m_run->step = Step::Start;
    runStep();
}

void AgentJfrToolEngine::runStep() {
    if (m_run == nullptr || m_run->cancelled) return;
    Run &run = *m_run;
    const QString pid = QString::number(run.processId);
    switch (run.step) {
    case Step::Start:
        startProcess(run.jcmd,
                     {pid, QStringLiteral("JFR.start"), QStringLiteral("name=wtfml"),
                      QStringLiteral("settings=default"), QStringLiteral("maxsize=64m")},
                     kStartTimeoutMs,
                     [this](bool ok, int code, const QByteArray &out, bool truncated) {
                         onStepDone(ok, code, out, truncated);
                     });
        return;
    case Step::Wait:
        wait(run.seconds * 1000, [this] {
            if (m_run == nullptr || m_run->cancelled) return;
            m_run->step = Step::Dump;
            runStep();
        });
        return;
    case Step::Dump:
        startProcess(run.jcmd,
                     {pid, QStringLiteral("JFR.dump"), QStringLiteral("name=wtfml"),
                      QStringLiteral("filename=%1").arg(QDir::toNativeSeparators(run.file))},
                     kDumpTimeoutMs,
                     [this](bool ok, int code, const QByteArray &out, bool truncated) {
                         onStepDone(ok, code, out, truncated);
                     });
        return;
    case Step::Stop:
        startProcess(run.jcmd, {pid, QStringLiteral("JFR.stop"), QStringLiteral("name=wtfml")},
                     kStopTimeoutMs,
                     [this](bool ok, int code, const QByteArray &out, bool truncated) {
                         onStepDone(ok, code, out, truncated);
                     });
        return;
    case Step::Print:
        startProcess(run.jfr,
                     {QStringLiteral("print"), QStringLiteral("--json"), QStringLiteral("--events"),
                      QStringLiteral("jdk.JavaExceptionThrow"), QStringLiteral("--stack-depth"),
                      QStringLiteral("12"), QDir::toNativeSeparators(run.file)},
                     kPrintTimeoutMs,
                     [this](bool ok, int code, const QByteArray &out, bool truncated) {
                         onStepDone(ok, code, out, truncated);
                     });
        return;
    }
}

void AgentJfrToolEngine::onStepDone(bool ok, int exitCode, const QByteArray &output,
                                    bool truncated) {
    if (m_run == nullptr || m_run->cancelled) return;
    Run &run = *m_run;
    const bool failed = !ok || exitCode != 0;
    const QString text = QString::fromUtf8(output.left(600)).trimmed();
    const auto firstLine = [&text] {
        const int newline = text.indexOf(QLatin1Char('\n'));
        return newline < 0 ? text : text.left(newline);
    };
    switch (run.step) {
    case Step::Start:
        if (failed) {
            finish(errorResult(
                Agent::ErrorKind::ToolError,
                QCoreApplication::translate("AgentJfrToolEngine", "JFR 录制没能开始：%1")
                    .arg(firstLine().isEmpty()
                             ? QCoreApplication::translate("AgentJfrToolEngine", "jcmd 没有回话。")
                             : firstLine()),
                QStringLiteral("unknown")));
            return;
        }
        run.step = Step::Wait;
        runStep();
        return;
    case Step::Dump:
        if (failed) {
            // 导出失败也把录制停掉，别在游戏里留一段还在写的录制。
            run.step = Step::Stop;
            m_run->cancelled = false;
            startProcess(run.jcmd,
                         {QString::number(run.processId), QStringLiteral("JFR.stop"),
                          QStringLiteral("name=wtfml")},
                         kStopTimeoutMs,
                         [this, text](bool, int, const QByteArray &, bool) {
                             finish(errorResult(
                                 Agent::ErrorKind::ToolError,
                                 QCoreApplication::translate("AgentJfrToolEngine",
                                                             "JFR 导出失败：%1")
                                     .arg(text.isEmpty()
                                              ? QCoreApplication::translate("AgentJfrToolEngine",
                                                                            "jcmd 没有回话。")
                                              : text),
                                 QStringLiteral("unknown")));
                         });
            return;
        }
        run.step = Step::Stop;
        runStep();
        return;
    case Step::Stop:
        // 停录失败不拦结果：导出已经落盘。
        run.step = Step::Print;
        runStep();
        return;
    case Step::Print: {
        if (failed) {
            finish(errorResult(
                Agent::ErrorKind::ToolError,
                QCoreApplication::translate("AgentJfrToolEngine", "读取录制文件失败：%1")
                    .arg(firstLine().isEmpty()
                             ? QCoreApplication::translate("AgentJfrToolEngine", "jfr 没有回话。")
                             : firstLine()),
                QStringLiteral("unknown")));
            return;
        }
        QJsonObject data = summarize(output, run.seconds, truncated);
        if (data.isEmpty()) {
            finish(errorResult(
                Agent::ErrorKind::ToolError,
                QCoreApplication::translate(
                    "AgentJfrToolEngine",
                    "录制文件的输出解析不了（%1）。异常太多时输出会被截断，缩短秒数再试一次。")
                    .arg(truncated ? QCoreApplication::translate("AgentJfrToolEngine", "输出超过上限被截断")
                                   : QCoreApplication::translate("AgentJfrToolEngine", "不是预期的 JSON")),
                QStringLiteral("unknown")));
            return;
        }
        data.insert(QStringLiteral("instance"), run.instanceName);
        data.insert(QStringLiteral("untrusted"), true);
        data.insert(QStringLiteral("note"),
                    QStringLiteral("Only jdk.JavaExceptionThrow is recorded; a site is the first "
                                   "non-JDK frame of the throw. Compare with game.perf frames to "
                                   "get exceptions per frame."));
        const int total = data.value(QStringLiteral("events")).toObject()
                              .value(QStringLiteral("javaExceptionThrow")).toInt();
        const QString summary =
            QCoreApplication::translate("AgentJfrToolEngine",
                                        "录了 %1 秒：抛出 %2 次异常（约 %3 次/秒）。")
                .arg(run.seconds)
                .arg(total)
                .arg(data.value(QStringLiteral("perSecond")).toDouble(), 0, 'f', 1);
        AgentDiagnosticProjection::Evidence evidence;
        evidence.id = QStringLiteral("E1");
        evidence.kind = QStringLiteral("diagnostic");
        evidence.source = QStringLiteral("perf.jfr");
        evidence.capturedAt = QDateTime::currentDateTimeUtc().toString(Qt::ISODate);
        evidence.excerpt = summary;
        data.insert(QStringLiteral("evidence"), QJsonArray{evidence.toJson()});
        data.insert(QStringLiteral("evidenceIds"), QJsonArray{evidence.id});
        AgentToolResult result;
        result.status = AgentToolResult::Status::Ok;
        result.summary = summary;
        result.data = data;
        finish(result);
        return;
    }
    case Step::Wait:
        return;
    }
}

QJsonObject AgentJfrToolEngine::summarize(const QByteArray &json, int seconds, bool truncated) {
    QJsonParseError parseError{};
    const QJsonDocument document = QJsonDocument::fromJson(json, &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject()) return {};
    const QJsonArray events = document.object()
                                  .value(QStringLiteral("recording"))
                                  .toObject()
                                  .value(QStringLiteral("events"))
                                  .toArray();
    QHash<QString, int> byClass;
    QHash<QString, int> bySite;
    QHash<QString, QSet<QString>> siteClasses;
    int thrown = 0;
    for (const QJsonValue &value : events) {
        const QJsonObject event = value.toObject();
        if (event.value(QStringLiteral("type")).toString() !=
            QStringLiteral("jdk.JavaExceptionThrow")) {
            continue;
        }
        ++thrown;
        const QJsonObject values = event.value(QStringLiteral("values")).toObject();
        const QString type = thrownClassName(values.value(QStringLiteral("thrownClass")));
        if (!type.isEmpty()) byClass[type] += 1;
        const QString site = throwSite(values.value(QStringLiteral("stackTrace")).toObject());
        bySite[site] += 1;
        if (!type.isEmpty() && siteClasses[site].size() < 3) siteClasses[site].insert(type);
    }
    const double perSecond = seconds > 0 ? double(thrown) / double(seconds) : 0.0;
    return QJsonObject{
        {QStringLiteral("seconds"), seconds},
        {QStringLiteral("events"),
         QJsonObject{{QStringLiteral("total"), int(events.size())},
                     {QStringLiteral("javaExceptionThrow"), thrown}}},
        {QStringLiteral("perSecond"), qRound(perSecond * 10.0) / 10.0},
        {QStringLiteral("byClass"), topEntries(byClass, kTopEntries)},
        {QStringLiteral("byThrowSite"), topEntries(bySite, kTopEntries, &siteClasses)},
        {QStringLiteral("classCount"), int(byClass.size())},
        {QStringLiteral("siteCount"), int(bySite.size())},
        {QStringLiteral("truncated"), truncated}};
}

void AgentJfrToolEngine::finish(const AgentToolResult &result) {
    if (m_run == nullptr) return;
    const Agent::ToolCall call = m_run->call;
    cleanup();
    if (m_sink) m_sink(call, result);
}

void AgentJfrToolEngine::cleanup() {
    if (m_process != nullptr) {
        m_process->disconnect(this);
        m_process->kill();
        m_process->deleteLater();
        m_process = nullptr;
    }
    if (m_timer != nullptr) {
        m_timer->stop();
        m_timer->deleteLater();
        m_timer = nullptr;
    }
    if (m_waitTimer != nullptr) m_waitTimer->stop();
    if (m_run != nullptr) {
        if (!m_run->file.isEmpty()) QFile::remove(m_run->file);
        m_run.reset();
    }
}

void AgentJfrToolEngine::cancelPending() {
    m_approvals.clear();
    if (m_run == nullptr) return;
    const Agent::ToolCall call = m_run->call;
    m_run->cancelled = true;
    cleanup();
    if (m_sink) {
        m_sink(call, errorResult(Agent::ErrorKind::Cancelled,
                                 QCoreApplication::translate("AgentJfrToolEngine",
                                                             "本次录制已取消。")));
    }
}

void AgentJfrToolEngine::startProcess(
    const QString &program, const QStringList &arguments, int timeoutMs,
    const std::function<void(bool, int, const QByteArray &, bool)> &done) {
    if (m_runner) {
        m_runner(program, arguments, timeoutMs,
                 [done](bool ok, int code, const QByteArray &out) { done(ok, code, out, false); });
        return;
    }
    if (m_process != nullptr) return;  // 单槽：上一条还没收干净
    auto *process = new QProcess(this);
    auto *timer = new QTimer(this);
    timer->setSingleShot(true);
    const auto buffer = std::make_shared<QByteArray>();
    const auto truncated = std::make_shared<bool>(false);
    const auto finished = std::make_shared<bool>(false);
    const auto complete = [this, process, timer, buffer, truncated, finished, done](bool ok,
                                                                                    int code) {
        if (*finished) return;
        *finished = true;
        timer->stop();
        process->disconnect(this);
        process->deleteLater();
        timer->deleteLater();
        if (m_process == process) {
            m_process = nullptr;
            m_timer = nullptr;
        }
        done(ok, code, *buffer, *truncated);
    };
    connect(process, &QProcess::readyRead, this, [process, buffer, truncated] {
        const QByteArray chunk = process->readAll();
        const int room = kMaxOutputBytes - buffer->size();
        if (room <= 0) {
            *truncated = true;
            process->kill();
            return;
        }
        if (chunk.size() > room) {
            buffer->append(chunk.left(room));
            *truncated = true;
            process->kill();
            return;
        }
        buffer->append(chunk);
    });
    connect(process, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this,
            [complete, process, buffer](int code, QProcess::ExitStatus) {
                buffer->append(process->readAll());
                complete(true, code);
            });
    connect(process, &QProcess::errorOccurred, this, [complete](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart) complete(false, -1);
    });
    connect(timer, &QTimer::timeout, this, [process, complete] {
        process->kill();
        complete(false, -1);
    });
    m_process = process;
    m_timer = timer;
    process->setProgram(program);
    process->setArguments(arguments);
    process->setProcessChannelMode(QProcess::MergedChannels);
    process->setWorkingDirectory(QDir::tempPath());
    timer->start(timeoutMs);
    process->start();
}

void AgentJfrToolEngine::wait(int ms, const std::function<void()> &done) {
    if (m_waiter) {
        m_waiter(ms, done);
        return;
    }
    if (m_waitTimer == nullptr) m_waitTimer = new QTimer(this);
    m_waitTimer->setSingleShot(true);
    m_waitTimer->disconnect(this);
    connect(m_waitTimer, &QTimer::timeout, this, [done] { done(); });
    m_waitTimer->start(ms);
}
