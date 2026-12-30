#Requires -Version 7.0
<#
.SYNOPSIS
    探测本机 Qt 安装根目录：两台开发机的布局不同，路径不能写死在预设里。

.DESCRIPTION
    CMakePresets.json 里只能写一种布局。开发机上见过两种（Qt 6.10.1 / MinGW 13.1 那一套）：

        D:/Qt/6.10.1/mingw_64      + D:/Qt/Tools/mingw1310_64       → Qt 根 = D:/Qt
        D:/Qt/Qt/6.10.1/mingw_64   + D:/Qt/Qt/Tools/mingw1310_64    → Qt 根 = D:/Qt/Qt

    所以根目录由脚本现探，规则只写在这一份里：

    1. 显式指定：`-Root` 参数，其次环境变量 `WTFML_QT_ROOT`。指定了但不完整**直接报错**，
       不悄悄退回自动探测 —— 用户指定了却被忽略比报错更难查。
    2. 否则按顺序试 `D:/Qt`、`D:/Qt/Qt`，选第一个「编译器与 Qt 前缀都在」的。

    用法（脚本里）：

        . (Join-Path $PSScriptRoot 'qt-layout.ps1')
        $qt = Get-WtfmlQtLayout                     # 自动探测
        $qt = Get-WtfmlQtLayout -Root 'D:/Qt/Qt'    # 显式
        $qt.Root / $qt.QtPrefix / $qt.QtBin / $qt.MinGwBin / $qt.Compiler / $qt.Lupdate
        Get-WtfmlQtConfigureArgs $qt                # cmake 的 -DCMAKE_CXX_COMPILER / -DCMAKE_PREFIX_PATH

    跨进程用 `$env:WTFML_QT_ROOT = 'D:/Qt/Qt'`（写进用户环境变量或当前会话都行）。
    NOTE: 别在调用方再写一份路径常量 —— 以前就是那样分叉的，两台机器各坏一次。
#>

# 版本与子目录只在这两行里；换 Qt 版本时改这里（和 CMakePresets.json 里那三套保持一致）。
# Linux 移植：Qt 探测只覆盖 Windows 这两套目录与 MinGW。
$script:WtfmlQtVersionDir = '6.10.1/mingw_64'
$script:WtfmlQtMinGwDir = 'Tools/mingw1310_64/bin'
# 已知的安装根，按顺序试。
$script:WtfmlQtKnownRoots = @('D:/Qt', 'D:/Qt/Qt')

function New-WtfmlQtLayout {
    <#
    .SYNOPSIS
        把「Qt 根」展开成各处的完整路径（不检查是否存在）。
    #>
    [CmdletBinding()]
    param([Parameter(Mandatory = $true)][string]$Root)

    $rootPath = [IO.Path]::GetFullPath($Root)
    $prefix = Join-Path $rootPath $script:WtfmlQtVersionDir
    $minGwBin = Join-Path $rootPath $script:WtfmlQtMinGwDir
    [pscustomobject]@{
        Root     = $rootPath
        QtPrefix = $prefix
        QtBin    = Join-Path $prefix 'bin'
        MinGwBin = $minGwBin
        Compiler = Join-Path $minGwBin 'g++.exe'
        Lupdate  = Join-Path $prefix 'bin/lupdate.exe'
        Lrelease = Join-Path $prefix 'bin/lrelease.exe'
        Addr2Line = Join-Path $minGwBin 'addr2line.exe'
        Plugins  = Join-Path $prefix 'plugins'
    }
}

function Test-WtfmlQtLayout {
    <#
    .SYNOPSIS
        这份布局齐不齐：编译器和 Qt 的 CMake 包都在才算。
    #>
    [CmdletBinding()]
    param([Parameter(Mandatory = $true)]$Layout)

    if (-not (Test-Path -LiteralPath $Layout.Compiler)) { return $false }
    return Test-Path -LiteralPath (Join-Path $Layout.QtPrefix 'lib/cmake/Qt6/Qt6Config.cmake')
}

function Get-WtfmlQtLayout {
    <#
    .SYNOPSIS
        按 `-Root` > `WTFML_QT_ROOT` > 已知布局的顺序找出这一台机器的 Qt 安装根。
    .OUTPUTS
        New-WtfmlQtLayout 那一份对象。找不到时抛异常（带怎么改的说明）。
    #>
    [CmdletBinding()]
    param([string]$Root = '')

    $explicit = if (-not [string]::IsNullOrWhiteSpace($Root)) { $Root }
                elseif (-not [string]::IsNullOrWhiteSpace($env:WTFML_QT_ROOT)) { $env:WTFML_QT_ROOT }
                else { '' }
    if ($explicit) {
        $layout = New-WtfmlQtLayout $explicit
        if (-not (Test-WtfmlQtLayout $layout)) {
            throw ("Qt 安装根不完整：{0}`n  需要 {1} 与 {2}（含 Qt6Config.cmake）。`n  改掉 WTFML_QT_ROOT，或者去掉它让脚本自动探测。" -f
                $layout.Root, $layout.Compiler, $layout.QtPrefix)
        }
        return $layout
    }

    foreach ($candidate in $script:WtfmlQtKnownRoots) {
        $layout = New-WtfmlQtLayout $candidate
        if (Test-WtfmlQtLayout $layout) { return $layout }
    }

    throw ("找不到 Qt 安装：试过 {0}，里面都没有 Tools/mingw1310_64/bin/g++.exe 与 {1}。`n  用环境变量 WTFML_QT_ROOT 指到 Qt 的安装根（例如 `$env:WTFML_QT_ROOT = 'D:/Qt/Qt'）。" -f
        ($script:WtfmlQtKnownRoots -join ' / '), $script:WtfmlQtVersionDir)
}

function Get-WtfmlQtConfigureArgs {
    <#
    .SYNOPSIS
        cmake 命令行上要显式传的那两个 -D（命令行优先于 preset 里的 cacheVariables）。
    #>
    [CmdletBinding()]
    param([Parameter(Mandatory = $true)]$Layout)

    return @("-DCMAKE_CXX_COMPILER=$($Layout.Compiler)", "-DCMAKE_PREFIX_PATH=$($Layout.QtPrefix)")
}
