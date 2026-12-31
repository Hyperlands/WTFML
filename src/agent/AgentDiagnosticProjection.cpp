/**
 * @file AgentDiagnosticProjection.cpp
 * @brief 诊断字段白名单投影（见 .hpp）。
 */

#include "AgentDiagnosticProjection.hpp"

#include "AgentRedaction.hpp"

#include <QCoreApplication>
#include <QFileInfo>
#include <QRegularExpression>
#include <QSet>
#include <QStringList>

namespace {

/// 本机路径的几种固定形态。比"看有没有反斜杠"更窄：证据里允许出现 `logs/latest.log`
/// 这种相对路径（它本来就是给人看的定位线索），拒绝的是带盘符、UNC、用户目录的绝对路径。
const QRegularExpression &localPathPattern() {
    static const QRegularExpression pattern(
        QStringLiteral(R"((?:[A-Za-z]:[\\/])|(?:\\\\[^\\\s]+[\\/])|(?:file://)|(?:/(?:Users|home)/))"),
        QRegularExpression::CaseInsensitiveOption);
    return pattern;
}

/// 本机绝对路径的完整一段：从盘符/UNC/用户目录/file:// 起一直吃到空白、引号、
/// 逗号、分号或下一行。只换掉前缀会把目录结构和实例名留给模型。
const QRegularExpression &fullLocalPathPattern() {
    static const QRegularExpression pattern(
        QStringLiteral(R"((?:[A-Za-z]:[\\/]|\\\\[^\\\s]+[\\/]|/(?:Users|home)/|file://)[^\[\],;"'\r\n]*)"),
        QRegularExpression::CaseInsensitiveOption);
    return pattern;
}

QJsonObject findingJson(const StartupDiagnosis::Finding &finding, int index) {
    return QJsonObject{
        {QStringLiteral("code"), finding.code.isEmpty()
                                      ? QStringLiteral("startup-%1").arg(index + 1)
                                      : finding.code},
        {QStringLiteral("severity"), StartupDiagnosis::severityName(finding.severity)},
        {QStringLiteral("title"), AgentRedaction::redact(finding.title).text},
        {QStringLiteral("hint"), AgentRedaction::redact(finding.hint).text},
    };
}

QString severityCountKey(StartupDiagnosis::Severity severity) {
    switch (severity) {
    case StartupDiagnosis::Severity::Problem: return QStringLiteral("problems");
    case StartupDiagnosis::Severity::Warning: return QStringLiteral("warnings");
    case StartupDiagnosis::Severity::Info: return QStringLiteral("infos");
    case StartupDiagnosis::Severity::Ok: return QStringLiteral("oks");
    }
    return QStringLiteral("infos");
}

QString evidenceId(int index) { return QStringLiteral("E%1").arg(index + 1); }

}  // namespace

namespace AgentDiagnosticProjection {

QJsonObject InstanceFacts::toJson() const {
    QJsonObject object{{QStringLiteral("instanceId"), instanceId},
                       {QStringLiteral("instanceName"), instanceName},
                       // 三样分开写：`minecraftVersion` 只放 Minecraft 版本，认不出来就是空串；
                       // `loader` 是类型 + 版本；`instanceId` 永远只是目录名。
                       {QStringLiteral("minecraftVersion"), minecraftVersion},
                       {QStringLiteral("minecraftVersionKnown"), !minecraftVersion.isEmpty()},
                       {QStringLiteral("loader"),
                        QJsonObject{{QStringLiteral("type"), loaderName},
                                    {QStringLiteral("version"), loaderVersion}}},
                       {QStringLiteral("xmxMb"), xmxMb},
                       {QStringLiteral("xmsMb"), xmsMb},
                       {QStringLiteral("autoMemory"), autoMemory},
                       {QStringLiteral("memorySource"),
                        autoMemory ? QStringLiteral("auto_live_estimate")
                                   : QStringLiteral("manual")},
                       {QStringLiteral("modCount"), modCount},
                       {QStringLiteral("disabledModCount"), disabledModCount},
                       {QStringLiteral("running"), running},
                       {QStringLiteral("installing"), installing}};
    if (autoMemory) {
        object.insert(QStringLiteral("memoryNote"),
                      QStringLiteral("xmxMb/xmsMb are live estimates from current available RAM and may vary between calls."));  // i18n-ignore
    }
    if (requiredJavaMajor > 0) object.insert(QStringLiteral("requiredJavaMajor"), requiredJavaMajor);
    if (usedJavaMajor > 0) object.insert(QStringLiteral("usedJavaMajor"), usedJavaMajor);
    // 来源与冲突跟版本一起给：模型不必猜这个数字是用户确认过的还是从目录名推出来的。
    object.insert(QStringLiteral("minecraftVersionSource"),
                  minecraftVersionSource.isEmpty() ? QStringLiteral("empty")
                                                   : minecraftVersionSource);
    if (!versionConflicts.isEmpty()) {
        object.insert(QStringLiteral("versionConflicts"), versionConflicts);
    }
    return object;
}

QJsonObject Evidence::toJson() const {
    QJsonObject object{{QStringLiteral("id"), id},
                       {QStringLiteral("kind"), kind},
                       {QStringLiteral("source"), source},
                       {QStringLiteral("capturedAt"), capturedAt}};
    if (!sha256.isEmpty()) object.insert(QStringLiteral("sha256"), sha256);
    if (!excerpt.isEmpty()) object.insert(QStringLiteral("excerpt"), excerpt);
    return object;
}

bool containsLocalPath(const QString &text) {
    return localPathPattern().match(text).hasMatch();
}

QString sanitizeEvidence(const QString &text) {
    if (text.isEmpty()) return QString();
    QStringList kept;
    const QStringList sentences = text.split(QRegularExpression(QStringLiteral("[。\\n]")),  // i18n-ignore
                                             Qt::SkipEmptyParts);
    for (const QString &sentence : sentences) {
        if (containsLocalPath(sentence)) continue;
        const QString trimmed = sentence.trimmed();
        if (trimmed.isEmpty()) continue;
        kept.append(AgentRedaction::redact(trimmed).text);
    }
    if (kept.isEmpty()) return QString();
    QString result = kept.join(QStringLiteral("。"));  // i18n-ignore
    // 证据片段只做定位线索，不把整段报告搬进上下文。
    if (result.size() > 400) result = result.left(400) + QStringLiteral("…");
    return result;
}

QString scrubPaths(const QString &text) {
    if (text.isEmpty()) return text;
    QString result = text;
    result.replace(fullLocalPathPattern(), QStringLiteral("<path>"));
    return result;
}

namespace {

const QRegularExpression &launchArgPattern() {
    // 只遮“启动参数名 + 值”，参数名保留，方便判断是谁在启动。
    static const QRegularExpression pattern(QStringLiteral(
        R"((?i)(--(?:accesstoken|uuid|username|xuid|clientid|userproperties|auth\w*)\s+)(\S+))"));
    return pattern;
}

const QRegularExpression &macPattern() {
    static const QRegularExpression pattern(
        QStringLiteral(R"(\b(?:[0-9A-Fa-f]{2}[:-]){5}[0-9A-Fa-f]{2}\b)"));
    return pattern;
}

const QRegularExpression &sidPattern() {
    static const QRegularExpression pattern(QStringLiteral(R"(\bS-1-5-21(?:-\d{5,}){3,4}\b)"));
    return pattern;
}

const QRegularExpression &hardwareFieldPattern() {
    static const QRegularExpression pattern(QStringLiteral(
        R"((?i)\b(hwid|machineguid|machine_id|deviceid|device_id|boardid|serial(?:number)?)(\s*[:=]\s*)([^\s,;]+))"));
    return pattern;
}

}  // namespace

QStringList localAccountNames() {
    QStringList names;
    for (const char *key : {"USERNAME", "USER", "USERPROFILE"}) {
        QString value = qEnvironmentVariable(key).trimmed();
        if (value.isEmpty()) continue;
        if (QLatin1String(key) == QLatin1String("USERPROFILE")) {
            value = QFileInfo(value).fileName();
        }
        if (!value.isEmpty() && !names.contains(value, Qt::CaseInsensitive)) names.append(value);
    }
    return names;
}

QString scrubIdentifiers(const QString &text, const QStringList &knownNames) {
    if (text.isEmpty()) return text;
    QString result = text;
    result.replace(launchArgPattern(), QStringLiteral("\\1<redacted>"));
    result.replace(macPattern(), QStringLiteral("<mac>"));
    result.replace(sidPattern(), QStringLiteral("<sid>"));
    result.replace(hardwareFieldPattern(), QStringLiteral("\\1\\2<redacted>"));
    for (const QString &name : knownNames) {
        if (name.size() < 4) continue;  // 太短的名字会把正常单词打掉
        const QRegularExpression pattern(
            QStringLiteral("\\b%1\\b").arg(QRegularExpression::escape(name)),
            QRegularExpression::CaseInsensitiveOption);
        result.replace(pattern, QStringLiteral("<user>"));
    }
    return result;
}

QString scrubLogText(const QString &text) {
    return scrubIdentifiers(scrubPaths(text), localAccountNames());
}

namespace {

/// 剥掉整段外面的那对方括号（`[A, B]` → `A, B`）；不是整段包着就原样回。
QString stripOuterBrackets(const QString &text) {
    const QString trimmed = text.trimmed();
    if (trimmed.size() < 2 || !trimmed.startsWith(QLatin1Char('[')) ||
        !trimmed.endsWith(QLatin1Char(']'))) {
        return trimmed;
    }
    int depth = 0;
    for (int i = 0; i < trimmed.size(); ++i) {
        const QChar ch = trimmed.at(i);
        if (ch == QLatin1Char('[')) ++depth;
        if (ch == QLatin1Char(']')) {
            --depth;
            // 中途就归零：外层方括号不是一对，不能剥。
            if (depth == 0 && i != trimmed.size() - 1) return trimmed;
        }
    }
    return trimmed.mid(1, trimmed.size() - 2).trimmed();
}

/// 按顶层逗号拆（方括号 / 圆括号里的逗号不算）。
QStringList splitTopLevel(const QString &text) {
    QStringList items;
    QString current;
    int depth = 0;
    for (const QChar ch : text) {
        if (ch == QLatin1Char('[') || ch == QLatin1Char('(')) ++depth;
        if (ch == QLatin1Char(']') || ch == QLatin1Char(')')) --depth;
        if (ch == QLatin1Char(',') && depth <= 0) {
            if (!current.trimmed().isEmpty()) items.append(current.trimmed());
            current.clear();
            continue;
        }
        current.append(ch);
    }
    if (!current.trimmed().isEmpty()) items.append(current.trimmed());
    return items;
}

/// 找到 @p marker 所在的那一行，返回它后面的原文；没有就空。
QString valueAfterMarker(const QString &logText, const QString &marker) {
    const QStringList lines = logText.split(QChar(10));
    for (const QString &line : lines) {
        const int at = line.indexOf(marker);
        if (at < 0) continue;
        return line.mid(at + marker.size()).trimmed();
    }
    return {};
}

}  // namespace

FixLineGroups fixLineGroups(const QString &fixLine) {
    FixLineGroups groups;
    // 每个操作自带列表边界。半开版本区间可以用方括号开、圆括号闭。
    static const QRegularExpression group(
        QStringLiteral(R"((?:^|,\s*)(add|remove|replace)\s*\[)"));
    auto matches = group.globalMatch(fixLine);
    while (matches.hasNext()) {
        const auto match = matches.next();
        const qsizetype end = matches.hasNext() ? matches.peekNext().capturedStart() : fixLine.size();
        QString content = fixLine.mid(match.capturedEnd(), end - match.capturedEnd()).trimmed();
        if (content.endsWith(QLatin1Char(']'))) content.chop(1);
        QStringList *target = &groups.replace;
        if (match.captured(1) == QStringLiteral("add")) target = &groups.add;
        else if (match.captured(1) == QStringLiteral("remove")) target = &groups.remove;
        // 同一个动词写了两组就都收下（Fabric 的 Fix 行偶尔会把一组拆成两段）。
        target->append(splitTopLevel(content));
    }
    return groups;
}

QString ModResolutionFindings::firstConflict() const {
    const QStringList fromReason = splitTopLevel(reason);
    if (!fromReason.isEmpty()) return fromReason.constFirst();
    const QStringList fromImmediate = splitTopLevel(immediateReason);
    return fromImmediate.isEmpty() ? QString() : fromImmediate.constFirst();
}

QJsonObject ModResolutionFindings::toJson() const {
    QJsonObject json;
    if (!immediateReason.isEmpty()) json.insert(QStringLiteral("immediateReason"), immediateReason);
    if (!reason.isEmpty()) json.insert(QStringLiteral("reason"), reason);
    if (!add.isEmpty()) json.insert(QStringLiteral("add"), QJsonArray::fromStringList(add));
    if (!remove.isEmpty()) json.insert(QStringLiteral("remove"), QJsonArray::fromStringList(remove));
    if (!replace.isEmpty()) json.insert(QStringLiteral("replace"), QJsonArray::fromStringList(replace));
    const QString first = firstConflict();
    if (!first.isEmpty()) json.insert(QStringLiteral("firstConflict"), first);
    return json;
}

ModResolutionFindings modResolutionFindings(const QString &logText) {
    ModResolutionFindings findings;
    if (logText.isEmpty()) return findings;
    findings.immediateReason =
        stripOuterBrackets(valueAfterMarker(logText, QStringLiteral("Immediate reason:")));
    findings.reason = stripOuterBrackets(valueAfterMarker(logText, QStringLiteral("Reason:")));
    const QString fix = valueAfterMarker(logText, QStringLiteral("Fix:"));
    if (!fix.isEmpty()) {
        const FixLineGroups groups = fixLineGroups(fix);
        findings.add = groups.add;
        findings.remove = groups.remove;
        findings.replace = groups.replace;
    }
    return findings;
}

QString logLineLevel(const QString &line) {
    static const QRegularExpression tag(
        QStringLiteral(R"(\[\s*(?:[^\]\r\n]+/)?(FATAL|ERROR|WARN|INFO|DEBUG|TRACE)\s*\])"),
        QRegularExpression::CaseInsensitiveOption);
    const auto match = tag.match(line);
    return match.hasMatch() ? match.captured(1).toUpper() : QString();
}

bool isCriticalExceptionType(const QString &exceptionType, const QString &line) {
    if (exceptionType.contains(QStringLiteral("InjectionError")) ||
        exceptionType.contains(QStringLiteral("MixinTransformerError")) ||
        exceptionType.contains(QStringLiteral("MixinApplyError")) ||
        exceptionType.contains(QStringLiteral("InvalidMixinException")) ||
        exceptionType.contains(QStringLiteral("ModLoadingException")) ||
        exceptionType.contains(QStringLiteral("OutOfMemoryError")) ||
        exceptionType.contains(QStringLiteral("NoClassDefFoundError")) ||
        exceptionType.contains(QStringLiteral("NoSuchMethodError")) ||
        exceptionType.contains(QStringLiteral("NoSuchFieldError")) ||
        exceptionType.contains(QStringLiteral("VerifyError")) ||
        exceptionType.contains(QStringLiteral("LinkageError")) ||
        exceptionType.contains(QStringLiteral("BootstrapMethodError"))) {
        return true;
    }
    return line.contains(QStringLiteral("Critical injection failure"), Qt::CaseInsensitive) ||
           line.contains(QStringLiteral("has class loading errors"), Qt::CaseInsensitive);
}

QString nonFatalLaunchKind(const QString &line, bool authlibNoise, bool realmsNoise) {
    const QString lower = line.toLower();
    if (lower.contains(QStringLiteral("failed to fetch user properties"))) {
        return QStringLiteral("authlib_auth");
    }
    if (lower.contains(QStringLiteral("authlib"))) {
        if (lower.contains(QStringLiteral("401")) || lower.contains(QStringLiteral("403")) ||
            lower.contains(QStringLiteral("unauthorized")) || lower.contains(QStringLiteral("forbidden"))) {
            return QStringLiteral("authlib_auth");
        }
        if (authlibNoise && lower.contains(QStringLiteral("com.mojang.authlib"))) {
            return QStringLiteral("authlib_auth");
        }
    }
    if (lower.contains(QStringLiteral("could not authorize you against realms")) ||
        lower.contains(QStringLiteral("failed to fetch realms feature flags")) ||
        lower.contains(QStringLiteral("couldn't connect to realms")) ||
        lower.contains(QStringLiteral("could not connect to realms")) ||
        lower.contains(QStringLiteral("realms authentication error")) ||
        lower.contains(QStringLiteral("failed to parse into signedjwt")) ||
        (realmsNoise && lower.contains(QStringLiteral("com.mojang.realmsclient")))) {
        return QStringLiteral("realms_auth");
    }
    if (lower.contains(QStringLiteral("can't ping")) || lower.contains(QStringLiteral("cant ping"))) {
        return QStringLiteral("ping");
    }
    static const QStringList networkMarkers{
        QStringLiteral("unknownhostexception"), QStringLiteral("unknownhosterror"),
        QStringLiteral("name resolution"), QStringLiteral("getaddrinfo failed"),
        QStringLiteral("temporary failure in name resolution"),
        QStringLiteral("sockettimeoutexception"), QStringLiteral("connecttimeoutexception"),
        QStringLiteral("httptimeoutexception"), QStringLiteral("connect timed out"),
        QStringLiteral("connection timed out"), QStringLiteral("read timed out"),
        QStringLiteral("network is unreachable"), QStringLiteral("no route to host")};
    for (const QString &marker : networkMarkers) {
        if (lower.contains(marker)) return QStringLiteral("network");
    }
    static const QStringList updateMarkers{
        QStringLiteral("failed to check for updates"), QStringLiteral("update check failed"),
        QStringLiteral("could not check for updates"), QStringLiteral("error checking for updates"),
        QStringLiteral("failed to fetch update"), QStringLiteral("mod update check"),
        QStringLiteral("while checking versions"), QStringLiteral("while checking patreon"),
        QStringLiteral("online mod data expired")};
    for (const QString &marker : updateMarkers) {
        if (lower.contains(marker)) return QStringLiteral("mod_update_check");
    }
    return {};
}

namespace {

const QRegularExpression &launchExceptionPattern() {
    static const QRegularExpression pattern(
        QStringLiteral(R"(\b(?:[A-Za-z_$][\w$]*\.)+[A-Z][\w$]*(?:Exception|Error|Throwable|Failure)\b)"));
    return pattern;
}

const QStringList &nativeCrashMarkers() {
    static const QStringList markers{
        QStringLiteral("EXCEPTION_ACCESS_VIOLATION"),
        QStringLiteral("EXCEPTION_STACK_OVERFLOW"),
        QStringLiteral("A fatal error has been detected by the Java Runtime Environment"),
        QStringLiteral("hs_err_pid"),
        QStringLiteral("SIGSEGV"),
        QStringLiteral("Native crash")};
    return markers;
}

// 级别判定统一走 `logLineLevel()`：崩溃解析（AgentCrashSnapshot）按同一份标签给异常行分档。
bool isInfoLogLine(const QString &line) { return logLineLevel(line) == QStringLiteral("INFO"); }

bool isWarnLogLine(const QString &line) { return logLineLevel(line) == QStringLiteral("WARN"); }

bool isFatalOrErrorLogLine(const QString &line) {
    const QString level = logLineLevel(line);
    return level == QStringLiteral("FATAL") || level == QStringLiteral("ERROR");
}

bool isLogEntryHeaderLine(const QString &line) {
    if (isInfoLogLine(line) || isWarnLogLine(line) || isFatalOrErrorLogLine(line)) return true;
    static const QRegularExpression timestampHeader(
        QStringLiteral(R"(^\s*(?:\[(?:stdout|stderr)\]\s*)?\[\d{2}:\d{2}:\d{2}\])"));
    if (timestampHeader.match(line).hasMatch()) return true;
    return line.startsWith(QStringLiteral("[stderr]")) ||
           line.startsWith(QStringLiteral("[Game Error]")) ||
           line.startsWith(QStringLiteral("Exception in thread"));
}

bool isBenignWarnHeaderLine(const QString &line) {
    if (!isWarnLogLine(line) || isFatalOrErrorLogLine(line)) return false;
    const QString lower = line.toLower();
    if (lower.contains(QStringLiteral("error reading pack metadata")) ||
        lower.contains(QStringLiteral("attempting fallback type"))) {
        return true;
    }
    return lower.contains(QStringLiteral("error loading class:")) &&
           lower.contains(QStringLiteral("classnotfoundexception"));
}

/// 失败信号里不能留盘符、用户名或任何目录结构：整段路径先换成 <path>，再走通用脱敏。
QString scrubLaunchText(const QString &text) {
    QString result = text;
    result.replace(fullLocalPathPattern(), QStringLiteral("<path>"));
    return scrubLogText(result);
}

QString stripQuotes(QString value) {
    value = value.trimmed();
    while (value.size() >= 2 &&
           ((value.startsWith(QLatin1Char('"')) && value.endsWith(QLatin1Char('"'))) ||
            (value.startsWith(QLatin1Char('\'')) && value.endsWith(QLatin1Char('\''))))) {
        value = value.mid(1, value.size() - 2).trimmed();
    }
    while (!value.isEmpty() && (value.endsWith(QLatin1Char(',')) || value.endsWith(QLatin1Char(';')))) {
        value.chop(1);
        value = value.trimmed();
    }
    return value;
}

/// 缺失路径归一成 `libraries/...` 相对路径（或纯文件名），绝不留下盘符、用户名、绝对路径。
QString normalizeMissingPath(const QString &raw) {
    QString value = stripQuotes(raw);
    if (value.isEmpty()) return QString();
    value.replace(QLatin1Char('\\'), QLatin1Char('/'));
    while (value.contains(QStringLiteral("//"))) {
        value.replace(QStringLiteral("//"), QStringLiteral("/"));
    }
    const int librariesAt = value.indexOf(QStringLiteral("/libraries/"), 0, Qt::CaseInsensitive);
    if (librariesAt >= 0) {
        return scrubLogText(QStringLiteral("libraries/") + value.mid(librariesAt + 11));
    }
    if (value.startsWith(QStringLiteral("libraries/"), Qt::CaseInsensitive)) {
        return scrubLogText(value);
    }
    static const QRegularExpression absolutePath(
        QStringLiteral(R"(^(?:[A-Za-z]:/|/|\\\\|file://))"));
    if (absolutePath.match(value).hasMatch()) return scrubLogText(QFileInfo(value).fileName());
    if (containsLocalPath(value)) return scrubLogText(QFileInfo(value).fileName());
    return scrubLogText(value);
}

QStringList extractMissingPaths(const QString &text, QString *lineOut, QString *exceptionOut) {
    static const QString phrase = QStringLiteral("Invalid paths argument, contained no existing paths");
    const int phraseAt = text.indexOf(phrase, 0, Qt::CaseInsensitive);
    if (phraseAt < 0) return {};
    int lineStart = text.lastIndexOf(QLatin1Char('\n'), phraseAt);
    if (lineStart < 0) lineStart = 0;
    else ++lineStart;
    int lineEnd = text.indexOf(QLatin1Char('\n'), phraseAt);
    if (lineEnd < 0) lineEnd = text.size();
    const QString line = text.mid(lineStart, lineEnd - lineStart).trimmed();
    if (lineOut != nullptr) *lineOut = line;
    if (exceptionOut != nullptr) {
        const auto exceptionMatch = launchExceptionPattern().match(line);
        *exceptionOut = exceptionMatch.hasMatch() ? exceptionMatch.captured(0) : QString();
    }
    const int open = text.indexOf(QLatin1Char('['), phraseAt);
    if (open < 0) return {};
    int depth = 0;
    int close = -1;
    for (int i = open; i < text.size(); ++i) {
        const QChar ch = text.at(i);
        if (ch == QLatin1Char('[')) ++depth;
        if (ch == QLatin1Char(']')) {
            --depth;
            if (depth == 0) {
                close = i;
                break;
            }
        }
    }
    const QString listText =
        close > open ? text.mid(open + 1, close - open - 1)
                     : text.mid(open + 1);
    QStringList found;
    const QStringList parts =
        listText.split(QRegularExpression(QStringLiteral("[,;\\r\\n]")), Qt::SkipEmptyParts);
    for (const QString &part : parts) {
        const QString normalized = normalizeMissingPath(part);
        if (normalized.isEmpty() || found.contains(normalized)) continue;
        found.append(normalized);
        if (found.size() >= 20) break;
    }
    return found;
}

/// 游戏自己报的「classpath 上有文件不存在」：`Class path entries reference missing files: a, b`。
/// 这一句是**根因**（后面那句 `NoClassDefFoundError` 只是症状），所以单独立一条信号。
/// 路径一律过 `normalizeMissingPath()`：只留 `libraries/...` 相对路径或纯文件名。
QStringList extractClasspathMissingPaths(const QString &text, QString *lineOut) {
    static const QString phrase = QStringLiteral("Class path entries reference missing files");
    const int phraseAt = text.indexOf(phrase, 0, Qt::CaseInsensitive);
    if (phraseAt < 0) return {};
    int lineStart = text.lastIndexOf(QLatin1Char('\n'), phraseAt);
    if (lineStart < 0) lineStart = 0;
    else ++lineStart;
    int lineEnd = text.indexOf(QLatin1Char('\n'), phraseAt);
    if (lineEnd < 0) lineEnd = text.size();
    const QString line = text.mid(lineStart, lineEnd - lineStart).trimmed();
    if (lineOut != nullptr) *lineOut = line;
    const int colon = line.indexOf(QLatin1Char(':'), phraseAt - lineStart + phrase.size());
    if (colon < 0) return {};
    const QString listText = line.mid(colon + 1).trimmed();
    if (listText.isEmpty()) return {};
    QStringList found;
    const QStringList parts =
        listText.split(QRegularExpression(QStringLiteral("[,;]")), Qt::SkipEmptyParts);
    for (const QString &part : parts) {
        const QString normalized = normalizeMissingPath(part);
        if (normalized.isEmpty() || found.contains(normalized)) continue;
        found.append(normalized);
        if (found.size() >= 20) break;
    }
    return found;
}

QJsonObject launchSignal(const QString &kind, const QString &headline,
                         const QString &exceptionType, const QStringList &missingPaths,
                         const QString &excerpt) {
    QJsonArray paths;
    for (const QString &path : missingPaths) paths.append(path);
    return QJsonObject{
        {QStringLiteral("kind"), kind},
        {QStringLiteral("headline"), scrubLaunchText(headline).left(240)},
        {QStringLiteral("exceptionType"), scrubLaunchText(exceptionType).left(160)},
        {QStringLiteral("missingPaths"), paths},
        {QStringLiteral("excerpt"), scrubLaunchText(excerpt).left(400)},
    };
}

}  // namespace

LaunchFailureFindings launchFailureFindings(const QString &text) {
    LaunchFailureFindings result;
    if (text.trimmed().isEmpty()) return result;

    // 先把环境噪音挑出去：它们既进 nonFatalSignals，也不参与下面的致命信号挑选。
    const bool authlibNoise =
        text.contains(QStringLiteral("Failed to fetch user properties"), Qt::CaseInsensitive) ||
        (text.contains(QStringLiteral("authlib"), Qt::CaseInsensitive) &&
         (text.contains(QStringLiteral("401")) || text.contains(QStringLiteral("403"))));
    const bool realmsNoise =
        text.contains(QStringLiteral("Could not authorize you against Realms"), Qt::CaseInsensitive) ||
        text.contains(QStringLiteral("Failed to parse into SignedJWT"), Qt::CaseInsensitive) ||
        text.contains(QStringLiteral("Realms authentication error"), Qt::CaseInsensitive) ||
        text.contains(QStringLiteral("Failed to fetch Realms feature flags"), Qt::CaseInsensitive) ||
        text.contains(QStringLiteral("Couldn't connect to realms"), Qt::CaseInsensitive);
    QStringList nonFatalSeen;
    for (const QString &rawLine : text.split(QLatin1Char('\n'))) {
        const QString line = rawLine.trimmed();
        if (line.isEmpty()) continue;
        const QString kind = nonFatalLaunchKind(line, authlibNoise, realmsNoise);
        if (kind.isEmpty()) continue;
        const QString key = kind + QLatin1Char('|') + line;
        if (nonFatalSeen.contains(key)) continue;
        nonFatalSeen.append(key);
        result.nonFatalSignals.append(launchSignal(kind, line.left(240), QString(), {}, line));
        if (result.nonFatalSignals.size() >= 4) break;
    }

    QString missingLine;
    QString missingException;
    const QStringList missingPaths = extractMissingPaths(text, &missingLine, &missingException);
    const bool hasMissingLoader = !missingLine.isEmpty();
    if (hasMissingLoader) {
        QStringList fileNames;
        for (const QString &path : missingPaths) {
            const QString name = QFileInfo(path).fileName();
            if (!name.isEmpty() && !fileNames.contains(name)) fileNames.append(name);
        }
        const QString filesText = fileNames.isEmpty()
                                      ? QCoreApplication::translate("AgentDiagnosticProjection", "缺失运行期核心库")
                                      : fileNames.join(QStringLiteral(", "));
        result.summary = QCoreApplication::translate("AgentDiagnosticProjection", "核心库缺失：%1（Invalid paths argument）").arg(filesText);
        result.failureSignals.append(launchSignal(QStringLiteral("missing_loader_libraries"),
                                           QStringLiteral("Invalid paths argument, contained no existing paths"),
                                           missingException, missingPaths, missingLine));
    }

    QString classpathLine;
    const QStringList classpathMissing = extractClasspathMissingPaths(text, &classpathLine);
    if (!classpathMissing.isEmpty()) {
        result.failureSignals.append(launchSignal(QStringLiteral("classpath_missing"),
                                           QStringLiteral("Class path entries reference missing files"),
                                           QString(), classpathMissing, classpathLine));
        if (result.summary.isEmpty()) {
            result.summary = QCoreApplication::translate("AgentDiagnosticProjection", "类路径条目缺失：%1").arg(classpathMissing.join(QStringLiteral(", ")));
        }
    }

    const ModResolutionFindings resolution = modResolutionFindings(text);
    if (!resolution.isEmpty()) {
        const QString first = resolution.firstConflict();
        const QString headline = !first.isEmpty()
                                     ? first
                                     : (!resolution.immediateReason.isEmpty()
                                            ? resolution.immediateReason
                                            : resolution.reason);
        QString excerpt = headline;
        if (!resolution.add.isEmpty()) {
            excerpt += QStringLiteral("；add: ") + resolution.add.join(QStringLiteral(", "));
        }
        if (!resolution.remove.isEmpty()) {
            excerpt += QStringLiteral("；remove: ") + resolution.remove.join(QStringLiteral(", "));
        }
        result.failureSignals.append(launchSignal(QStringLiteral("mod_resolution"), headline, QString(), {}, excerpt));
        if (result.summary.isEmpty()) {
            result.summary = QCoreApplication::translate("AgentDiagnosticProjection", "模组解析失败：%1").arg(headline);
        }
    }

    // 原生崩溃标记（JVM 致命错误 / hs_err / SIGSEGV）。
    for (const QString &marker : nativeCrashMarkers()) {
        bool matched = false;
        QString line;
        for (const QString &candidate : text.split(QLatin1Char('\n'))) {
            if (!candidate.contains(marker, Qt::CaseInsensitive)) continue;
            matched = true;
            line = candidate.trimmed();
            break;
        }
        if (!matched) continue;
        QString exceptionType;
        if (marker == QStringLiteral("EXCEPTION_ACCESS_VIOLATION") ||
            marker == QStringLiteral("EXCEPTION_STACK_OVERFLOW")) {
            exceptionType = marker;
        }
        result.failureSignals.append(launchSignal(QStringLiteral("native_crash"), marker, exceptionType, {}, line));
        if (result.summary.isEmpty()) result.summary = QCoreApplication::translate("AgentDiagnosticProjection", "原生崩溃：%1").arg(marker);
        break;
    }

    // 按严重度挑最具代表性的异常行：致命/根因（FATAL、Mixin/ModLoading/OOM/Caused by）
    // 优先于普通 ERROR/stderr，普通 ERROR 又优先于无害可选兼容 WARN（如 mixin 找不到未装模组的类）。
    struct ExceptionCandidate {
        int tier = 99;  // 0 = 根因/致命，1 = ERROR/stderr，2 = WARN 兜底
        QString type;
        QString line;
    };
    ExceptionCandidate best;
    bool sawOom = false;
    bool inNonFatalBlock = false;
    bool inWarnBlock = false;
    bool inBenignWarnBlock = false;
    for (const QString &rawLine : text.split(QLatin1Char('\n'))) {
        const QString line = rawLine.trimmed();
        if (line.isEmpty()) {
            inNonFatalBlock = false;
            inWarnBlock = false;
            inBenignWarnBlock = false;
            continue;
        }
        const QString nonFatalKind = nonFatalLaunchKind(line, authlibNoise, realmsNoise);
        const bool isHeader = isLogEntryHeaderLine(line);
        if (isHeader) {
            inNonFatalBlock = !nonFatalKind.isEmpty();
            inWarnBlock = isWarnLogLine(line) && !isFatalOrErrorLogLine(line);
            inBenignWarnBlock = isBenignWarnHeaderLine(line);
        } else if (!nonFatalKind.isEmpty()) {
            inNonFatalBlock = true;
        }
        if (line.startsWith(QStringLiteral("at ")) ||
            line.startsWith(QStringLiteral("... ")) || line.startsWith(QLatin1Char('-'))) {
            continue;
        }
        if (isInfoLogLine(line)) continue;
        if (line.contains(QStringLiteral("caught an exception"), Qt::CaseInsensitive)) continue;
        // 环境噪音不参与致命异常的挑选（已在上面归进 nonFatalSignals）。
        if (!nonFatalKind.isEmpty()) continue;
        QString foundType;
        const auto match = launchExceptionPattern().match(line);
        if (match.hasMatch()) {
            foundType = match.captured(0);
        } else if (line.contains(QStringLiteral("OutOfMemoryError"), Qt::CaseInsensitive)) {
            foundType = QStringLiteral("java.lang.OutOfMemoryError");
        } else {
            continue;
        }
        const bool isCritical = isCriticalExceptionType(foundType, line);
        if (!isCritical && (inNonFatalBlock || inBenignWarnBlock)) continue;
        if (foundType.contains(QStringLiteral("OutOfMemoryError"))) sawOom = true;

        int tier = 1;
        const bool isCausedBy = line.startsWith(QStringLiteral("Caused by:"), Qt::CaseInsensitive);
        const bool isWarn = isWarnLogLine(line) || (!isHeader && inWarnBlock);
        if (isCritical || (isCausedBy && !isWarn)) {
            tier = 0;
        } else if (isWarn && !isFatalOrErrorLogLine(line)) {
            tier = 2;
        }
        // 同为 0 级时优先保留更深层、带 mixin/injection/Caused by 线索的那一条。
        const bool preferOverCurrent =
            tier < best.tier ||
            (tier == 0 && best.tier == 0 && isCausedBy &&
             !best.line.startsWith(QStringLiteral("Caused by:"), Qt::CaseInsensitive));
        if (preferOverCurrent) {
            best.tier = tier;
            best.type = foundType;
            best.line = line;
        }
    }
    if (!best.line.isEmpty()) {
        result.failureSignals.append(launchSignal(QStringLiteral("exception"), best.line.left(240),
                                           best.type, {}, best.line));
        if (result.summary.isEmpty()) {
            result.summary = scrubLaunchText(best.line).left(300);
        }
    } else if (sawOom && result.summary.isEmpty()) {
        result.summary = QCoreApplication::translate("AgentDiagnosticProjection", "内存不足：OutOfMemoryError");
    }

    constexpr int kMaxSignals = 4;
    while (result.failureSignals.size() > kMaxSignals) {
        result.failureSignals.removeAt(result.failureSignals.size() - 1);
    }
    return result;
}

QJsonObject startup(const StartupDiagnosis::Report &report, const InstanceFacts &facts,
                    QList<Evidence> *evidence) {
    QJsonObject counts;
    QJsonArray findings;
    int index = 0;
    for (const StartupDiagnosis::Finding &finding : report.findings) {
        const QString key = severityCountKey(finding.severity);
        counts.insert(key, counts.value(key).toInt() + 1);
        findings.append(findingJson(finding, index));
        const QString excerpt = sanitizeEvidence(finding.detail);
        if (evidence != nullptr) {
            Evidence item;
            item.id = evidenceId(evidence->size());
            item.kind = QStringLiteral("diagnostic");
            item.source = QStringLiteral("startup-diagnosis#%1").arg(index + 1);
            item.capturedAt = QDateTime::currentDateTimeUtc().toString(Qt::ISODate);
            item.excerpt = excerpt;
            evidence->append(item);
        }
        index += 1;
    }
    QJsonObject object{{QStringLiteral("kind"), QStringLiteral("startup")},
                       {QStringLiteral("instance"), facts.toJson()},
                       {QStringLiteral("counts"), counts},
                       {QStringLiteral("problems"), report.problems},
                       {QStringLiteral("warnings"), report.warnings},
                       {QStringLiteral("findings"), findings}};
    if (evidence != nullptr) {
        QJsonArray ids;
        for (const Evidence &item : *evidence) ids.append(item.id);
        object.insert(QStringLiteral("evidenceIds"), ids);
    }
    return object;
}

QJsonObject crash(const GameExitDiagnosis::Facts &facts, const QStringList &hints,
                  const InstanceFacts &instance, QList<Evidence> *evidence) {
    QJsonArray hintArray;
    for (const QString &hint : hints) {
        const QString sanitized = sanitizeEvidence(hint);
        if (!sanitized.isEmpty()) hintArray.append(sanitized);
    }
    QJsonObject object{{QStringLiteral("kind"), QStringLiteral("crash")},
                       {QStringLiteral("instance"), instance.toJson()},
                       {QStringLiteral("abnormal"), GameExitDiagnosis::isAbnormal(facts)},
                       {QStringLiteral("exitCode"), facts.exitCode},
                       {QStringLiteral("exitCodeKnown"), facts.exitCodeKnown},
                       {QStringLiteral("crashed"), facts.crashed},
                       {QStringLiteral("exitText"),
                        facts.exitCodeKnown
                            ? sanitizeEvidence(GameExitDiagnosis::exitDescription(facts.exitCode))
                            : QStringLiteral("未知")},  // i18n-ignore
                       {QStringLiteral("errorLineCount"), facts.errorLineCount},
                       {QStringLiteral("sawOutOfMemory"), facts.sawOutOfMemory},
                       {QStringLiteral("sawMissingDependency"), facts.sawMissingDependency},
                       {QStringLiteral("logCaptured"), facts.logCaptured},
                       {QStringLiteral("hints"), hintArray}};
    if (facts.requiredJavaMajor > 0) {
        object.insert(QStringLiteral("requiredJavaMajor"), facts.requiredJavaMajor);
    }
    if (facts.usedJavaMajor > 0) {
        object.insert(QStringLiteral("usedJavaMajor"), facts.usedJavaMajor);
    }
    if (evidence != nullptr) {
        Evidence item;
        item.id = evidenceId(evidence->size());
        item.kind = QStringLiteral("diagnostic");
        item.source = QStringLiteral("game-exit-diagnosis");
        item.capturedAt = QDateTime::currentDateTimeUtc().toString(Qt::ISODate);
        item.excerpt = sanitizeEvidence(GameExitDiagnosis::summary(facts));
        evidence->append(item);
        object.insert(QStringLiteral("evidenceIds"), QJsonArray{item.id});
    }
    return object;
}

QJsonObject integrity(const VersionIntegrity::Report &report, const InstanceFacts &facts,
                      QList<Evidence> *evidence) {
    QJsonArray groups;
    for (const VersionIntegrity::Group group : VersionIntegrity::allGroups()) {
        groups.append(QJsonObject{
            {QStringLiteral("group"), VersionIntegrity::groupName(group)},
            {QStringLiteral("missing"), report.missingIn(group)},
            {QStringLiteral("corrupt"), report.corruptIn(group)}});
    }
    // 每个分组只给计数；具体是哪几个文件属于"路径"，留在本地证据卡里。
    QJsonObject object{{QStringLiteral("kind"), QStringLiteral("integrity")},
                       {QStringLiteral("instance"), facts.toJson()},
                       {QStringLiteral("checked"), report.checked},
                       {QStringLiteral("truncated"), report.truncated},
                       {QStringLiteral("missing"), report.missing()},
                       {QStringLiteral("corrupt"), report.corrupt()},
                       {QStringLiteral("ok"), report.ok()},
                       {QStringLiteral("profile"), report.profile.toJson()},
                       {QStringLiteral("groups"), groups}};
    if (!report.error.isEmpty()) {
        object.insert(QStringLiteral("error"), sanitizeEvidence(report.error));
    }
    if (report.profile.ok && report.profile.unknown) {
        // `ok=true` 在这里只读成「没发现问题」，不是「核对过」：Fabric / Quilt 这一档
        // `checkLoaderProfile()` 推不出坐标就记 unknown，整趟下来一个字节都没比。
        // 模型侧不写这一句就会把「没核对」读成「档案没问题」。
        object.insert(QStringLiteral("profileNote"),
                      QCoreApplication::translate(
                          "AgentDiagnosticProjection",
                          "本次未核对加载器 profile（无法推断可核对的坐标）；"
                          "profile.ok=true 仅表示未发现问题，不表示档案已核对。"));
    }
    if (evidence != nullptr) {
        Evidence item;
        item.id = evidenceId(evidence->size());
        item.kind = QStringLiteral("diagnostic");
        item.source = QStringLiteral("version-integrity");
        item.capturedAt = QDateTime::currentDateTimeUtc().toString(Qt::ISODate);
        item.excerpt = sanitizeEvidence(report.summary());
        evidence->append(item);
        object.insert(QStringLiteral("evidenceIds"), QJsonArray{item.id});
    }
    return object;
}

bool hasContent(const QJsonObject &projected) {
    if (projected.isEmpty()) return false;
    if (!projected.value(QStringLiteral("error")).toString().isEmpty()) return true;
    if (projected.contains(QStringLiteral("findings"))) {
        return !projected.value(QStringLiteral("findings")).toArray().isEmpty() ||
               projected.value(QStringLiteral("problems")).toInt() > 0;
    }
    if (projected.contains(QStringLiteral("hints"))) return true;
    if (projected.contains(QStringLiteral("checked"))) {
        return projected.value(QStringLiteral("checked")).toInt() > 0;
    }
    return true;
}

}  // namespace AgentDiagnosticProjection
