/**
 * @file AgentGameHost.hpp
 * @brief 游戏内提问（#204）三个 `game.*` 只读工具的宿主接口：向正在跑的游戏问一件事。
 *
 * 写法照 `AgentPlayHost`：核心层的 `AgentGameToolEngine` 只认这张纯虚表，测试用假宿主；
 * 实现放在 `src/controllers/AgentGameHostImpl`（包着 `GameBridge`，挑当前连着的那个会话
 * 与它最后连上的连接）。浏览器这一层不知道会话从哪儿来，也不知道端口与令牌。
 *
 * 异步方法一律先返回 bool（能否开始）+ 同步失败原因，结果走回调；不跑嵌套事件循环。
 */

#pragma once

#include <QJsonObject>
#include <QString>

#include <functional>

class AgentGameHost {
public:
    virtual ~AgentGameHost() = default;

    /// 现在有没有游戏连着。`problem` 是给模型看的一句原因（没有时写清楚：游戏没连上、
    /// 别等它、改用已有资料）；连着时回 true。
    virtual bool connected(QString *problem) = 0;

    /// 一次查询的答复：`ok` 为假时 `error` 是给模型看的原因（超时、游戏回了失败、连接断了）。
    using QueryCompletion =
        std::function<void(bool ok, const QJsonObject &data, const QString &error)>;

    /// 向游戏问一次：`name` 是 `context` / `items` / `recipes` 之一，`args` 原样进 `query`
    /// 那一行的 `args`。5 秒没回包算超时（判据在 `GameBridge`）。`done` 只会被调一次。
    /// @return 假 = 没发出去，`problem` 写原因。
    virtual bool query(const QString &name, const QJsonObject &args, const QueryCompletion &done,
                       QString *problem) = 0;
};
