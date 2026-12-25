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
#include <QRandomGenerator>
#include <QSaveFile>
#include <QRegularExpression>
#include <utility>

namespace Network {
namespace {

constexpr int kHistoryLimit = 200;
constexpr qint64 kMaxRoomsBytes = 4 * 1024 * 1024;
constexpr qint64 kMaxHistoryBytes = 4 * 1024 * 1024;
const QByteArray kNetworkSecretMagic = QByteArrayLiteral("WTFML-NETWORK-SECRET/1");

QByteArray protectSecret(const QString &secret) {
    return SecretProtector::protect(secret.toUtf8(), kNetworkSecretMagic);
}

QString unprotectSecret(const QJsonObject &object) {
    const QString encoded = object.value(QStringLiteral("network_secret_protected")).toString();
    if (!encoded.isEmpty()) {
        const QByteArray plain = SecretProtector::unprotect(QByteArray::fromBase64(encoded.toLatin1()),
                                                            kNetworkSecretMagic);
        return QString::fromUtf8(plain);
    }
    // 只为迁移旧的开发版本。下一次成功保存会改成受保护格式，无法保护时直接拒绝写盘。
    return object.value(QStringLiteral("network_secret")).toString();
}



QJsonObject roomToJson(const RoomRecord &room) {
    QJsonObject object;
    object.insert(QStringLiteral("room_id"), room.roomId);
    object.insert(QStringLiteral("display_name"), room.displayName);
    object.insert(QStringLiteral("network_name"), room.networkName);
    const QByteArray protectedSecret = protectSecret(room.networkSecret);
    object.insert(QStringLiteral("network_secret_protected"), QString::fromLatin1(protectedSecret.toBase64()));
    object.insert(QStringLiteral("host_virtual_ip"), room.hostVirtualIp);
    object.insert(QStringLiteral("server_port"), room.serverPort);
    object.insert(QStringLiteral("guest"), room.guest);
    QJsonArray peers;
    for (const QString &peer : room.peers) peers.append(peer);
    object.insert(QStringLiteral("peers"), peers);
    object.insert(QStringLiteral("max_peers"), room.maxPeers);
    object.insert(QStringLiteral("invite_code"), room.inviteCode);
    object.insert(QStringLiteral("access_mode"), room.accessMode);
    object.insert(QStringLiteral("p2p_only"), room.p2pOnly);
    object.insert(QStringLiteral("revoked"), room.revoked);
    object.insert(QStringLiteral("created_at"), room.createdAt.toString(Qt::ISODate));
    object.insert(QStringLiteral("last_used_at"), room.lastUsedAt.toString(Qt::ISODate));
    return object;
}

RoomRecord roomFromJson(const QJsonObject &object) {
    RoomRecord room;
    room.roomId = object.value(QStringLiteral("room_id")).toString();
    room.displayName = object.value(QStringLiteral("display_name")).toString();
    room.networkName = object.value(QStringLiteral("network_name")).toString();
    room.networkSecret = unprotectSecret(object);
    room.hostVirtualIp = object.value(QStringLiteral("host_virtual_ip")).toString();
    const int serverPort = object.value(QStringLiteral("server_port")).toInt();
    room.serverPort = serverPort > 0 && serverPort <= 65535 ? static_cast<quint16>(serverPort) : 0;
    room.guest = object.value(QStringLiteral("guest")).toBool(false);
    for (const QJsonValue &peer : object.value(QStringLiteral("peers")).toArray()) {
        if (peer.isString()) room.peers << peer.toString();
    }
    room.maxPeers = object.value(QStringLiteral("max_peers")).toInt(8);
    room.inviteCode = object.value(QStringLiteral("invite_code")).toString();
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

bool writeJsonFile(const QString &path, const QJsonDocument &document, QString *problem) {
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        if (problem) *problem = QCoreApplication::translate("Network", "房间数据写入失败：%1").arg(file.errorString());
        return false;
    }
    const QByteArray bytes = document.toJson(QJsonDocument::Indented);
    if (file.write(bytes) != bytes.size() || !file.commit()) {
        if (problem) *problem = QCoreApplication::translate("Network", "房间数据写入失败：%1").arg(file.errorString());
        return false;
    }
    // 房间表里有网络凭据，只给当前用户读写。
    QFile::setPermissions(path, QFileDevice::ReadOwner | QFileDevice::WriteOwner);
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
        // 加入方在发现房主之前没有地址和端口，允许留空；有值时仍要校验。
        if (room.hostVirtualIp.isEmpty() && room.serverPort == 0) return true;
        QHostAddress address;
        if (room.serverPort == 0 || !address.setAddress(room.hostVirtualIp) ||
            address.protocol() != QAbstractSocket::IPv4Protocol) return false;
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

}  // namespace

NetworkRoomStore::NetworkRoomStore(QString root) : m_root(QDir::cleanPath(std::move(root))) {}

QString NetworkRoomStore::roomsPath() const { return QDir(m_root).filePath(QStringLiteral("rooms.json")); }
QString NetworkRoomStore::historyPath() const { return QDir(m_root).filePath(QStringLiteral("history.json")); }




bool NetworkRoomStore::load(QString *problem) {
    if (problem) problem->clear();
    m_rooms.clear();
    m_history.clear();
    QFile roomsFile(roomsPath());
    if (roomsFile.exists()) {
        if (roomsFile.size() > kMaxRoomsBytes) {
            if (problem) *problem = QCoreApplication::translate("Network", "房间数据文件过大，已拒绝读取");
            return false;
        }
        if (!roomsFile.open(QIODevice::ReadOnly)) {
            if (problem) *problem = QCoreApplication::translate("Network", "房间数据读取失败：%1").arg(roomsFile.errorString());
            return false;
        }
        QJsonParseError error{};
        const QJsonDocument document = QJsonDocument::fromJson(roomsFile.readAll(), &error);
        if (error.error != QJsonParseError::NoError || !document.isObject()) {
            if (problem) *problem = QCoreApplication::translate("Network", "房间数据格式错误：%1").arg(error.errorString());
            return false;
        }
        const QJsonObject root = document.object();
        for (const QJsonValue &value : root.value(QStringLiteral("rooms")).toArray()) {
            RoomRecord room = roomFromJson(value.toObject());
            if (validRoomRecord(room)) m_rooms.append(room);
        }
    }
    QFile historyFile(historyPath());
    if (historyFile.exists() && historyFile.size() <= kMaxHistoryBytes && historyFile.open(QIODevice::ReadOnly)) {
        const QJsonDocument document = QJsonDocument::fromJson(historyFile.readAll());
        for (const QJsonValue &value : document.array()) m_history.append(historyFromJson(value.toObject()));
    }
    return true;
}

bool NetworkRoomStore::save(QString *problem) const {
    if (problem) problem->clear();
    if (!QDir().mkpath(m_root)) {
        if (problem) *problem = QCoreApplication::translate("Network", "房间目录不可用：%1").arg(m_root);
        return false;
    }
    QJsonArray rooms;
    for (const RoomRecord &room : m_rooms) {
        if (!validRoomRecord(room) || protectSecret(room.networkSecret).isEmpty()) {
            if (problem) *problem = QCoreApplication::translate("Network", "房间凭据或房间数据不合法，未写入明文");
            return false;
        }
        rooms.append(roomToJson(room));
    }
    QJsonObject root;
    root.insert(QStringLiteral("rooms"), rooms);
    if (!writeJsonFile(roomsPath(), QJsonDocument(root), problem)) return false;

    QJsonArray history;
    for (const RoomHistoryEntry &entry : m_history) history.append(historyToJson(entry));
    return writeJsonFile(historyPath(), QJsonDocument(history), problem);
}

bool NetworkRoomStore::upsertRoom(const RoomRecord &room, QString *problem) {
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
