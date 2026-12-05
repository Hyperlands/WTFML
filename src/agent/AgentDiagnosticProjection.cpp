/**
 * @file AgentDiagnosticProjection.cpp
 * @brief 诊断字段白名单投影（见 .hpp）。
 */

#include "AgentDiagnosticProjection.hpp"

#include "AgentRedaction.hpp"

#include <QFileInfo>
#include <QRegularExpression>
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

QJsonObject findingJson(const StartupDiagnosis::Finding &finding, int index) {
    return QJsonObject{
        {QStringLiteral("code"), QStringLiteral("startup-%1").arg(index + 1)},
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
                       {QStringLiteral("modCount"), modCount},
                       {QStringLiteral("disabledModCount"), disabledModCount},
                       {QStringLiteral("running"), running}};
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
    result.replace(localPathPattern(), QStringLiteral("<path>"));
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

/// `Fix:` 行里 `add [` / `remove [` / `replace [` 后面那一段的顶层条目。
QStringList fixList(const QString &fixLine, const QString &key) {
    const int at = fixLine.indexOf(key + QStringLiteral(" ["));
    if (at < 0) return {};
    const int open = fixLine.indexOf(QLatin1Char('['), at);
    int depth = 0;
    int end = fixLine.size();
    bool matched = false;
    for (int i = open; i < fixLine.size(); ++i) {
        const QChar ch = fixLine.at(i);
        if (ch == QLatin1Char('[')) ++depth;
        if (ch == QLatin1Char(']')) {
            --depth;
            if (depth == 0) {
                end = i;
                matched = true;
                break;
            }
        }
    }
    QString content = fixLine.mid(open + 1, end - open - 1);
    // Fabric 的版本区间写成 `[0.20.1,∞)`：整行方括号本来就不配平，配不平时按行尾收，
    // 再把外层列表那个收尾的 `]` 去掉（真机 12-04 的 `Fix:` 行就是 11 个 `[` 10 个 `]`）。
    if (!matched && content.endsWith(QLatin1Char(']'))) content.chop(1);
    return splitTopLevel(content);
}

}  // namespace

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
        findings.add = fixList(fix, QStringLiteral("add"));
        findings.remove = fixList(fix, QStringLiteral("remove"));
        findings.replace = fixList(fix, QStringLiteral("replace"));
    }
    return findings;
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
                       {QStringLiteral("crashed"), facts.crashed},
                       {QStringLiteral("exitText"),
                        sanitizeEvidence(GameExitDiagnosis::exitDescription(facts.exitCode))},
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
                       {QStringLiteral("missing"), report.missing()},
                       {QStringLiteral("corrupt"), report.corrupt()},
                       {QStringLiteral("ok"), report.ok()},
                       {QStringLiteral("groups"), groups}};
    if (!report.error.isEmpty()) {
        object.insert(QStringLiteral("error"), sanitizeEvidence(report.error));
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
