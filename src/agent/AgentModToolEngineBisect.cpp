/**
 * @file AgentModToolEngineBisect.cpp
 * @brief `mods.bisect`：工作区快照、启停切换、多轮启动与结果收尾（见 .hpp）。
 *
 * 纯规划在 `AgentModBisect`，这里只负责现场：复制 `config/` 与 `options.txt` 快照、
 * 按每一步改 `mods/`、起一次测试启动，结束后把工作区恢复成二分前的样子。
 */

#include "AgentModToolEngine.hpp"

#include "AgentPaths.hpp"

#include "../operations/ModDeclarations.hpp"
#include "../util/ZipUtil.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QSet>
#include <QStringList>
#include <QUuid>

namespace {

/// 有界递归复制（config/ 这种小目录）；超出上限就失败，不半截继续。
bool copyTree(const QString &from, const QString &to, int *filesLeft, qint64 *bytesLeft,
              QString *problem) {
    QDir source(from);
    if (!source.exists()) return true;
    if (!QDir().mkpath(to)) {
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentModToolEngine", "无法创建快照目录。");
        return false;
    }
    const QFileInfoList entries =
        source.entryInfoList(QDir::Files | QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);
    for (const QFileInfo &entry : entries) {
        if (entry.isSymLink() || entry.isJunction()) continue;
        const QString target = to + QLatin1Char('/') + entry.fileName();
        if (entry.isDir()) {
            if (!copyTree(entry.absoluteFilePath(), target, filesLeft, bytesLeft, problem)) {
                return false;
            }
            continue;
        }
        if (*filesLeft <= 0 || entry.size() > *bytesLeft) {
            if (problem != nullptr) {
                *problem = QCoreApplication::translate("AgentModToolEngine", "config/ 超过快照上限（5000 个文件 / 200 MB）。");
            }
            return false;
        }
        --(*filesLeft);
        *bytesLeft -= entry.size();
        if (!QFile::copy(entry.absoluteFilePath(), target)) {
            if (problem != nullptr) *problem = QCoreApplication::translate("AgentModToolEngine", "复制 config/ 失败。");
            return false;
        }
    }
    return true;
}

}  // namespace

AgentToolResult AgentModToolEngine::startBisect(const Pending &pending) {
    if (m_active || !m_readRuns.isEmpty()) {
        // #498/#499：审批后目标已被别的作业或只读联网任务占用 —— 直接报冲突，不再假挂起。
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentModToolEngine", "已有一个模组任务在运行。"),
                           QStringLiteral("transaction_conflict"));
    }
    if (m_launchHost == nullptr) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentModToolEngine", "测试启动宿主未接入。"),
                           QStringLiteral("missing_required_context"));
    }
    m_active = true;
    m_generation += 1;
    m_run = Run{};
    m_run.pending = pending;
    m_run.generation = m_generation;
    m_bisect.reset();
    m_bisectState = BisectState{};
    m_bisectState.timer.start();
    const AgentWorkspaceRecord &workspace = pending.workspace;
    m_bisectState.versionDir = workspace.rootPath + QStringLiteral("/versions/") + workspace.versionId;
    m_bisectState.modsDir = m_bisectState.versionDir + QStringLiteral("/mods");
    m_bisectState.configDir = m_bisectState.versionDir + QStringLiteral("/config");
    m_bisectState.optionsPath = m_bisectState.versionDir + QStringLiteral("/options.txt");
    m_bisectState.stagingDir = AgentPaths::modStagingDir() + QStringLiteral("/bisect-") +
                               pending.transactionId + QLatin1Char('-') +
                               QUuid::createUuid().toString(QUuid::WithoutBraces);

    // 1) 清点工作区的模组（同一基名只认启用的那份）。
    QList<AgentModBisect::Mod> mods;
    QList<QPair<int, QString>> archives;  // mod 下标 → 本地路径
    QDir modsDir(m_bisectState.modsDir);
    const QFileInfoList files = modsDir.entryInfoList(
        {QStringLiteral("*.jar"), QStringLiteral("*.jar.disabled")}, QDir::Files, QDir::Name);
    QSet<QString> seenBase;
    QStringList archivePaths;
    for (const QFileInfo &file : files) {
        QString base = file.fileName();
        const bool enabled = base.endsWith(QStringLiteral(".jar"));
        if (!enabled) base.chop(QStringLiteral(".disabled").size());
        if (seenBase.contains(base)) continue;  // 同名两份：先到的是启用那份
        seenBase.insert(base);
        AgentModBisect::Mod mod;
        mod.fileName = base;
        mod.initiallyEnabled = enabled;
        mod.modifiedMs = file.lastModified().toMSecsSinceEpoch();
        mods.append(mod);
        archives.append({int(mods.size()) - 1, file.absoluteFilePath()});
        archivePaths.append(file.absoluteFilePath());
    }
    if (!archivePaths.isEmpty()) {
        QString batchProblem;
        const QHash<QString, ZipUtil::ArchiveMetadata> metadata = ZipUtil::readMetadataBatch(
            archivePaths, ModDeclarations::metadataEntries(), &batchProblem);
        for (const auto &item : archives) {
            const auto record = metadata.constFind(item.second);
            if (record == metadata.constEnd()) continue;
            ModDeclarations::Mod parsed;
            ModDeclarations::parse(QFileInfo(item.second).fileName(), record->entries,
                                   record->entryProblems, &parsed);
            mods[item.first].modId = parsed.modId;
            mods[item.first].requiredModIds = parsed.requiredModIds;
        }
    }
    for (const AgentModBisect::Mod &mod : mods) {
        m_bisectState.initialEnabled.insert(mod.fileName, mod.initiallyEnabled);
        m_bisectState.installedBaseNames.append(mod.fileName);
    }

    // 2) config/ 与 options.txt 的快照（每轮启动前恢复它）。
    int filesLeft = 5000;
    qint64 bytesLeft = 200ll * 1024 * 1024;
    QString snapshotProblem;
    const bool snapshotOk =
        QDir().mkpath(m_bisectState.stagingDir) &&
        copyTree(m_bisectState.configDir, m_bisectState.stagingDir + QStringLiteral("/config"),
                 &filesLeft, &bytesLeft, &snapshotProblem);
    m_bisectState.optionsExisted = QFileInfo(m_bisectState.optionsPath).isFile();
    if (snapshotOk && m_bisectState.optionsExisted &&
        !QFile::copy(m_bisectState.optionsPath,
                     m_bisectState.stagingDir + QStringLiteral("/options.txt"))) {
        const Run run = m_run;
        post([this, run] {
            finishWithError(run, Agent::ErrorKind::ToolError,
                            QCoreApplication::translate("AgentModToolEngine", "复制 options.txt 快照失败，未开始二分。"));
        });
        return pendingResult(QCoreApplication::translate("AgentModToolEngine", "正在准备二分…"));
    }
    if (!snapshotOk) {
        const Run run = m_run;
        const QString err = snapshotProblem.isEmpty()
                                ? QCoreApplication::translate("AgentModToolEngine", "准备快照目录失败，未开始二分。")
                                : snapshotProblem;
        post([this, run, err] {
            finishWithError(run, Agent::ErrorKind::ToolError, err);
        });
        return pendingResult(QCoreApplication::translate("AgentModToolEngine", "正在准备二分…"));
    }

    // 3) 规划器。
    AgentModBisect::Options options;
    options.maxLaunches = pending.maxLaunches;
    options.repeatPerCandidate = pending.repeatPerCandidate;
    options.maxMinutes = AgentModBisect::Bisect::maxMinutesLimit();
    options.respectDependencies = pending.respectDependencies;
    options.prioritizedCandidates = pending.prioritizedCandidates;
    m_bisect = std::make_unique<AgentModBisect::Bisect>(mods, options);
    bisectNext();
    return pendingResult(QCoreApplication::translate("AgentModToolEngine", "正在准备二分…"));
}

void AgentModToolEngine::clearBisectLogs() {
    QDir(m_bisectState.versionDir + QStringLiteral("/logs")).removeRecursively();
    QDir(m_bisectState.versionDir + QStringLiteral("/crash-reports")).removeRecursively();
    const QFileInfoList crashes = QDir(m_bisectState.versionDir).entryInfoList(
        {QStringLiteral("hs_err_pid*")}, QDir::Files);
    for (const QFileInfo &file : crashes) QFile::remove(file.absoluteFilePath());
}

bool AgentModToolEngine::applyBisectEnabledSet(const QStringList &enabledFiles) {
    QDir modsDir(m_bisectState.modsDir);
    const QSet<QString> desired(enabledFiles.cbegin(), enabledFiles.cend());
    const QFileInfoList files = modsDir.entryInfoList(
        {QStringLiteral("*.jar"), QStringLiteral("*.jar.disabled")}, QDir::Files, QDir::Name);
    QSet<QString> seen;
    for (const QFileInfo &file : files) {
        QString base = file.fileName();
        if (!base.endsWith(QStringLiteral(".jar"))) base.chop(QStringLiteral(".disabled").size());
        if (seen.contains(base)) continue;
        seen.insert(base);
        // base 是**启用形态**（`x.jar`）；停用形态是在后面加 `.disabled`。
        const QString target = desired.contains(base) ? base
                                                      : base + QStringLiteral(".disabled");
        if (file.fileName() == target) continue;
        const QString targetPath = m_bisectState.modsDir + QLatin1Char('/') + target;
        if (QFileInfo::exists(targetPath)) {
            m_bisectState.problem = QCoreApplication::translate("AgentModToolEngine", "工作区里有重名文件：%1").arg(target);
            return false;
        }
        if (!QFile::rename(file.absoluteFilePath(), targetPath)) {
            m_bisectState.problem = QCoreApplication::translate("AgentModToolEngine", "无法重命名模组文件：%1").arg(base);
            return false;
        }
    }
    for (const QString &base : desired) {
        if (!seen.contains(base)) {
            m_bisectState.problem = QCoreApplication::translate("AgentModToolEngine", "工作区里找不到模组：%1").arg(base);
            return false;
        }
    }
    return true;
}

bool AgentModToolEngine::resetBisectWorkspace() {
    int filesLeft = 5000;
    qint64 bytesLeft = 200ll * 1024 * 1024;
    QString problem;
    QDir(m_bisectState.configDir).removeRecursively();
    if (!copyTree(m_bisectState.stagingDir + QStringLiteral("/config"), m_bisectState.configDir,
                  &filesLeft, &bytesLeft, &problem)) {
        m_bisectState.problem = problem;
        return false;
    }
    QFile::remove(m_bisectState.optionsPath);
    if (m_bisectState.optionsExisted &&
        !QFile::copy(m_bisectState.stagingDir + QStringLiteral("/options.txt"),
                     m_bisectState.optionsPath)) {
        m_bisectState.problem = QCoreApplication::translate("AgentModToolEngine", "恢复 options.txt 失败。");
        return false;
    }
    clearBisectLogs();
    return true;
}

void AgentModToolEngine::bisectNext() {
    if (!m_active || !m_bisect) return;
    const AgentModBisect::Step step = m_bisect->step();
    if (step.kind == AgentModBisect::Step::Kind::Finished) {
        finishBisect();
        return;
    }
    m_bisectState.problem.clear();
    bool prepared = applyBisectEnabledSet(step.enabledFiles);
    if (prepared) prepared = resetBisectWorkspace();
    if (!prepared) {
        AgentModBisect::LaunchOutcome failure;
        failure.completed = false;
        failure.detail = m_bisectState.problem;
        m_bisect->report(failure, m_bisectState.timer.elapsed());
        bisectNext();
        return;
    }
    QJsonObject record{{QStringLiteral("index"), ++m_bisectState.launchIndex},
                       {QStringLiteral("purpose"), step.purpose},
                       {QStringLiteral("enabled"), int(step.enabledFiles.size())}};
    m_bisectState.evidence.append(record);

    AgentTestLaunchOptions options;
    options.timeoutSeconds = m_run.pending.timeoutSeconds;
    options.settleSeconds = 5;
    options.milestone = QStringLiteral("main_menu");
    options.repeat = 1;
    options.captureLogs = true;
    options.expectCrash = false;
    const int generation = m_generation;
    QString startProblem;
    const bool started = m_launchHost->startTestLaunch(
        m_run.pending.context.instanceId, m_run.pending.workspace.id, options,
        [this, generation, alive = m_alive](const AgentTestLaunchSummary &summary) {
            if (!alive->load()) return;  // 引擎已随关窗销毁
            post([this, generation, summary] {
                if (!m_active || generation != m_generation) return;
                onBisectLaunchDone(summary, QString());
            });
        },
        &startProblem);
    if (!started) {
        const int gen = generation;
        const QString err = startProblem;
        post([this, gen, err] {
            if (!m_active || gen != m_generation) return;
            onBisectLaunchDone(AgentTestLaunchSummary{}, err);
        });
    }
}

void AgentModToolEngine::onBisectLaunchDone(const AgentTestLaunchSummary &summary,
                                            const QString &problem) {
    if (!m_active || !m_bisect) return;
    AgentModBisect::LaunchOutcome outcome;
    QString detail;
    if (!problem.isEmpty() || summary.runs.isEmpty()) {
        outcome.completed = false;
        detail = problem.isEmpty()
                     ? QCoreApplication::translate("AgentModToolEngine", "测试启动未能开始")
                     : problem;
    } else {
        const AgentTestLaunchRunResult &run = summary.runs.constFirst();
        outcome.completed = run.processStarted;
        outcome.crashed = run.crashed || run.newCrashReport;
        detail = run.detail;
        if (!outcome.completed) {
            detail = run.detail.isEmpty()
                         ? QCoreApplication::translate("AgentModToolEngine", "进程没有起来")
                         : run.detail;
        }
    }
    outcome.detail = detail.left(200);
    if (!m_bisectState.evidence.isEmpty()) {
        QJsonObject record = m_bisectState.evidence.last().toObject();
        record.insert(QStringLiteral("completed"), outcome.completed);
        record.insert(QStringLiteral("crashed"), outcome.crashed);
        if (!outcome.detail.isEmpty()) record.insert(QStringLiteral("detail"), outcome.detail);
        m_bisectState.evidence.replace(m_bisectState.evidence.size() - 1, record);
    }
    m_bisect->report(outcome, m_bisectState.timer.elapsed());
    bisectNext();
}

void AgentModToolEngine::restoreBisectBaseline() {
    QStringList enabled;
    for (auto it = m_bisectState.initialEnabled.constBegin();
         it != m_bisectState.initialEnabled.constEnd(); ++it) {
        if (it.value()) enabled.append(it.key());
    }
    applyBisectEnabledSet(enabled);
    resetBisectWorkspace();
}

void AgentModToolEngine::finishBisect() {
    if (!m_bisect) return;
    const AgentModBisect::Result result = m_bisect->result();
    const bool restored = applyBisectEnabledSet([this] {
        QStringList enabled;
        for (auto it = m_bisectState.initialEnabled.constBegin();
             it != m_bisectState.initialEnabled.constEnd(); ++it) {
            if (it.value()) enabled.append(it.key());
        }
        return enabled;
    }());
    const bool reset = resetBisectWorkspace();
    const bool workspaceRestored = restored && reset;
    if (!m_bisectState.stagingDir.isEmpty()) QDir(m_bisectState.stagingDir).removeRecursively();
    QJsonArray culprits;
    for (const QString &culprit : result.culprits) culprits.append(culprit);
    QJsonArray minimal;
    for (const QString &file : result.minimalSet) minimal.append(file);
    QJsonArray notes;
    for (const QString &note : result.notes) notes.append(note);
    const QJsonObject data{
        {QStringLiteral("result"), result.result},
        {QStringLiteral("culprits"), culprits},
        {QStringLiteral("minimalSet"), minimal},
        {QStringLiteral("launches"), result.launches},
        {QStringLiteral("budgetExhausted"), result.budgetExhausted},
        {QStringLiteral("flaky"), result.flaky},
        {QStringLiteral("notes"), notes},
        {QStringLiteral("evidence"), m_bisectState.evidence},
        {QStringLiteral("workspaceRestored"), workspaceRestored},
        {QStringLiteral("transactionId"), m_run.pending.transactionId},
        {QStringLiteral("workspaceId"), m_run.pending.workspace.id},
        {QStringLiteral("limits"),
         QJsonObject{{QStringLiteral("maxLaunches"), m_run.pending.maxLaunches},
                     {QStringLiteral("repeatPerCandidate"), m_run.pending.repeatPerCandidate},
                     {QStringLiteral("timeoutSeconds"), m_run.pending.timeoutSeconds}}}};
    const QString summary =
        QCoreApplication::translate("AgentModToolEngine", "二分结果：%1（%2 次启动）")
            .arg(result.result)
            .arg(result.launches);
    m_bisect.reset();
    m_bisectState = BisectState{};
    const Run run = m_run;
    post([this, run, data, summary] { finishWithData(run, data, summary); });
}
