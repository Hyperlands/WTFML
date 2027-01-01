# 文档索引

仓库根目录的 [README.md](../README.md)（英文）与 [README.zh-CN.md](../README.zh-CN.md)（中文）是给玩家看的介绍页（下载、特点、截图）。构建、运行、目录结构见 [dev/BUILDING.md](dev/BUILDING.md)。其余文档都在 `docs/` 下：

- 顶层：产品约定总账 [FEATURES.md](FEATURES.md)、未完成工作 [ROADMAP.md](ROADMAP.md)。
- [features/](features/)：各功能的约定、设计与现行边界。
- [dev/](dev/)：开发者手册（构建、测试、性能、重构、工具用法、注释与界面文案规范）。
- [archive/](archive/)：一次性的验收、审查、计划记录。数字和结论是当时的快照，当前行为以 `features/` 与 [FEATURES.md](FEATURES.md) 为准。
- 贡献与 agent 规则：根目录 [AGENTS.md](../AGENTS.md)（目录布局、文档规则、写作口吻、提交与验证），`CLAUDE.md`、`GEMINI.md` 只指向它；布局由 `tools/check-repo-layout.ps1` 检查，CI 里与 `check-doc-links.ps1` 一起跑。

## 顶层

| 文档 | 内容 |
| --- | --- |
| [FEATURES.md](FEATURES.md) | “现在仍然成立”的行为、硬约束、数据约定、验证边界总账，按功能分节，不记流水 |
| [ROADMAP.md](ROADMAP.md) | 主计划：正式版前必须、进行中、下一步、暂缓与移出计划、约束 |

## features/ 功能约定与设计

| 文档 | 内容 |
| --- | --- |
| [AGENT.md](features/AGENT.md) | 智能体（Agent）现行规范：模式、工具与上限、工作流、MCP、审批与外发、存储、提示词、测试与待人工验证；日期流水与事故复盘的原文见 [AGENT_HISTORY](archive/AGENT_HISTORY.md) |
| [ANVIL_ASSISTANT.md](features/ANVIL_ASSISTANT.md) | 附魔助手：在工具箱按物品类型、已有附魔与铁砧次数录入材料与目标，怎么看懂算出来的顺序与次数 |
| [DAILY_QUOTE.md](features/DAILY_QUOTE.md) | 主页「每日一言」：句子从哪三个站来、按日期定语种、限长与回退、字体选择、开关与隐私 |
| [DIRECTORY_SESSION_LOCK.md](features/DIRECTORY_SESSION_LOCK.md) | 同一数据目录只允许一个窗口：锁的实现、目录/文件被占用、写入口审计、复制实例先暂存后发布、破坏性操作矩阵 |
| [HIGH_SPEED_DOWNLOAD.md](features/HIGH_SPEED_DOWNLOAD.md) | 高速下载：暂停/显式继续/跨进程恢复、分段与限速、本机文件复用、速度与剩余时间 |
| [HUD.md](features/HUD.md) | HUD 小窗形态：打开与切换、胶囊输入条与浮层、实例列表、登录、位置与置顶、托盘与限制 |
| [MULTIPLAYER.md](features/MULTIPLAYER.md) | 联机：EasyTier 接入与 Scaffolding 兼容层、房间码、状态来源、无网卡端口转发、认人与准入、设置与未覆盖项 |
| [MODPACK_IMPORT.md](features/MODPACK_IMPORT.md) | 整合包导入的支持范围与安全边界：声明式启动补丁（GTNH）、MCLib AssetDirector 首启资源预取、缺项报告 |
| [MOTION.md](features/MOTION.md) | 减少动态效果的入口、偏好和过渡动画收尾规则 |
| [PRESETS.md](features/PRESETS.md) | 实例预设的使用方式与边界：清单校验、综合预设投影、模组执行保护、查询/确认/恢复 |
| [INSTANCE_UPGRADE.md](features/INSTANCE_UPGRADE.md) | 实例版本更新：向导、模组适配替换/声明覆盖、两种模组判断分开显示、原地升级与回滚的数据保护 |
| [LAUNCHER_UPDATE.md](features/LAUNCHER_UPDATE.md) | 启动器自动更新：检查、补丁与整包、自检、退出时替换、换回，发布文件格式，怎么加线路和本机测 |
| [JAVA_MANAGEMENT.md](features/JAVA_MANAGEMENT.md) | Java 发现与额外扫描目录、运行时下载来源（Temurin / Zulu / GraalVM CE / EE）、垃圾回收器与 JVM 参数 |
| [UPGRADE_ACCEPTANCE.md](features/UPGRADE_ACCEPTANCE.md) | U8 真机验收清单：1000×750 布局、兼容性弹窗、ACL/占用/空间、取消重入中断、历史回滚 |
| [MANUAL_RECOVERY.md](features/MANUAL_RECOVERY.md) | 人工恢复目录：用旧目录替换当前目录的入口、事务登记、运行状态检查 |
| [SERVER_SETTINGS.md](features/SERVER_SETTINGS.md) | 服务端设置：新建与识别已有服务端目录、概览/控制台/启动设置/世界与玩家/内容管理/维护各页怎么用，升级副本与迁移包 |
| [SECURITY_BOUNDARIES.md](features/SECURITY_BOUNDARIES.md) | 外部输入路径/图片/脚本边界，以及智能体网络、凭据、外发脱敏、文件工具与备份边界 |

## dev/ 开发者手册

| 文档 | 内容 |
| --- | --- |
| [BUILDING.md](dev/BUILDING.md) | 构建（动态 / 静态单文件）、跑起来之后数据与日志在哪、源码目录结构、开发与验证的常用命令 |
| [DATA_PATHS.md](dev/DATA_PATHS.md) | 所有固定输出文件路径总表：`WTFML/`、游戏目录、`versions/.wtfml/`、`%LOCALAPPDATA%\WTFML`、注册表与临时文件 |
| [AGENT_AUTONOMY.md](dev/AGENT_AUTONOMY.md) | 智能体自主修复（Stage 5）开发记录：S5.0–S5.7 已完成，代码位置、数据目录、未做项与复跑命令；现行行为见 [AGENT](features/AGENT.md) |
| [COMMENT_STYLE.md](dev/COMMENT_STYLE.md) | 注释规范：写“为什么/约束”、不写“做了什么”；文件头、行内、类注释、TODO/FIXME/NOTE、正反例 |
| [TESTING.md](dev/TESTING.md) | 测试怎么跑：`tools/test.ps1` 14 个套件、`ctest --preset`、CI 分片、超时与环境变量、模块与夹具边界、新增用例约定、Agent 套件、未覆盖项；日常看效果用 `tools/dev-build.ps1` / `tools/dev-run.ps1` |
| [I18N.md](dev/I18N.md) | 界面英文：翻译文件与构建管线、怎么刷新 .ts、不翻标记、守卫 `tools/check-i18n.ps1`、测试为什么钉 zh_CN |
| [UI_COPY.md](dev/UI_COPY.md) | 界面文案规范：口吻与原则、按钮/标题/说明/错误/空状态/占位/悬停的写法、中英术语对照表 |
| [MCMOD_MAPPING.md](dev/MCMOD_MAPPING.md) | 模组中文名映射表的清单、离线缓存、低频联网和字段核对 |
| [PERFORMANCE.md](dev/PERFORMANCE.md) | 性能基线：构建耗时、启动/就绪、CI 分片缓存、界面交互与并发下载的量法与数字 |
| [REFACTORING.md](dev/REFACTORING.md) | 当前代码布局速览（主窗口/页面/控制器/下载与版本管理怎么拆的）、按状态所有权拆分的依据与新增文件规则、拆分历史附录 |
| [UI_MODERNIZE.md](dev/UI_MODERNIZE.md) | `tools/ui_modernize.py` 用法：audit/apply/verify、`ui-modernize.json` 配置档、截图迭代法 |
| [RELEASE_NOTES.md](dev/RELEASE_NOTES.md) | 发版说明中英两段的格式、dev 英文更新汇总怎么写、两者怎样自动发到 Discord、自查命令 |
| [NETWORK_DIAGNOSTICS.md](dev/NETWORK_DIAGNOSTICS.md) | `WTFMLNetworkDiag.exe` 的测试员用法（`package.ps1` 会把它复制成压缩包里的“使用说明.md”，文件名不能改） |

### dev/perf-notes/ 性能专项记录

性能专项记录，数字是写成当日的快照；量法与现行基线看 [PERFORMANCE.md](dev/PERFORMANCE.md)。

| 文档 | 内容 |
| --- | --- |
| [REQUEST_BUDGETS.md](dev/perf-notes/REQUEST_BUDGETS.md) | 元数据请求的并发名额（`RequestBudget::ControlGet`，4 个）与截止：渠道 × 名额 × 截止表（不是耗时预算） |
| [MAIN_THREAD_STALLS.md](dev/perf-notes/MAIN_THREAD_STALLS.md) | 主线程卡顿：探针采栈、`symbolize-stalls.ps1`、已量到的卡顿、起线程偶尔要 3 秒、后台加载时界面响应 |
| [PRESET_LIST_IO.md](dev/perf-notes/PRESET_LIST_IO.md) | 预设列表读盘：摘要缓存、并行冷读、盘上摘要、热缓存让 A/B 空转的坑 |
| [LIST_PAINT.md](dev/perf-notes/LIST_PAINT.md) | 大列表首绘/重列/滚动、先排 item 后挂控件、现行分帧建行、反选批量选择 |
| [RECOVERY_PERFORMANCE.md](dev/perf-notes/RECOVERY_PERFORMANCE.md) | 恢复与续装的响应性：九步后台化（校验、快照、接续、恢复记录） |
| [RELEASE_SIZE.md](dev/perf-notes/RELEASE_SIZE.md) | 发布体积：去符号 / `-Os` / LTO 实测、`prepare-release-copy.ps1` |
| [AGENT_STAGE4.md](dev/perf-notes/AGENT_STAGE4.md) | 智能体性能基线（Stage 4）：核心层与智能体页的本机测量、流式更新的合并窗口、未测量项 |
| [AGENT_CRASH_RESCUE.md](dev/perf-notes/AGENT_CRASH_RESCUE.md) | 崩溃急救模型评测：R19c 的单用例试跑、双模型基线、R16 十轮缓存对照与 R23 三十例验收，附基线 JSON |
| [ITEM_ICONS.md](dev/perf-notes/ITEM_ICONS.md) | 物品图标（`ItemIcons`）：二十个物品、一百个模组 jar 的 `load()` 耗时与量法，真素材总图清单 |

## archive/ 一次性记录（归档）

| 文档 | 内容 |
| --- | --- |
| [ACCEPTANCE_LOG.md](archive/ACCEPTANCE_LOG.md) | 验收流水 2026-10-25 起：大实例/USB HDD/VHD 满盘/权限与事务、服务端与下载恢复、P1 收尾、11-09 真机（6508/6508、1 GiB 升级）、Agent G1A/G1B 与待复核的网络错误项 |
| [TEST_RUN_HISTORY.md](archive/TEST_RUN_HISTORY.md) | 测试运行流水 10-24 起：日期｜套件｜结果｜备注，真机/实网验收表与保留的失败记录 |
| [REVIEW_LOG.md](archive/REVIEW_LOG.md) | 审查与计划复核流水：补充设计稿校正、项目检查与 UI 统一、实例文案复核、11-05 复核（服务端默认值回归已修）、11-09 状态 |
| [AGENT_HISTORY.md](archive/AGENT_HISTORY.md) | 智能体历史：Auto-safe 与启动游戏两次产品决定的日期与改动、r138 复盘、Stage 5 与修复病例库的交付时间；现行规范见 [AGENT](features/AGENT.md) |
| [NAV_AND_META_AUDIT.md](archive/NAV_AND_META_AUDIT.md) | 导航与元数据收口：`execPage()` 迁到 `OverlayHost::showPage()`、后台同步等待盘点、`wtfml.meta` / `.wtfml-server` 读写者与判据 |
| [ROADMAP_ARCHIVE_20261105.md](archive/ROADMAP_ARCHIVE_20261105.md) | 11-05 清理前主计划的压缩快照：保留旧编号、P2/P3 完成流水与实测数字 |
| [ROADMAP_ARCHIVE_20261201.md](archive/ROADMAP_ARCHIVE_20261201.md) | 12-01 重写前的主计划全文：验收杂项、P2/P3 与智能体 R14–R22 原文 |
| [PLAYER_SIMULATION_PLAN.md](archive/PLAYER_SIMULATION_PLAN.md) | 玩家路径模拟：隔离与预算、场景与覆盖、11-06 真实跑结果与未覆盖项 |
