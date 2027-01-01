#include "Support.hpp"

void runJavaReleaseParseTests() {
    section("M. release 文件解析（majorVersionFromReleaseFile）");

    const QList<QPair<QString, int>> cases = {
        {QStringLiteral("JAVA_VERSION=\"21.0.7\"\n"), 21},
        {QStringLiteral("JAVA_VERSION=\"25.0.1\"\n"), 25},
        {QStringLiteral("JAVA_VERSION=\"17.0.15\"\n"), 17},
        {QStringLiteral("JAVA_VERSION=\"11.0.12\"\n"), 11},
        // Java 8 那代主版本在第二段
        {QStringLiteral("JAVA_VERSION=\"1.8.0_422\"\n"), 8},
        {QStringLiteral("JAVA_VERSION=\"1.8.0_51\"\n"), 8},
        // 只写了日期：不得被当成版本
        {QStringLiteral("JAVA_VERSION_DATE=\"2025-10-21\"\n"), -1},
        // 压根没有版本信息
        {QStringLiteral("MODULES=\"java.base\"\n"), -1},
        {QStringLiteral(""), -1},
        {QStringLiteral("\n\n"), -1},
        // 认不出来就不猜，返回 -1 让调用方退回真的问一次
        {QStringLiteral("JAVA_VERSION=\"not-a-version\"\n"), -1},
        {QStringLiteral("JAVA_VERSION=\"\"\n"), -1},
    };
    for (const auto &c : cases) {
        const int got = GlobalJavaSettings::majorVersionFromReleaseFile(c.first);
        const QString label =
            c.first.trimmed().isEmpty() ? QStringLiteral("<空>") : c.first.trimmed();
        check(got == c.second, QStringLiteral("release 解析 %1 -> %2").arg(label).arg(c.second),
              QStringLiteral("实际 %1").arg(got));
    }

    // 真实的 release 文件里 JAVA_VERSION 只是其中一行，后面还跟着一整行 MODULES。
    // 只认 JAVA_VERSION= 才不会撞上别的行。
    const QString realistic = QStringLiteral("JAVA_VERSION=\"25.0.1\"\n"
                                             "JAVA_VERSION_DATE=\"2025-10-21\"\n"
                                             "MODULES=\"java.base java.compiler java.xml\"\n"
                                             "IMPLEMENTOR=\"Microsoft\"\n");
    check(GlobalJavaSettings::majorVersionFromReleaseFile(realistic) == 25,
          QStringLiteral("真实 release 文件（JAVA_VERSION 后面还跟着 MODULES 等行）"),
          QString::number(GlobalJavaSettings::majorVersionFromReleaseFile(realistic)));

    {
        QTemporaryDir fixture;
#ifdef Q_OS_LINUX
        const QString javaBin = QStringLiteral("/bin/java");
#else
        const QString javaBin = QStringLiteral("/bin/java.exe");
#endif
        const QString legacy = fixture.filePath(QStringLiteral("java8-old") + javaBin);
        const QString updated = fixture.filePath(QStringLiteral("java8-new") + javaBin);
        writeFileAt(legacy, "fixture");
        writeFileAt(updated, "fixture");
        writeFileAt(fixture.filePath(QStringLiteral("java8-old/release")), "JAVA_VERSION=\"1.8.0_51\"\n");
        writeFileAt(fixture.filePath(QStringLiteral("java8-new/release")), "JAVA_VERSION=\"1.8.0_422\"\n");
        const auto options = GlobalJavaSettings::scanAvailableJavaPaths(fixture.path()).value(8);
        check(options.count(legacy) == 1 && options.count(updated) == 1,
              QStringLiteral("实例 Java 选单保留同一主版本的不同运行时"));
        check(GlobalJavaSettings::scanLocalJavaVersions(fixture.path()).value(8) == legacy,
              QStringLiteral("自动选择仍沿用原本的同版本优先顺序"));
    }

    {
        QTemporaryDir fixture;
        check(fixture.isValid(), "旧 Java 测试目录已创建");
        if (fixture.isValid()) {
            const auto beforeGame = AppPaths::minecraftDirOverride();
            const auto beforeLauncher = AppPaths::launcherDataRootOverride();
            AppPaths::setMinecraftDir(fixture.filePath("game"));
            AppPaths::setLauncherDataRootOverride(fixture.filePath("launcher"));
            const auto runtime = fixture.filePath("game/java/99");
#ifdef Q_OS_LINUX
            const auto javaBin = QStringLiteral("/bin/java");
#else
            const auto javaBin = QStringLiteral("/bin/java.exe");
#endif
            const auto java = runtime + javaBin;
            writeFileAt(java, "fixture");
            writeFileAt(runtime + "/release", "JAVA_VERSION=\"99.0.1\"\n");
            const auto options = GlobalJavaSettings::scanAvailableJavaPaths(AppPaths::javaDir());
            check(options.value(99).contains(java) && GlobalJavaSettings::scanLocalJavaVersions().value(99) == java,
                  "旧版游戏目录 Java 可用于补充缺失的主版本");
            QString chosen;
            check(GlobalJavaSettings::installerJavaFor(99, runtime, &chosen, nullptr) && chosen == java,
                  "安装器把配置的运行时目录解析到 Java 可执行文件");
            const auto current = AppPaths::javaVersionDir(99);
            writeFileAt(current + javaBin, "fixture");
            writeFileAt(current + "/release", "JAVA_VERSION=\"99.0.2\"\n");
            check(GlobalJavaSettings::scanLocalJavaVersions().value(99) == current + javaBin,
                  "现有运行时优先于游戏目录里的旧版运行时");
            AppPaths::setLauncherDataRootOverride(beforeLauncher);
            AppPaths::setMinecraftDir(beforeGame);
        }
    }

    {
        QTemporaryDir fixture;
        const QString before = AppPaths::minecraftDir();
        AppPaths::setMinecraftDir(fixture.path());
        const QString java17Root = AppPaths::javaVersionDir(17);
        const QString java25Root = AppPaths::javaVersionDir(25);
#ifdef Q_OS_LINUX
        const QString javaBin = QStringLiteral("/bin/java");
#else
        const QString javaBin = QStringLiteral("/bin/java.exe");
#endif
        const QString java17 = java17Root + javaBin;
        const QString java25 = java25Root + javaBin;
        writeFileAt(java17, "fixture");
        writeFileAt(java25, "fixture");
        writeFileAt(java17Root + QStringLiteral("/release"), "JAVA_VERSION=\"17.0.1\"\n");
        writeFileAt(java25Root + QStringLiteral("/release"), "JAVA_VERSION=\"25.0.1\"\n");
        GlobalJavaSettings settings;
        QString chosen;
        QString reason;
        check(settings.serverJavaFor(17, java25, true, &chosen, &reason) && chosen == java17,
              "服务端自动选择匹配的 Java 17，不沿用上次的 Java 25", reason);
        check(settings.serverJavaFor(17, java25, false, &chosen, &reason) && chosen == java25,
              "启动器保留用户手动指定的可用 Java 路径", reason);
        check(!settings.serverJavaFor(25, java17, false, &chosen, &reason) && chosen.isEmpty() && reason.contains("25"),
              "服务端指定的 Java 过低时报出版本需求，不静默换掉");
        AppPaths::setMinecraftDir(before);
    }

    {
        QTemporaryDir fixture;
#ifdef Q_OS_LINUX
        const QString javaBin = QStringLiteral("bin/java");
#else
        const QString javaBin = QStringLiteral("bin/java.exe");
#endif
        const QString first = fixture.filePath("outside/a/" + javaBin);
        const QString second = fixture.filePath("outside/b/" + javaBin);
        for (const auto &path : {first, second}) {
            writeFileAt(path, "fixture");
            writeFileAt(QFileInfo(path).absoluteDir().absoluteFilePath("../release"),
                        "JAVA_VERSION=\"99.0.1\"\nIMPLEMENTOR=\"Example JDK\"\nOS_ARCH=\"amd64\"\n");
        }
        const QStringList before = GlobalJavaSettings::addedJavaPaths();
        const QString differentCase = fixture.filePath("outside/A/" + javaBin);
#ifdef Q_OS_WIN
        constexpr int distinctPaths = 1;
#else
        constexpr int distinctPaths = 2;
#endif
        check(GlobalJavaSettings::setJavaRegistered(first, true) &&
                  GlobalJavaSettings::setJavaRegistered(differentCase, true) &&
                  GlobalJavaSettings::addedJavaPaths().size() == before.size() + distinctPaths &&
                  GlobalJavaSettings::setJavaRegistered(differentCase, false) &&
                  GlobalJavaSettings::addedJavaPaths().contains(first) == (distinctPaths == 2),
              "Java 登记和移除遵守本机路径大小写规则");
        check(GlobalJavaSettings::setJavaRegistered(first, true) &&
                  GlobalJavaSettings::setJavaRegistered(QDir::toNativeSeparators(first), true) &&
                  GlobalJavaSettings::setJavaRegistered(second, true) &&
                  GlobalJavaSettings::addedJavaPaths().size() == before.size() + 2,
              "手动登记按路径去重，保留同版本的多个运行时");
        check(GlobalJavaSettings::javaDetails(second) == QStringLiteral("99.0.1 · Example JDK · amd64"),
              "运行时详情从 release 读取完整版本、发行商和架构");
        const auto choices = GlobalJavaSettings::scanAvailableJavaPaths(fixture.filePath("java")).value(99);
        check(choices.contains(first) && choices.contains(second), "实例和服务端候选包含手动添加的运行时");
        QString picked, reason;
        check(GlobalJavaSettings().serverJavaFor(99, {}, true, &picked, &reason) && picked == first,
              "服务端自动按主版本使用手动登记的运行时", reason);
        check(GlobalJavaSettings::setJavaRegistered(first, false) && QFileInfo::exists(first) &&
                  GlobalJavaSettings::scanLocalJavaVersions().value(99) == second,
              "移除只删除登记，自动选择可回退到同版本的下一条路径");
        check(GlobalJavaSettings::setJavaRegistered(second, false) &&
                  GlobalJavaSettings::addedJavaPaths() == before && QFileInfo::exists(second),
              "移除后保留实际文件和其它登记");
    }

    section("M2. 离线兜底：游戏版本 → Java 主版本对照表");
    {
        const QList<QPair<QString, int>> versionCases = {
            {QStringLiteral("1.12.2"), 8},  {QStringLiteral("1.16.5"), 8},
            {QStringLiteral("1.17"), 16},   {QStringLiteral("1.17.1"), 16},
            {QStringLiteral("1.18"), 17},   {QStringLiteral("1.19.4"), 17},
            {QStringLiteral("1.20.4"), 17}, {QStringLiteral("1.20.5"), 21},
            {QStringLiteral("1.20.6"), 21}, {QStringLiteral("1.21.1"), 21},
            {QStringLiteral("1.21.11"), 21},{QStringLiteral("26.1"), 25},
            {QStringLiteral("26.4"), 25},   {QStringLiteral("26.4.1"), 25},
            {QStringLiteral("1.21.4-pre1"), 21},
            // 快照号与乱写的版本不在表里，不猜
            {QStringLiteral("25w14a"), 0},  {QStringLiteral(""), 0},
            {QStringLiteral("not-a-version"), 0},
        };
        for (const auto &c : versionCases) {
            const int got = GlobalJavaSettings::javaMajorForGameVersion(c.first);
            check(got == c.second,
                  QStringLiteral("对照表 %1 -> Java %2").arg(c.first).arg(c.second),
                  QStringLiteral("实际 %1").arg(got));
        }
    }

    // 真机对账：本机扫出来的每个运行时，两个来源必须说同一个版本。
    GlobalJavaSettings settings;
    const QMap<int, QString> found = settings.scanLocalJavaVersions();
    out() << "  本机扫到 " << found.size() << " 个运行时，逐个与 java -version 对账：\n";
    for (auto it = found.cbegin(); it != found.cend(); ++it) {
        const QString probed = javaVersionOf(it.value());
        // Java 8 问出来是 "1.8.0_51"，其余是 "25.0.1" 这种
        const QString expect = it.key() == 8 ? QStringLiteral("1.8") : QString::number(it.key());
        check(probed.startsWith(expect),
              QStringLiteral("Java %1：扫描结果与 java -version 一致").arg(it.key()),
              QStringLiteral("%1 -> %2").arg(it.value(), probed));
    }

    // pickMinimalJavaAtLeast()：安装加载器要的 Java **只要够新**（不像启动那样要精确主版本，
    // 见 GlobalJavaSettings::installerJavaFor() 的注释）。这是它的全部规则，所以整张表钉死。
    //
    // 「配的那份太老、本机恰好有够新的」那种场景在这儿造不出来（installerJavaFor() 要读环境
    // 变量、扫磁盘），所以只钉这个纯函数 —— 那才是"挑谁"这件事的唯一判据。
    {
        QMap<int, QString> candidates;
        candidates[8] = QStringLiteral("jre8");
        candidates[17] = QStringLiteral("jre17");
        candidates[21] = QStringLiteral("jre21");
        candidates[25] = QStringLiteral("jre25");
        check(GlobalJavaSettings::pickMinimalJavaAtLeast(17, candidates) == QLatin1String("jre17"),
              QStringLiteral("够新的里面取**最小**的（要 17，候选 17/21/25 → 17）"),
              GlobalJavaSettings::pickMinimalJavaAtLeast(17, candidates));
        check(GlobalJavaSettings::pickMinimalJavaAtLeast(18, candidates) == QLatin1String("jre21"),
              QStringLiteral("要 18 时取 21（17 不够新）"),
              GlobalJavaSettings::pickMinimalJavaAtLeast(18, candidates));
        check(GlobalJavaSettings::pickMinimalJavaAtLeast(8, candidates) == QLatin1String("jre8"),
              QStringLiteral("要 Java 8 时不该挑更新的那份（1.16.5 的安装器就得 Java 8）"),
              GlobalJavaSettings::pickMinimalJavaAtLeast(8, candidates));
        check(GlobalJavaSettings::pickMinimalJavaAtLeast(26, candidates).isEmpty(),
              QStringLiteral("一个都不够新 → 空（调用方据此报错，而不是随便挑一个）"));
        check(GlobalJavaSettings::pickMinimalJavaAtLeast(0, candidates).isEmpty() &&
                  GlobalJavaSettings::pickMinimalJavaAtLeast(-1, candidates).isEmpty(),
              QStringLiteral("requiredMajor <= 0（不知道要求）→ 空"));

        QMap<int, QString> withEmpty;
        withEmpty[13] = QString();
        withEmpty[17] = QStringLiteral("jre17");
        check(GlobalJavaSettings::pickMinimalJavaAtLeast(9, withEmpty) == QLatin1String("jre17"),
              QStringLiteral("路径为空的那条不算候选（主版本对得上也不行）"),
              GlobalJavaSettings::pickMinimalJavaAtLeast(9, withEmpty));

        candidates.clear();
        check(GlobalJavaSettings::pickMinimalJavaAtLeast(17, candidates).isEmpty(),
              QStringLiteral("候选是空的时候 → 空"));
    }
}

