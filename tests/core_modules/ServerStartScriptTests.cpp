#include "Support.hpp"

#include <optional>

namespace {

/// 没有 `@参数文件` 的那些脚本用这个：任何 `@` 都读不到。
ServerStartScript::ArgFileReader noArgFiles() {
    return [](const QString &) -> std::optional<QString> { return std::nullopt; };
}

/// 按一张「相对路径 → 正文」的表回 `@参数文件` 的内容。
ServerStartScript::ArgFileReader argFilesFrom(const QHash<QString, QString> &files) {
    return [files](const QString &relative) -> std::optional<QString> {
        const auto found = files.constFind(relative);
        if (found == files.constEnd()) {
            return std::nullopt;
        }
        return found.value();
    };
}

}  // namespace

void runServerStartScriptTests() {
    section("ZS. 服务端启动脚本（.bat）怎么读成一条 java 命令");

    // ---------- ZS1. 最常见的那一份：java -jar + 内存 + nogui ----------
    {
        const QString script = QStringLiteral("@echo off\r\n"
                                             "java -Xms1G -Xmx4G -XX:+UseG1GC -jar paper.jar nogui\r\n"
                                             "pause\r\n");
        const ServerStartScript::Parsed parsed = ServerStartScript::parse(script, noArgFiles());
        check(parsed.ok, "★★ ZS1 常见脚本认得出来", parsed.problem);
        check(parsed.java.isEmpty(), "ZS1 裸 `java` 不给候选路径");
        check(parsed.jvmTokens == QStringList{QStringLiteral("-Xms1G"), QStringLiteral("-Xmx4G"),
                                              QStringLiteral("-XX:+UseG1GC")},
              "★ ZS1 入口之前的 JVM 参数原样留着", parsed.jvmTokens.join(QLatin1Char(' ')));
        check(parsed.entryTokens == QStringList{QStringLiteral("-jar"), QStringLiteral("paper.jar")},
              "★ ZS1 入口是 `-jar paper.jar`", parsed.entryTokens.join(QLatin1Char(' ')));
        check(parsed.programArgs == QStringList{QStringLiteral("nogui")},
              "★ ZS1 入口之后是程序参数", parsed.programArgs.join(QLatin1Char(' ')));
        check(parsed.entryJar == QStringLiteral("paper.jar")
                  && parsed.entryFiles == QStringList{QStringLiteral("paper.jar")},
              "ZS1 入口文件交回给调用方核对");
        check(parsed.memoryMb == 4096, "★ ZS1 脚本里写的 -Xmx4G 读成 4096 MB",
              QString::number(parsed.memoryMb));
        check(parsed.jvmArgsIndex() == 3,
              "★★ ZS1 启动器自己的内存插在第 3 位（脚本 JVM 参数之后、入口之前）",
              QString::number(parsed.jvmArgsIndex()));
    }

    // ---------- ZS2. 带空格的路径：程序名与入口都要整段算一个词 ----------
    {
        const QString script = QStringLiteral(
            "@echo off\r\n"
            "\"C:\\Program Files\\Java\\jre1.8.0_351\\bin\\java.exe\" -Xmx2G -jar \"My Server.jar\" nogui\r\n");
        const ServerStartScript::Parsed parsed = ServerStartScript::parse(script, noArgFiles());
        check(parsed.ok, "★ ZS2 带引号的程序名与入口认得出来", parsed.problem);
        check(parsed.java == QStringLiteral("C:\\Program Files\\Java\\jre1.8.0_351\\bin\\java.exe"),
              "★ ZS2 java 候选是那一整段路径（引号摘掉）", parsed.java);
        check(parsed.entryJar == QStringLiteral("My Server.jar"),
              "★★ ZS2 带空格的入口文件名仍是**一个**参数", parsed.entryJar);
        check(parsed.programArgs == QStringList{QStringLiteral("nogui")},
              "ZS2 程序参数没被空格拆开", parsed.programArgs.join(QLatin1Char(' ')));
        check(parsed.memoryMb == 2048, "ZS2 -Xmx2G 读成 2048 MB", QString::number(parsed.memoryMb));
    }

    // ---------- ZS3. set + %VAR%：先展开再拆词 ----------
    {
        const QString script = QStringLiteral("@echo off\r\n"
                                             "set JAVA_HOME=C:\\Program Files\\Java\\jdk-17\r\n"
                                             "\"%JAVA_HOME%\\bin\\java.exe\" -jar server.jar nogui\r\n");
        const ServerStartScript::Parsed parsed = ServerStartScript::parse(script, noArgFiles());
        check(parsed.ok, "★ ZS3 set 出来的变量认得出来", parsed.problem);
        check(parsed.java == QStringLiteral("C:\\Program Files\\Java\\jdk-17\\bin\\java.exe"),
              "★★ ZS3 %JAVA_HOME% 展开后带空格的路径仍是一个参数", parsed.java);
        check(parsed.entryJar == QStringLiteral("server.jar"), "ZS3 入口照常");
    }

    // ---------- ZS4. 行尾的 ^ 续行、跳过的那些命令、带变量的内存 ----------
    {
        const QString script = QStringLiteral("@echo off\r\n"
                                             "title My Server\r\n"
                                             "color 0a\r\n"
                                             "chcp 65001 > nul\r\n"
                                             "setlocal\r\n"
                                             "set RAM=4G\r\n"
                                             "cd /d \"%~dp0\"\r\n"
                                             "java -Xmx%RAM% ^\r\n"
                                             " -jar server.jar nogui\r\n"
                                             "endlocal\r\n"
                                             "pause\r\n");
        const ServerStartScript::Parsed parsed = ServerStartScript::parse(script, noArgFiles());
        check(parsed.ok, "★ ZS4 一整份常见脚本认得出来", parsed.problem);
        check(parsed.jvmTokens == QStringList{QStringLiteral("-Xmx4G")},
              "★★ ZS4 续行接起来、变量展开之后只剩一项 -Xmx4G", parsed.jvmTokens.join(QLatin1Char(' ')));
        check(parsed.entryTokens == QStringList{QStringLiteral("-jar"), QStringLiteral("server.jar")},
              "★ ZS4 续行接上的入口", parsed.entryTokens.join(QLatin1Char(' ')));
        check(parsed.programArgs == QStringList{QStringLiteral("nogui")}, "ZS4 程序参数照常");
        check(parsed.memoryMb == 4096, "ZS4 展开后的 -Xmx4G 也读得出内存",
              QString::number(parsed.memoryMb));
    }

    // ---------- ZS5. Forge 的 run.bat：两张 @参数文件 ----------
    {
        const QString forgeArgs = QStringLiteral("libraries/net/minecraftforge/forge/1.20.1-47.2.0/win_args.txt");
        const QHash<QString, QString> files{
            {QStringLiteral("user_jvm_args.txt"), QStringLiteral("-Xmx1G\n")},
            {forgeArgs, QStringLiteral("-Djava.net.preferIPv4Stack=true\n"
                                       "--add-opens java.base/java.util.jar=ALL-UNNAMED\n"
                                       "net.minecraftforge.bootstrap.BootstrapLauncher\n"
                                       "--launchTarget forgeserver\n")},
        };
        const QString script = QStringLiteral("@echo off\njava @user_jvm_args.txt @%1 nogui\npause\n").arg(forgeArgs);
        const ServerStartScript::Parsed parsed = ServerStartScript::parse(script, argFilesFrom(files));
        check(parsed.ok, "★ ZS5 run.bat 认得出来", parsed.problem);
        check(parsed.jvmTokens == QStringList{QStringLiteral("@user_jvm_args.txt")},
              "★★ ZS5 只含 JVM 参数的那张排在入口之前", parsed.jvmTokens.join(QLatin1Char(' ')));
        check(parsed.entryTokens == QStringList{QLatin1Char('@') + forgeArgs},
              "★★ ZS5 自带主类的那张是入口", parsed.entryTokens.join(QLatin1Char(' ')));
        check(parsed.programArgs == QStringList{QStringLiteral("nogui")},
              "★ ZS5 入口之后的那句是程序参数", parsed.programArgs.join(QLatin1Char(' ')));
        check(parsed.jvmArgsIndex() == 1 && parsed.entryJar.isEmpty(),
              "★★ ZS5 启动器的内存插在两张参数文件中间（index 1）",
              QString::number(parsed.jvmArgsIndex()));
        check(parsed.entryFiles.size() == 2
                  && parsed.entryFiles.contains(QStringLiteral("user_jvm_args.txt"))
                  && parsed.entryFiles.contains(forgeArgs),
              "ZS5 两张参数文件都交回给调用方核对");
    }

    // ---------- ZS6. -cp + 主类、--add-opens 这种带值选项 ----------
    {
        const QString script = QStringLiteral(
            "java --add-opens java.base/java.lang=ALL-UNNAMED -Xmx1G -cp \"libraries/*\" "
            "net.minecraft.server.Main nogui\r\n");
        const ServerStartScript::Parsed parsed = ServerStartScript::parse(script, noArgFiles());
        check(parsed.ok, "★ ZS6 -cp + 主类认得出来", parsed.problem);
        check(parsed.jvmTokens == QStringList{QStringLiteral("--add-opens"),
                                              QStringLiteral("java.base/java.lang=ALL-UNNAMED"),
                                              QStringLiteral("-Xmx1G"), QStringLiteral("-cp"),
                                              QStringLiteral("libraries/*")},
              "★★ ZS6 带值选项的值跟着它的选项一起归 JVM 参数", parsed.jvmTokens.join(QLatin1Char(' ')));
        check(parsed.entryTokens == QStringList{QStringLiteral("net.minecraft.server.Main")},
              "★ ZS6 第一个不是选项的词是主类", parsed.entryTokens.join(QLatin1Char(' ')));
        check(parsed.programArgs == QStringList{QStringLiteral("nogui")} && parsed.entryJar.isEmpty()
                  && parsed.entryFiles.isEmpty(),
              "ZS6 主类入口没有入口文件要核对");
        check(parsed.memoryMb == 1024 && parsed.jvmArgsIndex() == 5,
              "ZS6 内存与插入位置", QStringLiteral("%1 / %2").arg(parsed.memoryMb).arg(parsed.jvmArgsIndex()));
    }

    // ---------- ZS7. 程序参数原样留着；子目录入口与 ./ 前缀 ----------
    {
        const QString script = QStringLiteral("java -jar server.jar nogui --world world -Xmx1G\r\n");
        const ServerStartScript::Parsed parsed = ServerStartScript::parse(script, noArgFiles());
        check(parsed.ok && parsed.jvmTokens.isEmpty() && parsed.memoryMb == 0,
              "★★ ZS7 入口之后的 -Xmx 是**程序参数**，不是内存", parsed.problem);
        check(parsed.programArgs == QStringList{QStringLiteral("nogui"), QStringLiteral("--world"),
                                                QStringLiteral("world"), QStringLiteral("-Xmx1G")},
              "★★ ZS7 程序参数一个字节都不改", parsed.programArgs.join(QLatin1Char(' ')));

        const ServerStartScript::Parsed sub = ServerStartScript::parse(
            QStringLiteral("java -jar jar/server.jar nogui\r\n"), noArgFiles());
        check(sub.ok && sub.entryJar == QStringLiteral("jar/server.jar"),
              "★ ZS7 子目录里的入口认得出来", sub.problem);
        const ServerStartScript::Parsed dot = ServerStartScript::parse(
            QStringLiteral("java -jar .\\server.jar nogui\r\n"), noArgFiles());
        check(dot.ok && dot.entryJar == QStringLiteral("server.jar"),
              "★ ZS7 `.\\server.jar` 与 `server.jar` 是同一个文件", dot.problem);
    }

    // ---------- ZS8. -Xmx 的读法 ----------
    {
        const auto memoryOf = [](const QString &line) {
            return ServerStartScript::parse(line, noArgFiles()).memoryMb;
        };
        check(memoryOf(QStringLiteral("java -Xmx512M -jar s.jar nogui")) == 512,
              "★ ZS8 -Xmx512M ⇒ 512 MB");
        check(memoryOf(QStringLiteral("java -Xmx1G -Xmx2G -jar s.jar nogui")) == 2048,
              "★★ ZS8 两项 -Xmx 时**最后一项**说了算（java 的规矩）");
        check(memoryOf(QStringLiteral("java -Xmxabc -jar s.jar nogui")) == 0,
              "★ ZS8 认不出的 -Xmx 按「没写」算，不编一个数");
        const auto aliases = ServerStartScript::parse(
            QStringLiteral("java -Xmx1G -XX:MaxHeapSize=3G -XX:InitialHeapSize=512m -jar s.jar nogui"), noArgFiles());
        check(aliases.ok && aliases.memoryMb == 3072 && aliases.initialHeapBytes == (512LL << 20),
              "ZS8 堆参数的长写法也按最后一次指定取值", aliases.problem);
    }

    // ---------- 安装器生成的参数文件和批处理 ----------
    {
        const auto reader = argFilesFrom({
            {QStringLiteral("user_jvm_args.txt"), QStringLiteral("# JVM settings\n-Xms6G\n-Xmx8G # upper limit\n")},
            {QStringLiteral("win_args.txt"), QStringLiteral("# NeoForge launcher\nnet.neoforged.Main --fml.mcVersion 1.21.1\n")}
        });
        const auto parsed = ServerStartScript::parse(
            QStringLiteral("java @user_jvm_args.txt @win_args.txt %* nogui\r\n"), reader);
        check(parsed.ok && parsed.jvmTokens == QStringList{QStringLiteral("@user_jvm_args.txt")} &&
                  parsed.entryTokens == QStringList{QStringLiteral("@win_args.txt")} &&
                  parsed.programArgs == QStringList{QStringLiteral("nogui")} &&
                  parsed.initialHeapBytes == (6LL << 30) && parsed.maximumHeapBytes == (8LL << 30),
              "Forge 批处理空的 %*、参数注释、入口和堆大小均正确识别", parsed.problem);
        const auto embedded = ServerStartScript::parse(QStringLiteral("java @win_args.txt %*"),
            argFilesFrom({{QStringLiteral("win_args.txt"),
                QStringLiteral("--module-path \"libs with spaces\" -Xms128m -Xmx256m\n"
                               "launcher.Main --fml.mcVersion 1.20.1")}}));
        check(embedded.ok && embedded.entryArgFile == QStringLiteral("win_args.txt") &&
                  embedded.jvmTokens.value(1) == QStringLiteral("libs with spaces") &&
                  embedded.entryTokens.value(0) == QStringLiteral("launcher.Main") &&
                  embedded.maximumHeapBytes == (256LL << 20),
              "入口参数内的模块路径、双引号和主类边界保留", embedded.problem);
    }

    // ---------- ZS9. 认不出的那些：给原因，不猜 ----------
    {
        struct Case {
            QString name;
            QString script;
        };
        const QList<Case> cases{
            {QStringLiteral("两条 java 命令"),
             QStringLiteral("java -jar a.jar nogui\njava -jar b.jar nogui\n")},
            {QStringLiteral("未定义的变量"), QStringLiteral("java -Xmx%RAM% -jar s.jar nogui\n")},
            {QStringLiteral("拼接的 %*"), QStringLiteral("java -jar s.jar flag=%*\n")},
            {QStringLiteral("延迟展开"), QStringLiteral("java -Xmx!RAM! -jar s.jar nogui\n")},
            {QStringLiteral("延迟展开（双引号里）"),
             QStringLiteral("setlocal enabledelayedexpansion\njava -jar s.jar \"!ARGS!\"\n")},
            {QStringLiteral("start"), QStringLiteral("start \"\" java -jar s.jar nogui\n")},
            {QStringLiteral("call"), QStringLiteral("call start2.bat\n")},
            {QStringLiteral("重定向"), QStringLiteral("java -jar s.jar nogui > log.txt\n")},
            {QStringLiteral("管道"), QStringLiteral("java -jar s.jar nogui | more\n")},
            {QStringLiteral("越界的入口"), QStringLiteral("java -jar ..\\evil.jar nogui\n")},
            {QStringLiteral("绝对路径的入口"), QStringLiteral("java -jar C:\\evil.jar nogui\n")},
            {QStringLiteral("引号不配对"), QStringLiteral("java -jar \"s.jar nogui\n")},
            {QStringLiteral("没有入口"), QStringLiteral("java -Xmx2G\n")},
            {QStringLiteral("读不到的参数文件"), QStringLiteral("java @nope.txt -jar s.jar\n")},
            {QStringLiteral("越界的参数文件"), QStringLiteral("java @..\\x.txt -jar s.jar\n")},
            {QStringLiteral("标签行"), QStringLiteral(":start\njava -jar s.jar nogui\n")},
            {QStringLiteral("goto"), QStringLiteral("java -jar s.jar nogui\ngoto start\n")},
            {QStringLiteral("切换工作目录"), QStringLiteral("cd server\njava -jar s.jar nogui\n")},
            {QStringLiteral("set /a"), QStringLiteral("set /a X=1\njava -jar s.jar nogui\n")},
            {QStringLiteral("没有 java 命令"), QStringLiteral("@echo off\npause\n")},
            {QStringLiteral("模块启动"), QStringLiteral("java -m mod/cls -jar s.jar\n")},
            {QStringLiteral("不是 java 的程序"), QStringLiteral("javac -jar s.jar nogui\n")},
            {QStringLiteral("主类名不合法"), QStringLiteral("java -cp libs Main-Class nogui\n")},
        };
        for (const Case &item : cases) {
            const ServerStartScript::Parsed parsed = ServerStartScript::parse(item.script, noArgFiles());
            check(!parsed.ok && !parsed.problem.isEmpty(),
                  QStringLiteral("★★ ZS9 %1 ⇒ 不认，而且说得出原因").arg(item.name), parsed.problem);
        }
        const QString oversized(ServerStartScript::kMaxTextChars + 1, QLatin1Char('a'));
        const ServerStartScript::Parsed tooBig = ServerStartScript::parse(oversized, noArgFiles());
        check(!tooBig.ok && !tooBig.problem.isEmpty(), "★★ ZS9 超过大小上限的脚本不读", tooBig.problem);
    }

    // ---------- ZS10. 认出来的那一份没有一处是猜的 ----------
    {
        // 同一条命令前面挂一条 `cd /d "%~dp0"` 照常认；`cd` 指向别处就整份不认（ZS9）。
        const QString script = QStringLiteral("cd /d \"%~dp0\"\r\njava -jar server.jar\r\n");
        const ServerStartScript::Parsed parsed = ServerStartScript::parse(script, noArgFiles());
        check(parsed.ok && parsed.programArgs.isEmpty(),
              "★ ZS10 回到脚本自己那一格的 cd 照常跳过", parsed.problem);
        // 开了延迟展开、但 java 那一行里一个 `!` 都没有：照常认（那种写法我们还原得出来）。
        const ServerStartScript::Parsed delayed = ServerStartScript::parse(
            QStringLiteral("setlocal enabledelayedexpansion\r\njava -jar server.jar nogui\r\n"), noArgFiles());
        check(delayed.ok && delayed.programArgs == QStringList{QStringLiteral("nogui")},
              "★ ZS10 开了延迟展开但 java 行里没有 ! 照常认", delayed.problem);
        // `endlocal` 之后延迟展开关掉，那一行里的 `!` 又是字面量了。
        const ServerStartScript::Parsed closed = ServerStartScript::parse(
            QStringLiteral("setlocal enabledelayedexpansion\r\nendlocal\r\njava -jar server.jar \"a!b\"\r\n"),
            noArgFiles());
        check(closed.ok && closed.programArgs == QStringList{QStringLiteral("a!b")},
              "★ ZS10 endlocal 之后双引号里的 ! 是字面量", closed.problem);
    }

    // ---------- ZS11. 以 java 行当时的变量表和延迟展开开关为准 ----------
    {
        const auto local = ServerStartScript::parse(
            QStringLiteral("set RAM=2G\nsetlocal\nset RAM=3G\nsetlocal\nset RAM=4G\nendlocal\n"
                           "java -Xmx%RAM% -jar server.jar\nendlocal\nset RAM=5G\n"), noArgFiles());
        check(local.ok && local.memoryMb == 3072, "ZS11 内层退出后恢复外层变量，后续赋值不影响 java 行",
              local.problem);
        const auto late = ServerStartScript::parse(
            QStringLiteral("java -jar %JAR%\nset JAR=server.jar\n"), noArgFiles());
        check(!late.ok && !late.problem.isEmpty(), "ZS11 后续赋值不能补定义前面缺失的变量");
        const auto escaped = ServerStartScript::parse(
            QStringLiteral("setlocal\nset JAR=server.jar\nendlocal\njava -jar %JAR%\n"), noArgFiles());
        check(!escaped.ok && !escaped.problem.isEmpty(), "ZS11 endlocal 后局部变量不可见");
        const auto delayed = ServerStartScript::parse(
            QStringLiteral("setlocal enabledelayedexpansion\nsetlocal disabledelayedexpansion\n"
                           "endlocal\njava -jar server.jar \"!ARGS!\"\nendlocal\n"), noArgFiles());
        check(!delayed.ok && !delayed.problem.isEmpty(), "ZS11 后置 endlocal 不能取消 java 行的延迟展开");
        const auto literal = ServerStartScript::parse(
            QStringLiteral("setlocal enabledelayedexpansion\nsetlocal disabledelayedexpansion\n"
                           "java -jar server.jar \"a!b\"\nendlocal\n"), noArgFiles());
        check(literal.ok && literal.programArgs == QStringList{QStringLiteral("a!b")},
              "ZS11 局部关闭延迟展开时保留字面感叹号", literal.problem);
    }

    // ---------- ZS12. 每个参数都在长度限制内，展开后的整条命令仍有上限 ----------
    {
        const QString value(4095, QLatin1Char('a'));
        const QString prefix = QStringLiteral("java -jar server.jar");
        const QString assignment = QStringLiteral("set ARG=") + value + QLatin1Char('\n');
        const QString ref = QStringLiteral(" %ARG%");
        const int repeat = ServerStartScript::kMaxTextChars / (value.size() + 1);
        const auto large = ServerStartScript::parse(assignment + prefix + ref.repeated(repeat), noArgFiles());
        check(!large.ok && !large.problem.isEmpty(), "ZS12 多次展开同一变量超限时拒绝");
        const int tail = ServerStartScript::kMaxTextChars - prefix.size() - (repeat - 1) * (value.size() + 1);
        const QString exact = assignment + prefix + ref.repeated(repeat - 1) + QLatin1Char(' ')
                              + QString(tail - 1, QLatin1Char('b'));
        const auto atLimit = ServerStartScript::parse(exact, noArgFiles());
        check(atLimit.ok && atLimit.programArgs.size() == repeat, "ZS12 展开后恰好达到上限仍接受", atLimit.problem);
        const auto overLimit = ServerStartScript::parse(exact + QLatin1Char('b'), noArgFiles());
        check(!overLimit.ok && !overLimit.problem.isEmpty(), "ZS12 末尾原文也计入展开长度");
    }
}
