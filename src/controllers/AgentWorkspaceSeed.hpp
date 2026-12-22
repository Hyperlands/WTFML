/**
 * @file AgentWorkspaceSeed.hpp
 * @brief 工作区播种（把实例整份复制进隔离工作区）之后清掉上一次运行留下的痕迹。
 *
 * 实例根目录的 `hs_err_pid*.log`、其余 `*.log`、`logs/` 与 `crash-reports/` 属于**上一次
 * 运行**：它们被整份复制进工作区之后，测试启动的崩溃判据会把旧文件当成本次崩溃
 * （`AgentTestLaunchRunner::checkCrashReports()`），旧 `latest.log` 也会盖住本次日志。
 *
 * 只动工作区副本，原实例一个字节不改。这些路径都不在事务范围里
 * （`mods` / `config` / `defaultconfigs` / `options.txt` / 设置），删掉不会进事务差异。
 */

#pragma once

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QString>
#include <QStringList>

namespace AgentWorkspaceSeed {

/// 清掉 @p workspaceVersionDir （`<工作区>/versions/<versionId>`）根下的运行痕迹。
/// 目录不存在时什么也不做；删不掉的文件不报错（判据那一边还有基线兜底）。
inline void pruneRuntimeNoise(const QString &workspaceVersionDir) {
    if (workspaceVersionDir.isEmpty()) return;
    const QDir dir(workspaceVersionDir);
    if (!dir.exists()) return;
    const QStringList rootLogs =
        dir.entryList(QStringList{QStringLiteral("*.log")}, QDir::Files | QDir::Hidden);
    for (const QString &name : rootLogs) {
        QFile::remove(dir.filePath(name));
    }
    for (const QString &sub : {QStringLiteral("logs"), QStringLiteral("crash-reports")}) {
        const QString path = dir.filePath(sub);
        if (QFileInfo(path).isDir()) QDir(path).removeRecursively();
    }
}

}  // namespace AgentWorkspaceSeed
