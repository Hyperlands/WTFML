/**
 * @file NetworkRoomStore.cpp
 * @brief 房间表、邀请码与历史的 JSON 持久化实现。
 */

#include "NetworkRoomStore.hpp"

#include "util/SecretProtector.hpp"

#include <QCoreApplication>
#include <QHostAddress>
#include <algorithm>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QHash>
#include <QSet>
#include <QUuid>
#include <QSaveFile>
#include <QRegularExpression>
#include <utility>

namespace Network {
namespace {

constexpr int kHistoryLimit = 200;
constexpr qint64 kMaxRoomsBytes = 4 * 1024 * 1024;
constexpr qint64 kMaxHistoryBytes = 4 * 1024 * 1024;
const QByteArray kNetworkSecretMagic = QByteArrayLiteral("WTFML-NETWORK-SECRET/1");

const QByteArray kCredentialsMagic = QByteArrayLiteral("WTFML-NETWORK-CREDENTIALS/2");

bool invalidRoomData(QString *problem) {
    if (problem) *problem = QCoreApplication::translate("Network", "房间凭据或房间数据不合法，未写入明文");
    return false;
}

QJsonObject roomToJson(const RoomRecord &room) {
    const QJsonObject credentials{{QStringLiteral("network_name"), room.networkName},
                                  {QStringLiteral("network_secret"), room.networkSecret},
                                  {QStringLiteral("invite_code"), room.inviteCode}};
    const QByteArray sealed = SecretProtector::protect(QJsonDocument(credentials).toJson(QJsonDocument::Compact),
                                                        kCredentialsMagic);
    if (sealed.isEmpty()) return {};
    QJsonObject object;
    object.insert(QStringLiteral("room_id"), room.roomId);
    object.insert(QStringLiteral("display_name"), room.displayName);
    object.insert(QStringLiteral("network_secret_protected"), QString::fromLatin1(sealed.toBase64()));
    object.insert(QStringLiteral("host_virtual_ip"), room.hostVirtualIp);
    object.insert(QStringLiteral("server_port"), room.serverPort);
    object.insert(QStringLiteral("guest"), room.guest);
    QJsonArray peers;
    for (const QString &peer : room.peers) peers.append(peer);
    object.insert(QStringLiteral("peers"), peers);
    object.insert(QStringLiteral("max_peers"), room.maxPeers);
    // 邀请码已随网络凭据一起保护。
    object.insert(QStringLiteral("access_mode"), room.accessMode);
    object.insert(QStringLiteral("p2p_only"), room.p2pOnly);
    object.insert(QStringLiteral("revoked"), room.revoked);
    object.insert(QStringLiteral("created_at"), room.createdAt.toString(Qt::ISODate));
    object.insert(QStringLiteral("last_used_at"), room.lastUsedAt.toString(Qt::ISODate));
    return object;
}

RoomRecord roomFromJson(const QJsonObject &object, bool &migrate) {
    RoomRecord room;
    room.roomId = object.value(QStringLiteral("room_id")).toString();
    room.displayName = object.value(QStringLiteral("display_name")).toString();
    const auto protectedValue = object.value(QStringLiteral("network_secret_protected"));
    const QByteArray sealed = QByteArray::fromBase64(protectedValue.toString().toLatin1(),
                                                     QByteArray::AbortOnBase64DecodingErrors);
    if (SecretProtector::hasMagic(sealed, kCredentialsMagic)) {
        const auto credentials = QJsonDocument::fromJson(SecretProtector::unprotect(sealed, kCredentialsMagic)).object();
        if (!credentials.value(QStringLiteral("invite_code")).isString()) return {};
        room.networkName = credentials.value(QStringLiteral("network_name")).toString();
        room.networkSecret = credentials.value(QStringLiteral("network_secret")).toString();
        room.inviteCode = credentials.value(QStringLiteral("invite_code")).toString();
        migrate |= object.contains(QStringLiteral("invite_code")) || object.contains(QStringLiteral("network_name")) ||
                   object.contains(QStringLiteral("network_secret"));
    } else {
        // 仅当原文件没有受保护字段时，才允许读取早期开发版明文。
        migrate = true;
        room.networkName = object.value(QStringLiteral("network_name")).toString();
        room.inviteCode = object.value(QStringLiteral("invite_code")).toString();
        room.networkSecret = protectedValue.isUndefined()
            ? object.value(QStringLiteral("network_secret")).toString()
            : QString::fromUtf8(SecretProtector::unprotect(sealed, kNetworkSecretMagic));
    }
    room.hostVirtualIp = object.value(QStringLiteral("host_virtual_ip")).toString();
    const int serverPort = object.value(QStringLiteral("server_port")).toInt();
    room.serverPort = serverPort > 0 && serverPort <= 65535 ? static_cast<quint16>(serverPort) : 0;
    room.guest = object.value(QStringLiteral("guest")).toBool(false);
    for (const QJsonValue &peer : object.value(QStringLiteral("peers")).toArray()) {
        if (peer.isString()) room.peers << peer.toString();
    }
    room.maxPeers = object.value(QStringLiteral("max_peers")).toInt(8);
    room.accessMode = object.value(QStringLiteral("access_mode")).toString(QStringLiteral("code"));
    room.p2pOnly = object.value(QStringLiteral("p2p_only")).toBool(true);
    room.revoked = object.value(QStringLiteral("revoked")).toBool(false);
    room.createdAt = QDateTime::fromString(object.value(QStringLiteral("created_at")).toString(), Qt::ISODate);
    room.lastUsedAt = QDateTime::fromString(object.value(QStringLiteral("last_used_at")).toString(), Qt::ISODate);
    return room;
}

QJsonObject historyToJson(const RoomHistoryEntry &entry) {
    QJsonObject object;
    object.insert(QStringLiteral("room_id"), entry.roomId);
    object.insert(QStringLiteral("started_at"), entry.startedAt.toString(Qt::ISODate));
    object.insert(QStringLiteral("ended_at"), entry.endedAt.toString(Qt::ISODate));
    object.insert(QStringLiteral("peer_count"), entry.peerCount);
    object.insert(QStringLiteral("result"), entry.result);
    return object;
}

RoomHistoryEntry historyFromJson(const QJsonObject &object) {
    RoomHistoryEntry entry;
    entry.roomId = object.value(QStringLiteral("room_id")).toString();
    entry.startedAt = QDateTime::fromString(object.value(QStringLiteral("started_at")).toString(), Qt::ISODate);
    entry.endedAt = QDateTime::fromString(object.value(QStringLiteral("ended_at")).toString(), Qt::ISODate);
    entry.peerCount = object.value(QStringLiteral("peer_count")).toInt();
    entry.result = object.value(QStringLiteral("result")).toString();
    return entry;
}

bool readJsonFile(const QString &path, qint64 limit, QJsonDocument &document, QString *problem) {
    QFile file(path);
    if (!file.exists()) return true;
    if (!file.open(QIODevice::ReadOnly)) {
        if (problem) *problem = QCoreApplication::translate("Network", "房间数据读取失败：%1").arg(file.errorString());
        return false;
    }
    const QByteArray bytes = file.read(limit + 1);
    if (file.error() != QFileDevice::NoError) {
        if (problem) *problem = QCoreApplication::translate("Network", "房间数据读取失败：%1").arg(file.errorString());
        return false;
    }
    if (bytes.size() > limit) {
        if (problem) *problem = QCoreApplication::translate("Network", "房间数据文件过大，已拒绝读取");
        return false;
    }
    QJsonParseError error{};
    document = QJsonDocument::fromJson(bytes, &error);
    if (error.error != QJsonParseError::NoError) {
        if (problem) *problem = QCoreApplication::translate("Network", "房间数据格式错误：%1").arg(error.errorString());
        return false;
    }
    return true;
}

bool writeJsonFile(const QString &path, const QJsonDocument &document, qint64 limit, QString *problem) {
    const QByteArray bytes = document.toJson(QJsonDocument::Indented);
    if (bytes.size() > limit) return invalidRoomData(problem);
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate) ||
#ifdef Q_OS_UNIX
        !file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner) ||
#endif
        file.write(bytes) != bytes.size() || !file.commit()) {
        if (problem) *problem = QCoreApplication::translate("Network", "房间数据写入失败：%1").arg(file.errorString());
        return false;
    }
    return true;
}

bool validRoomRecord(const RoomRecord &room) {
    static const QRegularExpression idPattern(QStringLiteral("^[A-Za-z0-9_-]{1,96}$"));
    // Scaffolding 的房间密钥是 `XXXX-XXXX`；旧的长十六进制凭据继续接受。
    static const QRegularExpression scaffoldingSecret(QStringLiteral("^[0-9A-Z]{4}-[0-9A-Z]{4}$"));
    static const QRegularExpression legacySecret(QStringLiteral("^[0-9a-fA-F]{32,64}$"));
    if (!idPattern.match(room.roomId).hasMatch() || room.networkName.isEmpty() ||
        room.networkName.size() > 128 ||
        (!scaffoldingSecret.match(room.networkSecret).hasMatch() &&
         !legacySecret.match(room.networkSecret).hasMatch()))
        return false;
    if (room.guest) {
        // 加入方在发现房主之前没有地址和端口，允许同时留空。
        QHostAddress address;
        if ((!room.hostVirtualIp.isEmpty() || room.serverPort != 0) &&
            (room.serverPort == 0 || !address.setAddress(room.hostVirtualIp) ||
             address.protocol() != QAbstractSocket::IPv4Protocol)) return false;
    } else if (!room.hostVirtualIp.isEmpty()) {
        QHostAddress address;
        if (!address.setAddress(room.hostVirtualIp) || address.protocol() != QAbstractSocket::IPv4Protocol) return false;
    }
    if (room.maxPeers < 2 || room.maxPeers > 32 || room.peers.size() > 64) return false;
    for (const QString &peer : room.peers) {
        if (peer.size() > 512 || peer.contains(QChar::Null) || peer.contains(QChar::Space)) return false;
    }
    return true;
}

bool writeRooms(const QString &path, const QList<RoomRecord> &records, QString *problem) {
    QJsonArray rooms;
    for (const RoomRecord &room : records) {
        if (!validRoomRecord(room)) return invalidRoomData(problem);
        const auto object = roomToJson(room);
        if (object.isEmpty()) return invalidRoomData(problem);
        rooms.append(object);
    }
    const QJsonObject root{{QStringLiteral("rooms"), rooms}};
    return writeJsonFile(path, QJsonDocument(root), kMaxRoomsBytes, problem);
}

bool writeHistory(const QString &path, const QList<RoomHistoryEntry> &entries, QString *problem) {
    QJsonArray history;
    for (const RoomHistoryEntry &entry : entries) history.append(historyToJson(entry));
    return writeJsonFile(path, QJsonDocument(history), kMaxHistoryBytes, problem);
}

QString newGuestId() {
    return QStringLiteral("guest-") + QUuid::createUuid().toString(QUuid::Id128);
}

}  // namespace

NetworkRoomStore::NetworkRoomStore(QString root) : m_root(QDir::cleanPath(std::move(root))) {}

QString NetworkRoomStore::roomsPath() const { return QDir(m_root).filePath(QStringLiteral("rooms.json")); }
QString NetworkRoomStore::historyPath() const { return QDir(m_root).filePath(QStringLiteral("history.json")); }

bool NetworkRoomStore::load(QString *problem) {
    if (problem) problem->clear();
    m_loaded = false;
    QJsonDocument table, log;
    if (!readJsonFile(roomsPath(), kMaxRoomsBytes, table, problem) ||
        !readJsonFile(historyPath(), kMaxHistoryBytes, log, problem)) return false;
    if ((!table.isNull() && !table.object().value(QStringLiteral("rooms")).isArray()) ||
        (!log.isNull() && !log.isArray())) return invalidRoomData(problem);

    QList<RoomRecord> rooms;
    QList<RoomHistoryEntry> history;
    QSet<QString> ids;
    QHash<QString, QString> aliases;
    bool migrateRooms = false;
    bool migrateHistory = false;
    for (const auto &value : table.object().value(QStringLiteral("rooms")).toArray()) {
        RoomRecord room = roomFromJson(value.toObject(), migrateRooms);
        if (!validRoomRecord(room) || ids.contains(room.roomId)) return invalidRoomData(problem);
        if (room.guest) {
            const QString oldId = QStringLiteral("room-") + QString(room.networkSecret).remove(QLatin1Char('-'));
            if (room.roomId == oldId) {
                room.roomId = newGuestId();
                migrateRooms = true;
            }
            // 即使上次在两次原子替换之间退出，也能从已保护的密钥重新关联旧历史。
            aliases.insert(oldId, room.roomId);
        }
        ids.insert(room.roomId);
        rooms.append(room);
    }
    static const QRegularExpression oldGuestId(QStringLiteral("^room-[0-9A-Z]{8}$"));
    for (const auto &value : log.array()) {
        auto entry = historyFromJson(value.toObject());
        if (entry.roomId.isEmpty()) return invalidRoomData(problem);
        if (!ids.contains(entry.roomId) && (aliases.contains(entry.roomId) || oldGuestId.match(entry.roomId).hasMatch())) {
            if (!aliases.contains(entry.roomId)) aliases.insert(entry.roomId, newGuestId());
            entry.roomId = aliases.value(entry.roomId);
            migrateHistory = true;
        }
        history.append(entry);
    }
    if (migrateRooms && !writeRooms(roomsPath(), rooms, problem)) return false;
    if (migrateHistory && !writeHistory(historyPath(), history, problem)) return false;
    m_rooms = std::move(rooms);
    m_history = std::move(history);
    m_loaded = true;
    return true;
}

bool NetworkRoomStore::save(QString *problem) const {
    if (problem) problem->clear();
    if (!m_loaded) return invalidRoomData(problem);
    if (!QDir().mkpath(m_root)) {
        if (problem) *problem = QCoreApplication::translate("Network", "房间目录不可用：%1").arg(m_root);
        return false;
    }
    return writeHistory(historyPath(), m_history, problem) && writeRooms(roomsPath(), m_rooms, problem);
}

bool NetworkRoomStore::upsertRoom(const RoomRecord &room, QString *problem) {
    if (!m_loaded && !load(problem)) return false;
    if (room.roomId.isEmpty() || room.networkName.isEmpty()) {
        if (problem) *problem = QCoreApplication::translate("Network", "房间标识或网络名不能为空");
        return false;
    }
    const QList<RoomRecord> oldRooms = m_rooms;
    for (RoomRecord &existing : m_rooms) {
        if (existing.roomId == room.roomId) {
            existing = room;
            if (save(problem)) return true;
            m_rooms = oldRooms;
            return false;
        }
    }
    m_rooms.append(room);
    if (save(problem)) return true;
    m_rooms = oldRooms;
    return false;
}

bool NetworkRoomStore::removeRoom(const QString &roomId, QString *problem) {
    const QList<RoomRecord> oldRooms = m_rooms;
    for (int i = 0; i < m_rooms.size(); ++i) {
        if (m_rooms.at(i).roomId != roomId) continue;
        m_rooms.removeAt(i);
        if (save(problem)) return true;
        m_rooms = oldRooms;
            return false;
    }
    if (problem) *problem = QCoreApplication::translate("Network", "房间不存在：%1").arg(roomId);
    return false;
}

RoomRecord NetworkRoomStore::room(const QString &roomId) const {
    for (const RoomRecord &existing : m_rooms) {
        if (existing.roomId == roomId) return existing;
    }
    return {};
}

QList<RoomRecord> NetworkRoomStore::rooms() const { return m_rooms; }





void NetworkRoomStore::appendHistory(const RoomHistoryEntry &entry) {
    m_history.append(entry);
    if (m_history.size() > kHistoryLimit) m_history = m_history.mid(m_history.size() - kHistoryLimit);
}

QList<RoomHistoryEntry> NetworkRoomStore::history(int limit) const {
    if (limit <= 0 || limit > m_history.size()) return m_history;
    return m_history.mid(m_history.size() - limit);
}

}  // namespace Network
