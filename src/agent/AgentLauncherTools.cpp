/**
 * @file AgentLauncherTools.cpp
 * @brief Stage 2 启动器工具的规格、审批、`invoke()` 分发与通用结果（见 .hpp）。
 *
 * 另外四份实现按职责分文件：诊断与日志在 `AgentLauncherToolsDiagnostics.cpp`，
 * 实例只读查询在 `AgentLauncherToolsQueries.cpp`，加载器在 `AgentLauncherToolsLoader.cpp`，
 * 写工具与审批实现在 `AgentLauncherToolsWrites.cpp`；几份共用的小工具在
 * `AgentLauncherToolsInternals.hpp`。
 */

#include "AgentLauncherTools.hpp"

#include "AgentApprovalPolicy.hpp"
#include "AgentLauncherToolsInternals.hpp"
#include "AgentLogIndex.hpp"

#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonObject>
#include <QUuid>

#include <utility>

using namespace AgentLauncherToolsInternals;

namespace {

QJsonObject integerField(int maximum) {
    return QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")},
                       {QStringLiteral("maximum"), maximum}};
}

/// 带上下限的整数字段（`logs.search` 的 `maxChars` 这类有意义的下限要发给模型）。
QJsonObject boundedIntegerField(int minimum, int maximum) {
    return QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")},
                       {QStringLiteral("minimum"), minimum},
                       {QStringLiteral("maximum"), maximum}};
}

/// 日志来源键：`source` 收的是键（客户端 5 个键，或服务端会话的 `latest` / `server/<file>`），
/// 不是文件路径 —— 返回值里的路径标签不能原样传回来。
QJsonObject logSourceField() {
    return QJsonObject{
        {QStringLiteral("type"), QStringLiteral("string")},
        {QStringLiteral("maxLength"), 128},
        {QStringLiteral("description"),
         QStringLiteral("Source key (auto, instance, instance-debug, shared, launcher; "
                        "or latest / server/<file> in server sessions), not a file path; "
                        "reuse resolvedSource.")}};
}

bool isValidLogSourceKey(const QString &source) {
    if (source.isEmpty()) return true;
    static const QStringList known{QStringLiteral("auto"), QStringLiteral("instance"),
                                   QStringLiteral("instance-debug"), QStringLiteral("shared"),
                                   QStringLiteral("launcher"), QStringLiteral("latest")};
    if (known.contains(source)) return true;
    if (source.startsWith(QStringLiteral("server/"))) {
        const QString file = source.mid(int(qstrlen("server/")));
        return !file.isEmpty() && file.size() <= 120 && file != QStringLiteral(".") &&
               file != QStringLiteral("..") && !file.contains(QLatin1Char('/')) &&
               !file.contains(QLatin1Char('\\')) && !file.contains(QLatin1Char(':'));
    }
    return false;
}

QJsonObject stringField(const QString &type, int maxLength) {
    return QJsonObject{{QStringLiteral("type"), type}, {QStringLiteral("maxLength"), maxLength}};
}

QJsonObject enumField(const QStringList &values) {
    return QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                       {QStringLiteral("enum"), QJsonArray::fromStringList(values)}};
}

QJsonObject objectSchema(const QStringList &required, const QJsonObject &properties) {
    return QJsonObject{{QStringLiteral("type"), QStringLiteral("object")},
                       {QStringLiteral("required"), QJsonArray::fromStringList(required)},
                       {QStringLiteral("properties"), properties},
                       {QStringLiteral("additionalProperties"), false}};
}

AgentToolSpec spec(const QString &name, const QString &displayName, const QString &description,
                   AgentRisk risk, const QJsonObject &schema,
                   const QMap<QString, QString> &argAliases = {}) {
    AgentToolSpec out{name, displayName, description, risk, schema};
    out.argAliases = argAliases;
    return out;
}

}  // namespace

QList<AgentToolSpec> AgentLauncherTools::specs() {
    QList<AgentToolSpec> list;
    list.append(spec(QStringLiteral("instance.list"),
                     QCoreApplication::translate("AgentLauncherTools", "列出实例"),
                     QStringLiteral("默认只返回实例总数；detail=full 返回名称/版本/加载器，需要逐次确认，"
                                    "不返回绝对路径与账户信息。"),
                     AgentRisk::ReadOnly,
                     objectSchema({}, {{QStringLiteral("detail"),
                                        enumField({QStringLiteral("summary"),
                                                   QStringLiteral("full")})}})));
    list.append(spec(QStringLiteral("instance.context"),
                     QCoreApplication::translate("AgentLauncherTools", "查看锁定实例"),
                     QStringLiteral("返回本会话锁定实例的元数据摘要；未锁定实例时拒绝。"),
                     AgentRisk::ReadOnly, objectSchema({}, {})));
    list.append(spec(QStringLiteral("diagnostics.startup"),
                     QCoreApplication::translate("AgentLauncherTools", "启动诊断"),
                     QStringLiteral("跑一遍启动诊断；结果按字段白名单投影，不含路径与账户。"),
                     AgentRisk::ReadOnly, objectSchema({}, {})));
    list.append(spec(QStringLiteral("diagnostics.crash"),
                     QCoreApplication::translate("AgentLauncherTools", "崩溃诊断"),
                     QStringLiteral("读最近一次异常退出事实与规则提示；不猜具体模组。"),
                     AgentRisk::ReadOnly, objectSchema({}, {})));
    list.append(spec(QStringLiteral("logs.tail"),
                     QCoreApplication::translate("AgentLauncherTools", "看日志结尾"),
                     QStringLiteral("读日志末尾若干行（最多 500）；source 选来源键（默认 auto），"  // i18n-ignore
                                    "结果带 resolvedSource 与 availableSources；已脱敏，不含本机路径。"  // i18n-ignore
                                    "另带 failureSummary / failureSignals（致命）与 nonFatalSignals"  // i18n-ignore
                                    "（authlib 401、DNS、更新检查这类环境噪音，不算失败）。"),  // i18n-ignore
                     AgentRisk::ReadOnly,
                     objectSchema({}, {{QStringLiteral("lines"),
                                        QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")},
                                                    {QStringLiteral("maximum"), kLogTailLinesMax}}},
                                       {QStringLiteral("source"), logSourceField()}}),
                     {{QStringLiteral("limit"), QStringLiteral("lines")},
                      {QStringLiteral("lineCount"), QStringLiteral("lines")},
                      {QStringLiteral("maxLines"), QStringLiteral("lines")}}));
    list.append(spec(QStringLiteral("crash.list"),
                     QCoreApplication::translate("AgentLauncherTools", "列崩溃报告"),
                     QStringLiteral("默认只给条数与最新一份的概况；detail=full 列文件名，需要逐次确认。"),
                     AgentRisk::ReadOnly,
                     objectSchema({}, {{QStringLiteral("detail"),
                                        enumField({QStringLiteral("summary"),
                                                   QStringLiteral("full")})}})));
    list.append(spec(QStringLiteral("diagnostics.crashSnapshot"),
                     QCoreApplication::translate("AgentLauncherTools", "崩溃快照"),
                     QStringLiteral("解析最新一份崩溃报告（或日志尾）：环境、阶段、异常链、"  // i18n-ignore
                                    "模组嫌疑与命中规则；报告头部提到的模组只算线索。"  // i18n-ignore
                                    "结果带 reportInstanceId / matchesLockedInstance / reportAgeHours；"  // i18n-ignore
                                    "报告不属于锁定实例时 suspects 与 recommendedTests 清空，"  // i18n-ignore
                                    "直接改用 latestLaunch、logs.tail 与 instance.testLaunch。"),  // i18n-ignore
                     AgentRisk::ReadOnly,
                     objectSchema({}, {{QStringLiteral("reportId"),
                                        stringField(QStringLiteral("string"), 128)}})));
    list.append(spec(QStringLiteral("logs.search"),
                     QCoreApplication::translate("AgentLauncherTools", "搜索日志"),
                     QStringLiteral("按字面量（不分大小写）搜脱敏日志，带行号与上下文，最多 200 条。"  // i18n-ignore
                                    "正文预算 maxChars 默认 %1（%2–%3），超出后剩下的命中只计数；"  // i18n-ignore
                                    "countOnly=true 只回 totalMatches，不返回正文。"  // i18n-ignore
                                    "上下文行数用 before/after，不是 contextLines。")  // i18n-ignore
                         .arg(kLogSearchCharsMax)
                         .arg(kLogSearchCharsMin)
                         .arg(kLogSearchCharsMax),
                     AgentRisk::ReadOnly,
                     objectSchema({QStringLiteral("query")},
                                  {{QStringLiteral("query"), stringField(QStringLiteral("string"), 400)},
                                   {QStringLiteral("source"), logSourceField()},
                                   {QStringLiteral("before"), integerField(10)},
                                   {QStringLiteral("after"), integerField(10)},
                                   {QStringLiteral("maxMatches"),
                                    integerField(AgentLogIndex::maxMatchesLimit())},
                                   {QStringLiteral("maxChars"),
                                    boundedIntegerField(kLogSearchCharsMin, kLogSearchCharsMax)},
                                   {QStringLiteral("countOnly"),
                                    QJsonObject{{QStringLiteral("type"), QStringLiteral("boolean")}}}}),
                     {{QStringLiteral("limit"), QStringLiteral("maxMatches")},
                      {QStringLiteral("maxResults"), QStringLiteral("maxMatches")}}));
    list.append(spec(QStringLiteral("logs.readRange"),
                     QCoreApplication::translate("AgentLauncherTools", "按行读日志"),
                     QStringLiteral("从 startLine（从 1 起）读 lineCount 行脱敏日志，默认 %1 行、最多 %2 行，"  // i18n-ignore
                                    "没有 endLine。maxChars 是本次调用的总字符预算（默认 %3，最多 %4）："  // i18n-ignore
                                    "放不下时提前结束并给 nextStartLine；续读把 nextStartLine 传回 startLine、"  // i18n-ignore
                                    "resolvedSource 传给 source，nextStartLine 为 null 表示读完。"  // i18n-ignore
                                    "结果带 truncatedBy（char_budget / line_count / eof）与 suggestedNext；"  // i18n-ignore
                                    "超长行截断并标 truncatedLine。")  // i18n-ignore
                         .arg(kLogRangeLinesDefault)
                         .arg(AgentLogIndex::maxLinesLimit())
                         .arg(kLogRangeCharsDefault)
                         .arg(AgentLogIndex::maxCharsLimit()),
                     AgentRisk::ReadOnly,
                     objectSchema({QStringLiteral("startLine")},
                                  {{QStringLiteral("source"), logSourceField()},
                                   {QStringLiteral("startLine"),
                                    QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")},
                                                {QStringLiteral("minimum"), 1}}},
                                   {QStringLiteral("lineCount"),
                                    integerField(AgentLogIndex::maxLinesLimit())},
                                   {QStringLiteral("maxChars"),
                                    integerField(AgentLogIndex::maxCharsLimit())}}),
                     {{QStringLiteral("lines"), QStringLiteral("lineCount")},
                      {QStringLiteral("limit"), QStringLiteral("lineCount")},
                      {QStringLiteral("count"), QStringLiteral("lineCount")}}));
    list.append(spec(QStringLiteral("crash.readFull"),
                     QCoreApplication::translate("AgentLauncherTools", "读崩溃报告全文"),
                     QStringLiteral("把整份崩溃报告脱敏后存成 artifact，只返回分段目录与摘要；"  // i18n-ignore
                                    "原文用 artifact.read 按偏移读。"),  // i18n-ignore
                     AgentRisk::ReadOnly,
                     objectSchema({QStringLiteral("reportId")},
                                  {{QStringLiteral("reportId"),
                                    stringField(QStringLiteral("string"), 128)}})));
    list.append(spec(QStringLiteral("instance.integrity"),
                     QCoreApplication::translate("AgentLauncherTools", "完整性检查"),
                     QStringLiteral("按现有完整性判据扫一遍；只给分组计数，不给路径；可能耗时数秒。"),
                     AgentRisk::ReadOnly, objectSchema({}, {})));
    list.append(spec(QStringLiteral("instance.classpath"),
                     QCoreApplication::translate("AgentLauncherTools", "类路径检查"),
                     QStringLiteral("只读：检查这个实例启动时真正会放进 classpath 的条目"  // i18n-ignore
                                    "（客户端 jar / 库 / 兄弟 jar，与启动同一条判据）。"  // i18n-ignore
                                    "默认 detail=summary：无缺失时只回计数、kindCounts 与空 missing；"  // i18n-ignore
                                    "有缺失或传 detail=full 时返回逐条 entries。"),  // i18n-ignore
                     AgentRisk::ReadOnly,
                     objectSchema({}, {{QStringLiteral("detail"),
                                        enumField({QStringLiteral("summary"),
                                                   QStringLiteral("full")})}})));
    list.append(spec(QStringLiteral("mods.list"),
                     QCoreApplication::translate("AgentLauncherTools", "列模组"),
                     QStringLiteral("默认只返回数量与启停统计；detail=full 返回完整文件名，逐次确认。"),
                     AgentRisk::ReadOnly,
                     objectSchema({}, {{QStringLiteral("detail"),
                                        enumField({QStringLiteral("summary"),
                                                   QStringLiteral("full")})}})));
    list.append(spec(QStringLiteral("mods.setEnabled"),
                     QCoreApplication::translate("AgentLauncherTools", "启停模组"),
                     QStringLiteral("只改扩展名（.jar ↔ .jar.disabled），可原路改回。"),  // i18n-ignore
                     AgentRisk::Write,
                     objectSchema({QStringLiteral("fileName"), QStringLiteral("enabled")},
                                  {{QStringLiteral("fileName"),
                                    stringField(QStringLiteral("string"), 260)},
                                   {QStringLiteral("enabled"),
                                    QJsonObject{{QStringLiteral("type"), QStringLiteral("boolean")}}},
                                   {QStringLiteral("workspaceId"),
                                    stringField(QStringLiteral("string"), 80)}})));
    list.append(spec(QStringLiteral("mods.remove"),
                     QCoreApplication::translate("AgentLauncherTools", "删除模组文件"),
                     QStringLiteral("删除事务工作区里的一个模组文件（.jar 或 .jar.disabled），"  // i18n-ignore
                                    "必须带 workspaceId；提交前不动原实例。"),  // i18n-ignore
                     AgentRisk::Write,
                     objectSchema({QStringLiteral("fileName"), QStringLiteral("workspaceId")},
                                  {{QStringLiteral("fileName"),
                                    stringField(QStringLiteral("string"), 260)},
                                   {QStringLiteral("workspaceId"),
                                    stringField(QStringLiteral("string"), 80)}})));
    list.append(spec(QStringLiteral("settings.get"),
                     QCoreApplication::translate("AgentLauncherTools", "读启动器设置"),
                     QStringLiteral("只返回白名单键的非路径字段。"), AgentRisk::ReadOnly,
                     objectSchema({}, {})));
    list.append(spec(QStringLiteral("settings.set"),
                     QCoreApplication::translate("AgentLauncherTools", "改启动器设置"),
                     QStringLiteral("只允许白名单键；记录旧值与新值。"), AgentRisk::Write,
                     objectSchema({QStringLiteral("key"), QStringLiteral("value")},
                                  {{QStringLiteral("key"), enumField(settingsKeys())},
                                   {QStringLiteral("value"),
                                    QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                                                {QStringLiteral("maxLength"), 2048},
                                                {QStringLiteral("description"),
                                                 QStringLiteral("Setting value as a string (e.g. \"true\", \"4096\").")}}},
                                   {QStringLiteral("workspaceId"),
                                    stringField(QStringLiteral("string"), 80)}})));
    list.append(spec(QStringLiteral("java.list"),
                     QCoreApplication::translate("AgentLauncherTools", "列本机 Java"),
                     QStringLiteral("只返回主版本等非路径字段，不接收任何参数；"  // i18n-ignore
                                    "结果 data.details 列出 major/available/autoSelected。"),  // i18n-ignore
                     AgentRisk::ReadOnly, objectSchema({}, {})));
    list.append(spec(QStringLiteral("java.select"),
                     QCoreApplication::translate("AgentLauncherTools", "选择本机 Java"),
                     QStringLiteral("从本机已发现的 Java 主版本里选一个写入设置；不接收或返回路径，需要确认。"),  // i18n-ignore
                     AgentRisk::Write,
                     objectSchema({QStringLiteral("major")},
                                  {{QStringLiteral("major"),
                                    QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")},
                                                {QStringLiteral("minimum"), 1},
                                                {QStringLiteral("maximum"), 999}}}})));
    list.append(spec(QStringLiteral("memory.suggest"),
                     QCoreApplication::translate("AgentLauncherTools", "内存建议"),
                     QStringLiteral("按现有纯函数给推荐 Xmx/Xms；只说不写。"), AgentRisk::ReadOnly,
                     objectSchema({}, {})));
    list.append(spec(QStringLiteral("backup.list"),
                     QCoreApplication::translate("AgentLauncherTools", "列备份"),
                     QStringLiteral("列维护备份的 owner/source/时间/大小，来源会话删除也列得出。"),
                     AgentRisk::ReadOnly, objectSchema({}, {})));
    list.append(spec(QStringLiteral("backup.create"),
                     QCoreApplication::translate("AgentLauncherTools", "创建备份"),
                     QStringLiteral("备份所选范围；owner=agent 写入 maintenance。"),
                     AgentRisk::Write,
                     objectSchema({QStringLiteral("reason")},
                                  {{QStringLiteral("reason"),
                                    stringField(QStringLiteral("string"), 200)},
                                   {QStringLiteral("scopes"),
                                    QJsonObject{{QStringLiteral("type"), QStringLiteral("array")},
                                                {QStringLiteral("maxItems"), 4}}}})));
    list.append(spec(QStringLiteral("backup.restore"),
                     QCoreApplication::translate("AgentLauncherTools", "恢复备份"),
                     QStringLiteral("恢复前先做一份快照；每次审批；共享/外部备份只引用不改写。"),
                     AgentRisk::Destructive,
                     objectSchema({QStringLiteral("backupId")},
                                  {{QStringLiteral("backupId"),
                                    stringField(QStringLiteral("string"), 64)}})));
    list.append(spec(QStringLiteral("upgrade.inspect"),
                     QCoreApplication::translate("AgentLauncherTools", "升级检查"),
                     QStringLiteral("只读：列出最多 40 个已安装的其他本地实例。detail=full 带兼容性说明，"  // i18n-ignore
                                    "targetId 可精确查全部本地实例。列表缺项不能判定升级向导不支持该版本。"  // i18n-ignore
                                    "复查升级失败请用报告中的版本参数调用 upgrade.preflight。"),  // i18n-ignore
                     AgentRisk::ReadOnly,
                     objectSchema({}, {{QStringLiteral("targetId"),
                                        stringField(QStringLiteral("string"), 64)},
                                       {QStringLiteral("detail"),
                                        enumField({QStringLiteral("summary"),
                                                   QStringLiteral("full")})}})));
    list.append(spec(QStringLiteral("upgrade.preflight"),
                     QCoreApplication::translate("AgentLauncherTools", "升级预检"),
                     QStringLiteral("只读：用与执行同一套计划算出目标版本下每个模组的替换发行版与依赖闭包，"  // i18n-ignore
                                    "返回可解 / 不可解与原因；不下载、不写盘。"  // i18n-ignore
                                    "行里带 pinnedVersionId / pinnedBy 的，是被父发行版的精确前置要求锁在这一版"  // i18n-ignore
                                    "（可能不是平台最新版）；升级向导的预览按这份结果回写并锁定，不要让用户再去挑版本。"  // i18n-ignore
                                    "复查升级报告或生成副本时直接传 gameVersion、loader、loaderVersion，省略 targetId。"  // i18n-ignore
                                    "targetId 只认另一份已安装的本地实例 ID，不能拼接版本和加载器来猜。"  // i18n-ignore
                                    "平台查询只发模组文件的 SHA-1，不发文件名。"),  // i18n-ignore
                     AgentRisk::NetworkRead,
                     objectSchema({},
                                  {{QStringLiteral("targetId"),
                                    stringField(QStringLiteral("string"), 64)},
                                   {QStringLiteral("gameVersion"),
                                    stringField(QStringLiteral("string"), 32)},
                                   {QStringLiteral("loader"),
                                    enumField({QStringLiteral("vanilla"),
                                               QStringLiteral("fabric"),
                                               QStringLiteral("forge"),
                                               QStringLiteral("neoforge"),
                                               QStringLiteral("quilt")})},
                                   {QStringLiteral("loaderVersion"),
                                    stringField(QStringLiteral("string"), 64)}})));
    list.append(spec(QStringLiteral("loader.listVersions"),
                     QCoreApplication::translate("AgentLauncherTools", "列出加载器版本"),
                     QStringLiteral("只读：列出这个 Minecraft 版本可装的加载器版本（新到旧），"
                                    "标出稳定档；不装任何东西。"),
                     AgentRisk::ReadOnly,
                     objectSchema({}, {{QStringLiteral("loader"),
                                        stringField(QStringLiteral("string"), 16)},
                                       {QStringLiteral("minecraftVersion"),
                                        stringField(QStringLiteral("string"), 32)}})));
    list.append(spec(QStringLiteral("loader.install"),
                     QCoreApplication::translate("AgentLauncherTools", "安装加载器版本"),
                     QStringLiteral("把指定加载器版本装成独立的版本目录（versions/<loaderId>/），"  // i18n-ignore
                                    "不改任何实例；装出来的是扁平自包含目录（自带客户端与库），"  // i18n-ignore
                                    "装完用 loader.attach 切过去。"),  // i18n-ignore
                     AgentRisk::Destructive,
                     objectSchema({QStringLiteral("loaderVersion")},
                                  {{QStringLiteral("loaderVersion"),
                                    stringField(QStringLiteral("string"), 32)},
                                   {QStringLiteral("loader"), stringField(QStringLiteral("string"), 16)},
                                   {QStringLiteral("reason"), stringField(QStringLiteral("string"), 300)}})));
    list.append(spec(QStringLiteral("loader.attach"),
                     QCoreApplication::translate("AgentLauncherTools", "切换实例加载器"),
                     QStringLiteral("把锁定实例切到一个已装好的加载器目录：扁平实例原子替换整份版本 json"  // i18n-ignore
                                    "（libraries / mainClass / 参数）并同步 wtfml.meta，继承型实例只改"  // i18n-ignore
                                    " inheritsFrom；改前存可校验快照，可用 loader.rollback 还原；旧目录保留。"),  // i18n-ignore
                     AgentRisk::Destructive,
                     objectSchema({QStringLiteral("loaderId")},
                                  {{QStringLiteral("loaderId"), stringField(QStringLiteral("string"), 64)}})));
    list.append(spec(QStringLiteral("loader.verify"),
                     QCoreApplication::translate("AgentLauncherTools", "核对加载器状态"),
                     QStringLiteral("只读：实例现在挂在哪个加载器目录、那个目录在不在、"
                                    "与期望的加载器版本是否一致。"),
                     AgentRisk::ReadOnly,
                     objectSchema({}, {{QStringLiteral("expectLoaderVersion"),
                                        stringField(QStringLiteral("string"), 32)}})));
    list.append(spec(QStringLiteral("loader.rollback"),
                     QCoreApplication::translate("AgentLauncherTools", "回滚加载器切换"),
                     QStringLiteral("把实例恢复到上次 loader.attach 之前：还原版本 json、wtfml.meta 与"  // i18n-ignore
                                    "客户端 jar（记录里有哪几份就还原哪几份）；可重复调用。"),  // i18n-ignore
                     AgentRisk::Write,
                     objectSchema({}, {{QStringLiteral("recordId"),
                                        stringField(QStringLiteral("string"), 80)}})));
    list.append(spec(QStringLiteral("loader.inspect"),
                     QCoreApplication::translate("AgentLauncherTools", "检查加载器升级"),
                     QStringLiteral("只读：对比实例加载器的当前版本与可用版本，说明能否升、"  // i18n-ignore
                                    "升到哪版，并回报实例的 Minecraft 版本及来源；"  // i18n-ignore
                                    "可传 minecraftVersion 指定版本。"),  // i18n-ignore
                     AgentRisk::ReadOnly,
                     objectSchema({}, {{QStringLiteral("targetVersion"),
                                        stringField(QStringLiteral("string"), 32)},
                                       {QStringLiteral("minecraftVersion"),
                                        stringField(QStringLiteral("string"), 32)}})));
    list.append(spec(QStringLiteral("upgrade.openWizard"),
                     QCoreApplication::translate("AgentLauncherTools", "打开升级向导"),
                     QStringLiteral("打开现有升级页，由用户在原界面里选择与确认。"), AgentRisk::ReadOnly,
                     objectSchema({}, {})));
    list.append(spec(QStringLiteral("launcher.openPage"),
                     QCoreApplication::translate("AgentLauncherTools", "打开启动器页面"),
                     QStringLiteral("只打开已有入口（实例设置/日志/备份/完整性），不执行写操作。"),
                     AgentRisk::ReadOnly,
                     objectSchema({QStringLiteral("page")},
                                  {{QStringLiteral("page"),
                                    enumField({QStringLiteral("instance-settings"),
                                               QStringLiteral("logs"),
                                               QStringLiteral("backups"),
                                               QStringLiteral("integrity")})}})));
    list.append(spec(QStringLiteral("server.overview"),
                     QCoreApplication::translate("AgentLauncherTools", "查看服务端概况"),
                     QStringLiteral("读会话关联的那台服务端的概况：端类型与版本、端口、装好没有、"  // i18n-ignore
                                    "Java 与内存设置、JVM 参数（路径已遮挡）、server.properties 里与"  // i18n-ignore
                                    "性能相关的键、mods/ 与 plugins/ 的 jar 数，以及 logs/latest.log 里"  // i18n-ignore
                                    " \"Can't keep up\" 的次数与最后一次落后的毫秒/刻数。只读、不含本机路径；"  // i18n-ignore
                                    "只在服务端会话里可用。"),  // i18n-ignore
                     AgentRisk::ReadOnly, objectSchema({}, {})));
    const QList<AgentToolSpec> resourceTools = resourceSpecs();
    for (const AgentToolSpec &item : resourceTools) list.append(item);
    return list;
}

QStringList AgentLauncherTools::settingsKeys() {
    return {QStringLiteral("memory.auto"),
            QStringLiteral("memory.xmx"),
            QStringLiteral("memory.xms"),
            QStringLiteral("java.autoSelect"),
            QStringLiteral("java.path"),
            QStringLiteral("args.extraJvm"),
            QStringLiteral("launch.wrapper"),
            QStringLiteral("launch.afterLaunch"),
            QStringLiteral("launch.showGameLog"),
            QStringLiteral("launch.processPriority")};
}

bool AgentLauncherTools::isLauncherTool(const QString &internalName) {
    for (const AgentToolSpec &item : specs()) {
        if (item.name == internalName) return true;
    }
    return false;
}

AgentLauncherTools::AgentLauncherTools(AgentLauncherHost *host, ContextProvider provider)
    : m_host(host), m_provider(std::move(provider)) {}

AgentLauncherTools::~AgentLauncherTools() { m_alive->store(false); }

AgentToolResult AgentLauncherTools::runHostAsync(
    const Agent::ToolCall &call, const QString &pendingSummary, const QString &startErrorCode,
    const std::function<bool(const AgentToolSink &sink, QString *problem)> &begin) {
    struct Slot {
        bool returned = false;  ///< begin() 已经返回（之后的回调才是异步交付）
        bool has = false;
        AgentToolResult result;
    };
    const auto slot = std::make_shared<Slot>();
    const auto alive = m_alive;
    m_async.insert(call.id, call);
    const AgentToolSink sink = [this, call, slot, alive](const Agent::ToolCall &,
                                                         const AgentToolResult &result) {
        if (!alive->load()) return;  // 引擎已随关窗销毁
        if (!slot->returned) {
            // 宿主当场就给了答案：等 begin() 返回后由调用方直接交回，不走 sink。
            slot->has = true;
            slot->result = result;
            return;
        }
        if (!m_async.contains(call.id)) return;  // 已取消
        deliver(call, result);
    };
    QString problem;
    const bool started = begin(sink, &problem);
    slot->returned = true;
    if (!started) {
        m_async.remove(call.id);
        return errorResult(Agent::ErrorKind::ToolError,
                           problem.isEmpty()
                               ? QCoreApplication::translate("AgentLauncherTools", "操作未能开始。")
                               : problem,
                           startErrorCode);
    }
    if (slot->has) {
        m_async.remove(call.id);
        return slot->result;
    }
    AgentToolResult pending;
    pending.status = AgentToolResult::Status::Pending;
    pending.summary = pendingSummary;
    return pending;
}
QJsonArray AgentLauncherTools::schemas() const {
    QJsonArray result;
    for (const AgentToolSpec &item : specs()) {
        result.append(QJsonObject{
            {QStringLiteral("type"), QStringLiteral("function")},
            {QStringLiteral("function"),
             QJsonObject{{QStringLiteral("name"), AgentToolRegistry::wireName(item.name)},
                         {QStringLiteral("description"), item.description},
                         {QStringLiteral("parameters"), item.schema}}}});
    }
    return result;
}

bool AgentLauncherTools::handles(const QString &internalName) const {
    return isLauncherTool(internalName);
}

bool AgentLauncherTools::allowsConcurrentRead(const Agent::ToolCall &call) const {
    // 升级预检本身已做有界并发联网查询且带总预算，避免同批再并发叠发多个预检任务。
    if (AgentToolRegistry::internalName(call.name) == QLatin1String("upgrade.preflight")) {
        return false;
    }
    // 其余只读调用之间不共享在飞状态：`m_async` 按 call.id 记账，`resources.search` 的那一份
    // 汇总也是每次调用自己的。写类工具到不了这里（Loop 只对只读/联网读问这一句）。
    return true;
}

void AgentLauncherTools::cancelPending() {
    if (m_host != nullptr) m_host->cancelUpgradePreflights();
    // 卡片作废：宿主里那几份 plan 一并丢掉（含下载地址，不留到下一次新预览）。
    for (const Pending &pending : std::as_const(m_pending)) {
        if (pending.kind == Pending::Kind::ResourceInstall &&
            m_host != nullptr && !pending.resourceToken.isEmpty()) {
            m_host->discardResourcePreview(pending.resourceToken);
        }
    }
    m_pending.clear();
    const QList<Agent::ToolCall> calls = m_async.values();
    m_async.clear();
    if (m_sink == nullptr) return;
    for (const Agent::ToolCall &call : calls) {
        m_sink(call, errorResult(Agent::ErrorKind::Cancelled,
                                 QCoreApplication::translate("AgentLauncherTools",
                                                             "本次操作已取消。")));
    }
}

void AgentLauncherTools::deliver(const Agent::ToolCall &call, const AgentToolResult &result) {
    m_async.remove(call.id);
    if (m_sink != nullptr) m_sink(call, result);
}

AgentToolResult AgentLauncherTools::resolveSessionApproval(const QString &approvalId) {
    const auto it = m_pending.constFind(approvalId);
    if (it != m_pending.constEnd() && !(it->context.strictEgress || m_strictEgress)) {
        // 平台查询档：用户点「本会话允许」之后，同一会话同一实例不再逐次确认。
        const QString internal = AgentToolRegistry::internalName(it->call.name);
        if (AgentApprovalPolicy::tierOf(internal, AgentToolRegistry::find(internal).risk) ==
            AgentApprovalPolicy::Tier::PlatformQuery) {
            m_platformApproved.insert(it->context.sessionId + QLatin1Char('\n') +
                                      it->context.instanceId);
        }
    }
    return resolveApproval(approvalId, true);
}

QJsonObject AgentLauncherTools::egressJson(const AgentEgressPolicy::Result &result,
                                           const AgentEgressPolicy::Kind kind) const {
    return QJsonObject{{QStringLiteral("kind"), AgentEgressPolicy::kindKey(kind)},
                       {QStringLiteral("decision"), AgentEgressPolicy::decisionKey(result.decision)},
                       {QStringLiteral("reason"), result.reason},
                       {QStringLiteral("redactionHits"), result.redactionHits}};
}

bool AgentLauncherTools::autoNotice(const AgentEgressPolicy::Result &result) const {
    return result.decision == AgentEgressPolicy::Decision::Auto && result.needsNotice;
}

AgentToolResult AgentLauncherTools::errorResult(Agent::ErrorKind kind,
                                                const QString &message,
                                                const QString &errorCode) const {
    AgentToolResult result;
    result.status = kind == Agent::ErrorKind::EgressBlocked ? AgentToolResult::Status::Blocked
                                                            : AgentToolResult::Status::Error;
    result.summary = message;
    result.error.kind = kind;
    result.error.message = message;
    if (!errorCode.isEmpty()) result.data.insert(QStringLiteral("errorCode"), errorCode);
    return result;
}

AgentToolResult AgentLauncherTools::autoResult(const QJsonObject &data, const QString &summary,
                                               const QJsonObject &egress, bool notice) {
    AgentToolResult result;
    result.status = AgentToolResult::Status::Ok;
    result.summary = summary;
    result.data = data;
    result.data.insert(QStringLiteral("egress"), egress);
    result.data.insert(QStringLiteral("autoReadNotice"), notice);
    return result;
}

AgentToolResult AgentLauncherTools::deliverRead(const AgentToolContext &context,
                                                const Agent::ToolCall &call,
                                                AgentEgressPolicy::Kind kind,
                                                const QString &relative, const QString &content,
                                                const QString &displayName, const QString &summary,
                                                const QString &preview, const QJsonObject &data) {
    AgentEgressPolicy::Request request;
    request.kind = kind;
    request.relativePath = relative;
    request.content = content;
    request.strictMode = context.strictEgress || m_strictEgress;
    // 自动审批 / 完全访问档：实例内已脱敏的只读内容不再逐次确认（严格模式仍逐次）。
    request.autoApproveReads = context.permissionMode != AgentPermissionMode::Ask;
    const AgentEgressPolicy::Result egress = AgentEgressPolicy::evaluate(request);
    AgentApprovalPolicy::Context policy;
    policy.sessionId = context.sessionId;
    policy.instanceId = context.instanceId;
    policy.strictEgress = context.strictEgress || m_strictEgress;
    policy.permissionMode = context.permissionMode;
    policy.hasEgressDecision = true;
    policy.egressDecision = egress.decision;
    policy.egressReason = egress.reason;
    policy.modPlatformSessionApproved =
        m_platformApproved.contains(context.sessionId + QLatin1Char('\n') + context.instanceId);
    const AgentApprovalPolicy::Verdict verdict = AgentApprovalPolicy::decide(call, policy);
    if (verdict.action == AgentApprovalPolicy::Action::Block) {
        // D11 的外发硬阻断与「当前权限档不支持」分开报，其余一刀都不该在这里出现。
        return errorResult(verdict.blockKind == AgentApprovalPolicy::BlockKind::Egress
                               ? Agent::ErrorKind::EgressBlocked
                               : Agent::ErrorKind::ToolError,
                           verdict.reason,
                           verdict.blockKind == AgentApprovalPolicy::BlockKind::Egress
                               ? QStringLiteral("permission_denied")
                               : QStringLiteral("unsupported_operation"));
    }
    const QJsonObject egressObject = egressJson(egress, kind);
    if (verdict.action == AgentApprovalPolicy::Action::Allow) {
        return autoResult(data, summary, egressObject, autoNotice(egress));
    }
    Pending pending;
    pending.kind = Pending::Kind::Generic;
    pending.call = call;
    pending.context = context;
    pending.egress = egressObject;
    pending.data = data;
    pending.displayName = displayName;
    pending.summary = summary;
    pending.preview = preview;
    AgentToolResult result = approvalRequired(
        pending, displayName, summary, preview, QString(),
        verdict.sessionAllowAvailable
            ? QCoreApplication::translate("AgentLauncherTools", "本会话内不再询问。")
            : QCoreApplication::translate("AgentLauncherTools",
                                          "不提供本会话放行，每次均需重新确认。"),
        egressObject);
    // 策略回退到逐次确认的原因贴到卡上：切了自动审批 / 完全访问仍弹卡时，用户能一眼看出原因。
    AgentApprovalPolicy::annotateApprovalReason(verdict, &result);
    // 平台查询档的会话放行由 `decide()` 在 verdict 上标（`resources.search` 这类只发标识的请求）。
    if (verdict.sessionAllowAvailable) {
        result.approval.insert(QStringLiteral("sessionAllowAvailable"), true);
    }
    return result;
}

AgentToolResult AgentLauncherTools::approvalRequired(const Pending &pending,
                                                     const QString &displayName,
                                                     const QString &summary,
                                                     const QString &preview, const QString &diff,
                                                     const QString &backupHint,
                                                     const QJsonObject &egress) {
    const QString approvalId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    const AgentToolSpec toolSpec = AgentToolRegistry::find(pending.call.name);
    QJsonObject request = AgentApprovalPolicy::request(
        pending.call.name,
        displayName.isEmpty() ? toolSpec.displayName : displayName,
        pending.call.arguments.value(QStringLiteral("path")).toString().isEmpty()
            ? pending.context.instanceName
            : pending.call.arguments.value(QStringLiteral("path")).toString(),
        summary, preview, diff, backupHint, egress,
        pending.context.strictEgress || m_strictEgress);
    request.insert(QStringLiteral("approvalId"), approvalId);
    if (!pending.rows.isEmpty()) request.insert(QStringLiteral("rows"), pending.rows);
    if (!pending.approveText.isEmpty()) {
        request.insert(QStringLiteral("approveText"), pending.approveText);
    }
    if (!pending.denyText.isEmpty()) request.insert(QStringLiteral("denyText"), pending.denyText);
    m_pending.insert(approvalId, pending);
    AgentToolResult result;
    result.status = AgentToolResult::Status::ApprovalRequired;
    result.summary = summary;
    result.approval = request;
    return result;
}

AgentToolResult AgentLauncherTools::invoke(const Agent::ToolCall &call) {
    const QString internal = AgentToolRegistry::internalName(call.name);
    const AgentToolSpec toolSpec = AgentToolRegistry::find(internal);
    if (!isLauncherTool(internal)) {
        return errorResult(Agent::ErrorKind::ToolError, QCoreApplication::translate("AgentLauncherTools", "未知工具。"),
                           QStringLiteral("unsupported_operation"));
    }
    // `resources.*` 不收实例 id：没锁定实例由宿主按会话锁回答（`no_instance`），
    // 所以上下文里实例为空不算「上下文没准备好」。
    const bool resourceTool = internal.startsWith(QStringLiteral("resources."));
    const bool sessionScoped = AgentToolRegistry::scopeOf(internal) == AgentToolScope::Session;
    const QJsonObject cleanedArgs = AgentToolRegistry::normalizeToolArguments(
        internal, AgentToolRegistry::stripNullOptionals(toolSpec.schema, call.arguments));
    const QJsonObject normalizedArgs = AgentToolRegistry::canonicalArguments(toolSpec, cleanedArgs);
    QString problem;
    if (!AgentToolRegistry::validateArguments(toolSpec.schema, normalizedArgs, &problem)) {
        return errorResult(Agent::ErrorKind::ToolError, problem,
                           QStringLiteral("invalid_arguments"));
    }
    if (internal == QStringLiteral("logs.tail") || internal == QStringLiteral("logs.search") ||
        internal == QStringLiteral("logs.readRange")) {
        const QString source = normalizedArgs.value(QStringLiteral("source")).toString();
        if (!isValidLogSourceKey(source)) {
            return errorResult(
                Agent::ErrorKind::ToolError,
                QStringLiteral("arguments.source must be one of: auto, instance, instance-debug, "
                               "shared, launcher, latest, or server/<file>."),
                QStringLiteral("invalid_arguments"));
        }
    }
    if (m_host == nullptr) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentLauncherTools", "启动器工具宿主未接入。"),
                           QStringLiteral("unsupported_operation"));
    }
    QString contextProblem;
    const AgentToolContext context =
        m_provider != nullptr ? m_provider(&contextProblem) : AgentToolContext{};
    if (!contextProblem.isEmpty() &&
        !((resourceTool || sessionScoped) && !context.sessionId.isEmpty())) {
        // 工具上下文（会话/锁定实例/游戏目录）没准备好：先补上这一步，重试同一发才有意义。
        return errorResult(Agent::ErrorKind::ToolError, contextProblem,
                           QStringLiteral("missing_required_context"));
    }
    Agent::ToolCall routed = call;
    routed.name = internal;
    routed.arguments = normalizedArgs;
    if (resourceTool && internal == QStringLiteral("resources.search")) {
        return handleResourcesSearch(routed, context);
    }
    if (resourceTool && internal == QStringLiteral("resources.install")) {
        return handleResourcesInstall(routed, context);
    }
    if (internal == QStringLiteral("instance.list")) return handleInstanceList(routed, context);
    if (internal == QStringLiteral("instance.context")) return handleInstanceContext(routed, context);
    if (internal == QStringLiteral("diagnostics.startup")) {
        return handleStartupDiagnosis(routed, context);
    }
    if (internal == QStringLiteral("diagnostics.crash")) return handleCrashDiagnosis(routed, context);
    if (internal == QStringLiteral("logs.tail")) return handleLogsTail(routed, context);
    if (internal == QStringLiteral("logs.search")) return handleLogsSearch(routed, context);
    if (internal == QStringLiteral("logs.readRange")) return handleLogsReadRange(routed, context);
    if (internal == QStringLiteral("crash.list")) return handleCrashList(routed, context);
    if (internal == QStringLiteral("diagnostics.crashSnapshot")) {
        return handleCrashSnapshot(routed, context);
    }
    if (internal == QStringLiteral("crash.readFull")) return handleCrashReadFull(routed, context);
    if (internal == QStringLiteral("instance.integrity")) return handleIntegrity(routed, context);
    if (internal == QStringLiteral("instance.classpath")) return handleClasspath(routed, context);
    if (internal == QStringLiteral("mods.list")) return handleModsList(routed, context);
    if (internal == QStringLiteral("mods.setEnabled")) return handleModsSetEnabled(routed, context);
    if (internal == QStringLiteral("mods.remove")) return handleModsRemove(routed, context);
    if (internal == QStringLiteral("settings.get")) return handleSettingsGet(routed, context);
    if (internal == QStringLiteral("settings.set")) return handleSettingsSet(routed, context);
    if (internal == QStringLiteral("java.list")) return handleJavaList(routed, context);
    if (internal == QStringLiteral("java.select")) return handleJavaSelect(routed, context);
    if (internal == QStringLiteral("memory.suggest")) return handleMemorySuggest(routed, context);
    if (internal == QStringLiteral("backup.list")) return handleBackupList(routed, context);
    if (internal == QStringLiteral("backup.create")) return handleBackupCreate(routed, context);
    if (internal == QStringLiteral("backup.restore")) return handleBackupRestore(routed, context);
    if (internal == QStringLiteral("loader.listVersions")) {
        return handleLoaderListVersions(routed, context);
    }
    if (internal == QStringLiteral("loader.inspect")) return handleLoaderInspect(routed, context);
    if (internal == QStringLiteral("loader.install")) return handleLoaderInstall(routed, context);
    if (internal == QStringLiteral("loader.attach")) return handleLoaderAttach(routed, context);
    if (internal == QStringLiteral("loader.verify")) return handleLoaderVerify(routed, context);
    if (internal == QStringLiteral("loader.rollback")) return handleLoaderRollback(routed, context);
    if (internal == QStringLiteral("upgrade.inspect")) return handleUpgradeInspect(routed, context);
    if (internal == QStringLiteral("upgrade.preflight")) {
        return handleUpgradePreflight(routed, context);
    }
    if (internal == QStringLiteral("upgrade.openWizard")) return handleOpenPage(routed, context);
    if (internal == QStringLiteral("launcher.openPage")) return handleOpenPage(routed, context);
    if (internal == QStringLiteral("server.overview")) return handleServerOverview(routed, context);
    return errorResult(Agent::ErrorKind::ToolError,
                       QCoreApplication::translate("AgentLauncherTools", "工具未实现。"),
                       QStringLiteral("unsupported_operation"));
}
