/**
 * @file AgentPlayToolsTests.cpp
 * @brief 启动游戏：7 个工具的 schema、裁剪、审批与异步交付（假 `AgentPlayHost`）。
 */

#include "Support.hpp"

#include "agent/AgentApprovalPolicy.hpp"
#include "agent/AgentEgressPolicy.hpp"
#include "agent/AgentPlayHost.hpp"
#include "agent/AgentPlayToolEngine.hpp"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QHash>

namespace {

Agent::ToolCall callFor(const QString &name, const QJsonObject &arguments = {}) {
    Agent::ToolCall call;
    call.id = QStringLiteral("call-") + name;
    call.name = name;
    call.arguments = arguments;
    return call;
}

/// 工具结果里不许出现任何地址（方案 §5.3：下载地址不经过模型）。
bool hasUrl(const QJsonObject &object) {
    const QByteArray json = QJsonDocument(object).toJson(QJsonDocument::Compact);
    return json.contains("http");
}

/// 一条整合包搜索结果（来源键、标题、下载量；图标身份接着来源与 id 拼，宿主那边是
/// `ResourceCatalog::Hit::iconCacheId()` 的写法）。
AgentPlayHit hitFor(const QString &source, const QString &projectId, const QString &title,
                    qint64 downloads) {
    AgentPlayHit hit;
    hit.source = source;
    hit.projectId = projectId;
    hit.title = title;
    hit.summary = QStringLiteral("整合包");
    hit.downloads = downloads;
    hit.gameVersions = {QStringLiteral("1.21.1")};
    hit.loaders = {QStringLiteral("neoforge")};
    hit.iconId = source + QLatin1Char('-') + projectId;
    return hit;
}

}  // namespace

namespace {

class FakePlayHost final : public AgentPlayHost {
public:
    bool instances(QList<AgentPlayInstanceRow> *items, QString *problem) override {
        Q_UNUSED(problem);
        for (int i = 0; i < rowCount; ++i) {
            AgentPlayInstanceRow row;
            row.instanceId = QStringLiteral("inst-%1").arg(i);
            row.name = QStringLiteral("实例 %1").arg(i);
            row.minecraftVersion = QStringLiteral("1.20.1");
            row.loaderType = QStringLiteral("fabric");
            row.loaderVersion = QStringLiteral("0.15.0");
            row.favorite = i == 0;
            row.recentRank = i;
            items->append(row);
        }
        return true;
    }

    bool launch(const QString &instanceId, const LaunchCompletion &done, QString *problem) override {
        Q_UNUSED(problem);
        lastLaunchId = instanceId;
        completion = done;
        return true;
    }

    bool gameVersions(const QString &query, const QString &type, const GameVersionsCompletion &done,
                      QString *problem) override {
        Q_UNUSED(problem);
        lastQuery = query;
        lastType = type;
        QList<AgentPlayGameVersion> versions;
        for (int i = 0; i < gameVersionCount; ++i) {
            AgentPlayGameVersion version;
            version.id = QStringLiteral("1.20.%1").arg(i);
            version.type = i % 2 == 0 ? QStringLiteral("release") : QStringLiteral("snapshot");
            versions.append(version);
        }
        done(versions);
        return true;
    }

    bool loaderVersions(const QString &minecraftVersion, const QString &loader,
                        const LoaderVersionsCompletion &done, QString *problem) override {
        Q_UNUSED(problem);
        lastLoader = loader;
        lastMc = minecraftVersion;
        if (!loaderError.isEmpty()) {
            done({}, {}, loaderError);
            return true;
        }
        QStringList versions;
        QList<bool> stable;
        for (int i = 0; i < loaderVersionCount; ++i) {
            versions.append(QStringLiteral("0.15.%1").arg(i));
            stable.append(i == 0);
        }
        done(versions, stable, QString());
        return true;
    }

    bool searchModpacks(const QString &query, const QString &minecraftVersion,
                        const QString &loader, const QString &source, int limit,
                        const HitsCompletion &done, QString *problem) override {
        Q_UNUSED(minecraftVersion);
        Q_UNUSED(loader);
        lastQuery = query;
        lastSource = source;
        lastLimit = limit;
        ++searchCalls;
        searchSources.append(source);
        if (searchFailures.contains(source)) {
            if (problem != nullptr) {
                *problem = QStringLiteral("搜索没有开始：%1").arg(source);
            }
            return false;
        }
        if (scripted) {
            done(scriptedHits.value(source));
            return true;
        }
        QList<AgentPlayHit> hits;
        for (int i = 0; i < limit + 3; ++i) {
            AgentPlayHit hit;
            hit.source = source;
            hit.projectId = QStringLiteral("proj%1").arg(i);
            hit.title = QStringLiteral("Create %1").arg(i);
            hit.summary = QStringLiteral("机械动力");
            hit.downloads = 1000 * (i + 1);
            hit.gameVersions = {QStringLiteral("1.20.1")};
            hit.loaders = {QStringLiteral("fabric")};
            hit.iconId = source + QStringLiteral("-proj%1").arg(i);
            hits.append(hit);
        }
        done(hits);
        return true;
    }

    bool modpackVersions(const QString &source, const QString &projectId,
                         const QString &minecraftVersion, const VersionListCompletion &done,
                         QString *problem) override {
        Q_UNUSED(problem);
        Q_UNUSED(minecraftVersion);
        lastSource = source;
        lastProjectId = projectId;
        QList<AgentPlayVersionEntry> versions;
        for (int i = 0; i < modpackVersionCount; ++i) {
            AgentPlayVersionEntry entry;
            entry.versionId = QStringLiteral("ver%1").arg(i);
            entry.name = QStringLiteral("Create %1").arg(i);
            entry.versionNumber = QStringLiteral("0.5.%1").arg(i);
            entry.gameVersions = {QStringLiteral("1.20.1")};
            entry.loaders = {QStringLiteral("fabric")};
            entry.fileSize = 1024 * (i + 1);
            entry.published = QStringLiteral("2026-01-01T00:00:00Z");
            versions.append(entry);
        }
        done(versions);
        return true;
    }

    bool install(const QJsonObject &args, const QString &iconId, const InstallCompletion &done,
                 QString *problem) override {
        Q_UNUSED(problem);
        lastInstall = args;
        lastInstallIconId = iconId;
        installCalled = true;
        done(QJsonObject{{QStringLiteral("queued"), true},
                         {QStringLiteral("taskId"), QStringLiteral("task-1")},
                         {QStringLiteral("instanceName"),
                          args.value(QStringLiteral("instanceName")).toString()},
                         {QStringLiteral("waiting"), false}});
        return true;
    }

    bool validateInstall(const QJsonObject &args, const InstallValidationCompletion &done,
                         QString *problem) override {
        Q_UNUSED(problem);
        validateCalled = true;
        const QString name = args.value(QStringLiteral("instanceName")).toString();
        if (name == QStringLiteral("bad/name") || name.isEmpty()) {
            done(false, QJsonObject{{QStringLiteral("error"), QStringLiteral("实例名称不合法。")},
                                    {QStringLiteral("suggestedName"), QStringLiteral("新实例")}});
            return true;
        }
        if (name == QStringLiteral("已存在")) {
            done(false, QJsonObject{{QStringLiteral("error"), QStringLiteral("已有同名实例。")},
                                    {QStringLiteral("suggestedName"), QStringLiteral("已存在-2")}});
            return true;
        }
        // 卡片那几项照方案 §1 #7 那张表：`minecraftVersion` 取代 `gameVersion`，加载器用
        // 显示名、`modpack` 只放标题、`downloadSize` 给字节数。账号 / Java 两行由标志控制
        // （真宿主按本机情况算，这一层只验引擎有没有原样交出去）。
        QJsonObject rows{
            {QStringLiteral("instanceName"), name},
            {QStringLiteral("minecraftVersion"), QStringLiteral("1.21.1")},
            {QStringLiteral("loader"),
             QJsonObject{{QStringLiteral("type"), QStringLiteral("NeoForge")},
                         {QStringLiteral("version"), QString()}}},
            {QStringLiteral("modpack"), QStringLiteral("All the Mods 10 - ATM10")},
            {QStringLiteral("modpackVersion"), QStringLiteral("8.6")},
            {QStringLiteral("source"), QStringLiteral("CurseForge")},
            {QStringLiteral("downloadSize"), 205884168.0},
        };
        if (!javaRow.isEmpty()) rows.insert(QStringLiteral("java"), javaRow);
        if (!accountRow.isEmpty()) rows.insert(QStringLiteral("account"), accountRow);
        if (withFabricApi) {
            rows.insert(QStringLiteral("fabricApi"), QStringLiteral("Fabric API 0.119.3"));
            rows.insert(QStringLiteral("loader"),
                        QJsonObject{{QStringLiteral("type"), QStringLiteral("Fabric")},
                                    {QStringLiteral("version"), QStringLiteral("latest")}});
        }
        lastValidateRows = rows;
        done(true, rows);
        return true;
    }

    int rowCount = 3;
    // 三个列表工具回多少条由这几个字段定：用例里改小就能测「没截断」那条路。
    int gameVersionCount = 60;
    int loaderVersionCount = 50;
    int modpackVersionCount = 25;
    bool validateCalled = false;
    bool installCalled = false;
    bool withFabricApi = false;
    bool scripted = false;
    int searchCalls = 0;
    QStringList searchSources;
    QStringList searchFailures;
    QHash<QString, QList<AgentPlayHit>> scriptedHits;
    QString loaderError;
    QString javaRow;
    QString accountRow;
    int lastLimit = 0;
    QString lastLaunchId;
    QString lastQuery;
    QString lastType;
    QString lastLoader;
    QString lastMc;
    QString lastSource;
    QString lastProjectId;
    QString lastInstallIconId;
    QJsonObject lastInstall;
    QJsonObject lastValidateRows;
    LaunchCompletion completion;
};

}  // namespace

void runAgentPlayToolsTests() {
    const QList<AgentToolSpec> specs = AgentPlayToolEngine::specs();
    check(specs.size() == 7, "启动游戏：七个工具");

    QStringList names;
    for (const AgentToolSpec &spec : specs) names.append(spec.name);
    const QStringList expected{QStringLiteral("play.instances"), QStringLiteral("play.launch"),
                               QStringLiteral("play.gameVersions"),
                               QStringLiteral("play.loaderVersions"),
                               QStringLiteral("play.searchModpacks"),
                               QStringLiteral("play.modpackVersions"),
                               QStringLiteral("play.install")};
    check(names == expected, "启动游戏：工具名与顺序", names.join(QLatin1Char(',')));

    QStringList schemaProblems;
    for (const AgentToolSpec &spec : specs) {
        if (spec.schema.value(QStringLiteral("additionalProperties")).toBool(true)) {
            schemaProblems.append(spec.name + QStringLiteral(":additionalProperties"));
        }
        if (spec.displayName.isEmpty() || spec.description.isEmpty()) {
            schemaProblems.append(spec.name + QStringLiteral(":empty"));
        }
        if (spec.risk != AgentRisk::ReadOnly && spec.risk != AgentRisk::NetworkRead &&
            spec.risk != AgentRisk::Write) {
            schemaProblems.append(spec.name + QStringLiteral(":risk"));
        }
    }
    check(schemaProblems.isEmpty(), "启动游戏：每个 schema 都拒绝多余字段", schemaProblems.join(' '));

    QStringList rejected;
    for (const AgentToolSpec &spec : specs) {
        QString problem;
        if (AgentToolRegistry::validateArguments(
                spec.schema, QJsonObject{{QStringLiteral("unexpectedField"), 1}}, &problem)) {
            rejected.append(spec.name);
        }
    }
    check(rejected.isEmpty(), "启动游戏：schema 拒绝多余字段", rejected.join(' '));

    QString problem;
    check(!AgentToolRegistry::validateArguments(
              AgentPlayToolEngine::specFor(QStringLiteral("play.searchModpacks")).schema,
              QJsonObject{{QStringLiteral("query"), QStringLiteral("create")},
                          {QStringLiteral("limit"), 11}},
              &problem),
          "启动游戏：searchModpacks 的 limit 上限写在 schema");
    check(!AgentToolRegistry::validateArguments(
              AgentPlayToolEngine::specFor(QStringLiteral("play.gameVersions")).schema,
              QJsonObject{{QStringLiteral("limit"), 51}}, &problem),
          "启动游戏：gameVersions 的 limit 上限写在 schema");
    check(!AgentToolRegistry::validateArguments(
              AgentPlayToolEngine::specFor(QStringLiteral("play.loaderVersions")).schema,
              QJsonObject{{QStringLiteral("minecraftVersion"), QStringLiteral("1.20.1")},
                          {QStringLiteral("loader"), QStringLiteral("rift")}},
              &problem),
          "启动游戏：加载器枚举写在 schema");
    check(!AgentToolRegistry::validateArguments(
              AgentPlayToolEngine::specFor(QStringLiteral("play.install")).schema,
              QJsonObject{{QStringLiteral("kind"), QStringLiteral("modpack")},
                          {QStringLiteral("instanceName"), QStringLiteral("x")},
                          {QStringLiteral("modpack"),
                           QJsonObject{{QStringLiteral("source"), QStringLiteral("modrinth")},
                                       {QStringLiteral("projectId"), QStringLiteral("p")}}}},
              &problem),
          "启动游戏：整合包的 schema 要求 versionId");
    check(AgentPlayToolEngine::specFor(QStringLiteral("instance.testLaunch")).name.isEmpty(),
          "启动游戏：不接其它模式的工具");

    FakePlayHost host;
    AgentPlayToolEngine engine(&host);
    QList<AgentToolResult> delivered;
    engine.setCompletionSink([&delivered](const Agent::ToolCall &, const AgentToolResult &result) {
        delivered.append(result);
    });

    // play.instances：默认那档只回锁定实例、最近 5 个与收藏；detail=full 才是整份清单。
    host.rowCount = 250;
    engine.setLockedInstanceIdProvider([] { return QStringLiteral("inst-9"); });
    const AgentToolResult slim = engine.invoke(callFor(QStringLiteral("play.instances")));
    check(slim.status == AgentToolResult::Status::Ok, "启动游戏：列实例成功", slim.summary);
    check(slim.data.value(QStringLiteral("detail")).toString() == QStringLiteral("summary") &&
              slim.data.value(QStringLiteral("total")).toInt() == 250 &&
              slim.data.value(QStringLiteral("count")).toInt() == 7 &&
              slim.data.value(QStringLiteral("truncated")).toBool() &&
              slim.data.value(QStringLiteral("lockedInstanceId")).toString() ==
                  QStringLiteral("inst-9"),
          "启动游戏：默认只回锁定实例、最近 5 个与收藏（250 个实例只列 7 个）",
          slim.summary);
    QStringList slimIds;
    for (const QJsonValue &value : slim.data.value(QStringLiteral("instances")).toArray()) {
        slimIds.append(value.toObject().value(QStringLiteral("id")).toString());
    }
    check(slimIds.contains(QStringLiteral("inst-9")) &&
              slimIds.contains(QStringLiteral("inst-1")) &&
              slimIds.contains(QStringLiteral("inst-5")) &&
              !slimIds.contains(QStringLiteral("inst-6")) &&
              slimIds.contains(QStringLiteral("inst-0")),
          "启动游戏：默认那档包含锁定实例、最近 5 个与收藏", slimIds.join(QLatin1Char(',')));

    // query：按名称子串找，命中几条给几条（不管默认那档的收窄）。
    // 「实例 7」命中 inst-7 与 inst-70…inst-79，共 11 条，默认 limit=20 不截断。
    const AgentToolResult queried = engine.invoke(callFor(
        QStringLiteral("play.instances"),
        QJsonObject{{QStringLiteral("query"), QStringLiteral("实例 7")}}));
    bool queryRowsMatch = true;
    for (const QJsonValue &value : queried.data.value(QStringLiteral("instances")).toArray()) {
        if (!value.toObject().value(QStringLiteral("name")).toString().contains(
                QStringLiteral("实例 7"))) {
            queryRowsMatch = false;
        }
    }
    check(queried.status == AgentToolResult::Status::Ok &&
              queried.data.value(QStringLiteral("matched")).toInt() == 11 &&
              queried.data.value(QStringLiteral("count")).toInt() == 11 &&
              !queried.data.value(QStringLiteral("truncated")).toBool() && queryRowsMatch,
          "启动游戏：query 按名称子串筛", queried.summary);

    // detail=full：不带路径、有条数上限、自动外发。
    const AgentToolResult instances = engine.invoke(callFor(
        QStringLiteral("play.instances"),
        QJsonObject{{QStringLiteral("detail"), QStringLiteral("full")},
                    {QStringLiteral("limit"), 200}}));
    check(instances.status == AgentToolResult::Status::Ok, "启动游戏：列实例成功", instances.summary);
    check(instances.data.value(QStringLiteral("detail")).toString() == QStringLiteral("full") &&
              instances.data.value(QStringLiteral("count")).toInt() == 200,
          "启动游戏：detail=full 最多 200 条");
    check(instances.data.value(QStringLiteral("truncated")).toBool(), "启动游戏：超过上限标记截断");
    check(!hasUrl(instances.data), "启动游戏：实例列表不含地址");
    check(!QString::fromUtf8(QJsonDocument(instances.data).toJson(QJsonDocument::Compact))
               .contains(QStringLiteral("versions/")),
          "启动游戏：实例列表不含实例目录路径");
    QStringList rowKeys = instances.data.value(QStringLiteral("instances"))
                              .toArray()
                              .at(0)
                              .toObject()
                              .keys();
    rowKeys.sort();
    check(rowKeys == QStringList({QStringLiteral("favorite"), QStringLiteral("id"),
                                  QStringLiteral("loader"), QStringLiteral("minecraftVersion"),
                                  QStringLiteral("name"), QStringLiteral("recentRank")}),
          "启动游戏：实例行只有白名单字段", rowKeys.join(QLatin1Char(',')));
    check(instances.data.value(QStringLiteral("egress"))
              .toObject()
              .value(QStringLiteral("decision"))
              .toString() == QStringLiteral("auto"),
          "启动游戏：列实例自动外发（P9）");
    engine.setLockedInstanceIdProvider({});

    // play.launch：Pending 后经 sink 回来。
    host.rowCount = 3;
    const Agent::ToolCall launchCall =
        callFor(QStringLiteral("play.launch"),
                QJsonObject{{QStringLiteral("instanceId"), QStringLiteral("inst-1")}});
    const AgentToolResult pendingLaunch = engine.invoke(launchCall);
    check(pendingLaunch.status == AgentToolResult::Status::Pending,
          "启动游戏：启动先回 Pending");
    check(host.lastLaunchId == QStringLiteral("inst-1"), "启动游戏：宿主收到 instanceId");
    host.completion(true, QString());
    check(delivered.size() == 1 && delivered.constLast().data.value(QStringLiteral("started")).toBool(),
          "启动游戏：启动结果经 sink 回来");

    // 版本与搜索：结果一律经 sink 交回（宿主可以在 invoke 的栈里就回调，所以别看返回的 Pending）。
    delivered.clear();
    engine.invoke(callFor(QStringLiteral("play.gameVersions"),
                          QJsonObject{{QStringLiteral("type"), QStringLiteral("release")},
                                      {QStringLiteral("limit"), 5}}));
    check(host.lastType == QStringLiteral("release"), "启动游戏：版本类型透传");
    check(delivered.size() == 1 &&
              delivered.constLast().status == AgentToolResult::Status::Ok &&
              delivered.constLast().data.value(QStringLiteral("versions")).toArray().size() == 5,
          "启动游戏：游戏版本按 limit 裁剪");
    // #5：总数（截断前）进 data.total，摘要写「，列出前 N 个」，头一行和详情才对得上。
    check(delivered.constLast().data.value(QStringLiteral("total")).toInt() == 60 &&
              delivered.constLast().summary.contains(QStringLiteral("列出前 5 个")),
          "★ 启动游戏：游戏版本带截断前的总数，摘要写列出前几个",
          delivered.constLast().summary);

    delivered.clear();
    engine.invoke(callFor(QStringLiteral("play.loaderVersions"),
                          QJsonObject{{QStringLiteral("minecraftVersion"), QStringLiteral("1.20.1")},
                                      {QStringLiteral("loader"), QStringLiteral("fabric")}}));
    check(delivered.size() == 1 &&
              delivered.constLast().data.value(QStringLiteral("versions")).toArray().size() == 40 &&
              delivered.constLast().data.value(QStringLiteral("truncated")).toBool(),
          "启动游戏：加载器版本最多 40 条");
    check(delivered.constLast().data.value(QStringLiteral("total")).toInt() == 50 &&
              delivered.constLast().summary.contains(QStringLiteral("列出前 40 个")),
          "★ 启动游戏：加载器版本带截断前的总数，摘要写列出前几个",
          delivered.constLast().summary);

    // 宿主回错误：按工具失败交回，不回一张空表（模型分不清「没有」和「没查到」）。
    delivered.clear();
    host.loaderError = QStringLiteral("加载器版本列表获取失败。");
    engine.invoke(callFor(QStringLiteral("play.loaderVersions"),
                          QJsonObject{{QStringLiteral("minecraftVersion"), QStringLiteral("1.20.1")},
                                      {QStringLiteral("loader"), QStringLiteral("fabric")}}));
    check(delivered.size() == 1 &&
              delivered.constLast().status == AgentToolResult::Status::Error &&
              delivered.constLast().summary == QStringLiteral("加载器版本列表获取失败。") &&
              delivered.constLast().data.value(QStringLiteral("versions")).toArray().isEmpty(),
          "★ 启动游戏：宿主回错误时 play.loaderVersions 算失败，不回空表",
          delivered.isEmpty() ? QString() : delivered.constLast().summary);
    host.loaderError.clear();

    // #5 搜整合包：不带 source 时两个源都搜，按下载量合并，标题规范化之后相同的只留一条
    // （另一家的来源进 alsoOn），截断到 limit。
    host.scripted = true;
    host.scriptedHits.clear();
    host.searchFailures.clear();
    host.searchCalls = 0;
    host.searchSources.clear();
    host.scriptedHits.insert(
        QStringLiteral("modrinth"),
        {hitFor(QStringLiteral("modrinth"), QStringLiteral("atm10"),
                QStringLiteral("All the Mods 10 - ATM10"), 10),
         hitFor(QStringLiteral("modrinth"), QStringLiteral("sodium"), QStringLiteral("Sodium"), 50)});
    host.scriptedHits.insert(
        QStringLiteral("curseforge"),
        {hitFor(QStringLiteral("curseforge"), QStringLiteral("238222"),
                QStringLiteral("all the mods 10 ATM10"), 100)});
    delivered.clear();
    engine.invoke(callFor(QStringLiteral("play.searchModpacks"),
                          QJsonObject{{QStringLiteral("query"), QStringLiteral("atm10")},
                                      {QStringLiteral("limit"), 5}}));
    const AgentToolResult merged = delivered.value(0);
    const QJsonArray mergedHits = merged.data.value(QStringLiteral("hits")).toArray();
    check(host.searchCalls == 2 &&
              host.searchSources == QStringList({QStringLiteral("modrinth"),
                                                 QStringLiteral("curseforge")}),
          "★ 启动游戏：不带 source 时两个源都搜", host.searchSources.join(QLatin1Char(',')));
    check(merged.status == AgentToolResult::Status::Ok && mergedHits.size() == 2 &&
              mergedHits.at(0).toObject().value(QStringLiteral("title")).toString() ==
                  QStringLiteral("all the mods 10 ATM10") &&
              mergedHits.at(0).toObject().value(QStringLiteral("downloads")).toDouble() == 100.0 &&
              mergedHits.at(1).toObject().value(QStringLiteral("title")).toString() ==
                  QStringLiteral("Sodium"),
          "★ 启动游戏：两个源按下载量合并",
          QString::fromUtf8(QJsonDocument(merged.data).toJson(QJsonDocument::Compact)));
    check(mergedHits.at(0).toObject().value(QStringLiteral("alsoOn")).toArray() ==
              QJsonArray{QStringLiteral("modrinth")},
          "★ 启动游戏：标题规范化之后相同的那条并掉，来源记进 alsoOn");
    check(!merged.data.contains(QStringLiteral("partial")),
          "启动游戏：两个源都取到时不带 partial");

    // 同一组参数再来一次：不再发请求，摘要说清楚结果没变。
    check(host.searchCalls == 2, "启动游戏：重复搜索前宿主只被调两次");
    const AgentToolResult repeatedSearch =
        engine.invoke(callFor(QStringLiteral("play.searchModpacks"),
                              QJsonObject{{QStringLiteral("query"), QStringLiteral("atm10")},
                                          {QStringLiteral("limit"), 5}}));
    check(host.searchCalls == 2 && repeatedSearch.status == AgentToolResult::Status::Ok &&
              repeatedSearch.data.value(QStringLiteral("hits")).toArray().size() == 2 &&
              repeatedSearch.summary.contains(QStringLiteral("结果未变")),
          "★ 启动游戏：同一组参数的搜索不再发请求", repeatedSearch.summary);

    // 一个源失败：用另一个源的结果，`partial` 记下失败的源。
    host.searchFailures = {QStringLiteral("curseforge")};
    host.searchCalls = 0;
    delivered.clear();
    engine.invoke(callFor(QStringLiteral("play.searchModpacks"),
                          QJsonObject{{QStringLiteral("query"), QStringLiteral("atm10 plus")},
                                      {QStringLiteral("limit"), 5}}));
    const AgentToolResult partialSearch = delivered.value(0);
    check(partialSearch.status == AgentToolResult::Status::Ok &&
              partialSearch.data.value(QStringLiteral("partial")).toArray() ==
                  QJsonArray{QStringLiteral("curseforge")} &&
              partialSearch.data.value(QStringLiteral("hits")).toArray().size() == 2,
          "★ 启动游戏：一个源失败时用另一个源的结果，partial 记下失败的源",
          QString::fromUtf8(QJsonDocument(partialSearch.data).toJson(QJsonDocument::Compact)));

    // 两个源都失败才算搜索失败。
    host.searchFailures = {QStringLiteral("modrinth"), QStringLiteral("curseforge")};
    delivered.clear();
    engine.invoke(callFor(QStringLiteral("play.searchModpacks"),
                          QJsonObject{{QStringLiteral("query"), QStringLiteral("atm10 broke")},
                                      {QStringLiteral("limit"), 5}}));
    check(delivered.size() == 1 &&
              delivered.constLast().status == AgentToolResult::Status::Error,
          "启动游戏：两个源都失败才算搜索失败");
    host.scripted = false;
    host.searchFailures.clear();

    delivered.clear();
    engine.invoke(callFor(QStringLiteral("play.searchModpacks"),
                          QJsonObject{{QStringLiteral("query"), QStringLiteral("create")},
                                      {QStringLiteral("limit"), 3}}));
    const AgentToolResult search = delivered.value(0);
    check(search.data.value(QStringLiteral("hits")).toArray().size() == 3,
          "启动游戏：搜索结果按 limit 裁剪");
    check(!hasUrl(search.data), "启动游戏：搜索结果不含地址");

    delivered.clear();
    engine.invoke(callFor(QStringLiteral("play.modpackVersions"),
                          QJsonObject{{QStringLiteral("source"), QStringLiteral("modrinth")},
                                      {QStringLiteral("projectId"), QStringLiteral("proj0")}}));
    const AgentToolResult versions = delivered.value(0);
    check(versions.data.value(QStringLiteral("versions")).toArray().size() == 20,
          "启动游戏：整合包版本最多 20 条");
    check(!hasUrl(versions.data), "启动游戏：整合包版本不含下载地址");
    QStringList versionKeys = versions.data.value(QStringLiteral("versions"))
                                  .toArray()
                                  .at(0)
                                  .toObject()
                                  .keys();
    versionKeys.sort();
    check(versionKeys == QStringList({QStringLiteral("fileSize"), QStringLiteral("gameVersions"),
                                      QStringLiteral("loaders"), QStringLiteral("name"),
                                      QStringLiteral("published"), QStringLiteral("versionId"),
                                      QStringLiteral("versionNumber")}),
          "启动游戏：版本行只有白名单字段", versionKeys.join(QLatin1Char(',')));
    check(versions.data.value(QStringLiteral("total")).toInt() == 25 &&
              versions.summary.contains(QStringLiteral("列出前 20 个")),
          "★ 启动游戏：整合包版本带截断前的总数，摘要写列出前几个", versions.summary);

    // 没截断：总数就是条数，摘要只写总数、不写「列出前几个」。
    host.modpackVersionCount = 3;
    delivered.clear();
    engine.invoke(callFor(QStringLiteral("play.modpackVersions"),
                          QJsonObject{{QStringLiteral("source"), QStringLiteral("modrinth")},
                                      {QStringLiteral("projectId"), QStringLiteral("proj0")}}));
    const AgentToolResult fewVersions = delivered.value(0);
    check(fewVersions.data.value(QStringLiteral("total")).toInt() == 3 &&
              fewVersions.data.value(QStringLiteral("versions")).toArray().size() == 3 &&
              !fewVersions.data.value(QStringLiteral("truncated")).toBool() &&
              fewVersions.summary == QStringLiteral("3 个版本。"),
          "★ 启动游戏：没截断时摘要只写总数", fewVersions.summary);

    // play.install：校验失败直接报错、不弹审批（P11）。校验的结果一律经 sink 交回
    // （装 Fabric 时那一发要联网，所以 `invoke()` 只能先回 Pending）。
    host.validateCalled = false;
    delivered.clear();
    const AgentToolResult invalidCall = engine.invoke(
        callFor(QStringLiteral("play.install"),
                QJsonObject{{QStringLiteral("kind"), QStringLiteral("vanilla")},
                            {QStringLiteral("instanceName"), QStringLiteral("已存在")},
                            {QStringLiteral("minecraftVersion"), QStringLiteral("1.20.1")}}));
    check(invalidCall.status == AgentToolResult::Status::Pending,
          "启动游戏：安装先等校验，" + invalidCall.summary);
    check(delivered.size() == 1 &&
              delivered.constLast().status == AgentToolResult::Status::Error,
          "启动游戏：重名直接报错");
    const AgentToolResult invalid = delivered.constLast();
    check(host.validateCalled && !host.installCalled, "启动游戏：校验失败不调宿主安装");
    check(invalid.data.value(QStringLiteral("suggestedName")).toString() ==
              QStringLiteral("已存在-2"),
          "启动游戏：错误带建议名称（P11）");

    // play.install：校验通过 → 审批请求带 approveText/denyText 与各行。
    const QJsonObject installArgs{
        {QStringLiteral("kind"), QStringLiteral("modpack")},
        {QStringLiteral("instanceName"), QStringLiteral("Create 0")},
        {QStringLiteral("minecraftVersion"), QStringLiteral("1.20.1")},
        {QStringLiteral("modpack"),
         QJsonObject{{QStringLiteral("source"), QStringLiteral("modrinth")},
                     {QStringLiteral("projectId"), QStringLiteral("proj0")},
                     {QStringLiteral("versionId"), QStringLiteral("ver0")}}},
    };
    delivered.clear();
    const AgentToolResult approvalCall =
        engine.invoke(callFor(QStringLiteral("play.install"), installArgs));
    check(approvalCall.status == AgentToolResult::Status::Pending,
          "启动游戏：审批卡也经 sink 交回");
    check(delivered.size() == 1 &&
              delivered.constLast().status == AgentToolResult::Status::ApprovalRequired,
          "启动游戏：有效参数弹审批");
    const AgentToolResult approval = delivered.constLast();
    check(approval.approval.value(QStringLiteral("approveText")).toString() ==
                  QStringLiteral("安装并启动") &&
              approval.approval.value(QStringLiteral("denyText")).toString() ==
                  QStringLiteral("取消"),
          "启动游戏：审批请求带两个按钮文字");
    check(approval.approval.value(QStringLiteral("tool")).toString() ==
              QStringLiteral("play.install"),
          "启动游戏：审批请求工具名");
    // #7 卡上的数据：整块 `play` 对象，键照方案那张表；`preview` 与 `rows` 不再发。
    const QJsonObject play = approval.approval.value(QStringLiteral("play")).toObject();
    check(play.value(QStringLiteral("instanceName")).toString() == QStringLiteral("Create 0") &&
              play.value(QStringLiteral("minecraftVersion")).toString() == QStringLiteral("1.21.1"),
          "★ 启动游戏：审批卡带 play 对象，游戏版本走 minecraftVersion",
          QString::fromUtf8(QJsonDocument(play).toJson(QJsonDocument::Compact)));
    check(play.value(QStringLiteral("loader")).toObject().value(QStringLiteral("type")).toString() ==
              QStringLiteral("NeoForge"),
          "★ 启动游戏：加载器用显示名（NeoForge）",
          play.value(QStringLiteral("loader")).toObject().value(QStringLiteral("type")).toString());
    check(play.value(QStringLiteral("modpack")).toString() ==
                  QStringLiteral("All the Mods 10 - ATM10") &&
              play.value(QStringLiteral("modpackVersion")).toString() == QStringLiteral("8.6"),
          "★ 启动游戏：整合包只放标题，版本名去掉与标题重复的前缀",
          play.value(QStringLiteral("modpackVersion")).toString());
    check(play.value(QStringLiteral("source")).toString() == QStringLiteral("CurseForge") &&
              play.value(QStringLiteral("downloadSize")).toDouble() == 205884168.0,
          "启动游戏：来源写显示名，下载大小给字节数",
          QString::fromUtf8(QJsonDocument(play).toJson(QJsonDocument::Compact)));
    // `preview` 这个键是审批请求的通封套（别的工具也用它），这里要的是**没有内容**：
    // 卡片的行全在 `play` 里，`rows` 不再发。
    check(approval.approval.value(QStringLiteral("preview")).toString().isEmpty() &&
              !approval.approval.contains(QStringLiteral("rows")),
          "★ 启动游戏：审批请求里没有 preview 文字、没有 rows",
          approval.approval.value(QStringLiteral("preview")).toString());
    check(!play.contains(QStringLiteral("java")) && !play.contains(QStringLiteral("account")),
          "★ 启动游戏：账号就绪、不用下 Java 时不带这两行");
    check(!hasUrl(approval.approval), "启动游戏：审批请求不含地址");

    // #2 / #3 卡上那两行：宿主说账号没就绪、要下 Java 时才带，引擎照原样交出去。
    host.accountRow = QStringLiteral("未登录，安装完成后需登录才能启动");
    host.javaRow = QStringLiteral("将自动下载 Java 21");
    delivered.clear();
    engine.invoke(callFor(QStringLiteral("play.install"),
                          QJsonObject{{QStringLiteral("kind"), QStringLiteral("vanilla")},
                                      {QStringLiteral("instanceName"), QStringLiteral("两行都在")},
                                      {QStringLiteral("minecraftVersion"), QStringLiteral("1.20.1")}}));
    const QJsonObject noticePlay = delivered.constLast().approval.value(QStringLiteral("play")).toObject();
    check(delivered.constLast().status == AgentToolResult::Status::ApprovalRequired &&
              noticePlay.value(QStringLiteral("account")).toString() ==
                  QStringLiteral("未登录，安装完成后需登录才能启动") &&
              noticePlay.value(QStringLiteral("java")).toString() ==
                  QStringLiteral("将自动下载 Java 21"),
          "★ 启动游戏：账号未就绪、要下载 Java 时卡上带这两行",
          QString::fromUtf8(QJsonDocument(noticePlay).toJson(QJsonDocument::Compact)));
    host.accountRow.clear();
    host.javaRow.clear();
    const QString approvalId = approval.approval.value(QStringLiteral("approvalId")).toString();
    check(!approvalId.isEmpty(), "启动游戏：审批请求带 approvalId");

    // 拒绝：不调宿主。
    const AgentToolResult denied = engine.resolveApproval(approvalId, false);
    check(denied.error.kind == Agent::ErrorKind::ApprovalDenied, "启动游戏：拒绝回 denied");
    check(!host.installCalled, "启动游戏：拒绝不调宿主安装");

    // 批准：宿主收到的参数逐字相同，结果照表回来。
    delivered.clear();
    engine.invoke(callFor(QStringLiteral("play.install"), installArgs));
    const QString secondId =
        delivered.constLast().approval.value(QStringLiteral("approvalId")).toString();
    check(!secondId.isEmpty(), "启动游戏：第二次审批请求");
    delivered.clear();  // 这一发只看批准之后的那个结果
    const AgentToolResult approved = engine.resolveApproval(secondId, true);
    check(host.installCalled, "启动游戏：批准后调宿主安装");
    check(host.lastInstall == installArgs, "启动游戏：宿主收到的参数逐字相同");
    // #13：装整合包时把搜到的那条 hit 的图标钥匙带给宿主（以前这里一路是空串，装出来的
    // 实例没有图标）。
    check(!host.lastInstallIconId.isEmpty() &&
              host.lastInstallIconId == QStringLiteral("modrinth-proj0"),
          "★ 启动游戏：install 收到那条 hit 的图标钥匙，不是空串", host.lastInstallIconId);
    check(approved.status == AgentToolResult::Status::Pending,
          "启动游戏：批准后先回 Pending");
    check(delivered.size() == 1, "启动游戏：安装结果经 sink 回来");
    check(delivered.constLast().data.value(QStringLiteral("taskId")).toString() ==
              QStringLiteral("task-1"),
          "启动游戏：结果带 taskId");
    check(!hasUrl(delivered.constLast().data), "启动游戏：安装结果不含地址");
    check(delivered.constLast().data.value(QStringLiteral("next")).toString() ==
              QStringLiteral("end_turn"),
          "★ 启动游戏：排队成功时结果带 next=end_turn（这一轮到此为止，不再 play.launch）",
          QString::fromUtf8(QJsonDocument(delivered.constLast().data).toJson(QJsonDocument::Compact)));

    // 装 Fabric：校验结果里带 Fabric API（宿主查回来的默认版，与安装页那颗「安装」一致），
    // 列表没回来时那一项不写、照样装。卡上按 #7 那张表只有 9 行，不含 Fabric API。
    host.withFabricApi = true;
    delivered.clear();
    engine.invoke(callFor(QStringLiteral("play.install"),
                          QJsonObject{{QStringLiteral("kind"), QStringLiteral("loader")},
                                      {QStringLiteral("instanceName"), QStringLiteral("Fabric 实例")},
                                      {QStringLiteral("minecraftVersion"), QStringLiteral("1.20.1")},
                                      {QStringLiteral("loader"),
                                       QJsonObject{{QStringLiteral("type"), QStringLiteral("fabric")},
                                                   {QStringLiteral("version"), QStringLiteral("latest")}}}}));
    const AgentToolResult fabricCard = delivered.constLast();
    check(fabricCard.status == AgentToolResult::Status::ApprovalRequired &&
              host.lastValidateRows.value(QStringLiteral("fabricApi")).toString() ==
                  QStringLiteral("Fabric API 0.119.3") &&
              fabricCard.approval.value(QStringLiteral("play"))
                      .toObject()
                      .value(QStringLiteral("loader"))
                      .toObject()
                      .value(QStringLiteral("type"))
                      .toString() == QStringLiteral("Fabric") &&
              !fabricCard.approval.value(QStringLiteral("play"))
                   .toObject()
                   .contains(QStringLiteral("fabricApi")),
          "★ 启动游戏：装 Fabric 时校验结果带 Fabric API，卡上的 play 对象按表不放它",
          host.lastValidateRows.value(QStringLiteral("fabricApi")).toString());
    host.withFabricApi = false;

    delivered.clear();
    engine.invoke(callFor(QStringLiteral("play.install"),
                          QJsonObject{{QStringLiteral("kind"), QStringLiteral("loader")},
                                      {QStringLiteral("instanceName"), QStringLiteral("Fabric 实例")},
                                      {QStringLiteral("minecraftVersion"), QStringLiteral("1.20.1")},
                                      {QStringLiteral("loader"),
                                       QJsonObject{{QStringLiteral("type"), QStringLiteral("fabric")},
                                                   {QStringLiteral("version"), QStringLiteral("latest")}}}}));
    const AgentToolResult noFabricCard = delivered.constLast();
    check(noFabricCard.status == AgentToolResult::Status::ApprovalRequired &&
              !host.lastValidateRows.contains(QStringLiteral("fabricApi")) &&
              !noFabricCard.approval.value(QStringLiteral("play"))
                   .toObject()
                   .contains(QStringLiteral("fabricApi")),
          "★ 启动游戏：列表没回来时校验结果不写 Fabric API");

    // 审批策略：按工具名特判（P9/P10）。
    check(AgentApprovalPolicy::decide(QStringLiteral("play.launch"), AgentRisk::Write, false) ==
              AgentApprovalPolicy::Decision::Auto,
          "启动游戏：play.launch 自动");
    check(AgentApprovalPolicy::decide(QStringLiteral("play.searchModpacks"), AgentRisk::NetworkRead,
                                      false) == AgentApprovalPolicy::Decision::Auto,
          "启动游戏：searchModpacks 自动");
    check(AgentApprovalPolicy::decide(QStringLiteral("play.install"), AgentRisk::Write, false) ==
              AgentApprovalPolicy::Decision::PerAction,
          "启动游戏：install 逐次审批");
    check(AgentApprovalPolicy::decide(QStringLiteral("play.instances"), AgentRisk::ReadOnly, false) ==
              AgentApprovalPolicy::Decision::Auto,
          "启动游戏：只读工具自动");
    check(AgentApprovalPolicy::decide(QStringLiteral("play.instances"), AgentRisk::ReadOnly, true) ==
              AgentApprovalPolicy::Decision::Auto,
          "启动游戏：外发确认不改变只读工具");

    // 外发例外：列实例在严格模式下也自动（P9）。
    {
        AgentEgressPolicy::Request request;
        request.kind = AgentEgressPolicy::Kind::InstanceListFull;
        request.toolName = QStringLiteral("play.instances");
        request.strictMode = true;
        check(AgentEgressPolicy::evaluate(request).decision == AgentEgressPolicy::Decision::Auto,
              "启动游戏：实例列表按名字自动外发（P9）");
        request.toolName.clear();
        check(AgentEgressPolicy::evaluate(request).decision ==
                  AgentEgressPolicy::Decision::Confirm,
              "启动游戏：完整实例清单本身仍逐次确认");
    }

    QStringList leaks;
    const QList<AgentToolResult> outputs{instances, search, versions, invalid, approval, denied};
    for (const AgentToolResult &output : outputs) {
        if (hasUrl(output.data) || hasUrl(output.approval) ||
            output.summary.contains(QStringLiteral("http"))) {
            leaks.append(output.summary);
        }
    }
    check(leaks.isEmpty(), "启动游戏：任何输出都不含地址", leaks.join(' '));

    engine.cancelPending();
    check(engine.handles(QStringLiteral("play.install")) &&
              !engine.handles(QStringLiteral("instance.testLaunch")),
          "启动游戏：只接自己的工具");
}
