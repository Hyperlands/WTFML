/**
 * @file AgentUpgradePreflight.hpp
 * @brief 升级预检：只读算出目标版本下每个模组的替换发行版与依赖闭包（`upgrade.preflight`）。
 *
 * 【为什么单独一份】
 *
 * 升级向导执行时走 `UpgradeAssessment`（逐项挑替换）→ `PresetModInstaller`（按
 * `Presets::planModInstall()` 算依赖闭包、下载、部署）。智能体拿不到中间那一步：它只有
 * `upgrade.inspect` 的兼容性结论，答不出「哪个模组的哪个前置在目标版本下不可解、为什么」。
 * 这一份把**同一套 `planModInstall()`** 拿来做只读预检：认项目号、问目标版本下的候选发行版、
 * 展开必需前置，直到闭包不再变大。
 *
 * 【只读】
 *
 * 不下载、不写盘、不起事务：只列 `mods/`、算 SHA-1、问平台、算计划。平台那一侧经 `Platform`
 * 这张函数表进出（产品实现走 `AgentModPlatform`，测试喂假答复），这一层自己不发网络。
 *
 * 约束：阻塞执行（调用方放工作线程）；发出去的只有模组文件的 SHA-1 与目标版本，不发文件名。
 */

#pragma once

#include "agent/AgentModCompat.hpp"
#include "download/ResourceCatalog.hpp"
#include "presets/ModInstallPlan.hpp"

#include <QJsonObject>
#include <QList>
#include <QString>
#include <QStringList>

#include <atomic>
#include <functional>
#include <memory>

namespace AgentUpgradePreflight {

/// 一个项目在目标版本 / 加载器下的候选发行版。
struct VersionAnswer {
    QList<ResourceCatalog::VersionEntry> versions;
    /// 网络或接口错误（**不是**「平台明确说没有发行版」——那一份 versions 为空、这一格为假）。
    bool queryFailed = false;
    QString problem;
};

/// 平台那一侧的入口（全部阻塞）。
struct Platform {
    /// 按 SHA-1 批量问 Modrinth 认项目号；回每个哈希的身份。
    std::function<QList<AgentModCompat::PlatformEntry>(const QStringList &sha1s, QString *problem)>
        lookupModrinth;
    /// 按文件路径算 CurseForge 指纹并反查项目号（可选；不接就只走 Modrinth）。
    /// 回的条目按 SHA-1 对回本地文件。
    std::function<QList<AgentModCompat::PlatformEntry>(const QStringList &filePaths,
                                                        QString *problem)>
        lookupCurseForge;
    /// 一个项目在目标版本 / 加载器下的候选发行版（新到旧）。
    std::function<VersionAnswer(const QString &projectId, const QString &source)> versions;
};

struct Request {
    QString modsDir;       ///< 源实例的 `mods/` 目录（只读）
    QString gameVersion;   ///< 目标游戏版本
    QString loader;        ///< 目标加载器（fabric / forge / neoforge / quilt；空或 vanilla = 原版）
    int maxFiles = 512;    ///< 最多认多少个模组文件
    int maxAnswers = 256;  ///< 最多问多少个项目的发行版（与执行侧同一个上限）
    int maxDependencyDepth = 8;
    qint64 hashBudgetMs = 60000;   ///< 算 SHA-1 的时间上限，超出后剩下的文件不带哈希
    qint64 totalBudgetMs = 45000;  ///< 整趟预检的时间预算（含哈希与平台查询）
    int maxConcurrency = 1;        ///< 发行版查询并发上限（默认串行；宿主传 4）
    std::shared_ptr<std::atomic<bool>> cancelled;  ///< 可选取消标记
};

struct Result {
    QJsonObject data;   ///< `solvable` / `summary` / `mods` / `dependencies` / `unresolved` / …
    QString problem;    ///< 非空 = 这一趟没算成
};

/// 阻塞执行。`data` 的字段：
/// - `target {gameVersion, loader}`、`solvable`、`summary`、`counts`；
/// - `mods[]`：每个已认项目号的启用模组一行（`files[]` 是认到同一个项目的本地文件名，
///   `status` = replace / missing / unknown / incompatible / needs_confirm / blocked）；
/// - `dependencies[]`：依赖闭包里展开出来的必需前置（`requiredBy[]` 是谁要它）；
/// - `unresolved[]`：没解决的那几行，带 `kind`（mod / dependency）、原因与 `options[]`；
/// - `unidentified[]`：平台未能识别项目号的文件；`disabled[]`：停用文件（不参与）；
/// - `conflicts[]`、`notes[]`、`truncated`。
Result run(const Request &request, const Platform &platform);

}  // namespace AgentUpgradePreflight
