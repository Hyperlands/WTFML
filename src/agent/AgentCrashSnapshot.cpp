/**
 * @file AgentCrashSnapshot.cpp
 * @brief 崩溃文本解析与快照组装（见 .hpp）。
 */

#include "AgentCrashSnapshot.hpp"

#include "AgentFabricResolution.hpp"

#include "AgentMixinOwnership.hpp"

#include <QCryptographicHash>
#include <QDateTime>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QRegularExpression>
#include <QSet>

#include <algorithm>

namespace {

constexpr int kMaxCauseChain = 8;
constexpr int kMaxStackClasses = 40;
constexpr int kMaxSuspects = 8;
constexpr int kMaxRulesInReport = 8;
constexpr int kMaxRecommendations = 8;
constexpr int kMaxFailureRegionChars = 8000;
constexpr int kMaxExcerptChars = 400;
constexpr int kMaxModList = 2000;
constexpr int kMaxModLoadingFailures = 20;
constexpr int kMaxMissingPaths = 20;

/// Minecraft 日志行头：`[12:00:00] [main/ERROR]: `（第三段 `[Mixin]` 之类可有可无）。
QString logPayload(const QString &line) {
    static const QRegularExpression prefix(
        QStringLiteral(R"(^\[\d{2}:\d{2}:\d{2}(?:\.\d+)?\]\s*\[[^\]]+\](?:\s*\[[^\]]*\])?\s*:?\s?)"));
    const auto match = prefix.match(line);
    if (match.hasMatch()) return line.mid(match.capturedLength());
    return line;
}

/// 全限定名形态的异常类型；裸词不认（崩溃报告里到处是普通单词）。
/// 注意 `java.lang.Exception` / `java.lang.Error` 这类简单类名本身就是后缀的情况也要认得。
QString exceptionType(const QString &text) {
    static const QRegularExpression pattern(QStringLiteral(
        R"(^([A-Za-z_$][\w$]*(?:\.[\w$]+)*\.(?:[\w$]*(?:Exception|Error|Throwable|Failure)))(?=[\s:;(]|$))"));
    const auto match = pattern.match(text.trimmed());
    return match.hasMatch() ? match.captured(1) : QString();
}

bool looksLikeReportHeader(const QString &trimmed) {
    return trimmed.startsWith(QStringLiteral("----")) || trimmed.startsWith(QStringLiteral("//")) ||
           trimmed.startsWith(QStringLiteral("Time:")) ||
           trimmed.startsWith(QStringLiteral("Description:")) ||
           trimmed.startsWith(QStringLiteral("--")) || trimmed.isEmpty();
}

bool looksLikeSectionBreak(const QString &trimmed) {
    return trimmed.startsWith(QStringLiteral("--")) || trimmed.startsWith(QStringLiteral("Details:"));
}

QString firstToken(const QString &text) {
    const QStringList parts = text.trimmed().split(QLatin1Char(' '), Qt::SkipEmptyParts);
    return parts.isEmpty() ? QString() : parts.constFirst();
}

QString versionFromFabricEntry(const QString &rest) {
    const QStringList parts = rest.split(QLatin1Char(' '), Qt::SkipEmptyParts);
    if (parts.isEmpty()) return QString();
    const QString last = parts.constLast();
    if (!last.isEmpty() && last.at(0).isDigit()) return last;
    return QString();
}

QString nameFromFabricEntry(const QString &rest) {
    const QStringList parts = rest.split(QLatin1Char(' '), Qt::SkipEmptyParts);
    if (parts.isEmpty()) return QString();
    const QString last = parts.constLast();
    if (last.at(0).isDigit()) {
        QStringList kept = parts;
        kept.removeLast();
        return kept.join(QLatin1Char(' '));
    }
    return rest.trimmed();
}

void addUnique(QStringList *list, const QString &value, int limit) {
    if (value.isEmpty() || list->size() >= limit) return;
    if (list->contains(value)) return;
    list->append(value);
}

/// `Suspected Mods: a (A 1.0), b (B 2.0)` → `a`、`b`。跳过 `NONE` / `UNKNOWN` 占位词。
QStringList splitSuspectedMods(const QString &value) {
    QStringList result;
    for (const QString &part : value.split(QLatin1Char(','), Qt::SkipEmptyParts)) {
        QString id = part.trimmed();
        const int paren = id.indexOf(QStringLiteral(" ("));
        if (paren > 0) id = id.left(paren);
        id = id.trimmed();
        if (id.isEmpty() || id.compare(QStringLiteral("none"), Qt::CaseInsensitive) == 0 ||
            id.compare(QStringLiteral("unknown"), Qt::CaseInsensitive) == 0) {
            continue;
        }
        result.append(id);
    }
    return result;
}

void parseModFailureRequirement(AgentCrashSnapshot::ModLoadingFailure *item) {
    if (item == nullptr || item->failureMessage.isEmpty()) return;
    static const QRegularExpression requiresPattern(
        QStringLiteral(R"(Mod\s+([A-Za-z0-9_.\-]+)\s+requires\s+([A-Za-z0-9_.\-]+)\s+([^\r\n;]+))"),
        QRegularExpression::CaseInsensitiveOption);
    const auto req = requiresPattern.match(item->failureMessage);
    if (req.hasMatch()) {
        if (item->modId.isEmpty()) item->modId = req.captured(1).trimmed();
        item->requiredModId = req.captured(2).trimmed();
        item->requiredRange = req.captured(3).trimmed();
    }
    static const QRegularExpression currentPattern(
        QStringLiteral(R"(Currently,\s+([A-Za-z0-9_.\-]+)\s+is\s+([^\r\n;]+))"),
        QRegularExpression::CaseInsensitiveOption);
    const auto cur = currentPattern.match(item->failureMessage);
    if (cur.hasMatch()) {
        if (item->requiredModId.isEmpty()) item->requiredModId = cur.captured(1).trimmed();
        item->currentVersion = cur.captured(2).trimmed();
    }
}

bool isWordChar(QChar ch) {
    return ch.isLetterOrNumber() || ch == QLatin1Char('_') || ch == QLatin1Char('-') ||
           ch == QLatin1Char('.');
}

/// 按单词边界找；`core` 不该命中 `net.minecraft.core.BlockPos` 里的那一段。
bool wordContains(const QString &text, const QString &word) {
    if (word.isEmpty() || text.isEmpty()) return false;
    int index = text.indexOf(word, 0, Qt::CaseInsensitive);
    while (index >= 0) {
        const bool leftOk = index == 0 || !isWordChar(text.at(index - 1));
        const int end = index + word.size();
        const bool rightOk = end >= text.size() || !isWordChar(text.at(end));
        if (leftOk && rightOk) return true;
        index = text.indexOf(word, index + 1, Qt::CaseInsensitive);
    }
    return false;
}

/// 加载器/自带的“模组”：它们出现在栈里不代表用户装的东西有问题。
bool isPlatformModId(const QString &modId) {
    static const QStringList ids{
        QStringLiteral("minecraft"),     QStringLiteral("forge"),
        QStringLiteral("neoforge"),      QStringLiteral("fabricloader"),
        QStringLiteral("fabric-loader"), QStringLiteral("fabric-api"),
        QStringLiteral("quilt_loader"),  QStringLiteral("mixinextras"),
        QStringLiteral("java"),          QStringLiteral("mcp")};
    return ids.contains(modId.toLower());
}

/// `ruleIds` 里有没有这条（结构化解析器塞进去的那条判据用）。
bool containsRuleId(const QJsonArray &ids, const QString &id) {
    for (const QJsonValue &value : ids) {
        if (value.toString() == id) return true;
    }
    return false;
}

struct SuspectDraft {
    QString modId;
    int tier = 3;  ///< 1 = stack frame，2 = mixin config，3 = 仅提及
    QString detail;
};

void addSuspect(QHash<QString, SuspectDraft> *drafts, QList<QString> *order, const QString &modId,
                int tier, const QString &detail) {
    const QString key = modId.toLower();
    if (key.isEmpty()) return;
    auto it = drafts->find(key);
    if (it != drafts->end()) {
        if (tier < it->tier) {
            it->tier = tier;
            it->detail = detail;
        }
        return;
    }
    SuspectDraft draft;
    draft.modId = modId;
    draft.tier = tier;
    draft.detail = detail;
    drafts->insert(key, draft);
    order->append(key);
}

double rounded(double value) {
    return qRound(value * 100.0) / 100.0;
}

/// 缺失路径归一：保留 `libraries/...` 相对路径或 maven 坐标，去掉盘符与用户目录。
QString normalizeMissingPath(QString token) {
    token = token.trimmed();
    while (token.size() >= 2 &&
           ((token.startsWith(QLatin1Char('"')) && token.endsWith(QLatin1Char('"'))) ||
            (token.startsWith(QLatin1Char('\'')) && token.endsWith(QLatin1Char('\''))))) {
        token = token.mid(1, token.size() - 2).trimmed();
    }
    if (token.isEmpty()) return {};
    token.replace(QLatin1Char('\\'), QLatin1Char('/'));

    // maven 坐标 `group:artifact:version[:classifier]`：不含 `/`，至少两个冒号，
    // 且第二格不是盘符的 `C:`。
    const int colons = int(token.count(QLatin1Char(':')));
    const bool looksLikeDrive =
        token.size() >= 2 && token.at(0).isLetter() && token.at(1) == QLatin1Char(':');
    if (!token.contains(QLatin1Char('/')) && colons >= 2 && !looksLikeDrive) {
        return token;
    }

    const int librariesAt = token.indexOf(QStringLiteral("/libraries/"), 0, Qt::CaseInsensitive);
    if (librariesAt >= 0) {
        return QStringLiteral("libraries/") + token.mid(librariesAt + 11);
    }
    if (token.startsWith(QStringLiteral("libraries/"), Qt::CaseInsensitive)) {
        return QStringLiteral("libraries/") + token.mid(10);
    }

    token.remove(QRegularExpression(QStringLiteral(R"(^[A-Za-z]:/+)")));
    while (token.startsWith(QLatin1Char('/'))) token.remove(0, 1);
    // 仍像绝对用户目录（含用户名）：退到文件名，不把目录结构带出去。
    if (token.startsWith(QStringLiteral("Users/"), Qt::CaseInsensitive) ||
        token.startsWith(QStringLiteral("home/"), Qt::CaseInsensitive)) {
        const QString name = QFileInfo(token).fileName();
        return name.isEmpty() ? QString() : name;
    }
    return token;
}

QStringList parseMissingPaths(const QString &text) {
    static const QRegularExpression marker(
        QStringLiteral(R"(invalid paths argument,\s*contained no existing paths\s*:?)"),
        QRegularExpression::CaseInsensitiveOption);
    const auto match = marker.match(text);
    if (!match.hasMatch()) return {};
    QString rest = text.mid(match.capturedEnd());
    int start = 0;
    while (start < rest.size() && rest.at(start).isSpace()) ++start;
    rest = rest.mid(start);
    QString blob;
    if (rest.startsWith(QLatin1Char('['))) {
        const int close = rest.indexOf(QLatin1Char(']'), 1);
        if (close > 0 && close <= 8192) {
            blob = rest.mid(1, close - 1);
        } else {
            const int lineEnd = rest.indexOf(QLatin1Char('\n'));
            blob = lineEnd < 0 ? rest.mid(1) : rest.mid(1, lineEnd - 1);
        }
    } else {
        const int lineEnd = rest.indexOf(QLatin1Char('\n'));
        blob = lineEnd < 0 ? rest : rest.left(lineEnd);
    }
    QStringList out;
    const QStringList tokens = blob.split(QRegularExpression(QStringLiteral("[,,\\r\\n]")));
    for (const QString &raw : tokens) {
        const QString normalized = normalizeMissingPath(raw);
        if (!normalized.isEmpty() && !out.contains(normalized)) {
            out.append(normalized);
            if (out.size() >= kMaxMissingPaths) break;
        }
    }
    return out;
}

}  // namespace

namespace AgentCrashSnapshot {

Parsed parse(const QString &text, bool truncated) {
    Parsed parsed;
    parsed.rawText = text;
    parsed.truncated = truncated;
    parsed.totalBytes = text.toUtf8().size();
    const QStringList lines = text.split(QLatin1Char('\n'));
    parsed.totalLines = int(lines.size());

    const QString lower = text.toLower();
    if (lower.contains(QStringLiteral("---- minecraft crash report ----"))) {
        parsed.kind = QStringLiteral("crash-report");
    } else if (lower.contains(
                   QStringLiteral("a fatal error has been detected by the java runtime environment")) ||
               lower.contains(QStringLiteral("hs_err_pid")) ||
               lower.contains(QStringLiteral("exception_access_violation"))) {
        parsed.kind = QStringLiteral("native-log");
    } else {
        parsed.kind = QStringLiteral("game-log");
    }

    // 加载器：先认 NeoForge/Quilt，再认 Fabric，最后认 Forge（NeoForge 报告里也有 forge 字样）。
    if (lower.contains(QStringLiteral("neoforge"))) {
        parsed.environment.loader = QStringLiteral("neoforge");
    } else if (lower.contains(QStringLiteral("quilt_loader")) ||
               lower.contains(QStringLiteral("quilt-loader"))) {
        parsed.environment.loader = QStringLiteral("quilt");
    } else if (lower.contains(QStringLiteral("fabric-loader")) ||
               lower.contains(QStringLiteral("fabric mods:")) ||
               lower.contains(QStringLiteral("net.fabricmc"))) {
        parsed.environment.loader = QStringLiteral("fabric");
    } else if (lower.contains(QStringLiteral("net.minecraftforge")) ||
               lower.contains(QStringLiteral("cpw.mods")) ||
               lower.contains(QStringLiteral("mod list:"))) {
        parsed.environment.loader = QStringLiteral("forge");
    }

    bool inModList = false;
    bool inFabricMods = false;
    bool inLogModList = false;
    bool inModFailureSection = false;
    bool inFailureMessage = false;
    AgentCrashSnapshot::ModLoadingFailure currentModFailure;
    bool failureStarted = false;
    bool failureClosed = false;
    QString failure;
    QSet<QString> stackSeen;

    const auto flushModFailure = [&]() {
        if (!inModFailureSection) return;
        inModFailureSection = false;
        inFailureMessage = false;
        currentModFailure.failureMessage = currentModFailure.failureMessage.trimmed();
        if (currentModFailure.failureMessage.isEmpty() ||
            parsed.modLoadingFailures.size() >= kMaxModLoadingFailures) {
            currentModFailure = {};
            return;
        }
        parseModFailureRequirement(&currentModFailure);
        parsed.modLoadingFailures.append(currentModFailure);
        const QString summaryLine =
            QStringLiteral("MOD %1: %2").arg(currentModFailure.modId, currentModFailure.failureMessage);
        if (failure.size() + summaryLine.size() + 1 <= kMaxFailureRegionChars) {
            failure += summaryLine;
            failure += QLatin1Char('\n');
        }
        currentModFailure = {};
    };

    static const QRegularExpression modSectionPattern(
        QStringLiteral(R"(^--\s*MOD\s+([A-Za-z0-9_.\-]+)\s*--$)"),
        QRegularExpression::CaseInsensitiveOption);

    for (const QString &raw : lines) {
        QString line = raw;
        if (line.endsWith(QLatin1Char('\r'))) line.chop(1);
        const QString payload = logPayload(line);
        const QString trimmed = payload.trimmed();
        if (trimmed.isEmpty()) {
            inFailureMessage = false;
            continue;
        }

        // Forge/NeoForge FML 模组加载失败块：`-- MOD <modid> --`
        const auto modSection = modSectionPattern.match(trimmed);
        if (modSection.hasMatch()) {
            flushModFailure();
            inModFailureSection = true;
            inFailureMessage = false;
            currentModFailure = {};
            currentModFailure.modId = modSection.captured(1).trimmed();
        } else if (inModFailureSection) {
            if (trimmed.startsWith(QStringLiteral("--"))) {
                flushModFailure();
            } else if (trimmed.startsWith(QStringLiteral("Failure message:"))) {
                currentModFailure.failureMessage = trimmed.mid(16).trimmed();
                inFailureMessage = true;
            } else if (trimmed.startsWith(QStringLiteral("Mod Version:"))) {
                currentModFailure.modVersion = trimmed.mid(12).trimmed();
                inFailureMessage = false;
            } else if (trimmed.startsWith(QStringLiteral("Details:")) ||
                       trimmed.startsWith(QStringLiteral("Mod File:")) ||
                       trimmed.startsWith(QStringLiteral("Mod Issue URL:")) ||
                       trimmed.startsWith(QStringLiteral("Exception message:")) ||
                       trimmed.startsWith(QStringLiteral("Stacktrace:"))) {
                inFailureMessage = false;
            } else if (inFailureMessage) {
                if (!currentModFailure.failureMessage.isEmpty()) {
                    currentModFailure.failureMessage += QStringLiteral(" ; ");
                }
                currentModFailure.failureMessage += trimmed;
            }
        }

        // 失败区只到下一个 "-- " 段之前：报告尾部的模组清单不算"在这段失败里提到过"。
        if (failureStarted && !failureClosed) {
            if (trimmed.startsWith(QStringLiteral("--"))) {
                failureClosed = true;
            } else if (failure.size() < kMaxFailureRegionChars) {
                failure += trimmed;
                failure += QLatin1Char('\n');
            }
        }

        // ---- 环境 ----
        if (trimmed.startsWith(QStringLiteral("Minecraft Version:"))) {
            parsed.environment.minecraftVersion = firstToken(trimmed.mid(18));
        } else if (trimmed.startsWith(QStringLiteral("Java Version:"))) {
            const QString value = trimmed.mid(13).trimmed();
            const QString number = firstToken(value);
            const QStringList parts = number.split(QRegularExpression(QStringLiteral("[._]")));
            if (!parts.isEmpty()) {
                if (parts.constFirst() == QStringLiteral("1") && parts.size() > 1) {
                    parsed.environment.javaMajor = parts.at(1).toInt();
                } else {
                    parsed.environment.javaMajor = parts.constFirst().toInt();
                }
            }
        } else if (trimmed.startsWith(QStringLiteral("Description:")) && parsed.description.isEmpty()) {
            parsed.description = trimmed.mid(12).trimmed();
        }

        // ---- 模组清单 ----
        if (trimmed == QStringLiteral("Mod List:") || trimmed.startsWith(QStringLiteral("Mod List:"))) {
            inModList = true;
            inFabricMods = false;
            continue;
        }
        if (trimmed == QStringLiteral("Fabric Mods:") || trimmed.startsWith(QStringLiteral("Fabric Mods:"))) {
            inFabricMods = true;
            inModList = false;
            continue;
        }
        if (looksLikeSectionBreak(trimmed)) {
            inModList = false;
            inFabricMods = false;
            continue;
        }
        const bool indented = line.startsWith(QLatin1Char('\t')) || line.startsWith(QStringLiteral("    "));
        // 日志里的模组清单（Fabric/Quilt 启动时打的 `Loading N mods:` + `- modid version`）。
        static const QRegularExpression loadingMods(
            QStringLiteral(R"(^Loading \d+ mods:)"));
        if (!inLogModList && loadingMods.match(trimmed).hasMatch()) {
            inLogModList = true;
            inModList = false;
            inFabricMods = false;
            continue;
        }
        if (inLogModList) {
            if (trimmed.startsWith(QStringLiteral("- "))) {
                const QStringList parts = trimmed.mid(2).split(QLatin1Char(' '), Qt::SkipEmptyParts);
                if (!parts.isEmpty() && parsed.modList.size() < kMaxModList) {
                    ModEntry entry;
                    entry.modId = parts.constFirst();
                    if (parts.size() > 1) entry.version = parts.at(1);
                    parsed.modList.append(entry);
                }
                continue;
            }
            inLogModList = false;
        }
        if (inModList) {
            if (trimmed.contains(QLatin1Char('|'))) {
                const QStringList parts = trimmed.split(QLatin1Char('|'));
                if (parts.size() >= 4 && parsed.modList.size() < kMaxModList) {
                    ModEntry entry;
                    entry.fileName = parts.at(0).trimmed();
                    entry.name = parts.at(1).trimmed();
                    entry.modId = parts.at(2).trimmed();
                    entry.version = parts.at(3).trimmed();
                    if (!entry.modId.isEmpty()) parsed.modList.append(entry);
                }
                continue;
            }
            if (!indented) inModList = false;
        }
        if (inFabricMods) {
            const int colon = trimmed.indexOf(QLatin1Char(':'));
            if (indented && colon > 0 && parsed.modList.size() < kMaxModList) {
                ModEntry entry;
                entry.modId = trimmed.left(colon).trimmed();
                const QString rest = trimmed.mid(colon + 1).trimmed();
                entry.name = nameFromFabricEntry(rest);
                entry.version = versionFromFabricEntry(rest);
                parsed.modList.append(entry);
                continue;
            }
            if (!indented) inFabricMods = false;
        }

        // ---- 头部 Suspected Mods ----
        if (trimmed.startsWith(QStringLiteral("Suspected Mods:"))) {
            for (const QString &id : splitSuspectedMods(trimmed.mid(15))) {
                addUnique(&parsed.suspectedMods, id, kMaxSuspects);
            }
        }

        // ---- 异常链 ----
        if (trimmed.startsWith(QStringLiteral("Caused by:"))) {
            const QString type = exceptionType(trimmed.mid(10));
            if (!type.isEmpty()) {
                addUnique(&parsed.causeChain, type, kMaxCauseChain);
                failureStarted = true;
            }
        } else if (!failureStarted && !looksLikeReportHeader(trimmed) &&
                   !trimmed.startsWith(QStringLiteral("at "))) {
            const QString type = exceptionType(trimmed);
            if (!type.isEmpty() && parsed.exception.isEmpty()) {
                parsed.exception = type;
                parsed.causeChain.prepend(type);
                failureStarted = true;
            }
        }

        // ---- 栈帧 ----
        if (trimmed.startsWith(QStringLiteral("at "))) {
            const int paren = trimmed.indexOf(QLatin1Char('('));
            const QString frame = paren > 3 ? trimmed.mid(3, paren - 3).trimmed()
                                            : trimmed.mid(3).trimmed();
            if (!frame.isEmpty() && stackSeen.size() < kMaxStackClasses &&
                !stackSeen.contains(frame)) {
                stackSeen.insert(frame);
                parsed.stackClasses.append(frame);
            }
        }

        // ---- mixin ----
        static const QRegularExpression mixinModPattern(
            QStringLiteral(R"(Mixin apply for mod ([A-Za-z0-9_.\-]+) failed)"),
            QRegularExpression::CaseInsensitiveOption);
        const auto mixinMod = mixinModPattern.match(trimmed);
        if (mixinMod.hasMatch()) {
            addUnique(&parsed.mixinMods, mixinMod.captured(1), kMaxSuspects);
        }
        static const QRegularExpression mixinConfigPattern(
            QStringLiteral(R"(([A-Za-z0-9_.\-]+\.mixins?\.json))"),
            QRegularExpression::CaseInsensitiveOption);
        auto configIt = mixinConfigPattern.globalMatch(trimmed);
        while (configIt.hasNext() && parsed.mixinConfigs.size() < kMaxSuspects) {
            const auto match = configIt.next();
            addUnique(&parsed.mixinConfigs, match.captured(1), kMaxSuspects);
        }
    }
    flushModFailure();

    parsed.failureRegion = failure.left(kMaxFailureRegionChars);
    parsed.missingPaths = parseMissingPaths(text);

    // 加载器版本只在能确定归属时取；Forge 从 `forge-1.20.1-47.3.0-universal.jar` 里取第二段。
    // 版本号只吃数字段（`0.19.5`），避免把 `fabric-loader-0.19.5.jar` 的点当成版本尾巴。
    static const QRegularExpression fabricVersion(
        QStringLiteral(R"(fabric-loader-([0-9]+(?:\.[0-9]+)*))"),
        QRegularExpression::CaseInsensitiveOption);
    const auto fabricMatch = fabricVersion.match(text);
    if (fabricMatch.hasMatch()) parsed.environment.loaderVersion = fabricMatch.captured(1);
    if (parsed.environment.loader == QStringLiteral("neoforge")) {
        static const QRegularExpression neoVersion(
            QStringLiteral(R"(neoforge-([0-9]+(?:\.[0-9]+)*))"),
            QRegularExpression::CaseInsensitiveOption);
        const auto neoMatch = neoVersion.match(text);
        if (neoMatch.hasMatch()) parsed.environment.loaderVersion = neoMatch.captured(1);
    }
    if (parsed.environment.loader == QStringLiteral("forge")) {
        static const QRegularExpression forgeJar(
            QStringLiteral(R"(forge-\d[\d.]*-([0-9]+(?:\.[0-9]+)*)(?:-universal)?\.jar)"),
            QRegularExpression::CaseInsensitiveOption);
        for (const ModEntry &entry : parsed.modList) {
            const auto match = forgeJar.match(entry.fileName);
            if (match.hasMatch()) {
                parsed.environment.loaderVersion = match.captured(1);
                break;
            }
        }
    }
    return parsed;
}

Snapshot build(const SnapshotInput &input) {
    const Parsed &parsed = input.parsed;
    Snapshot snapshot;

    Environment environment = parsed.environment;
    if (environment.minecraftVersion.isEmpty()) {
        environment.minecraftVersion = input.fallback.minecraftVersion;
    }
    if (environment.loader.isEmpty()) environment.loader = input.fallback.loader.toLower();
    if (environment.loaderVersion.isEmpty()) environment.loaderVersion = input.fallback.loaderVersion;
    while (environment.loaderVersion.endsWith(QLatin1Char('.'))) environment.loaderVersion.chop(1);
    if (environment.javaMajor <= 0 && input.fallback.javaMajor > 0) {
        environment.javaMajor = input.fallback.javaMajor;
    }

    // 报告陈旧时以当前启动日志为准：规则命中、Fabric 解析和嫌疑版本都从当前这份重算，
    // 不把过期崩溃报告里的规则/版本和当前失败混成一条依据。
    const bool useCurrent = input.reportStale && !input.currentLaunchText.trimmed().isEmpty();
    const QString analysisText = useCurrent ? input.currentLaunchText : parsed.rawText;
    const Parsed currentParsed = useCurrent ? parse(input.currentLaunchText, parsed.truncated) : Parsed{};
    QHash<QString, QString> currentVersions;
    if (useCurrent) {
        for (const ModEntry &entry : currentParsed.modList) {
            if (!entry.modId.isEmpty() && !entry.version.isEmpty()) {
                currentVersions.insert(entry.modId.toLower(), entry.version);
            }
        }
    }

    // Fabric 依赖求解失败是**高度结构化**的一段文本：先结构化解析，别让模型从一大段
    // 普通文本里读。命中时它就是这一份快照的主结论（phase / 规则 / 嫌疑 / 建议都按它定）。
    const AgentFabricResolution::Result fabric = AgentFabricResolution::parse(analysisText);
    if (useCurrent) {
        for (const AgentFabricResolution::Problem &problem : fabric.problems) {
            if (!problem.modId.isEmpty() && !problem.version.isEmpty()) {
                currentVersions.insert(problem.modId.toLower(), problem.version);
            }
        }
    }

    const QList<AgentKnowledge::CrashRule> hits = input.rules.match(analysisText);
    QString phase = QStringLiteral("unknown");
    QString suggestedAction;
    QString primaryRule;
    double baseConfidence = 0.5;
    QStringList recommendedTests;
    QJsonArray ruleIds;
    for (const AgentKnowledge::CrashRule &rule : hits) {
        if (ruleIds.size() < kMaxRulesInReport) ruleIds.append(rule.id);
        if (primaryRule.isEmpty()) {
            primaryRule = rule.id;
            phase = rule.phase;
            baseConfidence = rule.confidence;
            if (!rule.suggestedActions.isEmpty()) suggestedAction = rule.suggestedActions.constFirst();
        }
        for (const QString &test : rule.recommendedTests) {
            if (recommendedTests.size() >= kMaxRecommendations) break;
            if (!recommendedTests.contains(test)) recommendedTests.append(test);
        }
    }
    // ---- 嫌疑模组 ----
    QHash<QString, SuspectDraft> drafts;
    QList<QString> order;
    if (fabric.detected) {
        // 规则表里没有这一条也不要紧：解析器自己就是判据。
        if (ruleIds.size() < kMaxRulesInReport &&
            !containsRuleId(ruleIds, QStringLiteral("FABRIC_MOD_RESOLUTION"))) {
            ruleIds.prepend(QStringLiteral("FABRIC_MOD_RESOLUTION"));
        }
        if (primaryRule.isEmpty()) primaryRule = QStringLiteral("FABRIC_MOD_RESOLUTION");
        if (phase == QLatin1String("unknown")) phase = QStringLiteral("mod_initialization");
        if (suggestedAction.isEmpty()) suggestedAction = QStringLiteral("install_compatible_version");
        if (recommendedTests.size() < kMaxRecommendations &&
            !recommendedTests.contains(QStringLiteral("inspect_mod_declarations"))) {
            recommendedTests.append(QStringLiteral("inspect_mod_declarations"));
        }
        const QStringList ids = fabric.modIds();
        if (!ids.isEmpty()) {
            baseConfidence = qMax(baseConfidence, 0.82);
            const QString required = fabric.requiredIds().join(QStringLiteral(", "));
            addSuspect(&drafts, &order, ids.constFirst(), 1,
                       required.isEmpty()
                           ? QStringLiteral("Fabric 依赖解析失败（Immediate reason）")  // i18n-ignore
                           : QStringLiteral("Fabric 依赖解析失败，要求补 %1").arg(required));  // i18n-ignore
            for (int i = 1; i < ids.size() && i < 4; ++i) {
                addSuspect(&drafts, &order, ids.at(i), 2,
                           QStringLiteral("同一份依赖解析失败里点名"));  // i18n-ignore
            }
        }
    }
    snapshot.matchedRuleIds = [&ruleIds] {
        QStringList ids;
        for (const QJsonValue &value : ruleIds) ids.append(value.toString());
        return ids;
    }();

    const QString stackText = [&parsed] {
        QString text;
        for (const QString &frame : parsed.stackClasses) {
            text += frame;
            text += QLatin1Char('\n');
        }
        return text;
    }();
    for (const QString &modId : parsed.mixinMods) {
        addSuspect(&drafts, &order, modId, 1, QStringLiteral("Mixin apply for mod 语句"));  // i18n-ignore
    }
    for (const ModLoadingFailure &item : parsed.modLoadingFailures) {
        if (!item.requiredModId.isEmpty() && !isPlatformModId(item.requiredModId)) {
            const QString detail =
                item.currentVersion.isEmpty()
                    ? QStringLiteral("%1 要求 %2 %3").arg(item.modId, item.requiredModId, item.requiredRange)  // i18n-ignore
                    : QStringLiteral("%1 要求 %2 %3（当前 %4）").arg(item.modId, item.requiredModId, item.requiredRange, item.currentVersion);  // i18n-ignore
            addSuspect(&drafts, &order, item.requiredModId, 1, detail);
        }
        if (!item.modId.isEmpty() && !isPlatformModId(item.modId)) {
            const int tier = item.requiredModId.isEmpty() ? 1 : 2;
            addSuspect(&drafts, &order, item.modId, tier,
                       QStringLiteral("FML 模组加载失败：%1").arg(item.failureMessage.left(160)));  // i18n-ignore
        }
    }
    for (const QString &config : parsed.mixinConfigs) {
        const QString normalized = AgentMixinOwnership::normalizeConfig(config);
        const QString owner = input.mixinOwners.value(normalized);
        if (!owner.isEmpty()) {
            addSuspect(&drafts, &order, owner, 2, QStringLiteral("mixin 配置 %1").arg(config));  // i18n-ignore
            continue;
        }
        // 读不到归属就标 unknown：不按文件名猜模组。
        addSuspect(&drafts, &order, QStringLiteral("unknown"), 3,
                   QStringLiteral("mixin 配置 %1 无归属声明").arg(config));  // i18n-ignore
    }
    // 失败区文本/栈帧里出现的已装模组：算“被提到/栈帧”，不算根因。
    for (const ModEntry &entry : parsed.modList) {
        if (isPlatformModId(entry.modId)) continue;
        if (!wordContains(parsed.failureRegion, entry.modId)) continue;
        const bool inFrame = wordContains(stackText, entry.modId);
        addSuspect(&drafts, &order, entry.modId, inFrame ? 1 : 3,
                   inFrame ? QStringLiteral("栈帧含该模组")  // i18n-ignore
                            : QStringLiteral("失败区文本提及"));  // i18n-ignore
    }
    for (const QString &modId : parsed.suspectedMods) {
        if (isPlatformModId(modId)) continue;
        addSuspect(&drafts, &order, modId, 3, QStringLiteral("报告头 Suspected Mods"));  // i18n-ignore
    }
    for (const AgentKnowledge::CrashRule &rule : hits) {
        for (const QString &modId : rule.suspects) {
            if (isPlatformModId(modId)) continue;
            addSuspect(&drafts, &order, modId, 3, QStringLiteral("规则 %1 的线索").arg(rule.id));  // i18n-ignore
        }
    }

    struct Row {
        QString modId;
        QString version;
        QString role;
        double confidence = 0.0;
        QString basis;
        int tier = 3;
    };
    QList<Row> rows;
    for (const QString &key : order) {
        const SuspectDraft &draft = drafts.value(key);
        double confidence = baseConfidence;
        QString tierLabel;
        switch (draft.tier) {
        case 1:
            confidence = qMax(0.72, baseConfidence + 0.12);
            tierLabel = QStringLiteral("stack frame");
            break;
        case 2:
            confidence = qMax(0.55, baseConfidence + 0.05);
            tierLabel = QStringLiteral("mixin config");
            break;
        default:
            confidence = qMin(0.4, baseConfidence);
            tierLabel = QStringLiteral("mention only");
            break;
        }
        Row row;
        row.modId = draft.modId;
        if (useCurrent) {
            row.version = currentVersions.value(draft.modId.toLower());
        } else {
            row.version = input.modVersions.value(draft.modId.toLower());
            if (row.version.isEmpty() && draft.modId != QStringLiteral("unknown")) {
                for (const ModEntry &entry : parsed.modList) {
                    if (entry.modId.compare(draft.modId, Qt::CaseInsensitive) == 0) {
                        row.version = entry.version;
                        break;
                    }
                }
            }
        }
        row.role = draft.tier <= 2 ? QStringLiteral("candidate") : QStringLiteral("related");
        row.confidence = rounded(qMin(0.95, confidence));
        row.basis = (primaryRule.isEmpty() ? QStringLiteral("no-rule") : primaryRule) +
                    QStringLiteral(" + ") + tierLabel;
        if (!draft.detail.isEmpty()) {
            row.basis += QStringLiteral(": ") + draft.detail;  // i18n-ignore
        }
        row.tier = draft.tier;
        rows.append(row);
    }
    std::stable_sort(rows.begin(), rows.end(), [](const Row &a, const Row &b) {
        if (a.confidence != b.confidence) return a.confidence > b.confidence;
        return a.modId < b.modId;
    });
    if (rows.size() > kMaxSuspects) rows = rows.mid(0, kMaxSuspects);

    // ---- 证据 ----
    QJsonArray evidence;
    QString modFailuresSummary;
    if (!parsed.modLoadingFailures.isEmpty()) {
        QStringList lines;
        for (const ModLoadingFailure &item : parsed.modLoadingFailures) {
            lines.append(QStringLiteral("%1: %2").arg(item.modId, item.failureMessage));
        }
        modFailuresSummary = lines.join(QStringLiteral("\n"));
    }
    const QString excerptSource =
        !modFailuresSummary.isEmpty() ? modFailuresSummary : parsed.failureRegion;
    const QString excerpt = excerptSource.isEmpty()
                                ? QString()
                                : excerptSource.left(kMaxExcerptChars);
    const QString sha256 = QString::fromLatin1(
        QCryptographicHash::hash(input.parsed.failureRegion.toUtf8(), QCryptographicHash::Sha256)
            .toHex());
    int nextEvidence = input.firstEvidenceIndex + 1;
    const QString sourceEvidenceId = QStringLiteral("E%1").arg(nextEvidence++);
    evidence.append(QJsonObject{
        {QStringLiteral("id"), sourceEvidenceId},
        {QStringLiteral("kind"), parsed.kind},
        {QStringLiteral("source"), input.sourceLabel},
        {QStringLiteral("capturedAt"), QDateTime::currentDateTimeUtc().toString(Qt::ISODate)},
        {QStringLiteral("sha256"), sha256},
        {QStringLiteral("excerpt"), excerpt}});
    QString mappingEvidenceId;
    if (!input.mixinOwners.isEmpty()) {
        mappingEvidenceId = QStringLiteral("E%1").arg(nextEvidence++);
        evidence.append(QJsonObject{
            {QStringLiteral("id"), mappingEvidenceId},
            {QStringLiteral("kind"), QStringLiteral("jar-declaration")},
            {QStringLiteral("source"), QStringLiteral("mods")},
            {QStringLiteral("capturedAt"), QDateTime::currentDateTimeUtc().toString(Qt::ISODate)},
            {QStringLiteral("excerpt"),
             QStringLiteral("%1 个 mixin 配置能由 JAR 声明归属到模组").arg(input.mixinOwners.size())}});  // i18n-ignore
    }

    QJsonArray suspects;
    for (const Row &row : rows) {
        QJsonArray refs{sourceEvidenceId};
        if (row.tier == 2 && !mappingEvidenceId.isEmpty()) refs.append(mappingEvidenceId);
        suspects.append(QJsonObject{
            {QStringLiteral("modId"), row.modId},
            {QStringLiteral("version"), row.version},
            {QStringLiteral("role"), row.role},
            {QStringLiteral("confidence"), row.confidence},
            {QStringLiteral("confidenceBasis"), row.basis},
            {QStringLiteral("evidence"), refs}});
    }

    QJsonArray causeChain;
    for (const QString &type : parsed.causeChain) causeChain.append(type);
    QJsonArray missingPaths;
    for (const QString &path : parsed.missingPaths) missingPaths.append(path);
    QJsonArray recommended;
    for (const QString &test : recommendedTests) recommended.append(test);

    QJsonObject sourceObject{{QStringLiteral("kind"),
                              input.sourceKind.isEmpty() ? parsed.kind : input.sourceKind},  // i18n-ignore
                             {QStringLiteral("label"), input.sourceLabel},
                             {QStringLiteral("reportId"), input.reportId},
                             {QStringLiteral("bytes"),
                              input.bytes > 0 ? input.bytes : parsed.totalBytes},
                             {QStringLiteral("totalLines"), parsed.totalLines}};
    if (input.sourceModifiedAt.isValid()) {
        sourceObject.insert(QStringLiteral("modifiedAt"),
                            input.sourceModifiedAt.toUTC().toString(Qt::ISODate));
    }
    const bool crashDetected =
        input.sourceKind == QStringLiteral("crash-report") ||
        parsed.kind == QStringLiteral("crash-report") ||
        parsed.kind == QStringLiteral("native-log") || !parsed.exception.isEmpty() ||
        !snapshot.matchedRuleIds.isEmpty() || fabric.detected;
    QJsonObject json{
        {QStringLiteral("crashDetected"), crashDetected},
        {QStringLiteral("source"), sourceObject},
        {QStringLiteral("environment"),
         QJsonObject{{QStringLiteral("minecraftVersion"), environment.minecraftVersion},
                     {QStringLiteral("loader"), environment.loader},
                     {QStringLiteral("loaderVersion"), environment.loaderVersion},
                     {QStringLiteral("javaMajor"), environment.javaMajor}}},
        {QStringLiteral("crash"),
         QJsonObject{{QStringLiteral("phase"), phase},
                     {QStringLiteral("description"), parsed.description},
                     {QStringLiteral("exception"), parsed.exception},
                     {QStringLiteral("causeChain"), causeChain},
                     {QStringLiteral("stackFrameCount"), int(parsed.stackClasses.size())},
                     {QStringLiteral("missingPaths"), missingPaths}}},
        {QStringLiteral("suspects"), suspects},
        {QStringLiteral("matchedRules"), ruleIds},
        {QStringLiteral("recommendedTests"), recommended},
        {QStringLiteral("suggestedAction"), suggestedAction},
        // 结构化解析结果：`detected=false` 时不出现，免得让模型以为"没解析到"也是结论。
        {QStringLiteral("fabricResolution"), fabric.toJson()},
        {QStringLiteral("knowledgeVersion"), input.rules.version},
        {QStringLiteral("truncated"), parsed.truncated},
        {QStringLiteral("evidence"), evidence}};
    if (!parsed.modLoadingFailures.isEmpty()) {
        QJsonArray failures;
        for (const ModLoadingFailure &item : parsed.modLoadingFailures) {
            QJsonObject entry{{QStringLiteral("modId"), item.modId},
                              {QStringLiteral("failureMessage"), item.failureMessage}};
            if (!item.modVersion.isEmpty()) entry.insert(QStringLiteral("modVersion"), item.modVersion);
            if (!item.requiredModId.isEmpty()) {
                entry.insert(QStringLiteral("requiredModId"), item.requiredModId);
            }
            if (!item.requiredRange.isEmpty()) {
                entry.insert(QStringLiteral("requiredRange"), item.requiredRange);
            }
            if (!item.currentVersion.isEmpty()) {
                entry.insert(QStringLiteral("currentVersion"), item.currentVersion);
            }
            failures.append(entry);
        }
        json.insert(QStringLiteral("modLoadingFailures"), failures);
    }
    if (!input.rules.problems.isEmpty() || !input.rules.resourceProblem.isEmpty()) {
        QStringList problems = input.rules.problems;
        if (!input.rules.resourceProblem.isEmpty()) problems.prepend(input.rules.resourceProblem);
        if (problems.size() > 5) problems = problems.mid(0, 5);
        json.insert(QStringLiteral("knowledgeProblems"), QJsonArray::fromStringList(problems));
    }
    snapshot.json = json;
    return snapshot;
}

QString crashKey(const QString &instanceId, const QString &reportId, const QDateTime &exitedAt) {
    const QString instance = instanceId.trimmed();
    if (instance.isEmpty()) return QString();
    const QString report = reportId.trimmed();
    if (!report.isEmpty()) return instance + QLatin1Char('|') + report;
    if (exitedAt.isValid()) {
        return instance + QStringLiteral("|exit@") +
               QString::number(exitedAt.toUTC().toSecsSinceEpoch());
    }
    return QString();
}

bool isExitFallbackKey(const QString &key) {
    const int sep = key.indexOf(QLatin1Char('|'));
    return sep > 0 && key.mid(sep + 1).startsWith(QStringLiteral("exit@"));
}

}  // namespace AgentCrashSnapshot
