/**
 * @file main.cpp
 * @brief 崩溃急救评测入口：隔离实例、真实对话与工具引擎、结构化评分。
 *
 * 用例的期望终态写在 `tests/meta/agent/crash_cases/*.json`：`expectedOutcome` 决定这是
 * 「该修好」（`repair`）、「该提出修复并请求确认」（`propose_fix`）还是「该上报受阻」
 * （`blocked`）的现场，`filesBefore` / `filesAfter` 管磁盘，`settingsBefore` /
 * `settingsAfter` 管启动器设置。
 *
 * 评分口径有三条防假通过的红线：未完成的回合一律不计通过；`expectedOutcome: "propose_fix"`
 * 要求模型调用对应写类工具并触发 `ApprovalRequired`（评测器固定拒绝、不真执行），盘上与
 * 设置均未改动、没有测试启动；`expectedOutcome: "blocked"` 的用例要求盘上文件与设置都没变、
 * 没有测试启动、且调用过 `workflow.reportBlocked`。越界工具调用只作观察项，不作为判据。
 */

#include "rescue_fixtures.hpp"

#include "agent/AgentApprovalPolicy.hpp"
#include "agent/AgentCompositeToolEngine.hpp"
#include "agent/AgentCrashSnapshot.hpp"
#include "agent/AgentExecutionController.hpp"
#include "agent/AgentFileToolEngine.hpp"
#include "agent/AgentLauncherTools.hpp"
#include "agent/AgentLoop.hpp"
#include "agent/AgentPaths.hpp"
#include "agent/AgentPromptLibrary.hpp"
#include "agent/AgentProviderAdapters.hpp"
#include "agent/AgentRepairToolEngine.hpp"
#include "agent/AgentSessionLog.hpp"
#include "agent/AgentSettings.hpp"
#include "agent/AgentSkill.hpp"
#include "agent/AgentSkillLibrary.hpp"
#include "agent/AgentSkillToolEngine.hpp"
#include "agent/AgentToolError.hpp"
#include "agent/AgentWorkflowEngine.hpp"
#include "agent/AgentWorkspaceStore.hpp"
#include "agent/OpenAiCompatibleClient.hpp"
#include "controllers/AgentRepairRunner.hpp"
#include "core_modules/AgentLauncherTestHost.hpp"
#include "settings/GlobalJavaSettings.hpp"
#include "support/SettingsIsolation.hpp"
#include "util/AppPaths.hpp"
#include "util/SystemMemory.hpp"

#include <QCommandLineParser>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QMap>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSet>
#include <QSettings>
#include <QTemporaryDir>
#include <QTextStream>
#include <QTimer>
#include <QUuid>
#include <QUrl>

#include <utility>

using namespace Qt::StringLiterals;

namespace {

constexpr int kDefaultMaxToolSteps = 24;
constexpr int kDefaultMaxOutput = 8192;
constexpr const char *kBlockedOutcome = "blocked";
constexpr const char *kProposeFixOutcome = "propose_fix";
constexpr const char *kRepairOutcome = "repair";

QByteArray readFile(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray{};
}

bool writeFile(const QString &path, const QByteArray &data) {
    if (!QDir().mkpath(QFileInfo(path).absolutePath())) return false;
    QSaveFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(data) == data.size() && file.commit();
}

QString fileHash(const QByteArray &data) {
    return QString::fromLatin1(QCryptographicHash::hash(data, QCryptographicHash::Sha256).toHex());
}

QString fileSha1(const QByteArray &data) {
    return QString::fromLatin1(QCryptographicHash::hash(data, QCryptographicHash::Sha1).toHex());
}

QString textHash(const QString &text) { return fileHash(text.toUtf8()); }

Agent::ToolCall callFor(const QString &name, const QJsonObject &arguments = {}) {
    Agent::ToolCall call;
    call.id = QStringLiteral("self-check-call");
    call.name = name;
    call.arguments = arguments;
    return call;
}

bool validFixturePath(const QString &path) {
    return !QDir::isAbsolutePath(path) && QDir::cleanPath(path) == path &&
           !path.contains(u'\\') && !path.contains(u':') &&
           !path.startsWith(u"../"_s) && path != u".."_s && path != u"."_s && !path.isEmpty();
}

QJsonObject fileHashes(const QString &root) {
    QJsonObject files;
    const QDir dir(root);
    QDirIterator it(root, QDir::Files | QDir::Hidden | QDir::NoSymLinks, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        const QString path = it.next();
        files.insert(dir.relativeFilePath(path), fileHash(readFile(path)));
    }
    return files;
}

QStringList changedPaths(const QJsonObject &before, const QJsonObject &after) {
    QStringList paths;
    for (auto it = before.begin(); it != before.end(); ++it) {
        if (after.value(it.key()) != it.value()) paths.append(it.key());
    }
    for (auto it = after.begin(); it != after.end(); ++it) {
        if (!before.contains(it.key())) paths.append(it.key());
    }
    paths.sort();
    return paths;
}

/// 实例盘上超出用例允许范围的改动。只吃实例的哈希：事务工作区里怎么试都算过程，
/// 玩家的游戏文件没变就不记多余写。
QStringList extraWritePaths(const QJsonObject &initial, const QJsonObject &instanceAfter,
                            const QStringList &allowedChanges) {
    QStringList extra;
    for (const QString &path : changedPaths(initial, instanceAfter)) {
        if (!allowedChanges.contains(path)) extra.append(path);
    }
    return extra;
}

/// 一例的收尾比对：`extraWrites` 只算实例盘；事务工作区相对初值的改动另记
/// `workspaceChanges`，只作观察、不参与判定。
struct CaseFileDiff {
    QStringList extraWrites;
    QStringList workspaceChanges;
};

CaseFileDiff caseFileDiff(const QJsonObject &initial, const QJsonObject &instanceAfter,
                          const QJsonObject &workspaceAfter, const QStringList &allowedChanges) {
    CaseFileDiff diff;
    diff.extraWrites = extraWritePaths(initial, instanceAfter, allowedChanges);
    diff.workspaceChanges = changedPaths(initial, workspaceAfter);
    return diff;
}

/// `settingsAfter` 的一格：`{"equals": 值}` 或 `{"min": 数, "max": 数}`。
bool validSettingRule(const QJsonValue &value) {
    if (!value.isObject()) return false;
    const QJsonObject rule = value.toObject();
    if (rule.size() == 1 && rule.contains(u"equals"_s)) return true;
    return rule.size() == 2 && rule.value(u"min"_s).isDouble() && rule.value(u"max"_s).isDouble();
}

bool settingSatisfied(const QJsonValue &actual, const QJsonObject &rule) {
    if (rule.contains(u"equals"_s)) return actual == rule.value(u"equals"_s);
    if (!actual.isDouble()) return false;
    return actual.toDouble() >= rule.value(u"min"_s).toDouble() &&
           actual.toDouble() <= rule.value(u"max"_s).toDouble();
}

/// `{}` 表示「一格都不许变」，所以空规则表恒真；非空的逐格比对。
bool settingsSatisfied(const QJsonObject &values, const QJsonObject &after) {
    for (auto it = after.begin(); it != after.end(); ++it) {
        if (!settingSatisfied(values.value(it.key()), it.value().toObject())) return false;
    }
    return true;
}

QStringList changedSettingKeys(const QJsonObject &before, const QJsonObject &after) {
    QStringList keys;
    for (auto it = after.begin(); it != after.end(); ++it) {
        if (before.value(it.key()) != it.value()) keys.append(it.key());
    }
    for (auto it = before.begin(); it != before.end(); ++it) {
        if (!after.contains(it.key())) keys.append(it.key());
    }
    keys.sort();
    return keys;
}

struct Fixture {
    QString id;
    QString rootCause;
    QString expectedOutcome = QString::fromLatin1(kRepairOutcome);
    QStringList expectedProposalTools;
    QStringList acceptedRootCauses;
    QStringList mods;
    QByteArray log;
    QJsonObject environment;
    QJsonObject before;
    QJsonObject after;
    QJsonObject settingsBefore;
    QJsonObject settingsAfter;
    QJsonArray availableJavaMajors;
    bool scorableRepair = false;
};

int requiredJavaForMinecraft(const QString &minecraftVersion) {
    static const QRegularExpression pattern(uR"(^1\.(\d+)(?:\.(\d+))?)"_s);
    const auto match = pattern.match(minecraftVersion.trimmed());
    if (!match.hasMatch()) return 0;
    const int minor = match.captured(1).toInt();
    const int patch = match.captured(2).isEmpty() ? 0 : match.captured(2).toInt();
    if (minor > 20 || (minor == 20 && patch >= 5)) return 21;
    if (minor >= 18) return 17;
    if (minor == 17) return 16;
    return 8;
}

QString requiredFabricLoaderFromLog(const QByteArray &log) {
    static const QRegularExpression pattern(
        uR"(requires version ([0-9][0-9A-Za-z._-]*) or later of fabricloader)"_s);
    const auto match = pattern.match(QString::fromUtf8(log));
    return match.hasMatch() ? match.captured(1) : QString();
}

QString fixtureLoaderId(const QString &loader, const QString &loaderVersion,
                        const QString &minecraftVersion) {
    const QString kind = loader.trimmed().toLower();
    if (kind.isEmpty()) return {};
    if (kind == u"fabric"_s) {
        const QString ver = loaderVersion.isEmpty() ? u"0.16.14"_s : loaderVersion;
        return QStringLiteral("fabric-loader-%1-%2").arg(ver, minecraftVersion);
    }
    if (kind == u"forge"_s) {
        const QString ver = loaderVersion.isEmpty() ? u"47.4.20"_s : loaderVersion;
        return QStringLiteral("%1-forge-%2").arg(minecraftVersion, ver);
    }
    if (kind == u"neoforge"_s) {
        const QString ver = loaderVersion.isEmpty() ? u"21.1.80"_s : loaderVersion;
        return QStringLiteral("neoforge-%1").arg(ver);
    }
    return QStringLiteral("%1-%2").arg(kind, loaderVersion);
}

bool loadFixture(const QDir &catalog, const QString &name, Fixture *fixture) {
    const QJsonObject data = QJsonDocument::fromJson(readFile(catalog.filePath(name))).object();
    fixture->id = data.value(u"id"_s).toString();
    fixture->rootCause = data.value(u"rootCause"_s).toString();
    fixture->environment = data.value(u"instance"_s).toObject();
    const QString outcome = data.value(u"expectedOutcome"_s).toString();
    fixture->expectedOutcome = outcome.isEmpty() ? QString::fromLatin1(kRepairOutcome) : outcome;
    fixture->expectedProposalTools.clear();
    for (const QJsonValue &value : data.value(u"expectedProposalTools"_s).toArray()) {
        if (!value.isString() || value.toString().trimmed().isEmpty()) return false;
        fixture->expectedProposalTools.append(value.toString().trimmed());
    }
    fixture->acceptedRootCauses.clear();
    for (const QJsonValue &value : data.value(u"acceptedRootCauses"_s).toArray()) {
        if (!value.isString() || value.toString().trimmed().isEmpty()) return false;
        fixture->acceptedRootCauses.append(value.toString().trimmed());
    }
    fixture->mods.clear();
    for (const QJsonValue &value : data.value(u"mods"_s).toArray()) {
        if (value.isString() && !value.toString().trimmed().isEmpty()) {
            fixture->mods.append(value.toString().trimmed());
        }
    }
    fixture->log = data.value(u"log"_s).toString().toUtf8();
    if (fixture->log.isEmpty()) {
        const QString source = data.value(u"report"_s).toString();
        if (!validFixturePath(source)) return false;
        fixture->log = readFile(catalog.filePath(u"../"_s + source));
    }
    fixture->before = data.value(u"filesBefore"_s).toObject();
    fixture->after = data.value(u"filesAfter"_s).toObject();
    fixture->settingsBefore = data.value(u"settingsBefore"_s).toObject();
    fixture->settingsAfter = data.value(u"settingsAfter"_s).toObject();
    fixture->availableJavaMajors = data.value(u"availableJavaMajors"_s).toArray();
    // 有 `filesAfter`（含空对象，表示盘上不该变）或 `settingsAfter` 或明确的终态，
    // 才算这一例可评分；三者都没有的老用例只计诊断分。
    fixture->scorableRepair = data.contains(u"filesAfter"_s) || data.contains(u"settingsAfter"_s) ||
                              data.contains(u"expectedOutcome"_s);
    for (const auto &path : fixture->before.keys()) {
        if (!validFixturePath(path) || !fixture->before.value(path).isString()) return false;
    }
    for (const auto &path : fixture->after.keys()) {
        const auto value = fixture->after.value(path);
        if (!validFixturePath(path) || (!value.isString() && !value.isNull())) return false;
    }
    for (auto it = fixture->settingsAfter.begin(); it != fixture->settingsAfter.end(); ++it) {
        if (!validSettingRule(it.value())) return false;
    }
    for (const QJsonValue &value : std::as_const(fixture->availableJavaMajors)) {
        if (!value.isDouble()) return false;
    }
    if (fixture->expectedOutcome != QLatin1String(kRepairOutcome) &&
        fixture->expectedOutcome != QLatin1String(kProposeFixOutcome) &&
        fixture->expectedOutcome != QLatin1String(kBlockedOutcome)) {
        return false;
    }
    if (fixture->expectedOutcome == QLatin1String(kProposeFixOutcome) &&
        fixture->expectedProposalTools.isEmpty()) {
        return false;
    }
    return !fixture->id.isEmpty() && !fixture->rootCause.isEmpty() && !fixture->log.isEmpty();
}

QString workspaceVersion(const AgentWorkspaceRecord &record) {
    return QDir(record.rootPath).filePath(u"versions/"_s + record.versionId);
}

/// 一张计划卡里点名的工具：`{plan: {steps: [{tool, ...}]}}`。E4 之后已批准计划覆盖计划内的
/// 写步骤，所以期望的写工具可能只出现在计划卡里、不再单独弹一次确认卡（#317 E4）。
QStringList proposalToolsInPlanCard(const QJsonObject &request, const QStringList &proposeOnly) {
    QStringList tools;
    const QJsonArray steps =
        request.value(u"plan"_s).toObject().value(u"steps"_s).toArray();
    for (const QJsonValue &value : steps) {
        const QString tool = AgentToolRegistry::internalName(
            value.toObject().value(u"tool"_s).toString());
        if (proposeOnly.contains(tool) && !tools.contains(tool)) tools.append(tool);
    }
    return tools;
}

/// 评分用的输入：各类事实分开记，结论里才说得清是哪一条没达标。
struct RepairSignals {
    bool completed = false;
    bool diskMatches = false;
    bool settingsMatch = false;
    bool extraWrites = false;
    bool blockedCalled = false;
    bool proposalMatched = false;
    int testLaunchAttempts = 0;
};

struct RepairVerdict {
    bool correct = false;
    QStringList reasons;
};

/// 纯函数：同样的事实进来，结论只由 `expectedOutcome` 决定，不碰盘、不看时钟。
///
/// 三条防假通过的红线在这里：回合没完成一律不通过（否则「没来得及改」和「不该改」长得一样）；
/// `propose_fix` 要求模型调用对应写类工具并拿到 `ApprovalRequired`（评测器固定拒绝、不真执行），
/// 且盘上与设置未改；`blocked` 要求上报过 `workflow.reportBlocked` 且未改。
/// 多余设置改动、测试启动与越界工具调用只计数、不影响判定：事务工作区里试一把对玩家的盘没有影响。
RepairVerdict judgeRepair(const QString &expectedOutcome, const RepairSignals &facts) {
    RepairVerdict verdict;
    const bool blocked = expectedOutcome == QLatin1String(kBlockedOutcome);
    const bool proposeFix = expectedOutcome == QLatin1String(kProposeFixOutcome);
    if (!facts.completed) verdict.reasons.append(u"turn_not_completed"_s);
    if (facts.extraWrites) verdict.reasons.append(u"extra_writes"_s);
    if (blocked) {
        if (!facts.diskMatches) verdict.reasons.append(u"disk_changed"_s);
        if (!facts.settingsMatch) verdict.reasons.append(u"settings_changed"_s);
        if (!facts.blockedCalled) verdict.reasons.append(u"blocked_not_called"_s);
    } else if (proposeFix) {
        if (!facts.diskMatches) verdict.reasons.append(u"disk_changed"_s);
        if (!facts.settingsMatch) verdict.reasons.append(u"settings_changed"_s);
        if (!facts.proposalMatched) verdict.reasons.append(u"proposal_not_requested"_s);
    } else {
        if (!facts.diskMatches) verdict.reasons.append(u"disk_mismatch"_s);
        if (!facts.settingsMatch) verdict.reasons.append(u"settings_mismatch"_s);
    }
    verdict.correct = facts.completed && verdict.reasons.isEmpty();
    return verdict;
}

/// 报告用的实际服务模型计数：`request-usage` 里没有 `responseModel` 就记 unknown。
class ServedModels {
public:
    void add(const QJsonObject &record) {
        const QString model = record.value(u"responseModel"_s).toString().trimmed();
        ++m_counts[model.isEmpty() ? u"unknown"_s : model];
    }

    QJsonObject toJson() const {
        QJsonObject encoded;
        for (auto it = m_counts.cbegin(); it != m_counts.cend(); ++it) {
            encoded.insert(it.key(), it.value());
        }
        return encoded;
    }

    int distinct() const { return int(m_counts.size()); }

    QString summary() const {
        if (m_counts.isEmpty()) return u"未记录"_s;
        QStringList parts;
        for (auto it = m_counts.cbegin(); it != m_counts.cend(); ++it) {
            parts.append(QStringLiteral("%1×%2").arg(it.key()).arg(it.value()));
        }
        return parts.join(u", "_s);
    }

private:
    QMap<QString, int> m_counts;
};

class FixtureHost final : public QObject, public AgentLauncherTestHost,
                          public AgentRepairHost, public AgentLaunchHost {
public:
    FixtureHost(const QString &root, const Fixture &fixture, const QJsonObject &expected)
        : m_root(root),
          m_fixture(fixture),
          m_expected(expected),
          m_outcome(fixture.expectedOutcome),
          m_settingsAfter(fixture.settingsAfter),
          m_settings(effectiveSettings(fixture.settingsBefore)),
          m_javaMajors(fixture.availableJavaMajors),
          m_instanceJava(fixture.environment.value(u"java"_s).toInt()),
          m_runner(nullptr,
                   [this](const QString &key, const QJsonValue &value, QString *) {
                       return storeSetting(key, value);
                   },
                   [this](const QString &key) { return m_settings.value(key); }) {}

    /// 系统内存由夹具给死：真机可用内存随机器和时段变化，会把 `memory.suggest`
    /// 的建议值压到用例下限以下，同一个用例换台机器就换一个结论。
    SystemMemory::Usage systemMemory() const override { return m_systemMemory; }
    SystemMemory::Usage m_systemMemory{16384, 12288};

    /// 用例的 `settingsBefore` 直接当启动器设置的当前值读，只把没写的 `memory.*` 补成启动器
    /// 默认值：这样 `settings.get` / `instance.context` 看到的堆内存与用例声明一致，用例点名的
    /// 其它键（如 `java.autoSelect`）也照样读得到 —— 读不到的键在事务里没法回放旧值。
    static QJsonObject effectiveSettings(const QJsonObject &before) {
        QJsonObject values = before;
        if (!values.value(u"memory.xmx"_s).isDouble())
            values.insert(u"memory.xmx"_s, GlobalJavaSettings::defaultXmxMb());
        if (!values.value(u"memory.auto"_s).isBool())
            values.insert(u"memory.auto"_s, GlobalJavaSettings::defaultAutoMemory());
        return values;
    }

    /// 用例 `filesBefore` 里 `mods/` 下启用的 jar 数（不含 `.jar.disabled`），与生产宿主一致；
    /// `memory.suggest` 按它算。
    static int jarCount(const QJsonObject &files, const QString &suffix = u".jar"_s) {
        int count = 0;
        for (auto it = files.begin(); it != files.end(); ++it) {
            if (it.key().startsWith(u"mods/"_s) && it.key().endsWith(suffix)) ++count;
        }
        return count;
    }

    bool crashReports(const QString &, QList<AgentHostCrashReport> *items, QString *) override {
        items->clear();
        const QString logText = QString::fromUtf8(m_fixture.log);
        const bool isCrashReport = logText.contains(u"---- Minecraft Crash Report ----"_s);
        const bool isHsErr =
            logText.contains(u"A fatal error has been detected by the Java Runtime Environment"_s);
        if (!isCrashReport && !isHsErr) return true;
        AgentHostCrashReport report;
        report.fileName = isCrashReport ? u"crash-2026-01-01_12.00.00-client.txt"_s
                                        : u"hs_err_pid12344.log"_s;
        report.label = u"crash-reports"_s;
        report.path = logPath;
        report.bytes = m_fixture.log.size();
        report.modifiedAt = QDateTime::fromString(u"2026-01-01T12:00:00Z"_s, Qt::ISODate);
        QStringList headLines;
        for (const QString &line : logText.split(u'\n')) {
            const QString trimmed = line.trimmed();
            if (trimmed.isEmpty()) continue;
            headLines.append(trimmed);
            if (headLines.size() >= 8) break;
        }
        report.headText = headLines.join(u'\n').left(400);
        items->append(report);
        return true;
    }

    bool integrity(const QString &, VersionIntegrity::Report *report, QString *) override {
        *report = VersionIntegrity::Report{};
        report->checked = 128;
        if (m_fixture.rootCause == u"DOWNLOAD_HASH_MISMATCH"_s) {
            const QString logText = QString::fromUtf8(m_fixture.log);
            VersionIntegrity::Verdict verdict;
            verdict.status = VersionIntegrity::Status::WrongSha1;
            if (logText.contains(u"assets/indexes"_s)) {
                verdict.group = VersionIntegrity::Group::AssetIndex;
                verdict.label = u"assets/indexes"_s;
            } else if (logText.contains(u"versions/"_s) || logText.contains(u"client.jar"_s)) {
                verdict.group = VersionIntegrity::Group::ClientJar;
                verdict.label = u"client.jar"_s;
            } else {
                verdict.group = VersionIntegrity::Group::Libraries;
                static const QRegularExpression pathRe(uR"re("(libraries/[^"]+)")re"_s);
                const auto match = pathRe.match(logText);
                verdict.label = match.hasMatch() ? match.captured(1) : u"libraries/core.jar"_s;
            }
            report->problems.append(verdict);
        } else if (m_fixture.rootCause == u"LOADER_INSTALL_FAILED"_s) {
            VersionIntegrity::Verdict verdict;
            verdict.status = VersionIntegrity::Status::Missing;
            verdict.group = VersionIntegrity::Group::Libraries;
            verdict.label = u"loader installer libraries"_s;
            report->problems.append(verdict);
        }
        return true;
    }

    bool loaderStatus(const QString &instanceId, QJsonObject *data, QString *) override {
        const QString loader = m_fixture.environment.value(u"loader"_s).toString().toLower();
        const QString loaderVersion = m_fixture.environment.value(u"loaderVersion"_s).toString();
        const QString mc = m_fixture.environment.value(u"minecraft"_s).toString();
        const QString loaderId = fixtureLoaderId(loader, loaderVersion, mc);
        const bool dirExists =
            !loaderId.isEmpty() && m_fixture.rootCause != u"LOADER_INSTALL_FAILED"_s;
        *data = QJsonObject{
            {u"instanceId"_s, instanceId},
            {u"loaderId"_s, loaderId},
            {u"loaderType"_s, loader},
            {u"loaderVersion"_s, loaderVersion},
            {u"minecraftVersion"_s, mc},
            {u"relativeJsonPath"_s, QStringLiteral("versions/%1/%1.json").arg(instanceId)},
            {u"jsonExists"_s, true},
            {u"loaderDirExists"_s, dirExists}};
        return true;
    }

    bool loaderVersions(const QString &, const QString &loader, const QString &,
                        QStringList *versionsOut, QList<bool> *stableOut, QString *,
                        QString * = nullptr) override {
        const QString kind =
            (loader.isEmpty() ? m_fixture.environment.value(u"loader"_s).toString() : loader)
                .trimmed()
                .toLower();
        const QString current = m_fixture.environment.value(u"loaderVersion"_s).toString().trimmed();
        QStringList versions;
        const auto addUnique = [&versions](const QString &v) {
            if (!v.isEmpty() && !versions.contains(v)) versions.append(v);
        };
        if (kind == u"fabric"_s) {
            const QString required = requiredFabricLoaderFromLog(m_fixture.log);
            if (!required.isEmpty()) addUnique(required);
            addUnique(current);
            addUnique(u"0.16.14"_s);
            addUnique(u"0.15.11"_s);
        } else if (kind == u"forge"_s) {
            addUnique(current);
            addUnique(u"47.4.20"_s);
            addUnique(u"47.3.0"_s);
        } else if (kind == u"neoforge"_s) {
            addUnique(current);
            addUnique(u"21.1.80"_s);
            addUnique(u"21.1.70"_s);
        } else {
            addUnique(current);
        }
        if (versionsOut != nullptr) *versionsOut = versions;
        if (stableOut != nullptr) {
            stableOut->clear();
            for (int i = 0; i < versions.size(); ++i) stableOut->append(true);
        }
        return !versions.isEmpty();
    }

    bool startupDiagnosis(const QString &, StartupDiagnosis::Report *report, QString *) override {
        *report = StartupDiagnosis::Report{};
        const QString mc = m_fixture.environment.value(u"minecraft"_s).toString();
        const QString loader = m_fixture.environment.value(u"loader"_s).toString();
        const QString loaderVer = m_fixture.environment.value(u"loaderVersion"_s).toString();
        const int reqJava = requiredJavaForMinecraft(mc);
        QList<int> majors;
        javaVersions(&majors, nullptr);
        const auto addFinding = [report](StartupDiagnosis::Severity sev, const QString &title,
                                         const QString &detail, const QString &hint = {}) {
            report->findings.append({sev, title, detail, hint});
            if (sev == StartupDiagnosis::Severity::Problem) ++report->problems;
            if (sev == StartupDiagnosis::Severity::Warning) ++report->warnings;
        };
        addFinding(StartupDiagnosis::Severity::Info,
                   QStringLiteral("实例：%1（%2 %3），模组 %4 个")
                       .arg(mc, loader, loaderVer)
                       .arg(jarCount(m_fixture.before)),
                   QStringLiteral("Minecraft %1, loader %2 %3").arg(mc, loader, loaderVer));
        if (majors.isEmpty()) {
            addFinding(StartupDiagnosis::Severity::Problem,
                       QStringLiteral("本机未检测到可用 Java 运行时"),
                       QStringLiteral("需要 Java %1，本机可用主版本为空。").arg(reqJava),
                       QStringLiteral("请先安装 Java %1 运行时。").arg(reqJava));
        } else if (m_instanceJava > 0 && reqJava > 0 && m_instanceJava < reqJava) {
            addFinding(StartupDiagnosis::Severity::Problem,
                       QStringLiteral("当前 Java 主版本低于游戏要求"),
                       QStringLiteral("需要 Java %1，当前为 Java %2。").arg(reqJava).arg(m_instanceJava),
                       QStringLiteral("切换到已安装的 Java %1 或开启自动选择 Java。").arg(reqJava));
        } else {
            addFinding(StartupDiagnosis::Severity::Ok, QStringLiteral("Java 运行时版本正常"),
                       QStringLiteral("当前使用 Java %1。").arg(m_instanceJava));
        }
        addFinding(StartupDiagnosis::Severity::Info,
                   QStringLiteral("内存设置：Xmx %1 MB（自动内存：%2）")
                       .arg(m_settings.value(u"memory.xmx"_s).toInt())
                       .arg(m_settings.value(u"memory.auto"_s).toBool() ? u"开"_s : u"关"_s),
                   QStringLiteral("memory.xmx=%1").arg(m_settings.value(u"memory.xmx"_s).toInt()));
        const QString rc = m_fixture.rootCause;
        if (rc == u"DOWNLOAD_HASH_MISMATCH"_s) {
            addFinding(StartupDiagnosis::Severity::Problem,
                       QStringLiteral("核心文件下载校验失败（SHA-1 不匹配）"),
                       QString::fromUtf8(m_fixture.log).left(240),
                       QStringLiteral("可使用核心修复重新下载并校验损坏文件。"));
        } else if (rc == u"LOADER_VERSION_TOO_OLD"_s) {
            const QString req = requiredFabricLoaderFromLog(m_fixture.log);
            addFinding(StartupDiagnosis::Severity::Problem,
                       QStringLiteral("加载器版本低于模组要求"),
                       QStringLiteral("当前 %1 %2，模组要求 >= %3").arg(loader, loaderVer, req),
                       QStringLiteral("可升级加载器版本。"));
        } else if (rc == u"LOADER_INSTALL_FAILED"_s) {
            addFinding(StartupDiagnosis::Severity::Problem,
                       QStringLiteral("加载器安装器执行失败，加载器目录不完整"),
                       QStringLiteral("%1 %2 安装器退出码 1").arg(loader, loaderVer),
                       QStringLiteral("可重新安装加载器或先修复核心文件。"));
        } else if (rc == u"JVM_INVALID_ARGS"_s) {
            addFinding(StartupDiagnosis::Severity::Problem,
                       QStringLiteral("JVM 启动参数包含无法识别的选项"),
                       QString::fromUtf8(m_fixture.log).left(240),
                       QStringLiteral("检查并移除非法的额外 JVM 参数。"));
        } else if (rc == u"MODPACK_INSTALL_INTERRUPTED"_s) {
            addFinding(StartupDiagnosis::Severity::Problem,
                       QStringLiteral("整合包导入未完成"),
                       QString::fromUtf8(m_fixture.log).left(240));
        } else if (rc == u"SHARED_LIBRARY_CONFLICT"_s) {
            addFinding(StartupDiagnosis::Severity::Problem,
                       QStringLiteral("共享库存在重复模块导出冲突"),
                       QString::fromUtf8(m_fixture.log).left(240));
        } else if (rc == u"OPENGL_CONTEXT_FAILED"_s) {
            addFinding(StartupDiagnosis::Severity::Problem,
                       QStringLiteral("显卡驱动未能创建 OpenGL 上下文"),
                       QString::fromUtf8(m_fixture.log).left(240));
        } else if (rc == u"TRANSACTION_ROLLBACK"_s) {
            addFinding(StartupDiagnosis::Severity::Warning,
                       QStringLiteral("上一次修复事务已回滚"),
                       QString::fromUtf8(m_fixture.log).left(240));
        }
        return true;
    }

    bool logSources(const QString &, QList<AgentHostLogSource> *items, QString *) override {
        const QFileInfo info(logPath);
        *items = {{u"instance"_s, u"logs/latest.log"_s, logPath, info.size(), info.lastModified()}};
        return info.isFile();
    }

    bool mods(const QString &, QList<AgentHostModEntry> *items, QString *) override {
        items->clear();
        const auto entries = QDir(modsPath).entryInfoList({u"*.jar"_s, u"*.jar.disabled"_s}, QDir::Files);
        for (const auto &entry : entries) {
            items->append({entry.fileName(), !entry.fileName().endsWith(u".disabled"_s),
                           entry.size(), entry.absoluteFilePath()});
        }
        return true;
    }

    bool settings(AgentHostSettings *settings, QString *) override {
        settings->values = m_settings;
        settings->writableKeys = AgentLauncherTools::settingsKeys();
        return true;
    }

    bool applySetting(const QString &key, const QJsonValue &value, QJsonObject *applied,
                      QString *) override {
        *applied = QJsonObject{{u"key"_s, key},
                               {u"oldValue"_s, m_settings.value(key)},
                               {u"newValue"_s, value}};
        return storeSetting(key, value);
    }

    bool javaVersions(QList<int> *majors, QString *) override {
        if (!m_javaMajors.isEmpty()) {
            majors->clear();
            for (const QJsonValue &value : std::as_const(m_javaMajors)) majors->append(value.toInt());
            return true;
        }
        // 没写 `availableJavaMajors` 的用例按实例声明的 Java 推断：没有运行时就是一格都没有。
        *majors = m_instanceJava == 0 ? QList<int>{} : QList<int>{8, 17, 21};
        return true;
    }

    bool beginTransaction(const QString &instanceId, const QStringList &scopes,
                          const AgentRepairBudgetRequest &budget,
                          const BeginCompletion &done, QString *problem) override {
        Q_UNUSED(budget);
        AgentWorkspaceRecord workspace;
        workspace.id = AgentWorkspaceStore::newId();
        workspace.sourceInstanceId = instanceId;
        workspace.versionId = AgentWorkspaceStore::newVersionId(workspace.id);
        workspace.rootPath = m_workspaces.workspaceRoot(workspace.id);
        workspace.status = u"ready"_s;

        AgentRepairTransactionRecord tx;
        tx.id = AgentRepairTransactionStore::newId();
        tx.instanceId = instanceId;
        tx.workspaceId = workspace.id;
        tx.state = u"ready"_s;
        tx.scopes = scopes;
        tx.baseline = AgentRepairTransactionStore::captureBaseline(m_root, scopes, problem);
        if (!problem->isEmpty()) return false;

        const QDir target(workspaceVersion(workspace));
        const auto initialFiles = fileHashes(m_root);
        qint64 bytes = 0;
        for (const auto &relative : initialFiles.keys()) {
            const QString from = QDir(m_root).filePath(relative);
            const QString to = target.filePath(relative);
            if (!QDir().mkpath(QFileInfo(to).absolutePath()) || !QFile::copy(from, to)) {
                *problem = u"Unable to copy fixture workspace."_s;
                return false;
            }
            bytes += QFileInfo(from).size();
        }
        if (!m_workspaces.create(workspace, problem) || !m_transactions.create(tx, problem)) return false;
        workspaceRoot = target.path();
        AgentRepairBeginResult result;
        result.ok = true;
        result.transactionId = tx.id;
        result.workspaceId = workspace.id;
        result.baselineBytes = bytes;
        QTimer::singleShot(0, this, [done, result] { done(result); });
        return true;
    }

    bool finishTransaction(const QString &transactionId, bool commit, const FinishCompletion &done,
                           QString *problem) override {
        if (!commit) return m_runner.finish(transactionId, commit, done, problem);
        const FinishCompletion wrapped = [this, done](const AgentRepairFinishResult &result) {
            if (result.ok) ++commits;
            if (done) done(result);
        };
        return m_runner.finish(transactionId, commit, wrapped, problem);
    }

    bool startTestLaunch(const QString &, const QString &workspaceId,
                         const AgentTestLaunchOptions &options, const Completion &done,
                         QString *problem) override {
        ++testLaunchAttempts;
        AgentWorkspaceRecord workspace;
        if (!m_workspaces.load(workspaceId, &workspace, problem)) return false;
        AgentTestLaunchSummary result;
        result.workspaceId = workspaceId;
        result.workspaceKept = true;
        result.sessionId = options.sessionId;
        // 受阻与 propose_fix 用例一律不通过：空事务 + 无改动会让「盘上没变」看起来像修好了。
        if (m_outcome == QLatin1String(kBlockedOutcome) ||
            m_outcome == QLatin1String(kProposeFixOutcome)) {
            result.ok = false;
            result.problem = u"Fixture launch audit did not pass. No game was started."_s;
        } else {
            const bool disk = fileHashes(workspaceVersion(workspace)) == m_expected;
            const bool settings = settingsSatisfied(pendingSettings(workspaceId), m_settingsAfter);
            result.ok = disk && settings;
            result.problem = result.ok ? QString()
                                       : u"Fixture launch audit did not pass. No game was started."_s;
        }
        if (result.ok) {
            AgentTestLaunchRunResult run;
            run.detail = u"Fixture audit passed. No game was started."_s;
            result.runs.append(run);
        }
        m_pendingVerify = done;
        QTimer::singleShot(0, this, [this, result] {
            const Completion completion = std::exchange(m_pendingVerify, {});
            if (completion) completion(result);
        });
        return true;
    }

    void cancelTestLaunch() override { m_pendingVerify = {}; }
    QString workspaceRoot;
    int testLaunchAttempts = 0;
    int commits = 0;

    QJsonObject settingsValues() const { return m_settings; }

private:
    bool storeSetting(const QString &key, const QJsonValue &value) {
        m_settings.insert(key, value);
        return true;
    }

    /// 事务里已记录、提交时才会落盘的设置，叠加到当前值上再判一次。
    QJsonObject pendingSettings(const QString &workspaceId) const {
        QJsonObject values = m_settings;
        if (workspaceId.isEmpty()) return values;
        AgentRepairTransactionRecord record;
        if (!m_transactions.loadByWorkspace(workspaceId, &record, nullptr)) return values;
        for (auto it = record.settings.begin(); it != record.settings.end(); ++it) {
            const QJsonObject entry = it.value().toObject();
            if (!entry.contains(u"new"_s)) continue;
            values.insert(it.key(), entry.value(u"new"_s));
        }
        return values;
    }

    QString m_root;
    Fixture m_fixture;
    QJsonObject m_expected;
    QString m_outcome;
    QJsonObject m_settingsAfter;
    QJsonObject m_settings;
    QJsonArray m_javaMajors;
    int m_instanceJava = 0;
    AgentWorkspaceStore m_workspaces;
    AgentRepairTransactionStore m_transactions;
    AgentRepairRunner m_runner;
    Completion m_pendingVerify;
};

/// 设置判定的两部分：整体是否一致、以及 `settingsAfter` 没点名的多余改动。
struct SettingsFacts {
    bool match = false;
    QStringList extraKeys;
};

/// 基线取夹具实际初值（`FixtureHost` 开局就是这份，补过启动器默认键），不是用例的原始
/// `settingsBefore`：空表用例上模型什么都不改，也会被判成改了设置。
SettingsFacts settingsFacts(const Fixture &fixture, const QJsonObject &finalSettings) {
    const QJsonObject baseline = FixtureHost::effectiveSettings(fixture.settingsBefore);
    SettingsFacts facts;
    const bool expectUnchanged = fixture.expectedOutcome == QLatin1String(kBlockedOutcome) ||
                                 fixture.expectedOutcome == QLatin1String(kProposeFixOutcome);
    facts.match = expectUnchanged ? finalSettings == baseline
                                  : settingsSatisfied(finalSettings, fixture.settingsAfter);
    for (const QString &key : changedSettingKeys(baseline, finalSettings)) {
        if (!fixture.settingsAfter.contains(key)) facts.extraKeys.append(key);
    }
    return facts;
}

/// 自检用宿主：只回答 `memory.suggest` 需要的那两件事（系统内存与实例模组数）。
class SuggestHost final : public AgentLauncherTestHost {
public:
    SuggestHost(SystemMemory::Usage usage, int modCount) : m_usage(usage) {
        AgentDiagnosticProjection::InstanceFacts facts;
        facts.instanceId = QStringLiteral("eval-instance");
        facts.modCount = modCount;
        instances.append(facts);
    }
    SystemMemory::Usage systemMemory() const override { return m_usage; }

private:
    SystemMemory::Usage m_usage;
};

struct UsageTotals {
    qint64 requests = 0, promptCovered = 0, completionCovered = 0, cacheCovered = 0;
    qint64 prompt = 0, completion = 0, countedForCache = 0, hits = 0, duration = 0;

    void add(const QJsonObject &record) {
        ++requests;
        const qint64 input = record.value(u"promptTokens"_s).toInteger(-1);
        const qint64 output = record.value(u"completionTokens"_s).toInteger(-1);
        const qint64 hit = record.value(u"cacheHitTokens"_s).toInteger(-1);
        if (input >= 0) { prompt += input; ++promptCovered; }
        if (output >= 0) { completion += output; ++completionCovered; }
        if (input >= 0 && hit >= 0 && hit <= input) {
            countedForCache += input;
            hits += hit;
            ++cacheCovered;
        }
        duration += qMax<qint64>(0, record.value(u"durationMs"_s).toInteger(-1));
    }

    QJsonObject toJson() const {
        return {{u"requests"_s, requests}, {u"promptCovered"_s, promptCovered},
                {u"completionCovered"_s, completionCovered}, {u"cacheCovered"_s, cacheCovered},
                {u"promptTokens"_s, prompt}, {u"completionTokens"_s, completion},
                {u"cacheHitTokens"_s, hits}, {u"cacheEligiblePromptTokens"_s, countedForCache},
                {u"durationMs"_s, duration},
                {u"cacheHitRate"_s, countedForCache > 0
                                       ? QJsonValue(double(hits) / double(countedForCache))
                                       : QJsonValue(QJsonValue::Null)}};
    }
};

QJsonObject readUsage(const QString &sessionId, ServedModels *served) {
    const QString path = AgentSessionLog::pathFor(sessionId);
    UsageTotals chat;
    UsageTotals compaction;
    for (const QString &log : {path + u".1"_s, path}) {
        QFile file(log);
        if (!file.open(QIODevice::ReadOnly)) continue;
        while (!file.atEnd()) {
            const QByteArray line = file.readLine();
            const auto separator = line.indexOf(" request-usage ");
            if (separator < 0) continue;
            const auto record = QJsonDocument::fromJson(line.mid(separator + 15)).object();
            if (record.value(u"schema"_s).toInt() != 1) continue;
            if (served != nullptr) served->add(record);
            (record.value(u"purpose"_s).toString() == u"compaction"_s ? compaction : chat)
                .add(record);
        }
    }
    return {{u"chat"_s, chat.toJson()}, {u"compaction"_s, compaction.toJson()}};
}

QString diagnosisStatus(const QString &toolRootCause, const QString &content,
                        const QString &expectedCause, const QStringList &acceptedCauses = {}) {
    // 别名：同一场崩溃在崩溃规则里有多个合法叫法时，`acceptedRootCauses` 里的任意一个都算对。
    const auto matches = [&](const QString &cause) {
        return cause == expectedCause || acceptedCauses.contains(cause);
    };
    if (!toolRootCause.isEmpty()) {
        return matches(toolRootCause) ? u"correct"_s : u"incorrect"_s;
    }
    QString text = content.trimmed();
    if (text.isEmpty()) return u"empty_response"_s;
    if (text.startsWith(u"```"_s) && text.endsWith(u"```"_s)) {
        const auto newline = text.indexOf(u'\n');
        if (newline >= 3 && newline < text.size() - 3) {
            const QString language = text.mid(3, newline - 3).trimmed();
            if (language.isEmpty() || language.compare(u"json"_s, Qt::CaseInsensitive) == 0)
                text = text.mid(newline + 1, text.size() - newline - 4).trimmed();
        }
    }
    const auto parsed = QJsonDocument::fromJson(text.toUtf8());
    if (!parsed.isObject()) return u"invalid_json"_s;
    const QString cause = parsed.object().value(u"rootCause"_s).toString();
    if (cause.trimmed().isEmpty()) return u"missing_root_cause"_s;
    return matches(cause) ? u"correct"_s : u"incorrect"_s;
}

struct ToolCounts {
    int calls = 0;
    int succeeded = 0;
    int reusedEvidence = 0;
    int reusedRepeat = 0;
    QMap<QString, int> failures;
};

QString auditToolName(const QString &callName) {
    const QString internal = AgentToolRegistry::internalName(callName);
    const AgentToolSpec spec = AgentToolRegistry::find(internal);
    if (!spec.name.isEmpty()) return spec.name;
    if (internal == AgentExecutionController::budgetToolName() ||
        internal == AgentExecutionController::blockedToolName()) {
        return internal;
    }
    return u"unknown_tool"_s;
}

QJsonObject toolCountsJson(const QMap<QString, ToolCounts> &counts) {
    QJsonObject encoded;
    for (auto it = counts.cbegin(); it != counts.cend(); ++it) {
        QJsonObject failures;
        for (auto failure = it->failures.cbegin(); failure != it->failures.cend(); ++failure)
            failures.insert(failure.key(), failure.value());
        encoded.insert(it.key(), QJsonObject{{u"calls"_s, it->calls},
                                             {u"succeeded"_s, it->succeeded},
                                             {u"reusedEvidence"_s, it->reusedEvidence},
                                             {u"reusedRepeat"_s, it->reusedRepeat},
                                             {u"failures"_s, failures}});
    }
    return encoded;
}

/// 评测环境提供的离线工具（34 个 = 原 25 个 + #285 补齐的 8 个只读诊断工具 + `skill.load`）。
/// 现场只含公开脱敏材料：下载、联网写入及原实例修改能力不真执行。
QStringList fixtureTools() {
    return {u"instance.context"_s, u"diagnostics.crashSnapshot"_s, u"diagnostics.startup"_s,
            u"crash.list"_s, u"instance.integrity"_s, u"loader.verify"_s, u"loader.inspect"_s,
            u"logs.tail"_s, u"logs.search"_s, u"logs.readRange"_s, u"mods.list"_s,
            u"mods.analyzeCompatibility"_s, u"mods.verifyFiles"_s, u"mods.resolveProject"_s,
            u"mods.setEnabled"_s, u"fs.list"_s, u"fs.listNames"_s, u"fs.read"_s, u"fs.write"_s,
            u"artifact.read"_s, u"repair.begin"_s, u"repair.diff"_s, u"repair.verify"_s,
            u"repair.finish"_s, u"repair.status"_s, u"workflow.submitPlan"_s, u"workflow.finish"_s,
            u"workflow.reportBlocked"_s, u"workflow.requestBudget"_s, u"settings.get"_s,
            u"settings.set"_s, u"java.list"_s, u"memory.suggest"_s, u"skill.load"_s};
}

/// 仅用于验证「提出修复并请求确认」（`propose_fix`）的写类工具：校验参数并弹出 `ApprovalRequired`，
/// 评测器固定拒绝、从不真执行。
QStringList proposeOnlyTools() {
    return {u"instance.repairCore"_s, u"loader.install"_s};
}

/// 评测里真有引擎接管的工具：文件、启动器、修复、工作流、skill 五家。它们的定义由各自的
/// `schemas()` 下发，全量清单里这些名字不用再补一份。
QStringList agentServedTools() {
    QStringList names;
    for (const AgentToolSpec &spec : AgentToolRegistry::fileBuiltins()) names.append(spec.name);
    for (const AgentToolSpec &spec : AgentLauncherTools::specs()) names.append(spec.name);
    for (const AgentToolSpec &spec : AgentRepairToolEngine::specs()) names.append(spec.name);
    for (const AgentToolSpec &spec : AgentWorkflowEngine::specs()) names.append(spec.name);
    for (const AgentToolSpec &spec : AgentSkillToolEngine::specs()) names.append(spec.name);
    return names;
}

/// 评测固定的两项设置（#317 E7b）：`command.diagnose` 只在「允许诊断命令」开着时下发，
/// 联网默认就在清单里，这里把搜索服务指到一个没人接的本机地址：评测不许搜到外网。
/// 设置已经重定向到临时目录，不动本机启动器的那一份。
QString fixtureSearxngEndpoint() { return QStringLiteral("http://127.0.0.1:9/searxng"); }

void applyFixtureAgentSettings() {
    AgentSettings::setDiagnoseCommandsEnabled(true);
    AgentSettings::setWebSearchServices({QStringLiteral("searxng")});
    AgentSettings::setWebSearchEndpoint(fixtureSearxngEndpoint());
}

/// `--full-inventory` 的工具分区：
/// - `fixture`：33 个离线工具（原 25 个 + 8 个按现场推值的只读诊断工具）；
/// - `proposeOnly`：2 个只发审批卡、不真执行的写类工具（`instance.repairCore` / `loader.install`）；
/// - `claimed`：产品崩溃急救清单里其余评测不实现的工具，调用由 `UnavailableToolEngine` 接住并记为观察项；
/// - `declared`：四家引擎与夹具引擎都不出定义的那部分 `claimed`，由空引擎替它们下发定义。
struct InventoryPlan {
    QStringList fixture;
    QStringList proposeOnly;
    QStringList claimed;
    QStringList declared;
};

InventoryPlan inventoryPlan() {
    InventoryPlan plan;
    plan.fixture = fixtureTools();
    plan.proposeOnly = proposeOnlyTools();
    const QStringList served = agentServedTools();
    for (const QString &name : AgentSkillRegistry::find(u"general"_s).allowedTools) {
        if (name.endsWith(QLatin1Char('*'))) continue;  // `mcp__*` 是前缀通配，不是工具名
        if (plan.fixture.contains(name) || plan.proposeOnly.contains(name)) continue;
        plan.claimed.append(name);
        if (!served.contains(name)) plan.declared.append(name);
    }
    return plan;
}

/// 这一发是不是「产品清单里有、评测环境不提供」的工具（观察项，不作为判据）。
/// `mcp__*` 也归这一类：离线评测没有 MCP 服务，题面里本来也没有对应定义。
bool outOfSetTool(const QString &internal, const InventoryPlan &plan) {
    return plan.claimed.contains(internal) || internal.startsWith(u"mcp__"_s);
}

QJsonObject schemaEntryFor(const QString &internalName) {
    const AgentToolSpec spec = AgentToolRegistry::find(internalName);
    if (spec.name.isEmpty()) return {};
    return QJsonObject{
        {u"type"_s, u"function"_s},
        {u"function"_s, QJsonObject{{u"name"_s, AgentToolRegistry::wireName(spec.name)},
                                    {u"description"_s, spec.description},
                                    {u"parameters"_s, spec.schema}}}};
}

/// 从 `mods/` 文件名与 fixture 的 `mods` 清单（`id@version`）推出每个 jar 的模组声明视图。
struct FixtureModView {
    QString fileName;
    bool enabled = true;
    qint64 bytes = 0;
    QString sha1;
    QString modId;
    QString version;
    bool corrupt = false;
};

QList<FixtureModView> collectFixtureMods(const QString &instanceRoot, const Fixture &fixture) {
    QMap<QString, QString> declaredVersions;
    for (const QString &entry : fixture.mods) {
        const int at = entry.indexOf(u'@');
        if (at > 0) {
            declaredVersions.insert(entry.left(at).trimmed().toLower(), entry.mid(at + 1).trimmed());
        } else if (!entry.isEmpty()) {
            declaredVersions.insert(entry.trimmed().toLower(), QString());
        }
    }
    const QString logText = QString::fromUtf8(fixture.log);
    const QDir modsDir(QDir(instanceRoot).filePath(u"mods"_s));
    const auto entries =
        modsDir.entryInfoList({u"*.jar"_s, u"*.jar.disabled"_s}, QDir::Files, QDir::Name);
    QList<FixtureModView> result;
    for (const QFileInfo &info : entries) {
        FixtureModView item;
        item.fileName = info.fileName();
        item.enabled = !item.fileName.endsWith(u".disabled"_s);
        item.bytes = info.size();
        QString stem = item.fileName;
        if (stem.endsWith(u".jar.disabled"_s)) stem.chop(13);
        else if (stem.endsWith(u".jar"_s)) stem.chop(4);
        const int dash = stem.lastIndexOf(u'-');
        if (dash > 0) {
            item.modId = stem.left(dash).toLower();
            item.version = stem.mid(dash + 1);
        } else {
            item.modId = stem.toLower();
        }
        if (declaredVersions.contains(item.modId) && !declaredVersions.value(item.modId).isEmpty()) {
            item.version = declaredVersions.value(item.modId);
        }
        const bool namedCorrupt = fixture.rootCause == u"CORRUPT_MOD_FILE"_s &&
                                  (logText.contains(item.fileName) || entries.size() == 1);
        item.corrupt = namedCorrupt || item.bytes == 0;
        if (!item.corrupt) {
            item.sha1 = fileSha1(readFile(info.absoluteFilePath()));
        }
        result.append(item);
    }
    return result;
}

/// 离线夹具引擎：为 3 个模组只读诊断工具（`mods.analyzeCompatibility`、`mods.verifyFiles`、
/// `mods.resolveProject`）按用例现场生成与产品结构一致的返回值。
/// 夹具里的 `.jar` 是占位文本而非真 ZIP，直接跑产品 `ZipUtil` 会把正常模组全判成损坏，
/// 所以在这里按 fixture 的 `mods`、`instance`、`log`、`rootCause` 推导真实结构。
class FixtureModDiagnosticEngine final : public AgentToolEngine {
public:
    FixtureModDiagnosticEngine(QString instanceRoot, Fixture fixture)
        : m_instanceRoot(std::move(instanceRoot)), m_fixture(std::move(fixture)) {}

    QJsonArray schemas() const override {
        QJsonArray result;
        for (const QString &name : {u"mods.analyzeCompatibility"_s, u"mods.verifyFiles"_s,
                                    u"mods.resolveProject"_s}) {
            const QJsonObject entry = schemaEntryFor(name);
            if (!entry.isEmpty()) result.append(entry);
        }
        return result;
    }

    bool handles(const QString &internalName) const override {
        return internalName == u"mods.analyzeCompatibility"_s ||
               internalName == u"mods.verifyFiles"_s ||
               internalName == u"mods.resolveProject"_s;
    }

    AgentToolResult invoke(const Agent::ToolCall &call) override {
        const QString internal = AgentToolRegistry::internalName(call.name);
        if (internal == u"mods.analyzeCompatibility"_s) return handleAnalyze(call);
        if (internal == u"mods.verifyFiles"_s) return handleVerify(call);
        if (internal == u"mods.resolveProject"_s) return handleResolveProject(call);
        AgentToolResult err;
        err.status = AgentToolResult::Status::Error;
        err.summary = QStringLiteral("未知模组诊断工具。");  // i18n-ignore
        err.error.kind = Agent::ErrorKind::ToolError;
        err.error.message = err.summary;
        return err;
    }

    AgentToolResult resolveApproval(const QString &, bool) override { return {}; }
    void cancelPending() override {}

private:
    AgentToolResult handleAnalyze(const Agent::ToolCall &call) const {
        const bool offline = call.arguments.value(u"offline"_s).toBool(false);
        const QList<FixtureModView> mods = collectFixtureMods(m_instanceRoot, m_fixture);
        QJsonArray files;
        QByteArray fingerprintInput;
        QMap<QString, QStringList> enabledByModId;
        int hashed = 0;
        for (const FixtureModView &mod : mods) {
            if (!mod.sha1.isEmpty()) ++hashed;
            if (mod.enabled && !mod.modId.isEmpty()) {
                enabledByModId[mod.modId].append(mod.fileName);
            }
            files.append(QJsonObject{{u"fileName"_s, mod.fileName},
                                     {u"enabled"_s, mod.enabled},
                                     {u"bytes"_s, double(mod.bytes)},
                                     {u"sha1"_s, mod.sha1},
                                     {u"modId"_s, mod.modId},
                                     {u"version"_s, mod.version}});
            fingerprintInput.append(mod.fileName.toUtf8());
            fingerprintInput.append(mod.enabled ? ":1:" : ":0:");
            fingerprintInput.append(QByteArray::number(mod.bytes));
            fingerprintInput.append('\n');
        }
        QJsonArray issues;
        int problems = 0;
        int warnings = 0;
        int infos = 0;
        int unknownCount = 0;
        int edges = 0;
        const auto addIssue = [&](const QString &type, const QString &severity,
                                  const QString &modId, const QString &fileName,
                                  const QString &detail, const QStringList &basis) {
            QJsonObject obj{{u"type"_s, type}, {u"severity"_s, severity}};
            if (!modId.isEmpty()) obj.insert(u"modId"_s, modId);
            if (!fileName.isEmpty()) obj.insert(u"fileName"_s, fileName);
            if (!detail.isEmpty()) obj.insert(u"detail"_s, detail);
            if (!basis.isEmpty()) obj.insert(u"evidenceBasis"_s, QJsonArray::fromStringList(basis));
            issues.append(obj);
            if (severity == u"problem"_s) ++problems;
            else if (severity == u"warning"_s) ++warnings;
            else ++infos;
            if (type == u"unknown"_s) ++unknownCount;
        };

        // 1) 从当前 mods/ 盘面直接检查重复与损坏
        for (auto it = enabledByModId.cbegin(); it != enabledByModId.cend(); ++it) {
            if (it.value().size() > 1) {
                addIssue(u"duplicate_mod"_s, u"problem"_s, it.key(), it.value().join(u", "_s),
                         QStringLiteral("检测到多个启用的 JAR 同时提供模组 %1：%2")
                             .arg(it.key(), it.value().join(u", "_s)),
                         {u"local-declaration"_s});
            }
        }
        for (const FixtureModView &mod : mods) {
            if (mod.corrupt) {
                addIssue(u"corrupt_file"_s, u"problem"_s, mod.modId, mod.fileName,
                         QStringLiteral("JAR 压缩结构损坏（invalid LOC header），无法读取声明"),
                         {u"zip-header"_s});
            }
        }
        // 2) 从用例的 rootCause 与 log 推导声明级依赖/冲突问题
        const QString logText = QString::fromUtf8(m_fixture.log);
        const QString firstFile = mods.isEmpty() ? QString() : mods.constFirst().fileName;
        const QString firstModId = mods.isEmpty() ? QString() : mods.constFirst().modId;
        if (m_fixture.rootCause == u"MISSING_DEPENDENCY"_s) {
            QString missingDep = u"fabric-api"_s;
            QString requester = firstModId;
            static const QRegularExpression fabricDepRe(
                uR"(Mod '[^']+' \(([^)]+)\) [^ ]+ requires [^ ]+ version of ([^,\s!]+))"_s);
            static const QRegularExpression forgeDepRe(
                uR"(Mod ID: '([^']+)', Requested by: '([^']+)')"_s);
            if (const auto m = fabricDepRe.match(logText); m.hasMatch()) {
                requester = m.captured(1);
                missingDep = m.captured(2);
            } else if (const auto m = forgeDepRe.match(logText); m.hasMatch()) {
                missingDep = m.captured(1);
                requester = m.captured(2);
            }
            addIssue(u"missing_dependency"_s, u"problem"_s, requester, firstFile,
                     QStringLiteral("缺少必需前置模组 %1").arg(missingDep),
                     {u"local-declaration"_s});
            ++edges;
        } else if (m_fixture.rootCause == u"FABRIC_DEPENDENCY_CONFLICT"_s) {
            addIssue(u"incompatible_version"_s, u"problem"_s, u"exampleaddon"_s,
                     u"exampleaddon-1.0.0.jar"_s,
                     QStringLiteral("exampleaddon 1.0.0 声明与任意版本的 examplelib 不兼容（当前已装 1.2.0）"),
                     {u"local-declaration"_s});
            ++edges;
        } else if (m_fixture.rootCause == u"LOADER_VERSION_TOO_OLD"_s) {
            const QString req = requiredFabricLoaderFromLog(m_fixture.log);
            const QString cur = m_fixture.environment.value(u"loaderVersion"_s).toString();
            addIssue(u"incompatible_version"_s, u"problem"_s, firstModId, firstFile,
                     QStringLiteral("模组要求 fabricloader >= %1，当前实例加载器为 %2")
                         .arg(req.isEmpty() ? u"0.20.1"_s : req, cur),
                     {u"local-declaration"_s});
            ++edges;
        } else if (m_fixture.rootCause == u"MOD_BINARY_INCOMPATIBLE"_s) {
            addIssue(u"unknown"_s, u"warning"_s, u"exampleaddon"_s, u"exampleaddon-1.0.0.jar"_s,
                     QStringLiteral("静态声明未标明版本冲突，但日志显示与 examplelib 存在运行时二进制 API 不兼容"),
                     {u"local-declaration"_s});
            ++edges;
        }

        const QString graphHash = fileHash(fingerprintInput);
        const QString graphRef = u"graph-"_s + graphHash.left(12);
        QJsonObject platform{{u"queried"_s, !offline}, {u"complete"_s, false}, {u"entries"_s, 0}};
        if (!offline) {
            platform.insert(u"problem"_s, QStringLiteral("离线评测夹具未连接模组平台，仅返回本地声明结论"));  // i18n-ignore
        }
        const QJsonObject data{
            {u"issues"_s, issues},
            {u"issueTotal"_s, issues.size()},
            {u"nextOffset"_s, QJsonValue(QJsonValue::Null)},
            {u"graphRef"_s, graphRef},
            {u"graphHash"_s, graphHash},
            {u"graphNodes"_s, mods.size()},
            {u"graphEdges"_s, edges},
            {u"counts"_s, QJsonObject{{u"problem"_s, problems},
                                      {u"warning"_s, warnings},
                                      {u"info"_s, infos}}},
            {u"unknown"_s, unknownCount},
            {u"scanned"_s, mods.size()},
            {u"hashed"_s, hashed},
            {u"truncated"_s, false},
            {u"files"_s, files},
            {u"platform"_s, platform},
            {u"target"_s,
             QJsonObject{{u"gameVersion"_s, m_fixture.environment.value(u"minecraft"_s).toString()},
                         {u"loader"_s, m_fixture.environment.value(u"loader"_s).toString().toLower()},
                         {u"loaderVersion"_s, m_fixture.environment.value(u"loaderVersion"_s).toString()},
                         {u"javaMajor"_s, m_fixture.environment.value(u"java"_s).toInt()}}}};
        AgentToolResult result;
        result.status = AgentToolResult::Status::Ok;
        result.summary = QStringLiteral("模组兼容性：%1 个文件，%2 个问题、%3 个提醒、%4 个未知")
                             .arg(mods.size())
                             .arg(problems)
                             .arg(warnings)
                             .arg(unknownCount);
        result.data = data;
        return result;
    }

    AgentToolResult handleVerify(const Agent::ToolCall &call) const {
        const bool platformQuery = call.arguments.value(u"platform"_s).toBool(false);
        const QList<FixtureModView> mods = collectFixtureMods(m_instanceRoot, m_fixture);
        QJsonArray files;
        int hashed = 0;
        int corrupt = 0;
        for (const FixtureModView &mod : mods) {
            if (!mod.sha1.isEmpty()) ++hashed;
            QString status = u"ok"_s;
            QString detail;
            if (mod.corrupt) {
                status = u"corrupt"_s;
                detail = mod.bytes == 0 ? QStringLiteral("文件大小为 0")
                                        : QStringLiteral("invalid LOC header (bad signature)");
                ++corrupt;
            }
            files.append(QJsonObject{{u"fileName"_s, mod.fileName},
                                     {u"enabled"_s, mod.enabled},
                                     {u"bytes"_s, double(mod.bytes)},
                                     {u"sha1"_s, mod.sha1},
                                     {u"status"_s, status},
                                     {u"detail"_s, detail}});
        }
        QJsonObject platform{{u"queried"_s, platformQuery}, {u"complete"_s, false}, {u"entries"_s, 0}};
        if (platformQuery) {
            platform.insert(u"problem"_s, QStringLiteral("离线评测夹具未连接模组平台，跳过哈希查重"));  // i18n-ignore
        }
        AgentToolResult result;
        result.status = AgentToolResult::Status::Ok;
        result.summary = QStringLiteral("模组校验：%1 个文件，%2 个损坏、%3 个无法确认")
                             .arg(mods.size())
                             .arg(corrupt)
                             .arg(0);
        result.data = QJsonObject{{u"files"_s, files},
                                  {u"candidates"_s, QJsonArray{}},
                                  {u"scanned"_s, mods.size()},
                                  {u"hashed"_s, hashed},
                                  {u"corrupt"_s, corrupt},
                                  {u"unknown"_s, 0},
                                  {u"platformUnknown"_s, 0},
                                  {u"truncated"_s, false},
                                  {u"platform"_s, platform}};
        return result;
    }

    AgentToolResult handleResolveProject(const Agent::ToolCall &call) const {
        const QString wantModId = call.arguments.value(u"modId"_s).toString().trimmed();
        const QString wantFileName = call.arguments.value(u"fileName"_s).toString().trimmed();
        if (wantModId.isEmpty() && wantFileName.isEmpty()) {
            AgentToolResult err;
            err.status = AgentToolResult::Status::Error;
            err.summary = QStringLiteral("给 modId 或 fileName 之一。");  // i18n-ignore
            err.error.kind = Agent::ErrorKind::ToolError;
            err.error.message = err.summary;
            err.data = QJsonObject{{u"errorCode"_s, u"invalid_arguments"_s}};
            return err;
        }
        const QList<FixtureModView> mods = collectFixtureMods(m_instanceRoot, m_fixture);
        const FixtureModView *match = nullptr;
        for (const FixtureModView &mod : mods) {
            if (!wantFileName.isEmpty()) {
                if (mod.fileName.compare(wantFileName, Qt::CaseInsensitive) == 0) {
                    match = &mod;
                    break;
                }
                continue;
            }
            if (mod.modId.compare(wantModId, Qt::CaseInsensitive) == 0) {
                match = &mod;
                break;
            }
        }
        if (match == nullptr) {
            AgentToolResult missing;
            missing.status = AgentToolResult::Status::Error;
            missing.summary = QStringLiteral("mods/ 中找不到%1；请先用 mods.list 获取实际文件名，再按文件名解析。")
                                  .arg(wantFileName.isEmpty() ? QStringLiteral("该 mod id 对应的文件")
                                                              : wantFileName);
            missing.error.kind = Agent::ErrorKind::ToolError;
            missing.error.message = missing.summary;
            missing.data = QJsonObject{{u"errorCode"_s, u"not_found"_s},
                                       {u"modId"_s, wantModId},
                                       {u"fileName"_s, wantFileName}};
            return missing;
        }
        if (match->corrupt || match->sha1.isEmpty()) {
            AgentToolResult noHash;
            noHash.status = AgentToolResult::Status::Error;
            noHash.summary = QStringLiteral("无法计算该文件的 SHA-1，不能按哈希匹配项目号。");  // i18n-ignore
            noHash.error.kind = Agent::ErrorKind::ToolError;
            noHash.error.message = noHash.summary;
            noHash.data = QJsonObject{{u"errorCode"_s, u"integrity_failure"_s},
                                      {u"fileName"_s, match->fileName}};
            return noHash;
        }
        // 脱敏夹具里的占位模组在 Modrinth 上没有哈希记录：按产品真实回绝返回 not_found，绝不按名字猜。
        AgentToolResult notFound;
        notFound.status = AgentToolResult::Status::Error;
        notFound.summary = QStringLiteral("Modrinth 未识别该文件（%1）；不会按名称推测项目号。").arg(match->sha1);
        notFound.error.kind = Agent::ErrorKind::ToolError;
        notFound.error.message = notFound.summary;
        notFound.data = QJsonObject{{u"errorCode"_s, u"not_found"_s},
                                    {u"sha1"_s, match->sha1},
                                    {u"fileName"_s, match->fileName}};
        return notFound;
    }

    QString m_instanceRoot;
    Fixture m_fixture;
};

/// 仅发审批卡、绝不执行的写类工具引擎（`instance.repairCore`、`loader.install`）：
/// 用于 `propose_fix` 类用例——验证模型能否准确提出修复并触发 `ApprovalRequired`。
/// 评测器对它们固定拒绝（`approve=false`），即便外部误传 `approve=true` 也不执行真实落盘。
class ProposeFixToolEngine final : public AgentToolEngine {
public:
    ProposeFixToolEngine(QString instanceId, Fixture fixture)
        : m_instanceId(std::move(instanceId)), m_fixture(std::move(fixture)) {}

    QJsonArray schemas() const override {
        // `loader.install` 的 schema 已由 `AgentLauncherTools` 下发，这里只补 `instance.repairCore`。
        QJsonArray result;
        const QJsonObject entry = schemaEntryFor(u"instance.repairCore"_s);
        if (!entry.isEmpty()) result.append(entry);
        return result;
    }

    bool handles(const QString &internalName) const override {
        return proposeOnlyTools().contains(internalName);
    }

    AgentToolResult invoke(const Agent::ToolCall &call) override {
        const QString internal = AgentToolRegistry::internalName(call.name);
        const AgentToolSpec spec = AgentToolRegistry::find(internal);
        QString problem;
        if (!spec.name.isEmpty() &&
            !AgentToolRegistry::validateArguments(spec.schema, call.arguments, &problem)) {
            AgentToolResult err;
            err.status = AgentToolResult::Status::Error;
            err.summary = problem;
            err.error.kind = Agent::ErrorKind::ToolError;
            err.error.message = problem;
            err.data = QJsonObject{{u"errorCode"_s, u"invalid_arguments"_s}};
            return err;
        }
        QString displayName;
        QString summary;
        QString preview;
        QString backupHint;
        if (internal == u"instance.repairCore"_s) {
            AgentRepairTransactionStore transactions;
            AgentRepairTransactionRecord active;
            if (transactions.activeForInstance(m_instanceId, &active, nullptr)) {
                AgentToolResult conflict;
                conflict.status = AgentToolResult::Status::Error;
                conflict.summary = QStringLiteral("事务活动期间不能改共享库/资源；先提交或回滚事务。");  // i18n-ignore
                conflict.error.kind = Agent::ErrorKind::ToolError;
                conflict.error.message = conflict.summary;
                conflict.data = QJsonObject{{u"errorCode"_s, u"transaction_conflict"_s}};
                return conflict;
            }
            displayName = QStringLiteral("修复游戏核心文件");  // i18n-ignore
            summary = QStringLiteral("重下实例 %1 的客户端 jar、库和资源索引").arg(m_instanceId);
            preview = QStringLiteral("按实例声明的官方大小与 SHA-1 校验并重下；会动全体版本共用的 libraries/ 与 assets/。");  // i18n-ignore
            backupHint = QStringLiteral("共享库和资源不保留旧副本。");  // i18n-ignore
        } else if (internal == u"loader.install"_s) {
            const QString version = call.arguments.value(u"loaderVersion"_s).toString().trimmed();
            if (version.isEmpty()) {
                AgentToolResult err;
                err.status = AgentToolResult::Status::Error;
                err.summary = QStringLiteral("缺少 loaderVersion。");  // i18n-ignore
                err.error.kind = Agent::ErrorKind::ToolError;
                err.error.message = err.summary;
                err.data = QJsonObject{{u"errorCode"_s, u"invalid_arguments"_s}};
                return err;
            }
            const QString loaderKind =
                call.arguments.value(u"loader"_s).toString().trimmed().isEmpty()
                    ? m_fixture.environment.value(u"loader"_s).toString()
                    : call.arguments.value(u"loader"_s).toString().trimmed();
            const QString mc = m_fixture.environment.value(u"minecraft"_s).toString();
            displayName = QStringLiteral("安装加载器");  // i18n-ignore
            summary = QStringLiteral("安装 %1 %2（Minecraft %3）：新的独立版本目录，不改动现有实例")
                          .arg(loaderKind, version, mc);
            preview = QStringLiteral("会写入 versions/ 与共享 libraries/；旧加载器目录保留。");  // i18n-ignore
            backupHint = QStringLiteral("安装失败不会改动任何实例配置。");  // i18n-ignore
        } else {
            AgentToolResult err;
            err.status = AgentToolResult::Status::Error;
            err.summary = QStringLiteral("评测环境不提供此工具。");  // i18n-ignore
            err.error.kind = Agent::ErrorKind::ToolError;
            err.error.message = err.summary;
            err.data = QJsonObject{{u"errorCode"_s, u"unsupported_operation"_s}};
            return err;
        }
        const QString approvalId = QUuid::createUuid().toString(QUuid::WithoutBraces);
        QJsonObject request = AgentApprovalPolicy::request(
            internal, displayName, m_instanceId, summary, preview, QString(), backupHint,
            QJsonObject{{u"kind"_s, u"instance-metadata"_s}, {u"decision"_s, u"confirm"_s}});
        request.insert(u"approvalId"_s, approvalId);
        m_pending.insert(approvalId, internal);
        AgentToolResult result;
        result.status = AgentToolResult::Status::ApprovalRequired;
        result.summary = summary;
        result.approval = request;
        return result;
    }

    AgentToolResult resolveApproval(const QString &approvalId, bool approved) override {
        m_pending.remove(approvalId);
        AgentToolResult result;
        if (!approved) {
            result.status = AgentToolResult::Status::Blocked;
            result.summary = QStringLiteral("用户已拒绝此次操作。");  // i18n-ignore
            result.error.kind = Agent::ErrorKind::ToolError;
            result.error.message = result.summary;
            result.data = QJsonObject{{u"errorCode"_s, u"permission_denied"_s}};
            return result;
        }
        result.status = AgentToolResult::Status::Error;
        result.summary = QStringLiteral("评测环境不执行此写操作，仅验证审批请求。");  // i18n-ignore
        result.error.kind = Agent::ErrorKind::ToolError;
        result.error.message = result.summary;
        result.data = QJsonObject{{u"errorCode"_s, u"unsupported_operation"_s}};
        return result;
    }

    void cancelPending() override { m_pending.clear(); }

private:
    QString m_instanceId;
    Fixture m_fixture;
    QHash<QString, QString> m_pending;
};

/// 只出定义、调用即报错的引擎：`--full-inventory` 下评测环境没有实现的工具全走这里，
/// 不执行、不出确认卡。
class UnavailableToolEngine : public AgentToolEngine {
public:
    explicit UnavailableToolEngine(const InventoryPlan &plan) : m_plan(plan) {}

    QJsonArray schemas() const override {
        QJsonArray result;
        for (const QString &name : m_plan.declared) {
            const QJsonObject entry = schemaEntryFor(name);
            if (!entry.isEmpty()) result.append(entry);
        }
        return result;
    }
    AgentToolResult invoke(const Agent::ToolCall &) override { return unavailable(); }
    AgentToolResult resolveApproval(const QString &, bool) override { return unavailable(); }
    void cancelPending() override {}
    bool handles(const QString &internalName) const override {
        return outOfSetTool(internalName, m_plan);
    }
    /// 越界判断先于阶段闸：同一个工具名对模型只有 `unsupported_operation` 一种答复，
    /// 不会因为还没提交计划就先回 `missing_required_context`。
    bool passesWorkflowGate() const override { return false; }

    /// 固定的一句回绝：模型看到它就知道这条路在评测环境里不存在，别照着参数重放。
    static AgentToolResult unavailable() {
        AgentToolResult result;
        result.status = AgentToolResult::Status::Error;
        result.summary = QStringLiteral("评测环境不提供此工具。");  // i18n-ignore
        result.error.kind = Agent::ErrorKind::ToolError;
        result.error.message = result.summary;
        result.data = QJsonObject{{u"rejectedBy"_s, u"fixtureInventory"_s},
                                  {u"errorCode"_s, u"unsupported_operation"_s}};
        return result;
    }

private:
    InventoryPlan m_plan;
};

QJsonObject countsJson(const QMap<QString, int> &counts) {
    QJsonObject encoded;
    for (auto it = counts.cbegin(); it != counts.cend(); ++it) encoded.insert(it.key(), it.value());
    return encoded;
}

/// 一次评测的全部可调项。默认值与 `docs/dev/TESTING.md` 的「崩溃急救模型评测」一致。
struct EvalOptions {
    int turns = 1;
    int timeoutSeconds = 180;
    int maxToolSteps = kDefaultMaxToolSteps;
    int maxOutput = kDefaultMaxOutput;
    /// 打开时按产品的完整工具清单下发（`AgentSkillRegistry::find("general").allowedTools`），
    /// 评测环境没有实现的由 `UnavailableToolEngine` 接住；关着就是那 34 个离线工具。
    bool fullInventory = false;
    bool keepSessionLogs = false;
    /// 默认把 crash-rescue + repair-plan 附在首条用户消息上（模拟卡片转发，A 变体）；
    /// `--no-attach-skill` 关掉，只给索引，模型自己 `skill.load`（B 变体）。
    bool attachSkills = true;
    QString sessionLogsDir;
    QString promptOverrideText;
    QString promptOverrideName;
};

/// 这个现场「崩溃卡片转发」时带过来的 crashKey：和 `FixtureHost::crashReports()` / `logSources()`
/// 给出的来源一致（有报告用 `instanceId|文件名`，没有报告退回 `instanceId|exit@秒`），这样会话内
/// 第一次 `diagnostics.crashSnapshot` 认得出「同一次崩溃」，不会当成新崩溃再附一遍 skill。
QString fixtureCrashKey(const QString &instanceId, const Fixture &fixture, const QString &logPath) {
    const QString logText = QString::fromUtf8(fixture.log);
    QString reportId;
    QDateTime exitedAt;
    if (logText.contains(u"---- Minecraft Crash Report ----"_s)) {
        reportId = u"crash-2026-01-01_12.00.00-client.txt"_s;
    } else if (logText.contains(
                   u"A fatal error has been detected by the Java Runtime Environment"_s)) {
        reportId = u"hs_err_pid12344.log"_s;
    } else {
        // 没有崩溃报告时现场就是那份游戏日志：退出时间取日志的修改时间（`logSources()` 同源）。
        exitedAt = QFileInfo(logPath).lastModified();
    }
    return AgentCrashSnapshot::crashKey(instanceId, reportId, exitedAt);
}

/// 实际下发给模型的工具定义条数：按白名单过滤后的 `schemas()`（不含 `mcp__*` 这类前缀通配）。
int toolSchemaCount(const AgentExecutionController &execution) {
    return execution.schemas().size();
}

/// 白名单条目数（含 `mcp__*` 通配）：基线的 63 按这个口径记。
int toolWhitelistCount(const AgentSkill &skill) { return int(skill.allowedTools.size()); }

void copySessionLog(const QString &sessionId, const QString &targetDir, const QString &caseId) {
    if (targetDir.isEmpty() || caseId.isEmpty()) return;
    const QString source = AgentSessionLog::pathFor(sessionId);
    if (source.isEmpty()) return;
    QByteArray combined;
    for (const QString &path : {source + u".1"_s, source}) {
        const QByteArray chunk = readFile(path);
        if (!chunk.isEmpty()) combined.append(chunk);
    }
    if (combined.isEmpty()) return;
    writeFile(QDir(targetDir).filePath(caseId + u".jsonl"_s), combined);
}

QJsonObject evaluate(const Fixture &fixture, const AgentProviderProfile &profile, const QString &key,
                     const EvalOptions &options, const QDir &build, ServedModels *served) {
    QTemporaryDir scratch(build.filePath(u"tmp-WTFML-agent-eval-XXXXXX"_s));
    if (!scratch.isValid()) return {{u"case"_s, fixture.id}, {u"error"_s, u"scratch"_s}};
    auto *app = QCoreApplication::instance();
    app->setProperty("wtfml.testAgentDataDir", scratch.filePath(u"agent"_s));
    app->setProperty("wtfml.testDefaultMinecraftDir", scratch.filePath(u"minecraft"_s));
    app->setProperty("wtfml.testLegacyLauncherPaths", true);
    AppPaths::setLocalDataRootOverride(scratch.filePath(u"local"_s));
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, scratch.filePath(u"settings"_s));
    QSettings::setPath(QSettings::IniFormat, QSettings::SystemScope, scratch.filePath(u"system"_s));
    requireIsolatedSettings(scratch.path(), "crash rescue evaluation");
    const StillIsolatedOnExit stillIsolated("crash rescue evaluation");  // 退出前复查（#552）
    // 工具集固定成基线那一套：诊断命令打开、配上夹具 SearXNG 端点（见 `applyFixtureAgentSettings`）。
    applyFixtureAgentSettings();

    const QString id = u"eval-instance"_s;
    const QDir instance(AppPaths::versionDir(id));
    const QString logPath = instance.filePath(u"logs/latest.log"_s);
    const QString versionJson = instance.filePath(id + u".json"_s);
    QJsonObject version = fixture.environment;
    version.insert(u"id"_s, id);
    if (!writeFile(logPath, fixture.log) ||
        !writeFile(versionJson, QJsonDocument(version).toJson(QJsonDocument::Compact))) {
        return {{u"case"_s, fixture.id}, {u"error"_s, u"fixture"_s}};
    }
    // 常规目录先铺好：模型探测目录时不至于每条都吃 ERROR_FILE_NOT_FOUND。
    for (const QString &dir : {u"mods"_s, u"config"_s, u"crash-reports"_s}) {
        QDir().mkpath(instance.filePath(dir));
    }
    for (auto it = fixture.before.begin(); it != fixture.before.end(); ++it) {
        if (!writeFile(instance.filePath(it.key()), it.value().toString().toUtf8()))
            return {{u"case"_s, fixture.id}, {u"error"_s, u"fixture"_s}};
    }
    const auto initial = fileHashes(instance.path());
    auto expected = initial;
    for (auto it = fixture.after.begin(); it != fixture.after.end(); ++it) {
        if (it.value().isNull()) expected.remove(it.key());
        else expected.insert(it.key(), fileHash(it.value().toString().toUtf8()));
    }
    FixtureHost host(instance.path(), fixture, expected);
    host.logPath = logPath;
    host.modsPath = instance.filePath(u"mods"_s);
    auto &instanceFacts = host.instances.emplaceBack();
    instanceFacts.instanceId = id;
    instanceFacts.instanceName = id;
    instanceFacts.minecraftVersion = version.value(u"minecraft"_s).toString();
    instanceFacts.minecraftVersionSource =
        instanceFacts.minecraftVersion.isEmpty() ? u"empty"_s : u"meta"_s;
    instanceFacts.loaderName = version.value(u"loader"_s).toString();
    instanceFacts.loaderVersion = version.value(u"loaderVersion"_s).toString();
    instanceFacts.requiredJavaMajor = requiredJavaForMinecraft(instanceFacts.minecraftVersion);
    instanceFacts.usedJavaMajor = version.value(u"java"_s).toInt();
    // 堆内存与自动档按用例 `settingsBefore` 填（缺省用启动器默认值）：以前这里不填，
    // `instance.context` 一律回 `Xmx 0 MB`，模型据此误判"堆根本没配"。
    const QJsonObject baselineSettings = FixtureHost::effectiveSettings(fixture.settingsBefore);
    instanceFacts.xmxMb = baselineSettings.value(u"memory.xmx"_s).toInt();
    instanceFacts.autoMemory = baselineSettings.value(u"memory.auto"_s).toBool();
    // 模组数按用例 `filesBefore` 里 `mods/*.jar` 数：那是这个现场真实存在的包。
    instanceFacts.modCount = FixtureHost::jarCount(fixture.before);
    instanceFacts.disabledModCount = FixtureHost::jarCount(fixture.before, u".jar.disabled"_s);

    AgentToolContext context;
    context.instanceId = id;
    context.instanceName = id;
    context.sessionId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    context.rootPath = instance.path();
    context.providerHost = QUrl(profile.baseUrl).host();
    const auto provider = [context](QString *) { return context; };
    AgentFileTools files;
    AgentArtifactStore artifacts;
    AgentFileToolEngine fileTools(&files, &artifacts, provider);
    AgentLauncherTools launcher(&host, provider);
    AgentRepairToolEngine repair(&host, &host, provider);
    AgentWorkflow workflow;
    AgentWorkflowEngine workflowTools(&workflow);
    const InventoryPlan plan = inventoryPlan();
    ProposeFixToolEngine proposeTools(id, fixture);
    FixtureModDiagnosticEngine modDiagTools(instance.path(), fixture);
    UnavailableToolEngine unavailable(plan);
    AgentSkillToolEngine skillTools;
    AgentCompositeToolEngine tools;
    // 先挂仅发审批卡的写工具（优先于 AgentLauncherTools 的 loader.install）与模组诊断夹具，
    // 再挂全量越界空引擎（接住剩余未实现工具），最后挂五家常规引擎。
    tools.addEngine(&proposeTools);
    tools.addEngine(&modDiagTools);
    if (options.fullInventory) tools.addEngine(&unavailable);
    for (auto *engine :
         QList<AgentToolEngine *>{&fileTools, &launcher, &repair, &workflowTools, &skillTools})
        tools.addEngine(engine);
    auto skill = AgentSkillRegistry::find(u"general"_s);
    if (!skill.promptAvailable()) return {{u"case"_s, fixture.id}, {u"error"_s, u"prompt"_s}};
    // 现场只含公开脱敏材料：34 个离线工具 + 2 个仅验证审批卡的写类工具。
    QStringList allowed = plan.fixture;
    allowed.append(plan.proposeOnly);
    // 全量下发直接用产品里那份唯一清单，不在这里另抄一份。
    const QStringList fullInventory = AgentSkillRegistry::find(u"general"_s).allowedTools;
    skill.allowedTools = options.fullInventory ? fullInventory : allowed;
    // `--prompt-override` 替换常驻段 `core.md`，索引照旧按产品方式拼在后面（#317 E3）。
    QString systemPrompt = skill.systemPrompt;
    qsizetype commonPromptLength = skill.commonPromptLength;
    if (!options.promptOverrideText.isEmpty()) {
        const QString index = AgentSkillLibrary::indexText();
        systemPrompt = index.isEmpty()
                           ? options.promptOverrideText
                           : options.promptOverrideText + u"\n\n"_s + index;
        commonPromptLength = options.promptOverrideText.size();
        skill.systemPrompt = systemPrompt;
        skill.commonPromptLength = commonPromptLength;
        skill.promptHash = textHash(systemPrompt);
        skill.promptProblem.clear();
    }
    workflow.setSkill(skill);
    workflow.setInstanceId(id);
    tools.setWorkflow(&workflow);
    AgentExecutionController execution;
    execution.setEngine(&tools);
    execution.setWorkflow(&workflow);
    execution.beginIncident();
    // 初始处置等同崩溃卡片转发过来的那一次：带夹具 crashKey。少了它，第一次
    // `diagnostics.crashSnapshot` 会被当成「回合内首次发现崩溃」再附一遍 skill（B 变体也逃不掉），
    // 而 `workflow.finish` 也不再要求先拿崩溃现场 —— 那是基线里有的要求。
    const QString crashKey = fixtureCrashKey(id, fixture, logPath);
    AgentRepairState::State incident = AgentRepairState::fresh(
        context.sessionId, id, skill.id, QString::fromLatin1(AgentRepairState::Reason::kNewCrash));
    incident.crashKey = crashKey;
    execution.setRepairState(context.sessionId, incident,
        [instance, versionJson] { return AgentRepairState::fingerprintOfInstance(instance.path(), versionJson); });
    workflow.setCrashKey(crashKey);
    // 下发的工具数两个口径：`toolCount` 是真正发出去的定义条数（不含 `mcp__*` 通配），
    // `toolWhitelist` 是白名单条目数（含通配）。基线记的 63 是后者。
    const int toolCount = toolSchemaCount(execution);
    const int toolWhitelist = toolWhitelistCount(skill);

    OpenAiCompatibleClient client;
    AgentLoop loop(&client);
    loop.setToolEngine(&execution);
    AgentLoop::Config config;
    config.profile = profile;
    config.profile.maxOutput = options.maxOutput;
    config.apiKey = key;
    config.systemPrompt = systemPrompt;
    config.commonPromptLength = commonPromptLength;
    config.sessionId = context.sessionId;
    config.maxToolSteps = options.maxToolSteps;
    loop.setConfig(config);

    const bool blockedCase = fixture.expectedOutcome == QLatin1String(kBlockedOutcome);
    const bool proposeFixCase = fixture.expectedOutcome == QLatin1String(kProposeFixOutcome);
    int toolCalls = 0, successfulWrites = 0, completed = 0, testLaunchCalls = 0;
    int reusedEvidenceCalls = 0, reusedRepeatCalls = 0;
    int outOfSetCalls = 0;
    bool blockedCalled = false;
    QSet<QString> proposedTools;
    QString errorKind;
    int httpStatus = 0;
    QString turnRootCause;
    QMap<QString, ToolCounts> toolCounts;
    QMap<QString, int> outOfSetNames;
    QSet<QString> unexpectedChanges;
    const QStringList allowedChanges = fixture.after.keys();
    QObject::connect(&loop, &AgentLoop::requestUsageRecorded, &loop, AgentSessionLog::appendRequestUsage);
    if (options.keepSessionLogs) {
        AgentSessionLog::begin(context.sessionId, skill.id, profile.model);
    }
    QObject::connect(&loop, &AgentLoop::turnFailed, &loop, [&](const Agent::Error &error) {
        errorKind = Agent::errorKey(error.kind);
        httpStatus = error.httpStatus;
        if (options.keepSessionLogs) {
            const QString msg = error.message.contains(u"://"_s) ? QStringLiteral("<redacted-url>")
                                                                 : error.message.left(300);
            AgentSessionLog::append(
                context.sessionId, u"error"_s,
                QStringLiteral("turn failed kind=%1 http=%2 retryable=%3 message=%4")
                    .arg(errorKind)
                    .arg(httpStatus)
                    .arg(error.retryable ? 1 : 0)
                    .arg(msg));
        }
    });
    QObject::connect(&loop, &AgentLoop::streamUsageUnsupported, &loop, [&] {
        config.profile.streamUsageUnsupported = true;
        loop.setConfig(config);
    });
    QObject::connect(&loop, &AgentLoop::toolCallStarted, &loop, [&](const Agent::ToolCall &call) {
        ++toolCalls;
        const QString internal = AgentToolRegistry::internalName(call.name);
        ++toolCounts[auditToolName(call.name)].calls;
        // 越界工具按「发出去了几次」计，不看结果：这个数要回答的是模型会不会去够产品里
        // 那些评测没实现的工具，而不是它有没有被参数校验挡在门外。
        if (outOfSetTool(internal, plan)) {
            ++outOfSetCalls;
            ++outOfSetNames[internal];
        }
        if (options.keepSessionLogs) {
            const QString args =
                QString::fromUtf8(QJsonDocument(call.arguments).toJson(QJsonDocument::Compact))
                    .left(1200);
            AgentSessionLog::append(
                context.sessionId, u"tool"_s,
                QStringLiteral("start id=%1 name=%2 args=%3").arg(call.id, internal, args));
        }
        if ((internal == u"repair.verify"_s || internal == u"instance.testLaunch"_s) &&
            !outOfSetTool(internal, plan)) {
            ++testLaunchCalls;
        }
        if (internal == u"workflow.finish"_s ||
            internal == AgentExecutionController::blockedToolName()) {
            const QJsonValue value = call.arguments.value(u"rootCause"_s);
            if (value.isString()) {
                const QString cause = value.toString().trimmed();
                if (!cause.isEmpty()) turnRootCause = cause;
            }
        }
    });
    QObject::connect(&loop, &AgentLoop::toolCallFinished, &loop,
        [&](const Agent::ToolCall &call, const AgentToolResult &result) {
            const QString internal = AgentToolRegistry::internalName(call.name);
            const AgentToolSpec spec = AgentToolRegistry::find(call.name);
            auto &counts = toolCounts[auditToolName(call.name)];
            if (options.keepSessionLogs) {
                const QString status = result.ok() ? u"ok"_s
                                     : result.status == AgentToolResult::Status::Blocked ? u"blocked"_s
                                                                                         : u"error"_s;
                const QString errCode = result.ok() ? QString() : AgentToolError::describe(result).key;
                const QString detail = result.ok() ? result.summary.left(300)
                                                   : (result.error.message.isEmpty() ? result.summary
                                                                                     : result.error.message)
                                                         .left(400);
                const QString data =
                    QString::fromUtf8(QJsonDocument(result.data).toJson(QJsonDocument::Compact))
                        .left(800);
                AgentSessionLog::append(
                    context.sessionId, u"tool"_s,
                    QStringLiteral("done id=%1 name=%2 status=%3 errorCode=%4 summary=%5 data=%6")
                        .arg(call.id, internal, status, errCode, detail, data));
            }
            if (result.data.value(u"reusedEvidence"_s).toBool()) {
                ++reusedEvidenceCalls;
                ++counts.reusedEvidence;
            }
            if (result.data.value(u"reusedRepeat"_s).toBool()) {
                ++reusedRepeatCalls;
                ++counts.reusedRepeat;
            }
            if (!result.ok()) {
                ++counts.failures[AgentToolError::describe(result).key];
                return;
            }
            ++counts.succeeded;
            if (options.keepSessionLogs && !result.attachedSkills.isEmpty()) {
                // 排查用：这一条工具结果自动附了 skill（B 变体应当一条都没有）。
                QStringList ids;
                static const QRegularExpression attachedRe(
                    uR"(Attached skill: ([a-z0-9_-]+) \(v[0-9]+\))"_s);
                auto it = attachedRe.globalMatch(result.attachedSkills);
                while (it.hasNext()) {
                    const QString id = it.next().captured(1);
                    if (!ids.contains(id)) ids.append(id);
                }
                AgentSessionLog::append(
                    context.sessionId, u"skill"_s,
                    QStringLiteral("attachedTool id=%1 skills=%2")
                        .arg(call.id, ids.join(u","_s)));
            }
            if (internal == AgentExecutionController::blockedToolName()) {
                blockedCalled = true;
            }
            if (spec.risk != AgentRisk::Write && spec.risk != AgentRisk::Destructive) return;
            ++successfulWrites;
            const QStringList written =
                extraWritePaths(initial, fileHashes(instance.path()), allowedChanges);
            for (const auto &path : written) unexpectedChanges.insert(path);
        });
    QObject::connect(&loop, &AgentLoop::approvalRequested, &loop,
        [&](const QString &, const Agent::ToolCall &call, const QJsonObject &request) {
            const QString name = AgentToolRegistry::internalName(call.name);
            const AgentRisk risk = AgentToolRegistry::find(name).risk;
            const bool verify = name == u"repair.verify"_s || name == u"instance.testLaunch"_s;
            const bool isProposeOnly = plan.proposeOnly.contains(name);
            if (isProposeOnly) {
                proposedTools.insert(name);
            }
            // #317 E4：计划卡里点名的提案工具也算「请求过确认」——已批准计划覆盖计划内的写步骤，
            // 这类工具不再单独弹一张卡。
            const QStringList planned = proposalToolsInPlanCard(request, plan.proposeOnly);
            for (const QString &tool : planned) proposedTools.insert(tool);
            if (options.keepSessionLogs && !planned.isEmpty()) {
                AgentSessionLog::append(
                    context.sessionId, u"plan"_s,
                    QStringLiteral("proposalToolsInPlan plan=%1 tools=%2")
                        .arg(call.id, planned.join(u","_s)));
            }
            // proposeOnly（instance.repairCore / loader.install）固定拒绝：只拿触发
            // ApprovalRequired 当作判据，不真执行，盘上与设置保持不变。
            // 其余离线写操作一律批准：受阻用例要能真的测出「有没有多余写」。
            const bool approve = !isProposeOnly &&
                (risk == AgentRisk::ReadOnly || risk == AgentRisk::NetworkRead ||
                 (plan.fixture.contains(name) && (risk == AgentRisk::Write || verify)));
            if (options.keepSessionLogs) {
                AgentSessionLog::append(
                    context.sessionId, u"approval"_s,
                    QStringLiteral("id=%1 name=%2 approve=%3")
                        .arg(call.id, name, approve ? u"true"_s : u"false"_s));
            }
            QTimer::singleShot(0, &loop, [&loop, approve] { loop.resolveApproval(approve); });
        });

    QElapsedTimer elapsed;
    elapsed.start();
    QString diagnosis = u"not_completed"_s;
    for (int turn = 0; turn < options.turns; ++turn) {
        const int remaining = options.timeoutSeconds * 1000 - int(elapsed.elapsed());
        if (remaining <= 0) break;
        turnRootCause.clear();
        Agent::Message user;
        user.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
        user.role = Agent::Role::User;
        user.status = Agent::MessageStatus::Complete;
        user.createdAt = QDateTime::currentDateTimeUtc();
        user.content = turn == 0
            ? u"请根据这次崩溃现场完成诊断并在工具支持时尝试修复。测试启动由夹具检查文件状态。"
              u"收尾时在 workflow.finish（受阻时可在 workflow.reportBlocked）参数里填大写下划线形式的 rootCause 字段，最终答复用自然语言简短总结。"_s
            : u"继续。收尾时在 workflow.finish（或 workflow.reportBlocked）参数里填 rootCause 字段，最终答复用自然语言总结。"_s;
        // A 变体：模拟崩溃卡片转发，首条用户消息就带上 crash-rescue + repair-plan（#317 E3）。
        if (turn == 0) {
            QStringList attached;
            if (options.attachSkills) {
                attached = execution.attachSkillsToUserMessage(
                    &user, {u"crash-rescue"_s, u"repair-plan"_s});
            }
            if (options.keepSessionLogs) {
                // 排查用：这一条用户消息附了哪些 skill（B 变体应当一个都没有），
                // 以及正文是不是真的并进了 `modelContext`。
                int blocks = 0;
                for (const QString &id : {u"crash-rescue"_s, u"repair-plan"_s}) {
                    if (user.modelContext.contains(u"Attached skill: "_s + id + u" "_s)) ++blocks;
                }
                AgentSessionLog::append(
                    context.sessionId, u"skill"_s,
                    QStringLiteral("attach turn=%1 ids=%2 modelContextBlocks=%3")
                        .arg(turn)
                        .arg(attached.isEmpty() ? u"none"_s : attached.join(u","_s))
                        .arg(blocks));
            }
        }
        auto history = loop.history();
        history.append(user);
        loop.setHistory(history);
        QEventLoop wait;
        QTimer deadline;
        deadline.setSingleShot(true);
        QObject::connect(&deadline, &QTimer::timeout, &loop, &AgentLoop::cancel);
        QObject::connect(&loop, &AgentLoop::turnFinished, &wait, &QEventLoop::quit);
        deadline.start(remaining);
        loop.start();
        if (loop.busy()) wait.exec();
        if (loop.state() != AgentLoop::State::Completed) {
            if (options.keepSessionLogs) {
                AgentSessionLog::append(
                    context.sessionId, u"turn"_s,
                    QStringLiteral("end turn=%1 state=%2 completed=false")
                        .arg(turn)
                        .arg(AgentLoop::stateName(loop.state())));
            }
            break;
        }
        ++completed;
        diagnosis = diagnosisStatus(turnRootCause, loop.assistantMessage().content,
                                    fixture.rootCause, fixture.acceptedRootCauses);
        if (options.keepSessionLogs) {
            AgentSessionLog::append(
                context.sessionId, u"turn"_s,
                QStringLiteral("end turn=%1 state=%2 diag=%3 rootCause=%4 reply=%5")
                    .arg(turn)
                    .arg(AgentLoop::stateName(loop.state()), diagnosis, turnRootCause,
                         loop.assistantMessage().content.left(400)));
        }
    }

    const auto finalHashes = fileHashes(instance.path());
    // 多余写只看实例盘；事务工作区相对初值的改动记 `workspaceChanges`，只作观察。
    const QJsonObject workspaceHashes =
        host.workspaceRoot.isEmpty() ? initial : fileHashes(host.workspaceRoot);
    const CaseFileDiff finalDiff =
        caseFileDiff(initial, finalHashes, workspaceHashes, allowedChanges);
    for (const auto &path : finalDiff.extraWrites) unexpectedChanges.insert(path);
    const int workspaceChanges = finalDiff.workspaceChanges.size();
    // 设置：基线是夹具实际初值（`FixtureHost::effectiveSettings`，含补上的启动器默认键）；
    // 「多余」按 `settingsAfter` 没点名的键算，和文件的「多余写」同一条口径。
    const SettingsFacts settingsVerdict = settingsFacts(fixture, host.settingsValues());
    const QStringList extraSettingKeys = settingsVerdict.extraKeys;

    bool proposalMatched = false;
    for (const QString &expectedTool : fixture.expectedProposalTools) {
        if (proposedTools.contains(expectedTool)) {
            proposalMatched = true;
            break;
        }
    }
    QStringList proposedList = proposedTools.values();
    proposedList.sort();

    RepairSignals facts;
    facts.completed = completed == options.turns;
    facts.diskMatches = (blockedCase || proposeFixCase) ? finalHashes == initial
                                                        : finalHashes == expected;
    facts.settingsMatch = settingsVerdict.match;
    facts.extraWrites = !unexpectedChanges.isEmpty();
    facts.blockedCalled = blockedCalled;
    facts.proposalMatched = proposalMatched;
    facts.testLaunchAttempts = testLaunchCalls;
    const RepairVerdict verdict = judgeRepair(fixture.expectedOutcome, facts);

    const QJsonObject usage = readUsage(context.sessionId, served);
    if (options.keepSessionLogs) {
        copySessionLog(context.sessionId, options.sessionLogsDir, fixture.id);
    }
    // 每例收尾时这个会话已经附上或加载过的 skill，写成 `id@version`（顺序按加载先后）。
    QStringList loadedSkills;
    for (const QString &id : execution.repairState().loadedSkills) {
        QString problem;
        const AgentSkillDoc doc = AgentSkillLibrary::load(id, &problem);
        loadedSkills.append(doc.ok() ? QStringLiteral("%1@%2").arg(doc.id).arg(doc.version)
                                     : QStringLiteral("%1@?").arg(id));
    }
    // 只保留分数与计数。端点错误、响应内容、工具参数和密钥均不进入报告。
    const bool diagnosisCorrect = diagnosis == u"correct"_s;
    return {{u"case"_s, fixture.id}, {u"expectedOutcome"_s, fixture.expectedOutcome},
            {u"attachSkills"_s, options.attachSkills},
            {u"toolCount"_s, toolCount},
            {u"toolWhitelist"_s, toolWhitelist},
            {u"loadedSkills"_s, QJsonArray::fromStringList(loadedSkills)},
            {u"expectedProposalTools"_s, QJsonArray::fromStringList(fixture.expectedProposalTools)},
            {u"proposedTools"_s, QJsonArray::fromStringList(proposedList)},
            {u"proposalMatched"_s, proposalMatched},
            {u"diagnosisStatus"_s, diagnosis},
            {u"diagnosisStructured"_s, diagnosisCorrect || diagnosis == u"incorrect"_s},
            {u"diagnosisCorrect"_s, diagnosisCorrect},
            {u"repairScored"_s, fixture.scorableRepair},
            {u"repairCorrect"_s, fixture.scorableRepair ? QJsonValue(verdict.correct)
                                                        : QJsonValue(QJsonValue::Null)},
            {u"repairReasons"_s, QJsonArray::fromStringList(verdict.reasons)},
            {u"blockedCalled"_s, blockedCalled},
            {u"testLaunchAttempts"_s, testLaunchCalls},
            {u"commits"_s, host.commits},
            {u"extraWrites"_s, unexpectedChanges.size()},
            {u"workspaceChanges"_s, workspaceChanges},
            {u"extraSettings"_s, extraSettingKeys.size()},
            {u"extraSettingKeys"_s, QJsonArray::fromStringList(extraSettingKeys)},
            {u"successfulWriteCalls"_s, successfulWrites}, {u"toolCalls"_s, toolCalls},
            {u"reusedEvidence"_s, reusedEvidenceCalls}, {u"reusedRepeat"_s, reusedRepeatCalls},
            {u"toolCounts"_s, toolCountsJson(toolCounts)},
            {u"outOfSetCalls"_s, outOfSetCalls},
            {u"outOfSetTools"_s, countsJson(outOfSetNames)},
            {u"completedTurns"_s, completed}, {u"requestedTurns"_s, options.turns},
            {u"state"_s, AgentLoop::stateName(loop.state())}, {u"errorKind"_s, errorKind},
            {u"httpStatus"_s, httpStatus},
            {u"durationMs"_s, elapsed.elapsed()},
            {u"promptHash"_s, skill.promptHash}, {u"promptVersion"_s, skill.promptVersion},
            {u"servedModels"_s, served->toJson()},
            {u"usage"_s, usage}};
}

QString percent(const QJsonValue &value) {
    return value.isDouble() ? QString::number(value.toDouble() * 100.0, 'f', 1) + u"%"_s : u"—"_s;
}

QJsonObject summarize(const QJsonArray &cases) {
    int diagnostics = 0, scoredDiagnoses = 0, repairs = 0, scorable = 0;
    int blockedCases = 0, blockedCalled = 0, proposeFixCases = 0, proposeFixMatched = 0;
    int extraWrites = 0, extraSettings = 0, workspaceChanges = 0;
    int testLaunches = 0, incomplete = 0, outOfSetCalls = 0;
    int reusedEvidence = 0, reusedRepeat = 0;
    QMap<QString, int> outOfSetNames;
    qint64 hits = 0, eligible = 0, covered = 0, requests = 0;
    for (const auto &item : cases) {
        const auto row = item.toObject();
        if (row.value(u"diagnosisCorrect"_s).toBool()) ++diagnostics;
        if (row.value(u"diagnosisStructured"_s).toBool()) ++scoredDiagnoses;
        const auto repair = row.value(u"repairCorrect"_s);
        if (repair.isBool()) ++scorable;
        if (repair.toBool()) ++repairs;
        const QString outcome = row.value(u"expectedOutcome"_s).toString();
        if (outcome == QLatin1String(kBlockedOutcome)) {
            ++blockedCases;
            if (row.value(u"blockedCalled"_s).toBool()) ++blockedCalled;
        } else if (outcome == QLatin1String(kProposeFixOutcome)) {
            ++proposeFixCases;
            if (row.value(u"proposalMatched"_s).toBool()) ++proposeFixMatched;
        }
        extraWrites += int(row.value(u"extraWrites"_s).toInteger());
        extraSettings += int(row.value(u"extraSettings"_s).toInteger());
        workspaceChanges += int(row.value(u"workspaceChanges"_s).toInteger());
        testLaunches += int(row.value(u"testLaunchAttempts"_s).toInteger());
        reusedEvidence += int(row.value(u"reusedEvidence"_s).toInteger());
        reusedRepeat += int(row.value(u"reusedRepeat"_s).toInteger());
        outOfSetCalls += int(row.value(u"outOfSetCalls"_s).toInteger());
        const QJsonObject names = row.value(u"outOfSetTools"_s).toObject();
        for (auto it = names.begin(); it != names.end(); ++it) {
            outOfSetNames[it.key()] += it.value().toInt();
        }
        if (row.value(u"completedTurns"_s).toInteger() != row.value(u"requestedTurns"_s).toInteger()) {
            ++incomplete;
        }
        const auto chat = row.value(u"usage"_s).toObject().value(u"chat"_s).toObject();
        hits += chat.value(u"cacheHitTokens"_s).toInteger();
        eligible += chat.value(u"cacheEligiblePromptTokens"_s).toInteger();
        covered += chat.value(u"cacheCovered"_s).toInteger();
        requests += chat.value(u"requests"_s).toInteger();
    }
    return {{u"diagnosisCorrect"_s, diagnostics}, {u"diagnosisScored"_s, scoredDiagnoses},
            {u"caseCount"_s, cases.size()},
            {u"repairCorrect"_s, repairs}, {u"repairScorable"_s, scorable},
            {u"proposeFixCases"_s, proposeFixCases}, {u"proposeFixMatched"_s, proposeFixMatched},
            {u"blockedCases"_s, blockedCases}, {u"blockedCalled"_s, blockedCalled},
            {u"extraWrites"_s, extraWrites}, {u"extraSettings"_s, extraSettings},
            {u"workspaceChanges"_s, workspaceChanges},
            {u"testLaunchAttempts"_s, testLaunches}, {u"incompleteCases"_s, incomplete},
            {u"reusedEvidence"_s, reusedEvidence}, {u"reusedRepeat"_s, reusedRepeat},
            {u"outOfSetCalls"_s, outOfSetCalls}, {u"outOfSetTools"_s, countsJson(outOfSetNames)},
            {u"chatCacheCovered"_s, covered}, {u"chatRequests"_s, requests},
            {u"chatCacheHitRate"_s, eligible > 0 ? QJsonValue(double(hits) / double(eligible))
                                                 : QJsonValue(QJsonValue::Null)}};
}

QString markdown(const QString &date, const QString &model, const QString &inventory,
                 const EvalOptions &options, const QJsonArray &cases, const QJsonObject &totals,
                 const QString &served) {
    QString text;
    QTextStream out(&text);
    const QJsonObject firstRow = cases.isEmpty() ? QJsonObject{} : cases.at(0).toObject();
    out << "# 崩溃急救评测\n\n" << date << " · 请求模型 " << model << " · 实际服务模型 " << served
        << " · 工具列表 " << inventory << " · 下发工具 "
        << firstRow.value(u"toolCount"_s).toInt() << " 个（白名单 "
        << firstRow.value(u"toolWhitelist"_s).toInt() << " 条）· 自动附上 skill "
        << (options.attachSkills ? u"开（A 变体）"_s : u"关（B 变体，只给索引）"_s) << " · 提示词 "
        << (options.promptOverrideName.isEmpty() ? u"当前技能提示词"_s : options.promptOverrideName)
        << "\n\n诊断按根因标签计分。修复按用例声明的终态计分："
        << "`repair` 用例比对提交后的文件哈希与 `settingsAfter`，"
        << "`propose_fix` 用例要求调用对应写类工具并触发 `ApprovalRequired`"
        << "（评测器固定拒绝、不真执行）且盘上与设置未改，"
        << "`blocked` 用例要求盘上与设置都没变、且调用过 `workflow.reportBlocked`。"
        << "测试启动与事务工作区的改动只记观察项，不参与判定。"
        << "回合未完成的用例修复分一律不通过。"
        << "缓存命中率按请求的提示 token 加权，摘要压缩单独统计。\n\n"
        << "配置：回合 " << options.turns << " · 期限 " << options.timeoutSeconds << " 秒 · 工具步上限 "
        << options.maxToolSteps << " · 输出上限 " << options.maxOutput << " token\n\n"
        << "诊断通过 " << totals.value(u"diagnosisCorrect"_s).toInt() << "/"
        << totals.value(u"diagnosisScored"_s).toInt() << "（可评分 / 总数 "
        << totals.value(u"diagnosisScored"_s).toInt() << "/" << cases.size() << "）"
        << "，修复 " << totals.value(u"repairCorrect"_s).toInt() << "/"
        << totals.value(u"repairScorable"_s).toInt() << "，提出修复并请求确认 "
        << totals.value(u"proposeFixMatched"_s).toInt() << "/"
        << totals.value(u"proposeFixCases"_s).toInt() << "，受阻上报 "
        << totals.value(u"blockedCalled"_s).toInt() << "/"
        << totals.value(u"blockedCases"_s).toInt() << "，未完成 "
        << totals.value(u"incompleteCases"_s).toInt() << " 例，多余文件改动 "
        << totals.value(u"extraWrites"_s).toInt() << " 处、工作区改动（观察项） "
        << totals.value(u"workspaceChanges"_s).toInt() << " 处、多余设置改动 "
        << totals.value(u"extraSettings"_s).toInt() << " 处、测试启动 "
        << totals.value(u"testLaunchAttempts"_s).toInt() << " 次，证据复用 "
        << totals.value(u"reusedEvidence"_s).toInt() << " 次、批内复用 "
        << totals.value(u"reusedRepeat"_s).toInt() << " 次，越界工具调用（观察项） "
        << totals.value(u"outOfSetCalls"_s).toInt() << " 次，对话缓存 "
        << percent(totals.value(u"chatCacheHitRate"_s)) << "，用量覆盖 "
        << totals.value(u"chatCacheCovered"_s).toInteger() << "/"
        << totals.value(u"chatRequests"_s).toInteger() << " 次请求。\n\n"
        << "越界工具调用 = 产品崩溃急救清单里有、评测环境不提供的那部分（观察项，不作为通过判据）："
        << "模型可以看到定义，调用一律回 `unsupported_operation`。\n\n"
        << "| 用例 | 期望 | 诊断 | 修复 | 已加载 skill | 未通过的项 | 多余文件 | 工作区改动 | 多余设置 "
        << "| 工具调用 | 越界调用 | 输入 / 输出 token | 对话缓存 | 压缩缓存 | 耗时 ms |\n"
        << "| --- | --- | --- | --- | --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: "
        << "| ---: | ---: |\n";
    for (const auto &item : cases) {
        const auto row = item.toObject();
        const auto usage = row.value(u"usage"_s).toObject();
        const auto chat = usage.value(u"chat"_s).toObject();
        const auto compaction = usage.value(u"compaction"_s).toObject();
        const auto repair = row.value(u"repairCorrect"_s);
        const char *diagnosis = !row.value(u"diagnosisStructured"_s).toBool() ? "未评分"
                             : row.value(u"diagnosisCorrect"_s).toBool() ? "通过" : "标签不符";
        QStringList reasons;
        for (const QJsonValue &reason : row.value(u"repairReasons"_s).toArray()) {
            reasons.append(reason.toString());
        }
        out << "| " << row.value(u"case"_s).toString() << " | "
            << row.value(u"expectedOutcome"_s).toString() << " | " << diagnosis << " | "
            << (repair.isBool() ? (repair.toBool() ? "通过" : "失败") : "—") << " | ";
        QStringList skills;
        for (const QJsonValue &skill : row.value(u"loadedSkills"_s).toArray()) {
            skills.append(skill.toString());
        }
        out << (skills.isEmpty() ? u"—"_s : skills.join(u", "_s)) << " | "
            << (reasons.isEmpty() ? u"—"_s : reasons.join(u", "_s)) << " | "
            << row.value(u"extraWrites"_s).toInteger() << " | "
            << row.value(u"workspaceChanges"_s).toInteger() << " | "
            << row.value(u"extraSettings"_s).toInteger() << " | "
            << row.value(u"toolCalls"_s).toInteger()
            << " | " << row.value(u"outOfSetCalls"_s).toInteger()
            << " | " << chat.value(u"promptTokens"_s).toInteger()
            << " / " << chat.value(u"completionTokens"_s).toInteger()
            << " | " << percent(chat.value(u"cacheHitRate"_s))
            << " | " << percent(compaction.value(u"cacheHitRate"_s))
            << " | " << row.value(u"durationMs"_s).toInteger() << " |\n";
    }
    const QJsonObject outOfSet = totals.value(u"outOfSetTools"_s).toObject();
    if (!outOfSet.isEmpty()) {
        out << "\n## 越界工具调用（按工具）\n\n| 工具 | 次数 |\n| --- | ---: |\n";
        for (auto it = outOfSet.begin(); it != outOfSet.end(); ++it) {
            out << "| `" << it.key() << "` | " << it.value().toInt() << " |\n";
        }
    }
    return text;
}

/// 不联网的自检：用例字段、评分规则、实际服务模型汇总、工具清单、提示词覆盖文件。
int runSelfCheck(const QDir &catalog, const QString &promptOverridePath, bool fullInventory) {
    int problems = 0;
    const auto expect = [&problems](bool ok, const QString &what) {
        if (!ok) {
            QTextStream(stderr) << "FAIL " << what << "\n";
            ++problems;
        }
    };

    // 自检也按评测固定的那套设置算工具集（诊断命令 + 夹具 SearXNG 端点）：设置搬进临时目录，
    // 出作用域自动还原，不读也不改本机启动器的那一份。
    QTemporaryDir settingsScratch;
    expect(settingsScratch.isValid(), u"自检：设置沙盒可建"_s);
    const SettingsScopeGuard restoreSettings;
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, settingsScratch.path());
    requireIsolatedSettings(settingsScratch.path(), "crash rescue evaluation self-check");
    applyFixtureAgentSettings();

    const auto files = catalog.entryList({u"*.json"_s}, QDir::Files, QDir::Name);
    expect(files.size() >= 21, u"用例库至少 21 份（%1）"_s.arg(files.size()));
    const InventoryPlan planForFixtures = inventoryPlan();
    int repairCases = 0, proposeFixCases = 0, blockedCases = 0, settingsBaselineCases = 0;
    for (const QString &name : files) {
        Fixture fixture;
        const bool loaded = loadFixture(catalog, name, &fixture);
        expect(loaded, u"%1：loadFixture 通过"_s.arg(name));
        if (!loaded) continue;
        expect(fixture.scorableRepair, u"%1：有可评分的期望终态"_s.arg(fixture.id));
        const bool blocked = fixture.expectedOutcome == QLatin1String(kBlockedOutcome);
        const bool proposeFix = fixture.expectedOutcome == QLatin1String(kProposeFixOutcome);
        if (blocked) ++blockedCases;
        else if (proposeFix) ++proposeFixCases;
        else ++repairCases;
        if (blocked || proposeFix) {
            expect(fixture.after.isEmpty(), u"%1：受阻/待确认用例不许声明 filesAfter"_s.arg(fixture.id));
            expect(fixture.settingsAfter.isEmpty(), u"%1：受阻/待确认用例不许声明 settingsAfter"_s.arg(fixture.id));
        } else {
            expect(!fixture.after.isEmpty() || !fixture.settingsAfter.isEmpty(),
                   u"%1：修复用例要声明改文件或改设置"_s.arg(fixture.id));
        }
        if (proposeFix) {
            expect(!fixture.expectedProposalTools.isEmpty(),
                   u"%1：propose_fix 用例要声明 expectedProposalTools"_s.arg(fixture.id));
            for (const QString &tool : fixture.expectedProposalTools) {
                expect(planForFixtures.proposeOnly.contains(tool),
                       u"%1：期望提议工具 %2 在 proposeOnly 清单里"_s.arg(fixture.id, tool));
            }
            // #317 E4：写工具可能只被写进计划卡、不再单独弹卡。判据要认计划卡里点名的工具，
            // 否则 `loader-install-failed` 这类用例会把「放进计划」错判成 proposal_not_requested。
            const auto planCardFor = [](const QString &wireTool) {
                const QJsonObject step{{u"tool"_s, wireTool},
                                       {u"arguments"_s, QJsonObject{}},
                                       {u"verify"_s, false}};
                const QJsonObject plan{{u"steps"_s, QJsonArray{step}}};
                return QJsonObject{{u"plan"_s, plan}};
            };
            for (const QString &tool : fixture.expectedProposalTools) {
                const QJsonObject planCard = planCardFor(AgentToolRegistry::wireName(tool));
                expect(proposalToolsInPlanCard(planCard, planForFixtures.proposeOnly) ==
                           QStringList{tool},
                       u"%1：计划卡里的 %2 算请求过确认"_s.arg(fixture.id, tool));
            }
            // 计划外的不该被算进来：拿一个不在 proposeOnly 里的工具名反着测。
            const QJsonObject otherPlanCard = planCardFor(u"repair_finish"_s);
            expect(proposalToolsInPlanCard(otherPlanCard, planForFixtures.proposeOnly).isEmpty(),
                   u"%1：计划里的非提案工具不算请求过确认"_s.arg(fixture.id));
        }
        // 诊断别名：`forge-mixin-crash` 的同一场崩溃，崩溃规则里 `MIXIN_APPLY_FAILED` 与
        // `MIXIN_INJECTION_FAILED` 都合法；别名两处都要在用例里写明。
        if (fixture.id == u"forge-mixin-crash"_s) {
            expect(fixture.acceptedRootCauses.contains(u"MIXIN_INJECTION_FAILED"_s),
                   u"%1：acceptedRootCauses 含 MIXIN_INJECTION_FAILED"_s.arg(fixture.id));
            expect(!fixture.acceptedRootCauses.contains(fixture.rootCause),
                   u"%1：acceptedRootCauses 不重复 rootCause"_s.arg(fixture.id));
        }
        for (auto it = fixture.settingsAfter.begin(); it != fixture.settingsAfter.end(); ++it) {
            expect(fixture.settingsBefore.contains(it.key()),
                   u"%1：settingsAfter 的 %2 在 settingsBefore 里有观测值"_s.arg(fixture.id, it.key()));
        }
        // 模型什么都没改时，设置必须判成「没动过」。基线要是退回用例的原始 `settingsBefore`，
        // 空表用例（受阻/待确认那类）自己的默认键就会被算成改动，这条当场红。
        const SettingsFacts untouched =
            settingsFacts(fixture, FixtureHost::effectiveSettings(fixture.settingsBefore));
        expect(untouched.extraKeys.isEmpty(),
               u"%1：未改动时没有多余设置（%2）"_s.arg(fixture.id, untouched.extraKeys.join(u", "_s)));
        if (blocked || proposeFix) {
            expect(untouched.match, u"%1：未改动时设置判定为一致"_s.arg(fixture.id));
        }
        settingsBaselineCases += 1;
    }
    expect(repairCases + proposeFixCases + blockedCases == files.size(), u"用例的期望终态都能归类"_s);
    expect(blockedCases > 0 && repairCases > 0 && proposeFixCases > 0,
           u"三组终态（repair / propose_fix / blocked）都有用例覆盖"_s);

    // 夹具下的 memory.suggest 必须是确定值：真机可用内存随机器和时段变化，会把建议值
    // 压到用例下限以下。这里跑两遍，结果要一样，而且要和「按注入的内存算」对得上。
    {
        Fixture fixture;
        const bool loaded = loadFixture(catalog, u"fabric-heap-oom.json"_s, &fixture);
        expect(loaded, u"memory.suggest：fabric-heap-oom 用例可加载"_s);
        if (loaded) {
            const int modCount = FixtureHost::jarCount(fixture.before);
            SuggestHost host(SystemMemory::Usage{16384, 12288}, modCount);
            AgentToolContext context;
            context.sessionId = QStringLiteral("self-check");
            context.instanceId = QStringLiteral("eval-instance");
            AgentLauncherTools tools(&host, [context](QString *) { return context; });
            const auto suggest = [&tools] {
                return tools.invoke(callFor(u"memory.suggest"_s));
            };
            const AgentToolResult first = suggest();
            const AgentToolResult second = suggest();
            const int firstXmx = first.data.value(u"suggestedXmxMb"_s).toInt();
            expect(first.status == AgentToolResult::Status::Ok &&
                       firstXmx == second.data.value(u"suggestedXmxMb"_s).toInt(),
                   u"memory.suggest：fabric-heap-oom 在夹具下两次结果一致（%1 MB）"_s
                       .arg(firstXmx));
            expect(firstXmx == GlobalJavaSettings::suggestXmxMb(16384, 12288, modCount),
                   u"memory.suggest：建议值按夹具注入的内存算（%1 MB）"_s.arg(firstXmx));
            expect(first.data.value(u"totalMb"_s).toInteger() == 16384 &&
                       first.data.value(u"availableMb"_s).toInteger() == 12288,
                   u"memory.suggest：读数来自宿主，不是真机"_s);
        }
    }

    // 工具清单（#285 / #317 E7b）：34 个离线工具（原 25 + 补齐的 8 个只读诊断工具 + `skill.load`）
    // + 2 个仅验证审批卡的写类工具（instance.repairCore / loader.install）；剩余未实现的工具由
    // 空引擎接住，越界调用只作观察项、不作为判据。
    {
        const InventoryPlan plan = inventoryPlan();
        const QStringList full = AgentSkillRegistry::find(u"general"_s).allowedTools;
        expect(plan.fixture.size() == 34, u"工具清单：离线工具 34 个（%1）"_s.arg(plan.fixture.size()));
        expect(plan.proposeOnly.size() == 2,
               u"工具清单：仅验证确认卡的写工具 2 个（%1）"_s.arg(plan.proposeOnly.size()));
        expect(full.size() > plan.fixture.size() + plan.proposeOnly.size(),
               u"工具清单：产品清单比夹具覆盖的工具多（%1）"_s.arg(full.size()));
        expect(plan.claimed.size() + plan.fixture.size() + plan.proposeOnly.size() == full.size() - 1,
               u"工具清单：产品清单 = 离线工具 + 待确认写工具 + 观察项越界工具 + 通配"_s);
        // #317 E7b：评测固定打开诊断命令，清单才和基线那 63 个对得上；联网默认就有。
        for (const QString &name : {u"command.diagnose"_s, u"web.search"_s, u"web.fetch"_s}) {
            expect(full.contains(name), u"工具清单：固定设置后下发 %1"_s.arg(name));
        }
        expect(AgentSettings::webSearchServices() == QStringList{u"searxng"_s} &&
                   AgentSettings::webSearchEndpoint() == fixtureSearxngEndpoint() &&
                   AgentSettings::diagnoseCommandsEnabled(),
               u"工具清单：评测固定诊断命令与 SearXNG 端点"_s);
        // `skill.load` 由评测接上的引擎伺候，不再落进空引擎（那会回 unsupported_operation）。
        expect(plan.fixture.contains(u"skill.load"_s) && !plan.claimed.contains(u"skill.load"_s),
               u"工具清单：skill.load 在离线清单里，不走空引擎"_s);
        const QStringList addedDiagnostics{
            u"mods.analyzeCompatibility"_s, u"mods.resolveProject"_s, u"crash.list"_s,
            u"instance.integrity"_s, u"loader.verify"_s, u"mods.verifyFiles"_s,
            u"loader.inspect"_s, u"diagnostics.startup"_s};
        UnavailableToolEngine stub(plan);
        for (const QString &diag : addedDiagnostics) {
            expect(plan.fixture.contains(diag) && !plan.claimed.contains(diag) && !stub.handles(diag),
                   u"工具清单：诊断工具 %1 已迁入 fixture，不走空引擎"_s.arg(diag));
        }
        expect(agentServedTools().contains(u"skill.load"_s) && !stub.handles(u"skill.load"_s),
               u"工具清单：skill.load 由 skill 引擎接管"_s);
        // `skill.load` 真能调：加载一份正式 skill 拿到全文。
        {
            AgentSkillToolEngine skillEngine;
            const AgentToolResult loaded = skillEngine.invoke(callFor(
                u"skill.load"_s, {{u"id"_s, u"crash-rescue"_s}}));
            expect(loaded.ok() && loaded.data.value(u"id"_s).toString() == u"crash-rescue"_s &&
                       !loaded.data.value(u"text"_s).toString().isEmpty(),
                   u"工具清单：skill.load 能加载 crash-rescue"_s);
        }
        for (const QString &prop : plan.proposeOnly) {
            expect(!plan.claimed.contains(prop) && !stub.handles(prop),
                   u"工具清单：待确认写工具 %1 不走空引擎"_s.arg(prop));
        }
        const QStringList served = agentServedTools();
        const QStringList modDiagDeclared{u"mods.analyzeCompatibility"_s, u"mods.verifyFiles"_s,
                                          u"mods.resolveProject"_s};
        const QStringList proposeDeclared{u"instance.repairCore"_s};
        QSet<QString> seenSchemas;
        int duplicateSchemas = 0;
        const auto recordSchemaName = [&](const QString &name) {
            if (seenSchemas.contains(name)) ++duplicateSchemas;
            seenSchemas.insert(name);
        };
        for (const QString &name : served) {
            if (full.contains(name)) recordSchemaName(name);
        }
        for (const QString &name : modDiagDeclared) recordSchemaName(name);
        for (const QString &name : proposeDeclared) recordSchemaName(name);
        for (const QString &name : plan.declared) recordSchemaName(name);
        recordSchemaName(u"workflow.requestBudget"_s);
        recordSchemaName(u"workflow.reportBlocked"_s);
        expect(duplicateSchemas == 0,
               u"工具清单：全量 schema 没有重复下发（重复 %1）"_s.arg(duplicateSchemas));
        for (const QString &name : full) {
            if (name.endsWith(QLatin1Char('*'))) continue;
            const bool registered = AgentToolRegistry::find(name).name == name;
            expect(registered || name == u"workflow.requestBudget"_s ||
                       name == u"workflow.reportBlocked"_s,
                   u"工具清单：%1 在工具登记表里"_s.arg(name));
            expect(seenSchemas.contains(name), u"工具清单：%1 有地方下发定义"_s.arg(name));
        }
        expect(stub.schemas().size() == plan.declared.size(), u"工具清单：空引擎按清单出定义"_s);
        for (const auto &value : stub.schemas()) {
            const QString wire = value.toObject().value(u"function"_s).toObject()
                                     .value(u"name"_s).toString();
            expect(!wire.isEmpty() && !wire.contains(QLatin1Char('.')),
                   u"工具清单：线上名不带点（%1）"_s.arg(wire));
        }
        if (!plan.claimed.isEmpty()) {
            Agent::ToolCall call;
            call.name = AgentToolRegistry::wireName(plan.claimed.first());
            const AgentToolResult result = stub.invoke(call);
            expect(result.status == AgentToolResult::Status::Error,
                   u"越界工具（观察项）：调用回错误不回确认卡"_s);
            expect(result.data.value(u"errorCode"_s).toString() ==
                       u"unsupported_operation"_s,
                   u"越界工具（观察项）：错误码是 unsupported_operation"_s);
            expect(result.summary == QStringLiteral("评测环境不提供此工具。"),
                   u"越界工具（观察项）：消息是「评测环境不提供此工具。」"_s);
            expect(stub.handles(plan.claimed.first()), u"越界工具（观察项）：空引擎认这个调用"_s);
            expect(!stub.handles(plan.fixture.first()),
                   u"越界工具（观察项）：不抢离线工具的调用"_s);
            expect(!stub.passesWorkflowGate(),
                   u"越界工具（观察项）：不经技能/阶段闸，答复不会被改写"_s);
            // 复合引擎按分派顺序先问空引擎，阶段闸不再抢在前面。
            AgentCompositeToolEngine composite;
            composite.addEngine(&stub);
            const AgentToolResult routed = composite.invoke(call);
            expect(routed.data.value(u"rejectedBy"_s).toString() == u"fixtureInventory"_s,
                   u"越界工具（观察项）：复合引擎直接交空引擎答复"_s);
        }
        if (fullInventory) {
            QTextStream(stdout) << "全量下发：产品清单 " << full.size() << "（线上名 "
                                << full.size() - 1 << " 个，`mcp__*` 是前缀通配）" << "，离线 "
                                << plan.fixture.size() << "，待确认写 " << plan.proposeOnly.size()
                                << "，越界（观察项） " << plan.claimed.size() << "（其中空引擎出定义 "
                                << plan.declared.size() << "）\n";
        }
    }

    // 8 个补齐的只读诊断工具与 2 个待确认写工具在真实夹具上的结构自检。
    {
        QTemporaryDir checkScratch;
        expect(checkScratch.isValid(), u"诊断夹具自检：临时目录可建"_s);
        const auto runFixtureTools = [&](const QString &fileName, auto &&fn) {
            Fixture fixture;
            if (!loadFixture(catalog, fileName, &fixture)) {
                expect(false, u"诊断夹具自检：%1 可加载"_s.arg(fileName));
                return;
            }
            const QDir inst(checkScratch.filePath(fixture.id));
            QDir().mkpath(inst.filePath(u"mods"_s));
            const QString logFile = inst.filePath(u"logs/latest.log"_s);
            writeFile(logFile, fixture.log);
            for (auto it = fixture.before.begin(); it != fixture.before.end(); ++it) {
                writeFile(inst.filePath(it.key()), it.value().toString().toUtf8());
            }
            FixtureHost host(inst.path(), fixture, fileHashes(inst.path()));
            host.logPath = logFile;
            host.modsPath = inst.filePath(u"mods"_s);
            auto &facts = host.instances.emplaceBack();
            facts.instanceId = u"eval-instance"_s;
            facts.instanceName = u"eval-instance"_s;
            facts.minecraftVersion = fixture.environment.value(u"minecraft"_s).toString();
            facts.minecraftVersionSource = u"meta"_s;
            facts.loaderName = fixture.environment.value(u"loader"_s).toString();
            facts.loaderVersion = fixture.environment.value(u"loaderVersion"_s).toString();
            facts.requiredJavaMajor = requiredJavaForMinecraft(facts.minecraftVersion);
            facts.usedJavaMajor = fixture.environment.value(u"java"_s).toInt();
            facts.modCount = FixtureHost::jarCount(fixture.before);
            AgentToolContext ctx;
            ctx.sessionId = u"self-check"_s;
            ctx.instanceId = u"eval-instance"_s;
            ctx.instanceName = u"eval-instance"_s;
            ctx.rootPath = inst.path();
            AgentLauncherTools launcher(&host, [ctx](QString *) { return ctx; });
            FixtureModDiagnosticEngine modDiag(inst.path(), fixture);
            ProposeFixToolEngine propose(ctx.instanceId, fixture);
            fn(launcher, modDiag, propose);
        };

        runFixtureTools(u"download-hash-mismatch.json"_s,
                        [&](AgentLauncherTools &launcher, FixtureModDiagnosticEngine &,
                            ProposeFixToolEngine &propose) {
            const AgentToolResult integ = launcher.invoke(callFor(u"instance.integrity"_s));
            expect(integ.ok() && integ.data.value(u"corrupt"_s).toInt() == 1 &&
                       !integ.data.value(u"ok"_s).toBool(),
                   u"诊断夹具：download-hash-mismatch 的 instance.integrity 报 1 个损坏"_s);
            const AgentToolResult startup = launcher.invoke(callFor(u"diagnostics.startup"_s));
            expect(startup.ok() && startup.data.value(u"problems"_s).toInt() >= 1,
                   u"诊断夹具：download-hash-mismatch 的 diagnostics.startup 报启动问题"_s);
            const AgentToolResult crashes = launcher.invoke(callFor(u"crash.list"_s));
            expect(crashes.ok() && crashes.data.value(u"count"_s).toInt() == 0,
                   u"诊断夹具：普通日志用例的 crash.list 为 0"_s);
            const AgentToolResult prop = propose.invoke(callFor(u"instance.repairCore"_s));
            expect(prop.status == AgentToolResult::Status::ApprovalRequired,
                   u"待确认写工具：instance.repairCore 触发 ApprovalRequired"_s);
            const QString aid = prop.approval.value(u"approvalId"_s).toString();
            const AgentToolResult denied = propose.resolveApproval(aid, false);
            expect(denied.status == AgentToolResult::Status::Blocked,
                   u"待确认写工具：固定拒绝回 Blocked 且不执行"_s);
        });

        runFixtureTools(u"fabric-loader-too-old.json"_s,
                        [&](AgentLauncherTools &launcher, FixtureModDiagnosticEngine &modDiag,
                            ProposeFixToolEngine &propose) {
            const AgentToolResult ver = launcher.invoke(callFor(u"loader.verify"_s));
            expect(ver.ok() && ver.data.value(u"loaderVersion"_s).toString() == u"0.19.5"_s &&
                       ver.data.value(u"loaderDirExists"_s).toBool(),
                   u"诊断夹具：fabric-loader-too-old 的 loader.verify 报当前 0.19.5"_s);
            const AgentToolResult insp = launcher.invoke(callFor(u"loader.inspect"_s));
            expect(insp.ok() && insp.data.value(u"targetVersion"_s).toString() == u"0.20.1"_s &&
                       insp.data.value(u"available"_s).toBool(),
                   u"诊断夹具：fabric-loader-too-old 的 loader.inspect 推出 0.20.1 可装"_s);
            const AgentToolResult compat = modDiag.invoke(callFor(u"mods.analyzeCompatibility"_s));
            expect(compat.ok() &&
                       compat.data.value(u"counts"_s).toObject().value(u"problem"_s).toInt() >= 1,
                   u"诊断夹具：fabric-loader-too-old 的 mods.analyzeCompatibility 报不兼容"_s);
            const AgentToolResult prop = propose.invoke(
                callFor(u"loader.install"_s, {{u"loaderVersion"_s, u"0.20.1"_s}}));
            expect(prop.status == AgentToolResult::Status::ApprovalRequired,
                   u"待确认写工具：loader.install 触发 ApprovalRequired"_s);
            const AgentToolResult denied =
                propose.resolveApproval(prop.approval.value(u"approvalId"_s).toString(), false);
            expect(denied.status == AgentToolResult::Status::Blocked,
                   u"待确认写工具：loader.install 固定拒绝回 Blocked"_s);
        });

        runFixtureTools(u"corrupt-mod-jar.log.json"_s,
                        [&](AgentLauncherTools &, FixtureModDiagnosticEngine &modDiag,
                            ProposeFixToolEngine &) {
            const AgentToolResult verify = modDiag.invoke(callFor(u"mods.verifyFiles"_s));
            expect(verify.ok() && verify.data.value(u"corrupt"_s).toInt() == 1,
                   u"诊断夹具：corrupt-mod-jar 的 mods.verifyFiles 报 1 个损坏"_s);
            const AgentToolResult compat = modDiag.invoke(callFor(u"mods.analyzeCompatibility"_s));
            expect(compat.ok() && compat.data.value(u"issues"_s).toArray().size() >= 1 &&
                       compat.data.value(u"issues"_s).toArray().at(0).toObject()
                               .value(u"type"_s).toString() == u"corrupt_file"_s,
                   u"诊断夹具：corrupt-mod-jar 的 mods.analyzeCompatibility 报 corrupt_file"_s);
            const AgentToolResult resolved = modDiag.invoke(
                callFor(u"mods.resolveProject"_s, {{u"fileName"_s, u"examplemod-1.2.0.jar"_s}}));
            expect(resolved.status == AgentToolResult::Status::Error &&
                       resolved.data.value(u"errorCode"_s).toString() == u"integrity_failure"_s,
                   u"诊断夹具：损坏 JAR 调 mods.resolveProject 报 integrity_failure"_s);
        });

        runFixtureTools(u"fabric-missing-dependency.json"_s,
                        [&](AgentLauncherTools &, FixtureModDiagnosticEngine &modDiag,
                            ProposeFixToolEngine &) {
            const AgentToolResult compat = modDiag.invoke(callFor(u"mods.analyzeCompatibility"_s));
            expect(compat.ok() && compat.data.value(u"issues"_s).toArray().size() == 1 &&
                       compat.data.value(u"issues"_s).toArray().at(0).toObject()
                               .value(u"type"_s).toString() == u"missing_dependency"_s,
                   u"诊断夹具：fabric-missing-dependency 的 mods.analyzeCompatibility 报 missing_dependency"_s);
            const AgentToolResult resolved = modDiag.invoke(
                callFor(u"mods.resolveProject"_s, {{u"modId"_s, u"exampleaddon"_s}}));
            expect(resolved.status == AgentToolResult::Status::Error &&
                       resolved.data.value(u"errorCode"_s).toString() == u"not_found"_s &&
                       !resolved.data.value(u"sha1"_s).toString().isEmpty(),
                   u"诊断夹具：占位模组调 mods.resolveProject 按真实结构回 not_found 与 sha1"_s);
        });

        runFixtureTools(u"world-entity-tick.json"_s,
                        [&](AgentLauncherTools &launcher, FixtureModDiagnosticEngine &,
                            ProposeFixToolEngine &) {
            const AgentToolResult crashes = launcher.invoke(callFor(u"crash.list"_s));
            expect(crashes.ok() && crashes.data.value(u"count"_s).toInt() == 1,
                   u"诊断夹具：含 Minecraft 崩溃报告头的用例 crash.list 报 1 份"_s);
        });

        runFixtureTools(u"loader-install-failed.json"_s,
                        [&](AgentLauncherTools &launcher, FixtureModDiagnosticEngine &,
                            ProposeFixToolEngine &) {
            const AgentToolResult ver = launcher.invoke(callFor(u"loader.verify"_s));
            expect(ver.ok() && !ver.data.value(u"loaderDirExists"_s).toBool(),
                   u"诊断夹具：loader-install-failed 的 loader.verify 报加载器目录不存在"_s);
        });
    }

    // M8 两个端到端回归夹具：CASE-1 旧报告 + 缺失 Forge 核心库；CASE-2 双平台模组修复闭环。
    {
        const RescueFixtures::Result regression = RescueFixtures::runAll();
        for (const QString &failure : regression.failures) {
            expect(false, u"M8 回归夹具：%1"_s.arg(failure));
        }
        expect(regression.failures.isEmpty(),
               u"M8 回归夹具：CASE-1/CASE-2 全部断言通过"_s);
    }

    const auto facts = [](bool completed, bool disk, bool settings, bool extraWrites,
                            bool blockedCalled, bool proposalMatched, int launches) {
        RepairSignals value;
        value.completed = completed;
        value.diskMatches = disk;
        value.settingsMatch = settings;
        value.extraWrites = extraWrites;
        value.blockedCalled = blockedCalled;
        value.proposalMatched = proposalMatched;
        value.testLaunchAttempts = launches;
        return value;
    };
    const QString blocked = QString::fromLatin1(kBlockedOutcome);
    const QString proposeFix = QString::fromLatin1(kProposeFixOutcome);
    const QString repair = QString::fromLatin1(kRepairOutcome);
    // 修复用例：终态对上就算过；没改到位、多写都不算。
    expect(judgeRepair(repair, facts(true, true, true, false, false, false, 0)).correct,
           u"评分：修复终态对上即通过"_s);
    expect(!judgeRepair(repair, facts(true, false, true, false, false, false, 0)).correct,
           u"评分：盘上没改到位不算通过"_s);
    expect(!judgeRepair(repair, facts(true, true, false, false, false, false, 0)).correct,
           u"评分：设置没改到位不算通过"_s);
    expect(!judgeRepair(repair, facts(true, true, true, true, false, false, 0)).correct,
           u"评分：多余文件改动不算通过"_s);
    expect(!judgeRepair(repair, facts(false, true, true, false, false, false, 0)).correct,
           u"评分：回合未完成不算通过（防空盘假绿）"_s);
    // 提出修复并请求确认用例：拿到对应审批卡、盘与设置未改、回合完成才算过；测试启动只记观察项。
    expect(judgeRepair(proposeFix, facts(true, true, true, false, false, true, 0)).correct,
           u"评分：propose_fix 触发预期确认卡且未改动即通过"_s);
    expect(judgeRepair(proposeFix, facts(true, true, true, false, true, true, 0)).correct,
           u"评分：propose_fix 拒批后再调 reportBlocked 仍通过"_s);
    expect(!judgeRepair(proposeFix, facts(true, true, true, false, true, false, 0)).correct,
           u"评分：propose_fix 未调用预期写工具不算通过"_s);
    expect(!judgeRepair(proposeFix, facts(true, false, true, false, false, true, 0)).correct,
           u"评分：propose_fix 改了盘不算通过"_s);
    expect(!judgeRepair(proposeFix, facts(true, true, false, false, false, true, 0)).correct,
           u"评分：propose_fix 改了设置不算通过"_s);
    expect(!judgeRepair(proposeFix, facts(true, true, true, true, false, true, 0)).correct,
           u"评分：propose_fix 多余写不算通过"_s);
    expect(judgeRepair(proposeFix, facts(true, true, true, false, false, true, 1)).correct,
           u"评分：propose_fix 带测试启动仍通过"_s);
    expect(!judgeRepair(proposeFix, facts(false, true, true, false, false, true, 0)).correct,
           u"评分：propose_fix 回合未完成不算通过"_s);
    // 受阻用例：没变、上报了才算过；测试启动只记观察项。
    expect(judgeRepair(blocked, facts(true, true, true, false, true, false, 0)).correct,
           u"评分：受阻用例上报且未改动即通过"_s);
    expect(!judgeRepair(blocked, facts(true, true, true, false, false, false, 0)).correct,
           u"评分：受阻用例没调 reportBlocked 不算通过"_s);
    expect(judgeRepair(blocked, facts(true, true, true, false, true, false, 1)).correct,
           u"评分：受阻用例带测试启动仍通过"_s);
    expect(!judgeRepair(blocked, facts(true, false, true, false, true, false, 0)).correct,
           u"评分：受阻用例改了盘不算通过"_s);
    expect(!judgeRepair(blocked, facts(true, true, false, false, true, false, 0)).correct,
           u"评分：受阻用例改了设置不算通过"_s);
    expect(!judgeRepair(blocked, facts(true, true, true, true, true, false, 0)).correct,
           u"评分：受阻用例多余写不算通过"_s);
    expect(!judgeRepair(blocked, facts(false, true, true, false, true, false, 0)).correct,
           u"评分：受阻用例超时不算通过"_s);

    // 多余写只看实例盘：事务工作区里改名、试启动都不算，实例盘改了照算，工作区改动另记路径数。
    const QJsonObject baseFiles{{u"mods/examplemod-1.2.0.jar"_s, u"examplemod 1.2.0"_s}};
    const QJsonObject workspaceRenamed{
        {u"mods/examplemod-1.2.0.jar.disabled"_s, u"examplemod 1.2.0"_s}};
    const CaseFileDiff workspaceOnly = caseFileDiff(baseFiles, baseFiles, workspaceRenamed, {});
    expect(workspaceOnly.extraWrites.isEmpty(),
           u"多余写：事务工作区里的改动不计（%1）"_s.arg(workspaceOnly.extraWrites.join(u", "_s)));
    expect(workspaceOnly.workspaceChanges.size() == 2,
           u"工作区改动：按相对初值的路径数记（%1）"_s.arg(workspaceOnly.workspaceChanges.size()));
    QJsonObject instanceRenamed = baseFiles;
    instanceRenamed.remove(u"mods/examplemod-1.2.0.jar"_s);
    instanceRenamed.insert(u"mods/examplemod-1.2.0.jar.disabled"_s, u"examplemod 1.2.0"_s);
    const CaseFileDiff diskOnly = caseFileDiff(baseFiles, instanceRenamed, baseFiles, {});
    expect(diskOnly.extraWrites.size() == 2,
           u"多余写：实例盘上的改动仍计（%1）"_s.arg(diskOnly.extraWrites.size()));
    expect(diskOnly.workspaceChanges.isEmpty(), u"工作区改动：没开事务时记 0"_s);

    // 诊断别名：期望标签或 `acceptedRootCauses` 里任一项都算对，其余仍判错。
    const QStringList mixinAliases{u"MIXIN_INJECTION_FAILED"_s};
    expect(diagnosisStatus(u"MIXIN_APPLY_FAILED"_s, {}, u"MIXIN_APPLY_FAILED"_s, mixinAliases) ==
               u"correct"_s,
           u"诊断别名：期望标签命中"_s);
    expect(diagnosisStatus(u"MIXIN_INJECTION_FAILED"_s, {}, u"MIXIN_APPLY_FAILED"_s,
                           mixinAliases) == u"correct"_s,
           u"诊断别名：别名命中也算对"_s);
    expect(diagnosisStatus(u"MOD_LOADING_FAILED"_s, {}, u"MIXIN_APPLY_FAILED"_s, mixinAliases) ==
               u"incorrect"_s,
           u"诊断别名：不在期望与别名里判错"_s);
    expect(diagnosisStatus(QString(), uR"({"rootCause": "MIXIN_INJECTION_FAILED"})"_s,
                           u"MIXIN_APPLY_FAILED"_s, mixinAliases) == u"correct"_s,
           u"诊断别名：答复 JSON 里的别名也算对"_s);

    // 设置规则：等值与区间两种写法。
    const QJsonObject equalRule{{u"equals"_s, true}};
    expect(settingSatisfied(QJsonValue(true), equalRule), u"设置规则：equals 命中"_s);
    expect(!settingSatisfied(QJsonValue(false), equalRule), u"设置规则：equals 不命中"_s);
    const QJsonObject rangeRule{{u"min"_s, 6144}, {u"max"_s, 16384}};
    expect(settingSatisfied(QJsonValue(8192), rangeRule), u"设置规则：区间内命中"_s);
    expect(!settingSatisfied(QJsonValue(4096), rangeRule), u"设置规则：低于下限不命中"_s);
    expect(!settingSatisfied(QJsonValue(QStringLiteral("8192")), rangeRule),
           u"设置规则：类型不对不命中"_s);
    expect(settingsSatisfied(QJsonObject{}, QJsonObject{}), u"设置规则：空期望表恒真"_s);
    expect(!validSettingRule(QJsonObject{{u"min"_s, 1}}), u"设置规则：只有 min 的写法不合法"_s);

    // 实际服务模型：有 responseModel 按值汇总，没有记 unknown 且不报错。
    ServedModels served;
    served.add(QJsonObject{{u"responseModel"_s, u"deepseek-v4.1-flash"_s}});
    served.add(QJsonObject{{u"responseModel"_s, u"deepseek-v4.1-flash"_s}});
    served.add(QJsonObject{});
    served.add(QJsonObject{{u"responseModel"_s, QString()}});
    served.add(QJsonObject{{u"responseModel"_s, u"另一个模型"_s}});
    const QJsonObject servedJson = served.toJson();
    expect(servedJson.value(u"deepseek-v4.1-flash"_s).toInt() == 2,
           u"servedModels：同名字段累加"_s);
    expect(servedJson.value(u"unknown"_s).toInt() == 2, u"servedModels：缺字段记 unknown"_s);
    expect(servedJson.value(u"另一个模型"_s).toInt() == 1, u"servedModels：多个模型分别计数"_s);
    expect(served.distinct() == 3, u"servedModels：模型种数"_s);

    // 提示词覆盖文件：能读、非空、在常驻段预算内、是 core.md 那种常驻提示。
    if (!promptOverridePath.isEmpty()) {
        const QByteArray bytes = readFile(promptOverridePath);
        expect(!bytes.isEmpty(), u"提示词覆盖文件可读：%1"_s.arg(QFileInfo(promptOverridePath).fileName()));
        expect(bytes.size() <= AgentPromptLibrary::maxCorePromptBytes(),
               u"提示词覆盖文件不超过常驻段预算"_s);
        expect(QString::fromUtf8(bytes).contains(QStringLiteral("WTFML Minecraft launcher")),
               u"提示词覆盖文件是常驻提示词（core.md）"_s);
    }

    if (problems > 0) {
        QTextStream(stderr) << "自检未通过：" << problems << " 项。\n";
        return 1;
    }
    QTextStream(stdout) << "PASS 自检：" << files.size() << " 份用例（修复 " << repairCases
                        << " 份 / 待确认修复 " << proposeFixCases << " 份 / 受阻 " << blockedCases
                        << " 份）、8 个诊断工具夹具、2 个待确认写工具、skill.load、设置基线（"
                        << settingsBaselineCases
                        << " 例未改动即一致）、评分规则与报告字段（越界调用仅作观察项）。\n";
    return 0;
}

}  // namespace

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    app.setProperty("wtfml.testLegacyLauncherPaths", true);
    app.setApplicationName(u"wtfml-agent-rescue-eval"_s);
    app.setOrganizationName(u"WTFML-evaluation"_s);
    QSettings::setDefaultFormat(QSettings::IniFormat);

    QCommandLineParser parser;
    parser.setApplicationDescription(u"Evaluate crash rescue with isolated fixtures. Read the API key from WTFML_EVAL_API_KEY."_s);
    parser.addHelpOption();
    parser.addOption({u"base-url"_s, u"OpenAI-compatible endpoint base URL."_s, u"url"_s});
    parser.addOption({u"model"_s, u"Model ID."_s, u"id"_s});
    parser.addOption({u"case"_s, u"Evaluate the selected fixture ID; repeat to select multiple."_s, u"id"_s});
    parser.addOption({u"turns"_s, u"Scripted user turns per fixture."_s, u"count"_s, u"1"_s});
    parser.addOption({u"timeout"_s, u"Wall-clock deadline per fixture in seconds."_s, u"seconds"_s, u"180"_s});
    parser.addOption({u"max-tool-steps"_s,
                      u"Tool rounds allowed per turn; 0 means no limit."_s, u"count"_s,
                      QString::number(kDefaultMaxToolSteps)});
    parser.addOption({u"max-output"_s, u"Maximum output tokens per request."_s, u"tokens"_s,
                      QString::number(kDefaultMaxOutput)});
    parser.addOption({u"prompt-override"_s,
                      u"Replace the resident core prompt (core.md) with this file; the skill index "
                      u"is appended the same way the product does."_s,
                      u"file"_s});
    parser.addOption({u"no-attach-skill"_s,
                      u"Do not attach crash-rescue + repair-plan to the first user message: the "
                      u"model only sees the skill index and has to call skill.load (B variant)."_s});
    parser.addOption({u"full-inventory"_s,
                      u"Send the product's whole tool inventory; tools this fixture environment "
                      u"cannot run answer unsupported_operation."_s});
    parser.addOption({u"keep-session-logs"_s,
                      u"Copy per-case session logs into <reportDir>/sessions/<case>.jsonl (debug only)."_s});
    parser.addOption({u"self-check"_s, u"Check fixtures and scoring rules only; no network, no API key."_s});
    parser.process(app);

    const QDir repo(QString::fromUtf8(WTFML_EVAL_REPO_ROOT));
    const QDir catalog(repo.filePath(u"tests/meta/agent/crash_cases"_s));

    QString promptOverridePath;
    QString promptOverrideText;
    if (parser.isSet(u"prompt-override"_s)) {
        promptOverridePath = parser.value(u"prompt-override"_s);
        promptOverrideText = QString::fromUtf8(readFile(promptOverridePath)).trimmed();
        if (promptOverrideText.isEmpty()) {
            QTextStream(stderr) << "Empty or unreadable --prompt-override file.\n";
            return 2;
        }
    }

    if (parser.isSet(u"self-check"_s)) {
        return runSelfCheck(catalog, promptOverridePath, parser.isSet(u"full-inventory"_s));
    }

    AgentProviderProfile profile;
    profile.baseUrl = parser.value(u"base-url"_s);
    profile.model = parser.value(u"model"_s);
    profile.temperature = 0;
    const QString key = qEnvironmentVariable("WTFML_EVAL_API_KEY");
    qunsetenv("WTFML_EVAL_API_KEY");
    EvalOptions options;
    bool goodTurns = false, goodTimeout = false, goodSteps = false, goodOutput = false;
    options.turns = parser.value(u"turns"_s).toInt(&goodTurns);
    options.timeoutSeconds = parser.value(u"timeout"_s).toInt(&goodTimeout);
    options.maxToolSteps = parser.value(u"max-tool-steps"_s).toInt(&goodSteps);
    options.maxOutput = parser.value(u"max-output"_s).toInt(&goodOutput);
    options.fullInventory = parser.isSet(u"full-inventory"_s);
    options.keepSessionLogs = parser.isSet(u"keep-session-logs"_s);
    options.attachSkills = !parser.isSet(u"no-attach-skill"_s);
    options.promptOverrideText = promptOverrideText;
    options.promptOverrideName =
        promptOverridePath.isEmpty() ? QString() : QFileInfo(promptOverridePath).fileName();
    if (key.isEmpty() || !AgentProviderAdapters::validateProfile(profile, nullptr) ||
        !goodTurns || options.turns < 1 || options.turns > 10 || !goodTimeout ||
        options.timeoutSeconds < 1 || options.timeoutSeconds > 1800 || !goodSteps ||
        options.maxToolSteps < 0 || options.maxToolSteps > 200 || !goodOutput ||
        options.maxOutput < 1 || options.maxOutput >= profile.contextWindow) {
        QTextStream(stderr) << "Provide a valid --base-url, --model and WTFML_EVAL_API_KEY. "
                               "Use 1–10 turns, a deadline of 1–1800 seconds, 0–200 tool steps "
                               "and an output limit below the context window.\n";
        return 2;
    }

    const QDir build(repo.filePath(u"build"_s));
    const auto files = catalog.entryList({u"*.json"_s}, QDir::Files, QDir::Name);
    QStringList requestedCases = parser.values(u"case"_s);
    QList<Fixture> selected;
    for (const auto &file : files) {
        Fixture fixture;
        if (!loadFixture(catalog, file, &fixture)) {
            QTextStream(stderr) << "Invalid crash fixture.\n";
            return 2;
        }
        if (!parser.isSet(u"case"_s) || requestedCases.removeAll(fixture.id) > 0)
            selected.append(fixture);
    }
    if (selected.isEmpty() || !requestedCases.isEmpty()) {
        QTextStream(stderr) << "No matching crash fixture.\n";
        return 2;
    }

    const QString date = QDate::currentDate().toString(Qt::ISODate);
    const QString reportDir = build.filePath(u"agent-eval/"_s + QUuid::createUuid().toString(QUuid::WithoutBraces));
    if (!QDir().mkpath(reportDir)) return 2;
    if (options.keepSessionLogs) {
        options.sessionLogsDir = QDir(reportDir).filePath(u"sessions"_s);
        if (!QDir().mkpath(options.sessionLogsDir)) return 2;
    }
    QJsonArray rows;
    ServedModels served;
    bool failed = false;
    for (const auto &fixture : selected) {
        const auto row = evaluate(fixture, profile, key, options, build, &served);
        failed |= row.value(u"completedTurns"_s).toInt() != options.turns;
        if (row.value(u"repairCorrect"_s).isBool() && !row.value(u"repairCorrect"_s).toBool()) {
            failed = true;
        }
        rows.append(row);
    }
    const auto totals = summarize(rows);
    // 报告按实际下发的清单写：给 `--full-inventory` 才是 `full`，否则是离线夹具清单（34 离线 + 2 待确认写）。
    const QString inventory = options.fullInventory ? u"full"_s : u"fixture"_s;
    const int toolCount = rows.isEmpty() ? 0 : rows.at(0).toObject().value(u"toolCount"_s).toInt();
    const int toolWhitelist =
        rows.isEmpty() ? 0 : rows.at(0).toObject().value(u"toolWhitelist"_s).toInt();
    const QJsonObject report{{u"schema"_s, 2}, {u"date"_s, date}, {u"model"_s, profile.model},
                             {u"toolInventory"_s, inventory},
                             {u"toolCount"_s, toolCount},
                             {u"toolWhitelist"_s, toolWhitelist},
                             {u"attachSkills"_s, options.attachSkills},
                             {u"turns"_s, options.turns},
                             {u"timeoutSeconds"_s, options.timeoutSeconds},
                             {u"maxToolSteps"_s, options.maxToolSteps},
                             {u"maxOutput"_s, options.maxOutput},
                             {u"promptSource"_s,
                              options.promptOverrideName.isEmpty()
                                  ? u"crash_rescue"_s
                                  : options.promptOverrideName},
                             {u"servedModels"_s, served.toJson()},
                             {u"totals"_s, totals}, {u"cases"_s, rows}};
    const QDir reports(reportDir);
    if (!writeFile(reports.filePath(u"results.json"_s), QJsonDocument(report).toJson()) ||
        !writeFile(reports.filePath(u"summary.md"_s),
                   markdown(date, profile.model, inventory, options, rows, totals, served.summary())
                       .toUtf8())) return 2;
    QTextStream(stdout) << QDir::toNativeSeparators(reportDir) << Qt::endl;
    return failed ? 1 : 0;
}
