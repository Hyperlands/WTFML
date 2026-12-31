/**
 * @file AgentWebPicturesTests.cpp
 * @brief 游戏内图片：挑图规则、编号与上限、下载解码与试取。全部用假传输，不访问真网络。
 */

#include "Support.hpp"

#include "agent/AgentWebPictures.hpp"
#include "util/ImageDecode.hpp"

#include <QBuffer>
#include <QImage>

namespace {

using namespace Qt::StringLiterals;

AgentHttpResponse reply(int status, const QByteArray &body,
                        const QString &contentType = QStringLiteral("image/png")) {
    AgentHttpResponse response;
    response.ok = status < 400;
    response.status = status;
    response.body = body;
    response.contentType = contentType;
    if (!response.ok) response.error = QStringLiteral("HTTP error");
    return response;
}

AgentHttpResponse redirectTo(const QString &location) {
    AgentHttpResponse response = reply(302, {});
    response.location = location;
    return response;
}

QByteArray imageBytes(int width, int height, const char *format = "PNG") {
    QImage image(width, height, QImage::Format_ARGB32);
    image.fill(QColor(0x22, 0x44, 0x66));
    QByteArray bytes;
    QBuffer buffer(&bytes);
    buffer.open(QIODevice::WriteOnly);
    image.save(&buffer, format);
    return bytes;
}

quint32 crc32(const QByteArray &data) {
    quint32 crc = 0xFFFFFFFFu;
    for (const char raw : data) {
        crc ^= static_cast<unsigned char>(raw);
        for (int i = 0; i < 8; ++i) {
            crc = (crc & 1u) ? ((crc >> 1) ^ 0xEDB88320u) : (crc >> 1);
        }
    }
    return crc ^ 0xFFFFFFFFu;
}

/// 只带 PNG 签名和 IHDR 的图：头里写着 60000×60000，像素一个字节都没有。
QByteArray oversizedPng(quint32 width, quint32 height) {
    QByteArray png("\x89PNG\r\n\x1a\n", 8);
    const auto appendU32 = [](QByteArray *out, quint32 value) {
        out->append(char((value >> 24) & 0xFF));
        out->append(char((value >> 16) & 0xFF));
        out->append(char((value >> 8) & 0xFF));
        out->append(char(value & 0xFF));
    };
    QByteArray ihdr;
    appendU32(&ihdr, width);
    appendU32(&ihdr, height);
    ihdr.append(char(8));  // bit depth
    ihdr.append(char(2));  // color type: RGB
    ihdr.append(char(0));
    ihdr.append(char(0));
    ihdr.append(char(0));
    appendU32(&png, quint32(ihdr.size()));
    const int chunkStart = png.size();
    png.append("IHDR", 4);
    png.append(ihdr);
    appendU32(&png, crc32(png.mid(chunkStart, 4 + ihdr.size())));
    return png;
}

class FakeTransport : public AgentWebTransport {
public:
    std::function<AgentHttpResponse(const AgentHttpRequest &)> respond;
    QHash<QString, QList<QHostAddress>> dns;
    QStringList unresolvable;
    bool proxied = false;
    int aborts = 0;
    QList<AgentHttpRequest> requests;

    void resolve(const QString &host, ResolveCallback done) override {
        if (unresolvable.contains(host)) {
            done(false, {}, QStringLiteral("no such host"));
            return;
        }
        done(true, dns.value(host, {QHostAddress(QStringLiteral("93.184.216.34"))}), QString());
    }
    bool usesProxy(const QUrl &) override { return proxied; }
    void send(const AgentHttpRequest &request, ResponseCallback done) override {
        requests.append(request);
        done(respond ? respond(request) : reply(500, {}));
    }
    void abortAll() override { ++aborts; }
};

QString idOf(const QUrl &url) {
    return QString::fromLatin1(
        QCryptographicHash::hash(url.toString(QUrl::FullyEncoded).toUtf8(), QCryptographicHash::Sha1)
            .toHex()
            .left(6));
}

QString registerOne(AgentWebPictures *pictures, const QString &imageUrl,
                    const QUrl &page = QUrl(QStringLiteral("https://www.site.example/guide"))) {
    const QString html = QStringLiteral("<div>step words here</div><img src=\"%1\" width=\"640\" height=\"360\">")
                             .arg(imageUrl);
    const QStringList rows = pictures->list(html, page, 16);
    return rows.isEmpty() ? QString() : rows.constFirst().left(6);
}

void testFind() {
    const QUrl page(QStringLiteral("https://site.example/dir/page.html"));
    {
        // data-src 优先于占位 src；data-original、data-lazy-src 也认；相对地址与 // 开头都补全。
        const QString html = QStringLiteral(
            "<div>前置文字足够长</div>"
            "<img src=\"placeholder.gif\" data-src=\"https://img.example/real.png\" width=\"640\" height=\"360\" alt=\"一\">"
            "<img src=\"pics/a.png\" width=\"320\" height=\"180\" alt=\"二\">"
            "<img src=\"//cdn.example/b.png\" width=\"320\" height=\"180\" alt=\"三\">"
            "<img data-original=\"/c.png\" width=\"320\" height=\"180\" alt=\"四\">"
            "<img data-lazy-src=\"d.png#frag\" width=\"320\" height=\"180\" alt=\"五\">"
            "<img src=\"e.png?x=1#frag\" width=\"320\" height=\"180\" alt=\"六\">"
            "<div>后置文字</div>");
        const QList<AgentWebPictures::Found> found = AgentWebPictures::find(html, page);
        QStringList urls;
        for (const auto &item : found) urls.append(item.url.toString(QUrl::FullyEncoded));
        check(urls == QStringList{QStringLiteral("https://img.example/real.png"),
                                  QStringLiteral("https://site.example/dir/pics/a.png"),
                                  QStringLiteral("https://cdn.example/b.png"),
                                  QStringLiteral("https://site.example/c.png"),
                                  QStringLiteral("https://site.example/dir/d.png"),
                                  QStringLiteral("https://site.example/dir/e.png?x=1")},
              "挑图：data-src 优先、相对地址与 // 补全、去掉片段", urls.join(QLatin1Char(' ')));
    }
    {
        // 常见实体照原型解开（&lsaquo; 等），不让它们变成「一段文字」。
        const QList<AgentWebPictures::Found> found = AgentWebPictures::find(
            QStringLiteral("<img src=\"https://img.example/a.png\">"
                           "<div>&lsaquo;&rsaquo; 后面的说明文字 &#8217; &amp; 更多</div>"),
            QUrl(QStringLiteral("https://site.example/p")));
        check(found.size() == 1 &&
                  found.constFirst().words == QStringLiteral("‹› 后面的说明文字 ’ & 更多"),
              "挑图：常见命名实体与数字实体都解开", found.value(0).words);
    }
    {
        // 没有地址、非 http/https、svg、路径词、小图、nav/script/注释里的图都去掉；重复只留第一次。
        const QString html = QStringLiteral(
            "<div>文字文字文字文字</div>"
            "<img alt=\"no url\" width=\"320\" height=\"180\">"
            "<img src=\"data:image/png;base64,AAAA\" width=\"320\" height=\"180\">"
            "<img src=\"https://img.example/f.svg\" width=\"320\" height=\"180\">"
            "<img src=\"https://img.example/logo.png\" width=\"320\" height=\"180\">"
            "<img src=\"https://img.example/my-icon.png\" width=\"320\" height=\"180\">"
            "<img src=\"https://img.example/avatars/u.png\" width=\"320\" height=\"180\">"
            "<img src=\"https://img.example/loading.gif\" width=\"320\" height=\"180\">"
            "<img src=\"https://img.example/qrcode.png\" width=\"320\" height=\"180\">"
            "<img src=\"https://img.example/x/banner.png\" width=\"320\" height=\"180\">"
            "<img src=\"https://img.example/ad/x.png\" width=\"320\" height=\"180\">"
            "<img src=\"https://img.example/ads/x.png\" width=\"320\" height=\"180\">"
            "<img src=\"https://img.example/narrow.png\" width=\"199\" height=\"360\">"
            "<img src=\"https://img.example/short.png\" width=\"640\" height=\"119\">"
            "<img src=\"https://img.example/limit.png\" width=\"200\" height=\"120\">"
            "<img src=\"https://img.example/limit.png\" width=\"400\" height=\"300\">"
            "<img src=\"https://img.example/good.png\" width=\"320\" height=\"180\" alt=\"好图\">"
            "<nav><img src=\"https://img.example/in-nav.png\" width=\"320\" height=\"180\"></nav>"
            "<script>var x='<img src=\"https://img.example/in-script.png\">';</script>"
            "<!-- <img src=\"https://img.example/in-comment.png\"> -->");
        const QList<AgentWebPictures::Found> found = AgentWebPictures::find(html, page);
        QStringList urls;
        for (const auto &item : found) urls.append(item.url.toString(QUrl::FullyEncoded));
        check(urls == QStringList{QStringLiteral("https://img.example/limit.png"),
                                  QStringLiteral("https://img.example/good.png")},
              "挑图：无地址/内嵌/svg/路径词/小图/nav/脚本/注释/重复都去掉", urls.join(QLatin1Char(' ')));
    }
    {
        // 图在前、图在后、判不出三种说明写法，以及 alt 的四种情况。
        const QUrl local(QStringLiteral("https://site.example/p"));
        {
            const QList<AgentWebPictures::Found> found = AgentWebPictures::find(
                QStringLiteral("<div>写在图前面的说明文字</div>"
                               "<img src=\"https://img.example/a.png\" alt=\"放玻璃\">"),
                local);
            check(found.size() == 1 && found.constFirst().words == QStringLiteral("放玻璃 | 写在图前面的说明文字"),
                  "挑图：文字在图前，取前面那一边并带上 alt", found.value(0).words);
        }
        {
            const QList<AgentWebPictures::Found> found = AgentWebPictures::find(
                QStringLiteral("<img src=\"https://img.example/a.png\" alt=\"放床\">"
                               "<div>写在图后面的说明文字</div>"),
                local);
            check(found.size() == 1 && found.constFirst().words == QStringLiteral("放床 | 写在图后面的说明文字"),
                  "挑图：文字在图后，取后面那一边", found.value(0).words);
        }
        {
            const QList<AgentWebPictures::Found> found = AgentWebPictures::find(
                QStringLiteral("text one<div><img src=\"https://img.example/a.png\" alt=\"甲\">"
                               "<img src=\"https://img.example/b.png\"></div>text two"),
                local);
            check(found.size() == 2 &&
                      found.constFirst().words == QStringLiteral("甲 | text one ▣ text two") &&
                      found.at(1).words == QStringLiteral("text one ▣ text two"),
                  "挑图：判不出哪一边时给两边加 ▣", found.value(0).words);
        }
        {
            const QString html = QStringLiteral(
                "<html><head><title>铁傀儡农场</title></head><body>"
                "<div>说明文字足够长甲</div><img src=\"https://img.example/1.png\" alt=\"铁傀儡农场\">"
                "<div>说明文字足够长乙</div><img src=\"https://img.example/2.png\" alt=\"第 3 张\">"
                "<div>说明文字足够长丙</div><img src=\"https://img.example/3.png\" alt=\"真正的说明\">"
                "<div>说明文字足够长丁</div><img src=\"https://img.example/4.png\" alt=\"\">"
                "</body></html>");
            const QList<AgentWebPictures::Found> found = AgentWebPictures::find(html, local);
            check(found.size() == 4 &&
                      !found.at(0).words.contains(QStringLiteral("铁傀儡农场 |")) &&
                      !found.at(1).words.contains(QStringLiteral("第 3 张")) &&
                      found.at(2).words.contains(QStringLiteral("真正的说明 |")) &&
                      !found.at(3).words.startsWith(QStringLiteral("|")),
                  "挑图：alt 与网页标题相同或只是第 N 张时不放", found.value(2).words);
        }
    }
}

void testLimitsAndNumbering() {
    const QUrl page(QStringLiteral("https://www.site.example/page"));
    {
        QString html = QStringLiteral("<div>文字文字文字文字</div>");
        for (int i = 0; i < 20; ++i) {
            html += QStringLiteral("<img src=\"https://img.example/p%1.png\" width=\"320\" height=\"180\" alt=\"图%1\">").arg(i);
        }
        const QList<AgentWebPictures::Found> found = AgentWebPictures::find(html, page);
        check(found.size() == 16, "挑图：每页最多 16 张", QString::number(found.size()));
    }
    {
        FakeTransport transport;
        AgentWebPictures pictures(&transport);
        const QString html = QStringLiteral(
            "<div>文字文字文字文字</div>"
            "<img src=\"https://img.example/same.png\" width=\"320\" height=\"180\">");
        const QStringList first = pictures.list(html, page, 16);
        const QStringList limited = pictures.list(html, page, 5);
        const QStringList second = pictures.list(html, QUrl(QStringLiteral("https://other.example/x")), 16);
        check(first.size() == 1 && first.constFirst().startsWith(
                                       idOf(QUrl(QStringLiteral("https://img.example/same.png"))) +
                                       QStringLiteral(" | ")),
              "编号：图片网址 SHA-1 前 6 位", first.value(0));
        check(limited == first, "编号：list 按 limit 截断");
        check(second.size() == 1 && second.constFirst().left(6) == first.constFirst().left(6),
              "编号：同一网址在不同页编号不变");
        QStringList many;
        for (int i = 0; i < 8; ++i) {
            many.append(QStringLiteral("<img src=\"https://img.example/q%1.png\" width=\"320\" height=\"180\" alt=\"图%1\">").arg(i));
        }
        check(pictures.list(many.join(QString()), page, 3).size() == 3, "编号：list 的 limit 生效");
    }
}

void testFindPerformance() {
    QString html;
    html.reserve(2 * 1024 * 1024 + 2048);
    int index = 0;
    const QString chunk = QStringLiteral(
        "<div class='a'><span>text text <img src='https://img.example/p%1.png' width=320 height=180>"
        "<script>var s='<img src=\"bad\">';<!-- x --><h1>no close<b><i><p>words words "
        "<img data-original='//cdn.example/q%2.jpg' alt='图%1'/><p>still going ");
    while (html.size() < 2 * 1024 * 1024) {
        html += chunk.arg(index, index + 1);
        index += 2;
    }
    QElapsedTimer timer;
    timer.start();
    const QList<AgentWebPictures::Found> found =
        AgentWebPictures::find(html, QUrl(QStringLiteral("https://site.example/")));
    const qint64 elapsed = timer.elapsed();
    check(elapsed < 1000, "挑图：2 MB 标签残缺的网页在 1 秒内跑完",
          QStringLiteral("%1 ms，留下 %2 张").arg(elapsed).arg(found.size()));
}

void testDownload() {
    const QByteArray jpeg = imageBytes(320, 180, "JPG");
    const QByteArray small = imageBytes(100, 100, "PNG");
    const QByteArray wide = imageBytes(2000, 1000, "PNG");
    const QByteArray bomb = oversizedPng(60000, 60000);
    const QUrl page(QStringLiteral("https://www.site.example/guide"));
    const QString imageUrl = QStringLiteral("https://img.example/a.png");

    {
        // .png 后缀里装的是 JPEG：认内容不认后缀；站点取网页主机名，去掉 www.。
        FakeTransport transport;
        transport.respond = [&jpeg](const AgentHttpRequest &) { return reply(200, jpeg, QStringLiteral("image/png")); };
        AgentWebPictures pictures(&transport);
        const QString id = registerOne(&pictures, imageUrl, page);
        QImage image;
        QString site;
        int calls = 0;
        pictures.load(id, [&](const QImage &value, const QString &siteValue) {
            ++calls;
            image = value;
            site = siteValue;
        });
        check(calls == 1 && !image.isNull() && image.size() == QSize(320, 180),
              "下载：.png 里装 JPEG 能解", QStringLiteral("%1x%2").arg(image.width()).arg(image.height()));
        check(site == QStringLiteral("site.example"), "下载：站点取网页主机名并去掉 www.", site);
        check(transport.requests.size() == 1 &&
                  transport.requests.constFirst().headers.constFirst().first == QByteArrayLiteral("Accept") &&
                  transport.requests.constFirst().headers.constFirst().second.contains("image/")
                      && (transport.requests.constFirst().headers.constFirst().second.contains("image/webp") ==
                          ImageDecode::webpAvailable()),
              "下载：按 webp 是否可用决定 Accept",
              QString::fromLatin1(transport.requests.constFirst().headers.constFirst().second));
    }
    {
        // 解码后长边缩到 1600。
        FakeTransport transport;
        transport.respond = [&wide](const AgentHttpRequest &) { return reply(200, wide); };
        AgentWebPictures pictures(&transport);
        const QString id = registerOne(&pictures, imageUrl);
        QImage image;
        pictures.load(id, [&](const QImage &value, const QString &) { image = value; });
        check(image.size() == QSize(1600, 800), "下载：长边缩到 1600",
              QStringLiteral("%1x%2").arg(image.width()).arg(image.height()));
    }
    {
        // 重定向到内网被拒，且不发第二跳。
        FakeTransport transport;
        transport.respond = [&](const AgentHttpRequest &request) {
            return request.url.path() == QStringLiteral("/a.png")
                       ? redirectTo(QStringLiteral("http://192.168.1.10/x.png"))
                       : reply(200, jpeg);
        };
        AgentWebPictures pictures(&transport);
        const QString id = registerOne(&pictures, imageUrl);
        int calls = 0;
        QImage image = QImage(1, 1, QImage::Format_ARGB32);
        pictures.load(id, [&](const QImage &value, const QString &) {
            ++calls;
            image = value;
        });
        check(calls == 1 && image.isNull() && transport.requests.size() == 1,
              "下载：重定向到内网被拒且不发第二跳", QString::number(transport.requests.size()));
    }
    const auto expectEmpty = [&](const char *label, std::function<AgentHttpResponse(const AgentHttpRequest &)> respond) {
        FakeTransport transport;
        transport.respond = std::move(respond);
        AgentWebPictures pictures(&transport);
        const QString id = registerOne(&pictures, imageUrl);
        int calls = 0;
        QImage image = QImage(1, 1, QImage::Format_ARGB32);
        pictures.load(id, [&](const QImage &value, const QString &) {
            ++calls;
            image = value;
        });
        check(calls == 1 && image.isNull(), label);
    };
    expectEmpty("下载：超过 2 MB 给空图", [](const AgentHttpRequest &) {
        return reply(200, QByteArray(2 * 1024 * 1024 + 1, 'x'));
    });
    expectEmpty("下载：返回网页给空图", [](const AgentHttpRequest &) {
        return reply(200, QByteArrayLiteral(" \n\t<html><body>verify</body></html>"));
    });
    expectEmpty("下载：返回 SVG 给空图", [](const AgentHttpRequest &) {
        return reply(200, QByteArrayLiteral("<svg xmlns=\"http://www.w3.org/2000/svg\"></svg>"));
    });
    expectEmpty("下载：声明 6 万×6 万的 PNG 给空图", [&bomb](const AgentHttpRequest &) {
        return reply(200, bomb);
    });
    expectEmpty("下载：100×100 的小图给空图", [&small](const AgentHttpRequest &) {
        return reply(200, small);
    });
    {
        // 未知编号不发请求，回调仍来一次；已知编号失败也只来一次。
        FakeTransport transport;
        transport.respond = [](const AgentHttpRequest &) { return reply(500, {}); };
        AgentWebPictures pictures(&transport);
        int calls = 0;
        QImage image = QImage(1, 1, QImage::Format_ARGB32);
        QString site = QStringLiteral("x");
        pictures.load(QStringLiteral("zzzzzz"), [&](const QImage &value, const QString &siteValue) {
            ++calls;
            image = value;
            site = siteValue;
        });
        check(calls == 1 && image.isNull() && site.isEmpty() && transport.requests.isEmpty(),
              "下载：未知编号不发请求、回调来一次");
        const QString id = registerOne(&pictures, imageUrl);
        calls = 0;
        image = QImage(1, 1, QImage::Format_ARGB32);
        pictures.load(id, [&](const QImage &value, const QString &) {
            ++calls;
            image = value;
        });
        check(calls == 1 && image.isNull() && transport.requests.size() == 1,
              "下载：失败时回调只来一次");
    }
}

void testProbe() {
    const QByteArray small = imageBytes(100, 100, "PNG");
    const QByteArray good = imageBytes(320, 180, "PNG");
    const QUrl page(QStringLiteral("https://www.site.example/guide"));
    const QString html = QStringLiteral(
        "<div>文字文字文字文字</div>"
        "<img src=\"https://img.example/small.png\" width=\"320\" height=\"180\" alt=\"小图\">"
        "<img src=\"https://img.example/good.png\" width=\"320\" height=\"180\" alt=\"好图\">");
    const auto respond = [&](const AgentHttpRequest &request) {
        if (request.url.path() == QStringLiteral("/small.png")) return reply(200, small);
        if (request.url.path() == QStringLiteral("/good.png")) return reply(200, good);
        return reply(200, QByteArrayLiteral("<html>verify</html>"));
    };
    {
        // 小图不算取不到；试取的图不留着，用到时再下一遍。
        FakeTransport transport;
        transport.respond = respond;
        AgentWebPictures pictures(&transport);
        const QStringList rows = pictures.list(html, page, 16);
        check(rows.size() == 2, "试取：一页两张图");
        const QString smallId = idOf(QUrl(QStringLiteral("https://img.example/small.png")));
        const QString goodId = idOf(QUrl(QStringLiteral("https://img.example/good.png")));
        int calls = 0;
        bool probed = false;
        pictures.probe(smallId, 5000, [] { return true; }, [&](bool ok) {
            ++calls;
            probed = ok;
        });
        check(calls == 1 && probed && transport.requests.size() == 1,
              "试取：100×100 的小图也算取得到，只发一次请求");
        QImage image;
        pictures.load(smallId, [&](const QImage &value, const QString &) { image = value; });
        check(transport.requests.size() == 2 && image.isNull(),
              "试取：图不留着，load 再下一遍；小图下载仍给空图");
        calls = 0;
        probed = false;
        pictures.probe(goodId, 5000, [] { return true; }, [&](bool ok) {
            ++calls;
            probed = ok;
        });
        check(calls == 1 && probed, "试取：正常图取得到");
        calls = 0;
        probed = true;
        pictures.probe(QStringLiteral("zzzzzz"), 5000, [] { return true; }, [&](bool ok) {
            ++calls;
            probed = ok;
        });
        check(calls == 1 && !probed, "试取：未知编号不发请求、回调来一次");
    }
    {
        // 返回网页、重定向到内网、警告取消后不再发下一跳。
        FakeTransport transport;
        transport.respond = [](const AgentHttpRequest &request) {
            if (request.url.path() == QStringLiteral("/small.png")) return reply(200, QByteArrayLiteral("<html>verify</html>"));
            return redirectTo(QStringLiteral("http://10.0.0.1/x.png"));
        };
        AgentWebPictures pictures(&transport);
        const QString smallId = idOf(QUrl(QStringLiteral("https://img.example/small.png")));
        const QString goodId = idOf(QUrl(QStringLiteral("https://img.example/good.png")));
        // 需要登记编号（list 只处理这一页的图）。
        pictures.list(html, page, 16);
        transport.requests.clear();
        bool probed = true;
        pictures.probe(smallId, 5000, [] { return true; }, [&](bool ok) { probed = ok; });
        check(!probed && transport.requests.size() == 1, "试取：返回网页时判取不到");
        transport.requests.clear();
        probed = true;
        pictures.probe(goodId, 5000, [] { return true; }, [&](bool ok) { probed = ok; });
        check(!probed && transport.requests.size() == 1,
              "试取：重定向到内网被拒且不发下一跳", QString::number(transport.requests.size()));
    }
}

void testSideFallbacks() {
    const QUrl local(QStringLiteral("https://site.example/p"));
    {
        // 依据一：图在 <figure> 里、带 <figcaption>，说明就用它（旧规则对这张页判不出）。
        const QString html = QStringLiteral(
            "text one<div>"
            "<figure><img src=\"https://img.example/a.png\" width=\"320\" height=\"180\" alt=\"\">"
            "<figcaption>图注甲</figcaption></figure>"
            "<figure><img src=\"https://img.example/b.png\" width=\"320\" height=\"180\" alt=\"\">"
            "<figcaption>图注乙</figcaption></figure>"
            "</div>text two");
        const QList<AgentWebPictures::Found> found = AgentWebPictures::find(html, local);
        check(found.size() == 2 && found.constFirst().words == QStringLiteral("图注甲") &&
                  found.at(1).words == QStringLiteral("图注乙"),
              "挑图：判不出时，<figure> 里带 <figcaption> 的用图注",
              found.isEmpty() ? QString() : found.constFirst().words);
    }
    {
        // 依据一不参与整页判断：带图注的这张不算进指向词，另一张仍按指向词归前面。
        const QString html = QStringLiteral(
            "text one<div>"
            "<figure><img src=\"https://img.example/a.png\" width=\"320\" height=\"180\">"
            "<figcaption>图注甲</figcaption></figure>"
            "<div>第一步，先摆石头，如下图。<div><img src=\"https://img.example/b.png\" width=\"320\" height=\"180\"></div>后面的文字足够长</div>"
            "<div>第二步，再放水，如下图。<div><img src=\"https://img.example/c.png\" width=\"320\" height=\"180\"></div>后面的文字，再长一点</div>"
            "</div>text two");
        const QList<AgentWebPictures::Found> found = AgentWebPictures::find(html, local);
        check(found.size() == 3 && found.constFirst().words == QStringLiteral("图注甲") &&
                  found.at(1).words.contains(QStringLiteral("如下图")) &&
                  found.at(2).words.contains(QStringLiteral("如下图")),
              "挑图：带图注的图不参与整页判断，其余按指向词归前面",
              found.value(0).words + QStringLiteral(" / ") + found.value(1).words);
    }
    {
        // 依据二：图前一句有「下图 / 如下」，整页至少 2 张、没有相反证据 → 归前面。
        const QString html = QStringLiteral(
            "<div>第 1 步，先摆石头，如下图。<div><img src=\"https://img.example/a.png\" width=\"320\" height=\"180\"></div>后面的文字足够长一</div>"
            "<div>第 2 步，再放水，如下图。<div><img src=\"https://img.example/b.png\" width=\"320\" height=\"180\"></div>后面的文字足够长二</div>");
        const QList<AgentWebPictures::Found> found = AgentWebPictures::find(html, local);
        check(found.size() == 2 && found.constFirst().words.contains(QStringLiteral("如下图")) &&
                  found.at(1).words.contains(QStringLiteral("如下图")) &&
                  !found.constFirst().words.contains(QStringLiteral("▣")),
              "挑图：图前一句写着「如下图」的页归前面",
              found.isEmpty() ? QString() : found.constFirst().words);
    }
    {
        // 图后一句写着「上图」「above」不算证据，仍给两边。
        const QString html = QStringLiteral(
            "<div>前面的文字足够长一<div><img src=\"https://img.example/a.png\" width=\"320\" height=\"180\"></div>上图是刚摆好的样子。</div>"
            "<div>前面的文字足够长二<div><img src=\"https://img.example/b.png\" width=\"320\" height=\"180\"></div>above is what we just built.</div>");
        const QList<AgentWebPictures::Found> found = AgentWebPictures::find(html, local);
        check(found.size() == 2 && found.constFirst().words.contains(QStringLiteral("▣")) &&
                  found.at(1).words.contains(QStringLiteral("▣")),
              "挑图：图后一句写着「上图」的页仍给两边",
              found.isEmpty() ? QString() : found.constFirst().words);
    }
    {
        // 英文的 below 在说方块位置（place a hopper below the chest），不算指向下方的话，仍给两边。
        const QString html = QStringLiteral(
            "<div>第 1 步，Place a hopper below the chest.<div><img src=\"https://img.example/a.png\" width=\"320\" height=\"180\"></div>后面的文字足够长一</div>"
            "<div>第 2 步，Place a hopper below the chest.<div><img src=\"https://img.example/b.png\" width=\"320\" height=\"180\"></div>后面的文字足够长二</div>");
        const QList<AgentWebPictures::Found> found = AgentWebPictures::find(html, local);
        check(found.size() == 2 && found.constFirst().words.contains(QStringLiteral("▣")) &&
                  found.at(1).words.contains(QStringLiteral("▣")),
              "挑图：英文 below 说的是方块位置时不算指向词，仍给两边",
              found.isEmpty() ? QString() : found.constFirst().words);
    }
    {
        // 英文说图的写法（as shown below）算指向下方：至少 2 张、没有相反证据 → 归前面。
        const QString html = QStringLiteral(
            "<div>第 1 步，先摆石头，as shown below.<div><img src=\"https://img.example/a.png\" width=\"320\" height=\"180\"></div>后面的文字足够长一</div>"
            "<div>第 2 步，再放水，as shown below.<div><img src=\"https://img.example/b.png\" width=\"320\" height=\"180\"></div>后面的文字足够长二</div>");
        const QList<AgentWebPictures::Found> found = AgentWebPictures::find(html, local);
        check(found.size() == 2 && found.constFirst().words.contains(QStringLiteral("as shown below")) &&
                  found.at(1).words.contains(QStringLiteral("as shown below")) &&
                  !found.constFirst().words.contains(QStringLiteral("▣")),
              "挑图：图前一句写着「as shown below」的页归前面",
              found.isEmpty() ? QString() : found.constFirst().words);
    }
    {
        // 只写「如图」的不算；写成「如图朝向」也仍然不算，仍给两边。
        const QString html = QStringLiteral(
            "<div>第 1 步，按如图摆放。<div><img src=\"https://img.example/a.png\" width=\"320\" height=\"180\"></div>后面的文字足够长一</div>"
            "<div>第 2 步，中间坑的末端放两个如图朝向的漏斗。<div><img src=\"https://img.example/b.png\" width=\"320\" height=\"180\"></div>后面的文字足够长二</div>");
        const QList<AgentWebPictures::Found> found = AgentWebPictures::find(html, local);
        check(found.size() == 2 && found.constFirst().words.contains(QStringLiteral("▣")) &&
                  found.at(1).words.contains(QStringLiteral("▣")),
              "挑图：只写「如图」不算指向词，仍给两边",
              found.isEmpty() ? QString() : found.constFirst().words);
    }
    {
        // 指向词有相反证据（几张说前面、几张说后面）时不给结论，仍给两边。
        const QString html = QStringLiteral(
            "<div>第 1 步，如下图。<div><img src=\"https://img.example/a.png\" width=\"320\" height=\"180\"></div>后面的文字足够长一</div>"
            "<div>第 2 步，如下图。<div><img src=\"https://img.example/b.png\" width=\"320\" height=\"180\"></div>后面的文字足够长二</div>"
            "<div>第 3 步，上图在下面。<div><img src=\"https://img.example/c.png\" width=\"320\" height=\"180\"></div>后面的文字足够长三</div>"
            "<div>第 4 步，上图在上面。<div><img src=\"https://img.example/d.png\" width=\"320\" height=\"180\"></div>后面的文字足够长四</div>");
        const QList<AgentWebPictures::Found> found = AgentWebPictures::find(html, local);
        check(found.size() == 4 && found.constFirst().words.contains(QStringLiteral("▣")),
              "挑图：指向词证据互相矛盾时仍给两边", found.isEmpty() ? QString() : found.constFirst().words);
    }
    {
        // 依据三：图紧跟在小标题后面 → 归后面；至少 2 张、至少是另一边的两倍。
        const QString html = QStringLiteral(
            "<h2>小标题一</h2><div><img src=\"https://img.example/a.png\" width=\"320\" height=\"180\"></div><div>后面的文字足够长一</div>"
            "<h2>小标题二</h2><div><img src=\"https://img.example/b.png\" width=\"320\" height=\"180\"></div><div>后面的文字足够长二</div>");
        const QList<AgentWebPictures::Found> found = AgentWebPictures::find(html, local);
        check(found.size() == 2 &&
                  found.constFirst().words.startsWith(QStringLiteral("后面的文字足够长一")) &&
                  found.at(1).words.startsWith(QStringLiteral("后面的文字足够长二")) &&
                  !found.constFirst().words.contains(QStringLiteral("▣")),
              "挑图：图紧跟在小标题后面的页归后面",
              found.isEmpty() ? QString() : found.constFirst().words);
    }
    {
        // 依据三：图后面紧接着下一个小标题 → 归前面。
        const QString html = QStringLiteral(
            "<div>前面的文字足够长一</div><div><img src=\"https://img.example/a.png\" width=\"320\" height=\"180\"></div><h2>小标题甲</h2><div>后面的文字足够长甲</div>"
            "<div>前面的文字足够长二</div><div><img src=\"https://img.example/b.png\" width=\"320\" height=\"180\"></div><h2>小标题乙</h2><div>后面的文字足够长乙</div>");
        const QList<AgentWebPictures::Found> found = AgentWebPictures::find(html, local);
        check(found.size() == 2 &&
                  found.constFirst().words.endsWith(QStringLiteral("前面的文字足够长一")) &&
                  found.at(1).words.endsWith(QStringLiteral("前面的文字足够长二")) &&
                  !found.constFirst().words.contains(QStringLiteral("▣")),
              "挑图：图后面紧接着下一个小标题的页归前面",
              found.isEmpty() ? QString() : found.constFirst().words);
    }
    {
        // 小标题证据一边各半（不是两倍）时不给结论，仍给两边。
        const QString html = QStringLiteral(
            "<h2>小标题一</h2><div><img src=\"https://img.example/a.png\" width=\"320\" height=\"180\"></div><div>后面的文字足够长一</div>"
            "<h2>小标题二</h2><div><img src=\"https://img.example/b.png\" width=\"320\" height=\"180\"></div><div>后面的文字足够长二</div>"
            "<div>前面的文字足够长三</div><div><img src=\"https://img.example/c.png\" width=\"320\" height=\"180\"></div><h2>小标题丙</h2><div>后面的文字足够长丙</div>"
            "<div>前面的文字足够长四</div><div><img src=\"https://img.example/d.png\" width=\"320\" height=\"180\"></div><h2>小标题丁</h2><div>后面的文字足够长丁</div>");
        const QList<AgentWebPictures::Found> found = AgentWebPictures::find(html, local);
        check(found.size() == 4 && found.constFirst().words.contains(QStringLiteral("▣")),
              "挑图：小标题证据两边扯平时仍给两边", found.isEmpty() ? QString() : found.constFirst().words);
    }
    {
        // 原来判得出的网页，结果一个字不许变（哪怕图前那句写着「如下图」）。
        const QString html = QStringLiteral(
            "<div>第一步，如下图。</div><div><img src=\"https://img.example/a.png\" width=\"320\" height=\"180\"></div>后面的文字足够长甲"
            "<div>第二步，如下图。</div><div><img src=\"https://img.example/b.png\" width=\"320\" height=\"180\"></div>后面的文字足够长乙");
        const QList<AgentWebPictures::Found> found = AgentWebPictures::find(html, local);
        check(found.size() == 2 &&
                  found.constFirst().words.startsWith(QStringLiteral("后面的文字足够长甲")) &&
                  found.at(1).words.startsWith(QStringLiteral("后面的文字足够长乙")) &&
                  !found.constFirst().words.startsWith(QStringLiteral("第一步")),
              "挑图：原来判得出的网页结果不变", found.isEmpty() ? QString() : found.constFirst().words);
    }
    {
        // 同一页里说明一模一样的几张图只留最后一张，留下的按它自己的先后。
        const QString html = QStringLiteral(
            "<div>文字足够长的说明</div>"
            "<img src=\"https://img.example/a.png\" width=\"320\" height=\"180\">"
            "<img src=\"https://img.example/b.png\" width=\"320\" height=\"180\">"
            "<img src=\"https://img.example/c.png\" width=\"320\" height=\"180\">"
            "<div>后面的文字足够长</div>");
        const QList<AgentWebPictures::Found> found = AgentWebPictures::find(html, local);
        check(found.size() == 1 &&
                  found.constFirst().url.toString() == QStringLiteral("https://img.example/c.png"),
              "挑图：说明一模一样的几张图只留最后一张",
              found.isEmpty() ? QString() : found.constFirst().url.toString());
    }
    {
        const QString html = QStringLiteral(
            "<div>前面文字足够长</div>"
            "<img src=\"https://img.example/a.png\" width=\"320\" height=\"180\" alt=\"甲\">"
            "<img src=\"https://img.example/b.png\" width=\"320\" height=\"180\" alt=\"乙\">"
            "<img src=\"https://img.example/c.png\" width=\"320\" height=\"180\" alt=\"甲\">"
            "<div>后面文字足够长</div>");
        const QList<AgentWebPictures::Found> found = AgentWebPictures::find(html, local);
        check(found.size() == 2 &&
                  found.constFirst().url.toString() == QStringLiteral("https://img.example/b.png") &&
                  found.at(1).url.toString() == QStringLiteral("https://img.example/c.png"),
              "挑图：重复的图删掉后按留下来的位置先后排",
              found.isEmpty() ? QString() : found.constFirst().url.toString());
    }
}

}  // namespace

void runAgentWebPicturesTests() {
    testFind();
    testLimitsAndNumbering();
    testFindPerformance();
    testDownload();
    testProbe();
    testSideFallbacks();
}
