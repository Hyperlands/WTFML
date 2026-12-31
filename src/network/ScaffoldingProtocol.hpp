/**
 * @file ScaffoldingProtocol.hpp
 * @brief Scaffolding 联机信息协议：帧格式、房主端（联机中心）与房客客户端。
 *
 * 协议来自 Scaffolding-MC：TCP 之上，请求 = u8 类型长度 + 类型 + u32 请求体长度（大端）
 * + 请求体；响应 = u8 状态 + u32 响应体长度（大端）+ 响应体。标准协议命名空间为 `c:`。
 *
 * WTFML 扩展 `wtfml:room`：房客在 `c:protocols` 里看到房主支持它才会请求，请求一次就订阅。
 * 应答是 JSON（见 encodeRoom），之后内容一变房主就主动发一帧状态为 kStatusPush 的响应，
 * 正文格式相同。陶瓦不认识它，也就收不到推送。
 *
 * 认人：无网卡模式下房客的连接经 EasyTier 转进房主本机，本机服务看到的来源都是 127.0.0.1。
 * 房主端每收到一条连接，就向引擎要一次「此刻连到这个端口的虚拟来源」（SourceLookup），
 * 去掉已经认领过的，剩下的就是这条连接的来源。审批、踢出、拉黑、人数上限都按虚拟 IP 执行。
 *
 * 游戏端口：`c:server_port` 返回的是房主端自己的游戏中转口，只放行已经是成员的虚拟 IP，再转给
 * 本机真实的游戏端口。引擎白名单只开放信息口和中转口；房主换世界时中转口不变，房客不用重连房间。
 *
 * 没被接纳的人：陶瓦房客在 `c:ping` 拿到错误状态会直接崩溃，所以一律断开（它每 4 秒重试）。
 * WTFML 房客第一条请求是带 vendor 的 `c:player_ping`，认得出来，连接留着，用 `wtfml:room` 告诉它
 * 是在等批准、被拒绝、已满员还是被拉黑；这期间拿不到游戏端口和房间内容。
 */
#pragma once

#include "MultiplayerSession.hpp"

#include <QByteArray>
#include <QElapsedTimer>
#include <QHash>
#include <QList>
#include <QObject>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QThread>

#include <functional>
#include <optional>

class QTcpServer;
class QTcpSocket;
class QTimer;

namespace Network {

class GameRelay;

struct ScaffoldingRequest {
    QByteArray type;
    QByteArray body;
};

/// 房主对一个来访者的态度。除 Member 与 Pending 外都是终态：告诉对方后就断开。
enum class GuestAccess {
    Member,
    Pending,   ///< 等房主批准
    Rejected,
    Full,
    Kicked,
    Banned,
    Closed,    ///< 房主关闭了房间
    Reset,     ///< 房主重置了邀请码
};

/// 房主带给房客的房间内容。
struct SharedRoom {
    QString roomName;
    QString worldName;
    QString hostName;
    GameInfo game;
    bool ready = false;  ///< 房主正在共享一个世界或端口
    bool complete = false;  ///< 房主支持 wtfml:room。false 时只有 hostName 可信
    QHash<QString, QString> members;  ///< 房客的虚拟 IP → 玩家名（可空），不含房主
    std::optional<ServerPopulation> players{};  ///< 只有共享本地服时才发送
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

    /// `wtfml:room` 的正文。不是 Member 时只写 access，不带房间内容。
    static QByteArray encodeRoom(GuestAccess access, const SharedRoom &room);
    /// 认不出 access 时返回 false。文字字段截到 64 个字符并去掉控制字符。
    static bool decodeRoom(const QByteArray &body, GuestAccess *access, SharedRoom *room);

    /// 同一安装在同一房间重连时保持不变，便于去重和沿用房主的准入决定。
    static QString localMachineId(const QString &roomScope);

    static constexpr quint8 kStatusOk = 0;
    static constexpr quint8 kStatusServerNotReady = 32;
    static constexpr quint8 kStatusPush = 64;  ///< WTFML 扩展：房主主动发的，不对应任何请求
};

/// 房主端（联机中心）：联机信息服务 + 游戏中转口。
class ScaffoldingInfoServer : public QObject {
    Q_OBJECT

public:
    /// 查「此刻连到本机 port 的连接各自的虚拟来源」，每条连接一项 `虚拟 IP:端口`，异步回调。
    using SourceLookup =
        std::function<void(quint16 port, std::function<void(bool ok, const QStringList &sources)> done)>;

    explicit ScaffoldingInfoServer(QObject *parent = nullptr);
    ~ScaffoldingInfoServer() override;

    /// 信息服务和游戏中转口都起在 bindAddress 上。信息口由系统分配，中转口固定是信息口 + 1：
    /// WTFML 房客据此在连接之前就把两条转发都建好（引擎每加一条转发，已有的连接都会断）。
    bool start(const QString &bindAddress, QString *problem = nullptr);
    /// 通知所有 WTFML 房客离开的原因（默认房间已关闭），然后停止服务。数据已交给系统发送，引擎要再
    /// 留一小会儿才送得到。
    void stop(GuestAccess farewell = GuestAccess::Closed);
    quint16 infoPort() const;
    quint16 gatePort() const;

    void setServerPort(quint16 port);  ///< 本机真实游戏端口；0 表示还没就绪
    /// 无网卡模式用引擎连接表认人；不设时按 socket 的来源地址（虚拟网卡模式与测试）。
    void setSourceLookup(SourceLookup lookup) { m_lookup = std::move(lookup); }
    /// 带给房客的内容；ready、members 由这里自己维护，传入的不看。
    void setRoom(const SharedRoom &room);
    /// 同时在房间里的房客上限（不含房主）；0 表示不限。
    void setMaxGuests(int count) { m_maxGuests = count; }
    void setRequireApproval(bool required) { m_requireApproval = required; }
    /// 引擎节点表（虚拟 IP → 节点 id）。地址换了主人时，前一个人的批准、拒绝、踢出和拉黑不能
    /// 落到新来的人头上。
    void noteNodes(const QHash<QString, QString> &nodes);

    void approve(const QString &requestId);
    void reject(const QString &requestId);
    /// 断开这个虚拟 IP 的所有连接。对方离开虚拟网再进来才算重新加入。
    void kick(const QString &virtualIp);
    /// 踢出，并在本房间关闭前拒绝再连：按 machine_id 认，换了虚拟 IP 也认得出。
    void ban(const QString &virtualIp);

    /// 当前成员：虚拟 IP → 玩家名（可空），不含房主。
    QHash<QString, QString> members() const;

signals:
    /// 有人申请加入。陶瓦房客通常拿不到名字。同一个人在处理或过期之前只发一次。
    void joinRequestReceived(const QString &requestId, const QString &displayName);
    /// 申请还没处理，对方就走了。
    void joinRequestExpired(const QString &requestId);
    void membersChanged();
    /// 诊断：没能认出来源的连接。
    void logLine(const QString &line);

private:
    /// 一条进来的连接：信息连接或中转口上的游戏连接。
    struct Session {
        bool game = false;
        bool identified = false;
        int lookups = 0;
        QString ip;              ///< 认不清是谁的游戏连接为空，见 candidates
        QStringList candidates;
        qintptr descriptor = -1; ///< 游戏连接：还没交给中转的描述符
        // 以下只用于信息连接
        QTcpSocket *socket = nullptr;
        GuestAccess access = GuestAccess::Pending;
        bool wtfml = false;
        bool subscribed = false;
        QByteArray buffer;
        QString name;
        QString machineId;
        QString vendor;
        QElapsedTimer lastSeen;
    };
    struct Pending {
        QString id;
        QString ip;
        QElapsedTimer lastSeen;
    };

    void onInfoConnection();
    void onGateConnection(qintptr descriptor);
    void identify(quint64 id);
    void resolve(quint64 id, const QStringList &sources);
    void settle(quint64 id, const QStringList &ips);
    void drop(quint64 id);
    static void dismiss(QTcpSocket *socket);
    /// 已经没有心跳，同一台机器有新连接时可以让位。
    static bool isGhostable(const Session &session);
    void dropGames(const QString &ip);
    void processInfo(quint64 id);
    void handleRequest(quint64 id, const ScaffoldingRequest &request);
    GuestAccess accessFor(const Session &session) const;
    void setAccess(quint64 id, GuestAccess access);
    void reevaluate(const QString &ip);
    void respond(const Session &session, quint8 status, const QByteArray &body);
    QByteArray roomBody(const Session &session) const;
    void broadcast();
    void requestApproval(const QString &ip, const QString &name);
    QString takePending(const QString &requestId);
    void housekeeping();

    QTcpServer *m_info = nullptr;
    QTcpServer *m_gate = nullptr;
    QThread m_relayThread;
    GameRelay *m_relay = nullptr;
    QTimer *m_housekeeping = nullptr;
    quint16 m_serverPort = 0;
    SourceLookup m_lookup;
    SharedRoom m_room;
    QByteArray m_profileSalt;  ///< 房间服务启动时生成，向成员展示的标识仅在此房间内一致。
    int m_maxGuests = 0;
    bool m_requireApproval = false;
    QHash<quint64, Session> m_sessions;
    quint64 m_sequence = 0;
    QList<Pending> m_pending;
    QHash<QString, QString> m_nodes;  ///< 虚拟 IP → 最近一次见到的引擎节点 id
    QSet<QString> m_present;          ///< 此刻在节点表里的虚拟 IP
    /// 认领过的来源，信息口与中转口各一份。连接断开后引擎的表里还会挂一阵，不能再拿来认人。
    QSet<QString> m_claimed[2];
    QSet<QString> m_approved, m_rejected, m_kicked, m_banned;  ///< 按虚拟 IP
    QSet<QString> m_kickedNodes;  ///< 被踢的引擎节点 id：同一次联网里换了虚拟 IP 也认得
    QSet<QString> m_approvedMachines, m_bannedMachines;        ///< 按 machine_id，虚拟 IP 会变
};

/// 房客端。连上后先发一次 `c:player_ping`，再走 `c:ping → c:protocols → wtfml:room → c:server_port`，
/// 之后每 5 秒一次心跳（房主是 WTFML 时 2 秒）。断了自动重连并重走一遍；要不要放弃由上层决定。
class ScaffoldingInfoClient : public QObject {
    Q_OBJECT

public:
    explicit ScaffoldingInfoClient(QObject *parent = nullptr);
    ~ScaffoldingInfoClient() override;

    void connectTo(const QString &host, quint16 port, const QString &playerName, const QString &machineId);
    /// 马上断开重连一次。
    void retryNow();
    void stop();

signals:
    /// 房主的态度；每次（重新）握手至少发一次，之后变化时再发。陶瓦房主应答了就是 Member。
    /// 收到 Rejected 及之后的终态，客户端已自行停止。
    void accessChanged(Network::GuestAccess access);
    /// 房间内容有更新。
    void roomReceived(const Network::SharedRoom &room);
    /// 每次（重新）握手拿到游戏端口都发一次；端口变了也发。
    void serverPortResolved(quint16 port);
    /// 握过手之后，房主超过 12 秒没有任何应答。恢复后重新走握手的那几个信号。
    void lost();

private:
    void tick();
    void redial();
    void onConnected();
    void onReadyRead();
    void handleResponse(const QByteArray &type, quint8 status, const QByteArray &body);
    void handleRoom(const QByteArray &body);
    void grant();
    void sendRequest(const QByteArray &type, const QByteArray &body = {});
    void sendHeartbeat();

    QTcpSocket *m_socket = nullptr;
    QTimer *m_timer = nullptr;
    QByteArray m_buffer;
    QList<QByteArray> m_outstanding;  ///< 已发出、还没收到应答的请求类型，应答按发送顺序回来
    QString m_host;
    quint16 m_port = 0;
    QString m_playerName;
    QString m_machineId;
    QElapsedTimer m_lastDial;
    QElapsedTimer m_lastHeartbeat;
    QElapsedTimer m_lastResponse;
    bool m_known = false;       ///< 曾经握过手
    bool m_lost = false;        ///< 已报过 lost
    bool m_supportsRoom = false;
    bool m_granted = false;     ///< 这条连接上已是成员
    int m_access = -1;          ///< 这条连接上最近一次的态度，-1 表示还不知道
    quint16 m_serverPort = 0;   ///< 这条连接上拿到的游戏端口
};

}  // namespace Network
