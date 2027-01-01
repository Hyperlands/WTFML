# 测试与验证

给改代码的人看：怎么在本机跑测试、CI 怎么分片、测试代码放哪、新增用例守什么约定。前半（到「新增测试约定」）是操作手册，后半是专项说明和已知问题。逐轮的通过数流水在 [TEST_RUN_HISTORY.md](../archive/TEST_RUN_HISTORY.md)，性能基线在 [PERFORMANCE.md](PERFORMANCE.md)。

## Linux 回归入口

在 Ubuntu 24.04 终端运行下列命令。Qt 安装位置按本机填写，运行测试前先构建对应目标。

```bash
cmake --preset linux-verification -DCMAKE_PREFIX_PATH=/opt/Qt/6.10.1/gcc_64
cmake --build --preset linux-verification --target verify_activity ui_check_ui_refresh ui_check_daily_quote --parallel
ctest --preset linux-verification -R '^wtfml\.(core-activity|ui-refresh|ui-daily-quote)$'
```

进行发布前全量验证时，先构建验证目录的全部目标，再通过 PowerShell 7 运行非视觉套件。账号及智能体加密回归需要独立 D-Bus 会话与测试密钥环。Linux CI 在 Ubuntu 24.04 上创建隔离目录并运行全套测试。

```bash
cmake --build --preset linux-verification --parallel
test_root="$(mktemp -d "$PWD/build/tmp-WTFML-linux-tests.XXXXXXXX")"
export HOME="$test_root/home" XDG_CONFIG_HOME="$test_root/config" XDG_DATA_HOME="$test_root/data"
export XDG_CACHE_HOME="$test_root/cache" XDG_RUNTIME_DIR="$test_root/runtime"
export TMPDIR="$test_root/tmp" WTFML_TEST_TEMP="$test_root/tmp" QT_QPA_PLATFORM=offscreen
install -d -m 700 "$HOME" "$XDG_CONFIG_HOME" "$XDG_DATA_HOME" "$XDG_CACHE_HOME" "$XDG_RUNTIME_DIR" "$TMPDIR"
dbus-run-session -- bash -ec '
  printf "temporary-test-keyring\n" | gnome-keyring-daemon --unlock --components=secrets >/dev/null
  pwsh -NoProfile -File tools/test.ps1 -BuildDir build/linux-verification -Suite full -NoBuild
'
```

Windows 原生窗口探针和 DPAPI 测试在 Windows 上运行。Linux 的 UI 测试覆盖自绘标题栏按钮、缩放热区及字体回退。Linux 桌面首启使用仓库 `build/` 下的隔离验收配置，分别验证 `offscreen`、`xcb` 和 `wayland` 平台插件。

## 五分钟上手

环境：Windows、PowerShell 7、CMake、MinGW 13.1 和 Qt 6.10.1 的 `bin` 在 `PATH` 里。新建构建目录时脚本会按本机 Qt 布局自己补编译器和 Qt 前缀（见 [BUILDING](BUILDING.md)「两台机器的 Qt 布局」）。在仓库根目录运行：

```powershell
./tools/test.ps1 -BaseRef origin/Linux             # 按改动选模块：比较 origin/Linux...HEAD，并合并未提交/未跟踪文件（平时往 Linux 提交用这条）
./tools/test.ps1 -Suite quick                      # 固定的快速专项（16 项）
./tools/test.ps1 -Suite full                       # 全部非 visual 测试（推 main 之前跑）
./tools/test.ps1 -Suite full -ListOnly             # 只列测试，不构建、不执行
./tools/test.ps1 -Suite quick -NoBuild             # 用现有二进制跑，不保证对应最新源码
```

默认构建目录 `build/verification-mingw13`，首次按 `verification` preset 配置；已有目录沿用它自己的配置，不会换编译器。脚本构建前会强制结束正在运行的 `WTFMinecraftLauncher`（`-NoBuild` / `-ListOnly` 不会）。失败时看 `build/test-runs/<时间>-<随机号>/` 里的日志，控制台只显示末尾摘要。

### 日常看效果

改完代码只想看界面，不跑测试：

```powershell
./tools/dev-build.ps1      # 增量编 build/verification-mingw13 的 exe，并行度默认 CPU 核数减 2（-Jobs 覆盖）
./tools/dev-run.ps1        # 用动态 Qt 起 exe，不阻塞终端；打印 exe 路径与 PID
```

exe 在 `build/verification-mingw13/WTFMinecraftLauncher.exe`，改完代码重跑 `dev-build.ps1` 即可。两个脚本自己把 Qt 的 `bin` 与 MinGW 13.1 的 `bin` 前置进 PATH、设 `QT_PLUGIN_PATH`，路径读构建目录的 `CMakeCache.txt`，读不到用本机默认；目录不存在时 `dev-build.ps1` 按 `verification` preset 配置一次（带 `-DWTFML_BUILD_NETWORK_DIAG=ON`）。有 `ctest`/`mw_check`/`ui_check` 在跑时它拒绝构建，`-Force` 跳过；两个脚本都支持 `-DryRun` 只看命令。

### 套件

`tools/test.ps1 -Suite <名>` 共 14 个套件：

| 套件 | 选到的测试 |
| --- | --- |
| `affected`（默认） | `tools/test-impact.ps1` 算出的模块（见「按改动选择模块」），排除 `visual` 标签；只改文档则跳过构建和测试 |
| `quick` | `test-runner`、`test-modules`、`java-manage`、`mod-action-panel`、`workspace`、`activity-selection`、`theme`、`ui-refresh`、`install-layout`、`lifecycle`、`toolbox-polish`、`toolbox-layout`、`armor-trim`、`core-agent`、`ui-agent`、`main-window-agent` |
| `full` | 全部非 `visual` 测试 |
| `core` | `core` 标签：核心基线 + 14 个核心分片 + 引导检查 |
| `window` | `main-window`、`main-window-agent`、`window-chrome`（真 windows 平台插件，窗口摆屏外不激活：WM_NCHITTEST、系统标题栏、原生子窗口、隐藏再显示） |
| `java` | `java-manage` |
| `mods` | `mod-action-panel`（模组操作栏、迁移与依赖检查） |
| `upgrade` | `instance-upgrade`（原地升级、完整快照、故障回滚）；只构建独立的 `mw_check_instance_upgrade` |
| `network` | `download-retry`、`high-speed-download`、`segmented-download`、`segment-install`、`preset-install`、`network-diag`；本机可控服务器，不访问外网 |
| `visual` | `visual` 标签：完整历史 UI（`wtfml.ui`） |
| `ci-app` / `ci-core` / `ci-ui` / `ci-integration` | 各自分片标签的非 visual 测试，CI 用，见「CI 分片」 |

`high-speed-download` 的跨进程恢复用例等待子进程中的下载任务进入终态。父进程继续提供本地 HTTP 响应，并以 60 秒为子进程启动和恢复的总上限。成功时同时核对退出码与完整文件内容。

`-Modules <名,…>` 只能配 `affected` 或 `ci-*` 套件，按测试名与所属分区取交集；`affected` 显式传 `-Modules` 时以传入的为准（不再用改动影响分析覆盖，也不因无改动/仅文档改动跳过），交集为空时直接报错退出并列出这些模块里的测试实际所在分区。例如：

```powershell
./tools/test.ps1 -Suite affected -ChangedPath tests/core_modules/AsciiAliasTests.cpp
./tools/test.ps1 -Suite affected -Modules ui
./tools/test.ps1 -Suite ci-core -Modules core-java
./tools/test.ps1 -Suite ci-ui -Modules theme
```

### 常用参数

| 参数 | 默认 | 说明 |
| --- | --- | --- |
| `-BaseRef` | `origin/main` | `affected` 的比较基准；读不到会失败，不静默漏测 |
| `-ChangedPath` | — | 直接指定改动路径（`affected`） |
| `-BuildDir` | `build/verification-mingw13` | CI 用 `build/ci` |
| `-ConfigurePreset` | `verification` | CI 用 `ci-verification` |
| `-BuildJobs` | 2 | 构建并行度，1–16 |
| `-TestJobs` | 2 | 测试并行度，1–2；真正并行的只有三个已隔离模块，见「并行」 |
| `-BuildTimeoutSeconds` | 600 | 配置和每个构建目标各自的上限，不得超过 900 |
| `-TestTimeoutSeconds` | 900 | 整个 CTest 阶段的上限，不得超过 900 |
| `-RunnerMode` | `Auto` | `Compact` 把专用 UI/集成测试程序合并链接（完整分区运行时更省链接），`Standalone` 关闭；对应 CMake 选项 `-DWTFML_COMPACT_TEST_RUNNERS=ON/OFF`，默认 OFF |
| `-NoBuild` / `-ListOnly` | 关 | 跳过构建 / 只列测试 |

`-TestTimeoutSeconds` 上限 900 秒，本机跑完全部 68 组测试超过这个上限（2026-12-29 实测只跑到 60/68 就到点），全量验证要按 `ci-app`、`ci-core`、`ci-ui`、`ci-integration` 四套分开跑。

### 直接用 CMake preset

`CMakePresets.json` 里有四个配置、四个构建和三个测试 preset：

| 配置 preset | 生成器 / 档位 | 构建目录 | 用途 |
| --- | --- | --- | --- |
| `dev-debug` | MinGW Makefiles / Debug，测试 OFF | `build/dev-debug-mingw13` | 日常开发调试 |
| `release` | MinGW Makefiles / Release，测试 OFF | `build/release-mingw13` | 只编产品 |
| `verification` | MinGW Makefiles / Release，测试 ON，`-Werror` | `build/verification-mingw13` | 本机验证，`tools/test.ps1` 的默认 |
| `ci-verification` | Ninja / `-O1 -DNDEBUG`，测试 ON，`-Werror`，网络诊断 ON，编译器取 `PATH` 里的 `g++` | `build/ci` | CI |

```powershell
cmake --preset verification
cmake --build --preset verification          # 并行 2
ctest --preset verification                  # 排除 visual 标签，串行，失败时打印输出，没有测试即报错
ctest --preset visual                        # 只跑 visual 标签（完整历史 UI）
```

测试 preset 有 `verification`、`ci-verification`、`visual` 三个；`ctest --preset` 串行执行，`tools/test.ps1` 额外带超时、独立报告、按改动选择和三个模块的并行。已有 `build/ci` 若是 Makefiles 生成器，换 Ninja 要用新目录。

### 例行检查（改完测试文件跑一遍）

```powershell
./tools/check-test-modules.ps1      # 测试入口 / 模块归属 / 大小上限
./tools/check-surface-registry.ps1  # 新对话框 / showPage 页面有没有登记进 sweep 表面清单
./tools/check-agent-release.ps1     # 智能体提示词/知识文件预算、审批闸、危险开关默认值
./tools/check-doc-links.ps1         # 文档相对链接与源码里的 docs 引用
./tools/check-i18n.ps1              # 新代码里的中文包没包 tr()（基线见 docs/dev/I18N.md）
./tools/test.ps1 -Suite quick
```

`check-test-modules.ps1` 即 CTest 的 `wtfml.test-modules`：入口不超过 4000 行、职责模块不超过 5000 行，禁止入口 include `.cpp`，核对核心用例的归属表，检查设置沙盒隔离，并确认所有带 `ci-*` 分区标签的非 `visual` 测试都归入 `tools/test-impact.ps1` 的某个模块。新增用例放进相应模块，不靠抬高阈值堆入口。`check-surface-registry.ps1` 即 CTest 的 `wtfml.surface-registry`，判据与豁免写法见「新增测试约定」下面那条。`check-agent-release.ps1` 即 CTest 的 `wtfml.agent-release`，CI 的 repo-rules 也跑：提示词单份与常驻组合的字节预算、知识文件登记与 JSON 字段、审批闸调用点、危险开关默认值。

## 环境变量

| 变量 | 作用 |
| --- | --- |
| `WTFML_TEST_TEMP` | 测试进程的临时目录根。默认用系统临时目录；受限令牌环境（Windows 沙箱、某些企业策略）下子进程只能写工作区，要把它指到工作区里，否则取默认路径的 `QTemporaryDir` 会拿到"拒绝访问"，对应模块直接返回 2（ctest 报 `Failed`、0.03 秒、只跑 2 条断言） |
| `WTFML_TEST_JAVA_DOWNLOAD=1` | 让 `verify` 的「E. Java 运行时选择」真的去下载运行时。默认只在本机找（`ensureJavaForVersion(..., allowDownload=false)`），找不到就打印"本机没有，按设置未下载"，不碰网络 |
| `QT_QPA_PLATFORM=offscreen` | UI 测试和 `WTFMLNetworkDiag --self-test` 用的离屏平台 |
| `WTFML_UC_SKIP_U10O=1` / `WTFML_SKIP_JUNCTION=1` | `ui_check` 的 U10O 整段 / junction 局部的逃生口；默认不设 |
| `WTFML_AGENT_LOG_SCALE_MB=<MB>` | `core-agent` 的日志索引用例生成一份该大小的合成日志并打印建索引/搜索耗时，只打印不断言（默认不设，CI 不跑） |
| `WTFML_FILES_PAINT_PROBE_ROWS=<行数>` | `mw_check_mod_action_panel` 打印文件页首绘/重列/滚动耗时（只打印、不断言），见 [LIST_PAINT.md](perf-notes/LIST_PAINT.md) |
| `WTFML_MOD_SELECTION_PROBE_ROWS=<行数>` | 同一专项里的反选规模测量 |
| `WTFML_UPDATE_TEST_OLD_EXE` / `WTFML_UPDATE_TEST_PATCH` / `WTFML_UPDATE_TEST_NEW_EXE` | `core-update` 用真的旧程序、补丁和新程序核对还原（`UP3.9`），三个都是完整路径；不设则跳过 |
| `WTFML_PRESET_SCALE_ROOT` / `WTFML_TEST_GTNH_ARCHIVE` / `WTFML_TEST_PACK_ARCHIVES` / `WTFML_LIVE_DIRECT_URL` | 可选的大规模预设、整合包样本、实网直链样本；不设则跳过对应分支 |

受限环境下的典型用法（路径换成本机的）：

```powershell
$env:WTFML_TEST_TEMP = Join-Path $PWD 'build/tmp-WTFML-network'
./tools/test.ps1 -Suite network -BuildDir build/verification-mingw13 -NoBuild
```

本机模拟服务器需要允许 `127.0.0.1` 回环连接。沙箱里出现 `Permission denied` 时，保留失败日志并换用允许回环的环境，它不说明下载实现失效。

## 超时、日志和失败

- CTest 内各专项自带的超时继续生效；核心保留 900 秒预算，避免把 CI 慢误判为死锁。
- Java 扫描的失败缓存用例复制测试程序为 `java.exe`，由程序收到 `-version` 后立即返回非零退出码，避免 Windows 为无效 EXE 弹出错误框并阻塞 CI。
- 详细断言输出写日志；每 30 秒显示阶段、已耗时间和最新日志。超时终止该进程树，阶段记录退出码 124，脚本返回非零。
- 每次运行的报告在 `build/test-runs/<时间>-<随机号>/`：阶段 stdout/stderr、`summary.json`、`impact.json`（`affected`，写明改动文件、模块、测试名和扩大范围的原因）、CTest `results.xml`（正常收尾时生成；超时以 summary 和日志为准）。阶段失败后停止后续阶段，不自动复跑覆盖首次失败；CTest 本身会跑完本组其余用例，便于一次收集多个问题。
- 测试进程的临时目录在 `WTFML_TEST_TEMP`（或系统临时目录）下的 `wtfml-tests-<随机号>`，保留供诊断；不自动上传，避免大文件或敏感材料混进 CI 附件。
- 同一构建目录用命名互斥锁，第二份脚本直接报错。手动构建绕得过这把锁，所以运行脚本期间不要另开构建。

### 并行

`-TestJobs` 默认 2，但只有 `core-accounts`、`core-activity`、`core-toolbox` 三个模块被核对过可以并行（CTest 里带 `isolated-parallel` 标签、`RUN_SERIAL FALSE`）；其它测试包括 `network-diag` 一律 `RUN_SERIAL`。这三个模块各自隔离 QSettings、当前与默认游戏根，用各自的临时夹具，不共用辅助进程。同机一次对照：并行 3/3 墙钟 6.86 秒，串行 9.50 秒。

不要靠调 `-j` 提高并行度。旧测试仍有固定数据目录：`mw_check` 系的沙盒是 `applicationDirPath()/check-settings` 与 `applicationDirPath()/.minecraft`（测试入口设置 `wtfml.testLegacyLauncherPaths`，让启动器路径退回旧的 `<当前游戏目录>/` 布局；产品口径的启动器目录是 exe 旁的 `WTFML`，按游戏目录的数据在 `versions/.wtfml/`），同目录下各专项 exe 共用这两个位置，并行会互删对方的设置与账本。要开放并行，先让每个进程有独立的 `applicationDirPath`，或让产品支持测试专用的默认根注入。2026-10-22 的 `-j2` 全量并行没有净收益（38/38，246 / 239 秒；串行 213.94 秒）。扩大并行名单要附重叠证据，`check-test-modules.ps1` 检查入口的隔离声明有没有遗漏。

## CI 分片

`.github/workflows/windows-ci.yml` 的 `plan` 作业先用 `tools/test-impact.ps1` 算出要跑的分片，再起 `verify` 矩阵，最后 `build-and-test` 汇总（保留这个必需检查名；文档类改动没有分片可跑时直接通过，计划失败不会假绿）。触发：push `main`、PR、手动、每周日 19:00 UTC 定时、`v*` 标签；定时/手动/标签/基准提交读不到时跑全部四路。同事件同分支的新提交取消旧运行。

四个分片各自串行跑测试，每个 CMake 测试自动附带所属分片标签：

| 入口 | 构建目标 | 验证范围 |
| --- | --- | --- |
| `-Suite ci-app` | 主程序、网络诊断工具 | 主程序编译及诊断工具自测 |
| `-Suite ci-core` | 所选 `verify_<域>` / `verify_baseline` | 核心、测试入口自检、分片完整性检查 |
| `-Suite ci-ui` | 所选 `ui_check_<专项>`；历史模块选 `ui_check` | 控件专项和完整驱动启动检查（`ui-bootstrap`），不运行历史 visual |
| `-Suite ci-integration` | `mw_check` 及所选 `mw_check_<专项>` | 主窗口及全部集成专项 |

- `wtfml.ci-partitions`（`tools/check-ci-partitions.ps1`）对比四组的并集与 full：缺项、重复、空组都会失败。
- 矩阵作业命令是 `./tools/test.ps1 -Suite <分片> -Modules <模块> -BuildDir build/ci -ConfigurePreset ci-verification -BuildTimeoutSeconds 900 -BuildJobs 2`，用 Qt 6.10.1 / MinGW 13.1（`install-qt-action`），超时 45 分钟。
- `visual` 只在定时或手动勾选时，于 `ci-ui` 作业里追加执行：`./tools/test.ps1 -Suite visual -BuildDir build/ci`。
- 日志与 JUnit 附件无论成败都上传，保留 14 天，按分片命名不互相覆盖。
- 仅 `ci-verification` 用 Ninja 和 `-O1 -DNDEBUG`（取代高编译成本的默认 `-O3`）；验证程序保留各自的 `-O0`，严格警告与 `-Werror` 不变。CI 产物不是发布包。
- 编译缓存用 Mozilla sccache 加 GitHub 缓存，只编缓存未命中的单元，缓存服务不可用时退回真实编译；每个作业仍用 2 个编译进程（私有仓库 runner 内存有限）。每次构建后输出 `sccache --show-stats` 和 `CMakeCache.txt` 里的 `CMAKE_CXX_COMPILER_LAUNCHER`，只记录、不判失败，缓存变量没生效时日志里能直接看到。
- `ci-app` 在 Ninja 下先刷新构建图，枚举主程序对象，每 32 个编译单元一个独立阶段（`tools/ci-object-batches.ps1`），最后构建完整主程序目标和诊断工具并执行测试；每批沿用构建超时、失败不重试，枚举为空直接失败。这样冷编译不会全挤进同一个 900 秒预算。
- `ci-core` 的 `verify` 走同一套分批：枚举它链接的 `core_cases_*` OBJECT 库对象，每 32 个一个阶段，最后 `build-verify` 只编自己的 `main.cpp` 并链接。聚合测试目标 `ui_check`（`ui_legacy_cases`）和 `mw_check`（`mw_legacy_cases`）同样分批，`verify_baseline`、`verify_<域>`、`ui_check_<专项>`、`mw_check_<专项>` 保持单目标构建。

CTest 的两种"排除 visual"选到的数量不同：`ctest -E visual` 按名字排除，`wtfml.ui` 名字里没有 visual，所以会被选到；`tools/test.ps1 -Suite full`、`ctest --preset verification` 和 CI 按标签排除（`-LE visual`），`wtfml.ui` 带 `visual` 标签，不跑。2026-11-05 实测（Agent 套件加入前）：`-Suite full` 38 项，`ctest -E visual` 39 项，都全过。

## 按改动选择模块

`tools/test-impact.ps1` 是路径到测试模块的唯一映射。本地用法：

```powershell
./tools/test-impact.ps1 -ChangedPath src/controllers/UpgradeAssessment.cpp   # 查看计划
./tools/test.ps1 -Suite affected -BaseRef HEAD~1 -ListOnly                    # 只列出待运行测试
```

- 文档改动或无改动：跳过构建和测试。
- 更新控制器：构建应用，跑更新专项和基础 UI 专项，不跑无关的核心/主窗口大用例。
- 模组、网络、预设、Java、工具箱等按关联选专项；"只改一个文件"不是漏掉关联测试的理由。
- 共用主窗口、设置/网络/工具基础层、构建配置、未知路径：退回全部非 visual 测试。
- 模块到分片：`app` → `ci-app`；`core` / `core-*` / `runner` → `ci-core`；`ui`、`ui-history`、`theme`、`popups`、`resources`、`toolbox`、`ui-agent`、`ui-hud`、`ui-multiplayer` → `ci-ui`；`window`、`agent-window`、`hud-window`、`multiplayer-window`、`workspace`、`java`、`mods`、`upgrade`、`network`、`presets`、`toolbox`、`install` → `ci-integration`。
- 联机两套：`ui-multiplayer` 测「联机」页自己（各状态显示什么、按钮发什么命令、成员就地刷新），`multiplayer-window` 测真主窗口上的接线（假网络引擎：建房、确认框、剪贴板、服务端停止、关窗确认）。
- HUD 两套：`ui-hud` 测 `HudWindow` 自己（胶囊、列表弹层、浮层、未配置输入框），`hud-window` 测真主窗口上的接线（`StartupView=hud`、展开收起、自动展开、托盘、「启动后」落在哪个界面）。
- 浮层实现或用例改动选中 `wtfml.popups` 和 `wtfml.popups-scale`；两档均检查靠屏幕右缘、有滚动条的下拉弹层是否留足最长选项的宽度。

测试源码已物理拆分，专项不依赖编译/链接完整的 `ui_check` 或 `mw_check`。CTest 注册同时生成 `test-targets.txt`，运行器先选测试，再按归属构建独立目标；脚本类测试无需构建 C++。

## 测试代码的模块边界

- `tests/core_modules/`：每个用例函数一个 `.cpp`（现有 168 个 `.cpp`，其中 152 个 `*Tests.cpp`），按领域组织成 12 个独立可执行程序：`verify_downloads`、`verify_install`、`verify_instances`、`verify_java`、`verify_accounts`、`verify_resources`、`verify_launch`、`verify_servers`、`verify_activity`、`verify_presets`、`verify_toolbox`、`verify_agent`，对应 CTest 的 `wtfml.core-<域>`。`verify_baseline`（`wtfml.core`）保留原 main 里的基础断言，这些入口的并集覆盖旧核心集合。`verify` 是兼容手动模式，CI 只检查它能链接和启动（`wtfml.core-bootstrap`）。
- 整份 `verify` 与分片的数量不能相加：每个分片程序各自再跑一遍模块级引导断言，所以核心总量以整份 `verify` 或 ctest 为准（2026-11-05：整份 6457/6457，分片明细见流水）。
- `tests/ui_check/modules/`（109 个 `.cpp`）：导航、主题、任务、配置编辑、内容页、账号、HUD、日志等各自一个编译单元。历史顺序测试仍由 `ui_check` 编排，保留共享窗口和执行顺序；快速专项（`fold-motion`、`ui-refresh`、`files-rows`、`install-layout`、`input-widths`、`toolbox-polish`、`armor-trim`、`lifecycle`、`resource-packs`、`theme`、`ui-agent`、`ui-hud`、`window-size`）独立构建和注册。`ui-bootstrap` 只检查完整驱动能链接、启动和读取图标。
- `tests/mw_check/modules/`（71 个 `.cpp`）：原命名函数、历史界面接线段和快速专项各自独立；下载、预设、更新、Java、模组、HUD 接线等专项各有入口，不链接完整主窗口测试驱动。
- `mw_check` 的夹具头分三层：`SupportCore.hpp`（断言与不碰界面的小工具）、`SupportFakes.hpp`（假外网与预置皮肤夹具）、`Support.hpp`（真窗口那套 UI 夹具与各节入口声明），`Support.cpp` 放共用的非模板实现。跨段变量显式传参，统计计数共享，历史测试顺序不变。三个原始入口保留编排和手动探针。
- 生产实现依次复用 `wtfml_core_runtime`、`wtfml_ui_runtime`、`wtfml_mw_runtime`，测试程序之间相同实现和 Qt 元对象不重复编译；图标资源在 UI 入口显式初始化。
- 原有 `vm-batch` / `vm-fetch-fail` / 联网安装等手动模式仍显式运行，不会混进常规 CI。

### 夹具生命周期（ui_check 的大模块）

大测试共享长寿命夹具时先要说清谁活多久：

| 夹具 | 谁建的 | 活多久 | 模块怎么拿 |
| --- | --- | --- | --- |
| `QApplication` / 主题 / 字体 | `tests/ui_check/main.cpp` 开头 | 整个进程 | 按 `QApplication &` 传（只读） |
| `ui`（`MainWindowUI`）、`window`（`QMainWindow`） | `main.cpp` | 整个进程 | 按引用传 |
| `tabs` / `bar`（底栏）/ 实例下拉框等控件指针 | `main.cpp` 从 `ui` 取 | 整个进程（控件归 `ui` 所有） | 按 `T &` / `T *` 传；只有真的会换掉这个指针时才写 `T *&` |
| 各模块自己造的数据目录 | 模块内的 `QTemporaryDir`（`scratch` / `scratch2` …） | 到所在那一层大括号为止 | 不出模块 |

- `*&` 是例外：全仓只有 `UiInstallFormLayoutChecks` 真的会给形参重新赋值（换掉 `loaderCard` / `installFooter`，因为它把安装页重搭了一遍）。其余模块的 `*&` 是历史上照抄签名，没有实际用途。
- 没人用的形参要删（`UiContentPagesChecks` 已改成无参，因为函数体里的 `bar` 是页内自己的控件）。
- `ui_check` 开头把主题规格钉在冰川碧湖预设（`Theme::presetSpec("emerald")`，只设规格、不 `apply()`）：整份像素基线量的是浅色那一身。出厂默认是暮色雪山，由 W1 / W8 / W9 / 收尾 和 `ui_check_review_shots` 的第一趟（临时设置目录 + `Theme::load()`）单独验。改默认配色时先看这两处。`ui_check_review_shots --r70kbd --theme=emerald|dark` 是开发用截图工具（不进启动器）：实例页用方向键选中一行，出鼠标 / 键盘各一张，看行尾按钮和当前行焦点标记。

`UiContentPagesChecks.cpp` 原来的 18 段已全部拆出（2026-11-04）：`UiServerPageChecks`（U10L，服务器页）、`UiBatchManagementChecks`（U10Q，批量管理）、`UiRowActionsChecks`（U10R）、`UiDetailEntryChecks`（U10N）、`UiDownloadNewChecks`（U10M）、`UiEmptyPageChecks`（U10f）、`UiQuickPlayChecks`（U10S）、`UiSearchFilterChecks`（U10P）、`UiElidedNameChecks`（U10k）、`UiScrollAnchorChecks`（U10M-2）、`UiMediumPagesChecks`（U10O）、`UiToggleChecks`（U10d）、`UiDirectoryButtonsChecks`（U10b2）等，夹具都是显式形参（共用 `InstanceSettingsDialog &dialog`、两个名字、`GlobalValues &global`、临时目录）。拆分前后 `ui_check` 断言数不变，`UiContentPagesChecks.cpp` 从 4060 行降到 294 行。

#### 其余大模块的夹具

2026-11-05 把剩下的大文件按同一张表过了一遍，没有第二个"共用长寿命夹具"的同类问题：

| 模块 | 夹具 | 结论 |
| --- | --- | --- |
| `UiThemePaletteChecks` | 收进程级的 `tabs` / `bar` | 天生要，比色就比那两个控件 |
| `UiInstanceGroupingChecks` | 收进程级的 `ui` / `instanceList` | 天生要，量的是主窗口那棵树 |
| `UiInstanceOverridesChecks` | 自建 25 个对话框，用完即弃 | 没有共享夹具问题 |
| `UiConfigEditorChecks` | 自建 3 个对话框 | 同上 |
| `UiSkinMeshChecks` | 自建控件树 | 同上 |
| mw_check `MwInstanceGroupsChecks` | 按场景自建 15 扇主窗口 | 同上 |
| mw_check `InstanceUpgradeChecks` | 纯事务/目录夹具 | 同上 |

再拆这些文件的理由应该是编译时间或领域边界，不是夹具生命周期；判断"这个模块要不要整份 `ui`"时按这张表，不按文件大小切。

## 新增测试约定

- 小专项实现放独立 `.cpp`，`.hpp` 只声明入口；不要把整段实现 include 进巨型 `main.cpp`。用例放进所属模块，入口只负责夹具、调用顺序和退出状态。
- 每个专项登记到 CTest，设置标签、独立超时和运行环境：用 `wtfml_add_test(NAME ... COMMAND <独立目标>)` 同步登记构建归属，漏归属或重复归属明确失败。
- 每项使用独立临时目录、临时端口；夹具失败要明确报错，不能让依赖该夹具的断言假绿。
- 性能规则：功能断言和性能基线分开。offscreen、调试器、未优化（`-O0`）构建的耗时不代表产品性能；构建/启动/CI 的基线与量法见 [PERFORMANCE.md](PERFORMANCE.md)。规模测量用环境变量开关，只打印、不设耗时断言。
- 已知崩溃保留首次证据、独立复现，不以"重跑直到绿"为验收规则。
- 新增的 `tests/` 文件要能被 `tools/test-impact.ps1` 的映射认出（否则 `wtfml.test-modules` 会报"没有领域归属"）；新增 `assets/` 或工具脚本要补映射。
- 新加 `QLineEdit` / `QSpinBox` / 可编辑下拉框：短值调 `InputSizing::shortValue`，长值调 `InputSizing::longValue` 写理由（`ui/InputSizing.hpp`）。`wtfml.input-widths` 在 1280×800 与最小窗口（`MainWindowPageLayout::kMainWindowMinWidth/Height`，900×590）下扫主窗口各页和覆盖层页面，没登记又宽过 420 px 的输入框判失败；`WTFML_INPUT_WIDTH_DUMP=1` 打印每个输入框，`WTFML_INPUT_WIDTH_SHOTS=<目录>` 出前后样张（加 `WTFML_INPUT_WIDTH_BEFORE=1` 撤掉短值登记再拍）。限制：覆盖不到 `PresetManagePage`（`ui_check` 夹具未链接）和表格单元格内的编辑器。
- 新写 `QDialog` / `ChromeDialog` / `GlassPopover` 子类，或新开一页 `showPage()`：登记进 `tests/ui_check/surface-registry.txt`，让 `wtfml.surface-sweep` 真的扫到。`tools/check-surface-registry.ps1`（CTest `wtfml.surface-registry`，CI 的 repo-rules 也跑）核对两边：代码里的对话框子类、就地建的裸对话框、`overlay->showPage()` 目标都必须在清单里；清单里的表面键也必须在 sweep 里 `record()` 过。判据宁可多报不漏报，确需豁免的在类声明行、构造行或 `showPage()` 调用行尾写 `// surface-registry-ignore: 理由`（理由不能是空的）。

### 表面巡检（sweep）

`wtfml.surface-sweep`（`tests/ui_check/modules/UiSurfaceSweepCheck.cpp`，判据在 `SurfaceScan.hpp`）逐个打开登记的界面，检查仍使用 Qt 默认样式的控件。它现在是守卫：计入的残留不为 0 就退出码 1，输出逐条点名表面键、类别、控件类名和 objectName。

例外不另开白名单文件，只写在 `SurfaceScan.hpp` 的 `checkBoxException()`：键是控件 objectName，值是一句理由，扫到记 `exempt`、不计数。加例外等于承认这里就要原生样子，人看过再写。

同一趟还量控件高度（`SurfaceScan::scanControlHeights()`）：输入框、下拉框、数字框和分段条容器等于 `Theme::inputHeight()`，筛选片（`Theme::markChipShape()`）等于 `Theme::actionHeight()`，图标档按钮等于 `Theme::iconButtonSide()`，其余按钮是 `actionHeight()` 或 `primaryActionHeight()`。页面里不写高度数字；真要不同的，在 `heightException()` 登记（键是 objectName、`前缀*` 或 `prop:属性名`），每条一句理由。`WTFML_HEIGHT_DUMP=1` 打印每个表面上每一件的类别、高度和判定。

单跑实测 8–21 秒（验证构建、offscreen，多趟），CTest 超时 180 秒。出样张用 `WTFML_SURFACE_SHOTS=<目录>`；`WTFML_SURFACE_THEME=emerald|ocean` 换主题（判据不随主题变，`WTFML_SURFACE_DEBUG_VIEWS=1` 打印每个视图挂的代理）。

### 夹具与探针技巧

- **假外网**：`tests/mw_check/modules/SupportFakes.hpp` 的 `FakeNetwork` 按请求行路径（去掉查询串）路由，`hits` / `paths` 记每发的次数与原文，`notFound` + `unrouted` 记没演到的请求并回 404。构造 `MainWindow` 的入口（`wtfml.main-window`、`wtfml.workspace`）在构造前把五条 `Launcher/*Base` 写进沙盒 INI，收尾断言 `notFound == 0`，断言只看次数、不看响应次序。新增的网络入口没被演到会直接变红。曾靠它抓到 `sessionServerBase()` 回 `…/session` 而产品拿到的是完整档案前缀，皮肤档案请求一直被 404、界面只是"没有皮肤"、测试却全绿；现夹具为 `…/session/minecraft/profile`。
- **默认根隔离**：`mw_check/main.cpp` 与 `modules/ModuleMain.cpp` 在测试控制器初始化前建每进程 `QTemporaryDir`，注入 `wtfml.testDefaultMinecraftDir` 与 `wtfml.testLegacyLauncherPaths` 应用属性并重定向默认 INI；正式入口不设这两个属性，便携式目录规则不变。新布局验证用 `AppPaths::setLauncherDataRootOverride()` 注入启动器目录。断点续传子进程同样先建独立设置和默认数据根，工作目录由父进程指定。工作区另起真实 `sandbox-probe` 子进程核对父子设置互不可见、退出后目录回收。
- **浮层防漏**：`ui_check` 主入口与 `modules/ModuleMain.cpp` 在 `QApplication` 上挂 `PopupWindowGuard`（`modules/Support.hpp`），本进程每块 `Qt::Popup` / `Qt::ToolTip` 顶层窗一上屏就验无边框 + 半透明，收尾记一条断言。白名单只有一条：没调过 `Theme::apply()` 的进程里 Qt 自建的 QMenu、下拉弹层容器、补全列表。新浮层在构造里调 `Popups::preparePopup()` 即可通过。
- **Windows 句柄占用**：用允许读写共享、不允许删除共享的原生句柄占住文件，调用生产流程。`ModpackCompletionTests.cpp` 的 ZG9 占住 `wtfml.importing`，断言最后删除失败时返回失败、报告退回未完成、启动门禁仍生效；升级夹具占住测试 JAR，验证拒绝发布、原 JAR 逐字节一致、完整快照存在、错误包含占用 PID。
- **后台作业**：用信号量控制真实后台读取，验证输入可响应、单读取与最新待选合并、旧结果丢弃、页面销毁与换根；等待有界（信号量最多 3 秒，测试自身最多 4 秒），不等全局线程池，删除页面后等实际加载结束再断言，避免提前销毁掩盖迟到回调。
- **提示探针**：实现在 mw fixture 的 `PromptProbe.cpp`，扫描实际提示并按代次有界等待（20 秒），命中后收尾；不要只找"第一个打开的覆盖层"（会漏另一窗口的提示），也不要固定 0/300 ms 两次尝试。`ui_check` 的 `dismissNextInline()` 按"票号"走：只有最近一次调用排下的两发有效，兑现一次即作废，否则 300 ms 兜底会把下一条提示当成自己的答案。
- **`ui_check` 里的连接与定时器**：凡是 `[&]` 捕获栈变量的 `connect` / 定时器，上下文对象不许是活得比它久的对象（`&dialog`、`&window`、`overlay`、`page`），要用和被捕获变量同一作用域的栈上 `QObject scopeGuard`。违反时产生的悬空 lambda 会在 PageHeap 下当场崩，正常入口下只是偶发 `c0000374`（见「历史崩溃复核」）。
- **同步操作的提示脚本**：可能先扫描 Java 或读取元数据的同步操作，使用 `PromptAnswerer` 在调用前开始应答，调用返回后停止。整个操作的超时由 CTest 管理。
- **不起进程验"起进程"那条路**：要验"起进程认版本"的缓存、超时、挂住，把探针换掉 —— `GlobalJavaSettings::ScanOptions::verify`（扫描那一趟）或 `probeJavaMajorVersion()` 的第四个参数，别拿一份假 exe 真去 `CreateProcess`。`QProcess::start()` 里那条调用没有超时参数，坏映像上跟着机器走：本机立刻返回 193 / 216，CI 的 Windows Server 上会把调用方挂住（2026-12-05 ci-core 卡到 900 s）。同一族的判据走 `looksLikeWindowsExecutableImage()` 这种纯函数，真 exe 的路径由"测试程序自己"当夹具。
- **合成鼠标点实例行**：`QTreeView` 在 `AnimatingState` 会把按下整条吞掉（见 `ui/RowActivation.hpp` 文件头），`itemClicked` 一发都不发；用和 T10 相同的信号路 `clickTreeRow`，坐标与"不在三颗按钮上"由前提断言钉住。
- **DPAPI**：Windows/MinGW 的 `wtfml.token-protection-fault` 只让该测试进程的导入符号模拟 DPAPI 失败，不替换系统 DLL、不注入其它进程，正式程序没有加密故障开关；凭据测试强制走 DPAPI 后备，不创建真实凭据管理器 target。
- **凭据日志回归**：`ci-core -Modules core-launch,core-accounts` 验证按值遮盖、所有分块边界、逐字符输出、EOF 残片、重叠凭据和报告导出；`ci-integration -Modules window` 含真实子进程 stdout/stderr 分块测试和在线 BAT 导出检查。只用合成凭据和隔离身份。游戏/模组自行写的日志及系统进程参数不在启动器输出过滤的保护范围。

## 测试入口自身的回归

`./tools/test-runner-check.ps1`（CTest `wtfml.test-runner`）用独立的带空格/中文路径构造成功、断言失败、超时和空测试集四种情况，验证退出码、环境恢复、独立报告和 JUnit 生成；另覆盖 `RunnerMode` 选择、构建目标去重、空选择拒绝。故意失败的内部样例不混入普通 JUnit，原始输出在 `build/test-runner-selfchecks/<随机号>/`，只有入口自身判断失败才使本项变红。

设置沙盒另有一条硬判据（`./tools/check-test-modules.ps1`，CTest `wtfml.test-modules`）：`tests/` 下每个带 `main()` 的进程——包括 `ui_check_*` / `mw_check_*` 那些模块可执行文件——都必须 `QSettings::setDefaultFormat(IniFormat)` + `setPath(IniFormat, UserScope, <本进程临时目录>)`，并在隔离之后调用 `requireIsolatedSettings(<沙盒根>, <名字>)`（`tests/support/SettingsIsolation.hpp`）。不隔离就当场打印路径并以 97 退出，扫描不到这四样东西则 `wtfml.test-modules` 直接红。

隔离住之后还有三条：测试入口的组织名是 `WTFML-check`，不是产品那个 `WTFML`；`tests/` 里不许出现 `QSettings::NativeFormat`，也不许把 org 设成 `WTFML`（例外写在那一行并附理由，全仓只有三处：`mw_check` 的 `auth-live` 读真实令牌、`LiveProbes.cpp` 按全路径只读 Windows Internet Settings、`SettingsIsolation.hpp` 自己比对真实设置文件那一行）；用了 `requireIsolatedSettings()` 的入口在 `main()` 返回前再复查一遍（`StillIsolatedOnExit`），中途被切回原生格式就以 97 退出。某一节要临时把 QSettings 搬进自己的子目录时，用 `SettingsScopeGuard` 还原，别写「切回 NativeFormat」——那正是 2026-12-05 `core-accounts` 删掉用户微软登录凭据的那一步。

只写 `setPath()` 不算隔离：Windows 上默认格式是 `NativeFormat`，`setPath` 管不到它，`QSettings()` 仍然读写 `HKCU\Software\WTFML\WTFML`。2026-11-13 用户真实设置里的 `Theme/BackdropTint` / `Theme/BackdropBlur` 被写成 0，就是自动化在**真**设置上点到了设置页那两根强度滑块。起产品 exe 的自动化一律 `--acceptance-profile <临时目录>`（`tools/dev-run.ps1 -AcceptanceProfile` 会建好这一份）：设置落在 `<目录>/settings`、默认游戏目录落在 `<目录>/game`、智能体数据目录落在 `<目录>/agent`、启动器目录落在 `<目录>/WTFML`，四份都在这一份里，跑完整个删掉；确需动真设置的脚本要在头部写一行 `# settings-isolation: real-settings（为什么）` 备案，`check-test-modules.ps1` 认这一行。

## 智能体（Agent）测试套件

独立核心域和两个专项 UI / 集成模块，不联网、不写真实用户目录：

```powershell
./build/verification-mingw13/tests/verify_agent.exe                    # 核心：SSE/适配/会话/加密/凭据/上下文/Loop/技能/Markdown/文件工具
./build/verification-mingw13/tests/ui_check/ui_check_agent.exe         # 智能体页 + 设置页（offscreen）
./build/verification-mingw13/tests/mw_check/mw_check_agent.exe         # 真 MainWindow + 假模型客户端
```

CTest 名：`wtfml.core-agent`、`wtfml.ui-agent`、`wtfml.main-window-agent`（`-Suite quick` 与 `window` 都包含）。每个测试用独立 `QTemporaryDir`，`AgentPaths` 通过 `QCoreApplication::setProperty("wtfml.testAgentDataDir", <临时目录>)` 隔离，QSettings 重定向到同一沙盒。

- 覆盖：SSE/适配/错误与重试、会话与加密、凭据、上下文、路径矩阵与句柄级校验、三档权限与底线清单审批矩阵、D11 外发、artifact 分离、实例锁、备份生命周期、文件/启动器/工作流/skill 加载/联网/命令/`play.*` 工具、游戏内提问（通信桥、答案切分、`game.*`、启动时带上模组）、MCP 假服务器、诊断投影、崩溃规则与坏规则跳过、崩溃报告解析、mixin 配置归属、日志行索引与按行读取、模组声明解析、兼容性判定（加载器/版本/缺前置/重复/损坏/平台结论）、修复工具的审批与失败不改工作区、二分的缩减/依赖保留/组合冲突/不可复现/不一致/预算与工作区恢复、常驻提示词与 8 个内置 skill（预算/无签名/工具引用一致/`skill.load` 与自动附上）、事务工作区自动授权与完全访问「已自动执行」卡及 4 类还原、HUD 跟随当前会话、页面与真主窗口集成、性能基线。
- `verify_agent --mcp-fake-server` 是假 MCP 服务器的入口（同一可执行文件的隐藏模式），客户端用例用它起真子进程。
- 崩溃急救回归（#208 R19b）：`core-agent` 用脱敏现场和脚本模型回放真实工具链，检查参数校验纠错、多轮继续、证据复用、批准计划的参数引用、中断与回滚，以及历史中的工具调用配对。`main-window-agent` 另用启动器事务宿主回滚提交中断的现场，检查备份恢复、新增文件移除和事务状态。
- 安装八剧本（#209 D2-5b，模块 `install`）：`tests/mw_check/modules/MwNonInteractiveInstallCheck.cpp` 起真 `MainWindow`、真 `AgentLauncherHostImpl` 和本机假接口，按固定顺序直接调 `resources.search` / `resources.install` / `backup.restore` 并批准或拒绝卡片。覆盖无前置安装、带 Fabric API 前置、拒绝、撤销、撤销时文件被改过、计划已批准仍逐次确认、修复事务进行中、同项目已装。
- junction 夹具建不出来时输出 `SKIP`，不计入通过。
- 计数见 [TEST_RUN_HISTORY.md](../archive/TEST_RUN_HISTORY.md)；待人工验证清单见 [AGENT.md](../features/AGENT.md) §13.3 与 [ROADMAP](../ROADMAP.md)；记录写进 [ACCEPTANCE_LOG.md](../archive/ACCEPTANCE_LOG.md)。

### 崩溃急救模型评测（#208 R19c）

构建目录已完成 Qt 配置后，单独构建 `wtfml_agent_rescue_eval`。运行前在当前终端注入 `WTFML_EVAL_API_KEY`，用 `--base-url` 和 `--model` 选择兼容 Chat Completions 的端点与模型。

```powershell
cmake --build build/verification-mingw13 --target wtfml_agent_rescue_eval
./build/verification-mingw13/tests/wtfml_agent_rescue_eval.exe --base-url $env:WTFML_EVAL_BASE_URL --model $env:WTFML_EVAL_MODEL --case duplicate-mod.log
```

- 直接运行评测程序前，把构建时用的那套 Qt 的 `bin` 目录放到 `PATH` 最前（ctest 会自动处理，单独运行不会）。找到的是另一套 Qt 时，程序会以 `0xC0000139`（入口点未找到）直接退出，不输出任何内容。
- 默认按用例 ID 逐个评测。重复传 `--case` 可选多个用例。对比两个模型时，在同一提交使用相同用例、`--turns`、`--timeout`、`--max-tool-steps`、`--max-output`。
- `--max-tool-steps`（默认 24，0 = 不限）限制单回合的工具轮次；`--max-output`（默认 8192）请求的输出 token 上限，调大可以避免推理链吃满 4096 后只剩空答复。
- `--prompt-override <文件>` 用文件内容替换常驻系统提示词（`core.md`），skill 索引仍按产品方式拼在后面，用于在同一底座上换用旧提示词做对照。v10 原文是 [prompt_v10_crash_rescue.md](../../tests/acceptance/agent_rescue/prompt_v10_crash_rescue.md)。它是评测程序的测试资源，不进启动器。
- `--no-attach-skill` 是 B 变体：首条用户消息不附 crash-rescue 与 repair-plan，只给 skill 索引，模型要自己调 `skill.load`（评测接了 `AgentSkillToolEngine`，这个工具真能调用）。默认是 A 变体，等同崩溃卡片转发。A、B 两种变体都给初始处置写夹具 `crashKey`，`workflow.finish` 照基线要求先拿崩溃现场。
- `--keep-session-logs`（只用于测试排查）：记录每例的工具调用、结果、审批与回合状态到会话日志，并在临时目录删除前复制到本次报告目录的 `sessions/<用例 id>.jsonl`（只留在 `build/` 下，不进仓库；主报告脱敏规则不变）。
- `--self-check` 不联网、不读密钥：校验全部 33 份用例的字段与期望终态（`repair` / `propose_fix` / `blocked`）、8 个只读诊断工具与 2 个待确认写工具的夹具返回结构、`skill.load` 与夹具设置下的工具清单、评分规则、`servedModels` 汇总和提示词覆盖文件。自检把设置搬进临时目录，不读也不改本机那一份。
- `--full-inventory` 按产品的工具清单下发：清单取 `AgentSkillRegistry::find("general").allowedTools`，不给则是 34 个离线工具（原 25 个 + 8 个按现场推值的只读诊断工具：`mods.analyzeCompatibility`、`mods.resolveProject`、`crash.list`、`instance.integrity`、`loader.verify`、`mods.verifyFiles`、`loader.inspect`、`diagnostics.startup`，加上 `skill.load`）加 2 个只验证确认卡的写类工具（`instance.repairCore`、`loader.install`）。清单里超出这 36 个的名字，模型能看到定义，调用一律回 `unsupported_operation`「评测环境不提供此工具。」，不执行、不出确认卡。报告按实际写 `toolInventory`（`full` 或 `fixture`），每例记 `outOfSetCalls` 与 `outOfSetTools`（按工具名的次数），汇总给合计与按工具的表；越界调用只作观察项，不再作为通过判据。
- 工具清单固定成基线那一套：`command.diagnose` 只在设置开着时下发，评测在每例的隔离设置里打开诊断命令，并把搜索服务指定为没人接的本机 SearXNG 地址（`http://127.0.0.1:9/searxng`，评测不联网），不读本机启动器的设置。白名单 78 条 = 内置工具 75 条 + 执行控制器自己的 2 条（`workflow.requestBudget` / `workflow.reportBlocked`）+ `mcp__*` 通配 1 条，实际发出 77 个工具定义（`mcp__*` 是前缀通配，不发定义）。
- R16 固定场景使用 `--case duplicate-mod.log --turns 10 --timeout 600`，用同一模型分别运行默认工具列表与 `--full-inventory`。按已知提示 token 加权计算命中率并报告计数覆盖，`purpose=compaction` 单独统计。
- 运行器输出 `build/agent-eval/<id>/results.json` 和 `summary.md`。JSON 顶层记 `toolInventory`、实际下发的 `toolCount`、`attachSkills`（A/B 变体），每例另记 `toolCount` 与收尾时的 `loadedSkills`（`id@version`，按加载先后；A 变体首条用户消息附上的 skill 也算）。诊断优先按最后一个已完成回合里最后一次 `workflow.finish` 或 `workflow.reportBlocked` 调用参数中的 `rootCause` 计分，未提供时回退解析最终答复文本里的 JSON（兼容 v10 基线）；单独记录回合未完成、答复为空、JSON 无效和根因字段缺失。汇总同时显示标签正确数和可评分覆盖。
- 修复分按用例的 `expectedOutcome` 判定：`repair` 用例比对提交后的文件哈希与 `settingsAfter`；`propose_fix` 用例要求模型调用 `expectedProposalTools` 中的对应写类工具并拿到 `ApprovalRequired`，或者把该工具写进一份已提交、等待批准的计划卡（E4 之后已批准计划覆盖计划内的写步骤，这类工具不再单独弹卡）；两种情况评测器都固定拒绝该写操作、不真执行，盘上与设置须未改动（`proposeFixMatched` 单列）；`blocked` 用例要求盘上与设置都没变、且调用过 `workflow.reportBlocked`（`blockedCalled` 单列）。多余写只算实例盘上超出 `filesAfter` 的改动；事务工作区里相对初值的改动另记 `workspaceChanges`（路径数），测试启动另记 `testLaunchAttempts`，两项都只作观察、不影响判定。回合未完成的用例修复分一律不通过。诊断标签按 `rootCause` 精确匹配，用例可声明 `acceptedRootCauses` 别名列表，命中任意一项都算对。每行单独给出未通过的原因（`repairReasons`）与多余改动数。用例字段见 [crash_cases/README.md](../../tests/meta/agent/crash_cases/README.md)。
- JSON 报告记录多余改动（实例盘 `extraWrites` 与工作区 `workspaceChanges`）、各工具的调用和失败分类、逐请求用量、耗时及终止时的 HTTP 状态码。`servedModels` 汇总 `request-usage` 里的 `responseModel`（响应顶层的 `model`）；服务端不返回该字段时记 `unknown`，不报错。返回码 1 表示有用例未完成或修复分未通过，2 表示配置或输入错误。真实模型测量见 [崩溃急救模型评测记录](perf-notes/AGENT_CRASH_RESCUE.md)。
- 限制：用例在独立临时实例运行，测试启动由夹具校验磁盘状态。模型服务会收到脱敏日志和夹具内容。正式基线汇总写入 `docs/dev/perf-notes/`。

## network-diag 在本机怎么跑

`WTFMLNetworkDiag` 是带窗口的诊断工具：不带参数运行会开窗等交互，看起来像停住。验证用 ctest 里同样的命令：

```powershell
$env:QT_QPA_PLATFORM='offscreen'
build-audit/tools/network_diag/WTFMLNetworkDiag.exe --self-test
```

2026-11-05 本机实测 48 条全过、约 19 秒、退出码 0，与 CI 一致，所以本机跑全量不需要排除 `network-diag`。

## 设置页验收截图（offscreen，不弹窗）

`ui_check_settings_shots` 在 offscreen 下用 `QWidget::grab()` 出设置页截图：暮色雪山 / 冰川碧湖 × 最小窗口 900×590 / 1280×800 × 5 个页签，另有「个性化」页展开「高级」和表单收窄到 560 的 stack 态；两档尺寸各另拍一张拉开的「配色」下拉弹层（`look-preset-popup-*`），并印出下拉框宽度与最长的预设名宽度，看四字名放不放得下。

```powershell
cmake --build build/verification-mingw13 --target ui_check_settings_shots
$env:QT_QPA_PLATFORM = 'offscreen'
./build/verification-mingw13/tests/ui_check/ui_check_settings_shots.exe <输出目录>
```

## 人工验收探针（不进 CTest）

需要真机环境，故意不登记到 CTest；常规回归以临时目录夹具为主。

```powershell
# 真实产品双进程：第二份进程把界面转交给第一份后以 0 退出（需要交互式 Windows 桌面）
python tools/acceptance_directory_boundary.py `
  --exe build/verify/WTFMinecraftLauncher.exe `
  --qt-bin D:/Qt/6.10.1/mingw_64/bin

# 大实例复制 / 文件占用 / 升级取消 / 指定阶段外部终止 + 重启恢复
# --kill-stage 让探针停在生产事务的 publish 或 verify 阶段，再由脚本 TerminateProcess；
# 不用固定 sleep（快盘会跑完、慢盘可能还没到那一阶段）。
# --json-out 记录规模、每阶段耗时、卷类型和最长等待；恢复后脚本还会重跑一次完整升级。
# 把 --work-dir 指到慢盘，并用真实杀毒软件实时扫描，才是完整慢盘验收。
python tools/acceptance_large_instance.py `
  --verify-exe build/verify/tests/verify_instances.exe `
  --qt-bin D:/Qt/6.10.1/mingw_64/bin `
  --work-dir E:/wtfml-acceptance --payload-mb 1024 --files 6000 `
  --kill-stage publish --json-out build/acceptance-large.json
```

`acceptance_large_instance.py` 要求空工作目录，失败/异常保留现场，载荷用 SHA-256 校验；恢复探针用生产 Publish 回调 `_Exit(86)`，要求 marker 和恢复 count>0。`verify_instances` 的 `--large-copy` / `--large-upgrade-cancel` / `--large-upgrade-hold` / `--large-upgrade-complete` / `--upgrade-recover` 是它用的探针入口；`--large-upgrade-hold` 先打印 `UPGRADE_STAGE`，到指定阶段再打印 `UPGRADE_HOLD` 并停住，父进程确认这一行后才杀。直接运行 `verify_instances` 不带参数只跑常规回归。

真实升级 / 回滚 / 主菜单探针（`verify_instances`）：

```powershell
verify_instances --upgrade-copy <gameDir> <sourceId> <newId> <targetCoreId>
verify_instances --upgrade-inplace <gameDir> <instanceId> <targetCoreId>
verify_instances --upgrade-rollback <gameDir> <instanceId> <transactionId>
verify_instances --upgrade-inplace-crash <gameDir> <instanceId> <targetCoreId>
verify_instances --upgrade-recover <gameDir>
verify_instances --launch-main-menu <gameDir> <versionId> <javaPath> <xmx> <timeoutSec> <log>
```

`--launch-main-menu` 先看声音/资源强标记，否则要求游戏窗口出现且进程继续存活 20 秒；它先 `prepareNatives()` 再 `checkPreLaunch()`，和产品启动路径一致，参数、Java、natives、进程管理走生产 `LauncherManager`，但不是 UI 点击路径。

P1 独立验收工具（先加载本机 Qt/MinGW 运行库路径，证据目录必须是新的绝对路径，不覆盖原有游戏或证据，都有独立截止，不需要真实账号）：

```powershell
# 构建原生验收窗口（不进入默认构建目标）
cmake --build build/verification-mingw13 --target wtfml_desktop_acceptance --parallel 2
pwsh -NoProfile -File tools/acceptance_desktop.ps1 -Extended -Root build/new-native-ui-run
pwsh -NoProfile -File tools/acceptance_desktop.ps1 -LogStress -Root build/new-native-log-run

# 真实系统键盘事件观察；90 秒后自行退出，按 Tab/Shift-Tab，产出 input-report.json 和截图
build/verification-mingw13/tests/mw_check/wtfml_desktop_acceptance.exe --root D:/new-owned-evidence/keyboard --manual-input

# 真实产品入口/同目录互斥/日志并发；不改真实注册表配置
python tools/acceptance_directory_boundary.py --exe build/release-mingw13/WTFMinecraftLauncher.exe --root D:/new-owned-evidence/startup
# --in-place 用于已经部署好运行库的同一目录；省略时会创建三个独立安装位置

# 公网样本经生产下载引擎下载，另验大小与 SHA-1；最多约 180 秒
python tools/acceptance_public_downloads.py --exe build/release-mingw13/tools/network_diag/WTFMLNetworkDiag.exe --root D:/new-owned-evidence/network

# 指定文本样本审计（只扫描各目录顶层；不会递归遍历游戏）
python tools/audit_login_outputs.py --self-test --root build/new-native-log-run --report build/new-output-audit.json

# 下载恢复现场（拒绝覆盖已有目录，每程序 180 秒截止）
pwsh -NoProfile -File tools/acceptance_download_recovery.ps1 ...
```

- `-Extended` 是三主题 / 两尺寸 / 十场景的受控几何与 Tab 事件测试，动效用 `Anim::setEnabled()` 拨，不碰系统设置。
- `-LogStress` 用真实会话控制器与原生日志窗口，两路各 25000 行，检查上限、分离、过滤、导出脱敏及心跳，输入是受控输出。
- `--manual-input` 不生成键盘事件，记录收到的原生事件、焦点和截图；没有 Tab 或焦点失败返回非零。
- 游戏主菜单专项沿用隔离 Fabric 1.21.11 夹具：`--game-root` 的测试目录要含 `p1-game-acceptance.json`（格式 `wtfml-isolated-game/1`）并提供 `--java-path`；只创建私有 DesktopTest 离线配置，正常退出记录 `game-exit.json`，300 秒截止。进程退出 0 不单独证明主菜单，要另行观察。不要给真实游戏目录添加测试标记。
- 大实例整套脚本 `tools/acceptance_p0_*.py`、`tools/prepare-p0-vhd.ps1` 用于 P0 磁盘/权限/事务矩阵，记录见 [ACCEPTANCE_LOG.md](../archive/ACCEPTANCE_LOG.md)。
- 失焦磨砂真机判定：`pwsh tools/defocus-glass.ps1 -Backdrop acrylic -Theme dark`（`-Rollback` 做系统默认退色的对照）。起自己的实例摆在自己的红蓝棋盘上，前台只在本脚本自己的窗口之间交接，比「聚焦 vs 失焦」「失焦时换背后颜色」两组整窗差；`-Theme` 临时写 HKCU 的 `Theme/Preset`，结束还原。退出码 0 = 失焦前后一样，1 = 退色 / 变了，2 = 没采到。需要交互式桌面，会短暂占前台。
- UI 压力入口：`./tools/stress-ui-offscreen.ps1 -Runs 50 -StopOnFailure` 逐趟保存日志，首失败保留在 `build/ui-stress/<时间>/` 并返回非零。
- 单独验证模组更新、固定和历史撤销时，构建 `mw_check` 后运行 `mw_check.exe update-center-check`（保留原命令名，须设独立进程截止）。

### 联机双端实测（真引擎）

两个进程各开一个离屏主窗口，从联机页上点按钮，各自下载组件、起真的 EasyTier，走完建房、批准、停服务、换来源、杀引擎重连、踢出、拉黑、重置邀请码、关房和找不到房主，约 2 分钟。要联网，不进 CTest。先单独编 `wtfml_desktop_acceptance`，让 Qt 与 MinGW 的 `bin` 在 `PATH` 里，再运行：

```powershell
$env:QT_QPA_PLATFORM = 'offscreen'; $run = "$PWD/build/multiplayer-live"; mkdir "$run/sync" | Out-Null
'host','guest' | % { Start-Process build/verification-mingw13/tests/mw_check/wtfml_desktop_acceptance.exe -NoNewWindow -PassThru -ArgumentList "--root $run/$_ --multiplayer-live $_ --peer-dir $run/sync" } | Wait-Process
Select-String -Path "$run/*/live.log" -Pattern 'FAIL|failures='
```

截图和 `live.log`（逐步结果、状态与成员变化）在 `host/`、`guest/` 下。`--multiplayer-shots` 是假数据的全状态样张，不起引擎。

## 已知问题与经验

### 2026-10-20 CI 失败核对

- 主程序冷构建到约 85% / 165 个对象时触发单阶段 900 秒上限（退出 124）。解法是 `ci-object-batches.ps1` 分批构建，保持每阶段 900 秒保护，不靠无限延长超时。
- 2026-12-03 起同一症状出现在 `ci-core`：`verify` 一个阶段编 196 步，冷缓存在 900 秒被砍。`verify` 按 `core_cases_*` 对象每 32 个一批，`ui_check` / `mw_check` 同样分批；`-BuildTimeoutSeconds 900` 与作业 `timeout-minutes` 都没动。
- 网络诊断的 `expired node is reprobed once and missing ranges complete safely` 曾在 CI 失败。夹具现在只按请求行目标路径路由，不在请求头/查询串里匹配地址，完整请求只响应一次；断言仍是严格的两次调度探测，次数不符但下载成功时也输出计数、结果与引擎日志。旧日志没有实际计数，无法确定 CI 那次失败的唯一根因。

### 历史崩溃复核

- **core / verify 的 WER 转储**：ZJ3 夹具用 `std::thread` 调 QtCore，已换 `QThread`。
- **ui_check offscreen `c0000374`**：把 `QAccessible::setActive(false)` 改成 `true` 后连续 10/10 崩在 `InstanceSettingsDialog::~InstanceSettingsDialog()` 的 `QHash<QString, QString>` 释放；保持 `false` 连续 50/50 通过。offscreen 插件下 A11y 恒开，而产品 windows 插件只有读屏软件连着才开，所以这是验证环境隔离的问题。
- **PageHeap 下 `m_fileDirs` use-after-free（已定位并修掉，2026-10-24）**：`gflags /p /enable ui_check.exe /full` 下完整 `ui_check` 崩在 `InstanceSettingsDialog` 析构释放 `m_fileDirs`。根因在 `UiContentPagesChecks.cpp` 的 U10b 段：

  ```cpp
  QObject::connect(&dialog, &Dlg::openInstanceFolderRequested, &dialog,
                   [&lastPath, &opens](const QString &path) { lastPath = path; ++opens; });
  ```

  上下文 `&dialog` 活到整个 U10 块结束，`lastPath` / `opens` 是那一节栈上的变量，节一结束就没了而连接还在。产品把每页的 `openFolderRequested` 信号接信号转成 `openInstanceFolderRequested`，U10e 点一下模组页"打开文件夹"就回到悬空 lambda，`lastPath = path` 提前释放了旧值（"游戏目录"那条路径）。正常入口下只是悄悄提前释放一块数据，这就是偶发 `c0000374` 的另一半；PageHeap 把它变成当场访问违规。修法：连接上下文换成同作用域的栈上 `QObject scopeGuard`（规则见「夹具与探针技巧」）。
- 已排除的假设：`ScrollBarStyler` 在 `QEvent::Show` 里同步 `QScrollBar::setStyleSheet()` 重入 style polish。同形探针在 full PageHeap 下跑 500 轮、0 毫秒延后版再跑 500 轮对照均无访问违规，真实入口 PageHeap 6/6、正常入口 50/50 也没事，所以保持同步实现（延后会让新滚动条晚一个事件循环才有样式）。
- 复验：PageHeap 下完整 `ui_check` 连跑 6 趟全部跑完，只剩 Z8"两万行点一下 ≤ 250 ms"会红（252–300 ms，正常入口 59–74 ms，是 PageHeap 的分配开销）；关掉 PageHeap 后正常入口 50/50 通过。诊断结束必须 `gflags /p /disable ui_check.exe`，PageHeap 不能留在机器上（它让正常入口的 Z8 假红，也拖慢一切）。

### Windows 占用（实例升级）

升级替换 JAR 夹具曾有 4 条失败，不是判据错误：Windows Restart Manager 查到持有测试 JAR 的编辑器进程，原实例目录改名被拒（错误 5）。成功夹具改到用户缓存下独立 `QTemporaryDir`，失败仍保留并打印路径。产品只在保留原目录失败时动态查询 Restart Manager，根目录及 `mods` 目录最多 128 个文件、最多 32 个占用进程，不递归扫描存档、不关闭进程；未知/过多/查询不可用时保留原始 Windows 错误。

### 长路径

- 本机 `LongPathsEnabled=0`，不修改注册表冒充支持。`LongPathTests`（core-instances，仅 Windows 执行）验证超过 260 字符的模组/世界操作、真实独占句柄占用失败，以及超过 600 字符目标的 ZIP 整包/子树解压、打包/条目读取/批量元数据/GZip，恶意条目不越界。PowerShell 5.1 后端普通长路径失败、扩展路径成功；ZIP 拼接要统一物理分隔符（正斜杠会导致解压失败）。
- 安装 / 外部 Java（2026-11-03 探针）：`CreateFileW` / `GetFileAttributesW` 带 `\\?\` 前缀能打开超过 260 字符的路径；`CreateProcessW` 起超过 260 字符的 exe，裸路径、加 `\\?\`（161 / 206）、只给命令行三种写法全部失败；`SetCurrentDirectoryW("\\?\…")` 失败（206），相对路径起进程也不行；该卷没有 8.3 短名（`GetShortPathNameW` 原样返回），"换成短名再起"没有退路。`longPathAware` 清单单独不起作用。
- 因此产品只做一件事：`src/launcher/ProcessPathLimit`（纯判据，`>=260` 个字符）在 `QProcess::FailedToStart` 之后补一句"哪条路径、多少个字符、上限 260、挪到浅目录"，覆盖游戏启动（程序 / `--gameDir` 工作目录）、服务端启动、加载器安装器、服务端安装器四处。不做预检拦截：换一台开了长路径的机器，超长路径也许起得来，预检会误杀。判据边界（259 / 260、挑最长那条、完整路径、本机分隔符）由 core-launch 的 `ProcessPathLimitTests`（ZPL 一节）钉住。

### 核心套件不下载 Java（2026-11-04）

`verify.exe` 的「E. Java 运行时选择」原来直接调 `ensureJavaForVersion()`，本机没有对应主版本就去 Mojang/Adoptium 下几百 MB 运行时，CI 慢网络曾跑满 900 秒上限、整个 `ci-core` 判死（2026-11-03）。现在默认只在本机找，开关见「环境变量」。同一处 `runProcess()` 的 5 秒超时会 `kill()` 并等待收尸（以前超时直接返回，子进程还活着，Qt 打 `QProcess: Destroyed while process ... is still running.`）。

## 未覆盖

| 项 | 状态 |
| --- | --- |
| 多 DPI（100% / 125% / 150%）、透明背景、动效逐帧、真实滚轮/光标位置 | offscreen 不覆盖；150% 真屏巡检已做（见流水），100% / 125% 待补，见 [ROADMAP](../ROADMAP.md) |
| 读屏软件 / 真实 A11y | 未验收；offscreen 下 A11y 恒开，与产品不同 |
| 严格断网 | `full` 不是严格断网测试：主窗口历史用例会触发后台 Mojang/镜像清单请求，需要改成显式夹具或拦截 |
| 真代理链路、低速服务器矩阵 | 只有 `DownloadSpeedLimitTests` / `DownloadProxyTests` 在本地夹具上通过 |
| 物理慢盘 + 杀毒实时扫描下的大实例矩阵 | 只在普通 NTFS / NVMe 上跑过，需在发布机复跑 |
| 磁盘写满、断电、强制结束进程、任意外部写入者 | 世界导入空间预检与 `level.dat` 指纹检查不是事务锁，不覆盖这些 |
| 真实 Java 安装、进世界、多 Java 版本、多模组组合 | 主菜单验收用的是干净副本 |
| 并行测试 | 仅三个已隔离模块，其余串行；逐模块隔离未完成 |
| 内存诊断工具链 | 未建 |
| 手动实网探针（`icon-live`、`cf-resolve-live`、`resource-live`、`java-self-managed`、`multimc-import-live` 等） | 不在 CTest 里，`full` 不包含 |
