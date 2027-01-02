# 构建、运行与目录结构

给要改代码的人：怎么编出 exe（动态与静态单文件）、跑起来之后数据落在哪、源码目录怎么分、改完怎么验证。面向玩家的介绍在根目录 [README.md](../../README.md)，其余文档的索引见 [docs/README.md](../README.md)。

## 构建

默认使用 **Qt 6.10 + MinGW 13.1**。下面的命令按 `D:/Qt` 布局构建动态版，MSVC 构建见下文。

```bash
cmake -S . -B build -G "MinGW Makefiles" \
      -DCMAKE_PREFIX_PATH=D:/Qt/6.10.1/mingw_64 \
      -DCMAKE_CXX_COMPILER=D:/Qt/Tools/mingw1310_64/bin/g++.exe \
      -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
```

### 使用 MSVC 构建 Windows x64 版

安装 Visual Studio 生成工具的 C++ 桌面开发组件，以及 Qt 6.10.1 的 `msvc2022_64` 套件。在 x64 Native Tools 命令提示符中运行以下命令，把 Qt 路径换成本机位置。

```bat
set "WTFML_MSVC_QT=D:\Qt\6.10.1\msvc2022_64"
cmake --preset msvc-release "-DCMAKE_PREFIX_PATH=%WTFML_MSVC_QT%"
cmake --build --preset msvc-release --parallel
```

构建预设会用配置时选定的 Qt 套件，将 DLL 和 Windows 平台插件部署到 `build/release-msvc`。构建完成后可双击该目录的 `WTFMinecraftLauncher.exe`，运行时使用本机的 Microsoft Visual C++ 运行库。

预设需要 PATH 中的 Ninja。应用使用 Qt 提供的 Windows 入口，并将 `res/wtfml.manifest` 随资源编入可执行文件。MinGW 开发、验证与发版继续使用现有预设。

### 两台机器的 Qt 布局

Qt 6.10.1 的安装根在两台机器上不一样，两种都得能编：

| Qt 根 | Qt 前缀 | MinGW |
| --- | --- | --- |
| `D:/Qt` | `D:/Qt/6.10.1/mingw_64` | `D:/Qt/Tools/mingw1310_64/bin` |
| `D:/Qt/Qt` | `D:/Qt/Qt/6.10.1/mingw_64` | `D:/Qt/Qt/Tools/mingw1310_64/bin` |

`tools/*.ps1` 自己探：先看环境变量 `WTFML_QT_ROOT`（设了但不完整会直接报错，不悄悄退回探测），没设就依次试 `D:/Qt`、`D:/Qt/Qt`，选第一个编译器和 Qt 前缀都在的。规则只有一份，在 [tools/qt-layout.ps1](../../tools/qt-layout.ps1)；各脚本共用，别在脚本里再写死路径。

新建构建目录时，`test.ps1` / `dev-build.ps1` 会把探到的两个路径以 `-DCMAKE_CXX_COMPILER` / `-DCMAKE_PREFIX_PATH` 传给 `cmake --preset`（命令行优先于预设；`CMakePresets.json` 里写的是 `D:/Qt` 那一种）。手动跑 cmake 就按上表换成自己机器的路径，或者设 `WTFML_QT_ROOT` 交给脚本。

产物 `build/WTFMinecraftLauncher.exe`。它是 **GUI 子系统**（跑起来不弹控制台），所以要
Qt 的 dll 在 `PATH` 上。

默认会预编译一份 Qt 控件头（`WTFML_USE_PCH`），主程序的全量构建 95 → 75 秒；代价是构建
目录里多一份 177 MB 的 `.gch`。不想用就 `-DWTFML_USE_PCH=OFF`，量法与取舍见
[PERFORMANCE.md](PERFORMANCE.md)「构建耗时」里的预编译头一节。
本机装了 ccache，配置时会自动套上编译缓存，这时不用预编译头：各构建目录的 `.gch` 内容都不同，带着它，换一个工作树就一个文件也命中不了。
缓存的 `base_dir` 设成仓库根目录、写在编译命令里，所以主仓和各工作树能互相命中。
不要缓存就加 `-DWTFML_USE_CCACHE=OFF`。

要**真·单文件**（一个自包含的 exe，不带任何 dll）就换静态 Qt，
CMakeLists 一个字都不用改：

```powershell
$env:PATH = 'D:\Qt\Tools\mingw1310_64\bin;D:\Qt\wtfml-tools\ninja;D:\Qt\Tools\CMake_64\bin;C:\Windows\system32;C:\Windows'
cmake -S . -B build/static-release -G Ninja `
      -DCMAKE_BUILD_TYPE=Release `
      -DCMAKE_PREFIX_PATH=D:/Qt/static-6.10.1-mingw13-slim/install `
      -DCMAKE_CXX_COMPILER=D:/Qt/Tools/mingw1310_64/bin/g++.exe
cmake --build build/static-release --target WTFMinecraftLauncher -j 8
```

静态 Qt 的 Release 构建会自动加 `-Os -fno-ipa-sra`（链接加 `-Wl,--allow-multiple-definition`），
四个逐像素的文件 `ui/Glass.cpp`、`ui/SkinModel.cpp`、`ui/BrandMark.cpp`、`src/manage/ItemIcons.cpp`
单独留 `-O3`。这几条写在 `CMakeLists.txt` 里，条件是 MinGW + 静态 Qt + Release，动态 Qt 的构建不受影响，
配置时不加任何开关。

正式包只用一套工具链：编译器 `mingw1310_64`（GCC 13.1.0，binutils 2.39，C 运行库 msvcrt），
静态 Qt 6.10.1 的 qtbase 用同一套 MinGW 13.1 编，装在 `D:/Qt/static-6.10.1-mingw13-slim/install`。
原因有两条：CI 和日常开发用的就是这一套，发布的程序要与测试的一致；各版工具链一致，
更新补丁才小，一致时约 5 MB，不一致时超过 20 MB。

这份静态 Qt 用官方 `qtbase-everywhere-src-6.10.1`，在单独的 build 目录里编，PATH 只留 MinGW
13.1、ninja、CMake 和系统目录：

```bat
configure.bat -static -static-runtime -release -opensource -confirm-license -nomake tests -nomake examples -platform win32-g++ -prefix D:/Qt/static-6.10.1-mingw13-slim/install -schannel -no-feature-timezone -no-feature-style-windowsvista -no-feature-style-windows11
ninja
ninja install
```

三个 `-no-feature` 关掉时区名称表（静态库 4.1 MB，exe 的 `.rdata` 少 3.77 MB）和两个 Windows 原生样式。
时区只在诊断附件的本地时区显示名上用得到，UTC 与固定偏移的写法不受影响。

8 线程约 20 分钟。窗口、图片格式、TLS 这些插件由 Qt 的 CMake
自动链进来，不用写 `Q_IMPORT_PLUGIN`。这一段 PATH 与静态 Qt 的路径按 `D:/Qt` 那一种布局写，换机器时按上表把根目录换掉。

★ **PATH 先按上面那行重写**：只留 MinGW 13.1、ninja、CMake 和系统目录。混进 Git / MSYS
的 `mingw64/bin` 或 `sh.exe`，CMake 会挑错编译器。编译器也显式指定，不靠 PATH 的运气。

**英文翻译在构建时生成**：`assets/i18n/wtfml_en.ts` 由 `lrelease` 编成 `wtfml_en.qm`、
再编进 exe 的资源（路径 `:/i18n/wtfml_en.qm`）。有 Qt6LinguistTools 就用它的 `lrelease`；
静态 Qt 只编了 qtbase、没有那一包，默认到当前 Qt 的 bin、`QTDIR`、以及两种布局的动态 Qt
bin（`D:/Qt/6.10.1/mingw_64/bin` 与 `D:/Qt/Qt/6.10.1/mingw_64/bin`）里找，
找不到就 `-DWTFML_LRELEASE=<lrelease.exe>` 指一个。两个都找不到时**配置阶段直接失败**，
只有显式 `-DWTFML_I18N=OFF` 才跳过（那一份 exe 没有英文界面）。改文案与刷新 .ts 的流程见
[I18N.md](I18N.md)。

0.8.4 实测（2027-01-02，Ninja，`-j 7`）：498 个目标 287 秒，exe 93,087,153 字节，经
`prepare-release-copy.ps1` 去符号后 49,878,898 字节，只含 exe 的 zip 25,553,827 字节；
导入表只有 Windows 系统 DLL。

要拿去发布的那一份再走 `tools/prepare-release-copy.ps1 -BuildDir build/static-release`：
只对**副本**去符号，调试信息单独留一份。脚本会核对工具链，构建目录的 g++ 不是 13.1.0、
exe 里的 Qt 构建串不符，或构建目录用的静态 Qt 还带着时区名称表（`qtcore-config.h` 里
`QT_FEATURE_timezone` 不是 -1）就停止，不创建输出目录。脚本把 `assets/pinyin/LICENSE` 复制为
`Unicode-Pinyin-LICENSE.txt`，发布时和可执行文件一起提供。

版本号**只有一个出处**：`CMakeLists.txt` 的 `project(... VERSION x.y.z)`，编成
`WTFML_VERSION` 宏，设置 › 关于 显示的就是 `QCoreApplication::applicationVersion()` 带回的这一份。
同一份版本号还会由 `configure_file` 写成构建目录里的 `wtfml_version.h`，给 `res/wtfml.rc`
的 VERSIONINFO 用，所以资源管理器「属性 → 详细信息」的文件版本、产品版本也跟它一致；
只改版本号时靠 `OBJECT_DEPENDS` 重编这份 `.rc`，不然 exe 里留的是旧号。

### 微软正版登录

构建默认使用 WTFML 的 Microsoft Entra 客户端 ID。登录走 OAuth 2.0 设备代码流程（RFC 8628），
应用注册只需要启用「允许公共客户端流」；启动器不开本机监听，也没有回调地址要注册。
沿用旧构建目录时，配置命令加 `-U WTFML_CLIENT_ID` 可清除旧缓存并采用项目默认值。
自定义应用用 `-DWTFML_CLIENT_ID=<客户端ID>`，离线专用构建用 `-DWTFML_CLIENT_ID=`。
旧构建里那个 `WTFML_REDIRECT_URI` 缓存项已经没用（设备代码流程不需要回调地址），
配置时加 `-U WTFML_REDIRECT_URI` 清掉它。

## 跑起来之后

**游戏目录 = 当前选中的游戏文件夹**（默认 exe 旁的 `.minecraft`）。启动器固定输出和跨游戏文件夹账本在 exe 旁的 `WTFML/`；按游戏目录保存的预设、缓存、备份与事务记录在 `<游戏目录>/versions/.wtfml/`。全部路径见 [DATA_PATHS.md](DATA_PATHS.md)。

| 什么 | 在哪 |
| --- | --- |
| 日志 | `<exe 目录>/WTFML/logs/wtfml.log`，每次启动时轮转，保留最近 10 份旧档（`wtfml-*.log`）；下载明细 `wtfml-download.log` |
| 启动器状态、账户表 | `HKCU\Software\WTFML`（令牌是 DPAPI 加密后落盘的） |
| 下载的 Java / 皮肤缓存 | `<exe 目录>/WTFML/java/<主版本>/`、`<exe 目录>/WTFML/skins/` |
| 任务账本 / 下载恢复 / 批次回执 | `<exe 目录>/WTFML/wtfml.tasks`、`wtfml.download-recovery`、`download-batches/` |
| 分组与收藏 / 最近游玩 / 更新忽略固定 | `<exe 目录>/WTFML/wtfml.folders`、`wtfml.history`、`wtfml.updates` |
| 按游戏目录的预设 | `<游戏目录>/versions/.wtfml/presets/` |
| 图标 / 主题图 / 备份等缓存 | `<游戏目录>/versions/.wtfml/cache/` |
| 无界面资源安装记录（供撤销） | `<游戏目录>/versions/.wtfml/cache/resource-install-records/<安装 id>.json` |
| 智能体会话（全局，不跟游戏文件夹） | `%LOCALAPPDATA%\WTFML\agent\sessions`；API Key 在 Windows 凭据管理器/DPAPI |
| 智能体其它数据（artifacts / 备份 / MCP 配置） | `%LOCALAPPDATA%\WTFML\agent\{artifacts,backups,mcp}` |
| 断点续传缓存（启动器级，不跟游戏文件夹） | `%LOCALAPPDATA%\WTFML\cache\range-downloads` |

同一个游戏目录或同一个启动器目录同时只允许一个启动器窗口。第二个进程在写日志、开主窗口之前，会请已打开的那个窗口显示出来，然后退出；对方没有应答时才提示启动器已在运行。
边界细节见 [DIRECTORY_SESSION_LOCK.md](../features/DIRECTORY_SESSION_LOCK.md)。

GUI 子系统下面**没人看得见 stdout / stderr**，那份日志文件就是“当时到底发生了什么”的
第一现场；想让日志同时进终端就设 `QT_FORCE_STDERR_LOGGING=1`。

## 项目结构

| 目录 | 内容 |
| --- | --- |
| `src/launcher/` | 启动：命令行拼接、继承链合并、natives、进程优先级 |
| `src/auth/` | 微软登录链、账户表、皮肤与披风、令牌落盘（DPAPI） |
| `src/manage/` | 文件夹与实例、分组、整合包导入/导出、备份、世界/服务器文件 |
| `src/download/` | 版本/加载器/资源/服务端下载与安装判据、下载器与限速 |
| `src/presets/` | 实例预设的数据模型与存储 |
| `src/settings/` | `GlobalJavaSettings`（Java/内存）、`LauncherSettings`（启动器状态） |
| `src/net/` | `HttpClient` |
| `src/controllers/` | 连接 UI 与业务层的控制器，避免继续扩大 `MainWindow` |
| `src/server/` | 服务端属性、控制台、进程管理 |
| `src/tools/` | 工具箱的纯函数/后台任务 |
| `src/agent/` | 智能体核心：provider/SSE、会话存储/加密、上下文、Loop、受控文件工具/审批、D11 外发、路径校验、脱敏、凭据存储 |
| `src/diag/` | 启动诊断、游戏退出诊断、错误报告 |
| `src/util/` | 与业务无关的小工具（`AppPaths` / `ZipUtil` / `NbtUtil` / `ServerPing` / …） |
| `ui/` | 全部界面。**没有 .ui 文件**，界面一律手写；实际存在少量双向引用（`ui/` 有 6 处 include `src/` 模型与控制器，`src/` 有 45 个文件 include `ui/` 头文件；复杂业务与网络逻辑由 `src/` 承载） |
| `assets/` | 编进 exe 的资源（`icons.qrc`），来路见 `assets/loader/README.md` |

## 开发与验证

仓库里的本地预设与上面的安装位置一致，可以直接运行：

```bash
cmake --preset dev-debug
cmake --build --preset dev-debug

cmake --preset verification
cmake --build --preset verification
ctest --preset verification
```

三套纳入 CTest 的回归程序在 `tests/`：

- `verify`：数据层纯函数与文件格式。**已按域拆成多个可执行程序**（`verify_<域>`，另有基线
  那一个），`ctest --preset verification` 一次跑全；
- `ui_check`：offscreen 控件、布局与像素探针；
- `mw_check`：真 `MainWindow` 与跨控制器集成。

日常改完代码用 `tools/test.ps1` 按套件跑（它会挑要建的目标，再调 ctest）：

```powershell
./tools/check-test-modules.ps1                       # 测试入口/模块归属/大小上限
./tools/check-doc-links.ps1                          # 文档相对链接与源码里的 docs 引用
./tools/test.ps1 -Suite quick                        # 十几秒的冒烟
./tools/test.ps1 -Suite full -TestJobs 1             # CI 同款：按标签排除 visual
```

**受限令牌环境**（Windows 沙箱 / 某些企业策略）下子进程只能写工作区，而测试要建临时目录。
这时给 `tools/test.ps1` 指一个工作区里的临时根，否则 `QTemporaryDir` 会拿到"拒绝访问"：

```powershell
$env:WTFML_TEST_TEMP = 'D:\Desktop\the_project\.tmp-test'
```

> 2026-11-05 核对：预设 `dev-debug` / `release` / `verification` / `ci-verification` 与本节命令
> 一致；`verification` 的产物在 `build/verification-mingw13`；`WTFML_USE_PCH` 默认 ON。

默认验证与 CI 跑非 visual 的确定性集合；依赖真机桌面或已知受 Qt offscreen 影响的像素探针
用 `ctest --preset visual` 单独运行。测试基线、已知离屏限制和验证原则见
[FEATURES.md](../FEATURES.md) 的「验证工程」，命令细节见 [TESTING.md](TESTING.md)。

- **改代码前先读它周围的注释** —— 例外、坑点和“为什么不能换一种写法”写在代码边上。
- 新功能/行为变化同步更新 `FEATURES.md`；未完成事项只进 `ROADMAP.md`。
- 本地凭据 / 私有文件（`LOCAL_FILES.md`、`dev-login.json`、`credential.json`）**不入库**，
  也不要贴出来或同步到别处。
