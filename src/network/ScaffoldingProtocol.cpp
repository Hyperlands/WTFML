/**
 * @file ScaffoldingProtocol.cpp
 * @brief Scaffolding 信息协议的帧编解码、房主端与房客客户端。
 */

#include "ScaffoldingProtocol.hpp"

#include "GameRelay.hpp"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QHostAddress>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPointer>
#include <QSysInfo>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTimer>
#include <QUuid>

#include <algorithm>
#include <utility>

namespace Network {
namespace {

constexpr int kDialIntervalMs = 4000;  // 与陶瓦房客的重试间隔一致
constexpr int kHeartbeatMs = 5000;     // 协议规定的心跳间隔
constexpr int kFastHeartbeatMs = 2000; // WTFML 之间
constexpr int kLostMs = 12000;
constexpr int kNoAnswerMs = 5000;      // 握手阶段或已经联系不上时，连着却没应答就重拨；房主认人最多要 3 秒
constexpr int kIdleMs = 15000;         // 信息连接这么久没有请求就当对方已经不在
/// WTFML 房客这么久没有心跳，又从同一台机器连了进来，旧连接就算死了。只看 machine_id 不行：同一个
/// 启动器开两份时两边相同。
constexpr int kGhostMs = 3000;
constexpr int kPendingMs = 10000;      // 申请人断开这么久还没回来就当放弃
constexpr int kDismissMs = 3000;
constexpr int kLookupRetryMs = 300;
constexpr int kMaxLookups = 10;
constexpr char kVendor[] = "WTFML";
constexpr char kRoomType[] = "wtfml:room";

/// 房主端实现的协议，`c:protocols` 原样回给房客；房客也用同一份声明自己支持什么。
const QByteArray &supportedProtocols() {
    static const QByteArray list =
        QByteArrayLiteral("c:ping\0c:protocols\0c:server_port\0c:player_ping\0c:player_profiles_list\0wtfml:room");
    return list;
}

/// 对方给的名字会显示在界面上：去掉控制字符，限长。
QString cleanText(const QJsonValue &value) {
    QString text = value.toString().left(256);
    text.removeIf([](QChar ch) { return ch.category() == QChar::Other_Control; });
    return text.trimmed().left(64);
}

const QList<std::pair<GuestAccess, QString>> &accessKeys() {
    static const QList<std::pair<GuestAccess, QString>> keys{
        {GuestAccess::Member, QStringLiteral("member")},     {GuestAccess::Pending, QStringLiteral("pending")},
        {GuestAccess::Rejected, QStringLiteral("rejected")}, {GuestAccess::Full, QStringLiteral("full")},
        {GuestAccess::Kicked, QStringLiteral("kicked")},     {GuestAccess::Banned, QStringLiteral("banned")},
        {GuestAccess::Closed, QStringLiteral("closed")},     {GuestAccess::Reset, QStringLiteral("reset")},
    };
    return keys;
}

bool isFinal(GuestAccess access) { return access != GuestAccess::Member && access != GuestAccess::Pending; }

/// 中转口：只要描述符，不建 QTcpSocket。认完人再决定交给中转线程还是关掉，数据先留在系统缓冲区。
class GateServer final : public QTcpServer {
public:
    GateServer(QObject *parent, std::function<void(qintptr)> accept) : QTcpServer(parent), m_accept(std::move(accept)) {}

protected:
    void incomingConnection(qintptr descriptor) override { m_accept(descriptor); }

private:
    std::function<void(qintptr)> m_accept;
};

void discard(qintptr descriptor) {
    QTcpSocket socket;
    if (socket.setSocketDescriptor(descriptor)) socket.abort();
}

QByteArray bigEndian32(quint32 value) {
    QByteArray bytes(4, Qt::Uninitialized);
    bytes[0] = static_cast<char>((value >> 24) & 0xFF);
    bytes[1] = static_cast<char>((value >> 16) & 0xFF);
    bytes[2] = static_cast<char>((value >> 8) & 0xFF);
    bytes[3] = static_cast<char>(value & 0xFF);
    return bytes;
}

quint32 readBigEndian32(const QByteArray &bytes, int offset) {
    return (static_cast<quint32>(bytes.at(offset) & 0xFF) << 24) |
           (static_cast<quint32>(bytes.at(offset + 1) & 0xFF) << 16) |
           (static_cast<quint32>(bytes.at(offset + 2) & 0xFF) << 8) |
           static_cast<quint32>(bytes.at(offset + 3) & 0xFF);
}

}  // namespace

QByteArray ScaffoldingProtocol::encodeRequest(const QByteArray &type, const QByteArray &body) {
    if (type.size() > 255) return {};
    QByteArray frame;
    frame.append(static_cast<char>(type.size()));
    frame.append(type);
    frame.append(bigEndian32(static_cast<quint32>(body.size())));
    frame.append(body);
    return frame;
}

QByteArray ScaffoldingProtocol::encodeResponse(quint8 status, const QByteArray &body) {
    QByteArray frame;
    frame.append(static_cast<char>(status));
    frame.append(bigEndian32(static_cast<quint32>(body.size())));
    frame.append(body);
    return frame;
}

bool ScaffoldingProtocol::takeRequest(QByteArray &buffer, ScaffoldingRequest *request, QString *problem) {
    if (buffer.size() < 1) return false;
    const int typeLength = static_cast<quint8>(buffer.at(0));
    if (buffer.size() < 1 + typeLength + 4) return false;
    const quint32 bodyLength = readBigEndian32(buffer, 1 + typeLength);
    if (bodyLength > 64 * 1024) {
        if (problem) *problem = QCoreApplication::translate("Network", "请求体过大");
        buffer.clear();
        return false;
    }
    if (buffer.size() < 1 + typeLength + 4 + static_cast<int>(bodyLength)) return false;
    request->type = buffer.mid(1, typeLength);
    request->body = buffer.mid(1 + typeLength + 4, static_cast<int>(bodyLength));
    buffer.remove(0, 1 + typeLength + 4 + static_cast<int>(bodyLength));
    return true;
}

bool ScaffoldingProtocol::takeResponse(QByteArray &buffer, quint8 *status, QByteArray *body,
                                       QString *problem) {
    if (buffer.size() < 5) return false;
    const quint32 bodyLength = readBigEndian32(buffer, 1);
    if (bodyLength > 64 * 1024) {
        if (problem) *problem = QCoreApplication::translate("Network", "响应体过大");
        buffer.clear();
        return false;
    }
    if (buffer.size() < 5 + static_cast<int>(bodyLength)) return false;
    *status = static_cast<quint8>(buffer.at(0));
    *body = buffer.mid(5, static_cast<int>(bodyLength));
    buffer.remove(0, 5 + static_cast<int>(bodyLength));
    return true;
}

QByteArray ScaffoldingProtocol::encodeRoom(GuestAccess access, const SharedRoom &room) {
    QJsonObject json;
    for (const auto &[value, key] : accessKeys()) {
        if (value == access) json.insert(QStringLiteral("access"), key);
    }
    if (access == GuestAccess::Member) {
        json.insert(QStringLiteral("room"), room.roomName);
        json.insert(QStringLiteral("world"), room.worldName);
        json.insert(QStringLiteral("host"), room.hostName);
        json.insert(QStringLiteral("ready"), room.ready);
        if (room.players) {
            const auto &players = *room.players;
            json.insert(QStringLiteral("players"), QJsonObject{
                {QStringLiteral("online"), players.online}, {QStringLiteral("max"), players.maximum},
                {QStringLiteral("sample"), QJsonArray::fromStringList(players.names)}});
        }
        json.insert(QStringLiteral("game"), QJsonObject{{QStringLiteral("version"), room.game.mcVersion},
                                                        {QStringLiteral("loader"), room.game.loader},
                                                        {QStringLiteral("loader_version"), room.game.loaderVersion},
                                                        {QStringLiteral("instance"), room.game.instanceName}});
        QJsonArray members;
        for (auto it = room.members.cbegin(); it != room.members.cend(); ++it) {
            members.append(QJsonObject{{QStringLiteral("ip"), it.key()}, {QStringLiteral("name"), it.value()}});
        }
        json.insert(QStringLiteral("members"), members);
    }
    return QJsonDocument(json).toJson(QJsonDocument::Compact);
}

bool ScaffoldingProtocol::decodeRoom(const QByteArray &body, GuestAccess *access, SharedRoom *room) {
    const QJsonObject json = QJsonDocument::fromJson(body).object();
    const QString key = json.value(QStringLiteral("access")).toString();
    const auto found = std::find_if(accessKeys().cbegin(), accessKeys().cend(),
                                    [&key](const auto &item) { return item.second == key; });
    if (found == accessKeys().cend()) return false;
    *access = found->first;
    *room = {};
    room->complete = true;
    room->roomName = cleanText(json.value(QStringLiteral("room")));
    room->worldName = cleanText(json.value(QStringLiteral("world")));
    room->hostName = cleanText(json.value(QStringLiteral("host")));
    room->ready = json.value(QStringLiteral("ready")).toBool();
    const auto players = json.value(QStringLiteral("players"));
    if (*access == GuestAccess::Member && players.isObject()) {
        QStringList names;
        for (const auto &name : players[QStringLiteral("sample")].toArray()) {
            if (names.size() == 32) break;
            names.append(name.toString());
        }
        room->players = ServerPopulation::fromSample(
            room->ready ? players[QStringLiteral("online")].toInt(-1) : -1,
            players[QStringLiteral("max")].toInt(-1), names);
    }
    const QJsonObject game = json.value(QStringLiteral("game")).toObject();
    room->game.mcVersion = cleanText(game.value(QStringLiteral("version")));
    room->game.loader = cleanText(game.value(QStringLiteral("loader")));
    room->game.loaderVersion = cleanText(game.value(QStringLiteral("loader_version")));
    room->game.instanceName = cleanText(game.value(QStringLiteral("instance")));
    for (const QJsonValue &value : json.value(QStringLiteral("members")).toArray()) {
        const QHostAddress ip(value[QStringLiteral("ip")].toString());
        if (ip.protocol() != QAbstractSocket::IPv4Protocol) continue;
        room->members.insert(ip.toString(), cleanText(value[QStringLiteral("name")]));
    }
    return true;
}

QString ScaffoldingProtocol::localMachineId(const QString &roomScope) {
    static const QByteArray installation = [] {
        QByteArray seed = QSysInfo::machineUniqueId();
        // shortcut: 拿不到硬件标识时每次启动换一个，同一台机器重开启动器会被当成新成员；目前没见过取不到的机器。
        if (seed.isEmpty()) seed = QUuid::createUuid().toByteArray();
        seed += QCoreApplication::applicationDirPath().toUtf8();
        return QCryptographicHash::hash(QByteArrayLiteral("wtfml-scaffolding:") + seed,
                                        QCryptographicHash::Sha256);
    }();
    // 缺少房间身份时也不回退为全局标识。
    const QByteArray scope = roomScope.isEmpty() ? QUuid::createUuid().toRfc4122() : roomScope.toUtf8();
    return QString::fromLatin1(QCryptographicHash::hash(scope + installation, QCryptographicHash::Sha256).toHex());
}

// ---------------------------------------------------------------------------
// 房主端：连接与认人
// ---------------------------------------------------------------------------

ScaffoldingInfoServer::ScaffoldingInfoServer(QObject *parent) : QObject(parent) {
    m_info = new QTcpServer(this);
    connect(m_info, &QTcpServer::newConnection, this, &ScaffoldingInfoServer::onInfoConnection);
    m_gate = new GateServer(this, [this](qintptr descriptor) { onGateConnection(descriptor); });
    m_relay = new GameRelay;
    m_relay->moveToThread(&m_relayThread);
    connect(&m_relayThread, &QThread::finished, m_relay, &QObject::deleteLater);
    connect(m_relay, &GameRelay::closed, this, [this](quint64 id) { m_sessions.remove(id); });
    m_relayThread.start();
    m_housekeeping = new QTimer(this);
    m_housekeeping->setInterval(1000);
    connect(m_housekeeping, &QTimer::timeout, this, &ScaffoldingInfoServer::housekeeping);
}

ScaffoldingInfoServer::~ScaffoldingInfoServer() {
    stop();
    m_relayThread.quit();
    m_relayThread.wait();
}

bool ScaffoldingInfoServer::start(const QString &bindAddress, QString *problem) {
    const QHostAddress address(bindAddress);
    bool listening = false;
    for (int attempt = 0; attempt < 50 && !listening; ++attempt) {
        m_info->close();
        listening = m_info->listen(address, 0) && m_info->serverPort() < 65535 &&
                    m_gate->listen(address, m_info->serverPort() + 1);
    }
    if (!listening) {
        if (problem) {
            *problem = QCoreApplication::translate("Network", "联机信息接口无法监听：%1")
                           .arg(m_info->isListening() ? m_gate->errorString() : m_info->errorString());
        }
        m_info->close();
        return false;
    }
    m_profileSalt = QUuid::createUuid().toRfc4122();
    m_housekeeping->start();
    return true;
}

void ScaffoldingInfoServer::stop(GuestAccess farewell) {
    m_housekeeping->stop();
    m_info->close();
    m_gate->close();
    m_pending.clear();
    const QHash<quint64, Session> sessions = std::exchange(m_sessions, {});
    for (const Session &session : sessions) {
        if (session.game) {
            if (session.descriptor != -1) discard(session.descriptor);
            continue;
        }
        session.socket->disconnect(this);
        if (session.subscribed && !isFinal(session.access)) {
            session.socket->write(ScaffoldingProtocol::encodeResponse(
                ScaffoldingProtocol::kStatusPush, ScaffoldingProtocol::encodeRoom(farewell, {})));
            session.socket->flush();
        }
        dismiss(session.socket);
    }
    QMetaObject::invokeMethod(m_relay, &GameRelay::closeAll);
}

quint16 ScaffoldingInfoServer::infoPort() const { return m_info->serverPort(); }

quint16 ScaffoldingInfoServer::gatePort() const { return m_gate->serverPort(); }

void ScaffoldingInfoServer::onInfoConnection() {
    while (QTcpSocket *socket = m_info->nextPendingConnection()) {
        const quint64 id = ++m_sequence;
        Session session;
        session.socket = socket;
        session.lastSeen.start();
        m_sessions.insert(id, session);
        // 套接字默认归 QTcpServer，跟着它析构；改成归自己，寿命只由 drop / stop 决定。
        socket->setParent(this);
        connect(socket, &QTcpSocket::readyRead, this, [this, id] { processInfo(id); });
        connect(socket, &QTcpSocket::disconnected, this, [this, id] { drop(id); });
        identify(id);
    }
}

void ScaffoldingInfoServer::onGateConnection(qintptr descriptor) {
    const quint64 id = ++m_sequence;
    Session session;
    session.game = true;
    session.descriptor = descriptor;
    m_sessions.insert(id, session);
    identify(id);
}

void ScaffoldingInfoServer::identify(quint64 id) {
    const auto it = m_sessions.constFind(id);
    if (it == m_sessions.constEnd()) return;
    if (!m_lookup) {
        settle(id, {it->game ? QStringLiteral("127.0.0.1")
                             : QHostAddress(it->socket->peerAddress().toIPv4Address()).toString()});
        return;
    }
    const QPointer<ScaffoldingInfoServer> self(this);
    m_lookup(it->game ? gatePort() : infoPort(), [self, id](bool ok, const QStringList &sources) {
        if (self) self->resolve(id, ok ? sources : QStringList());
    });
}

void ScaffoldingInfoServer::resolve(quint64 id, const QStringList &sources) {
    const auto it = m_sessions.find(id);
    if (it == m_sessions.end()) return;
    QSet<QString> &claimed = m_claimed[it->game ? 1 : 0];
    // 已经从表里消失的不用再记。查询失败时给的是空表，不能因此忘掉认领过的。
    if (!sources.isEmpty()) claimed.intersect(QSet<QString>(sources.cbegin(), sources.cend()));
    QStringList remaining;  // 候选的虚拟 IP
    QString source;
    for (const QString &candidate : sources) {
        if (claimed.contains(candidate)) continue;
        const QString ip = candidate.section(QLatin1Char(':'), 0, 0);
        // 房客换网段之前建的连接记的是旧地址，不在节点表里，不能拿来认人。
        if (!m_present.isEmpty() && !m_present.contains(ip)) continue;
        if (!remaining.contains(ip)) remaining.append(ip);
        source = candidate;
    }
    if (remaining.size() == 1) {
        claimed.insert(source);
        settle(id, remaining);
        return;
    }
    const bool olderWaiting = std::any_of(m_sessions.keyBegin(), m_sessions.keyEnd(), [this, id, it](quint64 other) {
        return other < id && m_sessions.value(other).game == it->game && !m_sessions.value(other).identified;
    });
    // 几个人同时连进来分不清谁是谁：信息连接只留最早那条，其余断开，4 秒后各自重连。
    if (!it->game && remaining.size() > 1 && olderWaiting) {
        drop(id);
        return;
    }
    // 引擎的连接表可能晚一拍：过一会儿再查。
    if (++it->lookups < kMaxLookups) {
        QTimer::singleShot(kLookupRetryMs, this, [this, id] { identify(id); });
        return;
    }
    emit logLine(QStringLiteral("unidentified %1 connection; sources=[%2] nodes=[%3]")
                     .arg(it->game ? QStringLiteral("game") : QStringLiteral("info"), sources.join(QLatin1Char(' ')),
                          QStringList(m_present.cbegin(), m_present.cend()).join(QLatin1Char(' '))));
    // shortcut: 一直分不清的游戏连接，候选全是成员就放行；踢出其中一人会连带断开它，重进游戏即可。
    if (it->game && remaining.size() > 1) settle(id, remaining);
    else drop(id);
}

void ScaffoldingInfoServer::settle(quint64 id, const QStringList &ips) {
    Session &session = m_sessions[id];
    session.identified = true;
    if (ips.size() == 1) session.ip = ips.first();
    else session.candidates = ips;
    if (!session.game) {
        session.access = accessFor(session);
        // 先处理已经到的请求：第一条通常就带着名字，也可能因此认出是被拉黑的机器。
        processInfo(id);
        if (m_sessions.value(id).access == GuestAccess::Member) {
            broadcast();
            emit membersChanged();
        }
        return;
    }
    const QHash<QString, QString> current = members();
    const bool allowed =
        std::all_of(ips.cbegin(), ips.cend(), [&current](const QString &ip) { return current.contains(ip); });
    if (!allowed || m_serverPort == 0) {
        drop(id);
        return;
    }
    const qintptr descriptor = std::exchange(session.descriptor, -1);
    QMetaObject::invokeMethod(m_relay, [relay = m_relay, id, descriptor, port = m_serverPort] {
        relay->open(id, descriptor, port);
    });
}

void ScaffoldingInfoServer::dismiss(QTcpSocket *socket) {
    // 不能主动关：对方的请求可能正在路上，带着没读的数据关闭会变成 RST，把刚写的通知一起冲掉。
    // 收到通知的房客自己会断开；几秒没断再强制关。
    connect(socket, &QTcpSocket::readyRead, socket, [socket] { socket->readAll(); });
    connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
    QTimer::singleShot(kDismissMs, socket, [socket] { socket->abort(); });
    socket->readAll();
    if (socket->state() == QAbstractSocket::UnconnectedState) socket->deleteLater();
}

void ScaffoldingInfoServer::drop(quint64 id) {
    const auto it = m_sessions.find(id);
    if (it == m_sessions.end()) return;
    if (it->game) {
        if (it->descriptor != -1) {
            discard(it->descriptor);
            m_sessions.erase(it);
        } else {
            // 中转关完会发 closed，那时再移除。
            QMetaObject::invokeMethod(m_relay, [relay = m_relay, id] { relay->close(id); });
        }
        return;
    }
    const Session session = *it;
    m_sessions.erase(it);
    session.socket->disconnect(this);
    dismiss(session.socket);
    // 陶瓦收不到通知，靠断开知道；WTFML 房客按上面的方式告别。
    if (!session.wtfml) session.socket->disconnectFromHost();
    if (session.identified && session.access == GuestAccess::Member) {
        // 陶瓦房客断开后游戏连接也留不住：没有信息连接就不算成员。同一人的新连接已经进来时不动。
        if (!members().contains(session.ip)) dropGames(session.ip);
        broadcast();
        emit membersChanged();
    }
}

void ScaffoldingInfoServer::dropGames(const QString &ip) {
    const QHash<quint64, Session> sessions = m_sessions;
    for (auto it = sessions.cbegin(); it != sessions.cend(); ++it) {
        if (it->game && (it->ip == ip || it->candidates.contains(ip))) drop(it.key());
    }
}

bool ScaffoldingInfoServer::isGhostable(const Session &session) {
    return session.wtfml && !session.machineId.isEmpty() && session.lastSeen.elapsed() > kGhostMs;
}

void ScaffoldingInfoServer::housekeeping() {
    const QHash<quint64, Session> sessions = m_sessions;
    for (auto it = sessions.cbegin(); it != sessions.cend(); ++it) {
        if (it->game) continue;
        const bool replaced = isGhostable(*it) &&
                              std::any_of(sessions.keyValueBegin(), sessions.keyValueEnd(), [&it](const auto &other) {
                                  return other.first > it.key() && other.second.machineId == it->machineId;
                              });
        if (replaced || it->lastSeen.elapsed() > kIdleMs) drop(it.key());
    }
    for (qsizetype i = m_pending.size() - 1; i >= 0; --i) {
        Pending &pending = m_pending[i];
        const bool here = std::any_of(m_sessions.cbegin(), m_sessions.cend(), [&pending](const Session &session) {
            return !session.game && session.ip == pending.ip;
        });
        if (here) pending.lastSeen.start();
        if (pending.lastSeen.elapsed() <= kPendingMs) continue;
        emit joinRequestExpired(m_pending.takeAt(i).id);
    }
}

// ---------------------------------------------------------------------------
// 房主端：准入
// ---------------------------------------------------------------------------

QHash<QString, QString> ScaffoldingInfoServer::members() const {
    QHash<QString, QString> members;
    for (const Session &session : m_sessions) {
        if (session.game || !session.identified || session.access != GuestAccess::Member) continue;
        if (!session.name.isEmpty() || !members.contains(session.ip)) members.insert(session.ip, session.name);
    }
    return members;
}

GuestAccess ScaffoldingInfoServer::accessFor(const Session &session) const {
    if (m_banned.contains(session.ip) || m_bannedMachines.contains(session.machineId)) return GuestAccess::Banned;
    if (m_kicked.contains(session.ip) || m_kickedNodes.contains(m_nodes.value(session.ip))) return GuestAccess::Kicked;
    if (m_rejected.contains(session.ip)) return GuestAccess::Rejected;
    QHash<QString, QString> current = members();
    if (current.contains(session.ip)) return GuestAccess::Member;
    // 崩溃后换了虚拟 IP 重连的人，不能被自己还没清掉的旧连接占住名额。
    for (const Session &other : m_sessions) {
        if (isGhostable(other) && other.machineId == session.machineId) current.remove(other.ip);
    }
    if (m_maxGuests > 0 && current.size() >= m_maxGuests) return GuestAccess::Full;
    if (m_requireApproval && !m_approved.contains(session.ip) && !m_approvedMachines.contains(session.machineId)) {
        return GuestAccess::Pending;
    }
    return GuestAccess::Member;
}

void ScaffoldingInfoServer::setAccess(quint64 id, GuestAccess access) {
    Session &session = m_sessions[id];
    const GuestAccess previous = std::exchange(session.access, access);
    if (previous == access) return;
    if (session.subscribed) respond(session, ScaffoldingProtocol::kStatusPush, roomBody(session));
    const QString ip = session.ip;
    const bool leaving = isFinal(access) && (session.subscribed || !session.wtfml);
    if (leaving) drop(id);
    if (previous == GuestAccess::Member) dropGames(ip);
    broadcast();
    emit membersChanged();
}

void ScaffoldingInfoServer::reevaluate(const QString &ip) {
    const QList<quint64> ids = m_sessions.keys();
    for (const quint64 id : ids) {
        const auto it = m_sessions.constFind(id);
        if (it == m_sessions.constEnd() || it->game || !it->identified || it->ip != ip) continue;
        // 已是成员的不重新判：满员、审批只管进门。
        Session probe = *it;
        if (probe.access == GuestAccess::Member && !m_banned.contains(ip) && !m_kicked.contains(ip)) continue;
        setAccess(id, accessFor(probe));
    }
}

void ScaffoldingInfoServer::requestApproval(const QString &ip, const QString &name) {
    for (Pending &pending : m_pending) {
        if (pending.ip != ip) continue;
        pending.lastSeen.start();
        return;
    }
    Pending pending;
    pending.id = QStringLiteral("req-%1").arg(++m_sequence);
    pending.ip = ip;
    pending.lastSeen.start();
    m_pending.append(pending);
    emit joinRequestReceived(pending.id, name);
}

QString ScaffoldingInfoServer::takePending(const QString &requestId) {
    for (qsizetype i = 0; i < m_pending.size(); ++i) {
        if (m_pending.at(i).id == requestId) return m_pending.takeAt(i).ip;
    }
    return {};
}

void ScaffoldingInfoServer::approve(const QString &requestId) {
    const QString ip = takePending(requestId);
    if (ip.isEmpty()) return;
    m_approved.insert(ip);
    for (const Session &session : std::as_const(m_sessions)) {
        if (!session.game && session.ip == ip && !session.machineId.isEmpty()) {
            m_approvedMachines.insert(session.machineId);
        }
    }
    reevaluate(ip);
}

void ScaffoldingInfoServer::reject(const QString &requestId) {
    const QString ip = takePending(requestId);
    if (ip.isEmpty()) return;
    m_rejected.insert(ip);
    reevaluate(ip);
}

void ScaffoldingInfoServer::kick(const QString &virtualIp) {
    m_kicked.insert(virtualIp);
    // 房主引擎重启后，房客会短暂退回引擎默认网段，再换回原来的地址：只记地址的话，换回去就又放行了。
    if (const QString node = m_nodes.value(virtualIp); !node.isEmpty()) m_kickedNodes.insert(node);
    m_approved.remove(virtualIp);
    for (const Session &session : std::as_const(m_sessions)) {
        if (!session.game && session.ip == virtualIp) m_approvedMachines.remove(session.machineId);
    }
    reevaluate(virtualIp);
    dropGames(virtualIp);
}

void ScaffoldingInfoServer::ban(const QString &virtualIp) {
    m_banned.insert(virtualIp);
    m_approved.remove(virtualIp);
    for (const Session &session : std::as_const(m_sessions)) {
        if (!session.game && session.ip == virtualIp && !session.machineId.isEmpty()) {
            m_bannedMachines.insert(session.machineId);
            m_approvedMachines.remove(session.machineId);
        }
    }
    reevaluate(virtualIp);
    dropGames(virtualIp);
}

void ScaffoldingInfoServer::noteNodes(const QHash<QString, QString> &nodes) {
    m_present = QSet<QString>(nodes.keyBegin(), nodes.keyEnd());
    for (auto it = nodes.cbegin(); it != nodes.cend(); ++it) {
        QString &known = m_nodes[it.key()];
        if (known == it.value()) continue;
        const bool reused = !known.isEmpty();
        known = it.value();
        if (!reused) continue;
        for (QSet<QString> *set : {&m_approved, &m_rejected, &m_kicked, &m_banned}) set->remove(it.key());
    }
}

// ---------------------------------------------------------------------------
// 房主端：请求与推送
// ---------------------------------------------------------------------------

void ScaffoldingInfoServer::setServerPort(quint16 port) {
    m_serverPort = port;
    const bool ready = port != 0;
    if (std::exchange(m_room.ready, ready) != ready) broadcast();
}

void ScaffoldingInfoServer::setRoom(const SharedRoom &room) {
    m_room = room;
    m_room.ready = m_serverPort != 0;
    broadcast();
}

QByteArray ScaffoldingInfoServer::roomBody(const Session &session) const {
    SharedRoom room = m_room;
    room.members = members();
    return ScaffoldingProtocol::encodeRoom(session.access, room);
}

void ScaffoldingInfoServer::broadcast() {
    for (const Session &session : std::as_const(m_sessions)) {
        if (session.subscribed && session.access == GuestAccess::Member) {
            respond(session, ScaffoldingProtocol::kStatusPush, roomBody(session));
        }
    }
}

void ScaffoldingInfoServer::respond(const Session &session, quint8 status, const QByteArray &body) {
    session.socket->write(ScaffoldingProtocol::encodeResponse(status, body));
}

void ScaffoldingInfoServer::processInfo(quint64 id) {
    // 认完人再读；数据先留在套接字里。处理一条请求可能把这条连接断开，所以每次重新查表。
    while (true) {
        const auto it = m_sessions.find(id);
        if (it == m_sessions.end() || !it->identified) return;
        it->buffer.append(it->socket->readAll());
        ScaffoldingRequest request;
        QString problem;
        if (!ScaffoldingProtocol::takeRequest(it->buffer, &request, &problem)) {
            if (!problem.isEmpty()) drop(id);
            return;
        }
        it->lastSeen.start();
        handleRequest(id, request);
    }
}

void ScaffoldingInfoServer::handleRequest(quint64 id, const ScaffoldingRequest &request) {
    const auto it = m_sessions.find(id);
    if (request.type == QByteArrayLiteral("c:player_ping")) {
        const QJsonObject json = QJsonDocument::fromJson(request.body).object();
        const QString name = cleanText(json.value(QStringLiteral("name")));
        const QString machineId = json.value(QStringLiteral("machine_id")).toString().left(128);
        const bool renamed = std::exchange(it->name, name) != name;
        const bool introduced = std::exchange(it->machineId, machineId) != machineId;
        it->vendor = cleanText(json.value(QStringLiteral("vendor")));
        it->wtfml = it->vendor == QLatin1String(kVendor);
        // 知道是哪台机器之后再判一次：换了虚拟 IP 的拉黑者、批准过的人断线重来，都靠它认。
        if (introduced) {
            const bool banned = m_bannedMachines.contains(machineId);
            if (it->access != GuestAccess::Member) {
                const GuestAccess access = accessFor(*it);
                if (access != it->access) setAccess(id, access);
            } else if (banned) {
                setAccess(id, GuestAccess::Banned);
            }
            if (!m_sessions.contains(id)) return;
        }
        if (renamed && m_sessions.value(id).access == GuestAccess::Member) {
            broadcast();
            emit membersChanged();
        }
    }
    const auto now = m_sessions.constFind(id);
    if (now == m_sessions.constEnd()) return;
    const Session session = *now;
    const bool member = session.access == GuestAccess::Member;
    if (session.access == GuestAccess::Pending) requestApproval(session.ip, session.name);
    if (!member && !session.wtfml) {
        drop(id);
        return;
    }

    if (request.type == QByteArrayLiteral("c:ping")) {
        respond(session, ScaffoldingProtocol::kStatusOk, request.body);
    } else if (request.type == QByteArrayLiteral("c:protocols")) {
        respond(session, ScaffoldingProtocol::kStatusOk, supportedProtocols());
    } else if (request.type == QByteArrayLiteral("c:player_ping")) {
        respond(session, ScaffoldingProtocol::kStatusOk, {});
    } else if (request.type == QByteArrayLiteral("c:server_port")) {
        if (!member || m_serverPort == 0) {
            respond(session, ScaffoldingProtocol::kStatusServerNotReady, {});
            return;
        }
        const quint16 port = gatePort();
        QByteArray body(2, Qt::Uninitialized);
        body[0] = static_cast<char>((port >> 8) & 0xFF);
        body[1] = static_cast<char>(port & 0xFF);
        respond(session, ScaffoldingProtocol::kStatusOk, body);
    } else if (request.type == QByteArrayLiteral("c:player_profiles_list")) {
        const auto profile = [this](const QString &name, const QString &machineId, const QString &vendor,
                                    const QString &kind) {
            // 兼容客户端可能仍提供跨房间固定值。只在内部准入表使用它，向成员另发房间别名。
            const QByteArray scoped = QCryptographicHash::hash(
                kind.toUtf8() + machineId.toUtf8() + m_profileSalt, QCryptographicHash::Sha256).toHex();
            return QJsonObject{{QStringLiteral("name"), name},
                               {QStringLiteral("machine_id"), QString::fromLatin1(scoped)},
                               {QStringLiteral("vendor"), vendor},
                               {QStringLiteral("kind"), kind}};
        };
        QJsonArray players;
        if (member) {
            players.append(profile(m_room.hostName, QString(), QLatin1String(kVendor),
                                   QStringLiteral("HOST")));
            QSet<QString> listed;  // 协议要求按 machine_id 去重
            for (const Session &other : std::as_const(m_sessions)) {
                if (other.game || other.access != GuestAccess::Member || other.machineId.isEmpty() ||
                    listed.contains(other.machineId)) {
                    continue;
                }
                listed.insert(other.machineId);
                players.append(profile(other.name, other.machineId, other.vendor, QStringLiteral("GUEST")));
            }
        }
        respond(session, ScaffoldingProtocol::kStatusOk, QJsonDocument(players).toJson(QJsonDocument::Compact));
    } else if (request.type == QByteArrayLiteral("wtfml:room")) {
        m_sessions[id].subscribed = true;
        respond(session, ScaffoldingProtocol::kStatusOk, roomBody(session));
        if (isFinal(session.access)) drop(id);
    } else {
        respond(session, 255, QByteArrayLiteral("unknown request type"));
    }
}

// ---------------------------------------------------------------------------
// 房客端
// ---------------------------------------------------------------------------

ScaffoldingInfoClient::ScaffoldingInfoClient(QObject *parent) : QObject(parent) {
    m_timer = new QTimer(this);
    m_timer->setInterval(1000);
    connect(m_timer, &QTimer::timeout, this, &ScaffoldingInfoClient::tick);
}

ScaffoldingInfoClient::~ScaffoldingInfoClient() { stop(); }

void ScaffoldingInfoClient::connectTo(const QString &host, quint16 port, const QString &playerName,
                                      const QString &machineId) {
    stop();
    m_host = host;
    m_port = port;
    m_playerName = playerName;
    m_machineId = machineId;
    m_known = false;
    m_lost = false;
    m_socket = new QTcpSocket(this);
    connect(m_socket, &QTcpSocket::connected, this, &ScaffoldingInfoClient::onConnected);
    connect(m_socket, &QTcpSocket::readyRead, this, &ScaffoldingInfoClient::onReadyRead);
    m_lastResponse.start();
    m_timer->start();
    redial();
}

void ScaffoldingInfoClient::retryNow() {
    if (m_socket != nullptr) redial();
}

void ScaffoldingInfoClient::stop() {
    m_timer->stop();
    if (m_socket == nullptr) return;
    m_socket->disconnect(this);
    m_socket->abort();
    m_socket->deleteLater();
    m_socket = nullptr;
}

void ScaffoldingInfoClient::redial() {
    m_buffer.clear();
    m_outstanding.clear();
    m_supportsRoom = false;
    m_granted = false;
    m_access = -1;
    m_serverPort = 0;
    m_lastDial.start();
    m_socket->abort();
    m_socket->connectToHost(m_host, m_port);
}

void ScaffoldingInfoClient::onConnected() {
    sendHeartbeat();
    sendRequest(QByteArrayLiteral("c:ping"), QByteArrayLiteral("wtfml"));
}

void ScaffoldingInfoClient::tick() {
    if (m_known && !m_lost && m_lastResponse.elapsed() > kLostMs) {
        m_lost = true;
        emit lost();
        if (m_socket == nullptr) return;
    }
    const bool connected = m_socket->state() == QAbstractSocket::ConnectedState;
    // 连接先通到本机引擎，房主不在时 TCP 也能连上却没有应答，所以连着也要看应答。
    const int patience = m_known && !m_lost ? kLostMs : kNoAnswerMs;
    const bool silent = connected && m_lastDial.elapsed() > patience && m_lastResponse.elapsed() > patience;
    if (silent || (!connected && m_lastDial.elapsed() >= kDialIntervalMs)) {
        redial();
        return;
    }
    if (!connected) return;
    if (m_lastHeartbeat.elapsed() >= (m_supportsRoom ? kFastHeartbeatMs : kHeartbeatMs)) {
        sendHeartbeat();
        if (m_granted && !m_supportsRoom) {
            // 陶瓦房主不会推送：跟着心跳问房主名和端口。
            sendRequest(QByteArrayLiteral("c:player_profiles_list"));
            sendRequest(QByteArrayLiteral("c:server_port"));
        }
    }
    // 房主还没打开世界（状态 32）：接着问。
    if (m_granted && m_serverPort == 0 && !m_outstanding.contains(QByteArrayLiteral("c:server_port"))) {
        sendRequest(QByteArrayLiteral("c:server_port"));
    }
}

void ScaffoldingInfoClient::sendRequest(const QByteArray &type, const QByteArray &body) {
    if (m_socket == nullptr || m_socket->state() != QAbstractSocket::ConnectedState) return;
    m_outstanding.append(type);
    m_socket->write(ScaffoldingProtocol::encodeRequest(type, body));
}

void ScaffoldingInfoClient::sendHeartbeat() {
    m_lastHeartbeat.start();
    const QJsonObject ping{{QStringLiteral("name"), m_playerName},
                           {QStringLiteral("machine_id"), m_machineId},
                           {QStringLiteral("vendor"), QLatin1String(kVendor)}};
    sendRequest(QByteArrayLiteral("c:player_ping"), QJsonDocument(ping).toJson(QJsonDocument::Compact));
}

void ScaffoldingInfoClient::onReadyRead() {
    m_buffer.append(m_socket->readAll());
    quint8 status = 0;
    QByteArray body;
    QString problem;
    // 处理应答时上层可能调 stop()，所以每轮都看套接字还在不在。
    while (m_socket != nullptr && ScaffoldingProtocol::takeResponse(m_buffer, &status, &body, &problem)) {
        m_lastResponse.start();
        m_lost = false;
        if (status == ScaffoldingProtocol::kStatusPush) {
            handleRoom(body);
        } else if (!m_outstanding.isEmpty()) {
            handleResponse(m_outstanding.takeFirst(), status, body);
        }
    }
    if (m_socket != nullptr && !problem.isEmpty()) m_socket->abort();
}

void ScaffoldingInfoClient::handleResponse(const QByteArray &type, quint8 status, const QByteArray &body) {
    if (type == QByteArrayLiteral("c:ping")) {
        sendRequest(QByteArrayLiteral("c:protocols"), supportedProtocols());
    } else if (type == QByteArrayLiteral("c:protocols")) {
        m_supportsRoom = body.split('\0').contains(QByteArray(kRoomType));
        if (m_supportsRoom) {
            sendRequest(QByteArray(kRoomType));
            return;
        }
        grant();
        if (m_socket != nullptr) sendRequest(QByteArrayLiteral("c:player_profiles_list"));
    } else if (type == QByteArray(kRoomType)) {
        handleRoom(body);
    } else if (type == QByteArrayLiteral("c:server_port")) {
        if (status != ScaffoldingProtocol::kStatusOk || body.size() != 2) return;
        const auto port = static_cast<quint16>((static_cast<quint8>(body.at(0)) << 8) | static_cast<quint8>(body.at(1)));
        if (port != 0 && std::exchange(m_serverPort, port) != port) emit serverPortResolved(port);
    } else if (type == QByteArrayLiteral("c:player_profiles_list")) {
        for (const QJsonValue &player : QJsonDocument::fromJson(body).array()) {
            if (player[QStringLiteral("kind")].toString() != QStringLiteral("HOST")) continue;
            SharedRoom room;
            room.hostName = cleanText(player[QStringLiteral("name")]);
            room.ready = true;
            emit roomReceived(room);
            break;
        }
    }
}

void ScaffoldingInfoClient::handleRoom(const QByteArray &body) {
    GuestAccess access = GuestAccess::Pending;
    SharedRoom room;
    if (!ScaffoldingProtocol::decodeRoom(body, &access, &room)) return;
    if (access == GuestAccess::Member) {
        if (!m_granted) grant();
        if (m_socket != nullptr) emit roomReceived(room);
        return;
    }
    m_known = true;
    m_granted = false;
    if (std::exchange(m_access, static_cast<int>(access)) == static_cast<int>(access)) return;
    if (isFinal(access)) stop();
    emit accessChanged(access);
}

void ScaffoldingInfoClient::grant() {
    m_known = true;
    m_granted = true;
    m_access = static_cast<int>(GuestAccess::Member);
    emit accessChanged(GuestAccess::Member);
    sendRequest(QByteArrayLiteral("c:server_port"));
}

}  // namespace Network
