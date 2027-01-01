# 启动器自动更新

给改更新代码、发版和加下载线路的人看：启动器什么时候检查、怎么下载和替换自己，发布文件长什么样，本机怎么测。

## 行为

- 只有 Windows 静态构建会自己换自己（`LauncherUpdater::supported()`）。动态 Qt 的开发构建、其他系统、首次使用测试和启动验收的隔离档案不自动检查、不下载。
- Linux 版在「关于」页只提供手动检查。GitHub 最新正式版的附件中有 `WTFMinecraftLauncher-*.AppImage` 才提示新版，用户从发布页下载。
- 三档：自动更新（默认）、仅提示、关闭。主窗口显示 10 秒后查一次，之后每 6 小时一次；关闭档只停定时检查，手动检查仍可用。
- 清单版本高于当前才算有新版。本机程序的 SHA-256 对得上某个补丁就下补丁，否则下 zip；补丁任何一步失败都改下 zip。最后一律核对程序的大小和 SHA-256。
- 装前自检：后台运行新程序的 `--update-self-check`，30 秒内退出 0 且打印的版本与清单一致才算过。这个参数在 `main()` 最前面处理，不开窗，不碰目录锁、日志和设置。
- 替换在启动器正常退出、主窗口析构之后：当前程序改名为同名加 `.old`，新程序移到原路径，文件名不变。第二步失败就把原程序放回。关机、注销时不替换，下次启动直接用已下好的那一份。
- 换回：替换后记下待确认，主窗口显示 5 秒后清掉并删除 `.old`。待确认期间崩溃或被强行结束，再次启动时换回 `.old` 并拉起它，坏版本记进 `badVersions`，不再自动安装。五秒内正常关闭不算没起来。
- 「关于」页的「立即重启更新」走正常关窗，联机、启动中、安装、排队和仍在运行的确认都照问；取消就不重启也不替换。确认后不保留实时日志窗：游戏和服务端交出去继续运行，新启动器按会话账把游戏接回。
- 普通关窗时若还开着实时日志窗，进程要等日志窗也关掉才退出，替换也在那时进行。
- 状态里的版本号：查到新版之后的失败带着版本号和标签；没有新版时检查失败，两者都是空的。
- 后台检查失败只记日志；手动检查才给出原因。签名或校验值不对时不安装、删掉暂存、换下一条线路。
- 程序所在目录不可写时不下载，提示手动下载。
- 服务端后台会话（`ServerRun::runServerSessionCommand`）和提权副本（`Elevation`）用同一个 exe，它们在更新核对之前就返回，不会触发检查、替换或换回。
- 「立即重启」（改界面语言）先放掉目录锁再拉起新进程；退出时锁不在手里就不替换，留给那一份。

## 代码

| 文件 | 内容 |
| --- | --- |
| `src/update/LauncherUpdater` | 主流程：定时、检查、下载、准备；对外只给 `UpdateStatus` |
| `src/update/UpdateManifest` | 清单解析、ECDSA 验签（Windows CNG）、版本比较 |
| `src/update/UpdatePatch` | LZMS 解压（`cabinet`）与补丁还原 |
| `src/update/UpdateInstall` | 记录文件、自检进程、替换、换回 |
| `src/update/UpdateSources.hpp` | 线路与正式公钥 |

`MainWindow::setupLauncherUpdates()` 把状态、按钮、三档和轻提示接到 `LauncherUpdater`；不能自动更新的构建只接原来的 GitHub 发布接口。`src/main.cpp` 负责三处接入：自检参数、启动时换回、主窗口析构后的 `finishUpdateOnExit()`。落盘位置见 [DATA_PATHS](../dev/DATA_PATHS.md) 第 2 节。

## 发布文件

每个正式版多传 `update.json`、`update.json.sig` 和若干 `*.wtfmpatch`。

`update.json`（UTF-8，无 BOM）：

```json
{
  "format": 1,
  "version": "0.8.2",
  "tag": "v0.8.2",
  "exe": { "size": 66685460, "sha256": "64 位小写十六进制" },
  "packages": [
    { "kind": "patch", "from": "旧 exe 的 sha256", "name": "….wtfmpatch", "size": 1, "sha256": "…" },
    { "kind": "zip", "name": "WTFMinecraftLauncher-v0.8.2.zip", "size": 1, "sha256": "…" }
  ]
}
```

恰好一个 zip。`format` 不是 1、缺字段、文件名或标签带路径、大小超过 512 MiB 都算清单无效。zip 里认大小与 `exe.size` 相同的那个 `.exe`，不认名字。

`update.json.sig`：对 `update.json` 原始字节做 ECDSA P-256 + SHA-256，64 字节 r||s（各 32 字节大端）的 base64，一行。

`.wtfmpatch`：整个文件是 Windows Compression API（`COMPRESS_ALGORITHM_LZMS`，缓冲区模式，不加 `COMPRESS_RAW`）压缩下面这段字节，整数都是小端。

| 偏移 | 类型 | 内容 |
| --- | --- | --- |
| 0 | 8 字节 | `WTFMPD01` |
| 8 | u64 | 新 exe 大小 |
| 16 | u64 | 控制块条数 n |
| 24 | u64 | diff 块字节数 |
| 32 | u64 | extra 块字节数 |
| 40 | n × 3 个 i64 | 每条：diff 长度、extra 长度、旧文件指针位移 |
| 其后 | 字节 | diff 块，再接 extra 块 |

还原同标准 bspatch，旧文件越界处按 0 算。

## 加一条线路

在 `src/update/UpdateSources.hpp` 的 `updateSources()` 里加一行 `Source::mirror(QStringLiteral("https://…"))`。前缀下放 `update.json`、`update.json.sig` 和 `<标签>/<文件>`。按顺序试，必须是 HTTPS。清单验过签后，文件可以从任何一条线路取。

## 本机测试

```powershell
./tools/test.ps1 -Suite affected -Modules core-update          # 清单、下载、替换、换回
./tools/test.ps1 -Suite affected -Modules window               # 含主窗口接线 T43U
build/verification-mingw13/tests/mw_check/mw_check.exe launcher-update-check   # 只跑 T43U
```

核对真补丁：设 `WTFML_UPDATE_TEST_OLD_EXE`、`WTFML_UPDATE_TEST_PATCH`、`WTFML_UPDATE_TEST_NEW_EXE` 为三个文件的完整路径再跑，多出 `UP3.9` 一条。

端到端测试用两份版本号不同的静态程序，配置时加 `-DWTFML_UPDATE_BASE_URL=http://127.0.0.1:<端口>/<前缀>` 和 `-DWTFML_UPDATE_PUBLIC_KEY=<X||Y 十六进制>`。只有这样编出来的程序收 HTTP，也只有它在隔离档案里会更新；配置时会给出警告，不能发布。
