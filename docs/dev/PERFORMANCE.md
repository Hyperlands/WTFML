# 性能基线与测量

给要量耗时、或要判断"这次改动有没有变快"的人看：每类性能指标用什么命令量、现行基线数字是多少、历次优化前后的对照。功能行为的约定在 `FEATURES.md`，验证工程的约定在 [TESTING.md](TESTING.md)。

规则：功能断言和性能基线分开。验证工程（`verify*` / `mw_check` / `ui_check`）按设计是 `-O0`、offscreen，它们的耗时不进基线；基线只用 `Release` 的产品构建或测量专用构建（探针构建 `WTFML_PERF_PROBE`、下载基准 `WTFML_PERF_DOWNLOAD`）。每条数字标注日期、构建档位和跑数；不同机器、并行度、提交的数字不能横向比较。

## 怎么量

| 要量什么 | 命令 | 产出 |
| --- | --- | --- |
| 构建耗时（冷构建、增量、重链） | `pwsh -File tools/perf-build.ps1 -Jobs 8`（加 `-ProductOnly` 只编产品） | `build/perf-report-<时间戳>/`：原始日志、`baseline.json`、`summary.md` |
| 专用测试运行器重链 | `pwsh -File tools/perf-test-links.ps1 -Jobs 6 -TimeoutSeconds 300` | `build/perf-test-links-<时间戳>/summary.json` |
| 启动与就绪（真产品 exe） | `pwsh -File tools/perf-startup.ps1 -Runs 6 -Instances 0` | `startup.json`、`summary.md` |
| 界面交互（探针构建） | `pwsh -File tools/perf-startup.ps1 -Probe -Exe build/perf-probe/WTFMinecraftLauncher.exe -Runs 3 -Instances 40` | `run-NN-probe.json` |
| 主线程卡顿归属 | `tools/symbolize-stalls.ps1`，见 [MAIN_THREAD_STALLS.md](perf-notes/MAIN_THREAD_STALLS.md) | 带函数名/行号的栈 |
| 并发下载（本机 HTTP） | `pwsh -File tools/perf-download.ps1` | `build/perf-download-<时间戳>/` |
| CI 分片与缓存 | `pwsh -File tools/perf-ci.ps1 -Limit 8` | `ci.json` |
| 发布体积 | `pwsh -File tools/prepare-release-copy.ps1 -BuildDir <静态构建目录>`；`tools/measure-release-size.ps1` | 见 [RELEASE_SIZE.md](perf-notes/RELEASE_SIZE.md) |

`perf-startup.ps1` 开头检查有没有启动器在跑，有就拒绝。每次运行都在 `<报告目录>/profile` 建一份验收配置，用 `--acceptance-profile <目录>` 起 exe：设置、游戏目录（夹具造在它的 `game/versions`）、智能体数据都在这一份里，跑完整个删掉，不碰用户注册表（`startup.json` 的 `acceptanceProfile`）。`-InstanceMeta` 给每个实例多写一份 `wtfml.meta`；默认夹具没有它，两种夹具的数字不能横向比。`-Probe` 另带首帧守卫，见「界面交互」那一节。

## 基线速查表

下表是各类指标当前能引用的最新数字，括号是日期，细节在对应章节。

| 指标 | 数值 | 条件 | 章节 |
| --- | --- | --- | --- |
| 冷构建（带 38 个验证目标） | 449.7 s（10-25，`-j8`）；2013 s ≈ 33.5 min（11-05，`-j4`，PCH + 全部测试） | 全新目录 | 构建耗时 |
| 冷构建（只编产品） | 148.7 s（10-25，`-j8`）；PCH 打开后 75 s（11-01，`-j12`） | 全新目录 | 构建耗时 |
| 增量：改一个叶子 .cpp | 95.3 s（带测试）/ 5.2 s（只编产品） | 10-25 | 构建耗时 |
| 窗口可见（visible） | 764 ms（空目录）/ 851 ms（40 实例）；200 个带 meta 实例 **383.4 ms**（10-31，探针构建，去掉启动路径上的回退字形之后） | Release `-O3` | 启动与就绪 |
| 首次进设置页 | 18.5 ms（原 110.9 ms） | 探针构建，10-25 | 界面交互 |
| 任务中心单条更新 | 1.8 ms（原 61 ms） | 200 条任务，10-25 | 界面交互 |
| 1000 条预设搜索 | 0.5–0.6 ms（原 5.8–6.2 ms） | 10-25 | 界面交互 |
| 1000 份预设冷读 / 热读 / 下次启动 | 0.40 s / 11–12 ms / 18.4 ms | 11-01、11-02 | [PRESET_LIST_IO.md](perf-notes/PRESET_LIST_IO.md) |
| 1000 行文件列表首绘 / 重列 | 285.7 ms / 311.9 ms（先排后挂） | 10-31，offscreen | [LIST_PAINT.md](perf-notes/LIST_PAINT.md) |
| 并发下载（loopback，400 × 256K） | 约 146 MiB/s，6–24 路无差别；48 路 105.7 MiB/s | 10-25 | 并发下载 |
| 静态单文件发布体积 | 73,531,415 → 43,288,540 字节（去符号，−41.1%） | 11-01 | 发布体积 |
| 智能体现场指纹（300 jar + 600 config + 20 崩溃报告） | 中位 6.1–9.7 ms | Release，20 次取中位，12-01 | 智能体现场指纹 |

## 环境

| 项 | 值 |
| --- | --- |
| 机器 | Intel Core Ultra 9 275HX / 31.4 GB / Windows 11 家庭版 中文版 26200 |
| 编译器 | MinGW 13.1.0（`D:/Qt/Tools/mingw1310_64`），静态发布也用这一套（binutils 2.39，msvcrt）；2026-11-14 之前的静态数字用 `C:/mingw64`（GCC 15.2）量的 |
| Qt | 6.10.1（`D:/Qt/6.10.1/mingw_64`）；静态版 `D:/Qt/static-6.10.1-mingw13-slim/install` |
| 构建 | MinGW Makefiles / `CMAKE_BUILD_TYPE=Release` / 并行 8（各节另注） |
| 提交 | 2026-10-25 的首批数字在 `1473e52` + 未提交工作区（`tools/perf-*.ps1`、`src/perf/`、`CMakeLists.txt` 的探针开关）上量；之后每节自注日期与构建 |

## 构建耗时

```powershell
# 带 38 个验证目标（CI 和日常验证就是这么编的）
pwsh -File tools/perf-build.ps1 -Jobs 8
# 只编产品，用来分清产品/验证工程各占多少
pwsh -File tools/perf-build.ps1 -Jobs 8 -ProductOnly
```

脚本用全新构建目录（非空目录默认拒绝：复用目录量出来的"冷构建"只是空转）。

### 2026-10-25（`-Jobs 8`，同一台机器、同一次会话）

带测试（`build/perf-report-20261025-185304/`，690 个对象、1.55 GB）：

| 步骤 | 秒 | 重编 TU | 链接 exe | 链接静态库 |
| --- | ---: | ---: | ---: | ---: |
| configure | 3.7 | 0 | 0 | 0 |
| cold-full（全新目录） | 449.7 | 690 | 35 | 9 |
| incremental-noop | 9.7 | 0 | 0 | 0 |
| leaf-cpp（`src/util/SystemMemory.cpp`） | 95.3 | 2 | 34 | 1 |
| fanout-header（`src/util/AppPaths.hpp`） | 409.5 | 357 | 35 | 8 |
| big-tu（`src/MainWindow.cpp`） | 102.3 | 2 | 13 | 1 |
| link-only（删主程序 exe 后只链接） | 3.2 | 0 | 1 | 0 |

只编产品（`build/perf-report-20261025-191453/`，191 个对象）：

| 步骤 | 秒 | 重编 TU | 链接 exe | 链接静态库 |
| --- | ---: | ---: | ---: | ---: |
| configure | 2.2 | 0 | 0 | 0 |
| cold-full | 148.7 | 191 | 2 | 1 |
| incremental-noop | 1.5 | 0 | 0 | 0 |
| leaf-cpp | 5.2 | 1 | 1 | 0 |
| fanout-header | 62.5 | 61 | 2 | 1 |
| big-tu | 33.9 | 2 | 1 | 0 |
| link-only | 3.1 | 0 | 1 | 0 |

对照读出的事：

1. 带测试的增量耗时大头是重链 34 个验证 exe，不是编译：同一个叶子 .cpp，带测试 95.3 s、只编产品 5.2 s；noop 9.7 s 对 1.5 s。单次链接约 2–3 s，乘上目标数就是全部。这笔钱买的是 38 个独立进程的隔离；要省就得减少"产品库一变就全体重链"的目标数。
2. `AppPaths.hpp` 是高扇出头：带测试 357 个 TU / 409.5 s，只编产品 61 个 TU / 62.5 s。它的绝大多数消费者是验证工程，产品这边仍有 61 个。
3. `MainWindow.cpp` 带测试时编两遍（产品一次、验证工程的 mw runtime 一次）：102.3 s 对 33.9 s。
4. 冷构建 449.7 s 里产品占 148.7 s，其余约 300 s 是 38 个验证目标。

### 2026-10-26 专用测试运行器热重链

`tools/perf-test-links.ps1 -Jobs 6 -TimeoutSeconds 300`：同一构建目录分别预热，再只触碰共享静态库的时间戳，两种模式都通过同一个汇总目标遍历一次依赖图，记录实际 C++ 编译与链接次数。

| 模式 | C++ 重编 | 专用 exe 重链 | 秒 |
| --- | ---: | ---: | ---: |
| Standalone | 0 | 18 | 50.390 |
| Compact | 0 | 2 | 31.150 |

约减少 38.2%（`build/perf-test-links-20261026-181122/summary.json`）。共享模式保留 18 个独立 CTest 进程，合并的是链接输出；局部选择 Auto 仍独立构建。限制：单次热重链对照，与上面 8 路全工程基线不可直接横比；首次共享构建的预热成本不在表内。

失败记录：175347 预热超时；180124 的逐目标遍历被汇总入口方式替代并停止；180715 因同秒时间戳只重链 1/2 个输出，被检查拒绝。最终脚本在触碰前留出一个 Make 时间刻度，181122 两种模式的零编译/链接数校验均通过。

### 2026-11-05 `build-audit`（Release + `WTFML_BUILD_TESTS=ON`，`--parallel 4`）

- 全热（无改动）：6.7 s。
- 单 TU 增量（`touch src/controllers/BackupController.cpp`）：66.7 s，编译那个 TU 只占几秒，其余是产品与测试目标重新链接。
- 冷构建（全新目录 `build-cold-measure`、同参数、PCH + 全部测试目标）：configure 5.4 s + 构建 2013 s ≈ 33.5 min，产物目录约 2.4 GB。
- 改公共头（`ServerModel.hpp`）触发的整棵重编约 21 分钟（同日一次真实重编，`-j6`）。

### 共享头扇出

口径：数每份 `.d` 依赖文件里有哪些 TU 依赖这份头。这是静态扇出（动这份头要重编多少 TU），不是耗时。要看的是产品那一栏。排前面的十几份头彼此只差几十个 TU，因为它们共享同一个传递底座（工具 / 路径 / 版本显示）。验证那一栏远大于产品栏，因为验证工程有一份公共夹具，夹具引一份头等于全体验证 TU 都引。

**2026-11-05**（`build-audit`，1089 个 TU：产品 271 / 验证 818；仓库内头 272 份；产品栏只数 `WTFMinecraftLauncher.dir` 的 `.d`）：

| 头 | 依赖 TU | 其中产品 |
| --- | ---: | ---: |
| `src/util/AppPaths.hpp` | 470 | 91 |
| `src/download/DownloadSpeedLimit.hpp` | 457 | 79 |
| `src/download/DownloadConcurrency.hpp` | 457 | 79 |
| `src/manage/InstanceFiles.hpp` | 433 | 76 |
| `src/download/NetworkManagerFactory.hpp` | 368 | 77 |
| `src/download/LocalFileReuse.hpp` | 358 | 74 |
| `src/download/DownloadManager.hpp` | 358 | 74 |
| `src/settings/GameWindowSettings.hpp` | 415 | 62 |
| `src/util/ZipUtil.hpp` | 338 | 68 |
| `ui/TaskCenterPanel.hpp` | 310 | 68 |
| `src/settings/EffectiveJavaSettings.hpp` | 331 | 63 |
| `ui/Theme.hpp` | 299 | 60 |
| `src/server/ServerRestart.hpp` | 403 | 59 |
| `ui/MemorySlider.hpp` | 284 | 59 |

与 10-28 相比榜首没变，产品栏从 71 涨到 91，是因为产品 TU 从 218 涨到 271（这份目录里 `Q_OBJECT` 类更多，moc 出的 `moc_*.cpp` 也算 TU，两份目录不完全同源）。`ui/Theme.hpp` 总依赖从 436 降到 299，主要是验证夹具不再整份引它，不是谁删了 include。

**2026-10-28**（`build/verification-mingw13`，1412 个 TU：产品 218 / 验证 1194；头 297 份）：

| TU | 产品 | 验证 | 头 |
| ---: | ---: | ---: | --- |
| 478 | 71 | 407 | `src/util/AppPaths.hpp` |
| 436 | 85 | 351 | `ui/Theme.hpp` |
| 433 | 52 | 381 | `src/download/DownloadSpeedLimit.hpp` |
| 433 | 52 | 381 | `src/download/DownloadConcurrency.hpp` |
| 420 | 62 | 358 | `src/manage/InstanceFiles.hpp` |
| 397 | 45 | 352 | `src/download/LoaderMeta.hpp` |
| 394 | 40 | 354 | `src/download/ResourceCatalog.hpp` |
| 393 | 44 | 349 | `src/manage/VersionDisplay.hpp` |
| 371 | 70 | 301 | `ui/TaskCenterPanel.hpp` |
| 370 | 35 | 335 | `src/settings/GameWindowSettings.hpp` |
| 355 | 50 | 305 | `src/download/NetworkManagerFactory.hpp` |
| 345 | 62 | 283 | `ui/TaskProgressBar.hpp` |
| 345 | 62 | 283 | `ui/SkinViewer.hpp` |
| 345 | 48 | 297 | `src/download/LocalFileReuse.hpp` |
| 345 | 30 | 315 | `src/server/ServerRestart.hpp` |
| 344 | 29 | 315 | `src/download/ServerInstall.hpp` |
| 341 | 61 | 280 | `ui/GroupDialog.hpp` |
| 341 | 46 | 295 | `src/util/ZipUtil.hpp` |
| 341 | 29 | 312 | `src/server/ServerModel.hpp` |
| 340 | 62 | 278 | `ui/MemorySlider.hpp` |

### 共享头扇出的时间成本与预编译头（2026-11-01）

**动一份头要等多久**（验证工程，`touch` 那份头 → `cmake --build build/verification-mingw13 --parallel 12`，每份都在上一次构建完全就绪之后动）：

| 动的头 | 重编 TU | 墙钟 |
| --- | ---: | ---: |
| `src/util/AppPaths.hpp` | 411 | 297 s |
| `ui/Theme.hpp` | 328 | 238 s |
| `ui/MainWindowUI.hpp` | 271 | 218 s |

**单个 TU 的解析成本**（`g++ -fsyntax-only`，与产品同一条命令：`-O3 -std=c++23` + `includes_CXX.rsp`，每份跑 3 次取最低）：

| TU 里只有 | 解析 |
| --- | ---: |
| 空 TU | 66 ms |
| `#include "AppPaths.hpp"` | 66 ms |
| `#include <QString>` + `<QWidget>` | 1427 ms |
| `#include "Theme.hpp"` | 1566 ms |
| `#include "InstanceFilesPage.hpp"` | 1481 ms |
| `#include "MainWindowUI.hpp"` | 1853 ms |

1.4 s 的底座是 Qt 控件头，项目自己的头只在上面加 0.1–0.4 s（`AppPaths.hpp` 不引 Qt，几乎是 0）。所以砍项目头换不来什么，能吃回来的是每个 TU 重复解析同一批 Qt 声明的那 1.4 s。

**预编译头**：`QWidget` 那张 `.gch` 建一次 4.4 s、177,643,858 字节，读回同一个 TU：1427 → 337 ms（`MainWindowUI.hpp` 1853 → 825，`InstanceFilesPage.hpp` 1481 → 402）；空 TU 66 → 335 ms，那 335 ms 是固定读回成本，只有本来要解析 Qt 的 TU 才赚。`<QtWidgets>` 整个模块那张 11.0 s、425,264,619 字节，读回 3445 ms，比不用 PCH 还慢，不要。

**`WTFML_USE_PCH`**（默认 ON，只给主程序）：

```cmake
if(WTFML_USE_PCH)
    target_precompile_headers(WTFMinecraftLauncher PRIVATE
        "$<$<COMPILE_LANGUAGE:CXX>:<QtWidgets/QWidget>>")
endif()
```

| 全量产品构建（`WTFML_BUILD_TESTS=OFF`、Release、严格警告、全新目录、`--parallel 12`） | TU | 墙钟 |
| --- | ---: | ---: |
| `WTFML_USE_PCH=OFF` | 237 | 95 s |
| `WTFML_USE_PCH=ON` | 238（多的是 `.gch` 本身） | **75 s（−21%）** |

带测试的全量构建（PCH ON、严格警告 + `-Werror`、801 个 TU）378 s，没有 A/B（OFF 那份跑到一半因机器内存吃紧被停，不是构建报错）。测试 TU 不受益：验证工程是几十个独立 target，每个都要自己一份 `.gch`（几十份 × 177 MB），所以只给主程序挂。静态发布那份（`build/static-release`，GCC 15.2 / `C:/mingw64`）也重编通过：231 TU、95 s，`.gch` 190.8 MB。打开 PCH 后 `build/verification-mingw13` 整棵重编通过（226 TU，`--parallel 8`），`ctest --preset verification` 38/38（403.85 s）。

踩过的坑：

- PCH 与使用端的编译选项必须逐字一致，否则 GCC 静默不用它，看起来"没变快"。`-Winvalid-pch` 才看得见；这次是建 `.gch` 时带了 `-O3`、编译 TU 时漏了，警告是 `created and used with differing settings of '-munroll-only-small-loops'`。
- PCH 会兜住漏写的 include（主程序少写 `#include <QWidget>` 也能编过），这份 PCH 只有一条头，影响面到此为止。

限制：CI（sccache）上的效果没量过，也没验证 sccache 对 GCC PCH 的缓存行为；每个 g++ 进程映射那 177 MB，本机 31.4 GB 没碰到边界；每个构建目录多一份 177 MB。证据：`build/tmp-wtfml-pch-{off,on}-build.log`、`build/tmp-wtfml-pch-tests-build.log`、`build/tmp-wtfml-verify-pch-build.log`、`build/tmp-wtfml-pch-static-build.log`（临时文件，不入库）。

## 启动与就绪

```powershell
pwsh -File tools/perf-startup.ps1 -Runs 6 -Instances 0
pwsh -File tools/perf-startup.ps1 -Runs 6 -Instances 40
```

量的是 `build/verification-mingw13/WTFMinecraftLauncher.exe`（Release `-O3`）。每次运行：进程创建 → 标题为 `WTF Minecraft Launcher` 的可见顶层窗口出现（`visibleMs`）→ 该窗口开始应答 `WM_NULL`（`readyMs`，消息循环能转了）→ 之后 3 秒内每 20 ms 探一次，记窗口应答的最长一次（`maxBlockMs`）和超时次数。

验收配置（`--acceptance-profile`）自带的整窗截图（`window-<pid>.png`）在窗口出现后 1.2 s 才拍，编码和写盘放在线程池里：此前它在 500 ms 时于主线程上耗时约 300 ms，`maxBlockMs` 在 2026-11 的报告里约为 300 ms，测到的就是这张截图，不是界面本身。

### 2026-10-25 基线

| 场景 | 次数 | visible 中位 | 范围 | ready 中位 | maxBlock 范围 | 常驻内存 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 空数据目录 | 6 | 764 ms | 728–822 | 840 ms | 1.0–14.7 ms | 136–146 MB |
| 40 个实例 | 6 | 851 ms | 841–871 | 866 ms | 30.9–54.0 ms | 141–146 MB |

证据：`build/perf-runtime-default/`、`build/perf-runtime-40instances/`。两种场景都没有超过 500 ms 的无应答。40 个实例比空目录多约 90 ms，界面卡顿从约 10 ms 抬到 30–54 ms：实例列表是第一处运行期开销。

### 启动优化记录（2026-10-31）

各项是各自的同版 A/B（同一台机器、同一份夹具、背靠背），夹具是 200 个各带 `wtfml.meta` 的实例，探针构建（Release `-O3`、只编产品）；不同项的 exe 不同，数字不能首尾相接。

| 改动 | 改前 → 改后 visible 中位 | maxBlock 中位 | 说明 |
| --- | --- | --- | --- |
| `wtfml.meta` 读侧缓存 | 922.8 → 840.2 ms（范围 904.1–931.5 / 816.9–865.1） | 203.9 → 150.0 ms（202.2–205.2 / 144.0–188.7） | 两轮之间只 stash 掉 `src/manage/VersionManager.hpp/.cpp` 重编；exe md5 `5be401d6` / `d1036ec0` |
| 加载器 / 版本类型一次问清楚（`instanceTraits()`） | 815.6 → 654.6 ms（809.3–821.9 / 640.8–662.8） | 148.0 → 19.8 ms（132.9–163.1 / 19.1–20.9） | 改前 n=2、改后 n=3；exe md5 `ad7d5f51` / `549da091` |
| 实例目录扫描：两趟 readdir 合成一趟 | 656.4 → 623.5 ms（653.0–681.4 / 615.3–625.5） | 范围重叠，不计收益 | 每轮 `scan` 18–23 → 7–10 ms；exe md5 `6959ce8e` / `7ff4cdd0` |
| 主页那颗箭头改画位图 | 670.0 → 383.4 ms（642–722 / 374–391） | 范围重叠（13.1–33.1 / 12.9–15.5） | 少约 287 ms；exe md5 `0bfb054c` / `ad323ad6` |

#### `wtfml.meta` 读侧缓存

缓存把"打不开"换成"stat 一下"；按"在不在 + 修改时刻 + 字节数"失效，写侧（重命名 / 分组 / 图标）写完当场丢掉那一格。`verify` 的 O12 钉住四种失效：外面的改写（改大 / 改小）、写侧改完当场可见、文件被删后回到"没有"。缝只有"同一毫秒里、同样字节数"的外部改写，代码注释里写明接受它。

无 meta 的夹具没有可缓存的东西：同日无 meta 的 200 实例是 788–829 ms / 144–165 ms（`build/perf-instances-200-metacache`，exe md5 `9d709661`）。早先同一版二进制的分段探针（无 meta 夹具）显示一轮刷新的两大块是每行图标（`marks` ≈ 91 ms）与树填充（`fill` ≈ 37 ms）。

#### 加载器 / 版本类型一次问清楚

`marks` 不是画图标：每行要问"是哪个加载器"（实例行标志、默认分组再问一遍、频道判定还要问版本类型），三个问题各自把 `wtfml.meta` 读一遍、再各自把合并过的版本 json 认一遍（扫 `libraries`、展开 `arguments.game`）。现在 `VersionManager::instanceTraits()` 一次返回加载器名、加载器版本、版本类型；meta 读一次，json 只在缺答案时才认，结果记在 `mergedVersionJsons` 里（`MergedJsonEntry`）。`instanceModLoader()` 变成它的一层包装。

分段探针（`TEMP REFRESH-PROBE`，打在 `refreshInstalledVersions()`，量完已删；每进程两轮刷新，单位 ms）：

| 段 | 改前（6 轮） | 改后（8 轮） |
| --- | ---: | ---: |
| `scan`（`installedVersions()` 扫盘） | 17–25 | 18–24 |
| `parts`（`displayParts()` 那圈） | 1–9 | 1–11 |
| `marks`（每行标志 / 分组 / 频道） | 35, 39, 43, 61, 63, 121 | 41, 42, 42, 102（进程第一轮）；1, 1, 2, 2（第二轮） |
| `fill`（`rebuildInstanceTree()`） | 38, 40, 42, 43, 45, 50 | 3–6（每轮） |

进程第一轮刷新仍要 41–102 ms（102 是冷盘那次），付的是"200 份版本 json 各解析一遍"的一次性成本；第二轮起 1–2 ms。改前每一轮都付 35–63 ms。`fill` 一起掉下来，是因为分组那一趟原来对每个实例各自问一次加载器和类型。无 meta 的实例走 json 那半，收益同样是一轮只认一遍，没有 A/B 数字。

验证：`verify_instances` 的 QQ 一段（26 项）钉住三条契约：meta 写了加载器就以 meta 为准、没写才去 json 的 `libraries` 认（含薄 json 从父版本继承）；`clearVersionJsonCache()` 之后必须重新认；外部直接改 `wtfml.meta`，同一会话的下一次问就看得见。复跑 `verify_instances` 1657/1657。

#### 实例目录扫描

`resolveInstance()` 里 `DirListing` 原来先 `entryList("*.jar")` 再 `entryList("*.json")`，是两趟完整目录读取。现在 `InstanceFiles::scanDir()` 一趟 `entryList(QDir::Files)` 取全，按后缀分进两个表；顺序逐字不变（按文件名排），后缀比较不区分大小写（`A.JAR` 改之前就是候选 jar）；目录不存在时 `entryList()` 给空表，原来的 `dir.exists()` 早退一并去掉。分段探针里 `marks` 也变了（第一次 94 → 62、之后 44 → 25），那是进程第一轮解析 200 份 json 的一次性成本，受磁盘/AV 状态影响大，不计入这次的收益。验证：`verify_instances` J 段与 `InstanceFileTests` 真值表；整轮 `ctest` 39/39。

### 启动第一屏别用默认字体里没有的字形

#### 主页那颗箭头

上一步之后启动是 615–625 ms。往下拆：`setupUi()` ≈ 335–358 ms，其中四页 ≈ 296–316 ms，几乎全在主页（271–275 ms），主页里又几乎全在右栏账号卡片的几何计算：

```
STARTUP-PROBE home left 1        ← 左栏全部搭完，1 ms
STARTUP-PROBE home card 1        ← 卡片外壳，1 ms
STARTUP-PROBE home account 10    ← 账号按钮 + 三个标签，9 ms
STARTUP-PROBE home viewer 10     ← SkinViewer 构造
STARTUP-PROBE home skin 10       ← 兜底皮肤
STARTUP-PROBE home minheight 279 ← profileCard->heightForWidth(...) 这一段 269 ms
```

`heightForWidth()` 逐个问子控件的 `sizeHint()`（写法见 `MainWindowUI::setupHomePage()` 里那颗 `profileCard`，对象名 `homeProfileCard`），逐个计时：

```
STARTUP-PROBE carditem QPushButton 264   ← 就是这一下
STARTUP-PROBE carditem SkinViewer 0
```

裸 `QPushButton` 量 `sizeHint()` 只要 7 ms；带上这套属性（kind / homeAction / accountHeader）、带子布局也是 0 ms。差别只剩那颗箭头 `QLabel("⌄")`：**U+2304 不在默认界面字体的覆盖表里**，Qt 第一次量这段文字就要去字体库里做一遍回退查找：

```
STARTUP-PROBE probebtn   QSize(54, 34) 7     ← 裸按钮
STARTUP-PROBE glyph      QSize(10, 19) 268   ← 就一个 "⌄"
STARTUP-PROBE plainlabel QSize(24, 18) 0     ← 中文/ASCII 不付这笔
```

不是 QSS、布局或皮肤，是一个字形没在默认字体里。改法：箭头改用 `VersionIcons::chevron()` 画的位图（和底栏、版本树里的箭头同一份笔画），控件、尺寸、换主题重画由 `Theme::follow()` 管；U+2304 从启动路径上拿掉。A/B 数字见上表，`git stash` 前后各编一次，不带探针步骤的探针构建（`WTFML_PERF_PROBE=ON`、Release）各 n=3。

> 后续：主页右栏那张账号卡片（连同这颗箭头）已经删掉，账号入口挪到导航轨底部（头像 + 名字，点开账号弹层）。下面这条结论照旧适用于启动第一屏上的任何字形。

这 270 ms 是字体回退机器的一次性初始化，不是每颗字形的价。同一进程里接着量别的回退字形都是 0 ms：

```
GLYPH-PROBE ascii   QSize(21, 16) 7
GLYPH-PROBE cjk     QSize(24, 16) 0
GLYPH-PROBE chevron QSize(9, 16) 271   ← U+2304，第一次回退查找
GLYPH-PROBE check   QSize(12, 16) 0    ← U+2713，后面的都免费
GLYPH-PROBE warn    QSize(17, 16) 0    ← U+26A0
GLYPH-PROBE chevron-again QSize(9, 16) 0
```

所以改动的效果是"这笔钱不再压在启动上"：首次画出别的页（实例文件页的 `⚠`、任务中心的 `✓` / `✗`）时仍会付一次，下一小节把这些清掉。绝对值取决于这台机器默认字体里有没有那一格；"启动第一屏别用字体里没有的字形"这条规矩与机器无关。

#### 界面正文里的回退字形

别的页正文里还有 `✓` / `✗` / `⚠` / `☑`，谁先画出来谁付那约 270 ms。测量用临时探针 `build/tmp-wtfml-fontprobe/main.cpp`：一个码点一个独立进程，量第一次 `QFontMetrics::horizontalAdvance()` 的耗时（回退机器是进程内一次性的，连着量一串会让后面全是 0）。判据只有一条：主字体里有没有。`QFontMetrics::inFont()` 不行，它问的是整条回退链，本机上每个字符都回 1。

```
U+0041 A     metrics=6ms      U+2304 ⌄     metrics=281ms
U+2190 ←     metrics=4ms      U+2303 ⌃     metrics=275ms
U+2192 →     metrics=4ms      U+26A0 ⚠     metrics=277ms
U+2022 •     metrics=4ms      U+2713 ✓     metrics=279ms
U+00D7 ×     metrics=4ms      U+2717 ✗     metrics=272ms
U+2605 ★     metrics=4~5ms    U+25B6 ▶     metrics=287ms
U+25A0 ■     metrics=4ms      U+2610 ☐     metrics=294ms
U+25A1 □     metrics=4ms      U+2611 ☑     metrics=276ms
U+25CF ●     metrics=4ms      U+24D8 ⓘ     metrics=285ms
U+203B ※     metrics=4ms      U+23F3 ⏳    metrics=277ms
U+221A √     metrics=4ms      U+2194 ↔     metrics=277ms
U+FF01 ！    metrics=4ms      0x1F3xx 那一片（emoji） 未测，按回退字形对待
```

`ui/TextMarks.hpp` 是唯一出处（五格 + 三个"记号 + 空格 + 正文"的重载）：

| 原来 | 现在 | 首次排版 |
| --- | --- | --- |
| `✓`（任务中心、日志、升级向导步骤） | `√` U+221A | 279 → 4 ms |
| `✗`（同上） | `×` U+00D7 | 272 → 4 ms |
| `⚠`（预设页、键位冲突、原理图兼容提示） | `※` U+203B | 277 → 4 ms |
| `☑` / `☐`（迁移 / 升级计划表） | `■` / `□` U+25A0 / U+25A1 | 294 / 276 → 4 ms |
| `▶ 启动实例`（实例概览主动作） | `启动实例` | 287 → 0 ms |

`○ ● → • ★` 本来就在主字体里。注意：`TextMarks.hpp` 头注释列了不许再用的字符（`✔ ✘ ⚡ ▶ ◀ ↻ ⟳ ⓘ ℹ ⌛ ⏳ ✎ ✏ ⌄ ⌃ ↔`），它们是同一套回退字形，要图标走 `VersionIcons`。`tests/ui_check/modules/UiTaskCenterChecks.cpp` 的 I1 直接对 `TextMarks::done()` 那几格的字符本身下断言，有人把 `✓` 写回去会红；任务中心 I1/I2、任务详情 I6、原理图 SG1、迁移计划、实例补全那句日志的断言也改成对 `TextMarks` 下断言。

限制：用户在 Minecraft 日志、模组名、服务器 MOTD 里带进来的回退字形照样会触发一次（外部数据），保证的是界面自己写的话不碰回退路径；数字来自本机（Windows 11 中文版，默认界面字体 Microsoft YaHei UI 9pt）。

## CI 分片与缓存

```powershell
pwsh -File tools/perf-ci.ps1 -Limit 8
```

只调 GitHub REST 的 GET（`/actions/runs`、`/actions/runs/{id}/jobs`），凭据用 git 里已存的那一份，token 不打印。

2026-10-25：最近 5 次运行的 `plan` 与 `build-and-test` 都在 2 秒内失败、`runner_name` 为空、没有任何步骤，check-run 注解是：

> The job was not started because recent account payments have failed or your spending limit needs to be increased. Please check the 'Billing & plans' section in your settings

CI 在那天没有真正跑过，所以分片/缓存耗时没有可测对象，要等账号计费处理完（此后没有重测）。证据：`build/perf-ci-20261025-185917/`（`ci.json` 里每次运行每个作业的结论）。

## 界面交互

验证工程是 `-O0`，量不了产品的手感，所以有一份只用于测量的产品构建 `-DWTFML_PERF_PROBE=ON`（默认 OFF，和 `WTFML_DIAG_DOWNLOAD` 同一模式）：

```powershell
$Compiler = 'D:/Qt/Tools/mingw1310_64/bin/g++.exe'   # tools/perf-build.ps1 的默认值
$QtPrefix = 'D:/Qt/6.10.1/mingw_64'
cmake -S . -B build/perf-probe -G "MinGW Makefiles" `
    '-DCMAKE_BUILD_TYPE=Release' `
    "-DCMAKE_CXX_COMPILER=$Compiler" `
    "-DCMAKE_PREFIX_PATH=$QtPrefix" `
    '-DWTFML_BUILD_TESTS=OFF' '-DWTFML_PERF_PROBE=ON' `
    '-DWTFML_STRICT_WARNINGS=ON' '-DWTFML_WARNINGS_AS_ERRORS=ON'
cmake --build build/perf-probe --parallel 8
```

探针在 `src/perf/PerfProbe.cpp`：argv 里带 `--wtfml-perf-probe=<文件>` 才动，否则这个 exe 和普通启动器一样。它按用户点的按钮发动作（`TitleBar::navButton()`、设置页的主题下拉框），不绕业务层。

- 每步量两段：`actionMs`（同步那一截，翻页后的懒加载/列表重建都在里面）和 `repaintMs`（把整窗立刻重画一遍，是上限，真实使用只重画脏的几块）。
- 首帧守卫：首帧 = `actionMs + repaintMs`；异步才出现的东西（如后台快照到位后才摆的预设弹框）用 `nestedFirstFrameMs`。`waitMs`（等数据）不算首帧。阈值 50 ms，超了又不在 `tools/perf-firstframe-allowlist.txt` 里，探针以非零退出（`firstFrameGuard.failed`），这一趟测量算失败。
  - 允许名单是 `键<TAB>值` 的纯文本，键 = 探针步骤名，值 = 放行时记录到的参考首帧（不参与判定）；只许删不许加，修好一条删一条。
  - `scan:` / `theme:` / `tasks:` / `presets:` / `concurrent:` 是故意同步的扫描、换主题重刷或合成负载，`*-wait` 是等待那一半，都不进守卫。
  - 守卫只认 Release 探针的数。`ui_check_surface_sweep` 的 offscreen `-O0` 数字只能横向比，不拿来判。
- 100 s 硬收尾：那一刻还没走完就按已有的几步落盘，JSON 里写 `hardFinalized: true`。启动脚本只等 120 s，验收配置到点会关窗，而中途关窗时报告根本不会生成；网络卡在某一步的等待里、或者某一步弹出了提示，都会走到这一档。它只决定收不收尾，不改任何一步的量法。
- 20 ms 的 `Qt::PreciseTimer` 看门狗记主线程空档：`maxGapMs` 含 20 ms 节拍，`maxStallMs` 是减掉节拍之后的值，`over50ms` 数超过 50 ms 的节拍。看门狗在 `app.exec()` 之前就开始，所以最长空档包含启动期那一段。
- 步骤：先单独跑一遍本地 Java 扫描（`scan:java`）→ 四个导航页各一次 → 四个主题预设各一次 → 回主页 → 还原主题 → 再进一次设置页（`nav:settings-again`，第一次与第二次的差就是首次 Java 扫描的价）→ 回主页。卡顿归属（`stalls.maxGapFromStep/maxGapAtStep`、`slowSpans` 保存 50 ms 以上的跨度）和采栈见 [MAIN_THREAD_STALLS.md](perf-notes/MAIN_THREAD_STALLS.md)。

```powershell
pwsh -File tools/perf-startup.ps1 -Probe -Runs 3 -Instances 0  -Exe build/perf-probe/WTFMinecraftLauncher.exe -ReportDir build/perf-probe-empty-n3
pwsh -File tools/perf-startup.ps1 -Probe -Runs 3 -Instances 40 -Exe build/perf-probe/WTFMinecraftLauncher.exe -ReportDir build/perf-probe-40-n3
```

### 2026-10-25 基线（`build/perf-probe/`，Release `-O3`、只编产品、探针 ON；n=3 中位）

| 步骤 | 空目录 动作 ms | 空目录 重画 ms | 40 实例 动作 ms | 40 实例 重画 ms |
| --- | ---: | ---: | ---: | ---: |
| `scan:java`（单独跑一遍本地 Java 扫描） | 72.7 | 0 | 76.3 | 0 |
| `nav:home` | 0 | 0.9 | 0 | 0.9 |
| `nav:instances` | 28.0 | 3.8 | 30.1 | 4.5 |
| `nav:download` | 4.9 | 3.2 | 5.1 | 3.5 |
| `nav:settings`（第一次） | 86.0 | 4.7 | 86.1 | 4.6 |
| `theme:emerald`（本来就是它） | 0 | 1.3 | 0 | 1.4 |
| `theme:ocean` | 52.5 | 2.8 | 54.4 | 3.7 |
| `theme:dark` | 41.4 | 3.0 | 40.9 | 2.9 |
| `theme:system` | 40.1 | 3.3 | 41.6 | 3.3 |
| `nav:home-again` | 3.9 | 4.0 | 3.9 | 4.1 |
| `theme:restore` | 39.6 | 5.4 | 39.7 | 5.5 |
| `nav:settings-again`（第二次） | 3.9 | 3.8 | 4.2 | 4.1 |
| `nav:home-final` | 3.2 | 3.7 | 3.4 | 3.8 |

主线程（20 ms 看门狗，每跑约 79 个节拍）：

| 场景 | 最长空档 | 减掉节拍 | 超过 50 ms 的节拍 | 窗口可见 |
| --- | ---: | ---: | ---: | ---: |
| 空目录（n=3） | 96 / 101 / 124 ms | 76 / 81 / 104 ms | 5 / 5 / 7 次 | 551–579 ms（中位 566） |
| 40 个实例（n=3） | 101 / 106 / 116 ms | 81 / 86 / 96 ms | 5 / 7 / 8 次 | 610–615 ms，另一次 1064 ms |

证据：`build/perf-probe-empty-n3/`、`build/perf-probe-40-n3/`（每次的 `run-NN-probe.json` 和中位表在 `summary.md`；`run-00` 是热身，不进结论）。

读出的事：

1. 第一次进设置页 86–90 ms，第二次 4 ms；差的约 82 ms 里 73 ms 是本地 Java 扫描（`scan:java` 单独量 72.7 / 76.3 ms，这是本机有几份 JDK 时的价）。`scan:java` 排在最前，所以表里 `nav:settings` 的扫描已是热缓存，86 ms 是"扫描（热）+ 首次铺开"，冷启动那一跑（没有 `scan:java` 步骤）是 89.9 ms。这一处已改成后台扫描，见下。
2. 换主题 40–54 ms（`ocean` 最贵），能感觉到一顿；"换成已经在用的那一档"是 0 ms，控制器里的去重生效。这一处已优化，见下。
3. 40 个实例几乎不动"点实例页"（28.0 → 30.1 ms）：实例列表由代理画、不建行控件，这一层没有随实例数线性涨。
4. 主线程最长空档 96–124 ms（减节拍 76–104 ms）比任何单个动作都长，里面含启动期；归属靠 [MAIN_THREAD_STALLS.md](perf-notes/MAIN_THREAD_STALLS.md) 的采栈。
5. 探针构建的窗口可见时间 551–615 ms（40 实例有一次 1064 ms 离群值，中位不受影响），比"启动与就绪"那 728–851 ms 短；两者构建目录和 exe 不同，不能相减。

### 设置页 Java 扫描移出 GUI（2026-10-25）

基准 `f702eeb`，沿用同一个 `build/perf-probe`、Release、Qt 6.10.1，不改探针步骤；各预热一次、测三次、0 实例。测量期间另有并行 2 的验证编译，不是空闲机器基准。

| 首次 `nav:settings` | 三次 actionMs（不含预热） | 中位数 | repaint 中位数 |
| --- | --- | ---: | ---: |
| 修改前 | 110.9 / 113.2 / 109.6 | 110.9 ms | 5.7 ms |
| 修改后 | 17.0 / 18.5 / 19.6 | 18.5 ms | 4.8 ms |

同步翻页开销降约 83%。扫描工作没有消失，只是不再阻塞 GUI；探针仍故意先同步执行 `scan:java` 来测扫描本身，所以总看门狗峰值不代表优化后的翻页阻塞。

实现：首次扫描和自定义 Java 探测在后台执行，输入捕获 Java 根目录/路径；重复刷新合并，目录或路径改变后旧结果作废，控制器销毁后不回调旧界面；显式检测/下载结果优先于旧自动扫描；扫描结果只更新管理展示，不自动改写用户 Java 选择，不提前下载运行时。

证据：`build/perf-java-before-async-20261025/`、`build/perf-java-after-async-20261025/`（两份 `startup.json` 均 `registry.restoredVerbatim=true`）。功能验证 `20261025-195745-67ed6c08`：主窗口 2696/2696、Java 管理专项通过（合计 99.04 s），新增九条受控后台任务检查（即时返回、界面事件、去重、作废、析构回调）；`20261025-200518-3e90d6a3` 普通启动器构建成功，网络诊断自检通过（18.98 s）。

### Program Files 兜底扫描：只枚举目录 + 根去重（2026-12-05）

`ensureJavaForVersion()` 最后那道兜底扫的是整个 Program Files。原来按**文件**枚举，一条 20 s 预算里绝大多数条目与 Java 无关；`ProgramW6432` 在 64 位进程里恒等于 `ProgramFiles`，同一棵树被走两遍；每个候选还要冷启一次 `java -version` 认版本（单个超时 5 s）。

改法：只枚举目录、每个目录探一次 `dir\java.exe`（Java 要么在运行时根下，要么在 `bin` 下，后者在被枚举到 `bin` 这个目录时命中，候选集不变）、根目录按 canonical path 去重、认版本先读运行时根下的 `release`（`probeJavaMajorVersion()` 的"路径 + 修改时间"缓存，失败也缓存），扫描那一趟的探测超时 1.5 s。

量法：按同一套根目录与规则用 PowerShell 枚举（只读目录名与属性，不读文件内容），本机 NVMe、Defender 实时保护关闭，`C:\Program Files` + `C:\Program Files (x86)`：

| 口径 | 条目数 | 候选 java.exe | 起进程次数 |
| --- | ---: | ---: | ---: |
| 改前（三根按代码顺序各走一遍、按文件枚举） | 168533（文件 + 目录） | 4 | 4 |
| 改后（两棵去重、只枚举目录） | 5991（目录） | 4 | 0–2 |

条目数降到 3.6%，候选集不变。改后还起进程的只有没有 `release` 的老布局（本机是 Oracle 那两个 `javapath` 转发桩），有 `release` 的（Eclipse Adoptium 17、HONOR 自带的 JRE 8）一次都不起。

限制：没有应用内 A/B —— 这条路径要"本机没有匹配主版本"才走到，探针里造不出来；上表只当条目数和起进程次数的依据，不换算成扫描总耗时（同一份枚举在 PowerShell 里每条约 180 µs，比 `QDirIterator` 大一个量级）。放弃超时时那条 `qWarning` 现在带「目录数 / 遍历 ms / 验证 ms / 起进程次数」，用户机真超时能一眼看出慢在遍历还是慢在验版本。

### 起进程认版本的两道时限，加 PE 头预检（2026-12-05）

ci-core 在 2026-12-05 那次跑了 900 s 被 `exit 124` 杀掉，卡在 `=== N. Program Files 兜底扫描 ===` 之后：用例拿一份**文本文件**当假 `java.exe`，让产品去起进程问版本。同样这一趟，本机 `QProcess::start()` 立刻返回 `ERROR_EXE_MACHINE_TYPE_MISMATCH`（0 ms，`waitForFinished` 直接 false，实测见下表），CI 的 Windows Server 上再也没有出过一行输出，直到阶段被砍。那条路上能无限期等下去的就只有 `QProcess::start()` 里那条 `CreateProcess`（Qt 6 直接在同一条线程上调它，没有超时参数、没有工作线程），所以写在它**之后**的 `waitForFinished(1500)` 一次都没轮到。

本机最小复现（`QProcess` 完全照 `runProcess()` 的形状，Windows 11 客户端 / MinGW 13.1 / Qt 6.10.1）：

| 交给 `start()` 的文件 | `start()` 之后 state | `waitForFinished(1500)` | 耗时 |
| --- | --- | --- | ---: |
| 7 字节文本 `fixture` | NotRunning | false | 0 ms |
| `MZ` + 200 字节垃圾 | NotRunning | false | 0 ms |
| 空文件 | NotRunning | false | 0 ms |
| 不存在的路径 | NotRunning | false | 0 ms |
| 真 exe、`exit 3` | Running | true（exitCode 3） | 25 ms |
| 真 exe、`ping -n 30`（挂住） | Running | false | 1513 ms |

也就是说"起不来"这条路在本机根本不花时间，`waitForFinished` 那 1.5 s 只在进程真的起来了才起作用。

改法两条，都落在 `probeJavaMajorVersion()` 起进程那一趟上：

- **PE 头预检**（`looksLikeWindowsExecutableImage()`）：先读 64 字节 DOS 头，按 `e_lfanew` 读 24 字节 PE 头，机器类型只认 i386 / x86_64 / ARM64。不是这个形状的文件（文本、空文件、截断的、`e_lfanew` 离谱的）**一次进程都不起**，直接按"认不出主版本"算。真 java.exe 一定是 PE 映像，两小段文件读的代价可以忽略；玩家机器上坏掉的 java.exe 同样走这条，不会再让启动器去拉起一份坏映像。
- **线程级 deadline**（`runVersionProbeWithDeadline()`）：起进程那一趟挪到一条临时线程上跑，调用线程最多等 `超时 + 收尸 2 s`，等不到就按"认不出来"返回、那条线程随进程退出一起收。扫描那一趟另外按候选收敛超时：单个候选的超时取「1.5 s」与「预算剩多少」里的小者，每个候选之前也看一眼预算，所以最坏是「20 s 预算 + 一个候选」，不是「20 s 预算 + 每个候选都满超时」。


### 任务列表局部复用（2026-10-25）

测量构建增加固定视图负载：200 条任务（20 进行中、180 已完成），每条两步，按 150 ms 间隔更新 20 次，每次只变一条进行中任务的进度/说明。用真实 `TaskCenterPanel` 控件、内嵌三列布局和真实绘制；不创建下载器或游戏进程，所以只反映视图刷新成本，不含网络吞吐、下载线程争用或完整账本接线。窗口 900×620、40 个合成实例；同机同 Release 探针，前后各预热一次、计三次，测量时不并行编译。

| 指标 | 修改前（每趟中位） | 最终修改后（每趟中位） |
| --- | --- | --- |
| 单条更新 actionMs，20 次/趟 | 61.1 / 60.1 / 61.0 ms | 1.8 / 1.8 / 1.8 ms |
| 所有更新 actionMs 范围 | 58.9–64.4 ms | 1.7–2.6 ms |
| 首次展开 actionMs | 79.8 / 81.4 / 79.5 ms | 77.9 / 78.0 / 81.1 ms |
| 整趟最差主线程阻塞（含其他探针步骤，已减 20 ms 节拍） | 107 / 94 / 99 ms | 104 / 92 / 111 ms |

刷新中位约降 97%，首次展开没有变慢，整趟最大阻塞没有改善。做法是只复用未变化的行，改变的行仍按原规则创建；行号、回调版本、调色板/字体和所有行内展示字段参与失效；详情独立读取最新快照，滚动位置更新后保留。不是完整虚拟列表，首次创建、左栏和详情重建仍有成本。曾出现首次展开变成约 110 ms 的中间版本，原因是无滚动时也强制同步布局；最终仅在恢复非零滚动位置时强制布局。

证据：改前 `build/perf-task-before-20261025/`（exe MD5 `0654703fb1ce04409ad973b49550f5ed`），最终 `build/perf-task-final-20261025/`，均 `registry.restoredVerbatim=true`。复现：`tools/perf-startup.ps1 -Exe build/perf-probe/WTFMinecraftLauncher.exe -Probe -Runs 3 -Warmup 1 -Instances 40`；JSON 的 `taskWorkload` 标明合成来源与行数，`tasks:open-200`、`tasks:update-NN`、`tasks:close` 是对应步骤。

失败记录：`build/perf-task-after-20261025/` 预热成功、首次计量提前结束且无报告，未定位根因（当时另有验证编译，但没有证据说是它）。旧脚本把"已退出"误记为 `cleanExit=true`、未保存退出码，已改为记录实际退出码、非零时报错、缺报告仍失败；之后两套空闲复测各三次完整通过。中间结果不用于前后对比。功能验证 `20261025-205703-6211941e`：ui-refresh、install-layout、lifecycle、theme 四模块通过，新增检查覆盖持续进度、未变行保留、滚动位置、详情新鲜度、回调替换、调色板变化和移除释放；`20261025-205805-3251de49` 的 workspace、activity-selection 通过（0.82 s）。

### 大量预设筛选与后台目录读取（2026-10-25）

分三种成本测量：

1. **视图**：1000 条合成预设（半数"建筑"、半数"生存"，含名称/说明、默认标记、类别），依次搜索七个字符串（全匹配、半匹配、清空、数字、说明、无匹配、再清空），只调用真实输入框。
2. **磁盘**：启动沙盒里新建随机临时目录，写 1000 份有效 UUID 预设及顺序索引，用生产 `Presets::list()` 连读三遍（只含元数据，不是复杂配置/模组文件）。
3. **后台读取**：同一临时目录交给生产 `CatalogLoader`，记录提交、完成总耗时及读取期间 GUI 定时器。该步骤不含主窗口导航、实例下拉框和完整控制器完成回调的成本，页面接入由受控模块测试验证。

同机 Release，40 个合成实例、900×620 窗口，前后各预热一次、计三次，测量期间无并行构建/测试：

| 指标 | 原实现（逐趟） | 新实现（逐趟） |
| --- | --- | --- |
| 创建 1000 行视图 actionMs | 14.3 / 14.0 / 14.3 | 8.9 / 9.3 / 9.1 |
| 七次搜索 actionMs 中位 | 6.2 / 5.8 / 5.9 | 0.5 / 0.6 / 0.6 |
| 七次搜索范围 | 0.5–6.7 ms | 0.4–1.0 ms |
| 同步读取 1000 份元数据 | 未测 | 首读 2491.1 / 2477.8 / 2545.1 ms |
| 后台读取完成耗时 | 未测 | 2595 / 2529 / 2589 ms |
| 后台提交 actionMs | 未测 | 0.0 / 0.1 / 0.0（四舍五入到 0.1 ms） |
| 后台读取期间 GUI 心跳数 | 未测 | 83 / 81 / 82 |
| 后台读取期间最大 GUI 间隔 | 未测 | 44 / 41 / 45 ms（含 20 ms 节拍） |

搜索中位约降 90%；文件读取本身仍约 2.5 s，扫描移出 GUI 避免的是整段同步阻塞，不是 I/O 加速。同步测试的最大间隔约 2.5 s（标签 `presets:read-store-*`，造数也会阻塞）是探针故意同步读取的结果，后台响应单看 `backgroundPresetStore`。此后读盘本身的优化（缓存、并行、落盘）见 [PRESET_LIST_IO.md](perf-notes/PRESET_LIST_IO.md)，现在 1000 份冷读 0.40 s。

实现：普通预设页首次打开走后台加载，重复打开同一在途目录合并，同步刷新会作废在途结果；工作线程只捕获根路径/读取函数、完成回 GUI，控制器或页面销毁后不操作旧控件；搜索/分类用代理模型保留源条目，列表刷新后按实际可见选中项显示详情；加载与错误提示放在滚动编辑区外，加载期间禁用修改，未解决的坏预设仍明确展示。作废只丢弃结果，不中断进行中的文件读取，协作式读取取消尚未做。

证据：原视图 `build/perf-preset-before-20261025/`（exe MD5 `a69ad3eef94e58ab82c9668a9cd7aecc`），新视图/读取 `build/perf-preset-async-20261025/`，均 `registry.restoredVerbatim=true`；`build/perf-preset-final-20261025/` 记录同步扫描原始成本（`presetStoreWorkload.ok=true`）。探针后台等待最多 30 s，整个探针进程受启动脚本 120 s 限制，样本准备/行数校验失败返回非零。测量构建曾因新增 Host 字段缺默认初始化在严格警告下失败，补了默认初始化后通过。功能验证：`20261025-213510-15e5e224` preset-install 通过（1.15 s，覆盖 1000 条源模型稳定性、搜索/类别组合、默认切换、坏项不可操作、隐藏请求项回退，后台加载去重、根目录代际、显式作废、GUI 交付、加载中响应、提示位置、控制器/页面生命周期）；`20261025-213614-450707b8` ui-refresh/install-layout/lifecycle/theme 通过（2.50 s）。

### 换主题：只给露着的滚动条重挂样式（2026-10-31）

```powershell
pwsh -File tools/perf-startup.ps1 -Probe -Runs 3 -Instances 0 -Exe build/perf-probe/WTFMinecraftLauncher.exe -ReportDir <目录>
```

上面基线里换主题是 40–55 ms 一档。在 `Theme::apply()` 里临时加 `THEME-PROBE` 计时（`setPalette()` / `styleScrollBars()` / `repolishWidgets()` 三段各一行 `qInfo`，量完已删）拆开看，空目录夹具、拆分前后各两轮、只列真换了主题的四次（探针构建 md5 `ad5ef306` → `21a6933b`，最终 `76b1a0d5`）：

| 段 | 改前 ms | 改后 ms |
| --- | ---: | ---: |
| `setPalette()` | 0.36–1.08 | 0.36–0.82 |
| `styleScrollBars()` | 14.7–25.9（ocean ≈ 25，其余 ≈ 14.7–16.0） | 0.05–0.36 |
| `repolishWidgets()` | 22.5–26.7 | 22.5–25.7 |

原注释写"很便宜"的 `styleScrollBars()` 其实是第二贵的一笔：它对 `QApplication::allWidgets()` 里每一根 `QScrollBar` 单独 `setStyleSheet()`，一次切主题要给全应用几百根一起重挂。现在只处理 `isVisible()` 的；藏着的滚动条身上记的代数标记仍是旧的，`ScrollBarStyler`（应用级事件过滤器）收到 `QEvent::Show` 时发现标记不对才补一发，所以它们第一次露出来时颜色已是新的。

最终（同一台机器、同一份探针配置、空目录夹具，n=3 中位；改前 md5 `ea78d72f`，改后 `76b1a0d5`）：

| 步骤 | 改前 ms | 改后 ms |
| --- | ---: | ---: |
| `theme:ocean` | 54.9 | 28.9 |
| `theme:dark` | 40.6 | 26.5 |
| `theme:system` | 40.1 | 26.6 |
| `theme:restore` | 41.1 | 24.9 |

同一份报告里其余步骤没动：`nav:instances` 25.6 → 25.1、`nav:settings` 9.9 → 9.2、`nav:settings-again` 3.5 → 3.9；窗口可见 595.0 → 610.3 ms（范围 579–607 / 600–613 互相叠着，这条路径不经过主题，不计收益也不计回归）。

剩下的大头是 `repolishWidgets()`（22.5–25.7 ms）。把它也改成懒的，需要每个藏着的控件在每次 `Show` 时自己记"这一身是哪一代主题"，漏一处就会有老配色停在屏上；要做得配钩子加真机视觉验收，目前没做。

验证：`ui_check` 第 ⑭ 组三条钉住"藏着的没有控件级样式 / 换主题不给它白跑一趟 / 一露头就补上新主题样式"，外加原有的滚动条配色检查。全量复跑：`ui_check` 3136/3136、`mw_check` 2722/2722、`verify` 6182/6182。限制：探针构建（Release、`-DWTFML_PERF_PROBE=ON`、只编产品）量的是换一次主题同步那一截，不含整窗重画那几毫秒。

### 安装确认弹窗：预设数据只扫一趟盘（2026-10-31）

路径：下载页 → 选版本 → 装 → 确认弹窗里的四类预设（游戏设置 / 模组 / 资源包 / 数据包）。原来弹窗按四类各问一次 `presetsInCategory()`，每类里都调 `availablePresets()`（即 `Presets::list()`，把每份 manifest 读一遍），最后为"复合预设"那张表再扫一遍并按份读 manifest：四类加大表共五趟全量扫盘，复合预设的 manifest 还在一趟里被读两遍。

现在 `PresetController::installPickerData()` 扫一次，复合预设每份只读一次 manifest，四类的选项由 `InstallPickerData::optionsFor()` 从这份快照派生；`InstallPageController` 用同一份数据拼四类和复合表，这一段不再碰盘。

折算（没有探针，按当时 1000 份预设单趟同步读 2.2–2.5 s 折算，未在弹窗上实测）：旧写法 1000 份时是五趟 ≈ 11 s 的冻结，新写法一趟；20 份时约 220 ms → 44 ms。

验证：`mw_check_preset_install` 新增十项（四类各自只出现自己的、复合预设的子项按父项次序出现在对应类里、缺的那一类不凭空造、未知类别回空、复合项带着父项名字和读回来的 `components`，不再第二次读 manifest）；复跑 `verify` 6182/6182、`verify_presets` 762/762、`ui_check` 3136/3136、`mw_check` 2722/2722。

### 五笔卡界面线程的活挪到后台（2026-11-14）

量法：Release 产品 exe（`verification` preset，ccache 自动套着），`--acceptance-profile <临时目录>`（设置与游戏目录都在里面，不碰真注册表）。夹具 = 20 份实例（版本清单那一条另跑 200 份）+ 一份重实例（60 模组 / 24 张 1920×1080 截图）+ 40 份预设 + 一张 4K JPEG。临时探针打在五处生产代码里（`TEMP-128`，量完已删），只记"这一段在界面线程上花了多久"；每项跑 3 次，表里给的是范围。

| 位置 | 改前（界面线程） | 改后（界面线程） | 改后（后台线程） |
| --- | ---: | ---: | ---: |
| 版本清单回来刷新实例，20 份 | 5 ms，扫盘 + 重建都在回调里 | 0 ms 发请求；3 ms 收尾（下一轮事件循环） | — |
| 同上，200 份 | 31–34 ms | 0 ms 发请求；17 ms 收尾 | 扫盘不在界面线程（差出来的那 14–17 ms） |
| 安装页「预设」弹框取数据，40 份预设、摘要缓存冷 | 25–26 ms | 0 ms（只发 `CatalogLoader` 请求） | 20–21 ms |
| 截图页 24 张缩略图解码 | 274–280 ms | 0 ms（只派发） | 40–45 ms（线程池） |
| `Glass::enabled()` ×2000 | 70–78 ms（35–39 µs/次） | 0 ms（<0.5 µs/次） | — |
| 同一张 4K 背景图解码 ×5 | 164–210 ms（每次 31–34 ms） | 34–38 ms | —（第一次 34–37 ms，后四次命中缓存） |

版本清单那条的"改前"比 125 那轮加载盘点里的 63 / 116 ms 小：那一份夹具带 `wtfml.meta`、盘是冷的，这里的热盘夹具扫得更快；要看的是"这一次回调还占界面线程多少"，不是绝对值。

五笔改动：

- `VersionManager::requestInstalledVersions()`：扫盘挪进 `QtConcurrent`，结果从 `installedVersionsScanned` 回来。每次请求 +1 一代，旧的（晚到的）直接丢，在途那一发被取消旗叫停；watcher 挂在版本管理器上，析构后不再回调。`MainWindow::refreshInstalledVersionsAsync()` 只在版本清单从网络回来那条路上用，同步入口 `refreshInstalledVersions()` 留给"改名 / 删实例 / 下载收尾"这些要立刻看见的场合。
- `PresetController::requestInstallPickerData()`：列表走 `Presets::CatalogLoader` 的异步快照（同一份目录的并发请求并进一趟），复合预设的 manifest 也在工作线程里读；安装页点「预设」不再在这一帧读盘，数据回来才摆弹框（布局不动）。
- 截图页缩略图：`QImageReader` 缩放解码放进 `QtConcurrent`，结果按 `路径|大小|修改时间` 缓存；列表项建出来就挂一张透明占位图，图回来只换内容，行高不跳。表头里"写得荒唐"（>64 MP）的那一份直接不解（原来会整张读一遍）。
- `Glass::enabled()`：四档判据（用户选的档 + 高对比度 + 系统透明开关 + 系统背板可用）一次读完缓存住；`setMode()` 写完当场失效，系统设置变化由 `install()` 装的过滤器在 `ThemeChange` / `ApplicationPaletteChange` / `ApplicationStateChange` 时失效。
- 主题背景图：`Theme::cachedImage()` 按 `路径|大小|修改时间` 缓存解码后的 `QImage`（按张数封顶 6 张），`ThemeBackground` 和 `Glass::Backdrop` 都走它；同一张图在换主题那一下只解一次。

验证：`verify_instances` 的 K128 两段（连着发两次只回最新那一发、对象析构后不再回调）、`ui_check_theme`（写设置后 `enabled()` 立刻反映新值，直接写盘 + `invalidateSettingsCache()` 同样生效）；`tools/check-test-modules.ps1` PASS。

### 工具箱按工具懒建（2026-11-14）

改法：`ToolboxPage` 构造只搭表头和目录页；某件工具第一次进才搭那一片（`ensureTool()` → `toolBuilt`），搭完留着。`ToolboxController` 在 `toolBuilt` 里给那一片灌表、恢复记住的输入、算初值。探针新加 `toolbox:tool:<键>`（从目录页点那一格）和 `toolbox:catalog` 两类步骤。

量法：`tools/perf-startup.ps1 -Probe -Instances 0`，看各趟 `run-*-probe.json` 的 `firstFrameMs`。改前和改后背靠背量，但当时另有成员在编译，负载记在表头里。改前那一列的工具页在 `nav:toolbox` 时已经全搭好，只是切过去；改后那一列是第一次进，要现搭。

| 步骤 | 改前（n=3 中位；负载 55–70%，无 cc1plus） | 改后 A（2 趟；负载 51–69%，6–11 个 cc1plus） | 改后 B（1 趟；负载 91–93%，4–5 个 cc1plus） |
| --- | ---: | ---: | ---: |
| `nav:toolbox` | 132.8 | 14.0 / 14.8 | 13.6 |
| `toolbox:tool:anvil` | 9.7 | 18.0 / 25.5 | 17.5 |
| `toolbox:tool:coord` | 14.8 | 24.5 / 25.2 | 25.2 |
| `toolbox:tool:beacon` | 24.8 | 43.7 / 48.7 | 48.0 |
| `toolbox:tool:brewing` | 19.9 | 36.1 / 35.7 | 37.7 |
| `toolbox:tool:text` | 20.3 | 38.3 / 32.8 | 39.1 |
| `toolbox:tool:banner` | 17.9 | 46.7 / 45.7 | **55.7** |
| `toolbox:tool:trim` | 22.5 | **56.5 / 54.6** | **63.1** |
| `toolbox:tool:download` | 17.8 | 27.0 / 24.4 | 23.9 |
| `toolbox:tool:server` | 16.2 | 19.6 / 18.9 | 18.7 |
| `toolbox:catalog` | 8.9 | 11.2 / 10.5 | 10.4 |

B 比 A 多做了一件事：纹饰页那十二个下拉框改成一个框一次整批插入。负载变了，所以这一项单独省了多少看不出来。

拆开量过一次纹饰页的第一次进：搭这一片本身约 2 ms。搭好以后挪进滚动区那两次重挂父对象，或者先就地搭在滚动区里，样式表都要把整棵子树重新过一遍，都是 25 ms 上下。灌下拉表、显示、布局之后是 30 ms 上下。先就地搭再显示，总数和先搭后挪一样，所以没留那个改法。

纹饰、旗帜两页第一次进时，在编译负载下会超过 50 ms 守卫，守卫会让这一趟以非零退出。空闲重量（2026-11-14，步骤 135；Release 探针，`-Runs 3 -Instances 20 -InstanceMods 60`；两轮分别记到开跑 45% / 37%、跑完 29% / 22% 的 `Win32_Processor.LoadPercentage`，没有 cc1plus、没有别的构建在跑）：`toolbox:tool:trim` 两轮各三趟 55.1 / 52.6 / 53.4 与 57.1 / 57.7 / 58.5 ms（中位 53.4、57.7）都在线上，按任务单进 `tools/perf-firstframe-allowlist.txt`（参考值 57.7，不进判定）；`toolbox:tool:banner` 两轮 42.3 / 39.8 / 39.6 与 41.0 / 38.7 / 40.9 ms（中位 39.8、40.9）在线内，没进名单。要把纹饰页压回线内，可以选空闲时分片预搭（每片 ≤16 ms），或者减少这一页的控件数。

### 实例文件页改成代理画行（2026-11-14，步骤 139）

文件管理八页（`InstanceFilesPage`）原来每一行 `setItemWidget()` 挂一套真控件（图标、名字、小字、开关、三颗工具按钮），进模组页那一下光建 60 行就要几十毫秒。现在行由 `InstanceFilesPage::RowDelegate` 画，数据全在条目上，刷新只换条目、视图不重建（做法见 [LIST_PAINT.md](perf-notes/LIST_PAINT.md)「现行做法」）。

量法：Release 探针（`-DWTFML_PERF_PROBE=ON -DWTFML_BUILD_TESTS=OFF`，严格告警当错误），`pwsh -File tools/perf-startup.ps1 -Probe -Runs 3 -Instances 20 -InstanceMods 60`，改前 = main 187b75f，改后 = 本分支，两边背靠背跑，同一台机器（Ultra 5 225H / 31.5 GB），没有别的启动器在跑。当天在线版本清单最新是 26.3，探针的安装页那段（`install:*`，OptiFine 没有 26.3）在改前改后两个 exe 上都卡到 120 s 不退出，和这一步无关；这次测量在两个 exe 里都临时加了一行"跳过安装页及其后几段"（量完已撤，没有提交），实例页那几步排在它前面，不受影响。CPU 负载（`Win32_Processor.LoadPercentage`）：改前那一趟开跑时 96%，改后那一趟开跑时 35%、跑完 56%。改前那趟负载更高，所以改前数字偏高一些，但改后三次都低于阈值。

| 步骤 | 改前首帧（3 次） | 改后首帧（3 次） | 改前 `files page refresh`（产品日志） |
| --- | ---: | ---: | ---: |
| `instance:page:mod` | 102.7 / 68.4 / 67.9 ms | 28.8 / 31.7 / 44.1 ms | 117 ms（60 条） |
| `instance:page:mod-second` | 91.8 / 60.2 / 63.5 ms | 20.0 / 20.7 / 23.8 ms | 91 ms（60 条） |

首帧 = `actionMs + repaintMs`（守卫口径）。改后 `files page refresh` 那条日志没再出现：它只在一趟刷新超过 40 ms 时才打印。`instance:page:mod` 和 `instance:page:mod-second` 已从 `tools/perf-firstframe-allowlist.txt` 删掉（138、139、140 都合入后名单剩 `instance:open-settings`、`instance:open-settings-again` 2 条；140 的纹饰页在空闲下仍超线，步骤 135 又加回 `toolbox:tool:trim`，见上一节）。

另外：`ui_check_files_rows`（`wtfml.files-rows`）钉住"60 行不建 60 套控件"（空页和 60 行时页面子控件数一样，视口里 0 个）和"点开关真改盘上文件名、刷新后滚动不跳"。

### 主页首次打开实例设置（2026-12-31）

Windows x64 同机、150% 缩放、1180 × 740 逻辑像素窗口。使用静态 Release 副本，各组独立 `--acceptance-profile`，开启 `WTFML_UI_EVENT_TRACE=1`。从向主页 `homeCurrentEdit` 发送鼠标释放事件前计时，到日志出现 `settings first idle` 为止。每格取 3 个新进程的中位数。后台图标任务和入场动画可能仍在运行。

| 夹具 | 0.7.0 本机构建 | v0.8.0 发布版 | dev 修复版 |
| --- | ---: | ---: | ---: |
| 单个空实例 | 148 ms | 708 ms | 128 ms |
| 两个实例，每个 600 个模拟模组、15 个存档，每个存档 40 个区域文件 | 169 ms | 757 ms | 178 ms |

单独撤掉 `InstanceFilesPage::repositionSelectionBar()` 的隐藏页判断，空实例中位数回升至 596 ms。隐藏文件页宽度还没确定，批量操作栏为试不同间距反复应用按钮样式。等文件页收到 `Show` 事件再排版，窄窗口仍可调整间距。概览也推迟了原理图和迁移目标的目录扫描。

### 实例设置按页懒建、收页不再换父容器（2026-11-14）

量法：探针构建（Release + `-DWTFML_PERF_PROBE=ON`，只编产品），沙盒夹具 = 4 份实例，第一份塞 60 模组 / 12 资源包 / 6 光影 / 5 数据包 / 8 存档 / 24 张截图 / 4000 行 `latest.log` / 24 份 config；改前改后各一趟（同一个夹具、背靠背）。测量时机器上另有两个成员的编译和一个别的探针在跑（负载 60% 上下），绝对值偏高，正式判定要等空闲时重跑；两趟都在 `install:*` 那一段被 100 s 硬收尾截断（`hardFinalized: true`），实例设置那一段之前已经走完。

| 步骤 | 改前 | 改后 |
| --- | ---: | ---: |
| `instance:open-settings` | 212.1 | 88.9 |
| `instance:open-settings-again` | 202.4 | 79.5 |
| `instance:close` | 131.4 | 10.7 |
| `instance:close-again` | 92.1 | 9.3 |
| `instance:page:launch`（第一次切过去，现在含建这一页） | 16.1 | 26.1 |
| `instance:page:logs` | 15.1 | 14.4 |
| `instance:page:mod` / `mod-second` | 51.6 / 47.5 | 56.0 / 47.5 |

产品自己的分段日志（`[UI timing]`，两趟的范围）：`settings dialog ctor` 30 → 9–10 ms，`overlay show settings` 113 → 42–49 ms，`settings first idle` 132 → 55–58 ms。

两类改动：

- 页第一次切过去才建（`InstanceSettingsDialog::ensurePage()`）：构造里只按 `pageCount()` 的顺序把堆叠页每一格的空位挖好、建出概览和「备份与操作」（后者要把概览上那几颗维护按钮搬走）。导航、`pageChoices()`、文件目录表这些都不靠"先把页建出来"——左栏那棵树本来就是按 `shownEntryKeys()` 现算的。
- 收页不换父容器：`OverlayHost::releaseContent()` 原来对每一页都 `setParent(m_parking)`"还回去"，实例设置这一页实测那一段 75 ms（整棵控件树重算继承的样式和调色板）。页自己声明 `wtfmlOverlayDisposesOnClose`（收页后由主人 `deleteLater()`）时只 `hide()`，删除照旧在 `pageClosed()` 那一发里办。

仍然超 50 ms 的是打开那一下（89 ms）：ctor 10 + 覆盖层挂载 49（换父容器 + 首帧铺开）+ 控制器那一段接线（读目录、认可用性、连几十条信号、`filesPage("save")` 那几处取页）；页本身已经不是大头。

### 列表与选择

实例文件页的大列表首绘/重列、反选的批量选择（1000 条：逐行 1279.164 ms / 1000 次通知，批量 1.430 ms / 1 次）见 [LIST_PAINT.md](perf-notes/LIST_PAINT.md)。

## 并发下载

2026-11-28，ATM9 1.1.1 的启动器日志记录最后一个 CurseForge 文件 `L_Enders_Cataclysm-3.16.jar` 为 127,993,805 字节，单次请求耗时 1,127,407 ms，约 111 KiB/s。用 `Range: bytes=0-0` 单独探测时，入口返回 404，文件直连节点返回 206 和同一总长度。调整后，较大的候选等分段名额，并从直连节点探测 ForgeCDN 分段。整包安装耗时待实测。

产品 exe 没有假网络注入点，验证工程又是 `-O0`，所以有测量专用的 Release 工具 `tools/perf_download/`（`-DWTFML_PERF_DOWNLOAD=ON` 才编，默认 OFF，不进 ctest、不进发布物）。它在本机 `127.0.0.1` 起一个 HTTP/1.1 文件服务器（走另一条线程，免得服务器 socket 写入和被测对象抢主线程），用产品同一份 `DownloadManager` 下一批文件，量：

- 整批完成时间与吞吐（`transferBytes` 合计 ÷ 实际耗时）；
- 失败数、SHA-1 是否逐文件核对通过；
- 主线程 20 ms 看门狗的最长空档（`max_gap - 20 ms`，口径同"界面交互"）；
- 每个文件的进度/字节信号次数。

```powershell
cmake -S . -B build/perf-download -G "MinGW Makefiles" `
  -DCMAKE_BUILD_TYPE=Release `
  -DCMAKE_CXX_COMPILER=D:/Qt/Tools/mingw1310_64/bin/g++.exe `
  -DCMAKE_PREFIX_PATH=D:/Qt/6.10.1/mingw_64 `
  -DWTFML_BUILD_TESTS=OFF -DWTFML_PERF_DOWNLOAD=ON
cmake --build build/perf-download --target WTFMLPerfDownload -j 8
pwsh -File tools/perf-download.ps1            # 全表；-Only '*seg*' 只跑一部分
```

脚本每例先热身一轮（只留覆盖结果），再测三轮取中位；结果落在 `build/perf-download-<时间戳>/`（每例一份 JSON + `summary.json`）。

### 2026-10-25（Release、Qt 6.10.1、n=3 中位）

| 用例 | 文件 | 并发 | 分段 | 限速 | 完成 | 吞吐 | 主线程最长空档 |
| --- | ---: | ---: | :---: | ---: | ---: | ---: | ---: |
| small-100MiB-c6 | 400 × 256K | 6 | – | 不限 | 681 ms | 146.8 MiB/s | 9 ms |
| small-100MiB-c12 | 400 × 256K | 12 | – | 不限 | 690 ms | 144.9 MiB/s | 24 ms |
| small-100MiB-c24 | 400 × 256K | 24 | – | 不限 | 685 ms | 146.0 MiB/s | 41 ms |
| small-100MiB-c48 | 400 × 256K | 48 | – | 不限 | 946 ms | 105.7 MiB/s | 169 ms |
| many-1000x64K-c24 | 1000 × 64K | 24 | – | 不限 | 1313 ms | 47.6 MiB/s | 34 ms |
| large-200MiB-plain-c24 | 40 × 5M | 24 | – | 不限 | 424 ms | 471.7 MiB/s | 40 ms |
| large-200MiB-seg-c24 | 40 × 5M | 24 | 是 | 不限 | 793 ms | 252.2 MiB/s | 98 ms |
| limit-4MiBps-24MiB-c24 | 24 × 1M | 24 | – | 4 MiB/s | 6122 ms | 3.9 MiB/s | 3 ms |
| limit-4MiBps-1000x32K | 1000 × 32K | 24 | – | 4 MiB/s | 7775 ms | 4.0 MiB/s | 20 ms |
| limit-8MiBps-2x5M-c24 | 2 × 5M | 24 | – | 8 MiB/s | 1321 ms | 7.6 MiB/s | 2 ms |
| limit-8MiBps-2x5M-seg | 2 × 5M | 24 | 是 | 8 MiB/s | 1252 ms | 8.0 MiB/s | 17 ms |

读法：

1. 并发档位在这条链路上不产生收益（c6 / c12 / c24 都在 144–147 MiB/s，c48 反而更慢）：loopback 没有往返延迟可摊薄，瓶颈是两边 CPU、单线程服务器与磁盘写。产品默认 24 的依据是 `DownloadConcurrency.hpp` 里那条广域网实测（6 路 138.76 s → 24 路 72.63 s），不能拿这张表反推"并发数无所谓"。
2. 分段在无时延链路上是净开销：同一批 200 MiB，plain 472 MiB/s、seg 252 MiB/s。分段的收益在单连接被限速或长肥管道一侧，不在本机。
3. 小文件的成本主要是每文件连接与调度：400 × 256K 是 146 MiB/s，1000 × 64K 掉到 48 MiB/s。
4. 主线程空档随并发数上升（6 路 9 ms → 48 路 169 ms），吞吐没跟着涨，48 档在这条链路上是纯负担。

### 速度上限被小文件放大（已修）

基准第一轮就跑出反例：1000 × 32 KiB、限 4 MiB/s，1.25 s 下完（25 MiB/s，6.25 倍上限）。QNAM 会把正文提前读进自己的缓冲，`finished` 那一刻缓冲里剩下的字节由 `stream->drain(reply)` 一次写完，这一段绕过令牌桶；文件比缓冲（256 KiB）小时整份都在这一段里。`DownloadManager` 改了三处（注释里有唯一出处）：

1. 限速时缓冲按"一拍分到多少"给（`throttledReadBufferBytes()`，一拍 = 100 ms 的份额 × 2，不低于 8 KiB），让 TCP 在源头上被按住；不限速仍是 256 KiB。
2. 收尾那一口记账：`finished` 时把缓冲区剩余字节从令牌余额里扣掉（允许余额为负）；`onSpeedPumpTick` 只抹正的余额（负数是已写出的字节，不是攒下的额度）。
3. 欠账没还清不发新作业：`pumpDownloadQueue()` 在余额 < 1 字节时直接返回，由限速泵下一拍补上再发车，否则小文件可以一个接一个"整份从收尾那一口过"。

| 用例 | 改前 | 改后 |
| --- | ---: | ---: |
| limit-4MiBps-24MiB-c24 | 4622 ms / 5.2 MiB/s | 6122 ms / 3.9 MiB/s |
| limit-4MiBps-1000x32K | 1250 ms / 25.0 MiB/s | 7775 ms / 4.0 MiB/s |

24 MiB 那跑略高于 4 MiB/s 是令牌桶 burst 容量（1/4 秒 = 1 MiB）允许的。

第一版按并发档位（24）去分缓冲，文件多时没问题，只开一两条作业时每条只剩几 KB，而限速泵每 100 ms 才读一次，速率跟设定值脱钩：

| 用例（2 × 5 MiB、限 8 MiB/s） | 按 24 路分、上限 256 KiB | 按在飞条数分、上限 256 KiB | 最终 |
| --- | ---: | ---: | ---: |
| plain | 8202 ms / 1.2 MiB/s | 2203 ms / 4.5 MiB/s | 1321 ms / 7.6 MiB/s |
| segmented（对照） | 1271 ms / 7.9 MiB/s | 1354 ms / 7.4 MiB/s | 1252 ms / 8.0 MiB/s |

第二列那 256 KiB 的封顶是新瓶颈：两条回复一拍最多读 512 KiB ⇒ 上限 5.1 MiB/s。最终版把分母改成 `activeDownloads` 的实际条数（这条回复自己此刻还没进表，+1），高水位 = 一拍份额 × 2，只用一个总内存闸（在飞条数 × 高水位 ≤ 32 MiB）兜极值，它只在限速超过约 160 MiB/s（手改值，预设里没有）时才真正钳住。前两列是当时的临时跑法，没留 JSON；第三列起是 `tools/perf-download.ps1` 的两个固定用例（`limit-8MiBps-2x5M-*`）。不限速路径未改：同一批小文件 c24 改前 141.8 MiB/s、改后 146.0 MiB/s（噪声内），`large-*` 两跑与改前同量级。

限制：loopback 量的是调度 / 写盘 / 主线程影响，不是广域网；服务器与客户端同机争 CPU 与磁盘；每个文件内容相同（只压连接与调度）；真实下载期间任务中心的刷新没量。

证据：`build/perf-download-report-20261025/`（改前全表）、`build/perf-download-report-before-limit-fix/`（改前限速用例）、`build/perf-download-report-20261025-final/`（上表：11 个用例、每例逐文件 SHA-1 核对通过）。功能回归：`build/verification-mingw13` 严格构建通过，`ctest` 38/38（354.20 s）。

## 智能体崩溃快照与日志检索（2026-11-24）

`logs.search` / `logs.readRange` 与 `crashSnapshot` 都在调用线程上跑，所以要量的是"一次调用会占住界面多久"。夹具是 `AgentLogIndexTests` 里按 `WTFML_AGENT_LOG_SCALE_MB` 生成的合成日志（每行约 70 字节，每 2 万行一条命中行），验证构建 `-O0`、NVMe、热缓存，单跑：

| 项 | 100 MB / 161 万行 |
| --- | --- |
| 首次建行索引 + 读 200 行（`readRange`） | 98 ms |
| 全文搜索 20 条（`search`，ASCII 词，字节匹配） | 353 ms |

改前同一份夹具在每行都做 `QString::fromUtf8` 的版本上是 847 ms；只解码要输出的行之后降到 353 ms。索引只存每行起始偏移（100 MB / 161 万行约 13 MB），按文件大小 + 修改时间失效，最多缓存 4 份。

量法：`WTFML_AGENT_LOG_SCALE_MB=100 ./build/verify-s53/tests/verify_agent.exe`，输出里找「日志规模测量」那一行；只打印，不断言（生成 100 MB 夹具要几秒，CI 不跑）。

限制：这是 `-O0` 验证构建、热缓存、合成内容的数字；冷盘、真实日志（行长分布更散）会更慢。搜索按 6 s 预算截断，没有异步化。

## 发布体积

2026-11-01：静态 Qt 的 `-O3` 单文件 73,531,415 字节，`strip --strip-unneeded` 后 43,288,540（−41.1%），导入 DLL 清单逐条相同；启动三跑 visible 原件 188 / 199 / 189 ms、去符号副本 171 / 185 / 190 ms，没有变慢。`-Os`（MinSizeRel）再去 4.9 MB，但启动中位 189 → 238 ms，不采用；`-flto=auto` 在这条工具链上链接不过（16 个自家符号被判未定义），不引入。工具是 `tools/prepare-release-copy.ps1`（只动副本、留 `.debug`、写 `release-copy.json`）。构建口径（当时用 `C:/mingw64` 编译器）、证据目录和未验项见 [RELEASE_SIZE.md](perf-notes/RELEASE_SIZE.md)。

## 整合包推荐堆内存

2026-12-01 采集了 13 份客户端整合包的模组数与推荐最大堆内存。FTB 使用版本接口的 `specs.recommended`，统计 `type == mod`、以 `.jar` 结尾、非纯服务端且非可选的文件。Enigmatica 统计对应仓库的 `MODLIST.md`，推荐值取维护者的内存指南。其余从本地版本或归档统计启用的 JAR。作者给出范围时取上界。依赖打包方式会影响统计口径。 [FTB 版本接口说明](https://website.staging.ftb.dev/blog/p/ftb-api) · [Enigmatica 内存指南](https://wiki.enigmatica.net/main/help-desk/guides/allocating-memory)

| 客户端样本 | 模组数 | 推荐堆（MiB） | 样本来源 |
| --- | ---: | ---: | --- |
| Enigmatica 2 Light | 178 | 5120 | [维护者模组清单](https://github.com/EnigmaticaModpacks/Enigmatica2Light/blob/da46303f74489401f0f3dc69ed85444a8b58e22a/MODLIST.md) |
| Enigmatica 4 | 199 | 4096 | [维护者模组清单](https://github.com/EnigmaticaModpacks/Enigmatica4/blob/22afcd414e8a3c664d2e266f7169f5a3b989d69a/MODLIST.md) |
| Enigmatica 8 | 297 | 6144 | [维护者模组清单](https://github.com/EnigmaticaModpacks/Enigmatica8/blob/39eb372de87e181df41b5e53c9e3c50be5e821b0/MODLIST.md) |
| Enigmatica 9 | 232 | 6656 | [维护者模组清单](https://github.com/EnigmaticaModpacks/Enigmatica9/blob/14d5ed857f787c38ff1a3a96b2b4ad07e79a4dc0/MODLIST.md) |
| FTB StoneBlock 3 1.11.7 | 224 | 6144 | [版本接口](https://api.feed-the-beast.com/v1/modpacks/public/modpack/100/100638) |
| FTB Direwolf20 1.20 1.17.1 | 317 | 6144 | [版本接口](https://api.feed-the-beast.com/v1/modpacks/public/modpack/119/100646) |
| FTB Skies 1.9.2 | 327 | 6144 | [版本接口](https://api.feed-the-beast.com/v1/modpacks/public/modpack/103/100645) |
| FTB StoneBlock 4 1.24.2 | 410 | 8192 | [版本接口](https://api.feed-the-beast.com/v1/modpacks/public/modpack/130/100647) |
| FTB Evolution 1.49.0 | 530 | 8092 | [版本接口](https://api.feed-the-beast.com/v1/modpacks/public/modpack/125/100653) |
| RLCraft | 180 | 4096 | 本地实例 · [作者推荐值](https://www.curseforge.com/minecraft/modpacks/rlcraft) |
| GT New Horizons 2.9.2 | 243 | 6144 | 导入归档 · [单人客户端推荐值](https://gtnh.huijiwiki.com/wiki/%E5%AE%89%E8%A3%85%E6%B8%B8%E6%88%8F) |
| Better MC [FORGE] BMC4 | 352 | 6000 | 本地实例的 `memorysettings.json`，16000 MiB 物理内存档 |
| All the Mods 10 - ATM10-2 | 494 | 8000 | 本地实例的 `memorysettings.json`，16000 MiB 物理内存档 |

对上表执行最小二乘回归，得到 `3219 + 9.82 × 模组数` MiB，样本内 R² 为 0.728。启动器使用偏高的兜底式 `3840 + 10 × 模组数` MiB，向上取整到 256 MiB，达到 13 份样本中 12 份的推荐值。Enigmatica 9 低 256 MiB。实例策略从 128 个模组起使用此式，同时保留按机器总量算出的基础目标。包内声明优先。

限制：样本的目标是作者推荐的最大堆，尚未收集这些整合包进入世界后的实测占用。

## 智能体现场指纹

`AgentRepairState::fingerprintOfInstance()` 每次调用都要扫一遍 `mods/`、`config/`、`crash-reports/`
和两份文件（版本 json、`logs/latest.log`），再对清单做一次 SHA-256。它原来按目录修改时间缓存一层
（#221 第 15 项），2026-12-01 拿下面的数字把这层缓存删了。

量法：`verification` 预设（Release），临时用例造一个实例——`mods/` 300 个 jar（1–42 KB）、
`config/` 600 个文件、`crash-reports/` 20 份、`logs/latest.log` 200 KB、版本 json 正常大小——
连调 20 次取中位数，每次都让缓存落空（等价于不缓存）。用例量完即删，不在仓库里。

| 轮次 | 中位数 | 分布 |
| --- | ---: | --- |
| 第 1 轮 | 9.7 ms | 6.5–11.6 ms |
| 第 2 轮 | 6.1 ms | 5.4–8.3 ms |

限制：只量了这一种体量；真实实例通常只有几十个模组。

## 启动背景与资源名称索引内存

主窗口按设备像素缩小解码风景图，尺寸调整结束约 1 秒后释放解码原图。磨砂底只保留宽高各 1/8 的图，清晰背景完全遮住它时跳过底层绘制。换页和树展开动画结束或中断就释放快照。页面隐藏时释放该页的自定义图片副本，主窗口最小化或隐藏时把内置场景缩为预览，释放全尺寸图。

应用连续退到后台约 30 秒后清空主题原图缓存和下载页图标缓存。切回前台会取消计时。下载页图标缓存上限为 16 MiB，淘汰后可从磁盘恢复。离开下载页或收起到 HUD、托盘时释放模组中文名索引，搜索时重新加载。

在线版本清单保存为当前游戏目录的 `versions/.wtfml/cache/version-manifest.json`，启动先读取上一份成功清单，联网扫描成功后用原子替换更新。运行时版本记录保留兼容字段 `time`，测试和外部调用会使用它。

### 2027-01-01　主窗口日常和闲置内存

Windows x64，静态 Qt 6.10.1 Release，150% 缩放，默认风景和空白验收目录。对照提交 `47e44645`，改后为 `ae054021`，当时收起窗口会释放全部场景图。用 `--acceptance-profile` 分别启动新进程，按首页、设置、实例、回首页、最小化、恢复的顺序操作。每档各取三次完整切页的中位数，排除截图编码使动画尚未结束的样本。下表单位为 MiB，取 `GetProcessMemoryInfo` 的 `PrivateUsage`，峰值取 `PeakPagefileUsage`。工作集还包括共享页。

| 窗口和版本 | 首页 | 设置 | 实例 | 回首页 | 最小化 | 恢复 | 进程峰值 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 1024×620 改前 | 100.0 | 110.1 | 110.6 | 112.4 | 112.4 | 112.4 | 117.9 |
| 1024×620 改后 | 87.6 | 89.8 | 90.0 | 91.8 | 86.3 | 91.8 | 106.2 |
| 1600×900 改前 | 123.8 | 146.6 | 147.5 | 149.0 | 149.0 | 149.0 | 161.5 |
| 1600×900 改后 | 95.2 | 97.9 | 98.0 | 99.2 | 86.9 | 99.2 | 133.4 |

单独用 `Theme::cachedImage` 载入 16.7 MiB 的默认场景图。最小化 8 秒和 35 秒时分别占 116.3 和 99.0 MiB，再读该图回到 115.7 MiB，缓存键已变。可回收的大小取决于已浏览的图片及控件是否仍引用它们。

另测从隐藏调用 `showNormal()` 到背景首次绘制后的下一轮事件循环，小窗约 70 ms，大窗约 85 ms，编译繁忙时大窗约 117 ms。每次连续绘制背景 12 次取平均，再取三轮中位数。大窗清晰首页由 1.10 降到 0.22 ms，磨砂整窗由 0.65 增到 1.23 ms。两种尺寸的清晰背景逐像素相同，磨砂图各颜色通道最大相差 1 级。

### 2027-01-01　切页与窗口恢复

Windows x64，Qt 6.10.1 静态 Release，1600×900，150% 缩放。测量副本都用 Windows 原生窗口和独立的 `--acceptance-profile`。每次新建 40 个合成实例，第一份有 60 个带 Fabric 元数据的测试 JAR、资源包、光影包、截图和 4000 行日志。三版分别为优化前 `47e44645`、释放图片缓存后 `ae054021` 和增加内置风景预览后的版本。

临时探针从按钮或页签动作开始计时，收到主窗、背景、页面或覆盖层的首个绘制事件后，投递高优先级事件记录首轮绘制结束。每一步检查实际页签、导航树页面键或工具名。主线程每 8 ms 记录一次心跳，最长延迟扣除 8 ms，包含首帧之后的同步工作。计时不包含联网取完内容和屏幕实际刷新所需时间。

窗口最小化或隐藏时保留至多 1024×640 的内置风景预览，像素缓冲最多 2.5 MiB。恢复时先绘制预览，线程池用原配方生成完整图。只有缓存键仍一致且窗口可见才替换预览。主题切换、窗口尺寸变化或关闭后，旧任务不能覆盖新场景。自定义壁纸按原路径重新读取，避免显示已被替换的用户文件。

三版各最小化 33.5 秒、恢复并切换七页，再隐藏 1.8 秒后显示。这三趟每秒采样均未发现编译进程。

| 版本 | 最小化动作 ms | 最小化后私有内存 MiB | 最小化恢复首帧 ms | 隐藏恢复首帧 ms |
| --- | ---: | ---: | ---: | ---: |
| 优化前 | 70.4 | 163.3 | 31.9 | 16.4 |
| 释放缓存 | 3.4 | 100.8 | 89.9 | 79.0 |
| 保留预览 | 23.5 | 103.7 | 40.6 | 15.6 |

恢复后七个主页面的首帧均在 19.1–29.1 ms。另启进程，每次动作返回后间隔 125 ms 快速切页 36 次，全部到达目标。首帧中位数 23.3 ms，最慢 40.7 ms。1024×620 小窗常规切页 26 次，首帧中位数 13.1 ms，最慢 27.1 ms。

大窗每轮 93 步，覆盖七个主页面、实例设置及子页、客户端和服务端管理、全局设置、下载分类和工具箱。优化前一轮、保留预览后两轮均到达全部目标。每轮前 26 步常规切页首帧中位数依次为 20.7、18.8、18.2 ms，最慢 95.7、41.8、42.0 ms。走完 93 步回首页的私有内存依次为 541.5、192.5、191.6 MiB。前两轮各有 10 秒采到并行编译，第三轮没有。另测一轮持续编译时的预览版，26 步中有 4 步超过 50 ms，最慢 146.1 ms。

两版均有几个慢点。工具箱的游戏设置首次打开约 400 ms，单独复测再次打开只需 20–26 ms。实例设置首次打开约 150–200 ms，浏览全部子页后关闭，约 20 ms 即画出首页，随后心跳最多延迟 249–264 ms。只浏览模组和资源包再关闭时约 44–54 ms。升级页首次进入 72–77 ms，重访 16–18 ms。连续浏览下载分类后进入工具箱，预览版两次首帧均约 17 ms，随后心跳分别延迟 405 和 90 ms，复测时从酿造助手返回目录也延迟 308 ms。直接进入工具箱的专项测量只延迟 24 ms，尚未确定这些间歇停顿的来源。

### 2027-01-01　游戏设置和实例设置的首次打开与关闭

沿用上一节的静态 Release、隔离实例和计时方法。基准为保留背景预览的 `dc669260`。首帧从触发动作算起，关闭后的停顿看同一步中 8 ms 心跳的最大额外延迟。两项都以毫秒计。

工具箱的「游戏设置」保留全表的值和搜索数据，先创建可见行及上下各两行的输入控件。滚动、展开、搜索和调整窗口时补齐，已创建的控件保留到页面关闭。1024×620 小窗专项的 25 步都到达目标，首屏可见 13 个输入控件，实际创建 17 个。16 次滚动首帧中位数 13.9 ms，最慢一次是放大窗口后跳到底部的 70.0 ms。普通预设编辑器仍一次创建全部控件。

实例设置直接在覆盖层里构造，首次进入存档、配置和资源包时才创建列表与编辑器。概览期间收到的图标在列表建好后补上。关闭时，Qt 会给从未展开过的下拉框发送关闭事件，过去会为每个下拉框创建淡出窗口。现在只有实际显示过的弹层才播放一次淡出动画。

下载页在加载热门模组时并行读取本地中文名表，标题匹配复用已规范化的名称。等待网络名额时复用轮询定时器。批量检查文件时标准错误输出按整行写入，保留原来的脱敏和刷新行为。

1600×900 下两版各跑一轮 93 步，再按相反顺序各跑一轮 12 步直接访问。每步均到达目标并绘制，每秒采样均未发现并行编译、链接或界面回归进程。以下是 93 步巡检中的单次观测。

| 操作 | 优化前（ms） | 优化后（ms） |
| --- | ---: | ---: |
| 常规切页 26 次首帧中位数 | 22.3 | 23.6 |
| 常规切页最慢首帧 | 47.8 | 44.9 |
| 游戏设置首次打开 | 404.3 | 84.3 |
| 实例设置首次打开 | 167.6 | 99.7 |
| 实例设置再次打开 | 132.2 | 66.9 |
| 资源包页首次打开 | 31.8 | 41.9 |
| 存档页首次打开 | 27.5 | 43.6 |
| 升级页首次打开 | 93.8 | 94.5 |
| 浏览各子页后关闭实例设置，首页首帧 | 20.9 | 17.4 |
| 同一次关闭的最大心跳延迟 | 262.4 | 23.9 |

12 步直接访问中，游戏设置首次打开从 356.8 降至 80.6 ms，重访从 22.2 降至 19.8 ms。实例设置首次打开从 199.1 降至 80.9 ms，资源包页从 33.1 增至 66.8 ms。推迟创建列表会增加第一次切进对应页面的时间。

联网切页仍有波动。93 步巡检中，旧版在坐标换算处心跳延迟 370.7 ms。新版从高速下载返回工具目录时首帧 16.9 ms，随后心跳延迟 505.7 ms，原因尚未定位。另在多组回归并行时各跑一轮 93 步，两版均完成，最大心跳延迟分别为 2148.7 和 1091.7 ms，发生在不同页面，这组数据不用于估计日常响应时间。

### 2027-01-01　首页字体与启动时的实例卡片

Windows x64 静态 Qt 6.10.1、GCC 15.2、Release，1024×620、150% 缩放。基准为 WTFML-Pre 的 `941c3488`，对照版本为该仓库的 `35997c78`。每次以新进程打开隔离的 `--acceptance-profile`，按实例数量复用对应的测试目录和版本清单缓存。两版交错运行，逐轮调换顺序。用系统高精度计时器从调用程序前量到主窗 `show()` 返回，并在主页收到首个绘制事件后投递高优先级事件记录首绘结束。随后在事件循环里点击「管理」，用相同方法记录目标页首绘。首绘不含开场动画和网络刷新完成时间。

Qt 在 Windows 上处理显式备用字体列表时会提前遍历字体库。手写标题和每日一言只传一支首选字体。Windows 在文楷缺字时检查系统楷体能否显示整段。日文按已安装的候选选字。超出这些字体覆盖范围的字仍交给 Qt 处理，首次出现时可能触发较慢的系统字体查询。

启动时自动选中实例和刷新列表原来会各建一次主页卡片。合并到列表刷新末尾，历史记录读完仍同步更新。先按当前、收藏、最近选定要显示的实例，再按实例 ID 取一次版本与封面，同一次刷新里的多张卡片共享结果。主题设置刷新已经包含背景图控件，免去一次重复刷新。

每个版本、每档实例跑 5 轮，首轮预热，表中为后 4 轮中位数，单位毫秒，箭头左侧为基准。两组分别有其他回归测试、5 个编译或链接进程在运行。首次量行高已包含在开窗时间内。

| 后台负载 | 模拟实例数 | 开窗 | 首页首绘 | 首次量行高 | 首次点击「管理」到首绘 |
| --- | ---: | ---: | ---: | ---: | ---: |
| 后台测试 | 0 | 740.8 → 461.3 | 751.3 → 471.9 | 288.4 → 0.9 | 15.0 → 15.2 |
| 后台测试 | 40 | 750.6 → 481.4 | 759.7 → 490.4 | 285.1 → 0.7 | 18.0 → 17.8 |
| 后台测试 | 200 | 844.2 → 565.1 | 855.1 → 579.1 | 275.2 → 0.9 | 23.1 → 21.1 |
| 并行编译 | 0 | 1322.5 → 806.5 | 1339.0 → 821.0 | 527.9 → 1.2 | 24.5 → 26.0 |
| 并行编译 | 40 | 1595.2 → 880.5 | 1609.8 → 898.3 | 566.8 → 2.2 | 29.3 → 27.1 |
| 并行编译 | 200 | 1607.4 → 930.9 | 1619.6 → 945.1 | 588.6 → 1.2 | 29.9 → 34.2 |

后台测试时，40 个实例的开窗时间为 746–756 ms 和 465–513 ms。零实例优化版有一次开窗耗时 929 ms。200 个实例时，新版首次填管理树约 90 ms，点击「管理」到首绘约 21 ms。保留启动时填树的做法，避免首次切页再等这一段。

另开 3 个新进程，在首绘后依次测量文本排版。Windows 上「陈鑫晨曦」用系统楷体，耗时 1.3–1.7 ms，混合名字「Steve_7漢語éЯの龘」和日文「日本語のことば々ーシェイク」各低于 0.4 ms。「龘靐爨𠮷𠀀龍漢語」由三支系统字体补齐，首次排版用时 284–352 ms，另两次高负载测试为 1049 和 1201 ms。各段实际字形均无缺字。

## 未覆盖

| 项 | 状态 |
| --- | --- |
| 真实下载执行期间的任务中心刷新 | 只有合成视图负载与行复用基线；下载线程/磁盘/网络争用未覆盖 |
| 更大预设体量、复杂段/模组内容、增删改后的目录重扫、单份大清单预览、超过 1000 条的内存/滚动、多盘/慢盘与外部改动一致性 | 未测；1000 条视图与读盘见"大量预设筛选与后台目录读取"和 [PRESET_LIST_IO.md](perf-notes/PRESET_LIST_IO.md) |
| 大量实例下的滚动、分组展开 | 只量了"点实例页"这一下 |
| 预设目录读取的协作式取消 | 作废只丢弃结果，不中断进行中的读取 |
| CI 分片/缓存耗时 | 账号计费问题处理前没有可测对象 |
| `repolishWidgets()` 22.5–25.7 ms | 未改，见"换主题" |
| 智能体日志搜索的冷盘与异步化 | 只量了热缓存、-O0 合成夹具；同步扫描未改 |
| 智能体模组扫描与平台查询 | 未量：2000 个 JAR 的声明读取、SHA-1、Modrinth 批量查询与下载都只在假宿主上跑过 |
| 智能体二分耗时 | 未量：每轮启动的真实耗时（改文件名、重置 config、起游戏）只在脚本化夹具上跑过 |
| Auto-safe 审计写入 | 未量：一次事务的审计 JSON 很小（工具名/相对路径/摘要），没有做规模测量 |

任何"变快了"的说法，以这份文档里同口径的数字为准。

## 专项记录（perf-notes/）

| 文档 | 内容 |
| --- | --- |
| [REQUEST_BUDGETS.md](perf-notes/REQUEST_BUDGETS.md) | 元数据请求的并发名额与截止：渠道 × 名额 × 截止表 |
| [MAIN_THREAD_STALLS.md](perf-notes/MAIN_THREAD_STALLS.md) | 主线程卡顿：采栈、符号化、已量到的卡顿、起线程偶尔要 3 秒、后台加载时界面响应 |
| [PRESET_LIST_IO.md](perf-notes/PRESET_LIST_IO.md) | 预设列表读盘：摘要缓存、并行冷读、盘上摘要 |
| [LIST_PAINT.md](perf-notes/LIST_PAINT.md) | 大列表首绘/重列/滚动、先排 item 后挂控件、反选批量选择 |
| [RECOVERY_PERFORMANCE.md](perf-notes/RECOVERY_PERFORMANCE.md) | 恢复与续装的响应性：九步后台化 |
| [RELEASE_SIZE.md](perf-notes/RELEASE_SIZE.md) | 发布体积：去符号、`-Os`、LTO 实测 |
