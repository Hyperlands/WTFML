# 联机：网络引擎兼容层

给维护联机功能的人。这篇写联机后端：引擎怎么被驱动、状态怎么读、凭据怎么放、界面怎么接。界面怎么分、有哪些规则见「界面」一节；写界面只需要看 `src/network/MultiplayerSessionController.hpp` 与 `MultiplayerSession.hpp`，命令和信号的时机、空值含义都在头文件注释里。

## 组件

| 文件 | 职责 |
| --- | --- |
| `src/network/NetworkTypes.hpp` | 房间状态、节点状态、快照、后端能力与运行绑定，跨实现共用 |
| `src/network/NetworkBackend.hpp` | 引擎抽象接口：`start` / `stop` / `snapshot` / 状态与日志信号 |
| `src/network/EasyTierBackend.hpp` | EasyTier 适配：写配置、起进程、轮询本机状态、收尾 |
| `src/network/NetworkStatusMonitor.hpp` | 纯状态机：把观测推成 `RoomState`，只接受表里的迁移 |
| `src/network/NetworkSecurityPolicy.hpp` | 安全默认值：随机凭据、回环端口、TOML 配置、日志遮盖 |
| `src/network/NetworkRuntimeManager.hpp` | 运行时版本：可信地址、SHA-256 校验、隔离目录、原子发布、回滚 |
| `src/network/NetworkRoomStore.hpp` | 房间表、邀请码与历史记录；凭据只落 0600 的 JSON |
| `src/network/ScaffoldingCode.hpp` | Scaffolding 房间码 `U/NNNN-NNNN-SSSS-SSSS`：生成、校验与网络名/密钥派生 |
| `src/network/ScaffoldingProtocol.hpp` | 联机信息协议：帧格式、房主信息服务器与房客客户端 |
| `src/network/MultiplayerSession.hpp` | 会话状态机（11 态）、错误码，以及命令与信号用到的数据结构 |
| `src/network/MultiplayerSessionController.hpp` | 会话控制器，界面的唯一入口：建房、加入、重连、组件安装、诊断与日志导出 |
| `src/network/MultiplayerConfig.hpp` | `Multiplayer/*` 设置：访问方式、人数、自动关房、发现节点、本地端口范围 |
| `src/network/LanDiscovery.hpp` | 局域网世界报文编解码、多播监听与广播 |
| `src/network/NetworkServerBridge.hpp` | 联机与服务端的接缝：读 `server-port` / 日志端口，拼好友地址 |
| `src/network/NetworkManager.hpp` | 逻辑门面：房间、邀请码、运行时、后端与历史串成一条流程 |
| `src/network/NetworkServerLink.hpp` | 服务端端口联动：进入 Running 时读 `server.properties` 交给联机层，退出时清空 |
`NetworkBackend` 的实现只有一个（EasyTier）。上层按 `capabilities()` 判断能力，不按引擎名字写 `if`。

## 界面

| 文件 | 职责 |
| --- | --- |
| `ui/MultiplayerPage.hpp` | 「联机」页：按 `SessionState` 切换组件准备、空闲、房间、连接、报错、结束六块正文，只收数据、发信号 |
| `ui/MultiplayerSettingsPage.hpp` | 「联机设置」子页：默认访问方式、人数上限、自动关房；高级选项里是发现节点、本地端口范围、联机组件 |
| `ui/MultiplayerNetworkDetail.hpp` | 「网络详情」浮层，技术字段（组件版本、虚拟 IP、NAT 类型）只出现在这里和报错页的「技术详情」 |
| `src/controllers/MultiplayerController.hpp` | 持有唯一的会话控制器，接上页面、当前实例、本地服务端、启动与退出 |

- 会话和主窗口同寿命，切页、换主题、换语言、改窗口大小都不影响。导航轨「联机」带状态点：运行中、准备或连接中、重连中、出错。
- 建房来源有局域网世界、本地服务端（端口取 `server.properties`）、指定端口。房间选项默认收起，用联机设置里的默认值预填。
- 剪贴板只在切入联机页和窗口重新激活时读，会话空闲且输入框为空才提示；整段文本就是合法邀请码才算。填入、忽略、自己复制出去或已经用过的邀请码，本次运行不再提示；填入不会自动加入。
- 主视图不显示中继、抖动和丢包；没有名字的玩家写「未知玩家」；房间名、世界名等为空时整项不显示。
- 成员约每 2 秒刷新一次，同一个成员沿用同一行，悬停、键盘焦点和打开的菜单不受影响。
- 房客所选实例的游戏版本或加载器与房主不一致时提示，可在页内切换实例；房主信息没传到时不提示。
- 先问再做：有其他成员时关闭房间、游戏运行中离开房间、重置邀请码、拉黑、房间开着时退出启动器。
- 共享的本地服务端停止时：开着「游戏退出自动关房」就关闭房间，结束页写「本地服务端已停止」；没开就提示服务端未在运行，房间保留。异常退出后会自动重启的只提示。
- 「启动后」的几种处理都只是隐藏或最小化窗口，不结束进程，房间不受影响。

## 房间状态

状态机在 `NetworkStatusMonitor` 里，迁移表是唯一事实来源。

| 状态 | 含义 |
| --- | --- |
| `Stopped` | 没有进程，也没有 RPC 客户端 |
| `Starting` | 进程在，本机 RPC 还没通 |
| `RpcReady` | RPC 可用，网络还没建起来 |
| `NetworkConnecting` | 正在等虚拟地址与路由 |
| `NetworkReady` | 虚拟地址可用，可以填服务器地址 |
| `PeerConnecting` | 有节点在握手 |
| `PeerOnline` | 至少一个节点在线（可能经中继） |
| `P2pEstablished` | 至少一条 P2P 直连 |
| `RelayDetected` | 检测到数据经中继转发 |
| `Failed` | 失败终态，带一句原因 |
| `Stopping` | 正在收尾 |

进程活着只到 `Starting` / `RpcReady`。界面判断「能不能联机」看 `NetworkReady` 之后的节点状态，不看进程。

## 安全默认值

生成配置与启动参数由 `NetworkSecurityPolicy` 决定，默认值写死：

| 项 | 默认 |
| --- | --- |
| RPC 门户 | 命令行 `--rpc-portal 127.0.0.1:<随机端口>`（2.6.4 不认配置文件里的 `rpc_portal`），白名单 `127.0.0.1/32` |
| RPC 令牌 | 每次启动随机生成，只放在内存与请求头 |
| 房间凭据 | 32 字节随机十六进制，只进 `0600` 的配置文件 |
| 命令行 | 只有配置路径与 `--p2p-only` 这类非敏感项 |
| 子网转发 | 关 |
| LAN 路由 | 关 |
| 出口节点 | 关 |
| 数据中继 | 不自动切；`--p2p-only` 下穿透失败即失败 |
| 日志 | 凭据与令牌在写出前按实际值遮盖 |

配置文件写在房间运行目录，进程用 `QProcess::setProgram()` / `setArguments()` 启动，不经 `cmd.exe` 或 PowerShell。停止时直接 `kill`（控制台程序收不到 `terminate` 发的窗口消息），没结束再按 PID 收子树，然后删除含凭据的配置。

限制：EasyTier 的 RPC 门户本身没有鉴权，`X-WTFML-Token` 只是我们请求带的自证；边界靠回环监听、随机端口、白名单与进程生命周期。

## 状态来源

状态走 `easytier-cli -p 127.0.0.1:<port> -o json peer`（2.6.4 没有 HTTP `/api/status`）：`cost = Local` 那一行是本机，取 `ipv4` 当本机虚拟地址；其他行的 `cost`（`p2p` / `relay`）与 `lat_ms`（字符串，可带小数，本机为 `-`）给出链路与延迟，`nat_type` 一并读取。cli 不可用时才退回 RPC（兼容旧版本）。固定版本升级前先跑 `verify_network` 的 N30 用例对照 2.6.4 的真实输出。

发现节点写进配置文件 `[[peer]]`（`--external-node` 只能传一次，两个内置节点用会参数错误退出）。房主写死虚拟地址 `ipv4 = 10.144.0.1/24`：独自在线、还没连上任何节点时 DHCP 不分配虚拟 IP，会停在 `RpcReady`；房客仍用 `dhcp = true`（房主在时从 `.2` 起分配）。

## 运行时版本

`NetworkRuntimeManager` 管盘上的 EasyTier：

- 目录：`<安装根>/<版本>/easytier-core`、`easytier-cli`、`runtime.json`，`<安装根>/current.txt` 指向当前版本。
- 控制器用 `ResumableDownload` 下载到 `<安装根>/.download/`，取消后再装能接着下；校验压缩包 SHA-256 后才解压到 `.staging-<uuid>/`，校验和解压都在后台线程。
- 解压结果里必须能查到 `runtime.json` 记录的二进制，才用目录重命名发布成正式版本；失败不动现有版本。
- 旧版本目录保留，`rollback()` 只改 `current.txt`，不删文件。
- 从本地导入只接受固定版本的官方压缩包，按同一个 SHA-256 校验。
- 地址只接受 https 与白名单主机（`github.com`、GitHub 资源主机、`easytier.cn`），带用户名或非白名单主机直接拒绝。

## 房间存储

`NetworkRoomStore` 管盘上的房间与邀请码：

- `<根>/rooms.json`：房间表（含网络凭据）与邀请码，写盘走 `QSaveFile` 原子替换，权限收成当前用户读写。
- `<根>/history.json`：最近 200 条使用记录，超出丢最旧的。
- 旧 8 位邀请码（`createInvite` / `resolveInvite` / `revokeInvite`）已删除；邀请码只走 Scaffolding 的 `U/` 房间码。
- 坏文件按空处理并在 `load()` 里报第一处错误，不因为一条坏记录丢整份房间表。

## 房间码

房间码用 Scaffolding 协议（`U/NNNN-NNNN-SSSS-SSSS`），与陶瓦 / HMCL / PCL 互通：

- 符号表是去掉 `I`、`O` 的 34 个字符（`0-9`、`A-H`、`J-N`、`P-Z`）；16 个符号按小端序拼成的大整数（34 进制）必须能被 7 整除，生成时由最后一位反解。按 33 进制算会拒掉陶瓦生成的约 6/7 的码，协议例码 `U/YNZE-U61D-2206-HXRG` 按 34 算余数才是 0。
- 网络名 `scaffolding-mc-NNNN-NNNN`，密钥 `SSSS-SSSS`；码里没有有效期、房主地址和端口。
- 房主把联机信息端口写进 EasyTier 的 hostname：`scaffolding-mc-server-<port>`；房客从节点表里认出这个 hostname，再连它的虚拟地址与端口（无网卡模式经本机回环转发）。
- 旧的自包含 `WTFML-` 码已移除；设置 `Multiplayer/DefaultAccessMode` 等是唯一的联机设置存储。

## 联机信息协议

`ScaffoldingInfoServer` / `ScaffoldingInfoClient` 实现 Scaffolding 的标准协议（TCP，大端序）：

- 请求 = `u8 类型长度 + 类型 + u32 请求体长度 + 请求体`；响应 = `u8 状态 + u32 响应体长度 + 响应体`。
- 房主支持 `c:ping`、`c:protocols`、`c:server_port`、`c:player_ping`、`c:player_profiles_list`；服务端口未就绪时 `c:server_port` 回状态 32。
- 房客按 `ping → protocols → server_port → 心跳` 的顺序走；ping 每 4 秒一次，最多 60 次。
- 需房主批准是 WTFML 扩展。有网卡模式按 TCP 来源地址拦；无网卡模式下转发进来的连接源地址都是 `127.0.0.1`，按地址批一个等于批所有人，所以改用 EasyTier ACL 按来源虚拟 IP 放行：新上线且未批准的节点报成入房申请（requestId 就是它的虚拟 IP），批准后把该 IP 写进 ACL 放行清单并重启引擎生效；踢出 = 移出清单；拉黑 = 移出并留黑名单。拒绝后，对方离开虚拟网之前不再重复申请；申请还没处理对方就离开时发 `joinRequestExpired`。

这一条参考了陶瓦联机「房间码即凭据」的做法：码可以口头转述、短消息发送，不需要登录或房间服务。

## 逻辑门面与服务器联动

`NetworkManager` 把各层串起来，界面只调它：

- 建房：生成房间 id 与房间码，派生网络名/密钥，写房间表；`createInvite()` 返回这把码。
- 加入：解 `U/` 码，派生网络名/密钥，写本地房间表；房主地址与端口由联机信息协议在连上之后给出，连上之前不猜。
- 启动：房主先取一个联机信息端口写进 hostname，再起后端；房客启动后从节点表里找 `scaffolding-mc-server-` 前缀的节点并连接。
- 停止：收尾后写一条历史（`stopped` / `failed` / `relayed`），并保留房主名与端口。
- 地址：房主用自己的虚拟地址 + 服务端端口；加入方在协议里拿到房主的服务端口。端口来源是 `server.properties` 的 `server-port` 或游戏日志里开放局域网的端口，读不到就留空，不猜默认值。

服务端进程本身仍走现有 `ServerProcess` 与服务端控制器；联机层只读端口、拼地址。

## 会话状态与设置契约

界面按 issue #454 的 `SessionState` 对接，后端用自己的 `RoomState`，两者不互相替代：

| 会话状态 | 含义 |
| --- | --- |
| `CoreMissing` / `CoreInstalling` | 组件未就绪 / 正在下载校验 |
| `Idle` | 空闲入口 |
| `HostPreparing` / `HostScanning` / `HostActive` | 房主：准备网络 / 等局域网世界 / 运行中 |
| `GuestConnecting` / `GuestActive` | 房客：连接中 / 已加入 |
| `Reconnecting` | 断线重连 |
| `Error` | 结构化报错（带错误码与建议） |
| `Ended` | 会话结束摘要 |

- 迁移表在 `SessionStateMachine::isTransitionAllowed()`。
- `MultiplayerSessionController` 是界面唯一的入口，各状态能用哪些命令见头文件开头的表。
- 命令立即返回。返回 `false` 表示没有执行，原因在 `problem` 里，会话不变；返回 `true` 之后的失败走 `errorOccurred`。
- 状态只跟引擎快照走：虚拟网络就绪且有游戏端口 → `HostActive`；就绪但没有端口 → `HostScanning`，有没有人在线不影响。房客拿到房主的游戏端口并映射到本机后才进 `GuestActive`。
- 分享来源是局域网时，控制器起 `LanWorldListener`。只有一个世界时约 2 秒后自动绑定，有多个时等界面调 `selectLanWorld()`。超过 10 秒没有广播视为世界已关闭：开着 `AutoCloseOnGameExit` 就结束会话，否则回到 `HostScanning`。
- 运行中可以用 `bindManualPort()`、`watchLanWorlds()`、`selectLanWorld()` 换来源，引擎不重启，已连接的成员不断开。
- 引擎退出后按 1、2、4…秒退避重连，最多 5 次；引擎重启后 20 秒没连上也算一次失败。
- `exportLogs` 把邀请码与公网 IPv4 遮盖后写 `multiplayer.log`（诊断摘要 + 最近 500 行）。
- 错误码见 `MultiplayerErrorCode`；`HOST_NOT_FOUND` 与 `DIRECT_CONNECT_FAILED` 分开，直连失败时界面可以给出「换网络或换人当房主」。

## 局域网发现与广播

游戏的多人生列表靠 `224.0.2.60:4445` 上的 `[MOTD]…[/MOTD][AD]<port>[/AD]` 报文：

- `LanWorldListener` 加入多播组，收到本机发出的合法报文就发 `worldDetected`；别的电脑开的世界绑到本机端口连不上，不报。世界名从「玩家名 - 世界名」里拆。
- `LanWorldBeacon` 每 1.5 秒把（motd, 本机映射端口）广播出去，房客用它把房间摆进游戏列表。
- 编解码是纯函数，测试用单播到监听端口的方式验收，不依赖真实多播环境。
- 房客拿到房主地址后，控制器把 `127.0.0.1:<本机端口>` → `<房主虚拟 IP>:<服务端口>` 写进端口转发，用 `easytier-cli port-forward add` 热加（2.6.4 支持，不重启引擎、信息连接与心跳不断），随后用 `LanWorldBeacon` 广播这个本机端口；游戏的多人生列表里会直接出现房间。
- 无网卡模式下联机信息端口同样先转发到本机回环，再从 `127.0.0.1` 连。



## 设置与目录

- 设置键只在 `QSettings` 的 `Multiplayer/` 前缀下（`MultiplayerConfig`）：`DefaultAccessMode`、`DefaultMaxPlayers`、`AutoCloseOnGameExit`、`DiscoveryNode`、`LocalMapPortRange`。`DiscoveryNode = auto` 时用内置的两个 etnode 节点，自定义就只用它。控制器每次建房、加入和检测时重新读取。
- 人数夹在 2–32；端口范围和发现节点格式不对时回落到默认值。`DefaultAccessMode`、`DefaultMaxPlayers` 只供界面预填建房选项。
- 目录：`<启动器目录>/multiplayer/rooms` 与 `<启动器目录>/multiplayer/runtime`（启动器目录即 `AppPaths::launcherRuntimeDir()`，与下载的 Java 同级），不随游戏目录切换。
- 服务端联动：`NetworkServerLink::sync(<服务端目录>)` 读 `server.properties` 的 `server-port` 并交给 `NetworkManager`，服务端停止时 `clear()`。读不到端口就留空，不猜 25565。

## 安全与失败处理

- `rooms.json` 里的房间凭据使用本机凭据保护存储，保护失败时拒绝写入明文；旧版明文记录只在成功保存时迁移。
- 联机运行时的清单路径只接受运行时目录下的普通文件，Linux 解压后补齐执行权限；发布新版本时先原子写入 `current.txt`，失败会保留旧版本。
- 节点状态通过异步启动的 `easytier-cli` 读取，周期轮询不阻塞界面；`easytier-cli` 单次调用有 3 秒超时。
- 固定运行时版本：`NetworkRuntimeManager::defaultPackage()` 写死 EasyTier 2.6.4 Windows x64 的下载地址、压缩包 SHA-256 与大小，界面不用自己拼。

## 未覆盖

| 项 | 现状 |
| --- | --- |
| 成员与申请人的名字 | 房客已上报真实玩家名，房主侧还对不回虚拟 IP，除自己外都是空 |
| 房间名、世界名、房主名、游戏信息带给房客 | 结构已定，协议扩展未做，房客侧为空 |
| 房主关房、踢出、拉黑通知房客 | 结束原因已定，房客侧还不会触发 |
| 「凭邀请码」模式的踢出与拉黑、人数上限 | 未生效 |
| 房客找不到房主的 30 秒超时 | 未做，目前会一直停在「连接房主」 |
| 本机 NAT 类型 | 未读取，`selfNat` 为空 |
| 服务端页里的联机入口 | 没有，本地服务端在联机页里选 |
| 真机 NAT 穿透与中继检测 | 只有单元用例，没有实网验收 |
| 多启动器实例并发 | 运行目录按房间隔离，端口各自随机，未做并发压测 |
