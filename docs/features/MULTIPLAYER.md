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
| `src/network/ScaffoldingProtocol.hpp` | 联机信息协议：帧格式、`wtfml:room` 扩展、房主端（认人、准入、推送）与房客客户端 |
| `src/network/GameRelay.hpp` | 游戏连接的中转（独立线程）：房主端把已放行的连接接到本机游戏端口；房客端 `LocalGamePort` 监听游戏要连的本机端口，只放行本机来源，接到引擎的回环转发口 |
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
| `src/controllers/MultiplayerController.hpp` | 持有唯一的会话控制器，接上页面、联机页自己选的实例、本地服务端、启动与退出 |

- 房客页只给房主和自己显示连接方式与延迟：房客之间不一定直连，状态与能不能玩无关。
- 房客的地址行按 `RoomInfo::hostReady`、`lanAnnounced` 与是否在重连分四种说法。
- 房客地址行下面写明在游戏里填哪个地址：游戏只连得上本机映射端口，房主的虚拟 IP 连不上。离线账号只走局域网列表时不显示这一行。
- 会话和主窗口同寿命，切页、换主题、换语言、改窗口大小都不影响。导航轨「联机」带状态点：运行中、准备或连接中、重连中、出错。
- 建房来源有局域网世界、本地服务端（端口取 `server.properties`）、指定端口。房间选项默认收起，用联机设置里的默认值预填。
- 剪贴板只在切入联机页和窗口重新激活时读，会话空闲且输入框为空才提示；整段文本就是合法邀请码才算。填入、忽略、自己复制出去或已经用过的邀请码，本次运行不再提示；填入不会自动加入。
- 主视图不显示中继、抖动和丢包；没有名字的玩家写「未知玩家」；房间名、世界名等为空时整项不显示。
- 成员约每 2 秒刷新一次，同一个成员沿用同一行，悬停、键盘焦点和打开的菜单不受影响。
- 房客所选实例的游戏版本或加载器与房主不一致时提示，可在页内切换实例；房主信息没传到时不提示。
- 实例由联机页自己选，不跟随主页「已安装版本」下拉框：空闲页「联机实例」下拉框列当前游戏目录里的实例，房间里房主等世界时和房客加入后都有「切换实例」。第一次进联机页时取主页选中的那个；选中的实例被删掉或换了游戏目录，才回到主页选中的那个。建房带的游戏信息、房客的版本提示和「启动游戏」都按它算，启动时不改主页的选中项。
- 先问再做：有其他成员时关闭房间、游戏运行中离开房间、重置邀请码、拉黑、房间开着时退出启动器。
- 会话结束时：自己结束的不摆结束页，关房、离开、游戏退出后直接回空闲页；别人结束的才摆出来写明原因，房主关房、重置邀请码、踢出、拉黑各有一句。结束页上是「返回」和「导出日志…」。
- 共享的本地服务端停止时：开着「游戏退出自动关房」就关闭房间并回空闲页；没开就提示服务端未在运行，房间保留。异常退出后会自动重启的只提示。
- 「网络详情」浮层右上角那颗「×」边长 36，字形跟着边长放大；其余宽内容弹窗仍是默认的 28。
- 「启动后」的几种处理都只是隐藏或最小化窗口，不结束进程，房间不受影响。
- 报错页：组件缺失或校验失败给「重新安装」。组件在位却起不来时给「重新创建 / 重新连接」，有明确原因时正文按纯文本显示，也可导出日志。其他错误的具体诊断保留在「技术详情」，与错误码、阶段和双方 NAT 一起查看。

## 房间状态

状态机在 `NetworkStatusMonitor` 里，迁移表是唯一事实来源。两次采样之间可能跨过好几步（房客刚拿到地址时往往已经直连），沿表里的边走得到就算合法。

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
| 入站端口 | `tcp_whitelist` 只放房主的信息口与游戏中转口，房客一个都不放（`"0"`）；`udp_whitelist` 全关 |
| 房间凭据 | 房间码里的 `SSSS-SSSS`，只进 `0600` 的配置文件 |
| 命令行 | 只有配置路径与 `--p2p-only` 这类非敏感项 |
| 子网转发 | 关 |
| LAN 路由 | 关 |
| 出口节点 | 关 |
| 数据中继 | 不自动切；`--p2p-only` 下穿透失败即失败 |
| 日志 | 凭据在写出前按实际值遮盖 |
| 本机服务 | 信息服务、房主的中转口、引擎的端口转发都只监听 `127.0.0.1`；房客给游戏的端口监听全部 IPv4 地址，只放行回环与本机网卡地址，其余来源连进来就断开、到不了引擎 |

取本机 UDP 端口（`pickUdpPort`）、局域网监听与广播的套接字一律直连（`NoProxy`），不走「设置 → 下载 → 代理」里配的进程级代理。UDP 只认带 UDP 隧道能力的代理，HTTP 代理会让 Qt 建不出套接字，取端口这一步直接失败。

配置文件写在房间运行目录，进程用 `QProcess::setProgram()` / `setArguments()` 启动，不经 `cmd.exe` 或 PowerShell。停止时直接 `kill`（控制台程序收不到 `terminate` 发的窗口消息），没结束再按 PID 收子树，然后删除含凭据的配置。引擎进程放进启动器的 Job Object（`JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE`），启动器崩溃或被结束时系统一并结束它。

无网卡模式下，引擎会把发往本机虚拟地址的连接转成本机回环连接。没有白名单，房间里的人就能连本机所有回环端口。

限制：EasyTier 的 RPC 门户本身没有鉴权，边界靠回环监听、随机端口、白名单与进程生命周期。

## 状态来源

状态走 `easytier-cli -p 127.0.0.1:<port> -o json peer`，每秒一次，异步执行，不阻塞界面：

- `cost = Local` 那一行是本机，取 `ipv4` 与 `nat_type`。
- 其他行的 `cost`（`p2p` / `relay(N)`）、`lat_ms`（字符串，可带小数）和 `nat_type` 给出链路、延迟与 NAT。`Unknown` 记为空。
- 没有虚拟 IP 的行是公共发现节点或还没分到地址的成员，不计入在线数。节点表里一行都没有就是没连上任何节点：2.6.4 实测，只配一个连不上的发现节点时，表里只有本机那一行。
- 引擎固定 `--p2p-only`，`relay(N)` 只表示有路由，数据过不去，成员列表里按「还没连通」显示。

第一次查通之后，偶发的查询失败保留上一份快照。升级引擎版本前，先用 `verify_network` 的 N8、N9 样本对照新版本的真实输出。

发现节点写进配置文件 `[[peer]]`（`--external-node` 只能传一次，两个内置节点用会参数错误退出）。房主写死虚拟地址 `ipv4 = 10.144.0.1/24`：独自在线、还没连上任何节点时 DHCP 不分配虚拟 IP，会停在 `RpcReady`；房客用 `dhcp = true`：刚启动时先拿到引擎默认网段的 `10.126.126.x`，几秒后才换成房间网段。房客等自己和房主同网段后再连信息口，否则房主的连接表里记的是旧地址，认不出是谁。

## 运行时版本

`NetworkRuntimeManager` 管盘上的 EasyTier：

- 目录：`<安装根>/<版本>/easytier-core`、`easytier-cli`、`runtime.json`，`<安装根>/current.txt` 指向当前版本。
- 控制器用 `ResumableDownload` 下载到 `<安装根>/.download/`，取消后再装，已完整落盘的分段不重下；校验压缩包 SHA-256 后才解压到 `.staging-<uuid>/`，校验和解压都在后台线程。
- 官方压缩包外面套了一层 `easytier-windows-x86_64/`，安装时取里面的内容；不套目录的包也认。
- 安装时将版本、压缩包与两个可执行文件的 SHA-256 写入 `runtime.json`，用 DPAPI 保护校验记录。启动和回滚前核对目录名、固定文件名、链接状态与完整摘要。旧安装缺少记录时需重新安装。界面刷新只读取版本和校验记录，启动时重新核验文件内容。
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
- 房主支持 `c:ping`、`c:protocols`、`c:server_port`、`c:player_ping`、`c:player_profiles_list`；还没有世界时 `c:server_port` 回状态 32，不认识的请求回 255。
- 房客连上后发 `c:player_ping`，再走 `c:ping → c:protocols → wtfml:room → c:server_port`，之后每 5 秒一次心跳，房主是 WTFML 时 2 秒。断开后每 4 秒重连；连着但握手没应答，5 秒重拨；握过手之后 12 秒没有应答算联系不上。房客等和房主直连之后才拨号，太早拨的连接会卡在引擎里。
- `c:server_port` 给的是房主的游戏中转口，不是游戏的真实端口。房主换世界或换端口时中转口不变，房客和游戏里的地址都不用改。
- 中转口固定是信息口 + 1。EasyTier 2.6.4 每加一条端口转发，已有转发上的连接都会断开，所以 WTFML 房客先建好游戏与信息两条转发再连接。房主是陶瓦时猜不中，拿到端口后换转发并立即重连，重新握手成功才算加入。
- 加转发失败（例如本机端口被占）时，失败的规则仍留在引擎配置里，会连累之后加的每一条，必须先撤掉再继续。
- 引擎绑定转发端口时允许地址复用：端口上已有另一个引擎在听也不报错，两边会串线。所以每次加转发前先确认没人在听。
- 陶瓦房主换端口时，房客跟着心跳问到新端口，撤掉旧转发、加上新转发，本机地址不变。

### `wtfml:room` 扩展

房客在 `c:protocols` 的应答里看到 `wtfml:room` 才会请求它；陶瓦房主没有这一项，房间名、世界名和游戏信息留空，房主名取自标准成员表。请求一次就订阅，之后内容一变，房主主动发一帧状态为 64 的响应，正文相同：

```json
{"access": "member", "room": "周末房间", "world": "新的世界", "host": "Steve", "ready": true,
 "game": {"version": "1.21.4", "loader": "Fabric", "loader_version": "0.16.9", "instance": "…"},
 "members": [{"ip": "10.144.0.2", "name": "Alex"}]}
```

`access` 取 `member`、`pending`（等批准）、`rejected`、`full`、`kicked`、`banned`、`closed`、`reset`（房主重置了邀请码）；不是 `member` 时没有其他字段。后六种是终态，房客收到后自己断开。房主发完终态不主动关连接：带着没读完的请求关闭会变成 RST，把刚发的通知冲掉。

### 认人与准入

无网卡模式下，房客的连接经引擎转进来，来源都是 `127.0.0.1`。房主每收到一条连接，就用 `easytier-cli -o json proxy` 查此刻连到这个端口的虚拟来源（`虚拟 IP:端口`），去掉已经认领过的，剩下的就是它。断开的连接在引擎的表里还会挂一阵，按来源端口认领就不会混淆。几条连接同时进来分不清时，信息连接只留最早的一条，其余断开重连。

- 只有持有信息连接的成员能通过游戏中转口。批准、拒绝、踢出、拉黑和满员都在这里判断，引擎不重启，其他人的连接不受影响。
- 没被接纳的陶瓦房客直接断开：它在 `c:ping` 拿到错误状态会崩溃，断开则每 4 秒重试。WTFML 房客第一条请求带 `vendor`，连接留着，用 `wtfml:room` 告诉它原因。
- 批准、拒绝、踢出按虚拟 IP 记，引擎节点 id 变了就作废，地址换了主人不会牵连新来的人。被踢的人离开虚拟网再进来算重新加入；踢出另记引擎节点 id，同一次联网里换了虚拟 IP（房主引擎重启后房客会短暂退回默认网段）也认得。
- 拉黑、批准与重连按房客上报的 `machine_id` 匹配。WTFML 房客按安装信息和房间身份派生标识。同房间换虚拟 IP 不影响重连，系统标识缺失时只在本次运行内稳定。房主向成员发布资料时使用每次开房单独生成的映射，兼容客户端上报的原始标识只用于内部匹配。玩家名仍对成员可见。
- 申请人断开 10 秒没回来，申请过期。成员 15 秒没有心跳算离开；同一台机器已有新连接时，旧连接 3 秒没有心跳就清掉，也不占名额。

## 逻辑门面与服务器联动

`NetworkManager` 把各层串起来，界面只调它：

- 建房：生成房间 id 与房间码，派生网络名/密钥，写房间表；`createInvite()` 返回这把码。
- 加入：解 `U/` 码，派生网络名/密钥，写本地房间表；房主地址与端口由联机信息协议在连上之后给出，连上之前不猜。
- 启动：房主先起信息服务与中转口，把实际端口写进 hostname 与白名单，再起引擎；断线重连重启引擎时沿用原来的服务，端口和准入名单不变；房客启动后从节点表里找 `scaffolding-mc-server-` 前缀的节点并连接。
- 停止：立即返回，写一条历史（`stopped` / `failed` / `relayed`）。`stop()` 可以带告别原因，默认是房间已关闭，重置邀请码时告诉房客是重置。引擎在后台多留 1 秒，把关房通知和断开送到对方；启动器退出时留 0.3 秒。
- 地址：房主的端口来源是 `server.properties` 的 `server-port` 或游戏日志里开放局域网的端口，读不到就留空，不猜默认值。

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
| `Error` | 结构化报错（带错误码；原因与办法的文案在界面） |
| `Ended` | 会话结束摘要；自己结束的直接回空闲页，不显示 |

- 迁移表在 `SessionStateMachine::isTransitionAllowed()`。
- `MultiplayerSessionController` 是界面唯一的入口，各状态能用哪些命令见头文件开头的表。
- 命令立即返回。返回 `false` 表示没有执行，原因在 `problem` 里，会话不变；返回 `true` 之后的失败走 `errorOccurred`。
- 状态只跟引擎快照走：虚拟网络就绪、节点表里出现过节点且有游戏端口 → `HostActive`；有节点但没有端口 → `HostScanning`，有没有人在线不影响。房客拿到房主的游戏端口并映射到本机后才进 `GuestActive`。
- 分享来源是局域网时，控制器起 `LanWorldListener`。只有一个世界时约 2 秒后自动绑定，有多个时等界面调 `selectLanWorld()`。超过 10 秒没有广播视为世界已关闭：开着 `AutoCloseOnGameExit` 就结束会话，否则回到 `HostScanning`。
- 分享来源是端口时，每 3 秒连一次本机端口（不发数据），连着两次连不上就当服务停了：`hostReady` 变 false，房客留在房间、暂停广播，恢复后自动接上，本机地址不变。
- 运行中可以用 `bindManualPort()`、`watchLanWorlds()`、`selectLanWorld()` 换来源，引擎不重启，已连接的成员不断开。
- 房主运行中换实例调 `setHostGame()`：房间里的游戏信息换成新的并推给房客，引擎不重启，已连接的成员不断开；报错后重试沿用这份。共享本地服务端时房客看的是服务端，界面不调它。再选一次同一个实例也推：房间信息可能不是按联机页选的实例算出来的（建房时共享的是本地服务端、之后换了来源，或选中的实例被删掉后回到了主页那个）。
- 引擎退出，或房客联系不上房主，按 1、2、4…秒退避重连，最多 5 次，每次等 20 秒。房客的引擎还在时，前两次只重拨信息连接，之后才重启引擎。
- 房客 30 秒到点时按三种情况分开报：节点表里一行都没有，也就是一个发现节点都没连上，报 `RELAY_UNREACHABLE`；连上了节点但没看到房主，报 `HOST_NOT_FOUND`；看到房主之后再过 30 秒没有应答，报 `DIRECT_CONNECT_FAILED`。后两种带双方 NAT 类型。等房主批准、等房主打开世界都不计时。
- 房主在节点表里出现节点之前停在 `HostPreparing`：邀请码照常生成，别人找不到这里。30 秒内一个发现节点都没连上报 `RELAY_UNREACHABLE`。
- 引擎起不来或中途退出：组件文件不在报 `CORE_NOT_FOUND`，组件在而启动失败报 `CORE_START_FAILED`。重连次数用完时，最后一次是引擎失败按这条报；最后一次是等待超时，房客报 `HANDSHAKE_TIMEOUT`，房主报 `RELAY_UNREACHABLE`。`resetInviteCode()` 换码写盘失败报 `UNKNOWN`，换码成功但引擎起不来按组件错误报。
- 房主关房、踢出、拉黑即时通知房客，结束原因分别是 `HostClosed`、`Kicked`、`Banned`。房主重置邀请码时，已加入的人和正在等批准的人收到的都是 `InviteReset`（协议里的 `access` 是 `reset`），结束页写「邀请码已重置」与「需凭新邀请码加入」。
- 复制摘要包含单个房间的时间范围、状态、角色、错误类别、引擎版本、端口、连接计数、中继与节点状态和成员 NAT。导出日志在摘要之后附上本房间最近 500 条记录。两者都遮盖邀请码、IPv4 和 IPv6 地址，包括房间虚拟地址。单独复制邀请码仍可用于加入房间。切换房间清空旧记录。
- 错误码见 `MultiplayerErrorCode`；`HOST_NOT_FOUND` 与 `DIRECT_CONNECT_FAILED` 分开，直连失败时界面可以给出「换网络或换人当房主」。

## 局域网发现与广播

游戏的多人游戏列表靠 `224.0.2.60:4445` 上的 `[MOTD]…[/MOTD][AD]<port>[/AD]` 报文：

- `LanWorldListener` 加入多播组，收到本机发出的合法报文就发 `worldDetected`；别的电脑开的世界绑到本机端口连不上，不报；本机另一个启动器广播的联机房间末尾带 `[WTFML]room[/WTFML]`，也不报。世界名从「玩家名 - 世界名」里拆。
- `LanWorldBeacon` 每 1.5 秒向房客所在局域网广播名称和映射端口。默认名称为「WTFML 联机房间」。房客在联机设置中打开「广播真实世界名」后，同一局域网内的其他设备也能看到房主的世界名。关闭后立即恢复通用名称。
- `LanWorldBeacon` 每 1.5 秒把（motd, 本机映射端口）广播出去，房客用它把房间摆进游戏列表。套接字先绑到任意 IPv4 地址，再按 `LanDiscovery::broadcastInterfaces()`（已启用、不是回环、带 IPv4 地址的网卡）逐块指定出接口各发一份：系统默认挑中的常是虚拟网卡（WSL、Hyper-V、Docker），游戏加入多播组的网卡与它不是同一块时一个包都收不到。一块可用的网卡都没有时退回系统默认出接口。同一个套接字发出去的包源端口相同，游戏按「源地址 + 端口」去重，不会因为发了两块网卡而多出房间。绑不上套接字或一块网卡都没写成功时 `start()` 返回 false，`lanAnnounced` 为 false，页面写「未能加入局域网列表」。
- 编解码是纯函数，测试用单播到监听端口的方式验收，不依赖真实多播环境。
- 房客拿到房主地址后，启动器在设置的本地端口范围里挑端口 P，监听 `0.0.0.0:P`（`LocalGamePort`）；引擎用 `easytier-cli port-forward add` 把一个随机回环端口 Q → `<房主虚拟 IP>:<服务端口>` 热加上，不重启引擎。进到 P 的连接经 `GameRelay` 转到 `127.0.0.1:Q`。随后 `LanWorldBeacon` 广播 P，游戏的多人游戏列表里直接出现房间。房主换端口、断线重连、引擎重启时 P 不变；P 被占用（回环或全部地址上任一有人在听）时往后找；离开房间立即释放 P。房主没有世界时暂停广播。
- 为什么不能只听回环：原版用广播包的**源地址**加 `AD` 端口去连，而多播从默认网卡发出，源地址是网卡地址。也不把引擎的转发口直接绑到全部地址：同一局域网的别人连进来，房主看到的是这位房客，绕过批准和拉黑。
- Windows 防火墙开着时，第一次监听非回环地址会弹「允许访问」。点「取消」只挡别的电脑（本来就不放行）；本机连自己的网卡地址走回环，不受影响（依据见 [Project Zero 的分析](https://projectzero.google/2021/08/understanding-network-access-windows-app.html)，未在加了阻止规则的机器上实测）。
- 原版只对**从局域网列表进入**的离线账号放行，按地址直连报「无效会话」。所以离线账号的房客在房间进了局域网列表后，页面不显示地址和「复制地址」（网络详情里照留）。专用服务端 `online-mode=true` 时任何进法都拒绝离线账号，建房页选它时会写明。
- 无网卡模式下联机信息端口同样先转发到本机回环，再从 `127.0.0.1` 连。

## 设置与目录

- 设置键只在 `QSettings` 的 `Multiplayer/` 前缀下（`MultiplayerConfig`）：`DefaultAccessMode`、`DefaultMaxPlayers`、`AutoCloseOnGameExit`、`DiscoveryNode`、`LocalMapPortRange`。`DiscoveryNode = auto` 时用内置的两个 etnode 节点，自定义就只用它。控制器每次建房、加入和检测时重新读取。
- 人数夹在 2–32；端口范围和发现节点格式不对时回落到默认值。`DefaultAccessMode`、`DefaultMaxPlayers` 只供界面预填建房选项。
- 目录：`<启动器目录>/multiplayer/rooms` 与 `<启动器目录>/multiplayer/runtime`（启动器目录即 `AppPaths::launcherRuntimeDir()`，与下载的 Java 同级），不随游戏目录切换。
- 服务端联动：`NetworkServerLink::sync(<服务端目录>)` 读 `server.properties` 的 `server-port` 并交给 `NetworkManager`，服务端停止时 `clear()`。读不到端口就留空，不猜 25565。

## 安全与失败处理

- `rooms.json` 里的房间凭据使用本机凭据保护存储，保护失败时拒绝写入明文；旧版明文记录只在成功保存时迁移。
- 联机运行时的清单路径只接受运行时目录下的普通文件，Linux 解压后补齐执行权限；发布新版本时先原子写入 `current.txt`，失败会保留旧版本。
- 节点状态通过异步启动的 `easytier-cli` 读取，周期轮询不阻塞界面；`easytier-cli` 单次调用有 4 秒超时。
- 固定运行时版本：`NetworkRuntimeManager::defaultPackage()` 写死 EasyTier 2.6.4 Windows x64 的下载地址、压缩包 SHA-256 与大小，界面不用自己拼。

## 未覆盖

| 项 | 现状 |
| --- | --- |
| 真实陶瓦客户端互通 | 只用模拟的陶瓦房主与房客验证标准流程 |
| 不同网络之间的 NAT 穿透 | 只在同一台机器上用真引擎验证，两个启动器界面对跑的做法见 [TESTING.md](../dev/TESTING.md) |
| 语音等 UDP 流量 | 端口白名单不放 UDP，只支持游戏的 TCP 连接 |
| 服务端页里的联机入口 | 没有，本地服务端在联机页里选 |
