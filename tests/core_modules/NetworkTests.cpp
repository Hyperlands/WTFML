/**
 * @file NetworkTests.cpp
 * @brief 联机兼容层：房间状态机、安全策略与 EasyTier 输出解析的断言。
 *
 * 这些用例不启动真实引擎：命令行输出用实测样本固定下来，两端联调用 FakeBackend，
 * 它在本机回环上照引擎的方式转发连接、按虚拟 IP 报来源。
 */

#include "Support.hpp"

#include "network/EasyTierBackend.hpp"
#include "network/GameRelay.hpp"
#include "network/LanDiscovery.hpp"
#include "network/MultiplayerConfig.hpp"
#include "network/MultiplayerSession.hpp"
#include "network/MultiplayerSessionController.hpp"
#include "network/NetworkManager.hpp"
#include "network/NetworkRoomStore.hpp"
#include "network/NetworkRuntimeManager.hpp"
#include "network/NetworkSecurityPolicy.hpp"
#include "network/NetworkServerBridge.hpp"
#include "network/NetworkServerLink.hpp"
#include "network/NetworkStatusMonitor.hpp"
#include "network/NetworkTypes.hpp"
#include "network/ScaffoldingCode.hpp"
#include "network/ScaffoldingProtocol.hpp"
#include "util/SecretProtector.hpp"
#include "util/ServerPing.hpp"
#include "util/ZipUtil.hpp"

#include <QCryptographicHash>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QEventLoop>
#include <QElapsedTimer>
#include <QSet>
#include <QNetworkInterface>
#include <QNetworkProxy>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QThread>
#include <QTimer>
#include <QUdpSocket>

#include <algorithm>
#include <memory>

namespace {

using Network::EasyTierBackend;
using Network::NetworkRuntimeManager;
using Network::NetworkSecurityPolicy;
using Network::NetworkServerBridge;
using Network::NetworkServerLink;
using Network::ScaffoldingCode;
using Network::ScaffoldingInfoClient;
using Network::ScaffoldingInfoServer;
using Network::ScaffoldingProtocol;

Network::RoomConfig sampleRoom() {
    Network::RoomConfig room;
    room.roomId = QStringLiteral("room-42");
    room.displayName = QStringLiteral("房主");
    room.networkName = QStringLiteral("wtfml-room-42");
    room.networkSecret = NetworkSecurityPolicy::newRoomSecret();
    room.peers = {QStringLiteral("udp://public.easytier.top:11010"),
                  QStringLiteral("tcp://bad uri with spaces")};
    room.maxPeers = 4;
    room.p2pOnly = true;
    return room;
}

void testStateMachine() {
    using Network::NetworkStatusMonitor;
    using Network::RoomState;

    section("N1. 状态机只走表里的边");
    check(NetworkStatusMonitor::isTransitionAllowed(RoomState::Stopped, RoomState::Starting),
          "N1 停止 → 启动");
    check(NetworkStatusMonitor::isTransitionAllowed(RoomState::Starting, RoomState::RpcReady),
          "N1 启动 → RPC 就绪");
    check(NetworkStatusMonitor::isTransitionAllowed(RoomState::NetworkReady, RoomState::P2pEstablished),
          "N1 网络就绪 → P2P 建立");
    check(!NetworkStatusMonitor::isTransitionAllowed(RoomState::Stopped, RoomState::P2pEstablished),
          "N1 停止不能直接跳到 P2P");
    check(!NetworkStatusMonitor::isTransitionAllowed(RoomState::Stopped, RoomState::RelayDetected),
          "N1 停止不能直接跳到中继");

    NetworkStatusMonitor monitor;
    check(monitor.state() == RoomState::Stopped, "N1 新监视器是 Stopped");
    check(!monitor.transitionTo(RoomState::P2pEstablished), "N1 非法迁移被拒绝");
    check(monitor.state() == RoomState::Stopped, "N1 非法迁移不改状态");
    check(monitor.transitionTo(RoomState::Starting), "N1 允许的迁移生效");
}

void testDerive() {
    using Network::NetworkObservation;
    using Network::NetworkStatusMonitor;
    using Network::RoomState;

    section("N2. 观测推导状态");
    NetworkObservation observation;
    check(NetworkStatusMonitor::derive(observation) == RoomState::Stopped, "N2 进程不在 → Stopped");

    observation.processRunning = true;
    check(NetworkStatusMonitor::derive(observation) == RoomState::Starting, "N2 进程在、RPC 没通 → Starting");

    observation.rpcReady = true;
    check(NetworkStatusMonitor::derive(observation) == RoomState::RpcReady, "N2 RPC 通、网络没好 → RpcReady");

    observation.networkReady = true;
    check(NetworkStatusMonitor::derive(observation) == RoomState::NetworkReady, "N2 网络好、没有节点 → NetworkReady");

    observation.peersOnline = 1;
    check(NetworkStatusMonitor::derive(observation) == RoomState::PeerOnline, "N2 有节点、无直连 → PeerOnline");

    observation.peersP2p = 1;
    check(NetworkStatusMonitor::derive(observation) == RoomState::P2pEstablished, "N2 有直连 → P2pEstablished");

    observation.peersP2p = 0;
    observation.dataRelay = true;
    check(NetworkStatusMonitor::derive(observation) == RoomState::RelayDetected, "N2 只有中继 → RelayDetected");
    observation.peersP2p = 1;
    check(NetworkStatusMonitor::derive(observation) == RoomState::RelayDetected, "N2 直连与中继混合时保留中继警告");

    observation.failure = true;
    observation.failureReason = QStringLiteral("引擎退出");
    check(NetworkStatusMonitor::derive(observation) == RoomState::Failed, "N2 失败优先");

    section("N3. 推导结果能落进状态机");
    NetworkStatusMonitor monitor;
    NetworkObservation start;
    start.processRunning = true;
    check(monitor.apply(start) == RoomState::Starting, "N3 从 Stopped 落成 Starting");

    NetworkObservation ready;
    ready.processRunning = true;
    ready.rpcReady = true;
    ready.networkReady = true;
    check(monitor.apply(ready) == RoomState::NetworkReady, "N3 跳到 NetworkReady");
    NetworkStatusMonitor guest;
    guest.apply(start);
    NetworkObservation direct = ready;
    direct.networkReady = false;
    guest.apply(direct);
    direct.networkReady = true;
    direct.peersOnline = 1;
    direct.peersP2p = 1;
    check(guest.apply(direct) == RoomState::P2pEstablished, "N3 房客刚拿到地址就已直连：不卡在 RpcReady");

    NetworkObservation relay;
    relay.processRunning = true;
    relay.rpcReady = true;
    relay.networkReady = true;
    relay.peersOnline = 1;
    relay.dataRelay = true;
    check(monitor.apply(relay) == RoomState::RelayDetected, "N3 中继状态落库");
    check(!monitor.reason().isEmpty(), "N3 带一句原因");
}

void testSecurityPolicy() {
    section("N4. 房间凭据与令牌");
    const QString secret = NetworkSecurityPolicy::newRoomSecret();
    check(secret.size() == 64, "N4 房间凭据是 64 位十六进制", secret.left(4));
    check(NetworkSecurityPolicy::secretLooksStrong(secret), "N4 随机凭据判强");
    check(!NetworkSecurityPolicy::secretLooksStrong(QStringLiteral("123456")), "N4 短口令判弱");
    check(!NetworkSecurityPolicy::secretLooksStrong(QString(40, QLatin1Char('a'))), "N4 单一字符判弱");

    section("N5. 引擎配置");
    const Network::RoomConfig room = sampleRoom();
    const QString config = NetworkSecurityPolicy::easyTierConfig(room, Network::PolicyOptions{}, 45679);
    check(!config.contains(QStringLiteral("rpc_portal")), "N5 RPC 门户不写进配置（2.6.4 不认）");
    check(config.contains(QStringLiteral("tcp_whitelist = [\"0\"]")) &&
              config.contains(QStringLiteral("udp_whitelist = [\"0\"]")),
          "N5 默认不把本机任何端口开给房间");
    Network::RoomConfig hostRoom = room;
    hostRoom.allowedTcpPorts = {43001, 43002};
    check(NetworkSecurityPolicy::easyTierConfig(hostRoom, Network::PolicyOptions{}, 45679)
              .contains(QStringLiteral("tcp_whitelist = [\"43001\", \"43002\"]")),
          "N5 房主只放信息口与中转口");
    check(config.contains(QStringLiteral("[network_identity]")), "N5 有网络凭据段");
    check(config.contains(QStringLiteral("network_secret = \"") + room.networkSecret + QLatin1Char('"')),
          "N5 凭据写进配置");
    check(config.contains(QStringLiteral("udp://0.0.0.0:45679")), "N5 入站监听用房间端口");
    check(config.contains(QStringLiteral("no_tun = false")), "N5 保留虚拟网卡");
    check(config.contains(QStringLiteral("private_mode = true")), "N5 私有模式");
    check(config.contains(QStringLiteral("enable_exit_node = false")), "N5 不做出口节点");
    check(!config.contains(QStringLiteral("proxy_networks")), "N5 默认不转发子网");
    check(config.count(QStringLiteral("[[peer]]")) == 1, "N5 非法 peer 被丢弃");
    check(!config.contains(QStringLiteral("bad uri")), "N5 非法 peer 内容不进配置");

    section("N6. 启动参数不含凭据");
    const QStringList args = NetworkSecurityPolicy::easyTierArguments(room, Network::PolicyOptions{}, 45678);
    const QString joined = args.join(QLatin1Char(' '));
    check(args.contains(QStringLiteral("--p2p-only")), "N6 默认 p2p-only");
    check(args.contains(QStringLiteral("127.0.0.1/32")), "N6 RPC 白名单写死回环");
    check(args.value(args.indexOf(QStringLiteral("--rpc-portal")) + 1) == QStringLiteral("127.0.0.1:45678"),
          "N6 RPC 门户用命令行指定回环端口");
    check(!joined.contains(room.networkSecret), "N6 命令行没有房间凭据");
    check(!joined.contains(room.networkName), "N6 命令行没有网络名");

    section("N23. 无网卡模式");
    Network::RoomConfig tunless = room;
    tunless.noTun = true;
    const QString tunlessConfig = NetworkSecurityPolicy::easyTierConfig(tunless, Network::PolicyOptions{}, 45681);
    check(tunlessConfig.contains(QStringLiteral("no_tun = true")), "N23 配置关掉虚拟网卡");
    check(tunlessConfig.contains(QStringLiteral("bind_device = false")), "N23 同时关掉 bind_device");
    check(!tunlessConfig.contains(QStringLiteral("no_tun = false")), "N23 不残留旧开关");
    const QStringList tunlessArgs = NetworkSecurityPolicy::easyTierArguments(tunless, Network::PolicyOptions{}, 45678);
    check(tunlessArgs.contains(QStringLiteral("--no-tun")), "N23 参数带 --no-tun");
}

void testReviewFixes() {
    section("N31. 2.6.4 接入修正");
    // 房主固定虚拟地址：独自在线时 DHCP 不分配 IP，邀请码生成不出来。
    Network::RoomConfig room = sampleRoom();
    room.staticIpv4 = QStringLiteral("10.144.0.1/24");
    room.peers.clear();
    const QString hostConfig = NetworkSecurityPolicy::easyTierConfig(room, Network::PolicyOptions{}, 45002);
    check(hostConfig.contains(QStringLiteral("ipv4 = \"10.144.0.1/24\"")),
          "N31 房主写死虚拟地址");
    check(!hostConfig.contains(QStringLiteral("dhcp = true")), "N31 房主不走 DHCP");
    Network::RoomConfig guestRoom = room;
    guestRoom.staticIpv4.clear();
    const QString guestConfig = NetworkSecurityPolicy::easyTierConfig(guestRoom, Network::PolicyOptions{}, 45002);
    check(guestConfig.contains(QStringLiteral("dhcp = true")), "N31 房客用 DHCP");

    // 发现节点：--external-node 只能传一次，两个内置节点必须写进 [[peer]]。
    room.peers = {QStringLiteral("https://etnode.zkitefly.eu.org/node1"),
                  QStringLiteral("https://etnode.zkitefly.eu.org/node2"),
                  QStringLiteral("udp://public.easytier.top:11010")};
    const QString discoveryConfig = NetworkSecurityPolicy::easyTierConfig(room, Network::PolicyOptions{}, 45004);
    check(discoveryConfig.count(QStringLiteral("[[peer]]")) == 3 &&
              discoveryConfig.contains(QStringLiteral("uri = \"https://etnode.zkitefly.eu.org/node1\"")) &&
              discoveryConfig.contains(QStringLiteral("uri = \"https://etnode.zkitefly.eu.org/node2\"")),
          "N31 发现节点和普通节点都写进 [[peer]]");
    const QString joinedArgs = NetworkSecurityPolicy::easyTierArguments(room, Network::PolicyOptions{}, 45003).join(QLatin1Char(' '));
    check(!joinedArgs.contains(QStringLiteral("--external-node")), "N31 命令行不再传 --external-node");

    // 固定运行时版本与校验值写在后端。
    const Network::RuntimePackage pkg = Network::NetworkRuntimeManager::defaultPackage();
    QString pkgProblem;
#ifdef Q_OS_LINUX
    const bool platformMatches = pkg.archiveUrl.fileName() == QStringLiteral("easytier-linux-x86_64-v2.6.4.zip") &&
                                 pkg.sizeBytes == 25506523;
#else
    const bool platformMatches = pkg.archiveUrl.fileName() == QStringLiteral("easytier-windows-x86_64-v2.6.4.zip") &&
                                 pkg.sizeBytes == 32657720;
#endif
    check(Network::NetworkRuntimeManager::packageLooksTrusted(pkg, &pkgProblem) &&
              pkg.version == QStringLiteral("v2.6.4") &&
              pkg.sha256.size() == 64 && platformMatches,
          "N31 内置 EasyTier 2.6.4 包（地址、校验值与大小）", pkgProblem);
}

void testMasking() {
    section("N7. 日志遮盖");
    const QString secret = QStringLiteral("0123456789abcdef0123456789abcdef");
    const QString token = QStringLiteral("fedcba9876543210fedcba9876543210");
    const QString masked = NetworkSecurityPolicy::maskLine(
        QStringLiteral("start network_secret=%1 token=%2").arg(secret, token), {secret, token});
    check(!masked.contains(secret), "N7 房间凭据被抹掉");
    check(!masked.contains(token), "N7 令牌被抹掉");
    check(masked.contains(QStringLiteral("start")), "N7 其余内容保留");
    check(NetworkSecurityPolicy::containsSecret(QStringLiteral("x %1").arg(secret), {secret}),
          "N7 泄漏检查能认出来");
    check(!NetworkSecurityPolicy::containsSecret(masked, {secret, token}), "N7 遮盖后不再命中");
    check(NetworkSecurityPolicy::sanitizedRoomId(QStringLiteral("a/b c")) == QStringLiteral("a-b-c"),
          "N7 房间 id 只留安全字符");
}

void testPeerParsing() {
    section("N8. easytier-cli -o json peer 解析（2.6.4 实测输出）");
    // 房客视角：本机一行（cost=Local）、房主一行（直连）。字段与取值照 2.6.4 原样，只删了与解析无关的计数。
    const QByteArray guestView = R"json([
  {"cidr": "10.126.126.2/24", "ipv4": "10.126.126.2", "hostname": "guest-pc", "cost": "Local",
   "lat_ms": "-", "loss_rate": "-", "rx_bytes": "-", "tx_bytes": "-", "tunnel_proto": "-",
   "nat_type": "Symmetric", "id": "3903616679", "version": "2.6.4-8428a89d"},
  {"cidr": "10.126.126.1/24", "ipv4": "10.126.126.1", "hostname": "scaffolding-mc-server-43001", "cost": "p2p",
   "lat_ms": "0.24", "loss_rate": "0.0%", "rx_bytes": "3.00 kB", "tx_bytes": "3.10 kB", "tunnel_proto": "udp",
   "nat_type": "Symmetric", "id": "92819994", "version": "2.6.4-8428a89d"},
  {"cidr": "10.126.126.3/24", "ipv4": "10.126.126.3", "hostname": "far", "cost": "relay(2)",
   "lat_ms": "37.00", "loss_rate": "0.0%", "rx_bytes": "0 B", "tx_bytes": "0 B", "tunnel_proto": "",
   "nat_type": "Unknown", "id": "11", "version": "2.6.4-8428a89d"}
])json";
    Network::NetworkSnapshot snapshot;
    QString problem;
    check(EasyTierBackend::parsePeerJson(guestView, &snapshot, &problem), "N8 认出 JSON 节点表", problem);
    check(snapshot.localVirtualIp == QStringLiteral("10.126.126.2"), "N8 本机行给出虚拟 IP", snapshot.localVirtualIp);
    check(snapshot.peers.size() == 2, "N8 本机行不算成员", QString::number(snapshot.peers.size()));
    if (snapshot.peers.size() == 2) {
        const Network::PeerInfo &host = snapshot.peers.at(0);
        check(host.hostname == QStringLiteral("scaffolding-mc-server-43001"), "N8 成员带 hostname", host.hostname);
        check(host.virtualIp == QStringLiteral("10.126.126.1"), "N8 成员带虚拟 IP");
        check(host.state == Network::PeerState::P2p && !host.relayed, "N8 cost=p2p 记为直连");
        check(host.latencyMs == 0, "N8 延迟按毫秒取整", QString::number(host.latencyMs));
        check(host.natType == QStringLiteral("Symmetric") && snapshot.localNatType == QStringLiteral("Symmetric") &&
                  snapshot.peers[1].natType.isEmpty(),
              "N8 双方 NAT 类型，Unknown 记为空");
        check(host.peerId == QStringLiteral("92819994"), "N8 节点 id");
        check(snapshot.peers.at(1).state == Network::PeerState::Relay && snapshot.peers.at(1).relayed &&
                  snapshot.peers.at(1).latencyMs == 37,
              "N8 cost=relay(N) 记为中继");
    }
    check(snapshot.onlinePeers == 2 && snapshot.p2pPeers == 1 && snapshot.relayActive, "N8 计数与中继标记");
    quint16 centerPort = 0;
    check(ScaffoldingCode::centerPortFromHostname(snapshot.peers.value(0).hostname, &centerPort) &&
              centerPort == 43001,
          "N8 从节点表找到房主的联机信息端口");

    // 房主独自开房、还没分到地址时：本机行 ipv4 为空。
    const QByteArray alone = R"json([{"cidr": "", "ipv4": "", "hostname": "guest-pc", "cost": "Local", "lat_ms": "-",
        "loss_rate": "-", "rx_bytes": "-", "tx_bytes": "-", "tunnel_proto": "-", "nat_type": "Symmetric",
        "id": "3848071179", "version": "2.6.4-8428a89d"}])json";
    Network::NetworkSnapshot empty;
    check(EasyTierBackend::parsePeerJson(alone, &empty, &problem) && empty.localVirtualIp.isEmpty() &&
              empty.peers.isEmpty() && empty.onlinePeers == 0,
          "N8 没分到地址时虚拟 IP 为空、没有成员");
    check(!EasyTierBackend::parsePeerJson(QByteArrayLiteral("| ipv4 | hostname |"), &empty, &problem) &&
              !problem.isEmpty(),
          "N8 表格输出判失败并带原因");
}

void testDiscoveryNodeParsing() {
    // 2.6.4 接一个发现节点时的实际输出：发现节点也是 p2p 一行，只是没有虚拟 IP。
    const QByteArray withNode = R"json([
  {"cidr": "10.144.0.1/24", "ipv4": "10.144.0.1", "hostname": "scaffolding-mc-server-56173", "cost": "Local",
   "lat_ms": "-", "nat_type": "Unknown", "id": "3171186414"},
  {"cidr": "", "ipv4": "", "hostname": "PublicServer_Taihou", "cost": "p2p",
   "lat_ms": "0.36", "nat_type": "Symmetric", "id": "2956145276"}
])json";
    Network::NetworkSnapshot snapshot;
    check(EasyTierBackend::parsePeerJson(withNode, &snapshot) && snapshot.onlinePeers == 0 &&
              snapshot.p2pPeers == 0 && snapshot.localNatType.isEmpty(),
          "N8 公共发现节点不计入在线与直连");
}

void testProxyParsing() {
    section("N9. easytier-cli -o json proxy 解析（2.6.4 实测输出）");
    // 房主视角：两条连游戏口（一条已关）、一条连联机信息口。
    const QByteArray proxy = R"json([
  {"src": "10.126.126.2:50071", "dst": "10.126.126.1:43002", "start_time": "2026-12-20 10:38:55", "state": "Closed", "transport_type": "Tcp"},
  {"src": "10.126.126.2:50060", "dst": "10.126.126.1:43002", "start_time": "2026-12-20 10:38:58", "state": "Connected", "transport_type": "Tcp"},
  {"src": "10.126.126.2:49995", "dst": "10.126.126.1:43001", "start_time": "2026-12-20 10:38:51", "state": "Connected", "transport_type": "Tcp"},
  {"src": "10.126.126.5:40000", "dst": "10.126.126.1:43001", "start_time": "2026-12-20 10:38:59", "state": "ConnectingDst", "transport_type": "Kcp"}
])json";
    check(EasyTierBackend::parseProxySources(proxy, 43002) ==
              QStringList{QStringLiteral("10.126.126.2:50060")},
          "N9 只取没关的连接，带上来源端口");
    check(EasyTierBackend::parseProxySources(proxy, 43001) ==
              QStringList({QStringLiteral("10.126.126.2:49995"), QStringLiteral("10.126.126.5:40000")}),
          "N9 按目标端口筛，KCP 与正在连的也算");
    check(EasyTierBackend::parseProxySources(QByteArrayLiteral("[]"), 43001).isEmpty(), "N9 空表");
}

QString sha256Of(const QString &path) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return {};
    QCryptographicHash hash(QCryptographicHash::Sha256);
    hash.addData(file.readAll());
    return QString::fromLatin1(hash.result().toHex());
}

/// folder 是包里外面套的那层目录；官方压缩包有这一层。
bool makeRuntimeArchive(const QString &archivePath, const QString &workDir, const QByteArray &payload,
                        const QString &folder = QStringLiteral("easytier-windows-x86_64/")) {
    QDir().mkpath(workDir);
    const QString core = QDir(workDir).filePath(NetworkRuntimeManager::coreBinaryName());
    const QString cli = QDir(workDir).filePath(NetworkRuntimeManager::cliBinaryName());
    QFile coreFile(core);
    if (!coreFile.open(QIODevice::WriteOnly)) return false;
    coreFile.write(payload);
    coreFile.close();
    QFile cliFile(cli);
    if (!cliFile.open(QIODevice::WriteOnly)) return false;
    cliFile.write("cli");
    cliFile.close();
    const QList<ZipUtil::ZipSource> entries{
        ZipUtil::ZipSource{folder + NetworkRuntimeManager::coreBinaryName(), core},
        ZipUtil::ZipSource{folder + NetworkRuntimeManager::cliBinaryName(), cli},
    };
    QString error;
    return ZipUtil::createZip(archivePath, entries, &error);
}

void testRuntimeManager() {
    using Network::NetworkRuntimeManager;
    using Network::RuntimePackage;

    section("N10. 运行时包可信判据");
    QString problem;
    RuntimePackage package;
    package.version = QStringLiteral("v2.4.5");
    package.sha256 = QString(64, QLatin1Char('a'));
    package.archiveUrl = QUrl(QStringLiteral(
        "https://github.com/EasyTier/EasyTier/releases/download/v2.4.5/easytier.zip"));
    check(NetworkRuntimeManager::packageLooksTrusted(package, &problem), "N10 https + 可信主机放行");

    RuntimePackage bad = package;
    bad.archiveUrl = QUrl(QStringLiteral("http://github.com/easytier.zip"));
    check(!NetworkRuntimeManager::packageLooksTrusted(bad, &problem), "N10 拒绝 http");
    bad = package;
    bad.archiveUrl = QUrl(QStringLiteral("https://evil.example.com/easytier.zip"));
    check(!NetworkRuntimeManager::packageLooksTrusted(bad, &problem), "N10 拒绝非白名单主机");
    bad = package;
    bad.sha256 = QStringLiteral("not-a-sha");
    check(!NetworkRuntimeManager::packageLooksTrusted(bad, &problem), "N10 拒绝坏校验值");
    bad = package;
    bad.version = QStringLiteral("../etc");
    check(!NetworkRuntimeManager::packageLooksTrusted(bad, &problem), "N10 拒绝可疑版本号");
    check(NetworkRuntimeManager::coreBinaryName().startsWith(QStringLiteral("easytier-core")),
          "N10 平台二进制名");

    section("N11. 校验、发布与回滚");
    QTemporaryDir fixture;
    check(fixture.isValid(), "N11 夹具目录");
    if (!fixture.isValid()) return;
    const QString root = fixture.filePath("runtime");
    NetworkRuntimeManager manager(root);

    const QString zip1 = fixture.filePath("v1.zip");
    check(makeRuntimeArchive(zip1, fixture.filePath("pkg1"), QByteArray("core-v1")), "N11 造出 v1 包");
    const QString sha1 = sha256Of(zip1);
    check(NetworkRuntimeManager::verifySha256(zip1, sha1), "N11 SHA-256 校验一致");
    check(!NetworkRuntimeManager::verifySha256(zip1, QString(64, QLatin1Char('0'))), "N11 错误校验值被拒");

    RuntimePackage first;
    first.version = QStringLiteral("v1.0.0");
    first.sha256 = sha1;
    check(manager.installFromArchive(zip1, first, &problem), "N11 安装 v1", problem);
    Network::InstalledRuntime installed = manager.current(&problem);
    check(installed.valid && installed.version == QStringLiteral("v1.0.0"), "N11 当前是 v1", problem);
    check(QFileInfo::exists(installed.coreBinary), "N11 运行时二进制落盘");
    const QString badRuntimeDir = QDir(root).filePath(QStringLiteral("vbad"));
    QDir().mkpath(badRuntimeDir);
    QFile badManifest(QDir(badRuntimeDir).filePath(QStringLiteral("runtime.json")));
    check(badManifest.open(QIODevice::WriteOnly), "N11 能写入恶意运行时清单夹具");
    badManifest.write(R"({"version":"vbad","archive_sha256":"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa","core":"../v1.0.0/easytier-core"})");
    badManifest.close();
    check(!manager.byVersion(QStringLiteral("vbad")).valid, "N11 运行时清单不能把程序路径带出版本目录");

    // 篡改压缩包：校验值对不上时必须拒绝，且不能动已经装好的版本。
    bool tamperedOk = false;
    {
        QFile tampered(zip1);
        tamperedOk = tampered.open(QIODevice::ReadWrite);
        QByteArray bytes = tamperedOk ? tampered.readAll() : QByteArray();
        if (!bytes.isEmpty()) {
            bytes[bytes.size() - 1] = static_cast<char>(bytes.at(bytes.size() - 1) ^ 0x1);
            tampered.seek(0);
            tampered.write(bytes);
        }
    }
    check(tamperedOk, "N11 能读到待篡改的包");
    RuntimePackage second;
    second.version = QStringLiteral("v2.0.0");
    second.sha256 = sha1;
    check(!manager.installFromArchive(zip1, second, &problem), "N11 篡改包被拒");
    check(manager.current().version == QStringLiteral("v1.0.0"), "N11 失败不动现有版本");

    const QString zip2 = fixture.filePath("v2.zip");
    check(makeRuntimeArchive(zip2, fixture.filePath("pkg2"), QByteArray("core-v2"), QString()), "N11 造出不套目录的 v2 包");
    RuntimePackage third;
    third.version = QStringLiteral("v2.0.0");
    third.sha256 = sha256Of(zip2);
    check(manager.installFromArchive(zip2, third, &problem), "N11 安装 v2", problem);
    check(manager.current().version == QStringLiteral("v2.0.0"), "N11 当前是 v2");
    check(manager.versions() == QStringList({QStringLiteral("v1.0.0"), QStringLiteral("v2.0.0")}),
          "N11 两个版本都在盘上");
    check(QDir(root).entryList({QStringLiteral(".staging-*")}, QDir::Dirs | QDir::Hidden).isEmpty(), "N11 不留暂存目录");

    check(manager.rollback(&problem), "N11 回滚到上一版", problem);
    check(manager.current().version == QStringLiteral("v1.0.0"), "N11 回滚后当前是 v1");
    installed = manager.current();
    for (const auto &path : {installed.coreBinary, installed.cliBinary}) {
        QFile binary(path);
        if (!binary.open(QIODevice::ReadWrite)) {
            check(false, "N11 可读写测试组件");
            continue;
        }
        const QByteArray bytes = binary.readAll();
        binary.seek(0);
        binary.write(QByteArray(bytes.size(), '!'));
        binary.close();
        check(!manager.byVersion(installed.version).valid && manager.current().version != installed.version,
              "N11 同长度替换的程序不可启动");
        check(binary.open(QIODevice::WriteOnly) && binary.write(bytes) == bytes.size(), "N11 放回测试组件");
    }
}

void testRoomStore() {
    using Network::NetworkRoomStore;
    using Network::RoomHistoryEntry;
    using Network::RoomRecord;

    section("N12. 房间表与邀请码");
    QTemporaryDir fixture;
    check(fixture.isValid(), "N12 夹具目录");
    if (!fixture.isValid()) return;
    const QString root = fixture.filePath("network");
    NetworkRoomStore store(root);
    QString problem;

    RoomRecord room;
    room.roomId = QStringLiteral("room-a");
    room.displayName = QStringLiteral("房主");
    room.networkName = QStringLiteral("wtfml-room-a");
    room.networkSecret = NetworkSecurityPolicy::newRoomSecret();
    room.maxPeers = 4;
    room.p2pOnly = true;
    room.createdAt = QDateTime::currentDateTimeUtc();
    check(store.upsertRoom(room, &problem), "N12 写入房间", problem);
    check(QFileInfo::exists(QDir(root).filePath(QStringLiteral("rooms.json"))), "N12 房间表落盘");
    QFile storedRooms(QDir(root).filePath(QStringLiteral("rooms.json")));
    check(storedRooms.open(QIODevice::ReadOnly), "N12 能读取房间表文件");
    const QByteArray storedBytes = storedRooms.readAll();
    check(!storedBytes.contains(room.networkSecret.toUtf8()) &&
              storedBytes.contains(QByteArrayLiteral("network_secret_protected")),
          "N12 房间凭据不以明文写入");
    storedRooms.close();

    NetworkRoomStore reloaded(root);
    check(reloaded.load(&problem), "N12 重新加载", problem);
    check(reloaded.room(QStringLiteral("room-a")).networkName == QStringLiteral("wtfml-room-a"),
          "N12 房间内容一致");
    check(reloaded.room(QStringLiteral("room-a")).networkSecret == room.networkSecret, "N12 凭据往返一致");

    // 旧 8 位邀请码已删除：邀请码只走 Scaffolding 的 U/ 房间码（见 N14）。
    check(reloaded.removeRoom(QStringLiteral("room-a"), &problem), "N12 删除房间", problem);
    check(reloaded.rooms().isEmpty(), "N12 房间已删");

    const auto parsed = Network::ScaffoldingCode::parse(Network::ScaffoldingCode::generate());
    const QString oldId = QStringLiteral("room-") + QString(parsed.networkSecret).remove(QLatin1Char('-'));
    const auto oldBlob = SecretProtector::protect(parsed.networkSecret.toUtf8(), QByteArrayLiteral("WTFML-NETWORK-SECRET/1"));
    QJsonObject legacy{{QStringLiteral("guest"), true}, {QStringLiteral("room_id"), oldId},
                       {QStringLiteral("network_name"), parsed.networkName},
                       {QStringLiteral("invite_code"), parsed.code},
                       {QStringLiteral("network_secret_protected"), QString::fromLatin1(oldBlob.toBase64())}};
    const auto writeFixture = [](QFile &file, const QByteArray &bytes) {
        if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) return false;
        const bool ok = file.write(bytes) == bytes.size();
        file.close();
        return ok;
    };
    const auto contents = [](QFile &file) {
        if (!file.open(QIODevice::ReadOnly)) return QByteArray{};
        const auto data = file.readAll();
        file.close();
        return data;
    };
    QFile oldHistory(QDir(root).filePath(QStringLiteral("history.json")));
    const auto logBytes = QJsonDocument(QJsonArray{QJsonObject{{QStringLiteral("room_id"), oldId}}}).toJson();
    const auto tableBytes = [&legacy] {
        return QJsonDocument(QJsonObject{{QStringLiteral("rooms"), QJsonArray{legacy}}}).toJson();
    };
    check(writeFixture(storedRooms, tableBytes()) && writeFixture(oldHistory, logBytes) && reloaded.load(&problem),
          "N12 旧房客记录和历史一起迁移", problem);
    const auto migrated = reloaded.rooms().value(0);
    const auto migratedBytes = contents(storedRooms);
    check(migrated.roomId.startsWith(QStringLiteral("guest-")) && migrated.inviteCode == parsed.code &&
              reloaded.history().value(0).roomId == migrated.roomId &&
              !migratedBytes.contains(parsed.code.toUtf8()) && !migratedBytes.contains(parsed.networkName.toUtf8()) &&
              !migratedBytes.contains(parsed.networkSecret.toUtf8()) && !migratedBytes.contains(oldId.toUtf8()) &&
              !contents(oldHistory).contains(oldId.toUtf8()), "N12 房客标识不再泄漏凭据，历史仍关联房间");
    check(writeFixture(oldHistory, logBytes) && reloaded.load(&problem) &&
              reloaded.history().value(0).roomId == migrated.roomId, "N12 两次写入间中断后重试仍能关联");
    check(writeFixture(oldHistory, QByteArrayLiteral("[")) && !reloaded.load(&problem) &&
              !reloaded.save(&problem) && contents(oldHistory) == QByteArrayLiteral("[") &&
              contents(storedRooms) == migratedBytes, "N12 历史损坏不覆盖原文件");
    legacy.insert(QStringLiteral("network_secret_protected"), QStringLiteral("invalid"));
    legacy.insert(QStringLiteral("network_secret"), parsed.networkSecret);
    check(writeFixture(oldHistory, logBytes) && writeFixture(storedRooms, tableBytes()) &&
              !reloaded.load(&problem) && !reloaded.upsertRoom(room, &problem) &&
              reloaded.room(migrated.roomId).inviteCode == parsed.code && contents(storedRooms) == tableBytes() &&
              contents(oldHistory) == logBytes, "N12 解密失败不退回明文，不丢原文件和已加载记录");

    section("N13. 历史记录上限");
    for (int i = 0; i < 210; ++i) {
        RoomHistoryEntry entry;
        entry.roomId = QStringLiteral("room-a");
        entry.startedAt = QDateTime::currentDateTimeUtc();
        entry.endedAt = entry.startedAt.addSecs(60);
        entry.peerCount = i % 4;
        entry.result = i % 2 == 0 ? QStringLiteral("stopped") : QStringLiteral("relayed");
        store.appendHistory(entry);
    }
    check(store.history(50).size() == 50, "N13 取最近 50 条");
    check(store.history(1000).size() == 200, "N13 总条数封顶 200");
    check(store.history(1).first().roomId == QStringLiteral("room-a"), "N13 历史内容保留");
}

/// 假后端：状态和快照由用例推；端口转发照引擎的方式在本机回环上做真的，并按虚拟 IP 报来源。
class FakeBackend final : public Network::NetworkBackend {
public:
    ~FakeBackend() override { FakeBackend::stop(); }

    Network::EngineKind kind() const override { return Network::EngineKind::EasyTier; }
    bool start(const Network::RoomConfig &config, QString *) override {
        m_config = config;
        m_running = true;
        for (const quint16 port : config.allowedTcpPorts) openPorts().insert(port);
        emit stateChanged(Network::RoomState::Starting);
        return true;
    }
    void stop() override {
        m_running = false;
        qDeleteAll(m_forwards);
        m_forwards.clear();
        for (const quint16 port : m_config.allowedTcpPorts) openPorts().remove(port);
        emit stateChanged(Network::RoomState::Stopped);
    }
    Network::NetworkSnapshot snapshot() const override { return m_snapshot; }
    bool processRunning() const override { return m_running; }

    void addPortForward(const Network::PortForwardRule &rule,
                        std::function<void(bool, const QString &)> done) override {
        auto *listener = new QTcpServer(this);
        const quint16 target = portOf(rule.dstAddr);
        const bool ok = listener->listen(QHostAddress::LocalHost, portOf(rule.bindAddr));
        QTimer::singleShot(0, this, [done, ok] { done(ok, ok ? QString() : QStringLiteral("bind failed")); });
        if (!ok) {
            delete listener;
            return;
        }
        // 引擎每加一条转发，已有转发上的连接都会断。
        for (QTcpServer *other : std::as_const(m_forwards)) {
            for (QTcpSocket *socket : other->findChildren<QTcpSocket *>(Qt::FindDirectChildrenOnly)) socket->abort();
        }
        m_forwards.insert(rule.bindAddr, listener);
        QObject::connect(listener, &QTcpServer::newConnection, listener, [this, listener, target] {
            QTcpSocket *local = listener->nextPendingConnection();
            if (!openPorts().contains(target)) return;  // 白名单外：连上了也没有应答，和引擎一样
            auto *remote = new QTcpSocket(local);
            const QString source =
                QStringLiteral("%1:%2").arg(m_snapshot.localVirtualIp).arg(local->peerPort());
            live()[target].append(source);
            QObject::connect(local, &QObject::destroyed, [target, source] { live()[target].removeOne(source); });
            QObject::connect(remote, &QTcpSocket::connected, local, [local, remote] { remote->write(local->readAll()); });
            QObject::connect(local, &QTcpSocket::readyRead, remote, [local, remote] {
                if (remote->state() == QAbstractSocket::ConnectedState) remote->write(local->readAll());
            });
            QObject::connect(remote, &QTcpSocket::readyRead, local, [local, remote] { local->write(remote->readAll()); });
            QObject::connect(remote, &QTcpSocket::disconnected, local, &QTcpSocket::disconnectFromHost);
            QObject::connect(local, &QTcpSocket::disconnected, local, &QObject::deleteLater);
            remote->connectToHost(QHostAddress::LocalHost, target);
            // 对端引擎没了：连接不会断开，只是再也没有应答。
            auto *watch = new QTimer(remote);
            QObject::connect(watch, &QTimer::timeout, remote, [remote, target] {
                if (!openPorts().contains(target)) remote->disconnect(), remote->abort();
            });
            watch->start(20);
        });
    }
    void removePortForward(const Network::PortForwardRule &rule, std::function<void()> done) override {
        delete m_forwards.take(rule.bindAddr);
        QTimer::singleShot(0, this, done);
    }
    void inboundSources(quint16 port, std::function<void(bool, const QStringList &)> done) override {
        QTimer::singleShot(0, this, [port, done] { done(true, live().value(port)); });
    }

    /// 不归任何假引擎管的端口（陶瓦房主那边）也放行。
    static void allow(const QList<quint16> &ports) {
        for (const quint16 port : ports) openPorts().insert(port);
    }

    void push(const Network::NetworkSnapshot &snapshot) {
        m_snapshot = snapshot;
        emit stateChanged(snapshot.state);
        emit snapshotChanged(snapshot);
    }
    Network::RoomConfig config() const { return m_config; }

private:
    static quint16 portOf(const QString &address) { return address.section(QLatin1Char(':'), 1).toUShort(); }
    /// 全网共用：房主白名单里的端口，以及每个端口上现有连接的来源。
    static QSet<quint16> &openPorts() {
        static QSet<quint16> ports;
        return ports;
    }
    static QHash<quint16, QStringList> &live() {
        static QHash<quint16, QStringList> table;
        return table;
    }

    bool m_running = false;
    Network::RoomConfig m_config;
    Network::NetworkSnapshot m_snapshot;
    QHash<QString, QTcpServer *> m_forwards;
};

template <typename Condition>
bool waitFor(Condition condition, int timeoutMs) {
    QElapsedTimer clock;
    clock.start();
    while (!condition() && clock.elapsed() < timeoutMs) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        QThread::msleep(2);
    }
    return condition();
}

void testScaffoldingCode() {
    section("N14. Scaffolding 房间码");
    QString problem;
    const QString code = ScaffoldingCode::generate(&problem);
    check(!code.isEmpty(), "N14 生成房间码", problem);
    check(ScaffoldingCode::validate(code, &problem), "N14 生成的码通过校验", problem);
    check(code.startsWith(QStringLiteral("U/")), "N14 码以 U/ 开头", code);
    check(code.size() == 21, "N14 码形如 U/NNNN-NNNN-SSSS-SSSS", code);

    const Network::ScaffoldingRoom parsed = ScaffoldingCode::parse(code, &problem);
    check(parsed.networkName.startsWith(QStringLiteral("scaffolding-mc-")), "N14 网络名前缀", parsed.networkName);
    check(parsed.networkName.size() == 24, "N14 网络名长度", parsed.networkName);
    check(parsed.networkSecret.size() == 9 && parsed.networkSecret.at(4) == QLatin1Char('-'),
          "N14 密钥是 XXXX-XXXX", parsed.networkSecret);

    check(ScaffoldingCode::centerHostname(25565) == QStringLiteral("scaffolding-mc-server-25565"),
          "N14 hostname 带端口");
    quint16 port = 0;
    check(ScaffoldingCode::centerPortFromHostname(QStringLiteral("scaffolding-mc-server-25565"), &port) &&
              port == 25565,
          "N14 从 hostname 解出端口");
    check(!ScaffoldingCode::centerPortFromHostname(QStringLiteral("scaffolding-mc-server-80"), &port),
          "N14 拒绝越界端口");

    bool allValid = true;
    for (int i = 0; i < 100; ++i) allValid = allValid && ScaffoldingCode::validate(ScaffoldingCode::generate());
    check(allValid, "N14 连续生成的码都满足整除约束");

    // 把第一个符号换成下一个：33^0 = 1，余数必变，整除约束一定被破坏。
    static const QString alphabet = QStringLiteral("0123456789ABCDEFGHJKLMNPQRSTUVWXYZ");
    QString broken = code;
    const QChar first = broken.at(2);
    broken[2] = alphabet.at((alphabet.indexOf(first) + 1) % alphabet.size());
    check(!ScaffoldingCode::validate(broken, &problem), "N14 改一个符号后校验失败");

    check(!ScaffoldingCode::validate(QStringLiteral("U/ABC"), &problem), "N14 太短的码被拒");
    check(!ScaffoldingCode::validate(QStringLiteral("X/ABCD-EFGH-JKLM-NPQR"), &problem), "N14 前缀不对被拒");

    // Scaffolding 协议文档里的例码：符号表 34 个、按 34 进制小端读整数、对 7 整除。
    // 按 33 算余数是 1（旧实现会拒掉陶瓦生成的约 6/7 的码），按 34 算才是 0。
    check(ScaffoldingCode::validate(QStringLiteral("YNZEU61D2206HXRG"), &problem),
          "N14 协议例码按 34 进制通过校验", problem);
}

void testScaffoldingProtocol() {
    section("N19. 联机信息协议");
    QString problem;
    QByteArray buffer = ScaffoldingProtocol::encodeRequest(QByteArrayLiteral("c:ping"), QByteArrayLiteral("hi"));
    Network::ScaffoldingRequest request;
    check(ScaffoldingProtocol::takeRequest(buffer, &request, &problem), "N19 解出请求帧", problem);
    check(request.type == QByteArrayLiteral("c:ping") && request.body == QByteArrayLiteral("hi"),
          "N19 类型与正文");
    check(buffer.isEmpty(), "N19 一帧正好消费完");

    Network::SharedRoom room;
    room.roomName = QStringLiteral("周末\n房间");
    room.worldName = QStringLiteral("甲");
    room.game.loader = QStringLiteral("Fabric");
    room.ready = true;
    room.members.insert(QStringLiteral("10.144.0.2"), QStringLiteral("Alex"));
    Network::GuestAccess access = Network::GuestAccess::Closed;
    Network::SharedRoom decoded;
    check(ScaffoldingProtocol::decodeRoom(ScaffoldingProtocol::encodeRoom(Network::GuestAccess::Member, room), &access,
                                          &decoded) &&
              access == Network::GuestAccess::Member && decoded.complete && decoded.ready &&
              decoded.roomName == QStringLiteral("周末房间") && decoded.game.loader == QStringLiteral("Fabric") &&
              decoded.members == room.members,
          "N19 房间内容往返，控制字符去掉", decoded.roomName);
    check(!decoded.players, "N19 旧版房间没有服务端在线名单");
    room.players = Network::ServerPopulation::fromSample(4, 20, {"Sam", "sam", "<b>not a player</b>", "李四"});
    check(ScaffoldingProtocol::decodeRoom(ScaffoldingProtocol::encodeRoom(Network::GuestAccess::Member, room),
                                          &access, &decoded) && decoded.players == room.players &&
              decoded.players->online == 4 && decoded.players->names.size() == 2,
          "N19 在线数和公开名单分别传输，忽略重复名字与宣传文案");
    const QByteArray pending = ScaffoldingProtocol::encodeRoom(Network::GuestAccess::Pending, room);
    check(!pending.contains("Fabric") && !pending.contains("Alex") && !pending.contains("players") &&
              !pending.contains("Sam"), "N19 没被接纳的人看不到房间内容和服务端名单");
    check(!ScaffoldingProtocol::decodeRoom(QByteArrayLiteral("{\"access\":\"???\"}"), &access, &decoded),
          "N19 认不出的态度被拒");
    const QByteArray reset = ScaffoldingProtocol::encodeRoom(Network::GuestAccess::Reset, room);
    check(reset.contains("\"access\":\"reset\"") && ScaffoldingProtocol::decodeRoom(reset, &access, &decoded) &&
              access == Network::GuestAccess::Reset && decoded.roomName.isEmpty() && decoded.members.isEmpty(),
          "N19 重置邀请码的态度能编码与解码，不带房间内容");
}

/// 一个直接连信息服务的 WTFML 房客，machine_id 可以各不相同。
struct TestGuest {
    ScaffoldingInfoClient client;
    QList<Network::GuestAccess> access;
    Network::SharedRoom room;
    quint16 port = 0;

    TestGuest() {
        QObject::connect(&client, &ScaffoldingInfoClient::accessChanged,
                         [this](Network::GuestAccess value) { access << value; });
        QObject::connect(&client, &ScaffoldingInfoClient::roomReceived,
                         [this](const Network::SharedRoom &value) { room = value; });
        QObject::connect(&client, &ScaffoldingInfoClient::serverPortResolved, [this](quint16 value) { port = value; });
    }
    void join(quint16 serverPort, const QString &name, const QString &machine) {
        access.clear();
        port = 0;
        client.connectTo(QStringLiteral("127.0.0.1"), serverPort, name, machine);
    }
    bool is(Network::GuestAccess value) const { return !access.isEmpty() && access.last() == value; }
};

/// 陶瓦房客：只发标准请求，返回收到的应答帧；被断开时停下。
QList<std::pair<quint8, QByteArray>> terracotta(quint16 port, const QList<QByteArray> &types, bool *dropped) {
    QTcpSocket socket;
    socket.connectToHost(QHostAddress::LocalHost, port);
    waitFor([&] { return socket.state() == QAbstractSocket::ConnectedState; }, 2000);
    for (const QByteArray &type : types) {
        socket.write(ScaffoldingProtocol::encodeRequest(
            type, type == "c:player_ping" ? QByteArrayLiteral("{\"name\":\"Terra\",\"machine_id\":\"t1\",\"vendor\":\"Terracotta\"}")
                                          : QByteArrayLiteral("x")));
    }
    QByteArray buffer;
    QList<std::pair<quint8, QByteArray>> frames;
    waitFor([&] {
        buffer += socket.readAll();
        quint8 status = 0;
        QByteArray body;
        while (ScaffoldingProtocol::takeResponse(buffer, &status, &body)) frames.append({status, body});
        return frames.size() >= types.size() || socket.state() == QAbstractSocket::UnconnectedState;
    }, 3000);
    *dropped = socket.state() == QAbstractSocket::UnconnectedState;
    return frames;
}

void testInfoServer() {
    using Network::GuestAccess;
    const QString sameRoom = ScaffoldingProtocol::localMachineId(QStringLiteral("room-a"));
    check(sameRoom.size() == 64 && sameRoom == ScaffoldingProtocol::localMachineId(QStringLiteral("room-a")) &&
              sameRoom != ScaffoldingProtocol::localMachineId(QStringLiteral("room-b")) &&
              ScaffoldingProtocol::localMachineId({}) != ScaffoldingProtocol::localMachineId({}),
          "#521 同房重连标识稳定，换房或缺少房间身份时不复用");
    section("N34. 信息服务：认人、满员、踢出、拉黑与陶瓦兼容");
    QString problem;
    ScaffoldingInfoServer server;
    check(server.start(QStringLiteral("127.0.0.1"), &problem), "N34 服务监听", problem);
    // 用例自己决定连接表里有什么。断开的连接故意一直留着：引擎的表就是这样，不该影响认人。
    QStringList sources;
    int sourcePort = 50000;
    const auto dialFrom = [&](const QString &ip) { sources << QStringLiteral("%1:%2").arg(ip).arg(++sourcePort); };
    server.setSourceLookup([&sources](quint16, std::function<void(bool, const QStringList &)> done) {
        QTimer::singleShot(0, [&sources, done] { done(true, sources); });
    });
    Network::SharedRoom room;
    room.hostName = QStringLiteral("房主");
    room.roomName = QStringLiteral("周末房间");
    server.setRoom(room);
    server.setMaxGuests(2);
    const QString a = QStringLiteral("10.144.0.2"), b = QStringLiteral("10.144.0.3"), c = QStringLiteral("10.144.0.4");

    TestGuest alex, blake, casey;
    dialFrom(a);
    alex.join(server.infoPort(), QStringLiteral("Alex"), QStringLiteral("m-a"));
    check(waitFor([&] { return alex.is(GuestAccess::Member) && alex.room.complete; }, 3000) &&
              alex.room.hostName == QStringLiteral("房主") && !alex.room.ready,
          "N34 接纳并拿到房间内容");
    waitFor([] { return false; }, 1500);
    check(alex.port == 0, "N34 房主没开世界时不给端口");
    server.setServerPort(25566);
    check(waitFor([&] { return alex.port != 0 && alex.room.ready; }, 3000) && alex.port == server.gatePort(),
          "N34 开了世界后推送并给出中转口，不暴露真实端口");
    server.setServerPort(25567);
    room.worldName = QStringLiteral("乙");
    server.setRoom(room);
    check(waitFor([&] { return alex.room.worldName == QStringLiteral("乙"); }, 1000) && alex.port == server.gatePort(),
          "N34 房主换世界：内容即时更新，中转口不变");

    // 两个人同一瞬间连进来，连接表里分不清：只留一条，另一条重连后也能对上。
    dialFrom(b);
    dialFrom(c);
    blake.join(server.infoPort(), QStringLiteral("Blake"), QStringLiteral("m-b"));
    casey.join(server.infoPort(), QStringLiteral("Casey"), QStringLiteral("m-c"));
    waitFor([] { return false; }, 700);
    check(!blake.is(GuestAccess::Member) && !casey.is(GuestAccess::Member) && server.members().size() == 1,
          "N34 分不清时谁都不放行");
    sources.removeLast();  // 被断开的那条还没认领，会从表里消失
    check(waitFor([&] { return server.members().value(b) == QStringLiteral("Blake"); }, 3000), "N34 剩下的对上了人");
    dialFrom(c);
    check(waitFor([&] { return casey.is(GuestAccess::Full); }, 6000), "N34 满员的人收到「已满」");
    check(waitFor([&] { return alex.room.members.value(b) == QStringLiteral("Blake"); }, 1000),
          "N34 成员表带名字推给其他人");

    server.kick(b);
    check(waitFor([&] { return blake.is(GuestAccess::Kicked); }, 1000) && !server.members().contains(b),
          "N34 踢出即时送达");
    dialFrom(b);
    blake.join(server.infoPort(), QStringLiteral("Blake"), QStringLiteral("m-b"));
    check(waitFor([&] { return !blake.access.isEmpty(); }, 3000) && blake.is(GuestAccess::Kicked),
          "N34 没离开虚拟网就重连：仍是被踢出");
    server.noteNodes({{a, QStringLiteral("1")}, {b, QStringLiteral("2")}, {c, QStringLiteral("3")}});
    server.noteNodes({{a, QStringLiteral("1")}, {b, QStringLiteral("22")}, {c, QStringLiteral("3")}});
    dialFrom(b);
    blake.join(server.infoPort(), QStringLiteral("Blake"), QStringLiteral("m-b"));
    check(waitFor([&] { return blake.is(GuestAccess::Member); }, 3000), "N34 离开再进来可以重新加入");
    const QString temporary = QStringLiteral("10.126.126.1");
    server.noteNodes({{a, QStringLiteral("1")}, {temporary, QStringLiteral("22")}, {c, QStringLiteral("3")}});
    dialFrom(temporary);
    blake.join(server.infoPort(), QStringLiteral("Blake"), QStringLiteral("m-b"));
    waitFor([&] { return blake.is(GuestAccess::Member); }, 6000);
    server.kick(temporary);
    waitFor([&] { return blake.is(GuestAccess::Kicked); }, 1000);
    server.noteNodes({{a, QStringLiteral("1")}, {b, QStringLiteral("22")}, {c, QStringLiteral("3")}});
    dialFrom(b);
    blake.join(server.infoPort(), QStringLiteral("Blake"), QStringLiteral("m-b"));
    check(waitFor([&] { return !blake.access.isEmpty(); }, 3000) && blake.is(GuestAccess::Kicked),
          "N34 在临时地址上被踢，换回原来的地址仍是被踢出");
    server.noteNodes({{a, QStringLiteral("1")}, {b, QStringLiteral("23")}, {c, QStringLiteral("3")}});
    dialFrom(b);
    blake.join(server.infoPort(), QStringLiteral("Blake"), QStringLiteral("m-b"));
    check(waitFor([&] { return blake.is(GuestAccess::Member); }, 3000), "N34 重新联网后可以再加入");
    server.ban(b);
    check(waitFor([&] { return blake.is(GuestAccess::Banned); }, 1000), "N34 拉黑即时送达",
          QStringLiteral("%1 %2").arg(blake.access.size()).arg(blake.access.isEmpty() ? -1 : int(blake.access.last())));
    dialFrom(c);
    blake.join(server.infoPort(), QStringLiteral("Blake"), QStringLiteral("m-b"));
    check(waitFor([&] { return !blake.access.isEmpty(); }, 3000) && blake.is(GuestAccess::Banned),
          "N34 换了虚拟 IP 也认得出被拉黑的机器");
    dialFrom(c);
    casey.join(server.infoPort(), QStringLiteral("Casey"), QStringLiteral("m-c"));
    check(waitFor([&] { return casey.is(GuestAccess::Member); }, 3000), "N34 别人拿到这个 IP 不受牵连");
    casey.client.stop();
    check(waitFor([&] { return server.members().size() == 1; }, 2000), "N34 离开后从成员里去掉");

    // Casey 崩溃：连接还挂着但没有心跳，随后换了虚拟 IP 重来。房间已满，占着名额的是他自己的旧连接。
    server.noteNodes({{a, QStringLiteral("1")}, {b, QStringLiteral("222")}, {c, QStringLiteral("3")}});
    QTcpSocket crashed;
    dialFrom(c);
    crashed.connectToHost(QHostAddress::LocalHost, server.infoPort());
    crashed.write(ScaffoldingProtocol::encodeRequest(
        "c:player_ping", "{\"name\":\"Casey\",\"machine_id\":\"m-c\",\"vendor\":\"WTFML\"}"));
    check(waitFor([&] { return server.members().size() == 2; }, 2000), "N34 Casey 回来了");
    TestGuest twin;
    dialFrom(b);
    twin.join(server.infoPort(), QStringLiteral("Casey"), QStringLiteral("m-c"));
    check(waitFor([&] { return twin.is(GuestAccess::Full); }, 2000), "N34 旧连接还活着时，同一个启动器开第二份照样算满员");
    waitFor([] { return false; }, 3200);  // 超过死连接的 3 秒门槛
    dialFrom(b);
    twin.join(server.infoPort(), QStringLiteral("Casey"), QStringLiteral("m-c"));
    check(waitFor([&] { return twin.is(GuestAccess::Member); }, 2000) &&
              waitFor([&] { return !server.members().contains(c); }, 2000),
          "N34 旧连接没了心跳：重连的人进得来，旧的清掉");
    twin.client.stop();
    waitFor([&] { return server.members().size() == 1; }, 2000);

    bool dropped = false;
    dialFrom(c);
    auto frames = terracotta(server.infoPort(), {"c:ping", "c:protocols", "c:server_port", "c:player_ping",
                                                 "c:player_profiles_list", "x:unknown"}, &dropped);
    check(!dropped && frames.size() == 6 && frames.at(0).second == "x" && frames.at(2).first == 0 &&
              frames.at(5).first == 255,
          "N34 陶瓦房客走标准流程，不认识的请求回 255", QString::number(frames.size()));
    check(frames.size() == 6 && frames.at(4).second.contains("Terra") && frames.at(4).second.contains("Alex"),
          "N34 标准成员表带所有人");
    check(frames.size() == 6 && !frames.at(4).second.contains("\"m-a\"") &&
              !frames.at(4).second.contains("\"t1\"") && frames.at(4).second.contains("machine_id"),
          "#521 标准成员表不转发客户端上报的原始标识");
    waitFor([&] { return server.members().size() == 1; }, 2000);
    server.setRequireApproval(true);
    QStringList requests;
    QObject::connect(&server, &ScaffoldingInfoServer::joinRequestReceived,
                     [&requests](const QString &id, const QString &name) { requests << id << name; });
    dialFrom(c);
    frames = terracotta(server.infoPort(), {"c:ping"}, &dropped);
    check(dropped && frames.isEmpty() && requests.size() == 2 && requests.at(1).isEmpty(),
          "N34 陶瓦等批准时直接断开，不回错误状态；申请里没有名字");
    server.approve(requests.value(0));
    dialFrom(c);
    frames = terracotta(server.infoPort(), {"c:ping"}, &dropped);
    check(!dropped && frames.size() == 1, "N34 批准后陶瓦重试即可进入");

    server.stop();
    check(waitFor([&] { return alex.is(GuestAccess::Closed); }, 1000), "N34 关房即时送达");
}

/// 陶瓦房主：只实现标准协议，不认识的请求回 255。gamePort 为 0 表示还没开世界。
void serveTerracotta(QTcpServer *host, const quint16 *gamePort, QList<QByteArray> *seen = nullptr) {
    host->listen(QHostAddress::LocalHost, 0);
    QObject::connect(host, &QTcpServer::newConnection, host, [=] {
        QTcpSocket *socket = host->nextPendingConnection();
        auto buffer = std::make_shared<QByteArray>();
        QObject::connect(socket, &QTcpSocket::readyRead, socket, [=] {
            *buffer += socket->readAll();
            Network::ScaffoldingRequest request;
            while (ScaffoldingProtocol::takeRequest(*buffer, &request)) {
                if (seen != nullptr) seen->append(request.type);
                quint8 status = 0;
                QByteArray body;
                if (request.type == "c:ping") body = request.body;
                else if (request.type == "c:protocols") body = QByteArrayLiteral("c:ping\0c:protocols\0c:server_port\0c:player_ping\0c:player_profiles_list");
                else if (request.type == "c:player_profiles_list") body = "[{\"name\":\"Terra\",\"kind\":\"HOST\"}]";
                else if (request.type == "c:server_port" && *gamePort == 0) status = 32;
                else if (request.type == "c:server_port") body = QByteArray(1, char(*gamePort >> 8)) + char(*gamePort & 0xFF);
                else if (request.type != "c:player_ping") status = 255;
                socket->write(ScaffoldingProtocol::encodeResponse(status, body));
            }
        });
    });
}

void testTerracottaHost() {
    using Network::GuestAccess;
    section("N35. 加入陶瓦房主");
    QTcpServer host;
    quint16 gamePort = 0;
    QList<QByteArray> seen;
    serveTerracotta(&host, &gamePort, &seen);
    TestGuest guest;
    guest.join(host.serverPort(), QStringLiteral("Alex"), QStringLiteral("m-a"));
    check(waitFor([&] { return guest.is(GuestAccess::Member) && !guest.room.hostName.isEmpty(); }, 3000) &&
              guest.room.hostName == QStringLiteral("Terra") && !guest.room.complete,
          "N35 房主名来自标准成员表");
    waitFor([] { return false; }, 1500);
    check(guest.port == 0 && guest.access.size() == 1, "N35 房主没开世界时继续等，不算失败");
    gamePort = 25565;
    check(waitFor([&] { return guest.port == 25565; }, 3000), "N35 开了世界拿到端口");
    gamePort = 25570;
    check(waitFor([&] { return guest.port == 25570; }, 7000), "N35 房主换端口能跟上");
    check(!seen.contains(QByteArrayLiteral("wtfml:room")), "N35 不向陶瓦发扩展请求");
}

void testServerBridge() {
    section("N15. 服务端端口与好友地址");
    bool found = false;
    check(NetworkServerBridge::portFromProperties(QStringLiteral("server-port=25566\nmotd=hi"), &found) ==
                  25566 &&
              found,
          "N15 从 server.properties 读端口");
    check(NetworkServerBridge::portFromProperties(QStringLiteral("server-port = 0"), &found) == 0 && !found,
          "N15 非法端口回 0");
    check(NetworkServerBridge::lanPortFromLog(QStringLiteral("[12:00] Started serving on 54321\n"), &found) ==
                  54321 &&
              found,
          "N15 从日志读局域网端口");
    check(NetworkServerBridge::lanPortFromLog(QStringLiteral("nothing here"), &found) == 0 && !found,
          "N15 日志没有端口时回 0");
    check(NetworkServerBridge::joinAddress(QStringLiteral("10.126.0.2"), 25565) == QStringLiteral("10.126.0.2"),
          "N15 默认端口省略");
    check(NetworkServerBridge::joinAddress(QStringLiteral("10.126.0.2"), 25566) ==
              QStringLiteral("10.126.0.2:25566"),
          "N15 非默认端口带上");
    check(NetworkServerBridge::joinAddress(QString(), 25565).isEmpty(), "N15 没有虚拟地址时为空");
}

void testManager() {
    using Network::NetworkManager;
    using Network::NetworkRuntimeManager;
    using Network::RoomRecord;
    using Network::RuntimePackage;

    section("N16. 房间、加入与运行流程");
    QTemporaryDir fixture;
    check(fixture.isValid(), "N16 夹具目录");
    if (!fixture.isValid()) return;
    QString problem;

    const QString hostRuntimeRoot = fixture.filePath("host/runtime");
    NetworkRuntimeManager runtime(hostRuntimeRoot);
    const QString zip = fixture.filePath("rt.zip");
    check(makeRuntimeArchive(zip, fixture.filePath("rt-pkg"), QByteArray("core")), "N16 造运行时包");
    RuntimePackage package;
    package.version = QStringLiteral("v1.0.0");
    package.sha256 = sha256Of(zip);
    check(runtime.installFromArchive(zip, package, &problem), "N16 装运行时", problem);

    NetworkManager host(fixture.filePath("host/rooms"), hostRuntimeRoot);
    check(host.load(&problem), "N16 读房间表", problem);
    const RoomRecord room = host.createRoom(QStringLiteral("房主"), 4, true, &problem);
    check(!room.roomId.isEmpty(), "N16 建房间", problem);
    check(room.networkSecret.size() == 9 && room.networkSecret.at(4) == QLatin1Char('-'),
          "N16 房间密钥是 Scaffolding 格式");
    // 没有运行时：明确失败，不落到未知状态。
    NetworkManager bare(fixture.filePath("bare/rooms"), fixture.filePath("bare/runtime"));
    const RoomRecord bareRoom = bare.createRoom(QStringLiteral("裸机"), 2, true, &problem);
    check(!bare.start(bareRoom.roomId, &problem), "N16 没运行时拒绝启动");
    check(!problem.isEmpty(), "N16 拒绝时带原因");

    FakeBackend *fake = nullptr;
    host.setBackendFactory([&fake]() -> std::unique_ptr<Network::NetworkBackend> {
        auto backend = std::make_unique<FakeBackend>();
        fake = backend.get();
        return backend;
    });
    check(host.start(room.roomId, &problem), "N16 启动房间", problem);
    if (!host.running()) return;
    check(host.state() == Network::RoomState::Starting, "N16 进入 Starting");
    check(fake != nullptr && fake->processRunning(), "N16 后端已运行");
    check(fake != nullptr && fake->config().networkName == room.networkName, "N16 配置传给后端");

    host.setServerPort(25566);
    Network::NetworkSnapshot snapshot;
    snapshot.state = Network::RoomState::P2pEstablished;
    snapshot.localVirtualIp = QStringLiteral("10.126.0.2");
    snapshot.onlinePeers = 1;
    snapshot.p2pPeers = 1;
    fake->push(snapshot);
    check(host.state() == Network::RoomState::P2pEstablished, "N16 跟随后端状态");
    check(host.joinAddress() == QStringLiteral("10.126.0.2:25566"), "N16 给出好友地址", host.joinAddress());

    const QString code = host.createInvite(room.roomId, 30, &problem);
    check(ScaffoldingCode::validate(code, &problem), "N16 邀请码是 Scaffolding 房间码", problem);

    // 另一台机器：房间表是空的，手里只有这一串码。
    NetworkManager guest(fixture.filePath("guest/rooms"), fixture.filePath("guest/runtime"));
    const RoomRecord joined = guest.joinByInvite(code, &problem);
    check(joined.networkName == room.networkName, "N16 对端从码解出网络名", problem);
    check(joined.networkSecret == room.networkSecret, "N16 对端从码解出凭据");
    check(joined.guest, "N16 加入方房间标记为房客");
    check(guest.joinAddress().isEmpty(), "N16 未连上房主前不给地址");
    check(guest.room(joined.roomId).guest, "N16 加入房间持久化为加入方");
    NetworkManager returning(fixture.filePath("guest/rooms"), fixture.filePath("guest/runtime"));
    check(joined.roomId.startsWith(QStringLiteral("guest-")) &&
              returning.joinByInvite(code, &problem).roomId == joined.roomId && returning.rooms().size() == 1,
          "N16 重新加入复用随机房客标识", problem);

    // 房主生成邀请码不会把房主记录变成加入方。
    check(!host.room(room.roomId).guest, "N16 房主记录保持房主身份");

    host.stop();
    check(host.state() == Network::RoomState::Stopped, "N16 停止后回到 Stopped");
    check(host.history(5).size() == 1, "N16 写了一条历史");
    check(host.history(1).first().result == QStringLiteral("stopped"), "N16 结果记为 stopped");
}

void testSessionState() {
    using Network::MultiplayerErrorCode;
    using Network::SessionState;
    using Network::SessionStateMachine;

    section("N20. 会话状态机与错误码");
    check(SessionStateMachine::isTransitionAllowed(SessionState::Idle, SessionState::HostPreparing),
          "N20 空闲 → 房主准备");
    check(SessionStateMachine::isTransitionAllowed(SessionState::HostPreparing, SessionState::HostScanning),
          "N20 房主准备 → 等待局域网");
    check(SessionStateMachine::isTransitionAllowed(SessionState::Reconnecting, SessionState::GuestActive),
          "N20 重连 → 房客已加入");
    check(!SessionStateMachine::isTransitionAllowed(SessionState::Idle, SessionState::Ended),
          "N20 空闲不能直接结束");
    check(SessionStateMachine::isTransitionAllowed(SessionState::HostActive, SessionState::HostScanning),
          "N20 世界关闭后能回到等待世界");
    check(!SessionStateMachine::isTransitionAllowed(SessionState::HostActive, SessionState::Idle),
          "N20 房主运行中不能直接回空闲");

    SessionStateMachine machine;
    check(machine.state() == SessionState::Idle, "N20 默认空闲");
    check(!machine.transitionTo(SessionState::HostActive), "N20 非法迁移被拒绝");
    check(machine.transitionTo(SessionState::HostPreparing), "N20 合法迁移生效");
    check(machine.transitionTo(SessionState::Error, QStringLiteral("测试")), "N20 进错误态");
    check(machine.transitionTo(SessionState::HostPreparing), "N20 错误态可重试");
    machine.reset(SessionState::Idle);
    check(machine.state() == SessionState::Idle, "N20 重置回空闲");

    check(SessionStateMachine::stateKey(SessionState::GuestActive) == QStringLiteral("guest-active"),
          "N20 状态键稳定");
    check(SessionStateMachine::errorKey(MultiplayerErrorCode::DirectConnectFailed) ==
              QStringLiteral("DIRECT_CONNECT_FAILED"),
          "N20 错误码稳定");
}

void testMultiplayerConfig() {
    using Network::MultiplayerConfig;
    using Network::MultiplayerConfigStore;

    section("N21. 联机设置（Multiplayer/*）");
    MultiplayerConfigStore store;
    store.load();
    MultiplayerConfig config;
    check(!config.broadcastWorldName, "#521 默认不广播真实世界名");
    config.broadcastWorldName = true;
    config.defaultAccessMode = QStringLiteral("approval");
    config.defaultMaxPlayers = 12;
    config.autoCloseOnGameExit = false;
    config.discoveryNode = QStringLiteral("https://node.example/1");
    config.localMapPortRange = QStringLiteral("25600-25700");
    store.set(config);
    store.save();

    MultiplayerConfigStore reloaded;
    reloaded.load();
    check(reloaded.config().defaultAccessMode == QStringLiteral("approval"), "N21 访问方式往返");
    check(reloaded.config().defaultMaxPlayers == 12, "N21 人数往返");
    check(!reloaded.config().autoCloseOnGameExit, "N21 自动关房往返");
    check(reloaded.config().broadcastWorldName, "#521 广播世界名设置往返");
    check(reloaded.config().discoveryNode == QStringLiteral("https://node.example/1"), "N21 发现节点往返");
    check(reloaded.config().localMapPortRange == QStringLiteral("25600-25700"), "N21 端口范围往返");
    check(reloaded.config().localPortRange() == std::pair<quint16, quint16>(25600, 25700), "N21 端口范围拆成首尾");
    check(reloaded.config().discoveryNodes() == QStringList{QStringLiteral("https://node.example/1")},
          "N21 自定义节点只用它自己");
    check(MultiplayerConfig{}.discoveryNodes().size() == 2, "N21 自动时用两个内置节点");

    MultiplayerConfig broken;
    broken.defaultAccessMode = QStringLiteral("everyone");
    broken.defaultMaxPlayers = 999;
    broken.localMapPortRange = QStringLiteral("abc");
    broken.discoveryNode = QStringLiteral("ftp://node");
    check(MultiplayerConfigStore::normalize(&broken), "N21 非法值被修正");
    check(broken.defaultAccessMode == QStringLiteral("code"), "N21 访问方式回落");
    check(broken.defaultMaxPlayers == 32, "N21 人数上限夹取");
    check(broken.localMapPortRange == QStringLiteral("25565-25665"), "N21 端口范围回落");
    check(broken.discoveryNode == QStringLiteral("auto"), "N21 发现节点回落");

    // 后面的用例从默认设置开始。
    store.set(MultiplayerConfig{});
    store.save();
}

void testLanDiscovery() {
    using Network::LanDiscovery;
    using Network::LanWorld;
    using Network::LanWorldBeacon;
    using Network::LanWorldListener;

    section("N22. 局域网世界广播");
    QString problem;
    const QByteArray packet = LanDiscovery::encode(QStringLiteral("测试世界"), 25565);
    check(packet == QByteArrayLiteral("[MOTD]测试世界[/MOTD][AD]25565[/AD]"), "N22 组包格式");

    LanWorld world;
    check(LanDiscovery::decode(packet, &world, &problem), "N22 解包成功", problem);
    check(world.motd == QStringLiteral("测试世界") && world.port == 25565, "N22 内容一致");
    check(world.worldName == QStringLiteral("测试世界"), "N22 拆不出玩家名时世界名用原文");
    check(LanDiscovery::decode(LanDiscovery::encode(QStringLiteral("Steve - 新的世界 - 副本"), 25565), &world) &&
              world.worldName == QStringLiteral("新的世界 - 副本"),
          "N22 从「玩家名 - 世界名」拆出世界名", world.worldName);
    check(LanDiscovery::decode(QByteArrayLiteral("[AD]25566[/AD]"), &world, &problem) && world.port == 25566,
          "N22 没有 MOTD 也能解");
    check(!LanDiscovery::decode(QByteArrayLiteral("garbage"), &world, &problem), "N22 垃圾包被拒");
    check(!problem.isEmpty(), "N22 带原因");

    check(LanDiscovery::isFromBeacon(LanDiscovery::encode(QStringLiteral("a[/MOTD][AD]1[/AD]"), 25565, true)) &&
              !LanDiscovery::isFromBeacon(packet) &&
              LanDiscovery::decode(LanDiscovery::encode(QStringLiteral("a[/MOTD][AD]1[/AD]%2"), 25565, true), &world) &&
              world.port == 25565,
          "N22 联机房间的广播带标记，世界名改不了端口");

    LanWorldListener listener;
    // 单播验收用系统分配的端口，避免与本机游戏或其他程序的监听冲突。
    problem.clear();
    check(listener.start(0, &problem), "N22 监听器启动", problem);
    if (!listener.isListening()) return;
    check(listener.listeningPort() != 0 && listener.listeningPort() != LanDiscovery::multicastPort(),
          "N22 单播测试使用临时端口", QString::number(listener.listeningPort()));
    QEventLoop loop;
    QTimer guard;
    guard.setSingleShot(true);
    guard.start(3000);
    quint16 detected = 0;
    QObject::connect(&listener, &LanWorldListener::worldDetected, &loop, [&](const LanWorld &found) {
        detected = found.port;
        loop.quit();
    });
    QObject::connect(&guard, &QTimer::timeout, &loop, &QEventLoop::quit);

    QUdpSocket sender;
    const QByteArray localPacket = LanDiscovery::encode(QStringLiteral("世界"), 25567);
    const qint64 sent = sender.writeDatagram(localPacket, QHostAddress::LocalHost, listener.listeningPort());
    check(sent == localPacket.size(), "N22 发送本机单播", sender.errorString());
    if (sent == localPacket.size()) loop.exec();
    check(detected == 25567, "N22 收到局域网世界", QString::number(detected));
    listener.stop();

    LanWorldBeacon beacon;
    check(!beacon.start(0, QStringLiteral("世界"), &problem), "N22 端口无效时广播器不启动");
    check(beacon.start(25568, QStringLiteral("世界"), &problem), "N22 广播器启动", problem);
    check(beacon.isActive() && beacon.port() == 25568, "N22 广播器在跑");
    beacon.stop();
    check(!beacon.isActive(), "N22 广播器已停");

    // 广播走的网卡：已启用、不是回环、带 IPv4 地址；回环网卡不在其中。
    const QList<QNetworkInterface> usable = LanDiscovery::broadcastInterfaces();
    bool allUsable = true;
    for (const QNetworkInterface &iface : usable) {
        const bool ipv4 = std::any_of(iface.addressEntries().cbegin(), iface.addressEntries().cend(),
                                      [](const QNetworkAddressEntry &entry) {
                                          return entry.ip().protocol() == QAbstractSocket::IPv4Protocol;
                                      });
        allUsable = allUsable && iface.flags().testFlag(QNetworkInterface::IsUp) &&
                    !iface.flags().testFlag(QNetworkInterface::IsLoopBack) && ipv4;
    }
    check(allUsable, "N22 广播网卡都是已启用、带 IPv4 的非回环网卡");
    bool loopbackExcluded = true;
    for (const QNetworkInterface &iface : QNetworkInterface::allInterfaces()) {
        if (!iface.flags().testFlag(QNetworkInterface::IsLoopBack)) continue;
        for (const QNetworkInterface &picked : usable)
            if (picked.index() == iface.index()) loopbackExcluded = false;
    }
    check(loopbackExcluded, "N22 回环网卡不参与广播");
}

/// 控制器用例共用：装好假组件、换成假后端，并记下信号。
struct ControllerFixture {
    QTemporaryDir dir;
    Network::RuntimePackage package;
    QString zip;
    std::unique_ptr<NetworkRuntimeManager> runtime;
    std::unique_ptr<Network::NetworkManager> manager;
    FakeBackend *fake = nullptr;
    std::unique_ptr<Network::MultiplayerSessionController> controller;
    QList<Network::SessionError> errors;
    QList<Network::EndReason> ended;
    QStringList expired;

    explicit ControllerFixture(bool installed = true) {
        zip = dir.filePath("rt.zip");
        check(makeRuntimeArchive(zip, dir.filePath("rt-pkg"), QByteArray("core")), "夹具：造组件包");
        package.version = QStringLiteral("v1.0.0");
        package.sha256 = sha256Of(zip);
        const QString root = dir.filePath("runtime");
        runtime = std::make_unique<NetworkRuntimeManager>(root);
        QString problem;
        if (installed) check(runtime->installFromArchive(zip, package, &problem), "夹具：装组件", problem);
        manager = std::make_unique<Network::NetworkManager>(dir.filePath("rooms"), root);
        manager->setBackendFactory([this]() -> std::unique_ptr<Network::NetworkBackend> {
            auto backend = std::make_unique<FakeBackend>();
            fake = backend.get();
            return backend;
        });
        using Controller = Network::MultiplayerSessionController;
        controller = std::make_unique<Controller>(manager.get(), runtime.get());
        controller->setCorePackage(package);
        QObject::connect(controller.get(), &Controller::errorOccurred,
                         [this](const Network::SessionError &error) { errors << error; });
        QObject::connect(controller.get(), &Controller::sessionEnded,
                         [this](Network::EndReason reason, int, int) { ended << reason; });
        QObject::connect(controller.get(), &Controller::joinRequestExpired,
                         [this](const QString &id) { expired << id; });
    }

    static Network::HostRoomRequest portRequest(quint16 port = 25565) {
        Network::HostRoomRequest request;
        request.playerName = QStringLiteral("房主");
        request.roomName = QStringLiteral("周末房间");
        request.source = Network::HostSource::Port;
        request.port = port;
        return request;
    }
    /// 虚拟网络就绪，peers 是节点表里的其他节点。
    void networkReady(const QList<Network::PeerInfo> &peers = {},
                      const QString &localIp = QStringLiteral("10.144.0.1")) {
        Network::NetworkSnapshot snapshot;
        snapshot.state = peers.isEmpty() ? Network::RoomState::NetworkReady : Network::RoomState::P2pEstablished;
        snapshot.localVirtualIp = localIp;
        snapshot.localNatType = QStringLiteral("FullCone");
        snapshot.peers = peers;
        fake->push(snapshot);
    }
    /// 节点表里的一行公共发现节点：没有虚拟 IP，不算成员。
    static Network::PeerInfo node() {
        Network::PeerInfo peer;
        peer.hostname = QStringLiteral("PublicServer");
        peer.state = Network::PeerState::P2p;
        return peer;
    }
    /// 房主：虚拟网络就绪，节点表里已经连上一个发现节点。
    void networkReadyWithNode(const QList<Network::PeerInfo> &peers = {},
                              const QString &localIp = QStringLiteral("10.144.0.1")) {
        QList<Network::PeerInfo> rows{node()};
        rows.append(peers);
        networkReady(rows, localIp);
    }
    void engineFailed() {
        QMetaObject::invokeMethod(manager.get(), "failed", Qt::DirectConnection,
                                  Q_ARG(QString, QStringLiteral("引擎退出")));
    }
    void lanWorld(const QString &motd, quint16 port, int ageSeconds = 0) {
        Network::LanWorld world;
        Network::LanDiscovery::decode(Network::LanDiscovery::encode(motd, port), &world);
        world.detectedAt = QDateTime::currentDateTimeUtc().addSecs(-ageSeconds);
        QMetaObject::invokeMethod(controller.get(), "onLanWorld", Qt::DirectConnection,
                                  Q_ARG(Network::LanWorld, world));
    }
};

Network::PeerInfo peerInfo(const QString &ip, const QString &hostname = {}) {
    Network::PeerInfo peer;
    peer.virtualIp = ip;
    peer.hostname = hostname;
    peer.state = Network::PeerState::P2p;
    peer.latencyMs = 18;
    peer.natType = QStringLiteral("PortRestricted");
    return peer;
}

void testSessionController() {
    using Network::ConnectStep;
    using Network::EndReason;
    using Network::LinkMode;
    using Network::SessionRole;
    using Network::SessionState;

    section("N24. 会话控制器：建房、成员与结束");
    ControllerFixture f;
    auto &controller = *f.controller;
    QString problem;
    check(controller.state() == SessionState::Idle && controller.checkCoreStatus().installed, "N24 组件已就绪");

    Network::HostRoomRequest bad = ControllerFixture::portRequest(80);
    check(!controller.createHostRoom(bad, &problem) && !problem.isEmpty(), "N24 端口不合法时拒绝并给原因", problem);
    Network::GameInfo switched;
    switched.mcVersion = QStringLiteral("1.20.1");
    switched.loader = QStringLiteral("Forge");
    switched.instanceName = QStringLiteral("乙包");
    check(!controller.setHostGame(switched, &problem) && !problem.isEmpty() && controller.state() == SessionState::Idle,
          "N24 没有房间时不能换游戏信息", problem);
    bad = ControllerFixture::portRequest();
    bad.playerName = QStringLiteral(" ");
    check(!controller.createHostRoom(bad, &problem), "N24 玩家名为空时拒绝", problem);
    check(controller.state() == SessionState::Idle && f.errors.isEmpty(), "N24 拒绝时状态不变、不报错");

    Network::HostRoomRequest request = ControllerFixture::portRequest();
    request.game.mcVersion = QStringLiteral("1.21.4");
    check(controller.createHostRoom(request, &problem), "N24 建房", problem);
    check(controller.state() == SessionState::HostPreparing && controller.step() == ConnectStep::HostPrepareNetwork,
          "N24 先准备网络，端口已知也不提前算运行中");
    const Network::RoomInfo room = controller.roomInfo();
    check(room.role == SessionRole::Host && room.roomName == QStringLiteral("周末房间") &&
              room.gamePort == 25565 && room.maxPlayers == 8 &&
              room.game.mcVersion == QStringLiteral("1.21.4") && !room.startedAt.isValid(),
          "N24 房间信息齐全，还没有开始时间");
    check(ScaffoldingCode::validate(room.inviteCode), "N24 有房间码", room.inviteCode);
    check(!controller.createHostRoom(request, &problem), "N24 已有房间时拒绝再建", problem);

    f.networkReadyWithNode();
    check(controller.state() == SessionState::HostActive && controller.step() == ConnectStep::HostReady,
          "N24 网络就绪后进入运行中");
    check(controller.setHostGame(switched, &problem) && controller.roomInfo().game.mcVersion == QStringLiteral("1.20.1") &&
              controller.roomInfo().game.loader == QStringLiteral("Forge") &&
              controller.roomInfo().game.instanceName == QStringLiteral("乙包") &&
              controller.state() == SessionState::HostActive,
          "N24 房主换实例：游戏信息更新，会话不变", problem);
    check(controller.roomInfo().startedAt.isValid(), "N24 记下开始时间");
    check(controller.members().size() == 1 && controller.members().first().isSelf &&
              controller.members().first().isHost &&
              controller.members().first().name == QStringLiteral("房主"),
          "N24 成员里先有自己");

    f.networkReady({peerInfo(QString(), QStringLiteral("etnode")), peerInfo(QStringLiteral("10.144.0.3"))});
    check(controller.members().size() == 1, "N24 发现节点和还没进房间的节点都不算成员");
    check(controller.members().first().natType == QStringLiteral("FullCone"), "N24 自己的 NAT 类型");

    const QString share = controller.diagnosticsSummary();
    check(share.contains(QStringLiteral("role=host")) && share.contains(QStringLiteral("error=")) &&
              share.contains(QStringLiteral("FullCone")) && !share.contains(controller.members().first().virtualIp),
          "N24 诊断摘要带角色、错误类别和 NAT 类型");
    const QString details = controller.diagnosticDetails();
    check(details.contains(share) && details.contains(QStringLiteral("--- log ---")) &&
              !details.contains(controller.roomInfo().inviteCode),
          "N24 导出内容含摘要与本房间日志，遮盖邀请码");
    const QString exportPath = f.dir.filePath("multiplayer.log");
    check(controller.writeDiagnosticLog(exportPath, details, &problem), "N24 导出日志", problem);
    QFile exported(exportPath);
    check(exported.open(QIODevice::ReadOnly) && exported.readAll() == details.toUtf8(),
          "N24 写出的文件与导出内容一致");
    exported.close();
    check(controller.writeDiagnosticLog(exportPath,
              QStringLiteral("token=HiddenKey [fd00::1234]:25565 192.168.5.4 nat=FullCone"), &problem) &&
              exported.open(QIODevice::ReadOnly), "N24 写文件前也过滤外部传入的快照", problem);
    const auto publicLog = exported.readAll();
    check(!publicLog.contains("HiddenKey") && !publicLog.contains("fd00") && !publicLog.contains("192.168.") &&
              publicLog.contains(":25565") && publicLog.contains("FullCone"),
          "N24 快照隐藏真实地址与凭据，保留端口和 NAT 类型");

    controller.resetToIdle();
    check(controller.state() == SessionState::HostActive, "N24 运行中不能直接回空闲");
    controller.leaveRoom();
    check(controller.state() == SessionState::HostActive, "N24 房主不能用离开");
    controller.closeRoom();
    check(controller.state() == SessionState::Ended, "N24 关房后结束");
    check(f.ended == QList<EndReason>{EndReason::HostClosedBySelf}, "N24 结束原因正确且只发一次");
    check(controller.roomInfo().roomName == QStringLiteral("周末房间"), "N24 结束页还能读到房间信息");
    check(waitFor([&f] { return !f.manager->running(); }, 1000), "N24 结束后引擎停下");
    controller.resetToIdle();
    check(controller.state() == SessionState::Idle && controller.roomInfo().role == SessionRole::None &&
              controller.step() == ConnectStep::None,
          "N24 回到空闲并清空");

    check(!controller.joinRoom(QStringLiteral("U/ABC"), QStringLiteral("房客"), &problem) && !problem.isEmpty(),
          "N24 非法邀请码被拒", problem);
    check(controller.state() == SessionState::Idle && f.errors.isEmpty(), "N24 码不合法时不切状态、不报错");
    const QString code = ScaffoldingCode::generate();
    check(controller.joinRoom(code.toLower().replace(QLatin1Char('-'), QLatin1Char(' ')), QStringLiteral("房客"),
                              &problem),
          "N24 合法码（小写带空格）进入连接", problem);
    check(controller.state() == SessionState::GuestConnecting && controller.roomInfo().inviteCode == code,
          "N24 房客连接中");
    check(!controller.setHostGame(switched, &problem), "N24 房客不能改房间的游戏信息", problem);
    controller.resetToIdle();
    check(controller.state() == SessionState::Idle && !f.manager->running(), "N24 取消加入回到空闲");
}

void testLanSource() {
    using Network::EndReason;
    using Network::HostSource;
    using Network::SessionState;

    section("N32. 局域网世界：自动绑定、选择、换来源与关闭");
    ControllerFixture f;
    auto &controller = *f.controller;
    QString problem;
    Network::HostRoomRequest request = ControllerFixture::portRequest();
    request.source = HostSource::LanWorld;
    check(controller.createHostRoom(request, &problem), "N32 建房", problem);
    f.networkReady({peerInfo(QStringLiteral("10.144.0.2"))});
    check(controller.state() == SessionState::HostScanning, "N32 有人在线但没有世界时停在等待世界");

    f.lanWorld(QStringLiteral("Steve - 甲"), 50001);
    check(controller.state() == SessionState::HostScanning, "N32 刚发现时先等别的世界");
    check(waitFor([&] { return controller.state() == SessionState::HostActive; }, 5000), "N32 只有一个时自动绑定");
    check(controller.roomInfo().worldName == QStringLiteral("甲") && controller.roomInfo().gamePort == 50001 &&
              f.manager->serverPort() == 50001,
          "N32 世界名与端口", controller.roomInfo().worldName);

    controller.watchLanWorlds();
    check(controller.state() == SessionState::HostScanning && controller.roomInfo().gamePort == 0 &&
              f.manager->running(),
          "N32 重新监听回到等待世界，引擎不重启");
    f.lanWorld(QStringLiteral("Steve - 乙"), 50003);
    f.lanWorld(QStringLiteral("Alex - 甲"), 50002);
    check(controller.lanWorlds().size() == 2 && controller.lanWorlds().first().port == 50002,
          "N32 两个世界都列出来");
    waitFor([] { return false; }, 3300);
    check(controller.state() == SessionState::HostScanning, "N32 有多个时不自动绑定");
    check(!controller.selectLanWorld(50009, &problem) && !problem.isEmpty(), "N32 列表外的端口被拒");
    check(controller.selectLanWorld(50003, &problem) && controller.state() == SessionState::HostActive &&
              controller.roomInfo().worldName == QStringLiteral("乙"),
          "N32 选择一个世界", problem);

    check(controller.bindManualPort(25570, &problem) && controller.state() == SessionState::HostActive &&
              controller.roomInfo().source == HostSource::Port && controller.roomInfo().gamePort == 25570 &&
              controller.roomInfo().worldName.isEmpty() && controller.lanWorlds().isEmpty(),
          "N32 换成指定端口", problem);
    check(!controller.bindManualPort(80) && controller.roomInfo().gamePort == 25570, "N32 端口不合法时不改（problem 可空）");

    // 世界停止广播：没开自动关房回到等待，开了就结束。
    Network::MultiplayerConfigStore store;
    Network::MultiplayerConfig config;
    config.autoCloseOnGameExit = false;
    store.set(config);
    store.save();
    controller.watchLanWorlds();
    f.lanWorld(QStringLiteral("Steve - 甲"), 50001, 8);
    check(controller.selectLanWorld(50001) && controller.state() == SessionState::HostActive, "N32 绑定将要关闭的世界");
    check(waitFor([&] { return controller.state() == SessionState::HostScanning; }, 6000),
          "N32 没开自动关房：回到等待世界");
    check(controller.lanWorlds().isEmpty() && f.ended.isEmpty(), "N32 会话没有结束");
    store.set(Network::MultiplayerConfig{});
    store.save();
    f.lanWorld(QStringLiteral("Steve - 甲"), 50001, 8);
    controller.selectLanWorld(50001);
    check(waitFor([&] { return controller.state() == SessionState::Ended; }, 6000), "N32 开了自动关房：结束");
    check(f.ended == QList<EndReason>{EndReason::GameExited}, "N32 结束原因是游戏已退出");
}

/// 一房主一房客，两个真控制器经假引擎的回环转发联调。
struct Pair {
    ControllerFixture host, guest;
    QString guestIp = QStringLiteral("10.144.0.2");
    QString guestNode = QStringLiteral("node-1");
    QTcpServer game;  ///< 房主本机的「游戏」：原样回显
    QList<Network::JoinRequest> requests;

    explicit Pair(const QString &accessMode = QStringLiteral("code"), int maxPlayers = 8) {
        using Controller = Network::MultiplayerSessionController;
        serve(&game);
        QObject::connect(host.controller.get(), &Controller::joinRequestReceived,
                         [this](const Network::JoinRequest &request) { requests << request; });
        Network::HostRoomRequest request = ControllerFixture::portRequest(game.serverPort());
        request.accessMode = accessMode;
        request.maxPlayers = maxPlayers;
        request.game.mcVersion = QStringLiteral("1.21.4");
        request.game.loader = QStringLiteral("Fabric");
        host.controller->createHostRoom(request);
        host.networkReadyWithNode();
    }
    static void serve(QTcpServer *server) {
        server->listen(QHostAddress::LocalHost, 0);
        QObject::connect(server, &QTcpServer::newConnection, server, [server] {
            QTcpSocket *socket = server->nextPendingConnection();
            QObject::connect(socket, &QTcpSocket::readyRead, socket, [socket] { socket->write(socket->readAll()); });
        });
    }
    Network::PeerInfo hostPeer() const {
        return peerInfo(QStringLiteral("10.144.0.1"),
                        QStringLiteral("scaffolding-mc-server-%1").arg(host.fake->config().centerPort));
    }
    /// 两边引擎互相看见。
    void link() {
        Network::PeerInfo peer = peerInfo(guestIp, QStringLiteral("wtfml-guest"));
        peer.peerId = guestNode;
        host.networkReady({peer});
        if (guest.manager->running()) guest.networkReady({hostPeer()}, guestIp);
    }
    bool join(const QString &name = QStringLiteral("Alex")) {
        const bool ok = guest.controller->joinRoom(host.controller->roomInfo().inviteCode, name);
        link();
        return ok;
    }
    Network::SessionState guestState() const { return guest.controller->state(); }
    bool guestActive(int timeoutMs = 4000) {
        return waitFor([this] { return guestState() == Network::SessionState::GuestActive; }, timeoutMs);
    }
};

/// 经房客的本机地址连房主的「游戏」，收发 size 字节；连不上或对不上时返回 false。
bool playThrough(const QString &localAddress, int size, const QHostAddress &via = QHostAddress::LocalHost) {
    QTcpSocket client;
    // 这里只模拟游戏直连本机映射端口。电脑的 HTTP 代理不一定支持访问本机网卡地址。
    client.setProxy(QNetworkProxy(QNetworkProxy::NoProxy));
    client.connectToHost(via, localAddress.section(QLatin1Char(':'), 1).toUShort());
    if (!waitFor([&] { return client.state() == QAbstractSocket::ConnectedState; }, 1000)) return false;
    const QByteArray payload = QByteArray("0123456789abcdef").repeated(size / 16);
    client.write(payload);
    QByteArray received;
    waitFor([&] {
        received += client.readAll();
        return received.size() >= payload.size() || client.state() == QAbstractSocket::UnconnectedState;
    }, 8000);
    return received == payload;
}

void testTwoSides() {
    using Network::ConnectStep;
    using Network::EndReason;
    using Network::LinkMode;
    using Network::SessionState;

    section("N25. 房主与房客联调：加入、换世界、重连、关房");
    Pair pair;
    auto &host = *pair.host.controller;
    auto &guest = *pair.guest.controller;
    int hostChanges = 0;  // 成员数变化次数：进来一次是 1，中途断开重连会更多
    qsizetype count = 1;
    QObject::connect(&host, &Network::MultiplayerSessionController::membersUpdated,
                     [&](const QList<Network::MemberInfo> &members) {
                         if (std::exchange(count, members.size()) != members.size()) ++hostChanges;
                     });
    check(guest.joinRoom(host.roomInfo().inviteCode, QStringLiteral("Alex")), "N25 加入房间");
    check(guest.state() == SessionState::GuestConnecting && guest.step() == ConnectStep::GuestPrepareEnvironment &&
              pair.guest.fake->config().noTun && pair.guest.fake->config().allowedTcpPorts.isEmpty(),
          "N25 房客不向房间开放任何本机端口");
    pair.guest.networkReady({pair.hostPeer()}, QStringLiteral("10.126.126.1"));
    waitFor([] { return false; }, 300);
    check(guest.step() == ConnectStep::GuestConnectHost, "N25 还没换到房间网段时先不连，免得房主认错人");
    pair.link();
    check(pair.guestActive(), "N25 已加入");
    Network::RoomInfo room = guest.roomInfo();
    check(room.roomName == QStringLiteral("周末房间") && room.hostName == QStringLiteral("房主") &&
              room.game.mcVersion == QStringLiteral("1.21.4") && room.game.loader == QStringLiteral("Fabric"),
          "N25 拿到房间名、房主名与游戏信息");
    {
        Network::GameInfo next = host.roomInfo().game;
        next.mcVersion = QStringLiteral("1.20.1");
        next.loader = QStringLiteral("Forge");
        next.instanceName = QStringLiteral("乙包");
        check(host.setHostGame(next) &&
                  waitFor([&] { return guest.roomInfo().game.mcVersion == QStringLiteral("1.20.1") &&
                                       guest.roomInfo().game.loader == QStringLiteral("Forge"); },
                          4000) &&
                  guest.state() == SessionState::GuestActive,
              "N25 房主换实例：房客拿到新的游戏信息，连接不断");
    }
    check(room.startedAt.isValid() && room.lanAnnounced && room.gamePort == 0 && !room.awaitingApproval &&
              room.localAddress.startsWith(QStringLiteral("127.0.0.1:")),
          "N25 本机地址与局域网列表", room.localAddress);
    check(host.members().size() == 2 && host.members().at(1).name == QStringLiteral("Alex") &&
              host.members().at(1).link == LinkMode::Direct,
          "N25 房主看到房客的名字");
    check(guest.members().size() == 2 && guest.members().at(0).name == QStringLiteral("Alex") &&
              guest.members().at(1).isHost && guest.members().at(1).name == QStringLiteral("房主"),
          "N25 房客看到完整成员列表");
    {
        Network::PeerInfo stale = pair.hostPeer();
        stale.state = Network::PeerState::Relay;
        pair.guest.networkReady({pair.hostPeer(), stale}, pair.guestIp);
        check(guest.members().size() == 2 && guest.members().at(1).link == LinkMode::Direct,
              "N25 房主引擎重启后旧节点还挂着：名单里仍只有一个房主", QString::number(guest.members().size()));
        pair.guest.networkReady({}, QStringLiteral("10.126.126.1"));
        check(guest.members().size() == 2 && guest.members().at(1).isHost &&
                  guest.members().at(1).link == LinkMode::Connecting,
              "N25 房主引擎停了、自己退回默认网段：名单里还是自己和房主", QString::number(guest.members().size()));
        pair.link();
    }
    check(playThrough(room.localAddress, 8 * 1024 * 1024), "N25 8 MB 数据经中转原样往返");
    check(hostChanges == 1, "N25 加入过程中信息连接没有断过", QString::number(hostChanges));

    QTcpServer local;
    check(local.listen(QHostAddress::LocalHost, 0), "N25 本地服状态接口监听");
    QByteArray status = R"({"players":{"online":0,"max":20,"sample":[]}})";
    QObject::connect(&local, &QTcpServer::newConnection, &local, [&] {
        while (auto *peer = local.nextPendingConnection()) {
            QObject::connect(peer, &QTcpSocket::readyRead, peer, [&, peer] {
                peer->readAll();
                if (status.isEmpty()) {
                    peer->disconnectFromHost();
                    return;
                }
                const auto body = ServerPing::varIntBytes(0) + ServerPing::varIntBytes(status.size()) + status;
                peer->write(ServerPing::varIntBytes(body.size()) + body);
                peer->disconnectFromHost();
            });
        }
    });
    check(host.bindLocalServer(local.serverPort()) && waitFor([&] {
        return guest.roomInfo().source == Network::HostSource::Server && guest.roomInfo().players.online == 0;
    }, 5000) && host.roomInfo().players.online == 0 && host.members().size() == 2,
          "N25 两人已入房、无人进服，房主房客都看到零在线");
    status = R"({"players":{"online":3,"max":20,"sample":[{"name":"Alex"},{"name":"Casey"}]}})";
    check(waitFor([&] { return guest.roomInfo().players.online == 3; }, 7500) &&
              guest.roomInfo().players.names == QStringList{"Alex", "Casey"} &&
              guest.roomInfo().players == host.roomInfo().players && guest.roomInfo().players.maximum == 20,
          "N25 自动刷新服务端人数和不完整的名单，不用房间人数和上限补齐");
    status = R"({"players":{"online":1,"max":20}})";
    check(waitFor([&] { return guest.roomInfo().players.online == 1; }, 7500) &&
              guest.roomInfo().players.names.isEmpty(), "N25 服务端隐藏名单后不再显示旧名字");
    status.clear();
    check(waitFor([&] { return guest.roomInfo().players.online == -1; }, 7500) &&
              host.roomInfo().hostReady && guest.roomInfo().hostReady && host.roomInfo().players.names.isEmpty(),
          "N25 关闭状态回复时不猜人数，也不关闭游戏转发");

    QTcpServer secondGame;
    Pair::serve(&secondGame);
    check(host.bindManualPort(secondGame.serverPort()) && playThrough(room.localAddress, 1024) &&
              guest.state() == SessionState::GuestActive && guest.roomInfo().localAddress == room.localAddress,
          "N25 房主换端口：房客不断开，本机地址不变");
    check(waitFor([&] { return guest.roomInfo().source != Network::HostSource::Server; }, 3000) &&
              guest.roomInfo().players.online == -1 && host.roomInfo().players.online == -1,
          "N25 换成普通端口后清除两端的游戏人数");
    pair.game.close();
    check(playThrough(room.localAddress, 1024), "N25 走的是新端口");

    const quint16 secondPort = secondGame.serverPort();
    secondGame.close();
    check(waitFor([&] { return !guest.roomInfo().hostReady; }, 20000) && !host.roomInfo().hostReady &&
              guest.state() == SessionState::GuestActive && !guest.roomInfo().lanAnnounced,
          "N25 端口上的服务停了：两边都知道，房客留在房间，暂停广播");
    secondGame.listen(QHostAddress::LocalHost, secondPort);
    check(waitFor([&] { return guest.roomInfo().hostReady && guest.roomInfo().lanAnnounced; }, 10000) &&
              playThrough(room.localAddress, 1024),
          "N25 服务恢复：自动接上，本机地址不变");

    host.watchLanWorlds();
    check(waitFor([&] { return !guest.roomInfo().lanAnnounced; }, 1000) && guest.state() == SessionState::GuestActive,
          "N25 房主回到等待世界：房客留在房间，暂停广播");
    pair.host.lanWorld(QStringLiteral("Steve - 新世界"), secondGame.serverPort());
    host.selectLanWorld(secondGame.serverPort());
    check(waitFor([&] { return guest.roomInfo().lanAnnounced; }, 1000) &&
              guest.roomInfo().worldName == QStringLiteral("新世界"),
          "N25 房主换世界：世界名更新，恢复广播", guest.roomInfo().worldName);
    const auto *beacon = guest.findChild<Network::LanWorldBeacon *>();
    check(beacon && beacon->motd() == QStringLiteral("WTFML 联机房间"), "#521 局域网只看到通用房间名");
    guest.setBroadcastWorldName(true);
    check(beacon && beacon->motd() == guest.roomInfo().worldName, "#521 启用后广播真实世界名");
    guest.setBroadcastWorldName(false);
    check(beacon && beacon->motd() == QStringLiteral("WTFML 联机房间"), "#521 关闭后立即恢复通用名");

    // 房主引擎崩溃：房主重启引擎，信息服务与端口不变，房客自动接上。
    const quint16 center = pair.host.fake->config().centerPort;
    host.bindManualPort(secondGame.serverPort());  // 假世界不会持续广播，10 秒后会被当成已关闭
    host.setReconnectPolicy(5, 30000);  // 由用例决定什么时候恢复
    pair.host.fake->stop();
    pair.host.engineFailed();
    check(host.state() == SessionState::Reconnecting, "N25 房主进入重连");
    check(waitFor([&] { return guest.state() == SessionState::Reconnecting; }, 15000) &&
              guest.members().at(1).link == LinkMode::Disconnected,
          "N25 房客发现房主没了：进入重连，成员显示断开");
    host.reconnectNow();
    pair.link();
    check(pair.host.fake->config().centerPort == center && host.state() == SessionState::HostActive,
          "N25 房主恢复，端口不变");
    check(pair.guestActive(8000) && guest.roomInfo().localAddress == room.localAddress &&
              playThrough(room.localAddress, 1024),
          "N25 房客自动接上，本机地址不变");

    // 房客自己的引擎崩溃：重启后重新映射到同一个本机端口。
    pair.guest.fake->stop();
    pair.guest.engineFailed();
    check(guest.state() == SessionState::Reconnecting, "N25 房客引擎退出：进入重连");
    guest.reconnectNow();
    pair.link();
    check(pair.guestActive(8000) && guest.roomInfo().localAddress == room.localAddress &&
              playThrough(room.localAddress, 1024),
          "N25 房客引擎重启后接上，本机地址不变");

    int hostPeak = -1, guestPeak = -1;
    QObject::connect(&host, &Network::MultiplayerSessionController::sessionEnded, &local,
                     [&](EndReason, int, int peak) { hostPeak = peak; });
    QObject::connect(&guest, &Network::MultiplayerSessionController::sessionEnded, &local,
                     [&](EndReason, int, int peak) { guestPeak = peak; });
    status = R"({"players":{"online":0,"max":20}})";
    check(host.bindLocalServer(local.serverPort()) && waitFor([&] {
        return guest.roomInfo().players.online == 0;
    }, 5000), "N25 重连后重新共享本地空服");
    host.closeRoom();
    check(waitFor([&] { return guest.state() == SessionState::Ended; }, 1000) &&
              pair.guest.ended == QList<EndReason>{EndReason::HostClosed} && guest.roomInfo().localAddress.isEmpty(),
          "N25 房主关房：房客立即结束，原因是房主关闭");
    check(hostPeak == 3 && guestPeak == 3, "N25 结束时两端都用服务端在线峰值，不计房间人数");
    check(!pair.host.manager->running(), "N25 关房后房间不再运行");
}

/// 房主是陶瓦：中转口猜不中，要拿到端口后换转发。
void testJoinTerracotta() {
    using Network::SessionState;
    section("N37. 控制器加入陶瓦房主");
    QTcpServer game;
    Pair::serve(&game);
    quint16 gamePort = game.serverPort();
    QTcpServer host;
    serveTerracotta(&host, &gamePort);
    ControllerFixture f;
    f.controller->joinRoom(ScaffoldingCode::generate(), QStringLiteral("Alex"));
    FakeBackend::allow({host.serverPort(), game.serverPort()});
    f.networkReady({peerInfo(QStringLiteral("10.144.0.1"),
                             QStringLiteral("scaffolding-mc-server-%1").arg(host.serverPort()))},
                   QStringLiteral("10.144.0.2"));
    check(waitFor([&] { return f.controller->state() == SessionState::GuestActive; }, 6000), "N37 已加入");
    const Network::RoomInfo room = f.controller->roomInfo();
    check(playThrough(room.localAddress, 1024), "N37 能连到游戏", room.localAddress);
    waitFor([&] { return !f.controller->roomInfo().hostName.isEmpty(); }, 1000);
    check(f.controller->roomInfo().hostName == QStringLiteral("Terra") && f.controller->roomInfo().roomName.isEmpty() &&
              f.controller->roomInfo().lanAnnounced && f.controller->members().size() == 2,
          "N37 房主名来自标准成员表，其余留空");
    QTcpServer second;
    Pair::serve(&second);
    FakeBackend::allow({second.serverPort()});
    gamePort = second.serverPort();
    game.close();
    check(waitFor([&] { return playThrough(room.localAddress, 16); }, 12000) &&
              f.controller->state() == SessionState::GuestActive && f.controller->roomInfo().localAddress == room.localAddress,
          "N37 陶瓦房主换端口：跟到新端口，本机地址不变");
}

/// 选好本机端口到真正转发之间，端口被别的程序占走。
void testLocalPortTaken() {
    using Network::SessionState;
    section("N38. 本机端口临时被占");
    Pair pair;
    auto &guest = *pair.guest.controller;
    guest.joinRoom(pair.host.controller->roomInfo().inviteCode, QStringLiteral("Alex"));
    const quint16 chosen = pair.guest.manager->gameLocalPort();
    QTcpServer other;
    check(chosen != 0 && other.listen(QHostAddress::LocalHost, chosen), "N38 占掉选好的端口");
    pair.link();
    check(pair.guestActive(6000) &&
              guest.roomInfo().localAddress != QStringLiteral("127.0.0.1:%1").arg(chosen) &&
              playThrough(guest.roomInfo().localAddress, 1024),
          "N38 换一个端口照常加入", guest.roomInfo().localAddress);
}

/// 本机某张网卡的非回环 IPv4：游戏按广播包的源地址去连，用的就是这种。
QHostAddress adapterAddress() {
    for (const QHostAddress &address : QNetworkInterface::allAddresses()) {
        if (address.protocol() == QAbstractSocket::IPv4Protocol && !address.isLoopback() && !address.isLinkLocal()) {
            return address;
        }
    }
    return {};
}

/// 房客在游戏里连的本机端口：只听回环时，从局域网列表进会被拒绝。
void testGamePort() {
    section("N40. 房客的游戏端口：本机任一地址能连、别处不放行");
    const QHostAddress adapter = adapterAddress();
    check(!adapter.isNull(), "N40 本机有非回环地址");
    check(Network::LanDiscovery::isFromThisMachine(QHostAddress::LocalHost), "N40 回环算本机");
    check(Network::LanDiscovery::isFromThisMachine(adapter), "N40 网卡地址算本机");
    check(!Network::LanDiscovery::isFromThisMachine(QHostAddress(QStringLiteral("203.0.113.7"))),
          "N40 外部地址不算本机");

    {
        QTcpServer holder;
        check(holder.listen(QHostAddress::LocalHost, 0) && !Network::LocalGamePort::isFree(holder.serverPort()),
              "N40 只占回环也算占用");
        const quint16 port = holder.serverPort();
        holder.close();
        check(holder.listen(QHostAddress::AnyIPv4, port) && !Network::LocalGamePort::isFree(port),
              "N40 占全部地址算占用");
    }

    Pair pair;
    auto &guest = *pair.guest.controller;
    pair.join();
    check(pair.guestActive(6000), "N40 已加入");
    const QString local = guest.roomInfo().localAddress;
    const quint16 port = local.section(QLatin1Char(':'), 1).toUShort();
    check(playThrough(local, 1024, adapter), "N40 从非回环的本机地址能连到游戏", adapter.toString());
    check(!Network::LocalGamePort::isFree(port), "N40 在房间里时端口由启动器占着");

    QTcpSocket playing;
    playing.setProxy(QNetworkProxy(QNetworkProxy::NoProxy));
    playing.connectToHost(adapter, port);
    playing.write("hi");
    check(waitFor([&] { return playing.bytesAvailable() == 2; }, 2000), "N40 游戏连接已通");
    guest.leaveRoom();
    check(Network::LocalGamePort::isFree(port), "N40 离开后端口立即释放");
    check(waitFor([&] { return playing.state() == QAbstractSocket::UnconnectedState; }, 3000),
          "N40 离开后已接通的连接也收掉");
}

void testAdmission() {
    using Network::EndReason;
    using Network::MultiplayerErrorCode;
    using Network::SessionState;

    section("N33. 审批、踢出、拉黑与满员");
    {
        Pair pair(QStringLiteral("approval"));
        auto &host = *pair.host.controller;
        auto &guest = *pair.guest.controller;
        FakeBackend *engine = pair.host.fake;
        pair.join();
        check(waitFor([&] { return pair.requests.size() == 1; }, 3000) &&
                  pair.requests.first().name == QStringLiteral("Alex") && host.members().size() == 1,
              "N33 申请带名字，等批准的人不在成员列表里");
        check(waitFor([&] { return guest.roomInfo().awaitingApproval; }, 1000) &&
                  guest.state() == SessionState::GuestConnecting && guest.roomInfo().roomName.isEmpty(),
              "N33 房客知道在等批准，还看不到房间内容");
        host.respondJoinRequest(pair.requests.first().id, true);
        check(pair.guestActive() && !guest.roomInfo().awaitingApproval, "N33 批准后立即进入");
        check(pair.host.expired.isEmpty() && host.joinRequests().isEmpty(), "N33 处理过的申请不算过期");

        QTcpSocket playing;
        playing.connectToHost(QHostAddress::LocalHost,
                              guest.roomInfo().localAddress.section(QLatin1Char(':'), 1).toUShort());
        playing.write("hi");
        check(waitFor([&] { return playing.bytesAvailable() == 2; }, 2000), "N33 游戏连接已通");
        host.kickPeer(host.members().value(1).id);
        check(waitFor([&] { return guest.state() == SessionState::Ended; }, 1000) &&
                  pair.guest.ended == QList<EndReason>{EndReason::Kicked},
              "N33 踢出：房客立即结束");
        check(waitFor([&] { return playing.state() == QAbstractSocket::UnconnectedState; }, 1000) &&
                  host.members().size() == 1,
              "N33 踢出时游戏连接也断开");

        // 重新启动引擎的人是新节点；房主再次批准后拉黑。
        pair.guestNode = QStringLiteral("node-2");
        pair.join();
        check(waitFor([&] { return pair.requests.size() == 2; }, 3000), "N33 被踢的人再来要重新申请");
        host.respondJoinRequest(pair.requests.last().id, true);
        check(pair.guestActive(), "N33 再次批准");
        host.banPeer(host.members().value(1).id);
        check(waitFor([&] { return pair.guest.ended.size() == 2; }, 1000) &&
                  pair.guest.ended.last() == EndReason::Banned,
              "N33 拉黑：房客立即结束");
        pair.guestNode = QStringLiteral("node-3");
        pair.guestIp = QStringLiteral("10.144.0.7");
        pair.join();
        check(waitFor([&] { return guest.state() == SessionState::Error; }, 3000) &&
                  guest.lastError().code == MultiplayerErrorCode::JoinBanned && pair.requests.size() == 2,
              "N33 拉黑后换地址再来：直接告知，不再申请");
        check(pair.host.fake == engine && engine->processRunning(), "N33 批准、踢出、拉黑都没有重启引擎");
    }
    {
        Pair pair(QStringLiteral("approval"));
        auto &host = *pair.host.controller;
        auto &guest = *pair.guest.controller;
        pair.join();
        waitFor([&] { return pair.requests.size() == 1; }, 3000);
        host.respondJoinRequest(pair.requests.value(0).id, false);
        check(waitFor([&] { return guest.state() == SessionState::Error; }, 1000) &&
                  guest.lastError().code == MultiplayerErrorCode::JoinRejected && !guest.roomInfo().awaitingApproval,
              "N33 拒绝：房客收到结果");
        pair.guestNode = QStringLiteral("node-2");
        guest.retry();
        pair.link();
        check(waitFor([&] { return pair.requests.size() == 2; }, 3000), "N33 被拒绝的人重试是一次新申请");
        guest.resetToIdle();
        check(waitFor([&] { return !pair.host.expired.isEmpty(); }, 13000) &&
                  pair.host.expired == QStringList{pair.requests.last().id} && host.joinRequests().isEmpty(),
              "N33 申请人取消后申请过期");
    }
    {
        Pair pair(QStringLiteral("code"), 2);
        pair.join();
        check(pair.guestActive(), "N33 上限 2 人时第一位房客能进");
        ControllerFixture late;
        late.controller->joinRoom(pair.host.controller->roomInfo().inviteCode, QStringLiteral("Blake"));
        Network::PeerInfo one = peerInfo(pair.guestIp), two = peerInfo(QStringLiteral("10.144.0.3"));
        pair.host.networkReady({one, two});
        late.networkReady({pair.hostPeer()}, two.virtualIp);
        check(waitFor([&] { return late.controller->state() == SessionState::Error; }, 5000) &&
                  late.controller->lastError().code == MultiplayerErrorCode::RoomFull,
              "N33 满员的人收到「房间已满」");
        check(pair.guestState() == SessionState::GuestActive, "N33 不影响已在房间里的人");
    }
}

void testJoinTimeout() {
    using Network::MultiplayerErrorCode;
    using Network::SessionState;

    section("N36. 找不到房主与无法直连");
    ControllerFixture f;
    auto &controller = *f.controller;
    const auto expire = [&controller] {
        QMetaObject::invokeMethod(&controller, "onJoinTimeout", Qt::DirectConnection);
    };
    controller.joinRoom(ScaffoldingCode::generate(), QStringLiteral("Alex"));
    f.networkReady({peerInfo(QString(), QStringLiteral("PublicServer"))}, QStringLiteral("10.126.126.1"));
    expire();
    check(controller.state() == SessionState::Error && controller.lastError().code == MultiplayerErrorCode::HostNotFound &&
              controller.lastError().selfNat == QStringLiteral("FullCone") && controller.lastError().hostNat.isEmpty(),
          "N36 网络里没有房主：报找不到房主");
    controller.retry();
    Network::PeerInfo host = peerInfo(QStringLiteral("10.144.0.1"), QStringLiteral("scaffolding-mc-server-1025"));
    host.state = Network::PeerState::Relay;
    f.networkReady({host}, QStringLiteral("10.144.0.2"));
    waitFor([] { return false; }, 200);
    expire();
    check(controller.state() == SessionState::Error &&
              controller.lastError().code == MultiplayerErrorCode::DirectConnectFailed &&
              controller.lastError().hostNat == QStringLiteral("PortRestricted"),
          "N36 找到了但没有应答：报无法直连，带双方 NAT");
    controller.retry();
    f.networkReady({}, QStringLiteral("10.126.126.1"));
    expire();
    check(controller.state() == SessionState::Error &&
              controller.lastError().code == MultiplayerErrorCode::RelayUnreachable &&
              controller.lastError().stage == QStringLiteral("join"),
          "N36 一个发现节点都没连上：报无法接入联机网络");
}

void testHostNodeWait() {
    using Network::ConnectStep;
    using Network::MultiplayerErrorCode;
    using Network::SessionState;

    section("N42. 房主等发现节点");
    ControllerFixture f;
    auto &controller = *f.controller;
    QString problem;
    check(controller.createHostRoom(ControllerFixture::portRequest(), &problem), "N42 建房", problem);
    f.networkReady();
    check(controller.state() == SessionState::HostPreparing && controller.step() == ConnectStep::HostPrepareNetwork &&
              controller.diagnosticsSummary().contains(QStringLiteral("nodes=0")),
          "N42 一个发现节点都没连上时停在准备网络，诊断里节点表为空");
    QMetaObject::invokeMethod(&controller, "onHostNodeTimeout", Qt::DirectConnection);
    check(controller.state() == SessionState::Error &&
              controller.lastError().code == MultiplayerErrorCode::RelayUnreachable &&
              controller.lastError().stage == QStringLiteral("create"),
          "N42 30 秒没连上发现节点：报无法接入联机网络");

    ControllerFixture g;
    auto &ready = *g.controller;
    check(ready.createHostRoom(ControllerFixture::portRequest(), &problem), "N42 再建房", problem);
    g.networkReady();
    g.networkReadyWithNode();
    check(ready.state() == SessionState::HostActive && ready.diagnosticsSummary().contains(QStringLiteral("nodes=1")),
          "N42 节点表里出现节点后进入运行中");
    QMetaObject::invokeMethod(&ready, "onHostNodeTimeout", Qt::DirectConnection);
    check(ready.state() == SessionState::HostActive, "N42 已经连上节点后不再报节点超时");

    check(ready.resetInviteCode(&problem), "N42 运行中换码", problem);
    g.networkReady();
    check(ready.state() == SessionState::HostPreparing && ready.step() == ConnectStep::HostPrepareNetwork,
          "N42 换码后不能沿用上个网络的节点状态");
    QMetaObject::invokeMethod(&ready, "onHostNodeTimeout", Qt::DirectConnection);
    check(ready.state() == SessionState::Error &&
              ready.lastError().code == MultiplayerErrorCode::RelayUnreachable &&
              ready.lastError().stage == QStringLiteral("reset"),
          "N42 新网络发现节点超时归入换码阶段");
}

void testCoreInstall() {
    using Network::CoreInstallPhase;
    using Network::MultiplayerErrorCode;
    using Network::MultiplayerSessionController;
    using Network::SessionState;

    section("N26. 组件导入、取消与失败");
    ControllerFixture f(false);
    auto &controller = *f.controller;
    QString problem;
    check(controller.state() == SessionState::CoreMissing, "N26 没装组件时从 CoreMissing 开始");
    check(!controller.createHostRoom(ControllerFixture::portRequest(), &problem) &&
              controller.state() == SessionState::CoreMissing && f.errors.isEmpty(),
          "N26 没装组件不能建房，不进报错页", problem);

    QList<CoreInstallPhase> phases;
    QStringList finished;
    QList<MultiplayerErrorCode> failures;
    QObject::connect(&controller, &MultiplayerSessionController::coreInstallProgress, &controller,
                     [&phases](const Network::CoreInstallProgress &progress) { phases << progress.phase; });
    QObject::connect(&controller, &MultiplayerSessionController::coreInstallFinished, &controller,
                     [&finished](const QString &version) { finished << version; });
    QObject::connect(&controller, &MultiplayerSessionController::coreInstallFailed, &controller,
                     [&failures](MultiplayerErrorCode code, const QString &) { failures << code; });

    check(!controller.importCore(f.dir.filePath("missing.zip"), &problem) &&
              controller.state() == SessionState::CoreMissing,
          "N26 文件不存在时拒绝", problem);
    const QString wrong = f.dir.filePath("wrong.zip");
    check(makeRuntimeArchive(wrong, f.dir.filePath("wrong-pkg"), QByteArray("other")), "N26 造一个别的包");
    check(controller.importCore(wrong, &problem), "N26 开始导入", problem);
    check(controller.state() == SessionState::CoreInstalling, "N26 立即返回，后台校验");
    check(waitFor([&] { return !failures.isEmpty(); }, 5000) &&
              failures == QList<MultiplayerErrorCode>{MultiplayerErrorCode::CoreChecksumMismatch} &&
              controller.state() == SessionState::CoreMissing,
          "N26 校验不通过：报原因并回到 CoreMissing");

    check(controller.importCore(f.zip) && controller.cancelCoreInstall() &&
              controller.state() == SessionState::CoreMissing,
          "N26 校验中可以取消");
    waitFor([] { return false; }, 300);
    check(finished.isEmpty() && failures.size() == 1 && !controller.checkCoreStatus().installed,
          "N26 取消后不再安装，也不发完成或失败");

    phases.clear();
    check(controller.importCore(f.zip, &problem), "N26 导入正确的包", problem);
    check(waitFor([&] { return !finished.isEmpty(); }, 5000) && finished.first() == QStringLiteral("v1.0.0"),
          "N26 导入完成");
    check(phases == QList<CoreInstallPhase>{CoreInstallPhase::Verifying, CoreInstallPhase::Extracting},
          "N26 阶段依次是校验、解压");
    check(controller.state() == SessionState::Idle && controller.checkCoreStatus().installed && QFile::exists(f.zip),
          "N26 装好回到空闲，导入的原文件保留");

    check(controller.createHostRoom(ControllerFixture::portRequest(), &problem), "N26 装好能建房", problem);
    check(!controller.importCore(f.zip, &problem), "N26 房间运行中不能换组件", problem);
}

void testReconnectAndRetry() {
    using Network::MultiplayerSessionController;
    using Network::SessionState;

    section("N27. 断线重连与重试");
    ControllerFixture f;
    auto &controller = *f.controller;
    controller.setReconnectPolicy(2, 50);
    QString problem;
    check(controller.createHostRoom(ControllerFixture::portRequest(), &problem), "N27 建房", problem);
    f.networkReadyWithNode();
    check(controller.state() == SessionState::HostActive, "N27 房主运行中");

    QStringList progress;
    QObject::connect(&controller, &MultiplayerSessionController::reconnectProgress, &controller,
                     [&progress](int attempt, int max, int next, const QString &) {
                         progress << QStringLiteral("%1/%2:%3").arg(attempt).arg(max).arg(next > 0 ? 1 : 0);
                     });
    f.engineFailed();
    check(controller.state() == SessionState::Reconnecting, "N27 进入重连");
    check(waitFor([&progress] { return progress.size() == 2; }, 2000) &&
              progress == QStringList({QStringLiteral("1/2:1"), QStringLiteral("1/2:0")}),
          "N27 先报倒计时，再报正在重连", progress.join(QLatin1Char(' ')));
    f.networkReady();
    check(controller.state() == SessionState::HostActive && f.manager->serverPort() == 25565,
          "N27 重连后回到运行中，端口还在");

    f.engineFailed();
    controller.reconnectNow();
    f.engineFailed();
    controller.reconnectNow();
    check(f.errors.isEmpty(), "N27 次数没用完不报错");
    f.engineFailed();
    check(controller.state() == SessionState::Error && f.errors.size() == 1 &&
              f.errors.first().stage == QStringLiteral("reconnect"),
          "N27 次数用完进报错页，只报一次");
    check(controller.retry(&problem) && controller.state() == SessionState::HostPreparing, "N27 重试重新建房", problem);
    QCoreApplication::processEvents();
    check(f.manager->running(), "N27 重试后引擎没有被迟到的收尾停掉");

    // 先加入过、后来建房失败：重试的是建房。
    f.engineFailed();
    controller.resetToIdle();
    check(controller.joinRoom(ScaffoldingCode::generate(), QStringLiteral("房客"), &problem), "N27 加入", problem);
    controller.resetToIdle();
    check(controller.createHostRoom(ControllerFixture::portRequest(), &problem), "N27 再建房", problem);
    f.engineFailed();
    check(controller.state() == SessionState::Error && controller.retry() &&
              controller.roomInfo().role == Network::SessionRole::Host,
          "N27 重试按上一次的操作来");
}

void testProbe() {
    using Network::MultiplayerSessionController;

    section("N28. 网络检测");
    ControllerFixture f;
    QList<bool> results;
    QObject::connect(f.controller.get(), &MultiplayerSessionController::networkProbeUpdated, f.controller.get(),
                     [&results](bool available) { results << available; });
    QTcpServer node;
    check(node.listen(QHostAddress::LocalHost, 0), "N28 本机假节点");
    Network::MultiplayerConfigStore store;
    Network::MultiplayerConfig config;
    config.discoveryNode = QStringLiteral("http://127.0.0.1:%1").arg(node.serverPort());
    store.set(config);
    store.save();
    f.controller->probeNetwork();
    f.controller->probeNetwork();
    check(results.isEmpty(), "N28 立即返回");
    check(waitFor([&results] { return !results.isEmpty(); }, 5000) && results == QList<bool>{true},
          "N28 节点能连上，只报一次");
    node.close();
    results.clear();
    f.controller->probeNetwork();
    check(waitFor([&results] { return !results.isEmpty(); }, 6000) && results == QList<bool>{false},
          "N28 节点连不上");
    store.set(Network::MultiplayerConfig{});
    store.save();
}

void testEngineFailureCodes() {
    using Network::MultiplayerErrorCode;
    using Network::SessionState;

    section("N39. 引擎失败与重置邀请码的错误码");
    {
        ControllerFixture f;
        auto &controller = *f.controller;
        QString problem;
        check(controller.createHostRoom(ControllerFixture::portRequest(), &problem), "N39 房主建房", problem);
        f.engineFailed();
        check(controller.state() == SessionState::Error &&
                  controller.lastError().code == MultiplayerErrorCode::CoreStartFailed &&
                  controller.lastError().stage == QStringLiteral("create") &&
                  controller.lastError().message == QStringLiteral("引擎退出"),
              "N39 准备期间引擎退出：组件在时报启动失败，原因照旧");
    }
    {
        ControllerFixture f;
        auto &controller = *f.controller;
        QString problem;
        check(controller.createHostRoom(ControllerFixture::portRequest(), &problem), "N39 房主建房", problem);
        const QString core = f.runtime->current().coreBinary;
        check(!core.isEmpty() && QFile::remove(core) && QDir(QFileInfo(core).absolutePath()).exists() &&
                  f.runtime->installed().isEmpty() && !controller.checkCoreStatus().installed,
              "N39 程序文件被删、只剩目录时组件算没装", core);
        f.engineFailed();
        check(controller.state() == SessionState::Error &&
                  controller.lastError().code == MultiplayerErrorCode::CoreNotFound &&
                  controller.lastError().stage == QStringLiteral("create"),
              "N39 组件文件缺失时报找不到组件");
    }
    {
        ControllerFixture f;
        auto &controller = *f.controller;
        check(controller.joinRoom(ScaffoldingCode::generate(), QStringLiteral("Alex")), "N39 房客加入");
        f.engineFailed();
        check(controller.state() == SessionState::Error &&
                  controller.lastError().code == MultiplayerErrorCode::CoreStartFailed &&
                  controller.lastError().stage == QStringLiteral("join"),
              "N39 房客连接期间引擎退出：组件在时报启动失败");
    }
    {
        ControllerFixture f;
        auto &controller = *f.controller;
        controller.setReconnectPolicy(1, 30000);
        QString problem;
        check(controller.createHostRoom(ControllerFixture::portRequest(), &problem), "N39 房主建房", problem);
        f.networkReadyWithNode();
        f.engineFailed();
        check(controller.state() == SessionState::Reconnecting, "N39 房主进入重连");
        QMetaObject::invokeMethod(&controller, "onReconnectTimeout", Qt::DirectConnection);  // 发起重连
        QMetaObject::invokeMethod(&controller, "onReconnectTimeout", Qt::DirectConnection);  // 等超时
        check(controller.state() == SessionState::Error &&
                  controller.lastError().code == MultiplayerErrorCode::RelayUnreachable &&
                  controller.lastError().stage == QStringLiteral("reconnect") &&
                  !controller.lastError().message.isEmpty(),
              "N39 房主重连次数用完且最后一次是等待超时：无法接入联机网络");
    }
    {
        Pair pair;
        auto &guest = *pair.guest.controller;
        guest.setReconnectPolicy(1, 30000);
        pair.join();
        check(pair.guestActive(), "N39 房客已加入");
        pair.guest.fake->stop();
        pair.guest.engineFailed();
        check(guest.state() == SessionState::Reconnecting, "N39 房客进入重连");
        QMetaObject::invokeMethod(&guest, "onReconnectTimeout", Qt::DirectConnection);  // 发起重连
        QMetaObject::invokeMethod(&guest, "onReconnectTimeout", Qt::DirectConnection);  // 等超时
        check(guest.state() == SessionState::Error &&
                  guest.lastError().code == MultiplayerErrorCode::HandshakeTimeout &&
                  guest.lastError().stage == QStringLiteral("reconnect"),
              "N39 房客重连次数用完且最后一次是等待超时：连接超时");
    }
    {
        ControllerFixture f;
        auto &controller = *f.controller;
        QString problem;
        check(controller.createHostRoom(ControllerFixture::portRequest(), &problem), "N39 房主建房", problem);
        f.networkReadyWithNode();
        const QString rooms = f.dir.filePath("rooms");
        QDir(rooms).removeRecursively();
        QFile blocker(rooms);
        check(blocker.open(QIODevice::WriteOnly) && blocker.write("x") == 1, "N39 占住房间表目录");
        blocker.close();
        check(controller.resetInviteCode(&problem), "N39 重置邀请码", problem);
        check(controller.state() == SessionState::Error &&
                  controller.lastError().code == MultiplayerErrorCode::Unknown &&
                  controller.lastError().stage == QStringLiteral("reset") &&
                  !controller.lastError().message.isEmpty(),
              "N39 换码写盘失败：未知错误");
    }
    {
        ControllerFixture f;
        auto &controller = *f.controller;
        QString problem;
        check(controller.createHostRoom(ControllerFixture::portRequest(), &problem), "N39 房主建房", problem);
        f.networkReadyWithNode();
        const QString core = f.runtime->current().coreBinary;
        check(!core.isEmpty() && QFile::remove(core), "N39 删掉组件程序文件", core);
        check(controller.resetInviteCode(&problem), "N39 重置邀请码", problem);
        check(controller.state() == SessionState::Error &&
                  controller.lastError().code == MultiplayerErrorCode::CoreNotFound &&
                  controller.lastError().stage == QStringLiteral("reset"),
              "N39 换码成功但引擎起不来：找不到组件");
    }
}

void testResetInvite() {
    using Network::EndReason;
    using Network::SessionState;

    section("N31. 房间运行中重置邀请码（换网络）");
    Pair pair;
    auto &host = *pair.host.controller;
    pair.join();
    check(pair.guestActive(), "N31 房客已加入");
    const QString oldCode = host.roomInfo().inviteCode;
    const QString oldNetwork = pair.host.fake->config().networkName;
    QString problem;
    check(host.resetInviteCode(&problem), "N31 运行中重置邀请码", problem);
    check(host.roomInfo().inviteCode != oldCode && pair.host.fake->config().networkName != oldNetwork,
          "N31 邀请码与网络名已更换");
    check(host.members().size() == 1 && host.state() == SessionState::HostPreparing,
          "N31 换码清空其他成员，重新准备网络");
    pair.host.networkReady();
    check(host.state() == SessionState::HostPreparing, "N31 新引擎就绪后仍等待发现节点");
    pair.host.networkReadyWithNode();
    check(host.state() == SessionState::HostActive && pair.host.manager->running() &&
              pair.host.manager->serverPort() == pair.game.serverPort(),
          "N31 连上发现节点后恢复运行，游戏端口保留");
    check(waitFor([&] { return pair.guestState() == SessionState::Ended; }, 1000) &&
              pair.guest.ended == QList<EndReason>{EndReason::InviteReset},
          "N31 已加入的人立即断开，原因是房主重置了邀请码");
    pair.join();
    check(pair.guestActive() && pair.guest.controller->roomInfo().roomName == QStringLiteral("周末房间"),
          "N31 用新邀请码能加入");

    // 正在等批准的人同样按「重置」结束。
    Pair waiting(QStringLiteral("approval"));
    const bool waitingJoined = waiting.join();
    const bool waitingAsked = waitFor([&] { return waiting.requests.size() == 1; }, 10000);
    const bool waitingPending = waitFor([&] {
        return waiting.guestState() == SessionState::GuestConnecting &&
               waiting.guest.controller->roomInfo().awaitingApproval;
    }, 5000);
    check(waitingJoined && waitingAsked && waitingPending, "N31 房客在等批准",
          QStringLiteral("join=%1 requests=%2 state=%3 awaiting=%4")
              .arg(waitingJoined)
              .arg(waiting.requests.size())
              .arg(int(waiting.guestState()))
              .arg(waiting.guest.controller->roomInfo().awaitingApproval));
    check(waiting.host.controller->resetInviteCode(&problem), "N31 等批准时重置邀请码", problem);
    check(waitFor([&] { return waiting.guestState() == SessionState::Ended; }, 5000) &&
              waiting.guest.ended == QList<EndReason>{EndReason::InviteReset},
          "N31 等批准的房客也以邀请码已重置结束",
          QStringLiteral("state=%1 ended=%2")
              .arg(int(waiting.guestState()))
              .arg(waiting.guest.ended.size()));
}

void testServerLink() {    section("N18. 服务端端口联动");
    QTemporaryDir fixture;
    check(fixture.isValid(), "N18 夹具目录");
    if (!fixture.isValid()) return;
    const QString serverDir = fixture.filePath("server");
    QDir().mkpath(serverDir);
    QFile properties(QDir(serverDir).filePath(QStringLiteral("server.properties")));
    check(properties.open(QIODevice::WriteOnly), "N18 写服务端配置");
    properties.write("motd=hi\nserver-port=25577\n");
    properties.close();

    QString problem;
    check(NetworkServerLink::readServerPort(serverDir, &problem) == 25577, "N18 读到端口", problem);

    Network::NetworkManager manager(fixture.filePath("rooms"), fixture.filePath("runtime"));
    NetworkServerLink link(&manager);
    check(link.sync(serverDir, &problem), "N18 端口交给联机层", problem);
    check(manager.serverPort() == 25577, "N18 管理器拿到端口");
    check(link.port() == 25577 && link.serverDirectory() == serverDir, "N18 记住服务端目录");
    link.clear();
    check(manager.serverPort() == 0, "N18 停止后清空端口");

    check(!NetworkServerLink::readServerPort(fixture.filePath("missing"), &problem), "N18 缺配置返回失败");
    check(!problem.isEmpty(), "N18 带原因");
}

void testUdpSocketsIgnoreApplicationProxy() {
    section("N41. 进程级 HTTP 代理下的 UDP 套接字");
    // 设置 → 下载 → 代理 填手动 HTTP 代理时，QUdpSocket 建不出套接字：取 UDP 端口、局域网监听与广播
    // 都得直连。用例放在最后跑，跑完把进程级代理恢复原样。
    const QNetworkProxy saved = QNetworkProxy::applicationProxy();
    QNetworkProxy::setApplicationProxy(QNetworkProxy(QNetworkProxy::HttpProxy, QStringLiteral("127.0.0.1"), 7897));

    QString portProblem;
    const quint16 port = NetworkSecurityPolicy::pickUdpPort(&portProblem);

    Network::LanWorldListener listener;
    QString listenProblem;
    const bool listening = listener.start(0, &listenProblem);

    QNetworkProxy::setApplicationProxy(saved);

    check(port != 0, "N41 手动 HTTP 代理下也能取到 UDP 端口", portProblem);
    check(listening, "N41 手动 HTTP 代理下局域网监听也能起", listenProblem);
}

}  // namespace

void runNetworkTests() {
    testStateMachine();
    testDerive();
    testSecurityPolicy();
    testMasking();
    testPeerParsing();
    testDiscoveryNodeParsing();
    testProxyParsing();
    testRuntimeManager();
    testRoomStore();
    testScaffoldingCode();
    testScaffoldingProtocol();
    testInfoServer();
    testTerracottaHost();
    testServerBridge();
    testManager();
    testSessionState();
    testMultiplayerConfig();
    testLanDiscovery();
    testSessionController();
    testResetInvite();
    testLanSource();
    testTwoSides();
    testJoinTerracotta();
    testLocalPortTaken();
    testGamePort();
    testAdmission();
    testJoinTimeout();
    testHostNodeWait();
    testCoreInstall();
    testReconnectAndRetry();
    testEngineFailureCodes();
    testProbe();
    testServerLink();
    testReviewFixes();
    testUdpSocketsIgnoreApplicationProxy();
}
