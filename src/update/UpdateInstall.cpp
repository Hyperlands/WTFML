#include "update/UpdateInstall.hpp"

#include "update/UpdateManifest.hpp"
#include "util/AppPaths.hpp"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDebug>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLockFile>
#include <QProcess>
#include <QSaveFile>
#include <QThread>

#include <filesystem>

#ifdef Q_OS_WIN
#include <windows.h>
#endif

namespace Update {
namespace {

bool renameFile(const QString &from, const QString &to) {
    // 不用 QFile::rename：它改名失败会退回「复制再删」，对正在运行的程序不可控。
    std::error_code error;
    for (int attempt = 0; attempt < 5; ++attempt) {
        if (attempt > 0) QThread::msleep(100);  // 杀毒软件扫描时会短暂占住文件
        std::filesystem::rename(QFileInfo(from).filesystemFilePath(), QFileInfo(to).filesystemFilePath(), error);
        if (!error) return true;
    }
    qWarning().noquote() << "[update] 改名失败" << from << "→" << to  // i18n-ignore
                         << error.value() << QString::fromLocal8Bit(error.message());
    return false;
}

bool removeFile(const QString &path) { return !QFileInfo::exists(path) || QFile::remove(path); }

/// 原路径上绝不能没有程序：改名不行就复制一份。
bool restoreFile(const QString &from, const QString &to) { return renameFile(from, to) || QFile::copy(from, to); }

}  // namespace

Paths Paths::current() {
    return {QCoreApplication::applicationFilePath(), AppPaths::launcherDataDir() + QStringLiteral("/update")};
}

State loadState(const Paths &paths) {
    QFile file(paths.state());
    if (!file.open(QIODevice::ReadOnly)) return {};
    const auto root = QJsonDocument::fromJson(file.readAll()).object();
    State state;
    state.stagedVersion = root.value(QLatin1String("stagedVersion")).toString();
    state.stagedTag = root.value(QLatin1String("stagedTag")).toString();
    state.stagedSha256 = root.value(QLatin1String("stagedSha256")).toString();
    state.pendingVersion = root.value(QLatin1String("pendingVersion")).toString();
    state.attempts = root.value(QLatin1String("attempts")).toInt();
    state.rolledBack = root.value(QLatin1String("rolledBack")).toString();
    for (const auto &value : root.value(QLatin1String("badVersions")).toArray()) {
        state.badVersions.append(value.toString());
    }
    state.cleanup = root.value(QLatin1String("cleanup")).toBool();
    return state;
}

bool saveState(const Paths &paths, const State &state) {
    const QJsonObject root{
        {QStringLiteral("stagedVersion"), state.stagedVersion},
        {QStringLiteral("stagedTag"), state.stagedTag},
        {QStringLiteral("stagedSha256"), state.stagedSha256},
        {QStringLiteral("pendingVersion"), state.pendingVersion},
        {QStringLiteral("attempts"), state.attempts},
        {QStringLiteral("rolledBack"), state.rolledBack},
        {QStringLiteral("badVersions"), QJsonArray::fromStringList(state.badVersions)},
        {QStringLiteral("cleanup"), state.cleanup},
    };
    const QByteArray bytes = QJsonDocument(root).toJson();
    QSaveFile file(paths.state());
    if (QDir().mkpath(paths.dir) && file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size() &&
        file.commit()) {
        return true;
    }
    qWarning().noquote() << "[update] 更新记录写不进去" << paths.state() << file.errorString();  // i18n-ignore
    return false;
}

QString fileSha256(const QString &path, const std::function<bool()> &cancelled) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return {};
    QCryptographicHash hash(QCryptographicHash::Sha256);
    while (!file.atEnd()) {
        if (cancelled && cancelled()) return {};
        const QByteArray block = file.read(1024 * 1024);
        if (block.isEmpty()) return {};
        hash.addData(block);
    }
    return QString::fromLatin1(hash.result().toHex());
}

SelfCheckResult runSelfCheck(const QString &exe, const QString &version, const std::function<bool()> &cancelled,
                             int timeoutMs) {
    QProcess process;
    process.setWorkingDirectory(QFileInfo(exe).absolutePath());
    process.setStandardErrorFile(QProcess::nullDevice());
#ifdef Q_OS_WIN
    // 文件坏了时系统会弹错误框，CreateProcess 要等人点掉才返回，下面的超时和取消都轮不到。
    DWORD oldErrorMode = 0;
    SetThreadErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX, &oldErrorMode);
#endif
    process.start(exe, {QLatin1String(kSelfCheckArgument)});
#ifdef Q_OS_WIN
    SetThreadErrorMode(oldErrorMode, nullptr);
#endif
    QElapsedTimer elapsed;
    elapsed.start();
    bool finished = process.waitForStarted(timeoutMs);
    while (finished && !process.waitForFinished(100) && process.state() != QProcess::NotRunning) {
        const bool stop = cancelled && cancelled();
        if (!stop && elapsed.elapsed() < timeoutMs) continue;
        process.kill();
        process.waitForFinished(5000);
        if (stop) return SelfCheckResult::Cancelled;
        finished = false;
    }
    const QString printed = QString::fromUtf8(process.readAllStandardOutput()).trimmed();
    if (finished && process.exitStatus() == QProcess::NormalExit && process.exitCode() == 0 && printed == version) {
        return SelfCheckResult::Passed;
    }
    qWarning().noquote() << "[update] 新版自检没过" << version << "退出码" << process.exitCode()  // i18n-ignore
                         << process.errorString() << printed.left(200);
    return SelfCheckResult::Failed;
}

bool applyStaged(const Paths &paths, const QString &currentVersion) {
    QLockFile lock(paths.lock());
    if (!lock.tryLock(0)) return false;
    const State before = loadState(paths);
    // 上一次换上的还没确认，或者 `.old` 还占着：这一次先不换，下次退出再来。
    if (before.stagedVersion.isEmpty() || !before.pendingVersion.isEmpty() ||
        before.badVersions.contains(before.stagedVersion) ||
        compareVersions(before.stagedVersion, currentVersion).value_or(0) <= 0) {
        return false;
    }
    if (before.stagedSha256.isEmpty() || fileSha256(paths.staged()) != before.stagedSha256) {
        qWarning() << "[update] 暂存的新版已损坏，丢弃" << before.stagedVersion;  // i18n-ignore
        State dropped = before;
        dropped.stagedVersion.clear();
        dropped.stagedSha256.clear();
        saveState(paths, dropped);
        QFile::remove(paths.staged());
        return false;
    }
    if (!removeFile(paths.previous())) {
        qInfo() << "[update] 上一次的旧版还被占用，这次不替换";  // i18n-ignore
        return false;
    }

    // 先记下待确认再动文件：断电停在半路时，启动核对看版本号就知道换没换成。
    State after = before;
    after.stagedVersion.clear();
    after.stagedSha256.clear();
    after.pendingVersion = before.stagedVersion;
    after.attempts = 0;
    after.cleanup = true;
    if (!saveState(paths, after)) return false;
    if (renameFile(paths.exe, paths.previous())) {
        if (renameFile(paths.staged(), paths.exe)) {
            qInfo() << "[update] 已替换为" << before.stagedVersion;  // i18n-ignore
            return true;
        }
        if (!restoreFile(paths.previous(), paths.exe)) {
            qCritical().noquote() << "[update] 原程序没能放回" << paths.exe;  // i18n-ignore
        }
    }
    saveState(paths, before);
    return false;
}

ExitPlan &exitPlan() {
    static ExitPlan plan;
    return plan;
}

StartupCheck::StartupCheck(Paths paths, QString currentVersion)
    : m_paths(std::move(paths)), m_currentVersion(std::move(currentVersion)) {}

StartupCheck::~StartupCheck() {
    if (!m_pending) return;
    State state = loadState(m_paths);
    state.attempts = 0;
    saveState(m_paths, state);
}

void StartupCheck::removeLeftovers(State *state) {
    const bool previousGone = removeFile(m_paths.previous());
    const bool brokenGone = removeFile(m_paths.broken());
    state->cleanup = !(previousGone && brokenGone);
}

bool StartupCheck::rollBackIfNeeded() {
    if (!QFileInfo::exists(m_paths.state())) return false;
    auto lock = std::make_unique<QLockFile>(m_paths.lock());
    if (!lock->tryLock(0)) return false;  // 另一份正在启动或替换

    State state = loadState(m_paths);
    if (state.pendingVersion != m_currentVersion) {
        // 没有待确认的，或者替换停在半路、现在跑的还是旧版。
        if (state.pendingVersion.isEmpty() && !state.cleanup) return false;
        state.pendingVersion.clear();
        state.attempts = 0;
        removeLeftovers(&state);
        saveState(m_paths, state);
        return false;
    }

    if (state.attempts >= 1 && QFileInfo::exists(m_paths.previous())) {
        const State before = state;
        state.badVersions.removeAll(m_currentVersion);
        state.badVersions.append(m_currentVersion);
        state.rolledBack = m_currentVersion;
        state.pendingVersion.clear();
        state.attempts = 0;
        state.cleanup = true;
        if (removeFile(m_paths.broken()) && saveState(m_paths, state)) {
            if (renameFile(m_paths.exe, m_paths.broken())) {
                if (renameFile(m_paths.previous(), m_paths.exe)) {
                    qWarning() << "[update] 新版没能启动，已换回；坏版本" << m_currentVersion;  // i18n-ignore
                    return true;
                }
                restoreFile(m_paths.broken(), m_paths.exe);
            }
            state = before;
        }
    }

    ++state.attempts;
    saveState(m_paths, state);
    m_lock = std::move(lock);
    m_pending = true;
    return false;
}

void StartupCheck::confirm() {
    if (!m_pending) return;
    m_pending = false;
    State state = loadState(m_paths);
    state.pendingVersion.clear();
    state.attempts = 0;
    removeLeftovers(&state);
    saveState(m_paths, state);
    m_lock.reset();
}

}  // namespace Update
