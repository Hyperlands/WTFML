/**
 * @file AgentMarkdown.cpp
 * @brief 逐行 Markdown 渲染（先转义 HTML，再放行白名单标签）。
 */

#include "AgentMarkdown.hpp"

#include <QRegularExpression>
#include <QStringList>

namespace {

QString escapeHtml(const QString &text) {
    QString escaped = text;
    escaped.replace(QLatin1Char('&'), QStringLiteral("&amp;"));
    escaped.replace(QLatin1Char('<'), QStringLiteral("&lt;"));
    escaped.replace(QLatin1Char('>'), QStringLiteral("&gt;"));
    escaped.replace(QLatin1Char('"'), QStringLiteral("&quot;"));
    return escaped;
}

/// 从 @p from 起的裸网址有多长；不是网址返回 0。句末标点、Markdown 记号和多出来的右括号不算在内。
qsizetype bareUrlLength(const QString &text, qsizetype from) {
    // 网址后面常常直接跟中文：非 ASCII 字只在 `/`、`=`、`_`、`-`、`(` 后面才算网址的一部分（wiki/红石）。
    static const QRegularExpression pattern(
        QStringLiteral(R"(https?://(?:[!#-&(-;=?-Z_a-z~]|(?<=[/=_(-])[^\x00-\x7f\p{P}\p{Z}]+)+)"),
        QRegularExpression::CaseInsensitiveOption | QRegularExpression::UseUnicodePropertiesOption);
    const QRegularExpressionMatch match =
        pattern.match(text, from, QRegularExpression::NormalMatch, QRegularExpression::AnchorAtOffsetMatchOption);
    if (!match.hasMatch()) return 0;
    QStringView url = match.capturedView();
    while (QStringView(u".,;:!?*_~").contains(url.back()) ||
           (url.back() == QLatin1Char(')') && url.count(QLatin1Char(')')) > url.count(QLatin1Char('(')))) {
        url.chop(1);
    }
    return url.size() > url.indexOf(QLatin1String("//")) + 2 ? url.size() : 0;
}

/// @p links 为假时不认链接：链接文字里再出现网址，不能套一层链接。
QString inlineMarkdown(const QString &text, bool links = true) {
    QString result;
    result.reserve(text.size());
    int i = 0;
    while (i < text.size()) {
        if (text.at(i) == QLatin1Char('`')) {
            const int end = text.indexOf(QLatin1Char('`'), i + 1);
            if (end > i) {
                result += QStringLiteral("<code>") +
                          escapeHtml(text.mid(i + 1, end - i - 1)) + QStringLiteral("</code>");
                i = end + 1;
                continue;
            }
        }
        if (text.mid(i, 2) == QLatin1String("**")) {
            const int end = text.indexOf(QStringLiteral("**"), i + 2);
            if (end > i) {
                result += QStringLiteral("<b>") +
                          inlineMarkdown(text.mid(i + 2, end - i - 2), links) + QStringLiteral("</b>");
                i = end + 2;
                continue;
            }
        }
        if (links && (text.at(i) == QLatin1Char('h') || text.at(i) == QLatin1Char('H'))) {
            if (const qsizetype length = bareUrlLength(text, i); length > 0) {
                const QString url = escapeHtml(text.mid(i, length));
                result += QStringLiteral("<a href=\"%1\">%1</a>").arg(url);
                i += int(length);
                continue;
            }
        }
        if (links && text.at(i) == QLatin1Char('[')) {
            const int close = text.indexOf(QStringLiteral("]("), i + 1);
            int end = close >= 0 ? text.indexOf(QLatin1Char(')'), close + 2) : -1;
            // 网址自己带括号（…/Foo_(bar)）：配上对的那个右括号才是结尾。
            while (end > close) {
                const QStringView url = QStringView(text).mid(close + 2, end - close - 2);
                if (url.count(QLatin1Char('(')) <= url.count(QLatin1Char(')'))) break;
                const int next = text.indexOf(QLatin1Char(')'), end + 1);
                if (next < 0) break;
                end = next;
            }
            if (close > i && end > close) {
                const QString label = text.mid(i + 1, close - i - 1);
                const QString url = text.mid(close + 2, end - close - 2);
                if ((url.startsWith(QLatin1String("https://")) ||
                     url.startsWith(QLatin1String("http://"))) &&
                    !url.contains(QLatin1Char('"')) && !url.contains(QLatin1Char('\''))) {
                    result += QStringLiteral("<a href=\"") + escapeHtml(url) +
                              QStringLiteral("\">") + inlineMarkdown(label, false) +
                              QStringLiteral("</a>");
                    i = end + 1;
                    continue;
                }
            }
        }
        // 词中间的下划线（mod_id）不是强调，否则会一路配到后面网址里的下划线。
        const bool insideWord = text.at(i) == QLatin1Char('_') && i > 0 && text.at(i - 1).isLetterOrNumber();
        // 数字两边都是 `*`（`3*3` 是乘法，不是斜体）：原样留着，不当强调的开关。
        // 开头与结尾那一个 `*` 也按同一条判，所以只看左右各一个字。
        const bool betweenDigits = text.at(i) == QLatin1Char('*') && i > 0 &&
                                   text.at(i - 1).isDigit() && i + 1 < text.size() &&
                                   text.at(i + 1).isDigit();
        if (!insideWord && !betweenDigits &&
            (text.at(i) == QLatin1Char('*') || text.at(i) == QLatin1Char('_'))) {
            const QChar marker = text.at(i);
            const int end = text.indexOf(marker, i + 1);
            if (end > i + 1) {
                result += QStringLiteral("<i>") +
                          inlineMarkdown(text.mid(i + 1, end - i - 1), links) + QStringLiteral("</i>");
                i = end + 1;
                continue;
            }
        }
        result += escapeHtml(QString(text.at(i)));
        ++i;
    }
    return result;
}

}  // namespace

namespace AgentMarkdown {

QString toHtml(const QString &markdown) {
    const QStringList lines = markdown.split(QLatin1Char('\n'));
    QString html;
    bool inCode = false;
    bool inList = false;
    bool ordered = false;  // 当前列表是 <ol> 还是 <ul>
    bool inTable = false;
    QString paragraph;

    const auto flushParagraph = [&] {
        if (!paragraph.isEmpty()) {
            html += QStringLiteral("<p>") + inlineMarkdown(paragraph) + QStringLiteral("</p>");
            paragraph.clear();
        }
    };
    const auto closeList = [&] {
        if (inList) {
            html += ordered ? QStringLiteral("</ol>") : QStringLiteral("</ul>");
            inList = false;
        }
    };

    for (int index = 0; index < lines.size(); ++index) {
        const QString line = lines.at(index);
        if (line.startsWith(QLatin1String("```"))) {
            flushParagraph();
            closeList();
            if (inCode) {
                html += QStringLiteral("</code></pre>");
                inCode = false;
            } else {
                html += QStringLiteral("<pre><code>");
                inCode = true;
            }
            continue;
        }
        if (inCode) {
            html += escapeHtml(line) + QLatin1Char('\n');
            continue;
        }
        const QString trimmed = line.trimmed();
        if (trimmed.isEmpty()) {
            flushParagraph();
            closeList();
            if (inTable) {
                html += QStringLiteral("</table>");
                inTable = false;
            }
            continue;
        }
        // 游戏内回答的合成表与图片标记（`AgentAnswerSteps`）：只给游戏里的卡片用，不当正文显示；没写完的半截也不闪出来。
        if (trimmed.startsWith(QLatin1String("[[recipe:")) ||
            trimmed.startsWith(QLatin1String("[[image:"))) {
            flushParagraph();
            continue;
        }
        if (trimmed.startsWith(QLatin1Char('|')) && trimmed.endsWith(QLatin1Char('|'))) {
            flushParagraph();
            closeList();
            QStringList cells = trimmed.mid(1, trimmed.size() - 2).split(QLatin1Char('|'));
            bool separator = true;
            for (const QString &cell : cells) {
                QString value = cell.trimmed();
                value.remove(QLatin1Char('-'));
                value.remove(QLatin1Char(':'));
                if (value.trimmed().size() != 0) {
                    separator = false;
                }
            }
            if (separator) {
                continue;  // |---|:--:| 这一行只是分隔
            }
            if (!inTable) {
                html += QStringLiteral("<table border=\"1\" cellspacing=\"0\" cellpadding=\"4\">");
                inTable = true;
            }
            html += QStringLiteral("<tr>");
            for (const QString &cell : cells) {
                html += QStringLiteral("<td>") + inlineMarkdown(cell.trimmed()) + QStringLiteral("</td>");
            }
            html += QStringLiteral("</tr>");
            continue;
        }
        if (inTable) {
            html += QStringLiteral("</table>");
            inTable = false;
        }
        if (trimmed.startsWith(QLatin1String("---")) || trimmed.startsWith(QLatin1String("***"))) {
            flushParagraph();
            closeList();
            html += QStringLiteral("<hr/>");
            continue;
        }
        if (trimmed.startsWith(QLatin1Char('#'))) {
            flushParagraph();
            closeList();
            int level = 0;
            while (level < trimmed.size() && level < 6 && trimmed.at(level) == QLatin1Char('#')) {
                ++level;
            }
            const QString text = trimmed.mid(level).trimmed();
            html += QStringLiteral("<h%1>%2</h%1>").arg(level).arg(inlineMarkdown(text));
            continue;
        }
        if (trimmed.startsWith(QLatin1String("> ")) || trimmed == QLatin1String(">")) {
            flushParagraph();
            closeList();
            html += QStringLiteral("<blockquote>") + inlineMarkdown(trimmed.mid(1).trimmed()) +
                    QStringLiteral("</blockquote>");
            continue;
        }
        const bool bullet = trimmed.startsWith(QLatin1String("- ")) ||
                            trimmed.startsWith(QLatin1String("* "));
        // 有序列表「1. 」「2) 」：模型最常给的分步写法，不认就会挤成一段。
        static const QRegularExpression numbered(QStringLiteral(R"(^(\d{1,3})[.)] )"));
        const QRegularExpressionMatch number = numbered.match(trimmed);
        if (bullet || number.hasMatch()) {
            flushParagraph();
            if (inList && ordered != !bullet) closeList();
            if (!inList) {
                ordered = !bullet;
                // 被空行或说明段落隔开的编号照原文的号接着排，不从 1 重来。
                const int start = ordered ? number.captured(1).toInt() : 1;
                html += !ordered   ? QStringLiteral("<ul>")
                        : start == 1 ? QStringLiteral("<ol>")
                                     : QStringLiteral("<ol start=\"%1\">").arg(start);
                inList = true;
            }
            const QString item = bullet ? trimmed.mid(2) : trimmed.mid(number.capturedLength());
            html += QStringLiteral("<li>") + inlineMarkdown(item) + QStringLiteral("</li>");
            continue;
        }
        closeList();
        if (!paragraph.isEmpty()) paragraph += QLatin1Char('\n');
        paragraph += trimmed;
    }
    if (inCode) {
        html += QStringLiteral("</code></pre>");
    }
    flushParagraph();
    closeList();
    if (inTable) html += QStringLiteral("</table>");
    return html;
}

}  // namespace AgentMarkdown
