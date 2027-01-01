#include "Support.hpp"

#include "net/RequestBudget.hpp"

#include <QImage>
#include <QPixmap>
#include <QUrlQuery>

// ---------------------------------------------------------------------------
// ZI. 资源商店那几发也走共享的 Control 额度
//
// 这一节要证的是**接线**，不是 `ControlGet` 那一层的行为（排队、截止、删作业的语义已在
// PH6 / T8 / RequestBudgetChecks 里逐条钉过）。所以每条只量四件事：额度占满时一个字节都
// 不发、也不回调；名额回来就照常发出并收尾；收尾后不残留租约；换掉/删掉的那一发不会
// 事后偷偷发出去。
//
// 夹具是本机一个真实 TCP 端口 —— ResourceStore 的地址全部由 override 指过来，
// 一个字节都不碰外网。
// ---------------------------------------------------------------------------

namespace {

// 保留生产地址选择逻辑，发出前把请求转到回环夹具。
class PackMirrorNetwork final : public QNetworkAccessManager {
public:
    PackMirrorNetwork(QObject *parent, const QString &base) : QNetworkAccessManager(parent), m_base(base) {}
protected:
    QNetworkReply *createRequest(Operation operation, const QNetworkRequest &request, QIODevice *body) override {
        QNetworkRequest local = request;
        QUrl target(m_base);
        target.setPath(request.url().path());
        target.setQuery(request.url().query());
        local.setUrl(target);
        return QNetworkAccessManager::createRequest(operation, local, body);
    }
private:
    QString m_base;
};

/// 假接口：`search` / `versions` / `projects`(POST) / 图标四条路都接在同一个端口上。
class FakeStoreApi {
public:
    bool start() {
        if (!m_server.listen(QHostAddress::LocalHost)) {
            return false;
        }
        QObject::connect(&m_server, &QTcpServer::newConnection, &m_server, [this] {
            while (auto *socket = m_server.nextPendingConnection()) {
                QObject::connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
                // 一个请求可能分好几次到（POST 尤其如此）：攒够"头 + Content-Length"再答。
                QObject::connect(socket, &QTcpSocket::readyRead, socket, [this, socket] {
                    if (socket->property("answered").toBool()) {
                        socket->readAll();  // 已经答过了，剩下的字节丢掉
                        return;
                    }
                    QByteArray buffer = socket->property("buffer").toByteArray();
                    buffer += socket->readAll();
                    socket->setProperty("buffer", buffer);
                    const qsizetype headerEnd = buffer.indexOf("\r\n\r\n");
                    if (headerEnd < 0) {
                        return;
                    }
                    int contentLength = 0;
                    const QList<QByteArray> headLines = buffer.left(headerEnd).split('\n');
                    for (const QByteArray &line : headLines) {
                        const QByteArray trimmed = line.trimmed();
                        if (trimmed.toLower().startsWith("content-length:")) {
                            contentLength = trimmed.mid(int(qstrlen("content-length:"))).trimmed().toInt();
                        }
                    }
                    if (buffer.size() < headerEnd + 4 + contentLength) {
                        return;
                    }
                    socket->setProperty("answered", true);
                    answer(socket, buffer.left(headerEnd),
                           buffer.mid(headerEnd + 4, contentLength));
                });
            }
        });
        return true;
    }

    QString base() const {
        return QStringLiteral("http://127.0.0.1:%1").arg(m_server.serverPort());
    }
    /// CurseForge 那份接口根：**到 `/v1` 为止**（见 ModpackImport::curseForgeApiBase 那段，
    /// 调用点只往后接 `/mods/search` 之类）。
    QString cfBase() const { return base() + QStringLiteral("/v1"); }
    QString url(const QString &path) const { return base() + path; }

    /// 收到过的请求首行（`GET /v1/mods/search?...` 这样），按到达顺序。
    const QList<QByteArray> &requests() const { return m_requestLines; }
    QList<QByteArray> matching(const QByteArray &needle) const {
        QList<QByteArray> found;
        for (const QByteArray &line : m_requestLines) {
            if (line.contains(needle)) {
                found.append(line);
            }
        }
        return found;
    }
    QByteArray lastPostBody() const { return m_postBodies.isEmpty() ? QByteArray() : m_postBodies.last(); }
    void failNext(const QByteArray &path, int count = 1) { m_closeOnce[path] = count; }
    void setNotFound(const QByteArray &path) { m_notFound = path; }
    void clear() {
        m_requestLines.clear();
        m_postBodies.clear();
    }

    QByteArray searchBody = QByteArrayLiteral(
        "{\"data\":[{\"id\":1546263,\"name\":\"Arizona\",\"slug\":\"arizona\","
        "\"summary\":\"一句简介\",\"downloadCount\":642,"
        "\"authors\":[{\"name\":\"birdmuncher\"}],\"categories\":[{\"name\":\"Technology\"}],"
        "\"latestFilesIndexes\":[{\"gameVersion\":\"1.21.1\",\"modLoader\":4}],"
        "\"logo\":{\"thumbnailUrl\":\"https://media.forgecdn.net/a_256.png\","
        "\"url\":\"https://media.forgecdn.net/a.png\"}}],"
        "\"pagination\":{\"index\":0,\"pageSize\":20,\"resultCount\":1,\"totalCount\":1}}");
    QByteArray versionsBody = QByteArrayLiteral(
        "{\"data\":[{\"id\":8964987,\"displayName\":\"1.0 for Fabric 1.21.1\","
        "\"fileName\":\"arizona-1.0.jar\",\"fileLength\":1234,\"releaseType\":2,"
        "\"fileDate\":\"2026-09-20T20:00:41Z\",\"downloadUrl\":\"https://edge.forgecdn.net/a.jar\","
        "\"gameVersions\":[\"1.21\",\"1.21.1\",\"Client\"],"
        "\"hashes\":[{\"value\":\"da39a3ee5e6b4b0d3255bfef95601890afd80709\",\"algo\":1}]}]}");
    QByteArray projectsBody = QByteArrayLiteral(
        "{\"data\":[{\"id\":1546263,\"name\":\"Arizona\",\"slug\":\"arizona\","
        "\"summary\":\"一句简介\",\"logo\":{\"url\":\"https://media.forgecdn.net/a.png\"}}]}");
    QByteArray iconBody;
    QHash<int, QByteArray> versionPages;
    int holdVersionRequests = 0;
    bool rejectLargePage = false;

private:
    void answer(QTcpSocket *socket, const QByteArray &head, const QByteArray &body) {
        const QList<QByteArray> firstLine = head.left(head.indexOf("\r\n")).split(' ');
        const QByteArray method = firstLine.value(0);
        const QByteArray target = firstLine.value(1);
        // 没有 `?` 的时候 `left(-1)` 回的是**空**串（不是整串）—— 少了这一行，凡是
        // 不带查询串的那几发（POST /v1/mods、/icon.png）都会落进 404 分支。
        const qsizetype queryAt = target.indexOf('?');
        const QByteArray path = queryAt < 0 ? target : target.left(queryAt);
        m_requestLines.append(method + ' ' + target);
        if (method == "POST") {
            m_postBodies.append(body);
        }

        int status = 200;
        QByteArray payload = QByteArrayLiteral("{}");
        if (m_closeOnce.value(path) > 0) {
            m_closeOnce[path] -= 1;
            socket->abort();
            return;
        }
        if (!m_notFound.isEmpty() && path == m_notFound) {
            status = 404;
        } else if (path == "/v1/mods/search") {
            payload = searchBody;
        } else if (path == "/v1/mods") {
            payload = projectsBody;
        } else if (path.endsWith("/files")) {
            if (rejectLargePage && target.contains("pageSize=200")) status = 400;
            if (holdVersionRequests > 0) {
                --holdVersionRequests;
                return;
            }
            const auto index = QUrlQuery(QUrl::fromEncoded(target)).queryItemValue(QStringLiteral("index"));
            payload = versionPages.isEmpty() ? versionsBody
                                             : versionPages.value(index.toInt(), QByteArrayLiteral("{\"data\":[]}"));
        } else if (path == "/icon.png") {
            payload = iconBody;
        } else {
            status = 404;
        }
        socket->write("HTTP/1.1 " + QByteArray::number(status) + (status == 200 ? " OK" : " Not Found") +
                      "\r\nContent-Length: " + QByteArray::number(payload.size()) +
                      "\r\nConnection: close\r\n\r\n");
        socket->write(payload);
        socket->disconnectFromHost();
    }

    QTcpServer m_server;
    QList<QByteArray> m_requestLines;
    QList<QByteArray> m_postBodies;
    QHash<QByteArray, int> m_closeOnce;
    QByteArray m_notFound;
};

} // namespace

void runResourceStoreBudgetTests() {
    FakeStoreApi api;
    check(api.start(), "ZI 本地假接口起来了");

    // 一张真能解码的 PNG（图标那条路要过真解码，不是只看文件头）。
    api.iconBody = solidPngBytes(QColor(0x40, 0x80, 0xC0));
    check(!api.iconBody.isEmpty(), "ZI 那一张图标字节造出来了",
          QString::number(api.iconBody.size()));
    check(!ImageDecode::decode(api.iconBody).isNull(),
          "ZI 这张图标在本进程里解得开（解不开的话下面那条量的是另一条分支）",
          QImageReader::supportedImageFormats().join(QByteArrayLiteral(",")));

    ResourceStore store;
    store.setCurseForgeApiBaseOverride(api.cfBase());

    const auto pump = [](int ms) {
        QEventLoop loop;
        QTimer::singleShot(ms, &loop, &QEventLoop::quit);
        loop.exec();
    };
    const auto pumpUntil = [&](auto done, int ms) {
        QElapsedTimer clock;
        clock.start();
        while (!done() && clock.elapsed() < ms) {
            pump(20);
        }
        return done();
    };
    const auto fillControlLane = [] {
        QList<RequestBudget::Lease> holds;
        while (auto lease = RequestBudget::tryAcquire(RequestBudget::Lane::Control)) {
            holds.append(lease);
        }
        return holds;
    };
    const int baseline = RequestBudget::snapshot().control;

    // ---- ZI1 搜索：额度占满只排队，名额回来照常发出并收尾 ---------------------
    {
        const QString key = ResourceCatalog::searchRequestKey(
            ResourceCatalog::Kind::Mod, ResourceCatalog::Source::CurseForge);
        bool got = false;
        ResourceCatalog::SearchResult found;
        const QMetaObject::Connection finishedConnection =
            QObject::connect(&store, &ResourceStore::searchFinished, &store,
                         [&](const QString &finished, const ResourceCatalog::SearchResult &result) {
                             if (finished != key) {
                                 return;
                             }
                             got = true;
                             found = result;
                         });

        auto holds = fillControlLane();
        store.search(key, ResourceCatalog::Kind::Mod, ResourceCatalog::Source::CurseForge,
                     QStringLiteral("jei"), QStringLiteral("1.21.1"), QStringLiteral("1"),
                     QString());
        pump(150);
        check(api.matching("/v1/mods/search").isEmpty() && !got,
              "ZI1 额度占满时搜索只排队：一个字节都没发、也不回调");
        holds.clear();
        // 先等（`pumpUntil` 有副作用），再把判据和那句话拼出来 —— 写在同一个 `check()`
        // 的实参里的话，编译器**从右往左**求值，那句详情量的是"还没等"的那一瞬间。
        const bool arrived = pumpUntil([&] { return got; }, 2000);
        check(arrived && api.matching("/v1/mods/search").size() == 1 &&
                  found.hits.size() == 1 && found.problem.isEmpty(),
              "ZI1 名额回来就发出去，搜索结果照常到达",
              QStringLiteral("hits=%1 发出=%2 问题=%3")
                  .arg(found.hits.size())
                  .arg(api.matching("/v1/mods/search").size())
                  .arg(found.problem));
        // ★ 这一条**必须断**：lambda 按引用抓着这一节里的 `got` / `found`，而 ZI4 用的是
        // **同一个请求键** —— 还挂着的话，那一发回来会往已经退栈的 `found` 上赋值。
        // 实测就是这样偶发 0xC0000005（gdb 栈：`QString::operator=` ← 这个 lambda），
        // 而且只在整轮里碰运气，单跑多半看不出来。
        QObject::disconnect(finishedConnection);
    }

    // ---- ZI2 有正文的那一发（CurseForge 的 `POST /mods`）也进同一个额度 ----------
    //
    // 这条同时钉住"作业里发的确实是**带正文的 POST**"：ControlGet 只做 GET 的话，这一发
    // 要么发不出去、要么出去的是一个没有号表的空请求 —— 两种在这里都会红。
    {
        api.clear();
        const QString key = ResourceCatalog::projectsRequestKey(
            QStringList{QStringLiteral("1546263")}, ResourceCatalog::Source::CurseForge);
        bool got = false;
        QList<ResourceCatalog::Hit> hits;
        QString problem;
        const QMetaObject::Connection finishedConnection =
            QObject::connect(&store, &ResourceStore::projectsFinished, &store,
                         [&](const QString &finished, const QList<ResourceCatalog::Hit> &answer,
                             const QString &why) {
                             if (finished != key) {
                                 return;
                             }
                             got = true;
                             hits = answer;
                             problem = why;
                         });

        auto holds = fillControlLane();
        store.fetchProjects(key, QStringList{QStringLiteral("1546263")},
                            ResourceCatalog::Source::CurseForge);
        pump(150);
        check(api.matching("/v1/mods").isEmpty() && !got,
              "ZI2 额度占满时 POST 那一发也只排队");
        holds.clear();
        const bool arrived = pumpUntil([&] { return got; }, 2000);
        const QList<QByteArray> posts = api.matching("POST /v1/mods");
        check(arrived && posts.size() == 1 && hits.size() == 1 && problem.isEmpty(),
              "ZI2 名额回来就出发，项目信息照常回来",
              problem.isEmpty() ? QStringLiteral("收到：%1").arg(QString::fromUtf8(posts.value(0)))
                                : problem);
        check(!api.lastPostBody().isEmpty() && api.lastPostBody().contains("modIds"),
              "ZI2 出发的是**带正文的 POST**（号表在正文里，不是空请求）",
              QString::fromUtf8(api.lastPostBody()));
        // 同一个理由（见 ZI1 那条 NOTE）：这一节退掉之后 lambda 抓着的引用就没了。
        QObject::disconnect(finishedConnection);
    }

    // ---- ZI3 图标那一发 -------------------------------------------------------
    {
        api.clear();
        ResourceCatalog::Hit hit;
        hit.projectId = QStringLiteral("999001");
        hit.source = ResourceCatalog::Source::CurseForge;
        hit.iconUrl = api.url(QStringLiteral("/icon.png"));
        const QString iconId = hit.iconCacheId();
        ResourceStore::dropIconFromCache(iconId);
        bool got = false;
        const QMetaObject::Connection readyConnection =
            QObject::connect(&store, &ResourceStore::iconReady, &store,
                         [&](const QString &ready, const QPixmap &) {
                             if (ready == iconId) {
                                 got = true;
                             }
                         });

        auto holds = fillControlLane();
        store.requestIcon(hit);
        pump(150);
        check(api.matching("/icon.png").isEmpty() && !got,
              "ZI3 额度占满时图标那一发也只排队");
        holds.clear();
        // NOTE: 这一发收尾时那个 `QPixmap` 在**本进程里必是空的** —— 这个验证程序是
        // `QCoreApplication`，而 `QPixmap` 要先有 `QGuiApplication`（上面那条
        // `ImageDecode::decode()` 已经证明字节本身解得开，真解码那条路归 mw_check 的 ZB8）。
        // 所以这里量的是"发出去了、也回了"，不是"画得出来"。
        const bool arrived = pumpUntil([&] { return got; }, 2000);
        check(arrived && api.matching("/icon.png").size() == 1,
              "ZI3 名额回来就下图标、收尾回一次",
              QString::fromUtf8(api.requests().join(QByteArrayLiteral(" | "))));
        ResourceStore::dropIconFromCache(iconId);
        // 同一个理由（见 ZI1 那条 NOTE）：这一节退掉之后 lambda 抓着的 `got` 就没了。
        QObject::disconnect(readyConnection);
    }

    // ---- ZI4 同一个请求键上换了一发：旧的删掉 ⇒ 只发一次、只回一次 --------------
    {
        api.clear();
        const QString key = ResourceCatalog::searchRequestKey(
            ResourceCatalog::Kind::Mod, ResourceCatalog::Source::CurseForge);
        int answers = 0;
        const QMetaObject::Connection finishedConnection =
            QObject::connect(&store, &ResourceStore::searchFinished, &store,
                         [&](const QString &finished, const ResourceCatalog::SearchResult &) {
                             if (finished == key) {
                                 ++answers;
                             }
                         });

        auto holds = fillControlLane();
        store.search(key, ResourceCatalog::Kind::Mod, ResourceCatalog::Source::CurseForge,
                     QStringLiteral("jei"), QString(), QString(), QString());
        pump(50);
        store.search(key, ResourceCatalog::Kind::Mod, ResourceCatalog::Source::CurseForge,
                     QStringLiteral("jei"), QString(), QString(), QString());
        pump(50);
        holds.clear();
        pump(400);
        check(api.matching("/v1/mods/search").size() == 1 && answers == 1,
              "ZI4 同一格上换了一发 ⇒ 排队的旧作业被删掉，只发一次、只回一次",
              QStringLiteral("发=%1 回=%2")
                  .arg(api.matching("/v1/mods/search").size())
                  .arg(answers));
        // 同一个理由（见 ZI1 那条 NOTE）：这一节退掉之后 lambda 抓着的 `answers` 就没了。
        QObject::disconnect(finishedConnection);
    }

    // ---- ZI5 排队中的作业跟着对象一起删掉：名额腾出来也不发、租约不残留 ----------
    {
        api.clear();
        const QString key = ResourceCatalog::searchRequestKey(
            ResourceCatalog::Kind::Mod, ResourceCatalog::Source::CurseForge);
        auto holds = fillControlLane();
        {
            ResourceStore doomed;
            doomed.setCurseForgeApiBaseOverride(api.cfBase());
            doomed.search(key, ResourceCatalog::Kind::Mod, ResourceCatalog::Source::CurseForge,
                          QStringLiteral("jei"), QString(), QString(), QString());
            pump(100);
        }
        holds.clear();
        pump(300);
        check(api.matching("/v1/mods/search").isEmpty() &&
                  RequestBudget::snapshot().control == baseline,
              "★★ ZI5 排队中的那一发跟着对象一起删掉 ⇒ 名额腾出来也不发、租约不残留",
              QStringLiteral("发=%1 租约=%2")
                  .arg(api.matching("/v1/mods/search").size())
                  .arg(RequestBudget::snapshot().control));
    }

    // ---- ZI6 瞬时断连（Connection closed）在整项截止内重试，404 不重试 ------
    {
        api.clear();
        const QByteArray versionsPath = QByteArrayLiteral("/v1/mods/1380105/files");
        api.failNext(versionsPath);
        const QString key = ResourceCatalog::versionsRequestKey(
            QStringLiteral("1380105"), QStringLiteral("1.20.1"), QStringLiteral("1"),
            ResourceCatalog::Source::CurseForge);
        bool got = false;
        QString problem;
        QList<ResourceCatalog::VersionEntry> versions;
        const QMetaObject::Connection finishedConnection =
            QObject::connect(&store, &ResourceStore::versionsFinished, &store,
                             [&](const QString &finished,
                                 const QList<ResourceCatalog::VersionEntry> &answer,
                                 const QString &why, int) {
                                 if (finished != key) return;
                                 got = true;
                                 versions = answer;
                                 problem = why;
                             });
        store.fetchVersions(key, QStringLiteral("1380105"),
                            ResourceCatalog::Source::CurseForge, QStringLiteral("1.20.1"),
                            QStringLiteral("1"));
        const bool completed = pumpUntil([&] { return got; }, 3000);
        check(completed && problem.isEmpty() && versions.size() == 1 &&
                  api.matching(versionsPath).size() == 2,
              "ZI6 版本列表首连被对端关闭后自动重试，第二次成功",
              QStringLiteral("completed=%1 problem=%2 requests=%3")
                  .arg(completed)
                  .arg(problem)
                  .arg(api.matching(versionsPath).size()));
        QObject::disconnect(finishedConnection);
    }
    {
        api.clear();
        const QByteArray missingPath = QByteArrayLiteral("/v1/mods/999999/files");
        api.setNotFound(missingPath);
        const QString key = ResourceCatalog::versionsRequestKey(
            QStringLiteral("999999"), QStringLiteral("1.20.1"), QStringLiteral("1"),
            ResourceCatalog::Source::CurseForge);
        bool got = false;
        QString problem;
        const QMetaObject::Connection finishedConnection =
            QObject::connect(&store, &ResourceStore::versionsFinished, &store,
                             [&](const QString &finished,
                                 const QList<ResourceCatalog::VersionEntry> &,
                                 const QString &why, int) {
                                 if (finished != key) return;
                                 got = true;
                                 problem = why;
                             });
        store.fetchVersions(key, QStringLiteral("999999"),
                            ResourceCatalog::Source::CurseForge, QStringLiteral("1.20.1"),
                            QStringLiteral("1"));
        const bool completed = pumpUntil([&] { return got; }, 2000);
        check(completed && !problem.isEmpty() && problem.contains(QStringLiteral("404")) &&
                  api.matching(missingPath).size() == 1,
              "ZI6b 404 不重试，仍回原错误",
              QStringLiteral("completed=%1 requests=%2 problem=%3")
                  .arg(completed)
                  .arg(api.matching(missingPath).size())
                  .arg(problem));
        QObject::disconnect(finishedConnection);
        api.setNotFound(QByteArray());
    }

    {
        api.clear();
        // 首屏混有服务端包，下一页才有它对应的客户端。平台也可能把请求的每页 50 项缩至 2 项。
        api.versionPages.insert(0, QByteArrayLiteral(R"({"data":[
          {"id":100,"fileDate":"2025-01-01T00:00:00Z","gameVersions":["1.20.1"]},
          {"id":201,"isServerPack":true,"parentProjectFileId":200,"fileName":"server.zip"}
        ],"pagination":{"index":0,"pageSize":2,"resultCount":2,"totalCount":4}})"));
        api.versionPages.insert(2, QByteArrayLiteral(R"({"data":[
          {"id":200,"fileDate":"2026-12-23T00:00:00Z","gameVersions":["26.4","26.4.1"]},
          {"id":101,"fileDate":"2026-06-01T00:00:00Z","gameVersions":["26.2"]}
        ],"pagination":{"index":2,"pageSize":2,"resultCount":2,"totalCount":4}})"));
        const auto source = ResourceCatalog::Source::CurseForge;
        const QString project = QStringLiteral("1380105");
        const auto key = ResourceCatalog::versionsRequestKey(project, {}, {}, source);
        QList<ResourceCatalog::VersionEntry> versions;
        int replies = 0;
        QString problem;
        const auto connection = QObject::connect(&store, &ResourceStore::versionsFinished, &store,
            [&](const QString &finished, const QList<ResourceCatalog::VersionEntry> &answer,
                const QString &why, int) {
                if (finished != key) return;
                ++replies;
                versions = answer;
                problem = why;
            });
        store.fetchVersions(key, project, source, {}, {}, true);
        const bool completed = pumpUntil([&] { return replies > 0; }, 5000);
        const auto requests = api.matching("/v1/mods/1380105/files");
        check(completed && replies == 1 && problem.isEmpty() && requests.size() == 2 &&
                  requests.first().contains("index=0") && requests.last().contains("index=2"),
              "ZI6c CurseForge 按接口原始文件数翻页，末页刚好装满时不多取一页", problem);
        check(versions.size() == 3 && versions.first().id == QStringLiteral("200") &&
                  versions.first().serverPack.fileId == QStringLiteral("201") &&
                  versions.first().serverPack.file.filename == QStringLiteral("server.zip") &&
                  versions.last().id == QStringLiteral("100"),
              "ZI6c 各页合并后匹配跨页服务端包，按发布时间排列客户端文件");

        api.clear();
        api.versionPages.clear();
        QJsonArray files;
        for (int i = 1; i < 50; ++i) files.append(QJsonObject{{QStringLiteral("id"), i}});
        files.append(QJsonObject{{QStringLiteral("id"), 50}, {QStringLiteral("isServerPack"), true}});
        api.versionPages.insert(0, QJsonDocument(QJsonObject{{QStringLiteral("data"), files}}).toJson());
        api.versionPages.insert(50, QByteArrayLiteral(R"({"data":[{"id":51}]})"));
        store.fetchVersions(key, project, source, {}, {}, true);
        const bool fallback = pumpUntil([&] { return replies == 2; }, 5000);
        const auto rawRequests = api.matching("/v1/mods/1380105/files");
        check(fallback && problem.isEmpty() && rawRequests.size() == 2 &&
                  rawRequests.last().contains("index=50") && versions.size() == 50,
              "ZI6d 无分页信息时按原始满页续取，服务端包不占客户端行", problem);

        api.clear();
        api.versionPages.clear();
        api.versionPages.insert(0, QByteArrayLiteral(R"({"data":[{"id":1}],"pagination":{"totalCount":2}})"));
        store.fetchVersions(key, project, source, {}, {}, true);
        const bool incomplete = pumpUntil([&] { return replies == 3; }, 5000);
        check(incomplete && !problem.isEmpty() && versions.isEmpty() &&
                  api.matching("/v1/mods/1380105/files").size() == 2,
              "ZI6e 已声明有后续文件却提前返回空页，报错并允许重试", problem);

        api.clear();
        api.versionPages.insert(1, QByteArrayLiteral(R"({"data":[{"id":1}],"pagination":{"index":0,"totalCount":2}})"));
        store.fetchVersions(key, project, source, {}, {}, true);
        const bool wrongOffset = pumpUntil([&] { return replies == 4; }, 5000);
        check(wrongOffset && !problem.isEmpty() && versions.isEmpty(),
              "ZI6f 接口忽略分页偏移时不把重复的首页当成完整清单", problem);

        api.clear();
        api.versionPages.clear();
        for (int i = 0; i < 41; ++i) {
            api.versionPages.insert(i, QByteArrayLiteral("{\"data\":[{\"id\":") + QByteArray::number(i + 1) +
                                           QByteArrayLiteral("}],\"pagination\":{\"pageSize\":1,\"totalCount\":41}}"));
        }
        store.fetchVersions(key, project, source, {}, {}, true);
        const bool manyPages = pumpUntil([&] { return replies == 5; }, 5000);
        check(manyPages && problem.isEmpty() && versions.size() == 41 &&
                  api.matching("/v1/mods/1380105/files").size() == 41,
              "ZI6g 平台缩小每页长度时按总数取完第 41 页", problem);

        api.clear();
        auto holds = fillControlLane();
        store.fetchVersions(key, project, source, {}, {}, true);
        store.cancelVersions(key);
        holds.clear();
        pump(150);
        check(replies == 5 && api.matching("/v1/mods/1380105/files").isEmpty() &&
                  RequestBudget::snapshot().control == baseline,
              "ZI6h 关闭详情时取消排队的清单请求，释放名额后不再发送");
        QObject::disconnect(connection);
        api.versionPages.clear();
    }

    {
        api.clear();
        ResourceStore packs;
        packs.setCurseForgeApiBaseOverride(api.cfBase());
        const auto cf = ResourceCatalog::Source::CurseForge;
        const QString project = QStringLiteral("715572");
        const QString detail = ResourceCatalog::versionsRequestKey(project, {}, {}, cf);
        const QString row = ResourceCatalog::versionsRequestKey(project, QStringLiteral("1.20.1"), {}, cf);
        const QByteArray path = "/v1/mods/715572/files";
        api.versionPages.insert(0, QByteArrayLiteral(R"({"data":[{"id":100,"gameVersions":["1.20.1"]}],
            "pagination":{"index":0,"totalCount":2}})"));
        api.versionPages.insert(1, QByteArrayLiteral("bad gateway"));
        QStringList previews, replies;
        QString problem;
        QList<ResourceCatalog::VersionEntry> versions;
        QObject::connect(&packs, &ResourceStore::modpackVersionsPreview, &packs,
            [&](const QString &key, const auto &entries) {
                if (entries.size() == 1 && entries.front().id == QStringLiteral("100")) previews.append(key);
            });
        QObject::connect(&packs, &ResourceStore::versionsFinished, &packs,
            [&](const QString &key, const auto &entries, const QString &why, int) {
                replies.append(key);
                versions = entries;
                problem = why;
            });
        const auto request = [&](const QString &key) { packs.fetchModpackVersions(key, project, cf); };
        request(row);
        request(detail);
        check(pumpUntil([&] { return replies.size() == 2; }, 5000) &&
                  previews.contains(row) && previews.contains(detail) && replies.contains(row) &&
                  replies.contains(detail) && !problem.isEmpty() && versions.size() == 1 &&
                  api.matching(path).size() == 2 && api.matching("gameVersion=").isEmpty(),
              "ZI6i 整合包展开与详情并发只取一份，后页失败保留首批并报告错误");

        api.versionPages.insert(1, QByteArrayLiteral(R"({"data":[{"id":101,"gameVersions":["1.20"]}],
            "pagination":{"index":1,"totalCount":2}})"));
        request(detail);
        request(row);
        packs.cancelVersions(detail);
        check(pumpUntil([&] { return replies.size() == 3; }, 5000) && replies.last() == row &&
                  problem.isEmpty() && versions.size() == 2 && api.matching(path).size() == 3 &&
                  api.matching("index=0").size() == 1 && api.matching("index=1").size() == 2,
              "ZI6j 重试仅续取缺页，关闭详情不取消仍在等待的树行");
        request(detail);
        check(replies.size() == 4 && replies.last() == detail && versions.size() == 2 &&
                  problem.isEmpty() && api.matching(path).size() == 3,
              "ZI6k 整合包详情复用展开后取得的完整清单");

        packs.setCurseForgeApiKey(QStringLiteral("test-only"));
        api.setNotFound(path);
        request(detail);
        check(pumpUntil([&] { return replies.size() == 5; }, 5000) && !problem.isEmpty() &&
                  versions.isEmpty() && api.matching(path).size() == 4,
              "ZI6l 更换接口配置后不复用旧清单，首屏错误没有空结果缓存");
        api.setNotFound({});
        bool joined = false;
        const auto preview = QObject::connect(&packs, &ResourceStore::modpackVersionsPreview, &packs,
            [&](const QString &key, const auto &) {
                if (key != detail || joined) return;
                joined = true;
                request(row);
                packs.cancelVersions(detail);
            });
        request(detail);
        check(pumpUntil([&] { return replies.size() == 6; }, 5000) && joined && replies.last() == row &&
                  previews.last() == row && problem.isEmpty() && versions.size() == 2 && api.matching(path).size() == 6,
              "ZI6m 详情首批显示后再展开也立即看到首批，并共用余页");
        QObject::disconnect(preview);
        packs.releaseMemoryCache();
        auto held = fillControlLane();
        request(detail);
        request(row);
        packs.cancelVersions(row);
        packs.cancelVersions(detail);
        held.clear();
        pump(120);
        check(api.matching(path).size() == 6 && replies.size() == 6 && RequestBudget::snapshot().control == baseline,
              "ZI6n 最后一个整合包读者离开后排队作业不再发出");
        api.versionPages.clear();
        api.clear();
        // 复现 ControlGet 截止时给当前回复打标并中止的次序，避免测试实际等待 15 秒。
        const auto expire = [&] {
            for (auto *reply : packs.findChildren<QNetworkReply *>()) {
                if (!reply->isFinished() && reply->url().path() == QString::fromLatin1(path)) {
                    reply->setProperty(RequestBudget::kDeadlineExpiredProperty, true);
                    reply->abort();
                    return true;
                }
            }
            return false;
        };
        api.holdVersionRequests = 1;
        request(detail);
        check(pumpUntil([&] { return api.holdVersionRequests == 0; }, 3000) && expire() &&
                  pumpUntil([&] { return replies.size() == 7; }, 3000) && problem.isEmpty() &&
                  versions.size() == 1 && api.matching(path).size() == 2,
              "ZI6o 整合包首屏未收到响应就超时时自动重试一次");
        packs.releaseMemoryCache();
        api.clear();
        api.holdVersionRequests = 2;
        request(detail);
        check(pumpUntil([&] { return api.holdVersionRequests == 1; }, 3000) && expire() &&
                  pumpUntil([&] { return api.holdVersionRequests == 0; }, 3000) && expire() &&
                  pumpUntil([&] { return replies.size() == 8; }, 3000) && !problem.isEmpty() &&
                  versions.isEmpty() && api.matching(path).size() == 2,
              "ZI6p 整合包连续超时后结束并允许用户重试");
        api.clear();
        ResourceStore mirror(nullptr, [&](QObject *parent) { return new PackMirrorNetwork(parent, api.base()); });
        int complete = 0;
        QObject::connect(&mirror, &ResourceStore::versionsFinished, &mirror,
            [&](const QString &, const auto &list, const QString &error, int) {
                if (list.size() == 1 && error.isEmpty()) ++complete;
            });
        mirror.fetchModpackVersions(detail, project, cf);
        check(pumpUntil([&] { return complete == 1; }, 3000) && api.matching(path).size() == 1 &&
                  api.matching("pageSize=200").size() == 1,
              "ZI6q 内置 MCIM 整合包浏览一次请求 200 条");
        mirror.releaseMemoryCache();
        api.clear();
        api.rejectLargePage = true;
        mirror.fetchModpackVersions(row, project, cf);
        check(pumpUntil([&] { return complete == 2; }, 3000) && api.matching(path).size() == 2 &&
                  api.matching("pageSize=200").size() == 1 && api.matching("pageSize=50").size() == 1,
              "ZI6r 镜像拒绝大页时仅回退一次标准大小");
        api.rejectLargePage = false;
    }

    {
        api.clear();
        QTemporaryDir names(QDir(AppPaths::minecraftDir()).filePath(QStringLiteral("mod-search-XXXXXX")));
        const QString savedRoot = AppPaths::localDataRootOverride();
        QFile table(names.filePath(QStringLiteral("mod-map.json")));
        const bool wroteTable = names.isValid() && table.open(QIODevice::WriteOnly) && table.write(R"({"format":1,"entries":[
            {"mcmod_id":99000001,"name_zh":"候选测试甲","name_en":"Alpha"},
            {"mcmod_id":99000002,"name_zh":"候选测试乙","name_en":"Beta"},
            {"mcmod_id":99000003,"name_zh":"候选测试丙","name_en":"Gamma"},
            {"mcmod_id":99000004,"name_zh":"候选测试丁","name_en":"Delta"}
        ]})") > 0;
        table.close();
        check(wroteTable, "Write isolated partial mod search fixture");
        if (wroteTable) {
            AppPaths::setLocalDataRootOverride(names.path());
            api.searchBody.replace("\"totalCount\":1", "\"totalCount\":2");
            int answers = 0;
            ResourceCatalog::SearchResult result;
            const auto connection = QObject::connect(&store, &ResourceStore::searchFinished, &store,
                [&](const QString &, const ResourceCatalog::SearchResult &reply) { ++answers; result = reply; });
            store.search(QStringLiteral("mod-partial"), ResourceCatalog::Kind::Mod, ResourceCatalog::Source::CurseForge,
                         QStringLiteral("1.21.1 候选测试"), {}, QStringLiteral("4"), QStringLiteral("6"), true);
            const bool completed = pumpUntil([&] { return answers > 0; }, 2500);
            const auto requests = api.matching("/v1/mods/search");
            check(completed && answers == 1 && result.ok && result.hits.size() == 1 &&
                  result.searchTerms == QStringList{QStringLiteral("Alpha"), QStringLiteral("Beta"), QStringLiteral("Gamma")} &&
                  requests.size() == 3 && std::all_of(requests.cbegin(), requests.cend(), [](const auto &line) {
                      return line.contains("gameVersion=1.21.1") && line.contains("modLoaderType=4") && line.contains("categoryId=6");
                  }), "Partial search limits platform requests, retains filters and deduplicates repeated project hits");
            const auto pages = result.nextPages;
            check(pages.size() == 3 && std::all_of(pages.cbegin(), pages.cend(), [](const auto &cursor) {
                      return cursor.offset == 1;
                  }), "Each search term advances by the raw result count before deduplication");
            if (pages.size() == 3) {
                api.clear();
                api.searchBody.replace("\"index\":0", "\"index\":1");
                store.search(QStringLiteral("mod-partial"), ResourceCatalog::Kind::Mod, ResourceCatalog::Source::CurseForge,
                             QStringLiteral("1.21.1 候选测试"), {}, QStringLiteral("4"), QStringLiteral("6"), true, pages);
                const bool nextCompleted = pumpUntil([&] { return answers == 2; }, 2500);
                const auto nextRequests = api.matching("/v1/mods/search");
                const auto requestedTerm = [&nextRequests](const QByteArray &term) {
                    return std::any_of(nextRequests.cbegin(), nextRequests.cend(), [&term](const auto &line) {
                        return line.contains("searchFilter=" + term) && line.contains("index=1");
                    });
                };
                check(nextCompleted && result.ok && result.nextPages.isEmpty() && nextRequests.size() == 3 &&
                          requestedTerm("Alpha") && requestedTerm("Beta") && requestedTerm("Gamma"),
                      "Next page uses each saved term and ends when all terms are exhausted");
            }
            QObject::disconnect(connection);
            AppPaths::setLocalDataRootOverride(savedRoot);
        }
    }

    check(RequestBudget::snapshot().control == baseline,
          "ZI 收尾：这几发都收干净了，Control 名额一个都没占着",
          QString::number(RequestBudget::snapshot().control));
}
