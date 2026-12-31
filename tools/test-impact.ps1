#Requires -Version 7.0
[CmdletBinding()]
param([Alias('ChangedPath')][string[]]$ImpactChangedPath,
    [Alias('BaseRef')][string]$ImpactBaseRef = 'origin/main',
    [Alias('Full')][switch]$ImpactFull, [Alias('GitHubOutput')][switch]$ImpactGitHubOutput)

function Get-TestImpact([string[]]$Paths, [bool]$ForceFull = $false) {
    $catalog = [ordered]@{
        core = @('core', 'core-bootstrap', 'core-downloads', 'core-install', 'core-instances', 'core-java', 'core-accounts', 'token-protection-fault',
                 'core-resources', 'core-launch', 'core-servers', 'core-activity', 'core-presets', 'core-toolbox', 'core-agent', 'core-network', 'core-update')
        'core-downloads' = @('core-downloads')
        'core-bootstrap' = @('core-bootstrap')
        'core-install' = @('core-install')
        'core-instances' = @('core-instances')
        'core-java' = @('core-java')
        'core-accounts' = @('core-accounts', 'token-protection-fault')
        'token-protection-fault' = @('token-protection-fault')
        'core-resources' = @('core-resources')
        'core-launch' = @('core-launch')
        'core-servers' = @('core-servers')
        'core-activity' = @('core-activity')
        'core-presets' = @('core-presets')
        'core-toolbox' = @('core-toolbox')
        'core-agent' = @('core-agent')
        'core-network' = @('core-network')
        'core-update' = @('core-update')
        'ui-agent' = @('ui-agent')
        'ui-hud' = @('ui-hud', 'surface-sweep')
        'agent-window' = @('main-window-agent')
        'hud-window' = @('hud-window')
        'ui-multiplayer' = @('ui-multiplayer')
        'multiplayer-window' = @('multiplayer-window')
        runner = @('test-runner', 'test-modules', 'ci-partitions', 'surface-registry', 'agent-release')
        ui = @('ui-refresh', 'install-layout', 'lifecycle', 'input-widths', 'window-size', 'files-rows',
               'ui-daily-quote', 'ui-long-instance-name', 'surface-sweep', 'fold-motion', 'loading-state',
               'design-defaults', 'group-editor', 'window-motion', 'launch-card', 'upgrade-report', 'ui-cache-clean'); theme = @('theme')
        popups = @('popups', 'popups-scale')
        'ui-history' = @('ui-bootstrap', 'ui-language')
        window = @('main-window', 'window-chrome'); workspace = @('workspace', 'activity-selection')
        java = @('java-manage'); mods = @('mod-action-panel'); upgrade = @('instance-upgrade')
        # 非交互安装入口（#444）：装在安装页/资源安装那两块上，判据是"不弹窗"，跟同一条
        # 下载队列走。
        install = @('non-interactive-install')
        network = @('download-retry', 'high-speed-download', 'segmented-download', 'segment-install')
        presets = @('preset-install'); toolbox = @('tool-features', 'toolbox-polish', 'toolbox-layout', 'armor-trim', 'high-speed-download')
        resources = @('resource-packs'); app = @('network-diag')
    }
    $testSources = @{
        'tests/ui_check/modules/UiInstallLayoutCheck.cpp' = 'ui'
        'tests/ui_check/modules/UiToolboxPolishCheck.cpp' = 'toolbox'
        'tests/ui_check/modules/UiToolboxLayoutCheck.cpp' = 'toolbox'
        'tests/ui_check/modules/UiResourcePacksCheck.cpp' = 'resources'
        'tests/ui_check/modules/UiAgentCheck.cpp' = 'ui-agent'
        'tests/ui_check/modules/UiHudChecks.cpp' = 'ui-hud'
        'tests/mw_check/modules/MwAgentCheck.cpp' = 'agent-window'
        'tests/ui_check/modules/UiMultiplayerCheck.cpp' = 'ui-multiplayer'
        'tests/mw_check/modules/MwMultiplayerCheck.cpp' = 'multiplayer-window'
        'tests/mw_check/modules/MwHudChecks.cpp' = 'hud-window'
        'tests/ui_check/modules/UiLifecycleCheck.cpp' = 'ui'
        'tests/ui_check/modules/UiUpgradeReportChecks.cpp' = 'ui'
        'tests/ui_check/modules/UiWindowMotionCheck.cpp' = 'ui'
        'tests/ui_check/modules/UiLanguageChecks.cpp' = 'ui-history'
        'tests/ui_check/modules/UiInputWidthCheck.cpp' = 'ui'
        'tests/ui_check/modules/UiPopupCheck.cpp' = 'popups'
        'tests/ui_check/modules/UiWindowSizeCheck.cpp' = 'ui'
        'tests/ui_check/modules/UiSurfaceSweepCheck.cpp' = 'ui'
        'tests/ui_check/surface-registry.txt' = 'ui'
        'tests/ui_check/modules/UiUiRefreshCheck.cpp' = 'ui'
        'tests/ui_check/modules/UiThemeCheck.cpp' = 'theme'
        'tests/ui_check/modules/UiWindowChromeCheck.cpp' = 'window'
        'tests/ui_check/chrome_native.cpp' = 'window'
        'tests/mw_check/modules/MwHighSpeedDownloadCheck.cpp' = 'network'
        'tests/mw_check/modules/MwDownloadRetryCheck.cpp' = 'network'
        'tests/mw_check/RequestBudgetChecks.cpp' = 'network'
        'tests/mw_check/modules/PromptProbe.cpp' = 'window'
        'tests/mw_check/modules/MwActivitySelectionCheck.cpp' = 'workspace'
        'tests/mw_check/modules/MwWorkspaceCheck.cpp' = 'workspace'
        'tests/mw_check/JavaManageChecks.cpp' = 'java'
        'tests/mw_check/ModActionPanelChecks.cpp' = 'mods'
        'tests/mw_check/RangeChecks.cpp' = 'network'
        'tests/mw_check/SegmentInstallChecks.cpp' = 'network'
        'tests/mw_check/ToolFeatureChecks.cpp' = 'toolbox'
        'tests/mw_check/PresetInstallChecks.cpp' = 'presets'
        'tests/mw_check/PresetManifestChecks.cpp' = 'presets'
        'tests/mw_check/PresetPreviewChecks.cpp' = 'presets'
        'tests/mw_check/PresetDependencyChecks.cpp' = 'presets'
        'tests/mw_check/InstanceUpgradeChecks.cpp' = 'upgrade'
        'tests/mw_check/modules/MwNonInteractiveInstallCheck.cpp' = 'install'
        'tests/ui_check/ArmorTrimChecks.cpp' = 'toolbox'
        # 主页「每日一言」那一行：挨着主题/字号走，归 ui 那一组。
        'tests/ui_check/modules/UiDailyQuoteCheck.cpp' = 'ui'
        # 设置「启动器数据」那一组（#519）：清理缓存按类别分堆、一堆问一次。
        'tests/ui_check/modules/UiCacheCleanCheck.cpp' = 'ui'
        'tests/ui_check/modules/UiLongInstanceNameChecks.cpp' = 'ui'
        'tests/ui_check/modules/UiFilesRowsCheck.cpp' = 'ui'
        # 表面巡检（wtfml.surface-sweep）的判据与例外表：只有 UiSurfaceSweepCheck.cpp 包含它。
        'tests/ui_check/modules/SurfaceScan.hpp' = 'ui'
        # 输入框宽度判据：UiInputWidthCheck.cpp（ui）包含；另一个包含者 UiReviewShotsCheck.cpp 是走查样张，不进 ctest。
        'tests/ui_check/modules/InputWidthScan.hpp' = 'ui'
        # 真 HWND 上的那几件量：chrome_native.cpp 与 UiWindowChromeCheck.cpp 都归 window。
        'tests/ui_check/chrome_native.hpp' = 'window'
        # 误触发全量的 P0 探针头：只有 core-instances 的 instances_main.cpp 包含它。
        'tests/core_modules/P0AcceptanceProbes.hpp' = 'core-instances'
        # 夹具按读它路径的那一套检查归类：只收归到单个模块的，跨模块共用的
        # （1.12.2.json / 1.19.json / 26.2.json / 两个 maven-metadata.xml /
        # optifine-1.18.2-list.json / icon-sample.webp / manifest.json）继续留在表外。
        'tests/meta/26.2-snapshot-1.json' = 'core-install'
        'tests/meta/fabric-loader-0.19.5-1.19.json' = 'core-install'
        'tests/meta/forge-install-profile-1.12.2-14.23.5.2847.json' = 'core-install'
        'tests/meta/forge-install-profile-1.12.2-14.23.5.2860.json' = 'core-install'
        'tests/meta/forge-install-profile-1.7.10-10.13.4.1614-1.7.10.json' = 'core-install'
        'tests/meta/forge-promotions_slim.json' = 'core-install'
        'tests/meta/forge-promotions_slim_mirror.json' = 'core-install'
        'tests/meta/installer-help-legacy-1.8.9.txt' = 'core-install'
        'tests/meta/installer-help-neoforge-26.2.txt' = 'core-install'
        'tests/meta/modrinth-versions-fabric-api-1.21.4.json' = 'core-install'
        'tests/meta/optifine-1.21.1-list.json' = 'core-install'
        'tests/meta/optifine-1.21.4-list.json' = 'core-install'
        'tests/meta/optifine-adloadx.html' = 'core-install'
        'tests/meta/curseforge-files-jei.json' = 'core-resources'
        'tests/meta/curseforge-fingerprints.json' = 'core-resources'
        'tests/meta/curseforge-search-mod.json' = 'core-resources'
        'tests/meta/jei-fingerprint.jar' = 'core-resources'
        'tests/meta/modrinth-index-att2.json' = 'core-resources'
        'tests/meta/modrinth-search-mod.json' = 'core-resources'
        'tests/meta/modrinth-version-files.json' = 'core-resources'
        'tests/meta/modrinth-versions-iris.json' = 'core-resources'
    }
    $modules = [Collections.Generic.HashSet[string]]::new()
    $reasons = [Collections.Generic.List[string]]::new()
    $all = $ForceFull
    foreach ($raw in $Paths) {
        $path = $raw.Replace('\', '/') -replace '^\./', ''
        if ($path -match '^(docs/|build/|.*\.md$|LICENSE$|\.gitignore$)') { continue }
        if ($path -match '^src/manage/InstanceFilter\.hpp$|^src/util/SearchText(?:Data)?\.(cpp|hpp)$|^tools/gen-search-text-data\.py$|^assets/pinyin/') {
            foreach ($module in @('core-instances','ui','window')) { $null = $modules.Add($module) }
            continue
        }
        if ($path -match '^(CMakeLists\.txt|CMakePresets\.json|\.github/|tests/.*/CMakeLists\.txt|tests/CMakeLists\.txt|src/MainWindow\.(cpp|hpp)|src/main\.cpp|ui/MainWindowUI\.(cpp|hpp))$' -or
            $path -match '^(\.github/|src/(auth|settings|net|launcher|tasks|util)/|tests/main\.cpp$|tests/mw_check/main\.cpp$|tests/ui_check/main\.cpp$)') {
            $all = $true; $reasons.Add("shared: $path"); continue
        }
        if ($path -match '^tests/core_modules/([^/]+)$') {
            $owners = Get-Content -LiteralPath (Join-Path $PSScriptRoot '../tests/core_modules/owners.json') -Raw | ConvertFrom-Json -AsHashtable
            if ($owners.ContainsKey($Matches[1])) { $null = $modules.Add('core-' + $owners[$Matches[1]]); continue }
        }
        if ($path -match '^tests/ui_check/modules/Ui[^/]*Checks\.cpp$') {
            $null = $modules.Add('ui-history'); continue
        }
        if ($testSources.ContainsKey($path)) { $null = $modules.Add($testSources[$path]); continue }
        if ($path -match '^tests/mw_check/modules/[^/]*(Checks|Tests)\.cpp$') {
            $null = $modules.Add('window'); continue
        }
        $selected = switch -Regex ($path) {
            # 工作区播种后清旧运行痕迹的头文件：只被两个 runner include，与它们同一档。
            # 必须排在下面按名字归类的通则前面（`Workspace` 那条会先把它吃掉）。
            '^src/controllers/AgentWorkspaceSeed\.hpp$' { @('agent-window','window'); break }
            '(?i)VersionDeclaration' { @('core','upgrade'); break }
            '(?i)(ResourceSearchController|InstanceUpdateCheckController)' { @('window','mods','resources'); break }
            '^src/controllers/(ImportController|ResourceInstallController|ResourceInstallHeadless)\.(cpp|hpp)$' { @('core-resources','window','resources','network','install'); break }
            # 前置的"最新 / 正式版"判据在 ModDependencies 里：只改 pickVersion 或
            # compatibleVersions 也要跑到 T47.12–T47.14，不能漏掉 install。
            '^src/download/ModDependencies\.(cpp|hpp)$' { @('core','network','presets','install'); break }
            # HUD 小窗实例列表的次序：纯头，只有 core-launch 那一节钉它。
            '^src/controllers/HudInstanceOrder\.hpp$' { @('core-launch'); break }
            # 安装页那层：安装被抽成「问话留在界面、入队抽成 enqueueInstall」，两边都要验到
            # （Fabric API 那一行在 T46，非交互入口在 T47）。
            '^src/controllers/InstallPageController\.(cpp|hpp)$' { @('window','network','install'); break }
            '^src/manage/VersionManager\.(cpp|hpp)$' { @('core','window','network','presets'); break }
            '(?i)(InstanceUpdate|InstanceUpgrade|UpgradeAssessment|InstanceTransfer)' { @('upgrade','ui'); break }
            # 只读依赖预检与失败结论记忆（#469）：核心用例在 core-instances，安装器只读模式在 presets。
            '^src/operations/Upgrade(ModPreflight|AttemptMemory)\.(cpp|hpp)$' { @('core-instances','upgrade','presets'); break }
            '(?i)(Preset|Modpack)' { @('core','presets','network','mods','ui'); break }
            '(?i)(Theme|ToggleSwitch|MemorySlider|JavaSettings|JavaManage|GlobalJava|EffectiveJava)' { @('core','java','theme','ui','window'); break }
            '(?i)(ArmorTrim|Toolbox|ToolFeature|Banner|Beacon|Enchantment)' { @('core','toolbox','ui'); break }
            '(?i)(TaskCenter|TaskDetail|Activity|Workspace|HomeQuick)' { @('workspace','ui','window'); break }
            '^src/agent/|^src/util/SecretProtector\.' { @('core-agent'); break }
            # 启动器自动更新：清单、补丁、替换与换回在 core-update，和主窗口的接线在 window。
            '^src/update/' { @('core-update','window'); break }
            # 联机后端：core-network 钉状态机、配置生成与解析，multiplayer-window 钉它和界面的接线。
            '^src/network/' { @('core-network', 'multiplayer-window'); break }
            '(?i)(ModAction|ModDepend|ResourceStore|ResourceCatalog|InstanceFile|ResourcePack)' { @('core','mods','resources','upgrade','presets','ui'); break }
            # 首启资源的已知集合清单与它的生成脚本：改的是 core-resources 那一套断言
            # （清单校验/嵌入字节一致）。不加这一条会落进 default ⇒ 整个 full。
            '^assets/assetdirector/|^tools/assetdirector-knownset\.py$' { @('core-resources'); break }
            '^assets/agent/' { @('core-agent'); break }
            # 用户协议正文（「设置 → 关于」那一节）：界面与真主窗口那两套各验一遍。
            '^assets/legal/' { @('ui', 'window'); break }
            # 崩溃/日志夹具（tests/meta/agent/）：只有 core-agent 读它们。
            '^tests/meta/agent/|^tests/core_modules/AgentLauncherTestHost\.hpp$' { @('core-agent'); break }
            '^assets/i18n/' { @('ui-history'); break }
            '^(src/download/|tools/network_diag/)|(?i:Download|RangeChecks|SegmentInstall)' { @('core','network','presets'); break }
            '^(tools/.*\.ps1|tests/test_runner/)' { @('runner'); break }
            # 截图与验收工具（EXCLUDE_FROM_ALL，不进 ctest）：只跑 runner 那几项自检，不落进 default ⇒ 整个 full。
            '^tests/acceptance/' { @('runner'); break }
            # 确认卡也摆在 HUD 浮层里（#447 A3）。
            '^ui/AgentApprovalCard' { @('ui-agent', 'ui-hud', 'hud-window'); break }
            '^ui/Agent' { @('ui-agent'); break }
            # 联机页与它的控制器：页面一套，真主窗口接线一套。
            '^(ui|src/controllers)/Multiplayer' { @('ui-multiplayer', 'multiplayer-window'); break }
            '^ui/Hud' { @('ui-hud', 'hud-window'); break }
            # 游戏内提问的小方、卡片与接线：都在 HUD 那一套真主窗口上钉。
            '^ui/GameAsk|^src/controllers/(GameAskController|GameWindowTracker)|^tests/mw_check/GameAskChecks' { @('hud-window'); break }
            # HUD 与托盘的 MainWindow 接线：真主窗口那一套 + 完整界面回归。
            '^src/MainWindowHud\.cpp$' { @('hud-window', 'window'); break }
            '^src/controllers/(AgentController|AgentLauncherHostImpl|AgentTestLaunchRunner)' { @('agent-window','window'); break }
            # 修复事务的复制、预算与提交：跑 agent-window 与 window 两套（事务工具的夹具在这两边）。
            '^src/controllers/AgentRepairRunner\.(cpp|hpp)$' { @('agent-window','window'); break }
            # 「启动游戏」的宿主与「装完就启动」：只有 core-agent 那一套（假宿主）钉它。
            '^src/controllers/(AgentPlayHostImpl|PlayAfterInstall)\.(cpp|hpp)$' { @('core-agent'); break }
            # 模组平台查询与升级预检（`upgrade.preflight`）：core-agent 拿假答复钉判据，
            # agent-window 钉宿主接线。
            '^src/controllers/(AgentModPlatform|AgentUpgradePreflight)\.(cpp|hpp)$' { @('core-agent','agent-window'); break }
            # 迁移 / 升级副本的计划层：core-instances 钉判据，window 与 upgrade 钉用到它的流程。
            '^src/operations/TransferPlanner\.(cpp|hpp)$' { @('core-instances','window','upgrade'); break }
            '^ui/Popups\.(cpp|hpp)$' { @('ui','theme','window','popups'); break }
            '^ui/' { @('ui','theme','window'); break }
            default { @() }
        }
        if ($selected.Count -eq 0) { $all = $true; $reasons.Add("unclassified: $path") }
        foreach ($module in $selected) { $null = $modules.Add($module) }
        if ($path -match '^ui/.*\.hpp$') { $null = $modules.Add('ui-history') }
        if ($path -match '^(src/|ui/|assets/|tools/network_diag/)') { $null = $modules.Add('app') }
    }
    if ($all) { foreach ($key in $catalog.Keys) { $null = $modules.Add($key) } }
    $tests = @($modules | ForEach-Object { $catalog[$_] } | Sort-Object -Unique)
    $suites = [Collections.Generic.List[string]]::new()
    if ($modules.Contains('app')) { $suites.Add('ci-app') }
    if (@($modules | Where-Object { $_ -eq 'core' -or $_ -like 'core-*' -or $_ -eq 'runner' }).Count) { $suites.Add('ci-core') }
    if (@($modules | Where-Object { $_ -in @('ui','ui-history','theme','resources','toolbox','ui-agent','ui-hud','ui-multiplayer','popups') }).Count) { $suites.Add('ci-ui') }
    if (@($modules | Where-Object { $_ -in @('window','agent-window','hud-window','multiplayer-window','workspace','java','mods','upgrade','network','presets','toolbox','install') }).Count) { $suites.Add('ci-integration') }
    [pscustomobject]@{ full = $all; modules = @($modules | Sort-Object); tests = $tests; suites = @($suites.ToArray());
        reasons = @($reasons.ToArray()); paths = @($Paths); testMap = $catalog }
}

function Get-ChangedTestPaths([string]$Base) {
    $repo = Split-Path $PSScriptRoot -Parent
    $paths = @(& git -C $repo diff --no-renames --name-only "$Base...HEAD")
    if ($LASTEXITCODE -ne 0) { throw "Cannot determine changes against $Base; use -Full or a valid -BaseRef." }
    $paths += @(& git -C $repo diff --no-renames --name-only HEAD)
    if ($LASTEXITCODE -ne 0) { throw 'Cannot enumerate working changes.' }
    $paths += @(& git -C $repo ls-files --others --exclude-standard)
    if ($LASTEXITCODE -ne 0) { throw 'Cannot enumerate untracked source files.' }
    @($paths | Sort-Object -Unique)
}

if ($MyInvocation.InvocationName -ne '.') {
    $ErrorActionPreference = 'Stop'
    if (-not $PSBoundParameters.ContainsKey('ImpactChangedPath')) {
        $ImpactChangedPath = if ($ImpactFull) { @() } else { @(Get-ChangedTestPaths $ImpactBaseRef) }
    }
    $impact = Get-TestImpact $ImpactChangedPath ([bool]$ImpactFull)
    $impact | ConvertTo-Json -Depth 5
    if ($ImpactGitHubOutput) {
        if (-not $env:GITHUB_OUTPUT) { throw 'GITHUB_OUTPUT is not available.' }
        # An empty matrix is invalid even when the job is skipped. Keep one placeholder.
        $matrix = if ($impact.suites.Count) { @($impact.suites) } else { @('ci-core') }
        "suites=$($matrix | ConvertTo-Json -Compress -AsArray)" >> $env:GITHUB_OUTPUT
        $filter = if ($impact.full) { '' } else { $impact.modules -join ',' }
        "modules=$filter" >> $env:GITHUB_OUTPUT
        "run_tests=$([bool]$impact.suites.Count)".ToLowerInvariant() >> $env:GITHUB_OUTPUT
    }
}
