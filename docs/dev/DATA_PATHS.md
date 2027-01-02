# 输出文件路径总表

给需要排查启动器落盘位置、备份与清理数据、或新增写盘功能的人看：这里列出本程序所有固定输出路径、它们归哪一类、以及路径的唯一出处（`src/util/AppPaths.hpp`）。用户导出或临时文件也在最后列出。

## 1. 三个根目录

| 根 | 默认位置 | 说明 |
| --- | --- | --- |
| 游戏目录 | `<exe 所在目录>/.minecraft`，可在「游戏文件夹」列表里切换 | 只放游戏本体需要的东西和跟着某个实例走的启动器元数据 |
| 启动器目录 | `<exe 所在目录>/WTFML` | 跨游戏目录共用：日志、下载的 Java、皮肤缓存、任务账本、下载恢复记录、实例分组与收藏、最近游玩、更新忽略/固定 |
| 启动器按游戏目录数据根 | `<当前游戏目录>/versions/.wtfml` | 跟随当前游戏目录保存的预设、缓存、备份和事务记录；点开头的目录，版本扫描忽略它 |

路径统一由 `src/util/AppPaths.hpp` 计算，调用方不要自己拼。`%LOCALAPPDATA%\WTFML` 是启动器级本地数据目录，与游戏目录无关。

## 2. `<exe 所在目录>/WTFML`

| 路径 | 内容 |
| --- | --- |
| `logs/wtfml.log` | 启动器本次启动日志，每次启动时轮转，保留最近 10 份旧档 |
| `logs/wtfml-YYYYMMDD-HHmmss.log` | 上一次启动日志轮转存档，保留最近 10 份 |
| `logs/wtfml-download.log` | 下载诊断明细（`WTFML_DIAG_DOWNLOAD` 构建或 `WTFML_DOWNLOAD_DEBUG=1` 时启用，每次启动截断） |
| `java/<主版本>/` | 启动器下载或管理的 Java 运行时 |
| `skins/` | 玩家皮肤与披风缓存：`profile-<uuid>.json`、`capes-<uuid>.json`（披风列表：版本号与 id、别名、地址、当前标记，不存令牌）、`<url sha1>.png`、`default-<uuid>-<版本>-<贴图>.png` |
| `skins/manual-<账号键>.png`、`skins/manual-<账号键>.txt` | 离线账号的手动皮肤副本和模型设置。删除账号默认保留，可勾选同时移除 |
| `wtfml.tasks` | 任务中心任务历史账本（最近 50 条已完成任务） |
| `wtfml.download-recovery` | 直链下载暂停/恢复执行记录（DPAPI 密文，最多 64 条） |
| `wtfml.folders` | 实例分组与收藏（组、归属、展开/置顶/愚人节迁移标记）；跨游戏文件夹共用 |
| `wtfml.history` | 最近游玩记录与累计游玩时长；跨游戏文件夹共用 |
| `wtfml.updates` | 忽略/固定模组更新的记录；跨游戏文件夹共用 |
| `wtfml.game-sessions` | 运行中游戏会话的账（进程号、进程创建时间、实例、身份、游戏目录、实际启动的程序；带模组启动的那几份另有一栏 `environment`，是那一趟环境变量的 DPAPI 密文 base64，明文令牌不落盘）。启动器关掉后游戏还在跑时，重开靠它接回；对不上的记录在重开或切目录时当场清掉 |
| `update/state.json` | 启动器自动更新的记录：已下好的版本、待确认的版本与启动次数、换回提示、坏版本 |
| `update/staged.exe` | 已下好并通过自检、等退出时替换的新程序；依次套用几份补丁的途中是中间版本，没做完就删 |
| `update/package.bin`、`update/parts/`、`update/unpacked/` | 下载中的更新包、分段缓存与解压目录，用完即删 |
| `update/update.lock` | 替换与启动确认期间的互斥锁 |
| `download-batches/<uuid>.receipt` | 可恢复下载批次记录（最多 64 份，DPAPI 密文） |

自动更新还会在程序旁边放两个临时文件：`<程序名>.exe.old` 是换下来的旧版，新版正常显示 5 秒后删除；`<程序名>.exe.bad` 是换回时挪开的新版，旧版启动时删除。

## 3. 游戏目录

游戏本体与模组会读写的目录，启动器只按游戏规则读写：

- `versions/<实例 id>/`：版本 JSON、客户端 JAR、实例的 `mods/`、`config/`、`saves/`、`logs/`、`crash-reports/`、`resourcepacks/`、`shaderpacks/`、`options.txt` 等；
- `libraries/`、`assets/`（含 `assets/asset_director/`、`assets/indexes/`、`assets/objects/`）；
- `servers/<服务端 id>/`：服务端工作区与 `.wtfml-server` 元数据；
- `crash-reports/`、`replay_recordings/`：游戏或模组自己写的共享目录。

启动器在实例目录里附带的文件（跟着该实例走）：

| 路径 | 内容 |
| --- | --- |
| `versions/<id>/wtfml.meta` | 实例显示名、稳定 id、加载器信息、按实例的 Java/内存/窗口设置、追加 JVM 参数（`jvmArgs`）和游戏参数（`gameArgs`）、自定义图标标记与跳过 Java 提醒开关 |
| `versions/<id>/icon.png` | 用户给实例挑的本地图标 |
| `versions/<id>/wtfml.cover.png` | 整合包封面缓存 |
| `versions/<id>/wtfml.importing` | 正在安装/导入的标记（含来源类型与清单指纹） |
| `versions/<id>/wtfml.import-report.json` | 整合包导入结果与缺项报告 |
| `versions/<id>/wtfml.import-ready.json` | 导入完成凭据（文件大小与 SHA-1 清单） |
| `versions/<id>/wtfml.datapacks` | 数据包预设待应用清单 |
| `versions/<id>/.wtfml-preset-downloads/` | 预设模组下载暂存（按 SHA-1 去重） |
| `versions/<id>/wtfml.preset-mod-install.json` | 预设模组安装执行记录 |
| `versions/<id>/wtfml.preset-apply.json` | 本地预设应用报告 |
| `versions/<id>/wtfml.update-changes.json` | 实例升级核心/模组变更明细（保留最近 20 趟） |
| `versions/<id>/wtfml.upgrade-history.json` | 该实例的升级历史 |
| `versions/<id>/.wtfml/pack-source/` | MultiMC/Prism 导入时保留的 `mmc-pack.json`、`patches/`、`instance.cfg` 等原包信息 |
| `versions/<id>/natives/.wtfml-natives-ok` | natives 解压完成标记 |
| `versions/<id>/*.wtfml.lock` | 资源包顺序等配置文件的短暂互斥锁 |

`versions/.wtfml-staging/<uuid>/` 是复制实例时的同卷暂存目录，成功后改名为正式实例。

## 4. `<当前游戏目录>/versions/.wtfml`（按游戏目录的启动器数据）

| 路径 | 内容 |
| --- | --- |
| `presets/` | 本地预设库：`index.json`、`<预设 id>/manifest.json`、`<预设 id>/files/`、`drafts/`、`backups/<实例 id>/`、`.preset-summaries.json` |
| `cache/agent-workspaces/<工作区 id>/` | 智能体测试启动/修复事务的隔离实例副本；登记与日志在 `%LOCALAPPDATA%\WTFML\agent\workspaces` |
| `cache/ascii/<实例 id 哈希>/` | Java 8 的 ASCII 路径别名（`game`、`natives` 为目录联接，`jars/` 为硬链接，必须与游戏目录同卷） |
| `cache/backups/worlds/` | 用户创建的世界备份 ZIP（清理缓存不碰） |
| `cache/backups/instances/` | 用户创建的实例快照 ZIP（原地升级前完整快照与还原前的安全快照也在这里） |
| `cache/backups/files/<备份 id>/` | 智能体写入/修复/安装前的文件级备份（`wtfml-backup.json` + 文件） |
| `cache/config-backups/<实例 id>/<时间戳>/` | 配置文件保存前的原文件备份（每个文件保留最近 20 代） |
| `cache/icons/` | 资源项目图标与 `*.meta` 凭据缓存 |
| `cache/instance-icons/<实例 id sha1>.json` | 实例模组身份反查缓存 |
| `cache/installers/` | Forge / NeoForge / OptiFine 安装器与映射缓存 |
| `cache/instance-upgrades/<事务编号>/` | 原地升级事务：`journal.json`、`original/`、`replaced/` 等 |
| `cache/instance-upgrades/core-staging/<uuid>/` | 实例升级/换加载器时准备目标核心的暂存（含 `wtfml.staged-core.json`） |
| `cache/loader-work/<uuid>/` | 外部加载器安装器隔离工作区 |
| `cache/modpacks/` | 从下载页下回来的 `.mrpack` 中转文件、包装包 |
| `cache/operation-reports/<uuid>.json`、`<uuid>.json.failure.txt` | 可续文件操作报告与失败说明 |
| `cache/operation-staging/<uuid>/` | 文件操作暂存（整合包适配替换等） |
| `cache/preview-resources/java-1.21.4-client.jar` | 纹饰预览的官方客户端缓存 |
| `cache/resource-install-records/<安装 id>.json` | 无界面资源安装记录（供撤销） |
| `cache/resource-pack-backups/<实例 id>/` | 资源包启用顺序修改前的备份 |
| `cache/restore-transactions/<uuid>.json`、`.lock` | 还原/人工恢复事务记录；`replaced/` 与 `original/` 由事务使用 |
| `cache/restore-reviewed/<uuid>.json` | 已人工核对归档的恢复事务记录 |
| `cache/servers/<地址 sha1>.json` | 服务器列表测速结果缓存 |
| `cache/staging-records/<uuid>.json`、`.lock` | 备份/还原临时暂存的所有权登记 |
| `cache/theme/<槽位>.png`、`.jpg` | 用户选择的主题背景图（缩放后缓存） |
| `cache/update-rollback/<实例 id>/` | 实例资源更新的回滚点与原件 |
| `cache/world-backups/<格子名>/<时间戳>/level.dat` | 世界设置保存前自动保留的 `level.dat`（每个世界保留最近 20 代） |

首次读取任务账本和直链下载恢复记录时，如果启动器目录里还没有对应文件，程序会检查默认游戏目录中的 `wtfml.tasks` 和 `wtfml.download-recovery`。通过格式和路径检查的记录会另存到启动器目录，旧文件保留。恢复的下载需要用户点击继续。

Java 扫描也检查默认和当前游戏目录中的旧 `java/` 目录。只读取随附的 `release` 文件识别版本，不移动运行时。自动选择优先使用已有的同版本运行时。

旧版本留在 `.minecraft` 根目录下的 `logs/wtfml.log`、`cache/`、`skins/`、`presets/`、`wtfml.folders` 和旧版按游戏目录保存的 `versions/.wtfml/wtfml.folders`、`wtfml.history`、`wtfml.updates` 不再读写，也不会自动搬走。

`cache/agent-workspaces`、`cache/instance-upgrades/<事务号>/original|replaced`、`core-staging` / `loader-work` / `operation-staging`、`cache/operation-reports`、`cache/backups/instances` 与 `cache/backups/files` 由 `src/operations/LauncherCacheJanitor` 盘点：设置「启动器数据 → 游戏目录缓存」手动清；启动时那趟保守回收只清事务已结束且超过 7 天的工作区副本、过期暂存，以及「自动清理旧备份」开着时程序自己创建且超过 7 天的实例快照与 Files 备份。

## 5. `%LOCALAPPDATA%\WTFML`

| 路径 | 内容 |
| --- | --- |
| `agent/sessions/` | `<id>.meta.json` 保存元数据，正文为 `<id>.json` 或 `<id>.enc`。`.recovery/<id>/<时间戳>/` 内含 `meta.json` 和对应正文，保留最近 3 份 |
| `agent/attachments/<会话 id>/<附件 id>.img` | 图片及文本共用此扩展名。按写入时的开关存明文或 DPAPI 密文，读取时识别文件内容 |
| `agent/artifacts/<会话 id>/` | 智能体工具产物（`<id>.meta.json`、`<id>.enc`） |
| `agent/backups/maintenance/` | 旧版智能体维护备份（只读兼容） |
| `agent/workspaces/<工作区 id>.json`、`<工作区 id>/logs/` | 智能体工作区登记与测试启动日志 |
| `agent/transactions/` | 智能体修复/加载器事务（`journal.json`、`diffs/`、`backups/`、`audit.json`、`installs/`、`snapshots/`） |
| `agent/repair-cases/` | 本地修复病例库（默认关闭；`<id>.json`） |
| `agent/staging/` | 模组下载与二分的暂存区 |
| `agent/mcp/` | MCP 服务器配置与信任记录（`servers.json`、`confirmations.json`） |
| `agent/logs/<会话 id>.log` 和 `.log.1` | 会话过程日志，超过 8 MB 轮转一份旧档。加密会话的新消息正文只记摘要，日志本身是明文 |
| `agent/cache/<会话 id>/nested/<sha1>.json` | 嵌套 JAR 扫描缓存，按会话隔离 |
| `authlib-injector/authlib-injector-<版本>.jar` | 第三方认证启动器 Agent 固定版本 |
| `bridge-mod/index.json` | WTFML Bridge 模组的清单，从 GitHub Release 取来、校验通过才写（`QSaveFile`） |
| `bridge-mod/wtfml/<制品>/<哈希前 8 位>/<制品>-<哈希>.jar` | WTFML Bridge 模组的 jar，按清单从 GitHub Release 下载后摆成 Maven 目录（启动时自动带上） |
| `cache/range-downloads/<哈希>/` | 断点续传分段缓存（`manifest.json`、`part-N.bin`、`lock`、`management.lock`） |
| `mod-map.json`、`mod-map-project-urls.json` | 本地可选的模组名称/平台映射扩展表 |
| `cache/wtfml-directory-<sha256>.lock` | 系统临时目录不可写时，目录会话锁的兜底位置 |

## 6. 注册表、系统临时目录与用户选择位置

| 位置 | 内容 |
| --- | --- |
| `HKCU\Software\WTFML` | 启动器设置、账号表与加密凭据（QSettings 实际键为 `HKCU\Software\WTFML\WTFML`）；令牌与下载恢复记录用 Windows DPAPI 加密。Java 版权益验证结果 `java_entitlement_verified` 随 Minecraft 凭据和对应 UUID 的账号记录加密保存，地区设置不另存 |
| `%TEMP%\wtfml-directory-<sha256>.lock` | 数据目录会话锁（默认位置；同一游戏目录或启动器目录只允许一个窗口） |
| `%TEMP%\wtfml-*.tmp` / `wtfml-entry-*` / `wtfml-entries-*` / `wtfml-ziptable-*` | 压缩包读取、NBT 读取等的一次性临时文件，正常结束即删除 |
| 用户选择的导出路径 | 启动脚本、错误报告、日志导出、主题、旗帜设计、整合包导出等由文件对话框决定，不固定 |

## 7. 验证与口径

- `tests/core_modules/AgentPathLayoutTests.cpp` 在 `setLauncherDataRootOverride()` 下核对启动器目录布局与 `%LOCALAPPDATA%\WTFML` 布局。
- 测试入口设置 `wtfml.testLegacyLauncherPaths` 时，`AppPaths` 把上述启动器路径退回旧的 `<当前游戏目录>/...` 布局，只用于让既有测试夹具逐格对照旧路径；产品进程不设置该属性。
- 新增固定输出路径时，先在 `AppPaths` 加函数并写进本表，再让调用方使用；临时文件使用 `QTemporaryDir` / `QSaveFile` / `QDir::tempPath()`，不落到游戏目录根下。
