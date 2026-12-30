/**
 * @file NestedJarFixtures.hpp
 * @brief 生成模组声明测试需要的多层 JAR 夹具。
 */
#pragma once

#include "fakejar.hpp"

#include <QList>
#include <QPair>
#include <QStringList>

namespace NestedJarFixtures {

/// 一个 PowerShell 进程造出“带嵌套 JAR 的外层包”：内层包在内存里拼好再写进外层条目。
///
/// 逐个起进程（`makeFakeJar` 调 24 次）会把这条用例拖到几十秒，所以自己拼一个脚本。
#ifdef Q_OS_LINUX
/// 把若干 (条目名, 字节) 打成一份内存 zip。Linux 没有 PowerShell 那一支，用 libzip 写。
inline QByteArray zipBytesOf(const QList<QPair<QByteArray, QByteArray>> &entries) {
    QTemporaryDir dir;
    if (!dir.isValid()) return {};
    const QString path = dir.filePath(QStringLiteral("nested.jar"));
    zip_t *archive = zip_open(QFile::encodeName(path).constData(), ZIP_CREATE | ZIP_TRUNCATE, nullptr);
    if (!archive) return {};
    for (const auto &entry : entries) {
        zip_source_t *source = zip_source_buffer(archive, entry.second.constData(),
                                                 zip_uint64_t(entry.second.size()), 0);
        if (!source || zip_file_add(archive, entry.first.constData(), source, ZIP_FL_ENC_UTF_8) < 0) {
            if (source) zip_source_free(source);
            zip_discard(archive);
            return {};
        }
    }
    if (zip_close(archive) != 0) {
        zip_discard(archive);
        return {};
    }
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

inline bool writeJarBytes(const QString &jarPath, const QByteArray &bytes) {
    if (bytes.isEmpty() || !QDir().mkpath(QFileInfo(jarPath).absolutePath())) return false;
    QFile file(jarPath);
    return file.open(QIODevice::WriteOnly | QIODevice::Truncate) && file.write(bytes) == bytes.size() &&
           file.flush();
}
#endif

inline bool makeNestedFakeJar(const QString &jarPath, const QString &outerDeclaration,
                       const QStringList &innerEntries, const QStringList &innerDeclarations) {
    if (innerEntries.size() != innerDeclarations.size()) return false;
#ifdef Q_OS_LINUX
    QList<QPair<QByteArray, QByteArray>> outer;
    for (int index = 0; index < innerEntries.size(); ++index) {
        const QByteArray inner = zipBytesOf({{QByteArrayLiteral("fabric.mod.json"),
                                              innerDeclarations.at(index).toUtf8()}});
        if (inner.isEmpty()) return false;
        outer.append({innerEntries.at(index).toUtf8(), inner});
    }
    outer.append({QByteArrayLiteral("fabric.mod.json"), outerDeclaration.toUtf8()});
    return writeJarBytes(jarPath, zipBytesOf(outer));
#else
    QString quotedNames;
    QString quotedJson;
    for (int index = 0; index < innerEntries.size(); ++index) {
        if (index > 0) {
            quotedNames += QLatin1Char(',');
            quotedJson += QLatin1Char(',');
        }
        quotedNames += QLatin1Char('\'') + innerEntries.at(index) + QLatin1Char('\'');
        quotedJson += QLatin1Char('\'') + innerDeclarations.at(index) + QLatin1Char('\'');
    }
    const QString scriptText = QStringLiteral(R"PS($ErrorActionPreference='Stop'
Add-Type -AssemblyName System.IO.Compression
Add-Type -AssemblyName System.IO.Compression.FileSystem
[IO.File]::Delete('%1')
$outer=[IO.Compression.ZipFile]::Open('%1','Create')
$innerNames=@(%2)
$innerJsons=@(%3)
for($i=0;$i -lt $innerNames.Count;$i++){
 $ms=[IO.MemoryStream]::new()
 $z=[IO.Compression.ZipArchive]::new($ms,[IO.Compression.ZipArchiveMode]::Create,$true)
 $e=$z.CreateEntry('fabric.mod.json'); $s=$e.Open()
 $b=[Text.Encoding]::UTF8.GetBytes($innerJsons[$i]); $s.Write($b,0,$b.Length); $s.Close()
 $z.Dispose(); $data=$ms.ToArray(); $ms.Dispose()
 $entry=$outer.CreateEntry($innerNames[$i]); $stream=$entry.Open()
 $stream.Write($data,0,$data.Length); $stream.Close()
}
$decl=[Text.Encoding]::UTF8.GetBytes('%4')
$entry=$outer.CreateEntry('fabric.mod.json'); $stream=$entry.Open()
$stream.Write($decl,0,$decl.Length); $stream.Close()
$outer.Dispose()
)PS")
                                  .arg(psQuote(QDir::toNativeSeparators(jarPath)), quotedNames,
                                       quotedJson, outerDeclaration);
    QTemporaryDir scriptDir;
    if (!scriptDir.isValid()) return false;
    const QString scriptPath = scriptDir.filePath(QStringLiteral("mk-nested.ps1"));
    QFile script(scriptPath);
    if (!script.open(QIODevice::WriteOnly | QIODevice::Text)) return false;
    script.write(scriptText.toUtf8());
    script.close();
    QDir().mkpath(QFileInfo(jarPath).absolutePath());
    QProcess process;
    process.start(QStringLiteral("powershell"),
                  {QStringLiteral("-NoProfile"), QStringLiteral("-NonInteractive"),
                   QStringLiteral("-ExecutionPolicy"), QStringLiteral("Bypass"),
                   QStringLiteral("-File"), QDir::toNativeSeparators(scriptPath)});
    if (!process.waitForFinished(120000)) {
        process.kill();
        return false;
    }
    return process.exitStatus() == QProcess::NormalExit && process.exitCode() == 0 &&
           QFile::exists(jarPath);
#endif
}

/// 一个 PowerShell 进程造出**两层嵌套**的包：外层声明 `mid.jar`，`mid.jar` 自己再声明 `deep.jar`。
/// 深度 2 那条路以前把更深一层的条目排进队列、随后把上一层 `ZipArchive` Dispose 掉，
/// 于是更深一层永远读不出来（异常被吞掉）—— 嵌套提供表停在第一层。
inline bool makeDeepNestedFakeJar(const QString &jarPath) {
#ifdef Q_OS_LINUX
    const QByteArray deep = zipBytesOf({{QByteArrayLiteral("fabric.mod.json"),
                                         QByteArrayLiteral("{\"id\":\"deep-module\",\"version\":\"1.0.0\"}")}});
    const QByteArray mid = zipBytesOf({
        {QByteArrayLiteral("fabric.mod.json"),
         QByteArrayLiteral("{\"id\":\"mid-module\",\"version\":\"1.0.0\",\"jars\":[{\"file\":\"META-INF/jars/deep.jar\"}]}")},
        {QByteArrayLiteral("META-INF/jars/deep.jar"), deep}});
    const QByteArray outer = zipBytesOf({
        {QByteArrayLiteral("fabric.mod.json"),
         QByteArrayLiteral("{\"id\":\"outer-deep\",\"version\":\"1.0.0\",\"jars\":[{\"file\":\"META-INF/jars/mid.jar\"}]}")},
        {QByteArrayLiteral("META-INF/jars/mid.jar"), mid}});
    return writeJarBytes(jarPath, outer);
#else
    const QString scriptText = QStringLiteral(R"PS($ErrorActionPreference='Stop'
Add-Type -AssemblyName System.IO.Compression
Add-Type -AssemblyName System.IO.Compression.FileSystem
[IO.File]::Delete('%1')
function New-ZipBytes([string]$decl,[string]$entryName,[byte[]]$payload){
 $ms=[IO.MemoryStream]::new()
 $z=[IO.Compression.ZipArchive]::new($ms,[IO.Compression.ZipArchiveMode]::Create,$true)
 $e=$z.CreateEntry('fabric.mod.json'); $s=$e.Open()
 $b=[Text.Encoding]::UTF8.GetBytes($decl); $s.Write($b,0,$b.Length); $s.Close()
 if($entryName -and $payload){
  $e2=$z.CreateEntry($entryName); $s2=$e2.Open(); $s2.Write($payload,0,$payload.Length); $s2.Close()
 }
 $z.Dispose(); $data=$ms.ToArray(); $ms.Dispose(); return $data
}
$deep=New-ZipBytes '{"id":"deep-module","version":"1.0.0"}' '' $null
$mid=New-ZipBytes '{"id":"mid-module","version":"1.0.0","jars":[{"file":"META-INF/jars/deep.jar"}]}' 'META-INF/jars/deep.jar' $deep
$outer=[IO.Compression.ZipFile]::Open('%1','Create')
$entry=$outer.CreateEntry('META-INF/jars/mid.jar'); $stream=$entry.Open()
$stream.Write($mid,0,$mid.Length); $stream.Close()
$decl=[Text.Encoding]::UTF8.GetBytes('{"id":"outer-deep","version":"1.0.0","jars":[{"file":"META-INF/jars/mid.jar"}]}')
$entry=$outer.CreateEntry('fabric.mod.json'); $stream=$entry.Open()
$stream.Write($decl,0,$decl.Length); $stream.Close()
$outer.Dispose()
)PS")
                                  .arg(psQuote(QDir::toNativeSeparators(jarPath)));
    QTemporaryDir scriptDir;
    if (!scriptDir.isValid()) return false;
    const QString scriptPath = scriptDir.filePath(QStringLiteral("mk-deep-nested.ps1"));
    QFile script(scriptPath);
    if (!script.open(QIODevice::WriteOnly | QIODevice::Text)) return false;
    script.write(scriptText.toUtf8());
    script.close();
    QDir().mkpath(QFileInfo(jarPath).absolutePath());
    QProcess process;
    process.start(QStringLiteral("powershell"),
                  {QStringLiteral("-NoProfile"), QStringLiteral("-NonInteractive"),
                   QStringLiteral("-ExecutionPolicy"), QStringLiteral("Bypass"),
                   QStringLiteral("-File"), QDir::toNativeSeparators(scriptPath)});
    if (!process.waitForFinished(120000)) {
        process.kill();
        return false;
    }
    return process.exitStatus() == QProcess::NormalExit && process.exitCode() == 0 &&
           QFile::exists(jarPath);
#endif
}

}  // namespace NestedJarFixtures
