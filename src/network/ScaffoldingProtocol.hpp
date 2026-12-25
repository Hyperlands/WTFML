/**
 * @file ScaffoldingProtocol.hpp
 * @brief Scaffolding 联机信息协议：帧格式、房主信息服务器与房客客户端。
 *
 * 协议来自 Scaffolding-MC：TCP 之上，请求 = u8 类型长度 + 类型 + u32 请求体长度（大端）
 * + 请求体；响应 = u8 状态 + u32 响应体长度（大端）+ 响应体。标准协议命名空间为 `c:`。
 *
 * 房主端负责：`c:ping` 回显、`c:protocols` 协商、`c:server_port` 给出 Minecraft 端口、
 * `c:player_ping` 心跳、`c:player_profiles_list` 成员表。房客端按同样顺序发起。
 *
 * 审批是 WTFML 的扩展：标准协议里没有审批，房主在「需房主批准」模式下对未批准的连接
 * 直接断开（陶瓦客户端会每 4 秒重试），批准后才开始正常响应。
 */
#pragma once

#include <QByteArray>
#include <QHash>
#include <QObject>
#include <QString>
#include <QStringList>

class QTcpServer;
class QTcpSocket;
class QTimer;

namespace Network {

struct ScaffoldingRequest {
    QByteArray type;
    QByteArray body;
};

class ScaffoldingProtocol {
public:
    /// 请求帧：u8 类型长度 + 类型 + u32 请求体长度 + 请求体。
    static QByteArray encodeRequest(const QByteArray &type, const QByteArray &body);
    /// 响应帧：u8 状态 + u32 响应体长度 + 响应体。
    static QByteArray encodeResponse(quint8 status, const QByteArray &body);

    /// 从缓冲区里取出一帧。true 表示取到了完整一帧并已从 buffer 头部移除。
    static bool takeRequest(QByteArray &buffer, ScaffoldingRequest *request, QString *problem = nullptr);
    static bool takeResponse(QByteArray &buffer, quint8 *status, QByteArray *body, QString *problem = nullptr);

    /// 本机的 machine_id：按硬件标识派生的稳定串（不直接暴露硬件标识），协议要求各端唯一。
    static QString localMachineId();

    static constexpr quint8 kStatusOk = 0;
    static constexpr quint8 kStatusServerNotReady = 32;
};

/// 房主端的信息服务器。
class ScaffoldingInfoServer : public QObject {
    Q_OBJECT

public:
    explicit ScaffoldingInfoServer(QObject *parent = nullptr);
    ~ScaffoldingInfoServer() override;

    /// 起在 host:port 上；port 传 0 表示由系统分配（测试用）。
    bool start(const QString &bindAddress, quint16 port, QString *problem = nullptr);
    void stop();
    bool isListening() const;
    quint16 listeningPort() const;

    void setServerPort(quint16 port);  ///< Minecraft 服务端端口；0 表示还没就绪
    quint16 serverPort() const { return m_serverPort; }

    /// 需房主批准：未批准的连接直接断开，并发出 joinRequestReceived。
    void setRequireApproval(bool required) { m_requireApproval = required; }
    bool requireApproval() const { return m_requireApproval; }

    void approve(const QString &requestId);
    void reject(const QString &requestId);
    void ban(const QString &peerAddress);
    void kick(const QString &peerAddress);

    QStringList approvedAddresses() const { return m_approved; }
    QStringList bannedAddresses() const { return m_banned; }

signals:
    void joinRequestReceived(const QString &requestId, const QString &virtualIp);
    void peerJoined(const QString &virtualIp, const QString &displayName);
    void peerLeft(const QString &virtualIp);

private slots:
    void onNewConnection();
    void onReadyRead();
    void onDisconnected();

private:
    struct Peer {
        QString name;
        QString machineId;
        quint16 kind = 0;  // 0 guest, 1 host
    };
    void handleRequest(QTcpSocket *socket, const ScaffoldingRequest &request);
    void writeResponse(QTcpSocket *socket, quint8 status, const QByteArray &body);

    QTcpServer *m_server = nullptr;
    quint16 m_serverPort = 0;
    bool m_requireApproval = false;
    QStringList m_approved;
    QStringList m_banned;
    QHash<QTcpSocket *, QByteArray> m_buffers;
    QHash<QTcpSocket *, Peer> m_peers;
    QHash<QString, QString> m_pending;  // requestId → peer address
    quint64 m_requestSeq = 0;
};

/// 房客端：按标准流程 ping → protocols → server_port → 心跳。
class ScaffoldingInfoClient : public QObject {
    Q_OBJECT

public:
    explicit ScaffoldingInfoClient(QObject *parent = nullptr);
    ~ScaffoldingInfoClient() override;

    bool connectTo(const QString &host, quint16 port, const QString &playerName,
                   const QString &machineId, QString *problem = nullptr);
    void stop();
    bool isConnected() const;

signals:
    void serverPortResolved(quint16 port);
    void connected();
    /// 房主第一次有应答。经本机转发连接时 TCP 总能连上，以这个为准判断房主可达。
    void handshaken();
    void rejected(const QString &detail);
    void failed(const QString &code, const QString &detail);

private slots:
    void onConnected();
    void onReadyRead();
    void onError();
    void pingTick();

private:
    void sendRequest(const QByteArray &type, const QByteArray &body);

    QTcpSocket *m_socket = nullptr;
    QTimer *m_retryTimer = nullptr;
    QTimer *m_heartbeatTimer = nullptr;
    QByteArray m_buffer;
    QString m_host;
    quint16 m_port = 0;
    QString m_playerName;
    QString m_machineId;
    int m_pingAttempts = 0;
    bool m_serverPortGot = false;
    int m_phase = 0;
};

}  // namespace Network
