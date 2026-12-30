/**
 * @file NetworkRoomStore.hpp
 * @brief 房间配置、邀请码与历史记录在盘上的存储。
 *
 * Scaffolding 邀请码能还原网络名和密钥，三者一起保护。每份文件由 QSaveFile 原子替换。
 * 任一文件损坏或凭据无法解开时保留原文件，重新加载成功前禁止覆盖。
 */
#pragma once

#include <QDateTime>
#include <QList>
#include <QString>
#include <QStringList>

namespace Network {

/// 一个房间的持久配置。networkSecret 只写盘，不上界面、不进日志。
struct RoomRecord {
    QString roomId;
    QString displayName;
    QString networkName;
    QString networkSecret;
    QString hostVirtualIp;
    quint16 serverPort = 0;
    bool guest = false;
    QStringList peers;
    QString inviteCode;                              ///< Scaffolding 房间码（U/...），加入方也存一份
    QString accessMode = QStringLiteral("code");     ///< code / approval
    int maxPeers = 8;
    bool p2pOnly = true;
    bool revoked = false;
    QDateTime createdAt;
    QDateTime lastUsedAt;
};

/// 一次房间使用的历史。result 用稳定键：stopped / failed / relayed / cancelled。
struct RoomHistoryEntry {
    QString roomId;
    QDateTime startedAt;
    QDateTime endedAt;
    int peerCount = 0;
    QString result;
};

class NetworkRoomStore {
public:
    explicit NetworkRoomStore(QString root);

    QString root() const { return m_root; }

    /// 读盘并迁移旧格式。文件不存在按空处理，失败保留上次成功加载的记录。
    bool load(QString *problem = nullptr);
    /// 分别原子写入历史与房间表。
    bool save(QString *problem = nullptr) const;

    bool upsertRoom(const RoomRecord &room, QString *problem = nullptr);
    bool removeRoom(const QString &roomId, QString *problem = nullptr);
    RoomRecord room(const QString &roomId) const;
    QList<RoomRecord> rooms() const;

    void appendHistory(const RoomHistoryEntry &entry);
    QList<RoomHistoryEntry> history(int limit = 50) const;

private:
    QString roomsPath() const;
    QString historyPath() const;

    QString m_root;
    bool m_loaded = false;
    QList<RoomRecord> m_rooms;
    QList<RoomHistoryEntry> m_history;
};

}  // namespace Network
