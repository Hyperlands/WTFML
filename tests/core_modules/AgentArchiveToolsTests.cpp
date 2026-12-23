/**
 * @file AgentArchiveToolsTests.cpp
 * @brief 归档只读检查：`fs.listArchive` / `fs.readArchiveEntry` 的条目表、分页、路径规则、
 *        二进制与归档炸弹防护、审批，以及 `fs.read` 撞上 zip 时的那句指路。
 */

#include "Support.hpp"

#include "agent/AgentArtifactStore.hpp"
#include "agent/AgentFileToolEngine.hpp"
#include "agent/AgentFileTools.hpp"
#include "agent/AgentInstanceLock.hpp"
#include "agent/AgentTool.hpp"
#include "util/ZipUtil.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QJsonArray>
#include <QJsonObject>
#include <QTemporaryDir>

namespace {

Agent::ToolCall callFor(const QString &name, const QJsonObject &arguments) {
    Agent::ToolCall call;
    call.id = QStringLiteral("call-1");
    call.name = name;
    call.arguments = arguments;
    return call;
}

AgentToolContext contextFor(const QString &root, AgentPermissionMode mode) {
    AgentToolContext context;
    context.sessionId = QStringLiteral("s1");
    context.instanceId = QStringLiteral("inst-1");
    context.instanceName = QStringLiteral("实例 1");
    context.gameRootId = AgentInstanceLocks::gameRootId(QFileInfo(root).absolutePath());
    context.rootPath = root;
    context.providerHost = QStringLiteral("api.example.com");
    context.strictEgress = false;
    context.permissionMode = mode;
    return context;
}

}  // namespace

void runAgentArchiveToolsTests() {
    QTemporaryDir fixture;
    check(fixture.isValid(), "归档：临时目录可用");
    if (!fixture.isValid()) return;

    const QString root = fixture.path() + QStringLiteral("/instance");
    const QString sources = fixture.path() + QStringLiteral("/sources");
    QDir().mkpath(root);
    writeFileAt(sources + QStringLiteral("/pack.mcmeta"),
                QByteArrayLiteral("{\"pack\":{\"pack_format\":34,\"description\":\"fixture\"}}\n"));
    writeFileAt(sources + QStringLiteral("/blob.bin"), QByteArray(64, '\0') + QByteArrayLiteral("binary"));
    // 一兆 'a'：压缩后一千来字节，压缩比远超 200。
    writeFileAt(sources + QStringLiteral("/bomb.txt"), QByteArray(1024 * 1024, 'a'));
    writeFileAt(root + QStringLiteral("/notes.txt"), QByteArrayLiteral("not an archive\n"));

    const QString archive = root + QStringLiteral("/pack.zip");
    QString problem;
    const bool zipped = ZipUtil::createZip(
        archive,
        {{QStringLiteral("pack.mcmeta"), sources + QStringLiteral("/pack.mcmeta")},
         {QStringLiteral("data/foo/bar.json"), sources + QStringLiteral("/pack.mcmeta")},
         {QStringLiteral("assets/blob.bin"), sources + QStringLiteral("/blob.bin")},
         {QStringLiteral("bomb.txt"), sources + QStringLiteral("/bomb.txt")}},
        &problem);
    check(zipped, "归档：夹具压缩包建得出来", problem);
    if (!zipped) return;

    AgentFileTools files;
    AgentArtifactStore artifacts(fixture.path() + QStringLiteral("/artifacts"));
    const AgentToolContext autoContext = contextFor(root, AgentPermissionMode::Auto);
    AgentFileToolEngine engine(&files, &artifacts,
                               [autoContext](QString *) { return autoContext; });

    // ---------- 登记 ----------
    check(AgentToolRegistry::scopeOf(QStringLiteral("fs.listArchive")) == AgentToolScope::Instance &&
              AgentToolRegistry::scopeOf(QStringLiteral("fs.readArchiveEntry")) == AgentToolScope::Instance,
          "归档：两个工具都要锁定实例");
    AgentToolAvailability server;
    server.serverSession = true;
    check(!AgentToolRegistry::availableInSession(QStringLiteral("fs.listArchive"), server) &&
              AgentToolRegistry::unavailableGroups(server).contains(QStringLiteral("fs.*")),
          "归档：服务端会话整组不下发 fs.*");
    check(AgentToolRegistry::wireName(QStringLiteral("fs.listArchive")) ==
              QStringLiteral("fs_listArchive"),
          "归档：线上名合规");

    // ---------- fs.listArchive ----------
    const AgentToolResult listed = engine.invoke(callFor(
        QStringLiteral("fs.listArchive"), QJsonObject{{QStringLiteral("path"), QStringLiteral("pack.zip")}}));
    check(listed.status == AgentToolResult::Status::Ok, "归档：列条目直接返回（自动审批档）",
          listed.summary);
    const QJsonArray entries = listed.data.value(QStringLiteral("entries")).toArray();
    check(entries.size() == 4 && listed.data.value(QStringLiteral("totalEntries")).toInt() == 4,
          "归档：四条条目都在", QString::number(entries.size()));
    bool sawMeta = false;
    bool sawBinary = false;
    for (const QJsonValue &value : entries) {
        const QJsonObject item = value.toObject();
        if (item.value(QStringLiteral("name")).toString() == QStringLiteral("pack.mcmeta")) {
            sawMeta = item.value(QStringLiteral("size")).toInt() > 0 &&
                      !item.value(QStringLiteral("directory")).toBool();
        }
        if (item.value(QStringLiteral("name")).toString() == QStringLiteral("assets/blob.bin")) {
            sawBinary = true;
        }
    }
    check(sawMeta, "归档：条目带大小与是否目录");
    check(sawBinary, "归档：归档里的二进制条目也只列名字与大小");
    check(!listed.data.value(QStringLiteral("truncated")).toBool() &&
              listed.data.value(QStringLiteral("nextOffset")).isNull(),
          "归档：一页放得下时不标截断");

    const AgentToolResult paged = engine.invoke(callFor(
        QStringLiteral("fs.listArchive"),
        QJsonObject{{QStringLiteral("path"), QStringLiteral("pack.zip")},
                    {QStringLiteral("limit"), 2},
                    {QStringLiteral("offset"), 1}}));
    check(paged.status == AgentToolResult::Status::Ok &&
              paged.data.value(QStringLiteral("entries")).toArray().size() == 2 &&
              paged.data.value(QStringLiteral("truncated")).toBool() &&
              paged.data.value(QStringLiteral("nextOffset")).toInt() == 3,
          "归档：limit / offset 分页给 nextOffset", paged.summary);

    // ---------- fs.readArchiveEntry ----------
    const AgentToolResult meta = engine.invoke(callFor(
        QStringLiteral("fs.readArchiveEntry"),
        QJsonObject{{QStringLiteral("path"), QStringLiteral("pack.zip")},
                    {QStringLiteral("entry"), QStringLiteral("pack.mcmeta")}}));
    check(meta.status == AgentToolResult::Status::Ok &&
              meta.data.value(QStringLiteral("content")).toString().contains(
                  QStringLiteral("pack_format")),
          "归档：读得出 pack.mcmeta 正文", meta.summary);

    const AgentToolResult binary = engine.invoke(callFor(
        QStringLiteral("fs.readArchiveEntry"),
        QJsonObject{{QStringLiteral("path"), QStringLiteral("pack.zip")},
                    {QStringLiteral("entry"), QStringLiteral("assets/blob.bin")}}));
    check(binary.status != AgentToolResult::Status::Ok &&
              binary.data.value(QStringLiteral("errorCode")).toString() ==
                  QStringLiteral("unsupported_operation"),
          "归档：二进制条目不发送内容", binary.summary);

    const AgentToolResult bomb = engine.invoke(callFor(
        QStringLiteral("fs.readArchiveEntry"),
        QJsonObject{{QStringLiteral("path"), QStringLiteral("pack.zip")},
                    {QStringLiteral("entry"), QStringLiteral("bomb.txt")}}));
    check(bomb.status == AgentToolResult::Status::Error &&
              bomb.data.value(QStringLiteral("errorCode")).toString() ==
                  QStringLiteral("unsupported_operation") &&
              bomb.summary.contains(QStringLiteral("压缩比")),
          "归档：压缩比超过 200 的条目拒读", bomb.summary);

    const AgentToolResult missing = engine.invoke(callFor(
        QStringLiteral("fs.readArchiveEntry"),
        QJsonObject{{QStringLiteral("path"), QStringLiteral("pack.zip")},
                    {QStringLiteral("entry"), QStringLiteral("data/nope.json")}}));
    check(missing.status == AgentToolResult::Status::Error &&
              missing.data.value(QStringLiteral("errorCode")).toString() == QStringLiteral("not_found"),
          "归档：没有的条目回 not_found", missing.summary);

    const AgentToolResult traversal = engine.invoke(callFor(
        QStringLiteral("fs.readArchiveEntry"),
        QJsonObject{{QStringLiteral("path"), QStringLiteral("pack.zip")},
                    {QStringLiteral("entry"), QStringLiteral("../../escape.txt")}}));
    check(traversal.status == AgentToolResult::Status::Error &&
              traversal.data.value(QStringLiteral("errorCode")).toString() ==
                  QStringLiteral("invalid_arguments"),
          "归档：条目名带 .. 直接拒", traversal.summary);

    const AgentToolResult absolute = engine.invoke(callFor(
        QStringLiteral("fs.readArchiveEntry"),
        QJsonObject{{QStringLiteral("path"), QStringLiteral("pack.zip")},
                    {QStringLiteral("entry"), QStringLiteral("/etc/passwd")}}));
    check(absolute.status == AgentToolResult::Status::Error &&
              absolute.data.value(QStringLiteral("errorCode")).toString() ==
                  QStringLiteral("invalid_arguments"),
          "归档：绝对路径的条目名直接拒", absolute.summary);

    // ---------- 路径规则与「这不是 zip」 ----------
    const AgentToolResult escaped = engine.invoke(callFor(
        QStringLiteral("fs.listArchive"),
        QJsonObject{{QStringLiteral("path"), QStringLiteral("../sources/pack.mcmeta")}}));
    check(escaped.status == AgentToolResult::Status::Error &&
              !escaped.data.value(QStringLiteral("errorCode")).toString().isEmpty(),
          "归档：实例外路径照旧拒绝", escaped.summary);

    const AgentToolResult notArchive = engine.invoke(callFor(
        QStringLiteral("fs.listArchive"), QJsonObject{{QStringLiteral("path"), QStringLiteral("notes.txt")}}));
    check(notArchive.status == AgentToolResult::Status::Error &&
              notArchive.data.value(QStringLiteral("errorCode")).toString() ==
                  QStringLiteral("unsupported_operation"),
          "归档：不是 zip 的文件说清原因", notArchive.summary);

    // `fs.read` 撞上 zip 时那句指路。
    const AgentToolResult readZip = engine.invoke(callFor(
        QStringLiteral("fs.read"), QJsonObject{{QStringLiteral("path"), QStringLiteral("pack.zip")}}));
    check(readZip.status != AgentToolResult::Status::Ok &&
              readZip.summary.contains(QStringLiteral("fs.listArchive")) &&
              readZip.summary.contains(QStringLiteral("fs.readArchiveEntry")),
          "归档：fs.read 的二进制拒绝文案指到归档工具", readZip.summary);

    // ---------- 逐项确认档：先弹卡 ----------
    const AgentToolContext askContext = contextFor(root, AgentPermissionMode::Ask);
    AgentFileToolEngine askEngine(&files, &artifacts, [askContext](QString *) { return askContext; });
    const AgentToolResult asked = askEngine.invoke(callFor(
        QStringLiteral("fs.listArchive"), QJsonObject{{QStringLiteral("path"), QStringLiteral("pack.zip")}}));
    const QString approvalId = asked.approval.value(QStringLiteral("approvalId")).toString();
    check(asked.status == AgentToolResult::Status::ApprovalRequired && !approvalId.isEmpty(),
          "归档：逐项确认档先弹卡", asked.summary);
    const AgentToolResult approved = askEngine.resolveApproval(approvalId, true);
    check(approved.status == AgentToolResult::Status::Ok &&
              approved.data.value(QStringLiteral("entries")).toArray().size() == 4,
          "归档：批准后交回条目表");
}
