/**
 * @file GameBridge.cpp
 * @brief 游戏内提问的通信服务：按行收发 JSON、令牌握手、查询回包与超时（见 .hpp）。
 */

#include "GameBridge.hpp"

#include <QCoreApplication>
#include <QHostAddress>
#include <QJsonDocument>
#include <QJsonValue>
#include <QRandomGenerator>
#include <QStringList>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTimer>

#include <utility>

namespace {

/// 32 字节的令牌（十六进制 64 个字符）。`QRandomGenerator::system()` 是生成器里唯一
/// 密码学强度的那一个：`generate()` 每调一次给 4 字节，调 8 次正好 32 字节。
QByteArray newToken() {
    QByteArray raw(32, Qt::Uninitialized);
    for (int block = 0; block < 8; ++block) {
        const quint32 value = QRandomGenerator::system()->generate();
        for (int byte = 0; byte < 4; ++byte) {
            raw[block * 4 + byte] = static_cast<char>((value >> (8 * byte)) & 0xFFu);
        }
    }
    return raw.toHex();
}

/// 令牌比对的写法：逐字节扫完再下结论，不在第一个不等的字节上提前返回。
bool sameToken(const QByteArray &left, const QByteArray &right) {
    if (left.size() != right.size()) return false;
    unsigned char diff = 0;
    for (int i = 0; i < left.size(); ++i) {
        diff |= static_cast<unsigned char>(left.at(i) ^ right.at(i));
    }
    return diff == 0;
}

/// 只认 `next` / `prev` 两个动作；别的值忽略（通信约定 v1）。
bool isKnownAction(const QString &action) {
    return action == QLatin1String("next") || action == QLatin1String("prev");
}

}  // namespace

GameBridge::GameBridge(QObject *parent) : QObject(parent) {
    m_server = new QTcpServer(this);
    m_server->setMaxPendingConnections(8);
    connect(m_server, &QTcpServer::newConnection, this, [this] { onNewConnection(); });
    // 监听在构造时就起来：端口由系统挑，早起着不影响任何事；`beginLaunch()` 只管把端口与
    // 这一趟的令牌交出去。
    ensureListening();
}

GameBridge::~GameBridge() {
    // 连接与会话都在子对象里（QTcpSocket / QTimer），析构时由 Qt 收掉；这里只把待办的回调
    // 断干净 —— 模型那边已经不等这一发的答复了。
    for (auto it = m_queries.begin(); it != m_queries.end(); ++it) {
        if (it.value().timer != nullptr) it.value().timer->stop();
    }
    m_queries.clear();
}

QString GameBridge::sessionKey(int launcherSessionId) {
    return QString::number(launcherSessionId);
}

bool GameBridge::ensureListening() {
    if (m_server->isListening()) return true;
    // 只监听回环：这一层是给本机游戏进程用的，不该出现在别的网卡上。
    if (m_server->listen(QHostAddress::LocalHost, 0)) return true;
    qWarning() << "game bridge: cannot listen on loopback:" << m_server->errorString();
    return false;
}

quint16 GameBridge::port() const { return m_server != nullptr && m_server->isListening()
                                              ? m_server->serverPort() : 0; }

GameBridge::LaunchEnvironment GameBridge::beginLaunch() {
    LaunchEnvironment environment;
    if (!ensureListening()) return environment;
    // 上一次还没绑上的令牌先作废：一次只留一发待绑定。
    if (m_pendingSlot >= 0 && m_pendingSlot < m_slots.size()) {
        dropConnection(m_slots.at(m_pendingSlot).socket);
        m_slots.removeAt(m_pendingSlot);
        m_pendingSlot = -1;
        // 连接里记的是令牌，不是下标：删掉一项不影响别的连接。
    }
    Slot slot;
    slot.token = newToken();
    m_slots.append(slot);
    m_pendingSlot = int(m_slots.size()) - 1;
    environment.insert(QString::fromLatin1(kPortVariable), QString::number(port()));
    environment.insert(QString::fromLatin1(kTokenVariable), QString::fromLatin1(slot.token));
    return environment;
}

void GameBridge::bindSession(const QString &sessionId) {
    if (sessionId.isEmpty()) {
        cancelLaunch();
        return;
    }
    if (m_pendingSlot < 0 || m_pendingSlot >= m_slots.size()) return;
    m_slots[m_pendingSlot].sessionId = sessionId;
    const int slotIndex = m_pendingSlot;
    m_pendingSlot = -1;
    // 模组可能抢在绑定之前就握上了手（理论上不会，游戏还没起来）。
    if (m_slots.at(slotIndex).socket != nullptr) announceConnection(slotIndex);
}

void GameBridge::cancelLaunch() {
    if (m_pendingSlot < 0 || m_pendingSlot >= m_slots.size()) return;
    dropConnection(m_slots.at(m_pendingSlot).socket);
    m_slots.removeAt(m_pendingSlot);
    m_pendingSlot = -1;
}

bool GameBridge::restoreSession(const QString &sessionId, const QMap<QString, QString> &environment) {
    if (sessionId.isEmpty()) return false;
    // 同一个会话恢复两遍：不加第二个槽位（重复调用是无害的空操作）。
    if (slotForSession(sessionId) >= 0) return false;
    const QString portText = environment.value(QString::fromLatin1(kPortVariable)).trimmed();
    const QString tokenText = environment.value(QString::fromLatin1(kTokenVariable)).trimmed();
    bool portOk = false;
    // NOTE: 不要叫 `port` —— 那会盖住成员函数 `port()`，而下面要拿它比"现在听的是哪个端口"。
    const uint recordedPort = portText.toUInt(&portOk);
    const QByteArray token = tokenText.toLatin1();
    // 表里缺项、端口不在 1..65535、令牌空或长到不像一条令牌：当这一局没有可恢复的桥。
    // NOTE: 日志里**不许出现** portText / tokenText 以外的环境内容，值一律不打。
    if (!portOk || recordedPort == 0 || recordedPort > 65535 || token.isEmpty() || token.size() > 256) {
        qWarning() << "game bridge: cannot restore session" << sessionId << "(no usable port/token)";
        return false;
    }
    const quint16 wanted = quint16(recordedPort);
    if (port() != wanted) {
        // 端口对不上：只有「一个槽位都没有」时才换端口。接回来之后新启动的游戏也用这一个端口，
        // 所以一次只监听一个端口，不为接回来的那几份再开监听。
        if (!m_slots.isEmpty()) {
            qWarning() << "game bridge: cannot restore session" << sessionId
                       << "(another session is using this bridge)";
            return false;
        }
        m_server->close();
        // 与 ensureListening() 同一条边界：只听本机回环。
        if (!m_server->listen(QHostAddress::LocalHost, wanted)) {
            qWarning() << "game bridge: cannot listen on the restored port" << wanted
                       << m_server->errorString();
            // 退回去听随机端口：这一局提问不通（与恢复之前一样），新启动的游戏照常。
            ensureListening();
            return false;
        }
    }
    // 已绑定的槽位：模组拿着这一趟的令牌重连上来就能握手，`connected` 在 `handleHello()` 里发。
    Slot slot;
    slot.sessionId = sessionId;
    slot.token = token;
    m_slots.append(slot);
    return true;
}

void GameBridge::endSession(const QString &sessionId) {
    const int index = slotForSession(sessionId);
    if (index < 0) return;
    dropConnection(m_slots.at(index).socket);
    m_slots.removeAt(index);
    // 删掉的那一项排在待绑定的那个前面时，下标跟着前移一位（否则 `bindSession()` 会指错项）。
    if (m_pendingSlot > index) --m_pendingSlot;
    failQueries(sessionId, QCoreApplication::translate("GameBridge", "游戏已经退出。"));
    refreshActiveSession();
}

bool GameBridge::hasSession(const QString &sessionId) const { return slotForSession(sessionId) >= 0; }

bool GameBridge::isConnected(const QString &sessionId) const {
    const int index = slotForSession(sessionId);
    return index >= 0 && m_slots.at(index).socket != nullptr;
}

QJsonObject GameBridge::keys(const QString &sessionId) const {
    return isConnected(sessionId) ? m_slots.at(slotForSession(sessionId)).keys : QJsonObject();
}

QString GameBridge::activeSessionId() const { return m_activeSessionId; }

void GameBridge::activate(const QString &sessionId) {
    if (isConnected(sessionId)) m_activeSessionId = sessionId;
}

bool GameBridge::query(const QString &sessionId, const QString &name, const QJsonObject &args,
                       QueryCompletion done, QString *problem) {
    const int index = slotForSession(sessionId);
    if (index < 0 || m_slots.at(index).socket == nullptr) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("GameBridge", "游戏未连接。");
        }
        return false;
    }
    const int id = m_nextQueryId++;
    QJsonObject request{{QStringLiteral("type"), QStringLiteral("query")},
                        {QStringLiteral("id"), id},
                        {QStringLiteral("name"), name},
                        {QStringLiteral("args"), args}};
    PendingQuery pending;
    pending.sessionId = sessionId;
    pending.done = std::move(done);
    auto *timer = new QTimer(this);
    timer->setSingleShot(true);
    timer->setInterval(kQueryTimeoutMs);
    connect(timer, &QTimer::timeout, this, [this, id] {
        finishQuery(id, false, QJsonObject{},
                    QCoreApplication::translate("GameBridge", "游戏在 %1 秒内未返回结果。")
                        .arg(kQueryTimeoutMs / 1000));
    });
    pending.timer = timer;
    m_queries.insert(id, pending);
    timer->start();
    send(m_slots.at(index).socket, request);
    return true;
}

bool GameBridge::message(const QString &sessionId, const QString &text) {
    const int index = slotForSession(sessionId);
    if (index < 0 || m_slots.at(index).socket == nullptr) return false;
    send(m_slots.at(index).socket,
         QJsonObject{{QStringLiteral("type"), QStringLiteral("message")},
                     {QStringLiteral("text"), text}});
    return true;
}

void GameBridge::onNewConnection() {
    while (QTcpSocket *socket = m_server->nextPendingConnection()) {
        m_connections.insert(socket, Connection{});
        connect(socket, &QTcpSocket::readyRead, this, [this, socket] { onReadyRead(socket); });
        connect(socket, &QTcpSocket::disconnected, this, [this, socket] { onDisconnected(socket); });
    }
}

void GameBridge::onReadyRead(QTcpSocket *socket) {
    if (socket == nullptr || !m_connections.contains(socket)) return;
    m_connections[socket].buffer.append(socket->readAll());
    for (;;) {
        QByteArray line;
        bool discarding = false;
        {
            const auto it = m_connections.find(socket);
            if (it == m_connections.end()) return;
            Connection &connection = it.value();
            const int newline = int(connection.buffer.indexOf('\n'));
            if (newline < 0) {
                // 还没换行就已经超了上限：整行丢掉，一直丢到下一个换行。
                if (connection.buffer.size() > kMaxLineBytes) {
                    connection.buffer.clear();
                    connection.discarding = true;
                }
                return;
            }
            line = connection.buffer.left(newline);
            connection.buffer.remove(0, newline + 1);
            discarding = connection.discarding;
            connection.discarding = false;
        }
        // 上一行超长丢字节丢到这儿：这一行的尾巴也丢掉，之后恢复正常解析。
        if (discarding) continue;
        if (line.endsWith('\r')) line.chop(1);
        if (line.size() > kMaxLineBytes) continue;  // 单行上限：超了整行丢弃
        handleLine(socket, line);
    }
}

void GameBridge::onDisconnected(QTcpSocket *socket) {
    if (socket == nullptr || !m_connections.contains(socket)) {
        if (socket != nullptr) socket->deleteLater();
        return;
    }
    const Connection connection = m_connections.take(socket);
    const int index = slotForToken(connection.token);
    if (index >= 0 && m_slots.at(index).socket == socket) {
        m_slots[index].socket = nullptr;
    }
    if (!connection.sessionId.isEmpty()) {
        failQueries(connection.sessionId,
                    QCoreApplication::translate("GameBridge", "游戏断开了连接。"));
        emit disconnected(connection.sessionId);
    }
    refreshActiveSession();
    socket->deleteLater();
}

void GameBridge::dropConnection(QTcpSocket *socket) {
    if (socket == nullptr) return;
    // 先按 socket 找那条连接：它带会话号（断线信号要发一次 `disconnected`）。
    const auto found = m_connections.constFind(socket);
    const QString sessionId = found != m_connections.constEnd() ? found.value().sessionId : QString();
    if (found != m_connections.constEnd()) {
        const int slotIndex = slotForToken(found.value().token);
        if (slotIndex >= 0 && m_slots.at(slotIndex).socket == socket) {
            m_slots[slotIndex].socket = nullptr;
        }
        m_connections.erase(found);
    }
    socket->disconnect(this);
    socket->abort();
    socket->deleteLater();
    if (!sessionId.isEmpty()) {
        failQueries(sessionId, QCoreApplication::translate("GameBridge", "游戏断开了连接。"));
        emit disconnected(sessionId);
    }
    refreshActiveSession();
}

void GameBridge::handleLine(QTcpSocket *socket, const QByteArray &line) {
    if (line.trimmed().isEmpty()) return;
    QJsonParseError error{};
    const QJsonDocument document = QJsonDocument::fromJson(line, &error);
    if (error.error != QJsonParseError::NoError || !document.isObject()) return;  // 坏行丢弃
    const QJsonObject object = document.object();
    const QString type = object.value(QStringLiteral("type")).toString();
    const auto it = m_connections.constFind(socket);
    if (it == m_connections.constEnd()) return;

    if (!it.value().helloDone) {
        // 首条必须是带正确令牌的 `hello`：别的什么都没有资格说。
        if (type != QLatin1String("hello")) {
            dropConnection(socket);
            return;
        }
        handleHello(socket, object);
        return;
    }

    const QByteArray token = it.value().token;
    if (type == QLatin1String("keys")) {
        handleKeys(token, object);
    } else if (type == QLatin1String("ask")) {
        handleAsk(token, object);
    } else if (type == QLatin1String("action")) {
        handleAction(token, object);
    } else if (type == QLatin1String("result")) {
        handleResult(token, object);
    }
    // 其余 `type` 一律忽略（通信约定 v1）。
}

void GameBridge::handleHello(QTcpSocket *socket, const QJsonObject &object) {
    const int protocol = object.value(QStringLiteral("protocol")).toInt(0);
    const QByteArray token = object.value(QStringLiteral("token")).toString().toLatin1();
    const int index = slotForToken(token);
    if (protocol != kProtocolVersion || index < 0) {
        // 令牌不对（或者这一趟根本没开）就断开：不给任何回话。
        dropConnection(socket);
        return;
    }
    // 同一个令牌又连了一次（模组重连）：旧的连接让位。
    QTcpSocket *previous = m_slots.at(index).socket;
    if (previous != nullptr && previous != socket) dropConnection(previous);
    m_slots[index].socket = socket;
    m_slots[index].keys = object.value(QStringLiteral("keys")).toObject();
    QJsonObject handshake;
    for (const QString &key : {QStringLiteral("minecraft"), QStringLiteral("loader"),
                               QStringLiteral("loaderVersion"), QStringLiteral("mod")}) {
        const QString value = object.value(key).toString();
        if (!value.isEmpty()) handshake.insert(key, value);
    }
    m_slots[index].handshake = handshake;
    if (m_connections.contains(socket)) {
        Connection &connection = m_connections[socket];
        connection.helloDone = true;
        connection.token = token;
        connection.sessionId = m_slots.at(index).sessionId;
    }
    send(socket, QJsonObject{{QStringLiteral("type"), QStringLiteral("welcome")},
                             {QStringLiteral("protocol"), kProtocolVersion}});
    if (!m_slots.at(index).sessionId.isEmpty()) announceConnection(index);
    emit keysChanged();
}

void GameBridge::announceConnection(int slotIndex) {
    if (slotIndex < 0 || slotIndex >= m_slots.size()) return;
    Slot &slot = m_slots[slotIndex];
    if (slot.sessionId.isEmpty() || slot.socket == nullptr) return;
    if (m_connections.contains(slot.socket)) {
        m_connections[slot.socket].sessionId = slot.sessionId;
    }
    refreshActiveSession();
    emit connected(slot.sessionId);
}

void GameBridge::refreshActiveSession() {
    // `m_activeSessionId` 只在还连着的时候有效；同时连着好几份时留着现在这一个，
    // 它断了就换到任一份还连着的。
    const int current = slotForSession(m_activeSessionId);
    if (current >= 0 && m_slots.at(current).socket != nullptr) return;
    m_activeSessionId.clear();
    for (const Slot &slot : std::as_const(m_slots)) {
        if (!slot.sessionId.isEmpty() && slot.socket != nullptr) {
            m_activeSessionId = slot.sessionId;
            return;
        }
    }
}

void GameBridge::handleKeys(const QByteArray &token, const QJsonObject &object) {
    const int index = slotForToken(token);
    if (index < 0) return;
    m_slots[index].keys = object.value(QStringLiteral("keys")).toObject();
    emit keysChanged();
}

void GameBridge::handleAsk(const QByteArray &token, const QJsonObject &object) {
    const int index = slotForToken(token);
    if (index < 0) return;
    const Slot &slot = m_slots.at(index);
    const QString text = object.value(QStringLiteral("text")).toString().trimmed();
    if (slot.sessionId.isEmpty() || text.isEmpty()) return;
    // 模组报的是现场（维度、手持物品）；版本与加载器在 `hello` 里 —— 这里合成一份给上层，
    // 上层的 `sendFromGame()` 只管照它写 `modelContext`。
    QJsonObject context = object.value(QStringLiteral("context")).toObject();
    for (auto it = slot.handshake.constBegin(); it != slot.handshake.constEnd(); ++it) {
        if (!context.contains(it.key())) context.insert(it.key(), it.value());
    }
    emit asked(slot.sessionId, text, context);
}

void GameBridge::handleAction(const QByteArray &token, const QJsonObject &object) {
    const int index = slotForToken(token);
    if (index < 0) return;
    const Slot &slot = m_slots.at(index);
    const QString action = object.value(QStringLiteral("action")).toString();
    if (slot.sessionId.isEmpty() || !isKnownAction(action)) return;
    emit actionTriggered(slot.sessionId, action);
}

void GameBridge::handleResult(const QByteArray &token, const QJsonObject &object) {
    const int index = slotForToken(token);
    if (index < 0) return;
    if (m_slots.at(index).socket == nullptr) return;
    const int id = object.value(QStringLiteral("id")).toInt(0);
    if (!m_queries.contains(id)) return;  // 不认识的回包（或者已经超时收掉了）忽略
    if (object.value(QStringLiteral("ok")).toBool(false)) {
        finishQuery(id, true, object.value(QStringLiteral("data")).toObject(), QString());
        return;
    }
    const QString error = object.value(QStringLiteral("error")).toString();
    finishQuery(id, false, QJsonObject{},
                error.isEmpty() ? QCoreApplication::translate("GameBridge", "游戏没有给出原因。")
                                : error);
}

void GameBridge::finishQuery(int id, bool ok, const QJsonObject &data, const QString &error) {
    const auto found = m_queries.constFind(id);
    if (found == m_queries.constEnd()) return;
    const PendingQuery pending = found.value();
    m_queries.erase(found);
    if (pending.timer != nullptr) {
        pending.timer->stop();
        pending.timer->deleteLater();
    }
    if (pending.done) pending.done(ok, data, error);
}

void GameBridge::failQueries(const QString &sessionId, const QString &error) {
    QStringList ids;
    for (auto it = m_queries.constBegin(); it != m_queries.constEnd(); ++it) {
        if (it.value().sessionId == sessionId) ids.append(QString::number(it.key()));
    }
    for (const QString &id : ids) {
        finishQuery(id.toInt(), false, QJsonObject{}, error);
    }
}

void GameBridge::send(QTcpSocket *socket, const QJsonObject &object) {
    if (socket == nullptr || socket->state() != QAbstractSocket::ConnectedState) return;
    QByteArray line = QJsonDocument(object).toJson(QJsonDocument::Compact);
    line.append('\n');
    socket->write(line);
}

int GameBridge::slotForSession(const QString &sessionId) const {
    if (sessionId.isEmpty()) return -1;
    for (int i = 0; i < m_slots.size(); ++i) {
        if (m_slots.at(i).sessionId == sessionId) return i;
    }
    return -1;
}

int GameBridge::slotForToken(const QByteArray &token) const {
    if (token.isEmpty()) return -1;
    for (int i = 0; i < m_slots.size(); ++i) {
        if (sameToken(m_slots.at(i).token, token)) return i;
    }
    return -1;
}
