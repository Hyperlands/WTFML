#include "LaunchWrapper.hpp"

#include <QCoreApplication>
#include <QDir>

namespace LaunchWrapper {
namespace {

QString tr(const char *text) { return QCoreApplication::translate("LaunchWrapper", text); }

bool needsQuotes(const QString &word) {
    if (word.isEmpty()) {
        return true;
    }
    for (const QChar &ch : word) {
        if (ch.isSpace() || ch == QLatin1Char('"')) {
            return true;
        }
    }
    return false;
}

} // namespace

Command parse(const QString &text, QString *errorOut) {
    if (errorOut != nullptr) {
        errorOut->clear();
    }
    Command result;
    QString word;
    bool inQuotes = false;
    bool started = false;  // 这一个词已经有字了（含一个空引号对 ""）
    const auto flush = [&] {
        if (!started) {
            return;
        }
        if (result.program.isEmpty()) {
            result.program = word;
        } else {
            result.args.append(word);
        }
        word.clear();
        started = false;
    };
    for (qsizetype i = 0; i < text.size(); ++i) {
        const QChar ch = text.at(i);
        if (ch == QLatin1Char('"')) {
            // 两个连续的双引号 = 一个字面量双引号（cmd 那一套也是这么写的）。它进不了
            // 文件名，但能进参数，所以允许；真正的"参数里可以带引号"由 resolve() 挡。
            if (inQuotes && i + 1 < text.size() && text.at(i + 1) == QLatin1Char('"')) {
                word.append(QLatin1Char('"'));
                started = true;
                ++i;
                continue;
            }
            inQuotes = !inQuotes;
            started = true;
            continue;
        }
        if (!inQuotes && ch.isSpace()) {
            flush();
            continue;
        }
        word.append(ch);
        started = true;
    }
    if (inQuotes) {
        if (errorOut != nullptr) {
            *errorOut = tr("包装参数里的双引号没有闭合。");
        }
        return Command();
    }
    flush();
    if (result.program.trimmed().isEmpty()) {
        // 只填了一串空白 = 没填。空串、全空白、只填了 "" 都按"没配包装器"处理：
        // 用户把那一格清空的意思就是不包装，不该变成"启动失败：包装器为空"。
        return Command();
    }
    return result;
}

QString format(const Command &command) {
    const auto wrap = [](const QString &word) {
        if (!needsQuotes(word)) {
            return word;
        }
        QString escaped = word;
        escaped.replace(QLatin1Char('"'), QStringLiteral("\"\""));
        return QLatin1Char('"') + escaped + QLatin1Char('"');
    };
    QStringList words;
    if (!command.program.isEmpty()) {
        words.append(wrap(command.program));
    }
    for (const QString &arg : command.args) {
        words.append(wrap(arg));
    }
    return words.join(QLatin1Char(' '));
}

Invocation resolve(const Command &wrapper, const QString &javaProgram,
                   const QStringList &javaArguments, QString *errorOut) {
    if (errorOut != nullptr) {
        errorOut->clear();
    }
    const QString java = javaProgram.isEmpty() ? QStringLiteral("java") : javaProgram;
    Invocation plain{java, javaArguments};
    // 只填了参数 = 半截输入（`parse()` 拆不出这种形态，手改的 meta 或者别处写进去的
    // 可以）。它**不是**"没配包装器"：那些参数一个都不会生效，用户以为插进去了。
    if (wrapper.program.trimmed().isEmpty() && !wrapper.args.isEmpty()) {
        if (errorOut != nullptr) {
            *errorOut = tr("包装参数填了，但包装器程序为空。");
        }
        return Invocation();
    }
    if (wrapper.isEmpty()) {
        return plain;
    }
    const QString program = wrapper.program.trimmed();
    if (needsQuotes(program)) {
        // 走到这儿说明 program 自己带着空白（`parse()` 拆出来的词不会有）。这种输入只
        // 可能来自手改的 wtfml.meta，或者旧版本写下的半截值 —— 认不出它的边界。
        if (errorOut != nullptr) {
            *errorOut = tr("包装器程序含空格，请用双引号把路径包起来。");
        }
        return Invocation();
    }
    for (const QString &arg : wrapper.args) {
        if (!arg.contains(QLatin1Char('"'))) {
            continue;
        }
        // QProcess 会把 arguments() 原样交给 CreateProcess，而 .bat 那一份还要再过一遍
        // cmd 的规矩 —— 一条同时满足两边、又能表达字面量引号的写法不存在。明确拒绝比
        // "能启动但参数少半截"好。
        if (errorOut != nullptr) {
            *errorOut = tr("包装参数里不能带双引号（不入 cmd 的反引号写法不存在）。");
        }
        return Invocation();
    }
    const QFileInfo info(program);
    if (info.isAbsolute()) {
        QFileInfo resolved(QDir::toNativeSeparators(info.absoluteFilePath()));
        if (!resolved.exists()) {
            if (errorOut != nullptr) {
                *errorOut = tr("包装器不存在：%1").arg(QDir::toNativeSeparators(program));
            }
            return Invocation();
        }
    }
    Invocation result;
    result.program = program;
    result.arguments = wrapper.args;
    result.arguments.append(java);
    result.arguments.append(javaArguments);
    return result;
}

} // namespace LaunchWrapper
