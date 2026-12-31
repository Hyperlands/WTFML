/**
 * @file LanDiscovery.hpp
 * @brief Minecraft 局域网世界的发现与广播：`224.0.2.60:4445` 上的 `[MOTD]...[/MOTD][AD]port[/AD]`。
 *
 * 房主侧监听这个多播组，识别本机已经开放到局域网的世界（单人世界「对局域网开放」或
 * 服务端页的局域网提示）；房客侧把房主的服务端口映射到本机回环后再广播出去，
 * 游戏的多人生列表里就会直接出现房间。
 *
 * NOTE: 只做协议编解码与收发，不判断该不该广播；开关由联机设置与房间状态决定。
 */
#pragma once

#include <QDateTime>
#include <QList>
#include <QNetworkInterface>
#include <QObject>
#include <QString>

class QHostAddress;
class QUdpSocket;
class QTimer;

namespace Network {

struct LanWorld {
    QString motd;       ///< 游戏广播的原文，通常是「玩家名 - 世界名」
    QString worldName;  ///< 从 motd 拆出的世界名；拆不出时等于 motd，游戏没给时为空
    quint16 port = 0;
    QDateTime detectedAt;  ///< 最近一次收到广播的时刻（UTC）
};

class LanDiscovery {
public:
    static QString multicastAddress();
    static quint16 multicastPort();
    /// 是回环地址或本机某张网卡的地址，即这台电脑自己发来的。
    static bool isFromThisMachine(const QHostAddress &address);
    /// 广播要走的网卡：已启用、不是回环、带 IPv4 地址。系统默认挑中的常是虚拟网卡
    /// （WSL、Hyper-V、Docker），游戏加入多播组的网卡与它不是同一块时一个包都收不到。
    static QList<QNetworkInterface> broadcastInterfaces();

    /// 组包：`[MOTD]<motd>[/MOTD][AD]<port>[/AD]`。
    /// fromBeacon：末尾加一段游戏会忽略的标记，表示这是房客侧广播的联机房间。
    static QByteArray encode(const QString &motd, quint16 port, bool fromBeacon = false);
    static bool isFromBeacon(const QByteArray &packet);
    /// 解包：忽略前后多余字段，只认 AD 端口；没有合法端口时返回 false。
    static bool decode(const QByteArray &packet, LanWorld *world, QString *problem = nullptr);
};

/// 房主侧监听器：把本机游戏开放的局域网世界报到 worldDetected；别的电脑发来的不报（绑到本机端口连不上），
/// 本机另一个启动器广播的联机房间也不报。
class LanWorldListener : public QObject {
    Q_OBJECT

public:
    explicit LanWorldListener(QObject *parent = nullptr);
    ~LanWorldListener() override;

    /// 默认监听游戏的多播端口，传 0 时由系统分配单播测试端口。
    bool start(quint16 port = LanDiscovery::multicastPort(), QString *problem = nullptr);
    void stop();
    bool isListening() const;
    quint16 listeningPort() const;

signals:
    void worldDetected(const Network::LanWorld &world);

private slots:
    void onReadyRead();

private:
    QUdpSocket *m_socket = nullptr;
    quint16 m_port = 0;
};

/// 房客侧广播器：每隔 1.5 秒把（motd, 本机映射端口）广播到多播组。
class LanWorldBeacon : public QObject {
    Q_OBJECT

public:
    explicit LanWorldBeacon(QObject *parent = nullptr);
    ~LanWorldBeacon() override;

    /// 第一次广播发不出去（绑不上套接字，或一块网卡都没写成功）时返回 false，原因写进 problem。
    bool start(quint16 port, const QString &motd, QString *problem = nullptr);
    void stop();
    bool isActive() const;
    quint16 port() const { return m_port; }
    QString motd() const { return m_motd; }

private:
    /// 按网卡逐块发一遍，返回有没有真的写出去。
    bool announce();

    QUdpSocket *m_socket = nullptr;
    QTimer *m_timer = nullptr;
    quint16 m_port = 0;
    QString m_motd;
};

}  // namespace Network
