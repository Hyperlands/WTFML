/**
 * @file GameRelay.hpp
 * @brief 游戏连接的中转：房主端把已放行的房客连接接到游戏端口；房客端把本机游戏的连接接到引擎的转发口。
 *
 * 跑在自己的线程里：界面线程偶尔会忙几百毫秒，游戏流量经过它的话所有房客都会跟着卡。
 * 除构造外，所有函数都在它所在的线程里调用（QMetaObject::invokeMethod）。
 */
#pragma once

#include <QHash>
#include <QObject>
#include <QPointer>
#include <QTcpServer>
#include <QThread>

class QTcpSocket;

namespace Network {

class GameRelay : public QObject {
    Q_OBJECT

public:
    /// localOnly：只放行这台电脑自己发起的连接，别的来源在连游戏之前就断开。
    explicit GameRelay(bool localOnly = false) : m_localOnly(localOnly) {}

    /// 接管房客连接的描述符，连上本机 gamePort 后双向转发。
    void open(quint64 id, qintptr descriptor, quint16 gamePort);
    void close(quint64 id);
    void closeAll();

signals:
    /// 两头都断开，或没能连上游戏。
    void closed(quint64 id);

private:
    struct Pipe {
        QPointer<QTcpSocket> guest;
        QPointer<QTcpSocket> game;
    };
    void finish(quint64 id);

    QHash<quint64, Pipe> m_pipes;
    const bool m_localOnly;
};

/**
 * 房客在游戏里连的本机端口。游戏按局域网广播包的源地址（网卡地址，不是回环）去连，只听回环会被拒绝；
 * 所以听全部地址、只放行本机来源（同一局域网的别人进来会被房主当成这位房客），再转到引擎的回环转发口。
 */
class LocalGamePort : public QTcpServer {
public:
    explicit LocalGamePort(QObject *parent = nullptr);
    ~LocalGamePort() override;

    /// port 上现在没人在听。回环和全部地址都要试：Windows 允许两个程序各占一个，回环上的连接会被抢走。
    static bool isFree(quint16 port);
    /// 在 port 上监听；已经在这个端口上就什么都不做。
    bool open(quint16 port, QString *problem = nullptr);
    /// 之后进来的连接转到 127.0.0.1:forwardPort。
    void setTarget(quint16 forwardPort) { m_target = forwardPort; }

protected:
    void incomingConnection(qintptr descriptor) override;

private:
    QThread m_thread;  ///< 游戏流量不经过界面线程
    GameRelay *m_relay;
    quint64 m_next = 0;
    quint16 m_target = 0;
};

}  // namespace Network
