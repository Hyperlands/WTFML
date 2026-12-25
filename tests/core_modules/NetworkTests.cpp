/**
 * @file NetworkTests.cpp
 * @brief 联机兼容层：房间状态机、安全策略与 EasyTier 输出解析的断言。
 *
 * 这些用例不启动真实引擎：进程与 RPC 的效果靠 parsePeerTable / applyRpcStatus
 * 固定下来，状态机是纯函数。真机联机验收另见 docs/features/MULTIPLAYER.md。
 */

#include "Support.hpp"

#include "network/EasyTierBackend.hpp"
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
#include "util/ZipUtil.hpp"

#include <QCryptographicHash>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QEventLoop>
#include <QElapsedTimer>
#include <QTcpServer>
#include <QTemporaryDir>
#include <QThread>
#include <QTimer>
#include <QUdpSocket>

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
    check(monitor.apply(ready) == RoomState::NetworkReady, "N3 跳到 NetworkReady（两跳内允许）");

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
    check(NetworkSecurityPolicy::newRpcToken() != NetworkSecurityPolicy::newRpcToken(), "N4 令牌每次不同");

    section("N5. 引擎配置");
    const Network::RoomConfig room = sampleRoom();
    const QString config = NetworkSecurityPolicy::easyTierConfig(room, Network::PolicyOptions{}, 45678, 45679);
    check(config.contains(QStringLiteral("rpc_portal = \"127.0.0.1:45678\"")), "N5 RPC 只监听回环");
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
    const QStringList args = NetworkSecurityPolicy::easyTierArguments(room, Network::PolicyOptions{});
    const QString joined = args.join(QLatin1Char(' '));
    check(args.contains(QStringLiteral("--p2p-only")), "N6 默认 p2p-only");
    check(args.contains(QStringLiteral("127.0.0.1/32")), "N6 RPC 白名单写死回环");
    check(!joined.contains(room.networkSecret), "N6 命令行没有房间凭据");
    check(!joined.contains(room.networkName), "N6 命令行没有网络名");

    section("N23. 无网卡模式与端口转发");
    Network::RoomConfig tunless = room;
    tunless.noTun = true;
    tunless.portForwards = {Network::PortForwardRule{QStringLiteral("tcp"),
                                                     QStringLiteral("127.0.0.1:25600"),
                                                     QStringLiteral("10.144.0.2:25565")}};
    const QString tunlessConfig = NetworkSecurityPolicy::easyTierConfig(tunless, Network::PolicyOptions{}, 45680, 45681);
    check(tunlessConfig.contains(QStringLiteral("no_tun = true")), "N23 配置关掉虚拟网卡");
    check(tunlessConfig.contains(QStringLiteral("bind_device = false")), "N23 同时关掉 bind_device");
    check(!tunlessConfig.contains(QStringLiteral("no_tun = false")), "N23 不残留旧开关");
    const QStringList tunlessArgs = NetworkSecurityPolicy::easyTierArguments(tunless, Network::PolicyOptions{});
    check(tunlessArgs.contains(QStringLiteral("--no-tun")), "N23 参数带 --no-tun");
    check(tunlessArgs.contains(QStringLiteral("--port-forward")), "N23 参数带 --port-forward");
    check(tunlessArgs.contains(QStringLiteral("tcp://127.0.0.1:25600/10.144.0.2:25565")),
          "N23 转发规则格式正确");
}

void testReviewFixes() {
    section("N31. 2.6.4 接入修正");
    // 房主固定虚拟地址：独自在线时 DHCP 不分配 IP，邀请码生成不出来。
    Network::RoomConfig room = sampleRoom();
    room.staticIpv4 = QStringLiteral("10.144.0.1/24");
    room.peers.clear();
    const QString hostConfig = NetworkSecurityPolicy::easyTierConfig(room, Network::PolicyOptions{}, 45001, 45002);
    check(hostConfig.contains(QStringLiteral("ipv4 = \"10.144.0.1/24\"")),
          "N31 房主写死虚拟地址");
    check(!hostConfig.contains(QStringLiteral("dhcp = true")), "N31 房主不走 DHCP");
    Network::RoomConfig guestRoom = room;
    guestRoom.staticIpv4.clear();
    const QString guestConfig = NetworkSecurityPolicy::easyTierConfig(guestRoom, Network::PolicyOptions{}, 45001, 45002);
    check(guestConfig.contains(QStringLiteral("dhcp = true")), "N31 房客用 DHCP");

    // 发现节点：--external-node 只能传一次，两个内置节点必须写进 [[peer]]。
    room.peers = {QStringLiteral("https://etnode.zkitefly.eu.org/node1"),
                  QStringLiteral("https://etnode.zkitefly.eu.org/node2"),
                  QStringLiteral("udp://public.easytier.top:11010")};
    const QString discoveryConfig = NetworkSecurityPolicy::easyTierConfig(room, Network::PolicyOptions{}, 45003, 45004);
    check(discoveryConfig.count(QStringLiteral("[[peer]]")) == 3 &&
              discoveryConfig.contains(QStringLiteral("uri = \"https://etnode.zkitefly.eu.org/node1\"")) &&
              discoveryConfig.contains(QStringLiteral("uri = \"https://etnode.zkitefly.eu.org/node2\"")),
          "N31 发现节点和普通节点都写进 [[peer]]");
    const QString joinedArgs = NetworkSecurityPolicy::easyTierArguments(room, Network::PolicyOptions{}).join(QLatin1Char(' '));
    check(!joinedArgs.contains(QStringLiteral("--external-node")), "N31 命令行不再传 --external-node");

    // 需房主批准（无网卡）：按虚拟 IP 的 ACL 放行清单，默认拒绝。
    room.peers.clear();
    room.enforceAllowedSources = true;
    room.allowedSourceIps = {QStringLiteral("10.144.0.2"), QStringLiteral("not-an-ip")};
    const QString aclConfig = NetworkSecurityPolicy::easyTierConfig(room, Network::PolicyOptions{}, 45005, 45006);
    check(aclConfig.contains(QStringLiteral("[[acl.acl_v1.chains]]")) &&
              aclConfig.contains(QStringLiteral("default_action = 2")) &&
              aclConfig.contains(QStringLiteral("source_ips = [\"10.144.0.2/32\"]")),
          "N31 审批用 ACL 只放行已批准 IP（非法 IP 被丢弃）");
    room.allowedSourceIps.clear();
    const QString noApproved = NetworkSecurityPolicy::easyTierConfig(room, Network::PolicyOptions{}, 45005, 45006);
    check(noApproved.contains(QStringLiteral("[[acl.acl_v1.chains]]")) &&
              noApproved.contains(QStringLiteral("default_action = 2")) &&
              !noApproved.contains(QStringLiteral("[[acl.acl_v1.chains.rules]]")),
          "N31 一个都没批时只留默认拒绝链（不写空 source_ips 的放行规则）");

    // 固定运行时版本与校验值写在后端。
    const Network::RuntimePackage pkg = Network::NetworkRuntimeManager::defaultPackage();
    QString pkgProblem;
    check(Network::NetworkRuntimeManager::packageLooksTrusted(pkg, &pkgProblem) &&
              pkg.version == QStringLiteral("v2.6.4") &&
              pkg.sha256.size() == 64 && pkg.sizeBytes == 32657720,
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
    section("N8. easytier-cli 节点表解析");
    const QString text = QStringLiteral(
        "peer_id | hostname | ipv4 | cost | latency\n"
        "11111111-2222-3333-4444-555555555555 | alice | 10.126.0.3 | p2p | 12ms\n"
        "aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee | bob | 10.126.0.4 | relay | 89 ms\n"
        "----+----+----+\n");
    const QList<Network::PeerInfo> peers = EasyTierBackend::parsePeerTable(text);
    check(peers.size() == 2, "N8 解析出两个节点", QString::number(peers.size()));
    if (peers.size() == 2) {
        check(peers[0].virtualIp == QStringLiteral("10.126.0.3"), "N8 第一个节点地址");
        check(peers[0].state == Network::PeerState::P2p, "N8 直连节点");
        check(peers[0].latencyMs == 12, "N8 延迟 12ms");
        check(peers[1].state == Network::PeerState::Relay, "N8 中继节点");
        check(peers[1].relayed, "N8 中继标记");
        check(peers[1].latencyMs == 89, "N8 延迟容忍空格");
    }
    check(EasyTierBackend::parsePeerTable(QStringLiteral("no peers here")).isEmpty(), "N8 表头不产出节点");

    // cost=Local 是本机：只写进 selfVirtualIp，不算成员；延迟列没有 ms 也能读。
    QString selfIp;
    const QString withSelf = QStringLiteral(
        "peer_id | hostname | ipv4 | cost | latency\n"
        "self | me | 10.126.0.2 | Local | 0\n"
        "22222222-3333-4444-5555-666666666666 | carol | 10.126.0.5 | p2p | 7\n");
    const QList<Network::PeerInfo> withoutSelf = EasyTierBackend::parsePeerTable(withSelf, &selfIp);
    check(selfIp == QStringLiteral("10.126.0.2"), "N8 认出自机地址", selfIp);
    check(withoutSelf.size() == 1, "N8 本机不计入成员");
    if (withoutSelf.size() == 1) check(withoutSelf.first().latencyMs == 7, "N8 延迟没有 ms 也能读");
}

void testPeerJson() {
    section("N30. easytier-cli -o json peer 解析");
    const QByteArray body = R"([
        {"ipv4":"10.126.0.2","hostname":"me","cost":"Local","latency_ms":0},
        {"ipv4":"10.126.0.3","hostname":"alice","cost":"p2p","latency_ms":8,"nat_type":"PortRestricted"},
        {"ipv4":"10.126.0.4","hostname":"bob","cost":"relay","latency_ms":40,"nat_type":"Symmetric"}])";
    QList<Network::PeerInfo> peers;
    QString selfIp;
    QString problem;
    check(EasyTierBackend::parsePeerJson(body, &peers, &selfIp, &problem), "N30 解析数组", problem);
    check(selfIp == QStringLiteral("10.126.0.2"), "N30 本机地址单独给出", selfIp);
    check(peers.size() == 2, "N30 本机不算成员", QString::number(peers.size()));
    if (peers.size() == 2) {
        check(peers[0].state == Network::PeerState::P2p, "N30 直连节点");
        check(peers[0].latencyMs == 8, "N30 延迟取 latency_ms");
        check(peers[0].natType == QStringLiteral("PortRestricted"), "N30 NAT 类型");
        check(peers[1].state == Network::PeerState::Relay && peers[1].relayed, "N30 中继节点");
    }

    const QByteArray wrapped = R"({"peers":[
        {"ipv4":"10.126.0.2","cost":"Local"},
        {"ipv4":"10.126.0.6","cost":"p2p","latency":12}]})";
    peers.clear();
    selfIp.clear();
    check(EasyTierBackend::parsePeerJson(wrapped, &peers, &selfIp, &problem), "N30 支持 peers 包装");
    check(peers.size() == 1 && peers.first().latencyMs == 12, "N30 latency 数值也能读");

    peers.clear();
    check(!EasyTierBackend::parsePeerJson(QByteArrayLiteral("not json"), &peers, &selfIp, &problem),
          "N30 非 JSON 被拒");
    check(!problem.isEmpty(), "N30 带原因");

    // EasyTier 2.6.4 的实际输出（两台本机实例直连时 easytier-cli -o json peer 的原样）：
    // 延迟字段是字符串 lat_ms（可带小数，本机是 "-"），cost 小写 p2p / Local。
    const QByteArray real264 = R"([
      {
        "cidr": "10.126.126.2/24",
        "ipv4": "10.126.126.2",
        "hostname": "wtfml-guest",
        "cost": "Local",
        "lat_ms": "-",
        "loss_rate": "-",
        "rx_bytes": "-",
        "tx_bytes": "-",
        "tunnel_proto": "-",
        "nat_type": "Symmetric",
        "id": "3223425176",
        "version": "2.6.4-8428a89d"
      },
      {
        "cidr": "10.126.126.1/24",
        "ipv4": "10.126.126.1",
        "hostname": "scaffolding-mc-server-25565",
        "cost": "p2p",
        "lat_ms": "0.25",
        "loss_rate": "0.0%",
        "rx_bytes": "1.81 kB",
        "tx_bytes": "2.11 kB",
        "tunnel_proto": "udp",
        "nat_type": "Symmetric",
        "id": "1034806280",
        "version": "2.6.4-8428a89d"
      }])";
    peers.clear();
    selfIp.clear();
    check(EasyTierBackend::parsePeerJson(real264, &peers, &selfIp, &problem), "N30 解析 2.6.4 实际输出", problem);
    check(selfIp == QStringLiteral("10.126.126.2"), "N30 2.6.4 本机虚拟 IP", selfIp);
    check(peers.size() == 1 && peers.first().virtualIp == QStringLiteral("10.126.126.1") &&
              peers.first().hostname == QStringLiteral("scaffolding-mc-server-25565") &&
              peers.first().state == Network::PeerState::P2p && peers.first().latencyMs == 0,
          "N30 2.6.4 对端直连与延迟（0.25 取整）",
          peers.isEmpty() ? QStringLiteral("<empty>") : QString::number(peers.first().latencyMs));
}

void testRpcMapping() {
    section("N9. RPC JSON 映射");
    const QByteArray body = R"({"data":{"virtual_ipv4":"10.126.0.2/24","peers":[
        {"peer_id":"p1","ipv4":"10.126.0.3","latency_ms":8,"route":"p2p"},
        {"peer_id":"p2","ipv4":"10.126.0.4","relay":true}]}})";
    const QJsonDocument document = QJsonDocument::fromJson(body);
    Network::NetworkSnapshot snapshot;
    QString problem;
    check(EasyTierBackend::applyRpcStatus(document.object(), &snapshot, &problem), "N9 能认出字段");
    check(snapshot.localVirtualIp == QStringLiteral("10.126.0.2"), "N9 虚拟地址去掉掩码");
    check(snapshot.onlinePeers == 2, "N9 在线节点数");
    check(snapshot.p2pPeers == 1, "N9 P2P 节点数");
    check(snapshot.relayActive, "N9 识别中继");

    Network::NetworkSnapshot empty;
    check(!EasyTierBackend::applyRpcStatus(QJsonObject{}, &empty, &problem), "N9 空对象判失败");
    check(!problem.isEmpty(), "N9 失败带原因");
}

QString sha256Of(const QString &path) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return {};
    QCryptographicHash hash(QCryptographicHash::Sha256);
    hash.addData(file.readAll());
    return QString::fromLatin1(hash.result().toHex());
}

bool makeRuntimeArchive(const QString &archivePath, const QString &workDir, const QByteArray &payload) {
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
        ZipUtil::ZipSource{NetworkRuntimeManager::coreBinaryName(), core},
        ZipUtil::ZipSource{NetworkRuntimeManager::cliBinaryName(), cli},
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
    check(makeRuntimeArchive(zip2, fixture.filePath("pkg2"), QByteArray("core-v2")), "N11 造出 v2 包");
    RuntimePackage third;
    third.version = QStringLiteral("v2.0.0");
    third.sha256 = sha256Of(zip2);
    check(manager.installFromArchive(zip2, third, &problem), "N11 安装 v2", problem);
    check(manager.current().version == QStringLiteral("v2.0.0"), "N11 当前是 v2");
    check(manager.versions() == QStringList({QStringLiteral("v1.0.0"), QStringLiteral("v2.0.0")}),
          "N11 两个版本都在盘上");

    check(manager.rollback(&problem), "N11 回滚到上一版", problem);
    check(manager.current().version == QStringLiteral("v1.0.0"), "N11 回滚后当前是 v1");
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

/// 假后端：只把状态和快照推给 NetworkManager，不碰进程。
class FakeBackend final : public Network::NetworkBackend {
public:
    explicit FakeBackend(QObject *parent = nullptr) : Network::NetworkBackend(parent) {}

    Network::EngineKind kind() const override { return Network::EngineKind::EasyTier; }
    Network::BackendCapabilities capabilities() const override {
        Network::BackendCapabilities capabilities;
        capabilities.peerList = true;
        capabilities.relayDetection = true;
        capabilities.p2pOnlyMode = true;
        return capabilities;
    }
    bool start(const Network::RoomConfig &config, QString *) override {
        m_config = config;
        m_running = true;
        emit stateChanged(Network::RoomState::Starting);
        return true;
    }
    void stop() override {
        m_running = false;
        emit stateChanged(Network::RoomState::Stopped);
    }
    Network::NetworkSnapshot snapshot() const override { return m_snapshot; }
    bool processRunning() const override { return m_running; }

    void push(const Network::NetworkSnapshot &snapshot) {
        m_snapshot = snapshot;
        emit stateChanged(snapshot.state);
        emit snapshotChanged(snapshot);
    }
    Network::RoomConfig config() const { return m_config; }

private:
    bool m_running = false;
    Network::RoomConfig m_config;
    Network::NetworkSnapshot m_snapshot;
};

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

    ScaffoldingInfoServer server;
    check(server.start(QStringLiteral("127.0.0.1"), 0, &problem), "N19 服务器监听", problem);
    server.setServerPort(25566);

    ScaffoldingInfoClient client;
    QEventLoop loop;
    QTimer guard;
    guard.setSingleShot(true);
    guard.start(5000);
    quint16 resolved = 0;
    QObject::connect(&client, &ScaffoldingInfoClient::serverPortResolved, &loop,
                     [&](quint16 value) {
                         resolved = value;
                         loop.quit();
                     });
    QObject::connect(&guard, &QTimer::timeout, &loop, &QEventLoop::quit);
    check(client.connectTo(QStringLiteral("127.0.0.1"), server.listeningPort(), QStringLiteral("guest"),
                           QStringLiteral("machine"), &problem),
          "N19 客户端发起连接", problem);
    loop.exec();
    check(resolved == 25566, "N19 协商出服务端端口", QString::number(resolved));
    client.stop();

    // 房主还没打开世界：先回「未就绪」，打开后房客自己再问到端口，中间不报错。
    server.setServerPort(0);
    ScaffoldingInfoClient early;
    int handshakes = 0;
    QStringList failures;
    resolved = 0;
    QObject::connect(&early, &ScaffoldingInfoClient::handshaken, [&handshakes] { ++handshakes; });
    QObject::connect(&early, &ScaffoldingInfoClient::failed,
                     [&failures](const QString &failure, const QString &) { failures << failure; });
    QObject::connect(&early, &ScaffoldingInfoClient::serverPortResolved,
                     [&resolved](quint16 value) { resolved = value; });
    early.connectTo(QStringLiteral("127.0.0.1"), server.listeningPort(), QStringLiteral("guest"),
                    QStringLiteral("machine"));
    QElapsedTimer clock;
    clock.start();
    while (resolved == 0 && clock.elapsed() < 11000) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
        if (clock.elapsed() > 4500) server.setServerPort(25569);  // 至少经过一轮「未就绪」后的重问
    }
    check(handshakes == 1 && failures.isEmpty(), "N19 未就绪不算失败", failures.join(QLatin1Char(',')));
    check(resolved == 25569, "N19 房主打开世界后拿到端口", QString::number(resolved));
    early.stop();
    server.stop();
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
    check(!SessionStateMachine::errorSuggestion(MultiplayerErrorCode::HostNotFound).isEmpty(),
          "N20 错误码带建议");
    check(SessionStateMachine::errorSuggestion(MultiplayerErrorCode::None).isEmpty(),
          "N20 无错误时没有建议");
}

void testMultiplayerConfig() {
    using Network::MultiplayerConfig;
    using Network::MultiplayerConfigStore;

    section("N21. 联机设置（Multiplayer/*）");
    MultiplayerConfigStore store;
    store.load();
    MultiplayerConfig config;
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

    LanWorldListener listener;
    check(listener.start(0, &problem), "N22 监听器启动", problem);
    if (!listener.isListening()) return;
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
    sender.writeDatagram(LanDiscovery::encode(QStringLiteral("世界"), 25567), QHostAddress::LocalHost,
                        listener.listeningPort());
    loop.exec();
    check(detected == 25567, "N22 收到局域网世界", QString::number(detected));
    listener.stop();

    LanWorldBeacon beacon;
    check(beacon.start(25568, QStringLiteral("世界"), &problem), "N22 广播器启动", problem);
    check(beacon.isActive() && beacon.port() == 25568, "N22 广播器在跑");
    beacon.stop();
    check(!beacon.isActive(), "N22 广播器已停");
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
    void networkReady(const QList<Network::PeerInfo> &peers = {}) {
        Network::NetworkSnapshot snapshot;
        snapshot.state = peers.isEmpty() ? Network::RoomState::NetworkReady : Network::RoomState::P2pEstablished;
        snapshot.localVirtualIp = QStringLiteral("10.144.0.1");
        snapshot.peers = peers;
        fake->push(snapshot);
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

template <typename Condition>
bool waitFor(Condition condition, int timeoutMs) {
    QElapsedTimer clock;
    clock.start();
    while (!condition() && clock.elapsed() < timeoutMs) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        QThread::msleep(5);
    }
    return condition();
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

    f.networkReady();
    check(controller.state() == SessionState::HostActive && controller.step() == ConnectStep::HostReady,
          "N24 网络就绪后进入运行中");
    check(controller.roomInfo().startedAt.isValid(), "N24 记下开始时间");
    check(controller.members().size() == 1 && controller.members().first().isSelf &&
              controller.members().first().isHost &&
              controller.members().first().name == QStringLiteral("房主"),
          "N24 成员里先有自己");

    f.networkReady({peerInfo(QString(), QStringLiteral("etnode")), peerInfo(QStringLiteral("10.144.0.3")),
                    peerInfo(QStringLiteral("10.144.0.2"))});
    const QList<Network::MemberInfo> members = controller.members();
    check(members.size() == 3, "N24 发现节点不算成员", QString::number(members.size()));
    check(members.size() == 3 && members.at(1).virtualIp == QStringLiteral("10.144.0.2") &&
              members.at(1).link == LinkMode::Direct && members.at(1).latencyMs == 18,
          "N24 成员按虚拟 IP 排好，带连接方式与延迟");

    check(controller.diagnosticsSummary().contains(QStringLiteral("role=host")), "N24 诊断带角色");
    const QString exportDir = f.dir.filePath("logs");
    check(controller.exportLogs(exportDir, &problem), "N24 导出日志", problem);
    check(QFileInfo::exists(QDir(exportDir).filePath(QStringLiteral("multiplayer.log"))), "N24 日志落盘");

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
              f.manager->running() && controller.members().size() == 2,
          "N32 重新监听回到等待世界，引擎与成员不断开");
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

void testJoinRequests() {
    section("N33. 入房申请：不进成员列表、批准与过期");
    ControllerFixture f;
    auto &controller = *f.controller;
    QString problem;
    Network::HostRoomRequest request = ControllerFixture::portRequest();
    request.accessMode = QStringLiteral("approval");
    check(controller.createHostRoom(request, &problem), "N33 建房", problem);
    check(controller.roomInfo().accessMode == QStringLiteral("approval"), "N33 访问方式");
    const auto first = peerInfo(QStringLiteral("10.144.0.2"));
    const auto second = peerInfo(QStringLiteral("10.144.0.3"));
    f.networkReady({first, second});
    check(controller.joinRequests().size() == 2 && controller.members().size() == 1,
          "N33 等待批准的人只在申请列表里");
    if (controller.joinRequests().size() != 2) return;

    f.networkReady({first});
    check(controller.joinRequests().size() == 1 && f.expired == QStringList{second.virtualIp},
          "N33 对方离开后申请过期", f.expired.join(QLatin1Char(',')));
    controller.respondJoinRequest(controller.joinRequests().first().id, true);
    check(controller.joinRequests().isEmpty() && f.expired.size() == 1, "N33 处理后移除，不算过期");
    f.networkReady({first, second});
    check(controller.members().size() == 2 && controller.joinRequests().size() == 1, "N33 批准的人进成员列表");
    controller.respondJoinRequest(second.virtualIp, false);
    f.networkReady({first, second});
    check(controller.joinRequests().isEmpty() && controller.members().size() == 2, "N33 拒绝后不反复申请");
}

void testGuestMapping() {
    using Network::ConnectStep;
    using Network::SessionState;

    section("N25. 房客端口映射与引擎重启");
    ControllerFixture f;
    auto &controller = *f.controller;
    QString problem;
    check(controller.joinRoom(ScaffoldingCode::generate(), QStringLiteral("房客"), &problem), "N25 加入房间", problem);
    check(controller.state() == SessionState::GuestConnecting &&
              controller.step() == ConnectStep::GuestPrepareEnvironment,
          "N25 连接中");
    check(f.fake != nullptr && f.fake->config().portForwards.isEmpty(), "N25 发现房主前没有转发规则");
    check(f.fake != nullptr && f.fake->config().noTun, "N25 房客用无网卡模式");
    f.networkReady({peerInfo(QStringLiteral("10.144.0.5"))});
    check(controller.step() == ConnectStep::GuestConnectHost && controller.state() == SessionState::GuestConnecting,
          "N25 网络就绪后连接房主，看到别的节点不算已加入");
    QMetaObject::invokeMethod(f.manager.get(), "guestHostConnected", Qt::DirectConnection);
    check(controller.step() == ConnectStep::GuestFetchWorld && controller.state() == SessionState::GuestConnecting,
          "N25 房主有应答后等世界信息");

    // 模拟联机信息协议解出房主虚拟地址与服务端口。
    const auto resolve = [&f] {
        return QMetaObject::invokeMethod(f.manager.get(), "guestHostResolved", Qt::DirectConnection,
                                         Q_ARG(QString, QStringLiteral("10.144.0.3")), Q_ARG(quint16, 25565));
    };
    check(resolve(), "N25 触发房主地址解析");
    const Network::RoomInfo room = controller.roomInfo();
    check(controller.state() == SessionState::GuestActive && room.startedAt.isValid(), "N25 已加入");
    check(room.localAddress.startsWith(QStringLiteral("127.0.0.1:")), "N25 给出本机映射地址", room.localAddress);
    check(room.lanAnnounced && room.gamePort == 0, "N25 已进局域网列表");
    check(f.fake != nullptr && f.fake->config().portForwards.size() == 1, "N25 重启后带上转发规则");
    if (f.fake != nullptr && f.fake->config().portForwards.size() == 1) {
        const Network::PortForwardRule rule = f.fake->config().portForwards.first();
        check(rule.bindAddr == room.localAddress, "N25 转发绑定与映射地址一致", rule.bindAddr);
        check(rule.dstAddr == QStringLiteral("10.144.0.3:25565"), "N25 转发目标是房主", rule.dstAddr);
    }

    f.networkReady({peerInfo(QStringLiteral("10.144.0.3"), QStringLiteral("scaffolding-mc-server-30000"))});
    check(controller.members().size() == 2 && controller.members().at(1).isHost, "N25 认出房主");
    f.engineFailed();
    check(controller.state() == SessionState::Reconnecting &&
              controller.members().at(1).link == Network::LinkMode::Disconnected,
          "N25 断线后成员显示断开");
    controller.reconnectNow();
    check(f.manager->running() && controller.state() == SessionState::Reconnecting, "N25 立即重连，等房主应答");
    resolve();
    check(controller.state() == SessionState::GuestActive && controller.roomInfo().localAddress == room.localAddress,
          "N25 重连后本机地址不变");
    controller.leaveRoom();
    check(f.ended == QList<Network::EndReason>{Network::EndReason::LeftBySelf}, "N25 离开");
    QCoreApplication::processEvents();
    check(controller.joinRoom(ScaffoldingCode::generate(), QStringLiteral("房客"), &problem) &&
              f.fake->config().portForwards.isEmpty(),
          "N25 再加入别的房间不带旧转发规则", problem);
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
    f.networkReady();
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

void testApprovalFlow() {
    using Network::ScaffoldingInfoClient;
    using Network::ScaffoldingInfoServer;

    section("N29. 需房主批准");
    QTemporaryDir fixture;
    QString problem;
    ScaffoldingInfoServer server;
    check(server.start(QStringLiteral("127.0.0.1"), 0, &problem), "N29 服务器监听", problem);
    if (!server.isListening()) return;
    server.setServerPort(25571);
    server.setRequireApproval(true);

    QString requestId;
    QString requestAddress;
    QObject::connect(&server, &ScaffoldingInfoServer::joinRequestReceived, &server,
                     [&](const QString &id, const QString &address) {
                         requestId = id;
                         requestAddress = address;
                         server.approve(id);
                     });

    ScaffoldingInfoClient client;
    quint16 resolved = 0;
    QObject::connect(&client, &ScaffoldingInfoClient::serverPortResolved,
                     [&resolved](quint16 port) { resolved = port; });
    check(client.connectTo(QStringLiteral("127.0.0.1"), server.listeningPort(),
                           QStringLiteral("guest"), QStringLiteral("machine"), &problem),
          "N29 房客发起连接", problem);

    QElapsedTimer wait;
    wait.start();
    while (resolved == 0 && wait.elapsed() < 12000) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 100);
    }
    check(!requestId.isEmpty(), "N29 收到入房申请");
    check(!requestAddress.isEmpty(), "N29 申请带房客地址");
    check(resolved == 25571, "N29 批准后拿到服务端口", QString::number(resolved));
    client.stop();
    server.stop();
}

void testResetInvite() {
    using Network::SessionState;

    section("N31. 房间运行中重置邀请码（换网络）");
    ControllerFixture f;
    auto &controller = *f.controller;
    QString problem;
    check(controller.createHostRoom(ControllerFixture::portRequest(), &problem), "N31 建房", problem);
    f.networkReady({peerInfo(QStringLiteral("10.144.0.2"))});
    check(controller.state() == SessionState::HostActive, "N31 房主运行中");

    const QString oldCode = controller.roomInfo().inviteCode;
    const QString oldNetwork = f.fake->config().networkName;
    check(controller.resetInviteCode(&problem), "N31 运行中重置邀请码", problem);
    check(controller.roomInfo().inviteCode != oldCode, "N31 邀请码已更换");
    check(f.fake->config().networkName != oldNetwork, "N31 网络名已更换");
    check(controller.members().size() == 1, "N31 已加入的人不再列出");
    check(controller.state() == SessionState::HostActive, "N31 重置不把会话判成结束");
    check(f.manager->running(), "N31 换网络后引擎重新拉起");
    check(f.manager->serverPort() == 25565 && controller.roomInfo().gamePort == 25565, "N31 游戏端口还在");
    controller.closeRoom();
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

}  // namespace

/// 真机冒烟（不跑在 CI）：WTFML_ET_RUNTIME 指向已装 EasyTier 的运行时根时，
/// 起房主 + 房客两个 NetworkManager，验证房间码、节点发现、信息协议与端口映射。
void testRealEngineSmoke() {
    const QString runtimeRoot = qEnvironmentVariable("WTFML_ET_RUNTIME");
    if (runtimeRoot.isEmpty() || !QDir(runtimeRoot).exists(QStringLiteral("v2.6.4"))) return;
    section("N99. EasyTier 2.6.4 真机冒烟");
    QTemporaryDir fixture;
    check(fixture.isValid(), "N99 夹具目录");
    NetworkRuntimeManager runtime(runtimeRoot);
    QString problem;
    const Network::InstalledRuntime rt = runtime.current(&problem);
    check(rt.valid, "N99 运行时有效", problem);

    qputenv("WTFML_ET_LISTEN_PORT", qgetenv("WTFML_ET_HOST_PORT").isEmpty()
                ? QByteArray("11010") : qgetenv("WTFML_ET_HOST_PORT"));
    Network::NetworkManager host(fixture.filePath("host-rooms"), runtimeRoot);
    host.setNoTun(true);
    check(host.load(&problem), "N99 房主房间表", problem);
    const Network::RoomRecord room = host.createRoom(QStringLiteral("房主"), 8, true, &problem);
    check(!room.roomId.isEmpty(), "N99 建房", problem);
    const QString code = host.createInvite(room.roomId, 30, &problem);
    check(ScaffoldingCode::validate(code, &problem), "N99 生成 U/ 房间码", code);
    host.setServerPort(25565);
    check(host.start(room.roomId, &problem), "N99 房主引擎启动", problem);
    QElapsedTimer clock; clock.start();
    while (host.snapshot().localVirtualIp.isEmpty() && clock.elapsed() < 25000)
        QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
    check(!host.snapshot().localVirtualIp.isEmpty(), "N99 房主独自在线也有虚拟 IP",
          host.snapshot().localVirtualIp);

    // 同机冒烟：房主固定监听 WTFML_ET_LISTEN_PORT（由调用方注入；只对房主生效，
    // 房客自己取空闲 UDP 端口），房客把 udp://127.0.0.1:<该端口> 当 peer 写进房间。
    // 不依赖公共节点与公网。
    Network::NetworkManager guest(fixture.filePath("guest-rooms"), runtimeRoot);
    guest.setNoTun(true);
    check(guest.load(&problem), "N99 房客房间表", problem);
    const QString hostListen = qEnvironmentVariable("WTFML_ET_HOST_PEER", QStringLiteral("udp://127.0.0.1:11010"));
    guest.setDefaultPeers({hostListen});  // 先设，joinByInvite 才能把节点写进房客房间
    Network::RoomRecord gr = guest.joinByInvite(code, &problem);
    check(!gr.roomId.isEmpty(), "N99 房客解析房间码", problem);
    check(guest.start(gr.roomId, &problem), "N99 房客引擎启动", problem);
    bool found = false;
    clock.start();
    while (!found && clock.elapsed() < 25000) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
        for (const Network::PeerInfo &peer : guest.snapshot().peers) {
            if (peer.hostname.startsWith(QStringLiteral("scaffolding-mc-server-"))) found = true;
        }
    }
    check(found, "N99 房客在节点表里看到房主", guest.snapshot().peers.size() > 0
                    ? guest.snapshot().peers.first().hostname : QString());
    bool resolved = false;
    clock.start();
    while (!resolved && clock.elapsed() < 15000) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
        resolved = guest.serverPort() == 25565 && !guest.joinAddress().isEmpty();
    }
    check(resolved, "N99 联机信息协议拿到房主服务端口并经端口转发就绪", guest.joinAddress());
    host.stop();
    guest.stop();

    // ---- 需房主批准（无网卡）：未批准的房客被 ACL 拦在虚拟网层，批准后才连上 ----
    section("N99b. 需房主批准（无网卡 ACL）");
    QTemporaryDir fixture2;
    Network::NetworkManager host2(fixture2.filePath("host-rooms"), runtimeRoot);
    host2.setNoTun(true);
    host2.setAccessMode(QStringLiteral("approval"));
    check(host2.load(&problem), "N99b 房主房间表", problem);
    const Network::RoomRecord room2 = host2.createRoom(QStringLiteral("房主"), 8, true, &problem);
    const QString code2 = host2.createInvite(room2.roomId, 30, &problem);
    host2.setServerPort(25565);
    QStringList requests;
    QObject::connect(&host2, &Network::NetworkManager::joinRequestReceived,
                     [&requests](const QString &requestId, const QString &) { requests.append(requestId); });
    qputenv("WTFML_ET_LISTEN_PORT", qgetenv("WTFML_ET_HOST_PORT").isEmpty()
                ? QByteArray("11010") : qgetenv("WTFML_ET_HOST_PORT"));
    check(host2.start(room2.roomId, &problem), "N99b 房主批准模式启动", problem);
    clock.start();
    while (host2.snapshot().localVirtualIp.isEmpty() && clock.elapsed() < 20000)
        QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
    Network::NetworkManager guest2(fixture2.filePath("guest-rooms"), runtimeRoot);
    guest2.setNoTun(true);
    guest2.setDefaultPeers({hostListen});
    Network::RoomRecord gr2 = guest2.joinByInvite(code2, &problem);
    check(!gr2.roomId.isEmpty() && guest2.start(gr2.roomId, &problem), "N99b 房客启动", problem);
    clock.start();
    while (requests.isEmpty() && clock.elapsed() < 25000)
        QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
    check(!requests.isEmpty(), "N99b 房主收到入房申请（按虚拟 IP）", requests.join(QLatin1Char(',')));
    bool joinedBeforeApprove = false;
    clock.start();
    while (clock.elapsed() < 4000) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
        if (guest2.serverPort() == 25565 && !guest2.joinAddress().isEmpty()) joinedBeforeApprove = true;
    }
    check(!joinedBeforeApprove, "N99b 未批准时房客拿不到房主端口（被拦在虚拟网层）", guest2.joinAddress());
    if (!requests.isEmpty()) host2.respondJoinRequest(requests.first(), true);
    bool joinedAfterApprove = false;
    clock.start();
    while (!joinedAfterApprove && clock.elapsed() < 25000) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
        joinedAfterApprove = guest2.serverPort() == 25565 && !guest2.joinAddress().isEmpty();
    }
    check(joinedAfterApprove, "N99b 批准后房客拿到端口", guest2.joinAddress());
    host2.stop();
    guest2.stop();
}

void runNetworkTests() {
    testStateMachine();
    testDerive();
    testSecurityPolicy();
    testMasking();
    testPeerParsing();
    testPeerJson();
    testRpcMapping();
    testRuntimeManager();
    testRoomStore();
    testScaffoldingCode();
    testScaffoldingProtocol();
    testServerBridge();
    testManager();
    testSessionState();
    testMultiplayerConfig();
    testLanDiscovery();
    testSessionController();
    testResetInvite();
    testLanSource();
    testJoinRequests();
    testGuestMapping();
    testCoreInstall();
    testReconnectAndRetry();
    testProbe();
    testApprovalFlow();
    testServerLink();
    testReviewFixes();
    testRealEngineSmoke();
}
