/**
 * @file AgentMarkdownTests.cpp
 * @brief 受控 Markdown：HTML 转义、脚本/图片移除、围栏、链接、表格、CJK。
 */

#include "Support.hpp"

#include "AgentMarkdown.hpp"

void runAgentMarkdownTests() {
    {
        const QString html = AgentMarkdown::toHtml(QStringLiteral("先查：\n1. 看日志\n2. 换版本\n- 备注"));
        check(html.contains(QStringLiteral("<ol><li>看日志</li><li>换版本</li></ol><ul><li>备注</li></ul>")),
              "Markdown：有序列表成 <ol>，和无序列表交替时各自闭合", html);
        const QString split = AgentMarkdown::toHtml(QStringLiteral("1. 甲\n\n2. 乙"));
        check(split.contains(QStringLiteral("<ol><li>甲</li></ol><ol start=\"2\"><li>乙</li></ol>")),
              "Markdown：空行隔开的编号接着排", split);
    }
    {
        const QString html = AgentMarkdown::toHtml(QStringLiteral("<script>alert(1)</script>"));
        check(!html.contains(QStringLiteral("<script")), "Markdown：原始 script 被转义");
        check(html.contains(QStringLiteral("&lt;script&gt;")), "Markdown：script 以文本显示");
    }
    {
        const QString html = AgentMarkdown::toHtml(QStringLiteral("![x](https://evil/x.png)"));
        check(!html.contains(QStringLiteral("<img")), "Markdown：远程图片不生成 img");
        check(!html.contains(QStringLiteral("<iframe")), "Markdown：不生成 iframe");
    }
    {
        const QString html = AgentMarkdown::toHtml(
            QStringLiteral("**粗体** 和 *斜体* 和 `code` 和 [链接](https://example.com)"));
        check(html.contains(QStringLiteral("<b>粗体</b>")), "Markdown：粗体");
        check(html.contains(QStringLiteral("<i>斜体</i>")), "Markdown：斜体");
        check(html.contains(QStringLiteral("<code>code</code>")), "Markdown：行内代码");
        check(html.contains(QStringLiteral("href=\"https://example.com\"")),
              "Markdown：http(s) 链接");
    }
    {
        // 数字两边都是 `*` 是乘法，不是斜体：`3*3 的平台` 不许被吃成斜体段、把数字改错。
        const QString plainMult = AgentMarkdown::toHtml(QStringLiteral("3*3 的平台和 5*5 的坑"));
        check(plainMult.contains(QStringLiteral("3*3 的平台和 5*5 的坑")) &&
                  !plainMult.contains(QStringLiteral("<i>")),
              "★ Markdown：数字两边的 * 原样保留（3*3 不是斜体）", plainMult);
        const QString bold = AgentMarkdown::toHtml(QStringLiteral("**3*3** 的平台"));
        check(bold.contains(QStringLiteral("<b>3*3</b>")) &&
                  !bold.contains(QStringLiteral("<i>")),
              "★ Markdown：加粗里的 3*3 走同一条规则（粗体照画、内层的 * 留着）", bold);
        const QString italic = AgentMarkdown::toHtml(QStringLiteral("*斜体* 与 3*3"));
        check(italic.contains(QStringLiteral("<i>斜体</i>")) &&
                  italic.contains(QStringLiteral("3*3")),
              "★ Markdown：真斜体照旧，旁边的乘法不受影响", italic);
    }
    {
        const QString html = AgentMarkdown::toHtml(QStringLiteral("[坏链接](javascript:alert(1))"));
        check(!html.contains(QStringLiteral("href=\"javascript")),
              "Markdown：非 http(s) 链接不生成 href");
    }
    {
        // 裸网址可点：句末标点、紧跟的中文、Markdown 记号都不算进去；路径里的中文与成对括号要留住。
        const auto href = [](const char *markdown) {
            const QString html = AgentMarkdown::toHtml(QString::fromUtf8(markdown));
            const qsizetype from = html.indexOf(QStringLiteral("href=\"")) + 6;
            return html.count(QStringLiteral("<a ")) == 1 ? html.mid(from, html.indexOf(QLatin1Char('"'), from) - from)
                                                          : html;
        };
        const QList<std::pair<const char *, const char *>> cases{
            {"见 https://a.example/x?y=1。", "https://a.example/x?y=1"},
            {"（https://a.example/p）", "https://a.example/p"},
            {"https://a.example/p.html的说明", "https://a.example/p.html"},
            {"see (https://a.example/p).", "https://a.example/p"},
            {"https://a.example/wiki/红石_(教程)，另见", "https://a.example/wiki/红石_(教程)"},
            {"**https://a.example/p**", "https://a.example/p"},
            {"mod_id 见 https://a.example/a_b", "https://a.example/a_b"},
            {"[红石](https://a.example/Foo_(bar)) 完", "https://a.example/Foo_(bar)"},
            {"[https://a.example/p](https://a.example/p)", "https://a.example/p"},
        };
        for (const auto &[markdown, url] : cases) {
            check(href(markdown) == QString::fromUtf8(url),
                  QStringLiteral("Markdown：网址可点：%1").arg(QString::fromUtf8(markdown)), href(markdown));
        }
        for (const char *markdown : {"file:///C:/Windows/x.exe", "javascript:alert(1)", "`https://a.example/p`",
                                     "https://", "[x](file:///C:/x.exe)"}) {
            const QString html = AgentMarkdown::toHtml(QString::fromUtf8(markdown));
            check(!html.contains(QStringLiteral("<a ")),
                  QStringLiteral("Markdown：不成链接：%1").arg(QString::fromUtf8(markdown)), html);
        }
    }
    {
        const QString html = AgentMarkdown::toHtml(QStringLiteral("```cpp\nint a = 1;\n```"));
        check(html.contains(QStringLiteral("<pre><code>")) &&
                  html.contains(QStringLiteral("int a = 1;")),
              "Markdown：围栏代码块");
        const QString unclosed = AgentMarkdown::toHtml(QStringLiteral("```\nhello"));
        check(unclosed.contains(QStringLiteral("</code></pre>")),
              "Markdown：未闭合围栏降级为普通代码块并收尾");
    }
    {
        const QString html = AgentMarkdown::toHtml(
            QStringLiteral("# 标题\n\n- 一\n- 二\n\n| A | B |\n|---|---|\n| 1 | 2 |\n\n> 引用"));
        check(html.contains(QStringLiteral("<h1>标题</h1>")), "Markdown：标题");
        check(html.contains(QStringLiteral("<ul>")) && html.contains(QStringLiteral("<li>一</li>")),
              "Markdown：无序列表");
        check(html.contains(QStringLiteral("<table")) && html.contains(QStringLiteral("<td>1</td>")),
              "Markdown：简单表格");
        check(html.contains(QStringLiteral("<blockquote>引用</blockquote>")), "Markdown：引用");
    }
    {
        const QString html = AgentMarkdown::toHtml(QStringLiteral("中文 **加粗** 😀"));
        check(html.contains(QStringLiteral("中文")) && html.contains(QStringLiteral("<b>加粗</b>")),
              "Markdown：CJK 正常");
    }
}
