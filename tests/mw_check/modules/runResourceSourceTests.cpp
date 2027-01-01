#include "Support.hpp"
#include "manage/ModpackImport.hpp"
#include <QJsonDocument>
#include <QJsonObject>
void runResourceSourceTests() {
    FakeResourceApi api;
    check(api.start(), "ZH0 本地假接口起来了");
    api.searchBody = QByteArrayLiteral(
        "{\"data\":[{\"id\":1546263,\"name\":\"Arizona\",\"slug\":\"arizona\","
        "\"summary\":\"一句简介\",\"downloadCount\":642,"
        "\"authors\":[{\"name\":\"birdmuncher\"}],\"categories\":[{\"name\":\"Technology\"}],"
        "\"latestFilesIndexes\":[{\"gameVersion\":\"1.21.1\",\"modLoader\":4}],"
        "\"logo\":{\"thumbnailUrl\":\"https://media.forgecdn.net/a_256.png\","
        "\"url\":\"https://media.forgecdn.net/a.png\"}}],"
        "\"pagination\":{\"index\":0,\"pageSize\":20,\"resultCount\":1,\"totalCount\":1}}");
    api.filesBody = QByteArrayLiteral(
        "{\"data\":[{\"id\":8964987,\"displayName\":\"1.0 for Fabric 1.21.1\","
        "\"fileName\":\"arizona-1.0.jar\",\"fileLength\":1234,\"releaseType\":2,"
        "\"fileDate\":\"2026-09-20T20:00:41Z\",\"downloadUrl\":\"https://edge.forgecdn.net/a.jar\","
        "\"gameVersions\":[\"1.21\",\"1.21.1\",\"Client\"],"
        "\"hashes\":[{\"value\":\"da39a3ee5e6b4b0d3255bfef95601890afd80709\",\"algo\":1}]}]}");

    ResourceStore store;
    store.setCurseForgeApiBaseOverride(api.baseUrl());

    // ---- ZH1. 不带 key：走镜像那条形状，一个 x-api-key 都不发 ------------------
    {
        api.requests.clear();
        api.apiKeys.clear();
        ResourceCatalog::SearchResult found;
        const QString key =
            ResourceCatalog::searchRequestKey(ResourceCatalog::Kind::Mod,
                                              ResourceCatalog::Source::CurseForge);
        store.search(key, ResourceCatalog::Kind::Mod, ResourceCatalog::Source::CurseForge,
                     QStringLiteral("jei"), QStringLiteral("1.21.1"), QStringLiteral("1"),
                     QString());
        check(waitForSearch(store, key, &found), "ZH1 CurseForge 那一发回来了");
        check(api.apiKeys.size() == 1 && api.apiKeys.first().isEmpty(),
              "ZH1 没有 key 时**一个 x-api-key 都不发**（默认是社区镜像，它不要这个头）",
              api.apiKeys.join(QStringLiteral("|")));
        check(api.lastRequest().startsWith(QStringLiteral("GET /v1/mods/search?")),
              "ZH1 打的是 CurseForge 的搜索路径", api.lastRequest());
        check(api.lastRequest().contains(QStringLiteral("gameId=432")) &&
                  api.lastRequest().contains(QStringLiteral("classId=6")) &&
                  api.lastRequest().contains(QStringLiteral("modLoaderType=1")) &&
                  api.lastRequest().contains(QStringLiteral("gameVersion=1.21.1")) &&
                  api.lastRequest().contains(QStringLiteral("searchFilter=jei")),
              "ZH1 五个筛子都在地址上（游戏版本/加载器/类目/搜索词/游戏号）", api.lastRequest());
        // 反面那一条：**不许**出现裸的 `search=`。这一家的文本筛选那一段叫 `searchFilter`，
        // 发 `search=` 它一个字都不筛、也不报错（回的是"这一类最热门的"，界面上看着"搜出来了"）。
        // 正面那条（上面）挡不住这个错：把参数名改回 `search=` 之后，`searchFilter=jei`
        // 那一段就没有了，正面那条会当场红 —— 但要是有人**两个都发**，只有这条能看出来。
        check(!api.lastRequest().contains(QStringLiteral("&search=")) &&
                  !api.lastRequest().contains(QStringLiteral("?search=")),
              "ZH1 地址里**没有**裸的 `search=` 那一段（发它等于没搜，而且不报错）",
              api.lastRequest());
        check(found.hits.size() == 1 && found.hits.first().projectId == QStringLiteral("1546263"),
              "ZH1 回来的正文走的是 **CurseForge 那个解析器**（根在 data 上）",
              QString::number(found.hits.size()));
        check(found.hits.size() == 1 &&
                  found.hits.first().iconUrl == QStringLiteral("https://media.forgecdn.net/a_256.png"),
              "ZH1 图标地址也是那一条路给的（不是 Modrinth 那个自己拼的）");
    }

    // ---- ZH2. 搜索排序和自定义 key --------------------------------------------
    {
        using ResourceCatalog::SearchMatch;
        const QString query = QStringLiteral("Create");
        ResourceCatalog::Hit hit;
        hit.title = QStringLiteral("Workshop");
        hit.slug = QStringLiteral("CREATE");
        check(ResourceCatalog::searchRank(hit, query).match == SearchMatch::Exact,
              "ZH2 只有短名命中且大小写不同时仍属精确匹配");
        hit.slug = QStringLiteral("create-workshop");
        check(ResourceCatalog::searchRank(hit, query).match == SearchMatch::Prefix,
              "ZH2 短名前缀属于开头匹配");
        hit.slug = QStringLiteral("workshop");
        hit.title = QStringLiteral("Extras for Create");
        check(ResourceCatalog::searchRank(hit, query).match == SearchMatch::Contains,
              "ZH2 标题中部命中属于包含匹配");
        hit.title = QStringLiteral("Workshop");
        check(ResourceCatalog::searchRank(hit, query).match == SearchMatch::Other,
              "ZH2 名称和短名都未命中属于其余");

        const auto savedBody = api.searchBody;
        api.searchBody = QByteArrayLiteral(R"({"data":[
            {"id":101,"name":"Xaero's Minimap","slug":"xaeros-minimap","downloadCount":260000000},
            {"id":102,"name":"Extras for Create","slug":"extras","downloadCount":45000},
            {"id":103,"name":"Create Addon","slug":"addon","downloadCount":40000},
            {"id":104,"name":"Workshop","slug":"create-workshop","downloadCount":50000},
            {"id":107,"name":"Create Tools","slug":"tools","downloadCount":40000},
            {"id":105,"name":"Tools","slug":"tools-create","downloadCount":20000},
            {"id":106,"name":"CREATE","slug":"create","downloadCount":10000}
        ]})");
        ResourceCatalog::SearchResult found;
        const QString key = ResourceCatalog::searchRequestKey(ResourceCatalog::Kind::Mod,
                                                                ResourceCatalog::Source::CurseForge);
        store.search(key, ResourceCatalog::Kind::Mod, ResourceCatalog::Source::CurseForge,
                     QStringLiteral("1.21.1 机械动力"), QStringLiteral("1.21.1"), QStringLiteral("1"), {});
        check(waitForSearch(store, key, &found) &&
                  api.lastRequest().contains(QStringLiteral("gameVersion=1.21.1")) &&
                  api.lastRequest().contains(QStringLiteral("modLoaderType=1")) &&
                  api.lastRequest().contains(QStringLiteral("searchFilter=create")),
              "ZH2 版本和加载器筛选保留，机械动力使用 create 搜索");
        QStringList order;
        for (const auto &hit : found.hits) {
            order.append(hit.projectId);
        }
        check(order.join(QLatin1Char(',')) == QStringLiteral("106,104,103,107,102,105,101"),
              "ZH2 名称或短名按匹配档和下载量排序，同档同下载量保留来源顺序",
              order.join(QLatin1Char(',')));

        store.search(key, ResourceCatalog::Kind::Mod, ResourceCatalog::Source::CurseForge,
                     QStringLiteral("  "), QStringLiteral("1.21.1"), QStringLiteral("1"), {});
        check(waitForSearch(store, key, &found) && found.hits.size() == 7 &&
                  found.hits.first().projectId == QStringLiteral("101") &&
                  api.lastRequest().contains(QStringLiteral("sortField=6&sortOrder=desc")),
              "ZH2 空白搜索词按平台下载量顺序浏览");
        api.searchBody = savedBody;
    }

    {
        api.requests.clear();
        api.apiKeys.clear();
        store.setCurseForgeApiKey(QStringLiteral("  一份自己填的 key  "));
        ResourceCatalog::SearchResult found;
        const QString key =
            ResourceCatalog::searchRequestKey(ResourceCatalog::Kind::Mod,
                                              ResourceCatalog::Source::CurseForge);
        store.search(key, ResourceCatalog::Kind::Mod, ResourceCatalog::Source::CurseForge,
                     QString(), QString(), QString(), QString());
        check(waitForSearch(store, key, &found), "ZH2 填了 key 的那一发回来了");
        check(api.apiKeys.size() == 1 && api.apiKeys.first().isEmpty(),
              "ZH2 自定义地址不带用户密钥");
        check(!api.lastRequest().contains(QStringLiteral("key")),
              "ZH2 key 只走请求头，**地址里一个字都不许出现**（地址会进日志、进历史）",
              api.lastRequest());
        store.setCurseForgeApiKey(QString());
    }

    // BMC4 的别名从正常请求入口进入筛选与排序。
    {
        using ResourceCatalog::Kind;
        using ResourceCatalog::Source;
        const QByteArray savedBody = api.searchBody;
        api.searchBody = QByteArrayLiteral(R"({"data":[
            {"id":201,"name":"Better MC Extra","slug":"better-mc-extra","downloadCount":500000},
            {"id":202,"name":"Better MC [FORGE] - BMC4","slug":"better-mc-forge-bmc4","downloadCount":100}
        ]})");
        const QString key = ResourceCatalog::searchRequestKey(Kind::Modpack, Source::CurseForge);
        store.search(key, Kind::Modpack, Source::CurseForge, QStringLiteral("1.20.1 BMC4"),
                     QString(), QStringLiteral("1"), QString());
        ResourceCatalog::SearchResult found;
        check(waitForSearch(store, key, &found) &&
                  api.lastRequest().contains(QStringLiteral("classId=4471")) &&
                  api.lastRequest().contains(QStringLiteral("gameVersion=1.20.1")) &&
                  api.lastRequest().contains(QStringLiteral("modLoaderType=1")) &&
                  api.lastRequest().contains(QStringLiteral("searchFilter=better-mc-forge-bmc4")),
              "ZH2 整合包简称进入真实请求，版本前缀和加载器筛选保留", api.lastRequest());
        check(found.hits.size() == 2 && found.hits.first().projectId == QStringLiteral("202"),
              "ZH2 BMC4 精确项目排在下载量更高的其它整合包前");
        api.searchBody = savedBody;
    }

    // ---- ZH3. 版本列表：CF 要 `{"data":[…]}`、Modrinth 要数组 -----------------
    {
        api.requests.clear();
        QList<ResourceCatalog::VersionEntry> versions;
        QString problem;
        const QString cfKey = ResourceCatalog::versionsRequestKey(
            QStringLiteral("1546263"), QStringLiteral("1.21.1"), QString(),
            ResourceCatalog::Source::CurseForge);
        store.fetchVersions(cfKey, QStringLiteral("1546263"),
                            ResourceCatalog::Source::CurseForge, QStringLiteral("1.21.1"));
        check(waitForVersions(store, cfKey, &versions, &problem), "ZH3 CF 版本那一发回来了");
        check(problem.isEmpty() && versions.size() == 1 &&
                  versions.first().files.size() == 1 &&
                  versions.first().files.first().filename == QStringLiteral("arizona-1.0.jar"),
              "ZH3 **对象**形状的正文被接下来了（`data` 里那一条就是一份版本）",
              problem.isEmpty() ? QString::number(versions.size()) : problem);

        // 反面：**数组**形状（Modrinth 那一份的样子）交给 CurseForge 这条路 ——
        // 这一条就是"闸真的按来源分叉了吗"的证据。两边都接下 = 这道闸其实没分叉，
        // 而症状是"CurseForge 那一页把一份错位的东西当成版本清单画出来"。
        //
        // NOTE: 反面**只能这么测**（把 Modrinth 的正文喂给 CurseForge 那条路），不能反过来
        // 把 CurseForge 的正文喂给 Modrinth 那条路 —— Modrinth 那条路没有"接口根地址"
        // 这个口子（地址是写死的），喂不过去，会真打到 api.modrinth.com 上。
        // 这一条量的是**同一个判据的两半**，分叉的方向在这半边看得一清二楚。
        api.filesBody = QByteArrayLiteral("[{\"id\":\"aaa\",\"version_number\":\"1.0\"}]");
        versions.clear();
        problem.clear();
        const QString arrayKey = ResourceCatalog::versionsRequestKey(
            QStringLiteral("1546263"), QStringLiteral("1.21.1"), QString(),
            ResourceCatalog::Source::CurseForge);
        store.fetchVersions(arrayKey, QStringLiteral("1546263"),
                            ResourceCatalog::Source::CurseForge, QStringLiteral("1.21.1"));
        check(waitForVersions(store, arrayKey, &versions, &problem), "ZH3 第二发也回来了");
        check(!problem.isEmpty() && versions.isEmpty(),
              "ZH3 CurseForge 那条路**不许**把一整个数组当成版本清单（它要的是 data 那个对象）",
              problem.isEmpty() ? QStringLiteral("（没报错、还接了 %1 条）").arg(versions.size())
                                : problem);
    }

    // ---- ZH4. 换成官方那条（有 key）时，地址跟着换 ----------------------------
    //
    // 这一条钉的是"接口根地址只有一处出处"的另一面：key 一填，base 就从镜像变成官方，
    // 而**这一层不许自己拼域名**（上面 ZH1/ZH3 打的全是 127.0.0.1，就是因为 override
    // 优先）。改掉 override 之后必须立刻打新的那一台 —— 否则"设置里换了下载源、这一页
    // 还在问老地方"。
    {
        FakeResourceApi other;
        check(other.start(), "ZH4 第二台假接口起来了");
        other.searchBody = api.searchBody;
        api.requests.clear();  // 下面要数的是"老那一台还收不收得到东西"
        store.setCurseForgeApiBaseOverride(other.baseUrl());
        ResourceCatalog::SearchResult found;
        const QString key =
            ResourceCatalog::searchRequestKey(ResourceCatalog::Kind::Mod,
                                              ResourceCatalog::Source::CurseForge);
        store.search(key, ResourceCatalog::Kind::Mod, ResourceCatalog::Source::CurseForge,
                     QString(), QString(), QString(), QString());
        check(waitForSearch(store, key, &found), "ZH4 换过地址之后那一发回来了");
        check(other.requests.size() == 1 && api.requests.isEmpty(),
              "ZH4 这一发打到**新**那一台上了，老那一台一个字节都没再收到"
              "（地址是发请求那一刻读的，不是构造时定死的）",
              QStringLiteral("新=%1 老=%2")
                  .arg(other.requests.join(QStringLiteral("|")),
                       api.requests.join(QStringLiteral("|"))));
    }

    // ---- ZH6. 服务端包：按文件号问**单文件**接口 -----------------------------
    //
    // 服务端包在 CurseForge 上是**另一个文件**：客户端文件上只有 `serverPackFileId`，
    // 而服务端包本身常常不在 `/mods/{id}/files` 那张清单里（实测 DeceasedCraft：
    // 126 个客户端文件条条带号，清单里一条服务端包都没有）。所以点一下才问这一发。
    {
        struct ServerPackAnswer {
            bool done = false;
            QString projectId;
            QString fileId;
            QString problem;
            ResourceCatalog::FileEntry file;
        };
        // 先接信号再发（号无效那一档是**同步**回一发的）。
        const auto ask = [&store](const QString &projectId, const QString &fileId,
                                  ResourceStore *source = nullptr) {
            if (!source) source = &store;
            ServerPackAnswer answer;
            const QMetaObject::Connection conn = QObject::connect(
                source, &ResourceStore::curseForgeServerPackFinished, source,
                [&answer](const QString &, const QString &project, const QString &id,
                          const ResourceCatalog::FileEntry &file, const QString &problem) {
                    answer.done = true;
                    answer.projectId = project;
                    answer.fileId = id;
                    answer.file = file;
                    answer.problem = problem;
                });
            const QString clientId = QStringLiteral("10758534");
            const QString key = ResourceCatalog::serverPackRequestKey(projectId, fileId, clientId);
            source->fetchCurseForgeServerPack(key, projectId, fileId, clientId);
            pumpUntil([&answer] { return answer.done; }, 10000);
            QObject::disconnect(conn);
            return answer;
        };

        api.requests.clear();
        api.singleFileHits = 0;
        api.singleFileStatus = 200;
        // ZH4 把接口根地址换到了第二台假接口上：这一节要回到第一台（否则量的是空气）。
        store.setCurseForgeApiBaseOverride(api.baseUrl());
        // 接口上没有这个文件时会改问**网站**那一发（免密钥）：也指到本机，别让验证工程碰真网络。
        store.setCurseForgeWebApiBaseOverride(api.webBaseUrl());
        api.webSingleFileHits = 0;
        api.webSingleFileStatus = 200;
        api.webSingleFileBody = QByteArrayLiteral("{\"data\":null}");
        api.singleFileBody = QByteArrayLiteral(
            "{\"data\":{\"id\":10565893,\"modId\":490660,\"isServerPack\":true,"
            "\"displayName\":\"DeceasedCraft Server 5.11.23\","
            "\"fileName\":\"DeceasedCraft_Server_5.11.23.zip\",\"fileLength\":711593766,"
            "\"isAvailable\":true,"
            "\"downloadUrl\":\"https://edge.forgecdn.net/files/10565/893/DeceasedCraft_Server_5.11.23.zip\","
            "\"hashes\":[{\"value\":\"4d3bd60957b8f2c0959fe7073cd807c8f2472ad3\",\"algo\":1}]}}");
        const ServerPackAnswer found = ask(QStringLiteral("490660"), QStringLiteral("10565893"));
        check(found.done && found.problem.isEmpty() && api.singleFileHits == 1 &&
                  api.lastRequest().startsWith(QStringLiteral("GET /v1/mods/490660/files/10565893")),
              "ZH6 服务端包打的是**单文件**接口（清单里没有它）", api.lastRequest());
        check(found.file.filename == QStringLiteral("DeceasedCraft_Server_5.11.23.zip") &&
                  found.file.size == 711593766 &&
                  found.file.sha1 == QStringLiteral("4d3bd60957b8f2c0959fe7073cd807c8f2472ad3") &&
                  found.file.url.startsWith(QStringLiteral("https://edge.forgecdn.net/")) &&
                  found.file.unavailableNote.isEmpty(),
              "ZH6 文件名 / 字节数 / sha1（algo==1 那条）/ 地址都读到了",
              found.file.filename + QStringLiteral(" / ") + found.file.sha1);

        // 号不是正整数的十进制串：当场回失败，**一个字节都不发**（那是要拼进地址里的）。
        api.requests.clear();
        const ServerPackAnswer invalid = ask(QStringLiteral("490660"), QStringLiteral("../etc/passwd"));
        check(invalid.done && !invalid.problem.isEmpty() && api.requests.isEmpty(),
              "ZH6 文件号不是正整数时当场回失败，一个请求都不发",
              invalid.problem + QStringLiteral(" / 发了几发：") + QString::number(api.requests.size()));

        const auto self = ask(QStringLiteral("490660"), QStringLiteral("10758534"));
        check(self.done && !self.problem.isEmpty() && api.requests.isEmpty(),
              "ZH6 服务端文件号等于客户端文件号时不发请求", self.problem);
        api.singleFileBody = QByteArrayLiteral(
            R"({"data":{"id":10565893,"modId":490660,"isServerPack":false,
                "parentProjectFileId":10758534,"fileName":"client.zip","fileLength":1}})");
        const auto client = ask(QStringLiteral("490660"), QStringLiteral("10565893"));
        check(client.done && !client.problem.isEmpty() && client.file.url.isEmpty() &&
                  api.webSingleFileHits == 0,
              "ZH6 单文件接口明确否认是服务端包时拒收，不回查网站", client.problem);
        api.singleFileBody = QByteArrayLiteral(
            R"({"data":{"id":10565893,"modId":490660,"isServerPack":true,
                "parentProjectFileId":10758535,"fileName":"other.zip","fileLength":1}})");
        const auto wrongParent = ask(QStringLiteral("490660"), QStringLiteral("10565893"));
        check(wrongParent.done && !wrongParent.problem.isEmpty() && wrongParent.file.url.isEmpty() &&
                  api.webSingleFileHits == 0,
              "ZH6 单文件接口回了另一版的服务端包时拒收，不回查网站", wrongParent.problem);

        // 接口上没有这个文件（社区镜像不同步服务端包时就是这一档）：改问网站那套免密钥接口，
        // 拿到文件名后按文件号拼官方 CDN 地址（网站那份不给 downloadUrl / sha1）。
        api.requests.clear();
        api.singleFileHits = 0;
        api.singleFileStatus = 404;
        api.singleFileBody = QByteArrayLiteral(
            "{\"error\":\"Not Found\",\"code\":404,\"detail\":\"File not found\"}");
        api.webSingleFileHits = 0;
        api.webSingleFileBody = QByteArrayLiteral(
            "{\"data\":{\"id\":10565893,\"projectId\":490660,\"parentProjectFileId\":10758534,"
            "\"displayName\":\"ServerFiles-5.11.23.zip\",\"fileName\":\"ServerFiles-5.11.23.zip\","
            "\"fileLength\":711593766,\"status\":4,\"releaseType\":1}}");
        const ServerPackAnswer viaWeb = ask(QStringLiteral("490660"), QStringLiteral("10565893"));
        check(viaWeb.done && viaWeb.problem.isEmpty() && api.singleFileHits == 1 &&
                  api.webSingleFileHits == 1 && api.apiKeys.last().isEmpty() &&
                  api.lastRequest().startsWith(QStringLiteral("GET /api/v1/mods/490660/files/10565893")),
              "ZH6 接口回 404 时改问网站单文件接口（两发：先接口、后网站；网站那一发不带 x-api-key）",
              api.lastRequest() + QStringLiteral(" / key=") + api.apiKeys.last());
        check(viaWeb.file.filename == QStringLiteral("ServerFiles-5.11.23.zip") &&
                  viaWeb.file.size == 711593766 && viaWeb.file.sha1.isEmpty() &&
                  viaWeb.file.url == QStringLiteral(
                      "https://edge.forgecdn.net/files/10565/893/ServerFiles-5.11.23.zip") &&
                  viaWeb.file.unavailableNote.isEmpty(),
              "ZH6 网站那份只有文件名 / 字节数：地址按文件号拼出来，sha1 空（下载按字节数校验）",
              viaWeb.file.filename + QStringLiteral(" / ") + viaWeb.file.url);

        // 每次只改变一个字段。同项目同文件号也必须核对服务端包归属和下载所需信息。
        const QJsonObject webFile = QJsonDocument::fromJson(api.webSingleFileBody).object()
                                        .value(QStringLiteral("data")).toObject();
        const auto rejectWeb = [&](const QString &field, const QJsonValue &value) {
            QJsonObject changed = webFile;
            changed.insert(field, value);  // Undefined 表示移除该字段
            api.webSingleFileBody = QJsonDocument(QJsonObject{{QStringLiteral("data"), changed}})
                                        .toJson(QJsonDocument::Compact);
            const int before = api.webSingleFileHits;
            const auto result = ask(QStringLiteral("490660"), QStringLiteral("10565893"));
            check(result.done && !result.problem.isEmpty() && result.file.url.isEmpty() &&
                      api.webSingleFileHits == before + 1 && api.apiKeys.last().isEmpty(),
                  "ZH6 网站回信缺少有效配套关系或下载信息时拒收，且只查一次",
                  field + QStringLiteral(" / ") + value.toVariant().toString() +
                      QStringLiteral(" / ") + result.problem);
        };
        rejectWeb(QStringLiteral("parentProjectFileId"), QJsonValue::Undefined);
        rejectWeb(QStringLiteral("parentProjectFileId"), 10758535);
        rejectWeb(QStringLiteral("isServerPack"), false);
        rejectWeb(QStringLiteral("isAvailable"), false);
        rejectWeb(QStringLiteral("fileName"), QStringLiteral("../other.zip"));
        rejectWeb(QStringLiteral("fileLength"), QJsonValue::Undefined);
        rejectWeb(QStringLiteral("fileLength"), 0);
        rejectWeb(QStringLiteral("fileLength"), -5);
        rejectWeb(QStringLiteral("fileLength"), 1.5);
        rejectWeb(QStringLiteral("fileLength"), 1e30);

        // 网站上也查不到（不存在的文件号回 HTTP 200 + `{"data":null}`）：如实报错，不编文件。
        api.requests.clear();
        api.webSingleFileHits = 0;
        api.webSingleFileBody = QByteArrayLiteral("{\"data\":null}");
        const ServerPackAnswer missing = ask(QStringLiteral("490660"), QStringLiteral("10565893"));
        check(missing.done && !missing.problem.isEmpty() && missing.file.filename.isEmpty() &&
                  api.webSingleFileHits == 1 &&
                  missing.problem.contains(QStringLiteral("HTTP 404")) &&
                  missing.problem.contains(QStringLiteral("网站接口")),
              "ZH6 网站接口也说没有时如实报错（两台的经过都写进那句话）", missing.problem);

        // 网站回信里的身份和问的对不上：按失败算。
        api.requests.clear();
        api.webSingleFileBody = QByteArrayLiteral(
            "{\"data\":{\"id\":999,\"projectId\":123,\"parentProjectFileId\":10758534,\"fileName\":\"other.zip\","
            "\"fileLength\":10}}");
        const ServerPackAnswer webMismatch = ask(QStringLiteral("490660"), QStringLiteral("10565893"));
        check(webMismatch.done && !webMismatch.problem.isEmpty() && webMismatch.file.filename.isEmpty(),
              "ZH6 网站回信里的项目号 / 文件号和问的对不上时按失败算", webMismatch.problem);
        store.setCurseForgeWebApiBaseOverride(QString());

        // 回信里的身份和问的对不上：按失败算。
        api.singleFileStatus = 200;
        api.singleFileBody = QByteArrayLiteral(
            "{\"data\":{\"id\":999,\"modId\":123,\"isServerPack\":true,\"fileName\":\"other.zip\","
            "\"downloadUrl\":\"https://edge.forgecdn.net/files/0/999/other.zip\"}}");
        const ServerPackAnswer mismatch = ask(QStringLiteral("490660"), QStringLiteral("10565893"));
        check(mismatch.done && !mismatch.problem.isEmpty(),
              "ZH6 回信里的项目号 / 文件号和问的对不上时按失败算", mismatch.problem);

        // 保留原请求的域名和请求头，直接合成响应，不连接镜像或官方。
        struct Reply final : QNetworkReply {
            Reply(const QNetworkRequest &req, int status, QObject *parent) : QNetworkReply(parent) {
                setRequest(req);
                setUrl(req.url());
                setAttribute(QNetworkRequest::HttpStatusCodeAttribute, status);
                open(QIODevice::ReadOnly);
                QTimer::singleShot(0, this, [this] {
                    setFinished(true);
                    emit finished();
                });
            }
            void abort() override {}
            qint64 readData(char *, qint64) override { return -1; }
        };
        struct Mirror final : QNetworkAccessManager {
            using QNetworkAccessManager::QNetworkAccessManager;
            int status = 404;
            bool sentKey = false;
            QNetworkReply *createRequest(Operation, const QNetworkRequest &req, QIODevice *) override {
                sentKey |= req.hasRawHeader(QByteArrayLiteral("x-api-key"));
                return new Reply(req, status, this);
            }
        };
        Mirror *network = nullptr;
        ResourceStore mirror(nullptr, [&](QObject *parent) {
            network = new Mirror(parent);
            return network;
        });
        mirror.setCurseForgeApiBaseOverride(ModpackImport::curseForgeApiBase({}));
        const auto requestPack = [&] { return ask(QStringLiteral("490660"), QStringLiteral("10565893"), &mirror); };
        const auto anonymous = requestPack();
        check(anonymous.done && anonymous.problem.contains(QStringLiteral("社区镜像未同步"))
                  && anonymous.problem.contains(QStringLiteral("API 密钥")),
              "ZH6 镜像 404 提醒未配置密钥的用户可改用官方接口", anonymous.problem);
        mirror.setCurseForgeApiKey(QStringLiteral("test-only"));
        const auto keyed = requestPack();
        check(keyed.done && keyed.problem.contains(QStringLiteral("稍后重试"))
                  && !keyed.problem.contains(QStringLiteral("填写")),
              "ZH6 已配置密钥时镜像 404 提示稍后重试", keyed.problem);
        network->status = 522;
        const auto gateway = requestPack();
        check(gateway.done && gateway.problem.contains(QStringLiteral("HTTP 522"))
                  && !gateway.problem.contains(QStringLiteral("密钥")) && !network->sentKey &&
                  ModpackImport::curseForgeEndpointCoolingDown(false) &&
                  !ModpackImport::curseForgeEndpointCoolingDown(true),
              "ZH6 镜像 522 只记录镜像冷却，不误报个人密钥失效", gateway.problem);
    }

    // ---- ZH5. 图标那一格的**身份**带来源前缀 ---------------------------------
    //
    // 这条是纯函数，但放在这里是因为它和上面那几条是同一件事的两半：图标那条频道回的
    // 就是这个 id（见 ResourceStore::iconReady），而两个来源的 id 空间**会撞**
    // （`238222` 在 Modrinth 的 base62 里也合法，CurseForge 那边真有这个号）。
    {
        ResourceCatalog::Hit modrinth;
        modrinth.projectId = QStringLiteral("238222");
        modrinth.source = ResourceCatalog::Source::Modrinth;
        ResourceCatalog::Hit curseForge;
        curseForge.projectId = QStringLiteral("238222");
        curseForge.source = ResourceCatalog::Source::CurseForge;
        check(modrinth.iconCacheId() != curseForge.iconCacheId(),
              QStringLiteral("ZH5 两个来源的同号资源**不是同一格**（撞上就是「永远画着另一个"
                             "资源的图标」）"),
              modrinth.iconCacheId() + QStringLiteral(" / ") + curseForge.iconCacheId());
        check(!ResourceStore::iconCachePath(modrinth.iconCacheId()).isEmpty() &&
                  !ResourceStore::iconCachePath(curseForge.iconCacheId()).isEmpty() &&
                  ResourceStore::iconCachePath(modrinth.iconCacheId()) !=
                      ResourceStore::iconCachePath(curseForge.iconCacheId()),
              "ZH5 两者的缓存文件也是两个（带来源前缀之后仍然是文件名安全的）");
    }
}

