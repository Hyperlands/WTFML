/**
 * @file NetworkTypes.hpp
 * @brief 联机层的跨实现数据类型：房间状态、节点状态、运行快照与后端能力。
 *
 * 这一层只描述「网络引擎此刻是什么样」，不绑定具体引擎。EasyTier 是一个实现，
 * 以后的应用层 P2P 是另一个；上层的房间逻辑、界面和任务中心只读这些结构，
 * 换后端时不用改。
 *
 * NOTE: 房间状态机是产品约定的一部分（见 docs/features/MULTIPLAYER.md）。进程活着
 * 只对应 Starting/RpcReady，能不能联机要看 NetworkReady 之后的节点状态。
 */
#pragma once

#include <QDateTime>
#include <QList>
#include <QMetaType>
#include <QString>

namespace Network {

/// 底层网络引擎。新增实现只加枚举值，上层按 BackendCapabilities 决定能不能用某项功能。
enum class EngineKind {
    None,
    EasyTier,
};

/// 房间状态。前五个是建立阶段，Peer/P2p/Relay 是可用阶段，Failed 是失败终态。
enum class RoomState {
    Stopped,            ///< 没有引擎进程，也没有 RPC 客户端
    Starting,           ///< 进程已拉起，本机 RPC 还没通
    RpcReady,           ///< 本机 RPC 可用，网络还没建起来
    NetworkConnecting,  ///< 正在等虚拟地址和路由
    NetworkReady,       ///< 虚拟地址可用，可以填服务器地址了
    PeerConnecting,     ///< 有节点在握手，还没上线
    PeerOnline,         ///< 至少一个节点在线（可能经中继）
    P2pEstablished,     ///< 至少一条 P2P 直连
    RelayDetected,      ///< 检测到数据经中继转发
    Failed,             ///< 失败终态，problem() 带一句原因
    Stopping,           ///< 正在收尾
};

/// 单个节点的连接状态。Online 与 P2p 的区别是「通」还是「直连」。
enum class PeerState {
    Unknown,
    Connecting,
    Online,
    P2p,
    Relay,
};

/// 中继用途。发现/协调与游戏数据中继必须分开显示，只有最后一种需要警告。
enum class RelayUsage {
    None,
    Discovery,   ///< 只帮忙找到彼此
    Coordination,///< 参与握手与路径协调
    DataRelay,   ///< 实际转发游戏数据
};

/// 一条 EasyTier 端口转发规则：宿主监听地址 → 虚拟网目标地址。
struct PortForwardRule {
    QString proto = QStringLiteral("tcp");  ///< tcp / udp
    QString bindAddr;                       ///< 宿主上的监听地址，如 127.0.0.1:25600
    QString dstAddr;                        ///< 虚拟网内目标地址，如 10.144.0.2:25565
};

/// 创建房间所需的凭据。networkSecret 只进配置文件，不进命令行与日志。
struct RoomConfig {
    QString roomId;         ///< 房间标识，同时用来命名运行时目录
    QString displayName;    ///< 给好友看的房主名
    QString networkName;    ///< 虚拟网络名，同一房间的所有节点一致
    QString networkSecret;  ///< 高熵房间凭据
    QStringList peers;      ///< 初始节点（公共发现节点或自建节点），可空
    int maxPeers = 8;       ///< 房间人数上限，0 表示不限制
    bool p2pOnly = true;    ///< 只允许 P2P 直连，不自动切公共数据中继
    bool noTun = false;     ///< 无网卡模式：不需要管理员权限，靠端口转发接入
    QString staticIpv4;     ///< 房主固定虚拟地址（空 = 用 DHCP）：房主独自在线时 DHCP 不分配 IP
    quint16 listenPort = 0; ///< 固定 UDP 监听端口（0 = 自动选；同机测试/调试用）
    /// 「需房主批准」在无网卡模式下按来源地址判断不可行（转发进来的连接源地址都是 127.0.0.1），
    /// 所以改由 EasyTier 的 ACL 在虚拟网层拦：只放行这里列出的来源虚拟 IP。
    bool enforceAllowedSources = false;
    QStringList allowedSourceIps;  ///< 已批准的房客虚拟 IP（配合 enforceAllowedSources）
    quint16 centerPort = 0; ///< 房主联机信息接口端口（Scaffolding hostname 里的 port）
    QList<PortForwardRule> portForwards;  ///< 无网卡模式下的转发规则
};

/// 一个节点的可展示信息。latencyMs 为 -1 表示未知。
struct PeerInfo {
    QString peerId;
    QString hostname;
    QString virtualIp;
    PeerState state = PeerState::Unknown;
    bool relayed = false;
    QString natType;      ///< EasyTier 报的 NAT 类型，未知时为空
    qint64 latencyMs = -1;
};

/// 引擎的一次状态快照。界面、任务中心与诊断都读这同一份。
struct NetworkSnapshot {
    RoomState state = RoomState::Stopped;
    EngineKind engine = EngineKind::None;
    bool processRunning = false;
    bool rpcReady = false;
    bool networkReady = false;
    bool relayActive = false;
    RelayUsage relay = RelayUsage::None;
    int peerCount = 0;
    int onlinePeers = 0;
    int p2pPeers = 0;
    QString localVirtualIp;
    QString problem;
    QList<PeerInfo> peers;
};

/// 后端能做什么。上层据此决定界面上哪些能力可用，而不是按引擎名字写 if。
struct BackendCapabilities {
    bool peerList = false;
    bool relayDetection = false;
    bool p2pOnlyMode = false;
};

/// 一次运行的绑定信息：本机管理接口地址、令牌、配置与进程身份。
struct RuntimeBinding {
    QString rpcHost;
    quint16 rpcPort = 0;
    QString rpcToken;
    QString configPath;
    QString workDir;
    qint64 pid = 0;
    QDateTime startedAt;
};

/// 状态在日志和存档里用的稳定键；界面文案另走 tr()，不从这里取。
inline QString stateKey(RoomState state) {
    switch (state) {
    case RoomState::Stopped: return QStringLiteral("stopped");
    case RoomState::Starting: return QStringLiteral("starting");
    case RoomState::RpcReady: return QStringLiteral("rpc-ready");
    case RoomState::NetworkConnecting: return QStringLiteral("network-connecting");
    case RoomState::NetworkReady: return QStringLiteral("network-ready");
    case RoomState::PeerConnecting: return QStringLiteral("peer-connecting");
    case RoomState::PeerOnline: return QStringLiteral("peer-online");
    case RoomState::P2pEstablished: return QStringLiteral("p2p-established");
    case RoomState::RelayDetected: return QStringLiteral("relay-detected");
    case RoomState::Failed: return QStringLiteral("failed");
    case RoomState::Stopping: return QStringLiteral("stopping");
    }
    return QStringLiteral("stopped");
}

/// 是否已经进入可用阶段（有虚拟网络）。
inline bool isOnlineState(RoomState state) {
    return state == RoomState::NetworkReady || state == RoomState::PeerConnecting ||
           state == RoomState::PeerOnline || state == RoomState::P2pEstablished ||
           state == RoomState::RelayDetected;
}

/// 是否还在过渡阶段，界面据此显示进度而不是结果。
inline bool isTransitionalState(RoomState state) {
    return state == RoomState::Starting || state == RoomState::RpcReady ||
           state == RoomState::NetworkConnecting || state == RoomState::Stopping;
}

}  // namespace Network

// 信号跨线程时要排队，注册成元类型；测试与界面都按值传递快照。
Q_DECLARE_METATYPE(Network::RoomState)
Q_DECLARE_METATYPE(Network::NetworkSnapshot)
Q_DECLARE_METATYPE(Network::PeerInfo)
