/**
 * @file AgentTestLaunch.hpp
 * @brief 测试启动的请求/结果值，以及日志里程碑判定（纯函数，供宿主和测试共用）。
 *
 * 真正的进程、工作区、Java 选择和超时在 `AgentTestLaunchRunner`（controllers 层）；
 * 这一层只决定"一行日志算不算主菜单/世界加载/崩溃"，保证规则可单元测试。
 */

#pragma once

#include <QJsonArray>
#include <QJsonObject>
#include <QList>
#include <QString>
#include <QStringList>

struct AgentTestLaunchOptions {
    int timeoutSeconds = 120;   ///< 1–600
    int settleSeconds = 10;     ///< 到达里程碑后再观察多久
    QString milestone = QStringLiteral("main_menu");  ///< process_started / main_menu / world_loaded
    int repeat = 1;             ///< 1–3
    QString quickPlayWorld;     ///< 工作区 saves/ 里的世界名；空 = 不进入世界
    bool captureLogs = true;
    /// 会话 id（日志 artifact 落盘用）；空 = 不写 artifact。
    QString sessionId;
    bool expectCrash = false;   ///< true = 成功复现崩溃才算 ok
    /// 没给 `workspaceId`（临时工作区）时跑完是否留着工作区；默认 false = 用完即删。
    /// 有事务绑定的工作区不受这个开关影响，照旧留着。
    bool keepWorkspace = false;
};

struct AgentTestLaunchRunResult {
    bool processStarted = false;
    int exitCode = 0;
    bool crashed = false;
    bool timedOut = false;
    bool milestoneReached = false;
    bool newCrashReport = false;
    bool stoppedAfterSettle = false;
    QString startupPhase;       ///< not_started/starting/main_menu/world_loaded/exited/crashed/timed_out/cancelled
    qint64 durationMs = 0;
    QString detail;
    QStringList logRefs;
    /// 这次启动的游戏日志尾（已脱敏、已截断）。**模型不需要自己去找日志**：
    /// 猜工作区路径读文件是 r138 记录里最费时间的几轮之一。
    QString logTail;
    /// 整份日志的 artifact（会话内可读，走 `artifact.read`）；失败时为空。
    QString logArtifactId;
    /// 失败时一眼能看的原因（优先首条异常 / 缺失路径摘要）；成功为空。
    QString failureSummary;
    /// 失败信号列表，每项 `{kind, headline, exceptionType, missingPaths[], excerpt}`。
    QJsonArray failureSignals;
    /// 环境噪音（authlib 401/403、DNS 与连接超时、模组更新检查失败、`Can't ping`）：
    /// 不否决这一轮，也不进 `failureSummary`。
    QJsonArray nonFatalSignals;
    /// 跑之前工作区里就有的崩溃报告与 hs_err 文件名（按大小与修改时间认的基线）：
    /// 列出它们是为了让模型看得见「这份报告不是本次运行产生的」。
    QStringList preExistingCrashFiles;
    /// 本轮触发失败/崩溃判定的来源（`new_crash_report` / `new_hs_err_pid` / `crash_log_line` /
    /// `abnormal_exit` / `timed_out`）。
    QStringList crashTriggers;
};

/// 测试启动日志合并（纯函数，便于单测）：以 `[stdout]/[stderr]` 捕获日志为主，
/// 拼上工作区 `logs/latest.log` 里未出现过的行；总长按 UTF-8 尾部截到 512 KB。
QString mergeTestLaunchLog(const QString &capturedLog, const QString &latestLog);

struct AgentTestLaunchSummary {
    bool ok = false;
    QString launchId;
    QString workspaceId;
    bool workspaceKept = false;
    QList<AgentTestLaunchRunResult> runs;
    QString problem;
    /// 会话 id（决定日志 artifact 落哪个目录）；空 = 不写 artifact。
    QString sessionId;
    /// 隔离试启动使用的账号模式；目前固定为离线占位账号（`offline_dummy`）。
    QString testAccountMode = QStringLiteral("offline_dummy");
};

class AgentTestLaunchMilestones {
public:
    /// 主菜单标记：原版/Forge/Fabric/NeoForge 1.20.1 的共同强信号。
    static bool isMainMenuLine(const QString &line);
    /// 世界加载完成标记（quickPlay 单机）。
    static bool isWorldLoadedLine(const QString &line);
    /// 日志里已经能确认的致命错误；进程退出/崩溃报告由宿主另判。
    static bool isCrashLine(const QString &line);

    static QStringList milestoneIds();
    static QString normalizeMilestone(const QString &value);
    static bool validMilestone(const QString &value);
};
