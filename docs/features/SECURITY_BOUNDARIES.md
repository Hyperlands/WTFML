# 外部输入路径与数据安全边界

本文档汇总 WTFML 对外部输入名称、文件路径、图片解码、脚本执行和智能体数据外发的安全边界与校验规范，供核心与功能模块开发者查阅。

---

## 网络响应大小和消息边界

- 同步 HTTP 请求按实际读取的正文累计，默认最多 16 MiB。第三方认证元数据最多 512 KiB，认证 POST 回复最多 2 MiB，注入器 JAR 最多 8 MiB。超限停止读取并丢弃部分正文。二进制包跳过 JSON 解析。
- 已知长度的下载按文件或分段限制写入量。限速、切换限速状态和收尾共用写入检查。正文超长时取消临时文件，仍可按策略切换来源。未提供长度的请求沿用摘要或格式校验。
- 服务器状态查询只解析首个完整帧。包号和 JSON 长度都必须在该帧内，帧外字节不参与判断。
- 微软账号外观只向官方账号档案接口发送有效的 Minecraft 令牌。公开档案和贴图请求不携带令牌。账号档案与公开档案均核对返回的玩家 UUID，切换启动器数据目录时取消旧目录的预览请求。配置中的外观测试地址只在验证程序中生效。
- 用户开启贴图直连回退后，仅允许对 `https://textures.minecraft.net/texture/<64 位小写十六进制哈希>` 发起一次独立的 GET。直连不带 Cookie 和登录凭据，不跟随重定向。认证、证书和限流错误不会触发此操作。账号及公开档案仍遵循原代理设置。

## 1. 外部输入名称到盘上路径的转换

对于所有从外部清单、网络接口或归档中读取并拼装为本地路径的字符串，统一实施前置安全校验：

| 输入来源 | 目标本地路径 | 校验判据 | 关键断言 |
| --- | --- | --- | --- |
| `version.json` 的 `assetIndex.id` | `<assets>/indexes/<id>.json` | `AssetNames::isSafeIndexId()` | `verify_downloads` ZAO2 |
| 资源索引内对象的 `hash` | `<assets>/objects/<前两位>/<完整哈希>` | `AssetNames::isSha1Hex()` | `verify_downloads` ZAO1 |
| 平台模组版本的 `filename` | `<实例>/mods/<filename>` 等 | `InstanceFiles::validateFileName()` | `verify_instances` N0 |
| 升级审计表 `wtfml.preset-mod-install.json` 的 `filename` | `<暂存>/mods/<filename>` | `InstanceFiles::validateFileName()` | `verify_instances` N0 |

### 核心约束

- **统一判据**：路径段校验统一由 `InstanceFiles::validatePathSegment()` 处理，拦截 `..`、目录分隔符、NTFS 备用数据流（`:`）、保留字符（`< > " | ? *`）、控制字符、尾部点/空格及 Windows 保留设备名称（如 `CON`、`PRN`、`AUX`、`NUL`、`COM1` 等）。文件名在此基础上增加长度上限（`kMaxFileNameLength = 200`）。
- **对象哈希严格匹配**：对象哈希限定为恰好 40 位十六进制字符，保证 `<前两位>/` 目录结构恒为有效双字符十六进制。
- **前置拦截与终态保证**：不合规的索引号直接记为失败任务，下载停止；非法文件名在发起下载前（`ResourceInstallController::installNow()`）即时阻断并提示错误原因，不执行无效文件写入。

---

## 2. 外部图片解码尺寸保护

PNG、BMP、WebP 等格式的头部信息可能声明超大分辨率，引发解码内存暴增。系统通过 `ImageDecode::decode()`（`src/util/ImageDecode.hpp` 的 `Limits`）实施先测后解的尺寸保护：

- 尺寸检查分别在 `QImageReader::size()`（读取像素前）与 Windows Imaging Component (WIC) 的 `GetSize()` 阶段执行，解码后再行复核。
- 各场景尺寸限制：

| 场景位置 | 图片来源 | 防护上限 |
| --- | --- | --- |
| `ResourceStore`（资源图标） | Modrinth / CurseForge | 4096 / 16 MP |
| `InstanceIconController`（包内图标） | 模组声明、`pack.png`、`icon.png`、`logo.png` | 每张压缩条目 ≤ 1 MiB，4096 / 16 MP；后台缩放至 128 像素 |
| `ServerPingController` / `ToolboxController`（服务器图标） | 服务器回复的 data URL、本地缓存 | 4096 / 16 MP |
| `ThemeImage`（用户背景图） | 用户指定的本地文件 | 8192 / 64 MP（源文件 ≤ 32 MB） |
| `PlayerSkinStore`（外观预览） | 微软账号的皮肤与披风贴图、贴图缓存 | 上限 2 MiB，PNG 头为 64×64 或 64×32，预览加载前验证可解码 |
| 皮肤导入入口 | 用户指定的皮肤文件 | 256×256（源文件 ≤ 16 MB；最终规格仍按 `SkinApi::isAcceptableSkinSize` 判定 64×64 / 64×32） |
| `VersionIcons::fileMark`（实例图标） | 实例目录内的 `icon.png` | 8192 / 64 MP |
| `InstanceFilesPage::directoryThumbnail`（存档卡片） | 存档目录内的 `icon.png` | 1024 / 1 MP |
| `InstanceSettingsLifecycle`（截图缩略图） | `screenshots/` 目录内的截图 | 16384 / 64 MP |

---

## 3. 基础执行与归档安全

- **归档解压防护**：`ZipUtil` 逐项拦截 `..`、前导斜杠及盘符冒号；整合包清单由 `ModpackImport::isSafeRelativePath()` 逐段校验。
- **动态库与 Native 路径**：由 `LibraryRules::libraryRelativePathIsSafe()` 统一管控 artifact 与 natives 的相对路径。
- **Minecraft2Shell**：Windows x64 的实例运行清单将 `lwjgl-freetype` 3.4.1、3.4.3 绑定与 Windows 原生库替换为 Mojang 修复构建。启动、导出启动脚本、文件体检和补全使用同一替换规则。补全按内置大小和 SHA-1 备齐依赖，实例的版本清单保留原样。直接使用导出的脚本前，需要先补齐运行库。Minecraft 1.20.5–1.21.11 的 3.3.3 缺少对应的 Mojang 修复构建，仍由原清单提供。[Mojang 26.2 清单](https://piston-meta.mojang.com/v1/packages/b8e468c898065999058a254550f4bfd8266ffa89/26.2.json) · [Mojang 26.3 清单](https://piston-meta.mojang.com/v1/packages/a49f7d618fe9028d0a983d6dc24c8194b0e5dfb7/26.3.json)
- **PowerShell 执行安全**：
  - 启动参数一律采用 `-EncodedCommand` 与 `psQuote()` 拼接；
  - 程序路径强制使用绝对系统路径 `%SystemRoot%\System32\WindowsPowerShell\v1.0\powershell.exe`（由 `PowerShell::executable()` 提供解析并缓存），防止当前工作目录或 PATH 劫持；
  - 解压命令统一使用 `-LiteralPath`，防止方括号等特殊字符被识别为通配符展开。
  - Java 运行时压缩包安装前核对官方 SHA-256（Temurin 元数据、Microsoft `.sha256sum.txt`、Oracle/GraalVM `.sha256`、Azul API 等）；没有可信校验和就拒绝安装。压缩包经 `ZipUtil::extractArchives` 的路径、大小和压缩比限制解压，校验通过前不执行解压出的 `java.exe`。
- **界面文本渲染**：外部展示的富文本一律执行 `toHtmlEscaped()` 转义，外部超链接统一禁用 `openExternalLinks`。

---

## 4. 智能体（Agent）

### 4.1 网络与凭据

- 模型 API 只允许 `https://`；本机与局域网地址（回环、10/8、172.16/12、192.168/16、100.64/10、fc00::/7、169.254/16、fe80::/10，以及单段主机名或 `.local` / `.lan` / `.home.arpa` / `.internal` / `.ts.net` 域名）允许 `http://` 与不认证模式，按地址自动判定；拒绝 userinfo、片段、查询串。完整规则见 [智能体 API 规则](AGENT.md#51-provider-与模型)。
- 不跟随重定向，不忽略 TLS 证书错误；API Key 只进认证头，不进 URL、日志、会话或错误。
- 认证、皮肤和带 `x-api-key` 的请求使用同源重定向策略；跨源 3xx 拒绝，凭据头和 POST 正文不会转发到其他主机。资源 API 的同源校验范围见 `HttpClient`、`SkinApi`、`ResourceStore` 与 `ModrinthCompatibility` 的请求构造。
- 智能体密钥保存到 Windows 凭据管理器，主路径不可用时用 DPAPI 后备。模型密钥按配置与接口地址隔离。
- CurseForge 密钥从旧版明文设置迁移到 DPAPI，无法解密时不发送。每次选择请求地址时核对 HTTPS、官方主机 `api.curseforge.com` 与端口 443，切到镜像后移除密钥。
- Linux 通过系统密钥环保存加密密钥，API Key 加密后写入配置；密钥环不可用时拒绝保存并保留旧值，不降级为明文或 QSettings 明文。
- 界面默认星号遮挡，不主动回显；换用户或换机器后凭据读不到，需要重新输入。

### 4.2 外发与脱敏

- 文件、日志、工具结果先过 `AgentEgressPolicy`，再按需过 `AgentRedaction`。
- 自动读取：日志、崩溃报告、锁定实例元数据、目录元数据、全局实例总数；界面不另弹提示，审批卡上的外发行只在内容真离开本机时显示。
- 逐次确认：配置文件、完整文件名清单、其他文本、全局实例完整列表；没有会话级目录放行。
- 硬阻断：凭据文件、凭据存储、二进制内容。
- 严格模式把自动读取类别改为逐次确认，硬阻断不变。
- 严格模式的首条消息默认不附实例概况。通过实例菜单预览并加入输入框的字段作为用户草稿发送。
- `AgentRedaction` 当前方案：键名按 `_`、`-`、`.` 和小写/数字后接大写切词根；命中 `password/passwd/pwd/secret/token/credential(s)/cookie/csrf/session/apikey` 或相邻 `api/key`、`private/key`、`access/key` 时遮值；值少于 6 字符不遮；固定形态覆盖 Bearer、`sk-`、JWT、`AKIA…`、PEM 私钥块。完整说明见 [AGENT.md](AGENT.md) §5.6.2.1。
- 凭据文件名按 dotenv 家族（`.env`、`*.env`、`*.env.*`）、证书后缀（`pem/key/p12/pfx/jks`）和 `credential`/`secret`/`token`/`apikey`/`api_key`/`api-key` 词根判定；不命中的文件名进入普通文本审批。

### 4.3 文件工具与审批

- 工具只接受相对路径；实例来自会话 `instanceLock`，不接受模型传入的实例 id。
- 路径校验：字符串拒绝绝对路径、`..`、盘符、UNC、ADS、保留名、尾点/空格、控制字符；已存在路径再用 `CreateFileW` + `GetFinalPathNameByHandleW` + `FileIdInfo` + `FileAttributeTagInfo` 核最终路径、卷序列/文件 ID、reparse。句柄校验降低 TOCTOU 竞争窗口，不宣称彻底解决。
- `fs.list` 只发目录元数据；`fs.listNames` 每次审批；`fs.read` 拒绝二进制和凭据文件；`fs.write` 只开放 `config/**`、`defaultconfigs/**`、`options.txt`。
- `fs.write` 必须带旧哈希与身份 token；写前 DPAPI 备份、原子替换、写后回读；对象/内容变化拒绝。`versions/libraries/assets/java/servers` 原始写拒绝。
- 模型可读 artifact 只存脱敏内容并 DPAPI 加密；本地原始存档 id 不在模型可见空间；`artifact.read` 每次重新脱敏。
- 审批请求持久化但不存「已批准」布尔；重启后作废，只能重新请求。
- 维护备份 `owner=agent`，元数据保留 `sourceSessionId`；删除会话不删备份；`owner=launcher/user/shared` 不允许 Agent 清理。
- 管理员授权子进程只接受当前用户的 SID、父进程确认为同一份启动器、绝对路径的已配置游戏根目录；拒绝盘符根、系统目录、符号链接/重解析点路径和不在启动器文件夹列表里的目录。

### 4.4 维护工作流与启动器工具（Stage 2B）

- 诊断结果先过 `AgentDiagnosticProjection` 再进模型上下文：只留 severity/code/title/hint、计数、Java 主版本、退出码、OOM/缺前置等布尔事实；Java 可执行文件路径、数据根、日志/崩溃报告绝对路径、账户与环境变量、原始 stack trace 一律不进模型。
- 日志与崩溃报告片段在发送前把整段本机绝对路径替换成 `<path>`（`AgentDiagnosticProjection::scrubPaths`，覆盖盘符、UNC、`\\?\`、用户目录和 `file://`），再遮凭据形态内容。
- 文件缺失提示的完整性报告和失败作业路径投影成实例内相对路径或文件名；盘符、用户目录和自定义游戏根目录不进首条消息或模型可读 artifact。
- 崩溃快照只返回类型名、阶段、行数、计数与脱敏后的摘录，不含原始 stack trace；mixin 归属只读 JAR 声明，读不到标 `unknown`。`crash.readFull` 的原文先换掉本机路径再进模型可读 artifact，模型每次读都要重新脱敏。
- 权限档（`Agent/PermissionMode`：`ask` / `auto` / `full`，默认 `auto`）与事务工作区自动授权（D12）：`auto` 与 `full` 档自动放行「同一事务工作区里的写入与测试启动、开事务、建备份」，`full` 档另自动放行提交修复、安装资源、新建实例、加载器操作与联网读写，并在落盘前备份或留快照、产出可还原的「已自动执行」卡。底线 6 项（`saves/` 下的 `fs.write`、`instance.repairCore`、`settings.set` 改 `java.path` / `args.extraJvm` / `launch.wrapper`、`mcp__*`、`command.diagnose`、`backup.restore`）三档都逐次确认，计划批准不覆盖；跨工作区与直写原实例的操作不走工作区放行，写路径带 `..` 硬阻断；外发硬阻断与严格外发确认不受权限档覆盖；每次工具调用前复核会话与实例，换会话/换实例/关窗失效，事务结束清事务绑定并写 `audit.json`。
- 只有一种会话，工具清单为全部内置工具（含 `play.*` 与 `skill.load`）加 MCP 工具，其中 `command.diagnose` 仅在开启「允许诊断命令」时下发。工具清单只决定模型看得见哪些工具，拦写靠审批规则（硬阻断、底线 6 项、权限档与计划步骤参数匹配）。提示词是模型输入，不携带凭据，也不背崩溃签名清单。
- 依赖感知二分只在事务工作区里启停模组并启动游戏：不下载、不改世界、不写原实例，结束后恢复启停与配置；进程树用 Job Object 清理，取消即停。
- 模组平台查询只接 Modrinth、只发 SHA-1（不发文件名）；首次按实例确认，严格模式每次，`offline=true` 不发。修复只写事务工作区：下载先落 `agent/staging/` 并校验大小与 SHA-1，失败撤销本次复制；下载地址与哈希只取平台记录，不接受模型给的任意 URL。
- 完整实例清单、完整模组文件名、设置写、模组启停、备份创建与恢复逐次审批；`settings.get` 不返回 `java.path`，路径类字段从结果里剔除。
- 写操作在已批准计划的当前一步（工具名与整份参数都对得上，且不在底线 6 项内）由计划批准覆盖，跳步或参数不符不推进步号并回退当前权限档判定；某一步失败后，除 `play.*` 外的写工具全部锁住。
- `workflow.finish` 本地核对计划/验证步/证据，缺一项就拒绝；模型不能靠自然语言声称完成。
- 维护备份路径全部是实例目录内的相对路径；恢复前先做快照，恢复时拒绝绝对路径与 `..`；只恢复 `owner=agent` 的备份。

### 4.4.1 测试启动（Stage 5.1）

- 只在会话锁定的实例上工作；实例正在运行时拒绝。工作区由 `VersionManager::copyInstanceFrom()` 复制到 `<当前游戏目录>/versions/.wtfml/cache/agent-workspaces/<id>/`，登记和日志在 `%LOCALAPPDATA%/WTFML/agent/workspaces/`；物理目录只删登记过且路径匹配的那一份。
- 不改原实例：启动参数复用 `LauncherManager::generateJvmArguments()`，但 `--gameDir` 指工作区；`assets`/`libraries` 只读共享；`options.txt`/`natives` 写在工作区。
- 离线测试身份 `WTFML-Test`，不刷新令牌、不连服务器、不下载 Java；`quickPlay.world` 只接受工作区 `saves/` 里已有的世界。
- 拒绝 `-javaagent`、`-agentlib`、`-agentpath`、`-Xbootclasspath` 等能加载本地代码的 JVM 参数；不静默剔除。
- 每次独立调用先审批；每个启动器窗口一次只允许一个测试启动；超时/取消/关窗用 Job Object 清理进程树；模型只拿脱敏日志引用和证据 id，原始日志留在本地。
- 成功/失败工作区默认保留，供后续事务或人工排查；事务结束 7 天后启动时那趟保守回收删掉物理副本，登记与运行日志留着；不自动删除未知目录。

### 4.4.2 修复事务（Stage 5.2）

- `repair.begin` 的工作区仍走 `AgentWorkspaceStore` 的 id/路径校验；源实例正在运行或安装时拒绝。一个实例同时只允许一个活动事务。
- 事务只记 `mods/config/defaultconfigs/options` 的基线哈希和 `settings` 增量；不提交世界/存档。
- 提交前逐个核对源文件 SHA-256 等于基线；不等于就拒绝并点名文件。原文件先备份到 `agent/transactions/<id>/backups/`，再原子替换，写后回读哈希；失败按已应用文件备份回滚。
- 事务活动期间，不带 `workspaceId` 的 `fs.write`/`mods.setEnabled`/`settings.set` 和 `backup.restore` 拒绝，防止原件在工作区验证期间漂移。
- 事务日志、差异和备份只在本地；模型只拿事务 id、相对路径、哈希和验证结果。提交/回滚报告不包含绝对路径。
- 限制：复制/提交的当前实现没有独立取消；关闭启动器会等待当前后台操作；启动恢复扫描尚未接到 UI，只有 `repair.status` 能列出中断事务。

### 4.5 MCP（Stage 2A，stdio）

- 服务器必须由用户显式添加：绝对路径可执行文件 + 参数数组，不解析 `PATH`、不自动下载、不把 `npx`/`uvx` 当默认。
- 启动闸：首次启动、配置修改、手动重连都要确认；确认记录绑定 `configHash` 与可执行文件身份（路径、SHA-256、大小、mtime、卷序列+文件 ID）。任一项变化旧确认失效；文件缺失/读不动直接拒绝启动。
- 不自动重连、不自动重启；崩溃后 pending 请求以错误结束，进程树用 Job Object 清理。
- 每个 MCP 工具逐次审批，不信任服务器声明的只读注解；启动确认与工具审批互相独立。
- 工具结果按不可信数据处理：遮凭据、16 KB 截断、标 `untrusted`；`isError` 映射成工具错误。
- stdout 只走协议（垃圾行有上限），stderr 进脱敏日志；环境变量只记名字，不落盘秘密值。
- 服务器反向请求只回 `ping`，其它方法统一 `-32601`，不挂起。

### 4.6 联网与固定诊断命令（Stage 3）

- **发给谁**：搜索词、搜索目的和要读的网址发给玩家启用的搜索服务（默认 Exa、Parallel；按玩家排的顺序，前一家没拿到结果才发给下一家，确认卡列出全部可能用到的几家），从玩家的电脑直接发出，不经过我们的服务器。另外只带玩家自己填的密钥；不带位置、语言、玩家标识，不带 Cookie。
- 搜索词和目的在发出前遮凭据；带令牌的网址不交给搜索服务，只由本机直接访问。密钥与模型密钥同样加密保存，只发给它自己那一家，报错里不出现。
- 审批：「逐项确认」按会话放行，「自动审批」「完全访问」自动，严格外发模式（D11）逐次。放行只存在内存里，按 sessionId 分。
- **没出现过的网址**：不在玩家消息里、也不在成功的 `web.*` 结果里的网址，「逐项确认」单独确认、不给会话放行，「自动审批」不问也不读、只有这个网址记成读取失败（同批其余照读），「完全访问」照常放行。网页里的文字可能骗模型把信息拼进网址带出去，这一条堵住这条路，模型只能先去搜。
- 网址只允许 `http/https`；拒绝 userinfo、空 host、单段主机名、`.local` / `.lan` / `.internal` / `.localhost`，以及直接写成 IP 的非公网地址；`file:`/`data:`/`ftp:` 一律拒绝。这些网址也不交给搜索服务。
- 本机直抓：解析目标 host 的**全部** A/AAAA，任一落入 loopback/私网/链路本地/组播/保留/未指定（含 `::ffff:` 映射）就整条拒绝；198.18.0.0/15 例外放行，代理软件的假 IP 模式会把域名解析到这一段。
- 没有代理时连接**已校验的 IP**（pinned-IP），`Host` 头与 TLS 主机名校验用原 host；有代理时按域名交给启动器设置的代理，本机解析得出仍按上一条查，解析不出则放行。重定向最多 5 跳，每跳全部重查。
- 自建 SearXNG 是玩家自己填的地址，允许本机和局域网，这类地址由代理规则统一排除，不走代理。
- 只读文本类 Content-Type；响应 2 MB 封顶；HTML 去 script/style 后转文本；结果遮凭据、标不可信。
- `command.diagnose` 只执行编译进程序的固定 spec，host 参数只接受域名/IP 字面量，不经过 shell；默认关闭、每次审批；Job Object 清理进程树；输出 256 KB 封顶。
- `command.run`（任意可执行文件）未开放。

### 4.7 当前限制

- `AgentRedaction` 是键名词根 + 固定令牌形态匹配，不能当作通用凭据兜底：词根表之外的自造字段名要靠形态匹配命中；值少于 6 个字符的字段不遮。
- 凭据文件识别按 dotenv 家族（`.env`、`*.env`、`*.env.*`）、证书后缀和 `credential`/`secret`/`token`/`apikey`/`api_key`/`api-key` 词根判定，文件名里不含这些词根的名字进入普通文本审批。
- 大文本 `truncated=true` 时 artifact 只保存本次读取窗口（默认 256 KB、最大 1 MB），不是整个原文件；脱敏未命中时仍可被 `artifact.read` 分段取回。
- artifact 单会话配额 64 MB（按会话目录密文总字节）：到上限后新的 artifact 写不进去，已写内容照旧可读；删会话一并清掉。
- 日志与崩溃报告进模型、进 artifact 前过 `AgentDiagnosticProjection::scrubLogText()`：凭据、本机绝对路径、启动参数里的账户字段、MAC、Windows 用户 SID、`HWID`/`MachineGuid`/`serial` 一类硬件标识、本机账户名都换成占位符。显卡/驱动/音频型号保留（判断驱动问题要用）；自造字段名不在规则里。

### 分享诊断信息

启动器、下载、游戏、崩溃、服务端和联机日志导出，以及游戏日志「复制全部」、完整性报告、任务和联机摘要复制，统一在副本上调用 `DiagnosticRedaction`。规则覆盖已登记凭据、常见敏感字段、认证请求头、链接查询参数、私钥、邮箱、已知身份、个人目录、设备标识、IP 和邀请码。启动器和下载日志按导出开始时的文件长度分块读取，拼齐一行再过滤。读取失败时放弃写入。

导出接回游戏的大日志时，选定保存位置后重新核对游戏目录、实例、运行时间、文件链接、大小和末尾 4 MiB 内容。核验失败时只导出退出时留存的脱敏尾段。

本地日志、显式发送的附件和正常启动参数保持原样。自定义字段、聊天和模组自由文本可能包含规则无法识别的隐私，分享前请检查。

## 5. 验证入口

自动化范围与断言数见 [docs/dev/TESTING.md](../dev/TESTING.md)；智能体专项为 `verify_agent`、`ui_check_agent`、`main-window-agent`。

## 6. 未覆盖

| 项 | 状态 |
| --- | --- |
| 网络错误矩阵（401/403、429、断网、流中断、重定向、TLS、代理、400 错误体） | 待人工执行 |
| 真实文件系统竞争/杀毒软件占用 | 未覆盖 |
| 真机高 DPI/读屏 | 未覆盖 |
| 自造字段名与显卡/音频型号的遮挡 | 只遮固定形态；型号保留作证据 |

## 7. 微软登录（设备代码流程）

设备代码和令牌轮询的单次响应各限 256 KiB。超过上限即终止登录。

- 登录走 OAuth 2.0 设备代码流程（RFC 8628）：启动器向 `devicecode` 端点申请一组代码，用户到 `verification_uri` 输入 `user_code`，启动器按 `interval` 轮询令牌端点。启动器**不**开本机监听，也不收任何回调。
- 授权不再使用 PKCE 和 `state`：设备代码流程没有重定向那一步，`device_code` 本身就是一次性凭据。它只在内存里活着，取消或收尾时立刻清掉，并登记进脱敏表，不进日志。
- 轮询按服务端给的节奏走：`slow_down` 时按 RFC 8628 加 5 秒；`expires_in` 到点、`expired_token`、`bad_verification_code` 一律停手。取消之后一个请求都不再发，也不再发结果信号。
- 整条链的失败话术在 `AuthManager` 里：拒绝授权、代码过期、账号安全拦截、账号被封、连不上服务各一句。打开验证页失败按「无法打开默认浏览器」处理。
- Linux 通过系统密钥环保护微软令牌和账号列表。新网页登录直接申请设备代码；授权和游戏档案验证成功后，才在一次设置提交中保存新账号和无法读取的旧凭据备份。授权失败或取消保留当前账号和原凭据。后台读取只访问已解锁的密钥，「解锁已保存账号」可主动请求系统解锁并合并可读取的备份。
- 本地离线账号只保存名称、UUID、时间和选中状态。切换、退出或删除离线账号时保留原微软令牌密文。旧加密列表可读时，启动器提取其中的离线账号资料。


### 离线账号使用条件

- `RegionPolicy` 在进程内读取并缓存地区设置。Windows 使用 `GetUserDefaultGeoName`，Linux 按 `LC_ALL`、`LC_ADDRESS`、`LANG` 的顺序读取第一个非空值中的地区代码。仅 `CN` 沿用原有规则，读取失败按受限处理。该值由用户自行设置，只在本机使用，无法证明实际所在地。
- 受限地区的微软登录或令牌刷新成功取回玩家资料后，`AuthManager` 使用 Minecraft 访问令牌向同一服务请求一次 `/entitlements/mcstore`，超时 5 秒。返回的 `items` 中有 `game_minecraft` 或 `product_minecraft` 才记录 Java 版权益。玩家资料、第三方认证账号和离线账号均不能单独取得资格。
- 明确返回空列表或有效列表中没有 Java 版权益时，撤销该账号的资格。网络失败或响应格式异常时保留同一微软账号的上次验证结果，未验证过的账号不会因此获得资格。使用离线账号时只读本机账号表，无需再次查验网络。
- `AccountStore` 检查新增、切换和恢复的离线账号。移除最后一个已验证账号时取消离线选择。启动控制器在断网回退和创建游戏进程前再次核对资格。智能体的隔离试启动也使用离线身份，在准备工作区前和每次启动前检查相同条件。

## 8. 第三方认证登录（Yggdrasil / authlib-injector）

验证与刷新令牌前，重新解析的 API 根必须与保存值一致。账号表与活动凭据一起写入，失败时尝试恢复原值。跨账号类型、跨认证根的 UUID 冲突会中止写入。

- 只接受 HTTPS 的 API 根。地址缺协议按 `https://` 补，拒绝 userinfo、query、fragment，不降级到 HTTP。
- 服务器发现按 `X-Authlib-Injector-API-Location` 逐跳跟，最多 3 跳，每跳重新校验。最终 API 根与用户填写的不一致时，先在登录表单里摆出最终地址，用户再点一次「确认登录」才把密码发出去。登录前会再解析一遍核对元数据，那一遍再跳到别的地址就停手，不发密码。
- 元数据必须有 PEM 签名公钥。标准字段从 `meta` 读取，也兼容早期根级字段。没有声明 `feature.enable_mojang_anti_features: true` 的服务器可以登录 MUA、SJMC 这类兼容 Yggdrasil 的服务，但确认页会明确提示：authlib-injector 可能在本地代答 Minecraft 的多人游戏 / Realms 权限并关掉 Mojang 服务器黑名单。每次启动都重新读取元数据，不能把登录那一刻的结论当永久许可。
- 获取元数据、验证令牌或下载 agent 遇到网络错误时，可以沿用尚未被拒绝的令牌和已核对过哈希的本地 authlib-injector。服务器已拒绝令牌时，即使续期断网也不能再用该令牌。
- 密码只存在于登录表单和那一发 `/authserver/authenticate` 请求里，不落盘、不写日志、不进智能体上下文；表单收起时随控件一起释放。
- 盘上只存 `access_token` / `client_token` / 角色 UUID 与名字 / `api_root` / `server_name`，和微软凭据一样交给系统密钥环加密。活动槽里 `kind: authlib` 是它和微软账号的分界。
- 令牌只对该认证服务器有效：披风、皮肤上传、换披风这几条官方接口按账号类型分流，第三方账号不向 `api.minecraftservices.com` 发送任何请求。
- 启动时追加 `-javaagent:<jar>=<apiRoot>`。JAR 按固定版本从上游下载，SHA-256 不符不落盘；已存在且哈希正确就直接复用。不随安装包分发该 JAR。
- 边界：第三方认证只证明该认证服务器上的角色身份，不作为游戏购买凭证，也不用于 Realms 或要求正版验证的服务器。界面文案不暗示 Mojang / Microsoft 认可。
