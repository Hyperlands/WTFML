/**
 * @file FileRename.hpp
 * @brief 在同一卷内改名，保留已经存在的目标文件。
 */
#pragma once

#include <QDeadlineTimer>
#include <QFile>
#ifdef Q_OS_WIN
#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QThread>
#include <qt_windows.h>
#endif

namespace FileRename {

// 一次开关操作的整批文件共用截止时间。超时后每个文件仍正常尝试一次。
inline constexpr int toggleTimeoutMs = 1200;

/// Windows 读取图标、计算哈希时可能短暂占用 JAR。更新和回滚沿用原来的 4 秒上限。
inline bool moveNoReplace(const QString &from, const QString &to,
                          QDeadlineTimer deadline = QDeadlineTimer(4000), QString *problem = nullptr) {
#ifdef Q_OS_WIN
    const auto source = QDir::toNativeSeparators(from).toStdWString();
    const auto target = QDir::toNativeSeparators(to).toStdWString();
    QFileInfo original(from);
    for (;;) {
        // 始终由系统原子地拒绝重名，包括等待期间才出现的文件。
        if (MoveFileExW(source.c_str(), target.c_str(), 0)) return true;
        const DWORD error = GetLastError();
        const auto remaining = deadline.remainingTime();
        if (remaining <= 0 || (error != ERROR_ACCESS_DENIED && error != ERROR_SHARING_VIOLATION
                              && error != ERROR_LOCK_VIOLATION)) {
            if (problem) *problem = qt_error_string(int(error));
            return false;
        }
        const auto size = original.size();
        const auto modified = original.lastModified();
        QThread::msleep(qMin<qint64>(50, remaining));
        const QFileInfo current(from);
        if (!current.isFile() || current.isSymLink() || current.isJunction()
            || current.size() != size || current.lastModified() != modified) {
            if (problem) *problem = qt_error_string(ERROR_FILE_INVALID);
            return false;
        }
    }
#else
    Q_UNUSED(deadline)
    QFile file(from);
    if (file.rename(to)) return true;
    if (problem) *problem = file.errorString();
    return false;
#endif
}

} // namespace FileRename
