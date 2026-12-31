/**
 * @file AgentGameHostImpl.hpp
 * @brief `AgentGameHost` 的启动器实现：包着 `GameBridge`，向当前连着的那个游戏会话问事。
 *
 * 会话从哪儿来不在这里判：`GameBridge::activeSessionId()` 就是「现在还连着的那个启动会话」
 * （多份都在时取最后连上的）。这一层只把「没有游戏连着」翻译成一句给模型看的原因。
 */

#pragma once

#include "agent/AgentGameHost.hpp"

#include <QJsonObject>
#include <QString>

class GameBridge;

class AgentGameHostImpl : public AgentGameHost {
public:
    explicit AgentGameHostImpl(GameBridge *bridge);

    bool connected(QString *problem) override;
    bool query(const QString &name, const QJsonObject &args, const QueryCompletion &done,
               QString *problem) override;

private:
    GameBridge *m_bridge = nullptr;
};
