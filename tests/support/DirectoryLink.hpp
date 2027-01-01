#pragma once

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QProcess>

inline bool createTestDirectoryLink(const QString &path, const QString &target,
                                    const QString &windowsKind = QStringLiteral("/J")) {
#ifdef Q_OS_WIN
    return QProcess::execute(QStringLiteral("cmd"),
        {QStringLiteral("/c"), QStringLiteral("mklink"), windowsKind,
         QDir::toNativeSeparators(path), QDir::toNativeSeparators(target)}) == 0 &&
        (QFileInfo(path).isJunction() || QFileInfo(path).isSymLink());
#else
    Q_UNUSED(windowsKind);
    return QFile::link(target, path) && QFileInfo(path).isSymLink();
#endif
}

inline bool removeTestDirectoryLink(const QString &path) {
#ifdef Q_OS_WIN
    if (QFileInfo(path).isJunction()) {
        return QProcess::execute(QStringLiteral("cmd"),
            {QStringLiteral("/c"), QStringLiteral("rmdir"), QDir::toNativeSeparators(path)}) == 0;
    }
#endif
    return QFileInfo(path).isSymLink() && QFile::remove(path);
}
