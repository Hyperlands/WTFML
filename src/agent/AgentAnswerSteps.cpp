/**
 * @file AgentAnswerSteps.cpp
 * @brief 答案切分：`###` 分步、`[[recipe:…]]` 合成表标记、`来源：…` 来源行（见 .hpp）。
 */

#include "AgentAnswerSteps.hpp"

#include <QRegularExpression>

namespace {

enum PieceKind { kText = 0, kHeading = 1, kRecipe = 2, kImage = 3 };

struct Piece {
    int kind = kText;
    QString text;
    QString recipe;
    QString image;
};

/// 围栏代码块的行：``` 或 ~~~。
bool isFence(const QString &trimmed) {
    return trimmed.startsWith(QStringLiteral("```")) || trimmed.startsWith(QStringLiteral("~~~"));
}

/// 三级标题：`### 标题`（`####` 这种更深的不算一步的标题线）。光有一个 `###`、标题还没写出来的
/// 那种不算 —— 流式输出里会有一帧正好停在这里，那时它不该变成一张没有标题的卡片。
bool isHeading(const QString &trimmed) {
    if (!trimmed.startsWith(QStringLiteral("###"))) return false;
    if (trimmed.size() <= 3 || trimmed.at(3) != QLatin1Char(' ')) return false;
    return !trimmed.mid(3).trimmed().isEmpty();
}

/// 单独一行的 `[[recipe:物品ID]]`：ID 里可以带冒号（`minecraft:beacon`）。
bool parseRecipeMarker(const QString &trimmed, QString *id) {
    const QString prefix = QStringLiteral("[[recipe:");
    const QString suffix = QStringLiteral("]]");
    if (!trimmed.startsWith(prefix) || !trimmed.endsWith(suffix)) return false;
    if (trimmed.size() <= prefix.size() + suffix.size()) return false;
    const QString inner = trimmed.mid(prefix.size(), trimmed.size() - prefix.size() - suffix.size())
                              .trimmed();
    if (inner.isEmpty() || inner.contains(QStringLiteral("[["))) return false;
    *id = inner;
    return true;
}

/// 单独一行的 `[[image:编号]]`：编号是 6 位十六进制（大小写都认，存小写）。流式写到半截、
/// 没有闭合的 `]]` 时不算，这一帧不会闪出图片。
bool parseImageMarker(const QString &trimmed, QString *id) {
    const QString prefix = QStringLiteral("[[image:");
    const QString suffix = QStringLiteral("]]");
    if (!trimmed.startsWith(prefix) || !trimmed.endsWith(suffix)) return false;
    if (trimmed.size() <= prefix.size() + suffix.size()) return false;
    const QString inner = trimmed.mid(prefix.size(), trimmed.size() - prefix.size() - suffix.size())
                              .trimmed();
    if (inner.size() != 6) return false;
    for (const QChar ch : inner) {
        const ushort code = ch.unicode();
        const bool hex = (code >= '0' && code <= '9') || (code >= 'a' && code <= 'f') ||
                         (code >= 'A' && code <= 'F');
        if (!hex) return false;
    }
    *id = inner.toLower();
    return true;
}

/// 来源行的标签：中文的 `来源：` / `来源:`，英文的 `Source:` / `Sources:`（不区分大小写）。
/// 这两个中文串是**模型写出来的格式标记**，不是界面文案（不进译文）。  // i18n-ignore
/// @p englishOut 记下标签是中文还是英文：标签后面是空的、要拿各条链接的文字拼来源时，
/// 分隔符跟着标签的语言走（中文「、」，英文 `, `）。
bool stripSourceLabel(const QString &line, QString *rest, bool *englishOut) {
    const QString trimmed = line.trimmed();
    const QStringList chineseLabels{QStringLiteral("来源："),  // i18n-ignore
                                    QStringLiteral("来源:")};  // i18n-ignore
    for (const QString &label : chineseLabels) {
        if (!trimmed.startsWith(label)) continue;
        *rest = trimmed.mid(label.size()).trimmed();
        *englishOut = false;
        return true;
    }
    const QStringList englishLabels{QStringLiteral("source:"), QStringLiteral("sources:")};
    for (const QString &label : englishLabels) {
        if (!trimmed.startsWith(label, Qt::CaseInsensitive)) continue;
        *rest = trimmed.mid(label.size()).trimmed();
        *englishOut = true;
        return true;
    }
    return false;
}

/// 行首的列表符号（`-` / `*` / `+` / `•` / `·` / `1.`）去掉。
QString stripListMarker(const QString &trimmed) {
    static const QRegularExpression marker(
        QStringLiteral(R"(^(?:[-*+•·]|\d+[.)、])\s*)"));  // i18n-ignore: 标点不是文案
    const QRegularExpressionMatch match = marker.match(trimmed);
    return match.hasMatch() ? trimmed.mid(match.capturedLength()).trimmed() : trimmed;
}

/// 一条裸网址（`https://…` 这种）。
bool isBareUrl(const QString &text) {
    static const QRegularExpression url(QStringLiteral(R"(^(?:https?|ftp)://\S+$)"));
    return url.match(text).hasMatch();
}

/// 整行只有一条链接：裸网址、`<网址>`，或 `[文字](网址)`（前面可能还有列表符号）。
/// 模型把用到的页面单独列成几行时，一行就是这三种形状之一。
bool isLinkOnlyLine(const QString &trimmed) {
    const QString rest = stripListMarker(trimmed);
    if (rest.isEmpty()) return false;
    if (isBareUrl(rest)) return true;
    if (rest.size() > 2 && rest.startsWith(QLatin1Char('<')) && rest.endsWith(QLatin1Char('>')) &&
        isBareUrl(rest.mid(1, rest.size() - 2).trimmed())) {
        return true;
    }
    static const QRegularExpression oneLink(QStringLiteral(R"(^\[[^\]]*\]\([^()\s]+\)$)"));
    return oneLink.match(rest).hasMatch();
}

/// 一条 Markdown 链接 `[文字](网址)`。
const QRegularExpression &markdownLinkPattern() {
    static const QRegularExpression link(QStringLiteral(R"(\[([^\]]*)\]\([^()\s]+\))"));
    return link;
}

/// 一行里每条 `[文字](网址)` 的文字（空的不要）。顺序与出现顺序一致。
QStringList linkTextsOf(const QString &line) {
    QStringList texts;
    auto it = markdownLinkPattern().globalMatch(line);
    while (it.hasNext()) {
        const QString text = it.next().captured(1).trimmed();
        if (!text.isEmpty()) texts.append(text);
    }
    return texts;
}

/// 来源行里只留名字：`[文字](网址)` 换成文字，裸网址整个删掉，再收拾多出来的分隔符、
/// 括号和空格（模型常写成 `来源：MC百科（https://…）、Minecraft Wiki（https://…）`）。
QString cleanSourceText(const QString &text) {
    QString out = text.trimmed();
    out.replace(markdownLinkPattern(), QStringLiteral("\\1"));
    static const QRegularExpression bareUrl(QStringLiteral(
        R"((?:https?|ftp)://[^\s<>()（）\[\]【】，,、；;]+)"));  // i18n-ignore: 标点不是文案
    out.replace(bareUrl, QString());
    // 网址删掉之后空出来的那对括号也删掉：`MC百科（）` → `MC百科`。
    static const QRegularExpression emptyBrackets(QStringLiteral(
        R"(（\s*）|\(\s*\)|<\s*>|【\s*】)"));  // i18n-ignore: 标点不是文案
    out.replace(emptyBrackets, QString());

    // 连着写了一遍又一遍的分隔符压成一个，首尾多出来的去掉（`A、、B` → `A、B`、
    // `A , B` → `A, B`、`A、` → `A`）。分隔符后面的那一个空格原样留着。
    const auto isSeparator = [](QChar ch) {
        // 「、」占三个 UTF-8 字节，`QLatin1Char` 装不下（要比的是码位，不是字节）。
        return ch == QChar(0x3001) || ch == QLatin1Char(',') || ch == QChar(0xFF0C) ||
               ch == QLatin1Char(';') || ch == QChar(0xFF1B);
    };
    QString tidied;
    tidied.reserve(out.size());
    bool pendingSeparator = false;
    bool pendingSpace = false;
    QChar pendingChar;
    for (const QChar ch : out) {
        if (isSeparator(ch)) {
            if (!pendingSeparator && !tidied.trimmed().isEmpty()) {
                while (!tidied.isEmpty() && tidied.back().isSpace()) tidied.chop(1);
                pendingSeparator = true;
                pendingChar = ch;
                pendingSpace = false;
            }
            continue;
        }
        if (pendingSeparator) {
            if (ch.isSpace()) {
                pendingSpace = true;
                continue;
            }
            tidied += pendingChar;
            if (pendingSpace) tidied += QLatin1Char(' ');
            pendingSeparator = false;
            pendingSpace = false;
        }
        tidied += ch;
    }
    return tidied.trimmed();
}

/// 结论与标题按**纯文字**画（见 .hpp），Markdown 记号在这里去掉：`[文字](网址)` 只留文字，
/// 反引号、`**` 与 `*` 去掉、里面的字留着。正文照旧交给 Markdown 渲染，这一层不碰。
QString stripInlineMarkers(const QString &text) {
    QString out;
    out.reserve(text.size());
    int i = 0;
    while (i < text.size()) {
        const QChar ch = text.at(i);
        if (ch == QLatin1Char('`')) {
            const int end = text.indexOf(QLatin1Char('`'), i + 1);
            if (end > i) {
                out += text.mid(i + 1, end - i - 1);
                i = end + 1;
                continue;
            }
        }
        if (text.mid(i, 2) == QLatin1String("**")) {
            const int end = text.indexOf(QStringLiteral("**"), i + 2);
            if (end > i) {
                out += stripInlineMarkers(text.mid(i + 2, end - i - 2));
                i = end + 2;
                continue;
            }
        }
        if (ch == QLatin1Char('*')) {
            // `3*3` 是乘法：`*` 左右两边都是数字时它不是标记，原样留着（不然「3*3 的平台」会写成
            // 「33 的平台」）。开头和结尾那一个 `*` 也按同一条判，所以只看左右各一个字。
            const bool betweenDigits = i > 0 && text.at(i - 1).isDigit() && i + 1 < text.size() &&
                                       text.at(i + 1).isDigit();
            const int end = text.indexOf(QLatin1Char('*'), i + 1);
            if (!betweenDigits && end > i + 1) {
                out += stripInlineMarkers(text.mid(i + 1, end - i - 1));
                i = end + 1;
                continue;
            }
        }
        if (ch == QLatin1Char('[')) {
            const int close = text.indexOf(QStringLiteral("]("), i + 1);
            const int end = close >= 0 ? text.indexOf(QLatin1Char(')'), close + 2) : -1;
            if (close > i && end > close) {
                out += stripInlineMarkers(text.mid(i + 1, close - i - 1));
                i = end + 1;
                continue;
            }
        }
        out += ch;
        ++i;
    }
    return out;
}

/// 括号里**只有**物品编号（`命名空间:路径`）时连括号一起去掉：`沉重核心（minecraft:heavy_core）`
/// → `沉重核心`。括号前面那一段空白一起去掉：`Heavy Core (minecraft:heavy_core) recipe`
/// → `Heavy Core recipe`（不然英文句中留下两个空格、句尾多一个空格）。全角、半角括号都算，
/// 括号里编号两边多出来的空格不管。
///
/// 编号的规矩：**命名空间小写字母开头**，路径只含小写字母、数字与 `_ . / -`、且**至少有一个
/// 小写字母**，**而且不以 `/` 开头**（不然括号里的网址 `（https://example.com/a）` 会被当成
/// 物品编号删掉）。这条用来挡住长得像但**不是**编号的比例与时刻 —— `（1:8）`（坐标比例，下界坐标
/// 就是这样写的）、`(12:30)`、`（xp:3）` 都原样留着；`ae2:16k_crafting_storage` 这种路径数字
/// 开头、里面有字母的照旧认（它的命名空间是 `ae2`）。不带冒号的括号（`信标（Beacon）`、
/// `（game.recipes）`）也不是编号。
QString dropItemIdParens(const QString &text) {
    static const QRegularExpression idInParens(QStringLiteral(
        R"([ \t]*(?:（[ \t]*[a-z][a-z0-9_.-]*:(?!\/)(?=[a-z0-9_./-]*[a-z])[a-z0-9_./-]+[ \t]*）|[ \t]*\([ \t]*[a-z][a-z0-9_.-]*:(?!\/)(?=[a-z0-9_./-]*[a-z])[a-z0-9_./-]+[ \t]*\)))"));  // i18n-ignore: 标点不是文案
    QString out = text;
    out.replace(idInParens, QString());
    return out;
}

/// 一行结论 / 标题的纯文字形态。
QString plainLine(const QString &text) { return dropItemIdParens(stripInlineMarkers(text)); }

/// 标题开头的步骤序号去掉：`第 1 步：`、`第一步、`、`步骤 1：`、`Step 1:`、`Step 1 -` 这几类，
/// 后面要有分隔符或空格（`第一次点火`、`Step stone` 不动）；去掉后一个字都不剩时保留原样。
QString stripStepNumber(const QString &title) {
    static const QRegularExpression prefix(QStringLiteral(
        R"(^[ \t]*(?:第[ \t]*(?:[0-9]+|[零一二三四五六七八九十百两]+)[ \t]*步|步骤[ \t]*(?:[0-9]+|[零一二三四五六七八九十百两]+)|[Ss][Tt][Ee][Pp][ \t]*[0-9]+)(?=[ \t：:、,，.．\-—–)）]))"));  // i18n-ignore: 标点不是文案
    const QRegularExpressionMatch match = prefix.match(title);
    if (!match.hasMatch()) return title;
    static const QRegularExpression separators(QStringLiteral(R"(^[ \t：:、,，.．\-—–)）]+)"));  // i18n-ignore: 标点不是文案
    QString rest = title.mid(match.capturedLength());
    rest.remove(separators);
    rest = rest.trimmed();
    if (rest.isEmpty()) return title;
    return rest;
}

/// 逐行去掉记号（结论可以是几行，见 .hpp）。
QString plainLines(const QString &text) {
    QStringList lines;
    for (const QString &line : text.split(QLatin1Char('\n'))) lines.append(plainLine(line));
    return lines.join(QLatin1Char('\n'));
}

QString firstNonEmptyLine(const QString &text) {
    for (const QString &line : text.split(QLatin1Char('\n'))) {
        const QString trimmed = line.trimmed();
        if (!trimmed.isEmpty()) return trimmed;
    }
    return {};
}

}  // namespace

AgentAnswer AgentAnswerSteps::split(const QString &markdown, bool finished) {
    AgentAnswer answer;
    QList<Piece> pieces;
    bool inCode = false;
    for (QString line : markdown.split(QLatin1Char('\n'))) {
        if (line.endsWith(QLatin1Char('\r'))) line.chop(1);
        const QString trimmed = line.trimmed();
        const bool fence = isFence(trimmed);
        if (fence) inCode = !inCode;
        // 代码块里的 `###`、`[[recipe:…]]` 与 `[[image:…]]` 都不是标记：围栏行自己也不算。
        if (!inCode && !fence) {
            if (isHeading(trimmed)) {
                pieces.append(Piece{kHeading, trimmed.mid(3).trimmed(), {}, {}});
                continue;
            }
            QString recipeId;
            if (parseRecipeMarker(trimmed, &recipeId)) {
                pieces.append(Piece{kRecipe, {}, recipeId, {}});
                continue;
            }
            QString imageId;
            if (parseImageMarker(trimmed, &imageId)) {
                pieces.append(Piece{kImage, {}, {}, imageId});
                continue;
            }
        }
        pieces.append(Piece{kText, line, {}, {}});
    }

    // 最后一段是来源：从末尾往前跳过空行和**只有链接的行**，碰到 `来源：` / `Source:` 那一行
    // 才算来源行 —— 模型把用到的页面单独列在它下面，那几行一并当来源的一部分（不进正文）。
    // 一路没碰到标签行时一行都不丢，末尾那些链接行照旧当正文。
    int sourceIndex = -1;
    QList<int> linkLineIndexes;
    for (int i = int(pieces.size()) - 1; i >= 0; --i) {
        const Piece &piece = pieces.at(i);
        if (piece.kind != kText) break;
        const QString trimmed = piece.text.trimmed();
        if (trimmed.isEmpty()) continue;
        if (isLinkOnlyLine(trimmed)) {
            linkLineIndexes.append(i);
            continue;
        }
        QString rest;
        bool englishLabel = false;
        if (!stripSourceLabel(piece.text, &rest, &englishLabel)) {
            break;  // 不是标签行：上面那些链接行是正文，不作来源
        }
        sourceIndex = i;
        QString source = cleanSourceText(rest);
        if (source.isEmpty()) {
            // 标签后面是空的（或者只剩网址）：拿各条 `[文字](网址)` 的文字拼，分隔符跟着
            // 标签的语言走。一条文字都没有就没有来源行。
            QStringList names;
            for (auto it = linkLineIndexes.crbegin(); it != linkLineIndexes.crend(); ++it) {
                for (const QString &name : linkTextsOf(pieces.at(*it).text)) {
                    if (!names.contains(name)) names.append(name);
                }
            }
            source = names.join(englishLabel ? QStringLiteral(", ")
                                             : QStringLiteral("、"));  // i18n-ignore: 中文标签用的分隔符
        }
        answer.source = source;
        break;
    }
    // 只有认出来源行时那些链接行才算来源的一部分。
    const QList<int> sourceLinkLines = sourceIndex >= 0 ? linkLineIndexes : QList<int>();
    const auto isSourcePiece = [sourceIndex, &sourceLinkLines](int index) {
        return index == sourceIndex || sourceLinkLines.contains(index);
    };

    int firstHeading = -1;
    for (int i = 0; i < pieces.size(); ++i) {
        if (pieces.at(i).kind == kHeading) {
            firstHeading = i;
            break;
        }
    }

    // 结论：第一个 `###` 之前的正文（来源行不算）。
    QStringList introLines;
    for (int i = 0; i < (firstHeading < 0 ? pieces.size() : firstHeading); ++i) {
        if (isSourcePiece(i)) continue;
        if (pieces.at(i).kind != kText) continue;
        introLines.append(pieces.at(i).text);
    }
    const QString intro = introLines.join(QLatin1Char('\n')).trimmed();

    if (firstHeading < 0) {
        // 没有 `###`：整段作一步；一句话答完的那种答案就落在这里。
        answer.summary = plainLine(firstNonEmptyLine(intro));
        AgentAnswerStep step;
        QStringList bodyLines;
        for (int i = 0; i < pieces.size(); ++i) {
            if (isSourcePiece(i)) continue;
            if (pieces.at(i).kind == kRecipe) {
                step.recipeIds.append(pieces.at(i).recipe);
            } else if (pieces.at(i).kind == kImage) {
                if (step.imageId.isEmpty()) step.imageId = pieces.at(i).image;
            } else {
                bodyLines.append(pieces.at(i).text);
            }
        }
        step.body = bodyLines.join(QLatin1Char('\n')).trimmed();
        step.complete = finished;
        if (!step.body.isEmpty() || !step.recipeIds.isEmpty() || !step.imageId.isEmpty()) {
            answer.steps.append(step);
        }
        return answer;
    }

    answer.summary = plainLines(intro);
    // 第一个 `###` 之前出现的 `[[recipe:…]]` 与 `[[image:…]]` 并进第一步（放在它自己那几个之前）。
    QStringList introRecipes;
    QString introImage;
    for (int i = 0; i < firstHeading; ++i) {
        if (pieces.at(i).kind == kRecipe) introRecipes.append(pieces.at(i).recipe);
        else if (pieces.at(i).kind == kImage && introImage.isEmpty()) introImage = pieces.at(i).image;
    }
    bool firstStep = true;
    int index = firstHeading;
    while (index < pieces.size()) {
        if (pieces.at(index).kind != kHeading) {
            ++index;
            continue;
        }
        AgentAnswerStep step;
        if (firstStep) {
            step.recipeIds = introRecipes;
            step.imageId = introImage;
            firstStep = false;
        }
        step.title = stripStepNumber(plainLine(pieces.at(index).text));
        ++index;
        QStringList bodyLines;
        while (index < pieces.size() && pieces.at(index).kind != kHeading) {
            if (!isSourcePiece(index)) {
                if (pieces.at(index).kind == kRecipe) {
                    step.recipeIds.append(pieces.at(index).recipe);
                } else if (pieces.at(index).kind == kImage) {
                    if (step.imageId.isEmpty()) step.imageId = pieces.at(index).image;
                } else {
                    bodyLines.append(pieces.at(index).text);
                }
            }
            ++index;
        }
        step.body = bodyLines.join(QLatin1Char('\n')).trimmed();
        answer.steps.append(step);
    }
    // 后面的 `###` 出现了、或者流结束了，前一步才算写完：第 1 步写完就能先显示。
    for (int i = 0; i < answer.steps.size(); ++i) {
        answer.steps[i].complete = finished || i + 1 < answer.steps.size();
    }
    return answer;
}
