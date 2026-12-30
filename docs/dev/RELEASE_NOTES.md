# 发版说明与 Discord 更新

WTFML 的更新会用英文自动发到 Discord，内容有两类：发版说明，以及 Linux 分支每三天一份的更新汇总。推送由 `.github/workflows/discord.yml` 调 `tools/discord_post.py` 完成，不调任何付费接口。Discord 的 webhook 存在仓库 secret `DISCORD_WEBHOOK_URL` 里，不写进代码。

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
- 发版事件用的是标签所在提交里的工作流文件。标签只打在 `main` 上，`main` 由 `dev` 快进而来，所以工作流会跟着带过去。

## dev 更新汇总：每三天一份英文

- 每三天由维护者写一份，放在 `.github/discord/YYYY-MM-DD.md`，推到 `Linux` 后自动发到 Discord。其他贡献者不用写。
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
