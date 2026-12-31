/**
 * @file AgentFabricResolution.cpp
 * @brief Fabric 依赖解析失败的文本切分（见 .hpp）。
 */

#include "AgentFabricResolution.hpp"

#include "AgentDiagnosticProjection.hpp"

#include <QRegularExpression>
#include <QSet>

namespace {

QString trimmedLeft(const QString &text, int maxLength) {
    const QString flat = text.simplified();
    return flat.size() <= maxLength ? flat : flat.left(maxLength) + QStringLiteral("…");
}

/// `[HARD_DEP mod_a 1.0 {depends mod_b @ [>=2.0,)}]` → 去掉最外层方括号。
QString stripBrackets(const QString &text) {
    QString body = text.trimmed();
    if (body.startsWith(QLatin1Char('[')) && body.endsWith(QLatin1Char(']'))) {
        body = body.mid(1, body.size() - 2).trimmed();
    }
    return body;
}

/// 把 `Fix:` 那一行拆成动作列表。
///
/// 与 `AgentDiagnosticProjection::modResolutionFindings()` 共用同一个顶层分组解析器：真实 loader
/// 的行是 `Fix: add [], remove [moreculling 0.24.0], replace [[voxy 0.2.19-beta] -> add:voxy 0.2.20]`
/// —— 动词后面没有冒号，版本区间里带 `,` 与 `]`。自己再写一份正则会把 `remove` 整段丢掉、
/// 把 `replace` 认成 `add`（待替换的模组被列成缺失前置）。
QList<AgentFabricResolution::Fix> parseFixes(const QString &line) {
    QList<AgentFabricResolution::Fix> fixes;
    const AgentDiagnosticProjection::FixLineGroups groups =
        AgentDiagnosticProjection::fixLineGroups(line);
    const auto append = [&fixes](const QString &action, const QStringList &items) {
        for (const QString &raw : items) {
            QString target = raw.trimmed();
            // `add:mod_b 2.3` → `mod_b 2.3`；`replace` 的 `-> add:` 在中间，整条原样留。
            if (target.startsWith(action + QLatin1Char(':'), Qt::CaseInsensitive)) {
                target = target.mid(action.size() + 1).trimmed();
            }
            if (target.isEmpty()) continue;
            AgentFabricResolution::Fix fix;
            fix.action = action;
            fix.target = target;
            fixes.append(fix);
        }
    };
    append(QStringLiteral("add"), groups.add);
    append(QStringLiteral("remove"), groups.remove);
    append(QStringLiteral("replace"), groups.replace);
    return fixes;
}

/// `HARD_DEP mod_a 1.0 {depends mod_b @ [>=2.0,)}` → Problem
AgentFabricResolution::Problem parseProblem(const QString &entry) {
    AgentFabricResolution::Problem problem;
    QString body = stripBrackets(entry);
    if (body.isEmpty()) return problem;

    // relation 是第一个词（全大写 + 下划线）。
    static const QRegularExpression head(
        QStringLiteral(R"(^([A-Z][A-Z0-9_]*)\s+(.*)$)"));
    const QRegularExpressionMatch headMatch = head.match(body);
    if (!headMatch.hasMatch()) {
        // 认不出关系词也留着那句原文：至少能让模型看到完整描述。
        problem.statement = body.left(300);
        return problem;
    }
    problem.relation = headMatch.captured(1);
    body = headMatch.captured(2).trimmed();

    // `{depends minecraft @ [26.2,)}` 这一段是可选的。
    static const QRegularExpression brace(QStringLiteral(R"(\{([^}]*)\})"));
    const QRegularExpressionMatch braceMatch = brace.match(body);
    if (braceMatch.hasMatch()) {
        problem.statement = braceMatch.captured(1).trimmed();
        body = body.left(braceMatch.capturedStart()).trimmed();
    }

    // 剩下的是 `mod_a 1.0`。
    const QStringList tokens = body.split(QLatin1Char(' '), Qt::SkipEmptyParts);
    if (!tokens.isEmpty()) problem.modId = tokens.constFirst();
    if (tokens.size() > 1) problem.version = tokens.at(1);

    // `depends mod_b @ [>=2.0,)` → kind / target / constraint
    static const QRegularExpression statement(
        QStringLiteral(R"(^(\w+)\s+(\S+)\s*(?:@\s*(.*))?$)"));
    const QRegularExpressionMatch statementMatch = statement.match(problem.statement);
    if (statementMatch.hasMatch()) {
        problem.constraintKind = statementMatch.captured(1);
        problem.targetId = statementMatch.captured(2);
        problem.targetConstraint = statementMatch.captured(3).trimmed();
    }
    return problem;
}

/// 把 `Immediate reason:` / `Reason:` 那一行拆成一条条依赖问题。
///
/// **不能按方括号配对**：Fabric 的版本区间是 Maven 写法（`[26.2,)`、`(,1.0]`、`[1.0]`），
/// 方括号本来就不成对。真正可靠的分界是 `{...}` —— 花括号是配对的，逗号只要在花括号外面
/// 就是条目分隔符。
QStringList splitEntries(const QString &line) {
    QString body = line.trimmed();
    if (body.startsWith(QLatin1Char('['))) body = body.mid(1);
    if (body.endsWith(QLatin1Char(']'))) body.chop(1);

    QStringList entries;
    int braceDepth = 0;
    QString current;
    for (const QChar ch : body) {
        if (ch == QLatin1Char('{')) {
            ++braceDepth;
        } else if (ch == QLatin1Char('}')) {
            if (braceDepth > 0) --braceDepth;
        } else if (ch == QLatin1Char(',') && braceDepth == 0) {
            const QString entry = current.trimmed();
            if (!entry.isEmpty()) entries.append(entry);
            current.clear();
            continue;
        }
        current.append(ch);
    }
    const QString last = current.trimmed();
    if (!last.isEmpty()) entries.append(last);
    return entries;
}

/// 那一行 `Immediate reason:` / `Reason:` / `Fix:` 的正文（去掉日志前缀）。
QString lineBody(const QString &text, const QRegularExpression &pattern) {
    const QRegularExpressionMatch match = pattern.match(text);
    if (!match.hasMatch()) return QString();
    return match.captured(1).trimmed();
}

bool isNonModId(const QString &id) {
    return id.isEmpty() || id == QLatin1String("minecraft") || id == QLatin1String("java") ||
           id == QLatin1String("fabricloader");
}

}  // namespace

namespace AgentFabricResolution {

QJsonObject Problem::toJson() const {
    QJsonObject object{{QStringLiteral("relation"), relation}};
    if (!modId.isEmpty()) object.insert(QStringLiteral("modId"), modId);
    if (!version.isEmpty()) object.insert(QStringLiteral("version"), version);
    if (!constraintKind.isEmpty()) object.insert(QStringLiteral("constraintKind"), constraintKind);
    if (!targetId.isEmpty()) object.insert(QStringLiteral("targetId"), targetId);
    if (!targetConstraint.isEmpty()) {
        object.insert(QStringLiteral("targetConstraint"), targetConstraint);
    }
    if (!statement.isEmpty()) object.insert(QStringLiteral("statement"), statement.left(200));
    return object;
}

QJsonObject Fix::toJson() const {
    return QJsonObject{{QStringLiteral("action"), action}, {QStringLiteral("target"), target}};
}

QStringList Result::modIds() const {
    QStringList ids;
    for (const Problem &problem : problems) {
        if (!isNonModId(problem.modId) && !ids.contains(problem.modId)) ids.append(problem.modId);
        if (!isNonModId(problem.targetId) && !ids.contains(problem.targetId)) {
            ids.append(problem.targetId);
        }
    }
    return ids;
}

QStringList Result::requiredIds() const {
    QStringList ids;
    for (const Fix &fix : fixes) {
        if (fix.action != QLatin1String("add")) continue;
        // `add:mod_b 2.3` → mod_b
        const QString id = fix.target.split(QLatin1Char(' '), Qt::SkipEmptyParts).value(0);
        if (!isNonModId(id) && !ids.contains(id)) ids.append(id);
    }
    return ids;
}

QJsonObject Result::toJson() const {
    QJsonObject object{{QStringLiteral("detected"), detected}};
    if (!detected) return object;
    if (!immediateReason.isEmpty()) object.insert(QStringLiteral("immediateReason"), immediateReason);
    if (!reason.isEmpty()) object.insert(QStringLiteral("reason"), reason);
    if (!fixLine.isEmpty()) object.insert(QStringLiteral("fixLine"), fixLine);
    QJsonArray problemArray;
    for (const Problem &problem : problems) problemArray.append(problem.toJson());
    if (!problemArray.isEmpty()) object.insert(QStringLiteral("problems"), problemArray);
    QJsonArray fixArray;
    for (const Fix &fix : fixes) fixArray.append(fix.toJson());
    if (!fixArray.isEmpty()) object.insert(QStringLiteral("fixes"), fixArray);
    const QStringList required = requiredIds();
    if (!required.isEmpty()) object.insert(QStringLiteral("requiredMods"), QJsonArray::fromStringList(required));
    return object;
}

Result parse(const QString &text) {
    Result result;
    static const QRegularExpression detectedPattern(
        QStringLiteral(R"(Mod resolution failed|ModResolutionException)"));
    if (!text.contains(detectedPattern)) return result;
    result.detected = true;

    static const QRegularExpression immediatePattern(
        QStringLiteral(R"(Immediate reason:\s*(.*)$)"), QRegularExpression::MultilineOption);
    static const QRegularExpression reasonPattern(
        QStringLiteral(R"(^.*?\bReason:\s*(.*)$)"), QRegularExpression::MultilineOption);
    static const QRegularExpression fixPattern(
        QStringLiteral(R"(\bFix:\s*(.*)$)"), QRegularExpression::MultilineOption);

    result.immediateReason = trimmedLeft(lineBody(text, immediatePattern), 400);
    const QString reason = lineBody(text, reasonPattern);
    // `Immediate reason:` 也会被 `Reason:` 那条正则命中（它含 "Reason"），排除掉。
    if (!reason.startsWith(QLatin1String("Immediate"), Qt::CaseInsensitive)) {
        result.reason = trimmedLeft(reason, 800);
    }
    result.fixLine = trimmedLeft(lineBody(text, fixPattern), 600);
    result.fixes = parseFixes(result.fixLine);

    QStringList entries;
    for (const QString &source : {result.immediateReason, result.reason}) {
        if (source.isEmpty()) continue;
        for (const QString &entry : splitEntries(source)) {
            if (!entries.contains(entry)) entries.append(entry);
        }
    }
    QSet<QString> seen;
    for (const QString &entry : entries) {
        const Problem problem = parseProblem(entry);
        if (problem.relation.isEmpty() && problem.statement.isEmpty()) continue;
        const QString key = problem.relation + QLatin1Char('|') + problem.modId +
                            QLatin1Char('|') + problem.statement;
        if (seen.contains(key)) continue;
        seen.insert(key);
        result.problems.append(problem);
    }
    return result;
}

}  // namespace AgentFabricResolution
