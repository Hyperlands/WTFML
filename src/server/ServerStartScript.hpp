/**
 * @file ServerStartScript.hpp
 * @brief 已有服务端目录里那份启动脚本（`.bat`）怎么读成一条 java 命令。**纯函数**：喂文本
 * 进去、回一个结构出来，不碰盘、不执行脚本。
 *
 * 【为什么是「解析」而不是「执行」】
 *
 * 服务端这一路是「直接起一个 java 进程」搭起来的：托管会话（`--server-session`）、往 stdin
 * 写 `stop`、按进程树强杀、按退出码判「崩没崩」、内存与 Java 那几道闸、EULA 那道闸，全部
 * 建立在「我们自己拼出那条命令」上。换成 `cmd /c start.bat` 之后：`pause` 会把启动卡住、
 * `start ""` 会把进程甩出去、stdin / stdout 多套一层、强杀要连 cmd 带 java 一起收、退出码变成
 * cmd 的。所以脚本只当**数据**读：认得出来的部分变成启动参数，认不出来的整份不认（给一句
 * 原因），让调用方退回「按目录里的 JAR 启动」那条老路。
 *
 * 【认哪一部分】
 *
 * · 行：`\r\n` / `\n`、行尾 `^` 续行、空行、`@` 前缀；
 * · 跳过的命令：`rem` / `::`、`echo`、`pause`、`title`、`color`、`cls`、`chcp`、`popd`，
 *   以及不带目录的 `cd` / `pushd`（含 `cd /d "%~dp0"`）；
 * · `set NAME=值`（`set "NAME=值"` 也认）记进变量表，`setlocal` / `endlocal` 管理局部作用域。
 *   读到 java 那一行时用当时的变量值展开 `%NAME%`，再拆词。独立的 `%*` 在无调用参数时为空；
 * · **恰好一条** java 行：程序名是 `java` / `javaw`（可带路径、可带引号）；
 * · 拆词按 cmd 的规矩：空白切断、双引号成组、`^` 转义下一个字符；
 * · 拆完按 java 的规矩分类：`-jar <文件>`、`-cp <路径>` + 主类、`@参数文件`、其余 `-X…` /
 *   `-D…` / `-XX…` / `--add-opens <值>` 归 JVM 参数，入口之后的一切归程序参数。
 *
 * 【不认什么（认不出一律给原因，不猜）】
 *
 * 多于一条 java 行；`call` / `start` / `for` / `if` / `goto` 与标签行；管道、重定向、括号分组；`!` 延迟
 * 展开（`setlocal enabledelayedexpansion` 打开之后 java 那一行里的 `!` 一律不认 —— 那时候连双引号里
 * 的 `!NAME!` 也会被 cmd 展开、落单的 `!` 会被吃掉）；`%1`、`%~dp0`、未定义的 `%NAME%`；入口文件
 * （`-jar` 的 jar、`@参数文件`）不在服务端目录内（带盘符、绝对路径、`..` 一律不认）；引号不配对；
 * 没有入口的 java 行。
 *
 * 【`@参数文件` 怎么归类】
 *
 * 参数文件本身可能自带主类（Forge / NeoForge 的 `win_args.txt` 就是），也可能只有 JVM 参数
 * （`user_jvm_args.txt`）。这一层按内容判：里面出现主类或 `-jar` ⇒ 它是**入口**，启动器自己的
 * 内存那几项要插在它**前面**；只有 JVM 参数 ⇒ 它排在入口之前那一段。读不到（不存在、不是普通
 * 文件、太大）⇒ 整份不认。
 *
 * 【这一层不做什么】
 *
 * 不读盘（`@参数文件` 的内容由调用方按 `ArgFileReader` 喂进来）、不核对入口文件在不在（把
 * 相对路径交回给调用方）、不决定用哪个 Java、不管内存那几项最终怎么排（那件事在
 * `ServerRun::launchArguments()`，插在 `Parsed::jvmArgsIndex()` 那一格）。
 */

#pragma once

#include <QCoreApplication>
#include <QHash>
#include <QList>
#include <QRegularExpression>
#include <QString>
#include <QStringList>
#include <QStringView>

#include <functional>
#include <optional>

#include "manage/InstanceFiles.hpp"

namespace ServerStartScript {

/// 脚本正文和变量展开后的命令各自的字符数上限。
constexpr int kMaxTextChars = 256 * 1024;
/// 一份 `@参数文件` 的字符数上限。
constexpr int kMaxArgFileChars = 256 * 1024;
/// 一条命令最多拆出多少个 token。
constexpr int kMaxTokens = 1024;
/// 单个 token 的长度上限（字符）。
constexpr int kMaxTokenChars = 8192;
/// 最多读多少行。
constexpr int kMaxLines = 4096;

/**
 * @brief 读一份 `@参数文件` 的回调：给**相对服务端目录**的路径（`/` 分隔、已经过安全判据），
 * 回它的全文；读不了（不存在、不是普通文件、太大）回 `std::nullopt`。
 *
 * 路径的安全判据在 `parse()` 里（`detail::relativePathIsSafe()`），这一层只负责把内容取回来。
 */
using ArgFileReader = std::function<std::optional<QString>(const QString &)>;

/**
 * @brief 一份脚本解析出来的结果。
 *
 * `ok == false` 时**只有 `problem` 有意义**（给用户看的那句原因），别的字段一个都别读。
 */
struct Parsed {
    bool ok = false;
    QString problem;

    /// 仅供概览展示。脚本可以来自外部服务端包，不能据此启动程序或探测版本。
    QString java;
    /// 入口之前的那一段：脚本自己的 JVM 选项 + 只含 JVM 选项的 `@参数文件`。
    QStringList jvmTokens;
    /// 入口本身：`-jar <文件>` / 主类 / 自带主类的 `@参数文件`。
    QStringList entryTokens;
    /// 入口之后给服务端的程序参数（**原样**，一个字节都不改）。
    QStringList programArgs;
    /// 入口用到的相对路径（jar 与 `@参数文件`，`/` 分隔）。调用方要核对它们**真的在**目录里。
    QStringList entryFiles;
    /// `-jar` 后面那个文件（相对路径）；入口不是 `-jar` 时为空。
    QString entryJar;
    QString entryArgFile;  ///< 主类所在的参数文件，供启动时匹配加载器版本。

    /// 脚本里 `-Xmx` 写着的内存（MB）。最后一项说了算（java 的规矩）；没写 / 认不出 = 0。
    int memoryMb = 0;
    qint64 initialHeapBytes = 0;
    qint64 maximumHeapBytes = 0;

    /// 启动器自己的内存那几项该插在第几位（= 入口之前那一段有多长）。
    int jvmArgsIndex() const { return static_cast<int>(jvmTokens.size()); }
};

namespace detail {

inline Parsed refused(const QString &problem) {
    Parsed parsed;
    parsed.problem = problem;
    return parsed;
}

/// 值跟着下一个 token 走的那些选项（`-cp` / `--add-opens` 这些）。`-jar` 单独判。
inline const QStringList &valueOptions() {
    static const QStringList options{
        QStringLiteral("-cp"),          QStringLiteral("-classpath"),
        QStringLiteral("--class-path"), QStringLiteral("--add-modules"),
        QStringLiteral("--add-opens"),  QStringLiteral("--add-exports"),
        QStringLiteral("--add-reads"),
    };
    return options;
}

/// 认是认得出来、但这一层不打算支持的那几个（模块启动那一套）：给一句原因，别猜。
inline const QStringList &refusedOptions() {
    static const QStringList options{
        QStringLiteral("-m"),                   QStringLiteral("--module"),
        QStringLiteral("-p"),                   QStringLiteral("--module-path"),
        QStringLiteral("--limit-modules"),      QStringLiteral("--patch-module"),
        QStringLiteral("--upgrade-module-path"), QStringLiteral("--source"),
    };
    return options;
}

/// 跳过的命令（整行不看）。
inline const QStringList &skippedCommands() {
    static const QStringList commands{
        QStringLiteral("echo"),    QStringLiteral("pause"),  QStringLiteral("title"),
        QStringLiteral("color"),   QStringLiteral("cls"),    QStringLiteral("chcp"),
        QStringLiteral("popd"),
    };
    return commands;
}

/// 把路径里的 `\` 换成 `/`，并摘掉开头的 `./`（`.\server.jar` 与 `server.jar` 是同一个文件）。
inline QString normalizedRelative(const QString &raw) {
    QString path = raw;
    path.replace(QLatin1Char('\\'), QLatin1Char('/'));
    while (path.startsWith(QLatin1String("./"))) {
        path.remove(0, 2);
    }
    return path;
}

/**
 * @brief 一条相对路径是不是**严格在服务端目录里**：不带盘符、不是绝对路径、没有 `..`、每一段
 * 都是合法文件名。`allowWildcard` 放开 `*` 与 `?`（`-cp` 里带通配符的那一类）。
 */
inline bool relativePathIsSafe(const QString &raw, bool allowWildcard) {
    if (raw.isEmpty() || raw.contains(QLatin1Char(':'))) {
        return false;
    }
    if (raw.startsWith(QLatin1Char('/')) || raw.startsWith(QLatin1Char('\\'))) {
        return false;
    }
    const QStringList parts = raw.split(QRegularExpression(QStringLiteral("[\\\\/]")));
    for (const QString &part : parts) {
        if (part.isEmpty() || part == QLatin1String(".") || part == QLatin1String("..")) {
            return false;
        }
        for (const QChar ch : part) {
            if (ch.unicode() < 0x20) {
                return false;
            }
        }
        if (allowWildcard && (part.contains(QLatin1Char('*')) || part.contains(QLatin1Char('?')))) {
            continue;
        }
        if (!InstanceFiles::validateFileName(part).isEmpty()) {
            return false;
        }
    }
    return true;
}

/// `-cp` 的值（`;` 分隔的若干段）整段安不安全。
inline bool classpathIsSafe(const QString &value) {
    const QStringList parts = value.split(QLatin1Char(';'));
    for (const QString &part : parts) {
        if (!relativePathIsSafe(normalizedRelative(part), true)) {
            return false;
        }
    }
    return true;
}

/// 主类名的形状（`net.minecraft.server.Main` 这种）。认不出的名字不猜。
inline bool mainClassIsValid(const QString &token) {
    static const QRegularExpression pattern(
        QStringLiteral("\\A[A-Za-z_$][A-Za-z0-9_$]*(\\.[A-Za-z0-9_$]+)*\\z"));
    return pattern.match(token).hasMatch();
}

/// 拆词的结果。
struct Tokens {
    bool ok = false;
    QString problem;
    QStringList tokens;
};

/**
 * @brief 按 cmd 的规矩拆一行：空白切断、双引号成组、`^` 转义下一个字符；双引号**外面**的
 * `| & < > ! ( )` 一律不认（管道、重定向、延迟展开、分组）。
 */
inline Tokens tokenizeCommand(const QString &line) {
    Tokens out;
    QString current;
    bool inQuotes = false;
    bool started = false;
    for (int i = 0; i < line.size(); ++i) {
        const QChar ch = line.at(i);
        if (ch == QLatin1Char('^') && !inQuotes) {
            if (i + 1 >= line.size()) {
                out.problem = QCoreApplication::translate("ServerStartScript", "脚本行尾的 ^ 后面没有内容。");
                return out;
            }
            const QChar next = line.at(++i);
            if (next.unicode() < 0x20) {
                out.problem = QCoreApplication::translate("ServerStartScript", "脚本里有控制字符，无法按原样还原这条命令。");
                return out;
            }
            current.append(next);
            started = true;
            continue;
        }
        if (ch == QLatin1Char('"')) {
            inQuotes = !inQuotes;
            started = true;
            continue;
        }
        if (!inQuotes && (ch == QLatin1Char(' ') || ch == QLatin1Char('\t'))) {
            if (started) {
                out.tokens.append(current);
                current.clear();
                started = false;
            }
            continue;
        }
        if (!inQuotes && QStringLiteral("|&<>!()").contains(ch)) {
            out.problem = QCoreApplication::translate("ServerStartScript", "脚本使用了管道、重定向或延迟展开，无法确定这条命令的参数。");
            return out;
        }
        if (ch.unicode() < 0x20) {
            out.problem = QCoreApplication::translate("ServerStartScript", "脚本里有控制字符，无法按原样还原这条命令。");
            return out;
        }
        current.append(ch);
        started = true;
    }
    if (inQuotes) {
        out.problem = QCoreApplication::translate("ServerStartScript", "脚本里的双引号没有成对出现。");
        return out;
    }
    if (started) {
        out.tokens.append(current);
    }
    if (out.tokens.size() > kMaxTokens) {
        out.problem = QCoreApplication::translate("ServerStartScript", "脚本里的这条命令参数过多，无法识别。");
        return out;
    }
    for (const QString &token : out.tokens) {
        if (token.size() > kMaxTokenChars || token.contains(QLatin1Char('"'))) {
            out.problem = QCoreApplication::translate("ServerStartScript", "脚本里的这条命令含有无法识别的参数。");
            return out;
        }
    }
    out.ok = true;
    return out;
}

/// `@参数文件` 的拆词：空白切断、双引号成组、`\"` 与 `\\` 还原成字面量（java 自己的规矩）。
inline QStringList argFileTokens(const QString &content) {
    QStringList tokens;
    QString current;
    QChar quote;
    bool started = false;
    for (int i = 0; i < content.size(); ++i) {
        const QChar ch = content.at(i);
        if (quote.isNull() && ch == QLatin1Char('#')) {
            const int end = content.indexOf(QLatin1Char('\n'), i);
            if (end < 0) break;
            i = end - 1;
            continue;
        }
        if (ch == QLatin1Char('\\') && i + 1 < content.size()
            && (content.at(i + 1) == quote || content.at(i + 1) == QLatin1Char('\\'))) {
            current.append(content.at(++i));
            started = true;
            continue;
        }
        if (ch == quote || (quote.isNull() && (ch == QLatin1Char('"') || ch == QLatin1Char('\'')))) {
            quote = quote.isNull() ? ch : QChar();
            started = true;
            continue;
        }
        if (quote.isNull() && ch.isSpace()) {
            if (started) {
                tokens.append(current);
                current.clear();
                started = false;
            }
            continue;
        }
        current.append(ch);
        started = true;
    }
    if (started) {
        tokens.append(current);
    }
    if (tokens.size() > kMaxTokens) {
        tokens.clear();
    }
    return tokens;
}

/// 参数文件里主类或 -jar 所在的位置。模块路径等选项的值不算主类。
inline int argFileEntryIndex(const QStringList &tokens) {
    for (int i = 0; i < tokens.size(); ++i) {
        const QString &token = tokens.at(i);
        if (token == QLatin1String("-jar")) {
            return i;
        }
        if (valueOptions().contains(token) || token == QLatin1String("-p") ||
            token == QLatin1String("--module-path") || token == QLatin1String("--upgrade-module-path") ||
            token == QLatin1String("--patch-module") || token == QLatin1String("--limit-modules") ||
            token == QLatin1String("--enable-native-access")) {
            ++i;  // 它的值不是主类
            continue;
        }
        if (token.startsWith(QLatin1Char('-')) || token.startsWith(QLatin1Char('@'))) {
            continue;
        }
        return i;
    }
    return -1;
}

/// 展开脚本里的变量，并忽略无调用参数时为空的独立 `%*`。
inline bool expandVariables(const QString &line, const QHash<QString, QString> &variables,
                            QString *out, QString *problem) {
    static const QRegularExpression namePattern(QStringLiteral("\\A[A-Za-z_][A-Za-z0-9_]*\\z"));
    QString result;
    // 同一个变量可引用多次，先限制展开总长，再分配拼接所需的空间。
    const auto append = [&](QStringView piece) {
        if (piece.size() > kMaxTextChars - result.size()) {
            *problem = QCoreApplication::translate("ServerStartScript", "变量展开后的启动命令超过 %1 个字符。")
                           .arg(kMaxTextChars);
            return false;
        }
        result.append(piece);
        return true;
    };
    const QStringView source(line);
    bool inQuotes = false;
    int index = 0;
    while (index < line.size()) {
        const int open = line.indexOf(QLatin1Char('%'), index);
        if (open < 0) {
            if (!append(source.mid(index))) return false;
            break;
        }
        if (!append(source.mid(index, open - index))) return false;
        if (source.mid(index, open - index).count(QLatin1Char('"')) % 2) inQuotes = !inQuotes;
        if (!inQuotes && source.mid(open, 2) == QLatin1String("%*") &&
            (open == 0 || line.at(open - 1).isSpace()) &&
            (open + 2 == line.size() || line.at(open + 2).isSpace())) {
            index = open + 2;
            continue;
        }
        const int close = line.indexOf(QLatin1Char('%'), open + 1);
        if (close < 0) {
            *problem = QCoreApplication::translate("ServerStartScript", "脚本里的 % 没有成对出现。");
            return false;
        }
        const QString name = line.mid(open + 1, close - open - 1);
        if (!namePattern.match(name).hasMatch()) {
            *problem = QCoreApplication::translate("ServerStartScript",
                                                  "脚本使用了不支持的变量写法：%1")
                           .arg(line.mid(open, close - open + 1));
            return false;
        }
        const auto found = variables.constFind(name.toLower());
        if (found == variables.constEnd()) {
            *problem = QCoreApplication::translate("ServerStartScript", "脚本引用了未定义的变量 %1。")
                           .arg(name);
            return false;
        }
        if (!append(found.value())) return false;
        index = close + 1;
    }
    *out = result;
    return true;
}

/// JVM 堆大小以最后一次指定为准。返回字节数，保留不足一 MiB 的大小。
inline qint64 heapBytesOf(const QStringList &jvmTokens, QLatin1StringView option) {
    static const QRegularExpression pattern(QStringLiteral("\\A(\\d{1,18})([kKmMgGtT]?)\\z"));
    const auto alias = option == QLatin1String("-Xmx") ? QLatin1String("-XX:MaxHeapSize=")
                                                       : QLatin1String("-XX:InitialHeapSize=");
    qint64 bytes = 0;
    for (const QString &token : jvmTokens) {
        const auto prefix = token.startsWith(option) ? option : alias;
        if (!token.startsWith(prefix)) continue;
        const auto match = pattern.match(token.mid(prefix.size()));
        if (!match.hasMatch()) {
            bytes = 0;
            continue;
        }
        const qint64 value = match.captured(1).toLongLong();
        const QString suffix = match.captured(2).toLower();
        constexpr qint64 ceiling = 1LL << 40;
        const int unit = suffix.isEmpty() ? 0 : int(QStringLiteral("kmgt").indexOf(suffix)) + 1;
        const qint64 multiplier = 1LL << (unit * 10);
        bytes = qMin(value, ceiling / multiplier) * multiplier;
    }
    return bytes;
}

/// 程序名（`java` / `javaw`）的最后一个路径段。
inline QString programBaseName(const QString &token) {
    int slash = -1;
    for (int i = 0; i < token.size(); ++i) {
        if (token.at(i) == QLatin1Char('/') || token.at(i) == QLatin1Char('\\')) {
            slash = i;
        }
    }
    return (slash < 0 ? token : token.mid(slash + 1)).toLower();
}

/// 一行里第一个空格 / 制表符在哪（没有回 -1）。
inline int firstBlank(const QString &line) {
    for (int i = 0; i < line.size(); ++i) {
        if (line.at(i) == QLatin1Char(' ') || line.at(i) == QLatin1Char('\t')) {
            return i;
        }
    }
    return -1;
}

inline bool isJavaProgram(const QString &token) {
    const QString name = programBaseName(token);
    return name == QLatin1String("java") || name == QLatin1String("java.exe")
           || name == QLatin1String("javaw") || name == QLatin1String("javaw.exe");
}

/// 把行尾的 `^` 续行接起来，空行原样留着。
inline QStringList logicalLines(const QString &text) {
    QStringList out;
    QString pending;
    const QStringList raw = text.split(QLatin1Char('\n'));
    for (const QString &piece : raw) {
        QString line = piece;
        if (line.endsWith(QLatin1Char('\r'))) {
            line.chop(1);
        }
        const bool continues = line.endsWith(QLatin1Char('^'));
        if (continues) {
            line.chop(1);
        }
        pending += line;
        if (continues) {
            continue;
        }
        out.append(pending);
        pending.clear();
    }
    if (!pending.isEmpty()) {
        out.append(pending);
    }
    return out;
}

}  // namespace detail

/**
 * @brief 把一份启动脚本文本读成一条 java 命令。
 *
 * @param text 脚本全文（调用方负责大小上限与解码）。
 * @param readArgFile 取 `@参数文件` 内容的回调（见 `ArgFileReader`）。
 * @return 认出来了 `ok == true`；认不出 `ok == false` 且 `problem` 里是给用户看的原因。
 */
inline Parsed parse(const QString &text, const ArgFileReader &readArgFile) {
    using namespace detail;

    if (text.size() > kMaxTextChars) {
        return refused(QCoreApplication::translate("ServerStartScript", "启动脚本过大（超过 %1 个字符），未读取。")
                           .arg(kMaxTextChars));
    }
    const QStringList lines = logicalLines(text);
    if (lines.size() > kMaxLines) {
        return refused(QCoreApplication::translate("ServerStartScript", "启动脚本行数过多（超过 %1 行），未读取。")
                           .arg(kMaxLines));
    }

    // 每层只记本层改过的变量，避免嵌套 setlocal 反复复制外层变量表。
    struct Scope {
        QHash<QString, QString> variables;
        bool delayedExpansion = false;
    };
    QList<Scope> scopes{Scope{}};
    QString expanded;
    int javaLines = 0;

    for (const QString &rawLine : lines) {
        // 只摘**行首**的空白：行尾的空白要原样留着 —— `set X=1 ` 在 cmd 里值是带那个空格的，
        // 我们整行 trim 掉就等于替它改了值。
        int lead = 0;
        while (lead < rawLine.size()
               && (rawLine.at(lead) == QLatin1Char(' ') || rawLine.at(lead) == QLatin1Char('\t'))) {
            ++lead;
        }
        QString line = rawLine.mid(lead);
        if (line.trimmed().isEmpty()) {
            continue;
        }
        if (line.startsWith(QLatin1String("::"))) {
            continue;  // `::` 那一行整行是注释
        }
        if (line.startsWith(QLatin1Char(':'))) {
            return refused(QCoreApplication::translate("ServerStartScript", "脚本里有标签行，无法确定它会跳到哪里。"));
        }
        if (line.startsWith(QLatin1Char('@'))) {
            line.remove(0, 1);  // `@` 只是不回显这一行
        }
        if (line.trimmed().isEmpty()) {
            continue;
        }

        // 命令名：带引号的程序名要整段算一个词（`"C:\Program Files\…\java.exe" -jar …`）。
        QString word;
        QString rest;
        if (line.startsWith(QLatin1Char('"'))) {
            const int close = line.indexOf(QLatin1Char('"'), 1);
            if (close < 0) {
                return refused(QCoreApplication::translate("ServerStartScript", "脚本里的双引号没有成对出现。"));
            }
            word = line.mid(0, close + 1);
            rest = line.mid(close + 1);
        } else {
            const int space = firstBlank(line);
            word = space < 0 ? line : line.left(space);
            rest = space < 0 ? QString() : line.mid(space + 1);
        }
        const QString command = word.toLower();

        if (command == QLatin1String("rem")) {
            continue;
        }
        if (command == QLatin1String("setlocal")) {
            bool delayed = scopes.constLast().delayedExpansion;
            const QStringList options = rest.simplified().toLower().split(QLatin1Char(' '), Qt::SkipEmptyParts);
            for (const QString &option : options) {
                if (option == QLatin1String("disabledelayedexpansion")) delayed = false;
                else if (option.contains(QLatin1String("delayedexpansion"))) delayed = true;
            }
            scopes.append(Scope{{}, delayed});
            continue;
        }
        if (command == QLatin1String("endlocal")) {
            if (scopes.size() > 1) scopes.removeLast();
            continue;
        }
        if (skippedCommands().contains(command)) {
            continue;
        }
        if (command == QLatin1String("cd") || command == QLatin1String("pushd")) {
            // 换工作目录的脚本我们没法照做（java 一定在服务端目录里跑），只放过「回到脚本自己
            // 那一格」这种写法。
            const QString argument = rest.trimmed();
            if (!argument.isEmpty() && argument != QLatin1String("/?")
                && !argument.contains(QLatin1String("%~dp0"))) {
                return refused(QCoreApplication::translate("ServerStartScript",
                                                          "脚本会切换工作目录（%1），无法按原样启动。")
                                   .arg(argument));
            }
            continue;
        }
        if (command == QLatin1String("set")) {
            QString body = rest;
            const bool quoted = body.size() >= 2 && body.startsWith(QLatin1Char('"'))
                                && body.endsWith(QLatin1Char('"'));
            if (quoted) {
                body = body.mid(1, body.size() - 2);
            }
            if (body.startsWith(QLatin1String("/a"), Qt::CaseInsensitive)
                || body.startsWith(QLatin1String("/p"), Qt::CaseInsensitive)) {
                return refused(QCoreApplication::translate("ServerStartScript", "脚本用了 set /a 或 set /p，无法确定变量的值。"));
            }
            const int equals = body.indexOf(QLatin1Char('='));
            if (equals <= 0) {
                continue;  // `set NAME` 只是打印，不影响那条命令
            }
            static const QRegularExpression namePattern(QStringLiteral("\\A[A-Za-z_][A-Za-z0-9_]*\\z"));
            const QString name = body.left(equals);
            const QString value = body.mid(equals + 1);
            if (!namePattern.match(name).hasMatch()) {
                return refused(QCoreApplication::translate("ServerStartScript", "脚本里的变量名不合法：%1")
                                   .arg(name));
            }
            if ((!quoted && value != value.trimmed())
                || value.contains(QRegularExpression(QStringLiteral("[%!\"^&|<>()]")))) {
                return refused(QCoreApplication::translate("ServerStartScript",
                                                          "脚本里变量 %1 的值含有无法按原样还原的写法。")
                                   .arg(name));
            }
            scopes.last().variables.insert(name.toLower(), value);
            continue;
        }

        // 走到这里只可能是 java 那一行；别的命令一律不认。
        const QString program = word.startsWith(QLatin1Char('"')) ? word.mid(1, word.size() - 2) : word;
        if (!isJavaProgram(program)) {
            return refused(QCoreApplication::translate("ServerStartScript", "脚本里有无法识别的命令：%1")
                               .arg(word));
        }
        ++javaLines;
        if (javaLines > 1) {
            return refused(QCoreApplication::translate("ServerStartScript",
                                                      "脚本里有 %1 条 java 命令，无法确定启动哪一条。")
                               .arg(javaLines));
        }
        // 后面的 set 和 endlocal 不能影响已经读到的命令。继续往下扫，仍要拒绝多条 java 命令。
        if (scopes.constLast().delayedExpansion && line.contains(QLatin1Char('!'))) {
            return refused(QCoreApplication::translate("ServerStartScript",
                                                      "脚本启用了延迟展开（!变量!），无法按原样还原这条命令。"));
        }
        QHash<QString, QString> variables;
        for (const Scope &scope : scopes) variables.insert(scope.variables);
        QString expandProblem;
        if (!expandVariables(line, variables, &expanded, &expandProblem)) {
            return refused(expandProblem);
        }
    }

    if (javaLines == 0) {
        return refused(QCoreApplication::translate("ServerStartScript", "脚本里没有 java 命令。"));
    }
    const Tokens tokens = tokenizeCommand(expanded);
    if (!tokens.ok) {
        return refused(tokens.problem);
    }
    if (tokens.tokens.isEmpty()) {
        return refused(QCoreApplication::translate("ServerStartScript", "脚本里没有 java 命令。"));
    }

    Parsed parsed;
    const QString program = tokens.tokens.first();
    if (program.contains(QLatin1Char(':')) || program.startsWith(QLatin1Char('/'))
        || program.startsWith(QLatin1Char('\\'))) {
        parsed.java = program;  // 绝对路径：只记下来，用不用由调用方决定
    } else if (program.contains(QLatin1Char('/')) || program.contains(QLatin1Char('\\'))) {
        const QString relative = normalizedRelative(program);
        if (!relativePathIsSafe(relative, false)) {
            return refused(QCoreApplication::translate("ServerStartScript",
                                                      "脚本里的 java 路径不在服务端目录内：%1")
                               .arg(program));
        }
        parsed.java = relative;
    }

    bool afterEntry = false;
    QStringList heapTokens;
    qsizetype totalArgChars = 0;
    const QStringList &all = tokens.tokens;
    for (int i = 1; i < all.size(); ++i) {
        const QString token = all.at(i);
        if (afterEntry) {
            parsed.programArgs.append(token);
            continue;
        }
        if (token.startsWith(QLatin1Char('@'))) {
            if (token.size() == 1) {
                return refused(QCoreApplication::translate("ServerStartScript", "脚本里的 @ 后面没有参数文件名。"));
            }
            const QString relative = normalizedRelative(token.mid(1));
            if (!relativePathIsSafe(relative, false)) {
                return refused(QCoreApplication::translate("ServerStartScript",
                                                          "脚本引用的参数文件不在服务端目录内：%1")
                                   .arg(token.mid(1)));
            }
            const std::optional<QString> content = readArgFile ? readArgFile(relative) : std::nullopt;
            if (!content.has_value() || content->size() > kMaxArgFileChars ||
                (totalArgChars += content->size()) > 4 * kMaxArgFileChars) {
                return refused(QCoreApplication::translate("ServerStartScript", "脚本引用的参数文件无法读取：%1")
                                   .arg(relative));
            }
            const QString reference = QLatin1Char('@') + relative;
            parsed.entryFiles.append(relative);
            const QStringList argTokens = argFileTokens(*content);
            const int entryIndex = argFileEntryIndex(argTokens);
            const auto options = entryIndex >= 0 ? argTokens.first(entryIndex) : argTokens;
            heapTokens.append(options);
            if (entryIndex >= 0) {
                parsed.entryArgFile = relative;
                // 普通的长 classpath 留给 Java 读。入口文件自己也指定堆时必须把覆盖项放在
                // 文件内的 JVM 选项之后、主类之前，否则 Java 会用文件里的上限覆盖用户设置。
                if (heapBytesOf(options, QLatin1String("-Xms")) || heapBytesOf(options, QLatin1String("-Xmx"))) {
                    parsed.jvmTokens += options;
                    parsed.entryTokens = argTokens.mid(entryIndex);
                } else {
                    parsed.entryTokens.append(reference);
                }
                afterEntry = true;
            } else {
                parsed.jvmTokens.append(reference);
            }
            continue;
        }
        if (token == QLatin1String("-jar")) {
            if (i + 1 >= all.size()) {
                return refused(QCoreApplication::translate("ServerStartScript", "脚本里的 -jar 后面没有入口文件。"));
            }
            const QString jar = normalizedRelative(all.at(i + 1));
            if (!relativePathIsSafe(jar, false)) {
                return refused(QCoreApplication::translate("ServerStartScript",
                                                          "脚本里的入口文件不在服务端目录内：%1")
                                   .arg(all.at(i + 1)));
            }
            parsed.entryTokens.append(QStringLiteral("-jar"));
            parsed.entryTokens.append(jar);
            parsed.entryFiles.append(jar);
            parsed.entryJar = jar;
            afterEntry = true;
            ++i;
            continue;
        }
        if (refusedOptions().contains(token)) {
            return refused(QCoreApplication::translate("ServerStartScript", "脚本用了不支持的启动选项：%1")
                               .arg(token));
        }
        if (valueOptions().contains(token)) {
            if (i + 1 >= all.size()) {
                return refused(QCoreApplication::translate("ServerStartScript", "脚本里的 %1 后面没有参数。")
                                   .arg(token));
            }
            const QString value = all.at(i + 1);
            const bool classpath = token == QLatin1String("-cp") || token == QLatin1String("-classpath")
                                   || token == QLatin1String("--class-path");
            if (classpath && !classpathIsSafe(value)) {
                return refused(QCoreApplication::translate("ServerStartScript",
                                                          "脚本里的类路径不在服务端目录内：%1")
                                   .arg(value));
            }
            parsed.jvmTokens.append(token);
            parsed.jvmTokens.append(value);
            ++i;
            continue;
        }
        if (token.startsWith(QLatin1Char('-'))) {
            parsed.jvmTokens.append(token);
            heapTokens.append(token);
            continue;
        }
        if (!mainClassIsValid(token)) {
            return refused(QCoreApplication::translate("ServerStartScript", "脚本里的主类名不合法：%1")
                               .arg(token));
        }
        parsed.entryTokens.append(token);
        afterEntry = true;
    }

    if (!afterEntry) {
        return refused(QCoreApplication::translate("ServerStartScript", "脚本里的 java 命令没有启动入口。"));
    }
    parsed.initialHeapBytes = heapBytesOf(heapTokens, QLatin1String("-Xms"));
    parsed.maximumHeapBytes = heapBytesOf(heapTokens, QLatin1String("-Xmx"));
    parsed.memoryMb = int(parsed.maximumHeapBytes >> 20);
    parsed.ok = true;
    return parsed;
}

}  // namespace ServerStartScript
