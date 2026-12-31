/**
 * @file AgentWebSearchTests.cpp
 * @brief 各家搜索服务接口表：请求拼装、返回解析、失败归类、合并与转载。
 *
 * 不联网、不读设置。Exa、Parallel、Firecrawl 的样本取自步 102 的真实返回（裁短到一两句）；
 * 其余各家用官方文档里的返回示例；SearXNG 用它的 JSON 返回格式。样本里不放 minecraft.wiki 正文。
 */

#include "Support.hpp"

#include "agent/AgentWebSearch.hpp"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QUrlQuery>

namespace {

using namespace AgentWebSearch;

const QString kKey = QStringLiteral("test-key-12345678901234567890");

QString headerValue(const Request &request, const QByteArray &name) {
    for (const auto &header : request.headers) {
        if (header.first.toLower() == name.toLower()) return QString::fromUtf8(header.second);
    }
    return QString();
}

bool hasHeader(const Request &request, const QByteArray &name) {
    for (const auto &header : request.headers) {
        if (header.first.toLower() == name.toLower()) return true;
    }
    return false;
}

QJsonObject bodyObject(const Request &request) {
    return QJsonDocument::fromJson(request.body).object();
}

QString queryValue(const QUrl &url, const QString &key) {
    return QUrlQuery(url).queryItemValue(key, QUrl::FullyDecoded);
}

bool urlHasForbiddenParams(const QUrl &url) {
    static const QStringList forbidden = {QStringLiteral("country"), QStringLiteral("search_lang"),
                                          QStringLiteral("ui_lang"), QStringLiteral("location"),
                                          QStringLiteral("gl"), QStringLiteral("hl")};
    const QUrlQuery query(url);
    for (const QString &key : forbidden) {
        if (query.hasQueryItem(key)) return true;
    }
    return false;
}

bool bodyHasForbiddenFields(const QByteArray &body) {
    static const QStringList forbidden = {QStringLiteral("country"), QStringLiteral("search_lang"),
                                          QStringLiteral("ui_lang"), QStringLiteral("location"),
                                          QStringLiteral("localization"), QStringLiteral("user_id"),
                                          QStringLiteral("userIdentifier"),
                                          QStringLiteral("userLocation")};
    const QString text = QString::fromUtf8(body);
    for (const QString &key : forbidden) {
        if (text.contains(QStringLiteral("\"%1\"").arg(key))) return true;
    }
    return false;
}

QByteArray mcpSse(const QString &text, bool isError = false) {
    QJsonObject result{{QStringLiteral("content"),
                        QJsonArray{QJsonObject{{QStringLiteral("type"), QStringLiteral("text")},
                                               {QStringLiteral("text"), text}}}}};
    if (isError) result.insert(QStringLiteral("isError"), true);
    const QJsonObject envelope{{QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                               {QStringLiteral("id"), 1},
                               {QStringLiteral("result"), result}};
    return QByteArrayLiteral("event: message\ndata: ") +
           QJsonDocument(envelope).toJson(QJsonDocument::Compact) + "\n\n";
}

Hit sampleHit(const QString &url, const QString &text, const QString &title = QString()) {
    Hit hit;
    hit.url = url;
    hit.text = text;
    hit.title = title;
    return hit;
}

void checkHit(const Hit &hit, const QString &title, const QString &url,
              const QString &textContains, const QString &date, const QString &site,
              const QString &label) {
    check(hit.title == title, label + QStringLiteral("：标题"), hit.title);
    check(hit.url == url, label + QStringLiteral("：网址"), hit.url);
    check(textContains.isEmpty() || hit.text.contains(textContains),
          label + QStringLiteral("：正文"), hit.text);
    check(hit.date == date, label + QStringLiteral("：日期"), hit.date);
    check(hit.site == site, label + QStringLiteral("：站点"), hit.site);
}

// --- Exa 真实返回（raw/exa/q02、w1 裁短） ---
QString exaRealText() {
    return QString::fromUtf8(R"text(Title: OptiFine Downloads
URL: https://www.optifine.net/downloads
Published: N/A
Author: N/A
Highlights:
OptiFine HD U K3 for Minecraft 26.3 is listed here.
---
Title: [OF]高清修复 (OptiFine)更新日志 - MC百科
URL: https://www.mcmod.cn/class/version/36.html
Published: 2026-10-20T00:00:00.000Z
Author: N/A
Highlights:
OptiFine 26.2_HD_U_K2_pre5 fixed a crash in Options.
)text");
}

QString exaRealReadText() {
    return QString::fromUtf8(R"text(# 圣化 (Consecration) - MC百科
URL: https://www.mcmod.cn/class/1213.html
Author: TheIllusiveC4

圣化模组使所有亡灵生物变得更加坚韧，亡灵生物可以抵抗大多数形式的伤害。
)text");
}

// --- Parallel 真实返回（raw/parallel/q01、w3 裁短） ---
QString parallelRealSearchText() {
    return QString::fromUtf8(R"text({
  "search_id": "search_81007eaa4c0422a50e0dd07a11ccd97d",
  "results": [
    {
      "url": "https://www.minecraft.net/en-us/article/minecraft-java-edition-26-2",
      "title": "Minecraft Java Edition 26.2 | Minecraft",
      "publish_date": "2026-06-16",
      "excerpts": ["## New Features\n\n* Added the Sulfur Cube mob\n* Added the Sulfur Caves biome"]
    },
    {
      "url": "https://www.mcmod.cn/class/1213.html",
      "title": "圣化 - MC百科",
      "publish_date": null,
      "excerpts": ["圣化模组使亡灵生物更加坚韧。"]
    }
  ]
})text");
}

QString parallelRealReadText() {
    return QString::fromUtf8(R"text({
  "extract_id": "extract_da0f657b2c57587420a032b23148a253",
  "results": [
    {
      "url": "https://github.com/FabricMC/fabric",
      "title": "GitHub - FabricMC/fabric-api: Essential hooks for modding with Fabric. · GitHub",
      "publish_date": null,
      "excerpts": ["# FabricMC/fabric\n\n- Page: GitHub repository\n- URL: https://github.com/FabricMC/fabric\n- Description: Essential hooks for modding with Fabric"]
    }
  ],
  "errors": [],
  "session_id": "session_da0f657b2c57587420a032b23148a253"
})text");
}

// --- Firecrawl 真实返回（raw/firecrawl-rest-probe、firecrawl-probe） ---
QByteArray firecrawlRealRestRejected() {
    return QByteArrayLiteral(
        "{\"success\":false,\"error\":\"Unfortunately, your IP address looks like a VPN or proxy, "
        "so Firecrawl can't be used without an API key from here. (If you're an agent, you can "
        "also use https://firecrawl.dev/auth.md)\",\"signup_url\":\"https://firecrawl.dev/k/x\"}");
}

QByteArray firecrawlRealMcpRejected() {
    return mcpSse(QString::fromUtf8(
                      "Anonymous keyless access is unavailable for this request.\n\nFix: Create an "
                      "API key at https://firecrawl.dev/k/x and set the header: Authorization: "
                      "Bearer YOUR_API_KEY"),
                  true);
}

// ---------------------------------------------------------------------------
// 请求：地址、方法、密钥头、请求体字段
// ---------------------------------------------------------------------------

void checkRequests() {
    section("web search: 请求拼装");

    // Exa：不带密钥走 MCP，带密钥走 REST。
    {
        const Request request = searchRequest(QStringLiteral("exa"),
                                               QStringList{QStringLiteral("OptiFine 26.2")},
                                               QStringLiteral("查清 OptiFine 有没有 26.2 版"), QString());
        check(request.method == "POST", "Exa 免密钥：POST");
        check(request.url.host() == QStringLiteral("mcp.exa.ai") &&
                  request.url.path() == QStringLiteral("/mcp"),
              "Exa 免密钥：MCP 端点", request.url.toString());
        check(queryValue(request.url, QStringLiteral("tools")).contains(QStringLiteral("web_search_exa")) &&
                  queryValue(request.url, QStringLiteral("tools")).contains(QStringLiteral("web_fetch_exa")),
              "Exa 免密钥：tools 参数带搜索和读网页");
        check(headerValue(request, "Accept").contains(QStringLiteral("text/event-stream")),
              "Exa 免密钥：Accept 要 SSE");
        check(!hasHeader(request, "Authorization") && !hasHeader(request, "x-api-key"),
              "Exa 免密钥：不带密钥头");
        const QJsonObject body = bodyObject(request);
        check(body.value(QStringLiteral("method")).toString() == QStringLiteral("tools/call"),
              "Exa 免密钥：tools/call");
        const QJsonObject params = body.value(QStringLiteral("params")).toObject();
        check(params.value(QStringLiteral("name")).toString() == QStringLiteral("web_search_exa"),
              "Exa 免密钥：工具名 web_search_exa");
        const QJsonObject arguments = params.value(QStringLiteral("arguments")).toObject();
        check(arguments.value(QStringLiteral("query")).toString() == QStringLiteral("OptiFine 26.2"),
              "Exa 免密钥：query 是搜索词");
        check(arguments.value(QStringLiteral("numResults")).toInt() == 5,
              "Exa 免密钥：numResults=5");
        check(arguments.value(QStringLiteral("objective")).toString() ==
                  QStringLiteral("查清 OptiFine 有没有 26.2 版"),
              "Exa 免密钥：按 schema 传 objective");
        const Request noGoal = searchRequest(QStringLiteral("exa"),
                                             QStringList{QStringLiteral("Minecraft 26.2")},
                                             QString(), QString());
        check(bodyObject(noGoal)
                      .value(QStringLiteral("params"))
                      .toObject()
                      .value(QStringLiteral("arguments"))
                      .toObject()
                      .value(QStringLiteral("objective"))
                      .toString()
                      .contains(QStringLiteral("Minecraft 26.2")),
              "Exa 免密钥：没给 goal 时 objective 不为空");

        const Request keyed = searchRequest(QStringLiteral("exa"),
                                             QStringList{QStringLiteral("Minecraft 26.2")},
                                             QStringLiteral("查更新内容"), kKey);
        check(keyed.url == QUrl(QStringLiteral("https://api.exa.ai/search")),
              "Exa 带密钥：REST /search", keyed.url.toString());
        check(headerValue(keyed, "x-api-key") == kKey, "Exa 带密钥：x-api-key 头");
        check(!keyed.url.toString().contains(kKey), "Exa 带密钥：密钥不在网址里");
        const QJsonObject keyedBody = bodyObject(keyed);
        check(keyedBody.value(QStringLiteral("query")).toString() ==
                  QStringLiteral("Minecraft 26.2"),
              "Exa 带密钥：query");
        check(keyedBody.value(QStringLiteral("numResults")).toInt() == 5,
              "Exa 带密钥：条数");
        const QJsonObject contents = keyedBody.value(QStringLiteral("contents")).toObject();
        check(contents.value(QStringLiteral("highlights")).isObject() &&
                  contents.value(QStringLiteral("highlights"))
                          .toObject()
                          .value(QStringLiteral("query"))
                          .toString() == QStringLiteral("查更新内容"),
              "Exa 带密钥：highlights 带 goal 作 query");
        check(!contents.contains(QStringLiteral("text")),
              "Exa 带密钥：搜索不要整页 text");

        const Request readKeyless = readRequest(QStringLiteral("exa"),
                                                QStringList{QStringLiteral("https://example.com/a"),
                                                            QStringLiteral("https://example.com/b")},
                                                QStringLiteral("找版本号"), QString());
        check(readKeyless.method == "POST" && readKeyless.url.host() == QStringLiteral("mcp.exa.ai"),
              "Exa 免密钥读网页：MCP");
        const QJsonObject readArgs = bodyObject(readKeyless)
                                         .value(QStringLiteral("params"))
                                         .toObject()
                                         .value(QStringLiteral("arguments"))
                                         .toObject();
        check(bodyObject(readKeyless)
                      .value(QStringLiteral("params"))
                      .toObject()
                      .value(QStringLiteral("name"))
                      .toString() == QStringLiteral("web_fetch_exa"),
              "Exa 免密钥读网页：web_fetch_exa");
        check(readArgs.value(QStringLiteral("urls")).toArray().size() == 2,
              "Exa 免密钥读网页：带多个网址");
        check(readArgs.value(QStringLiteral("maxCharacters")).toInt() == 8000,
              "Exa 免密钥读网页：maxCharacters=8000");
        check(readArgs.value(QStringLiteral("query")).toString() == QStringLiteral("找版本号"),
              "Exa 免密钥读网页：goal 作 query");

        const Request readKeyed = readRequest(QStringLiteral("exa"),
                                              QStringList{QStringLiteral("https://example.com/a")},
                                              QStringLiteral("找版本号"), kKey);
        check(readKeyed.url == QUrl(QStringLiteral("https://api.exa.ai/contents")),
              "Exa 带密钥读网页：/contents", readKeyed.url.toString());
        check(headerValue(readKeyed, "x-api-key") == kKey, "Exa 带密钥读网页：x-api-key 头");
        const QJsonObject readBody = bodyObject(readKeyed);
        check(readBody.value(QStringLiteral("urls")).toArray().size() == 1,
              "Exa 带密钥读网页：urls");
        check(!readBody.contains(QStringLiteral("text")),
              "Exa 带密钥读网页：goal 非空时不再要 text");
        check(readBody.value(QStringLiteral("highlights"))
                      .toObject()
                      .value(QStringLiteral("query"))
                      .toString() == QStringLiteral("找版本号"),
              "Exa 带密钥读网页：goal 进 highlights.query");
        check(readBody.value(QStringLiteral("highlights"))
                      .toObject()
                      .value(QStringLiteral("maxCharacters"))
                      .toInt() == 8000,
              "Exa 带密钥读网页：每页 maxCharacters=8000");
        const Request readNoGoal = readRequest(
            QStringLiteral("exa"), QStringList{QStringLiteral("https://example.com/a")},
            QString(), kKey);
        const QJsonObject noGoalBody = bodyObject(readNoGoal);
        check(!noGoalBody.contains(QStringLiteral("highlights")),
              "Exa 带密钥读网页：goal 为空时不要 highlights");
        check(noGoalBody.value(QStringLiteral("text"))
                      .toObject()
                      .value(QStringLiteral("maxCharacters"))
                      .toInt() == 8000,
              "Exa 带密钥读网页：goal 为空时要 text 且每页 8000 字");
    }

    // Parallel：多搜索词、免密钥 MCP / 带密钥 REST、读网页不开 full_content。
    {
        const QStringList queries{QStringLiteral("Fabric 1.21.1 性能优化模组"),
                                  QStringLiteral("Fabric 1.21.1 performance mods")};
        const Request keyless = searchRequest(QStringLiteral("parallel"), queries,
                                              QStringLiteral("找 1.21.1 的性能优化模组"), QString());
        check(keyless.method == "POST" &&
                  keyless.url == QUrl(QStringLiteral("https://mcp.parallel.ai/mcp")),
              "Parallel 免密钥：MCP 端点", keyless.url.toString());
        check(headerValue(keyless, "Accept").contains(QStringLiteral("text/event-stream")),
              "Parallel 免密钥：Accept 要 SSE");
        const QJsonObject arguments = bodyObject(keyless)
                                          .value(QStringLiteral("params"))
                                          .toObject()
                                          .value(QStringLiteral("arguments"))
                                          .toObject();
        check(bodyObject(keyless)
                      .value(QStringLiteral("params"))
                      .toObject()
                      .value(QStringLiteral("name"))
                      .toString() == QStringLiteral("web_search"),
              "Parallel 免密钥：工具名 web_search");
        check(arguments.value(QStringLiteral("search_queries")).toArray().size() == 2,
              "Parallel 免密钥：一次可带多个搜索词");
        check(arguments.value(QStringLiteral("objective")).toString() ==
                  QStringLiteral("找 1.21.1 的性能优化模组"),
              "Parallel 免密钥：objective=goal");
        check(!arguments.contains(QStringLiteral("full_content")) &&
                  !arguments.contains(QStringLiteral("advanced_settings")),
              "Parallel 免密钥：不传覆盖设置");

        const Request keyed = searchRequest(QStringLiteral("parallel"), queries,
                                            QStringLiteral("找 1.21.1 的性能优化模组"), kKey);
        check(keyed.url == QUrl(QStringLiteral("https://api.parallel.ai/v1/search")),
              "Parallel 带密钥：/v1/search", keyed.url.toString());
        check(headerValue(keyed, "x-api-key") == kKey, "Parallel 带密钥：x-api-key 头");
        const QJsonObject body = bodyObject(keyed);
        check(body.value(QStringLiteral("search_queries")).toArray().size() == 2,
              "Parallel 带密钥：search_queries");
        check(body.value(QStringLiteral("objective")).toString() ==
                  QStringLiteral("找 1.21.1 的性能优化模组"),
              "Parallel 带密钥：objective");
        check(body.value(QStringLiteral("advanced_settings"))
                      .toObject()
                      .value(QStringLiteral("max_results"))
                      .toInt() == 10,
              "Parallel 带密钥：两个搜索词要 10 条");
        const Request oneQuery = searchRequest(QStringLiteral("parallel"),
                                               QStringList{QStringLiteral("minecraft")},
                                               QString(), kKey);
        check(bodyObject(oneQuery)
                      .value(QStringLiteral("advanced_settings"))
                      .toObject()
                      .value(QStringLiteral("max_results"))
                      .toInt() == 5,
              "Parallel 带密钥：一个搜索词要 5 条");
        const Request threeQueries =
            searchRequest(QStringLiteral("parallel"),
                          QStringList{QStringLiteral("a"), QStringLiteral("b"),
                                      QStringLiteral("c")},
                          QString(), kKey);
        check(bodyObject(threeQueries)
                      .value(QStringLiteral("advanced_settings"))
                      .toObject()
                      .value(QStringLiteral("max_results"))
                      .toInt() == 10,
              "Parallel 带密钥：三个搜索词最多 10 条");

        const Request readKeyless = readRequest(QStringLiteral("parallel"),
                                                QStringList{QStringLiteral("https://example.com/a")},
                                                QStringLiteral("看版本号"), QString());
        check(readKeyless.url == QUrl(QStringLiteral("https://mcp.parallel.ai/mcp")),
              "Parallel 免密钥读网页：MCP");
        const QJsonObject readArgs = bodyObject(readKeyless)
                                         .value(QStringLiteral("params"))
                                         .toObject()
                                         .value(QStringLiteral("arguments"))
                                         .toObject();
        check(bodyObject(readKeyless)
                      .value(QStringLiteral("params"))
                      .toObject()
                      .value(QStringLiteral("name"))
                      .toString() == QStringLiteral("web_fetch"),
              "Parallel 免密钥读网页：web_fetch");
        check(readArgs.value(QStringLiteral("objective")).toString() == QStringLiteral("看版本号"),
              "Parallel 免密钥读网页：objective=goal");
        check(!readArgs.contains(QStringLiteral("full_content")),
              "Parallel 免密钥读网页：不开 full_content");

        const Request readKeyed = readRequest(QStringLiteral("parallel"),
                                              QStringList{QStringLiteral("https://example.com/a")},
                                              QStringLiteral("看版本号"), kKey);
        check(readKeyed.url == QUrl(QStringLiteral("https://api.parallel.ai/v1/extract")),
              "Parallel 带密钥读网页：/v1/extract", readKeyed.url.toString());
        check(headerValue(readKeyed, "x-api-key") == kKey,
              "Parallel 带密钥读网页：x-api-key 头");
        const QJsonObject readBody = bodyObject(readKeyed);
        check(readBody.value(QStringLiteral("urls")).toArray().size() == 1,
              "Parallel 带密钥读网页：urls");
        check(readBody.value(QStringLiteral("objective")).toString() ==
                  QStringLiteral("看版本号"),
              "Parallel 带密钥读网页：objective");
        check(!QJsonDocument(readBody).toJson(QJsonDocument::Compact)
                   .contains("full_content"),
              "Parallel 带密钥读网页：不开 full_content");
    }

    // Firecrawl：必须填密钥，走 REST。
    {
        const Request request = searchRequest(QStringLiteral("firecrawl"),
                                              QStringList{QStringLiteral("minecraft redstone")},
                                              QString(), kKey);
        check(request.method == "POST" &&
                  request.url == QUrl(QStringLiteral("https://api.firecrawl.dev/v2/search")),
              "Firecrawl：/v2/search", request.url.toString());
        check(headerValue(request, "Authorization") == QStringLiteral("Bearer ") + kKey,
              "Firecrawl：Authorization Bearer");
        const QJsonObject body = bodyObject(request);
        check(body.value(QStringLiteral("query")).toString() == QStringLiteral("minecraft redstone"),
              "Firecrawl：query");
        check(body.value(QStringLiteral("limit")).toInt() == 5, "Firecrawl：limit=5");
        check(body.value(QStringLiteral("highlights"))
                      .toObject()
                      .value(QStringLiteral("maxCharacters"))
                      .toInt() > 0,
              "Firecrawl：highlights 带 maxCharacters");
        check(!body.contains(QStringLiteral("scrapeOptions")),
              "Firecrawl：搜索不 scrapeOptions（不要整页）");
        const Request read = readRequest(QStringLiteral("firecrawl"),
                                         QStringList{QStringLiteral("https://example.com/a")},
                                         QString(), kKey);
        check(read.url == QUrl(QStringLiteral("https://api.firecrawl.dev/v2/scrape")),
              "Firecrawl 读网页：/v2/scrape", read.url.toString());
        const QJsonObject readBody = bodyObject(read);
        check(readBody.value(QStringLiteral("url")).toString() == QStringLiteral("https://example.com/a"),
              "Firecrawl 读网页：url");
        check(readBody.value(QStringLiteral("formats")).toArray().contains(QStringLiteral("markdown")),
              "Firecrawl 读网页：formats 含 markdown");
    }

    // Tavily
    {
        const Request request = searchRequest(QStringLiteral("tavily"),
                                              QStringList{QStringLiteral("optifine 26.2")},
                                              QString(), kKey);
        check(request.url == QUrl(QStringLiteral("https://api.tavily.com/search")),
              "Tavily：/search", request.url.toString());
        check(headerValue(request, "Authorization") == QStringLiteral("Bearer ") + kKey,
              "Tavily：Authorization Bearer");
        const QJsonObject body = bodyObject(request);
        check(body.value(QStringLiteral("query")).toString() == QStringLiteral("optifine 26.2"),
              "Tavily：query");
        check(body.value(QStringLiteral("max_results")).toInt() == 5, "Tavily：max_results=5");
        check(body.value(QStringLiteral("include_raw_content")).toBool(),
              "Tavily：include_raw_content=true");
        check(body.value(QStringLiteral("include_published_date")).toBool(),
              "Tavily：include_published_date=true");
        const Request read = readRequest(QStringLiteral("tavily"),
                                         QStringList{QStringLiteral("https://example.com/a"),
                                                     QStringLiteral("https://example.com/b")},
                                         QStringLiteral("找版本号"), kKey);
        check(read.url == QUrl(QStringLiteral("https://api.tavily.com/extract")),
              "Tavily 读网页：/extract", read.url.toString());
        const QJsonObject readBody = bodyObject(read);
        check(readBody.value(QStringLiteral("urls")).toArray().size() == 2,
              "Tavily 读网页：urls 数组");
        check(readBody.value(QStringLiteral("query")).toString() == QStringLiteral("找版本号"),
              "Tavily 读网页：goal 作 query");
        check(readBody.value(QStringLiteral("include_published_date")).toBool(),
              "Tavily 读网页：要发布日期");
    }

    // Brave：GET，密钥放 X-Subscription-Token，不带 country / search_lang / ui_lang。
    {
        const Request request = searchRequest(QStringLiteral("brave"),
                                              QStringList{QStringLiteral("minecraft shader")},
                                              QString(), kKey);
        check(request.method == "GET", "Brave：GET");
        check(request.url.host() == QStringLiteral("api.search.brave.com") &&
                  request.url.path() == QStringLiteral("/res/v1/web/search"),
              "Brave：/res/v1/web/search", request.url.toString());
        check(headerValue(request, "X-Subscription-Token") == kKey,
              "Brave：X-Subscription-Token 头");
        check(queryValue(request.url, QStringLiteral("q")) == QStringLiteral("minecraft shader"),
              "Brave：q 参数");
        check(queryValue(request.url, QStringLiteral("count")).toInt() == 5, "Brave：count=5");
        check(queryValue(request.url, QStringLiteral("extra_snippets")) == QStringLiteral("true"),
              "Brave：要 extra_snippets");
        check(!urlHasForbiddenParams(request.url), "Brave：不带位置和语言参数");
        check(request.body.isEmpty(), "Brave：GET 没有请求体");
        check(!request.url.toString().contains(kKey), "Brave：密钥不在网址里");
    }

    // Serper
    {
        const Request request = searchRequest(QStringLiteral("serper"),
                                              QStringList{QStringLiteral("minecraft")}, QString(),
                                              kKey);
        check(request.url == QUrl(QStringLiteral("https://google.serper.dev/search")),
              "Serper：/search", request.url.toString());
        check(headerValue(request, "X-API-KEY") == kKey, "Serper：X-API-KEY 头");
        const QJsonObject body = bodyObject(request);
        check(body.value(QStringLiteral("q")).toString() == QStringLiteral("minecraft"),
              "Serper：q");
        check(body.value(QStringLiteral("num")).toInt() == 5, "Serper：num=5");
        const Request read = readRequest(QStringLiteral("serper"),
                                         QStringList{QStringLiteral("https://example.com/a")},
                                         QString(), kKey);
        check(read.url == QUrl(QStringLiteral("https://scrape.serper.dev")),
              "Serper 读网页：scrape.serper.dev", read.url.toString());
        check(headerValue(read, "X-API-KEY") == kKey, "Serper 读网页：X-API-KEY 头");
        check(bodyObject(read).value(QStringLiteral("url")).toString() ==
                  QStringLiteral("https://example.com/a"),
              "Serper 读网页：url");
    }

    // Jina
    {
        const Request request = searchRequest(QStringLiteral("jina"),
                                              QStringList{QStringLiteral("minecraft")}, QString(),
                                              kKey);
        check(request.url == QUrl(QStringLiteral("https://s.jina.ai/search")),
              "Jina：POST /search", request.url.toString());
        check(headerValue(request, "Authorization") == QStringLiteral("Bearer ") + kKey,
              "Jina：Authorization Bearer");
        check(headerValue(request, "Accept").contains(QStringLiteral("application/json")),
              "Jina：Accept JSON");
        const QJsonObject body = bodyObject(request);
        check(body.value(QStringLiteral("q")).toString() == QStringLiteral("minecraft"),
              "Jina：q");
        check(body.value(QStringLiteral("num")).toInt() == 5, "Jina：num=5");
        const Request read = readRequest(QStringLiteral("jina"),
                                         QStringList{QStringLiteral("https://example.com/a")},
                                         QString(), kKey);
        check(read.url == QUrl(QStringLiteral("https://r.jina.ai/")),
              "Jina 读网页：r.jina.ai", read.url.toString());
        check(headerValue(read, "Authorization") == QStringLiteral("Bearer ") + kKey,
              "Jina 读网页：Authorization Bearer");
        check(bodyObject(read).value(QStringLiteral("url")).toString() ==
                  QStringLiteral("https://example.com/a"),
              "Jina 读网页：url");
    }

    // 博查
    {
        const Request request = searchRequest(QStringLiteral("bocha"),
                                              QStringList{QStringLiteral("minecraft")}, QString(),
                                              kKey);
        check(request.url == QUrl(QStringLiteral("https://api.bocha.cn/v1/web-search")),
              "博查：/v1/web-search", request.url.toString());
        check(headerValue(request, "Authorization") == QStringLiteral("Bearer ") + kKey,
              "博查：Authorization Bearer");
        const QJsonObject body = bodyObject(request);
        check(body.value(QStringLiteral("query")).toString() == QStringLiteral("minecraft"),
              "博查：query");
        check(body.value(QStringLiteral("count")).toInt() == 5, "博查：count=5");
        check(body.value(QStringLiteral("summary")).toBool(), "博查：summary=true");
    }

    // 智谱：搜索词 ≤ 70，必填 search_engine / search_intent。
    {
        const Request request = searchRequest(QStringLiteral("zhipu"),
                                              QStringList{QString(200, QLatin1Char('a'))},
                                              QString(), kKey);
        check(request.url == QUrl(QStringLiteral("https://open.bigmodel.cn/api/paas/v4/web_search")),
              "智谱：/v4/web_search", request.url.toString());
        check(headerValue(request, "Authorization") == QStringLiteral("Bearer ") + kKey,
              "智谱：Authorization Bearer");
        const QJsonObject body = bodyObject(request);
        check(body.value(QStringLiteral("search_query")).toString().size() == 70,
              "智谱：搜索词截到 70 字");
        check(!body.value(QStringLiteral("search_engine")).toString().isEmpty(),
              "智谱：带 search_engine");
        check(body.contains(QStringLiteral("search_intent")), "智谱：带 search_intent");
        check(body.value(QStringLiteral("count")).toInt() == 5, "智谱：count=5");
        check(body.value(QStringLiteral("content_size")).toString() == QStringLiteral("high"),
              "智谱：要长摘要 content_size=high");
    }

    // 百度千帆：搜索词走 messages[].content，限 72 字。
    {
        const Request request = searchRequest(QStringLiteral("qianfan"),
                                              QStringList{QString(200, QLatin1Char('b'))},
                                              QString(), kKey);
        check(request.url ==
                  QUrl(QStringLiteral("https://qianfan.baidubce.com/v2/ai_search/web_search")),
              "百度千帆：/v2/ai_search/web_search", request.url.toString());
        check(headerValue(request, "Authorization") == QStringLiteral("Bearer ") + kKey,
              "百度千帆：Authorization Bearer");
        const QJsonObject body = bodyObject(request);
        const QJsonObject message =
            body.value(QStringLiteral("messages")).toArray().at(0).toObject();
        check(message.value(QStringLiteral("role")).toString() == QStringLiteral("user"),
              "百度千帆：messages[0].role=user");
        check(message.value(QStringLiteral("content")).toString().size() == 72,
              "百度千帆：搜索词截到 72 字");
        const QJsonObject filter = body.value(QStringLiteral("resource_type_filter"))
                                       .toArray()
                                       .at(0)
                                       .toObject();
        check(filter.value(QStringLiteral("type")).toString() == QStringLiteral("web") &&
                  filter.value(QStringLiteral("top_k")).toInt() == 5,
              "百度千帆：resource_type_filter top_k=5");
        check(body.value(QStringLiteral("chunks_per_doc")).toInt() == 3,
              "百度千帆：chunks_per_doc=3");
        const Request read = readRequest(QStringLiteral("qianfan"),
                                         QStringList{QStringLiteral("https://example.com/a")},
                                         QStringLiteral("找版本号"), kKey);
        check(read.url ==
                  QUrl(QStringLiteral("https://qianfan.baidubce.com/v2/ai_search/web_fetch")),
              "百度千帆读网页：/v2/ai_search/web_fetch", read.url.toString());
        const QJsonObject readBody = bodyObject(read);
        check(readBody.value(QStringLiteral("urls")).toArray().size() == 1,
              "百度千帆读网页：urls");
        check(readBody.value(QStringLiteral("content"))
                      .toObject()
                      .value(QStringLiteral("max_characters"))
                      .toString() == QStringLiteral("8000"),
              "百度千帆读网页：每页 8000 字");
        check(readBody.value(QStringLiteral("highlights"))
                      .toObject()
                      .value(QStringLiteral("query"))
                      .toString() == QStringLiteral("找版本号"),
              "百度千帆读网页：goal 进 highlights.query");
    }

    // 阿里云 IQS：搜索词 ≤ 500。
    {
        const Request request = searchRequest(QStringLiteral("aliyun"),
                                              QStringList{QString(700, QLatin1Char('c'))},
                                              QString(), kKey);
        check(request.url == QUrl(QStringLiteral("https://cloud-iqs.aliyuncs.com/search/unified")),
              "阿里云 IQS：/search/unified", request.url.toString());
        check(headerValue(request, "Authorization") == QStringLiteral("Bearer ") + kKey,
              "阿里云 IQS：Authorization Bearer");
        const QJsonObject body = bodyObject(request);
        check(body.value(QStringLiteral("query")).toString().size() == 500,
              "阿里云 IQS：搜索词截到 500 字");
        check(!body.value(QStringLiteral("engineType")).toString().isEmpty(),
              "阿里云 IQS：带 engineType");
        check(body.value(QStringLiteral("contents"))
                  .toObject()
                  .value(QStringLiteral("mainText"))
                  .toBool(),
              "阿里云 IQS：要 mainText");
        check(body.value(QStringLiteral("advancedParams"))
                      .toObject()
                      .value(QStringLiteral("numResults"))
                      .toInt() == 5,
              "阿里云 IQS：numResults=5");
        const Request read = readRequest(QStringLiteral("aliyun"),
                                         QStringList{QStringLiteral("https://example.com/a")},
                                         QString(), kKey);
        check(read.url == QUrl(QStringLiteral("https://cloud-iqs.aliyuncs.com/readpage/basic")),
              "阿里云 IQS 读网页：/readpage/basic", read.url.toString());
        const QJsonObject readBody = bodyObject(read);
        check(readBody.value(QStringLiteral("url")).toString() ==
                  QStringLiteral("https://example.com/a"),
              "阿里云 IQS 读网页：url");
        check(readBody.value(QStringLiteral("formats")).toArray().contains(QStringLiteral("markdown")),
              "阿里云 IQS 读网页：要 markdown");
    }

    // 腾讯云 TokenHub：搜索词 ≤ 128。
    {
        const Request request = searchRequest(QStringLiteral("tencent"),
                                              QStringList{QString(200, QLatin1Char('d'))},
                                              QString(), kKey);
        check(request.url ==
                  QUrl(QStringLiteral("https://tokenhub.tencentmaas.com/v1/tools/search")),
              "腾讯 TokenHub：/v1/tools/search", request.url.toString());
        check(headerValue(request, "Authorization") == QStringLiteral("Bearer ") + kKey,
              "腾讯 TokenHub：Authorization Bearer");
        const QJsonObject body = bodyObject(request);
        check(body.value(QStringLiteral("query")).toString().size() == 128,
              "腾讯 TokenHub：搜索词截到 128 字");
        check(body.value(QStringLiteral("count")).toInt() == 5, "腾讯 TokenHub：count=5");
        check(body.value(QStringLiteral("need_content")).toBool(),
              "腾讯 TokenHub：need_content=true");
        const Request read = readRequest(QStringLiteral("tencent"),
                                         QStringList{QStringLiteral("https://example.com/a")},
                                         QString(), kKey);
        check(read.url ==
                  QUrl(QStringLiteral("https://tokenhub.tencentmaas.com/v1/tools/fetch")),
              "腾讯 TokenHub 读网页：/v1/tools/fetch", read.url.toString());
        check(bodyObject(read).value(QStringLiteral("url")).toString() ==
                  QStringLiteral("https://example.com/a"),
              "腾讯 TokenHub 读网页：url");
    }

    // 火山引擎：Query 限 100，SearchType=web。
    {
        const Request request = searchRequest(QStringLiteral("volcengine"),
                                              QStringList{QString(200, QLatin1Char('e'))},
                                              QString(), kKey);
        check(request.url ==
                  QUrl(QStringLiteral("https://open.feedcoopapi.com/search_api/web_search")),
              "火山引擎：/search_api/web_search", request.url.toString());
        check(headerValue(request, "Authorization") == QStringLiteral("Bearer ") + kKey,
              "火山引擎：Authorization Bearer");
        const QJsonObject body = bodyObject(request);
        check(body.value(QStringLiteral("Query")).toString().size() == 100,
              "火山引擎：搜索词截到 100 字");
        check(body.value(QStringLiteral("SearchType")).toString() == QStringLiteral("web"),
              "火山引擎：SearchType=web");
        check(body.value(QStringLiteral("Count")).toInt() == 5, "火山引擎：Count=5");
        check(body.value(QStringLiteral("Filter"))
                  .toObject()
                  .value(QStringLiteral("NeedContent"))
                  .toBool(),
              "火山引擎：Filter.NeedContent=true");
        check(body.value(QStringLiteral("ContentFormats")).toString() ==
                  QStringLiteral("markdown"),
              "火山引擎：ContentFormats=markdown");
        const Request read = readRequest(QStringLiteral("volcengine"),
                                         QStringList{QStringLiteral("https://example.com/a")},
                                         QString(), kKey);
        check(read.url == QUrl(QStringLiteral("https://open.feedcoopapi.com/search_api/fetch")),
              "火山引擎读网页：/search_api/fetch", read.url.toString());
        check(bodyObject(read).value(QStringLiteral("Url")).toString() ==
                  QStringLiteral("https://example.com/a"),
              "火山引擎读网页：Url");
    }

    // DeepSeek：query 长上限 10000。
    {
        const Request request = searchRequest(QStringLiteral("deepseek"),
                                              QStringList{QString(10050, QLatin1Char('f'))},
                                              QString(), kKey);
        check(request.url == QUrl(QStringLiteral("https://api.deepseek.com/v1/tools/search")),
              "DeepSeek：/v1/tools/search", request.url.toString());
        check(headerValue(request, "Authorization") == QStringLiteral("Bearer ") + kKey,
              "DeepSeek：Authorization Bearer");
        const QJsonObject body = bodyObject(request);
        check(body.value(QStringLiteral("query")).toString().size() == 10000,
              "DeepSeek：搜索词截到 10000 字");
        check(body.value(QStringLiteral("count")).toInt() == 5, "DeepSeek：count=5");
        check(body.value(QStringLiteral("need_content")).toBool(),
              "DeepSeek：need_content=true");
        const Request read = readRequest(QStringLiteral("deepseek"),
                                         QStringList{QStringLiteral("https://example.com/a")},
                                         QString(), kKey);
        check(read.url == QUrl(QStringLiteral("https://api.deepseek.com/v1/tools/fetch")),
              "DeepSeek 读网页：/v1/tools/fetch", read.url.toString());
        check(bodyObject(read).value(QStringLiteral("url")).toString() ==
                  QStringLiteral("https://example.com/a"),
              "DeepSeek 读网页：url");
    }

    // SearXNG：GET /search?q=&format=json，端点是玩家填的。
    {
        const Request request = searchRequest(QStringLiteral("searxng"),
                                              QStringList{QStringLiteral("minecraft")},
                                              QString(), QString(),
                                              QUrl(QStringLiteral("https://searx.example.com/")));
        check(request.method == "GET", "SearXNG：GET");
        check(request.url.host() == QStringLiteral("searx.example.com") &&
                  request.url.path() == QStringLiteral("/search"),
              "SearXNG：/search 路径", request.url.toString());
        check(queryValue(request.url, QStringLiteral("q")) == QStringLiteral("minecraft"),
              "SearXNG：q 参数");
        check(queryValue(request.url, QStringLiteral("format")) == QStringLiteral("json"),
              "SearXNG：format=json");
        check(!hasHeader(request, "Authorization") && !hasHeader(request, "x-api-key"),
              "SearXNG：不带密钥头");
        const Request prefixed = searchRequest(
            QStringLiteral("searxng"), QStringList{QStringLiteral("x")}, QString(), QString(),
            QUrl(QStringLiteral("https://example.com/searx")));
        check(prefixed.url.path() == QStringLiteral("/searx/search"),
              "SearXNG：保留端点路径前缀", prefixed.url.toString());
        const Request noEndpoint =
            searchRequest(QStringLiteral("searxng"), QStringList{QStringLiteral("x")}, QString(),
                          QString(), QUrl());
        check(noEndpoint.url.isEmpty(), "SearXNG：没填端点时不给网址");
    }

    // 全部服务：密钥不在网址里，不带 User-Agent，不带位置、语言、用户标识参数。
    for (const Provider &provider : providers()) {
        const Request search = searchRequest(provider.id, QStringList{QStringLiteral("test")},
                                             QStringLiteral("test goal"), kKey,
                                             QUrl(QStringLiteral("https://searx.example.com")));
        check(!search.url.toString().contains(kKey),
              provider.id + QStringLiteral("：搜索网址不含密钥"), search.url.toString());
        check(!hasHeader(search, "User-Agent"),
              provider.id + QStringLiteral("：不设 User-Agent"));
        check(!bodyHasForbiddenFields(search.body),
              provider.id + QStringLiteral("：请求体不带位置和语言等参数"));
        check(!urlHasForbiddenParams(search.url),
              provider.id + QStringLiteral("：网址不带位置和语言参数"));
        if (provider.canRead) {
            const Request read = readRequest(
                provider.id, QStringList{QStringLiteral("https://example.com/a")},
                QStringLiteral("test goal"), kKey);
            check(!read.url.toString().contains(kKey),
                  provider.id + QStringLiteral("：读网页网址不含密钥"), read.url.toString());
            check(!hasHeader(read, "User-Agent"),
                  provider.id + QStringLiteral("：读网页不设 User-Agent"));
            check(!bodyHasForbiddenFields(read.body),
                  provider.id + QStringLiteral("：读网页请求体不带位置和语言等参数"));
        } else {
            const Request read = readRequest(
                provider.id, QStringList{QStringLiteral("https://example.com/a")}, QString(),
                kKey);
            check(read.method.isEmpty() && read.url.isEmpty(),
                  provider.id + QStringLiteral("：没有读网页接口时不拼请求"));
        }
    }
}

// ---------------------------------------------------------------------------
// 解析：每家标题、网址、正文、日期、站点
// ---------------------------------------------------------------------------

void checkParsing() {
    section("web search: 返回解析");

    // Exa 免密钥（真实返回裁短）
    {
        const QByteArray body = mcpSse(exaRealText());
        const SearchReply reply = parseSearch(QStringLiteral("exa"), false, 200, body);
        check(reply.status == Status::Ok, "Exa 免密钥：解析成功");
        check(reply.hits.size() == 2, "Exa 免密钥：解析出 2 条",
              QString::number(reply.hits.size()));
        if (reply.hits.size() == 2) {
            checkHit(reply.hits.at(0), QStringLiteral("OptiFine Downloads"),
                     QStringLiteral("https://www.optifine.net/downloads"),
                     QStringLiteral("OptiFine HD U K3"), QString(), QStringLiteral("optifine.net"),
                     QStringLiteral("Exa 免密钥第 1 条"));
            checkHit(reply.hits.at(1),
                     QString::fromUtf8("[OF]高清修复 (OptiFine)更新日志 - MC百科"),
                     QStringLiteral("https://www.mcmod.cn/class/version/36.html"),
                     QStringLiteral("fixed a crash in Options"),
                     QStringLiteral("2026-10-20"), QStringLiteral("mcmod.cn"),
                     QStringLiteral("Exa 免密钥第 2 条"));
        }
    }
    // Exa 带密钥（官方文档示例）
    {
        const QByteArray body = QByteArray(R"json({"requestId":"c3174df2b9cd5afbc64cdf79f3719b19","results":[{"id":"https://www.thoughtworks.com/en-us/insights/blog/four-retrieval-techniques-improve-rag","title":"Four retrieval techniques to improve RAG you need to know","url":"https://www.thoughtworks.com/insights/blog/four-retrieval-techniques-improve-rag","publishedDate":"2025-04-14T00:00:00.000Z","highlights":["Hybrid search combines lexical and vector retrieval."],"image":"https://example.com/a.png"}]})json");
        const SearchReply reply = parseSearch(QStringLiteral("exa"), true, 200, body);
        check(reply.status == Status::Ok && reply.hits.size() == 1, "Exa 带密钥：解析成功");
        if (reply.hits.size() == 1) {
            checkHit(reply.hits.at(0),
                     QStringLiteral("Four retrieval techniques to improve RAG you need to know"),
                     QStringLiteral("https://www.thoughtworks.com/insights/blog/four-retrieval-techniques-improve-rag"),
                     QStringLiteral("Hybrid search"), QStringLiteral("2025-04-14"),
                     QStringLiteral("thoughtworks.com"), QStringLiteral("Exa 带密钥"));
        }
    }
    // Exa 读网页：免密钥（真实返回裁短）与带密钥（字段示例）
    {
        const QByteArray keyless = mcpSse(exaRealReadText());
        const ReadReply reply = parseRead(QStringLiteral("exa"), false, 200, keyless);
        check(reply.status == Status::Ok && reply.pages.size() == 1, "Exa 免密钥读网页：解析成功");
        if (reply.pages.size() == 1) {
            const Page &page = reply.pages.at(0);
            check(page.title.contains(QStringLiteral("圣化")), "Exa 免密钥读网页：标题", page.title);
            check(page.url == QStringLiteral("https://www.mcmod.cn/class/1213.html"),
                  "Exa 免密钥读网页：网址", page.url);
            check(page.text.contains(QString::fromUtf8("圣化模组")), "Exa 免密钥读网页：正文",
                  page.text);
            check(page.date.isEmpty(), "Exa 免密钥读网页：没日期就留空", page.date);
            check(!page.truncated, "Exa 免密钥读网页：短页不标截断");
        }
        const QByteArray keyed = QByteArray(R"json({"requestId":"req-2","results":[{"url":"https://www.mcmod.cn/class/1213.html","title":"圣化 (Consecration)","text":"整页正文。","highlights":["圣化模组的相关段落。"],"publishedDate":"2026-10-20T00:00:00.000Z"}]})json");
        const ReadReply keyedReply = parseRead(QStringLiteral("exa"), true, 200, keyed);
        check(keyedReply.status == Status::Ok && keyedReply.pages.size() == 1,
              "Exa 带密钥读网页：解析成功");
        if (keyedReply.pages.size() == 1) {
            check(keyedReply.pages.at(0).text.contains(QString::fromUtf8("相关段落")),
                  "Exa 带密钥读网页：优先相关段落", keyedReply.pages.at(0).text);
            check(keyedReply.pages.at(0).date == QStringLiteral("2026-10-20"),
                  "Exa 带密钥读网页：日期", keyedReply.pages.at(0).date);
        }
        const QByteArray truncated = mcpSse(QString::fromUtf8(
            "# Long page\nURL: https://example.com/long\n\n段落。\n[Showing characters 0 to "
            "7998. Call web_fetch_exa with this URL and offset=7998 to read more.]"));
        const ReadReply truncatedReply =
            parseRead(QStringLiteral("exa"), false, 200, truncated);
        check(truncatedReply.status == Status::Ok && truncatedReply.pages.size() == 1 &&
                  truncatedReply.pages.at(0).truncated,
              "Exa 读网页：续读提示标 truncated");
    }

    // q06 真实返回裁短：网页正文自己也有 --- 分隔线，不能当成新结果。
    {
        const QString q06Text = QString::fromUtf8(R"text(Title: Distant Horizons shader compatibility info
URL: https://gist.github.com/Steveplays28/52db568f297ded527da56dbe6deeec0e
Published: N/A
Author: N/A
Highlights:
 - `v1`/Legacy Iris + DH shader compat requires a version below `v8.2.0`

---

Title: Assistance installing DH to a modpack please!
URL: https://www.answeroverflow.com/m/1356309056687571174
Published: N/A
Author: N/A
Highlights:
Server: Distant Horizons | Channel: #help-me | Posted: Mar 31, 2025

---

## Question

Hiya, I'm currently trying to install DH to the "BigChadGuys Plus (Non Cobblemon)" modpack for 1.20.1.

---

## Solution ✓

Update Iris to version `1.7.5`
)text");
        const SearchReply reply = parseSearch(QStringLiteral("exa"), false, 200, mcpSse(q06Text));
        check(reply.status == Status::Ok && reply.hits.size() == 2,
              "Exa 真实 q06：正文里的分隔线不切碎结果", QString::number(reply.hits.size()));
        if (reply.hits.size() == 2) {
            check(reply.hits.at(1).title ==
                      QString::fromUtf8("Assistance installing DH to a modpack please!"),
                  "Exa 真实 q06：第二条标题", reply.hits.at(1).title);
            check(reply.hits.at(1).text.contains(QStringLiteral("## Question")) &&
                      reply.hits.at(1).text.contains(QStringLiteral("## Solution")),
                  "Exa 真实 q06：分隔线后面的正文还在", reply.hits.at(1).text);
        }
    }
    // w3 真实返回裁短：读网页正文里的分隔线不能变成第二个空网址的 Page。
    {
        const QString w3Text = QString::fromUtf8(R"text(# FabricMC/fabric-api
URL: https://github.com/FabricMC/fabric

# FabricMC/fabric-api

Essential hooks for modding with Fabric.

- Stars: 3238
- Forks: 589

---

## README

# Fabric API

Essential hooks for modding with Fabric.
)text");
        const ReadReply reply = parseRead(QStringLiteral("exa"), false, 200, mcpSse(w3Text));
        check(reply.status == Status::Ok && reply.pages.size() == 1,
              "Exa 真实 w3：正文里的分隔线不切碎页面", QString::number(reply.pages.size()));
        if (reply.pages.size() == 1) {
            check(reply.pages.at(0).url == QStringLiteral("https://github.com/FabricMC/fabric"),
                  "Exa 真实 w3：网址还在", reply.pages.at(0).url);
            check(reply.pages.at(0).text.contains(QStringLiteral("## README")) &&
                      reply.pages.at(0).text.contains(QStringLiteral("# Fabric API")),
                  "Exa 真实 w3：分隔线后面的正文还在", reply.pages.at(0).text);
        }
        const ReadReply noUrl = parseRead(
            QStringLiteral("exa"), false, 200,
            mcpSse(QString::fromUtf8(R"text(# 没有网址的块

只有正文。
)text")));
        check(noUrl.pages.isEmpty() ||
                  std::none_of(noUrl.pages.cbegin(), noUrl.pages.cend(),
                               [](const Page &page) { return page.url.isEmpty(); }),
              "Exa MCP 读网页：Page 网址不为空",
              QString::number(noUrl.pages.size()));
    }
    // Exa 没查到结果：服务正常、空列表（按 exa-mcp-server 的原文）。
    {
        const SearchReply noResults =
            parseSearch(QStringLiteral("exa"), false, 200,
                        mcpSse(QStringLiteral("No search results found. Please try a different "
                                              "query.")));
        check(noResults.status == Status::Ok && noResults.hits.isEmpty(),
              "Exa 免密钥：没有结果算 Ok 加空列表");
        const SearchReply noResultsWithNote =
            parseSearch(QStringLiteral("exa"), false, 200,
                        mcpSse(QStringLiteral("Note: site restriction removed\n\nNo search results "
                                              "found. Please try a different query.")));
        check(noResultsWithNote.status == Status::Ok && noResultsWithNote.hits.isEmpty(),
              "Exa 免密钥：带 Notice 的没有结果也算 Ok 加空列表");
        const SearchReply keyedNoResults =
            parseSearch(QStringLiteral("exa"), true, 200,
                        QByteArrayLiteral("{\"requestId\":\"r\",\"results\":[]}"));
        check(keyedNoResults.status == Status::Ok && keyedNoResults.hits.isEmpty(),
              "Exa 带密钥：results 为空算 Ok 加空列表");
        const ReadReply readNoContent =
            parseRead(QStringLiteral("exa"), false, 200,
                      mcpSse(QStringLiteral("No content found for the provided URL(s).")));
        check(readNoContent.status == Status::Ok && readNoContent.pages.isEmpty(),
              "Exa 免密钥读网页：没有内容算 Ok 加空列表");
        // 正文里恰好有这两句话：照常解析，不能把整批丢掉。
        const SearchReply quoted = parseSearch(
            QStringLiteral("exa"), false, 200,
            mcpSse(QStringLiteral("Title: 搜索报错说明\nURL: https://a.example/1\nPublished: N/A\nAuthor: N/A\n"
                                  "Highlights:\n页面显示 No search results found. Please try a different query. 时重试")));
        const ReadReply quotedPage = parseRead(
            QStringLiteral("exa"), false, 200,
            mcpSse(QStringLiteral("# 读取报错说明\nURL: https://a.example/1\n\n"
                                  "返回 No content found for the provided URL(s). 说明网页为空")));
        // 2026-12-27 真实返回的样子：两页之间只隔一个空行，没有 `---`。
        const ReadReply twoPages = parseRead(
            QStringLiteral("exa"), false, 200,
            mcpSse(QStringLiteral("# 机械动力 (Create)\nURL: https://www.mcmod.cn/class/2021.html\n\n### 机械动力\n\n正文甲\n\n"
                                  "# Develop | Fabric\nURL: https://fabricmc.net/develop/\n\n# Develop\n\n正文乙")));
        check(twoPages.pages.size() == 2 &&
                  twoPages.pages.at(0).url == QStringLiteral("https://www.mcmod.cn/class/2021.html") &&
                  !twoPages.pages.at(0).text.contains(QStringLiteral("正文乙")) &&
                  twoPages.pages.at(1).title == QStringLiteral("Develop | Fabric") &&
                  twoPages.pages.at(1).text.contains(QStringLiteral("正文乙")),
              "Exa 免密钥：一次读两页，各归各的");
        check(quoted.hits.size() == 1 && quotedPage.pages.size() == 1,
              "Exa 免密钥：正文里提到「没有结果」不影响解析");
    }

    // Parallel 免密钥（真实返回裁短）和带密钥（官方示例）
    {
        const QByteArray body = mcpSse(parallelRealSearchText());
        const SearchReply reply = parseSearch(QStringLiteral("parallel"), false, 200, body);
        check(reply.status == Status::Ok && reply.hits.size() == 2,
              "Parallel 免密钥：解析成功", QString::number(reply.hits.size()));
        if (reply.hits.size() == 2) {
            checkHit(reply.hits.at(0),
                     QStringLiteral("Minecraft Java Edition 26.2 | Minecraft"),
                     QStringLiteral("https://www.minecraft.net/en-us/article/minecraft-java-edition-26-2"),
                     QStringLiteral("Sulfur Cube"), QStringLiteral("2026-06-16"),
                     QStringLiteral("minecraft.net"), QStringLiteral("Parallel 免密钥第 1 条"));
            checkHit(reply.hits.at(1), QString::fromUtf8("圣化 - MC百科"),
                     QStringLiteral("https://www.mcmod.cn/class/1213.html"),
                     QString::fromUtf8("圣化模组"), QString(), QStringLiteral("mcmod.cn"),
                     QStringLiteral("Parallel 免密钥第 2 条"));
        }
        const QByteArray keyed = QByteArray(R"json({"search_id":"search_fcb2b4f3c75e418687bccaa1a8381331","results":[{"url":"https://www.example.com","title":"Sample webpage title","publish_date":"2024-01-15","excerpts":["Sample excerpt 1","Sample excerpt 2"],"image_url":"https://www.example.com/preview.png"}]})json");
        const SearchReply keyedReply = parseSearch(QStringLiteral("parallel"), true, 200, keyed);
        check(keyedReply.status == Status::Ok && keyedReply.hits.size() == 1,
              "Parallel 带密钥：解析成功");
        if (keyedReply.hits.size() == 1) {
            checkHit(keyedReply.hits.at(0), QStringLiteral("Sample webpage title"),
                     QStringLiteral("https://www.example.com"),
                     QStringLiteral("Sample excerpt 1\n\nSample excerpt 2"),
                     QStringLiteral("2024-01-15"), QStringLiteral("example.com"),
                     QStringLiteral("Parallel 带密钥"));
        }
        const QByteArray keylessRead = mcpSse(parallelRealReadText());
        const ReadReply readReply = parseRead(QStringLiteral("parallel"), false, 200, keylessRead);
        check(readReply.status == Status::Ok && readReply.pages.size() == 1,
              "Parallel 免密钥读网页：解析成功");
        if (readReply.pages.size() == 1) {
            const Page &page = readReply.pages.at(0);
            check(page.title.contains(QStringLiteral("FabricMC/fabric-api")),
                  "Parallel 免密钥读网页：标题", page.title);
            check(page.url == QStringLiteral("https://github.com/FabricMC/fabric"),
                  "Parallel 免密钥读网页：网址", page.url);
            check(page.text.contains(QStringLiteral("Essential hooks for modding with Fabric")),
                  "Parallel 免密钥读网页：正文", page.text);
            check(page.date.isEmpty(), "Parallel 免密钥读网页：日期 null 留空", page.date);
        }
        const QByteArray keyedRead = QByteArray(R"json({"extract_id":"extract_8a911eb27c7a4afaa20d0d9dc98d07c0","results":[{"url":"https://www.example.com","title":"Example Title","excerpts":["Excerpted text ..."],"full_content":"Full content ..."}],"errors":[],"session_id":"session_8a911eb27c7a4afaa20d0d9dc98d07c0"})json");
        const ReadReply keyedReadReply = parseRead(QStringLiteral("parallel"), true, 200, keyedRead);
        check(keyedReadReply.status == Status::Ok && keyedReadReply.pages.size() == 1 &&
                  keyedReadReply.pages.at(0).text.contains(QStringLiteral("Excerpted text")),
              "Parallel 带密钥读网页：优先 excerpts");
    }

    // Firecrawl：官方文档示例 + 真实拒绝返回
    {
        const QByteArray body = QByteArray(R"json({"success":true,"data":{"web":[{"url":"https://www.firecrawl.dev/blog/javascript-web-scraping","title":"Web Scraping With JavaScript: Step-by-Step Guide","description":"# Web Scraping With JavaScript\n## When should you use scraping APIs instead of DIY tools?","position":1}]}})json");
        const SearchReply reply = parseSearch(QStringLiteral("firecrawl"), true, 200, body);
        check(reply.status == Status::Ok && reply.hits.size() == 1, "Firecrawl：解析成功");
        if (reply.hits.size() == 1) {
            checkHit(reply.hits.at(0),
                     QStringLiteral("Web Scraping With JavaScript: Step-by-Step Guide"),
                     QStringLiteral("https://www.firecrawl.dev/blog/javascript-web-scraping"),
                     QStringLiteral("scraping APIs"), QString(), QStringLiteral("firecrawl.dev"),
                     QStringLiteral("Firecrawl"));
        }
        const QByteArray readBody = QByteArray(R"json({"success":true,"data":{"markdown":"# Example article\n\nArticle content.","metadata":{"title":"Example article","sourceURL":"https://example.com/article","publishedTime":"2025-04-14T00:00:00Z"}}})json");
        const ReadReply readReply = parseRead(QStringLiteral("firecrawl"), true, 200, readBody);
        check(readReply.status == Status::Ok && readReply.pages.size() == 1,
              "Firecrawl 读网页：解析成功");
        if (readReply.pages.size() == 1) {
            const Page &page = readReply.pages.at(0);
            check(page.title == QStringLiteral("Example article"), "Firecrawl 读网页：标题", page.title);
            check(page.url == QStringLiteral("https://example.com/article"),
                  "Firecrawl 读网页：网址", page.url);
            check(page.text.contains(QStringLiteral("Article content")),
                  "Firecrawl 读网页：正文", page.text);
            check(page.date == QStringLiteral("2025-04-14"), "Firecrawl 读网页：日期", page.date);
        }
        const SearchReply rejected =
            parseSearch(QStringLiteral("firecrawl"), false, 403, firecrawlRealRestRejected());
        check(rejected.status == Status::Unavailable,
              "Firecrawl 真实拒绝（REST 403 免密钥）：Unavailable");
        check(rejected.detail.contains(QStringLiteral("VPN or proxy")),
              "Firecrawl 真实拒绝：detail 带服务原因", rejected.detail);
        const SearchReply mcpRejected =
            parseSearch(QStringLiteral("firecrawl"), false, 200, firecrawlRealMcpRejected());
        check(mcpRejected.status == Status::Unavailable,
              "Firecrawl：只走 REST，MCP 拒绝样本不是 JSON，按 Unavailable");
    }

    // Tavily
    {
        const QByteArray body = QByteArray(R"json({"results":[{"title":"Lionel Messi Facts | Britannica","url":"https://www.britannica.com/facts/Lionel-Messi","content":"Lionel Messi is an Argentine professional footballer.","score":0.81025416,"raw_content":null,"published_date":"Tue, 11 Mar 2025 17:00:00 GMT"}]})json");
        const SearchReply reply = parseSearch(QStringLiteral("tavily"), true, 200, body);
        check(reply.status == Status::Ok && reply.hits.size() == 1, "Tavily：解析成功");
        if (reply.hits.size() == 1) {
            checkHit(reply.hits.at(0), QStringLiteral("Lionel Messi Facts | Britannica"),
                     QStringLiteral("https://www.britannica.com/facts/Lionel-Messi"),
                     QStringLiteral("Argentine professional footballer"),
                     QStringLiteral("2025-03-11"), QStringLiteral("britannica.com"),
                     QStringLiteral("Tavily"));
        }
        const QByteArray readBody = QByteArray(R"json({"results":[{"url":"https://en.wikipedia.org/wiki/Artificial_intelligence","raw_content":"Artificial intelligence is intelligence exhibited by machines.","favicon":"https://en.wikipedia.org/static/favicon/wikipedia.ico","published_date":"Thu, 18 Sep 2025 15:19:00 GMT"}],"failed_results":[]})json");
        const ReadReply readReply = parseRead(QStringLiteral("tavily"), true, 200, readBody);
        check(readReply.status == Status::Ok && readReply.pages.size() == 1,
              "Tavily 读网页：解析成功");
        if (readReply.pages.size() == 1) {
            const Page &page = readReply.pages.at(0);
            check(page.url == QStringLiteral("https://en.wikipedia.org/wiki/Artificial_intelligence"),
                  "Tavily 读网页：网址", page.url);
            check(page.text.contains(QStringLiteral("intelligence")),
                  "Tavily 读网页：正文", page.text);
            check(page.date == QStringLiteral("2025-09-18"), "Tavily 读网页：日期", page.date);
        }
    }

    // Brave
    {
        const QByteArray body = QByteArray(R"json({"web":{"results":[{"title":"Python Web Frameworks","url":"https://example.com/python-frameworks","description":"Main snippet text...","extra_snippets":["First additional excerpt from the page..."],"page_age":"2025-03-11T17:00:00Z","profile":{"name":"Example"}}]}})json");
        const SearchReply reply = parseSearch(QStringLiteral("brave"), true, 200, body);
        check(reply.status == Status::Ok && reply.hits.size() == 1, "Brave：解析成功");
        if (reply.hits.size() == 1) {
            checkHit(reply.hits.at(0), QStringLiteral("Python Web Frameworks"),
                     QStringLiteral("https://example.com/python-frameworks"),
                     QStringLiteral("First additional excerpt"), QStringLiteral("2025-03-11"),
                     QStringLiteral("Example"), QStringLiteral("Brave"));
        }
    }

    // Serper
    {
        const QByteArray body = QByteArray(R"json({"organic":[{"title":"Google","link":"https://www.google.com/?gws_rd=ssl","snippet":"Search the world's information, including webpages, images, videos and more. ...","position":1},{"title":"What Google Search Isn't Showing You | The New Yorker","link":"https://www.newyorker.com/tech/google-search","snippet":"Google results are changing.","date":"Mar 10, 2022","position":9}]})json");
        const SearchReply reply = parseSearch(QStringLiteral("serper"), true, 200, body);
        check(reply.status == Status::Ok && reply.hits.size() == 2, "Serper：解析成功");
        if (reply.hits.size() == 2) {
            checkHit(reply.hits.at(0), QStringLiteral("Google"),
                     QStringLiteral("https://www.google.com/?gws_rd=ssl"),
                     QStringLiteral("Search the world's information"), QString(),
                     QStringLiteral("google.com"), QStringLiteral("Serper 第 1 条"));
            checkHit(reply.hits.at(1),
                     QStringLiteral("What Google Search Isn't Showing You | The New Yorker"),
                     QStringLiteral("https://www.newyorker.com/tech/google-search"),
                     QStringLiteral("Google results are changing."), QStringLiteral("2022-03-10"),
                     QStringLiteral("newyorker.com"), QStringLiteral("Serper 第 2 条"));
        }
        const QByteArray readBody = QByteArray(R"json({"url":"https://example.com/a","title":"Example","markdown":"# Example\n\nBody sentence."})json");
        const ReadReply readReply = parseRead(QStringLiteral("serper"), true, 200, readBody);
        check(readReply.status == Status::Ok && readReply.pages.size() == 1 &&
                  readReply.pages.at(0).text.contains(QStringLiteral("Body sentence")),
              "Serper 读网页：解析成功");
    }

    // Jina
    {
        const QByteArray body = QByteArray(R"json({"code":200,"status":20000,"data":[{"title":"Example Page","url":"https://example.com/page","finalUrl":"https://example.com/page","description":"Short description","content":"Full page content sentence.","publishedTime":"2025-04-14T00:00:00Z"}],"meta":{}})json");
        const SearchReply reply = parseSearch(QStringLiteral("jina"), true, 200, body);
        check(reply.status == Status::Ok && reply.hits.size() == 1, "Jina：解析成功");
        if (reply.hits.size() == 1) {
            checkHit(reply.hits.at(0), QStringLiteral("Example Page"),
                     QStringLiteral("https://example.com/page"),
                     QStringLiteral("Full page content sentence."), QStringLiteral("2025-04-14"),
                     QStringLiteral("example.com"), QStringLiteral("Jina"));
        }
        const QByteArray readBody = QByteArray(R"json({"code":200,"status":20000,"data":{"title":"Example article","url":"https://example.com/","content":"# Example article\n\nArticle content.","publishedTime":"2025-04-14T00:00:00Z"},"meta":{}})json");
        const ReadReply readReply = parseRead(QStringLiteral("jina"), true, 200, readBody);
        check(readReply.status == Status::Ok && readReply.pages.size() == 1,
              "Jina 读网页：解析成功");
        if (readReply.pages.size() == 1) {
            check(readReply.pages.at(0).title == QStringLiteral("Example article"),
                  "Jina 读网页：标题", readReply.pages.at(0).title);
            check(readReply.pages.at(0).url == QStringLiteral("https://example.com/"),
                  "Jina 读网页：网址", readReply.pages.at(0).url);
            check(readReply.pages.at(0).text.contains(QStringLiteral("Article content")),
                  "Jina 读网页：正文", readReply.pages.at(0).text);
            check(readReply.pages.at(0).date == QStringLiteral("2025-04-14"),
                  "Jina 读网页：日期", readReply.pages.at(0).date);
        }
    }

    // 博查
    {
        const QByteArray body = QByteArray(R"json({"code":200,"log_id":"d71841ad20095f61","msg":null,"data":{"_type":"SearchResponse","webPages":{"value":[{"name":"阿里巴巴发布2024年ESG报告","url":"https://www.alibabagroup.com/document-1752073403914780672","displayUrl":"https://www.alibabagroup.com/document-1752073403914780672","snippet":"阿里巴巴集团发布ESG报告。","summary":"阿里巴巴集团发布《2024财年环境、社会和治理（ESG）报告》，持续推进减碳。","siteName":"www.alibabagroup.com","datePublished":"2025-02-23T08:18:30+08:00","language":null}]}}})json");
        const SearchReply reply = parseSearch(QStringLiteral("bocha"), true, 200, body);
        check(reply.status == Status::Ok && reply.hits.size() == 1, "博查：解析成功");
        if (reply.hits.size() == 1) {
            checkHit(reply.hits.at(0),
                     QString::fromUtf8("阿里巴巴发布2024年ESG报告"),
                     QStringLiteral("https://www.alibabagroup.com/document-1752073403914780672"),
                     QString::fromUtf8("社会和治理"), QStringLiteral("2025-02-23"),
                     QStringLiteral("www.alibabagroup.com"), QStringLiteral("博查"));
        }
    }

    // 智谱（文档只给 schema，按字段名造一条）
    {
        const QByteArray body = QByteArray(R"json({"id":"task-1","request_id":"req-1","search_result":[{"title":"Python Web Frameworks","content":"Django and Flask are popular choices.","link":"https://example.com/python","media":"Example","publish_date":"2025-04-14"}]})json");
        const SearchReply reply = parseSearch(QStringLiteral("zhipu"), true, 200, body);
        check(reply.status == Status::Ok && reply.hits.size() == 1, "智谱：解析成功");
        if (reply.hits.size() == 1) {
            checkHit(reply.hits.at(0), QStringLiteral("Python Web Frameworks"),
                     QStringLiteral("https://example.com/python"),
                     QStringLiteral("Django and Flask"), QStringLiteral("2025-04-14"),
                     QStringLiteral("Example"), QStringLiteral("智谱"));
        }
    }

    // 百度千帆
    {
        const QByteArray body = QByteArray(R"json({"references":[{"content":"河北天气预报，及时准确发布气象信息。","date":"2025-04-27 18:02:00","icon":null,"id":1,"title":"【河北天气】河北天气预报","type":"web","url":"https://www.weather.com.cn/html/weather/101031600.shtml","website":"中国天气网"}],"request_id":"ca749cb1-26db-4ff6-9735-f7b472d59003"})json");
        const SearchReply reply = parseSearch(QStringLiteral("qianfan"), true, 200, body);
        check(reply.status == Status::Ok && reply.hits.size() == 1, "百度千帆：解析成功");
        if (reply.hits.size() == 1) {
            checkHit(reply.hits.at(0), QString::fromUtf8("【河北天气】河北天气预报"),
                     QStringLiteral("https://www.weather.com.cn/html/weather/101031600.shtml"),
                     QString::fromUtf8("河北天气预报"), QStringLiteral("2025-04-27"),
                     QString::fromUtf8("中国天气网"), QStringLiteral("百度千帆"));
        }
        const QByteArray readBody = QByteArray(R"json({"request_id":"req-2","results":[{"url":"https://example.com/article","content":"联合国报告正文一句话。","title":"联合国报告","published_date":"2026-12-02 00:00:00","highlights":["相关片段一句话。"]}],"failed_results":[]})json");
        const ReadReply readReply = parseRead(QStringLiteral("qianfan"), true, 200, readBody);
        check(readReply.status == Status::Ok && readReply.pages.size() == 1,
              "百度千帆读网页：解析成功");
        if (readReply.pages.size() == 1) {
            check(readReply.pages.at(0).text.contains(QString::fromUtf8("相关片段")),
                  "百度千帆读网页：优先 highlights", readReply.pages.at(0).text);
            check(readReply.pages.at(0).date == QStringLiteral("2026-12-02"),
                  "百度千帆读网页：日期", readReply.pages.at(0).date);
        }
    }

    // 阿里云 IQS
    {
        const QByteArray body = QByteArray(R"json({"requestId":"d0c19897-a162-417b-bed5-fb25351718f4","pageItems":[{"title":"杭州地道美食","link":"https://m.example.com/a1862771996201034/","snippet":"杭州地道美食 西湖醋鱼","publishedTime":"2026-04-18T10:03:00+08:00","mainText":"杭州地道美食正文，包括西湖醋鱼。","markdownText":null,"hostname":"今日头条","rerankScore":0.994}],"costCredits":{"search":{"autoTextSearch":1}}})json");
        const SearchReply reply = parseSearch(QStringLiteral("aliyun"), true, 200, body);
        check(reply.status == Status::Ok && reply.hits.size() == 1, "阿里云 IQS：解析成功");
        if (reply.hits.size() == 1) {
            checkHit(reply.hits.at(0), QString::fromUtf8("杭州地道美食"),
                     QStringLiteral("https://m.example.com/a1862771996201034/"),
                     QString::fromUtf8("西湖醋鱼"), QStringLiteral("2026-04-18"),
                     QString::fromUtf8("今日头条"), QStringLiteral("阿里云 IQS"));
        }
        const QByteArray readBody = QByteArray(R"json({"requestId":"req-2","data":{"statusCode":200,"title":"Example article","url":"https://example.com/article","markdown":"# Example article\n\nArticle content.","text":"Example article Article content."}})json");
        const ReadReply readReply = parseRead(QStringLiteral("aliyun"), true, 200, readBody);
        check(readReply.status == Status::Ok && readReply.pages.size() == 1 &&
                  readReply.pages.at(0).text.contains(QStringLiteral("Article content")),
              "阿里云 IQS 读网页：解析成功");
    }

    // 腾讯云 TokenHub
    {
        const QByteArray body = QByteArray(R"json({"results":[{"rerank_score":2.4,"title":"DeepSeek V4 模型发布","url":"https://example.com/deepseek-v4","snippet":"DeepSeek V4 已上线，支持工具调用与长上下文。","summary":"DeepSeek 发布了 V4 模型。此次发布改进了工具调用与长上下文能力，适合 Agent 工作流。","content":"DeepSeek V4 现已正式上线。","site_name":"Example News","site_icon":"https://example.com/favicon.ico","date":"2026-06-01T00:00:00+00:00","authority":3}]})json");
        const SearchReply reply = parseSearch(QStringLiteral("tencent"), true, 200, body);
        check(reply.status == Status::Ok && reply.hits.size() == 1, "腾讯 TokenHub：解析成功");
        if (reply.hits.size() == 1) {
            checkHit(reply.hits.at(0), QString::fromUtf8("DeepSeek V4 模型发布"),
                     QStringLiteral("https://example.com/deepseek-v4"),
                     QString::fromUtf8("改进了工具调用"), QStringLiteral("2026-06-01"),
                     QStringLiteral("Example News"), QStringLiteral("腾讯 TokenHub"));
        }
        const QByteArray readBody = QByteArray(R"json({"title":"Example article","content":"# Example article\n\nArticle content."})json");
        const ReadReply readReply = parseRead(QStringLiteral("tencent"), true, 200, readBody);
        check(readReply.status == Status::Ok && readReply.pages.size() == 1 &&
                  readReply.pages.at(0).text.contains(QStringLiteral("Article content")),
              "腾讯 TokenHub 读网页：解析成功");
    }

    // 火山引擎
    {
        const QByteArray body = QByteArray(R"json({"ResponseMetadata":{"RequestId":"202506191859387C810A0EB6D7ECB1BCCF"},"Result":{"ResultCount":1,"WebResults":[{"Title":"2026北京5日游超全攻略","SiteName":"网易新闻客户端","Url":"https://c.m.163.com/news/a/L4U501RM0556LJ9Q.html","Snippet":"简短片段","Summary":"和问题相关的摘要：先预约再出行。","Content":"正文内容较长。","PublishTime":"2026-08-22T09:16:00+08:00","RankScore":0.984949}],"TimeCost":372}})json");
        const SearchReply reply = parseSearch(QStringLiteral("volcengine"), true, 200, body);
        check(reply.status == Status::Ok && reply.hits.size() == 1, "火山引擎：解析成功");
        if (reply.hits.size() == 1) {
            checkHit(reply.hits.at(0), QString::fromUtf8("2026北京5日游超全攻略"),
                     QStringLiteral("https://c.m.163.com/news/a/L4U501RM0556LJ9Q.html"),
                     QString::fromUtf8("先预约再出行"), QStringLiteral("2026-08-22"),
                     QString::fromUtf8("网易新闻客户端"), QStringLiteral("火山引擎"));
        }
        const QByteArray readBody = QByteArray(R"json({"ResponseMetadata":{"RequestId":"20260904153000A1B2C3D4E5F678901234"},"Result":{"Data":{"StatusCode":200,"Url":"https://www.example.com/article","RedirectedUrl":null,"Title":"示例网页标题","PublishTime":1767225600,"ContentText":"示例网页正文内容"},"LogId":"20260904153000A1B2C3D4E5F678901234"}})json");
        const ReadReply readReply = parseRead(QStringLiteral("volcengine"), true, 200, readBody);
        check(readReply.status == Status::Ok && readReply.pages.size() == 1,
              "火山引擎读网页：解析成功");
        if (readReply.pages.size() == 1) {
            check(readReply.pages.at(0).title == QString::fromUtf8("示例网页标题"),
                  "火山引擎读网页：标题", readReply.pages.at(0).title);
            check(readReply.pages.at(0).date == QStringLiteral("2026-01-01"),
                  "火山引擎读网页：Unix 时间戳转日期", readReply.pages.at(0).date);
        }
    }

    // DeepSeek
    {
        const QByteArray body = QByteArray(R"json({"type":"text","results":[{"rerank_score":2.4,"title":"DeepSeek V4 model released","url":"https://example.com/deepseek-v4","snippet":"DeepSeek V4 is now available, with tool calling and long-context support.","summary":"DeepSeek has released the V4 model with improved tool calling and long-context support.","content":"DeepSeek V4 is now generally available.","site_name":"Example News","site_icon":"https://example.com/favicon.ico","date":"2026-06-01T08:00:00+08:00","authority":3}]})json");
        const SearchReply reply = parseSearch(QStringLiteral("deepseek"), true, 200, body);
        check(reply.status == Status::Ok && reply.hits.size() == 1, "DeepSeek：解析成功");
        if (reply.hits.size() == 1) {
            checkHit(reply.hits.at(0), QStringLiteral("DeepSeek V4 model released"),
                     QStringLiteral("https://example.com/deepseek-v4"),
                     QStringLiteral("improved tool calling"), QStringLiteral("2026-06-01"),
                     QStringLiteral("Example News"), QStringLiteral("DeepSeek"));
        }
        const QByteArray readBody = QByteArray(R"json({"title":"Example article","content":"# Example article\n\nArticle content."})json");
        const ReadReply readReply = parseRead(QStringLiteral("deepseek"), true, 200, readBody);
        check(readReply.status == Status::Ok && readReply.pages.size() == 1 &&
                  readReply.pages.at(0).text.contains(QStringLiteral("Article content")),
              "DeepSeek 读网页：解析成功");
    }

    // SearXNG
    {
        const QByteArray body = QByteArray(R"json({"query":"minecraft","results":[{"title":"Example result","url":"https://example.com/searx-result","content":"SearXNG result snippet.","publishedDate":"2025-04-14T00:00:00Z","engine":"google"}]})json");
        const SearchReply reply = parseSearch(QStringLiteral("searxng"), false, 200, body);
        check(reply.status == Status::Ok && reply.hits.size() == 1, "SearXNG：解析成功");
        if (reply.hits.size() == 1) {
            checkHit(reply.hits.at(0), QStringLiteral("Example result"),
                     QStringLiteral("https://example.com/searx-result"),
                     QStringLiteral("SearXNG result snippet"), QStringLiteral("2025-04-14"),
                     QStringLiteral("example.com"), QStringLiteral("SearXNG"));
        }
    }

    // 网址只收 http/https；坏条目跳过，不崩
    {
        const QByteArray body = QByteArray(R"json({"results":[{"title":"bad","url":"javascript:alert(1)","content":"x","publishedDate":"2025-01-01"},{"title":"bad2","url":"ftp://example.com/a","content":"x"},{"title":"good","url":"https://example.com/good","content":"ok","date":"2025-02-03"}]})json");
        const SearchReply reply = parseSearch(QStringLiteral("sequential-no-such-provider"), true, 200, body);
        check(reply.status == Status::Unavailable, "未知服务：返回 Unavailable");
        const QByteArray tavilyBody = QByteArray(R"json({"results":[{"title":"bad","url":"javascript:alert(1)","content":"x","published_date":"N/A"},{"title":"good","url":"https://example.com/good","content":"ok","published_date":"not a date"}]})json");
        const SearchReply tavily = parseSearch(QStringLiteral("tavily"), true, 200, tavilyBody);
        check(tavily.status == Status::Ok && tavily.hits.size() == 1,
              "解析：非 http/https 的网址跳过", QString::number(tavily.hits.size()));
        if (tavily.hits.size() == 1) {
            check(tavily.hits.at(0).url == QStringLiteral("https://example.com/good"),
                  "解析：留下 http/https 的那条");
            check(tavily.hits.at(0).date.isEmpty(), "解析：解析不了的日期留空");
        }
    }

    // 每条最多 5 条
    {
        QJsonArray results;
        for (int i = 0; i < 8; ++i) {
            results.append(QJsonObject{
                {QStringLiteral("title"), QStringLiteral("t%1").arg(i)},
                {QStringLiteral("url"), QStringLiteral("https://example.com/%1").arg(i)},
                {QStringLiteral("content"), QStringLiteral("text")}});
        }
        const QByteArray body =
            QJsonDocument(QJsonObject{{QStringLiteral("results"), results}}).toJson();
        const SearchReply reply = parseSearch(QStringLiteral("tavily"), true, 200, body);
        check(reply.status == Status::Ok && reply.hits.size() == 5,
              "解析：每家每次搜索最多 5 条", QString::number(reply.hits.size()));

        QJsonArray parallelResults;
        for (int i = 0; i < 12; ++i) {
            parallelResults.append(QJsonObject{
                {QStringLiteral("title"), QStringLiteral("p%1").arg(i)},
                {QStringLiteral("url"), QStringLiteral("https://example.com/p%1").arg(i)},
                {QStringLiteral("excerpts"), QJsonArray{QStringLiteral("excerpt")}}});
        }
        const QJsonObject parallelDocument{{QStringLiteral("search_id"), QStringLiteral("s1")},
                                           {QStringLiteral("results"), parallelResults}};
        const SearchReply keyed =
            parseSearch(QStringLiteral("parallel"), true, 200,
                        QJsonDocument(parallelDocument).toJson(QJsonDocument::Compact));
        check(keyed.status == Status::Ok && keyed.hits.size() == 10,
              "解析：Parallel 多搜索词最多留 10 条（带密钥 REST）",
              QString::number(keyed.hits.size()));
        const SearchReply keyless =
            parseSearch(QStringLiteral("parallel"), false, 200,
                        mcpSse(QString::fromUtf8(
                            QJsonDocument(parallelDocument).toJson(QJsonDocument::Compact))));
        check(keyless.status == Status::Ok && keyless.hits.size() == 10,
              "解析：Parallel 多搜索词最多留 10 条（免密钥 MCP）",
              QString::number(keyless.hits.size()));
    }
}

// ---------------------------------------------------------------------------
// 失败归类：BadKey / Limited / Unavailable，以及 detail 清理
// ---------------------------------------------------------------------------

void checkFailures() {
    section("web search: 失败归类");
    const QByteArray errorBody =
        QByteArrayLiteral("{\"error\":{\"code\":\"invalid_api_key\",\"message\":\"Invalid API KEY\"}}");

    for (const Provider &provider : providers()) {
        const bool canHaveKey = provider.keyMode != KeyMode::None;
        const bool withKey = true;
        // 401 带密钥 → BadKey；免密钥的 403 → Unavailable。
        if (canHaveKey) {
            const SearchReply search =
                parseSearch(provider.id, withKey, 401, errorBody);
            check(search.status == Status::BadKey,
                  provider.id + QStringLiteral("：401 带密钥是 BadKey"));
            const ReadReply read = parseRead(provider.id, withKey, 401, errorBody);
            if (provider.canRead) {
                check(read.status == Status::BadKey,
                      provider.id + QStringLiteral("：读网页 401 带密钥是 BadKey"));
            } else {
                check(read.status == Status::Unavailable,
                      provider.id + QStringLiteral("：没有读网页接口时不看 HTTP 状态"));
            }
        } else {
            const SearchReply search = parseSearch(provider.id, false, 403, errorBody);
            check(search.status == Status::BadKey ||
                      search.status == Status::Unavailable,
                  provider.id + QStringLiteral("：403 应归类"));
            check(parseSearch(provider.id, false, 403, QByteArray()).status ==
                      Status::Unavailable,
                  provider.id + QStringLiteral("：免密钥 403 是 Unavailable"));
            check(parseSearch(provider.id, true, 401, errorBody).status == Status::BadKey,
                  provider.id + QStringLiteral("：带 withKey 时 401 是 BadKey"));
        }
        // 403 免密钥 → Unavailable（Exa/Parallel 回退路径要能换下一家）。
        if (canHaveKey) {
            check(parseSearch(provider.id, false, 403, QByteArray()).status ==
                      Status::Unavailable,
                  provider.id + QStringLiteral("：免密钥 403 是 Unavailable"));
        }
        // 429 → Limited；402 → Limited。
        check(parseSearch(provider.id, canHaveKey, 429, QByteArray()).status == Status::Limited,
              provider.id + QStringLiteral("：429 是 Limited"));
        check(parseSearch(provider.id, canHaveKey, 402, QByteArray()).status == Status::Limited,
              provider.id + QStringLiteral("：402 是 Limited"));
        if (provider.canRead) {
            check(parseRead(provider.id, canHaveKey, 429, QByteArray()).status == Status::Limited,
                  provider.id + QStringLiteral("：读网页 429 是 Limited"));
        } else {
            check(parseRead(provider.id, canHaveKey, 429, QByteArray()).status ==
                      Status::Unavailable,
                  provider.id + QStringLiteral("：没有读网页接口时 parseRead 恒 Unavailable"));
        }
        // 500 / 空串 → Unavailable
        check(parseSearch(provider.id, canHaveKey, 500,
                          QByteArrayLiteral("{\"error\":{\"message\":\"boom\"}}"))
                      .status == Status::Unavailable,
              provider.id + QStringLiteral("：500 是 Unavailable"));
        if (provider.canRead) {
            check(parseRead(provider.id, canHaveKey, 500, QByteArray()).status ==
                      Status::Unavailable,
                  provider.id + QStringLiteral("：读网页 500 是 Unavailable"));
        } else {
            check(parseRead(provider.id, canHaveKey, 200, QByteArray()).status ==
                      Status::Unavailable,
                  provider.id + QStringLiteral("：没有读网页接口时 parseRead 不返回 Ok"));
            check(parseRead(provider.id, canHaveKey, 500, QByteArray()).status ==
                      Status::Unavailable,
                  provider.id + QStringLiteral("：没有读网页接口时 500 仍是 Unavailable"));
        }
    }

    // 200 但业务码报错：博查 code、火山 ResponseMetadata.Error、智谱 error、Firecrawl success:false。
    {
        const SearchReply bocha = parseSearch(
            QStringLiteral("bocha"), true, 200,
            QByteArrayLiteral("{\"code\":\"402\",\"message\":\"Insufficient balance\"}"));
        check(bocha.status == Status::Limited, "博查：200 里 code 报额度不足 → Limited");

        const SearchReply volc = parseSearch(
            QStringLiteral("volcengine"), true, 200,
            QByteArrayLiteral("{\"ResponseMetadata\":{\"RequestId\":\"r\",\"Error\":{\"CodeN\":10406,\"Code\":\"10406\",\"Message\":\"Free quota has been exhausted.\"}},\"Result\":null}"));
        check(volc.status == Status::Limited, "火山引擎：200 里 10406 额度用尽 → Limited");

        const SearchReply zhipu = parseSearch(
            QStringLiteral("zhipu"), true, 200,
            QByteArrayLiteral("{\"error\":{\"code\":\"1701\",\"message\":\"Network search concurrency limit reached\"}}"));
        check(zhipu.status == Status::Limited, "智谱：200 里 1701 并发上限 → Limited");

        const SearchReply aliyun = parseSearch(
            QStringLiteral("aliyun"), true, 200,
            QByteArrayLiteral("{\"requestId\":\"r\",\"errorCode\":\"Retrieval.Arrears\",\"errorMessage\":\"Please recharge first.\"}"));
        check(aliyun.status == Status::Limited, "阿里云 IQS：200 里账户欠费 → Limited");

        const SearchReply firecrawl = parseSearch(
            QStringLiteral("firecrawl"), true, 200,
            QByteArrayLiteral("{\"success\":false,\"error\":\"Request rate limit exceeded\"}"));
        check(firecrawl.status == Status::Limited, "Firecrawl：200 里 success:false 限流 → Limited");

        const SearchReply jina = parseSearch(
            QStringLiteral("jina"), true, 200,
            QByteArrayLiteral("{\"code\":401,\"status\":40102,\"message\":\"Authentication failed\"}"));
        check(jina.status == Status::BadKey, "Jina：200 信封 401 → BadKey");
    }

    // detail：去掉换行、最长 200 字、不含密钥。
    {
        const QString longReason = QString(400, QLatin1Char('x'));
        const QByteArray longBody = QJsonDocument(QJsonObject{
            {QStringLiteral("error"),
             QJsonObject{{QStringLiteral("message"), QStringLiteral("line1\nline2\n") + longReason}}}})
                                        .toJson();
        const SearchReply reply = parseSearch(QStringLiteral("tavily"), true, 400, longBody);
        check(!reply.detail.contains(QLatin1Char('\n')) &&
                  !reply.detail.contains(QLatin1Char('\r')),
              "detail：没有换行", reply.detail.left(40));
        check(reply.detail.size() <= 200, "detail：最长 200 字",
              QString::number(reply.detail.size()));
        check(reply.detail.contains(QStringLiteral("line1 line2")),
              "detail：换行变空格保留原因", reply.detail.left(40));

        const QByteArray leakBody = QByteArrayLiteral(
            "{\"error\":{\"message\":\"bad header Authorization: Bearer supersecretvalue123 and key sk-abcdefgh12345678\"}}");
        const SearchReply leak = parseSearch(QStringLiteral("tavily"), true, 401, leakBody);
        check(!leak.detail.contains(QStringLiteral("supersecretvalue123")) &&
                  !leak.detail.contains(QStringLiteral("sk-abcdefgh12345678")),
              "detail：遮掉 Bearer 和类密钥串", leak.detail);
        check(leak.status == Status::BadKey, "detail：401 仍是 BadKey");
    }
}

// ---------------------------------------------------------------------------
// 残缺、乱写的返回：不崩，也不返回 Ok 的假结果
// ---------------------------------------------------------------------------

void checkMalformedReplies() {
    section("web search: 残缺/乱写的返回");
    const QList<QByteArray> badBodies = {
        QByteArray(),
        QByteArrayLiteral("{}"),
        QByteArrayLiteral("[]"),
        QByteArrayLiteral("{\"results\":[{\"title\":\"x\""),
        QByteArrayLiteral("event: message\ndata: {\"result\":"),
        QByteArrayLiteral("<html>502 Bad Gateway</html>"),
        QByteArrayLiteral("null"),
    };
    for (const Provider &provider : providers()) {
        for (const bool withKey : {true, false}) {
            for (const QByteArray &body : badBodies) {
                const SearchReply search = parseSearch(provider.id, withKey, 200, body);
                check(search.status != Status::Ok,
                      provider.id + QStringLiteral("：坏返回 parseSearch 不返回 Ok"),
                      QStringLiteral("withKey=%1 body=%2")
                          .arg(withKey ? 1 : 0)
                          .arg(QString::fromUtf8(body.left(30))));
                const ReadReply read = parseRead(provider.id, withKey, 200, body);
                check(read.status != Status::Ok,
                      provider.id + QStringLiteral("：坏返回 parseRead 不返回 Ok"),
                      QStringLiteral("withKey=%1 body=%2")
                          .arg(withKey ? 1 : 0)
                          .arg(QString::fromUtf8(body.left(30))));
            }
        }
    }

    // 字段类型不对：数组/数字/对象乱放，不崩。
    const QList<QByteArray> wrongTypes = {
        QByteArrayLiteral("{\"results\":\"oops\"}"),
        QByteArrayLiteral("{\"results\":[1,2,3]}"),
        QByteArrayLiteral("{\"results\":[{\"title\":3,\"url\":{},\"content\":[]}]}"),
        QByteArrayLiteral("{\"webPages\":{\"value\":[null]}}"),
    };
    for (const Provider &provider : providers()) {
        for (const QByteArray &body : wrongTypes) {
            const SearchReply search = parseSearch(provider.id, true, 200, body);
            check(search.status != Status::Ok || search.hits.isEmpty(),
                  provider.id + QStringLiteral("：类型不对不造出假结果"));
        }
    }
}

// ---------------------------------------------------------------------------
// merge：轮流取、去重、转载合并、independentSites、kind
// ---------------------------------------------------------------------------

void checkMerge() {
    section("web search: merge");
    {
        const QList<QList<Hit>> perQuery = {
            {sampleHit(QStringLiteral("https://a.example/1"), QString()),
             sampleHit(QStringLiteral("https://a.example/2"), QString())},
            {sampleHit(QStringLiteral("https://b.example/1"), QString()),
             sampleHit(QStringLiteral("https://b.example/2"), QString())}};
        const Merged merged = merge(perQuery);
        check(merged.items.size() == 4, "merge：四条都在", QString::number(merged.items.size()));
        if (merged.items.size() == 4) {
            check(merged.items.at(0).hit.url == QStringLiteral("https://a.example/1") &&
                      merged.items.at(1).hit.url == QStringLiteral("https://b.example/1") &&
                      merged.items.at(2).hit.url == QStringLiteral("https://a.example/2") &&
                      merged.items.at(3).hit.url == QStringLiteral("https://b.example/2"),
                  "merge：各搜索词轮流取（1 号、1 号、2 号、2 号）");
        }
    }
    {
        const QList<QList<Hit>> perQuery = {{
            sampleHit(QStringLiteral("https://www.example.com/page/?utm_source=news#top"), QString()),
            sampleHit(QStringLiteral("https://example.com/page"), QString()),
            sampleHit(QStringLiteral("https://example.com/page?id=1"), QString()),
            sampleHit(QStringLiteral("https://example.com/page?id=2"), QString()),
            sampleHit(QStringLiteral("https://www.example.com/page2?utm_medium=x"), QString()),
            sampleHit(QStringLiteral("https://example.com/page2/"), QString()),
        }};
        const Merged merged = merge(perQuery);
        check(merged.items.size() == 4,
              "merge：忽略 www、末尾斜杠、片段和 utm_* 参数后去重",
              QString::number(merged.items.size()));
        if (merged.items.size() == 4) {
            check(merged.items.at(0).hit.url.startsWith(QStringLiteral("https://www.example.com/page/")),
                  "merge：同内容留先出现的那条");
            check(merged.items.at(1).hit.url.contains(QStringLiteral("id=1")) &&
                      merged.items.at(2).hit.url.contains(QStringLiteral("id=2")),
                  "merge：非 utm 的查询参数不同不去重");
            check(merged.items.at(3).hit.url.contains(QStringLiteral("page2")),
                  "merge：page2 是另一条");
        }
    }
    {
        // 转载：正文字符 10-gram 包含度 ≥ 0.6，只留先出现的那条，其余网址进 alsoAt。
        const QString body =
            QStringLiteral("The quick brown fox jumps over the lazy dog while Minecraft players "
                           "build redstone farms and explore new biomes every day in survival.");
        check(body.size() >= 80, "merge：样本正文长度够比较", QString::number(body.size()));
        const QString nearCopy =
            body.left(body.size() - 20) +
            QStringLiteral(" And here is twenty chars");
        const QList<QList<Hit>> perQuery = {{
            sampleHit(QStringLiteral("https://site-a.example/post"), body),
            sampleHit(QStringLiteral("https://site-b.example/repost"), nearCopy),
            sampleHit(QStringLiteral("https://site-c.example/other"),
                      QStringLiteral("Completely different content about redstone circuits and "
                                     "rail systems, nothing in common with the first article at all.")),
        }};
        const Merged merged = merge(perQuery);
        check(merged.items.size() == 2,
              "merge：转载合并掉一条、不同内容留下",
              QString::number(merged.items.size()));
        if (merged.items.size() == 2) {
            check(merged.items.at(0).hit.url == QStringLiteral("https://site-a.example/post"),
                  "merge：转载留先出现的那条");
            check(merged.items.at(0).alsoAt ==
                      QStringList{QStringLiteral("https://site-b.example/repost")},
                  "merge：其余网址进 alsoAt", merged.items.at(0).alsoAt.join(QStringLiteral(",")));
            check(merged.items.at(1).alsoAt.isEmpty(), "merge：没转载的没有 alsoAt");
        }
    }
    {
        // 短于 80 字的正文不参与比较。
        const QString shortText = QStringLiteral("same short text");
        const QList<QList<Hit>> perQuery = {{
            sampleHit(QStringLiteral("https://short-a.example/1"), shortText),
            sampleHit(QStringLiteral("https://short-b.example/2"), shortText),
        }};
        const Merged merged = merge(perQuery);
        check(merged.items.size() == 2, "merge：短于 80 字的正文不合并转载");
        if (merged.items.size() == 2) {
            check(merged.items.at(0).kind.isEmpty() && merged.items.at(1).kind.isEmpty(),
                  "merge：非官方/项目站点 kind 为空");
        }
    }
    {
        // kind：官方与模组作者站点（含子域）；其余为空。
        const QStringList officialDomains = {
            QStringLiteral("minecraft.net"),    QStringLiteral("mojang.com"),
            QStringLiteral("fabricmc.net"),     QStringLiteral("neoforged.net"),
            QStringLiteral("minecraftforge.net"), QStringLiteral("quiltmc.org"),
            QStringLiteral("optifine.net")};
        for (const QString &domain : officialDomains) {
            const Merged merged = merge({{
                sampleHit(QStringLiteral("https://sub.%1/page").arg(domain), QString())}});
            check(merged.items.size() == 1 && merged.items.at(0).kind == QStringLiteral("official"),
                  QStringLiteral("merge：%1 及其子域是 official").arg(domain));
        }
        const QStringList projectDomains = {QStringLiteral("modrinth.com"),
                                            QStringLiteral("curseforge.com"),
                                            QStringLiteral("github.com")};
        for (const QString &domain : projectDomains) {
            const Merged merged = merge({{
                sampleHit(QStringLiteral("https://www.%1/page").arg(domain), QString())}});
            check(merged.items.size() == 1 && merged.items.at(0).kind == QStringLiteral("project"),
                  QStringLiteral("merge：%1 及子域是 project").arg(domain));
        }
        const Merged lookalike = merge({{
            sampleHit(QStringLiteral("https://notmodrinth.com/page"), QString())}});
        check(lookalike.items.size() == 1 && lookalike.items.at(0).kind.isEmpty(),
              "merge：域名后缀像但不是子域的不算 project");
    }
    {
        // independentSites：合并转载后不同注册域的数量。
        const QList<QList<Hit>> perQuery = {{
            sampleHit(QStringLiteral("https://www.minecraft.net/a"), QString()),
            sampleHit(QStringLiteral("https://en.minecraft.net/b"), QString()),
            sampleHit(QStringLiteral("https://www.curseforge.com/minecraft/mc-mods/x"), QString()),
            sampleHit(QStringLiteral("https://github.com/FabricMC/fabric"), QString()),
            sampleHit(QStringLiteral("https://example.com/page"), QString()),
            sampleHit(QStringLiteral("https://example.org/another"), QString()),
        }};
        const Merged merged = merge(perQuery);
        check(merged.items.size() == 6, "merge：独立站点样本都在");
        check(merged.independentSites == 5,
              "merge：不同注册域个数（minecraft.net 子域算一处）",
              QString::number(merged.independentSites));
    }
}

}  // namespace

void runAgentWebSearchTests() {
    section("web search: 服务表");
    {
        const QList<Provider> list = providers();
        check(list.size() == 15, "服务表：14 家要密钥 + SearXNG", QString::number(list.size()));
        QSet<QString> ids;
        for (const Provider &provider : list) {
            check(!provider.id.isEmpty() && !provider.name.isEmpty(),
                  "服务表：id 和显示名都不为空", provider.id);
            check(!ids.contains(provider.id), "服务表：id 不重复", provider.id);
            ids.insert(provider.id);
            if (provider.keyMode != KeyMode::None) {
                check(!provider.keyUrl.isEmpty(),
                      "服务表：要密钥的有申请网址", provider.id);
            }
        }
        const QStringList expected = {
            QStringLiteral("exa"),   QStringLiteral("parallel"),  QStringLiteral("firecrawl"),
            QStringLiteral("tavily"), QStringLiteral("brave"),    QStringLiteral("serper"),
            QStringLiteral("jina"),  QStringLiteral("bocha"),     QStringLiteral("zhipu"),
            QStringLiteral("qianfan"), QStringLiteral("aliyun"),  QStringLiteral("tencent"),
            QStringLiteral("volcengine"), QStringLiteral("deepseek"), QStringLiteral("searxng")};
        for (const QString &id : expected) {
            check(ids.contains(id), "服务表：包含 " + id);
            check(find(id).id == id, "服务表：find 找得到 " + id);
        }
        check(find(QStringLiteral("nope")).id.isEmpty(), "服务表：找不到返回空 id");
        check(find(QStringLiteral("exa")).keyMode == KeyMode::Optional &&
                  find(QStringLiteral("parallel")).keyMode == KeyMode::Optional &&
                  find(QStringLiteral("searxng")).keyMode == KeyMode::None &&
                  find(QStringLiteral("tavily")).keyMode == KeyMode::Required,
              "服务表：密钥模式");
        check(find(QStringLiteral("parallel")).multiQuery,
              "服务表：只有 Parallel 能一次带多个搜索词");
        for (const Provider &provider : list) {
            if (provider.id != QStringLiteral("parallel")) {
                check(!provider.multiQuery, provider.id + QStringLiteral("：不支持多搜索词"));
            }
        }
        check(find(QStringLiteral("exa")).multiRead &&
                  find(QStringLiteral("parallel")).multiRead &&
                  find(QStringLiteral("tavily")).multiRead,
              "服务表：Exa、Parallel、Tavily 能一次读多个网址");
        for (const Provider &provider : list) {
            if (provider.id != QStringLiteral("exa") &&
                provider.id != QStringLiteral("parallel") &&
                provider.id != QStringLiteral("tavily")) {
                check(!provider.multiRead, provider.id + QStringLiteral("：一次只能读一个网址"));
            }
        }
        check(find(QStringLiteral("parallel")).unreadableHosts ==
                  QStringList{QStringLiteral("mcmod.cn")},
              "服务表：Parallel 读不了 mcmod.cn");
        check(automaticOrder() ==
                  QStringList{QStringLiteral("exa"), QStringLiteral("parallel")},
              "服务表：自动顺序是 Exa → Parallel");
        // canRead 与 readRequest/parseRead 一致
        check(find(QStringLiteral("bocha")).canRead == false &&
                  find(QStringLiteral("zhipu")).canRead == false &&
                  find(QStringLiteral("brave")).canRead == false &&
                  find(QStringLiteral("searxng")).canRead == false,
              "服务表：没有读网页接口的四家");
    }

    checkRequests();
    checkParsing();
    checkFailures();
    checkMalformedReplies();
    checkMerge();
}
