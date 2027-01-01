#include "Support.hpp"
#include "support/DirectoryLink.hpp"

#include <QThread>

#include <atomic>

/**
 * @brief Program Files 兜底扫描（GlobalJavaSettings::findJavaInRoots）的七条规矩。
 *
 * 这一段全部在临时目录里摆假的 Program Files 树，不碰真机器上的程序目录：
 * 真机的目录结构既不可重复（换台机器就换一棵树），也造不出"两个根是同一个路径"这种情形。
 *
 * 假 java.exe 有三种，各有各的用途：
 * - **文本文件**（`"fixture"`）：不是 PE 映像，产品应该在起进程**之前**就把它挡下来。
 *   ⑤ 验的正是这一条 —— 它也是 2026-12-05 CI 上卡死过的那一条（见下面 ⑤ 的注释）。
 * - **测试程序自己的一份拷贝**：真 PE 映像，收到 `-version` 立刻以失败状态退出（`java_main.cpp`
 *   / `tests/main.cpp` 开头那两行）。④ 用它：起进程这一趟是真的发生了，但一定立刻失败，
 *   不依赖 Windows 怎么对待无效 EXE。⑥ 也用它，配一个注入的探针把"起进程很慢"做成可控的。
 * - **带 release 的文本文件**：①②③ 用它走快路径（读得出主版本就不用起进程）。
 */
namespace {

// Java 可执行文件的文件名按平台取：Linux 是 `bin/java`，Windows 是 `bin/java.exe`。
#ifdef Q_OS_LINUX
constexpr auto kJavaExeName = "java";
#else
constexpr auto kJavaExeName = "java.exe";
#endif

/// 造一份运行时：`<root>/<rel>/bin/java.exe`（+ 可选的 `<root>/<rel>/release`）。
/// 不写 release 时返回的 exe 是文本文件，**不是**真可执行文件。
QString makeTextRuntime(const QString &root, const QString &rel, const QByteArray &release) {
    const QString base = root + QLatin1Char('/') + rel;
    const QString exe = base + QStringLiteral("/bin/") + QLatin1String(kJavaExeName);
    writeFileAt(exe, "fixture");
    if (!release.isEmpty()) {
        writeFileAt(base + QStringLiteral("/release"), release);
    }
    return exe;
}

/// 造一份"真 PE 映像"的假 java.exe：把测试程序自己拷过去（有 release 时一并写上）。
///
/// NOTE: 为什么不能像以前那样用文本文件当假 exe —— 产品现在先看 PE 头再决定起不起进程，
/// 文本文件连"起进程"那一步都到不了。而"起进程"这一档要验的恰恰是缓存、超时、挂住，
/// 用一份真的能过 PE 预检的文件才走得到那里。
QString makePeRuntime(const QString &root, const QString &rel, const QByteArray &release) {
    const QString base = root + QLatin1Char('/') + rel;
    const QString exe = base + QStringLiteral("/bin/") + QLatin1String(kJavaExeName);
    QDir().mkpath(QFileInfo(exe).absolutePath());
    if (!QFile::copy(QCoreApplication::applicationFilePath(), exe)) {
        // 拷不动就直接失败：这一节剩下的断言全都建立在"盘上确实有一份 PE 映像"之上。
        qWarning() << "无法把测试程序拷成假 java.exe：" << exe;
    }
    if (!release.isEmpty()) {
        writeFileAt(base + QStringLiteral("/release"), release);
    }
    return exe;
}

}  // namespace

void runJavaCommonLocationsScanTests() {
    section("N. 常见安装目录兜底扫描（只枚举目录 / 根去重 / release 快路径 / 缓存 / 文件头预检）");

    // ① 读得到 release 就不起进程，而且照样能找到。
    {
        QTemporaryDir fakeRoot;
        const QString exe = makeTextRuntime(fakeRoot.path(), QStringLiteral("Vendor/jdk-21.0.5"),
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
        const QString plain = makeTextRuntime(plainRoot.path(), QStringLiteral("SomeApp"),
                                              "JAVA_VERSION=\"21.0.5\"\n");
        check(GlobalJavaSettings::findJavaInRoots(QStringList{plainRoot.path()}, 21) == plain,
              QStringLiteral("路径里不含 java/jdk/jre 关键词的候选同样算数"));
    }

    // ② 两个根是同一个路径（三种写法）时只扫一遍。
    {
        QTemporaryDir fakeRoot;
        makeTextRuntime(fakeRoot.path(), QStringLiteral("A/jdk-17.0.9"),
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
        const QString exe17 = makeTextRuntime(fakeRoot.path(), QStringLiteral("Vendor/jdk-17.0.9"),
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
    //
    // 假 exe 是**测试程序自己的一份拷贝**：收到 `-version` 立刻以非零状态退出
    // （`java_main.cpp` / `tests/main.cpp` 开头那两行），所以起进程这一趟是真的发生了、
    // 又一定立刻失败，不依赖 Windows 怎么对待无效 EXE。
    {
        QTemporaryDir fakeRoot;
        // Windows 可能为无效的 EXE 弹出系统错误框，阻塞创建进程。用可执行的夹具模拟探测失败。
        const bool created = fakeRoot.isValid() && QDir(fakeRoot.path()).mkpath(QStringLiteral("bin")) &&
                             QFile::copy(QCoreApplication::applicationFilePath(),
                                         fakeRoot.filePath(QStringLiteral("bin/") +
                                                           QLatin1String(kJavaExeName)));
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

    // ⑤ 不是 PE 映像的 java.exe 一次进程都不起（PE 头预检）。
    //
    // 这一条对应 2026-12-05 ci-core 卡死的那个情形：交给 CreateProcess 的是一份**文本文件**。
    // Linux 上同一份文本文件也不是 ELF，预检同样把它挡在起进程之前。
    // 同样这一趟，本机立刻返回 ERROR_EXE_MACHINE_TYPE_MISMATCH（0 ms），CI 的 Windows Server 上
    // 再没出过一行输出，直到阶段的 900 s 上限把进程杀掉 —— 那条路上能无限期等下去的就只有
    // `QProcess::start()` 里那条 `CreateProcess`。预检把它挡在起进程之前，这条断言撤掉预检
    // 就 0 次变 1 次。

    {
        QTemporaryDir fakeRoot;
        const QString text = makeTextRuntime(fakeRoot.path(), QStringLiteral("Vendor/jre-text"),
                                            QByteArray());
        check(QFileInfo::exists(text), QStringLiteral("⑤ 前提：文本伪装的 java.exe 摆好了"), text);

        const qint64 before = GlobalJavaSettings::javaVersionProbeSpawnCount();
        GlobalJavaSettings::ScanStats stats;
        const QString found =
            GlobalJavaSettings::findJavaInRoots(QStringList{fakeRoot.path()}, 8, &stats);
        const qint64 spawns = GlobalJavaSettings::javaVersionProbeSpawnCount() - before;
        check(found.isEmpty(), QStringLiteral("文本伪装的 java 不会被当成可用运行时"), found);
        check(spawns == 0 && stats.processSpawns == 0,
              QStringLiteral("不是可执行映像的 java 一次进程都不起（文件头预检）"),
              QStringLiteral("起了 %1 次").arg(spawns));

        // 反过来：同一份文本文件旁边有 release 时照样认得出主版本 —— 预检只管"要不要起进程"，
        // 不因为 exe 不是 PE 就连 release 里的版本也不认（老布局没有 release 才是常态，
        // 但有 release 的那份没有任何理由要求它先是个能跑起来的 exe）。
        QTemporaryDir withRelease;
        const QString known = makeTextRuntime(withRelease.path(), QStringLiteral("Vendor/jdk-21"),
                                              "JAVA_VERSION=\"21.0.9\"\n");
        check(GlobalJavaSettings::findJavaInRoots(QStringList{withRelease.path()}, 21) == known,
              QStringLiteral("文本文件 + release 写着 21 时照样找得到"), known);
    }

    // ⑥ 起进程挂住/很慢时，整趟扫描在自己的时限内返回（回归）。
    //
    // 探针睡 5 s（比预算长得多）模拟"`CreateProcess` 那一趟不回来"。产品的时限是
    // 预算 800 ms + 一个候选的超时 300 ms + 收尸 2 s，所以 4 s 之内必须回来（实测 2316 ms）；
    // 撤掉起进程那道 deadline、改成同步等探针，这条就红（实测 5010 ms）。

    {
        QTemporaryDir fakeRoot;
        for (int i = 0; i < 3; ++i) {
            makePeRuntime(fakeRoot.path(), QStringLiteral("Vendor/jdk-%1").arg(i), QByteArray());
        }

        // 探针在产品的临时线程里跑（runVersionProbeWithDeadline 起的 QThread），计数在这里
        // 由**两条线程**碰：探针线程 ++、主线程判断之后读。所以是 std::atomic，不是 int。
        // 那条线程在 sleep 里被丢下时**不会**再碰这个数（++ 在 sleep 之前），所以它活过本段
        // 作用域也不构成悬垂。
        std::atomic<int> probes{0};
        GlobalJavaSettings::ScanOptions options;
        options.budgetMs = 800;
        options.perCandidateTimeoutMs = 300;
        options.verify = [&probes](const QString &, QString *, int) {
            ++probes;
            QThread::msleep(5000);  // 模拟起进程挂住：比预算长得多
            return false;
        };

        GlobalJavaSettings::ScanStats stats;
        QElapsedTimer clock;
        clock.start();
        const QString found =
            GlobalJavaSettings::findJavaInRoots(QStringList{fakeRoot.path()}, 8, &stats, &options);
        const qint64 elapsed = clock.elapsed();
        const int probesSeen = probes.load();

        check(elapsed < 4000, QStringLiteral("一个候选起进程挂住时，整趟扫描在自己的时限内返回"),
              QStringLiteral("用了 %1 ms（上限 800 + 300 + 2000）").arg(elapsed));
        check(probesSeen == 1, QStringLiteral("挂住的那个候选之后，剩下的候选一个都不再问"),
              QStringLiteral("问了 %1 个").arg(probesSeen));
        check(stats.processSpawns == 1, QStringLiteral("统计里记着只尝试了那一次"),
              QStringLiteral("记了 %1 次").arg(stats.processSpawns));
        check(found.isEmpty(), QStringLiteral("挂住的候选当没找到，不拿来启动"), found);
    }

    // ⑦ PE 头判据的真值表（looksLikeWindowsExecutableImage）。
    //
    // 这个判据的代价是"两小段文件读"，它错了的后果是两头都不好：判严了，好用的 Java 被
    // 跳过（然后启动器说找不到 Java）；判松了，坏掉的 exe 又要交给 CreateProcess 去试。
    {
        QTemporaryDir dir;
        const QString real = QCoreApplication::applicationFilePath();
#ifdef Q_OS_WIN
        check(GlobalJavaSettings::looksLikeWindowsExecutableImage(real),
              QStringLiteral("真 exe（测试程序自己）认作 PE 映像"), real);
#else
        // Linux 上测试程序自己是 ELF，不是 PE：PE 判据如实回 false（产品那一侧用
        // looksLikeExecutableImage 按平台分派）。
        check(!GlobalJavaSettings::looksLikeWindowsExecutableImage(real),
              QStringLiteral("Linux 的 ELF 程序不算 PE 映像"), real);
#endif

        const QString missing = dir.filePath(QStringLiteral("missing/bin/java.exe"));
        check(!GlobalJavaSettings::looksLikeWindowsExecutableImage(missing),
              QStringLiteral("不存在的文件不算"));

        const QString empty = dir.filePath(QStringLiteral("empty/bin/java.exe"));
        writeFileAt(empty, QByteArray());
        check(!GlobalJavaSettings::looksLikeWindowsExecutableImage(empty),
              QStringLiteral("空文件不算（连 DOS 头都不够 64 字节）"));

        const QString text = dir.filePath(QStringLiteral("text/bin/java.exe"));
        writeFileAt(text, "fixture");
        check(!GlobalJavaSettings::looksLikeWindowsExecutableImage(text),
              QStringLiteral("文本文件不算"));

        // 有 MZ 头、后面的东西全是垃圾：e_lfanew 指向文件外/指向垃圾，两种都得挡下来。
        QByteArray junk(512, '\x90');
        junk[0] = 'M';
        junk[1] = 'Z';
        const QString junkMz = dir.filePath(QStringLiteral("junk-mz/bin/java.exe"));
        writeFileAt(junkMz, junk);
        check(!GlobalJavaSettings::looksLikeWindowsExecutableImage(junkMz),
              QStringLiteral("只有 MZ、e_lfanew 指着垃圾的不算"));

        QByteArray wildOffset = junk;
        wildOffset[0x3C] = '\xFF';
        wildOffset[0x3D] = '\xFF';
        wildOffset[0x3E] = '\xFF';
        wildOffset[0x3F] = '\x7F';
        const QString wild = dir.filePath(QStringLiteral("wild-offset/bin/java.exe"));
        writeFileAt(wild, wildOffset);
        check(!GlobalJavaSettings::looksLikeWindowsExecutableImage(wild),
              QStringLiteral("e_lfanew 离谱（指向文件外）的不算"));

        // 造一份最小的合法 PE 头：MZ + PE\0\0 + 机器类型，不含任何真的代码。
        const auto minimalPe = [](quint16 machine) {
            QByteArray bytes(256, '\0');
            bytes[0] = 'M';
            bytes[1] = 'Z';
            bytes[0x3C] = 0x40;  // e_lfanew = 0x40
            bytes[0x40] = 'P';
            bytes[0x41] = 'E';
            bytes[0x44] = static_cast<char>(machine & 0xFF);
            bytes[0x45] = static_cast<char>((machine >> 8) & 0xFF);
            return bytes;
        };
        const QString pe64 = dir.filePath(QStringLiteral("pe64/bin/java.exe"));
        writeFileAt(pe64, minimalPe(0x8664));
        check(GlobalJavaSettings::looksLikeWindowsExecutableImage(pe64),
              QStringLiteral("x86_64 的 PE 头算（64 位 java.exe 都是它）"));

        const QString pe32 = dir.filePath(QStringLiteral("pe32/bin/java.exe"));
        writeFileAt(pe32, minimalPe(0x014C));
        check(GlobalJavaSettings::looksLikeWindowsExecutableImage(pe32),
              QStringLiteral("i386 的 PE 头也算（32 位 java.exe 在 64 位系统上能跑）"));

        const QString badMachine = dir.filePath(QStringLiteral("bad-machine/bin/java.exe"));
        writeFileAt(badMachine, minimalPe(0x1234));
        check(!GlobalJavaSettings::looksLikeWindowsExecutableImage(badMachine),
              QStringLiteral("机器类型认不出来的不算"));

        // 截断：PE 头只写进去一半。
        const QString truncated = dir.filePath(QStringLiteral("truncated/bin/java.exe"));
        writeFileAt(truncated, minimalPe(0x8664).left(0x44));
        check(!GlobalJavaSettings::looksLikeWindowsExecutableImage(truncated),
              QStringLiteral("PE 头写到一半就断了的不算"));
#ifdef Q_OS_WIN
        // Windows 同一套 JDK 可能以真目录、latest 联接、javapath 联接和转发程序出现。
        // 用原有的版本探针注入输出，测试不需要安装 Oracle，也不执行夹具里的 PE。
        QTemporaryDir oracle;
        if (!oracle.isValid()) {
            check(false, "创建 Oracle 别名夹具");
            return;
        }
        const QString home = oracle.filePath("runtime/JDK real");
        const QString exe = makeTextRuntime(oracle.path(), "runtime/JDK real", "JAVA_VERSION=\"98.0.1\"\n");
        const QString other = makeTextRuntime(oracle.path(), "runtime/other", "JAVA_VERSION=\"98.0.1\"\n");
        const QString latest = oracle.filePath("runtime/latest");
        const QString common = oracle.filePath("Common Files");
        const QString shim = common + "/Oracle/Java/javapath_target_123";
        const QString link = common + "/Oracle/Java/javapath";
        const QString program = shim + "/java.exe";
        writeFileAt(program, minimalPe(0x8664));
        const bool linkedHome = createTestDirectoryLink(latest, home);
        const bool linkedShim = createTestDirectoryLink(link, shim);
        check(linkedHome && linkedShim, "在临时目录建立 JDK 和转发入口的目录联接");
        const QByteArray previous = qgetenv("CommonProgramFiles");
        qputenv("CommonProgramFiles", common.toLocal8Bit());
        const auto reply = [home](const QString &, QString *output, int) {
            *output = QStringLiteral("Property settings:\r\n    java.home = %1\r\n"
                                     "    user.name = private-value\r\njava version \"98.0.1\"\r\n")
                          .arg(QDir::toNativeSeparators(home));
            return true;
        };
        QString version, reportedHome;
        const bool primed = GlobalJavaSettings::probeJavaMajorVersion(
            program, &version, 1000, reply, &reportedHome) == 98 && reportedHome == home;
        check(primed && version == QStringLiteral("java version \"98.0.1\""),
              "Oracle 转发探针只保留 java.home 和版本行");
        if (linkedHome && linkedShim && primed) {
            const auto before = GlobalJavaSettings::javaVersionProbeSpawnCount();
            const QString dispatch = link + "/java.exe";
            check(GlobalJavaSettings::probeJavaMajorVersion(dispatch, nullptr, 1000, reply, &reportedHome) == 98 &&
                      reportedHome == home && before == GlobalJavaSettings::javaVersionProbeSpawnCount(),
                  "转发程序和它的联接复用同一次版本探测");
            const QString root = oracle.filePath("runtime");
            const QString pinned = latest + "/bin/java.exe";
            GlobalJavaSettings settings;
            const auto saved = settings.extraJavaScanDirs();
            settings.clearExtraJavaScanDirs();
            settings.addExtraJavaScanDir(common);
            settings.save();
            const auto choices = GlobalJavaSettings::scanAvailableJavaPaths(root).value(98);
            check(choices.size() == 2 && choices.contains(exe) && choices.contains(other),
                  "四个入口归为一项，另一套完全相同版本的安装仍单列", choices.join(" | "));
            check(GlobalJavaSettings::javaExecutablesInRoots({root}).size() == 2 &&
                      GlobalJavaSettings::javaExecutablesInRoots({common}).size() == 1,
                  "自动扫描按实际文件去重，目录联接不会增加候选");
            check(GlobalJavaSettings::setJavaRegistered(exe, true), "登记 JDK 真路径");
            for (const auto &selected : {pinned, dispatch}) {
                const auto selectedPaths = GlobalJavaSettings::scanAvailableJavaPaths(root, false, selected).value(98);
                check(selectedPaths.size() == 2 && selectedPaths.first() == selected && selectedPaths.contains(other),
                      "手动指定联接或转发程序仍沿用选中的入口", selectedPaths.join(" | "));
            }
            check(GlobalJavaSettings::addedJavaPaths().contains(exe) &&
                      GlobalJavaSettings::setJavaRegistered(exe, false),
                  "合并显示没有修改原路径登记");
            settings.clearExtraJavaScanDirs();
            for (const auto &path : saved) settings.addExtraJavaScanDir(path);
            settings.save();
        }
        const QString bundled = oracle.filePath("project/Oracle/Java/javapath/java.exe");
        writeFileAt(bundled, minimalPe(0x8664));
        check(GlobalJavaSettings::probeJavaMajorVersion(bundled, nullptr, 1000, reply, &reportedHome) == 98 &&
                  reportedHome.isEmpty(), "项目内同名目录无法冒充系统转发程序");
        if (previous.isNull()) qunsetenv("CommonProgramFiles");
        else qputenv("CommonProgramFiles", previous);
        if (linkedHome) check(removeTestDirectoryLink(latest), "释放临时 JDK 联接");
        if (linkedShim) check(removeTestDirectoryLink(link), "释放临时转发联接");
#endif
    }

    section("N2. 额外扫描目录 / 递归收集 / 下载来源与回收器档位");

    // 递归收集：D:\\Java 这类目录下再套 JDK 目录时也能找到 java.exe，深度有上限、根要去重。
    {
        QTemporaryDir root;
        const QString runtime = makeTextRuntime(
            root.path(), QStringLiteral("Java/jdk-21.0.5"), "JAVA_VERSION=\"21.0.5\"\n");
        const QStringList found = GlobalJavaSettings::javaExecutablesInRoots(
            QStringList{root.path() + QStringLiteral("/Java")}, 3, 2000);
        check(found.contains(runtime), QStringLiteral("递归收集能找到 <根>/JDK/bin/java.exe"),
              found.join(QStringLiteral(" | ")));
        const QStringList twice = GlobalJavaSettings::javaExecutablesInRoots(
            QStringList{root.path() + QStringLiteral("/Java"),
                        root.path() + QStringLiteral("/Java/./")},
            3, 2000);
        check(twice.size() == found.size(), QStringLiteral("重复根只扫一遍、结果不重复"),
              QStringLiteral("%1 vs %2").arg(twice.size()).arg(found.size()));
        const QStringList tooShallow = GlobalJavaSettings::javaExecutablesInRoots(
            QStringList{root.path() + QStringLiteral("/Java")}, 1, 2000);
        check(tooShallow.isEmpty(), QStringLiteral("深度不够时不把深层的 java.exe 收进来"),
              tooShallow.join(QStringLiteral(" | ")));
    }

    // 额外扫描目录：加目录、去重、过滤不存在的目录、落盘后再读。
    {
        QTemporaryDir scanRoot;
        const QString runtime = makeTextRuntime(
            scanRoot.path(), QStringLiteral("Vendor/jdk-99"), "JAVA_VERSION=\"99.0.1\"\n");
        GlobalJavaSettings s;
        s.clearExtraJavaScanDirs();
        check(s.addExtraJavaScanDir(scanRoot.path()) && s.extraJavaScanDirs().size() == 1,
              QStringLiteral("添加一个存在的扫描目录"));
        check(!s.addExtraJavaScanDir(scanRoot.path() + QStringLiteral("/./")),
              QStringLiteral("同一个目录加两次只留一份"));
        check(!s.addExtraJavaScanDir(scanRoot.path() + QStringLiteral("/does-not-exist")),
              QStringLiteral("不存在的目录不收"));
        s.save();
        GlobalJavaSettings reopened;
        check(reopened.extraJavaScanDirs().size() == 1 &&
                  QFileInfo(reopened.extraJavaScanDirs().first()).canonicalFilePath() ==
                      QFileInfo(scanRoot.path()).canonicalFilePath(),
              QStringLiteral("额外扫描目录跨对象读得回来"),
              reopened.extraJavaScanDirs().join(QStringLiteral(" | ")));
        QTemporaryDir emptyLauncherDir;
        const QMap<int, QString> scanned =
            GlobalJavaSettings::scanLocalJavaVersions(emptyLauncherDir.path());
        check(scanned.value(99) == runtime,
              QStringLiteral("scanLocalJavaVersions 会扫额外目录里的运行时"),
              scanned.value(99));
        reopened.clearExtraJavaScanDirs();
        reopened.save();
    }

    // 下载来源与回收器档位：非法值归一化、落盘、GraalVM 不支持的主版本不联网直接拒绝。
    {
        GlobalJavaSettings s;
        s.setJavaDownloadSource(QStringLiteral("bogus"));
        check(s.javaDownloadSource() == QStringLiteral("adoptium"),
              QStringLiteral("未知下载来源退回 Adoptium"), s.javaDownloadSource());
        s.setJavaDownloadSource(QStringLiteral("zulu"));
        s.save();
        GlobalJavaSettings reopened;
        check(reopened.javaDownloadSource() == QStringLiteral("zulu"),
              QStringLiteral("下载来源跨对象读得回来"), reopened.javaDownloadSource());
        s.setJavaDownloadSource(QStringLiteral("adoptium"));
        s.save();
        check(!GlobalJavaSettings::downloadJavaRuntimeFrom(8, QStringLiteral("graalvm-ee")) &&
                  !GlobalJavaSettings::downloadJavaRuntimeFrom(11, QStringLiteral("graalvm-ce")),
              QStringLiteral("GraalVM 来源拒绝 8/11（不发起网络请求）"));
        s.setGarbageCollector(QStringLiteral("zgc"));
        s.save();
        GlobalJavaSettings gcReopened;
        check(gcReopened.garbageCollector() == QStringLiteral("zgc"),
              QStringLiteral("垃圾回收器档位跨对象读得回来"), gcReopened.garbageCollector());
        s.setGarbageCollector(QStringLiteral("g1"));
        s.save();
    }
}
