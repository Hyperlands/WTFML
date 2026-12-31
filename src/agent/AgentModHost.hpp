/**
 * @file AgentModHost.hpp
 * @brief 模组兼容与文件修复的接入口（docs/dev/AGENT_AUTONOMY.md S5.4）。
 *
 * 平台查询、版本地址解析、下载和核心文件修复都要么联网、要么动业务管理器，这些都在
 * controllers 层实现；`src/agent/` 只认这张纯虚表，于是 `verify_agent` 能用假宿主逐格验
 * 工具行为（审批、参数、失败回滚），不需要网络或真实例。
 *
 * 约束：
 * - 平台查询只接 Modrinth；发给它的是 SHA-1，不发文件名；调用方负责在发之前拿到确认。
 * - 回调在实现方的线程上回来（产品实现回到主线程）；引擎不阻塞 UI、不开嵌套事件循环。
 * - 下载只落在调用方给的暂存目录；写工作区是引擎的事，宿主不碰原实例。
 */

#pragma once

#include "AgentModCompat.hpp"
#include "../manage/VersionIntegrity.hpp"

#include <QCoreApplication>
#include <QJsonArray>
#include <QList>
#include <QString>
#include <QStringList>

#include <functional>

/// 一份模组文件的本地位置（`logs` 那套一样：绝对路径只在本地用，不进模型输出）。
struct AgentHostModFile {
    QString fileName;
    QString path;
    bool enabled = true;
    qint64 bytes = 0;
};

/// 解出来的下载目标：地址、大小、哈希都是平台记录里的那一份。
struct AgentHostModTarget {
    QString projectId;
    QString versionId;
    QString versionNumber;
    QString modId;             ///< 平台/调用方知道的 mod id（不知道时为空，随后按 JAR 声明认）
    QString fileName;
    QString url;
    QString sha1;
    qint64 size = -1;
    QString source = QStringLiteral("modrinth"); ///< modrinth / curseforge
    QStringList requiredProjectIds;
};

class AgentModHost {
public:
    virtual ~AgentModHost() = default;

    /// 按 SHA-1 批量问 Modrinth（每批 ≤100），回每个哈希的身份与版本元数据。
    using PlatformCompletion =
        std::function<void(const QList<AgentModCompat::PlatformEntry> &entries,
                           const QString &problem)>;
    virtual bool lookupModPlatform(const QString &instanceId, const QString &gameVersion,
                                   const QString &loaderVersion, const QString &loader,
                                   const QStringList &sha1s, const PlatformCompletion &done,
                                   QString *problem) = 0;

    /// 是否支持按 CurseForge Murmur2 指纹反查单个模组文件。
    virtual bool supportsCurseForgeFingerprintLookup() const { return false; }

    /// 按本机模组文件路径计算 CurseForge Murmur2 指纹并问 `/v1/fingerprints`。
    virtual bool lookupCurseForgeModFile(const QString &instanceId, const QString &filePath,
                                         const PlatformCompletion &done, QString *problem) {
        Q_UNUSED(instanceId);
        Q_UNUSED(filePath);
        Q_UNUSED(done);
        if (problem != nullptr) problem->clear();
        return false;
    }

    /// 列出一个项目在给定 Minecraft/加载器下的可用版本（**不含下载地址**）。
    /// 给 `mods.listVersions` 用：让模型挑版本，而不是自己猜 versionId。
    /// @param gameVersion / @param loader 为空 = 用实例当前的那一套；非空 = 按给的值问平台
    ///        （升级预检、目标版本查询用）。
    using VersionListCompletion =
        std::function<void(const QJsonArray &versions, const QString &problem, int httpStatus)>;
    virtual bool listModVersions(const QString &instanceId, const QString &projectId,
                                 const QString &source, int limit,
                                 const VersionListCompletion &done, QString *problem,
                                 const QString &gameVersion = QString(),
                                 const QString &loader = QString()) = 0;

    /// 按项目号问平台：这个项目叫什么、slug 是什么、支持哪些加载器与游戏版本。
    /// 给 `mods.projectInfo` 用；项目号只出现在报告里时，模型靠它认出那是哪个模组。
    using ProjectCompletion =
        std::function<void(const QList<AgentModCompat::ProjectInfo> &projects,
                           const QString &problem)>;
    virtual bool lookupModProjects(const QString &instanceId, const QString &source,
                                   const QStringList &projectIds, const ProjectCompletion &done,
                                   QString *problem) {
        Q_UNUSED(instanceId);
        Q_UNUSED(source);
        Q_UNUSED(projectIds);
        Q_UNUSED(done);
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentModHost", "项目查询尚未就绪。");
        }
        return false;
    }

    /// 按项目号/版本号找下载目标（本地解析出地址、大小、哈希与必需前置）。
    using ResolveCompletion =
        std::function<void(const AgentHostModTarget &target, const QString &problem)>;
    virtual bool resolveModTarget(const QString &instanceId, const QString &projectId,
                                  const QString &versionId, const QString &expectedSha1,
                                  const QString &source, const ResolveCompletion &done,
                                  QString *problem) = 0;

    struct DownloadOutcome {
        bool ok = false;
        QString stagedPath;
        QString sha1;
        qint64 bytes = 0;
        QString problem;
    };
    using DownloadCompletion = std::function<void(const DownloadOutcome &outcome)>;
    /// 下载到 @p stagingDir 下，**按目标的大小和 SHA-1 校验**后才回 ok。
    virtual bool downloadModFile(const AgentHostModTarget &target, const QString &stagingDir,
                                 const DownloadCompletion &done, QString *problem) = 0;
    /// 只取消这次安装的下载或后台校验；已排队的回调仍由引擎按代次过滤。
    virtual void cancelModDownload(const QString &stagingDir) { Q_UNUSED(stagingDir); }
    /// 取消在飞的平台查询与地址解析（#498）：后台请求接着跑完，但结果作废、不再占位，
    /// 下一发查询可以立即开始。默认什么都不做（测试夹具）。
    virtual void cancelModPlatformQueries() {}

    struct RepairOutcome {
        bool ok = false;
        QString problem;
        /// 实际从缺失/损坏变为完好的文件（相对游戏目录，不含盘符/绝对路径）。
        QStringList changedFiles;
        /// 修复结束后的加载器 profile 检查（与 instance.integrity 的 profile 同形）。
        VersionIntegrity::ProfileReport profile;
    };
    using RepairCompletion = std::function<void(const RepairOutcome &outcome)>;
    /// 复用 `VersionManager::repairVersionFiles()`：客户端 jar、库、资源索引。
    virtual bool repairCoreFiles(const QString &instanceId, const QStringList &flaggedPaths,
                                 const RepairCompletion &done, QString *problem) = 0;
};
