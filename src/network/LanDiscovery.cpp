/**
 * @file LanDiscovery.cpp
 * @brief 局域网世界报文编解码、多播监听与广播。
 */

#include "LanDiscovery.hpp"

#include <QCoreApplication>
#include <QHostAddress>
#include <QNetworkDatagram>
#include <QNetworkInterface>
#include <QNetworkProxy>
#include <QRegularExpression>
#include <QTimer>
#include <QUdpSocket>

#include <algorithm>

namespace Network {
namespace {

constexpr int kBeaconIntervalMs = 1500;
constexpr char kBeaconMark[] = "[WTFML]room[/WTFML]";

}  // namespace

QString LanDiscovery::multicastAddress() { return QStringLiteral("224.0.2.60"); }

quint16 LanDiscovery::multicastPort() { return 4445; }

bool LanDiscovery::isFromBeacon(const QByteArray &packet) { return packet.endsWith(kBeaconMark); }

QByteArray LanDiscovery::encode(const QString &motd, quint16 port, bool fromBeacon) {
    // 房客广播的世界名来自房主，去掉方括号，免得它自带一段 [AD] 把端口改掉。
    QString safe = motd;
    if (fromBeacon) safe.remove(QLatin1Char('[')).remove(QLatin1Char(']'));
    if (safe.isEmpty()) safe = QStringLiteral("WTFML");
    const QByteArray packet = QStringLiteral("[MOTD]%1[/MOTD][AD]%2[/AD]").arg(safe, QString::number(port)).toUtf8();
    return fromBeacon ? packet + kBeaconMark : packet;
}

bool LanDiscovery::decode(const QByteArray &packet, LanWorld *world, QString *problem) {
    if (problem) problem->clear();
    if (world == nullptr) return false;
    const QString text = QString::fromUtf8(packet);
    static const QRegularExpression portPattern(QStringLiteral("\\[AD\\](\\d{1,5})\\[/AD\\]"));
    const auto match = portPattern.match(text);
    if (!match.hasMatch()) {
        if (problem) *problem = QCoreApplication::translate("Network", "局域网消息里没有端口");
        return false;
    }
    bool ok = false;
    const int port = match.captured(1).toInt(&ok);
    if (!ok || port <= 0 || port > 65535) {
        if (problem) *problem = QCoreApplication::translate("Network", "局域网消息里的端口不合法");
        return false;
    }
    static const QRegularExpression motdPattern(QStringLiteral("\\[MOTD\\](.*?)\\[/MOTD\\]"));
    const auto motdMatch = motdPattern.match(text);
    world->motd = motdMatch.hasMatch() ? motdMatch.captured(1) : QString();
    // 玩家名里没有空格，第一个「 - 」之后就是世界名（世界名自己可以带「 - 」）。
    const qsizetype separator = world->motd.indexOf(QStringLiteral(" - "));
    world->worldName = separator < 0 ? world->motd : world->motd.mid(separator + 3);
    world->port = static_cast<quint16>(port);
    world->detectedAt = QDateTime::currentDateTimeUtc();
    return true;
}

bool LanDiscovery::isFromThisMachine(const QHostAddress &address) {
    return address.isLoopback() || QNetworkInterface::allAddresses().contains(address);
}

QList<QNetworkInterface> LanDiscovery::broadcastInterfaces() {
    QList<QNetworkInterface> result;
    const auto interfaces = QNetworkInterface::allInterfaces();
    for (const QNetworkInterface &iface : interfaces) {
        const auto flags = iface.flags();
        if (!flags.testFlag(QNetworkInterface::IsUp) || flags.testFlag(QNetworkInterface::IsLoopBack)) continue;
        const auto entries = iface.addressEntries();
        const bool hasIpv4 = std::any_of(entries.cbegin(), entries.cend(),
                                          [](const QNetworkAddressEntry &entry) {
                                              return entry.ip().protocol() == QAbstractSocket::IPv4Protocol;
                                          });
        if (hasIpv4) result.append(iface);
    }
    return result;
}

LanWorldListener::LanWorldListener(QObject *parent) : QObject(parent) {}

LanWorldListener::~LanWorldListener() { stop(); }

bool LanWorldListener::start(quint16 port, QString *problem) {
    if (m_socket != nullptr) stop();
    m_socket = new QUdpSocket(this);
    // 局域网监听与广播一律直连：进程级 HTTP 代理会让 QUdpSocket 建不出套接字（见
    // NetworkSecurityPolicy::pickUdpPort）。
    m_socket->setProxy(QNetworkProxy(QNetworkProxy::NoProxy));
    if (!m_socket->bind(QHostAddress::AnyIPv4, port,
                        QUdpSocket::ShareAddress | QUdpSocket::ReuseAddressHint)) {
        if (problem) *problem = QCoreApplication::translate("Network", "无法监听局域网广播：%1").arg(m_socket->errorString());
        m_socket->deleteLater();
        m_socket = nullptr;
        return false;
    }
    // 某些虚拟网卡不能加入多播组，仍可接收本机单播。
    if (port != 0) m_socket->joinMulticastGroup(QHostAddress(LanDiscovery::multicastAddress()));
    connect(m_socket, &QUdpSocket::readyRead, this, &LanWorldListener::onReadyRead);
    m_port = m_socket->localPort();
    return true;
}

void LanWorldListener::stop() {
    if (m_socket == nullptr) return;
    m_socket->close();
    m_socket->deleteLater();
    m_socket = nullptr;
    m_port = 0;
}

bool LanWorldListener::isListening() const { return m_socket != nullptr; }

quint16 LanWorldListener::listeningPort() const { return m_port; }

void LanWorldListener::onReadyRead() {
    while (m_socket != nullptr && m_socket->hasPendingDatagrams()) {
        const QNetworkDatagram datagram = m_socket->receiveDatagram();
        const QHostAddress sender = datagram.senderAddress();
        if (!LanDiscovery::isFromThisMachine(sender)) continue;
        if (LanDiscovery::isFromBeacon(datagram.data())) continue;
        LanWorld world;
        if (LanDiscovery::decode(datagram.data(), &world, nullptr)) emit worldDetected(world);
    }
}

LanWorldBeacon::LanWorldBeacon(QObject *parent) : QObject(parent) {
    m_timer = new QTimer(this);
    m_timer->setInterval(kBeaconIntervalMs);
    connect(m_timer, &QTimer::timeout, this, [this] { announce(); });
}

LanWorldBeacon::~LanWorldBeacon() { stop(); }

bool LanWorldBeacon::start(quint16 port, const QString &motd, QString *problem) {
    stop();
    if (port == 0) {
        if (problem) *problem = QCoreApplication::translate("Network", "本机映射端口无效");
        return false;
    }
    m_socket = new QUdpSocket(this);
    m_socket->setProxy(QNetworkProxy(QNetworkProxy::NoProxy));
    // setMulticastInterface 只在套接字已绑定时生效，所以先绑到任意 IPv4 地址。
    if (!m_socket->bind(QHostAddress::AnyIPv4, 0)) {
        if (problem) *problem = QCoreApplication::translate("Network", "无法发送局域网广播：%1").arg(m_socket->errorString());
        m_socket->deleteLater();
        m_socket = nullptr;
        return false;
    }
    m_port = port;
    m_motd = motd;
    if (!announce()) {
        if (problem) *problem = QCoreApplication::translate("Network", "无法发送局域网广播：%1").arg(m_socket->errorString());
        stop();
        return false;
    }
    m_timer->start();
    return true;
}

void LanWorldBeacon::stop() {
    m_timer->stop();
    if (m_socket != nullptr) {
        m_socket->close();
        m_socket->deleteLater();
        m_socket = nullptr;
    }
    m_port = 0;
}

bool LanWorldBeacon::isActive() const { return m_socket != nullptr && m_timer->isActive(); }

bool LanWorldBeacon::announce() {
    if (m_socket == nullptr) return false;
    const QByteArray packet = LanDiscovery::encode(m_motd, m_port, true);
    const QHostAddress group(LanDiscovery::multicastAddress());
    const quint16 port = LanDiscovery::multicastPort();
    const QList<QNetworkInterface> interfaces = LanDiscovery::broadcastInterfaces();
    // 一块可用的网卡都没有时退回系统默认出接口，保持原来的行为。
    if (interfaces.isEmpty()) return m_socket->writeDatagram(packet, group, port) == packet.size();
    // 出接口逐块指定：系统默认挑中的常是虚拟网卡（WSL、Hyper-V、Docker），游戏加入多播组的
    // 网卡与它不是同一块时一个包都收不到。同一个套接字发出去的包源端口相同，游戏按
    // 「源地址 + 端口」去重，不会因为发了两块网卡而多出房间。
    bool sent = false;
    for (const QNetworkInterface &iface : interfaces) {
        m_socket->setMulticastInterface(iface);
        sent = m_socket->writeDatagram(packet, group, port) == packet.size() || sent;
    }
    return sent;
}

}  // namespace Network
