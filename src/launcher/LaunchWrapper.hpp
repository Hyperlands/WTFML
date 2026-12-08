/**
 * @file LaunchWrapper.hpp
 * @brief 启动包装器（wrapper）那一层：把"在 java 前面再插一条命令"变成**一条纯值**，
 * 以及"这条值能不能用"的那道闸。
 *
 * 【为什么是纯值，不是直接塞进命令行】
 *
 * 同一份包装命令要在三个地方出现：真启动（QProcess 的程序名与参数）、导出的 .bat、
 * 日志里那句"这一次发的是什么"。三处各拼一遍的话，任何一处少一个引号都是**静默**的
 * （游戏起不来、脚本双击起不来，而代码里看不出来）。所以这里只做两件事：
 *
 * 1. `parse()` / `format()`：界面上那一行文本 ↔ 一份参数清单，来回一趟不丢东西；
 * 2. `resolve()`：拿那份清单算出**真正要执行的程序和参数**，外加一条明确的原因
 *    （空、含空格、包装器不存在、含无法转义的引号）。
 *
 * 这一层不读盘以外的任何东西：不弹窗、不落盘、不认数据目录（由调用方给）、不认设置。
 *
 * 【为什么不支持"把整条命令行塞进一个字符串"】
 *
 * Qt 6 的 `QProcess::splitCommand()` 只在 POSIX / Windows 两种规则里挑一种，而包装器
 * 那一行是**用户手写**的命令（`D:\tools\my wrapper\bepinex.exe`、`-arg "a b"`）。所以
 * 拆分规则自己定、自己解释：空白切词，双引号包住的一段算一个词，连续两个双引号算一个
 * 字面量双引号。规则之外的形态（引号没闭合、参数里只能靠 `""` 逃逸的东西）当场报错，
 * 不留到启动那一步才炸。
 */
#pragma once

#include <QFileInfo>
#include <QString>
#include <QStringList>

#include <optional>

namespace LaunchWrapper {

/**
 * @brief 用户填的那一行拆成的两半：程序 + 它自己的参数。
 *
 * `program` 为空 = 没配包装器（绝大多数实例的处境）。这时启动命令与从前**逐字一致**。
 */
struct Command {
    /// 要执行的程序（可以是裸名字，交给系统按 PATH 找）。
    QString program;
    /// 程序自己的参数（按用户写的顺序）。
    QStringList args;

    bool isEmpty() const { return program.trimmed().isEmpty(); }
};

/// 按上面那套规则把一行文本拆开。
///
/// @param text 用户填的整行（"程序 + 参数"）。
/// @param errorOut 拆不开时的原因（给用户看的一句话）；拆开了写空。
/// @return 拆出来的两半；拆不开时返回空 Command 并且 @p errorOut 非空。
///
/// NOTE: 空行**不是**错误：返回空 Command、@p errorOut 写空，调用方按"没配包装器"走。
Command parse(const QString &text, QString *errorOut = nullptr);

/// 把一份 Command 拼回用户可以编辑的那一行（`parse()` 的反向）。
///
/// 只给**需要引号**的那几个参数加引号：含空白、含双引号、是空串。这样"填了什么就存了
/// 什么"这条在往返里看得见 —— 用户填 `C:\a b\w.exe` 存下去再打开，还是带引号的样子。
QString format(const Command &command);

/// 一次启动真正要跑的东西。
struct Invocation {
    /// 没配包装器时的程序（Java / 裸 `java`），也是配了包装器时包装器的程序。
    QString program;
    /// 原样交给 QProcess 的参数：配了包装器时是 `[包装器自己的参数…, java, JVM 参数…]`。
    QStringList arguments;
};

/**
 * @brief 算出这一次要执行什么。
 *
 * @param wrapper 用户填的包装器（空 = 没配）。
 * @param javaProgram Java 可执行文件（可以是裸 `java`）。
 * @param javaArguments 原本要交给 Java 的那一整串（JVM 参数 + 游戏参数）。
 * @param errorOut 不能这样启动时的原因；能用时写空。
 * @return 能启动时返回要执行的程序与参数；不能用时返回空 Invocation。
 *
 * 判据（每一条都对应界面上的一句明确错误）：
 * - 只填了参数、没填程序 ⇒ "包装器程序为空"（`program` 空、`args` 非空的半截输入）；
 * - 程序里带空白却**没有**用引号包起来 ⇒ 认不出来（`parse()` 那一层已经挡住，这里再挡
 *   一次：直接构造出来的 Command 也走这条路）；
 * - 程序是**绝对路径**而盘上没有这个文件 ⇒ "包装器不存在"（裸名字不查盘：那要交给 PATH）；
 * - 参数里带双引号 ⇒ 没有一条跨 QProcess / cmd 都成立的反引号写法，明确拒绝。
 *
 * NOTE: 这里**不**要求文件可执行：Windows 上判"能不能跑"要真去 CreateProcess，那是启动
 * 那一步的事（那边本来就会报"起不来"）。这里只挡"路径写错了"这一类，代价是一次
 * QFileInfo::exists()。
 */
Invocation resolve(const Command &wrapper, const QString &javaProgram,
                   const QStringList &javaArguments, QString *errorOut = nullptr);

} // namespace LaunchWrapper
