/**
 * @file FileRename.hpp
 * @brief 同卷改名，不覆盖目标。文件页遇到占用时交还事件循环，后台更新可同步重试。
 */
#pragma once

#include <QByteArray>
#include <QCoreApplication>
#include <QDeadlineTimer>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QList>
#include <QScopeGuard>
#include <QString>
#include <QThread>
#include <QTimer>
#include <QtCore/qlogging.h>
#include <functional>
#include <memory>
#ifdef Q_OS_WIN
#include <qt_windows.h>
#include <cstring>
#include <string>
#elif defined(Q_OS_LINUX)
#include <cerrno>
#include <fcntl.h>
#include <linux/fs.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace FileRename {

inline constexpr int toggleTimeoutMs = 1200;

#ifdef Q_OS_WIN
namespace Detail {
inline HANDLE open(const QString &path, DWORD access, bool directory) {
    // 取身份时允许共享删除，实际改名时独占删除权限，避免校验后的句柄又被另一方挪走。
    const DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE | ((access & DELETE) ? 0 : FILE_SHARE_DELETE);
    return CreateFileW(QDir::toNativeSeparators(path).toStdWString().c_str(), access,
                       share, nullptr, OPEN_EXISTING,
                       FILE_FLAG_OPEN_REPARSE_POINT | (directory ? FILE_FLAG_BACKUP_SEMANTICS : 0), nullptr);
}

inline bool identify(const QString &path, bool directory, BY_HANDLE_FILE_INFORMATION &info) {
    const HANDLE file = open(path, FILE_READ_ATTRIBUTES, directory);
    if (file == INVALID_HANDLE_VALUE) return false;
    const auto close = qScopeGuard([file] { CloseHandle(file); });
    return GetFileInformationByHandle(file, &info)
        && !(info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
        && bool(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == directory;
}

inline bool same(const BY_HANDLE_FILE_INFORMATION &a, const BY_HANDLE_FILE_INFORMATION &b) {
    return a.dwVolumeSerialNumber == b.dwVolumeSerialNumber &&
           a.nFileIndexLow == b.nFileIndexLow && a.nFileIndexHigh == b.nFileIndexHigh &&
           CompareFileTime(&a.ftCreationTime, &b.ftCreationTime) == 0;
}
} // namespace Detail
#endif

struct Move {
    QString from, to;
    QString problem = {};
    bool moved = false;

#ifdef Q_OS_WIN
    // 首次出现共享冲突才记录本项和后续各项的身份。改名后的同名替身即使保留时间和大小也不能动。
    BY_HANDLE_FILE_INFORMATION source{}, parent{};
    bool captured = false;

    bool remember() {
        if (captured) return true;
        captured = Detail::identify(from, false, source)
            && Detail::identify(QFileInfo(to).absolutePath(), true, parent);
        if (!captured) problem = qt_error_string(ERROR_FILE_INVALID);
        return captured;
    }

    DWORD retry() const {
        BY_HANDLE_FILE_INFORMATION now{}, directory{};
        if (!Detail::identify(QFileInfo(to).absolutePath(), true, directory) ||
            !Detail::same(directory, parent)) return ERROR_FILE_INVALID;
        const HANDLE file = Detail::open(from, DELETE | FILE_READ_ATTRIBUTES, false);
        if (file == INVALID_HANDLE_VALUE) return GetLastError();
        const auto close = qScopeGuard([file] { CloseHandle(file); });
        if (!GetFileInformationByHandle(file, &now) || !Detail::same(source, now) ||
            (now.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) ||
            source.nFileSizeLow != now.nFileSizeLow || source.nFileSizeHigh != now.nFileSizeHigh ||
            CompareFileTime(&source.ftLastWriteTime, &now.ftLastWriteTime) != 0) return ERROR_FILE_INVALID;

        // 对刚核验的句柄改名，避免在检查后重新按路径打开另一份文件。
        const auto target = QDir::toNativeSeparators(QFileInfo(to).absoluteFilePath()).toStdWString();
        const auto length = DWORD(target.size() * sizeof(wchar_t));
        QByteArray buffer(sizeof(FILE_RENAME_INFO) + length, '\0');
        auto *rename = reinterpret_cast<FILE_RENAME_INFO *>(buffer.data());
        rename->ReplaceIfExists = FALSE;
        rename->FileNameLength = length;
        std::memcpy(rename->FileName, target.data(), length);
        return SetFileInformationByHandle(file, FileRenameInfo, rename, DWORD(buffer.size()))
            ? ERROR_SUCCESS : GetLastError();
    }
#endif

    /// 返回 true 表示遇到短暂占用，可以重试。其余情况看 moved 和 problem。
    bool attempt() {
#ifdef Q_OS_WIN
        const DWORD error = captured ? retry() :
            (MoveFileExW(QDir::toNativeSeparators(from).toStdWString().c_str(),
                         QDir::toNativeSeparators(to).toStdWString().c_str(), 0) ? ERROR_SUCCESS : GetLastError());
        moved = error == ERROR_SUCCESS;
        problem = moved ? QString() : qt_error_string(int(error));
        return error == ERROR_ACCESS_DENIED || error == ERROR_SHARING_VIOLATION || error == ERROR_LOCK_VIOLATION;
#elif defined(Q_OS_LINUX) && defined(SYS_renameat2)
        moved = ::syscall(SYS_renameat2, AT_FDCWD, QFile::encodeName(from).constData(),
                          AT_FDCWD, QFile::encodeName(to).constData(), RENAME_NOREPLACE) == 0;
        if (!moved) problem = qt_error_string(errno);
        return false;
#else
        QFile file(from);
        moved = file.rename(to);
        if (!moved) problem = file.errorString();
        return false;
#endif
    }
};

/// 同步调用只在后台线程等待。更新与回滚共用各自原有的 4 秒上限。
inline bool moveNoReplace(const QString &from, const QString &to,
                          QDeadlineTimer deadline = QDeadlineTimer(4000), QString *problem = nullptr) {
    Move move{from, to};
    while (move.attempt()) {
#ifdef Q_OS_WIN
        const auto remaining = deadline.remainingTime();
        if (remaining <= 0 || (QCoreApplication::instance() &&
            QThread::currentThread() == QCoreApplication::instance()->thread()) || !move.remember()) break;
        QThread::msleep(qMin<qint64>(50, remaining));
#else
        Q_UNUSED(deadline)
        break;
#endif
    }
    if (problem) *problem = move.problem;
    return move.moved;
}

/// 批次按原顺序执行，遇到占用才延后。对象销毁会取消未执行的回调，批次之间不共享计时器。
struct ToggleBatch : std::enable_shared_from_this<ToggleBatch> {
    QList<Move> moves;
    bool stopOnFailure = false;
    std::function<QString(qsizetype, const Move &)> validate;
    std::function<void(const QList<Move> &)> finished;

    void run(QObject *context) {
#ifndef Q_OS_WIN
        Q_UNUSED(context)
#endif
        while (index < moves.size()) {
            auto &move = moves[index];
            if (move.problem.isEmpty()) move.problem = validate(index, move);
            if (move.problem.isEmpty() && move.attempt() && !deadline.hasExpired()) {
#ifdef Q_OS_WIN
                if (!waiting) {
                    waiting = true;
                    for (qsizetype i = index; i < moves.size(); ++i)
                        if (moves[i].problem.isEmpty() || i == index) moves[i].remember();
                }
                if (move.captured) {
                    move.problem.clear();
                    QTimer::singleShot(int(qMin<qint64>(50, deadline.remainingTime())), context,
                                       [self = shared_from_this(), context] { self->run(context); });
                    return;
                }
#endif
            }
            ++index;
            if (stopOnFailure && !move.moved) break;
        }
        finished(moves);
    }

private:
    QDeadlineTimer deadline{toggleTimeoutMs};
    qsizetype index = 0;
#ifdef Q_OS_WIN
    bool waiting = false;
#endif
};

} // namespace FileRename
