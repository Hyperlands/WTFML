/**
 * @file GameRelay.hpp
 * @brief 房主端的游戏中转：把已放行的房客连接和本机游戏端口对接。
 *
 * 跑在自己的线程里：界面线程偶尔会忙几百毫秒，游戏流量经过它的话所有房客都会跟着卡。
 * 除构造外，所有函数都在它所在的线程里调用（QMetaObject::invokeMethod）。
 */
#pragma once

#include <QHash>
#include <QObject>
#include <QPointer>

class QTcpSocket;

namespace Network {

class GameRelay : public QObject {
    Q_OBJECT

public:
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
};

}  // namespace Network
