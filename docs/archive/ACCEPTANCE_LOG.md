# 验收流水（2026-10-25 起）

给要查"某项真机/实盘验收跑过没有、数字是多少、遇到过什么坑"的人看。按日期分节，每条写 日期｜跑了什么｜结论｜首轮失败/意外发现；
证据路径都在本地 `build/` 下（已被 git 忽略，不随仓库分发）。需要重跑时见文末「复现命令」。
由 10 篇原验收记录（10-25 深度验收与 P0 深化、P1 收尾、下载恢复、服务端、11-09 真机、G1A/G1B 人工验收与首轮结果、网络错误延后项）合并压缩而成，原文在 git 历史里。

## 2026-10-25　大实例、USB HDD、服务端、窗口与全量回归

环境：Qt 6.10.1 / MinGW 13；只用新建夹具和离线文件，不读真实账号和存档。

| 项 | 结果 | 首轮失败 / 意外发现 |
| --- | --- | --- |
| USB HDD（H:）512 MiB＋3000 文件复制 | 通过，22.62 秒；占用失败不发布、暂存清理、源保留；取消约 0.23 秒 | 初版"定时异常结束"判据太弱（`recover count=0`，没走到日志建立），已补强脚本 |
| HDD 提交边界无析构退出（`_Exit` 探针） | 通过，准备 201.13 秒；退出 86，新进程恢复 1 条事务；原 512 MiB SHA-256、核心和用户标记一致 | 原 180 秒预算超时，改用 600 秒的新事务 `publish-boundary-long`，旧现场保留 |
| 本机 D:（NVMe，Defender 实时保护开）1 GiB＋6000 文件，`--kill-stage publish` 外部终止 | 大复制 3.70 秒；独占失败不发布 3.88 秒；取消 0.23 秒；publish 推进 50.74 秒后外部终止；恢复 `count=1`、0.04 秒，原 jar/用户标记/1 GiB 载荷完整；恢复后重试 52.61 秒完成 | 本机大复制首次发布失败一次、未定位；ASCII/中文路径复测成功。保留，不据重试抹掉 |
| 真实入口同目录拒绝 | 第二进程显示"启动器已在运行或目录不可用"，退出 1；第一进程存活，日志 SHA-256 未变 | — |
| Windows 真实窗口 DPR 1.0 / 1.25 / 1.5（原生 150%，其余用 Qt 缩放） | 主页、列表、账号、实例设置、任务中心、下载页等通过；隔离 Fabric 客户端启动到 1.21.11 主菜单，退出 0/Normal | — |
| 官方 1.21.11 服务端（127.0.0.1:25567，用户授权接受 EULA） | EULA 首启、Java21 正常运行/控制台/stop、Java17 不匹配（UnsupportedClassVersionError，退出 1）、强杀（wasForceKilled=true）通过 | 端口冲突时进程退出 0 被显示成 Stopped，已修：未就绪退出 0 判 Crashed，保留原始退出码；四场景修复后复测全过 |
| 全量自动化 | 核心 16/16 入口（137.47 秒）；主窗口/升级/预设 3/3；其余集成 10/10；非 visual UI 8/8；visual 3119/3119；网络诊断 1/1；合计 38 个不同入口 0 失败 | — |
| 主题逐项保存（从主分支移入） | 主窗口 2684/2684（91.61 秒）；覆盖外部删除、不同键互不覆盖、未知键保留、清除覆盖冲突 | 初轮 2682/2682 不含后补代码，以 2684 为准 |
| PR #8 合并前复核 | 实例回归 1483/1483；publish/verify 各用 16 MiB＋100 文件通过 | 两套探针均失败 1 项：独占源文件后暂存目录未清净（源完整、无半成品）。修复：Windows 删空目录失败后最多 4 次 25ms 重试，出现新内容/链接即停；复测两套 passed=true，实例回归 1487/1487，合并后 **1499/1499** |

### P0 深化（同日，含独立 256 MiB VHD）

- **权限矩阵**：世界保存/导入、实例复制、快照、还原、迁移、预设文件部署、删除，用当前 SID 的真实 NTFS deny/release，共 35 条通过；失败有原因、原件保留、不发布半成品，解除后重试成功。
- **进程中断矩阵**：还原（原目录保留后/新目录发布后/发布与归位同时失败）、整合包完成报告写入时结束进程，共 33 条通过（后加日志占用探针后事务组 41 条）。
- **USB HDD**：128 MiB＋1000 文件，publish 与 verify 两条路径复制/占用失败清理/取消/外部终止/恢复 `count=1`/重试/SHA-256 全过；最长阶段等待 76.029 秒（首份 JSON 记 48.44 秒，是统计口径漏算推进时间，已修，原记录不覆盖），复查最长 20.363 秒。
- **VHD 满盘**：操作开始前卷已满时，世界保存/导入、实例复制、快照、预设文件部署、模组迁移、还原七类均报告失败，原件 SHA-256 不变、无半成品，释放占位后重试成功（73 条检查）。写入中途耗尽：备份暂存副本（错误码 112，12 条检查）、ZIP 压缩（`archive.pending` 写到 4866520 字节时占满，外部压缩器报 "not enough space"，12 条）通过；还原日志提交占用（独占日志阻断 Published 状态的原子替换）保留新旧目录并报告 `retainedPath`，新进程恢复不覆盖任一份。
  - 首轮失败：几字节的小夹具遇 ENOSPC 仍保存成功（NTFS 驻留数据，不算结论），改用 2 MiB 随机内容；中途满盘探针先后因"freeBytes 必须为 0"（实际剩 4096）和 Qt `ResourceError` 判据（Qt 实际归 `WriteError`）失败，改成按原始错误码＋剩余空间小于下一块判定，没有放宽产品断言。
- **范围收口**：用户确认以启动器软件责任为发布 P0 范围（失败不误报成功、原件/半成品保护、取消与中断后的保守恢复）；断电、设备物理损坏、杀毒组合不再作发布 P0，仍未验收。
- **终批 `p0-closure-20261025-154237`（passed=false，原件保留）**：资源模块首次 823/824（取消夹具继承上一段 `complete=true`，改为先重置，补跑 825/825）；窗口阶段重编译接近 300 秒被外层预算截断（工具失败，上限改 450 秒，NoBuild 补验通过，93.96 秒）；**HDD 恢复后重试升级报"用户文件副本未通过完整校验"一次**（恢复后快照 1007 个文件大小与 SHA-1 全匹配，无损坏；首因不明）。
- **诊断补强**：`copyTreeWithoutFollowingLinks()` 的 `problemOut` 接到全部 5 个复制入口（原地升级、复制实例、世界导入、预设备份、数据包替换），失败话术点名文件、阶段和系统错误；升级区分"复制失败"与"副本校验失败"。回归 `verify` 5911/5911、`verify_instances` 1509/1509。
- **掉盘提示**：新增 `StorageAvailability`（卷认得出且就绪才算在；落点未建时往上找最近祖先），接入启动按钮/启动前检查（说"游戏文件夹所在的磁盘现在不可用"）、下载入口（开批次前探卷，盘不在发终态、不写字节）、批次失败话术；判据 ZK1，`verify_launch` 290/290。设备卡死、系统调用不返回时仍无应用层超时。
- **HDD 间歇失败复现**：同参数新夹具连续 10 轮 10/10 通过（重试升级 15.7–26.2 秒）；2026-10-27 再跑一次整轮约 46 秒全过。未复现，按用户决定从 P0 降为 P3，根因未确认，也不据此宣称已修。

## 2026-10-27 ～ 28　服务端与下载恢复

| 项 | 结果 | 首轮失败 / 意外发现 |
| --- | --- | --- |
| 真实 1.20.1 服务端：原版 / Fabric 0.16.14 / Forge 47.2.0（Microsoft Java 17，127.0.0.1） | 三种均安装成功；EULA 拒绝、就绪后 stop 保存退出、再次启动强杀、端口占用、Java 8 不匹配全部验证，`report.json` 均 ok=true | 端口占用时原版/Fabric 可能退出 0，生产状态须为 Crashed；Fabric 遇 `UnsupportedClassVersionError` 可能留下错误界面/线程不退出（120 秒超时判失败）→ 产品现在启动中识别该致命 Java 错误，结束自己启动的失败进程，按异常启动报告，不当用户强杀 |
| 安装向导真实主窗口链 + 控制台日志导出（脱敏） | 三种现场 `ui-report.json` ok=true；属性编辑用读取时 SHA-256 基线，外部改动后拒绝保存 | Fabric 向导关闭后 getter 用 `isVisible` 丢加载器参数 → 改按栏位自身 `isHidden` 判断 |
| 并发重装的 Forge 现场 | 原现场 `DOWNLOAD_MOJMAPS` 静默到 300 秒工具截止，未装成功；补有界静默重试后，同现场 run-only 重试 installed/ok=true | 不据后续通过宣称网络根因消失；高速下载默认 3 分钟静默 / 10 分钟总截止 |
| 下载恢复模块（网络/预设）| 5/5（74.08 秒；最终 72.48 秒）；USB HDD 文件批次 8.08 秒、预设 12.50 秒；最终复核 2/2（8.44 / 11.63 秒） | 4 次首轮失败：缺头文件、字段写成调用、受限环境 Permission denied（5 组失败＋预设夹具段错，根因未定）、安装器夹具漏生成 `user_jvm_args.txt`＋持久暂存使旧"空目录删除"夹具失效（顺带补了生产代码不得重建已消失目标的漏洞） |
| 主窗口回归 | 2716/2716（93.18 秒）；正式构建退出 0 | 新暂停断言先暴露：启动版本列表未返回时错误禁用暂停（独立版本列表请求被一并阻挡），已修；版本 JSON/资源索引阶段仍不能暂停 |
| 真实 Windows 窗口：服务端恢复（单一任务、暂停、重开主窗口、补齐后等待、第二次明确继续） | `wizard-install.json` 全过，不启动服务端 | — |
| 客户端真实 1.20.1 / Forge 47.2.0 / Java 17 恢复链 | 冷安装执行实际安装器，暂停退出、新 OS 进程补齐、再明确继续并应用 FOV 预设，"安装完成"提示由电脑控制确认（不含主菜单/世界） | 冷下载超出工具 300 秒观察窗口，产品已补齐等待继续而工具空等；发现并修复实发布缺陷：命名实例薄 JSON 与老的未完成导入形状相同，被列表/启动守卫误拦 → 改为父版本文件完整后才原子保存实例身份 |

要点：预设暂存改为实例内 `.wtfml-preset-downloads/<sha1>.jar`，旧文件每次完整校验；服务端文件批次绑定任务并保存原服务端/Java/版本/加载器/下载清单，Paper 等动态构建不静默换版本；批次回执不序列化 Java 执行栈，安装器运行和文件发布期间不能暂停，跨重启须重新明确继续；大原件/模组目录的同步指纹成本归 P2。

## 2026-10-28　P1 收尾

| 项 | 结果 | 首轮失败 / 意外发现 |
| --- | --- | --- |
| 正版登录配置 | 移除源码中的历史 App ID 兜底；构建时 `WTFML_CLIENT_ID` 注入，`WTFML_REDIRECT_URI` 默认 `http://localhost:38226/`；未配置时登录/刷新在发请求前失败并给中文说明；账号模块 367/367 | 项目尚无自己的 Azure App ID，真实授权/刷新/启动/退出全链暂缓 |
| 系统 DPI 实机采集（`wtfml_desktop_acceptance`） | 100% / 125% / 150% 各 24 张（三主题×四页面×两档尺寸），共 72 张；无基础窄屏控件遮挡 | 发现主题缺陷：设置说明文字（`addDynamicHint()`）固化创建时的 PlaceholderText，翡翠切炭灰后仍暗绿 → 改共享 secondary 文字角色，150% 重采 24 张失配 0；100%/125% 采于修复前，未重测。900×600 请求实际最小为 900×620。受限环境 DNS 失败，下载列表只有空状态 |
| 预设测试空列表保护 | PA4/PA7/PA9 补非空判断；受限运行 713/717（3 项目录链接被拒、1 项本地 HTTP 重试取消失败），放开后 736/736 | — |
| 保守并行 | 账号/账本/工具箱 3 个模块并行，其余 35 项独占；串行/并行均 3/3 | 更激进并行属性能工作，未开放 |
| 本机回归 | 非 visual **38/38**（395.53 秒）；visual **3121/3121**（9.91 秒）；主窗口 2716/2716 | 首次构建发现网络诊断工具缺恢复/凭据存储依赖，补目标依赖后通过；一次完整回归因会话中断无报告，不算通过 |
| 凭据 | 认证响应与凭据存储已知字段（含嵌套账号）统一脱敏，覆盖 Microsoft access/refresh、Xbox、Minecraft token、授权码、PKCE verifier；DPAPI 保护失败改为拒绝写入、不再降级保存（旧文件字节不变且可解密）；输出扫描 16–21 个文本样本疑似令牌 0 | 仅文本抽样 |
| 原生交互（当前主屏 150%） | 扩展界面 60 张（三主题×两尺寸×十场景）、24 组受控 Tab；双原生日志窗口各 25000 行 10 项通过（上限 20000，心跳最大间隔 86ms）；电脑控制点击启动隔离 Fabric 1.21.11 到主菜单再退出（0/Normal） | 真实 Tab 首次未分配焦点（三次探针失败保留）→ 修窗口空焦点时从可见后代进入焦点链，复测 focusFailures=0 |
| Release 与实网 | Release 入口：同目录拒绝、不同目录并发、四线程 800 行日志脱敏通过；去掉 Qt 搜索路径的部署包冒烟通过；Modrinth Fabric API 2426039 字节、CurseForge Oritech 9006088 字节均校验大小/SHA-1（21.27 秒）；版本列表 921 项，镜像失速后官方回退成功 | 部署器提示可选 dxcompiler/dxil 缺失；包内诊断自检首次误指定 offscreen（部署包只含 Windows 插件），45 秒截止，改用 windows 插件后通过；版本唯一出处仍为根 CMake 0.4.2 |
| 产物审计 | 824 个源码/配置与 24 个部署文件摘要失配 0；验证程序残留 0 | — |

暂缓（不算通过，已登记在 [ROADMAP](../ROADMAP.md)）：正版真实全链、100%/125% 复杂场景补测、Windows"减少动态效果"真实设置、历史探针首因、Actions 线上测量。

## 2026-11-09 ～ 10　真机验收

| 项 | 结果 | 首轮失败 / 意外发现 |
| --- | --- | --- |
| 双进程目录边界（`acceptance_directory_boundary.py`，static-release 产物） | **16/16 PASS**；第二进程显示并截图拒绝对话框、不建主窗口、退出 1；私有 INI、并发日志、凭据脱敏、marker 校验通过 | — |
| 窄窗口 1000×750 + 150% 缩放（acceptance profile 新增 `windowWidth`/`windowHeight`） | PASS；截图 1500×1125，导航/hero/账号卡/底栏无裁切 | — |
| 大实例升级 1 GiB＋6000 文件，kill 在 publish（`--kill-stage publish`） | **PASS 0 failure**：large-copy 4.62 s、locked-copy 5.01 s、cancelled-upgrade 1.56 s；恢复 0.05 s（原实例/用户文件/1 GiB 载荷/原 jar 完整）；retry-upgrade 57.44 s（checking 10.5 → verify-snapshot 34.9 → retain-original 54.2 → publish 54.2 → done 57.4） | 首次 64 MB 验收失败：`ZipUtil` 的压缩炸弹闸（压缩比 1000）误杀全零 region（真实世界大量空区块合法），升级快照自校验失败 → 两处阈值 1000→10000，条目 2 GiB / 整包 16 GiB 硬上限不变，`BackupTests` 加 8 MB 全零回归 |
| 完整核心 `verify.exe`（真实 Windows，非 offscreen） | **6508/6508**（11-09 与 11-10 窗口化/统计缓存/预设快速写之后各一次） | — |
| 设置页 + 任务中心上层覆层（`mw_check overlay-live`） | PASS：设置页开着点任务按钮叠成提示层、再点回到原页；打开设置 9 ms | — |
| 大列表分帧建行与窗口化（1000 个 jar） | 首帧只建 80 行，1000 行 362 ms 建完；窗口化后首行 141 ms、滚到底 961 ms、末行控件 1、顶行回收 1 | 滚动条 `valueChanged` 连接曾被并进注释行（实际没接上）；分帧完成后补一次 `ensureRowWidgetWindow()`，否则滚到底后新建的顶部行盖过回收结果 |
| 目录页窗口化（500 个存档） | PASS：首行 96 ms、滚到底 912 ms；已算目录大小/时间进 `m_statCache`，滚回不重复递归 | — |

**待复核（环境限制）**：
- `assoc-live`：当前会话写 `HKCU\Software\Classes\WTFMLSelfTest` 被拒（错误 5），需正常桌面会话复跑；
- `sevenzip-live`：本机无 `7z.exe`，未跑；
- `java-runtime-live`：Java 17 运行时下载探针约 20 MB 后超 25 分钟无进展，已终止，不算通过；
- 真机 GUI 的拖拽白块、任务中心关闭动画等需人工目视。

## 2026-11-10　Agent 功能人工验收（Stage 1A / 1B）

设计与实现见 [AGENT.md](../features/AGENT.md)。测试 provider 为 DeepSeek `deepseek-flash`，用专用可撤销 key；分支 `agent-development`。

**G1A（无工具聊天）：除网络错误外通过。**
- 范围：启动与导航（五颗顶部导航、900×620）、API/URL 校验（拒绝远程明文 HTTP、userinfo/查询串/片段，本地 HTTP 需显式勾选）、凭据遮挡与 Windows 凭据管理器存储（`WTFML/Agent/<profileId>`）、聊天生命周期（停止保留部分内容标"已中断"、切会话/切页取消在飞请求、关窗有界退出、删除会话先取消）、会话存储与 DPAPI 加密（`%LOCALAPPDATA%\WTFML\agent\sessions\`，加密失败保留明文、解密失败绝不回退明文）、无文件工具/无 MCP。日志、会话、错误卡片、导出里没有明文 key。
- 提交区分：严格 G1A 只能在 Stage 1A 提交 `27070e5` 单独构建上打勾；当前 HEAD 含 1B 文件工具，"无工具/无 MCP"一组须在 `27070e5` 构建上验或并入 G1B。
- 审查期间的修复：加密开关从右上角挤占位置移到聊天头部下方单独一行，显示"加密本会话（DPAPI）"与"当前会话：明文 JSON / 已加密（DPAPI）"；工具 function name 不允许点号（线上名改 `fs_read` 等）；流式请求非 2xx 时错误 JSON 不再被丢弃。
- 判定口径：P0（明文 key 落盘/进日志、凭据降级明文、URL 校验被绕过、加密失败回退明文、崩溃/数据丢失）与 P1（停止/取消无效、会话恢复失败、错误不可见、无配置仍可发送、切页串会话）为 FAIL；仅 P2/P3 可 CONDITIONAL。

**G1B（文件工具）：首轮人工未通过，P0 未清。**

| 组 | 结果 |
| --- | --- |
| L1–L3、L5–L9（实例锁定、`fs.list` 不含文件名、`fs.listNames` 审批且无会话放行、严格模式） | PASS；L4（实例芯片切换确认）用户复核通过 |
| R1–R3 配置读取 | 流程 PASS，**脱敏 FAIL** |
| R4 凭据文件 | **FAIL/需复测** |
| R5 jar | PASS（`egress_blocked`） |
| R6 大文本 | PASS（1 GiB 文件 `truncated=true`，返回 modelArtifact id，artifact 只存本次读取的 256 KB～1 MB） |
| R7 变体字段名脱敏 | **FAIL** |
| R8/R9、W1–W3、P1–P3、E1–E5 | PASS |
| W4/W5、A1、P4、P5 | 未测/延后（见下） |

- **B1（P0）脱敏只认精确键名**：`hypixel_api_key` `redactionHits=0`；`DB_PASSWORD`/`REDIS_PASSWORD`/`API_SECRET`/`JWT_SECRET` 未命中；精确 `password`、`API_KEY` 命中。修复方向：键名 token 化后含 password/secret/token/api-key/credential 即脱敏，保留格式检测，补变体测试，不能只把实测名字加白名单。
- **B2（P0）凭据文件识别过窄**：硬阻断仅限文件名恰为 `.env`、`credentials*`、`token*`、`secret*`、`auth.*`、`*.pem/key/p12/pfx/jks`；本次 R4 用的文件名可能是 `env`/`test.env`，进了普通审批。需把文件名改为精确 `.env` 复测，并把 `*.env`、`*.env.*`、`*credential*`、`*secret*`、`*token*`、`*apikey*` 一并按凭据文件处理。
- **B3（P1）"截断"不等于安全**：脱敏未命中时 artifact 仍保存本次读到的内容并可被 `artifact.read` 分段取回；工具文案"完整内容见 artifact"应改为"本次读取内容见 artifact"并说明同样经过 D11/脱敏。
- **B4（P2，Stage 2 前处理）**：自动读取的日志含 Windows 用户名、启动参数回显、本机绝对路径、硬件指纹（显卡＋驱动、音频设备名、SDL 版本）；Stage 2 日志/诊断工具须按字段白名单投影，不整段送模型。
- 用户复核勾选（边界、流程、UI 行为，不含脱敏覆盖）：写入 diff/备份/原子性/哈希与拒绝后字节不变、artifact 只含脱敏内容且本地原始存档不可读、D11 边界与严格模式、活动会话删除、真实 tool_calls 流程、无 MCP、会话锁定后工具不接受模型传入实例 id、grep key/敏感头为空。
- 敏感值处理：测试 `config.toml` 含真实 `hypixel_api_key`，不要分享/上报；若曾离开本机，去 Hypixel 重置。

**G1B 修复后须复测**：R1–R4、R6、R7（脱敏/凭据边界）。未测项怎么补：
- W4/W5：`sha256` 不在 `.toml` 里，看写/读工具卡展开 JSON 的 `sha256`、`fileIdentityToken`、`bytesBefore/bytesAfter`，以及 `%LOCALAPPDATA%\WTFML\agent\backups\maintenance\<backupId>\meta.json`（`owner=agent`、`source=agent-session`、`sourceSessionId`、`sha256`、`originalPaths`），与 `Get-FileHash` 对比。
- A1：先读 `big.txt` 拿 `modelArtifact` id，再让模型 `artifact.read` 带 `offset/length`，确认仍是脱敏内容。
- P4：重启后打开有未完成审批的会话，旧审批不自动执行，提示"已作废，需重新请求"。
- P5：提交阶段指"重新核对旧身份/哈希 → 写前备份 → 原子替换 → 写后回读"；小文件瞬间完成，主要靠自动化测试，人工可标 N/A。
- 实例芯片：智能体页右上、模型下拉左边，文字"跟随主页：A / 已锁定：A / 已锁定：A（主页当前：B）"。

**待网络环境复核（延后，未执行，不算通过）**：用本机 loopback 兼容服务（设置页勾"允许本地明文 HTTP"）返回 400/429/500/重定向/超时/断流，本地自签名 HTTPS 验证证书错误，真实 provider 只测 401/403 和断网（不为 429 刷额度），抓包确认 URL 不含 key、key 只在认证头（抓包文件不提交）。检查项：
- [ ] 401/403：不自动重试，提示检查 key/权限，能跳设置；
- [ ] 429：尊重 `Retry-After`（上限 60 秒），最多 2 次，显示等待；
- [ ] 首字节前断网：重试 2 次后显示网络错误；
- [ ] 流开始后断网：保留已收内容，标"已中断"，不自动重发；
- [ ] 3xx 不跟随，key 不发到新 host；
- [ ] TLS 证书错误直接失败，无"继续"；
- [ ] 模型 API 遵循 Qt/系统代理；
- [ ] 400 等显示供应商 JSON 的安全摘要，不只"HTTP 400"；
- [ ] 错误卡片/日志/抓包无 API Key、Authorization 头、请求 body 原文。

现有实现：错误分类 `Unauthorized`/`RateLimited`/`Quota`/`Network`/`Protocol`/`Cancelled`；401/403/配额不重试，首字节前网络/429/5xx 最多 2 次。

## 2026-11-11　UI 7a 外壳与主页（设计稿对照）

`tools/acceptance_desktop.ps1 -DesignShots` 按设计稿尺寸截主页三主题、900×620、1600×1000、折叠轨与组件总表（1:1 像素，隔离夹具），与设计稿 PNG 并排目视。ui_check 3202/3202、ui-refresh 0 失败；ctest theme/ui/ui-agent/ui-bootstrap/ui-refresh/main-window/main-window-agent/workspace/install-layout 串行通过。首轮发现：首张截图被启动后的主页刷新清空（夹具抓图前重灌）；轨底任务卡被压成 22 高（按钮最小尺寸改跟随内部布局）；换主题后任务标题字色停在旧主题。

## 2026-11-11　UI 7a 合入前小修（设计稿对照）

内置默认皮肤替换黑色问号剪影，落地影改用令牌；轨底运行状态平时收起；输入框 / 下拉框 / 数字框高 36；可复用列表行委托（悬停快捷操作、选中淡底 + 3px 指示条）；下载页最小宽 826，轨折起后整窗最小 894；主页实例封面按名字配色方块。重截主页三主题、900×620 与组件总表并排对照。ui_check 3207/3207、mw_check 2784/2784，ctest 同上九项串行。

## 2026-11-11　UI 7c 设置、任务详情、账号、游戏日志与对话框（设计稿对照）

`tools/acceptance_desktop.ps1 -PageShots` 截设置、活动中心、任务详情（运行中 / 失败 / 崩溃）、账号、游戏日志（运行中 / 筛空 / 已退出）、五种对话框与管理 / 下载 / 智能体整窗衔接图，深色全看、翡翠与海洋抽查，与设计稿 PNG 并排目视。首轮发现：弹窗背景发黑（整页快照带了不透明窗口底色，遮罩改为令牌色 × 0.6 并补遮罩外沿）；整页覆盖层下导航轨和顶栏仍是清晰风景（主页场景被盖住时整窗改回磨砂）；活动中心嵌在覆盖层里时自己铺了不透明底。ui_check 3207/3207、mw_check 2784/2784 串行通过。

## 2026-11-11　UI 7e 活动中心浮动面板、设置页索引与搜索、菜单与提示卡（设计稿对照）

`-PageShots` 重截活动中心浮动面板、设置、账号、游戏日志与对话框，深色 / 翡翠 / 海洋并排对照设计稿。首轮发现：面板开着时重建，新行要等下一拍才 show，高度塌成只剩标题行（改为当场 show，ui_check 加回归）；截图脚本拍完浮动面板没收，后面各张都叠着它；账号页「刷新外观」被拉成整条、图标停在上一套主题的字色；设置小节索引挂在整列分类末尾（改为当前分类行让出一截摆在下面）。换主题后 chip 样式表不跟（U32.4）的根因是菜单样式用了令牌色，破坏「应用样式表与主题无关」，改为 palette() 引用并加检查。合入 main 后 ui_check 3187/3187、mw_check 2784/2784 串行通过；ui-refresh 主页启动卡 7 项在 main 上同样失败，非本轮引入。

## 2026-11-11　UI 精修第一轮（减字、扁平、行名定宽）

按「用户 11-11 补充原则」逐页过：下载页刷新改无框图标钮、下载源钮只留短标签；智能体会话分「固定 / 今天 / 更早」、发送 / 停止改方形图标钮、模式改 chip；实例启动设置改左右分行（行名定宽 96）；工具箱纹饰搭配补统一表头、五页说明收短；设置·启动内存说明压一行；账号分区标题收短；三处列表搜索框加放大镜。`-DesignShots` / `-PageShots` 三主题目视。首轮发现：数字框右侧上下钮在翡翠 / 海洋下是一条不透明白柱（Fusion 用 `setHsv` 丢了按钮色的透明度，代理样式里先混成不透明色）；内存说明换成截尾标签后整句的宽度把左边行名挤没（封顶 420）；账号列加最小宽度会把整个对话框最小宽度顶过 860 的窄屏阈值（改用伸缩比）。ui_check 3187/3187、ui-refresh / ui-agent 等 7 个界面模块、mw_check 2784/2784 串行通过；install-layout、lifecycle 在 main 35d3c69 上同样失败，非本轮引入。

## 2026-11-12　窗口基础（拖动、高速下载窗二次打开、API 设置）

真机（Win11 26200、125% 缩放）起一个实例，鼠标事件以消息级为主，拖动 / 双击各用一次真实输入。

| 项 | 结果 | 首轮失败 / 意外发现 |
| --- | --- | --- |
| 窗口哪都拖不动 | 用户实例上最顶层窗口下盖着一块覆盖整个客户区的原生子窗口（`WindowFromPoint` 点中的是子 HWND，不是主窗口），HTCAPTION 到不了顶层窗。来路：`ShellOpenWith::openWithDialog` 是代码里唯一对子控件调 `winId()` 的地方，Qt 会把它和所有祖先都变成原生窗口（独立小程序实测）。改成取顶层窗句柄 | 新起的实例拖得动；用户实例里那块子窗口是否来自「打开方式」没有直接证据（那个实例已在用） |
| 空白处拖动、双击 | 顶部条、导航轨、主页内容区空白各拖一次到位；双击空白最大化、再双击还原 | — |
| 高速下载窗第二次打开 | 第二次打开前窗口高度比第一次多 38 px（系统标题栏回来），改后两次都是 768×580 | 关窗再开时 Show 事件先于新平台窗口，`winId()` 还是旧 HWND（`GetWindowLong` 全 0）；`applyFrame()` 贴 customMargins 落在已销毁的句柄上 |
| 高速下载窗背景 | 亚克力档下窗口里只写着色层，真屏截图透出桌面，和主窗口同一档 | 之前恒铺那张磨砂风景 |
| 智能体页「API 设置」 | 覆盖层被别的选项卡上收着的页占着时 `showPage()` 返回 false，按钮无事发生；改成静默收掉再开 | 新实例里点它是好的 |
| `ui_check_window_chrome`（windows 平台插件，窗口摆屏外不激活） | 68 项通过：主窗口五页与 7 扇独立窗口的空白判定、顶部条 WM_NCHITTEST、原生子窗口、反复关闭再打开的标题栏 | 测试里复现不了第二次打开带标题栏（和产品的显示时序不同），该项靠真机脚本把关 |

## 未覆盖

| 项 | 状态 |
| --- | --- |
| 真实微软账号/Azure 审核、正版全链 | 暂缓，需用户配合 |
| 断电、设备物理损坏/断连、杀毒组合、所有 I/O 位置的故障笛卡尔积 | 不作发布 P0，未验 |
| 物理慢盘上的大实例脚本（含阶段计时和外部终止） | 仅 128 MiB 规模在 USB HDD 跑过；1 GiB 在 NVMe |
| 多显示器、读屏、减少动态效果、100%/125% 复杂场景、干净 Windows/GPU 矩阵 | 未验 |
| 公网玩家加入服务端、所有整合包/加载器/模组组合 | 未验 |
| `assoc-live`、`sevenzip-live`、`java-runtime-live`、网络错误矩阵 | 见上，待环境 |

## 复现命令

```powershell
# 大实例升级（外部终止/恢复/重试；--payload-mb 1024 --files 6000 为 1 GiB 规模）
python tools/acceptance_large_instance.py --verify-exe build/<dir>/tests/verify_instances.exe --qt-bin D:/Qt/Qt/6.10.1/mingw_64/bin `
  --work-dir build/<新目录> --payload-mb 1024 --files 6000 --kill-stage publish --json-out build/<新目录>/large.json

# P0：事务与权限（测试目录须全新；权限脚本只对自己新建目录加/移当前 SID 的 deny，不重置整张 ACL）
python tools/acceptance_p0_transactions.py --exe <verify_instances.exe> --qt-bin <Qt bin> --work-dir build/<新目录>
python tools/acceptance_p0_permissions.py  --exe <verify_instances.exe> --qt-bin <Qt bin> --work-dir build/<新目录>
python tools/acceptance_p0_final.py        # 一次跑完整批，总预算默认 840 秒、上限 900 秒

# 满盘：专用 256 MiB VHD 由用户手动在管理员 PowerShell 创建/卸载；脚本只在该卷（卷标 WTFML_P0_ONLY）制造满盘
pwsh -NoProfile -File tools/prepare-p0-vhd.ps1 -Action Create   # 或 -Action Detach
python tools/acceptance_p0_full_volume.py --exe <verify_instances.exe> --qt-bin <Qt bin> --timeout 240 [--mid-write-only | --zip-write-only]

# 下载恢复、桌面 DPI、目录边界
pwsh tools/acceptance_download_recovery.ps1 -Root <全新绝对目录>
pwsh -NoProfile -File tools/acceptance_desktop.ps1 -Root build/<新目录>
python tools/acceptance_directory_boundary.py --exe <WTFMinecraftLauncher.exe> --root build/<新目录> --qt-bin <Qt bin>
```

注意：不要对真实游戏目录执行权限重置；失败现场保留，不自动清理。VHD 卸载后只能用 `Mount-DiskImage -ImagePath <既有镜像>` 重新挂载，不能再次 Create。服务端验收工具与安全边界见 [tests/acceptance/server_boundary/README.md](../../tests/acceptance/server_boundary/README.md)。

## 2026-11-12　控件层第一批（数字框 / 焦点 F1 / 去小箭头）

| 项 | 结果 | 首轮失败 / 意外发现 |
| --- | --- | --- |
| 数字框统一（全仓 25 处构造点）+ 无上下箭头 + 单位在框内 | 应用级 QSS 一处接管：`QLineEdit, QComboBox, QAbstractSpinBox` 同一盒模型（3px 透明边 + 1px padding），`::up-button/::down-button` 宽度 0；滚轮 / ↑↓ / PgUp / PgDn 照旧 | 数字框比输入框高 3px：`QStyleSheetStyle` 给 `CT_SpinBox` 在盒模型之外多算一圈框，内容盒再减 3px 才落成 36 |
| 焦点态 F1 + 去小箭头 | 底部 2px 强调线整条删掉；键盘 Tab / Backtab 到达由 `ControlFocusVisibility` 挂 `wtfmlKeyboardFocus`，QSS 加 3px 淡环（`palette(highlight)`）；下拉 `::drop-down` 与 `QToolButton::menu-indicator` 宽度 0，`ComboChevronPainter` 删除；折叠行改整行按钮 + 右侧「展开 / 收起」 | `QComboBox::drop-down` 宽度归零后，自绘 ∨ 的过滤器若留着会继续画 —— 类与安装点一起删 |
| ui_check（offscreen） | 3229 条通过 / 0 失败 | W13 三组旧断言（∨ 形状、底部边线、箭头禁用色）按新规格重写；下拉框那格用空条目量，否则「跟随全局」四个字伸进右带造成假红 |
| 数字框越界键入钳到边界 | 0–5 的框里打 99、焦点一走就落到 5（Qt 出厂只会退回旧值） | **焦点转移里直接 `setValue()` 会把页面在别人的 FocusOut 事件里拆掉**：mw_check 当场段错误（服务端设置页那几颗表内编辑框）。改成只读文本算值、`QTimer::singleShot` 带控件当上下文再落值，复跑 2784/2784 全过 |
| mw_check（offscreen） | 2784 条通过 / 0 失败 | ui_check 首跑有一条 `I2b Esc 收起浮动面板` 偶发失败（offscreen 时序），同一二进制复跑 3229/3229 全过 |

## 2026-11-12　控件层第二批（tooltip / 下拉弹层 / 浮层磨砂）

| 项 | 结果 | 首轮失败 / 意外发现 |
| --- | --- | --- |
| tooltip 换成自绘那一条 | 停 500ms 出、1 秒内换控件立即出、120ms 淡入上移 2px；文字按钮按 `text()` 判、不出提示；条目仍用 `ToolTipRole` | 系统那条 QToolTip 一律被 `QEvent::ToolTip` 吃掉，不再出现黄底方框 |
| 下拉弹层（全仓 67 处 QComboBox） | 应用级一个过滤器接管：行高 34、圆角 8、选中强调淡底、8 项限高、S2 3px 细条 600ms 淡出、超过 15 项顶上搜索框 | ① `QComboBox::setMaxVisibleItems()` 在 Fusion + 样式表这一支上**不管用**（45 项照样整屏，正是用户报的），限高得自己按 8 项把弹层窗口收回；② Qt 自带上下翻页箭头（`QComboBoxPrivateScroller`）每次弹出会重新露出来，得在 show 的下一拍再藏一次 |
| 浮层磨砂统一 | 下拉 / 菜单 / tooltip / 工具箱与账号面板 / 实例设置两个浮层都走 `Popups::paintSurface()` + `glassify()`（Win11 瞬态亚克力） | `Glass.cpp` / `WindowChrome.cpp` 一行没动（DSH 正在改失焦磨砂），浮层外壳在新文件 `ui/Popups.cpp` |
| ui_check_popups（新增模块，offscreen） | 37 条通过 / 0 失败 | 验收图 `grab()` 拍不到 DWM 合成那层，图里看到的是自绘着色玻璃 |
| ui_check / mw_check（offscreen，合入主页后） | ui_check 3238 条、mw_check 2783 条，全过 | ccache 的 `CCACHE_BASEDIR` 会把 `__FILE__` 改写成相对路径 —— 三个「扫源码」的断言靠 `__FILE__` 推仓库根，结果根算成了构建目录（`TL1 扫到了…0`）。改成 CMake 传绝对路径 `WTFML_REPO_ROOT` |
| 浮层外壳改成复用主页的 `GlassPopover` | 面（圆角 + 玻璃 + 顶上 1px 高光）从 `GlassPopover::paintSurface()` 抽出，窗口里卡片、下拉弹层、菜单、tooltip 共用；圆角 14 / 淡入 150ms 也从它取 | 下拉弹层与菜单是 Qt 自己的顶层弹出窗口，装不进窗口里 —— 共用的是**画法**，不是那个 QFrame；顶层那份仍自己挂 DWM 瞬态亚克力 |
| 设置页重排（顶部 4 页签、单栏 720、分组淡底、行 < 600 叠放、失焦即存） | ui_check 3246 条通过 / 0 失败（含 900×620 与 1280×800 每个页签无横向溢出、叠放、失焦即存、「已保存」淡出）；mw_check 2783/2783；`ui_check_window_chrome` 23、`ui_check_ui_refresh` 129、`ui_check_theme` 94；`wtfml.core*` 等 18 项与其余 ctest 套件全过 | `mw_check` 首跑 `T20` 服务器收藏失败后 `tree->setCurrentItem` 崩：测试取了 overlay 里最早那扇 `InstanceSettingsDialog`（上一扇还在等 deleteLater），改取最后一扇；另修两处拆窗时的悬空指针（标题栏 hero 联动 lambda 捕获 `this`、服务端版本树 `invalidate` 读已析构的 `QStackedLayout`） |
| 工具箱改成目录页 → 工具页（第六选项卡，去掉弹出框，高速下载并入） | ui_check 3246 条、ui_check_toolbox_layout 460 条（十个工具页在 900×620 / 1280×800 / 内容宽 560·700·836·1216 下无横向滚动范围、无被裁控件；附魔四框同高 36、内容宽 < 640 折两行）、toolbox-polish 55、armor-trim 45、ui-refresh 129、ui-agent 41、window-chrome 62（去掉 6 条高速下载窗断言）、mw_check 2783、tool-features 77、high-speed-download 340，全过 | 面包屑负边距在 Qt 里不是「向左偏」而是「用样式默认值」，页头改成两侧各多 8px 对齐内容；GutterScrollArea 右侧常留一条滚动条位，页头也要让出来，否则宽窗口下居中差 5px |
| 去选中竖条、去右侧小箭头、工具箱字阶收敛、设置页分段页签去外框、换页不再垫不透明底 | ui_check 3243/3243（新增：整窗磨砂上换页幕布空白处 alpha 保持 80、无不透明像素；设置页分段页签鼠标后无环、键盘后有环），theme、ui-refresh、install-layout、toolbox-polish、toolbox-layout、window-chrome、main-window（mw_check）、main-window-agent 全过；离屏验收图 18 张（6 页 + 下载树展开 + 实例设置 × 暗 / 青瓷） | 换页闪实心的根因：幕布先铺 `QPalette::Base` 再贴一张 `grab()` 的 QPixmap，而 `Glass::Backdrop` 往 QPixmap 里画时按不透明风景底画（DWM 层拍不进位图）；改成照进 QImage、底板用 Source 连 alpha 写回。分段页签那圈框是鼠标点页签后 Qt 把焦点从藏起来的那页挪过来（理由也是 TabFocusReason），自绘环只判 hasFocus；离屏下 DWM 不存在，换页关键帧前后对比拍不出差别，只能靠像素断言钉住 |
| 账号入口回主页右上（圆头像 + 名字 + 小状态胶囊，淡底无描边）、删导航轨账号格、去零实例英文副题 | ui_check 3260/3260（新增：胶囊在主页右栏、轨上无账号格、高 44、未登录写「登录」、1280×800 / 900×620 下整颗在窗里且不压拖动条不挤标题、四套预设下名字在花背景上 ≥ 4.5:1、弹层从胶囊下 8 弹出右对齐）；mw_check 2787/2787（新增：离线 Alex 胶囊写「离线」、切到 Carol 写「微软账号」、全删账号后写「登录」且弹层「未登录」）；ui-refresh 128、theme 109、window-chrome 62、main-window-agent、toolbox-polish、toolbox-layout、install-layout 全过；离屏样张 24 张（已登录 / 弹层开 / 未登录 / 未登录弹层开 × 暗 · 青瓷 · 海蓝 × 两档）+ 零实例 4 张 | 设计验收程序的 `--root` 必须是**不存在**的目录（存在就直接退 2）；海蓝 / 青瓷在亮天空上那层浅色淡底几乎看不出（深字压浅底，对比度本来就够），暗色主题上底才明显；退出登录后弹层仍列着留在列表里的账号（只有一个账号都没有时才是「未登录」+「登录」），这是现有弹层行为，没动 |
| 工具箱信标 / 彩色文本 / 旗帜三页重排为左右两栏（最小窗口不出纵向滚动条） | toolbox-layout 466 条（新增三页 900×620 无纵向滚动范围；窄宽检查附最小宽数字）、quick 套件 16/16、wtfml.ui、main-window 全过；离屏样张 12 张（三页 × 暗 · 青瓷 × 两档）| 彩色文本并排的最小宽约 690，翻成上下叠放的阈值设为 720；旗帜结果的步骤框在 6 层时仍会在框内滚动（框内限高，页面不滚）；光柱逐层文字改由清单色点表达，说明里只留汇总，复制仍拿整份 |
| 主页风景 ↔ 其他页磨砂：风景层约 250ms 淡出 / 淡入（导航轨不动），换页幕布在淡变期间每拍重拍底板 | window-chrome 92/0（新增：主页→设置中途 0<α<1 且单调变小、终值恰为 0；设置→主页单调变大、终值恰为 1；淡完撤掉「正在淡」窗口标记；动效关着换页当下直接 0 / 1）、ui_check 3260/3260、main-window 2787/2787、main-window-agent 36/0、ui-refresh 128、theme 109、install-layout 80、toolbox-polish 55、toolbox-layout 466；离屏样张 40 张（暗 / 翡翠 / 海蓝 / 跟随系统 × 900×620、1280×800 × 主页→出主页中途→设置→回主页中途→主页），中途帧平均色都落在两端之间 | 首轮 window-chrome 失败：该用例前面把主窗口隐藏再显示过，摆在屏外的窗口重显后 Windows 不送 WM_PAINT，Backdrop 按「还没上屏」直接跳终值（这是给启动 / 从托盘回来留的）；用例里先画一帧再量。亚克力 / 云母真机上的中途帧（风景半透盖在 DWM 材质上）离屏拍不到 |

2026-11-13｜打磨 B/C/D：实例设置页眉去掉重复小标题、一级页标题统一落点（设置/工具箱窄栏改贴左）、主按钮左右内边距 20 且最小宽 88｜相关套件 ui/ui-refresh/theme/toolbox-layout/install-layout/toolbox-polish/main-window 全过，src 零告警｜智能体页无页标题，未纳入对齐
2026-11-13｜整页开合（账号与外观、实例设置等）并入换页过渡：覆盖层铺底带上正在淡的主页风景、开页 / 返回都走 pageAppear；导航轨从整页切走不再硬切；整页上弹提示时风景不回来、不透出主页，半路的幕布先收到终点｜真机 1280×800 录帧：修前开页一帧内硬切成磨砂、弹「登录失败」时主页整块透上来，修后开页 / 返回约 250ms 渐变 + 内容淡入上抬，与导航轨一致；window-chrome 100/0（新增 6b 整页过渡段）、ui、ui-refresh、main-window、core-accounts 全过，src 零告警｜首轮 6b 用 255 比提示底的不透明度失败：用例里背板是亚克力 / 云母档，底本来就半透，改为和同一页没弹提示时比
2026-11-13｜账号与外观页「正版 / 离线」改成页签、只露所选那种入口；没配应用 ID 时正版页签事先摆说明、开页落在「离线」；AuthManager 两句报错改成玩家话｜核实点主页「登录」只进账号页、不拉起微软登录（报错来自页内「登录新账号…」）；ui（含新页签断言）、main-window、core-accounts 全过；离屏样张暗 / 翡翠 × 1280×800 / 900×620 × 两页签 8 张 + 总览｜1280 三栏下左栏只有约 160px，说明折成四行；左栏宽和离线名字框宽同一处，归步骤 95 一起定
2026-11-13｜短值输入框按内容定宽（离线账号名、实例名、服务器地址、版本号、模型 ID、数字框等）；新增 wtfml.input-widths 扫 116 页 252 个输入框，1280×800 与 900×620 各一遍｜input-widths 345/0、ui、ui-refresh、install-layout、toolbox-polish、toolbox-layout、theme、lifecycle、popups、ui-agent、main-window-agent、main-window、test-modules、ci-partitions 全过；layout / doc-links PASS｜修前基线 89 条失败里最宽的是实例名 986 px、新建服务端名称 972 px、工具箱服务器地址 698 px；PresetManagePage 与表格单元格内的编辑器不在扫描范围
2026-11-13｜新安装默认材质改风景底（出厂：风景底；≤ 2 线程、旧版关过「磨砂效果」仍纯色；`WTFML_BACKDROP` 解析失败也落风景底），三个主题显示名改暮色雪山 / 冰川碧湖 / 落日海崖（内部 id 与「配色」下拉顺序不动，老设置照常读回）｜theme 109/109（新增：出厂材质 = 风景底、三档显示名与 id 顺序两条）、ui_check 3269/3269、ui-refresh 0 failure、window-chrome 30/0、mw_check 2789/2789、check-doc-links 与 check-repo-layout PASS；离屏样张 64 张（干净配置 20：默认 + 三预设 × 主页 / 管理 / 设置两页 / 下载源；设置页 44，含 900×620 与 1280×800 两档的「配色」弹层）+ 真机 exe（空 acceptance-profile）主页 1 张｜「配色」下拉控件宽 220、最长预设名 56 px，四字名不截断；离屏拍不到 DWM 亚克力层，材质默认值靠 `Glass::factoryMode()` 断言与全新配置下设置页「材质」停在风景底来验
2026-11-13｜步骤 94b 账号页版式收尾：左栏放宽到 372、空账号列表不占位、未登录副题只说一次；整页开页前冲刷排队布局，淡入首帧即最终版面，window-chrome 加首次 / 再次打开几何漂移 ≤1px 判据｜core-accounts、ui、ui-refresh、input-widths、window-chrome、main-window 全过；离屏复现首次打开漂移 237 px、再次打开 25 px，修后均 0 px｜main-window 经 ctest 偶发 240 s 超时（机器负载，直接跑 110 s 全过，重跑 143 s / 167 s 通过）
2026-11-13｜下拉弹层四角露黑 + 禁用下拉外圈灰边（真机走查 #99）：根因是 `QComboBoxPrivateContainer` 只有 Qt::Popup、没有 FramelessWindowHint，Windows 上 Qt 就不给 WS_EX_LAYERED（逐像素 alpha），四角没人画的像素是黑的；禁用态那圈边来自旧白框时代的 `QComboBox:disabled { border-color: palette(mid) }`，带伪类压过后面那条 3px 透明边｜真机四档材质（风景底 / 纯色 / 亚克力 / 云母）弹层四角内侧 2px 与紧邻背景最大通道差 89 → 1（判据 ≤ 8）；禁用下拉外圈亮度 74 → 45（= 填充色，判据色差 ≤ 12）。popups 44/0（新增三条：弹层在 Show 前挂半透明、弹层无边框、禁用下拉外圈同色）、popups-scale、ui 3272/0、theme 111/0、ui-refresh 128/0、window-chrome 100/0｜`glassify()` 里的 DWM 那一层改成有 HWND 才贴：在 Polish 阶段调 `winId()` 会让弹层提前造出原生子窗口，window-chrome 的「没有原生子窗口」当场红（首轮 88 个）；取舍：亚克力 / 云母下弹层变成真半透明（四角才对），DWM 那层瞬态亚克力仍照样贴（`DWMWA_SYSTEMBACKDROP_TYPE=3`），但分层窗口拿不到系统背板（同 `WindowChrome.hpp` 那条），弹层里看到的是「玻璃压在被它盖住的窗口上」，比修前亮 14 级左右。
2026-11-13｜步骤 100 账号页中宽版式：页宽 <860 时不再整列堆叠，改两栏（左栏账号 + 皮肤 + 披风 372，右栏立绘放大到 288×432），<640 才堆叠；window-chrome 6c 改 902×801 并加「皮肤 / 披风落在窗口内、页面不用滚、右边留白 ≤64」判据｜902×801 下披风组底 461（未登录）/ 587（两个离线账号）≤ 窗高 801，页面滚动上限 0，右边留白 30；1280×800 与 r94b 像素比对仅立绘姿态帧不同；首开 / 再开漂移 0 px；ui、ui-refresh、input-widths、window-chrome、main-window 全过｜ui-refresh 原「720 宽必堆叠」断言改为 720 两栏 + 600 堆叠；main-window 经 ctest 首轮两条 T2（启动恢复上次实例）偶发失败，直接跑与重跑均过
2026-11-13｜步骤 101：智能体设置页改用设置页同款分组行（开关、「高级」折叠、绘制的眼睛图标、隐私说明随模式切换、删除单独成组），未配置时只留一句说明加「配置 API」，首页金句按实测背景保 3:1 对比并加淡光晕｜ui、ui-agent、input-widths、main-window-agent、ui-daily-quote、theme、core-agent 通过，0 告警｜旧隐私文案写「不读取任何文件」，与 D11 标准模式会自动读脱敏日志和崩溃报告不符，已按 AGENT.md 的 D11 外发边界改正
2026-11-13｜步骤 102 界面小毛病一批（新建服务端页、设置页、工具箱）：新建服务端页 1280×800 的「服务端」下大段空白是截图夹具没喂八档（`NewServerPage::setFlavors` 未调用），产品开页时每次都喂，夹具已补，review_shots 新增 `new-server` 一页；该页卡片没有底色却留 18 px 左右内边距，名称与各行左缘差 18 px，改为卡片左右不留边；「创建」下沿在下载页内嵌时与安装页同为 39 px，已不在；全局 `QSlider:horizontal` 补 min-height 20 px，圆钮不再被裁平；设置页分组行间去掉 2 px 缝，改缩进 14 px 的一像素底色差；最大内存说明缩为一句；坐标换算页「坐标」标签按首行控件高度垂直居中；工具箱柔和面板底边内边距 14→20 px｜wtfml.ui、ui-refresh、input-widths、toolbox-layout、toolbox-polish、theme、install-layout、main-window 通过；截图在 `.tongxi/shots/r102`｜main-window 里两条断言钉了「最小内存由启动器定（… MB）」，随文案改成「由启动器设为 … MB」
2026-11-13｜步骤 106：智能体页输入岛上方细线去掉（来源是 GlassPopover::paintSurface 顶边 glassEdge 高光，输入岛改为只铺玻璃色）；会话就地改名（顶行标题点一下 / 列表双击 / 菜单重命名同一编辑，回车或失焦确认、Esc 与空串取消，不弹窗）；点「+」后输入框拿焦点；实例胶囊一建出来就按两颗字给宽，不再裁成「实 无」｜wtfml.ui-agent、wtfml.ui、wtfml.main-window-agent 通过，0 告警；新增各页无默认边框 QFrame 的扫描检查｜实例设置概览页行底还有一条压淡的 1px 分隔（UI 7b 有意设计，和设置页分组行分隔同类），未动
2026-11-13｜步骤 105 设置页「展开」跳动与折叠统一、新建服务端页收尾：跳动成因是动画每帧加高 body 后滚动区内容窗口晚一个事件轮才撑高，这一轮表单按旧高度排版、标题行被压上去 body 那么高，下一轮排回，两轮之间画了一次（修前展开时标题行每帧 y 在 672..714 间来回），修法是每帧当场排完版面（`SettingsParts::FoldMotion`，ExpandSection 与世界设置存档文件框、主题细分颜色、实例设置高级选项共用）；任务中心收起是横向面板、本来就走 `Anim::layoutTransition`，不并入；新建服务端页端类别行内补左边距、空目录行不占位（名称框到「服务端」标题 50→26 px）、安装页加载器卡片去掉 18 px 空内边距；「创建」钮与「安装」钮中心 x 实测相同（1280 下 743、900 下 481）｜ui_check_fold_motion（68 项，含逐帧标题行 y 与真绘制 y）、ui_check、ui-refresh、input-widths、install-layout、theme、ui-agent、mw_check 通过｜修前同一测试 11 项失败，主题细分颜色与实例设置高级选项也会跳
2026-11-13｜步骤 103 两处：`Theme::save()` 没有基线那一支不再整组删 `Theme/`（只清主题三个主键 + Roles / Parts / Accents 三组，`Theme/` 组空了才收），Glass 的材质 / 着色 / 模糊（`Theme/Backdrop`、`Theme/BackdropTint`、`Theme/BackdropBlur`）不再被抹回出厂；焦点环判据收成一条「最后一次输入是不是键盘」，输入类控件不再看 `QFocusEvent::reason()`（换页交接与真按 Tab 报同一个理由）｜theme 124/0（新增：无基线 save 不动 Glass 三项、主题自己的键照旧重写、旧主题项照旧清掉；鼠标点导航换页后新页第一个控件不挂键盘焦点档且环带没环、只凭 TabFocusReason 点不亮、真按 Tab 后出环、键盘到达的输入框画得出环、真窗口五颗导航点一遍新页无控件带环且焦点确实交接过去）、ui、ui-refresh、window-chrome、main-window、main-window-agent、popups、popups-scale、lifecycle、install-layout、test-modules 全过；WTFMinecraftLauncher 目标零告警｜真鼠标点导航时实例页「当前文件夹」/ 下载页刷新钮 / 智能体页「+」本来就不带环（`MouseButtonPress` 那一下已把「键盘在用」复位），真机复现不出来；能复现的是「只凭 FocusIn 理由点亮」这条（输入框那半条），判据在那一处收口。离屏 / 自动截图那条路若用 `click()` 程序化翻页，上一次键盘操作留下的那一档仍会点亮新页第一个控件 —— 那条没改，要改得先定「程序化翻页算不算用户操作」。
2026-11-13｜步骤 107 自造弹层统一无边框半透明（第三轮反馈第 4 条：智能体页实例下拉圆角面外套直角黑框）：根因是 `PopMenu` 只有 `Qt::Popup` + 半透明、没有无边框，Windows 不建分层窗口；建窗收成 `Popups::preparePopup()`（无边框 + 半透明 + 有 HWND 时挂瞬态亚克力，`glassify()` 并入），PopMenu、tooltip、下拉弹层容器、QMenu、补全列表（新接手）、底栏面板、文件夹 / 分组齿轮菜单、实例设置浮层、任务中心浮层态、实例页文件夹浮层都走它；底栏面板、任务中心浮层态、文件夹浮层从不透明面板色 / 卡片色 / 方角改成 `paintSurface()` 磨砂面；版本列表行尾按钮提示从系统 `QToolTip` 改走自绘；删掉 `Theme.cpp` 里与 MenuGlass 重复的菜单 Polish｜popups、popups-scale、ui-agent、ui、main-window-agent、theme、window-chrome、test-modules 全过，quick 16/16，0 告警；新增 `PopupWindowGuard`（ui_check 每块顶层浮层上屏即验）与 popups ⑦、ui-agent 实例下拉两条显式断言；样张 `ui_check_review_shots --popups`，三主题 × 1280/900 共 48 组（含补全列表）｜守卫首跑就抓到 QMenu 漏网：Qt6 的 `QMenu::popup()` 在 Polish 前已建平台窗口，按「HWND 在不在」判会跳过无边框，改按「是否已显示」判；任务中心浮层态现无调用方（两处都是嵌入态）；离屏样张拍不到分层窗口与 DWM，黑框本身只能靠守卫和真机看
2026-11-13｜步骤 107 后续：实例页文件夹浮层列表的选中 / 悬停改成内缩圆角块（只这张列表换代理 `FolderRowDelegate`，`styleSidebarList()` 共用部分不动，下载页分类列表不受影响；悬停按行控件 `underMouse()` 认）；列表高度按行数定、最多 5 行再多滚动，去掉最小三行高与吃剩余高度的伸缩，浮层跟着内容收；「添加文件夹…」由描边按钮改成浮层动作行（objectName / 文字不变）。样张夹具里补全列表的临时输入框挪到「运行时」小标题那行空档。`MwFolderSwitchingChecks` 的 P2 行高 / 齿轮贴行尾两条原先量的是从没打开过的浮层里未排版的行（改前即失败），改为先点胶囊打开再量。wtfml.ui / ui-refresh / install-layout / popups / main-window / theme / test-modules 全过，零告警；r107 六组样张重拍。
2026-11-13｜步骤 108 r104 真机自审打回小改：发送钮禁用态在冰川碧湖下看不见（圆钮自己的样式表盖掉了主按钮控件级样式，禁用落到近白全局底、白箭头淡成近白）——圆钮禁用改中性按下淡底 + 禁用字色箭头，三套配色都看得出是颗按钮且是灰的；会话自动标题超长改 23 字 +「…」、不劈英文单词；发送失败只在消息行出一次（turn 结束不再另弹居中提示条，消息无 id 时兜底）；API 设置「生成」组四个数字框按 8 位同宽（`InputSizing::shortValue` 数字框传字符数即钉宽，输入宽度检查认登记值）；认证方式「不认证」时 API Key 一行提示「用不到 API Key，留空即可」；判断项：右键非当前会话后选中放回当前会话、空会话切走即丢、⋯ 菜单加密说明与行字左缘对齐、面包屑「返回 / 标题」两侧间距对称 8；次级按钮内边距没动（只加中性档破坏「换 kind 几何不变」，全档加宽撑破工具箱窄宽重排）。样张 `.tongxi/shots/r108/`（`ui_check_review_shots --agent-polish`）｜ui-agent、main-window-agent、ui、theme、popups、popups-scale、main-window、input-widths、core-agent、window-chrome、toolbox-polish、toolbox-layout、ui-refresh、ui-daily-quote、test-modules 全过，0 告警｜右键 / 悬停没用真鼠标走过；离屏拍不到真机字体渲染。

2026-11-14｜步骤 109：验收模式补隔离智能体数据目录（`--acceptance-profile` 除 settings / game 外再建 `<目录>/agent`、设 `wtfml.testAgentDataDir`，`startup-<pid>.json` 多记一条 `agentDataDir`）；空「新对话」切走没丢的根因是判断标题写成 `QLatin1String("新对话")`（UTF-8 字节按 Latin-1 解，跟盘上读回的标题永不相等），「+」复用空会话那条判断同一个病，两处一起改走新加的 `AgentSessionTitle::isDefault()`｜core-agent、ui-agent、main-window-agent、test-modules 全过（mw_check_agent 59/59，其中新增 23 条：空会话切走从盘上和列表里没了、改过名 / 有消息的不丢、「+」复用现成空会话）；`tools/dev-run.ps1 -AcceptanceProfile -CloseAfterSeconds 10` 起停一趟，`<临时目录>/agent` 建出 sessions/artifacts/backups/logs/mcp/.recovery，`startup-<pid>.json` 的 `agentDataDir` 指到沙盒，真实 `%LOCALAPPDATA%\WTFML\WTFML\WTFML\agent` 与它下面 `sessions` 的修改时间未变｜真实那个 agent 目录下没有会话文件（只有空的 `.recovery`），主脑提到的 3 条会话不在本机这一份里；API Key 仍写 Windows 凭据管理器，不在验收隔离内
2026-11-14｜步骤 110 生成中「停止」钮没圆底（主脑冰川碧湖真机复看：钮处像素与输入岛底同为 239,245,247，只剩 10px 深色空心小框）：根因是 `markIconButton` 那条全局规则把图标钮底刷透明，圆钮自己的样式表只补了禁用底；`markRoundButton` 给中性圆钮补常态 / 悬停 / 按下三档底（fillPress 即字色 9% 透明度，悬停 ×1.7、按下 ×2.4，深浅主题同一套取法；常态与禁用发送钮同底），停止图标改实心 10px 圆角方块（字色），发送钮不动（r108 / r110 三配色放大样张逐像素一致）｜ui-agent（新增：生成中停止钮圆内 / 钮外取色必须不同，退回旧代码时此条失败）、main-window-agent、ui、theme、popups、test-modules 全过，0 告警；样张 `.tongxi/shots/r110/`（`ui_check_review_shots --agent-polish` 新增 streaming 与停止钮常态 / 悬停 / 按下放大）｜离屏悬停要喂 HoverEnter + MouseMove 才生效，只挂 WA_UnderMouse 不够；真机鼠标悬停没走过。
2026-11-14｜步骤 110 补：发送钮（Primary 圆钮）可用时悬停 / 按下各一档：圆钮控件级样式表盖掉了 `markButton(Primary)` 挂的悬停 / 按下，把全局主按钮那两档取色抽成 `Theme::primaryHoverFill()` / `primaryPressedFill()`（预设色走 primaryHover / primaryPressed，自定主题色按亮暗 lighter / darker），`kindButtonStyleSheet` 与圆钮共用；常态底和同色边仍走应用级规则不碰｜常态 / 禁用放大样张与 r108 三配色逐像素一致；ui-agent 新增「发送钮悬停色 ≠ 常态色」（退回上一提交时此条失败）；ui-agent、main-window-agent、ui、theme、popups、test-modules 全过，0 告警；样张 `.tongxi/shots/r110/` 新增 send-hover-zoom / send-pressed-zoom｜真机鼠标悬停没走过。
2026-11-14｜步骤 113：0.6.0 发布前全量回归 + 静态单文件发布版（main 81cb1f1）：check-test-modules / check-doc-links / check-repo-layout 全 PASS，`tools/test.ps1 -Suite full -TestJobs 1` 48/48 个测试程序全过（断言级 PASS 13616 条、FAIL 0 条，CTest 用时 563 秒），本次没有偶发；静态版 `--clean-first` 全量 336 步 224 秒、增量 99 步 81 秒，src/ ui/ 0 告警，`tools/prepare-release-copy.ps1` 原件 79,961,604 B → 去符号副本 50,029,149 B（SHA-256 2ABD38C0…5959FF5F），导入 37 个 DLL 全是系统库，空 PATH（只 system32+Windows）下起副本两次窗口都成立、closeAfterMs=8000 到点正常退出、日志 0 error / 0 warning｜副本路径 build/release-copy-20261114-044123-210；验收沙盒 build/acceptance-0.6.0-release｜编译告警 0 条；`refresh-test-graph` 阶段仍有一条既有的 Qt GuiPrivate 配置期警告，不属编译告警
2026-11-14｜步骤 128 小改 B：五笔卡界面线程的活挪后台（版本清单回来时的实例扫盘走 QtConcurrent + 代数/取消/析构守卫、安装页预设弹框改走 CatalogLoader 异步快照、截图缩略图后台解码并按路径+mtime 缓存、Glass::enabled 四档判据缓存、主题背景图按路径+mtime 缓存解码）｜Release 产品 exe + --acceptance-profile 夹具（20/200 实例、40 预设、24 张 1920×1080 截图、4K 背景图）量到界面线程阻塞：实例刷新 5 / 31–34 ms → 0 ms（收尾 3 / 17 ms 排到下一轮）、预设弹框 25–26 → 0 ms（后台 20–21 ms）、24 张缩略图 274–280 → 0 ms（后台 40–45 ms）、enabled()×2000 70–78 → 0 ms、同图解码×5 164–210 → 34–38 ms；verify_instances 的 K128 两段与 ui_check_theme 新增四项、check-test-modules PASS｜主题背景图那四笔原来各解一遍（同一张图 5 次 164–210 ms），Glass 那 64 ms 的栈来自每次重绘都读注册表 + SystemParametersInfo；截图缩略图原有实现在「头里写得荒唐」的图上仍会整张解码，顺手改成直接跳过
2026-11-14｜步骤 129：`tools/perf-startup.ps1` 不再换用户注册表，改每次用 `--acceptance-profile <报告目录>/profile` 起 exe（设置 / 游戏夹具 / 智能体数据都在这一份里，跑完整个删掉；脚本里的 reg export / delete / import 与 restore.ps1 全删），探针加首帧守卫（Release 探针，阈值 50 ms，`waitMs` 不算首帧，允许名单 `tools/perf-firstframe-allowlist.txt` 7 条、全部来自加载盘点草案，只许删不许加）；顺手修预设弹框探针步骤（128 改成后台快照后，原来的 50 / 400 ms 定时器早于弹框上屏，覆盖层留着把账号弹框挡掉）｜20 实例 + 60 模组夹具实跑一趟（`build/perf-firstframe-final7`）：65 个表面，7 个超过 50 ms（nav:toolbox 160.8、instance:open-settings 252.3、instance:page:mod 72、instance:page:mod-second 66.2、instance:close 168.5、instance:open-settings-again 235.7、instance:close-again 108.8）都在名单里，其余表面最大 40.4 ms，守卫通过；同机 97% 负载下重跑一次，shader / config / save / screenshots-second / account:open 涨到 50–70 ms 判失败，守卫按负载会红、要在空闲机器上跑；`grep HKCU\Software\WTFML tools/perf-startup.ps1` 无结果；脚本语法解析与 check-test-modules PASS｜预设弹框现在首帧 31.4 ms（后台快照到位后上屏）；account:open 37 ms 恢复可测
2026-11-14｜步骤 138（130a）：实例设置按页懒建（堆叠页每格先占空位、只建概览与「备份与操作」，其余页第一次切过去才建；导航/勾选表/文件目录表都不靠"先把页建出来"；灌值跟着页走，服务器列表、迁移计划、诊断正文这些先存后摆）+ 收页不再换父容器（`OverlayHost::releaseContent()` 对声明了 `wtfmlOverlayDisposesOnClose` 的页只 hide，删除仍由主人 `pageClosed()` 里 `deleteLater()`）+ 「日志/截图/Replay/崩溃/结构」那几页列表开 `setUniformItemSizes(true)`｜探针构建（Release + WTFML_PERF_PROBE，4 实例夹具、首份 60 模组）改前/改后同一夹具背靠背各一趟：`instance:open-settings` 212.1 → 88.9 ms、`-again` 202.4 → 79.5、`instance:close` 131.4 → 10.7、`close-again` 92.1 → 9.3、`page:launch` 16.1 → 26.1（现在含建页）、`page:logs` 15.1 → 14.4、`page:mod-second` 47.5 → 47.5；允许名单删掉 `instance:close` / `instance:close-again` / `instance:page:mod-second` 三条（只删没加）；ctest `wtfml.lifecycle` / `wtfml.input-widths` / `wtfml.fold-motion` / `wtfml.instance-upgrade` 全过，`wtfml.ui` 只剩一条**改前就在红**的断言（HEAD 上先 stash 掉本步骤改动复跑确认：U0h「灰着的那一行配了一句为什么」的 tooltip 为空）；check-doc-links / check-repo-layout PASS｜打开那一下仍有 89 ms，其中 ctor 10 + 覆盖层挂载 42–49（换父容器 + 首帧）+ 控制器接线；`instance:page:mod` 56 ms 属 139（文件页模型/代理）没动；探针两趟都在 `install:*` 被 100 s 硬收尾截断（机器上另有成员在编译，负载 60%），正式判定要空闲时重跑

2026-11-15｜UI 问题 B（#4 #12 #15 #19 #23 五条）：内存自动档的圆圈落到虚条头上（`JavaSettingsController` 把条设到自动值，`MemorySlider` 自动档按虚条头画把手）；没焦点的数字框 / 下拉框 / 滑条把滚轮转给外层滚动区（新增 `ui/WheelForward.hpp`，`WheelGuard` 与 `WheelSafeComboBox` 共用）；内层换页时收掉外层还在跑的那块幕布（`Animations.cpp`，首次进设置切标签不再闪上一页）；坐标换算补回「粘贴命令」按钮（bfeca25 删掉的那条路，粘上 F3+C 那一行即认即换算，结果仍可一键复制成 `/tp`）；下拉弹层宽度按最长一项撑开（`Popups.cpp`，任务中心「全部任务」不再切字）｜ui_check 3173/3173、ui_check_popups 46 PASS 0 FAIL（新增「弹层宽度 ≥ 最宽一项 + 12px」，量到 60 → 98）、mw_check 2836/2836、mw_check_tool_features 全 PASS（新增粘贴 / 复制两条）、check-doc-links / check-repo-layout PASS；样张 `.tongxi/shots/ui-issues/b-*.png`｜#12 / #15 是过程性画面，截图只能给页面参考（#4 那张是手动档，自动档由「两种 value 画出来必须一模一样」的断言守着）；没起真 exe，出图走离屏走查工具 `ui_check_review_shots`，未碰 HKCU\Software\WTFML
2026-11-15｜UI 问题 A 六条删改（#3 左上角固定商标 WTFML、删「主页标题」与它的读写；#11 启动页「窗口大小」加「恢复默认」854×480；#14 删「版本名格式」四个开关、显示名按出厂那一档固定；#18 纹饰搭配结果区不再列材料来源；#21 删背景图「图片」右边的 i；#22「活动中心」改名「任务中心」）｜quick 16/16、window 3/3（含 main-window 111 s）、core 15/15、ci-ui 22/23（唯一失败 wtfml.ui-daily-quote 的 HG-UI5 在 909d6ea 上复跑同样失败，44 过 1 败，非本轮引入）；样张 `.tongxi/shots/ui-issues/a-3-*.png`、`a-11-*.png`、`a-21-*.png`、`a-22-*.png`（`tools/acceptance_desktop.ps1 -PageShots`，隔离 profile）｜「材料来源」按「结果区那句『这枚…来自…；复制用…』」理解删除（`Plan::source` 留着、界面不画），材料账与其余提示保留；#18 没有现成截图入口，未出图

2026-11-16｜模组页进入时静默检查更新、失败记入任务中心、操作栏单列及窄窗图标提示｜快速套件 16/16，最终主窗口、完整界面、模组专项 3/3 通过；文档引用及仓库布局通过｜受限环境首轮凭据与本机接口失败，正常权限复测通过。

2026-11-17｜原生 Windows 模组列表拖拽空白复现与修复｜52 个临时文件实际拖拽，修复前出现空白，限制鼠标事件拦截后行内容持续可见、选择与滚动位置保留；按住已选行重绘回归修复前失败、修复后模组专项通过｜证据 build/tmp-WTFML-drag-20261117-01 与 -02，测试 build/test-runs/20261117-080645-91841e41。
2026-11-17｜更新标记压住文件名修复｜使用画笔实际字体度量与 drawText 返回边界定位，150% 缩放模组专项及长文件名像素不覆盖检查通过，截图 build/tmp-WTFML-update-marker-20261117-01/update-marker.png｜独立构造 QFontMetrics 与实际画笔字体解析结果不一致。
2026-11-17｜更新检查统一汇总提示、历史文案规范化及深色操作栏对比度｜两项无法确认资源仅生成一条不完整报告，重复结果不新增通知；主窗口、资源、主题、模组及任务详情专项通过，历史首项错误保留，深色删除文字对比度与禁用状态区分通过｜资源测试一条旧文案断言同步更新；截图 build/tmp-WTFML-dark-actions-20261117-02/mods-dark.png。

2026-11-18｜issue #21：删除文件关联入口与首次启动询问；启动时只清旧版本程序注册的那几条关联（ProgID / 默认值 / OpenWithProgids），别人的关联与用户默认值不动，重复跑无副作用；拖入文件后选实例沿用既有流程｜mw_check 2881/2881（FA5 清理自检、T30.12 两个实例选中哪一个就装进哪一个、T30.15 原理图拖入打开预览）、ui_check 3187/3187、`mw_check assoc-live` PASS、产品 `--assoc-self-test` PASS、隔离 profile 起真 exe 验证启动清理后 `.nbt` 默认值清掉、`.zip` 的 7-Zip 默认值与候选保留；check-doc-links / check-repo-layout / check-surface-registry / check-test-modules PASS；样张 `.tongxi/shots/issues/21/settings-launch-dark.png`｜`FileAssociations::runSelfTest` 覆盖别人的 `.zip` 默认值保留与第二次清理返回 0；清理测试子键写在 `HKCU\Software\WTFMLSelfTestClasses`，不碰真实 `HKCU\Software\Classes`；顺手修正 bcfb57fc 后过时的两条界面断言（存档/原理图行尾删除、世界设置页按钮分排与配色）。

2026-11-19｜智能体 Stage 2B（维护工作流 + 启动器工具）交付待人工验收｜`verify_agent` 535/535、`ui_check_agent` 64/64、`mw_check_agent` 70/70；check-test-modules / check-repo-layout / check-doc-links PASS；G2B 未做｜`instance.integrity` 有 8 秒预算，大实例上只回部分结果；启动器自己的 zip 备份只列出不恢复。
2026-11-19｜智能体 Stage 2A（stdio MCP）交付待人工验收｜`verify_agent` 641/641（含用 `--mcp-fake-server` 起的真子进程用例）、`ui_check_agent` 72/72、`mw_check_agent` 74/74；check-doc-links / check-repo-layout / check-test-modules PASS；G2A 未做｜单次调用超时会终止整个服务器进程（随后要手动重连+重新确认）；环境变量只透传父进程同名变量，不存秘密值。
2026-11-19｜智能体 Stage 3（联网 + 固定诊断命令）交付待人工验收｜`verify_agent` 749/749、`ui_check_agent` 75/75、`mw_check_agent` 76/76；G3 真网/代理/证书项未做｜搜索只支持 SearXNG；诊断命令只在 PATH 上找可执行文件；`command.run` 未开放。
2026-11-19｜智能体 Stage 4 收口：回归、性能基线、发布检查、文档｜core 15/15、window 3/3、network 6/6、ci-ui 23/23；`verify_agent` 767、`ui_check_agent` 77、`mw_check_agent` 76；`check-agent-release.ps1` PASS；智能体页 2000 条消息重摆 3820 ms、会话 2000 条加密往返 91 ms｜首轮 core 红的 `core-resources` 是工作区里 `known-sets.json` 被检出成 CRLF（仓库为 LF），恢复后通过；视觉套件未跑。

2026-11-21｜启动、任务中心、实例列表和资源选择器修复｜`core`、`activity-selection`、`instance-upgrade`、`ui`、`ui-refresh`、`launch-card`、`main-window` 通过；主页跨文件夹切换与游玩时长断言通过；选择器深浅色样张在 `build/tmp-WTFML-issues-picker-shots-f79e`｜`instance-upgrade` 单独复跑通过，首轮与 `main-window` 并行时出现过一次临时目录相关失败。

2026-11-22｜版本列表、依赖选择、离线名称、搜索排序、自动内存、Forge 原版补全和卷根目录保护｜核心回归 5/5，资源搜索和依赖下载专项通过，`verify_install vm-batch` 验证 Forge 下载前修复原版 JAR 与 JSON，并核对卷根目录映射｜Forge 回归使用本地文件模拟，在启动外部安装器之前取消。
2026-11-22｜修复外观请求、加载器换源、资源筛选与下载日志｜启动器构建成功，核心回归 5/5，筛选、资源来源、资源详情和下载重试专项通过｜DNS 换源用模拟回复验证，正版账号与真实上游待复测。
2026-11-22｜设置页清除缓存与首次使用测试｜启动器构建、双窗口档案隔离、缓存确认与数据保留、智能体凭据和窗口框架检查通过｜主窗口套件的披风刷新期间可应用断言失败，新增缓存断言通过。
2026-11-22｜任务中心下载字节与步骤进度、长报告预览、版本检查排队与 CurseForge 无首字节重试｜启动器构建，`core-downloads`、`core-activity`、`core-resources`、`ui-refresh` 通过｜重试使用模拟回复验证，RLCraft 实际线路待复测。
2026-11-22｜任务小窗定位整页任务、整合包下载失败原地续装与跨重启恢复意图｜启动器构建，`core-resources` 和 `ui-refresh` 通过，模拟下载失败后补齐原实例并完成解压校验｜最新 RLCraft 日志已经完成导入，后续启动停在旧模组下载依赖的 Java 证书校验。
2026-11-22｜实例启动设置增加本机 Java 选单｜启动器构建，`core-java`、`ui-refresh`、`input-widths` 通过｜同为 Java 8 的两份运行时分别列出，载入清单时保留跟随全局，选中后才保存实例覆盖。
2026-11-22｜实例 Java 选单合并到原路径输入框｜启动器构建，`ui-refresh` 和 `input-widths` 通过｜检测结果到达时保留框内路径。使用日志里的 Java 8u51 直接请求同一依赖可复现证书校验错误。
2026-11-22｜修复智能体读不到崩溃报告/游戏日志（查的是数据根，实际在实例目录）｜`logs.tail` 与 `crash.list` 改为实例目录优先、数据根兜底、同名去重；`diagnostics.startup` 的 crashDir 与 `diagnostics.crash` 的日志来源同规则；新增 `AgentInstancePathTests`（16 条）与 mw_check 真窗口用例（7 条）；`verify_agent` 783/783、`mw_check_agent` 83/83｜路径判据收进 `AgentInstancePaths`，以后改 `--gameDir` 规则只改这一处。

2026-11-23｜客户端实例列表按有无自定义名称显示一行或两行｜Windows x64 构建和隔离启动通过，`core-instances` 1864 项和目录切换专项通过｜未命名实例可悬停查看累计游玩时长。
2026-11-23｜客户端实例封面支持本地游戏物品与自动整合包封面，左侧版本文字去除重复加载器信息｜Windows x64 构建和隔离启动通过，`core-instances`、`core-resources`、`ui-refresh` 通过｜旧版书和红石粉使用旧贴图名，默认包封面与手动图标分别保存。
2026-11-23｜统一本地数据路径到 `%LOCALAPPDATA%\WTFML` 一层（智能体 `agent/`、断点续传 `cache/`），不再出现三层 WTFML｜新增 `AppPaths::localDataRoot()` 作为唯一出处，`AgentPaths::dataDir()` 与 `DownloadCache::root()` 改走它；启动时一次性迁移旧的三层目录；新增 `AgentPathLayoutTests` 22 条；`verify_agent` 806/806｜旧目录只在搬空后 rmdir，新位置已有内容时不动旧的；测试隔离（`wtfml.testAgentDataDir`）下不迁移。
2026-11-23｜修复游戏设置预设编辑器右栏文字重影｜修复前新增断言复现，修复后 `install-layout`、`design-defaults`、Windows x64 构建与隔离启动通过｜透明输入控件下方的表格代理曾重复绘制原始值。
2026-11-23｜预设详情左栏直接显示编辑标签｜`install-layout`、`preset-install`、Windows x64 构建与隔离启动通过｜编辑标签共用一份文档，取消离开时恢复原标签。
2026-11-23｜预设详情与实例设置统一页头和左右栏布局｜`install-layout`、`lifecycle`、`preset-install`、Windows x64 构建与隔离启动通过｜返回预设列表时恢复文件夹路径和模式切换。

2026-11-24｜服务端列表增加筛选和搜索，预设列表改为左分类右搜索｜`install-layout`、`main-window` 3182 项、Windows x64 构建与隔离启动通过｜运行中筛选随服务端起停更新，最小窗口下仅折行左侧预设分类。
2026-11-24｜服务端与预设采用实例列表的彩色方块封面和类型列｜`install-layout`、`main-window`、`preset-install`、Windows x64 构建与隔离启动通过｜颜色按标识稳定分配，服务端类型列可显示加载器版本或构建号，预设类型列显示类别。
2026-11-24｜服务端左栏按管理对象分组并接入启动参数、世界选择、插件管理和维护操作｜`main-window` 3192/3192、服务端界面 94/94、`core-servers` 796/796、`core-instances` 1869/1869，Windows x64 构建与隔离启动通过｜独立维度用整服迁移包备份，导入防覆盖，升级使用同类型副本。
2026-11-24｜英文界面截断修正：折叠行、设置导航、服务端表单名列、工具箱卡片、智能体实例胶囊、升级页与下载页搜索框｜`ui_check_modules` 全部 24 项通过，`check-i18n` 无新增，中英文各 28 张站点图重拍｜中文界面宽度保持原值（按实测取宽、原值作下限）；设置页搜索框「Search settings…」在 900 宽窗口放不下，已列交 Neon。
2026-11-24｜补齐服务端概览、扩宽 MOTD、开放其他属性并接入客户端存档编辑器｜`main-window` 3197/3197、服务端界面 95/95、`core-servers` 797/797，Windows x64 构建与隔离启动通过｜准备启动时锁定世界选择、存档编辑和配置，停服后恢复编辑。
2026-11-24｜预设游戏选项按 Minecraft Java 1.21.1 菜单位置分组，使用滑条和下拉框｜`install-layout`、离屏预览、Windows x64 构建与隔离启动通过｜搜索可单独显示一对选项中的一项，滑条修改保留游戏原始数值格式，未识别的导入项可原样保存。
2026-11-24｜预设游戏选项直接编辑，由基本设置控制整组覆盖｜`install-layout` 107 项、`preset-install`、Windows x64 构建与隔离启动通过｜启用后未改动的默认值也写入对应键，关闭后保留编辑值。安装套件允许连接本机模拟服务后通过。
2026-11-24｜智能体崩溃快照与日志检索（S5.3）｜`verify_agent` 1166/1166、`verify_launch` 370/370、`ui_check_agent` 77/77、`mw_check_agent` 91/91，产品目标严格编译通过，`check-agent-release.ps1`/`check-i18n.ps1`/`check-test-modules.ps1`/`check-doc-links.ps1`/`check-repo-layout.ps1` PASS｜100 MB 日志首次行索引 + 读 200 行 98 ms、全文搜索 353 ms；ASCII 搜索词走字节匹配后有 2.4 倍收益；真机 1.20.1 整合包仍需复跑。
2026-11-24｜智能体模组兼容与文件修复（S5.4）｜`verify_agent` 1268/1268、`mw_check_agent` 93/93、`mw_check` 3192/3192、`verify_launch` 370/370、`ui_check_agent` 77/77，产品目标严格编译通过，`check-agent-release.ps1`/`check-i18n.ps1`/`check-test-modules.ps1`/`check-doc-links.ps1`/`check-repo-layout.ps1` PASS｜`UpgradeAssessment` 改用共用 `ModDeclarations` 后升级夹具零差异；真实 Modrinth 查询、真实下载与提交未跑（A9/A10）。
2026-11-24｜智能体依赖感知二分（S5.5）｜`verify_agent` 1327/1327、`mw_check_agent` 94/94、`mw_check` 3192/3192、`verify_launch` 370/370、`ui_check_agent` 77/77，产品目标严格编译通过，`check-agent-release.ps1`/`check-i18n.ps1`/`check-test-modules.ps1`/`check-doc-links.ps1`/`check-repo-layout.ps1` PASS｜120 模组 + 嫌疑候选时 5 次启动定位；依赖被闭包保留、`app` 需要 `lib` 时报 `single` 且 culprit 只有 `app`；真机 120 模组与取消清理未跑（A11）。
2026-11-24｜智能体 Prompt V2 与知识分层（S5.6）｜`verify_agent` 1359/1359、`mw_check_agent` 98/98、`mw_check` 3192/3192、`verify_launch` 370/370、`ui_check_agent` 77/77，产品目标严格编译通过，`check-agent-release.ps1`/`check-i18n.ps1`/`check-test-modules.ps1`/`check-doc-links.ps1`/`check-repo-layout.ps1` PASS｜自由对话白名单摘掉 Stage 5 修复工具后，真实模型行为仍需人工验收（A12）；提示词总量 7.7 KB，最长的崩溃急救 1.9 KB。
2026-11-24｜智能体 Auto-safe 事务授权（S5.7，D12 产品确认）｜`verify_agent` 1413/1413、`mw_check_agent` 101/101、`ui_check_agent` 84/84、`mw_check` 3192/3192、`verify_launch` 370/370，产品目标严格编译通过，`check-agent-release.ps1`/`check-i18n.ps1`/`check-test-modules.ps1`/`check-doc-links.ps1`/`check-repo-layout.ps1` PASS｜计划内写/启动/提交不再逐步确认，`options.txt`（计划外）仍审批、`args.extraJvm` 直接拒绝；验证失败自动回滚；真机一次批准跑完并提交、关窗清理未跑（A13）。

2026-11-25｜收窄预设选项名称列，按键绑定直接编辑并采用原版中英文案｜`install-layout`、`design-defaults`、`preset-install`、双语离屏预览、Windows x64 构建与隔离启动通过｜启用「游戏设置」后，未改动的按键绑定默认值也写入实例。
2026-11-25｜智能体 P2 修复病例库与四项未覆盖上限（会话工具总数、artifact 配额、联网本会话放行、日志字段投影）｜`verify_agent` 1496/1496、`ui_check_agent` 97/97、`mw_check_agent` 101/101，产品目标严格编译通过，`check-agent-release.ps1`/`check-i18n.ps1`/`check-test-modules.ps1`/`check-doc-links.ps1`/`check-repo-layout.ps1`/`check-surface-registry.ps1` PASS｜智能体页 2000 条消息从 3820 ms 降到 56 ms（只摆末尾 200 条）；病例库只在本机存结构化字段，`priorCases` 里不含相对路径明细；日志投影保留显卡/驱动型号作证据。
2026-11-25｜主页最近与收藏实例卡片按行等宽｜`ui-refresh`、`launch-card`、Windows x64 构建与隔离启动通过｜长短名称混排等宽，最小窗口下四张卡片完整可见。
2026-11-25｜预设详情左栏采用实例设置的分组导航｜`install-layout`、`preset-install`、离屏预览、Windows x64 构建与隔离启动通过｜分组标题可折叠，取消离开时保留原选中项和未保存修改。
2026-11-25｜预设设置独立成页，左栏分为游戏设置、内容管理和实例操作｜`install-layout`、`preset-install`、离屏预览、Windows x64 构建与隔离启动通过｜名称、图标和启用部分从一级入口打开，切到游戏选项时复用编辑文档。
2026-11-25｜游戏设置逐项重置、最大帧率按十帧跳档，补全 26.2 原版键位及常用设置｜`core-presets`、`ui-language`、`ui-refresh`、`install-layout`、`preset-install` 和 Windows x64 构建通过｜未绑定和原版共享默认键位不报冲突，超出范围的旧值可重置回对应控件。

2026-11-26｜智能体工具名/技能名走翻译、模型侧说明与内嵌资源校验报错不翻译（#112）｜`verify_agent` 1502/1502、`ui_check_agent` 97/97、`mw_check_agent`（compact 入口）102/102，affected 59/59（738.32 s），`check-i18n`（基线 1047 → 1007）/`check-test-modules`/`check-surface-registry`/`check-agent-release`/`check-doc-links`/`check-repo-layout` PASS｜工具卡原来显示线上名 `fs.read`，现在显示注册表里的显示名；`confidenceBasis` 改为不翻译的 `规则 + 分档: 细节`；提示词坏掉时界面只剩一句兜底，细节进日志。
2026-11-26｜崩溃卡片「使用智能体询问」改为另起崩溃急救会话并询问 Auto-safe｜`main-window-agent` 118/118（新增 13 条：另起会话、会话元数据记 `crash-rescue`、锁定崩溃实例、提问带「直接开工」与退出码、这一轮系统提示是崩溃急救）、`core-agent` 通过，产品目标严格编译通过，`check-i18n`/`check-doc-links`/`check-repo-layout` PASS｜已锁别的实例的会话也会被改成这次崩的实例；Auto-safe 问话默认落在「逐步确认」；合并 dev 后 `inspection` 统一叫「实例诊断」、44 条 `unfinished` 全部来自 #129 的备份文案，真机弹窗未跑。

2026-11-27｜任务详情页加「询问智能体」，与崩溃卡片同一入口｜merged origin/dev 后 affected 59/59（740 s，含 `main-window-agent` 126 断言里的新增 5 条：账本那一条进了、另起会话、崩溃急救 + 锁实例、提问要求直接开工并带退出码、点下去自动发出一问），产品目标严格编译通过，`check-i18n`/`check-doc-links`/`check-repo-layout`/`check-surface-registry` PASS｜那颗钮先收页再排到下一轮转发（`evict()` 是请求，同一次调用里开新页会撞在没让开的那一层上）；和 #130 的「查看会话」并存，两颗各按各的能力位露；真机点按未跑。
2026-11-27｜去掉工具调用次数上限与 Auto-safe 时效/启动预算，加重复调用复用与思考过程点击折叠｜`core-agent` 通过、`ui-agent` 102/102（新增：点思考正文折叠、再点展开、拖选不折叠、折叠后按钮写字数），产品目标严格编译通过，`check-i18n`/`check-doc-links` PASS｜`maxToolSteps`/`maxSessionToolCalls` 默认 0（不限），计划步数上限也去掉；同一工具同参数最近 3 次内成功过就复用结果（`data.reusedRepeat`）；Auto-safe 改由复合引擎每次调用前 `revalidate()` 复核会话与实例，换一个当场关掉；真实模型长会话与真机 Auto-safe 跑满未验。
2026-11-27｜智能体模型目录、上下文顶满与自动另起一段、思考强度胶囊｜merged origin/dev（#136 实例设置改版等）后 affected 59/59（846 s），`core-agent` 含新增的 128K 不截断 / 32K 报 90% 两条，`ui-agent` 115/115（新增 13 条：目录自检、选厂商填地址、模型清单兜底、选模型填上限、高级默认收起、思考胶囊换档与收起、点思考正文折叠），产品目标严格编译通过，`check-i18n`/`check-doc-links`/`check-repo-layout`/`check-surface-registry` PASS｜厂商目录放 `ui/`（ui 不许 include src）；`GET /models` 拉不到回落内置清单；上一轮上下文 ≥90% 时下一次发送自动另起一段并带一句摘要（不做 LLM 压缩）；首轮并行跑 `core-presets` 的 PL7 因临时目录被占失败过一次，单跑与复跑均通过；订阅制/OAuth 入口记进 ROADMAP 暂不做；真实各厂商列表接口与真机自动切段未验。
2026-11-27｜CurseForge 客户端版本、整合包收尾与续装、Modrinth 回退和版本页重试（#146、#148、#152、#153、#160）｜core-downloads、core-instances、core-resources、window、四项网络测试及国际化、文档链接、仓库布局和表面登记检查通过｜DeceasedCraft 两条服务端包均为 isServerPack: true。SkyFactory 4 的 Integrated Dynamics、Topography 和 ATM9 的 ZeroCore2 经 MCIM 下载后 SHA-1 一致。未测整包安装总耗时。

2026-11-28｜核对 #164 的 AllTheLeaks 1.0.4 文件（CurseForge 文件 6967574）｜ForgeCDN 入口、MCIM 两种编码和 `mediafilez` 的 `%2B` 直连均返回 1,137,043 字节，SHA-1 均为 `4aafc8d482e3da5d9c59029f8614d44c93c6d86f`，与文件接口一致｜`mediafilez` 直连使用裸 `+` 返回 403。实网仅下载单文件，整包安装耗时未测。
2026-11-28｜排查 #162，修复取消测试启动后旧准备回调影响新任务，以及进程退出前销毁 `QProcess`｜修复前取消后立即重启可在 `QFutureWatcher::result()` 处触发 `0xC0000005`，修复后取消重启 15/15、启停模组后游戏替身自行退出 20/20、自动结束 20/20，自动结束无 `QProcess` 析构警告｜原报告的任务栏缩略图发黑未复现，待原实例和现场日志核对。
2026-11-28｜排查 #163 的测试启动进程、相邻模型请求、重复计划与 Auto-safe｜`core-agent` 1600/1600、`main-window-agent` 144/144。Windows 游戏替身在修复前留下子进程，改为创建进程时加入 Job Object 后，子进程创建可见窗口并随测试结束退出 10/10｜相邻请求的前缀和缓存统计用本地 HTTP 夹具验证，原整合包和服务商实际缓存命中率待复验。
2026-11-28｜核对下载失败后「继续未完成操作」没反应与日志里反复出现的版本 json 读取失败｜失败批次收尾时下载器不再攥着恢复记录（修前 `resume()` 在 `DownloadCheckpoint::load()` 处因锁被占返回 false，新用例先红后绿），拒绝时给出原因；父版本缺失的那份 json 每次会话只读一遍、只告警一遍，父版本装好后下一次询问即可见。`mw_check_high_speed_download`、`verify_instances` 新增回归，core-downloads、core-install、core-instances、network、window、workspace、presets、mods 共 13 项通过｜未复跑真机 26.4-pre-2-Fabric 安装（缺当时那条网络失败），英文译文按新增条目补齐。
2026-11-28｜修设置页两处交互：未聚焦的滑条被滚轮改值（文字不透明度、背景图不透明度、预设选项滑条）、切到等效界面语言仍弹重启提示｜应用级 `WheelFocusFilter` 加 `QSlider`（不含滚动条）；`onLanguageChanged()` 按 `UiLanguage::needsRestart()` 比较新档位与当前运行语言，相同只落盘。`ui` 等 30 项测试通过；新增滑条滚轮三条与 `needsRestart` 六条断言，去掉滑条判断时新断言先红（值 47、页面未滚）｜滚动条继续吃滚轮；真机未逐页点验。
2026-11-28｜排查 #175 的资源更新检查：部分资源未能检查时任务记完成并列出未检查项；从哪个资源列表页发起只查本页那一类｜本地按模块跑 core、core-activity、workspace、window、mods、resources、theme、ui、ui-history、agent-window 共 40 项，全部通过；`main-window` 的 T32.3 验证一个查成、一个没查成时任务为完成且详情含「1 个资源未能检查。」，T32.4 验证模组页只查 2 个模组、资源包页只查 1 个资源包且模组结论保留、概览页发起查 3 个文件｜任务账本成功收尾时会清空详情，新增 `TaskManager::succeed(id, resultDetail)` 保留结果详情。概览页的手动「检查更新」按钮在产品里不存在，进入列表页是唯一检查入口，自动检查因此从模组页扩到四个资源列表页。两家平台都没认出的文件不计入未能检查。
2026-11-28｜排查 `wtfml.main-window` 在 ctest 中的一次 SEGFAULT（T42.12 服务端启动任务）｜系统转储 `mw_check.exe.45268.dmp`：主线程，`runServerSettingsPageTests` 的 `toggleServer` → `ListRowDelegate::actionTriggered` → 服务端行处理函数里 `index.data(Qt::UserRole)` 读已释放内存（`0xc0000005`）。测试存了一次 `QModelIndex` 反复使用，而服务端每次启停都会 `refreshServerList()` 清空并重建整棵树。改为每次点击前按服务端 ID 重新取行｜gdb 连跑 4 遍均 3288/3288，未复现；该崩溃取决于已释放内存是否被复用。这种写法自 `ef69f3e0`（2026-11-21）起存在。
2026-11-28｜`mw_check` 在本机重复运行中的两次未复现失败｜T28.7「撤销之后模组乙回到可更新」失败一次（失败信息显示撤销根本没有执行：文件内容仍是新版、没有撤销日志），T31.1b / T31.2「内置选择器默认选中详情页所属实例」失败一次（四条断言，同一次运行）。两次分别出现在 14 遍里的第 3 遍（重跑前）和第 10 遍，其余各遍通过；失败信息已补上「撤销那一问弹没弹、点了哪颗」的记录，补完之后 6 遍里 T28.7 全过｜两处都不在 #175 的改动路径上：撤销的文件复制发生在结论记账之前，T31 走的是资源详情页与安装落点。现场留在 `build/issue-175/`。
2026-11-28｜修复 ATM9 的 JEI 缺项与大文件下载拖尾｜`core-downloads`、`core-resources`、`segment-install` 和 Windows 构建、隔离启动通过｜JEI 两站副本 SHA-1 一致，旧实例凭据中的 5469 个文件只读核对一致，Cataclysm 直连节点支持 Range。整包重装耗时待测。

2026-11-29｜`5aaba7c2` 之上三笔改动（#175 与 T42.12 测试修复）的全量验证｜`ctest --preset verification` 59 项里 58 项通过，唯一失败是 `wtfml.core-instances` 的 `ZU3 rejected retry after interrupted copy preserves last good rollback`（1891/1892）。单独重跑 `verify_instances` 5 遍：4 遍 1892/1892，1 遍复现同一条｜该断言在测试刚建出半份回滚目录后立刻删除/改名，Windows 上遇到文件占用或扫描会短暂失败（产品按设计返回「未创建新快照」）；`UpdateRollback` 与这条测试自 2026-10-21 起未改，和本次改动没有交集。未改这条测试。
2026-11-29｜按 #175 的新方向把资源更新检查收回只查模组｜`window` + `ui-history` 4 项、`ui` 15 项全部通过（`main-window` 3289/3289）。T32.4 验证从模组页和概览页发起都只查 2 个模组、资源包页不发起检查且资源包一次都没被问；T32.5 验证模组页 → 资源包页 → 模组页，任务中心只多一件｜资源包、数据包、光影包三页撤掉了「可更新」筛选和批量操作里的「更新」，其余批量操作不变；界面文字没有增删。
2026-11-29｜加执行控制器（状态机/校验/预算/去重/事务/证据）并重写五个模式提示词｜affected 59/59（668 s），`core-agent` 含新增的 `AgentExecutionControllerTests`（去重与状态失效、写操作 workspaceId 闸、按故障事件/按状态的预算与追加、计划自动纠错只给一次、硬错误封口、阻塞上报与阶段推进、白名单与未知工具），`check-agent-release`（含「提示词不许出现崩溃签名」）/`check-i18n`/`check-doc-links`/`check-repo-layout`/`check-test-modules` PASS｜`AgentLoop → AgentExecutionController → AgentCompositeToolEngine` 三层层级落地；`workflow.requestBudget` / `workflow.reportBlocked` 两个新工具进全部模式白名单；提示词：common 加执行纪律（信息增益/不重复读/预算/阻塞），crash_rescue 加故障分类表与停止条件，repair_protocol 补字段契约（arguments 不叫 args、repair.begin 为第一步、验证步规则、纠错一次）；真实模型下的表现与真机修复未验。
2026-11-29｜#184 微软登录改设备代码流程（后端，分支 tongxi/dsh-win-f93bc09b）｜`wtfml.core-accounts` 全过、`wtfml.main-window` 3539/3539、`wtfml.ui` 与十二个 ui 专项 15/15 通过；check-i18n / check-test-modules / check-doc-links / check-repo-layout PASS｜设备代码那几节的轮询间隔靠 EndpointOverrides 压到毫秒级，生产路径仍按服务端 interval 走；真机授权未跑（本单不做真实登录）。
2026-11-29｜#184 返工（申请代码那一发回来先认代次；忙态文字改「正在等待网页登录完成…」）并合入 origin/dev（58c0880c）｜`wtfml.core-accounts` 454/454（含新 ZC11）、`wtfml.main-window` 3540/3540、`wtfml.ui` 3409/3409；check-i18n PASS｜合并只冲突了 `docs/archive/ACCEPTANCE_LOG.md`（两边都在末尾追加），保留双方条目。真机授权仍未跑，留给 405 登录框做完后由用户验。
2026-11-29｜#186 模组搜索按匹配度和下载量排序｜ZH2 四档、大小写、短名命中、同下载量保序和空词浏览通过。ZI12 两种回包顺序均得到 1.2 亿、6070 万、3502.9 万、14.3 万、4 万、2.1 万，先显示行保持展开｜同档同下载量的跨站结果按来源顺序合并，搜索页当前查询各站首页。
2026-11-29｜#190 导入等待提示期间预留共享下载器｜旧代码在本机夹具中开始补全，关闭提示后待导入任务因忙态失败。修复后 T45.12 验证补全和智能体修复被拒、库文件零请求、关闭提示后同一任务成功导入并写入实例。`window`、`agent-window`、`upgrade`、`core-launch`、`core-agent`、`core-resources`、`mods`、`resources` 共 9 项通过｜补全仍保留缺失文件明细。实例更新原有空闲检查已涵盖导入，现补充导入期间的明确提示。
2026-11-29｜r138 复盘：版本混淆、Fabric 依赖解析、`.jar.dis` 与验证日志定位｜affected 59/59（742 s），`core-agent` 含新增断言（Fabric 解析 8 条、`.jar.dis` 回归 4 条、loader 两个只读工具 6 条），`check-agent-release`/`check-i18n`/`check-doc-links`/`check-repo-layout`/`check-test-modules` PASS｜①`minecraftVersion` 与 `instanceId` 彻底分开，认不出来就留空（不再拿 `hyperlands` 当版本）；②新增 `AgentFabricResolution` 结构化解析 HARD_DEP/NEG_HARD_DEP/depends/breaks/Fix，快照 phase 不再是 unknown；③工作区启用模组时 `.jar.disabled` 去掉的是 `.disabled`（9 字符），以前 chop(5) 会留下 `.jar.dis`；④`repair.verify` 顶层给 success/milestone/exitCode/crashDetected/logArtifactId/logTail，模型不用猜工作区路径；⑤兼容性分析：实例版本认不出来时跳过判断、没声明 Minecraft 范围不再报 unknown、Fabric API 模块依赖算已满足（这两条是 r138 那 70 条 Unknown 的主要来源）；⑥新增 `loader.listVersions`/`loader.inspect` 只读工具。未做：`loader.install/verify/rollback`、模组版本查询与原子替换、依赖图与独立 SemVer 求解（已记 ROADMAP）。合并 dev 后 affected 59/59（含 dev 自己那条 `preset-install` 失败——它与 `origin/dev` 逐字节相同、由 dev 的预设编辑器改动引起，dev 次日的「按分节懒加载」提交修掉）。
2026-11-29｜#186 按审查意见统一五类资源的关键词排序｜`window`、`core-resources`、`resources` 共 4 项通过。ZI12 模组及 ZI13 整合包在两种回包顺序下结果一致，先显示行保持展开，两站确实请求了整合包分类｜空关键词继续沿用平台顺序，界面文案无改动。
2026-11-29｜预设管理的分类按钮改为单行｜`wtfml.preset-install` 通过。离屏验证中，980 px 宽时九个分类与搜索框同排，680 px 宽时可以横向滚动并选中「草稿」，恢复宽度后滚动条收起｜受限沙箱拒绝了网络夹具的本机回环连接，允许回环连接后通过。
2026-11-29｜#193 精简命名实例安装完成提示｜`core-install`、`window`、`network` 共 7 项通过，变基后 `network` 4 项复验通过。离线 NeoForge 夹具确认一次成功终态，完整正文与预期单句一致｜Fabric、Quilt 与旧版 Forge 保留批次统计。未运行联网真实安装器验收。
2026-11-29｜补齐 r138 计划的三项：加载器安装/切换/回滚、模组版本列表、依赖图与嵌套 JAR｜affected 59/59，`core-agent` 新增 `AgentLoaderTransactionTests`（快照先落盘并回读校验、回滚只恢复一个文件、幂等、原来没有 json 时回滚=删除、回滚不删加载器目录）与模组工具新断言（图 + graphRef 过期被拒 + 版本列表**不含下载地址**），`check-i18n`/`check-agent-release`/`check-test-modules`/`check-doc-links`/`check-repo-layout` PASS｜①`loader.install` 装独立目录、`loader.attach` 先快照再原子改 json、`loader.rollback` 只恢复 json 且幂等，三者 Auto-safe 硬拒绝；②`mods.listVersions` 走平台版本表，只回元数据与 sha1，不回下载地址；③`AgentModGraph` 输出带语义的依赖图（depends/breaks/provides/nested），graphRef 绑清单指纹；④声明解析补 `provides` 与 `jars[].file`，嵌套 JAR 按声明路径有界递归（深度 3 / 32 个 / 64 MB）。未做：`loader.cleanup`、依赖求解器、installFix 按 fileName 挑文件；微软登录卡的 22 条英文未翻（#184 作者负责）。
2026-11-29｜#427 智能体页未配置 API 时输入岛照常显示（只读），发送位换成「配置 API」，空态不再另放按钮；删掉无调用方的 `updateConfiguredState()`｜affected 11/11，改前 ui-agent 138 过 5 败、改后 143/143｜用户机器没有任何 Agent 配置，不是误判
2026-11-29｜#197 补齐框无缺项时写明原因与下一步；智能体状态行「阶段」只出现一次并用中文显示名｜修前 core-agent 3 条、main-window 424 断言红，修后绿见提交｜i18n-update.ps1 在当前 dev 上会清掉 61 条陈旧条目，本次只手工插入新条目

2026-11-30｜梳理模组预设计划、下载校验及实例多选入口，复核 MultiMC 补丁字段｜预设、资源核心及界面相关 CTest 18/18 通过。覆盖共享暂存文件校验、身份歧义、切换实例后的过期结果、隐藏项过滤和 Windows 启动配置等价｜使用离屏界面和本机测试服务，实际整合包导入及平台联网未验。
2026-11-30｜修正预设模组表头裁字并补全正式名称与图标｜`wtfml.preset-install` 通过，覆盖旧 JAR 名替换、自定义名称保留、按正式项目 ID 命中图标和末列表头留白｜专项使用本机 HTTP 服务和隔离图标缓存。
2026-11-30｜修正综合预设类别、实例选择排序和筛选，优先读取模组 JAR 图标｜`wtfml.preset-install` 通过，覆盖详情页眉、收藏与启动排序、模组与数据包兼容筛选、占位图和分批换图、从文件添加文案｜分类筛选按类别键匹配，列表预读详情时延后创建概览编辑器。
2026-11-30｜补齐预设模组的 CurseForge 识别与名称缓存，调整实例选择搜索框｜`wtfml.preset-install`、`wtfml.popups`、`wtfml.popups-scale` 通过，覆盖查询中状态、指纹命中、未匹配状态及不保存即重开时读回名称｜平台使用本机模拟接口，搜索框高度在默认和缩放环境均通过。
2026-11-30｜修正 CMakePresets 与脚本里写错的 Qt/MinGW 路径｜三套 preset（dev-debug / release / verification）各自独立配置成功，`dev-build.ps1` 在 Makefile 丢失时能自动重新配置并构建通过（13.6 s 增量），`check-doc-links`/`check-repo-layout`/`check-i18n`/`check-agent-release` 与 runner 套件 PASS｜原来的路径是 `D:/Qt/Qt/...`（多一层），本机实际是 `D:/Qt/...`，所以 `cmake --preset` 直接失败；顺带修 `dev-build.ps1` 只判 CMakeCache.txt 的问题（构建被中断后目录里只剩缓存、没有 Makefile，脚本会跳过配置然后 make 报错）。docs/archive 里的历史命令行按规矩不改。
2026-11-30｜复测静态 EXE 去符号发布副本｜相对已有发布副本体积变化 0 字节，相对未去符号构建减少 37.15%；原件哈希及导入 DLL 清单复核一致，原件与试验副本均通过 Windows 隔离启动且主窗口截图一致｜已有发布副本源自同一构建原件。
2026-11-30｜无损压缩两套内嵌文楷资源｜相对已有发布副本减少 1,478,144 字节，Windows 隔离启动通过，主窗口截图一致｜保留原始 TTF 和两套字重。
2026-11-30｜试验只读整合包更新预览｜从实例菜单进入预览的主窗口验收未通过，已回退功能及测试改动｜实验版 EXE 已移出发布副本目录。
2026-11-30｜Qt 布局改为脚本现探，两台开发机的 `D:/Qt` 与 `D:/Qt/Qt` 都能从零配置｜`tools/qt-layout.ps1` 统一探测（`WTFML_QT_ROOT` 优先，其次 `D:/Qt`、`D:/Qt/Qt`）；`test.ps1` / `dev-build.ps1` 新建构建目录时显式传 `-DCMAKE_CXX_COMPILER` / `-DCMAKE_PREFIX_PATH`，`dev-run` / `i18n-update` / `perf-build` / `perf-startup` / `symbolize-stalls` / `defocus-glass` / `network_diag` 共用同一函数。两种布局各删一个构建目录重配：`wtfml.test-runner` 等 4 项通过（43 s / 41 s）；`dev-build.ps1` 从零构建产品成功（205.7 s）；`network_diag/build.ps1` 配置并构建成功；`dev-run.ps1` 两种布局的 PATH 与 `QT_PLUGIN_PATH` 正确；仓库四项检查 PASS｜第二套布局用指向本机 Qt 的目录联接 + `WTFML_QT_ROOT` 模拟（本机没有 `D:/Qt/Qt`），B 布局真机未实测。
2026-11-30｜会话日志按会话 id 落盘；修 Auto-safe 不生效、崩溃弹窗无效、tool_call_id 不配对与兼容分析卡死｜全量非 visual 59/59 通过（839 s，连跑两遍）；`core-agent` 新增 `AgentSessionLogTests`（路径=会话 id、多行压一行、凭据遮挡、超阈值轮转）与 Auto-safe 全自动语义断言；`check-i18n`/`check-agent-release`/`check-doc-links`/`check-repo-layout`/`check-test-modules` PASS｜①`mods.listVersions` 回调原先自造 `call.id`（`versions-<实例>`），assistant 的 tool_calls 与 tool 消息对不上，服务端直接拒绝并让整轮卡住——改成回传模型发来的那个 call；②Auto-safe 开着时计划顺序闸先拦，Auto-safe 的放行根本轮不到执行，用户看到的就是"开了没用"——开着即全自动（计划外也放行），硬禁止项照旧拒绝；③崩溃弹窗排在 `onSend` 之后、覆盖层被审批卡占住导致`ask`返回-1，且实例锁为空时静默返回——改成先问再发、锁不到也允许开；④嵌套 JAR 解包原先在 `analyzeCompatibility` 的分析线程里跑（每个包一个 PowerShell），87 模组可拖到分钟级——改成只在 `mods.dependencyGraph` 按需解、按外层 SHA-1 缓存。
2026-11-30｜同步 `origin/dev` 至 `f90615a0`，修正主窗口测试的请求时序｜`wtfml.main-window`、`wtfml.window-chrome` 通过，覆盖取消 Fabric API 请求后切换 Quilt，以及模组、整合包在两种双平台回包顺序下的排序和展开状态｜旧 CI 的 Quilt 断言可能计入迟到的 Fabric 请求，本地复跑另发现双平台固定回包延时偶发失效。
2026-11-30｜HUD B4：抽出两个不弹窗的安装入口（`InstallPageController::enqueueInstall` 与 `resolveInstallerJava`、`ResourceInstallController::installModpackConfirmed`）｜affected 60/60（690 s），新增 `wtfml.non-interactive-install`（T47 共 44 条：请求默认值，非法名 / 重名 / 未完成导入 / 没给原版号四种失败都回 invalid 且不弹窗，Fabric 与 Quilt 下 `resolveInstallerJava` 直接放行，整合包同名 Taken 与同 label 第二单被拒且不弹窗，覆盖层上开着看得见的提示时整合包入口照常入队），`check-i18n` / `check-repo-layout` / `check-test-modules` PASS｜首轮 `wtfml.main-window` 红 21 条（ZG 与 T46 造假 JAR），原因是那一跑的 PATH 里少了 `WindowsPowerShell` 目录、`makeFakeJar` 起不来 `powershell`，补回后全绿。`enqueueInstall` 的失败种类用一个 `InstallFailure` 枚举（方案允许的两条路里改动小的那条），`installClicked` 照它挑原来的标题与级别；`installClicked` 里那段 Fabric API 留在原地（日志顺序不变），算好的文件填进 `request.instanceFiles`；`installModpackConfirmed` 原来多一道 `importPromptBlocking()` 当「现在做不了」的判据，现在整合包入口只拦 `importFlowActive()`，看得见的提示由下载完以后的导入阶段自己排队等（`ImportController` 里为它抽出来的那个函数已并回 `queueImportPrompt()`，与 `d8f3c3d0` 无差异）；`enqueueDownload` 加了两个默认空的可选出参，现有调用方一个字没动。整包行为、文案与弹窗顺序未改
2026-11-30｜HUD B6：`AgentPlayHostImpl` 把 play.* 的 7 个工具接到启动器现成流程上，加 `PlayAfterInstall`（装完就启动），`AgentController` 补 `sendFromHud` / 五个 HUD 信号 / `approveFromHud` / 离页不停 HUD 会话，账本同步；`play.*` 登记进 `AgentToolRegistry` 与复合引擎｜全量 `-BaseRef origin/dev` 62/62 通过（740 s），`wtfml.core-agent` 1823 条（新增 PlayAfterInstallTests 四格 + 账本 AT6 + MwAgentCheck 两条 HUD 断言）、`check-agent-release` / `check-i18n` / `check-test-modules` / `check-repo-layout` / `check-doc-links` PASS｜首轮 `wtfml.main-window` 红 ZI12 两条是既有抖动（claude 的 B3 分支同样红、复跑即绿），与本单改动无关；play.install 的审批闸在 `AgentPlayToolEngine`，已进 check-agent-release 第 5 条清单。
2026-11-30｜实例下载入口支持逐项选择前置并定位模组详情版本组｜`wtfml.core-resources`、`wtfml.main-window`、`wtfml.window-chrome` 通过，开发版 EXE 构建通过｜回归覆盖改名 JAR 识别、默认保留、另下兼容版本、同名跳过和定位回调随列表重建失效；已有 Fabric API 用例偶发失败，整组复跑通过。
2026-11-30｜修正 NeoForge 安装器映射旁路的参数断言｜wtfml.core-install 通过，481/481 项断言｜Windows CI 46422683682 的 V6c 将旧启动参数整段与新版比较，实际应比较保留的安装目标和镜像参数。
2026-11-30｜智能体可靠性一批（版本来源与冲突、计划参数引用、受阻终止、工具结果配对、启停幂等、加载器安装记录）｜`core-agent` 3668/3668 通过（新增 `AgentReliabilityTests` 29 条，`AgentLauncherToolsTests` 里"状态没变"改成 Ok+noop），`ui-agent` + `window` 全过；`check-doc-links` / `check-repo-layout` PASS｜①`InstanceFacts` 只给版本值不给来源，三档不一致时静默取第一档——补 `minecraftVersionSource` 与 `versionConflicts`，`listModVersions` / `resolveModTarget` / `loader.inspect` 遇冲突或空版本直接回明确原因；②计划在提交时就要写死 `workspaceId`，而它由 `repair.begin` 执行后才产生——新增 `{"$from":"step:N.result.data.<字段>"}` 引用与 `AgentPlanArguments`，提交期只校写法与顺序；③`workflow.reportBlocked` 之后 `canFinish()` 仍要求已批准计划→报告必然失败——`Blocked` 成为独立终止路径，报告结论 `needs_user`；④`deliverFailure()` 清空 assistant 后这一轮的 `toolCalls` 全部没有 tool 结果，下一轮被服务端整轮拒绝——收尾时逐条补 `status=error` 的 tool 消息；⑤启停重复调用回错误、目标名并存时只说"已存在"——改为 Ok+`noop=true`、`transaction_conflict` 说明两条出路；⑥`loader.install` 失败后盘上只剩半成品目录且无记录——新增 `AgentLoaderInstall`（下载前落 manifest、装完核 json/`inheritsFrom`/库文件、失败保留 staging）。

2026-12-01｜智能体智能化一批（错误分类、处置状态与证据新鲜度、分层验证、审批分档、版本列表过滤分页、项目号解析、兼容版本集求解）｜`core-agent` 2018/2018 通过（连跑三遍），新增 `AgentIntelligenceTests` 与控制器/模组工具的端到端用例；`ui-agent` + `window` + `mods` 全过；`check-doc-links` / `check-repo-layout` / `check-test-modules` PASS｜①回溯求解里持有了 `stack.last()` 的引用，`append` 之后悬空，ctest 表现为 `core-agent` 段错误（改成按值拷贝）；②`mods.resolveProject` / `resolveCompatibleSet` 只设了 `job` 没设 `kind`，审批放行后落到 `startRepairCore`（真机表现是"认领项目号"回了"核心文件已修复"）；③区间匹配把 `[a,b]` 按逗号拆成两个原子，且预发布（`0.9.4-beta.1`）被当成正式版 0.9.4——重写成按括号层次切分 + 预发布低于同数字段正式版，`>=0.9.2-` 才把预发布算进来；④`fs.write` 不带 `workspaceId` 时一度被算进"工作区修改"档（可会话放行），改成落到真实写入档；⑤`resolveProject` 原先先弹审批再在本地找文件，找不到也要用户点一次——改为本地先认，失败直接回 `not_found`。
2026-12-01｜修复 #197 同名游戏目录整合包覆盖已安装核心文件｜`wtfml.core-resources` 1097/1097，通过原始 Cobblemon ZIP 续装并解压 1086 项，开发版 EXE 构建通过｜包内版本 JSON 指向 449557 字节的旧版索引 17。跳过包内版本 JSON 和客户端 JAR 后，实例清单声明的大小和 SHA-1 与 449757 字节的新版索引一致。
2026-12-01｜Prism / MultiMC 包按 iconKey 导入实例图标，启动前提示整合包内存下限｜`core-resources` 1099/1099、`core-launch` 396/396、`core-java` 280/280，GTNH 2.9.2 原包图标解码通过，本地 ATM10 配置读得 6000 MB｜原包验证中两条固定的旧 GTNH 启动配置断言与 2.9.2 样本不符。
2026-12-01｜按包内声明或模组数计算整合包自动堆，内存紧张时支持低内存或推荐内存启动｜`core-java` 283/283、`core-launch` 400/400、`main-window`、`window-chrome` 通过，独立目录构建和隔离启动通过｜模拟系统可用 1536 MiB 时默认取消，两种按钮各确认一次后分别以 2048 MiB 和 8192 MiB 启动夹具。
2026-12-01｜加载器安装前准备 Java，缺少运行时时可下载或手动选择｜`core-launch` 400/400、`core-instances` 1897/1897、`main-window` 通过；Y3 覆盖无本地版本清单时先取远端 Java 要求、取消后不开始安装，以及复用刚下载的 Java 继续安装｜安装页不再只报「Java 版本过低」；实例更新和整合包导入沿用同一条预检链路。
2026-12-01｜整合包文件导入先读取 Java 要求并准备安装器运行时｜`main-window` 通过；首次导入时原版 json 尚未落盘，导入前先取远端 `javaVersion`，缺 Java 时沿用下载 / 手选 / 取消入口，再入队｜修复日志中 Forge 安装器连续报「无法启动安装器的 Java 进程」、Java 下载队列在安装开始后才补运行时的时序问题。
2026-12-01｜加密会话的工具参数与结果摘要日志只留指纹｜`verify_agent` 2028/2028 通过；新增 `AgentSessionLogTests` 覆盖加密文本不出现路径/搜索词、未加密仍保留原文｜未加密会话的诊断信息不变。
2026-12-01｜任务中心不再在没有实际传输时显示下载速度｜静态产品构建通过；速度统计按每个采样间隔的接收字节判断，准备/校验/排队阶段隐藏速度｜之前的实现只看下载器 `isBusy()`，会把上一段估算继续挂着。
2026-12-01｜加密会话的会话日志不再落用户消息、会话标题与工具参数原文（#215）｜`core-agent` 通过、`main-window-agent` 186/186 通过（新增 #215 端到端：加密会话发一条消息 + 一次工具调用后日志只有 `textHash`/`titleHash`/`argsHash`）、`window-chrome` 与 `network-diag` 通过；`main-window` 在本机超时，卡在 Java 99 安装前提示：本机扫 `Program Files` 的 Java 要 20.6 s，超过 `PromptAnswerer` 20 s 兜底，与本次改动无关｜审批行的 `reason` 仍是明文，它只由固定短语和代码侧常量拼成。
2026-12-01｜修复 #216 主窗口测试在 Java 99 提示前停止应答｜`ci-integration -Modules window` 通过，`wtfml.main-window` 3605/3605，275.75 秒｜安装和整合包用例在操作返回前持续应答。服务端回退用例改用本地版本文件，消除镜像响应时序波动。
2026-12-01｜现场指纹去掉按目录修改时间的缓存（#221 第 15 项）｜大实例（300 jar + 600 config + 20 崩溃报告）实测 20 次取中位 6.1–9.7 ms，删掉缓存；新增"原地改写 config/ 里已有文件、不增删条目"的回归用例在改动前的 dev 上失败、改后通过；`tools/test.ps1 -BaseRef origin/dev` 通过（`core-agent` 2116/2116、`network-diag`）；`ctest -R "wtfml\.core-agent$" --repeat until-fail:20` 20 次全过；`check-doc-links` / `check-repo-layout` PASS｜两轮测量差 3 ms，差别来自刚写完 900 个文件时盘缓存还冷，两次都远低于 15 ms 的取舍线。
2026-12-01｜#207 R14 记录智能体逐请求用量｜`core-agent`、`agent-window` 2/2 通过。回环夹具验证明确拒绝流式选项后仅降级一次、同配置后续省略该选项、各家缓存计数解析、失败取消分别记账；窗口测试验证记录与累计落入所属会话｜合入独立工作树改动时需刷新文件时间戳，避免增量编译复用旧适配器。真实缓存命中率由 R16 随 #208 评测验收。
2026-12-01｜#207 R17 余项：`mods.analyzeCompatibility` 的问题列表按严重度排序去重、只回前 20 条，新增 `mods.listIssues` 按 graphRef 分页取｜`core-agent` 2276/2276 通过（新增"问题列表：排序去重、occurrences/fileNames/evidenceBasis 并集"与"问题分页：25 条去重问题 → 前 20 条 + offset=20 取余 5 条、issueTotal=25、nextOffset=20/null、过期 graphRef 被拒且不扫盘"）；`check-agent-release.ps1`/`check-i18n.ps1`/`check-doc-links.ps1`/`check-test-modules.ps1`/`check-repo-layout.ps1` PASS｜①去重键是 (type, severity, modId, detail)，"JAR 里没有可识别的模组声明"这类没有文件标识的条目会并成一条，`fileNames` 只留前 5 个；②本分支的 `wtfml_en.ts` 落后于源码，直接跑 `tools/i18n-update.ps1` 会带进 67 条未译条目并清掉 17 条 obsolete，这次只手工补了新条目，目录全量刷新留给合入 dev 后统一做。
2026-12-01｜#207 R17 余项：`mods.listIssues` 翻页前比对顶层清单指纹，摘要与报错改写｜`core-agent` 2283/2283 通过（新增"分析后新增/删掉/启停变了/换实例 → 原 graphRef 报过期""清单恢复后同一 graphRef 仍能翻页""摘要给本页条数与总数""翻页只列一次目录"）；`check-i18n.ps1` / `check-agent-release.ps1` PASS｜分析时另存的清单指纹取自 `m_launcherHost->mods()`（`entryInfoList` 列目录，不解析 jar），所以翻页只多一次目录列举；`mods.dependencyGraph` 分支头部注释原写"优先用分析缓存"，实际每次现场扫描，同轮改正。
2026-12-01｜#207 R15：上下文改为摘要压缩（替代分段裁剪与省略说明），加长会话提醒与压缩说明行｜`core-agent` 2179+（新增压缩状态 JSON、压缩请求内容、覆盖点、投影不变式、两次工具调用之间压缩后继续本轮、端点超长重试、用量 `purpose=compaction`）、`ui-agent` 163/163、`main-window-agent` 188/188 通过；离屏样张 `build/shots/{dark,emerald}/` 的 `long-conversation` 与空会话各一张；`check-i18n` / `check-agent-release` / `check-test-modules` / `check-doc-links` / `check-repo-layout` PASS｜真实缓存命中率仍等 #208 固定场景；离屏样张要先收 `DeferredDelete`，否则旧消息行会叠在新行上。
2026-12-01｜#207 评审收尾（#211 摘要压缩、#212 前缀诊断、#213 日志续页 13 项修正并同步 dev）｜`core-agent` 2354/2354、`ui-agent` 163/163、`main-window-agent` 193/193 全过（3/3，27.80 s）；`check-i18n` / `check-agent-release` / `check-test-modules` / `check-doc-links` / `check-repo-layout` 全 PASS；脱敏样张存 `.tongxi/out/207-samples.md`｜控制器端到端重试回归顺带发现端点返回 ContextOverflow 触发压缩时，末尾空流式助手占位泡留在压缩说明行之前导致 `onRetry` 找不到失败消息，在 `AgentController` 的 `compacted` 处理里先移掉空占位泡后再插说明行，修复后 193/193 通过。
2026-12-01｜#209 D1：`ResourceInstallController` 加无界面安装入口（搜索 / 按实例挑版本 / 前置 / 下载 / 安装记录）｜`wtfml.core-resources`、`wtfml.core`、`wtfml.core-presets`、`wtfml.main-window`、`wtfml.non-interactive-install`（T47.12–T47.14：模组带前置、资源包、光影各一条，断言盘上文件与记录）、`wtfml.mod-action-panel`、`wtfml.instance-upgrade` 全部通过；`check-i18n` / `check-test-modules` / `check-doc-links` / `check-repo-layout` PASS｜界面安装路径只把前置版本过滤抽成 `ModDependencies::compatibleVersions()`，弹窗、落点与提示行为未改；无界面路径不弹框，下载完按盘上字节写 `<数据目录>/cache/resource-install-records/<id>.json`。
2026-12-01｜#209 D1 评审修正：无界面安装按开始下载时的盘面定稿新增文件，暂停让位不算失败，失败删新增文件，实例 id 与安装记录 id 加校验，前置认不全时失败，版本按发布日期挑正式版｜`wtfml.non-interactive-install` 138 条通过（T47.12–T47.23）、`core-resources` 1103/1103、`core-instances` 1897/1897、`main-window` 单独运行 356 s 通过、`instance-upgrade` / `mod-action-panel` / `resource-packs` 通过；`check-i18n` / `check-test-modules` / `check-doc-links` / `check-repo-layout` PASS｜首轮并行跑 `core-instances` 的 ZJ5 与 `main-window` 各失败一次，两者单独重跑均通过。
2026-12-01｜#209 D1 PR #223 收尾（同步 `origin/dev` 并修让位期间被别的单子装走前置的归属）：`HeadlessJob` 新增 `occupiedAtYield`，让位时记录已落盘路径，续跑时将让位后出现的已占路径移出 `newFilePaths` 记入 `skippedFiles`，不下载、不删除、不入本单记录；补 T47.24 回归｜`core-resources` 1103/1103、`non-interactive-install` 154/154（含 T47.24）、`main-window` 3605/3605、`window-chrome` 110/110、`resource-packs` 36/36（5/5 通过）；`check-i18n` / `check-test-modules` / `check-doc-links` / `check-repo-layout` PASS｜首轮 T47.24 因夹具中 A、B 两单均未设 `title` 而拼出相同队列标签触发 `queue_rejected`，为两单补上不同 `title` 后 5/5 全过。
2026-12-01｜崩溃急救用例库与新增规则：20 份脱敏现场回放根因、阶段和建议动作；扩充 Fabric 依赖冲突、加载器版本、安装失败、导入中断、下载校验、共享库、Java 缺失和事务回滚规则｜`verify_agent` 2132/2132、`check-agent-release` PASS｜未接入真实模型评测运行器。
2026-12-02｜#208 R19b 用脚本模型回放崩溃急救，覆盖 Schema 纠错、多轮继续、诊断复用、计划引用和中断回滚｜`core-agent` 2148/2148、`main-window-agent` 通过，启动器回滚恢复了原文件并移除了提交中断前新增的文件｜修复异步事务结果漏记计划步号、取消后工具历史缺项、工作区停用模组的后缀校验。
2026-12-02｜#208 接入逐请求用量记录并增加 R19c 手动评测运行器｜同步后 `core-agent` 2473/2473、`main-window-agent` 通过，运行器单独构建通过；本机回环端点走通 2 轮和 10 轮，均完成重复模组的诊断、文件校验与事务提交｜用量统计排除缺失缓存计数的请求，报告未写入测试密钥；真实模型基线待凭据。
2026-12-02｜#208 记录双模型单用例试跑，补根因标签评分状态和工具失败统计｜评测器构建通过，9 个回环评分用例及两轮事务回放通过｜Flash 达到工具回合上限，V4 Pro 文件修复通过但根因标签无法评分，完整基线待测。
2026-12-02｜#208 R19c 对 20 个用例跑双模型基线，完成 R16 十轮缓存对照｜40 份报告齐全，Flash 完成 14/20、根因标签正确 3/5、文件修复 1/1，V4 Pro 完成 5/20、无可评分根因标签、文件修复 0/1｜默认列表十轮缓存命中率 92.58%，完整列表首轮中断、复跑完成十轮为 93.30%。
2026-12-02｜#224/#226 审查修正：未执行调用的收尾提示恢复书面语；Fabric 依赖冲突规则只认冲突专属句（不再抢缺前置），加载器版本规则补 Fabric 0.15+ 文案；用例日志换成加载器、JVM 与启动器的真实文案，新增 Fabric 缺前置用例，共 21 份｜`core-agent` 2478/2478，`check-i18n`、`check-agent-release` 通过
2026-12-02｜#208 R18 崩溃急救提示词 v11：结论字段（rootCause/status/evidenceIds）写进 `workflow.finish` / `workflow.reportBlocked` 参数，最终答复为自然语言总结；模型自报状态只采纳更保守的值，引用的证据编号按会话全部已知证据拆成认得 / 认不出两组，受阻时走 reportBlocked + needs_user｜`core-agent` 2496/2496、`check-agent-release`、`check-i18n` 通过｜真实模型基线尚未用 v11 复跑。
2026-12-02｜#259 启动流程 24 处 `m_owner->tr()`：17 处改为所属类的静态 `tr()`，`InstanceEditorController` 的 7 处纯格式串去掉 `tr()`；`check-i18n` 增加指针形式 `tr()` 检查，补 17 条英文译文｜`check-i18n` 通过、静态产品构建通过｜启动与连接提示重新提取，英文界面不再显示中文。
2026-12-02｜#251 版本升级页把来源实例已知加载器版本放进下拉，列表未到不再显示空白框；#242 预设应用按钮置灰时给出原因提示｜`ui_check` 通过、静态产品构建通过、`check-i18n` PASS｜加载器版本列表仍由升级流程后续补全。
2026-12-02｜#261 B1 统一审批决策入口并接入 10 个子工具引擎，补充审批矩阵与 Auto-safe 拒绝后的待审批项清理｜`core-agent` 2693/2693、`main-window-agent` 196/196 通过，`check-agent-release`、`check-repo-layout`、`check-test-modules`、`check-i18n`、`check-doc-links` 全 PASS｜首轮矩阵发现 Auto-safe 缺工作区被工作区前置抢先，调整测试上下文后通过；审查中修正计划校验顺序与诊断命令直调兼容。
2026-12-02｜#254 创作工具批量按钮按宽度换行｜`lifecycle` 与 PR #265 Windows CI 通过，合入后同 `upgrade-report` 一起复测 2/2｜原理图使用 16 px 滚动条留白，几何断言按其内容右缘核对。
2026-12-02｜#253 兼容性报告组头即时展开与收起｜含 43 个正常项的 `upgrade-report` 连跑 20/20，`fold-motion` 与 PR #266 Windows CI 通过｜原始崩溃栈缺失，报告树已移除展开信号内再次切换节点的动画路径。
2026-12-02｜#255 实例全拼和首字母搜索、模组及整合包简称｜`core-instances` 1915/1915、`core-resources` 1119/1119，官方源包通过 SHA-256 校验后重生成 44,348 条字音，发布脚本复制的许可与原文件一致｜边界用例按 Unihan 首读音修正测试数据，随后全部通过。
2026-12-02｜#251 版本升级页加载器版本列表回填：`loaderVersionsFetched` 同时更新目标页下拉；切换加载器清掉旧版本；纯原版隐藏并禁用版本框；新增 UG13 回填/隐藏断言｜静态构建通过，界面专项覆盖 UG13；评审核出 UG12 的几何断言需更新
2026-12-02｜#242 预设「应用」按位置移到「应用到实例」行右侧，只在应用页显示；#237 去掉提取页的冗余展开按钮；#232 名称/内容校验失败时状态行高亮，名称错误聚焦名称框｜`wtfml.preset-install` 通过、`check-i18n` PASS、静态构建通过
2026-12-02｜#264 补齐 #251 加载器进度、重试和版本同步，核验 #242 应用行、#237 提取选项及 #232 发布校验｜界面、升级和预设专项 18/18 通过，文档、仓库布局、译文和测试模块检查通过｜历史 UG13 的加载及重试覆盖已加入常规 loading-state 测试。
2026-12-02｜修复实例升级页窄行加载提示误截断，存档按世界数显示｜实例核心、升级、界面专项 17/17，通过译文、文档及仓库检查｜Windows 字体探针复现小数字宽差异，存档夹具核对嵌套目录及总文件数。
2026-12-03｜#264 合并开发分支文档并修复评审指出的界面对齐断言、译文和预设错误提示｜ui_check 3486/3486，加载态、安装布局、实例升级和预设安装专项 4/4，翻译、文档、布局和模块检查通过｜UG12 在控件可见后按实际左边缘测量。
2026-12-02｜#249 兼容性报告两列随窗调整，长项目名和依据自动换行｜upgrade-report 通过，含默认宽度、宽窗重排与快速展开回归｜依据可悬停查看全文。
2026-12-02｜#248 实例升级阻止选择低于来源的游戏版本，同版本可调整加载器｜core-instances、instance-upgrade 通过，译文、文档及仓库检查通过｜快照按清单顺序比较，缺少顺序依据的版本保留选择。
2026-12-02｜#239 预设选择器共用收藏与最近启动排序，长下拉搜索支持输入法；#235 嵌入模组标签按 Esc 保持打开｜预设与弹层专项 3/3，文档、布局及模块检查通过｜回归覆盖输入法提交中文与嵌入编辑器保留输入。
2026-12-03｜#239 将提取和应用的实例搜索移入活动窗口｜popups 两种缩放通过，Windows 平台确认两处实际输入焦点及中文预编辑、提交、筛选、回车选择｜组合输入由 Qt 事件夹具提供。
2026-12-02｜#236 #241 将提取为新预设移入新建编辑器，直接选实例并打开草稿｜preset-install 通过，译文、文档及仓库检查通过｜夹具在独立编辑窗口验证，无需先保存空预设。
2026-12-02｜#243 服务端复用客户端内存滑条、机器容量档位和滚轮保护｜install-layout 通过，控制器编译及译文、文档、仓库检查通过｜保留已有精确值和跟随全局设置。
2026-12-02｜#244 服务端世界页复用主题分段切换｜install-layout 通过，覆盖编辑、备份和恢复联动｜保留世界选择与备份动作。
2026-12-03｜#234 预设实例模组选取支持勾选多项并复用已识别来源和内置图标｜presets 通过，覆盖普通点击多选与再次打开零指纹查询，文档、布局及模块检查通过｜筛选和取消仍使用原弹窗流程。
2026-12-03｜#246 在线服务端添加玩家使用官方档案 UUID｜core-servers 813/813，服务端控制器编译、文档和翻译检查通过｜官方档案接口用公开玩家验证，空 UUID 和不匹配名称由离线夹具覆盖。
2026-12-03｜#247 服务端升级页按类型提供游戏、加载器、安装器和构建下拉｜core-instances 1916/1916、服务端设置界面 99/99、两个生产控制器编译及文档和翻译检查通过｜保留手动值，Paper 与 Purpur 官方接口确认构建列表格式。
2026-12-03｜#247 服务端升级默认点选版本并保留手动输入开关｜服务端设置 102/102，合并预览的主窗口、预设和弹层专项 5/5｜主题隐藏箭头时普通下拉仍能点击，主窗口用本地版本清单验证选择实际目标。
2026-12-03｜汇总实例升级、预设和服务端修复，补登记预设搜索浮层并修正回车关闭范围｜核心、升级及界面回归首跑 19/20，修正巡检入口后界面刷新、巡检及两档弹层复测 4/4，Windows 平台弹层通过｜在可见的提取与应用页验证回车仅关闭浮层。
2026-12-02｜#209 B2-4 统一「新的一次处置」入口：startIncident(reason) 与 resumeIncident 收掉 7 个调用点，修 P1/P2/P3/P5；会话还没建出来时先开的 Auto-safe 由 keepAutoSafe 保留；Auto-safe 的事务来源换成 AgentRepairState::transactionWorkspace()｜core-agent 2978/2978、main-window-agent 221/221，模块、发布、译文检查 PASS｜计划提交要求显式 verify=true（diagnostics.* 不会被自动认成验证步），夹具要写明。
2026-12-03｜#208 R23 崩溃急救验收：30 例 v13 对 v10 真实模型对比，诊断 30/30 对 19/30、修复 28/30 对 13/30；9 个新例换回 R23 前的 23 条规则重跑，诊断 2/9｜v13 过验收线，加规则后诊断正确率上升、修复结果与误判不增加｜mixin-injection-failed 在受阻现场仍改文件并试启动，属模型行为；java-version-mismatch 的旧失败是评测夹具设置基线缺陷，已随 94564979 修掉并复跑 3/3。
2026-12-03｜#236 #241 分开新建提取与原预设更新，#239 将两处实例搜索的输入焦点留在窗口内｜预设核心、预设集成和两档弹层共 4/4，Windows 组字事件复测通过｜覆盖原 ID、未选内容、综合子项和已填写名称；中文组字由 Qt 事件夹具提供。
2026-12-03｜新建预设复用详情的左栏提取，应用和继续共用预览与确认｜预设安装、非交互安装、两档弹层 4/4，译文、文档、布局、模块和表面登记检查通过｜仅勾选基础设置时不写默认按键，综合预设缺少报告时不启动模组安装。
2026-12-03｜管理页滚动条随页面淡入｜ui-refresh 离屏通过，Windows 窗口下转场像素和独立滚动条淡入用例通过｜Windows 整组另有主页启动图标断言失败。
2026-12-03｜管理页的创建入口移到模式栏右侧，预设报告提示移到应用区｜主窗口、窗口边框、非交互安装及预设安装 4/4 通过｜缺少报告时保留已有预览；切换子页或返回列表时清除提示。
2026-12-03｜#240 长会话流式白屏（流式增量合并）与「无法开始查询版本列表」透传宿主原因｜core-agent 50 s、ui-agent 5 s、main-window-agent 8 s 全部通过，文档、译文、布局、测试模块检查 PASS｜4000 字正文 200 口增量：逐口直排 171 ms，攒到下一轮 2 ms，`check-i18n` 未新增未包中文字面量。
2026-12-03｜#209 C2-1 审批矩阵：计划批准一次覆盖计划内的当前一步（工具名与整份参数都对得上，`$from` 换成真值后比），计划外与参数不符按逐次确认且不推进步号；逐次清单（java.path/args.extraJvm/saves/写/backup.restore/instance.repairCore/loader.* 写）+ 外部 MCP/command.diagnose/play.install 计划内也逐次；`play.*` 自动放行限定在 play 技能；计划卡带 confirmEachTime｜core-agent 3028/3028、main-window-agent 223/223，模块/发布/译文/文档/布局检查 PASS｜原 Auto-safe 硬拒的清单项改成逐次确认（C2-2 收窄 Auto-safe 时以那单为准）；提交 commit 按主脑口径由计划覆盖。
2026-12-03｜#209 C2-2 Auto-safe 收窄：decide() 第 6 段只放行同一事务工作区里的 fs.write/mods.setEnabled/mods.installFix/带 workspaceId 的 settings.set、工作区内的 instance.testLaunch 与 mods.bisect（计启动次数）、repair.begin、backup.create；其余写操作含没有计划覆盖的 repair.finish commit 落回逐次确认，跨工作区不再硬拒；Authorizer 加 adoptSession()、revalidate() 不再放行空 sessionId、事务结束不关开关（换绑新事务）；开关状态收拢到授权器一份（删掉 AgentRepairToolEngine 的 bool 副本与 m_autoSafeUserOn），可用条件改为 skill != play｜core-agent 3048/3048、ui-agent 163/163、main-window-agent 226/226，模块/发布/译文/文档检查 PASS｜bindPlan 与计划范围成员（tools/paths/keys/modFiles/projectIds/scopes）在新语义下没有读取方，一并删掉，审计 scope 只剩实例/事务/工作区/限额。
2026-12-03｜#236 #241 简化新建预设提取导航，#247 为客户端和服务端升级增加快照筛选｜预设安装、实例升级、主窗口、窗口边框均通过｜覆盖名称和图标保留、运行中拒绝提取、正式版保留和快照目标清除，服务端正式版预选已复测。
2026-12-03｜#209 C1-1 收尾（分支 tongxi/dsh-win-2-1653b35b，合 dev 87c3e2c5 之后）：崩溃急救评测加回 `--full-inventory`，工具清单取崩溃急救技能的全量清单，超出 25 个离线工具的调用回 `unsupported_operation`「评测环境不提供此工具。」不执行，报告 `toolInventory` 按实际写 `full`/`fixture`，每例记 `outOfSetCalls`/`outOfSetTools`｜affected 退回全量 63/63 通过（783.86 s），定向 core-agent 3028/3028、main-window-agent 276/276、ui-agent 163/163（3/3）；评测目标两种开关 `--self-check` 都 PASS；check-doc-links / check-repo-layout / check-test-modules / check-surface-registry / check-i18n PASS｜全量下发两次跑出工具调用 +16.6%、越界 2.4 次/例，两条判据没过，量到的是夹具缺口（产品里这些诊断工具都有实现），主脑定为可合；越界集中在 `mods.analyzeCompatibility`、`mods.resolveProject`、`crash.list` 这类诊断名。
2026-12-03｜#240 PR #281 收尾（分支 tongxi/dsh-win-2-pr281，合 dev 之后）：合 origin/dev（`AgentController.hpp` 一处成员冲突两边都留），turnFailed / selectSession / shutdown 三处从「丢掉窗口里攒着的正文」改成先 flushAssistantUpdate()，恢复 `AgentPage.hpp` 被挤成一行的 setStreaming 注释，补三条 MwAgentCheck 回归（报错、切会话、关窗各一条，触发都落在 50 ms 窗口内）｜affected 8/8 通过（326.81 s：main-window-agent 321/321、ui-agent 169/169、window-chrome 110/110），定向 core-agent / agent-window / ui-agent 3/3（37.76 s）；check-repo-layout / check-doc-links / check-i18n / check-agent-release / check-test-modules PASS｜三条用例撤掉实现仍然全绿：`AgentLoop::cancel()` 与 `handleFailed` 都会先用终态那份 assistant 消息（正文是全的）补一遍，窗口里那份不是唯一副本；把 kStreamFlushMs 临时改成 5000 ms 复跑同样全绿，所以这三处是把注释与代码对齐的防御性刷出，不是修可见丢字。
2026-12-03｜#209 D2-5b R19b 安装八剧本（分支 tongxi/dsh-win-4a491362）：`tests/mw_check/modules/MwNonInteractiveInstallCheck.cpp` 起真 MainWindow、真 `AgentLauncherHostImpl` 与本机假接口，按固定顺序直接调 `resources.search` / `resources.install` / `backup.restore` 并批准或拒绝卡片，宿主层那套胶水第一次端到端跑到（42 条断言，模块 `install`）；顺带修宿主两处——搜索结果的「已装」键按 `<来源>-<项目号>` 拼（原来拼成冒号，同一个项目永远显示没装），无界面安装的 Fabric API 前置名不再退成项目号；R1 补全：无界面安装也会问前置名字（和界面一样对缓存里没有名字的前置发 `fetchProjects`，名字取不到时卡上退成项目号、安装照旧，补 R19b-9 / R19b-10 两条剧本）｜install 262/262、core-agent 3157/3157、main-window-agent 325/325（3/3），另跑 ModDependencies 受影响的 core-resources / network / presets 6/6；check-repo-layout / check-doc-links / check-i18n / check-agent-release / check-test-modules PASS｜八剧本各挑一条关键断言临时改掉产品代码复跑，共 17 条变红（搜索已装、前置名、类型行、拒绝落盘、撤销删除、改过的文件保留、计划已批准仍出卡、修复事务闸），改动已全部回退；R1 同样把 `maybeStartHeadlessDependencyPlan()` 里 buildPlan 的 titles 表改回 `{}` 复跑，R19b-9 的两条断言变红（卡上前置行成了 `r19b-cloth 1.0`），改动已回退。
2026-12-03｜预设资源包图标和名称、模组键位译文与提取、概览启用开关和分段应用｜preset-install、core-instances 2/2，文档、布局、译文和模块检查通过｜只选游戏设置时保留目标按键和模组，覆盖已有预设资源包与 JAR 语言文件。
2026-12-03｜游戏选项的额外条目改为双列并补齐语言和选项译文｜preset-install 通过，文档、布局、译文检查通过，Windows 试用版启动通过｜左右选项独立匹配搜索，选择语言名称与手动填写均保留原始语言代码。
2026-12-03｜预设保留原始语言代码，#282 恢复完整界面的系统最小化｜preset-install 和 hud-window 2/2 通过，文档、布局、译文与模块检查通过，Windows 试用版启动通过｜离屏验证覆盖完整界面最小化与还原、HUD 收进托盘及恢复。
2026-12-04｜在「应用到实例」增加「尝试应用模组按键」｜core-presets、preset-install 和 hud-window 3/3 通过，文档、布局、译文与模块检查通过，Windows 试用版启动正常｜覆盖操作默认保留现有模组键位，勾选后可更新和新增模组键位，切换选项会清除旧预览。
2026-12-04｜修复 MSVC 编译与链接并增加 `msvc-release` 预设｜MSVC 19.51、Qt 6.10.1 x64 完整构建及隔离启动通过，MinGW 工具箱和主题 2/2 通过，文档、布局和模块检查通过｜可执行文件使用 Windows GUI 子系统，内嵌清单保留 `longPathAware`。
2026-12-04｜MSVC 构建预设自动部署同一 Qt 套件的运行库｜`build/release-msvc` 在纯系统 PATH 与 MinGW Qt 优先的 PATH 下隔离启动均通过，文档与布局检查通过｜原构建目录缺少 Qt DLL 和 Windows 平台插件，增量构建也会补齐。
2026-12-04｜管理页后台补扫保留显示数据未变的客户端列表｜workspace 42/42 通过，MSVC 增量构建和隔离启动通过，文档、布局、译文与模块检查通过｜延迟返回的清单触发一次后台扫描，列表重置零次；实例改名后后台刷新正常更新条目。
2026-12-04｜管理页换页收尾按实际底板合成，衔接 Windows 窗口的文字渲染｜ui-refresh 离屏通过，原生 Windows 管理列表像素回归通过，MSVC 构建和隔离启动通过｜150% 与 187.5% 缩放下，交接时 RGB 单通道变化超过 8 的像素从 4687 和 5793 均降到 0；原生整组的主页启动按钮和宽窗比例仍有已有断言失败。
2026-12-04｜修复 #286 的跨进程下载恢复测试｜network 4/4 通过，MSVC 四路并发编译时 high-speed-download 10/10 通过，单次 23.32–28.44 秒｜模拟子进程拒绝恢复时退出码为 3，原断言准确失败；恢复源码并重建后复测通过。
2026-12-04｜实例页路径行与四颗筛选 chip 的悬停提示不再抖动、空白处不再出提示｜popups 2/2 与 affected 24/24 通过，文档、布局、译文与模块检查通过｜提示淡入改为只动透明度、离开后延 120ms 再收；ElidedLabel 打开鼠标跟踪并按画出来的那截字判定悬停。
2026-12-05｜修复 #301 与 #302 的智能体上下文预算和模组工具结果｜core-agent、ui-agent、main-window-agent、non-interactive-install、core-downloads 5/5 通过｜旧默认 DeepSeek 配置启动时迁移，改变分页复用缓存，版本号错位与项目 404 返回参数错误，问题计数与文件清单引用通过回归。
2026-12-05｜实现 #179 的服务端模组升级副本与 #245 的世界添加、导入版本检查｜core-instances、core-servers、instance-upgrade、main-window、window-chrome 5/5 通过，最终服务端设置与窗口回归 2/2 通过｜本地平台夹具确认 Fabric API 锁定目标发行版，存档版本判断和发布前 level.dat 校验通过，未实际运行 Minecraft 验证跨版本存档转换。
2026-12-05｜修复 Windows CI 的 Java 扫描失败缓存夹具｜core-java 295/295 通过，重复运行 10/10 通过｜CI 原测试停在启动无效 EXE，改用正常启动并立即返回非零状态的程序，仍验证首次启动一次、再次命中缓存。
2026-12-05｜Java 版本探测堵住"坏 exe 起进程"这条无上限等待｜core-java 309/309、runner 4/4 通过，主程序目标 -Werror 编过｜起进程前先看 PE 头（不是映像就一次进程都不起），起进程那一趟挪到临时线程上按"超时 + 收尸 2 s"等，扫描的单个候选超时并进剩余预算；撤掉 PE 预检与那道 deadline 各红 1 条（308/309）。CI 上的卡点仍在本地不可复现（Windows Server 上 `CreateProcess` 不返回），因此按 Qt 源码里"start() 直接同步调 CreateProcess、无超时"这一条做的结构修复。
2026-12-05｜修复管理列表在在线清单返回和进场动画结束时的跳变｜离屏 ui-refresh 通过，workspace 离屏及 Windows 原生各 44/44，静态单文件版在仅有系统 PATH 的隔离配置中正常启动｜有效缩放 281.25% 时列表交接差异从 9,513 像素降到 0，原生 ui-refresh 仍有已有的两项任务详情宽度断言和一项主页多开按钮断言失败。
2026-12-05｜智能体 #303 / #304：四个 `fs.*` 统一路径解析、`loader.install` 撞扁平版本目录改回可行动错误并清理半成品、新增 `workflow.amendPlan`｜core-agent 3313/3313，main-window / main-window-agent / window-chrome / ui-agent 4/4 通过，`check-i18n` / `check-doc-links` / `check-repo-layout` / `check-agent-release` PASS｜①`fs.list` / `fs.listNames` / `fs.read` / `fs.write` 走同一个 `resolveInstancePath()`（先剥 `versions/<实例名>/` 再按实例根解），路径类失败统一带「解析到的相对路径 + 相对的是哪个实例目录」，`versions` 开头的额外说明实例根用 `.`；②`loader.install` 核对撞上无 `inheritsFrom` 的扁平目录回 `invalid_arguments` 并指向 `loader.attach`，其它核对不过清掉自己造出来的半成品版本目录（id 与目录名一致且无 `inheritsFrom` 才删，共享库不动）；③一步失败后写闸的理由写明失败的是哪一步、失败摘要与两条出路，`workflow.amendPlan` 只换未执行的步骤、已执行步数与证据与事务不动、改完回待批准、步号接着走；缺少目标与缺少验证步的拒绝理由给出完整参数模板。
2026-12-05｜智能体 #299 / #300：`resources.install` 不再绕过修复事务直写原实例，压缩摘要前注入程序生成的固定状态块｜core-agent 3288/3288 通过，`check-i18n` / `check-doc-links` / `check-repo-layout` PASS｜事务开着或崩溃急救模式下没开事务时该工具出卡前与批准后各拒一次（`transaction_conflict`，批准后拦下时宿主里的 plan 一并丢掉）；写类工具每成功一次记进会话写入流水，压缩那一刻定稿的状态块带实例、事务、计划、写入清单、证据 id、封口签名与文件名/版本号不一致的条目，不进模型摘要也不被截断；写入流水跨同会话的新处置沿用、跨会话不带；压缩请求的输出额度在输入有余量时抬到 8192，抬不到不动。
2026-12-06｜验证 #311 的 #291 模型设置和 #292 对话循环修复｜Windows `core-agent` 3356/3356、`ui-agent` 237/237、`main-window-agent` 349/349。与 #308 的状态块组合 `core-agent` 3387/3387｜完整压缩预算计入系统提示，旧压缩用例调整了样本大小以继续验证同一触发条件。
2026-12-06｜修复 #311 里分给本账号的 #293、#294 两组审查问题｜core-agent 3339/3339、core-resources 1130/1130、core-instances 1953/1953 通过；`test.ps1 -BaseRef origin/dev -Modules core-agent,core-resources,agent-window,hud-window,core-instances,ui-agent` 6/6 通过；主程序目标 -Werror 编过；check-doc-links / check-repo-layout / check-i18n / check-test-modules / check-surface-registry 全 PASS｜配对清洗改成按「assistant + 紧邻 tool 段」逐批匹配，空 assistant 整条不发；同批失败同参调用改由执行控制器复用（原先 `allowsResultReuse()` 恒 false，生产走不到），复用说明不再叠加，读→写→读 不复用旧内容；`1.21.1-neoforge-21.1.172` 这类合并型目录名不再被顶成 Minecraft 版本，`clientVersion` 沿 inheritsFrom 链读；计划步骤空参数也校 schema；`stripInstancePrefix` 认尾斜杠与大小写；给模型的提示改用线上名 `artifact_read` / `repair_begin`。仍未验证：真端点上的 400 是否真的消失，需要实际会话复现。
2026-12-06｜合并 #305、#306、#308、#309、#312、#313 并修复组合回归｜core-agent 3524/3524，ui-agent、main-window-agent、core-instances、core-resources、hud-window、non-interactive-install 均通过，文档、翻译、测试模块、智能体发布与界面登记检查通过｜覆盖 Fabric 半开区间、模组替换回滚、带状态块的压缩预算、计划前缀引用、加载器残缺目录归属、分页游标与工具调用配对。Java 安装进度夹具用独立版本号触发下载回调，智能体使用离线模型脚本。
2026-12-06｜#316 主页实例带移到启动区下方、页签与开合箭头合一、账号只留头像｜ui、window 两组 18/18 通过，visual 与改前基线一致，ui-refresh 在 1024×620 与 912×600 量开合前后及动画中间帧，当前实例区、启动按钮、立绘、账号头像几何不变；主目标无警告｜卡片那一格常年留高后，收起态启动区比旧版收起态高约 16 px。
2026-12-07｜#317 E7b 修评测程序（接上 `skill.load`、夹具 crashKey、固定诊断命令与 SearXNG、结果加 `attachSkills`/`toolCount`/`toolWhitelist`/`loadedSkills`）与 `skill.load` 重复加载只回摘要｜core-agent 3708/3708；`--self-check --full-inventory` PASS（白名单 71 条 / 下发 70 个定义）；真端点 `duplicate-mod.log` A、B 各一遍都 `diagnosisCorrect` 且 `repairCorrect`，B 里模型自行 `skill.load` 了 crash-rescue 与 repair-plan、日志无 `Attached skill:`，A 首条用户消息 `modelContextBlocks=2`｜基线每例首请求 11 723 token 时是 63 个工具，现在多出 `play.*` 7 个与 `skill.load` 1 个。
2026-12-07｜#317 工具定义压缩（下发 schema 去掉纯校验约束、25 条描述改短）＋评测判据跟上 E4（计划卡里的提案工具算请求过确认）｜core-agent 3732/3732；`agent-window` 在基线 77491634 上已有 1 条失败（`HUD 第一条消息附上 play 手册`，与本次无关，未修）；评测 `--self-check --full-inventory` PASS；真端点 `duplicate-mod.log` A：首请求 11 538（改前 A 12 823、基线 11 723），工具定义 7 875（改前 9 159，−1 284）；`loader-install-failed` 判 proposalMatched=true｜白名单仍 71 条；`resources.search` 保留「不含下载地址」、`resources.install` 去掉「逐次确认」这类过时说法；`instance.repairCore`/`backup.restore`/`command.diagnose`/敏感读的「每次都确认」属实，保留。
2026-12-07｜同步 Linux 的整合包内存、Java 下载任务、分段换源、确认框与提示词换行到 Windows｜七个专项入口通过，主窗口 3671/3671，隔离启动正常｜BMC4 夹具在余量充足时使用 8960 MiB；提示词以 LF 检出后通过 8192 字节检查。
2026-12-09｜验证 #342 修复计划重复失败任务｜Windows `core-agent` 3775/3775、`main-window-agent` 389/389 通过，文档、布局、测试模块与 i18n 检查通过｜失败后改计划保持同一任务号，两次失败原因在回合收尾时汇总到同一行；失败后未改计划而受阻收尾仍判失败。
2026-12-09｜智能体阶段 C：消除「莫名其妙的工具调用失败」（参数校验报错带数字与上限说明、模型给的字面值不被 `$from` 覆盖且步骤结果 id 落盘、失败后 `repair.finish(rollback)` 解锁工作流、模组工具逐条给标准错误码、崩溃快照预算按现场指纹、证据 id 全局编号、`fs.*` 路径越界补实例根提示）｜`pwsh tools/test.ps1 -Modules core-agent,ui-agent` 2/2 通过（core-agent 3864 项断言、ui-agent 250 项），`check-i18n` / `check-repo-layout` / `check-doc-links` 全 PASS｜`{"$from":…}` 占位过不了参数校验，模型实际只会给真值或不带，所以「模型没给真值」那一路按省略字段验；预算用完那一发先被证据复用拦住，得换一份 `reportId` 才撞得到预算。
2026-12-10｜#336 #337 实例搜索匹配实际 Minecraft 版本 / 加载器版本 / 目录名，预设提取应用与 HUD 本地搜索同步；愚人节版实例归入独立默认分组并在列表第二列显示「愚人节版」，老分组文件一次性补组、删掉后不再补｜本地 core-instances、group-editor、ui-hud、popups、main-window 5/5 通过（main-window 448.75 s）；check-i18n / check-doc-links / check-repo-layout / check-test-modules PASS｜全量 CI 未在本地重跑，等 PR 上的 Windows CI。
2026-12-10｜修复分配的 #351 CurseForge 详情页只取第一页、#350 资源下载期间误锁整个实例、#319 preset-install 慢 runner 时序｜core-downloads 261/261、core-resources 1131/1131、preset-install 全过、high-speed-download 全过；主窗口 3670/3671，T28.7 是 2026-11-28 已记录的撤销复制偶发项，与本次改动路径无关｜CurseForge 按 index/pageSize 翻页并在最后一页只发一次完成；资源下载暴露本次会写的目标路径，启用/禁用只挡命中目标，实例级安装/复制/备份/还原仍整目录锁；预设安装的 32 MiB 哈希等待改为 30 秒有界等待。
2026-12-11｜设置页将三个启动提醒移入「启动 → 启动前」，前置模组检查移入「下载 → 下载时」，保留空白「提示」页签｜启动器构建、设置页迁移断言、ui-language、文档链接、仓库布局、翻译和模块检查通过｜完整 ui 套件的两条键盘焦点环断言失败，换回改动前的设置页与布局用例后同样失败。
2026-12-11｜将原版按键绑定和游戏选项移入「设置 → 游戏设置」，按键默认折叠，选项常显；旧预设原段保留｜启动器构建、设置页专项断言、ui-language、ui-refresh、install-layout、preset-install、文档及翻译检查通过｜新页编辑暂留界面内；完整 ui 套件仍报两条已复现的焦点环断言。
2026-12-11｜实例维护增加默认键位与选项的保存和使用入口，设置页签缩短为「游戏」｜启动器构建、workspace 跨实例保存与应用、lifecycle、ui-language 和文档及翻译检查通过｜完整 ui 套件的中文页签断言通过，仍有两条已知的焦点环断言失败。
2026-12-11｜审核 PR #376 并与 dev 对齐｜MinGW 动态版、静态单文件均可构建，install-layout、lifecycle、workspace、mod-action-panel、preset-install 5/5 通过，仓库布局、文档链接、翻译、界面登记及模块检查通过｜模组复制移动沿用 dev 的 #364 实现，PR 保留游戏默认值与预设主入口下线。
2026-12-11｜复核 PR #376 的四项界面 CI 失败｜input-widths、surface-sweep、popups、popups-scale 本地复跑 4/4 通过｜搜索框登记为长输入；旧预设测试按「实例操作」定位页面，保留输入法和弹层断言。
2026-12-12｜下载页改用自定义键位与选项文案，折叠低频设置，拖入单世界 ZIP 可按版本选择实例｜install-layout、fold-motion、core-instances、主窗口拖入专项、翻译、仓库布局及文档链接通过｜有匹配时预选匹配实例；无匹配时提示，较旧目标可取消；实测导入后源 ZIP 字节不变。
2026-12-12｜整理「关于」页并接入 GitHub 正式版检查｜workspace、surface-sweep、翻译、仓库布局和文档链接通过，已查看 900×590 青瓷及 1280×800 深色首屏｜本地发布夹具覆盖新版、最新版、当前较新、非法标签和服务错误，确认重复点击只发一个请求。
2026-12-12｜恢复启动、个性化和下载的五组常规设置常显，保留原有高级折叠｜fold-motion、surface-sweep、input-widths、theme 4/4 通过，翻译、布局和链接检查通过，Windows 单文件隔离启动成功｜覆盖游戏按键、关于详情默认折叠及新增常显组。
2026-12-12｜游戏选项和按键绑定可分别恢复原版值，修复内嵌表格的滚轮转发｜install-layout、fold-motion、input-widths 3/3 通过，翻译、仓库布局、文档链接通过，Windows 单文件隔离启动成功｜覆盖搜索时恢复隐藏值、两组互不影响、聚焦滑条调值及未聚焦时页面滚动。
2026-12-12｜连接游戏设置、实例维护与安装页的自定义键位和选项，更新相关文案｜workspace、install-layout 2/2 通过，翻译、文档链接及仓库布局通过，Windows 单文件隔离启动成功｜覆盖拖动松手保存、安装勾选即时更新、实例存入回显及重置最后一条覆盖。
2026-12-12｜自定义键位与选项四按钮同排，关于页四位作者同排并内置六张头像｜lifecycle、fold-motion 2/2 通过，翻译、文档链接和仓库布局通过｜查看 900×590 与 1280×800 关于页，static-release 原路径已重新构建，单文件副本隔离启动成功。
2026-12-12｜关于页鸣谢按 BMCLAPI 与 MCIM 标注 bangbang93 和 z0z0r4 的维护角色｜fold-motion、翻译、文档链接与仓库布局通过，static-release 新版隔离启动成功｜离屏验证账号头像、资料链接和角色文字对应。
2026-12-12｜删除会话时一并删掉该会话的日志，智能体写游戏目录碰到 ACL 拒绝时向 Windows 要一次管理员授权（此后永久有效）｜`core-agent` 3916/3916、`core-launch` 通过（新增 EV1–EV5 写权限判据，以及「删除后会话日志与轮转旧档都消失」），`check-i18n`、仓库布局、文档链接通过；授权子进程实测：退出码 0、`icacls` 出现 `(OI)(CI)(M)`、子目录继承、重跑不攒重复 ACE｜UAC 弹窗本身没有自动化用例；`assets/i18n/*.ts` 在本次改动之前已落后源码 160 条，本次只补改动涉及的条目。
2026-12-12｜生成模组中文名 JSON 映射表｜钠的真实百科页面和 Modrinth 接口通过，离线重跑 0 请求且输出一致，模拟验证缓存、访问间隔、robots.txt 和 HTTP 429 停止联网｜CurseForge 编号从公开项目页核对，鉴权查询用模拟响应验证。
2026-12-12｜映射表支持直接指定百科编号和默认输入输出路径｜编号、默认清单、显式路径和重复编号校验通过，文档链接与仓库布局通过｜已缓存的钠在两种入口均为 0 次请求。
2026-12-12｜从 MC 百科站点地图顺序构建映射表｜夹具验证跨索引排序、去重、预算和按条目续跑，实网验证首个子索引从 786432 字节续传到 1572864 字节｜真实子索引尚未取齐，自动采集尚未开始读取条目。
2026-12-12｜站点地图映射表支持连续分批采集｜夹具验证冷缓存分段续传、轮间等待、已有进度兼容、HTTP 429 停止、Ctrl+C 保存和重复运行保护，文档链接与仓库布局通过｜本地现有映射表保留 11 条记录和编号 12 的进度。
2026-12-12｜连续采集的轮间休息调整为 10 秒｜夹具验证默认休息 10 秒并遵守站点要求的更长间隔，文档链接与仓库布局通过｜验证使用模拟响应。
2026-12-12｜连续采集的请求间隔和轮间休息调整为 3 秒和 5 秒｜模拟验证两个默认值及站点要求的更长间隔，文档链接与仓库布局通过｜验证期间未发出实际采集请求。
2026-12-12｜平台 ID 支持 Modrinth 合并查询、缓存补查和无密钥 MCIM｜实网一次查询返回两个 Modrinth 项目，MCIM 返回苹果皮的准确 CurseForge 编号，模拟验证续批、保留采集进度和密钥仅发往官方域名，文档链接与仓库布局通过｜补查不访问 MC 百科。
2026-12-12｜百科读取与 CurseForge 查询可同时进行，网关错误可跳过后补查｜模拟验证跨站重叠、百科与镜像 502、共享请求额度、待补查恢复及 429 停止，离线样表、文档链接与仓库布局通过｜未改动正在使用的采集表。
2026-12-12｜百科请求间隔调为 2 秒，连续采集复用站点规则和索引｜模拟验证连续批次复用、15 分钟刷新及更长站点间隔，离线样表、文档链接与仓库布局通过｜线上仅核对 robots.txt，未实测整轮吞吐量。
2026-12-12｜百科采集支持倒序、按编号分段停止和离线合并｜模拟验证旧进度兼容、倒序跨批续跑、边界缺号和合并冲突，文档链接与仓库布局通过｜本地站点地图在 17000 两侧分别有 16683 和 16692 个编号。
2026-12-14｜合并正序与倒序百科映射并省略可由编号推导的来源链接｜覆盖共同站点地图的 33375 个编号，118 条重叠无字段冲突，抽查 240 个缓存条目的已填名称和 270 个平台 ID 无差异，离线验证旧表续跑、补查和直接生成｜同等格式的合并表省下 2025093 字节，保留现有的平台 ID 重复与缺失状态。
2026-12-13｜Windows x64 启动、体检和补全统一替换有风险的 FreeType 库｜核对 Mojang 四个构件的大小与 SHA-1，核心实例组隔离复测通过｜首次运行的目录联接和文件权限夹具失败，隔离复测通过，尚未启动真实游戏实例。
2026-12-13｜将游戏设置迁入工具箱，并更新安装页与实例维护的入口提示｜工具箱布局、安装布局、设置折叠、控件宽度、界面走查、主窗口、翻译和文档检查通过｜覆盖编辑即时保存、安装勾选联动、恢复默认和按键默认折叠，主窗口组隔离复测通过。
2026-12-14｜发布 MC 百科模组名称索引及署名说明｜33375 个唯一编号有序，发布表的名称与完整归档一致，数据许可、文档链接与仓库布局检查通过｜发布表保留百科编号及中英文名称，平台 ID 留在本地完整归档。
2026-12-14｜接入 MC 百科名称搜索与跳转、详情页平台切换和实例模组别名｜core-resources、files-rows、loading-state、mod-action-panel 4/4 通过，增量构建和隔离启动通过｜覆盖名称与项目映射、详情控件及别名的搜索和实例隔离；真实平台下载未验收。
2026-12-14｜将模组命名移至下载设置，加入 JAR 文件名格式和中文片段搜索｜core-resources、input-widths、mod-action-panel 3/3 通过，增量构建和隔离启动通过｜覆盖五种文件名、窗口宽度、搜索请求上限、筛选参数及站内去重；真实平台下载未验收。
2026-12-14｜模组下载结果默认同排显示中文名和英文名｜增量构建、resource-detail-check、翻译、文档引用与仓库布局通过｜模拟接口验证匹配条目、英文原名回退和完整悬停提示，检查了最小窗口截图。
2026-12-14｜服务端工作区识别改名的主 JAR 并按实际文件名启动｜启动器与服务端测试目标构建通过，wtfml.core-servers、隔离启动、翻译和文档检查通过｜覆盖带中文和空格的 Paper 入口、多个候选及忽略安装器和子目录 JAR，真实 JVM 开服待验收。
2026-12-14｜空白「新对话」在发出第一条消息前不进入智能体会话历史｜verify_agent 3918/3918、mw_check_agent 391/391 通过｜空会话不再带着创建时的旧相对时间占一行，改名、固定、加密或关联实例的空会话仍显示。
2026-12-14｜HUD 左上角 W 标改为返回进入 HUD 前的完整界面页签｜mw_check_hud 146/146、ui_check_hud 288/288 通过｜失败行与会话收尾行的「打开完整界面」仍进入智能体页。
2026-12-14｜主页实例弹层与主页快捷卡片显示合并型实例的真实游戏版本｜mw_check folder-switching-check 通过｜`海波篮子` 这类 PCL/HMCL 合并实例读取 `clientVersion`，不再把目录名当版本显示。
2026-12-14｜智能体目标菜单搜索、限高滚动、混排客户端和服务端，统一崩溃转发入口｜core-agent、ui-agent、main-window-agent、main-window 4/4 通过，增量构建、隔离启动、翻译和文档检查通过｜覆盖同名目标隔离、服务端崩溃会话复用和日志取证，模型请求由离线夹具验证。
2026-12-14｜简化自动 Java 文案并按服务端版本选取运行时｜core-java、core-servers、main-window 3/3 通过，增量构建、隔离启动、翻译和文档检查通过｜覆盖 Java 17 与 Java 25 的选择、手动路径校验、Fabric 伴随 JAR 与 CatServer 1.12.2，开服流程使用隔离夹具。
2026-12-14｜独立服务端控制台、原生命令行模式、多行命令与实例列表启动状态｜服务端核心、界面、主窗口回归通过，隔离启动、控制台导出和脱敏、翻译与文档检查通过｜Windows 子进程验证三路控制台句柄及切回内置模式，26.3 下载页切换断言首轮失败、重跑通过。
2026-12-14｜修复事务预算改为按实测范围自动批，接线 `repair.begin` 的 `diskBudgetMb`，失败事务不再锁实例｜远程 CI（plan、repo-rules、ci-app、ci-core、ci-integration、ci-ui）全绿；本地只对改动文件做语法编译检查，没在本地跑测试｜`diskBudgetMb` 一直是空转参数（schema 声明了、引擎从不读），且准备工作区失败的事务会被算成活动事务锁住实例；提交时的备份上限也有一条独立的 512 MB 红线。
2026-12-14｜补齐智能体工作流上下文自动注入（含 amendPlan startIndex）与 repair.verify 保留工作区，合入 M1–M8 并新增两条救援回归夹具｜远程 CI 全绿（plan、repo-rules、ci-app、ci-core、ci-integration、ci-ui）；本地只做改动文件语法检查，没在本地跑测试｜合并 origin/dev 后其新增的「海波篮子」夹具未清理，导致主窗口后续章节多出一个实例；已在夹具末尾删除。
2026-12-14｜附魔助手按物品类型、已有附魔与铁砧次数规划目标附魔｜core-toolbox、toolbox-layout、tool-features 3/3 通过，应用增量构建、隔离启动与文档翻译检查通过｜头盔适用性、整本书忽略、砂轮保留诅咒和旧输入恢复均有回归覆盖。
2026-12-15｜修复模组批量替换失败时的同名文件回滚｜core-agent 4073/4073，翻译和文档检查通过｜第二个 JAR 写入失败的夹具在修复前重现旧文件未能恢复，修复后验证旧文件逐字节恢复且替换暂存清理。
2026-12-15｜解决 #383 合入 #386 与最新 dev 的冲突，修正 Java 覆盖测试的设置比较范围｜core-agent、main-window-agent、main-window、无界面安装均通过｜核心 4097 项断言和无界面安装 305 项断言通过，Java U4 验证全局 Java 与内存设置保持原值。
2026-12-15｜完成代码审查清单：备份回滚、旧备份无摘要、仅设置还原、安全快照预算、网络响应与下载限长、状态帧边界、还原计划索引及模组下载后台校验｜core-instances 1993/1993、core-agent 3948/3948、core-accounts 498/498、core-downloads 278/278、core-servers 839/839，main-window 3737/3737、main-window-agent 404/404，翻译、文档链接与仓库布局通过｜安全快照预览显示实例与备份卷剩余空间；旧备份缺摘要时保留并单独报告，不再当作未改动删除。
2026-12-15｜发布 v0.6.4，main 的 65f3532f 与 dev 候选 16645afe 文件树一致｜候选 Windows CI 通过，发布提交全量 64/64 通过，静态 EXE 解压后独立启动、四个发布附件的 SHA-256 与 GitHub 一致｜慢镜像夹具的预期大小已与声明长度对齐；全量脚本在 38 项通过后达到 900 秒总时限，按原清单续跑其余 26 项并逐项核对。
2026-12-15｜Java 管理分开添加与选用，客户端和服务端共用候选｜core-java 321/321，core-servers、main-window、java-manage、ui-bootstrap、ui-language、window-chrome 6/6 通过，文档、布局、翻译和界面登记检查通过｜验证同版本多路径、移除保留文件、服务端恢复跟随全局及异步扫描保留手输路径。中断后重建未写完的主窗口测试库。
2026-12-19｜重绘进程操作图标并修正侧栏空状态及进度对齐｜ui、ui-language、popups、popups-scale 4/4 通过，控制器编译及文档、布局、翻译检查通过｜回归覆盖二倍像素密度的图标尺寸、百分比和任务名的左边线，以及额外任务计数同时显示。
2026-12-19｜目录占用提示指向系统托盘，模组显示名首项说明搜索结果样式｜input-widths 通过，单文件在隔离配置下成功显示冲突提示并退出，原启动器仍运行｜验收自动选择退出，保留测试目录的锁。
2026-12-19｜修复资源详情「全部」列表漏出周快照｜core-resources 1154/1154，文档链接、仓库布局与翻译检查通过｜用 25w46a 复现旧行为，验证关闭时隐藏纯快照文件，并保留同时支持正式版的文件。
2026-12-19｜校正批量操作栏的图标展开测试基准｜本地独立模组操作栏测试通过｜复现 CI 原用例失败，改为测量带字按钮宽度后验证隐藏动作不影响展开。
2026-12-19｜修复 HTTP 200 响应正文中途断开后被当成成功｜core-agent、core-resources、core-accounts、core-downloads 和凭据保护故障验证 5/5 通过，静态 EXE 从 ZIP 解压后隔离启动通过｜本机接口由单次半截响应误报无版本，变为两次请求并成功读取版本。
2026-12-19｜资源下载搜索添加「下一页」｜core-resources、主窗口资源详情专项、应用增量构建与文档、布局、翻译检查通过｜验证两站各自翻页、搜索词分别续页、失败重试、保留展开状态、追加去重和末页隐藏按钮。
2026-12-19｜实例自动排序与目录刷新、内置服务端控制台跨进程恢复｜应用构建、core-servers、实例刷新、服务端进程与设置、退出专项及仓库检查通过｜独立启动器进程退出后重接控制台，补读日志、收发命令、正常停服；实际应用后台入口以隔离服务端夹具完成收发和停服。

2026-12-20｜修 CI 的 main-window 超时：目录变更探测从 QFileSystemWatcher 改成 800 ms 轮询（Windows 上通知句柄会挡住实例目录的改名与删除，删实例那一格就卡死），启动前补全结束后刷新已安装版本列表，主窗口回归把 Program Files 指到空夹具、时限提到 600 s｜本地 `wtfml.main-window` 3799 条断言全通过（290 s）｜CI 50493461950 的 `52 - wtfml.main-window (Timeout)` 是删实例卡住，不是单纯慢；顺带发现补全期间隐藏的实例在补全结束后不会自己回到下拉框。
2026-12-20｜优化启动内存驻留｜core-resources、ui、ui_check 增量构建与文档检查通过｜风景图按窗口尺寸解码，窗口隐藏释放背景缓存，离开下载页释放模组中文名索引。
2026-12-20｜限制主题与下载页图标缓存的内存驻留｜core-resources、wtfml.ui、ui_check、文档链接、仓库布局与翻译检查通过｜主题图片缓存按 48 MiB 字节预算淘汰，下载页图标缓存按 16 MiB 字节预算淘汰，淘汰后仍可从盘上缓存恢复。
2026-12-20｜缓存在线版本清单并评估运行时字段｜core-resources、核心验证目标构建、文档链接、仓库布局与翻译检查通过｜当前游戏目录保存 `versions/.wtfml/cache/version-manifest.json`，启动先用上一份成功清单，网络扫描成功后原子更新；`time` 字段保留以兼容公开结构，主要内存收益来自 UI 与图片缓存控制。
2026-12-20｜收起主界面时释放运行期背景与资源图标缓存｜core-resources、应用独立构建、文档链接、仓库布局、翻译和差异检查通过｜HUD、托盘收起和启动后隐藏会清空图标与模组名称运行期副本，系统最小化会释放风景、模糊和取色缓存，恢复时按需重建。
2026-12-20｜补齐主题全局图片缓存释放｜应用独立构建、core-resources、文档链接、仓库布局、翻译和差异检查通过｜收起主界面时同时清空 `Theme::cachedImage()` 的全局图片缓存，解释了前一版只释放控件引用但内存曲线无明显变化的问题。

2026-12-20｜下载页资源搜索改成翻页：底部固定「上一页 / 第 N 页 / 下一页」，一页一次请求，看过的页直接用内存里的结果重画，翻页失败留在原页并可重试｜wtfml.main-window 全过（含翻页、回退复用、失败重试与合并来源先到即显示），wtfml.ui 通过，check-i18n PASS｜「下一页」到头是置灰而不是消失；后到的来源仍往里插、保留已上屏的行与展开状态。
2026-12-20｜兼容 MUA 与 SJMC 的第三方认证登录｜core-accounts、ui-refresh-check、应用构建、文档链接、仓库布局、翻译和差异检查通过｜支持标准 meta 与早期根级 Yggdrasil 元数据，兼容两种签名公钥字段；未声明 Mojang anti-features 时在确认页提示风险。
2026-12-20｜完成 Part B 加载器工具链修复并提交 PR #452（解析改名实例版本 json、verify 信号与 attach 幂等判据、安装结果字段与提示、文档）｜远程 CI（plan、repo-rules、ci-app、ci-core、ci-integration）全绿；本地未跑测试｜loader.attach 换版本时旧名目录里会另起 <实例名>.json 的路径已由 InstanceFiles::jsonPath 取代，改名遗留的另一份 json 保留并列入 preservedJsonPaths。
2026-12-20｜完成 Part A 类路径可见性并提交 PR #453（classpath 拼装抽出唯一出处、新只读工具 instance.classpath、失败信号 classpath_missing、profile.unknown 提示）｜远程 CI（plan、repo-rules、ci-app、ci-core、ci-integration、ci-ui）全绿；本地只做编译单元语法检查与静态检查｜checkPreLaunch 没有改成拦截缺失的类路径条目：JVM 会忽略不存在的条目，拦截会让现在能启动的实例点不了启动；体检清单也没有扩「有路径但没有下载地址」的库，那会同时改到完整性页、启动前补全与整合包导入。
2026-12-20｜智能体计划协议纠错与崩溃急救技能 pre-flight：amendPlan 缺验证步自动补/带模板、$from 越界给改写示例、未知工具给 3 个最近合法名、直接调用拒绝 $from 占位、workflow.finish 列出已完成与还差步骤，技能与提示词写入 pre-flight/阶梯/预算/冲突口径｜PR #455 远程 CI（plan、repo-rules、ci-app、ci-core、build-and-test）全绿，本地未跑测试｜技能正文贴近 8 KB 预算（改后 crash-rescue 8170、repair-plan 8183 字节）；pre-flight 写明「通过」的判据并排除原版实例，instance.classpath 由 PR #453 注册，提示词版本升到 13。
2026-12-20｜完成 Part C 版本比较统一与崩溃快照数据质量并提交 PR #456（求解器 / 依赖图 / 兼容性分析共用 ModVersionDeclaration 一份比较器、构建元数据不参与优先级、多提供方逐个判、快照按最新启动日志重算嫌疑与规则、loaderVersion 只取数字段）｜远程 CI（plan、repo-rules、ci-app、ci-core、ci-integration）全绿；本地未跑测试｜FabricVersionDeclaration 保留成转发层，UpgradeAssessment 仍在用；补齐 AGENT.md / FEATURES.md 与本条验收记录。
2026-12-21｜修复智能体隔离工作区使用启动时默认目录｜应用构建、core-agent、main-window-agent 通过｜自定义游戏目录下的事务可被执行工具读取，无备份和待恢复设置的旧草稿可安全结束。
2026-12-21｜智能体工具按会话类型下发：登记表钉住 71 个内置工具的作用域，服务端会话不下发需要客户端实例的 39 个工具，硬调当场回 missing_required_context 并带 unavailable，modelContext 写明不可用清单｜core-agent 4330/4330、main-window-agent、main-window 通过，check-i18n / check-repo-layout / check-doc-links / check-agent-release / check-surface-registry PASS｜服务端会话的工具表从 71 个 35.7 KB（约 11.0k token）降到 32 个 14.9 KB（约 4.6k token）；没锁实例的普通会话不能隐藏实例工具（第一次调用会自动锁定主页实例），所以可用性探针做成只读会话锁、无副作用。
2026-12-20｜修复大型 Modrinth 项目版本列表被 2 MiB 元数据上限截断｜wtfml.core-downloads 279/279、差异检查通过｜版本清单请求使用 16 MiB 专用上限，JEI 这类 3.6 MiB 响应可完整解析，未增加项目特例。
2026-12-21｜统一关闭运行中程序的确认与服务端后台会话恢复，补齐升级失败智能体入口、文件页识别刷新和依赖按钮文案｜应用增量构建、core-resources、core-servers、lifecycle、instance-upgrade、mod-action-panel 全部通过，check-i18n、文档链接和差异检查通过｜原生命令行服务端通过后台 host 记录控制台样式，重新打开启动器后可恢复识别；关闭提示合并为一次。
2026-12-21｜修复兼容性检查卡住升级预览｜应用增量构建、core-instances、ui、upgrade-report、instance-upgrade 与主窗口升级入口用例通过｜检查中可打开向导，报告可查看待确认模组，批量保留后可进入方案确认。
2026-12-21｜修复 Zoomify 26.4 通用发行版阻断 Fabric 实例升级｜应用构建、core-instances、core-resources、core-presets 通过｜核对 Modrinth 发行元数据及实际 JAR，结果页和智能体带上具体失败项。
2026-12-21｜修复升级时跨平台前置重复写入｜应用构建和 instance-upgrade 通过｜同一份钠同时被 CurseForge 适配替换和 Modrinth 前置命中，事务按内容合并并保留原有禁用文件。
2026-12-21｜修复智能体隔离工作区使用启动时默认目录｜应用构建、core-agent、main-window-agent 通过｜自定义游戏目录下的事务可被执行工具读取，无备份和待恢复设置的旧草稿可安全结束。

2026-12-22｜模组页与实例升级收尾：「依赖与冲突」提供「补全依赖」并保留只读报告；来源未识别时右键给不可点提示；Java 跟随全局且版本不符时改报「版本不匹配」不再报缺失｜wtfml.ui、wtfml.main-window、wtfml.instance-upgrade 全过，check-i18n PASS｜关闭确认、三步向导、失败原因与「询问智能体」为同批改动。

2026-12-22｜服务端「内容 → 模组」换成与客户端文件管理同一套文件页（搜索、行内启用/禁用与删除、图标、空态），数据包保持不变｜wtfml.ui、wtfml.main-window 通过，check-i18n / 文档链接 PASS｜仍由主窗口那一层改盘，页面只发绝对路径；服务端运行中沿用原有锁定提示。

2026-12-22｜服务端模组页双击打开只读「文件信息」（大小 / 修改时间 / 启用状态 / 路径）｜wtfml.ui、wtfml.main-window 通过，check-i18n / 文档链接 PASS｜服务端没有资源详情页，先用本地信息补齐；更新检测仍待接。

2026-12-22｜服务端模组页接入更新检测（server:<id> 隔离）；下载内容加 sha1 内容寻址缓存，跨实例复用｜core-resources、core-servers、core-launch、download-retry、hud-window、ui、main-window、instance-upgrade 全过，check-i18n / 文档链接 PASS｜服务端结果不回写客户端实例的更新账；缓存命中直接复制到落点，下载成功后再写回缓存。

2026-12-22｜三件一起修：后台会话连接健壮性（重试换 socket、5 秒报因并放开强杀、按 host PID 收进程树、未确认时停止也起宽限计时）；Java 版本不符两条路并成一个三岔口框（实例钉的与全局手动档同框，正文分来源，改用匹配只写回钉住的那一层）；Java 25 + G1 追加关掉「按时间回收已提交堆」的诊断参数｜core-launch、main-window、instance-upgrade、ui 全过，check-i18n / 文档链接 PASS｜26.x 版本自己声明的 GC（default-user-jvm）仍优先；全局自动档不拦。
2026-12-22｜放宽提示词字节预算并让守卫从常量读：core 4→6 KB、单个 skill 8→10 KB、常驻组合 6→8 KB，check-agent-release.ps1 改为从 AgentPromptLibrary.cpp 读这三个常量，占用到九成打警告不判失败｜core-agent、runner 五项（含 wtfml.agent-release）6/6 通过，check-i18n / check-repo-layout / check-doc-links / check-surface-registry PASS；临时把 crash-rescue.md 垫到 9771 字节验到警告、垫到 10612 字节验到失败（退出码 1），随后还原｜预算原先在 C++、守卫脚本和文档里各写一份，改一处会漏另两处，现在只有常量一处；crash-rescue 与 repair-plan 原本各只剩 22 与 9 字节余量，放宽后约八成占用。
2026-12-22｜托管服务端停服后底栏进程数不落回（isRunning 改按状态、退出帧重算）；Fabric API 列表点「刷新」时被拒掉的旧请求答复不再把新那一行闪成「获取失败」（请求代数守卫）｜core-launch、main-window（含 AH6b2 / T46.18）、i18n、文档链接、布局全过｜真机 v0.7.1-W1 上「2」徽标 vs 面板一行 的复现记录。
2026-12-22｜Implement.md 的 A9（轮次中断与收尾保障）与 A10（审批吞吐）合成 PR #464：终止条件先发一次不带工具表的收尾请求要结论（拿到正文才结束，照旧报终止原因），流中断可点「继续」从断点续写，轮次收尾还开着事务时落盘处置状态并把会话标「未收尾」；平台查询档非严格外发下可「本会话允许」，同一批只读调用并成一张卡｜远程 CI（plan、repo-rules、ci-app、ci-core、ci-ui、ci-integration、build-and-test）全绿；本机只做逐文件语法与类型检查，未跑测试｜首轮 ci-core 红在 `mods.listVersions`：兼容性分析批准一次会连带放行版本查询，改成会话放行只认「本会话允许」那颗按钮，兼容性分析与校验沿用批准一次即放行的旧行为。
2026-12-22｜智能体事务生命周期与计划步可恢复性（A7 / A8）：`repair.begin` 撞活动事务时回结构化事实并指向新的 `repair.recover`（`adopt` 认领、`rollback` 只收尾草稿）；孤儿事务在下一条用户消息的 `modelContext` 给一行；工作区登记失效的结果附 `suggestedAction`；`instance.testLaunch` 自建的临时工作区跑完即删（登记与运行日志留着）；计划步的 `Pending` 不记账、`Cancelled` / `Blocked` 记 halted、可重试失败原地重发最多 2 次且不重新审批；步骤的 `rollback` 字段解析时保留并显示在计划卡与计划预览｜本地只跑 check-i18n / check-agent-release / check-repo-layout / check-doc-links，均 PASS；core-agent 等编译与测试套件交给 CI｜执行控制器对 `transaction_conflict` 不再立即封口，原先按该码验封口的三条用例改用 `not_found`。
2026-12-22｜智能体 A3+A4：`logs.readRange` 的 `maxChars` 上限从夹在 4096 放开到 `AgentLogIndex::maxCharsLimit()`（256 KB），结果补 `truncatedBy`（`char_budget` / `line_count` / `eof`）与续读参数 `suggestedNext`；`logs.search` 加 `maxChars`（1000–24000）与 `countOnly`；参数校验的未知字段报错补最接近的合法字段、该字段实际属于哪个工具与一份改对后的完整参数示例，只读工具接受登记过的别名（`lines` → `lineCount`、`limit` → `maxMatches`），写类工具照旧拒绝；`java.list` 描述删掉不存在的 `details` 形参｜远程 CI 全绿（repo-rules、ci-app、ci-core；`wtfml.core-agent` 通过），本地未跑测试｜`AgentToolSpec` 加成员后按位置初始化触发 `-Wmissing-field-initializers`（主程序 `-Werror`），补默认成员初始化后恢复；这个结构体在二十来处按位置初始化，新成员必须带默认值。
2026-12-22｜修下载批次夹具撞上内容寻址缓存：`tests/mw_check/DownloadBatchChecks.cpp` 三节资源批次开跑前先删掉 `<cache>/objects/<sha1>`，产品代码不动、判据不动（PR #463）｜远程 CI 的 ci-core / ci-integration 全绿｜`9f6bae8e` 之后命中缓存的批次整批不出网，同一份 payload 的三节在同一个 root 里第二、三次就成了「秒完成」，没有批次可暂停 / 停放 / 取消。
2026-12-22｜Implement.md 的 A5（大结果瘦身与分页）与 A6（隔离验证判据修正）合成 PR #462：`play.instances` 默认只回锁定实例/最近 5 个/收藏，`upgrade.inspect` 默认只回四格，`mods.listVersions` 默认 10 条且只留六格，`artifact.search` 合并相邻命中并受 `maxChars` 约束；工作区播种清旧运行痕迹、崩溃判据只认基线外的新增或变更、authlib/DNS/更新检查/`Can't ping` 归非致命、`repair.finish(allowNonFatal)` 逐次确认后提交｜远程 CI 的 ci-app / ci-core / ci-integration 全绿（PR 改动面只选中这三路）；本机只跑了逐文件语法检查与 check-i18n / check-repo-layout / check-doc-links / check-surface-registry / check-agent-release｜首轮全量跑时 `wtfml.high-speed-download` 6 条断言红，与本改动无关（PR #463 已修）；新头文件 `AgentWorkspaceSeed.hpp` 按归属补了影响分析映射，避免新文件落进「未归类 ⇒ 全量」
2026-12-23｜Implement.md 的 B1（崩溃快照绑定锁定实例与最新启动，PR #473）：`diagnostics.crashSnapshot` 补 `reportInstanceId` / `matchesLockedInstance` / `reportAgeHours`，报告不属于锁定实例时清空 `suspects` 与 `recommendedTests` 并给 `nextTools: [logs.tail, instance.testLaunch]`；`latestLaunch` 与 `logs.tail` 共用 A6 的致命/非致命分类，authlib 401 这类环境噪音不再进 `failureSignals`；`crash-rescue.md` 的 `staleCrashReport` 那条改写｜远程 CI 全绿（plan、repo-rules、ci-app、ci-core 的 `wtfml.core-agent`、build-and-test）；本机未跑测试与检查脚本，编译与测试全交给 CI｜「报告指向别的实例」原先只在最近一次启动记录还在时才判，现在不看记录在不在；对应断言从「不回显实例名」改成「只报实例 id、不回显 `--gameDir`」。
2026-12-23｜B1（PR #473）复核后补两处：`reportInstanceId` 在报告点到多个实例、其中一个是锁定实例时改报锁定实例的 id；没有启动记录时 `latestLaunch` 照样给（`startedAt` 为 `null`、`exitCodeKnown=false`），启动记录、最新日志与退出事实都拿不到时不再塞空壳，也不给 `suggestedAction: check_latest_launch_log`｜远程 CI 全绿（plan、repo-rules、ci-app、ci-core 的 `wtfml.core-agent`、build-and-test）；本机未跑测试与检查脚本｜「报告指向别的实例」改成不看启动记录在不在之后，没有启动记录时会给出空的 `latestLaunch: {}` 并照旧带 `suggestedAction`，空壳容易被读成「有结论」。
2026-12-23｜B1（PR #473）复核补一处：报告所属实例只认 `versions/<id>` 这一段 —— `--gameDir` 那条路径的末两段，或正文里后面紧跟路径分隔符、引号、文本结束的 `versions/<id>`；认不出（`--gameDir` 后面不是 `…/versions/<id>`、线索落在启动器内部目录 `versions/.wtfml/…`、正文里的 id 被空格截断）时 `reportInstanceId` 为空、`matchesLockedInstance` 保持 true、嫌疑与建议验证照旧不清｜本机增量构建后跑 `wtfml.core-agent`：4501/4501 全 PASS（含新增 5 条断言），`check-i18n` / `check-repo-layout` / `check-doc-links` / `check-agent-release` 全 PASS；远程 CI 见 PR #473 的检查｜原实现把 `--gameDir` 后面路径里第一段 `versions/<x>` 或路径末段当实例 id：Java 8 的 ASCII 别名（`versions/.wtfml/cache/ascii/<哈希>/game`）读成 `.wtfml`、带空格的实例名（`My Pack`）读成 `My`，两种都误判成「报告属于别的实例」并清空 `suspects` / `recommendedTests`。
2026-12-23｜Implement.md 的 B2（PR #472）：超限结果落成 artifact 后，指针里加 `keyFields`，按工具声明带 3–5 个关键值 —— `repair.verify` 带 `verification.milestoneReached` / `exitCode` / `failureSummary` / `targetSymptomResolved` / `verificationOverridable`，`mods.listVersions` 带总数、本页条数、翻页游标与前 3 个 `versionId`，另登记 `instance.testLaunch` / `mods.analyzeCompatibility` / `logs.readRange` / `logs.search`；`artifactId` 照旧留着深挖｜远程 CI 全绿（plan、repo-rules、ci-app、ci-core、build-and-test），`wtfml.core-agent` 里新增的 5 条 B2 断言全 PASS；本机未跑构建与测试｜指针不能自己长成第二份结果：单格字符串截到 240 字符，紧凑 JSON 超过 240 字符的对象整格丢掉，取不到的字段不写，没登记关键字段的工具不带 `keyFields`。

2026-12-23｜按 #454 新评论修联机后端并推到主仓库 multiplayer-backend 分支：房间码改 34 进制（协议例码 U/YNZE-U61D-2206-HXRG 通过）、状态改走 easytier-cli -o json peer（lat_ms 字符串、本机行取虚拟 IP）、rpc_portal 改命令行 --rpc-portal、发现节点写进 [[peer]]（--external-node 只能一次）、房主静态 ipv4 10.144.0.1 避免独自在线无 IP、刷空房客联机信息端口经本机回环、信息端口/游戏端口用 easytier-cli port-forward add 热加不重启（2.6.4 实测）、每房间独立运行目录、审批/踢出/拉黑改按虚拟 IP 的 EasyTier ACL、重启保留审批名单与信息端口、固定 2.6.4 包 SHA-256、删除旧 8 位邀请码与重复 NetworkSettings、补 peerListUpdated 与 MULTIPLAYER.md 同步｜verify_network 295/295（无 EasyTier 时）；WTFML_ET_RUNTIME 指向 2.6.4 真机冒烟 N99/N99b（建房→房间码→互相发现→信息协议→端口转发→审批 ACL 前后）313/313；check-i18n / 文档链接 / 布局 / test-modules PASS｜真机冒烟用本机两份 EasyTier 2.6.4：node2 发现节点当前 URL 302 后隧道失败（node1 正常），不影响同机冒烟。

2026-12-22｜Implement.md 的 B3（预算可见化与自动追加，PR #474）：有预算的工具每条结果（同步、审批放行、异步完成三个出口）带 `data.budget {tool, used, limit, remaining}`，不限次的工具不带；预算用尽的报错补替代路径（`logs.search` 指向 `artifact.search` 与结果里的 `logArtifactId`，`mods.analyzeCompatibility` 指向 `mods.listIssues` / `mods.dependencyGraph`）；只读工具的 `workflow.requestBudget` 在自动审批与完全访问档自动放行、一次给 2 次，逐项确认与写类工具按请求的次数批｜PR 远程 CI 全绿（plan、repo-rules、ci-app、ci-core、ci-integration、build-and-test）；另在分支上手动触发一次全量（ci-app、ci-core、ci-ui、ci-integration 全模块）同样全绿；本机未跑测试｜执行控制器的权限档由 `AgentController` 同步，缺省按最保守的逐项确认。
2026-12-23｜Implement.md 的 B4（PR #475）：`core.md` 把「Expensive reads have a per-incident budget」压成「`data.budget` shows what is left; spend it on the decisive read」并加一句「日志是英文，用英文关键词搜」；`crash-rescue.md` §5 写 A6 的判读口径 —— `targetSymptomResolved` 是 `symptomKey` 与本次 `failureSignals` 的比对结果、`nonFatalSignals` 是环境噪音、`verificationOverridable` 时只能走 `repair.finish` `allowNonFatal`；`repair-plan.md` 写 A8 的原地重试 —— `transaction_conflict` / `workspaceRegistrationInvalid` / `network_error` / `timeout` 四类失败原样重发同一步最多 2 次，不重交计划也不重新审批｜远程 CI 全绿：PR 检查（plan、repo-rules、build-and-test）通过，另在本分支手动跑一次全量 Windows CI（repo-rules、plan、ci-app、ci-ui、ci-core、ci-integration、build-and-test）全绿，`wtfml.core-agent` 通过；本机未跑构建与测试；占用 core 4087/6144、crash-rescue 8763/10240、repair-plan 9208/10240、常驻组合 5140/8192｜只改 `.md` 的 PR 在 `tools/test-impact.ps1` 里先撞上第 94 行的 `.*\.md$` 跳过规则（排在 `^assets/agent/` 那条之前），PR 自己的检查选不出任何套件（`matrix.suite` 记 skipping），全量那一次是手动触发的；`core.md` 的 `data.budget` 要等 B3（PR #474）合入才有对应字段。
2026-12-23｜B4（PR #475）复核补一句：`crash-rescue.md` §5 把 `targetSymptomResolved` 的取值方向写明（`true` = 事务的 `symptomKey` 已不在本次 `failureSignals` 里），原来那句「tells whether … is still among」没说清 true 指向哪一边｜合并 B1 后 `crash-rescue.md` 8990/10240、`core.md` 4087/6144、`repair-plan.md` 9208/10240，`check-agent-release` PASS；远程 CI 见 PR #475 的检查｜`targetSymptomResolved` 在代码里是 `!anySymptomHit`（`AgentTestLaunchToolEngine::summaryJson()`），提示词里反向读会把「已解决」当成「还在致命信号里」。
2026-12-23｜修智能体提示条（PR #482）：上下文压缩不再盖掉或清掉别的提示；C1-3（E）那条断言失败时逐格报各子条件实测值与 startNewIncident 那一发的结局｜远程 CI 全绿（plan、repo-rules、ci-app、ci-ui、ci-integration、build-and-test），`wtfml.main-window-agent` 的 C1-3（E）由红转绿；本机只做逐文件语法检查与 check-i18n｜dev 基线上这条用例本来就红（零改动的诊断 PR #479 同样红）：九个子条件只有「出定稿通知」不成立，根因是这一轮末尾触发了上下文压缩——`stateChanged(Compacting)` 把提示条改写成「正在压缩上下文…」，`compacted` 收尾又无条件清空，换处置那句被盖掉再清掉。压缩触发本身是产品行为（发送前估算达到输入预算的 85%）。
2026-12-23｜修 #469（PR #481）：确认页先跑只读依赖预检（`PresetModInstaller::setPlanOnly()`：只问平台算依赖闭包，不下载、不落盘、不写执行记录、不拿写锁），必要前置在目标版本上解不开的模组在确认页点名并逐项改选后才放行；依赖闭包校验排在准备目标核心之前；同一实例 + 同一目标 + 同一模组选择的失败结论按方案指纹记住，再次执行先弹上次原因与 reportId；失败文案点名到要改的模组｜远程 CI 全绿（plan、repo-rules、ci-app、ci-core、ci-ui、ci-integration、build-and-test）；本机只做逐文件语法与类型检查与 check-i18n / check-repo-layout / check-doc-links / check-test-modules / check-surface-registry，均 PASS｜首轮 ci-integration 红在 `wtfml.main-window-agent` 的 C1-3（E），那是 dev 基线上本来就红的用例（零改动诊断 PR #479）：由 PR #482 修掉「压缩上下文会盖掉并清空提示条」之后，#481 合入 dev 最新再跑才全绿。
2026-12-23｜修 #466（PR #477）：universal 发行版按**前置项目自己声明的加载器**筛必要前置（不再写死发行版 ID + 主文件哈希），被筛掉的那几条连原因留在计划行详情、任务报告与执行记录；升级评估与计划两层都优先选目标加载器的专用版，批量那一发拿到 universal 时逐项再问一次、问不到沿用批量那条｜远程 CI 全绿（plan、repo-rules、ci-app、ci-core、ci-ui、ci-integration、build-and-test）；本机只做逐文件语法与告警检查（`-Wall -Wextra -Wpedantic -Werror`），未跑构建与测试｜计划层不一起优先选专用版的话，升级预览挑 universal、实际下载挑专用版，会撞上「预览与下载结果不一致」整趟回滚；安装器为 universal 发行版声明的必要前置要问一次项目资料（`fetchProjects`），问不回来按「不知道」处理、一条都不筛。
2026-12-24｜修 #470（PR #480）：模组适配失败报告按模组写条目（`mods/<文件名>`、没选中发行版时用项目键作路径；`reason` 与新增的 `Entry::detail` 给出标题、项目键、选中发行版 ID 与版本号、该版声明的必要前置及其支持的加载器），总括句与备注留在 `failureReason` 不进 `entries`，条目数 = `totalFiles` = `failedFiles`；`PresetModInstaller` 用 `ResourceStore::fetchProjects()` 批量补只有项目号的项目名并写进 `ModInstallRequest::dependencyTitles`；`chooseVersion()` 把「平台没返回任何发行版」「返回了但都不匹配（列出实际支持的加载器与游戏版本）」「查询失败」分开写；`operations.report` 的未完成项原样带出 `detail`｜PR 远程 CI 全绿（plan、repo-rules、ci-app、ci-core、ci-ui、ci-integration、build-and-test）；本机只做逐文件语法编译（`-Wall -Wextra -Wpedantic -Werror`），未跑测试；新增用例（PM15 三条、RO8 四条、预设安装专项六条）在 CI 上全 PASS｜首轮 CI 红在两处编译错误：`Entry::detail` 没有默认初值，现有按四格聚合初始化的调用点（`InstanceFileController`、`InstanceDialogController`）撞 `-Werror=missing-field-initializers`，改成 `= {}` 后通过；首轮 ci-integration 还红在 `wtfml.main-window-agent` 的 C1-3（E）那条断言，与本改动无关（PR #481、#476 与零改动的诊断 PR #479 同样红，根因见 PR #482），等 #482 合入 dev 后合回本分支复跑才全绿。
2026-12-23｜修 #467（PR #478）：加只读 `upgrade.preflight(targetId)` —— 用与执行同一套 `Presets::planModInstall()` 算出目标版本下每个模组的替换发行版与依赖闭包，回 `solvable` / `mods[]` / `dependencies[]` / `unresolved[]`（带原因与可选方案），不下载、不写盘；`mods.listVersions` 与 `mods.resolveCompatibleSet` 加可选 `gameVersion` / `loader`（缺省才用实例当前值）；加 `mods.projectInfo`（项目号 → 标题、slug、支持的加载器与游戏版本）；升级失败交接附上 `upgrade` skill，skill 正文改成先跑预检给出方案再交回向导；`upgrade.inspect` 的兼容性文案与向导默认对齐（`TransferPlanner::upgradeWizardText()`）；平台要求的必需前置把嵌套 JAR 提供的 mod id 计入已满足｜远程 CI 全绿（plan、repo-rules、ci-app、ci-core、ci-ui、ci-integration、build-and-test）；本机只做逐文件语法编译（`-Wall -Wextra -Wpedantic -Werror`），未跑测试｜首轮 CI 红在三处：两个新工具没登记作用域（服务端会话会把它们当会话级工具下发，破坏「整组不可用才合并」）；预检失败那条用例在收尾前把 sink 置了空；`mw_check` 的 HUD 段在默认 32k 窗口下被多出来的那份 skill 顶进自然压缩，压缩投影把被摘要掉的 `play` 正文捡回窗口第一条消息，那一段换成大窗口（压缩本身由 #211 那条钉）。
2026-12-23｜#468（PR #476）：原地升级的完整快照校验改走 `ZipUtil::extractArchivesWithOptions()` 的可信来源开关，不再套外部输入的防炸弹上限（单条 2 GiB、压缩比 10000、整包 16 GiB），解压可取消、不设死限；校验失败按真实原因分四类（解压失败、磁盘空间不足、快照内容与清单不符、原实例在备份期间发生变化）；写进事务记录之前的快照在失败或取消时直接删掉，删不掉时写明体积与位置，启动回收未发布事务时一并删掉它自己打的快照；`InstanceUpgrade::estimateInPlaceSpace()` 在开始前给出磁盘需求与可用空间，不够就拒绝开始｜本机只跑逐文件语法检查与 check-i18n / check-repo-layout / check-doc-links / check-surface-registry / check-agent-release；编译与测试见 PR #476 的远程 CI｜本 PR 原本还带一份智能体提示条修复（压缩上下文会盖掉同一轮里更早的通知），与已合入 dev 的 PR #482 重复，合入时撤掉那一部分，只留 #482 的实现。
2026-12-24｜复核并合入 PR #476、#477、#478、#480、#481：#481 与 #477 直接合入；#480、#478、#476 先把 dev 合回分支、解掉冲突再合入（#480 与 #477 在 `PresetModInstaller` / `ModInstallPlan` / 升级失败报告三处重叠，前置名字改走 `m_titles` 免得被 `resolveNext()` 重填 `dependencyTitles` 抹掉；#476 撤掉与 #482 重复的提示条修复）｜五个 PR 合入前远程 CI 全绿；本机只对 #477、#480、#478、#476 按改动模块跑了测试并各编了一次主程序（#481 未在本机跑）｜dev 上 f5d876be 误删了五条验收流水（#474 / #475 / #482 / #481），已补回；`src/operations/OperationReport.*` 在 `tools/test-impact.ps1` 里没有归类，改到它就选中全量。
2026-12-25｜联机界面：导航轨第 4 项「联机」及会话状态点；组件准备、创建与加入房间、房主与房客、重连、报错、结束各页，网络详情浮层与联机设置子页；`MultiplayerController` 把页面接到 `MultiplayerSessionController`，本地服务端停止时按设置关闭房间，房间开着时退出启动器先确认；设置、智能体、工具箱选项卡序号后移一位｜按模块增量验证 42 项中 40 项通过，`wtfml.ui-language` 与 `wtfml.main-window` 失败：前者仍按五项导航核对，后者按文字找「启动游戏」时先碰到联机页的同名按钮；两处都改在测试代码里，改后连同联机两项与 `wtfml.surface-sweep` 重跑全部通过；`wtfml_desktop_acceptance --multiplayer-shots` 出 53 张样张逐张看过；check-i18n / check-repo-layout / check-doc-links / check-surface-registry / check-test-modules / check-ci-partitions 通过｜会话状态由测试和截图推入，没有起 EasyTier、没有两台机器真实联机；「联机」相关文字的英文译文未补。
2026-12-25｜联机界面返工并接真后端：`RoomInfo` 增加 `hostReady`，共享端口上的服务停了会告知房客、恢复后自动接上；踢出另记引擎节点 id，房客换了虚拟 IP 也挡得住；房客名单不再重复或丢掉房主；房客页不显示其他房客的连接；按钮内边距、分组标题、网络详情底部、确认框与后端句子按主脑意见改；重连倒计时逐秒更新｜两个主窗口各接真会话与真 EasyTier 2.6.4 跑 `--multiplayer-live`，下载组件、批准入房、停服务、换来源、杀引擎重连、踢出、拉黑、重置邀请码、关房、找不到房主全部走通，双方 0 失败；按模块增量验证 42 项过 41 项，`wtfml.ui-multiplayer` 失败是测试自己先找到主页面而不是弹出菜单，改后通过；`wtfml.ui` 不在模块选择里，单独跑出联机设置页漏登记白名单，补上后通过；57 张样张重拍｜两端在同一台机器上，不同网络之间的直连、真游戏进服、陶瓦客户端没有测；英文译文未补。
2026-12-25｜修 #484（PR #486）：服务端内置控制台输出按行解码，新增 `ServerRun::decodeOutputLine()` —— 整行是合法 UTF-8 且含 U+0800 以上字符时按 UTF-8 解，其余按本地代码页解；ZZ5 多字节切断用例改用 UTF-8 字节并补 ZZ5b 五组编码判据｜本机只做逐文件语法编译（`-Wall -Wextra -Wpedantic -Werror`）与临时探针核对，未跑构建与测试；编译与测试见 PR #486 的远程 CI｜GBK 一级汉字里约 18% 的双字节恰好是合法的 UTF-8 双字节序列（「模」C4 A3、「小」D0 A1），只看「合法」会把 GBK 行解成拉丁字符，所以判据带「含宽字符」这一条；整行只有带重音拉丁字母或西里尔字母的 UTF-8 行仍按系统代码页解。
2026-12-25｜修 #471（PR #487）：新增 `src/operations/LauncherCacheJanitor` 盘点并回收 `versions/.wtfml/cache` 里只增不减的四类目录 —— 智能体工作区副本（事务收尾只改登记状态、不删物理目录）、原地升级的回滚材料 `original/` 与 `replaced/`、过期的 UUID 暂存、超出保留条数的旧操作报告；设置「启动器数据 → 游戏目录缓存」列出各类体积、确认后删并报出释放量，回滚材料单独再问一次；启动时那趟保守回收只清事务已结束且超过 7 天的工作区副本和过期暂存，只写日志｜PR #487 远程 CI 全绿（plan、repo-rules、ci-app、ci-core、ci-ui、ci-integration、build-and-test）；本机只做逐文件语法与告警检查（`-Wall -Wextra -Wpedantic -Werror`），未跑构建与测试｜`src/operations/*` 在 `tools/test-impact.ps1` 里没有归类，改到它就选中全量。
2026-12-25｜联机错误码收尾：删掉按中文关键字猜错误码的 classify 与五个从不发出的错误码；引擎起不来或退出按组件在不在报 CoreNotFound / CoreStartFailed，重连次数用完时最后一次是等待超时，房客报 HandshakeTimeout、房主报 RelayUnreachable，换码写盘失败报 Unknown；房主重置邀请码时用 GuestAccess::Reset 与 EndReason::InviteReset 通知房客，结束页写「邀请码已重置」与「需凭新邀请码加入」｜全量按 -BaseRef origin/dev 退回 67 项，测试阶段 900 秒上限截在 63/67（当轮唯一失败 wtfml.core-network 是新加用例等待条件太短，改为分步等待后 469/469），其余已跑 53 项通过；截断后按模块补跑余下 13 项全过，wtfml.ui 3574/3574；check-i18n / check-repo-layout / check-doc-links / check-test-modules / check-surface-registry PASS；主程序 exe 编过；--multiplayer-live 双方 failures=0，样张 build/live6｜全量 67 项在 -TestJobs 2 下超过测试阶段 900 秒上限；-Modules 选四个独立 mw_check 可执行文件时 -NoBuild 会因未构建报 Not Run，去掉 -NoBuild 即可。
2026-12-25｜修联机房客从游戏局域网列表进不了房间：引擎转发口只绑回环、原版按广播源地址（网卡地址）去连。改为启动器监听全部地址的端口 P、只放行本机来源，经 `GameRelay` 转到引擎的随机回环端口；离线房客页不再给直连地址，建房页对开启正版验证的服务端给出说明｜`core-network` 485/485、`ui-multiplayer` 74/74、`multiplayer-window` 50/50；照原版收广播的 Java 探针对着 `verify_network`：修前全部 `Connection refused`，修后连通并收到回显｜**真引擎双端离屏实测当天没跑成**：房客 30 秒找不到房主（`HOST_NOT_FOUND`），修改前的实测工具同样如此，当天 08:12 同一跑法全过，判为组网环境问题，待重跑；真实游戏进服尚未实测
2026-12-25｜联机界面收尾：界面可见处的「联机引擎」「联机运行时」等统一为「联机组件」，改发现节点与正版验证说明，补齐英文；离屏拍英文版面 102 张（暮色雪山 1280、冰川碧湖 960×720，全部状态）｜`core-network` 485/485、`ui-multiplayer` 74/74、`multiplayer-window` 50/50、`ui-language`、`ui-bootstrap` 通过；`check-i18n` PASS，未翻译 0 条｜房主「⋯」菜单固定宽 212 装不下 `Change shared source…`，改为按项放宽，中文菜单区域逐像素不变；真引擎双端未跑；返工：确认框次要与危险按钮只有全局 6px 左右内边距（英文贴边），改挂 `wtfmlRoomy`（16），`ui-multiplayer`、`multiplayer-window`、`ui`、`theme`、`popups` 组 21/21，`wtfml.ui` 3574/3574
2026-12-25｜修「有底色的次要 / 危险按钮文字贴边」：由 `markButton()` 统一给文字钮挂 `wtfmlRoomy`（左右 16），没走过它的约 40 处补挂档；模组页工具栏按宽度退档、预设两处按钮行改折行、账号「添加」与实例「强制单行」那排按宽度单独收窄｜巡检按钮字到边 < 12 px 由 470 降到 34（余下为工具箱面包屑、分组菜单、巡检自搭的复制品、900/960 英文四键一排等）；`test.ps1` 界面相关模块首轮红 3 项（两项是本改动引起、一项是断言与后台图标查询的竞态），修后复跑通过，`wtfml.ui` 通过；三项检查通过｜全局 `padding: 6px` 未动；离屏巡检，未上真桌面
2026-12-25｜修 `wtfml.main-window` 的时序竞争：开实例设置时后台的图标反查与更新检查共用 `version_files` / `fingerprints`，T32.4、T32.6、T32.7 记请求次数起点前改为等反查线程结束（`waitForIconLookup`），不靠固定时长｜只改测试；断言前临时加 1 秒等待，旧写法 T32.7 红（反查 8→9，CF 8→9），新写法 T32 一节 66/66；整套 `wtfml.main-window` 本机通过（251.86 秒）｜云端 51845817729 只红这一条，产品行为没有错
2026-12-25｜Win11 窗口左右下的 1px 亮边：平时把非客户区四边全收（`ui/WindowChrome` 自己算 WM_NCCALCSIZE），左右下三边改由 WM_NCHITTEST 在窗口内认缩放边（上沿缩放边的一半宽），最小 / 最大尺寸与 DPI 缩放尺寸按无边框自己回；最大化仍留系统边框，Win10 不动｜设置页、亚克力 / 云母 / 风景 × 深浅六档从桌面拷真实像素（125% 缩放，窗后垫彩图）：最外 1px 与里面的最大通道差中位 修前 4–179、修后全为 0；真 exe 八向命中、改大小、最小化还原、最大化还原位置大小原样；`test.ps1 -Modules ui,window` 通过，window-chrome 新增客户区铺满、三边命中、重开不漂、最大化往返几组｜DWM 的可见边 = 客户区外扩 1px 再夹在窗口矩形内，剩 1px 边框都还会画；`DWMWA_ALLOW_NCPAINT` 自涂会让整圈边框露出来、圆角消失；从最大化还原时 Qt 还拿最大化的边距校正最小尺寸，接近最小宽的窗口会被撑大一圈，所以还原那一下的 WM_WINDOWPOSCHANGING 与 WM_GETMINMAXINFO 自己回
