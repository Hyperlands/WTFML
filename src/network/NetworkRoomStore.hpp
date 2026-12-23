/**
 * @file NetworkRoomStore.hpp
 * @brief 房间配置、邀请码与历史记录在盘上的存储。
 *
 * 房间凭据属于敏感信息：文件只给当前用户读写，写入走 QSaveFile 原子替换，读的时候
 * 坏文件按空处理，不因为一条坏记录丢掉整份房间表。
 *
 * NOTE: 邀请码只是短期凭据，roomId + 过期时间 + 撤销位就够了；长期网络凭据始终留在
 * RoomRecord 里，不进邀请码、不进分享链接。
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

    /// 读盘。文件不存在按空处理；解析失败的条目跳过，problem 只报第一处。
    bool load(QString *problem = nullptr);
    /// 原子写盘。房间表含凭据，文件权限收成当前用户读写。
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
    QList<RoomRecord> m_rooms;
    QList<RoomHistoryEntry> m_history;
};

}  // namespace Network
