#include "Support.hpp"

#include "launcher/LaunchWrapper.hpp"
#include "settings/EffectiveJavaSettings.hpp"

#include <QDir>
#include <QTemporaryDir>

// 「启动包装器（wrapper）」那一层（见 src/launcher/LaunchWrapper.hpp）。
//
// 这一节钉三件事：
// - 拆词：`parse()` / `format()` 来回一趟不丢东西，引号没闭合当场报错；
// - 判据：空、只填了参数、程序带空格、盘上没有那条命令，各自给出**一句人话**；
// - 合成：配了包装器时，交给 QProcess 的程序与参数是 `[包装器, 它的参数…, java, 原参数…]`；
//   没配时与从前**逐字一致**（那是绝大多数实例的处境，也是这次改动必须保住的性质）。
//
// 另外把"实例覆盖 → 有效值"那一段也钉一遍：包装器是隔着 `resolveJavaSettings()` 从
// wtfml.meta 进到这一次启动的，那条路错了上面那些判据再好也走不到。
void runLaunchWrapperTests(const QString &sandbox) {
    section("LW. 启动包装器：拆词、校验、与控制台命令合成");

    // ---- LW1 拆词 ----　
    {
        QString error;
        const LaunchWrapper::Command plain =
            LaunchWrapper::parse(QStringLiteral(R"("D:/My Tools/wrapper.exe" --flag "a b")"), &error);
        check(error.isEmpty() && plain.program == QStringLiteral("D:/My Tools/wrapper.exe") &&
                  plain.args == QStringList{QStringLiteral("--flag"), QStringLiteral("a b")},
              "LW1 引号包住的一段算一个词，参数里的空格不该被切开",
              error + QLatin1Char('|') + plain.program);
        check(LaunchWrapper::format(plain) ==
                  QStringLiteral(R"("D:/My Tools/wrapper.exe" --flag "a b")"),
              "LW1 拼回去还是用户可以接着编辑的那一行",
              LaunchWrapper::format(plain));

        const LaunchWrapper::Command none = LaunchWrapper::parse(QStringLiteral("   "), &error);
        check(error.isEmpty() && none.isEmpty(),
              "LW1 空 / 全空白 = 没配包装器（不该变成一条错误）");

        LaunchWrapper::parse(QStringLiteral(R"("D:/tools/wrapper.exe)"), &error);
        check(!error.isEmpty(), "LW1 引号没闭合当场报错，不留到启动那一步",
              error);

        // `""` 里的两个字面量引号：进得去、出得来（cmd 那一套也这么写）。
        const LaunchWrapper::Command literal =
            LaunchWrapper::parse(QStringLiteral(R"(wrap "-Dname=""x""")"), &error);
        check(error.isEmpty() && literal.args.size() == 1 &&
                  literal.args.first() == QStringLiteral("-Dname=\"x\""),
              "LW1 连续两个双引号拆成一个字面量双引号",
              literal.args.join(QLatin1Char('|')));
    }

    // ---- LW2 没配包装器：和从前逐字一致 ----　
    {
        QString error;
        const LaunchWrapper::Invocation plain = LaunchWrapper::resolve(
            LaunchWrapper::Command(), QStringLiteral("C:/jdk/bin/java.exe"),
            {QStringLiteral("-Xmx2G"), QStringLiteral("--gameDir"), QStringLiteral("a b")}, &error);
        check(error.isEmpty() && plain.program == QStringLiteral("C:/jdk/bin/java.exe") &&
                  plain.arguments ==
                      QStringList{QStringLiteral("-Xmx2G"), QStringLiteral("--gameDir"),
                                  QStringLiteral("a b")},
              "LW2 没配包装器时程序与参数原样透传（一个字节都不变）", error);
        // 没挑过 Java 时那一档写裸 `java`，交给 PATH 找。
        const LaunchWrapper::Invocation bare =
            LaunchWrapper::resolve(LaunchWrapper::Command(), QString(), {}, &error);
        check(error.isEmpty() && bare.program == QStringLiteral("java"),
              "LW2 没 Java 路径时程序是裸 `java`（和 LauncherManager 同一个兜底）");
    }

    // ---- LW3 配了包装器：包装器在最前面，java 接在后面 ----　
    {
        QString error;
        LaunchWrapper::Command wrapper;
        // 裸名字：盘上有没有这条命令交给 PATH 去答（绝对路径那一档下面另有用例）。
        wrapper.program = QStringLiteral("wtfml-wrapper-stub.exe");
        wrapper.args = {QStringLiteral("--wait")};
        const LaunchWrapper::Invocation run = LaunchWrapper::resolve(
            wrapper, QStringLiteral("java"), {QStringLiteral("-Xmx1G")}, &error);
        check(error.isEmpty() && run.program == QStringLiteral("wtfml-wrapper-stub.exe") &&
                  run.arguments == QStringList{QStringLiteral("--wait"), QStringLiteral("java"),
                                               QStringLiteral("-Xmx1G")},
              "LW3 包装器自己的参数在前，然后是 java 与它那一串", error);
        // 绝对路径那一档要查盘：真的有一个文件时放行。
        QTemporaryDir dir;
        const QString real = dir.filePath(QStringLiteral("wrapper.exe"));
        writeFileAt(real, QByteArrayLiteral("stub"));
        wrapper.program = real;
        const LaunchWrapper::Invocation existing =
            LaunchWrapper::resolve(wrapper, QStringLiteral("java"), {}, &error);
        check(error.isEmpty() && existing.program == real,
              "LW3 盘上真有的包装器放行", error);
    }

    // ---- LW4 一条条明确原因 ----　
    {
        QString error;
        LaunchWrapper::Command noProgram;
        noProgram.args = {QStringLiteral("--flag")};
        const LaunchWrapper::Invocation bad = LaunchWrapper::resolve(noProgram, QStringLiteral("java"), {}, &error);
        check(bad.program.isEmpty() && !error.isEmpty(),
              "LW4 只填了参数、没有程序 ⇒ 拒绝并说明", error);

        LaunchWrapper::Command missing;
        // 绝对路径按平台取：Linux 上 `C:/…` 是相对路径，走不到「盘上没有」那一支。
#ifdef Q_OS_LINUX
        missing.program = QStringLiteral("/definitely/not/here/wrapper");
#else
        missing.program = QStringLiteral("C:/definitely/not/here/wrapper.exe");
#endif
        LaunchWrapper::resolve(missing, QStringLiteral("java"), {}, &error);
        check(!error.isEmpty() && error.contains(QStringLiteral("包装器不存在")),
              "LW4 绝对路径但盘上没有 ⇒ 拒绝并指出是哪一条", error);

        LaunchWrapper::Command spaced;
        spaced.program = QStringLiteral("C:/my tools/wrapper.exe");
        LaunchWrapper::resolve(spaced, QStringLiteral("java"), {}, &error);
        check(!error.isEmpty() && error.contains(QStringLiteral("双引号")),
              "LW4 没包引号却带空格的程序名 ⇒ 教用户加引号", error);

        LaunchWrapper::Command quoted;
        quoted.program = QStringLiteral("C:/tools/wrapper.exe");
        quoted.args = {QStringLiteral("-Dname=\"x\"")};
        LaunchWrapper::resolve(quoted, QStringLiteral("java"), {}, &error);
        check(!error.isEmpty() && error.contains(QStringLiteral("双引号")),
              "LW4 参数里带双引号 ⇒ 明确拒绝（没有入 cmd 的反引号写法）", error);
    }

    // ---- LW5 实例覆盖：空串也算有值 ----　
    {
        EffectiveJavaSettings global;
        global.javaPath = QStringLiteral("C:/jdk/bin/java.exe");
        global.xmx = 4096;
        global.xms = 1024;
        // 全局包装器在 LauncherSettings，不在 EffectiveJavaSettings 里：走合成的入口
        // 必须单独把它传进来，不然设置页里配的那一份永远到不了命令行。
        const QString globalWrapper = QStringLiteral("C:/tools/global.exe");

        JavaSettingsOverride followAll;
        check(resolveLaunchSettings(global, globalWrapper, followAll).launchWrapper == globalWrapper,
              "LW5 没有覆盖时跟随全局那一份包装器");

        JavaSettingsOverride own;
        own.launchWrapper = QStringLiteral("C:/tools/mine.exe --flag");
        check(resolveLaunchSettings(global, globalWrapper, own).launchWrapper == *own.launchWrapper,
              "LW5 实例覆盖时用实例那一份");

        JavaSettingsOverride disabled;
        disabled.launchWrapper = QString();
        check(resolveLaunchSettings(global, globalWrapper, disabled).launchWrapper.isEmpty() &&
                  !disabled.isEmpty(),
              "LW5 实例把包装器设成空串 = 明确不要（不能退回全局那一份）");

        // meta 那一条路：写进去的是 Null 还是值，读回来必须对得上。
        const QJsonObject cleared = javaOverrideToJson(disabled);
        check(cleared.value(QStringLiteral("launchWrapper")).isString() &&
                  cleared.value(QStringLiteral("launchWrapper")).toString().isEmpty(),
              "LW5 「这个实例不要包装器」写进 meta 的是空串，不是 Null（Null 会被读成跟随全局）");
        check(javaOverrideFromJson(cleared).launchWrapper.has_value(),
              "LW5 空串读回来仍然算有值");
        check(!javaOverrideFromJson(QJsonObject()).launchWrapper.has_value(),
              "LW5 meta 里没有这个键 = 跟随全局");
    }
}
