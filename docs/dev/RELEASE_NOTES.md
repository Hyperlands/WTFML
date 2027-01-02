# 发版说明与 Discord 更新

WTFML 的更新会用英文自动发到 Discord，内容有两类：发版说明，以及 dev 分支每三天一份的更新汇总。推送由 `.github/workflows/discord.yml` 调 `tools/discord_post.py` 完成，不调任何付费接口。Discord 的 webhook 存在仓库 secret `DISCORD_WEBHOOK_URL` 里，不写进代码。

启动器的「设置 → 关于」通过 GitHub 读取标记为最新的正式版。标签采用 `v0.6.3` 这样的数字版本号；当前构建版本取自 `CMakeLists.txt`。用户可从检查结果打开对应发布页。

## 发版说明：中英两版都写

GitHub 发版页面上中英两段都显示，读者自己选着看。版本号写在发版标题里（如 `v0.6.3`），正文照下面的格式：

```markdown
## 中文

### 启动
- ……

### 修复
- ……

## English

### Launch
- ……

### Fixes
- ……
```

- `## 中文` 和 `## English` 两段都要有内容，先后不限。每段用 `###` 分类，用 `-` 列条目。
- 中文段照 [UI_COPY.md](UI_COPY.md) 写，书面、简短。英文段照 UI_COPY 第 3 节的词表与英文写法写，不逐字直译。
- 发布后，工作流把 `## English` 那段连同 exe 的下载链接和大小发到 Discord，中文段只留在 GitHub 上。
- 缺了任何一段，工作流会变红，什么都不发。改好发版说明后，在 Actions 里对那次运行点「Re-run jobs」就行，脚本会重新读取发版说明。
- 发版事件用的是标签所在提交里的工作流文件。标签只打在 `main` 上，`main` 的发布提交与 `dev` 内容一致，所以工作流会跟着带过去。

## 自动更新文件：工作流补传

启动器靠每个正式版多传的三个文件自动更新：`update.json`、`update.json.sig` 和一份 `.wtfmpatch`（上一个正式版到本版）。发版的人照旧在 GitHub 上手动写发版说明、发布正式版；这三个文件由 `.github/workflows/update-manifest.yml` 在发布后补传到该版本的发布页，不改动已有文件。标记为预发布的版本不生成，也不上传。

工作流取本版的 `WTFMinecraftLauncher-v<版本>.exe` 和 `.zip`，再取比本次标签小、带 exe 的正式版里版本号最大的那一个，用 `tools/make_update.py` 做补丁、写清单，用仓库 secret `UPDATE_SIGNING_KEY` 签名，然后按「先 `.wtfmpatch` 和 `update.json.sig`，最后 `update.json`」的顺序上传。私钥只传进跑脚本的那一步，脚本签完还会用程序内置的公钥验一遍，两者不是一对就失败。

隔了几版的启动器依次套用以前各版的补丁，所以每版只做一份。脚本读上一版的 `update.json`，验签并核对 exe 之后，把它列过、各版发布页上还在的补丁记进新清单的 `chain`，不重新上传；已经从发布页删掉的跳过，日志里列出来。上一版没有清单、验签不过或 exe 换过时，`chain` 留空，日志里写明原因，隔了几版的启动器改下 zip。

- 以前各版发布页上的 `.wtfmpatch` 不能删，也不能换成别的内容：清单里记着它们的校验值，接力要用。从 0.8.1 及更早版本出发的补丁除外：那些版本没有自动更新，不会来下载。
- exe 和 zip 的文件名保持 `WTFMinecraftLauncher-v<版本>.exe`、`WTFMinecraftLauncher-v<版本>.zip`，zip 根目录里放同一个 exe；对不上时脚本报错退出，不生成清单。
- 正式包的工具链见 [BUILDING.md](BUILDING.md)，各版不能混用。
- 发布后如果更换了 exe 或 zip，要在 Actions 里选 Update manifest 点「Run workflow」填这个标签补做一次，否则清单和文件对不上。之后已经发过更新的正式版时，再按版本从旧到新逐个补做，接力才能重新接上。
- 工作流红了同样点「Run workflow」补做。同名文件会被覆盖（`--clobber`），已经传上去的文件不用手工删。那次运行的 artifact 里也有全套文件，可以手工上传。
- 补传还是失败时，先看日志里是缺 Secret、私钥和公钥不是一对，还是补丁还原校验没过；这几种都会在写 `update.json` 之前停下。

## Gitee 同步（大陆线路）

自动更新在中国大陆走 Gitee。`.github/workflows/update-manifest.yml` 的 `gitee` 作业在 `update` 作业传完 GitHub 之后跑 `tools/sync_gitee_release.py --tag <标签>`，把这一版的清单、签名、补丁和整包同步到 Gitee 的更新仓库。脚本幂等：附件和本地逐字节一致就整轮不动 Gitee；上传、建发行版和下载遇到连接、超时、5xx、429 会退避重试，上传失败后先按名字和大小查一次，回复丢了但已经传上去的那一次不算失败。作业红了按「Run workflow」填标签重跑。

- 先配仓库 secret `GITEE_TOKEN`（私人令牌，勾 `projects`，能访问更新仓库）和仓库变量 `GITEE_UPDATE_OWNER`、`GITEE_UPDATE_REPO`。变量填**公开的更新仓库**，不是放流水线的那个私有仓库；没配这一作业会红。
- Gitee 上有两个发行版：通道发行版 `update-channel` 只放 `update.json` 和 `update.json.sig`，每次发版覆盖；每版发行版 `vX.Y.Z` 放本版的补丁，最新版另带整包。Gitee 没有 `releases/latest/download`，清单只能走这个固定标签。
- 补丁永不删除，清单里的 `chain` 要用。旧版的整包可以删：加 `--prune-zips` 跑一次，或在 Gitee 上手动删。Gitee 单仓库附件上限 1 GB，单个附件上限 100 MB。
- Gitee 的附件不支持 Range，启动器会退成单流下载。附件名大小写敏感，发行版里的名字要和清单逐字相同。
- 本机手工跑：`python tools/sync_gitee_release.py --tag v0.8.5 --gitee-repo <空间>/<仓库> --dry-run`，去掉 `--dry-run` 才写 Gitee。下载落在 `build/gitee-sync/<标签>`。

## dev 更新汇总：每三天一份英文

- 每三天由维护者写一份，放在 `.github/discord/YYYY-MM-DD.md`，推到 `dev` 后自动发到 Discord。其他贡献者不用写。
- 只发这次推送里新增的文件。已经发出去的文件再改不会重发；要更正就另加一份 `YYYY-MM-DD-2.md`。
- 只写用户看得见的新功能、改进和修复。测试、截图工具、译文刷新、CI 这类内部改动不写。这三天没有可写的就不写。
- 全文用英文（CI 会拦中文字符），照 UI_COPY 第 3 节写。`#123` 会自动变成 issue 链接，只写真实存在的 issue 号。

```markdown
# Dev update — Nov 29, 2026

One short paragraph on what this update covers.

## New
- Microsoft sign-in now uses the device code flow (#184)

## Improvements
- ...

## Fixes
- ...
```

推送前先自查格式，再预览消息：

```powershell
python tools/discord_post.py check .github/discord/2026-11-29.md
python tools/discord_post.py digest .github/discord/2026-11-29.md --dry-run
```

CI 的 repo-rules 也会检查 `.github/discord/` 下的全部文件。
