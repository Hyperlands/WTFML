#Requires -Version 7.0
<#
.SYNOPSIS
    从一份构建产物里**另存**一份可以发布出去的 exe：去掉符号（体积小约四分之一），
    原构建目录一个字节都不动。

.DESCRIPTION
    `measure-release-size.ps1` 只回答"去掉符号能小多少"，它**不改任何东西**。
    这个脚本是那一步的落地版：真造一份精简副本，并把它该带的证据一起记下来。

    做的事（按顺序，任何一步不对就整个失败，不留半份产物）：

    1. 核对工具链：构建目录用的 g++ 必须是正式包那套 MinGW 13.1.0，exe 里的 Qt 构建串必须
       含 `static release build; by GCC 13.1.0`，所用静态 Qt 的 `qtcore-config.h` 必须是关掉
       时区名称表的那份（`QT_FEATURE_timezone -1`）；不符就停下，输出目录都不创建；
    2. 读原 exe 的 SHA-256 与导入 DLL 清单；
    3. 复制一份到输出目录，只对**副本**跑 `strip.exe --strip-unneeded`；
    4. 再读一次副本的导入清单，必须和原件逐条相同（去掉的是符号，不是依赖）；
    5. 把原 exe 的调试信息单独留一份（`objcopy --only-keep-debug` → `<名字>.debug`），
       再给副本挂上 debuglink（`.gnu_debuglink` 只是指个名字，几十字节）。
       这一步在部分 binutils 上不支持 PE 目标 —— 不支持就**跳过并写明**，不算失败：
       排查用的原件本来也留在构建目录里。
    6. 复制内嵌拼音数据的许可声明，并写 `release-copy.json`：两份的字节数与 SHA-256、导入清单、原件路径。

    原 exe 的 SHA-256 最后会再读一次核对一次：它要是变了，说明有人同时在构建，
    这一份副本的来路就说不清，脚本报错退出。

.PARAMETER BuildDir
    构建目录（里面有 WTFMinecraftLauncher.exe）。默认 `build/static-release` —— 发布用的是
    静态 Qt 那份（docs/dev/BUILDING.md「要真·单文件就换静态 Qt」）。

.PARAMETER OutputDir
    输出目录。默认 `build/release-copy-<时间戳>`，**不会**覆盖已有的东西。
    要拿去发版就自己先看一眼这个目录。

.NOTES
    跑完还要**真的启动一次**这份精简副本再发布（`tools/perf-startup.ps1 -Exe <副本>`），
    导入清单相同不等于跑得起来。本脚本不启动任何程序。
#>
[CmdletBinding()]
param(
    [string]$BuildDir = 'build/static-release',
    [string]$OutputDir = ''
)
$ErrorActionPreference = 'Stop'
$repo = Split-Path $PSScriptRoot -Parent
$build = [IO.Path]::GetFullPath($BuildDir, $repo)
$exe = Join-Path $build 'WTFMinecraftLauncher.exe'
if (-not (Test-Path -LiteralPath $exe)) { throw "没有这个构建产物：$exe（先编 build/static-release）" }

$compilerLine = Select-String -LiteralPath (Join-Path $build 'CMakeCache.txt') `
    -Pattern '^CMAKE_CXX_COMPILER:[^=]+=(.+)$' | Select-Object -First 1
if (-not $compilerLine) { throw "这个构建目录里没有 CMakeCache.txt：$build" }
$bin = Split-Path $compilerLine.Matches[0].Groups[1].Value -Parent

# 正式包只用一套工具链（docs/dev/BUILDING.md「构建」）：期望的版本号只写在这一处。
$expectedGcc = '13.1.0'

# 外部工具一律带超时：strip/objcopy 碰到奇怪文件会卡在那儿，这一步不值得挂住整个发布。
function Invoke-Bounded([string]$Tool, [string[]]$Arguments) {
    $info = [Diagnostics.ProcessStartInfo]::new((Join-Path $bin $Tool))
    $info.UseShellExecute = $false; $info.CreateNoWindow = $true
    $info.RedirectStandardOutput = $true; $info.RedirectStandardError = $true
    foreach ($argument in $Arguments) { $info.ArgumentList.Add($argument) }
    $process = [Diagnostics.Process]::Start($info)
    $stdout = $process.StandardOutput.ReadToEndAsync(); $stderr = $process.StandardError.ReadToEndAsync()
    if (-not $process.WaitForExit(30000)) { $process.Kill($true); throw "$Tool 超过 30 秒没有结束。" }
    if ($process.ExitCode -ne 0) { throw "$Tool 失败：$($stderr.GetAwaiter().GetResult())" }
    return $stdout.GetAwaiter().GetResult()
}
function Get-Imports([string]$Path) {
    $dump = Invoke-Bounded 'objdump.exe' @('-p', $Path)
    return @([regex]::Matches($dump, 'DLL Name:\s*(\S+)') | ForEach-Object { $_.Groups[1].Value } | Sort-Object)
}
function Get-Hash([string]$Path) { (Get-FileHash -LiteralPath $Path -Algorithm SHA256).Hash }

# Qt 构建串是 ASCII，编在 QtCore 里。分块读、块间留一点重叠：上百 MB 的 exe 不必整份进内存。
function Get-QtBuildString([string]$Path) {
    $chunk = 4MB
    $overlap = 200
    $buffer = [byte[]]::new($chunk)
    $stream = [IO.File]::OpenRead($Path)
    try {
        $carry = ''
        while (($read = $stream.Read($buffer, 0, $chunk)) -gt 0) {
            $text = $carry + [Text.Encoding]::Latin1.GetString($buffer, 0, $read)
            $match = [regex]::Match($text, 'Qt \d+\.\d+\.\d+ \([^)]*build[^)]*\)')
            if ($match.Success) { return $match.Value }
            $carry = $text.Substring([Math]::Max(0, $text.Length - $overlap))
        }
    } finally { $stream.Dispose() }
    return ''
}

# 各版工具链不一致时更新补丁会从约 5 MB 变成 20 多 MB：工具链不对就停在这里，不创建输出目录。
$actualGcc = (Invoke-Bounded 'g++.exe' @('-dumpfullversion')).Trim()
if ($actualGcc -ne $expectedGcc) {
    throw "构建目录用的 g++ 是 $actualGcc，正式包要求 GCC $expectedGcc（$bin\g++.exe）；工具链约定见 docs/dev/BUILDING.md「构建」。"
}
$expectedQt = "static release build; by GCC $expectedGcc"
$qtBuild = Get-QtBuildString $exe
if ($qtBuild -notlike "*$expectedQt*") {
    $found = if ($qtBuild) { $qtBuild } else { 'exe 里没有找到 Qt 构建串' }
    throw "exe 里的 Qt 构建串不符：实际「$found」，期望含「$expectedQt」；工具链约定见 docs/dev/BUILDING.md「构建」。"
}

# 静态 Qt 得是关掉时区名称表的那份：旧那份多带 4 MB 的时区表，exe 与更新补丁都会变大。
$qtCoreLine = Select-String -LiteralPath (Join-Path $build 'CMakeCache.txt') `
    -Pattern '^Qt6Core_DIR:[^=]+=(.+)$' | Select-Object -First 1
if (-not $qtCoreLine) { throw "这个构建目录里没有 Qt6Core_DIR：$build" }
$qtCoreDir = $qtCoreLine.Matches[0].Groups[1].Value.Trim() -replace '/', '\'
$qtConfig = Join-Path (Split-Path (Split-Path (Split-Path $qtCoreDir -Parent) -Parent) -Parent) 'include\QtCore\qtcore-config.h'
if (-not (Test-Path -LiteralPath $qtConfig)) { throw "构建目录用的静态 Qt 里没有特性头：$qtConfig；用 D:/Qt/static-6.10.1-mingw13-slim/install 重编，见 docs/dev/BUILDING.md「构建」。" }
$timezone = Select-String -LiteralPath $qtConfig -Pattern '^#define QT_FEATURE_timezone (-?\d+)$' | Select-Object -First 1
if (-not $timezone -or $timezone.Matches[0].Groups[1].Value -ne '-1') {
    throw "构建目录用的静态 Qt 还带着时区名称表（$qtConfig 里 QT_FEATURE_timezone 不是 -1）：用 D:/Qt/static-6.10.1-mingw13-slim/install 那份重编，见 docs/dev/BUILDING.md「构建」。"
}

foreach ($tool in @('strip.exe', 'objdump.exe', 'objcopy.exe')) {
    if (-not (Test-Path -LiteralPath (Join-Path $bin $tool))) {
        throw "缺 GNU $tool（在 $bin）；原件没有被改动。"
    }
}

if ([string]::IsNullOrWhiteSpace($OutputDir)) {
    $OutputDir = Join-Path $repo ('build/release-copy-' + (Get-Date -Format 'yyyyMMdd-HHmmss-fff'))
}
$out = [IO.Path]::GetFullPath($OutputDir, $repo)
if (Test-Path -LiteralPath $out) { throw "输出目录已经存在，换个名字：$out" }
$null = New-Item -ItemType Directory -Path $out

$sourceHash = Get-Hash $exe
$sourceBytes = (Get-Item -LiteralPath $exe).Length
$imports = Get-Imports $exe

$slim = Join-Path $out 'WTFMinecraftLauncher.exe'
Copy-Item -LiteralPath $exe -Destination $slim
Copy-Item -LiteralPath (Join-Path $repo 'assets/pinyin/LICENSE') `
    -Destination (Join-Path $out 'Unicode-Pinyin-LICENSE.txt')
$null = Invoke-Bounded 'strip.exe' @('--strip-unneeded', $slim)
$slimImports = Get-Imports $slim
if (@(Compare-Object $imports $slimImports).Count -ne 0) {
    throw "去掉符号之后导入清单变了 —— 这不是精简，是有东西被删掉了。副本留在 $slim 供检查。"
}

# 调试信息单独留一份。PE 目标上不一定支持；不支持就记一句跳过，不影响精简副本。
$debugFile = Join-Path $out 'WTFMinecraftLauncher.debug'
$debugBytes = 0
$debugNote = ''
try {
    $null = Invoke-Bounded 'objcopy.exe' @('--only-keep-debug', $exe, $debugFile)
    $debugBytes = (Get-Item -LiteralPath $debugFile).Length
    $null = Invoke-Bounded 'objcopy.exe' @(
        ('--add-gnu-debuglink=' + $debugFile), $slim)
} catch {
    $debugNote = "这一版 binutils 不支持把 PE 的调试信息单独拆出来（$($_.Exception.Message)）；排查用原件见构建目录。"
    if (Test-Path -LiteralPath $debugFile) { Remove-Item -LiteralPath $debugFile -Force }
    $debugBytes = 0
}

$slimBytes = (Get-Item -LiteralPath $slim).Length
$sourceUnchanged = $sourceHash -eq (Get-Hash $exe)
@{
    source = $exe
    sourceBytes = $sourceBytes
    sourceSha256 = $sourceHash
    sourceUnchanged = $sourceUnchanged
    slim = $slim
    slimBytes = $slimBytes
    slimSha256 = (Get-Hash $slim)
    savedBytes = $sourceBytes - $slimBytes
    debugFile = if ($debugBytes -gt 0) { $debugFile } else { $null }
    debugBytes = $debugBytes
    debugNote = $debugNote
    imports = $imports
    importsUnchanged = $true
    note = '导入清单相同不等于跑得起来：发布之前用 tools/perf-startup.ps1 -Exe <副本> 真启动一次。'
} | ConvertTo-Json -Depth 6 | Set-Content -LiteralPath (Join-Path $out 'release-copy.json') -Encoding utf8
if (-not $sourceUnchanged) {
    throw '测量期间原件被改了（有人在构建？）—— 这份副本的来路说不清，别发。'
}
Write-Output (Join-Path $out 'release-copy.json')
