#include "Support.hpp"

void runServerRegistryTests() {
    section("ZX. 服务端工作区：Servers 底下谁在住");

    const QString originalDir = AppPaths::minecraftDir();
    QTemporaryDir temp;
    check(temp.isValid(), "ZX0 临时数据根目录建出来了");
    if (!temp.isValid()) {
        return;
    }
    AppPaths::setMinecraftDir(temp.path());
    {
        const bool enabledBefore = DirectorySessionLock::enabled;
        DirectorySessionLock::enabled = true;
        QLockFile other(QDir::temp().filePath(QStringLiteral("wtfml-directory-%1.lock")
            .arg(DirectorySessionLock::keyFor(temp.path()))));
        other.setStaleLockTime(0);
        check(other.tryLock(0), "ZX0 服务端写入口占用夹具取得数据根锁");
        QString problem;
        check(!ServerRegistry::ensureRoot(&problem) && problem.contains(QStringLiteral("占用")),
              "ZX0 服务端根目录创建拒绝占用目录", problem);
        check(!ServerRegistry::writeMeta(QStringLiteral("locked"), {}, &problem), "ZX0 服务端元数据拒绝占用目录");
        check(!ServerRegistry::createServer(QStringLiteral("locked"), {}, &problem), "ZX0 创建服务端拒绝占用目录");
        check(!ServerRegistry::removeServer(QStringLiteral("locked"), &problem), "ZX0 删除服务端拒绝占用目录");
        check(!ServerRegistry::acceptEula(QStringLiteral("locked"), &problem), "ZX0 EULA 写入拒绝占用目录");
        check(!ServerRegistry::writeProperties(QStringLiteral("locked"), {}, &problem), "ZX0 配置写入拒绝占用目录");
        DirectorySessionLock::enabled = enabledBefore;
        check(!QFileInfo::exists(ServerRegistry::rootDir()), "ZX0 拒绝后没有创建服务端半成品目录");
    }
    {
        QString problem;
        check(!ServerRegistry::writeMeta(QStringLiteral("../escape"), {}, &problem)
                  && !ServerRegistry::acceptEula(QStringLiteral("../escape"), &problem)
                  && !ServerRegistry::writeProperties(QStringLiteral("../escape"), {}, &problem)
                  && !QFileInfo::exists(temp.path() + QStringLiteral("/escape")),
              "ZX0 服务端所有写入口拒绝越界目录名");
    }

    // ---------- ZX1. 根目录与空表 ----------
    check(ServerRegistry::rootDir() == temp.path() + QStringLiteral("/servers"),
          "ZX1 根就是 `<数据目录>/servers`", ServerRegistry::rootDir());
    check(ServerRegistry::serverIds().isEmpty(),
          "★ ZX1 根还没建出来 ⇒ 空表（不是错误）");
    QString rootProblem;
    check(ServerRegistry::ensureRoot(&rootProblem) && QDir(ServerRegistry::rootDir()).exists(),
          "ZX1 ensureRoot 把根建出来了", rootProblem);

    // ---------- ZX2. 建一个（我们记的那一份说了算） ----------
    {
        ServerModel::Info info;
        info.name = QStringLiteral("我的服");
        info.flavor = ServerInstall::Flavor::Vanilla;
        info.flavorKnown = true;
        info.gameVersion = QStringLiteral("1.20.1");
        QString problem;
        check(ServerRegistry::createServer(QStringLiteral("Srv1"), info, &problem),
              "ZX2 建出来了", problem);
        check(QFileInfo::exists(AppPaths::serverMetaPath(QStringLiteral("Srv1"))),
              "ZX2 `.wtfml-server` 落在服务端目录里");

        QString describeProblem;
        const ServerRegistry::Entry entry =
            ServerRegistry::describe(QStringLiteral("Srv1"), &describeProblem);
        check(entry.serverId == QStringLiteral("Srv1"), "ZX2 身份是目录名");
        check(entry.name == QStringLiteral("我的服"),
              "ZX2 显示名取我们记的那一份（不是目录名）", entry.name);
        check(entry.flavorKnown && entry.flavor == ServerInstall::Flavor::Vanilla,
              "★ ZX2 自己记的那一档是**已知**的（不打「反推」那句）");
        check(!entry.installed && entry.note.contains(QStringLiteral("缺")),
              "★★ ZX2 还没放 server.jar ⇒ **没装好**，而且说得出缺什么", entry.note);
        check(entry.port == ServerModel::defaultServerPort(),
              "ZX2 没有 server.properties ⇒ 端口是缺省那个", QString::number(entry.port));
        check(!entry.eulaAccepted, "ZX2 还没有 eula.txt ⇒ 没接受");
    }

    // ---------- ZX3. 放一个 server.jar 进去 ⇒ 装好了 ----------
    {
        QFile jar(AppPaths::serverDir(QStringLiteral("Srv1"))
                  + QStringLiteral("/server.jar"));
        if (jar.open(QIODevice::WriteOnly)) {
            jar.write("jar");
            jar.close();
        }
        const ServerRegistry::Entry entry = ServerRegistry::describe(QStringLiteral("Srv1"));
        check(entry.installed,
              "★★ ZX3 盘上出现了 server.jar ⇒ 判成「装好了」（判据是文件，不是我们记的那一句）");
        check(entry.note.isEmpty(), "ZX3 装好之后那句「缺 …」就没了", entry.note);
    }

    // ---------- 单个带后缀的入口：认名字，不打开 JAR ----------
    {
        const QString id = QStringLiteral("RenamedVanillaServer");
        QDir().mkpath(AppPaths::serverDir(id));
        QFile jar(AppPaths::serverDir(id) + QStringLiteral("/26.2-snapshot-1-server.jar"));
        if (jar.open(QIODevice::WriteOnly)) {
            jar.write("not a zip, but the only root jar");
            jar.close();
        }
        const auto entry = ServerRegistry::describe(id);
        check(entry.installed && entry.launchJar == QStringLiteral("26.2-snapshot-1-server.jar"),
              "单个 *-server.jar 按名字直接认成入口，不启动归档扫描",
              entry.note);
    }

    // ---------- Fabric 安装器命名的服务端 JAR：类型和版本从文件名认 ----------
    {
        const QString id = QStringLiteral("FabricNamedServer");
        QDir().mkpath(AppPaths::serverDir(id));
        QFile jar(AppPaths::serverDir(id)
                  + QStringLiteral("/fabric-server-mc.1.20.2-loader.0.16.10-launcher.1.0.1.jar"));
        if (jar.open(QIODevice::WriteOnly)) {
            jar.write("not a zip, but the only root jar");
            jar.close();
        }
        const auto entry = ServerRegistry::describe(id);
        check(entry.installed && entry.flavor == ServerInstall::Flavor::Fabric &&
                  entry.gameVersion == QStringLiteral("1.20.2") &&
                  entry.loaderVersion == QStringLiteral("0.16.10"),
              "Fabric 服务端按文件名识别类型、游戏版本和加载器版本",
              QStringLiteral("%1 / %2 / %3").arg(int(entry.flavor)).arg(entry.gameVersion,
                                                                         entry.loaderVersion));
    }

    // ---------- 改名的启动 JAR ----------
    {
        const QString id = QStringLiteral("ExistingJarServer");
        const QDir dir(AppPaths::serverDir(id));
        QDir().mkpath(dir.filePath(QStringLiteral("plugins")));
        const auto writeFixture = [&](const QString &name, const QByteArray &bytes) {
            QFile file(temp.filePath(name));
            return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
        };
        const QString manifest = QStringLiteral("META-INF/MANIFEST.MF");
        const QString versions = QStringLiteral("META-INF/versions.list");
        const QString jarName = QStringLiteral("自定义 Paper 服务器.jar");
        const QString installer = dir.filePath(QStringLiteral("installer.jar"));
        const QString paper = dir.filePath(jarName);
        check(writeFixture(QStringLiteral("paper.mf"), "Manifest-Version: 1.0\r\nMain-Class: io.papermc.paperclip.\r\n Main\r\n\r\n") &&
                  writeFixture(QStringLiteral("versions.list"), "hash\t1.21.8\t1.21.8/paper-1.21.8.jar\n") &&
                  writeFixture(QStringLiteral("installer.mf"), "Manifest-Version: 1.0\nMain-Class: net.minecraftforge.installer.SimpleInstaller\n\n") &&
                  ZipUtil::createZip(paper, {{manifest, temp.filePath(QStringLiteral("paper.mf"))},
                                             {versions, temp.filePath(QStringLiteral("versions.list"))}}) &&
                  ZipUtil::createZip(installer, {{manifest, temp.filePath(QStringLiteral("installer.mf"))}}) &&
                  QFile::copy(paper, dir.filePath(QStringLiteral("plugins/ignored.jar"))),
              "写入改名的 Paper、安装器及子目录 JAR 夹具");

        auto entry = ServerRegistry::describe(id);
        auto plan = ServerRegistry::jarLaunchPlan(entry);
        check(entry.installed && !entry.flavorKnown && entry.flavor == ServerInstall::Flavor::Paper &&
                  entry.gameVersion == QStringLiteral("1.21.8") && entry.launchJar == jarName && plan.ok &&
                  plan.launchTokens == QStringList{QStringLiteral("-jar"), jarName, QStringLiteral("nogui")} &&
                  !QFileInfo::exists(AppPaths::serverMetaPath(id)),
              "没有安装记录时按改名 JAR 的清单识别 Paper，用实际文件名作为单个启动参数");

        const QString second = dir.filePath(QStringLiteral("other-paper.jar"));
        check(QFile::copy(paper, second), "写入第二个可启动的 JAR");
        entry = ServerRegistry::describe(id);
        check(!entry.installed && !ServerRegistry::jarLaunchPlan(entry).ok &&
                  entry.launchJarProblem.contains(jarName) && entry.launchJarProblem.contains(QStringLiteral("other-paper.jar")),
              "多个可启动的 JAR 时列出候选，阻止自动挑选");

        ServerModel::Info info;
        info.flavor = ServerInstall::Flavor::Paper;
        info.flavorKnown = true;
        check(QFile::remove(second) && ServerRegistry::writeMeta(id, info), "写入已有 Paper 安装记录");
        entry = ServerRegistry::describe(id);
        check(entry.flavorKnown && entry.installed && entry.launchJar == jarName,
              "已有安装记录的 Paper 也可识别改名后的 JAR");
        check(QFile::remove(paper), "只留下根目录的安装器和子目录的 JAR");
        entry = ServerRegistry::describe(id);
        check(!entry.installed && entry.launchJar.isEmpty() && !ServerRegistry::jarLaunchPlan(entry).ok,
              "安装器和子目录中的 JAR 均不能充当启动入口");
    }

    // 在启动准备时从本地 JAR 读取版本，列表识别不触发这一轮读取。
    {
        const QString id = QStringLiteral("RuntimeMetadataServer");
        const QDir dir(AppPaths::serverDir(id));
        QDir().mkpath(dir.path());
        QFile version(temp.filePath(QStringLiteral("runtime-version.json")));
        check(version.open(QIODevice::WriteOnly), "写入原版 JAR 的运行时声明");
        version.write(R"({"id":"1.20.4","java_version":17})");
        version.close();
        check(ZipUtil::createZip(dir.filePath(QStringLiteral("server.jar")),
                                {{QStringLiteral("version.json"), version.fileName()}}),
              "创建不依赖客户端版本文件的服务端 JAR 夹具");
        auto runtime = ServerRegistry::launchRuntimeVersion(ServerRegistry::describe(id));
        check(runtime.gameVersion == QStringLiteral("1.20.4") && runtime.javaMajor == 17,
              "服务端 JAR 声明直接提供 Java 17");
        const QString fabric = dir.filePath(QStringLiteral("fabric-server-launch.jar"));
        check(ZipUtil::createZip(fabric, {{QStringLiteral("irrelevant"), version.fileName()}}),
              "创建独立 Fabric 启动入口");
        auto entry = ServerRegistry::describe(id);
        runtime = ServerRegistry::launchRuntimeVersion(entry);
        check(runtime.gameVersion == QStringLiteral("1.20.4") && runtime.javaMajor == 17,
              "Fabric 启动入口从原版伴随 JAR 获取 Java 版本");
        entry.gameVersion = QStringLiteral("1.21");
        runtime = ServerRegistry::launchRuntimeVersion(entry);
        check(runtime.gameVersion == QStringLiteral("1.21") && runtime.javaMajor == 0,
              "游戏版本不同的伴随 JAR 不覆盖 Java 需求");
    }
    {
        const QString id = QStringLiteral("LegacyRuntimeServer");
        const QDir dir(AppPaths::serverDir(id));
        QDir().mkpath(dir.path());
        QFile version(temp.filePath(QStringLiteral("catserver-version.json")));
        QFile manifest(temp.filePath(QStringLiteral("catserver-manifest.mf")));
        check(version.open(QIODevice::WriteOnly) && manifest.open(QIODevice::WriteOnly),
              "写入 CatServer 运行时夹具");
        version.write(R"({"id":"1.12.2-CatServer4168d848"})");
        manifest.write("Manifest-Version: 1.0\r\nMain-Class: catserver.server.CatServerLaunch\r\n\r\n");
        version.close();
        manifest.close();
        check(ZipUtil::createZip(dir.filePath(QStringLiteral("CatServer-universal.jar")),
                                {{QStringLiteral("version.json"), version.fileName()},
                                 {QStringLiteral("META-INF/MANIFEST.MF"), manifest.fileName()}}),
              "创建旧版 CatServer 入口");
        const auto runtime = ServerRegistry::launchRuntimeVersion(ServerRegistry::describe(id));
        check(runtime.gameVersion == QStringLiteral("1.12.2") && runtime.javaMajor == 8,
              "旧版 CatServer 使用 Java 8");
    }

    // ---------- ZX4. EULA 真存真读 ----------
    {
        QString problem;
        check(ServerRegistry::acceptEula(QStringLiteral("Srv1"), &problem),
              "ZX4 写下一份接受的 eula.txt", problem);
        check(ServerRegistry::readEula(QStringLiteral("Srv1")),
              "★ ZX4 写下去之后读回来就是「已接受」");
        check(ServerRegistry::describe(QStringLiteral("Srv1")).eulaAccepted,
              "ZX4 describe 那一行也跟着是「已接受」");
    }

    // ---------- ZX5. server.properties 真存真读 ----------
    {
        QString problem;
        ServerModel::Properties props;
        props.setValue(QStringLiteral("server-port"), QStringLiteral("25566"));
        props.setValue(QStringLiteral("motd"), QStringLiteral("我的服务器"));
        check(ServerRegistry::writeProperties(QStringLiteral("Srv1"), props, &problem),
              "ZX5 写 server.properties", problem);
        QString readProblem;
        const ServerModel::Properties back =
            ServerRegistry::readProperties(QStringLiteral("Srv1"), &readProblem);
        check(readProblem.isEmpty(), "ZX5 读回来没报毛病", readProblem);
        check(ServerModel::serverPortOf(back) == 25566 &&
                  back.value(QStringLiteral("motd")) == QStringLiteral("我的服务器"),
              "★ ZX5 端口和中文都逐字回来了（按 UTF-8 写、按 UTF-8 读）");
        check(ServerRegistry::describe(QStringLiteral("Srv1")).port == 25566,
              "ZX5 describe 那一行的端口跟着变");
    }

    // ---------- ZX6. 从外面拖进来的：没有我们记的那一份 ⇒ 从文件反推 ----------
    {
        const QString dir = AppPaths::serverDir(QStringLiteral("Paper1"));
        QDir().mkpath(dir + QStringLiteral("/libraries/net/minecraftforge/forge/1.20.1-47.2.0"));
        const auto touch = [](const QString &path) {
            QFile file(path);
            if (file.open(QIODevice::WriteOnly)) {
                file.write("x");
                file.close();
            }
        };
        touch(dir + QStringLiteral(
                       "/libraries/net/minecraftforge/forge/1.20.1-47.2.0/win_args.txt"));
        touch(dir + QStringLiteral("/user_jvm_args.txt"));

        const ServerRegistry::Entry entry = ServerRegistry::describe(QStringLiteral("Paper1"));
        check(!entry.flavorKnown,
              "★★ ZX6 没有 `.wtfml-server` ⇒ 那一档是**反推**的（标成「猜的」）");
        check(entry.flavor == ServerInstall::Flavor::Forge,
              "★★ ZX6 从 libraries 那张 win_args.txt 反推成 Forge", entry.name);
        check(entry.installed,
              "ZX6 两张参数文件都在 ⇒ 判成装好了");
        check(entry.note.contains(QStringLiteral("推断得出")),
              "★ ZX6 那一行写着「这一档是反推的」，让用户点一下确认");
        check(entry.name == QStringLiteral("Paper1"),
              "ZX6 没有我们记的名字 ⇒ 显示名退回目录名");
    }

    // ---------- ZX7. 名字的清洗 / 去重 ----------
    {
        check(ServerRegistry::sanitizeId(QStringLiteral("a/b:c")) == QStringLiteral("a_b_c"),
              "ZX7 路径分隔符和冒号换成下划线", ServerRegistry::sanitizeId(QStringLiteral("a/b:c")));
        check(ServerRegistry::sanitizeId(QStringLiteral("  .hidden ")) == QStringLiteral("hidden"),
              "★ ZX7 首尾的点和空白摘掉（Windows 存下去会自己吃掉，不如先摘）");
        check(ServerRegistry::sanitizeId(QStringLiteral("Server1.20.1")) ==
                  QStringLiteral("Server1.20.1"),
              "★ ZX7 名字里的点**不摘**（`Server1.20.1` 是用户真机上那种叫法）");
        // 空格必须原样留着（真机上的名字就有带空格的）。这一条专门盯"s 那串禁字符里
        // 混进一个空格"那种写法 —— 症状是每个空格都被换成下划线。
        check(ServerRegistry::sanitizeId(QStringLiteral("我的 服务端 2")) ==
                  QStringLiteral("我的 服务端 2"),
              "★★ ZX7 名字里的空格**原样留着**（不许被当成禁字符换掉）",
              ServerRegistry::sanitizeId(QStringLiteral("我的 服务端 2")));
        check(ServerRegistry::sanitizeId(QString()).isEmpty(),
              "ZX7 洗空了 ⇒ 空串（调用方得让用户重敲）");
        check(ServerRegistry::uniqueServerId(QStringLiteral("Srv1")) == QStringLiteral("Srv1-2"),
              "★★ ZX7 撞名了就加后缀（Srv1 已存在 ⇒ Srv1-2）",
              ServerRegistry::uniqueServerId(QStringLiteral("Srv1")));
        check(ServerRegistry::uniqueServerId(QStringLiteral("全新")) == QStringLiteral("全新"),
              "ZX7 没撞名的原样");
        check(ServerRegistry::defaultServerName(ServerInstall::Flavor::Vanilla,
                                                QStringLiteral("1.20.1")) ==
                  QStringLiteral("Server1.20.1"),
              "ZX7 默认名照用户真机上那份叫法（Server<版本>）");
        check(ServerRegistry::defaultServerName(ServerInstall::Flavor::Vanilla, QString()) ==
                  QStringLiteral("Server"),
              "ZX7 不知道版本就回 Server");
    }

    // ---------- ZX8. 删之前那三道闸 ----------
    {
        check(!ServerRegistry::removeServer(QString(), nullptr),
              "★★ ZX8 空 id 不许删");
        check(!ServerRegistry::removeServer(QStringLiteral("."), nullptr) &&
                  !ServerRegistry::removeServer(QStringLiteral(".."), nullptr),
              "★★ ZX8 `.` / `..` 不许删（那是根）");
        check(!ServerRegistry::removeServer(QStringLiteral("a/b"), nullptr) &&
                  !ServerRegistry::removeServer(QStringLiteral("a\\b"), nullptr),
              "★★ ZX8 带路径分隔符的不许删（别删到根外面去）");
        check(ServerRegistry::removeServer(QStringLiteral("不存在的服"), nullptr),
              "ZX8 本来就不在 = 已经达成目的（回 true）");
    }

    // ---------- ZX8.5 「异常退出后自动重启」那一格：读不懂就不写 ----------
    {
        const QString metaPath = AppPaths::serverMetaPath(QStringLiteral("Srv1"));
        QFile file(metaPath);
        check(file.open(QIODevice::ReadOnly), "ZX8.5 先拿到那一份记录");
        const QByteArray before = file.readAll();
        file.close();
        check(!before.isEmpty(), "ZX8.5 那一份不是空的");

        const QByteArray corruptBytes = QStringLiteral("{ 这不是 JSON").toUtf8();
        QFile broken(metaPath);
        check(broken.open(QIODevice::WriteOnly | QIODevice::Truncate), "ZX8.5 把它弄坏");
        broken.write(corruptBytes);
        broken.close();

        QString problem;
        check(!ServerRegistry::setRestartOnCrash(QStringLiteral("Srv1"), true, &problem),
              "★★ ZX8.5 读不懂的那一份不许被一份空记录顶掉", problem);
        check(!problem.isEmpty(), "ZX8.5 而且说得出为什么");

        QFile after(metaPath);
        check(after.open(QIODevice::ReadOnly), "ZX8.5 坏的那份还在");
        const QByteArray untouched = after.readAll();
        after.close();
        check(untouched == corruptBytes, "★★ ZX8.5 一个字节都没动", QString::fromUtf8(untouched));

        // 修回来之后照常能写：而且**别的格还在**（这一格不是整份重建）。
        QFile restore(metaPath);
        check(restore.open(QIODevice::WriteOnly | QIODevice::Truncate), "ZX8.5 先修回来");
        restore.write(before);
        restore.close();
        QString okProblem;
        check(ServerRegistry::setRestartOnCrash(QStringLiteral("Srv1"), true, &okProblem),
              "ZX8.5 好的那一份照常写进去", okProblem);
        const ServerModel::Info reread = ServerRegistry::readMeta(QStringLiteral("Srv1"));
        check(reread.restartOnCrash, "★ ZX8.5 写下去之后读回来就是「打开」");
        check(reread.gameVersion == QStringLiteral("1.20.1"),
              "★ ZX8.5 同一份记录里别的格（游戏版本）还在 —— 这一项不是整份重写", reread.gameVersion);

        // ZX8.6：**未知字段**也要活过一次读—改—写。
        // `ServerModel::toJson()` 只认识自己那几格，照它整份重建会把「更新的启动器写的」
        // 或「用户手写的」键一起抹掉；writeMeta 现在先读盘上那份当底、再盖已知字段。
        QJsonObject seeded = QJsonDocument::fromJson(before).object();
        seeded.insert(QStringLiteral("futureField"), QStringLiteral("keep-me"));
        QFile reseed(metaPath);
        check(reseed.open(QIODevice::WriteOnly | QIODevice::Truncate), "ZX8.6 摆一份带未知字段的记录");
        reseed.write(QJsonDocument(seeded).toJson());
        reseed.close();
        QString keepProblem;
        check(ServerRegistry::setRestartOnCrash(QStringLiteral("Srv1"), true, &keepProblem),
              "ZX8.6 在它上面改一格", keepProblem);
        QFile rawAfter(metaPath);
        check(rawAfter.open(QIODevice::ReadOnly), "ZX8.6 读回原始字节");
        const QJsonObject afterObject = QJsonDocument::fromJson(rawAfter.readAll()).object();
        rawAfter.close();
        check(afterObject.value(QStringLiteral("futureField")).toString() == QStringLiteral("keep-me"),
              "★★ ZX8.6 未知字段活过一次读—改—写（不是照结构体重建整份）",
              QString::fromUtf8(QJsonDocument(afterObject).toJson(QJsonDocument::Compact)));
        check(afterObject.value(QStringLiteral("restartOnCrash")).toBool(false),
              "ZX8.6 已知字段照常写进去");

        // ZX8.8：**恢复默认值也要落盘** —— 打开过之后关掉，回读必须真的是关。
        // `toJson()` 对 `restartOnCrash == false` 是省略的，只"盖"不"清"时盘上旧
        // `true` 会一直活着（这就是本轮复核确认的回归）。
        {
            QString problemOn;
            check(ServerRegistry::setRestartOnCrash(QStringLiteral("Srv1"), true, &problemOn),
                  "ZX8.8 先打开自动重启", problemOn);
            QString problemOff;
            check(ServerRegistry::setRestartOnCrash(QStringLiteral("Srv1"), false, &problemOff),
                  "★ ZX8.8 再关掉", problemOff);
            const ServerModel::Info off = ServerRegistry::readMeta(QStringLiteral("Srv1"));
            check(!off.restartOnCrash,
                  "★★ ZX8.8 关掉之后读回来就是「关」（默认值省略时也要把旧 true 清掉）");
            QFile raw(metaPath);
            check(raw.open(QIODevice::ReadOnly), "ZX8.8 读回原始字节");
            const QJsonObject object = QJsonDocument::fromJson(raw.readAll()).object();
            raw.close();
            check(!object.contains(QStringLiteral("restartOnCrash")),
                  "★ ZX8.8 盘上那格旧值也不留了（默认值不写成 false，直接把键去掉）",
                  QString::fromUtf8(QJsonDocument(object).toJson(QJsonDocument::Compact)));
            check(object.value(QStringLiteral("futureField")).toString() == QStringLiteral("keep-me"),
                  "ZX8.8 清默认值时未知字段照样在");
        }

        // ZX8.9：非默认的重试次数回到默认，同样要清掉。
        {
            ServerModel::Info info = ServerRegistry::readMeta(QStringLiteral("Srv1"));
            info.restartMaxAttempts = 7;
            QString writeProblem;
            check(ServerRegistry::writeMeta(QStringLiteral("Srv1"), info, &writeProblem),
                  "ZX8.9 先写一个非默认次数", writeProblem);
            ServerModel::Info back = ServerRegistry::readMeta(QStringLiteral("Srv1"));
            check(back.restartMaxAttempts == 7, "ZX8.9 读回非默认次数",
                  QString::number(back.restartMaxAttempts));
            back.restartMaxAttempts = ServerRestart::kDefaultMaxAttempts;
            QString resetProblem;
            check(ServerRegistry::writeMeta(QStringLiteral("Srv1"), back, &resetProblem),
                  "ZX8.9 再写回默认", resetProblem);
            const ServerModel::Info def = ServerRegistry::readMeta(QStringLiteral("Srv1"));
            check(def.restartMaxAttempts == ServerRestart::kDefaultMaxAttempts,
                  "★★ ZX8.9 恢复默认后读回默认（旧值清掉）",
                  QString::number(def.restartMaxAttempts));
            QFile raw(metaPath);
            check(raw.open(QIODevice::ReadOnly), "ZX8.9 读回原始字节");
            const QJsonObject object = QJsonDocument::fromJson(raw.readAll()).object();
            raw.close();
            check(!object.contains(QStringLiteral("restartMaxAttempts")),
                  "★ ZX8.9 默认值不落键");
        }

        // ZX8.10：可选已知字段（javaPath）清空也是"删键"，未知字段仍然保留。
        {
            ServerModel::Info info = ServerRegistry::readMeta(QStringLiteral("Srv1"));
            info.javaPath = QStringLiteral("C:/Program Files/Java/bin/java.exe");
            QString writeProblem;
            check(ServerRegistry::writeMeta(QStringLiteral("Srv1"), info, &writeProblem),
                  "ZX8.10 先写一个指定 Java", writeProblem);
            ServerModel::Info cleared = ServerRegistry::readMeta(QStringLiteral("Srv1"));
            check(cleared.javaPath == info.javaPath, "ZX8.10 读回指定 Java", cleared.javaPath);
            const QString global = QStringLiteral("D:/global/bin/java.exe");
            check(!cleared.usesAutomaticJava(true) && cleared.configuredJavaPath(global) == info.javaPath,
                  "ZX8.10 固定服务端路径优先于全局自动模式");
            cleared.javaPath.clear();
            cleared.autoJava = true;
            cleared.followGlobalMemory = true;
            check(ServerRegistry::writeMeta(QStringLiteral("Srv1"), cleared, &writeProblem) &&
                      ServerRegistry::readMeta(QStringLiteral("Srv1")).usesAutomaticJava(false) &&
                      ServerRegistry::readMeta(QStringLiteral("Srv1")).configuredJavaPath(global).isEmpty(),
                  "ZX8.10 服务端单独自动选择时不带入全局指定路径", writeProblem);
            const auto follow = ServerRegistry::readMeta(QStringLiteral("Srv1"));
            check(follow.followGlobalMemory && !follow.usesScriptMemory(4LL << 30),
                  "ZX8.10 跟随全局的选择独立于脚本内存并能读回");
            cleared.autoJava = false;
            cleared.followGlobalMemory = false;
            QString clearProblem;
            check(ServerRegistry::writeMeta(QStringLiteral("Srv1"), cleared, &clearProblem),
                  "ZX8.10 再清空这一格", clearProblem);
            const ServerModel::Info after = ServerRegistry::readMeta(QStringLiteral("Srv1"));
            check(after.javaPath.isEmpty(), "★★ ZX8.10 清空之后读回来是空（旧路径不残留）",
                  after.javaPath);
            check(after.usesAutomaticJava(true) && !after.usesAutomaticJava(false) &&
                      after.configuredJavaPath(global) == global,
                  "ZX8.10 取消单独选择后跟随全局模式和路径");
            QFile raw(metaPath);
            check(raw.open(QIODevice::ReadOnly), "ZX8.10 读回原始字节");
            const QJsonObject object = QJsonDocument::fromJson(raw.readAll()).object();
            raw.close();
            check(!object.contains(QStringLiteral("javaPath")) && !object.contains(QStringLiteral("autoJava")) &&
                      !object.contains(QStringLiteral("memoryMb")) && !object.contains(QStringLiteral("followGlobalMemory")) &&
                      after.usesScriptMemory(4LL << 30),
                  "★ ZX8.10 空字符串/0 不落键");
            check(object.value(QStringLiteral("futureField")).toString() == QStringLiteral("keep-me"),
                  "ZX8.10 未知字段照样保留");
        }
    }

    // ---------- ZX8.7. 大得不像一份记录的：当读不懂，不读进内存也不覆盖 ----------
    {
        const QString hugeMetaPath = AppPaths::serverMetaPath(QStringLiteral("Srv1"));
        QFile big(hugeMetaPath);
        check(big.open(QIODevice::WriteOnly | QIODevice::Truncate), "ZX8.7 摆一份超大记录");
        const QByteArray junk(5 * 1024 * 1024, 'x');
        check(big.write(junk) == junk.size(), "ZX8.7 写进去 5 MiB");
        big.close();
        QString readProblem;
        const ServerModel::Info info = ServerRegistry::readMeta(QStringLiteral("Srv1"), &readProblem);
        check(info.gameVersion.isEmpty() && readProblem.contains(QStringLiteral("体积异常")),
              "★★ ZX8.7 超过 4 MiB 的记录按读不懂处理（不先 readAll 再说）", readProblem);
        QString toggleProblem;
        check(!ServerRegistry::setRestartOnCrash(QStringLiteral("Srv1"), true, &toggleProblem),
              "ZX8.7 读不懂就不写（和 ZX8.5 同一条规矩）", toggleProblem);
        QFile verify(hugeMetaPath);
        check(verify.open(QIODevice::ReadOnly) && verify.size() == junk.size(),
              "ZX8.7 那一份原样还在、没被覆盖");
    }

    // ---------- ZX10. 根目录里的启动脚本（.bat）：认得出来的那一份说了算 ----------
    {
        const QString id = QStringLiteral("ScriptServer");
        const QDir dir(AppPaths::serverDir(id));
        QDir().mkpath(dir.path());
        const auto write = [&](const QString &name, const QByteArray &bytes) {
            QFile file(dir.filePath(name));
            return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
        };
        check(write(QStringLiteral("paper.jar"), QByteArrayLiteral("not a zip"))
                  && write(QStringLiteral("start.bat"),
                           QByteArrayLiteral("@echo off\r\n"
                                             "java -Xms1G -Xmx4G -jar paper.jar nogui\r\n"
                                             "pause\r\n")),
              "ZX10 写入 jar 与启动脚本夹具");

        const ServerRegistry::Entry entry = ServerRegistry::describe(id);
        check(entry.installed && entry.startScript == QStringLiteral("start.bat")
                  && entry.startScriptProblem.isEmpty() && entry.startScriptArgs.ok
                  && entry.launchJar == QStringLiteral("paper.jar"),
              "★ ZX10 启动脚本被采用，入口取自脚本", entry.note);
        const ServerInstall::Plan plan = ServerRegistry::jarLaunchPlan(entry);
        check(plan.ok
                  && plan.launchTokens == QStringList{QStringLiteral("-Xms1G"), QStringLiteral("-Xmx4G"),
                                                      QStringLiteral("-jar"), QStringLiteral("paper.jar"),
                                                      QStringLiteral("nogui")}
                  && plan.launchJvmArgsIndex == 2,
              "★★ ZX10 那条命令按脚本拼，启动器那几项插在入口之前",
              plan.launchTokens.join(QLatin1Char(' ')));
        const QStringList withMemory = ServerRun::launchArguments(plan, 2048);
        check(withMemory == QStringList{QStringLiteral("-Xms1G"), QStringLiteral("-Xmx4G"),
                                        QStringLiteral("-Xmx2048m"), QStringLiteral("-jar"),
                                        QStringLiteral("paper.jar"), QStringLiteral("nogui")},
              "★★ ZX10 启动器的内存接在脚本那几项后面（java 取最后一个 -Xmx）",
              withMemory.join(QLatin1Char(' ')));
    }

    // ---------- ZX10.1 只有脚本：入口在子目录里，根目录一个 jar 都没有 ----------
    {
        const QString id = QStringLiteral("ScriptOnlyServer");
        const QDir dir(AppPaths::serverDir(id));
        QDir().mkpath(dir.filePath(QStringLiteral("jar")));
        const auto write = [&](const QString &name, const QByteArray &bytes) {
            QFile file(dir.filePath(name));
            return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
        };
        check(write(QStringLiteral("jar/server.jar"), QByteArrayLiteral("not a zip"))
                  && write(QStringLiteral("start.bat"),
                           QByteArrayLiteral("java -Xmx2G -jar jar/server.jar nogui\r\n")),
              "ZX10.1 写入子目录入口与启动脚本夹具");
        const ServerRegistry::Entry entry = ServerRegistry::describe(id);
        check(entry.installed && entry.launchJar == QStringLiteral("jar/server.jar")
                  && entry.startScript == QStringLiteral("start.bat"),
              "★★ ZX10.1 只有脚本的服务端不再判成「未安装」", entry.note);
        const ServerInstall::Plan plan = ServerRegistry::jarLaunchPlan(entry);
        check(plan.ok
                  && plan.launchTokens == QStringList{QStringLiteral("-Xmx2G"), QStringLiteral("-jar"),
                                                      QStringLiteral("jar/server.jar"), QStringLiteral("nogui")},
              "★ ZX10.1 子目录入口原样进命令", plan.launchTokens.join(QLatin1Char(' ')));
    }

    // ---------- ZX10.2 脚本没写 nogui：补一个（启动器要它的 stdout / stdin） ----------
    {
        const QString id = QStringLiteral("ScriptNoGuiServer");
        const QDir dir(AppPaths::serverDir(id));
        QDir().mkpath(dir.path());
        const auto write = [&](const QString &name, const QByteArray &bytes) {
            QFile file(dir.filePath(name));
            return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
        };
        check(write(QStringLiteral("server.jar"), QByteArrayLiteral("not a zip"))
                  && write(QStringLiteral("start.bat"), QByteArrayLiteral("java -jar server.jar\r\n")),
              "ZX10.2 写入夹具");
        const ServerInstall::Plan plan = ServerRegistry::jarLaunchPlan(ServerRegistry::describe(id));
        check(plan.ok
                  && plan.launchTokens == QStringList{QStringLiteral("-jar"), QStringLiteral("server.jar"),
                                                      QStringLiteral("nogui")}
                  && plan.launchJvmArgsIndex == 0,
              "★★ ZX10.2 脚本缺 nogui 时补一个", plan.launchTokens.join(QLatin1Char(' ')));
    }

    // ---------- ZX10.3 认不出的脚本：不采用，说得出原因，退回按目录里的文件启动 ----------
    {
        const QString id = QStringLiteral("ScriptMissingEntry");
        const QDir dir(AppPaths::serverDir(id));
        QDir().mkpath(dir.path());
        QFile script(dir.filePath(QStringLiteral("start.bat")));
        check(script.open(QIODevice::WriteOnly)
                  && script.write(QByteArrayLiteral("java -jar missing.jar nogui\r\n")) > 0,
              "ZX10.3 写入指向不存在入口的脚本");
        script.close();
        const ServerRegistry::Entry entry = ServerRegistry::describe(id);
        check(entry.startScript.isEmpty() && !entry.startScriptProblem.isEmpty()
                  && entry.startScriptProblem.contains(QStringLiteral("missing.jar")) && !entry.installed,
              "★★ ZX10.3 入口文件不存在 ⇒ 脚本不采用、原因里点得出是哪个文件", entry.startScriptProblem);

        const QString twins = QStringLiteral("ScriptTwins");
        const QDir twinsDir(AppPaths::serverDir(twins));
        QDir().mkpath(twinsDir.path());
        const auto write = [&](const QString &name, const QByteArray &bytes) {
            QFile file(twinsDir.filePath(name));
            return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
        };
        check(write(QStringLiteral("server.jar"), QByteArrayLiteral("not a zip"))
                  && write(QStringLiteral("a.bat"), QByteArrayLiteral("java -jar server.jar nogui\r\n"))
                  && write(QStringLiteral("b.bat"), QByteArrayLiteral("java -jar server.jar nogui\r\n")),
              "ZX10.3 写入两份都能认的脚本");
        const ServerRegistry::Entry ambiguous = ServerRegistry::describe(twins);
        check(ambiguous.startScript.isEmpty()
                  && ambiguous.startScriptProblem.contains(QStringLiteral("a.bat"))
                  && ambiguous.startScriptProblem.contains(QStringLiteral("b.bat"))
                  && ambiguous.installed,
              "★★ ZX10.3 两份都能认的脚本 ⇒ 不猜哪一个，退回按 jar 启动", ambiguous.startScriptProblem);

        check(write(QStringLiteral("b.bat"), QByteArrayLiteral("java -jar other.jar\r\n")) &&
                  ServerRegistry::describe(twins).startScript == QStringLiteral("a.bat"),
              "第二份脚本缺少入口时采用第一份");
        check(write(QStringLiteral("other.jar"), QByteArrayLiteral("another")) &&
                  ServerRegistry::describe(twins).startScript.isEmpty(),
              "只补齐第二个入口也要重新发现启动脚本歧义");
    }

    // ---------- ZX10.4 根目录有多个候选 JAR：由脚本裁决 ----------
    {
        const QString id = QStringLiteral("ScriptPicksJar");
        const QDir dir(AppPaths::serverDir(id));
        QDir().mkpath(dir.path());
        const auto write = [&](const QString &name, const QByteArray &bytes) {
            QFile file(dir.filePath(name));
            return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
        };
        check(write(QStringLiteral("a.jar"), QByteArrayLiteral("not a zip"))
                  && write(QStringLiteral("b.jar"), QByteArrayLiteral("not a zip"))
                  && write(QStringLiteral("start.bat"), QByteArrayLiteral("java -jar b.jar nogui\r\n")),
              "ZX10.4 写入两个根目录 jar 与脚本");
        const ServerRegistry::Entry entry = ServerRegistry::describe(id);
        check(entry.installed && entry.startScript == QStringLiteral("start.bat")
                  && entry.launchJar == QStringLiteral("b.jar") && entry.launchJarProblem.isEmpty(),
              "★★ ZX10.4 多个候选 JAR 时按脚本选，歧义那句话不再拦着启动", entry.note);
        const QString stale = QStringLiteral("libraries/net/minecraftforge/forge/1.16.5-36.2.42");
        check(QDir().mkpath(dir.filePath(stale)) &&
                  write(stale + QStringLiteral("/win_args.txt"), "forge.Main --fml.mcVersion 1.16.5"),
              "写入废弃的 Forge 参数文件");
        const auto selected = ServerRegistry::describe(id);
        check(selected.installed && selected.forgeArgsPath.isEmpty() &&
                  ServerRegistry::launchRuntimeVersion(selected).gameVersion != QStringLiteral("1.16.5"),
              "批处理指定 JAR 后不从残留加载器推断游戏和 Java 版本");
    }

    // ---------- ZX10.5 没有安装记录的 Forge：按目录里的参数文件拼 ----------
    {
        const QString id = QStringLiteral("ForgeNoMeta");
        const QString argsPath = QStringLiteral("libraries/net/minecraftforge/forge/1.20.1-47.2.0/win_args.txt");
        const QDir dir(AppPaths::serverDir(id));
        QDir().mkpath(dir.filePath(QStringLiteral("libraries/net/minecraftforge/forge/1.20.1-47.2.0")));
        const auto write = [&](const QString &name, const QByteArray &bytes) {
            QFile file(dir.filePath(name));
            return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
        };
        check(write(argsPath, QByteArrayLiteral("x")) && write(QStringLiteral("user_jvm_args.txt"), QByteArrayLiteral("")),
              "ZX10.5 写入两张参数文件");
        const ServerRegistry::Entry entry = ServerRegistry::describe(id);
        check(entry.installed && entry.forgeArgsPath == argsPath && entry.launchJar.isEmpty(),
              "★ ZX10.5 那一行记下了参数文件的相对路径", entry.forgeArgsPath);
        const ServerInstall::Plan plan = ServerRegistry::forgeArgsLaunchPlan(entry);
        check(plan.ok
                  && plan.launchTokens == QStringList{QStringLiteral("@user_jvm_args.txt"),
                                                      QLatin1Char('@') + argsPath, QStringLiteral("nogui")}
                  && plan.launchJvmArgsIndex == 1,
              "★★ ZX10.5 没有安装记录也能拼出启动命令（内存夹在两张文件中间）",
              plan.launchTokens.join(QLatin1Char(' ')));
        check(write(argsPath, "-Xms128m -Xmx256m forge.Main --fml.mcVersion 1.20.1") &&
                  write(QStringLiteral("user_jvm_args.txt"), "-Xms128m -Xmx256m"),
              "两份参数文件均指定堆大小");
        const auto verifyHeap = [&](const ServerInstall::Plan &selected) {
            const auto args = ServerRun::launchArguments(selected, 64);
            const int main = args.indexOf(QStringLiteral("forge.Main"));
            check(selected.ok && main >= 4 && args.at(main - 2) == QStringLiteral("-Xmx64m") &&
                      args.at(main - 1) == QStringLiteral("-Xms67108864") &&
                      args.indexOf(QStringLiteral("-Xmx256m")) < main - 2 &&
                      args.last() == QStringLiteral("nogui"),
                  "手动内存覆盖入口文件的堆上限，初始堆不超过上限", args.join(QLatin1Char(' ')));
        };
        verifyHeap(ServerRegistry::forgeArgsLaunchPlan(ServerRegistry::describe(id)));
        check(write(QStringLiteral("run.bat"), QStringLiteral("java @user_jvm_args.txt @%1 %*").arg(argsPath).toUtf8()),
              "写入调用两份参数文件的 Forge 脚本");
        verifyHeap(ServerRegistry::jarLaunchPlan(ServerRegistry::describe(id)));
    }
    {
        const QString id = QStringLiteral("NestedScriptOnly");
        const QDir root(AppPaths::serverDir(id));
        const auto write = [&](const QString &name, const QByteArray &bytes) {
            QFile file(root.filePath(name));
            return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
        };
        check(QDir().mkpath(root.filePath(QStringLiteral("pack/bin"))) &&
                  write(QStringLiteral("pack/bin/server.jar"), "test") &&
                  write(QStringLiteral("pack/start.bat"), "java -jar bin/server.jar nogui\n") &&
                  ZipUtil::createZip(root.filePath(QStringLiteral("helper.jar")),
                                     {{QStringLiteral("readme"), root.filePath(QStringLiteral("pack/start.bat"))}}),
              "外层只有辅助 JAR，内层只有脚本和子目录入口");
        const auto entry = ServerRegistry::describe(id);
        check(entry.installed && entry.dirPath == root.filePath(QStringLiteral("pack")) &&
                  entry.startScript == QStringLiteral("start.bat") && entry.launchJar == QStringLiteral("bin/server.jar"),
              "没有 EULA 和配置的首次启动也能定位内层脚本", entry.note);
    }

    // ---------- ZX9. 真删一个 ----------
    {
        const QString id = QStringLiteral("NeoForgeMultipleVersions");
        const QDir dir(AppPaths::serverDir(id));
        const QString prefix = QStringLiteral("libraries/net/neoforged/neoforge/");
        const QString selected = prefix + QStringLiteral("21.1.203/win_args.txt");
        const auto write = [&](const QString &name, const QByteArray &content) {
            const QString target = dir.filePath(name);
            if (!QDir().mkpath(QFileInfo(target).absolutePath())) return false;
            QFile file(target);
            return file.open(QIODevice::WriteOnly) && file.write(content) == content.size();
        };
        check(write(selected, QByteArrayLiteral("net.neoforged.Main --fml.mcVersion 1.21.1\n")) &&
                  write(prefix + QStringLiteral("21.1.185/win_args.txt"),
                        QByteArrayLiteral("net.neoforged.Main --fml.mcVersion 1.21.1\n")) &&
                  write(QStringLiteral("user_jvm_args.txt"), QByteArrayLiteral("# Memory\n-Xms6G\n-Xmx8G\n")),
              "多个 NeoForge 入口夹具写入完成");
        auto entry = ServerRegistry::describe(id);
        check(!entry.installed && !entry.launchJarProblem.isEmpty(), "没有指定入口时拒绝猜测 NeoForge 版本");
        ServerModel::Info info;
        info.flavor = ServerInstall::Flavor::NeoForge;
        info.flavorKnown = true;
        info.loaderVersion = QStringLiteral("21.1.185");
        check(ServerRegistry::writeMeta(id, info) && ServerRegistry::describe(id).installed,
              "已有加载器版本记录可以选择对应文件");
        check(write(QStringLiteral("run.bat"),
                    QStringLiteral("java @user_jvm_args.txt @%1 %*\n").arg(selected).toUtf8()),
              "写入指定新版加载器的批处理");
        entry = ServerRegistry::describe(id);
        const auto runtime = ServerRegistry::launchRuntimeVersion(entry);
        const auto plan = ServerRegistry::jarLaunchPlan(entry);
        check(entry.startScript == QStringLiteral("run.bat") && entry.forgeArgsPath == selected &&
                  runtime.gameVersion == QStringLiteral("1.21.1") && runtime.javaMajor == 21,
              "真实批处理优先于旧记录，从所选入口识别 Minecraft 版本并选 Java 21");
        check(!ServerRun::launchArguments(plan, 0).contains(QStringLiteral("-Xmx4096m")) &&
                  ServerRun::launchArguments(plan, 4096).mid(1, 3) ==
                      QStringList{QStringLiteral("-Xmx4096m"), QStringLiteral("-Xms4294967296"),
                                  QLatin1Char('@') + selected},
              "继承服务端内存，手动降低上限时同步缩小初始堆");
    }
    {
        const QString id = QStringLiteral("NestedServer");
        const QDir outer(AppPaths::serverDir(id));
        const QString nested = outer.filePath(QStringLiteral("26.1.2"));
        const auto write = [&](const QString &name, const QByteArray &content) {
            QFile file(outer.filePath(name));
            return file.open(QIODevice::WriteOnly) && file.write(content) == content.size();
        };
        check(QDir().mkpath(nested) &&
                  write(QStringLiteral("26.1.2/server.jar"), QByteArrayLiteral("server")) &&
                  write(QStringLiteral("26.1.2/server.properties"), QByteArrayLiteral("server-port=35252\n")) &&
                  write(QStringLiteral("server.properties"), QByteArrayLiteral("server-port=25565\n")),
              "准备内层服务端与外层旧配置");
        const auto entry = ServerRegistry::describe(id);
        check(entry.installed && entry.dirPath == nested && entry.port == 35252,
              "套层服务端使用内层入口和配置");
        check(ServerRegistry::acceptEula(id) && QFileInfo::exists(QDir(nested).filePath(QStringLiteral("eula.txt"))) &&
                  !QFileInfo::exists(outer.filePath(QStringLiteral("eula.txt"))),
              "接受 EULA 只写入内层目录");
        check(QDir().mkpath(outer.filePath(QStringLiteral("extra"))) &&
                  write(QStringLiteral("extra/server.jar"), QByteArrayLiteral("other")) &&
                  ServerRegistry::workingDirectory(id) == outer.path(),
              "多个内层候选时保留外层目录");
    }
    {
        const QString dir = AppPaths::serverDir(QStringLiteral("Srv1"));
        check(QDir(dir).exists(), "ZX9 删之前那个目录在");
        check(ServerRegistry::removeServer(QStringLiteral("Srv1"), nullptr),
              "ZX9 删成功");
        check(!QDir(dir).exists(), "ZX9 目录连带里面的文件都没了");
        check(!ServerRegistry::serverIds().contains(QStringLiteral("Srv1")),
              "ZX9 列表里也不再是它");
    }

    AppPaths::setMinecraftDir(originalDir);
    check(AppPaths::minecraftDir() == originalDir, "ZX9 数据根目录换回来了");
}



