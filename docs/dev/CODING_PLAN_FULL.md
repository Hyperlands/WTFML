# WTFML Linux 移植开发计划

供维护 WTFML-Linux 的开发者逐项验收。首个可用版本以 Ubuntu 24.04 x86_64 为目标，沿用现有 Qt Widgets 页面与 Minecraft 实例格式。源码定位见 [Windows 平台依赖清单](WINDOWS_PORTABILITY.md)，Windows 构建和测试仍按 [构建手册](BUILDING.md) 和 [测试手册](TESTING.md) 执行。

## 0. 固定基线

- [x] 确认 WSL Linux 工作树位于 `/home/wtfml/src/WTFML-Linux`，当前分支为 `codex/linux-port`，复制基准为 Windows `dev` 的 `7d337376`。
- [x] 保留平台依赖注释和扫描索引。Linux 远端为 `0x7fffff/WTFML-Pre`，上游为 `Hyperlands/WTFML`；远端 `main` 跟随上游 `main`，移植开发在 `Linux` 分支。
- [x] 在 WSL Ubuntu 24.04 上以 GCC 13.3、Ninja、Qt 6.10.1 完成启用测试的 CMake 配置。单独编译 `ui/ShellOpenWith.cpp` 和 `src/util/FileAssociations.cpp` 均因无条件包含 `windows.h` 失败。
- [x] 将复制时加的注释存为独立基线提交，并记录上游同步点。以后引入 Windows 修复时，保留 Linux 适配层和本地注释。

## P0. Linux 构建和启动器首屏

- [x] 在 `CMakeLists.txt` 和 `CMakePresets.json` 增加 Linux 开发与测试预设。由 Qt 安装前缀定位 Qt、LinguistTools 和 `lrelease`，保留中英文资源。固定 `Qt6::GuiPrivate` 对应的版本，评估能改用公开接口的调用。
- [x] 按平台选择 `ui/ShellOpenWith.cpp`、`src/util/FileAssociations.cpp` 和原生资源。Linux 先接通默认应用打开文件、打开所在目录与同名文件定位，后续再按桌面支持接入应用选择和文件关联。
- [ ] 在 `tests/CMakeLists.txt`、`tests/ui_check/CMakeLists.txt`、`tests/mw_check/CMakeLists.txt` 以及工具子目标中，按平台选择源文件、夹具和系统库。首批检查 `crypt32`、`advapi32`、`dwmapi`、Win32 窗口探针及 `QT_QPA_PLATFORM=windows`。
- [x] 核对 Linux 文件名大小写、包含路径、编译器选项和 Qt 插件依赖。主程序及至少一个核心测试目标能够从干净构建目录生成和链接。
- [ ] 通过 `ui/WindowChrome.cpp`、`ui/WindowEdge.cpp`、`ui/Glass.cpp`、`ui/Popups.cpp` 和主窗口入口适配系统窗口行为。先采用系统边框与 Qt 绘制的背景，接通移动、缩放、最大化、关闭、模态弹层和托盘进入。DWM 圆角、毛玻璃及 Windows 原生命中测试分别保留在 Windows 分支。
- [ ] 验收启动器首次打开、主页、管理、下载与设置页。覆盖弹层定位、中文输入法、剪贴板、拖放、100% 与 150% 缩放，以及窗口缩到最小时的布局。

## P0. 数据目录、文件安全和首次游戏启动

- [x] 在 `src/util/AppPaths.hpp`、`src/manage/FolderManager.cpp`、`src/manage/InstanceFiles.cpp` 接通 XDG 配置、数据和缓存目录。识别本机及自选游戏根目录，保留现有实例目录格式，支持发现已有 `~/.minecraft`。验收空路径、中文、空格、大小写不同的文件名和符号链接。
- [ ] 复查回收站、重命名、同目录原子发布、同卷和跨卷复制、锁与残留恢复。检查 `src/util/DirectorySessionLock.hpp`、`src/presets/PresetWriteLock.hpp`、`src/download/DownloadCheckpoint.hpp`。用夹具验证路径越界、权限不足、只读目录、跨文件系统和取消。导入或迁移失败时源目录保持可读且内容完整。
- [ ] 在 `src/util/ZipUtil.cpp` 迁移 PowerShell ZIP/JAR/gzip 路径。选定可控的跨平台压缩库，复用入口并保留条目数量、解压大小和目录边界检查。用目录穿越、符号链接、损坏包、中文文件名及 JAR 内置图标夹具验收。
- [ ] 在 `src/settings/GlobalJavaSettings.cpp` 支持 Linux 的 `java`、`JAVA_HOME`、PATH、系统 JDK 目录与手动路径。适配 Linux x86_64 运行时的下载、解包、执行权限和版本探测超时。验收没有 Java 时能够引导安装并继续原操作。
- [ ] 在 `src/launcher/LibraryRules.hpp`、`src/launcher/LauncherManager.cpp` 适配 Mojang 的 Linux 和架构规则、原生库选择与解包、classpath 分隔符、进程参数及工作目录。用固定元数据验证选中 Linux natives，并验证 Windows 和 Linux 下载缓存可分别识别。
- [ ] 在 `src/controllers/GameSessionController.cpp` 接通启动成功判定、输出捕获、取消、停止、子进程清理及崩溃报告。核对 `src/launcher/AsciiPathAlias.cpp`、`src/launcher/LaunchScriptExport.hpp` 和 `src/util/SystemMemory.cpp` 的 Linux 行为，包括内存可用量与容器限额。
- [ ] 用隔离目录完成离线账号创建、下载原版、进入标题画面、启动游戏、正常退出和模拟崩溃诊断。再实测 Fabric 客户端和一个服务端的启动与停止。

## P1. 补齐日常功能

- [ ] 在 `src/auth/TokenStore.cpp`、`src/util/SecretProtector.cpp` 与 `src/agent/AgentSecretStore.cpp` 接入受支持的 Linux 密钥存储。验证桌面密钥服务缺失、锁定、登录续期与退出清理，安全存储未就绪时仅维持内存会话。验证跨系统迁移时可重新授权。
- [ ] 在 `src/manage/VersionManagerLoaderInstall.cpp`、`src/manage/ModpackImport.cpp`、`src/util/SevenZip.cpp` 验收 Forge、NeoForge、Quilt 和整合包安装。评估 OptiFine 的 Linux 安装隔离，依赖的权限和文件布局准备妥当后再开放。
- [ ] 验收 Prism/MultiMC、Modrinth、CurseForge 导入，核对图标、模组识别和前置安装。验证实例升级、资源包和存档复制、备份恢复与旧实例目录兼容。
- [ ] 验收预设提取、按模块应用、服务端升级副本和世界导入。跨版本迁移用副本，降级警告和失败报告保留在原有入口。
- [ ] 逐项迁移 `src/agent/AgentWinPath.cpp`、`src/agent/McpClient.cpp` 和 `src/controllers/AgentTestLaunchRunner.cpp` 的平台依赖。启用文件操作前先用符号链接、目录替换和路径边界回归确认审批、隔离与回滚能力。
- [ ] 适配目录关联、桌面启动项、托盘、HUD 和启动脚本导出。在 X11 与 Wayland 上分别验收窗口行为，并为桌面环境缺失的能力提供清晰状态。

## P2. CI、原生桌面验收与交付

- [ ] 在 `.github/workflows/` 增加 Ubuntu x86_64 CI，固定 Qt 和编译工具链，支撑核心、离屏 UI、集成和软件包启动检查。按平台区分测试入口，保留 Windows CI 的现有覆盖。
- [ ] 将必要的 Bash/Python 构建、运行和检查入口整理到 `tools/`。构建目录与隔离测试配置分开，检查默认游戏目录和现有用户设置不会被测试写入。
- [ ] 用 WSL 验证编译、离屏测试及 WSLg 初步交互。用原生 Ubuntu 分别验证 Wayland/X11 会话、中文输入、文件管理和 Java 游戏画面，并测一次安装、更新和回滚。
- [ ] 选定首发 Linux 包格式，优先验收一种可独立分发的产物。补齐桌面文件、图标、许可声明、校验和、Qt 平台插件与依赖。Linux 更新按平台和架构选择产物，包管理器安装版走对应的更新入口。
- [ ] 更新 README、[构建手册](BUILDING.md)、[测试手册](TESTING.md) 和用户可见行为文档。将原生测试结果和未覆盖项写进验收日志，确认干净系统可以按说明安装、启动和卸载。
