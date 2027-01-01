#include "JavaRuntimeController.hpp"

#include "settings/GlobalJavaSettings.hpp"
#include "util/AppPaths.hpp"

#include <QFutureWatcher>
#include <QtConcurrent/QtConcurrentRun>

namespace {
struct DownloadResult {
    int major = 0;
    bool ok = false;
    QString javaPath;
};
}  // namespace

JavaRuntimeController::JavaRuntimeController(QObject *parent) : QObject(parent) {}

void JavaRuntimeController::setBusy(bool busy) {
    if (m_busy == busy) {
        return;
    }
    m_busy = busy;
    emit busyChanged(busy);
}

void JavaRuntimeController::detectInstalled(const QString &pinned, bool refresh) {
    if (m_busy) {
        return;
    }
    setBusy(true);
    emit statusChanged(tr("正在检测本机的 Java…"));

    const QString root = AppPaths::javaDir();
    auto *watcher = new QFutureWatcher<Inventory>(this);
    connect(watcher, &QFutureWatcher<Inventory>::finished, this, [this, watcher, root, pinned] {
        const auto inventory = watcher->result();
        watcher->deleteLater();
        setBusy(false);
        if (root != AppPaths::javaDir()) {
            detectInstalled(pinned);
            return;
        }
        emit detectionFinished(inventory);
    });
    watcher->setFuture(QtConcurrent::run([root, pinned, refresh] {
        Inventory result;
        result.paths = GlobalJavaSettings::scanAvailableJavaPaths(root, refresh, pinned);
        result.added = GlobalJavaSettings::addedJavaPaths();
        for (const auto &paths : std::as_const(result.paths))
            for (const auto &path : paths)
                result.details.insert(path, GlobalJavaSettings::javaDetails(path));
        // 管理页把没有详情的登记列为不可用。同一安装的有效别名只在本次展示中省略。
        result.added.removeIf([&](const QString &path) {
            return !result.details.contains(path) && GlobalJavaSettings::probeJavaMajorVersion(path) > 0;
        });
        return result;
    }));
}

void JavaRuntimeController::downloadRuntime(int major, const QString &source) {
    if (m_busy || major <= 0) {
        return;
    }
    m_batch = false;
    m_cancelRequested = false;
    m_downloadSource = source.isEmpty() ? QStringLiteral("adoptium") : source;
    m_pendingMajors = {major};
    m_okCount = 0;
    m_failCount = 0;
    setBusy(true);
    startNextDownload();
}

void JavaRuntimeController::downloadMissing(const QList<int> &majors, const QString &source) {
    if (m_busy) {
        return;
    }
    m_batch = true;
    m_cancelRequested = false;
    m_downloadSource = source.isEmpty() ? QStringLiteral("adoptium") : source;
    m_pendingMajors.clear();
    for (int major : majors) {
        if (major > 0 && !m_pendingMajors.contains(major)) {
            m_pendingMajors.append(major);
        }
    }
    m_okCount = 0;
    m_failCount = 0;
    if (m_pendingMajors.isEmpty()) {
        emit downloadSequenceFinished(true, 0, 0, false);
        return;
    }
    setBusy(true);
    startNextDownload();
}

void JavaRuntimeController::cancelAfterCurrent() {
    m_cancelRequested = true;
    m_pendingMajors.clear();
}

void JavaRuntimeController::startNextDownload() {
    if (m_cancelRequested || m_pendingMajors.isEmpty()) {
        const bool cancelled = m_cancelRequested;
        const bool batch = m_batch;
        setBusy(false);
        emit downloadSequenceFinished(batch, m_okCount, m_failCount, cancelled);
        return;
    }

    const int major = m_pendingMajors.takeFirst();
    const QString source = m_downloadSource;
    emit statusChanged(tr("正在后台下载 Java %1 运行时…").arg(major));

    auto *watcher = new QFutureWatcher<DownloadResult>(this);
    connect(watcher, &QFutureWatcher<DownloadResult>::finished, this, [this, watcher] {
        const DownloadResult result = watcher->result();
        watcher->deleteLater();
        if (result.ok) {
            ++m_okCount;
        } else {
            ++m_failCount;
        }
        emit runtimeFinished(result.major, result.ok, result.javaPath, m_batch);
        startNextDownload();
    });
    watcher->setFuture(QtConcurrent::run([major, source] {
        DownloadResult result;
        result.major = major;
        result.ok = GlobalJavaSettings::downloadJavaRuntimeFrom(major, source, &result.javaPath);
        return result;
    }));
}
