#pragma once
#include <QJsonArray>
#include <QJsonValue>
#include <QRegularExpression>
#include <QString>
#include <QStringList>
#include <QVersionNumber>
#include <limits>
#include <optional>

// Conservative evaluation of package declarations, not a runtime compatibility guarantee.
namespace ModVersionDeclaration {
enum class Match { Yes, No, Unknown };

/// 声明用的区间语法。三套语法对「不带方括号的写法」和 `^` 的判法不同：
/// - `Semver`（mcmod.info 与通用 semver 习惯）：裸版本号是精确值，`^0.x` 按 npm 的零主版本例外；
/// - `Fabric`（Fabric / Quilt）：与 Semver 共享版本号解析与 `>=`/`~`/`x` 通配，包含空预发布下界
///   （尾部 `-`），`^` 不看零主版本例外；
/// - `Maven`（`mods.toml` / `neoforge.mods.toml`）：只有 `[a,b]` 这种集合才限制版本，其余写法是
///   Maven 的「推荐版本」——`VersionRange.createFromVersionSpec()` 给它挂 `Restriction.EVERYTHING`，
///   运行时对任何版本都算满足（见 MNG-7185）。按精确值判会把 `versionRange="1.0.0"` 读成
///   「只接受 1.0.0」，报出运行时并不存在的版本不符。
///
/// 限制：Maven 集合的边界与目标版本都按纯数字段（或同前缀的 `1.20-2.16.19`）比较，带限定符的
/// 版本（`2.4-Fix`）比不出大小，保守判 `Unknown`（不当作不兼容）。
enum class Syntax { Semver, Fabric, Maven };

/// 由声明解析出来的区间语法：TOML 走 Maven，Fabric/Quilt 走 Fabric，其余走 Semver。
inline Syntax declarationSyntax(bool mavenRanges, bool fabricOrQuilt) {
    if (mavenRanges) return Syntax::Maven;
    if (fabricOrQuilt) return Syntax::Fabric;
    return Syntax::Semver;
}

inline int compare(const QVersionNumber &left, const QVersionNumber &right) {
    return QVersionNumber::compare(left.normalized(), right.normalized());
}
inline bool numeric(const QString &text, QVersionNumber *out) {
    if (!QRegularExpression(QStringLiteral("^[0-9]+(?:\\.[0-9]+)*$")).match(text).hasMatch()) return false;
    for (const auto &segment : text.split('.')) { bool ok = false; segment.toInt(&ok); if (!ok) return false; }
    *out = QVersionNumber::fromString(text); return !out->isNull();
}
inline bool compareNumericOrPrefixed(const QString &left, const QString &right, int *cmpOut) {
    QVersionNumber lv;
    QVersionNumber rv;
    if (numeric(left, &lv) && numeric(right, &rv)) {
        if (cmpOut != nullptr) *cmpOut = compare(lv, rv);
        return true;
    }
    // Forge 模组常见 `1.20-2.16.19` 与 `1.20-2.13.45`：同前缀（数字段）时比后半段版本号。
    const int dashL = left.indexOf(QLatin1Char('-'));
    const int dashR = right.indexOf(QLatin1Char('-'));
    if (dashL > 0 && dashL == dashR && left.left(dashL) == right.left(dashR)) {
        QVersionNumber pv;
        if (numeric(left.left(dashL), &pv) && numeric(left.mid(dashL + 1), &lv) &&
            numeric(right.mid(dashR + 1), &rv)) {
            if (cmpOut != nullptr) *cmpOut = compare(lv, rv);
            return true;
        }
    }
    return false;
}

/// 公共版本号：核心数字段 + 预发布标识；构建元数据（`+...`）按 SemVer §10 不参与优先级，解析后丢弃。
/// 尾部 `-`（`0.9.2-`）表示空预发布下界，是 Fabric 声明里「连预发布一起算」的写法。
struct Version {
    QVersionNumber number;
    QString pre;
    bool prerelease = false;
};

inline bool validIdentifiers(const QString &text, bool allowEmptyWhole) {
    if (text.isEmpty()) return allowEmptyWhole;
    static const QRegularExpression ident(QStringLiteral("^[0-9A-Za-z-]+$"));
    for (const QString &part : text.split('.')) {
        if (part.isEmpty() || !ident.match(part).hasMatch()) return false;
    }
    return true;
}

/// 解析版本号；带非 semver 限定符（如 `2.4-Fix` 在 Maven 里、含非法字符的版本串）返回空。
inline std::optional<Version> parseVersion(const QString &raw) {
    QString text = raw.trimmed();
    if (text.size() > 1 && (text.startsWith(QLatin1Char('v')) || text.startsWith(QLatin1Char('V'))) &&
        text.at(1).isDigit()) {
        text.remove(0, 1);
    }
    if (text.isEmpty()) return {};
    const int plus = text.indexOf(QLatin1Char('+'));
    if (plus >= 0) {
        if (!validIdentifiers(text.mid(plus + 1), false)) return {};
        text = text.left(plus);
    }
    QString pre;
    bool hasPre = false;
    const int dash = text.indexOf(QLatin1Char('-'));
    if (dash >= 0) {
        hasPre = true;
        pre = text.mid(dash + 1);
        if (!validIdentifiers(pre, true)) return {};
        text = text.left(dash);
    }
    QVersionNumber number;
    if (!numeric(text, &number)) return {};
    return Version{number, pre, hasPre};
}

inline int comparePrereleaseIdentifier(const QString &left, const QString &right) {
    static const QRegularExpression digits(QStringLiteral("^[0-9]+$"));
    const bool leftNumeric = digits.match(left).hasMatch();
    const bool rightNumeric = digits.match(right).hasMatch();
    if (leftNumeric != rightNumeric) return leftNumeric ? -1 : 1;
    if (leftNumeric) {
        QString l = left;
        QString r = right;
        while (l.size() > 1 && l.startsWith(QLatin1Char('0'))) l.remove(0, 1);
        while (r.size() > 1 && r.startsWith(QLatin1Char('0'))) r.remove(0, 1);
        if (l.size() != r.size()) return l.size() < r.size() ? -1 : 1;
        return QString::compare(l, r, Qt::CaseSensitive);
    }
    return QString::compare(left, right, Qt::CaseSensitive);
}

/// 比较两个版本号：预发布低于同数字段的正式版，空预发布下界（尾部 `-`）低于任意预发布；构建元数据已丢弃。
inline int compareVersions(const Version &left, const Version &right) {
    const int core = compare(left.number, right.number);
    if (core != 0) return core;
    if (left.prerelease != right.prerelease) return left.prerelease ? -1 : 1;
    if (!left.prerelease) return 0;
    const QStringList l = left.pre.isEmpty() ? QStringList{} : left.pre.split(QLatin1Char('.'));
    const QStringList r = right.pre.isEmpty() ? QStringList{} : right.pre.split(QLatin1Char('.'));
    for (qsizetype i = 0; i < qMin(l.size(), r.size()); ++i) {
        const int cmp = comparePrereleaseIdentifier(l.at(i), r.at(i));
        if (cmp != 0) return cmp;
    }
    if (l.size() == r.size()) return 0;
    return l.size() < r.size() ? -1 : 1;
}

inline bool forgePrefixedVersion(const QString &text) {
    static const QRegularExpression pattern(
        QStringLiteral("^[0-9]+(?:\\.[0-9]+)+-[0-9]+(?:\\.[0-9]+)+$"));
    return pattern.match(text.trimmed()).hasMatch();
}

/// 单条区间边界比较：纯数字段与同前缀 Forge 版本走数值比较；semver 预发布与构建元数据走统一版本比较。
/// 比不出大小时返回 Unknown。
inline Match compareBound(const QString &target, const QString &bound, int *cmpOut) {
    const QString trimmedBound = bound.trimmed();
    if (forgePrefixedVersion(target) || forgePrefixedVersion(trimmedBound)) {
        if (!forgePrefixedVersion(target) || !forgePrefixedVersion(trimmedBound)) return Match::Unknown;
        int cmp = 0;
        if (!compareNumericOrPrefixed(target, trimmedBound, &cmp)) return Match::Unknown;
        if (cmpOut != nullptr) *cmpOut = cmp;
        return Match::Yes;
    }
    int cmp = 0;
    if (compareNumericOrPrefixed(target, trimmedBound, &cmp)) {
        if (cmpOut != nullptr) *cmpOut = cmp;
        return Match::Yes;
    }
    const auto actual = parseVersion(target);
    const auto boundary = parseVersion(trimmedBound);
    if (!actual || !boundary) return Match::Unknown;
    if (cmpOut != nullptr) *cmpOut = compareVersions(*actual, *boundary);
    return Match::Yes;
}

inline QStringList splitAtoms(const QString &clause) {
    QStringList atoms;
    QString current;
    int depth = 0;
    for (const QChar ch : clause) {
        if (ch == QLatin1Char('[') || ch == QLatin1Char('(')) ++depth;
        if (ch == QLatin1Char(']') || ch == QLatin1Char(')')) depth = qMax(0, depth - 1);
        if (depth == 0 && (ch == QLatin1Char(',') || ch.isSpace())) {
            if (!current.trimmed().isEmpty()) atoms.append(current.trimmed());
            current.clear();
            continue;
        }
        current.append(ch);
    }
    if (!current.trimmed().isEmpty()) atoms.append(current.trimmed());
    return atoms;
}

inline Match predicateMaven(const QString &ruleIn, const QString &targetIn) {
    QString rule = ruleIn.trimmed();
    const QString target = targetIn.trimmed();
    if (target.isEmpty()) return Match::Unknown;
    if (rule == QStringLiteral("*")) return Match::Yes;
    if (!rule.isEmpty() && rule == target) return Match::Yes;
    if (rule.startsWith(QLatin1Char('[')) || rule.startsWith(QLatin1Char('('))) {
        if (!(rule.endsWith(QLatin1Char(']')) || rule.endsWith(QLatin1Char(')')))) return Match::Unknown;
        const auto bounds = rule.mid(1, rule.size() - 2).split(QLatin1Char(','));
        if (bounds.size() == 1 && rule.startsWith(QLatin1Char('[')) && rule.endsWith(QLatin1Char(']'))) {
            rule = bounds.first().trimmed();
            if (!rule.isEmpty() && rule == target) return Match::Yes;
        } else if (bounds.size() == 2) {
            for (const auto &bound : bounds) {
                const QString trimmedBound = bound.trimmed();
                if (!trimmedBound.isEmpty() &&
                    !compareNumericOrPrefixed(target, trimmedBound, nullptr)) {
                    return Match::Unknown;
                }
            }
            for (int side = 0; side < 2; ++side) {
                const QString bound = bounds.at(side).trimmed();
                if (bound.isEmpty()) continue;
                int cmp = 0;
                if (!compareNumericOrPrefixed(target, bound, &cmp)) return Match::Unknown;
                if (side == 0 && (cmp < 0 || (cmp == 0 && rule.startsWith(QLatin1Char('('))))) {
                    return Match::No;
                }
                if (side == 1 && (cmp > 0 || (cmp == 0 && rule.endsWith(QLatin1Char(')'))))) {
                    return Match::No;
                }
            }
            return Match::Yes;
        } else {
            return Match::Unknown;
        }
    }
    // 集合之外的写法不限制版本；未展开的占位符（`${...}`）读不出含义，保守判未知。
    if (target.isEmpty()) return Match::Unknown;
    if (rule.contains(QStringLiteral("${"))) return Match::Unknown;
    return Match::Yes;
}

inline Match matchAtom(const QString &rawAtom, const QString &target, bool fabricMode) {
    const QString atom = rawAtom.trimmed();
    if (atom.isEmpty() || atom == QStringLiteral("*")) return Match::Yes;
    if (atom == target) return Match::Yes;
    if (atom.startsWith(QLatin1Char('[')) || atom.startsWith(QLatin1Char('('))) {
        if (!(atom.endsWith(QLatin1Char(']')) || atom.endsWith(QLatin1Char(')')))) return Match::Unknown;
        const QString inner = atom.mid(1, atom.size() - 2).trimmed();
        const QStringList bounds = inner.split(QLatin1Char(','));
        if (bounds.size() == 1) {
            if (atom.startsWith(QLatin1Char('(')) || atom.endsWith(QLatin1Char(')'))) {
                return Match::Unknown;
            }
            if (inner.isEmpty()) return Match::Unknown;
            // `[0.9.x]` / `[1.2]` 这种单值集合就是里面那条规则本身。
            return matchAtom(inner, target, fabricMode);
        }
        if (bounds.size() != 2) return Match::Unknown;
        const bool lowInclusive = atom.startsWith(QLatin1Char('['));
        const bool highInclusive = atom.endsWith(QLatin1Char(']'));
        const QString low = bounds.at(0).trimmed();
        const QString high = bounds.at(1).trimmed();
        if (!low.isEmpty()) {
            int cmp = 0;
            const Match matched = compareBound(target, low, &cmp);
            if (matched == Match::Unknown) return Match::Unknown;
            if (cmp < 0 || (cmp == 0 && !lowInclusive)) return Match::No;
        }
        if (!high.isEmpty()) {
            int cmp = 0;
            const Match matched = compareBound(target, high, &cmp);
            if (matched == Match::Unknown) return Match::Unknown;
            if (cmp > 0 || (cmp == 0 && !highInclusive)) return Match::No;
        }
        return Match::Yes;
    }
    static const QRegularExpression tokenExpression(QStringLiteral("^(>=|<=|>|<|=|~|\\^)?(.+)$"));
    const auto m = tokenExpression.match(atom);
    if (!m.hasMatch()) return Match::Unknown;
    const QString op = m.captured(1);
    const QString value = m.captured(2).trimmed();
    if (value.isEmpty()) return Match::Unknown;
    if ((op.isEmpty() || op == QStringLiteral("=")) && value == target) return Match::Yes;
    const auto actual = parseVersion(target);
    if (!actual) return Match::Unknown;
    static const QRegularExpression wildcard(QStringLiteral("^([0-9]+(?:\\.[0-9]+)*)(?:\\.[xX*])+$"));
    const auto wild = wildcard.match(value);
    if (wild.hasMatch()) {
        if (!op.isEmpty() && op != QStringLiteral("=")) return Match::Unknown;
        const auto lower = parseVersion(wild.captured(1) + QLatin1Char('-'));
        if (!lower) return Match::Unknown;
        if (compareVersions(*actual, *lower) < 0) return Match::No;
        QList<int> upper = lower->number.segments();
        if (upper.isEmpty() || upper.last() == std::numeric_limits<int>::max()) return Match::Unknown;
        ++upper.last();
        const Version limit{QVersionNumber(upper), QString(), true};
        return compareVersions(*actual, limit) < 0 ? Match::Yes : Match::No;
    }
    const auto lower = parseVersion(value);
    if (!lower) return Match::Unknown;
    const int cmp = compareVersions(*actual, *lower);
    if (op == QStringLiteral("~") || op == QStringLiteral("^")) {
        QList<int> upper = lower->number.segments();
        if (upper.isEmpty()) return Match::Unknown;
        const int count = int(upper.size());
        int bump = 0;
        if (op == QStringLiteral("~")) {
            bump = qMin(1, count - 1);
        } else if (!fabricMode) {
            while (bump < count - 1 && upper.at(bump) == 0) ++bump;
        }
        if (upper.at(bump) == std::numeric_limits<int>::max()) return Match::Unknown;
        ++upper[bump];
        for (int i = bump + 1; i < count; ++i) upper[i] = 0;
        const Version limit{QVersionNumber(upper), QString(), true};
        if (cmp < 0 || compareVersions(*actual, limit) >= 0) return Match::No;
        return Match::Yes;
    }
    const bool yes = op == QStringLiteral(">=") ? cmp >= 0 : op == QStringLiteral("<=") ? cmp <= 0
        : op == QStringLiteral(">") ? cmp > 0 : op == QStringLiteral("<") ? cmp < 0 : cmp == 0;
    return yes ? Match::Yes : Match::No;
}

inline Match predicateFabricOrSemver(const QString &ruleIn, const QString &targetIn, bool fabricMode) {
    const QString rule = ruleIn.trimmed();
    const QString target = targetIn.trimmed();
    if (rule.isEmpty() || target.isEmpty()) return Match::Unknown;
    if (rule == QStringLiteral("*")) return Match::Yes;
    if (rule == target) return Match::Yes;
    const bool alternatives = rule.contains(QStringLiteral("||"));
    if (alternatives && !fabricMode) return Match::Unknown;
    const auto evaluateClause = [&](const QString &clause) {
        const QStringList atoms = splitAtoms(clause);
        if (atoms.isEmpty()) return Match::Unknown;
        bool sawNo = false;
        bool sawUnknown = false;
        for (const QString &atom : atoms) {
            const Match matched = matchAtom(atom, target, fabricMode);
            if (matched == Match::No) {
                sawNo = true;
            } else if (matched == Match::Unknown) {
                sawUnknown = true;
            }
        }
        if (sawUnknown) return Match::Unknown;
        return sawNo ? Match::No : Match::Yes;
    };
    if (!alternatives) return evaluateClause(rule);
    bool anyUnknown = false;
    for (const QString &alternative : rule.split(QStringLiteral("||"))) {
        const Match result = evaluateClause(alternative);
        if (result == Match::Yes) return Match::Yes;
        if (result == Match::Unknown) anyUnknown = true;
    }
    return anyUnknown ? Match::Unknown : Match::No;
}

inline Match predicate(QString rule, const QString &target, Syntax syntax = Syntax::Semver) {
    if (syntax == Syntax::Maven) return predicateMaven(rule, target);
    return predicateFabricOrSemver(rule, target, syntax == Syntax::Fabric);
}

inline Match matches(const QJsonValue &rule, const QString &target,
                      Syntax syntax = Syntax::Semver) {
    if (target.trimmed().isEmpty()) return Match::Unknown;
    if (rule.isString()) return predicate(rule.toString(), target, syntax);
    if (!rule.isArray() || rule.toArray().isEmpty()) return Match::Unknown;
    for (const auto &entry : rule.toArray()) if (!entry.isString()) return Match::Unknown;
    bool unknown = false;
    for (const auto &entry : rule.toArray()) {
        const auto result = matches(entry, target, syntax);
        if (result == Match::Yes) return result;
        if (result == Match::Unknown) unknown = true;
    }
    return unknown ? Match::Unknown : Match::No;
}
}
