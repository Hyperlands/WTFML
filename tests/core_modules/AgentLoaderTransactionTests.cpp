/**
 * @file AgentLoaderTransactionTests.cpp
 * @brief 加载器改动的定向快照：先存好、可校验、回滚只恢复那一个文件且幂等。
 */

#include "Support.hpp"

#include "agent/AgentLoaderTransaction.hpp"
#include "manage/InstanceFiles.hpp"
#include "util/AppPaths.hpp"

#include <QDir>
#include <QFileInfo>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>

namespace {

QString readAll(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? QString::fromUtf8(file.readAll()) : QString();
}

bool writeAll(const QString &path, const QString &text) {
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) return false;
    return file.write(text.toUtf8()) == text.toUtf8().size();
}

}  // namespace

void runAgentLoaderTransactionTests() {
    const QString instanceId = QStringLiteral("loader-test-instance");
    const QString relative = QStringLiteral("versions/%1/%1.json").arg(instanceId);
    const QString path = AppPaths::minecraftDir() + QLatin1Char('/') + relative;
    QDir(AppPaths::versionDir(instanceId)).removeRecursively();

    // ---------------------------------------------------------------- 先快照，再改
    {
        const QString original = QStringLiteral("{\"id\":\"%1\",\"inheritsFrom\":\"fabric-loader-0.19.5-26.2\"}")
                                     .arg(instanceId);
        check(writeAll(path, original), "加载器快照夹具：写一份旧 json");

        AgentLoaderTransaction::Record record;
        QString problem;
        const bool prepared = AgentLoaderTransaction::prepare(
            instanceId, relative, original.toUtf8(), true,
            QStringLiteral("fabric-loader-0.19.5-26.2"),
            QStringLiteral("fabric-loader-0.20.1-26.2"), &record, &problem);
        check(prepared, "加载器快照：prepare 成功", problem);
        check(!record.id.isEmpty() && record.id.startsWith(QStringLiteral("loader-")),
              "加载器快照：id 有 loader- 前缀", record.id);
        check(!record.oldSha256.isEmpty(), "加载器快照：记下原文件 sha256");

        const QJsonObject info = AgentLoaderTransaction::snapshotInfo(record.id);
        check(info.value(QStringLiteral("hadOriginal")).toBool() &&
                  info.value(QStringLiteral("state")).toString() == QStringLiteral("prepared"),
              "加载器快照：清单可读且状态是 prepared");

        // 记录在，且能被"这个实例最近一条"找到（回滚靠它）。
        const AgentLoaderTransaction::Record latest =
            AgentLoaderTransaction::latestForInstance(instanceId);
        check(latest.id == record.id, "加载器快照：latestForInstance 找得到", latest.id);

        // 改盘（模拟 attach 成功）。
        check(writeAll(path, QStringLiteral("{\"id\":\"%1\",\"inheritsFrom\":\"fabric-loader-0.20.1-26.2\"}")
                                 .arg(instanceId)),
              "加载器快照：模拟切换后的 json");
        check(AgentLoaderTransaction::setState(record.id, QStringLiteral("applied"), QString(),
                                               nullptr),
              "加载器快照：状态记为 applied");

        // ------------------------------------------------------------ 回滚只恢复那一个文件
        bool already = false;
        QString restoreProblem;
        check(AgentLoaderTransaction::restore(record.id, &already, &restoreProblem),
              "加载器回滚：恢复成功", restoreProblem);
        check(!already, "加载器回滚：这次不是已一致那一档");
        check(readAll(path).contains(QStringLiteral("0.19.5")),
              "加载器回滚：json 回到旧加载器", readAll(path));

        // 幂等：再回滚一次什么都不做，也不报错。
        bool alreadyAgain = true;
        check(AgentLoaderTransaction::restore(record.id, &alreadyAgain, &restoreProblem),
              "加载器回滚：重复调用不报错", restoreProblem);
        check(alreadyAgain, "加载器回滚：第二次报本来就已经一致");
        check(readAll(path).contains(QStringLiteral("0.19.5")),
              "加载器回滚：重复调用没有改坏文件");

        // 回滚**不碰**加载器目录（共享 libraries 同理）：这里造一个目录，回滚后必须还在。
        const QString loaderDir = AppPaths::versionDir(QStringLiteral("fabric-loader-0.20.1-26.2"));
        QDir().mkpath(loaderDir);
        check(QFileInfo::exists(loaderDir), "加载器回滚：夹具里建一个新加载器目录");
        AgentLoaderTransaction::restore(record.id, nullptr, nullptr);
        check(QFileInfo::exists(loaderDir),
              "★★★★ 回滚不删加载器目录（可能被别的实例共享）");

        check(AgentLoaderTransaction::setState(record.id, QStringLiteral("rolled_back"), QString(),
                                               nullptr),
              "加载器回滚：状态记为 rolled_back");
        check(AgentLoaderTransaction::latestForInstance(instanceId).id.isEmpty(),
              "加载器回滚：回滚过的记录不再被当成待回滚");
    }

    // ---------------------------------------------------------------- 快照失败就不改
    {
        AgentLoaderTransaction::Record record;
        QString problem;
        const bool prepared = AgentLoaderTransaction::prepare(
            QString(), relative, QByteArrayLiteral("{}"), true, QString(), QString(), &record,
            &problem);
        check(!prepared && !problem.isEmpty(), "加载器快照：缺实例时拒绝并给原因", problem);
    }

    // ---------------------------------------------------------------- 原来没有 json
    {
        const QString freshId = QStringLiteral("loader-test-fresh");
        const QString freshRelative = QStringLiteral("versions/%1/%1.json").arg(freshId);
        const QString freshPath = AppPaths::minecraftDir() + QLatin1Char('/') + freshRelative;
        QDir().mkpath(AppPaths::versionDir(freshId));
        QFile::remove(freshPath);

        AgentLoaderTransaction::Record record;
        QString problem;
        check(AgentLoaderTransaction::prepare(freshId, freshRelative, QByteArray(), false,
                                              QString(), QStringLiteral("fabric-loader-0.20.1-26.2"),
                                              &record, &problem),
              "加载器快照：原来没有 json 也能存记录", problem);
        check(record.oldSha256.isEmpty(), "加载器快照：原文件不存在时 sha256 为空");
        check(writeAll(freshPath, QStringLiteral("{\"id\":\"x\"}")),
              "加载器快照：夹具里造出切换后的 json");
        bool already = true;
        check(AgentLoaderTransaction::restore(record.id, &already, &problem),
              "加载器回滚：原来没有文件时回滚 = 删掉它", problem);
        check(!QFileInfo::exists(freshPath), "加载器回滚：新建的那份被清掉了");
        QDir(AppPaths::versionDir(freshId)).removeRecursively();
    }

    // ---------------------------------------------------------------- schema 2：附加文件一并存、一并还原
    {
        const QString flatId = QStringLiteral("loader-test-flat");
        const QString flatRelative = QStringLiteral("versions/%1/%1.json").arg(flatId);
        const QString metaRelative =
            QStringLiteral("versions/%1/%2").arg(flatId, AppPaths::versionMetaFileName());
        const QString jarRelative = QStringLiteral("versions/%1/%1.jar").arg(flatId);
        const QString jsonPath = AppPaths::minecraftDir() + QLatin1Char('/') + flatRelative;
        const QString metaPath = AppPaths::minecraftDir() + QLatin1Char('/') + metaRelative;
        const QString jarPath = AppPaths::minecraftDir() + QLatin1Char('/') + jarRelative;
        QDir(AppPaths::versionDir(flatId)).removeRecursively();

        const QString originalJson = QStringLiteral("{\"id\":\"%1\",\"libraries\":[]}").arg(flatId);
        const QString originalMeta = QStringLiteral(
            "{\"instanceId\":\"uuid-1\",\"loaderName\":\"Fabric\",\"loaderVersion\":\"0.19.5\","
            "\"schemaVersion\":1}");
        const QString originalJar = QStringLiteral("old-client-jar-bytes");
        check(writeAll(jsonPath, originalJson), "扁平快照夹具：写旧 json");
        check(writeAll(metaPath, originalMeta), "扁平快照夹具：写旧 wtfml.meta");
        check(writeAll(jarPath, originalJar), "扁平快照夹具：写旧客户端 jar");

        AgentLoaderTransaction::FilePreImage metaImage;
        metaImage.relativePath = metaRelative;
        metaImage.bytes = originalMeta.toUtf8();
        metaImage.existed = true;
        AgentLoaderTransaction::FilePreImage jarImage;
        jarImage.relativePath = jarRelative;
        jarImage.bytes = originalJar.toUtf8();
        jarImage.existed = true;

        AgentLoaderTransaction::Record record;
        QString problem;
        check(AgentLoaderTransaction::prepare(flatId, flatRelative, originalJson.toUtf8(), true,
                                              {metaImage, jarImage}, QString(),
                                              QStringLiteral("fabric-loader-0.20.1-26.2"),
                                              &record, &problem),
              "★★★★ 扁平快照：json / meta / jar 三份一起落盘", problem);
        check(record.extraFiles.size() == 2 &&
                  record.extraFiles.at(0).relativePath == metaRelative &&
                  !record.extraFiles.at(0).oldSha256.isEmpty(),
              "扁平快照：清单里记下两份额外文件及其哈希");
        const QJsonObject info = AgentLoaderTransaction::snapshotInfo(record.id);
        check(info.value(QStringLiteral("extraFiles")).toArray().size() == 2,
              "扁平快照：snapshotInfo 看得到额外文件");

        // 模拟扁平 attach：三份都被换掉。
        check(writeAll(jsonPath, QStringLiteral("{\"id\":\"%1\",\"libraries\":[1]}").arg(flatId)),
              "扁平快照：模拟切换后的 json");
        check(writeAll(metaPath, QStringLiteral("{\"loaderVersion\":\"0.20.1\"}")),
              "扁平快照：模拟切换后的 meta");
        check(writeAll(jarPath, QStringLiteral("new-client-jar-bytes")),
              "扁平快照：模拟切换后的 jar");
        check(AgentLoaderTransaction::setState(record.id, QStringLiteral("applied"), QString(),
                                               nullptr),
              "扁平快照：状态记为 applied");

        bool already = true;
        QString restoreProblem;
        check(AgentLoaderTransaction::restore(record.id, &already, &restoreProblem),
              "★★★★ 扁平回滚：三份一起恢复", restoreProblem);
        check(!already, "扁平回滚：这次不是已一致那一档");
        check(readAll(jsonPath) == originalJson, "扁平回滚：json 回到原样");
        check(readAll(metaPath) == originalMeta, "★★★★ 扁平回滚：wtfml.meta 回到原样");
        check(readAll(jarPath) == originalJar,
              "★★★★ 扁平回滚：客户端 jar 回到原样");

        // 幂等：三份都已经一致。
        bool alreadyAgain = false;
        check(AgentLoaderTransaction::restore(record.id, &alreadyAgain, &restoreProblem) &&
                  alreadyAgain,
              "扁平回滚：重复调用报本来就已经一致", restoreProblem);

        // schema 1 的旧记录没有 extraFiles：照旧只还原 json，不报错。
        QJsonObject legacy;
        legacy.insert(QStringLiteral("schema"), 1);
        legacy.insert(QStringLiteral("id"), QStringLiteral("loader-legacy"));
        legacy.insert(QStringLiteral("instanceId"), flatId);
        legacy.insert(QStringLiteral("relativeJsonPath"), flatRelative);
        legacy.insert(QStringLiteral("oldSha256"), QStringLiteral("deadbeef"));
        const AgentLoaderTransaction::Record legacyRecord =
            AgentLoaderTransaction::Record::fromJson(legacy);
        check(legacyRecord.extraFiles.isEmpty() && legacyRecord.relativeJsonPath == flatRelative,
              "schema 1 记录：读回来没有额外文件，不报错");
        QDir(AppPaths::versionDir(flatId)).removeRecursively();
    }

    // ---------------------------------------------------------------- 改名实例：解析到的 json 不是 <id>.json
    {
        const QString renamedId = QStringLiteral("hyperlands");
        const QString renamedDir = AppPaths::versionDir(renamedId);
        QDir(renamedDir).removeRecursively();
        QDir().mkpath(renamedDir);
        const QString renamedPath = renamedDir + QStringLiteral("/海波篮子.json");
        const QString renamedRelative =
            QDir(AppPaths::minecraftDir()).relativeFilePath(renamedPath);
        check(writeAll(renamedPath,
                       QStringLiteral("{\"id\":\"hyperlands\","
                                      "\"libraries\":[{\"name\":\"net.fabricmc:fabric-loader:0.19.5\"}]}")),
              "改名实例夹具：目录 hyperlands 里放一份 海波篮子.json");
        QString resolvedRelative = QDir(AppPaths::minecraftDir())
                                       .relativeFilePath(InstanceFiles::jsonPath(renamedId));
        resolvedRelative.replace(QLatin1Char('\\'), QLatin1Char('/'));
        check(resolvedRelative == renamedRelative,
              "改名实例：InstanceFiles::jsonPath 解析到海波篮子.json", resolvedRelative);

        const QString original =
            QStringLiteral("{\"id\":\"hyperlands\",\"mainClass\":\"knot\",\"libraries\":[]}");
        check(writeAll(renamedPath, original), "改名实例夹具：重写旧 json");
        AgentLoaderTransaction::Record record;
        QString problem;
        check(AgentLoaderTransaction::prepare(renamedId, renamedRelative, original.toUtf8(), true,
                                              QString(),
                                              QStringLiteral("fabric-loader-0.20.1-26.2"),
                                              &record, &problem),
              "★★★★ 改名实例快照：按解析到的 json 相对路径落盘", problem);
        check(record.relativeJsonPath == renamedRelative,
              "改名实例快照：清单里的 relativeJsonPath 是海波篮子.json", record.relativeJsonPath);
        check(writeAll(renamedPath,
                       QStringLiteral("{\"id\":\"hyperlands\",\"mainClass\":\"knot\","
                                      "\"libraries\":[{\"name\":\"net.fabricmc:fabric-loader:0.20.1\"}]}")),
              "改名实例夹具：模拟 attach 改写 json");
        bool already = true;
        check(AgentLoaderTransaction::restore(record.id, &already, &problem) && !already &&
                  readAll(renamedPath) == original,
              "★★★★ 改名实例回滚：海波篮子.json 逐字节还原", problem);
        QDir(renamedDir).removeRecursively();
    }

    QDir(AppPaths::versionDir(instanceId)).removeRecursively();
}
