#Requires -Version 7.0
<#
.SYNOPSIS
    守卫：src/ 与 ui/ 里含中文、却没包进 tr() / translate() / QT_TR_NOOP 之类里的字符串字面量，
    不许比基线多。

.DESCRIPTION
    源语言是中文，所以界面上的每一句中文都得**能被翻译**才会出现在英文界面里。第 2 期之前
    这类字面量还有几千处（见 tools/i18n-baseline.txt），一次清零不现实；这一层守的是
    "新代码不许再加"：逐文件比计数，只要有一个文件比基线多就失败。

    判据（逐条都是"这处文面上的中文能不能被 lupdate 收走"）：
      1. 只看 .cpp / .hpp / .h；
      2. 字符串字面量里含中日韩汉字或全角标点才算；
      3. 字面量外面最近一层还没闭合的 '(' 属于包装调用就不算：tr / translate / QT_TR_NOOP /
         QT_TRANSLATE_NOOP / QT_TRANSLATE_NOOP3 / QT_TRANSLATE_NOOP_UTF8 /
         QT_TR_NOOP_UTF8（`QCoreApplication::translate("ctx", "中文")` 的两个实参都算）；
         外层括号是谁不影响这个判断，所以 `tr("…").arg(QStringLiteral("没包"))` 里的
         「没包」照计；
      4. 注释里的不算；`#include` 后面那个文件名不算；字符字面量 `'('`、普通字符串里的括号、
         原始字符串 R"(…)" 里的括号都不算括号；
      5. 行尾写 `// i18n-ignore` 的那一行整行不算 —— 这是"这处不翻"的唯一标记，
         用途：日志、内部提示词、语言名本身。文档见 docs/dev/I18N.md。

    括号状态跨行维护：从文件开头扫下来，遇到 '(' 就把前面的函数名压栈，')' 弹栈。所以长文案
    按列宽拆成相邻字面量写（`tr("前半"` 换行 `"后半")`）不会被误判成没包。预处理行（#if /
    #define 等）用一份临时栈，指令结束就丢，不平衡的括号不会带偏后面；for 头之外的 `;`
    与行首 `}` 把栈清空兜底。
    认不出的写法（宏拼串、括号不配对）按"没包"算，宁可多报。

.PARAMETER RepoRoot
    仓库根目录。默认是脚本所在目录的上一级。

.PARAMETER UpdateBaseline
    把当前计数写回 tools/i18n-baseline.txt（第 2 期降基线时用），不判失败。

.PARAMETER SelfTest
    在临时目录里造样本，验证上面那几条判据本身（不查真实仓库）。
#>
[CmdletBinding()]
param(
    [string]$RepoRoot = '',
    [switch]$UpdateBaseline,
    [switch]$SelfTest
)

$ErrorActionPreference = 'Stop'
$Marker = 'i18n-ignore'
$Wrappers = 'tr', 'translate', 'QT_TR_NOOP', 'QT_TRANSLATE_NOOP', 'QT_TRANSLATE_NOOP3',
    'QT_TRANSLATE_NOOP_UTF8', 'QT_TR_NOOP_UTF8'
# 汉字（基本区 + 扩展 A + 兼容区）与全角标点：这两类都是"得翻"的字。
$CjkPattern = '[\u3040-\u30ff\u3400-\u4dbf\u4e00-\u9fff\uf900-\ufaff\u3000-\u303f\uff00-\uffef]'

# 逐行扫一个文件，返回"含中文且没包起来"的字面量条数。
function Measure-File([string]$Path) {
    $count = 0
    $stack = [Collections.Generic.List[string]]::new()   # 未闭合的 '(' 各自属于哪个函数
    $ppStack = $null        # 预处理指令自己的栈，指令结束就丢
    $inBlock = $false       # 跨行 /* */
    $rawEnd = $null         # 跨行原始字符串的收尾标记（如 ')x"'）
    $rawText = $null        # 原始字符串已扫过的内容，收尾时判中文
    $specials = [char[]]@('"', "'", '(', ')', '}', ';', '/')
    foreach ($line in [IO.File]::ReadAllLines($Path)) {
        $trim = $line.TrimStart()
        if ($trim -match '^#\s*include') { $ppStack = $null; continue }
        if ($trim.StartsWith('#')) { $ppStack = [Collections.Generic.List[string]]::new() }
        $names = $stack
        if ($null -ne $ppStack) { $names = $ppStack }   # 预处理行用自己的栈
        $lineIgnored = $line.Contains($Marker)
        $i = 0
        while ($i -lt $line.Length) {
            if ($null -ne $rawEnd) {
                # 原始字符串：内容整段跳过，括号与引号都不算语法，但中文照样要计
                $j = $line.IndexOf($rawEnd, $i, [StringComparison]::Ordinal)
                if ($j -lt 0) { [void]$rawText.Append($line.Substring($i)); break }
                [void]$rawText.Append($line.Substring($i, $j - $i))
                if (-not $lineIgnored -and $rawText.ToString() -match $CjkPattern) {
                    if ($names.Count -eq 0 -or $Wrappers -notcontains $names[$names.Count - 1]) { $count++ }
                }
                $rawText = $null
                $i = $j + $rawEnd.Length
                $rawEnd = $null
                continue
            }
            if ($inBlock) {
                $j = $line.IndexOf('*/', $i, [StringComparison]::Ordinal)
                if ($j -lt 0) { break }
                $i = $j + 2
                $inBlock = $false
                continue
            }
            $i = $line.IndexOfAny($specials, $i)
            if ($i -lt 0) { break }
            $c = $line[$i]
            if ($c -eq '/') {
                if ($i + 1 -ge $line.Length) { break }
                if ($line[$i + 1] -eq '/') { break }
                if ($line[$i + 1] -eq '*') {
                    $j = $line.IndexOf('*/', $i + 2, [StringComparison]::Ordinal)
                    if ($j -lt 0) { $inBlock = $true; break }
                    $i = $j + 2
                    continue
                }
                $i++
                continue
            }
            if ($c -eq '"') {
                # 原始字符串 R"(…)"：里面的括号和引号都不是语法
                if ($i -gt 0 -and $line[$i - 1] -eq 'R') {
                    $m = [regex]::Match($line.Substring($i), '^"([^()\\]{0,16})\(')
                    if ($m.Success) {
                        $rawEnd = ')' + $m.Groups[1].Value + '"'
                        $rawText = [Text.StringBuilder]::new()
                        $i += $m.Length
                        continue
                    }
                }
                $j = $i + 1
                while ($j -lt $line.Length -and $line[$j] -ne '"') {
                    if ($line[$j] -eq '\') { $j++ }
                    $j++
                }
                if ($j -gt $line.Length) { $j = $line.Length }
                $text = $line.Substring($i + 1, $j - $i - 1)
                if (-not $lineIgnored -and $text -match $CjkPattern) {
                    if ($names.Count -eq 0 -or $Wrappers -notcontains $names[$names.Count - 1]) { $count++ }
                }
                $i = $j + 1
                continue
            }
            if ($c -eq "'") {
                # 数字分隔符 1'000 不是字符字面量
                if ($i -gt 0 -and $line[$i - 1] -match '\w') { $i++; continue }
                $j = $i + 1
                while ($j -lt $line.Length -and $line[$j] -ne "'") {
                    if ($line[$j] -eq '\') { $j++ }
                    $j++
                }
                if ($j -gt $line.Length) { $j = $line.Length }
                $i = $j + 1
                continue
            }
            if ($c -eq '(') {
                $j = $i - 1
                while ($j -ge 0 -and [char]::IsWhiteSpace($line[$j])) { $j-- }
                $k = $j
                while ($k -ge 0 -and $line[$k] -match '\w') { $k-- }
                $name = ''
                if ($j -gt $k) { $name = $line.Substring($k + 1, $j - $k) }
                $names.Add($name)
                $i++
                continue
            }
            if ($c -eq ')') {
                if ($names.Count -gt 0) { $names.RemoveAt($names.Count - 1) }
                $i++
                continue
            }
            if ($c -eq ';') {
                # for 头里的分号不是语句结束
                if ($names.Count -gt 0 -and $names[$names.Count - 1] -ne 'for') { $names.Clear() }
                $i++
                continue
            }
            # '}'：行首右括号处栈还非空，说明括号没配上，清空兜底（宁可多报）
            if ($names.Count -gt 0 -and -not $line.Substring(0, $i).Trim()) { $names.Clear() }
            $i++
        }
        if ($null -ne $ppStack -and -not $line.TrimEnd().EndsWith('\')) { $ppStack = $null }
    }
    return $count
}

function Get-Counts([string]$Root) {
    # 先限定源码目录，避免递归进入构建产物、测试隔离目录和其他工作树。
    $files = foreach ($dir in 'src', 'ui') {
        $scanRoot = Join-Path $Root $dir
        if (-not (Test-Path -LiteralPath $scanRoot)) { continue }
        Get-ChildItem -LiteralPath $scanRoot -Recurse -File -Include '*.cpp', '*.hpp', '*.h' |
            Where-Object { [IO.Path]::GetRelativePath($Root, $_.FullName) -notmatch '[\\/](build|_tmp|_archive)[\\/]' }
    }
    $map = @{}
    foreach ($file in $files) {
        $text = [IO.File]::ReadAllText($file.FullName)
        if ($text -notmatch $CjkPattern) { continue }
        $n = Measure-File $file.FullName
        if ($n -gt 0) {
            $rel = [IO.Path]::GetRelativePath($Root, $file.FullName).Replace([char]92, [char]47)
            $map[$rel] = $n
        }
    }
    return $map
}

# 英文译文里不许出现的写法。只查 assets/i18n/wtfml_en.ts 里已翻译（非 unfinished / obsolete /
# vanished）的条目，numerus 的每个 <numerusform> 都查。感叹号不在此列：游戏官方名 Fabulous!、
# HYPERSPEED!!! 是对的。
$EnRules = [ordered]@{
    '中文或全角标点'        = '[\u4e00-\u9fff，。：；（）「」【】！？、]'
    'Unable to / Failed to' = '\b(unable|failed) to\b'
    'please'                = '\bplease\b'
    'successfully'          = '\bsuccessfully\b'
    'log in / logged in'    = '(?<![./\w])log ?in\b|\blogged in\b'
    'mod(s) 式单复数'        = '\(s\)'
    # 只拦大写开头的 Example：拦的是「例如」被译成占位词；小写 for example、example.com 是对的。
    'Example / Examples'    = '(?-i)\bExamples?\b'
    'canceled 拼错'          = '\bcancell(ed|ing)\b'
    '三个半角句点'           = '\.\.\.'
    'Mandatory dependencies' = '\bmandatory dependenc(y|ies)\b'
}

function Get-EnViolations([string]$Path) {
    $bad = [Collections.Generic.List[string]]::new()
    [xml]$doc = Get-Content -LiteralPath $Path -Raw
    foreach ($ctx in $doc.TS.context) {
        $ctxName = [string]$ctx.name
        foreach ($msg in $ctx.message) {
            $tr = $msg.translation
            if ($null -eq $tr) { continue }
            $type = [string]$tr.type
            if ($type -eq 'unfinished' -or $type -eq 'obsolete' -or $type -eq 'vanished') { continue }
            $texts = if ($null -ne $tr.numerusform) { @($tr.numerusform | ForEach-Object { [string]$_ }) }
                     else { @([string]$tr) }
            $src = ([string]$msg.source) -replace '\s+', ' '
            foreach ($text in $texts) {
                if ([string]::IsNullOrWhiteSpace($text)) { continue }
                $hits = [Collections.Generic.List[string]]::new()
                foreach ($name in $EnRules.Keys) {
                    if ([regex]::IsMatch($text, $EnRules[$name], 'IgnoreCase')) { $hits.Add($name) }
                }
                if ($hits.Count -gt 0) {
                    $bad.Add(('{0}｜{1}｜{2}｜{3}' -f $ctxName, $src, ($text -replace '\s+', ' '), ($hits -join '、')))
                }
            }
        }
    }
    return $bad
}

# 自定义 tr() 函数的允许名单：这几个文件里自定义的 tr() 上下文与 lupdate 记的类名一致，
# 句子照样进 .ts、照样能翻。别处新写 `QString tr(const char*)` 会让句子落到别的上下文里
# （`AgentAutoSafe::Authorizer` 那种），英文界面显示中文，所以这里直接拦。
$TrAllowList = @('AgentLogIndex', 'AgentMixinOwnership', 'AgentModCompat', 'AgentToolDetailText',
    'AgentModPlatform', 'AgentUpgradePreflight', 'LaunchWrapper', 'ModDeclarations')

# 把注释内容抹成空格（换行保留）：只在代码上匹配，注释里写的示例不算。
function Get-CodeWithoutComments([string]$Text) {
    $chars = $Text.ToCharArray()
    $n = $chars.Length
    $i = 0
    while ($i -lt $n) {
        $c = $chars[$i]
        if ($c -eq '/' -and $i + 1 -lt $n) {
            if ($chars[$i + 1] -eq '/') {
                while ($i -lt $n -and $chars[$i] -ne "`n") { $chars[$i] = ' '; $i++ }
                continue
            }
            if ($chars[$i + 1] -eq '*') {
                $chars[$i] = ' '; $chars[$i + 1] = ' '; $i += 2
                while ($i -lt $n -and -not ($chars[$i] -eq '*' -and $i + 1 -lt $n -and $chars[$i + 1] -eq '/')) {
                    if ($chars[$i] -ne "`n") { $chars[$i] = ' ' }
                    $i++
                }
                if ($i -lt $n) {
                    $chars[$i] = ' '
                    if ($i + 1 -lt $n) { $chars[$i + 1] = ' ' }
                    $i += 2
                }
                continue
            }
        }
        if ($c -eq '"') {
            # 原始字符串 R"delim(… )delim"
            if ($i -gt 0 -and $chars[$i - 1] -eq 'R') {
                $open = $Text.IndexOf('(', $i)
                if ($open -gt 0 -and ($open - $i) -le 17) {
                    $delim = $Text.Substring($i + 1, $open - $i - 1)
                    $end = $Text.IndexOf(')' + $delim + '"', $open)
                    if ($end -gt 0) { $i = $end + $delim.Length + 2; continue }
                }
            }
            $i++
            while ($i -lt $n -and $chars[$i] -ne '"') {
                if ($chars[$i] -eq '\' -and $i + 1 -lt $n) { $i += 2; continue }
                $i++
            }
            if ($i -lt $n) { $i++ }
            continue
        }
        if ($c -eq "'") {
            if ($i -gt 0 -and ($chars[$i - 1] -match '\w')) { $i++; continue }  # 1'000
            $i++
            while ($i -lt $n -and $chars[$i] -ne "'") {
                if ($chars[$i] -eq '\' -and $i + 1 -lt $n) { $i += 2; continue }
                $i++
            }
            if ($i -lt $n) { $i++ }
            continue
        }
        $i++
    }
    return -join $chars
}

# translate() 的第一个实参必须是上下文，不能是中文句子；中文句子写第二个实参。
# 命中就是"把句子交给自定义函数再翻译"那种写法留下的，lupdate 收不走。
function Get-TranslateArgHits([string]$Root) {
    $hits = [Collections.Generic.List[string]]::new()
    foreach ($dir in @('src', 'ui')) {
        $scanRoot = Join-Path $Root $dir
        if (-not (Test-Path -LiteralPath $scanRoot)) { continue }
        $files = Get-ChildItem -LiteralPath $scanRoot -Recurse -File -Include '*.cpp', '*.hpp', '*.h' |
            Where-Object { [IO.Path]::GetRelativePath($Root, $_.FullName) -notmatch '[\\/](build|_tmp|_archive)[\\/]' }
        foreach ($file in $files) {
            $text = [IO.File]::ReadAllText($file.FullName)
            if ($text -notmatch $CjkPattern) { continue }
            $code = Get-CodeWithoutComments $text
            $lines = $code -split "`r?`n"
            foreach ($m in [regex]::Matches($code, '(?s)\btranslate\s*\(\s*"((?:[^"\\]|\\.)*)"')) {
                if ($m.Groups[1].Value -notmatch $CjkPattern) { continue }
                $lineNo = ($code.Substring(0, $m.Index) -split "`n").Count
                $lineText = $lines[[Math]::Min($lineNo - 1, $lines.Count - 1)]
                if ($lineText -and $lineText.Contains($Marker)) { continue }
                $rel = [IO.Path]::GetRelativePath($Root, $file.FullName).Replace([char]92, [char]47)
                $hits.Add(('{0}:{1}: {2}' -f $rel, $lineNo, ($m.Value -replace '\s+', ' ')))
            }
        }
    }
    return $hits
}

function Get-CustomTrHits([string]$Root, [string[]]$Allow) {
    $hits = [Collections.Generic.List[string]]::new()
    foreach ($dir in @('src', 'ui')) {
        $scanRoot = Join-Path $Root $dir
        if (-not (Test-Path -LiteralPath $scanRoot)) { continue }
        $files = Get-ChildItem -LiteralPath $scanRoot -Recurse -File -Include '*.cpp', '*.hpp', '*.h' |
            Where-Object { [IO.Path]::GetRelativePath($Root, $_.FullName) -notmatch '[\\/](build|_tmp|_archive)[\\/]' }
        foreach ($file in $files) {
            $text = [IO.File]::ReadAllText($file.FullName)
            if ($text -notmatch 'QString\s+tr\s*\(\s*const\s+char') { continue }
            if ($file.Extension -eq '.cpp' -and $Allow -contains $file.BaseName) { continue }
            foreach ($m in [regex]::Matches($text, '(?m)\bQString\s+tr\s*\(\s*const\s+char\b')) {
                $lineNo = ($text.Substring(0, $m.Index) -split "`n").Count
                $rel = [IO.Path]::GetRelativePath($Root, $file.FullName).Replace([char]92, [char]47)
                $hits.Add(('{0}:{1}: 自定义 tr() 函数' -f $rel, $lineNo))
            }
        }
    }
    return $hits
}

if ($SelfTest) {
    $tmp = Join-Path ([IO.Path]::GetTempPath()) ('i18n-selftest-' + [guid]::NewGuid().ToString('N'))
    New-Item -ItemType Directory -Path (Join-Path $tmp 'src') -Force | Out-Null
    $sample = Join-Path $tmp 'src/sample.cpp'
    @'
// 注释里的中文不算
/* 块注释
   里的中文也不算 */
#include "中文头文件.hpp"
#define BROKEN( tr("宏里（没闭合"
void f() {
    tr("要翻");
    QCoreApplication::translate("Ctx", "也要翻");
    QT_TR_NOOP("照样翻");
    QT_TRANSLATE_NOOP("Ctx", "两个实参都算");
    auto a = QStringLiteral("没包");          // 计 1
    auto b = QStringLiteral("不翻这处");      // i18n-ignore
    auto c = tr("包了 %1").arg(QStringLiteral("还是没包"));  // 「还是没包」计 1
    tr("前半句"
       "后半句");
    QCoreApplication::translate("Ctx",
                               "第二个实参");
    auto d = QStringLiteral("上一行"
                            "下一行");        // 两段都计 2
    auto e = tr("括号在串里（%1）(") + "裸串";   // 「裸串」计 1
    auto g = ('(' == '(') ? "字符括号后" : "x";  // 「字符括号后」计 1
    // ( 注释里的左括号不算
    auto h = "注释括号后";                        // 计 1
    auto k = QStringLiteral("续行第一"
                            "续行被忽略");  // i18n-ignore → 只计上一行那段 1
    auto i = tr("跨行 %1"
                "跨行后半").arg(QStringLiteral("裸串二"));  // 计 1
    auto r = QStringLiteral(R"(原始串里的（括号)(不算括号）");  // 计 1：R"(…) 整段是一个字面量
    name.remove(QRegularExpression(QStringLiteral(R"([\\/:*?"<>|])")));  // 计 0：原始串里的引号不能把后面扫歪
}
#define MSG tr("宏里 %1" \
               "续行")
void g() {
    auto m = "宏后裸串";   // 计 1：宏里那个没闭合的 tr( 不该带偏这里
}
'@ | Set-Content -LiteralPath $sample -Encoding utf8
    $got = (Get-Counts $tmp)['src/sample.cpp']
    # 英文门禁样例：10 条该命中 + numerus 里 2 个 form；unfinished 那条不查。
    $enSample = Join-Path $tmp 'en.ts'
    @'
<?xml version="1.0" encoding="utf-8"?>
<!DOCTYPE TS>
<TS version="2.1" language="en_US">
<context>
    <name>SelfTest</name>
    <message><source>g1</source><translation>Couldn't open the instance folder.</translation></message>
    <message><source>g2</source><translation>Checked logs/latest.log in the instance folder.</translation></message>
    <message><source>g3</source><translation>Cancellation is supported.</translation></message>
    <message><source>g4</source><translation>Fabulous!</translation></message>
    <message><source>g5</source><translation>Update check canceled</translation></message>
    <message><source>g6</source><translation>Required dependencies are missing</translation></message>
    <message><source>b1</source><translation>Unable to open</translation></message>
    <message><source>b2</source><translation>Please wait</translation></message>
    <message><source>b3</source><translation>Logged in</translation></message>
    <message><source>b4</source><translation>%1 item(s) selected</translation></message>
    <message><source>b5</source><translation>Examples: %1</translation></message>
    <message><source>b6</source><translation>Refresh cancelled</translation></message>
    <message><source>b7</source><translation>Loading...</translation></message>
    <message><source>b8</source><translation>打开</translation></message>
    <message><source>b9</source><translation>Failed to save</translation></message>
    <message><source>b10</source><translation>Saved successfully</translation></message>
    <message><source>b11</source><translation>Mandatory dependencies are missing</translation></message>
    <message><source>skip</source><translation type="unfinished">Unable to open</translation></message>
    <message numerus="yes"><source>n1</source><translation><numerusform>Log in to continue</numerusform><numerusform>Logged in</numerusform></translation></message>
</context>
</TS>
'@ | Set-Content -LiteralPath $enSample -Encoding utf8
    $enBad = Get-EnViolations $enSample
    $argSample = Join-Path $tmp 'src/badtranslate.cpp'
    @'
void f() {
    QCoreApplication::translate("Ctx", "正常");
    QCoreApplication::translate("中文当成了第一个实参");
    QCoreApplication::translate(
        "跨行的中文第一个实参");
    // 注释里的示例：translate("注释里的中文不算")   ← 这个不算
}
'@ | Set-Content -LiteralPath $argSample -Encoding utf8
    $argHits = @(Get-TranslateArgHits $tmp)
    $customSample = Join-Path $tmp 'src/newhelper.cpp'
    @'
QString tr(const char *text) { return QString::fromLatin1(text); }
'@ | Set-Content -LiteralPath $customSample -Encoding utf8
    $allowedSample = Join-Path $tmp 'src/AgentModCompat.cpp'
    @'
QString tr(const char *text) { return QCoreApplication::translate("AgentModCompat", text); }
'@ | Set-Content -LiteralPath $allowedSample -Encoding utf8
    $customHits = @(Get-CustomTrHits $tmp $TrAllowList)
    Remove-Item -LiteralPath $tmp -Recurse -Force -ErrorAction SilentlyContinue
    if ($got -ne 11) { Write-Host "FAIL 自测：期望 11 处未包，实际 $got"; exit 1 }
    if ($argHits.Count -ne 2) {
        Write-Host "FAIL 自测：translate() 首参含中文期望命中 2 条，实际 $($argHits.Count)"
        $argHits | ForEach-Object { Write-Host "  $_" }
        exit 1
    }
    if ($customHits.Count -ne 1 -or $customHits[0] -notlike 'src/newhelper.cpp*') {
        Write-Host "FAIL 自测：自定义 tr() 期望只命中 src/newhelper.cpp，实际 $($customHits -join '；')"
        exit 1
    }
    if ($enBad.Count -ne 13) {
        Write-Host "FAIL 自测：英文门禁期望命中 13 条，实际 $($enBad.Count)"
        $enBad | ForEach-Object { Write-Host "  $_" }
        exit 1
    }
    foreach ($ok in "Couldn't open", 'latest.log in', 'Cancellation is', 'Fabulous!', 'Update check canceled', 'Required dependencies') {
        if ($enBad | Where-Object { $_ -like "*$ok*" }) { Write-Host "FAIL 自测：不该命中的「$ok」被命中"; exit 1 }
    }
    if ($enBad | Where-Object { $_ -like "*skip*" }) { Write-Host 'FAIL 自测：unfinished 的条目不该查'; exit 1 }
    Write-Host 'PASS 自测：注释 / include / 包装调用 / 不翻标记都不计；跨行字面量、字符与原始字符串、预处理行不平衡括号都不误判；裸字面量计 11'
    Write-Host 'PASS 自测：英文门禁命中 Unable to、please、logged in、log in、mod(s)、Examples、cancelled、...、中文、successfully、Mandatory dependencies 共 13 条；路径里的 latest.log in、cancellation、美式 canceled、Required dependencies、Fabulous! 与 unfinished 条目不算命中'
    Write-Host 'PASS 自测：translate() 首参含中文（含跨行）命中 2 条；自定义 tr() 只命中不在允许名单里的 src/newhelper.cpp，允许名单里的 src/AgentModCompat.cpp 不报'
    exit 0
}

if (-not $RepoRoot) { $RepoRoot = Split-Path $PSScriptRoot -Parent }
$RepoRoot = [IO.Path]::GetFullPath($RepoRoot)
$baselinePath = Join-Path $PSScriptRoot 'i18n-baseline.txt'
$now = Get-Counts $RepoRoot

if ($UpdateBaseline) {
    $lines = $now.Keys | Sort-Object | ForEach-Object { "$_`t$($now[$_])" }
    [IO.File]::WriteAllLines($baselinePath, $lines)
    $sum = ($now.Values | Measure-Object -Sum).Sum
    Write-Host ("基线已写回：{0} 个文件、{1} 处未包中文" -f $now.Count, $sum)
    exit 0
}

$enPath = Join-Path $RepoRoot 'assets/i18n/wtfml_en.ts'
if (Test-Path -LiteralPath $enPath) {
    $enBad = Get-EnViolations $enPath
    if ($enBad.Count -gt 0) {
        Write-Host "英文译文命中禁用写法 $($enBad.Count) 条（规则见 docs/dev/UI_COPY.md 第 3 节「英文写法」）："
        $enBad | Sort-Object | ForEach-Object { Write-Host "  $_" }
        Write-Host '每行格式：context｜源文｜译文｜命中的规则'
        exit 1
    }
    Write-Host 'PASS 英文译文没有禁用写法'
} else {
    Write-Host "跳过英文校验：$enPath 不存在"
}

$baseline = @{}
if (Test-Path -LiteralPath $baselinePath) {
    foreach ($line in [IO.File]::ReadAllLines($baselinePath)) {
        if (-not $line.Trim()) { continue }
        $parts = $line -split "`t"
        if ($parts.Count -eq 2) { $baseline[$parts[0]] = [int]$parts[1] }
    }
}

$bad = [Collections.Generic.List[string]]::new()
foreach ($file in $now.Keys) {
    $allowed = if ($baseline.ContainsKey($file)) { $baseline[$file] } else { 0 }
    if ($now[$file] -gt $allowed) {
        $bad.Add("$file  未包中文 $($now[$file]) 处（基线 $allowed）")
    }
}
$total = ($now.Values | Measure-Object -Sum).Sum
$baseTotal = ($baseline.Values | Measure-Object -Sum).Sum
Write-Host ("未包中文：{0} 个文件、{1} 处（基线 {2} 处）" -f $now.Count, $total, $baseTotal)
if ($bad.Count -gt 0) {
    Write-Host '比基线多（新代码里的中文要包 tr()，或行尾标 // i18n-ignore）：'
    $bad | Sort-Object | ForEach-Object { Write-Host "  $_" }
    exit 1
}

# lupdate 不认 `someObject->tr("…")`：字符串既不会进 .ts，英文界面也不会翻。
# 统一要求所属类的静态 `Class::tr(`。
$pointerTr = Get-ChildItem -Path (Join-Path $RepoRoot 'src'), (Join-Path $RepoRoot 'ui') -Recurse -File |
    Where-Object { $_.Extension -in '.cpp', '.hpp', '.h' } |
    Select-String -Pattern '->tr\s*\(' -ErrorAction SilentlyContinue
if ($pointerTr) {
    Write-Host 'FAIL 发现指针形式 tr()：'
    $pointerTr | ForEach-Object { Write-Host ("  {0}:{1}: {2}" -f $_.Path, $_.LineNumber, $_.Line.Trim()) }
    exit 1
}
Write-Host 'PASS 没有指针形式的 tr() 调用'

# 自定义 tr() 函数会让句子按类名记上下文，和运行时查的上下文对不上时英文界面显示中文。
$customTr = @(Get-CustomTrHits $RepoRoot $TrAllowList)
if ($customTr.Count -gt 0) {
    Write-Host 'FAIL 出现不在允许名单里的自定义 tr() 函数（改用 QCoreApplication::translate("上下文", "中文")）：'
    $customTr | ForEach-Object { Write-Host "  $_" }
    exit 1
}
Write-Host 'PASS 自定义 tr() 只在允许的 8 个文件里'

# 把中文句子当成 translate() 的第一个实参：句子交给自己写的函数再翻，lupdate 收不走。
$argHits = @(Get-TranslateArgHits $RepoRoot)
if ($argHits.Count -gt 0) {
    Write-Host 'FAIL 发现 translate() 第一个实参是含中文的字符串（应为 QCoreApplication::translate("上下文", "中文")）：'
    $argHits | ForEach-Object { Write-Host "  $_" }
    exit 1
}
Write-Host 'PASS translate() 的第一个实参都是上下文'

Write-Host 'PASS 没有新增未包中文'
exit 0
