/**
 * @file AgentPlayToolEngine.hpp
 * @brief play 技能（「启动游戏」）的 7 个工具：列实例、启动、查版本/整合包、确认一次后安装。
 *
 * 只认 `AgentPlayHost`（B6 实现）；同步工具直接回结果，其余先回 `Status::Pending`，
 * 终态经 `AgentToolSink` 交回，写法照 `AgentTestLaunchToolEngine`。
 *
 * 下载地址不进模型：`play.modpackVersions` 只回版本号、支持版本、大小与日期，完整的
 * `VersionEntry` 留在宿主的会话缓存里；`play.install` 只把 `(source, projectId, versionId)`
 * 原样交给宿主。审批策略与 `play.*` 外发特判在 `AgentApprovalPolicy` / `AgentEgressPolicy`
 * （方案 P9/P10）。
 */

#pragma once

#include "AgentPlayHost.hpp"
#include "AgentTool.hpp"

#include <QHash>
#include <QJsonObject>
#include <QSet>
#include <QString>

#include <functional>
#include <utility>

class AgentPlayToolEngine : public AgentToolEngine {
public:
    explicit AgentPlayToolEngine(AgentPlayHost *host);

    static QList<AgentToolSpec> specs();
    static AgentToolSpec specFor(const QString &internalName);

    QJsonArray schemas() const override;
    AgentToolResult invoke(const Agent::ToolCall &call) override;
    AgentToolResult resolveApproval(const QString &approvalId, bool approved) override;
    /// 用户点「本会话允许」：整合包平台查询（`play.searchModpacks` / `play.modpackVersions`）
    /// 在本会话内不再逐次确认；严格外发下不记。安装（`play.install`）永远逐次。
    AgentToolResult resolveSessionApproval(const QString &approvalId) override;
    void cancelPending() override;
    bool handles(const QString &internalName) const override;
    void setCompletionSink(AgentToolSink sink) override { m_sink = std::move(sink); }
    void setHost(AgentPlayHost *host) { m_host = host; }
    /// 当前权限档（缺省 Auto，与默认档一致；逐项确认档下平台查询类工具会出审批卡）。
    void setPermissionMode(AgentPermissionMode mode) { m_permissionMode = mode; }
    void setStrictEgress(bool strict) { m_strictEgress = strict; }
    /// 会话锁定的客户端实例 id（`play.instances` 默认那档要点名它）；没接时按未锁定算。
    void setLockedInstanceIdProvider(std::function<QString()> provider) {
        m_lockedInstanceId = std::move(provider);
    }
    /// 当前会话 id：平台查询的会话放行按会话记。没接时不给会话放行。
    void setSessionKeyProvider(std::function<QString()> provider) {
        m_sessionKey = std::move(provider);
    }

private:
    struct PendingInstall {
        enum class Kind { Install, SearchModpacks, ModpackVersions };
        Kind kind = Kind::Install;
        Agent::ToolCall call;
        QJsonObject arguments;
        QString instanceName;
    };

    AgentToolResult errorResult(Agent::ErrorKind kind, const QString &message) const;
    AgentToolResult handleInstances(const Agent::ToolCall &call);
    AgentToolResult handleLaunch(const Agent::ToolCall &call);
    AgentToolResult handleGameVersions(const Agent::ToolCall &call);
    AgentToolResult handleLoaderVersions(const Agent::ToolCall &call);
    AgentToolResult handleSearchModpacks(const Agent::ToolCall &call);
    AgentToolResult handleModpackVersions(const Agent::ToolCall &call);
    AgentToolResult handleInstall(const Agent::ToolCall &call);
    /// 校验通过之后那张审批卡（`rows` 是宿主给的行）。
    AgentToolResult approvalResult(const Agent::ToolCall &call, const QJsonObject &rows);
    /// 逐项确认档或严格外发模式下，整合包平台查询的审批卡。
    AgentToolResult platformQueryApproval(const Agent::ToolCall &call);
    void startApproved(const PendingInstall &pending);
    /// 异步终态经 sink 交回；没接 sink 时丢弃（与其它异步引擎一致）。
    void deliver(const Agent::ToolCall &call, AgentToolResult result);

    /// 平台查询会话放行的键（会话 id）；空 = 不给会话放行。
    QString platformSessionKey() const;

    AgentPlayHost *m_host = nullptr;
    AgentPermissionMode m_permissionMode = AgentPermissionMode::Auto;
    bool m_strictEgress = false;
    /// 会话锁定的客户端实例 id；空 = 未锁定。
    std::function<QString()> m_lockedInstanceId;
    /// 当前会话 id；没接时平台查询不给会话放行。
    std::function<QString()> m_sessionKey;
    /// 非严格外发下已经点过「本会话允许」的会话键。
    QSet<QString> m_platformApproved;
    AgentToolSink m_sink;
    QHash<QString, PendingInstall> m_pending;
    QHash<QString, Agent::ToolCall> m_async;  ///< call.id → 正在等的异步调用
    /// `(source|query|minecraftVersion|loader)` → 上一次搜索交回的结果。同一组参数再来一次
    /// 直接回这一份，不再发请求（方案 §1 #5 第 2 条）。只放内存，随引擎生灭。
    QHash<QString, AgentToolResult> m_searchCache;
    /// `(source|projectId)` → 那条 hit 的图标钥匙（`play.install` 带给宿主，实例图标用它）。
    QHash<QString, QString> m_hitIcons;
};
