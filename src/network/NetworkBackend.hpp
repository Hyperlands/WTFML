/**
 * @file NetworkBackend.hpp
 * @brief 底层网络引擎的统一接口。上层房间逻辑只认这一层，不认 EasyTier。
 *
 * 一个后端负责：按房间配置起引擎、报状态快照、收尾。它不负责房间码、好友列表、
 * Minecraft 端口或界面——那些在 NetworkManager 和控制器里。以后加应用层 P2P，
 * 只要再实现一个 NetworkBackend，房间逻辑不用改。
 */
#pragma once

#include "NetworkTypes.hpp"

#include <QObject>
#include <QString>
#include <QStringList>

#include <functional>

namespace Network {

class NetworkBackend : public QObject {
    Q_OBJECT

public:
    explicit NetworkBackend(QObject *parent = nullptr) : QObject(parent) {}
    ~NetworkBackend() override = default;

    /// 引擎种类。界面按 capabilities() 决定能力，不按种类写 if。
    virtual EngineKind kind() const = 0;

    /// 这个后端支持什么。默认全不支持，由实现覆写。
    virtual BackendCapabilities capabilities() const { return {}; }

    /// 起引擎。失败返回 false 并写一句人话到 problem；状态由后端自己推进并发信号。
    virtual bool start(const RoomConfig &room, QString *problem) = 0;

    /// 收尾：停进程、关 RPC、清临时凭据。可重复调用。
    virtual void stop() = 0;

    /// 最近一次快照。任何时候都可用，未启动时是 Stopped。
    virtual NetworkSnapshot snapshot() const = 0;

    /// 引擎进程是否还在（不代表网络可用）。
    virtual bool processRunning() const = 0;

    /// 运行中加一条端口转发，不重启引擎；结果异步回调。注意：EasyTier 2.6.4 每加一条，已有转发上的
    /// 连接都会断开。
    virtual void addPortForward(const PortForwardRule &rule,
                                std::function<void(bool ok, const QString &problem)> done) = 0;

    /// 运行中删一条端口转发；删完（或引擎已停）回调。
    virtual void removePortForward(const PortForwardRule &rule, std::function<void()> done) = 0;

    /// 房主：此刻经引擎转进本机 port 的连接，各自的虚拟来源，一条连接一项 `虚拟 IP:端口`。
    /// 无网卡模式下本机服务看到的来源都是 127.0.0.1，靠这张表把连接对回成员。
    virtual void inboundSources(quint16 port,
                                std::function<void(bool ok, const QStringList &sources)> done) = 0;

signals:
    void stateChanged(Network::RoomState state);
    void snapshotChanged(const Network::NetworkSnapshot &snapshot);

    /// 已经过安全策略遮盖的引擎输出，可直接进日志/界面。
    void logLine(const QString &line);

    /// 失败原因，已经遮盖过凭据。
    void failed(const QString &reason);
};

}  // namespace Network
