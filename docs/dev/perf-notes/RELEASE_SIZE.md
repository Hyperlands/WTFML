# 发布体积：去符号、`-Os` 与 LTO 的实测

给打发布包的人看：静态单文件怎么构建、去符号能省多少、哪些优化选项试过不要或编不过。2026-11-01 实测，同一台机器、同一份仓库（`bcacc87` 之上）、同一会话连着编，每次全新构建目录、`--parallel 12`。

## 结论

1. **发布副本去符号划算**：静态单文件 `--strip-unneeded` 后 73,531,415 → 43,288,540 字节（−41.1%），导入 DLL 清单逐条相同，真启动 3 次没有变慢。已落成 `tools/prepare-release-copy.ps1`，只对副本动手，原构建目录一个字节不改。
2. **`-Os` 用上了**（2027-01-02 起）：11-01 量出 `-Os` 再省约 4.9 MB（43.29 → 38.42 MB，−11%）、启动慢约 50 ms（中位 189 → 238 ms，26%），当时决定不用。01-02 交替 12 轮重测，启动与界面耗时都分不出差别，静态 Qt 的 Release 构建改成 `-Os -fno-ipa-sra`，四个逐像素的文件留 `-O3`。下面「数字」一节是 11-01 的旧工具链量的，最新的对照见文末 2027-01-02 一节。
3. **LTO 在这条工具链上链接不过**：`-flto=auto` 下报 16 个自家符号未定义，去掉 `-flto` 正常。

## 怎么构建与量

> 静态 Qt 换过两回：2026-11-14 起用 MinGW 13.1 编的 `D:/Qt/static-6.10.1-mingw13/install`，2027-01-02 起换成关掉时区名称表与两个 Windows 原生样式的 `D:/Qt/static-6.10.1-mingw13-slim/install`，现行构建命令见 [BUILDING.md](../BUILDING.md)。下面「怎么构建与量」与「数字」两节是 11-01 实测时的旧工具链，数字按它量。

当时静态 Qt 是 `D:/Qt/static-6.10.1/install`，**编译器必须用 `C:/mingw64`（MinGW-Builds GCC 15.2，mcf 线程模型）**：那份 Qt 就是用它编的，用开发用的 13.1 会在 `_MCF_mutex_lock_slow` / `_MCF_mutex_unlock_slow` / `__intrinsic_setjmpex` 上链接失败。

```powershell
cmake -S . -B build/static-release -G "MinGW Makefiles" -DCMAKE_BUILD_TYPE=Release `
      -DCMAKE_PREFIX_PATH=D:/Qt/static-6.10.1/install `
      -DCMAKE_C_COMPILER=C:/mingw64/bin/gcc.exe -DCMAKE_CXX_COMPILER=C:/mingw64/bin/g++.exe `
      -DWTFML_BUILD_TESTS=OFF
cmake --build build/static-release --parallel 12
pwsh -File tools/prepare-release-copy.ps1 -BuildDir build/static-release
```

启动量产品 exe 本身（外部测量，口径同 [PERFORMANCE.md](../PERFORMANCE.md) 的"启动与就绪"：visible / ready / `WM_NULL` 最长阻塞），每次 3 跑、0 个预置实例：

```powershell
pwsh -File tools/perf-startup.ps1 -Exe <要量的那一份> -Runs 3 -Instances 0 -StallSeconds 2 `
     -QtBin <一个空目录>
```

注意：`perf-startup.ps1` 默认把动态 Qt 的 `bin` 加进 PATH、把 `QT_PLUGIN_PATH` 指到那份插件目录，静态 exe 不吃这一套，所以 `-QtBin` 要指一个空目录。

## 数字

大小（同一份 `-O3` 静态单文件）：

| 处理 | 字节 | 相对原件 |
| --- | ---: | ---: |
| 原件（`build/static-release`，`-O3`） | 73,531,415 | — |
| `strip --strip-unneeded` 副本 | 43,288,540 | −30,242,875（−41.1%） |
| `objcopy --only-keep-debug` 符号文件 | 30,282,263 | 不进发布包 |

导入清单 49 个，全是系统 DLL / `api-ms-win-*`，去符号前后一致：没有 `Qt6*.dll`、`libstdc++-6`、`libgcc_s_seh-1`、`libwinpthread-1`。动态那份（开发用 `build/release-mingw13`）同样处理只省 24.4%（16,609,159 → 12,559,435），静态链接把 Qt 的符号表也带进了 exe。

启动（3 跑，ms）：

| 构建 | visible 中位 | 范围 | ready 中位 | maxBlock 中位 |
| --- | ---: | --- | ---: | ---: |
| `-O3` 原件 | 189 | 188–199 | 208 | ≤ 4.5 |
| `-O3` 去符号副本 | 185 | 171–190 | 196 | ≤ 1.6 |
| `-Os` 原件 | 238 | 233–247 | 246 | ≤ 9.7 |
| `-O3` 去符号副本 + `QT_OPENGL=software` | 242 / 231（2 跑） | — | 261 / 256 | ≤ 2.8 |

去符号后两组范围重叠，没有启动代价；软件渲染那行说明开着 `QT_OPENGL=software` 窗口能画出来、消息循环正常。

构建时间都是单次测量（`-O3` 1 分 46 秒、`-Os` 2 分 21 秒、LTO 1 分 48 秒到链接），不是稳定基线。

## LTO 链接失败

`-O3 -flto=auto`（链接也带）编到链接失败：

```
ld.exe: .ltrans1.ltrans.o: undefined reference to `DownloadManager::beginBatch()'
        …（共 16 个，全部是本项目自己定义的符号，含 DownloadManager::* 和 DownloadDiag::setSink）
```

编译本身没问题，同一份源码去掉 `-flto` 链接成功。静态 Qt 的 interface 带 `-Wl,--gc-sections`，怀疑是 LTO 与节区回收在 PE 目标上的组合问题，没能单独验证：手动重跑链接命令（`--gc-sections` 后接 `--no-gc-sections`）时 ld 先报 `plugin needed to handle lto object`。要再试 LTO，先解决"链接要能过"这一条。

## `tools/prepare-release-copy.ps1`

读构建目录 → 复制副本 → 只对副本 `--strip-unneeded` → 导入清单逐条比对 → 调试信息单独留一份（`objcopy --only-keep-debug`，再挂 `--add-gnu-debuglink`）→ 写 `release-copy.json`（两边字节数、SHA-256、导入清单、原件路径）。最后再核一次原件的 SHA-256，期间有人构建就报错退出，不留来路说不清的副本。脚本不启动任何程序，不碰原构建目录。[BUILDING.md](../BUILDING.md) 的静态构建段已补上必须指定 `C:/mingw64` 编译器和去符号这一步。发布流程是否切到这份副本由用户决定。

证据目录：`build/tmp-wtfml-size/`（`perf-static-base`、`perf-static-slim`、`perf-os-base`、`perf-slim-softwaregl`、各份 `release-copy.json`、`build*.log`）。

## 2026-11-30 静态发布副本复测

在 `cdff0688` 上增量构建 `build/static-release`，用同一份 EXE 经 `prepare-release-copy.ps1` 生成去符号副本。按文件字节数比较，原件 91,858,669 字节，副本 57,734,406 字节，减少 37.15%。原件 SHA-256 和 49 项导入 DLL 清单复核一致，调试信息单独留存。

此前的 `build/release-server-icon-local-20261130/` 已从同一 SHA-256 的构建原件生成 57,734,406 字节的发布副本。试验相对此发布基准的体积变化为 0 字节，37.15% 是现有发布流程相对未去符号构建的差值。

使用内置 Qt Windows 平台插件和各自的 `--acceptance-profile` 启动原件与副本。两份均显示主窗口并正常退出，主窗口 PNG 的 SHA-256 一致。证据在 `build/tmp-WTFML-release-size-7b2d/`。本次测量覆盖发布体积和启动冒烟，启动耗时未测。

## 2026-11-30 文楷资源无损压缩

保持 `cdff0688` 的其他内容和静态构建配置一致，仅在 `assets/icons.qrc` 中为两套文楷指定 zlib 级别 9。两份 EXE 均经同一去符号流程，已有发布副本 57,734,406 字节，压缩资源后的副本 56,256,262 字节，减少 1,478,144 字节（2.56%）。原始 TTF 未修改，两份 EXE 均通过 Windows 隔离启动，主窗口截图的 SHA-256 一致。证据在 `build/tmp-WTFML-font-pack-31ec/`。

## 2027-01-02 `-Os` 定案、精简静态 Qt 与界面探针

给改构建选项的人：静态单文件的发布构建现在固定用 `-Os -fno-ipa-sra` 与精简静态 Qt，这里是定案时的对照数字与按 `-Os` 重量的启动、界面结果。编译器 GCC 13.1.0、Ninja、`CMAKE_BUILD_TYPE=Release`、`WTFML_BUILD_TESTS=OFF`，工作树 `dsh-win-2-caf24859`（`c4112cef` 之上）。

落进 `CMakeLists.txt` 的只有三条，条件是 MinGW + 静态 Qt + Release：目标编译选项 `-Os -fno-ipa-sra`（仅 CXX），目标链接选项 `-Wl,--allow-multiple-definition`，以及 `ui/Glass.cpp`、`ui/SkinModel.cpp`、`ui/BrandMark.cpp`、`src/manage/ItemIcons.cpp` 四份源文件留 `-O3` 并跳过预编译头。动态 Qt 的构建一条都不加（配置后查 `build.ninja`，`-Os` / `-fno-ipa-sra` / `--allow-multiple-definition` 命中 0 条），`.rc` 那条也没有混进 `-Os`。

| 组 | 选项与静态 Qt | 去符号 exe | 只含 exe 的 zip |
| --- | --- | ---: | ---: |
| A | `-O3`，旧 Qt | 65,260,413 | 31,186,769 |
| C | `-O2`，旧 Qt | 62,523,773 | 29,964,142 |
| F | `-O2` + 非热目录 `-Os`，旧 Qt | 56,727,933 | 27,828,545 |
| E | `-Os`，旧 Qt | 54,263,677 | 26,820,356 |
| G | `-Os -fno-ipa-sra`，旧 Qt | 53,854,589 | 26,652,838 |
| 新组合 | G 的选项 + 四份留 `-O3`，精简 Qt | **49,878,898** | **25,553,827** |

- A…G 用旧静态 Qt（`D:/Qt/static-6.10.1-mingw13/install`）量的，同一台机器、同一天；新组合用精简 Qt（`D:/Qt/static-6.10.1-mingw13-slim/install`）。后两行与 A 的差：去符号 exe −15,381,515 字节（−23.6%），zip −5,632,942 字节（−18.1%）。
- 新组合原件 93,087,153 字节，498 个目标 287 秒编完；四段 `.text` 34,245,704、`.rdata` 11,708,976、`.pdata` 1,133,448、`.xdata` 2,153,632。
- 精简 Qt 的省量在 `-O2` 下量过是 −4,081,675（01-01 那次），这次 `-Os` 下 E → 新组合是 −4,384,779，同一量级。
- 四份留 `-O3` 比一起 `-Os` 并不大：同样四个 `.obj` 单独编，`-O3` 比 `-Os` 少 122,183 字节（内联多、`.pdata`/`.xdata` 少）。
- 启动耗时：A/C/E/F 交替 12 轮，visible 中位 539.0 / 524.9 / 526.2 / 544.9 ms，ready 中位 542.3 / 531.4 / 533.2 / 553.6 ms，四分位距 32–110 ms，四组分不出差别。新组合这一版没有重测启动。

### 界面耗时（A 对新组合，两组各 5 轮交替）

两份都用 `-DWTFML_PERF_PROBE=ON` 另编，`tools/perf-startup.ps1 -Probe` 每轮各跑一次、轮内顺序轮换、每次一个新沙盒；138 步、动作加整窗重绘逐步骤计时。

| 组 | 编译 | 总耗时中位 (ms) | 整窗重绘中位 (ms) | 卡顿(>50 ms) 合计 | 单步最大中位 (ms) | 首帧越限合计 |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| A | `-O3`，旧 Qt | 5,954 | 754 | 103 | 2,824 | 8 |
| 新组合 | `-Os -fno-ipa-sra`，四份 `-O3`，精简 Qt | 5,469 | 748 | 92 | 2,388 | 6 |
| 新组合再试 | 再把 `ui/*.cpp`（三份逐像素文件除外）改 `-O2` | 5,386 | 752 | 93 | 2,398 | 7 |

- 新组合对 A：总耗时中位 −8.1%、整窗重绘中位 −0.8%；逐步骤里只有 `concurrent:busy-02` 在 5 轮中有 3 轮慢 5 ms 以上（中位 21.4 → 27.1）。
- 按「有哪一步在多数轮次里都慢 5 ms 以上就算没过」这条，再把 `ui/*.cpp` 改 `-O2` 重编重量（第三行）：总耗时中位 −2.4%、整窗重绘中位 +2.3%，`theme:ocean`（4 轮，中位 126.0 → 132.6）与 `scan:java`（3 轮）踩同一条，也没过。两次的逐轮差值在 −3,248 到 +439 ms 之间跳（A 有 7,446、8,595 ms 两轮离群，都出在 `presets:prepare-store-1000` 那一步），总量上看不出差别；`ui` 的 `-O2` 试完撤掉了，留下的是四份 `-O3` 那一组。
- 两组都报首帧越限（`toolbox:tool:gameSettings` 50–76 ms，不在 `tools/perf-firstframe-allowlist.txt` 里），A 更多；每次的最大卡顿间隔 2.3–3.1 s 来自探针自己造数的同步读写那几步。

### 行为与功能

- `--update-self-check`：新组合去符号副本退出码 0，标准输出 `0.8.4`，标准错误为空。
- 隔离档案冒烟：主窗口 539 ms 出来，1200×775，`WM_CLOSE` 后自己退出、退出码 0，日志有 `已更新在线版本列表 (936 个版本)`。截图对 A 的平均像素差 0.064、差 >16 的像素 0.14%、唯一色同为 75,293，差异仍在右下角那块动态内容。
- `-Modules core-agent`（含 `AgentWebSearchTests`）6772/6772 通过；verification 预设（严告警加 `-Werror`）编主程序 0 告警。
- 时区显示名：关掉 timezone 之后本地时间的时区缩写与 `QLocale` LongFormat 里的时区名退回 Windows `tzname` 给的名称（中文系统「山地标准时间」，英文 `PST`/`PDT`），UTC 与固定偏移的缩写不变；启动器只有诊断附件用到 `timeZoneAbbreviation()`。为此 `src/agent/AgentWebSearch.cpp` 里 `QTimeZone::utc()` 改成等价的 `QTimeZone(QTimeZone::UTC)`（Qt 文档写明两者等价）。
- `tools/prepare-release-copy.ps1` 现在会核对构建目录用的静态 Qt 关掉了时区名称表（`qtcore-config.h` 里 `QT_FEATURE_timezone` 是 -1），旧 Qt 的构建目录直接报错、不创建输出目录。

限制：界面探针的 138 步是造出来的负载（200 条任务、1000 条预置），不代表用户的真实操作；两组各 5 轮，逐步骤差值的噪声与判据里的 5 ms 同量级。启动耗时没有在精简 Qt 与 `-Os` 这一版上重测。

## 未覆盖

| 项 | 状态 |
| --- | --- |
| 低端 GPU / 干净机器的软件渲染与驱动依赖 | 只在本机用 `QT_OPENGL=software` 起过窗口 |
| 插件与翻译目录的细核对 | 静态构建里平台插件编进 exe，`windeployqt` 那套不适用，未另行核对 |
| 去符号副本的界面外观 | 启动探针只看窗口出现、能应答，不看画面 |
| 新组合的启动耗时 | 只量了界面耗时；启动沿用 2027-01-02 一节里 A/C/E/F 的交替 12 轮 |
| LTO 的真实收益 | 链接没过，无从比较 |
