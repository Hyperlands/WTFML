#include "Support.hpp"

/**
 * @brief Program Files 兜底扫描（GlobalJavaSettings::findJavaInRoots）的四条规矩。
 *
 * 这一段全部在临时目录里摆假的 Program Files 树，不碰真机器上的程序目录：
 * 真机的目录结构既不可重复（换台机器就换一棵树），也造不出"两个根是同一个路径"这种情形。
 *
 * 有 release 的候选用普通文件占位，通过计数确认读取版本时不启动进程。
 * 无 release 的候选复制测试程序，收到「-version」立即以失败状态退出。
 */
void runJavaCommonLocationsScanTests() {
    section("N. Program Files 兜底扫描（只枚举目录 / 根去重 / release 快路径 / 缓存）");

    // 造一份运行时：<root>/<rel>/bin/java.exe（+ 可选的 <root>/<rel>/release）。
    const auto makeRuntime = [](const QString &root, const QString &rel,
                                const QByteArray &release) {
        const QString base = root + QLatin1Char('/') + rel;
        const QString exe = base + QStringLiteral("/bin/java.exe");
        writeFileAt(exe, "fixture");  // 不是真可执行文件：真起进程必然失败
        if (!release.isEmpty()) {
            writeFileAt(base + QStringLiteral("/release"), release);
        }
        return exe;
    };

    // ① 读得到 release 就不起进程，而且照样能找到。
    {
        QTemporaryDir fakeRoot;
        const QString exe = makeRuntime(fakeRoot.path(), QStringLiteral("Vendor/jdk-21.0.5"),
                                        "JAVA_VERSION=\"21.0.5\"\n"
                                        "JAVA_VERSION_DATE=\"2026-01-01\"\n"
                                        "IMPLEMENTOR=\"Fake\"\n");
        GlobalJavaSettings::ScanStats stats;
        const qint64 spawnsBefore = GlobalJavaSettings::javaVersionProbeSpawnCount();
        const QString found =
            GlobalJavaSettings::findJavaInRoots(QStringList{fakeRoot.path()}, 21, &stats);
        const qint64 spawns = GlobalJavaSettings::javaVersionProbeSpawnCount() - spawnsBefore;

        check(found == exe, QStringLiteral("带 release（JAVA_VERSION=\"21.0.5\"）的假 JDK 要 21 时被找到"),
              found);
        check(spawns == 0, QStringLiteral("读得出 release 就不起 java -version"),
              QStringLiteral("起了 %1 次").arg(spawns));
        check(stats.processSpawns == 0 && stats.directories > 0 && stats.verifyMs >= 0,
              QStringLiteral("统计里记着起进程 0 次、探过目录"),
              QStringLiteral("目录 %1 / 起进程 %2").arg(stats.directories).arg(stats.processSpawns));

        // 目录名里没有任何 java/jdk/jre 关键词也要能被找到：旧实现那段关键词判据是
        // 恒为真的死代码，谁要是把它按"原意"修回去（只认含关键词的路径），这条会红。
        QTemporaryDir plainRoot;
        const QString plain = makeRuntime(plainRoot.path(), QStringLiteral("SomeApp"),
                                          "JAVA_VERSION=\"21.0.5\"\n");
        check(GlobalJavaSettings::findJavaInRoots(QStringList{plainRoot.path()}, 21) == plain,
              QStringLiteral("路径里不含 java/jdk/jre 关键词的候选同样算数"));
    }

    // ② 两个根是同一个路径（三种写法）时只扫一遍。
    {
        QTemporaryDir fakeRoot;
        makeRuntime(fakeRoot.path(), QStringLiteral("A/jdk-17.0.9"),
                    "JAVA_VERSION=\"17.0.9\"\n");

        GlobalJavaSettings::ScanStats once;
        GlobalJavaSettings::findJavaInRoots(QStringList{fakeRoot.path()}, 21, &once);
        GlobalJavaSettings::ScanStats thrice;
        GlobalJavaSettings::findJavaInRoots(
            QStringList{fakeRoot.path(), fakeRoot.path() + QLatin1Char('/'),
                        fakeRoot.path() + QStringLiteral("/./")},
            21, &thrice);

        check(once.directories > 0 && thrice.directories == once.directories,
              QStringLiteral("同一个根给三遍（含尾斜杠、含 /.）时目录数等于单棵树"),
              QStringLiteral("单棵树 %1 / 三遍 %2").arg(once.directories).arg(thrice.directories));
    }

    // ③ 版本不对的候选不会被选中（同一棵树上要 17 能找到，才说明"要 21 找不到"不是因为没扫到）。
    {
        QTemporaryDir fakeRoot;
        const QString exe17 = makeRuntime(fakeRoot.path(), QStringLiteral("Vendor/jdk-17.0.9"),
                                          "JAVA_VERSION=\"17.0.9\"\n");

        GlobalJavaSettings::ScanStats stats;
        const QString wanted21 =
            GlobalJavaSettings::findJavaInRoots(QStringList{fakeRoot.path()}, 21, &stats);
        check(wanted21.isEmpty(), QStringLiteral("要 21 时，只有 17 的树不给候选"), wanted21);
        check(stats.directories > 0, QStringLiteral("这一趟确实扫过了（不是空根就直接返回）"),
              QStringLiteral("目录 %1 个").arg(stats.directories));
        check(GlobalJavaSettings::findJavaInRoots(QStringList{fakeRoot.path()}, 17) == exe17,
              QStringLiteral("同一棵树要 17 时选得到那一份"));
    }

    // ④ 同一路径第二次查询走缓存，不再起进程（失败的结果也缓存）。
    {
        QTemporaryDir fakeRoot;
        // Windows 可能为无效的 EXE 弹出系统错误框，阻塞创建进程。用可执行的夹具模拟探测失败。
        const bool created = fakeRoot.isValid() && QDir(fakeRoot.path()).mkpath(QStringLiteral("bin")) &&
                             QFile::copy(QCoreApplication::applicationFilePath(),
                                         fakeRoot.filePath(QStringLiteral("bin/java.exe")));
        check(created, QStringLiteral("创建退出失败的 Java 探测夹具"));
        if (!created) return;

        const qint64 before1 = GlobalJavaSettings::javaVersionProbeSpawnCount();
        const QString first = GlobalJavaSettings::findJavaInRoots(QStringList{fakeRoot.path()}, 8);
        const qint64 spawns1 = GlobalJavaSettings::javaVersionProbeSpawnCount() - before1;

        const qint64 before2 = GlobalJavaSettings::javaVersionProbeSpawnCount();
        const QString second = GlobalJavaSettings::findJavaInRoots(QStringList{fakeRoot.path()}, 8);
        const qint64 spawns2 = GlobalJavaSettings::javaVersionProbeSpawnCount() - before2;

        check(spawns1 == 1, QStringLiteral("没有 release 的候选第一次要起一次进程"),
              QStringLiteral("起了 %1 次").arg(spawns1));
        check(spawns2 == 0, QStringLiteral("同一路径第二次查询走缓存，不再起进程"),
              QStringLiteral("起了 %1 次").arg(spawns2));
        check(first.isEmpty() && second.isEmpty(),
              QStringLiteral("退出失败的候选两次都当没找到"));
    }
}
