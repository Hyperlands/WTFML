/**
 * @file AgentGameToolEngine.hpp
 * @brief 游戏内提问（#204）的三个只读工具：`game.context` / `game.items` / `game.recipes`。
 *
 * 只认 `AgentGameHost`（B6 实现见 `src/controllers/AgentGameHostImpl`）；三个都是异步的
 * （答复从游戏来，最长等 5 秒），先回 `Status::Pending`，终态经 `AgentToolSink` 交回，
 * 写法照 `AgentPlayToolEngine`。三者风险都是只读，三档权限下都自动放行、不弹确认。
 *
 * 没有游戏连着时回一句明确的错误：告诉模型游戏没连上、改用已有资料，别在这里干等。
 * 只在「游戏内提问」开关打开时下发（`AgentSkill` 里按设置算白名单），会话中途不增减。
 */

#pragma once

#include "AgentGameHost.hpp"
#include "AgentTool.hpp"

#include <QHash>
#include <QJsonObject>
#include <QList>
#include <QString>

#include <utility>

class AgentGameToolEngine : public AgentToolEngine {
public:
    explicit AgentGameToolEngine(AgentGameHost *host = nullptr);

    static QList<AgentToolSpec> specs();
    static AgentToolSpec specFor(const QString &internalName);
    static bool isGameTool(const QString &internalName);

    QJsonArray schemas() const override;
    AgentToolResult invoke(const Agent::ToolCall &call) override;
    AgentToolResult resolveApproval(const QString &approvalId, bool approved) override;
    void cancelPending() override;
    bool handles(const QString &internalName) const override;
    /// 每次查询按 `call.id` 记账，同批里的几条能一起等回包（#499 第 2 项）。
    bool allowsConcurrentRead(const Agent::ToolCall &) const override { return true; }
    void setCompletionSink(AgentToolSink sink) override { m_sink = std::move(sink); }
    void setHost(AgentGameHost *host) { m_host = host; }

private:
    AgentToolResult errorResult(Agent::ErrorKind kind, const QString &message) const;
    /// 向游戏问一次：发不出去就当场回错误，发出去了就 `Pending`。
    AgentToolResult queryGame(const Agent::ToolCall &call, const QString &name,
                              const QJsonObject &args, int itemLimit, bool arrayResult);
    /// 异步终态经 sink 交回；没接 sink 时丢弃（与其它异步引擎一致）。
    void deliver(const Agent::ToolCall &call, AgentToolResult result);

    AgentGameHost *m_host = nullptr;
    AgentToolSink m_sink;
    QHash<QString, Agent::ToolCall> m_async;  ///< call.id → 正在等回包的调用
};
