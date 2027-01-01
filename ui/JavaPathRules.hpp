/**
 * @file JavaPathRules.hpp
 * @brief 管理页、运行时扫描和持久化使用相同的 Java 路径比较规则。
 */
#pragma once

#include <QDir>
#include <QFileInfo>
#include <QString>

namespace JavaPathRules {
#ifdef Q_OS_WIN
inline constexpr auto sensitivity = Qt::CaseInsensitive;
inline constexpr auto kJavaExe = "java.exe";
inline constexpr auto kJavaBin = "bin/java.exe";
#else
inline constexpr auto sensitivity = Qt::CaseSensitive;
inline constexpr auto kJavaExe = "java";
inline constexpr auto kJavaBin = "bin/java";
#endif

inline QString javaExecutablePath(const QString &path) {
    if (path.isEmpty() || !QFileInfo(path).isDir()) return path;
    return QDir(path).absoluteFilePath(QLatin1String(kJavaBin));
}
} // namespace JavaPathRules
