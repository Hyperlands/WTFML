/**
 * @file AgentModPlatform.hpp
 * @brief 模组平台查询与下载地址解析（Modrinth / CurseForge，阻塞执行）。
 *
 * 给 `AgentLauncherHostImpl` 的 `AgentModHost` 用：把 SHA-1 批量问 Modrinth 拿身份与版本
 * 元数据；按项目号/版本号解析下载地址。**只在线程里调用** —— 这里自己建 QNAM、用
 * `HttpClient::sendRetrying()`（内嵌事件循环，整项 15 秒预算内重试瞬时断连与 5xx），
 * 和 `InstanceIconLookup` 同一个理由与写法。
 *
 * 复用现成的请求/解析纯函数（`ModpackExport::` / `ResourceCatalog::`），不另写一套响应解析；
 * 地址根与 `InstanceIconLookup` 同一条规矩：验证工程的口子优先，否则官方地址。
 * CurseForge 那一支同样只走 `ModpackImport::curseForgeApiBase()` 与 `x-api-key`。
 */

#pragma once

#include "agent/AgentModCompat.hpp"
#include "agent/AgentModHost.hpp"

#include "download/ResourceCatalog.hpp"
#include "net/HttpClient.hpp"

#include <QList>
#include <QString>
#include <QStringList>

#include <atomic>
#include <memory>

namespace AgentModPlatform {

struct LookupQuery {
    QStringList sha1s;
    QString gameVersion;
    QString loader;
    QString apiBase;      ///< 空 = `ResourceCatalog::modrinthApiRoot()`
    qint64 deadlineMs = 180000;
    int timeoutMs = HttpClient::kDefaultTimeoutMs;
    std::shared_ptr<std::atomic<bool>> cancelled;
};

struct LookupResult {
    QList<AgentModCompat::PlatformEntry> entries;
    QString problem;      ///< 非空 = 整趟/部分没问成；已问到的条目照样有效
};

/// 阻塞：分批（每批 ≤100）问 `POST {root}/version_files`。
///
/// 返回后还会把每个条目声明的必需前置项目号（不在已问到的项目里那些）补问一次
/// `GET /projects?ids=[…]`，把项目 slug / 标题写进 `PlatformEntry::requiredProjectIdentities` ——
/// 平台只给项目号，已装清单按 mod id 登记，不补这一格就判不出"嵌套 JAR 已经提供了它"。
/// 补问失败不影主结果（`problem` 照旧只说反查那一趟）。
LookupResult lookupModrinth(const LookupQuery &query);

struct ProjectQuery {
    QStringList projectIds;
    QString source = QStringLiteral("modrinth"); ///< modrinth / curseforge
    QString apiBase;
    QString apiKey;       ///< CurseForge 可选 key（空 = 社区镜像）
    qint64 deadlineMs = 60000;
    int timeoutMs = HttpClient::kDefaultTimeoutMs;
    std::shared_ptr<std::atomic<bool>> cancelled;
};

struct ProjectListResult {
    QList<AgentModCompat::ProjectInfo> projects;
    QString problem;      ///< 非空 = 整趟没问成；已问到的条目照样有效
};

/// 阻塞：按项目号批量问项目身份（标题、slug、支持的加载器与游戏版本）。
/// Modrinth 走 `GET {root}/projects?ids=[…]`（每批 ≤100），CurseForge 走 `POST {root}/mods`。
/// 平台没回的项目号也各占一条，`problem` 写明"平台中没有该项目号"。
ProjectListResult lookupProjects(const ProjectQuery &query);

struct CurseForgeFingerprintQuery {
    QList<quint32> fingerprints;
    QString apiBase;
    QString apiKey;
    qint64 deadlineMs = 30000;
    int timeoutMs = HttpClient::kDefaultTimeoutMs;
    std::shared_ptr<std::atomic<bool>> cancelled;
};

/// 阻塞：问 CurseForge `POST {root}/fingerprints`，按文件 Murmur2 指纹精确认领项目与文件号。
LookupResult lookupCurseForgeFingerprints(const CurseForgeFingerprintQuery &query);

struct TargetQuery {
    QString projectId;
    QString versionId;    ///< 空 = 取最新兼容版本
    QString expectedSha1; ///< 非空时只接受哈希对得上的那个文件
    QString gameVersion;
    QString loader;
    QString source = QStringLiteral("modrinth"); ///< modrinth / curseforge
    QString apiBase;      ///< Modrinth / CurseForge 的接口根覆盖（空 = 默认）
    QString apiKey;       ///< CurseForge 可选 key（空 = 社区镜像）
};

struct TargetResult {
    AgentHostModTarget target;
    QString problem;
};

/// 阻塞：`GET {root}/project/{id}/version`；CurseForge 已知项目号与 versionId 时先走
/// `/mods/{id}/files/{fileId}`（404 或解析不合格再退回 `/mods/{id}/files`）→ 按版本/哈希挑文件。
TargetResult resolveTarget(const TargetQuery &query);
/// 兼容旧调用名的 Modrinth 专用入口。
TargetResult resolveModrinth(const TargetQuery &query);

/// 列出一个项目的可用版本（按平台筛选后的元数据，**不含下载地址**）。
/// 给模型挑版本用，因此返回结构里刻意**没有 URL**（地址只在工具侧本地解析，不进模型上下文）。
struct VersionQuery {
    QString projectId;
    QString gameVersion;
    QString loader;
    QString source = QStringLiteral("modrinth"); ///< modrinth / curseforge
    QString apiBase;
    QString apiKey;
    int limit = 20;   ///< 只回前 N 条（新到旧）；平台按时间倒序给
    int timeoutMs = HttpClient::kDefaultTimeoutMs;
    int maxAttempts = 3;
    std::shared_ptr<std::atomic<bool>> cancelled;
};

struct VersionListResult {
    QList<ResourceCatalog::VersionEntry> versions;
    int httpStatus = 0;
    QString source;
    QString problem;
};

/// 阻塞：按来源查版本列表；错误信息区分 Modrinth / CurseForge。
VersionListResult listVersions(const VersionQuery &query);
/// 兼容旧调用名的 Modrinth 专用入口。
VersionListResult listModrinthVersions(const VersionQuery &query);

}  // namespace AgentModPlatform
