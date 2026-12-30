#include "Support.hpp"
#include "launcher/LibraryRules.hpp"

void runNativesMarkerTests() {
    section("ZNat. natives 解压的完成标记（半套目录不许复用）");

    const QString originalDir = AppPaths::minecraftDir();
    QTemporaryDir temp;
    check(temp.isValid(), "ZNat0 临时数据根目录建出来了");
    if (!temp.isValid()) {
        return;
    }
    AppPaths::setMinecraftDir(temp.path());

    const QString versionId = QStringLiteral("1.99.9-natives");
    const QString libRelative = QStringLiteral("synth/natives/1.0/natives-1.0.zip");
    const QString libFile = QDir(AppPaths::libraryDir()).absoluteFilePath(libRelative);
    const QString nativesDir = AppPaths::nativesDir(versionId);
    // 产品侧那个标记的名字（`LauncherManager.cpp` 里的 `kNativeReadyMarker`，文件内
    // static —— 这一条故意写成字面量：它一变，这里就该红）。
    const QString marker = nativesDir + QStringLiteral("/.wtfml-natives-ok");
    QDir().mkpath(QFileInfo(libFile).absolutePath());

    // 形状照真 version.json 里旧格式的 natives 库抄：natives 字段 + downloads.classifiers。
    // `url` 非空是 `NativeClassifier::valid()` 的一部分，这里不会真去下它（文件已在盘上）。
#ifdef Q_OS_LINUX
    const QString extension = QStringLiteral(".so");
#else
    const QString extension = QStringLiteral(".dll");
#endif
    const auto firstLibrary = QStringLiteral("lwjgl64") + extension;
    const auto secondLibrary = QStringLiteral("lwjgl2") + extension;
    const QString platform = LibraryRules::platformName();
    const QString classifier = QStringLiteral("natives-") + platform;
    QJsonObject versionJson;
    versionJson[QStringLiteral("libraries")] = QJsonArray{QJsonObject{
        {QStringLiteral("name"), QStringLiteral("synth:natives:1.0")},
        {QStringLiteral("natives"),
         QJsonObject{{platform, classifier}}},
        {QStringLiteral("downloads"),
         QJsonObject{{QStringLiteral("classifiers"),
                      QJsonObject{{classifier,
                                   QJsonObject{
                                       {QStringLiteral("path"), libRelative},
                                       {QStringLiteral("url"),
                                        QStringLiteral("https://example.invalid/n.jar")}}}}}}}}};

    const auto buildLib = [&](const QString &name) {
        const bool ok = makeFakeJar(libFile, {{name, QByteArrayLiteral("fixture")}});
        check(ok, QStringLiteral("ZNat 造出 natives 压缩包（%1）").arg(name));
        return ok;
    };

    LauncherManager launcher;
    QStringList errors;

    // ---------- ZNat1. 第一次：解出来、DLL 在、标记写上了 ----------
    if (!buildLib(firstLibrary)) {
        AppPaths::setMinecraftDir(originalDir);
        return;
    }
    const QString ready = launcher.prepareNatives(versionJson, versionId, &errors);
    check(ready == nativesDir && errors.isEmpty(), "ZNat1 第一次解压成功，回的是 natives 目录",
          errors.join(QStringLiteral(" / ")));
    check(QFileInfo(nativesDir + QLatin1Char('/') + firstLibrary).isFile(),
          "ZNat1 DLL 解出来了");
    check(QFileInfo(marker).isFile(), "ZNat1 ★ 全部解完之后写了完成标记");
    check(launcher.prepareNatives(versionJson, versionId, &errors) == nativesDir,
          "ZNat1 第二趟走的是复用那条路（标记 + DLL 都在）");

    // 标记仍在时，有效的原生库应命中，目录及它的子文件不应命中。
#ifdef Q_OS_LINUX
    const QString alternateLibrary = nativesDir + QStringLiteral("/lwjgl64.so.1");
#else
    const QString alternateLibrary = nativesDir + QStringLiteral("/lwjgl64.DlL");
#endif
    const QString originalLibrary = QDir(nativesDir).filePath(firstLibrary);
    check(QFile::remove(originalLibrary), "ZNat1 移除初始原生库");
    writeFileAt(alternateLibrary, QByteArray("native"));
    bool extractedAgain = false;
    const auto recordExtraction = [&](int, int) { extractedAgain = true; };
    check(launcher.prepareNatives(versionJson, versionId, &errors, recordExtraction) == nativesDir &&
              !extractedAgain && QFileInfo(alternateLibrary).isFile(),
          "ZNat1 可以复用带平台后缀的原生库");
    check(QFile::remove(alternateLibrary), "ZNat1 清理替代原生库");
    writeFileAt(QDir(nativesDir).filePath(QStringLiteral("other") + extension + QLatin1Char('/') +
                                         QStringLiteral("nested") + extension), QByteArray("native"));
    check(launcher.prepareNatives(versionJson, versionId, &errors) == nativesDir &&
              QFileInfo(originalLibrary).isFile(),
          "ZNat1 只有同名目录及其子文件时，标记不能代替顶层原生库");

    // ---------- ZNat2. ★ 半套目录（DLL 在、标记不在）必须重解，不许复用 ----------
    // 这就是"第一组成功、第二组失败"留下的形状：目录里有 DLL，但没有完成标记。
    // 旧判据（只看有没有 .dll）会在这里直接返回 —— 换一份**多了个 DLL** 的压缩包，
    // 复用的话那个新 DLL 永远不会出现。
    QFile::remove(marker);
    if (buildLib(secondLibrary)) {
        const QString repaired = launcher.prepareNatives(versionJson, versionId, &errors);
        check(repaired == nativesDir, "ZNat2 半套目录照样能再解一遍",
              errors.join(QStringLiteral(" / ")));
        check(QFileInfo(nativesDir + QLatin1Char('/') + secondLibrary).isFile(),
              "★★ ZNat2 没有标记 ⇒ **重新解压**了（旧判据看到那个 DLL 就直接复用，"
              "这一份永远不会出现 —— 崩在 UnsatisfiedLinkError 的那条路）");
        check(QFileInfo(marker).isFile(), "ZNat2 重解成功之后标记补回来了");
    }

    // ---------- ZNat3. 解压失败：整套删掉，不留半截 ----------
    QFile::remove(marker);
    QDir().mkpath(QFileInfo(libFile).absolutePath());
    {
        QFile garbage(libFile);
        if (garbage.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            garbage.write("这不是压缩包");
        }
    }
    QStringList failureErrors;
    const QString failed = launcher.prepareNatives(versionJson, versionId, &failureErrors);
    check(failed.isEmpty() && !failureErrors.isEmpty(),
          "ZNat3 坏掉的压缩包 ⇒ 返回空 + 一句错误（调用方据此弹窗、不启动）",
          failureErrors.join(QStringLiteral(" / ")));
    check(!QDir(nativesDir).exists(),
          "★★ ZNat3 解压失败之后那半个目录被**整个删掉**了（留着它，下一趟会被当成"
          "「解过了」复用）");
    check(!QFileInfo(marker).isFile(), "ZNat3 当然也没有留下完成标记");

    AppPaths::setMinecraftDir(originalDir);  // 收摊
}



