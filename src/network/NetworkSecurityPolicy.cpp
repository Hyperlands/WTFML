/**
 * @file NetworkSecurityPolicy.cpp
 * @brief 联机安全默认值的实现：随机凭据、本机端口、EasyTier 配置生成与日志遮盖。
 */

#include <QCoreApplication>
#include "NetworkSecurityPolicy.hpp"

#include <QHostAddress>
#include <QRandomGenerator>
#include <QRegularExpression>
#include <QSet>
#include <QTcpServer>
#include <QUdpSocket>

namespace Network {
namespace {

constexpr int kRpcTokenBytes = 32;
constexpr int kRoomSecretBytes = 32;

/// 十六进制随机串。QRandomGenerator::system() 在 Linux 走 getrandom，Windows 走
/// RtlGenRandom；这里不用全局的 QRandomGenerator，避免可预测的种子序列。
QString randomHex(int bytes) {
    QByteArray raw(bytes, Qt::Uninitialized);
    auto *generator = QRandomGenerator::system();
    for (int i = 0; i < bytes; ++i) {
        raw[i] = static_cast<char>(generator->bounded(256));
    }
    return QString::fromLatin1(raw.toHex());
}

QString escapeToml(const QString &value) {
    QString escaped;
    escaped.reserve(value.size() + 8);
    for (const QChar ch : value) {
        switch (ch.unicode()) {
        case '\\': escaped += QStringLiteral("\\\\"); break;
        case '"': escaped += QStringLiteral("\\\""); break;
        case '\n': escaped += QStringLiteral("\\n"); break;
        case '\r': escaped += QStringLiteral("\\r"); break;
        case '\t': escaped += QStringLiteral("\\t"); break;
        default:
            if (ch.unicode() < 0x20) {
                escaped += QStringLiteral("\\u%1").arg(static_cast<int>(ch.unicode()), 4, 16, QLatin1Char('0'));
            } else {
                escaped += ch;
            }
        }
    }
    return escaped;
}

/// 节点地址只接受 host:port 形式，挡掉把整条命令塞进 peer 的写法。
bool peerUriLooksSafe(const QString &uri) {
    static const QRegularExpression pattern(
        QStringLiteral("^(tcp|udp|wg|ws|wss|quic)://[A-Za-z0-9._\\-:\\[\\]]+$"));
    return pattern.match(uri).hasMatch();
}

}  // namespace

QString NetworkSecurityPolicy::newRpcToken() { return randomHex(kRpcTokenBytes); }

QString NetworkSecurityPolicy::newRoomSecret() { return randomHex(kRoomSecretBytes); }

QString NetworkSecurityPolicy::newRoomCodeSecret() { return randomHex(kRoomSecretBytes / 2); }

bool NetworkSecurityPolicy::secretLooksStrong(const QString &secret) {
    // Scaffolding 的房间密钥是 `XXXX-XXXX`（9 个字符）；旧的长凭据仍然接受。
    if (secret.size() == 9 && secret.at(4) == QLatin1Char('-')) return true;
    if (secret.size() < 32) return false;
    bool hasLower = false;
    bool hasUpper = false;
    bool hasDigit = false;
    for (const QChar ch : secret) {
        if (ch.isLower()) hasLower = true;
        else if (ch.isUpper()) hasUpper = true;
        else if (ch.isDigit()) hasDigit = true;
    }
    // 至少两类字符：全小写的一句话口令即使很长也不算强。
    const int classes = (hasLower ? 1 : 0) + (hasUpper ? 1 : 0) + (hasDigit ? 1 : 0);
    if (classes < 2) return false;
    QSet<QChar> unique;
    for (const QChar ch : secret) unique.insert(ch);
    return unique.size() >= 12;
}

quint16 NetworkSecurityPolicy::pickLoopbackPort(QString *problem) {
    QTcpServer server;
    if (!server.listen(QHostAddress::LocalHost, 0)) {
        if (problem) *problem = QCoreApplication::translate("Network", "本机没有可用的回环端口：%1").arg(server.errorString());
        return 0;
    }
    const quint16 port = server.serverPort();
    server.close();
    return port;
}

quint16 NetworkSecurityPolicy::pickUdpPort(QString *problem) {
    QUdpSocket socket;
    if (!socket.bind(QHostAddress::AnyIPv4, 0)) {
        if (problem) *problem = QCoreApplication::translate("Network", "本机没有可用的 UDP 端口：%1").arg(socket.errorString());
        return 0;
    }
    const quint16 port = socket.localPort();
    socket.close();
    return port;
}

QString NetworkSecurityPolicy::easyTierConfig(const RoomConfig &room, const PolicyOptions &options,
                                              quint16 rpcPort, quint16 listenPort) {
    const QString instance = QStringLiteral("wtfml-") + sanitizedRoomId(room.roomId).left(24);
    QString config;
    config += QStringLiteral("# 由 WTFML 生成，仅用于当前房间；停止时删除。\n");  // i18n-ignore
    config += QStringLiteral("instance_name = %1\n").arg(tomlString(instance));
    // 房主把自己的联机信息端口写进 hostname，房客据此找到协议入口（Scaffolding 约定）。
    const QString hostname = room.centerPort == 0
        ? instance
        : QStringLiteral("scaffolding-mc-server-%1").arg(room.centerPort);
    config += QStringLiteral("hostname = %1\n").arg(tomlString(hostname));
    // 虚拟地址交给引擎分配：房间内自定地址会撞，DHCP 由引擎按网络名协调。
    config += QStringLiteral("dhcp = true\n");
    config += QStringLiteral("rpc_portal = %1\n").arg(tomlString(QStringLiteral("127.0.0.1:%1").arg(rpcPort)));
    // 入站只开虚拟网络自身的 UDP 监听；Minecraft 的 TCP 由游戏进程监听，不由这里转发。
    config += QStringLiteral("listeners = [\"udp://0.0.0.0:%1\"]\n").arg(listenPort);
    config += QStringLiteral("\n[network_identity]\n");
    config += QStringLiteral("network_name = %1\n").arg(tomlString(room.networkName));
    config += QStringLiteral("network_secret = %1\n").arg(tomlString(room.networkSecret));
    for (const QString &peer : room.peers) {
        // http(s) 是发现节点（外部节点），走命令行 -e，不写进 [[peer]]。
        if (peer.startsWith(QStringLiteral("http://")) || peer.startsWith(QStringLiteral("https://"))) continue;
        if (!peerUriLooksSafe(peer)) continue;
        config += QStringLiteral("\n[[peer]]\nuri = %1\n").arg(tomlString(peer));
    }
    config += QStringLiteral("\n[flags]\n");
    if (room.noTun) {
        // 无网卡模式：不需要管理员权限；必须同时关掉 bind_device，否则绑定虚拟 IP 会失败。
        config += QStringLiteral("no_tun = true\n");
        config += QStringLiteral("bind_device = false\n");
    } else {
        config += QStringLiteral("# 虚拟网卡模式：需要管理员权限；无网卡模式见 no_tun。\n");  // i18n-ignore
        config += QStringLiteral("no_tun = false\n");
    }
    config += QStringLiteral("enable_encryption = true\n");
    // 私有模式：不替其他网络握手、不转发不相干流量。
    config += QStringLiteral("private_mode = true\n");
    config += QStringLiteral("enable_quic_proxy = false\n");
    config += QStringLiteral("enable_exit_node = %1\n").arg(options.allowExitNode ? QStringLiteral("true") : QStringLiteral("false"));
    config += QStringLiteral("relay_all_peer_rpc = false\n");
    if (options.allowSubnetProxy) {
        // 放宽子网转发必须由用户确认，生成配置时也不默认写。
        config += QStringLiteral("# 子网转发已显式开启；默认不写 proxy_networks。\n");  // i18n-ignore
    }
    if (!options.allowLanRouting) {
        config += QStringLiteral("# 不配置 LAN 路由：其他节点只能访问本房间分配到的虚拟地址。\n");  // i18n-ignore
    }
    return config;
}

QStringList NetworkSecurityPolicy::easyTierArguments(const RoomConfig &room, const PolicyOptions &options) {
    QStringList args;
    // RPC 门户白名单：即使引擎默认只监听回环，也明确写死，避免版本升级后默认值变化。
    args << QStringLiteral("--rpc-portal-whitelist") << QStringLiteral("127.0.0.1/32");
    // 发现节点：公共节点只用于互相发现，游戏流量仍只走直连。
    for (const QString &peer : room.peers) {
        if (peer.startsWith(QStringLiteral("http://")) || peer.startsWith(QStringLiteral("https://"))) {
            args << QStringLiteral("--external-node") << peer;
        }
    }
    if (options.p2pOnly) {
        // 只允许直连：穿透失败时保连接失败，而不是悄悄走公共数据中继。
        args << QStringLiteral("--p2p-only");
    }
    if (room.noTun) args << QStringLiteral("--no-tun");
    // 端口转发：宿主地址 → 虚拟网目标；参数形如 tcp://127.0.0.1:25600/10.144.0.2:25565。
    for (const PortForwardRule &rule : room.portForwards) {
        if (rule.bindAddr.isEmpty() || rule.dstAddr.isEmpty()) continue;
        const QString proto = rule.proto == QStringLiteral("udp") ? QStringLiteral("udp")
                                                                  : QStringLiteral("tcp");
        args << QStringLiteral("--port-forward")
             << QStringLiteral("%1://%2/%3").arg(proto, rule.bindAddr, rule.dstAddr);
    }
    return args;
}

QString NetworkSecurityPolicy::maskLine(const QString &line, const QStringList &secrets) {
    QString masked = line;
    for (const QString &secret : secrets) {
        if (secret.size() < 8) continue;
        masked.replace(secret, QStringLiteral("***"));
    }
    static const QRegularExpression secretAssignment(
        QStringLiteral("(?i)((?:network_secret|rpc_token|token|secret|password)\\s*[=:]\\s*)(\"[^\"]*\"|\\S+)"));
    masked.replace(secretAssignment, QStringLiteral("\\1***"));
    return masked;
}

bool NetworkSecurityPolicy::containsSecret(const QString &line, const QStringList &secrets) {
    for (const QString &secret : secrets) {
        if (secret.size() >= 8 && line.contains(secret)) return true;
    }
    return false;
}

QString NetworkSecurityPolicy::sanitizedRoomId(const QString &roomId) {
    QString sanitized;
    sanitized.reserve(roomId.size());
    for (const QChar ch : roomId) {
        if (ch.isLetterOrNumber() || ch == QLatin1Char('-') || ch == QLatin1Char('_')) sanitized += ch;
        else sanitized += QLatin1Char('-');
    }
    if (sanitized.isEmpty()) sanitized = QStringLiteral("room");
    return sanitized;
}

QString NetworkSecurityPolicy::tomlString(const QString &value) {
    return QLatin1Char('"') + escapeToml(value) + QLatin1Char('"');
}

}  // namespace Network
