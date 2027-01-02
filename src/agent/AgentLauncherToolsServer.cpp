/**
 * @file AgentLauncherToolsServer.cpp
 * @brief `server.overview`：服务端会话里那台服务端的只读概况。
 *
 * 三块事实拼在一起：
 * 1. 启动器自己记的那一份（端类型、版本、端口、装好没有、Java、内存、JVM 参数），经
 *    `AgentLauncherHost::serverFacts()` 取，**不含任何本机路径**；
 * 2. 盘上的 `server.properties` —— 只挑与性能/行为相关的键，其余只给个数；
 * 3. `logs/latest.log` 末尾一段里 "Can't keep up" 的次数与最后一次的毫秒/刻数。
 *
 * 全部只读。JVM 参数与启动器那句备注里的路径用 `AgentDiagnosticProjection::scrubPaths()`
 * 换成 `<path>` 再出去；日志那一段只取数字与时刻，不回原文。
 */

#include "AgentLauncherTools.hpp"

#include "AgentLauncherToolsInternals.hpp"
#include "AgentDiagnosticProjection.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QRegularExpression>
#include <QStringList>

using namespace AgentLauncherToolsInternals;

namespace {

/// `server.properties` 里与性能/行为相关、可以给模型看的键。其余键只计数。
const QStringList &perfPropertyKeys() {
    static const QStringList keys{
        QStringLiteral("view-distance"),      QStringLiteral("simulation-distance"),
        QStringLiteral("max-players"),         QStringLiteral("network-compression-threshold"),
        QStringLiteral("max-tick-time"),       QStringLiteral("sync-chunk-writes"),
        QStringLiteral("spawn-protection"),    QStringLiteral("online-mode"),
        QStringLiteral("allow-flight"),        QStringLiteral("gamemode"),
        QStringLiteral("difficulty")};
    return keys;
}

/// `server.properties` 最多读这么多字节：这个文件正常只有几 KB。
constexpr qint64 kMaxPropertiesBytes = 256 * 1024;
/// 扫日志末尾这么多字节找 "Can't keep up"：够看最近一段，又不在主线程上读整份大日志。
constexpr qint64 kOverloadScanBytes = 4 * 1024 * 1024;

/// 读 `server.properties`，回白名单里的键值。`otherKeys` 是其余键的个数；`truncated` 为真表示
/// 文件比上限大、后面的键没读（正常这个文件只有几 KB，撞上限只可能是有人往里塞了别的东西）。
QJsonObject readPerfProperties(const QString &path, int *otherKeys, bool *readable, bool *truncated) {
    QJsonObject out;
    *otherKeys = 0;
    *readable = false;
    *truncated = false;
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return out;
    const QByteArray bytes = file.read(kMaxPropertiesBytes);
    *readable = true;
    *truncated = file.size() > qint64(bytes.size());
    const QStringList keys = perfPropertyKeys();
    const QStringList lines = QString::fromUtf8(bytes).split(QLatin1Char('\n'));
    for (const QString &raw : lines) {
        const QString line = raw.trimmed();
        if (line.isEmpty() || line.startsWith(QLatin1Char('#')) ||
            line.startsWith(QLatin1Char('!'))) {
            continue;
        }
        int at = line.indexOf(QLatin1Char('='));
        if (at < 0) at = line.indexOf(QLatin1Char(':'));
        if (at <= 0) continue;
        const QString key = line.left(at).trimmed();
        const QString value = line.mid(at + 1).trimmed();
        if (keys.contains(key)) {
            out.insert(key, value);
        } else {
            ++*otherKeys;
        }
    }
    return out;
}

struct OverloadScan {
    bool available = false;
    /// 日志比扫描上限大：只看了末尾一段。
    bool truncated = false;
    qint64 scannedBytes = 0;
    int lines = 0;
    int lastMs = -1;
    int lastTicks = -1;
    QString lastAt;
};

/// 扫日志末尾一段，数 "Can't keep up" 出现几次、最后一次落后多少毫秒与多少刻。
OverloadScan scanOverload(const QString &path) {
    OverloadScan scan;
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return scan;
    const qint64 size = file.size();
    const qint64 from = qMax<qint64>(0, size - kOverloadScanBytes);
    if (!file.seek(from)) return scan;
    const QByteArray bytes = file.read(size - from);
    scan.scannedBytes = bytes.size();
    scan.truncated = from > 0;
    scan.available = true;

    static const QRegularExpression behind(QStringLiteral("Running\\s+(\\d+)ms\\s+or\\s+(\\d+)\\s+ticks\\s+behind"));
    static const QRegularExpression stamp(QStringLiteral("^\\[(\\d{2}:\\d{2}:\\d{2})\\]"));
    QString text = QString::fromUtf8(bytes);
    if (from > 0) {
        // 从中间开始读：第一行可能是被截断的半行，丢掉。
        const int newline = text.indexOf(QLatin1Char('\n'));
        text = newline < 0 ? QString() : text.mid(newline + 1);
    }
    const QStringList lines = text.split(QLatin1Char('\n'));
    for (const QString &line : lines) {
        if (!line.contains(QStringLiteral("Can't keep up"), Qt::CaseInsensitive)) continue;
        ++scan.lines;
        const QRegularExpressionMatch match = behind.match(line);
        if (match.hasMatch()) {
            scan.lastMs = match.captured(1).toInt();
            scan.lastTicks = match.captured(2).toInt();
        }
        const QRegularExpressionMatch at = stamp.match(line);
        if (at.hasMatch()) scan.lastAt = at.captured(1);
    }
    return scan;
}

/// 目录里的 `.jar` 个数（停用的 `.jar.disabled` 单算）。目录不在回 -1。
int countJars(const QString &dirPath, int *disabled) {
    *disabled = 0;
    QDir dir(dirPath);
    if (!dir.exists()) return -1;
    int count = 0;
    const QStringList names = dir.entryList(QDir::Files);
    for (const QString &name : names) {
        if (name.endsWith(QStringLiteral(".jar"), Qt::CaseInsensitive)) {
            ++count;
        } else if (name.endsWith(QStringLiteral(".jar.disabled"), Qt::CaseInsensitive)) {
            ++*disabled;
        }
    }
    return count;
}

}  // namespace

AgentToolResult AgentLauncherTools::handleServerOverview(const Agent::ToolCall &call,
                                                         const AgentToolContext &context) {
    if (context.serverId.isEmpty() || context.serverPath.isEmpty()) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentLauncherTools",
                                                       "这个会话没有关联服务端：server.overview 只在服务端会话里可用。"),
                           QStringLiteral("missing_required_context"));
    }
    if (m_host == nullptr) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentLauncherTools", "启动器工具宿主未接入。"),
                           QStringLiteral("unsupported_operation"));
    }
    QJsonObject facts;
    QString problem;
    QString errorCode;
    if (!m_host->serverFacts(context.serverId, &facts, &problem, &errorCode)) {
        return errorResult(Agent::ErrorKind::ToolError,
                           problem.isEmpty()
                               ? QCoreApplication::translate("AgentLauncherTools",
                                                             "读不到这台服务端的启动器记录。")
                               : problem,
                           errorCode.isEmpty() ? QStringLiteral("unsupported_operation") : errorCode);
    }

    QList<AgentDiagnosticProjection::Evidence> evidence;
    const QString factsLabel = QStringLiteral("server-facts");
    // 启动器记的那一句备注与 JVM 参数里可能带本机路径：就地换成 `<path>`。
    if (facts.contains(QStringLiteral("note"))) {
        facts.insert(QStringLiteral("note"),
                     AgentDiagnosticProjection::scrubPaths(
                         facts.value(QStringLiteral("note")).toString()));
    }
    if (facts.contains(QStringLiteral("jvmArguments"))) {
        facts.insert(QStringLiteral("jvmArguments"),
                     AgentDiagnosticProjection::scrubPaths(
                         facts.value(QStringLiteral("jvmArguments")).toString()));
    }
    addEvidence(&evidence, QStringLiteral("tool"), factsLabel,
                QCoreApplication::translate("AgentLauncherTools", "启动器记的服务端信息"));

    const QDir root(context.serverPath);
    int otherKeys = 0;
    bool propertiesReadable = false;
    bool propertiesTruncated = false;
    const QJsonObject properties =
        readPerfProperties(root.filePath(QStringLiteral("server.properties")), &otherKeys,
                           &propertiesReadable, &propertiesTruncated);
    if (propertiesReadable) {
        addEvidence(&evidence, QStringLiteral("file"), QStringLiteral("server.properties"),
                    QCoreApplication::translate("AgentLauncherTools", "%1 个与性能相关的键，另有 %2 个键")
                        .arg(properties.size())
                        .arg(otherKeys));
    }

    const OverloadScan overload = scanOverload(root.filePath(QStringLiteral("logs/latest.log")));
    if (overload.available) {
        addEvidence(&evidence, QStringLiteral("log"), QStringLiteral("logs/latest.log"),
                    QCoreApplication::translate("AgentLauncherTools", "扫了末尾 %1 字节，Can't keep up %2 次")
                        .arg(overload.scannedBytes)
                        .arg(overload.lines));
    }

    int disabledMods = 0;
    const int modCount = countJars(root.filePath(QStringLiteral("mods")), &disabledMods);
    int disabledPlugins = 0;
    const int pluginCount = countJars(root.filePath(QStringLiteral("plugins")), &disabledPlugins);

    QJsonObject propertiesJson{{QStringLiteral("readable"), propertiesReadable},
                               {QStringLiteral("truncated"), propertiesTruncated},
                               {QStringLiteral("keys"), properties},
                               {QStringLiteral("otherKeyCount"), otherKeys}};
    QJsonObject overloadJson{{QStringLiteral("available"), overload.available},
                             {QStringLiteral("truncated"), overload.truncated},
                             {QStringLiteral("scannedBytes"), overload.scannedBytes},
                             {QStringLiteral("lines"), overload.lines}};
    if (overload.lastMs >= 0) overloadJson.insert(QStringLiteral("lastMs"), overload.lastMs);
    if (overload.lastTicks >= 0) overloadJson.insert(QStringLiteral("lastTicks"), overload.lastTicks);
    if (!overload.lastAt.isEmpty()) overloadJson.insert(QStringLiteral("lastAt"), overload.lastAt);

    // 目录不在就不给这一格：`-1` 会被读成「有 0 个」之外的第三种意思。
    QJsonObject content;
    if (modCount >= 0) {
        content.insert(QStringLiteral("mods"), modCount);
        content.insert(QStringLiteral("disabledMods"), disabledMods);
    }
    if (pluginCount >= 0) {
        content.insert(QStringLiteral("plugins"), pluginCount);
        content.insert(QStringLiteral("disabledPlugins"), disabledPlugins);
    }

    const QJsonObject data{{QStringLiteral("serverId"), context.serverId},
                           {QStringLiteral("server"), facts},
                           {QStringLiteral("properties"), propertiesJson},
                           {QStringLiteral("overload"), overloadJson},
                           {QStringLiteral("content"), content},
                           {QStringLiteral("evidence"), evidenceJson(evidence)}};
    QJsonArray evidenceIds;
    for (const AgentDiagnosticProjection::Evidence &item : evidence) evidenceIds.append(item.id);

    const QString flavor = facts.value(QStringLiteral("flavor")).toString();
    const QString gameVersion = facts.value(QStringLiteral("gameVersion")).toString();
    const QString summary =
        QCoreApplication::translate("AgentLauncherTools",
                                    "服务端概况：%1 %2，%3；Can't keep up %4 次")
            .arg(flavor.isEmpty() ? QCoreApplication::translate("AgentLauncherTools", "未知端类型")
                                  : flavor,
                 gameVersion,
                 facts.value(QStringLiteral("installed")).toBool()
                     ? QCoreApplication::translate("AgentLauncherTools", "已装好")
                     : QCoreApplication::translate("AgentLauncherTools", "未装好"),
                 overload.available ? QString::number(overload.lines)
                                    : QCoreApplication::translate("AgentLauncherTools", "读不到日志"));
    QJsonObject withIds = data;
    withIds.insert(QStringLiteral("evidenceIds"), evidenceIds);
    return deliverRead(context, call, AgentEgressPolicy::Kind::InstanceMetadata, QString(), summary,
                       QCoreApplication::translate("AgentLauncherTools", "服务端概况"), summary,
                       summary, withIds);
}
