# Linux 移植：网络诊断工具的打包构建前置依赖 Windows Qt 和 MinGW。
param([string]$BuildDirectory = '')
$ErrorActionPreference = 'Stop'
# Qt / MinGW 路径按本机布局现探（两台开发机分别是 D:/Qt 与 D:/Qt/Qt，见 tools/qt-layout.ps1）。
. (Join-Path $PSScriptRoot '../qt-layout.ps1')
$qt = Get-WtfmlQtLayout
$taskRepo = (Resolve-Path (Join-Path $PSScriptRoot '../..')).Path
if (!$BuildDirectory) { $BuildDirectory = Join-Path $taskRepo 'build/network-diag' }
$taskBuild = [IO.Path]::GetFullPath($BuildDirectory)
New-Item -ItemType Directory -Path $taskBuild -Force | Out-Null
$env:PATH = (@($qt.MinGwBin, $qt.QtBin, $env:PATH) -join ';')
function Invoke-BoundedCMake([string[]]$Arguments, [string]$Phase, [int]$Limit) {
    $taskOut = Join-Path $taskBuild ($Phase + '.log')
    $taskErr = Join-Path $taskBuild ($Phase + '-errors.log')
    $taskRun = Start-Process -FilePath (Get-Command cmake).Source -ArgumentList $Arguments -WindowStyle Hidden -PassThru -RedirectStandardOutput $taskOut -RedirectStandardError $taskErr
    if (!$taskRun.WaitForExit($Limit * 1000)) {
        taskkill /PID $taskRun.Id /T /F | Out-Null
        throw "$Phase exceeded $Limit seconds; stopped its process tree."
    }
    $taskRun.Refresh()
    Get-Content -LiteralPath $taskOut -Tail 12
    Get-Content -LiteralPath $taskErr -Tail 24
    if ($taskRun.ExitCode -ne 0) { throw "$Phase failed ($($taskRun.ExitCode))." }
}
Invoke-BoundedCMake @('-S', ('"' + $taskRepo + '"'), '-B', ('"' + $taskBuild + '"'), '-G', '"MinGW Makefiles"', '-DCMAKE_BUILD_TYPE=Release', "-DCMAKE_CXX_COMPILER=$($qt.Compiler)", "-DCMAKE_PREFIX_PATH=$($qt.QtPrefix)", '-DWTFML_BUILD_TESTS=ON', '-DWTFML_BUILD_NETWORK_DIAG=ON') 'configure' 180
Invoke-BoundedCMake @('--build', ('"' + $taskBuild + '"'), '--target', 'WTFMLNetworkDiag', '-j', '4') 'build' 600
