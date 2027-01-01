#include "Support.hpp"
#include "manage/InstanceMetaFile.hpp"
#include "manage/ModpackCompletion.hpp"
#include "manage/ModpackInstallReport.hpp"
#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif


void runModpackCompletionTests(const QString &sandbox) {
    section("ZG8. 缺项导入、手动补齐与继续安装（真实状态机，本地文件源）");
    const QString previousRoot = AppPaths::minecraftDir();
    const QString root = sandbox + QStringLiteral("/completion-engine");
    QDir().mkpath(root);
    const QByteArray clientBytes("client-fixture"), modBytes("manual-mod");
    const auto hash = [](const QByteArray &bytes) {
        return QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha1).toHex());
    };
    writeFileAt(root + "/client.bin", clientBytes);
    const QJsonObject client{{"url", QUrl::fromLocalFile(root + "/client.bin").toString()},
        {"sha1", hash(clientBytes)}, {"size", clientBytes.size()}};
    const QJsonObject base{{"id", "1.99.76"}, {"type", "release"},
        {"mainClass", "net.minecraft.client.main.Main"}, {"libraries", QJsonArray{}},
        {"downloads", QJsonObject{{"client", client}}}};
    writeFileAt(root + "/base.json", QJsonDocument(base).toJson());
    writeFileAt(root + "/index.json", QJsonDocument(QJsonObject{{"versions", QJsonArray{
        QJsonObject{{"id", "1.99.76"}, {"type", "release"},
        {"url", QUrl::fromLocalFile(root + "/base.json").toString()}}}}}).toJson());
    writeFileAt(root + "/config.txt", "keep-config");
    QString error;
    const QString archive = root + "/pack.zip";
    const QString coverFixture = root + "/cover.png";
    QImage cover(16, 16, QImage::Format_ARGB32);
    cover.fill(Qt::blue);
    check(cover.save(coverFixture) && ZipUtil::createZip(archive, {
              {"overrides/config/test.txt", root + "/config.txt"}, {"overrides/icon.png", coverFixture}}, &error),
          "ZG8 准备覆盖内容测试包", error);
    ModpackImport::Pack pack;
    pack.format = ModpackImport::Format::CurseForge;
    pack.gameVersion = QStringLiteral("1.99.76"); pack.name = QStringLiteral("需要补齐的包");
    pack.version = QStringLiteral("archive-tag");
    pack.recommendedMemoryMb = 6144;
    pack.origin = {true, pack.name, QStringLiteral("2.4"), QStringLiteral("curseforge"),
                   QStringLiteral("123456"), QStringLiteral("654321"), QStringLiteral("sample-pack")};
    pack.overridesDir = QStringLiteral("overrides"); pack.declaredFileCount = 1;
    pack.filesNotDistributable = 1;
    pack.fileIssues.append({{123,456}, QStringLiteral("manual.jar"), QStringLiteral("mods/manual.jar"),
        hash(modBytes), modBytes.size(), QStringLiteral("平台标记不可用")});
    AppPaths::setMinecraftDir(root);
    {
        auto origin = ModpackImport::Origin::fromJson(pack.installationOrigin().toJson());
        check(origin.isPack() && origin.version == QStringLiteral("2.4") &&
                  origin.versionsUrl() == QStringLiteral("https://www.curseforge.com/minecraft/modpacks/sample-pack/files/all"),
              "ZG8 平台版本与归档内版本不同时优先保留下载版本");
        origin.slug = QStringLiteral("../odd?url=https://other.invalid");
        check(ModpackImport::Origin::fromJson(origin.toJson()).versionsUrl().isEmpty(),
              "ZG8 拒绝将不安全的项目路径拼入整合包链接");
        origin.platform = QStringLiteral("modrinth");
        origin.projectId = QStringLiteral("AbC123");
        check(origin.versionsUrl() == QStringLiteral("https://modrinth.com/modpack/AbC123/versions"),
              "ZG8 Modrinth 只按项目编号打开整合包版本页");
        origin.projectId.append(QLatin1Char('\n'));
        check(origin.versionsUrl().isEmpty() && !ModpackImport::Origin::fromJson(origin.toJson()).hasProject(),
              "ZG8 尾随换行的项目编号不产生链接");
        const QString legacy = root + QStringLiteral("/legacy");
        check(QDir().mkpath(legacy) && ModpackInstallReport::write(legacy, pack, pack.fileIssues, false, &error),
              "ZG8 生成仅有缺项报告的旧版整合包", error);
        const auto old = ModpackInstallReport::installedOrigin(legacy);
        check(old.isPack() && old.name == pack.name && !old.hasProject() && old.versionsUrl().isEmpty(),
              "ZG8 旧版导入报告可识别整合包，不误用缺项模组的项目编号");
        check(ModpackInstallReport::write(legacy, pack, {}, false, &error, QStringLiteral("failed")) &&
                  !ModpackInstallReport::installedOrigin(legacy).isPack(),
              "ZG8 失败报告不标记整合包", error);
    }
    const QString target = root + QStringLiteral("/versions/completion-test");
    const QString fingerprint(64, QLatin1Char('a'));
    for (int attempt = 0; attempt < 3; ++attempt) {
        if (attempt > 0) {
            writeFileAt(target + "/mods/manual.jar", attempt == 1 ? QByteArray(modBytes.size(),'x') : modBytes);
        }
        VersionManager manager;
        manager.setUseMirror(false);
        manager.setVersionManifestUrlOverride(QUrl::fromLocalFile(root + "/index.json").toString());
        QEventLoop loop;
        bool done = false, success = false; QString message;
        QList<VersionManager::ModpackStage> stages;
        QObject::connect(&manager, &VersionManager::modpackImportStageChanged, &loop,
            [&](VersionManager::ModpackStage stage, const QString &) { stages.append(stage); });
        QObject::connect(&manager, &VersionManager::versionDownloadFinished, &loop,
            [&](const QString &id, bool ok, const QString &text) {
                if (id != QLatin1String("completion-test")) return;
                done = true; success = ok; message = text; loop.quit();
            });
        QTimer::singleShot(15000, &loop, &QEventLoop::quit);
        QTimer::singleShot(0, &manager, [&] {
            manager.importModpack(archive, QStringLiteral("completion-test"), pack, {}, fingerprint);
        });
        loop.exec();
        check(done && success == (attempt == 2), "ZG8 只有补齐且哈希一致时才发成功终态", message);
        if (attempt == 2) {
            const QList<VersionManager::ModpackStage> expectedStages{
                VersionManager::ModpackStage::LoaderAndVanilla,
                VersionManager::ModpackStage::ModpackFiles,
                VersionManager::ModpackStage::ExtractingOverrides,
                VersionManager::ModpackStage::Verifying};
            check(stages == expectedStages,
                  "ZG8 导入期间按顺序发出原版加载器/清单文件/解压覆盖/校验收尾四个阶段信号");
            const QImage importedCover(InstanceFiles::modpackCoverPath(QStringLiteral("completion-test")));
            check(!importedCover.isNull() && importedCover.pixelColor(8, 8) == Qt::blue &&
                      !QFileInfo::exists(AppPaths::versionIconPath(QStringLiteral("completion-test"))),
                  "ZG8 导入自动使用包内封面，独立于用户选的图标");
            const QStringList dirs =
                QDir(AppPaths::versionsDir()).entryList(QDir::Dirs | QDir::NoDotAndDotDot);
            check(dirs == QStringList{QStringLiteral("completion-test")} &&
                      !QDir(AppPaths::versionDir(QStringLiteral("1.99.76"))).exists(),
                  "ZG8 整合包导入后 versions/ 下仅保留目标实例一个目录，不生成原版中间目录",
                  dirs.join(QLatin1Char(',')));
            check(QFileInfo::exists(target + QStringLiteral("/completion-test.jar")),
                  "ZG8 扁平单目录实例包含同名客户端 JAR");
            const QJsonObject flatJson =
                QJsonDocument::fromJson(readBytesAt(target + QStringLiteral("/completion-test.json"))).object();
            check(flatJson.value(QStringLiteral("id")).toString() == QStringLiteral("completion-test") &&
                      flatJson.value(QStringLiteral("clientVersion")).toString() == QStringLiteral("1.99.76") &&
                      !flatJson.contains(QStringLiteral("inheritsFrom")) &&
                      !flatJson.contains(QStringLiteral("jar")),
                  "ZG8 整合包实例 JSON 为扁平完整结构（含 clientVersion，无 inheritsFrom/jar）");
        }
        QFile report(target + QStringLiteral("/wtfml.import-report.json"));
        check(report.open(QIODevice::ReadOnly), "ZG8 每次收尾都有持久报告");
        const auto json = QJsonDocument::fromJson(report.readAll()).object(); report.close();
        check(json.value(QStringLiteral("complete")).toBool() == (attempt == 2),
              "ZG8 报告完成状态与实际结果一致");
        check(QFileInfo::exists(target + "/config/test.txt"), "ZG8 缺项不删除已解压内容");
        if (attempt == 0) {
            const auto finish = [&](const std::function<bool()> &stop = {}) {
                return ModpackCompletion::finish(target, &error, stop);
            };
            check(QFileInfo::exists(target + "/wtfml.import-ready.json"), "ZG9 阶段完成后才持久化安装凭据");
            check(!finish(), "ZG9 未补齐不能凭安装凭据直接放行", error);
            writeFileAt(target + "/mods/manual.jar", modBytes);
            check(!finish([] { return true; }) && InstanceFiles::isUnfinishedImport("completion-test"),
                  "ZG9 校验取消保留未完成标记");
            writeFileAt(target + "/config/test.txt", "changed-config");
            check(!finish(), "ZG9 覆盖文件被改动时拒绝收尾", error);
            writeFileAt(target + "/config/test.txt", "keep-config");
            const auto markerPath = InstanceFiles::importMarkerPath("completion-test");
            QFile marker(markerPath);
            check(marker.open(QIODevice::ReadOnly), "ZG9 读取当前导入标记");
            const auto markerBytes = marker.readAll(); marker.close();
            writeFileAt(markerPath, "{}");
            check(!finish(), "ZG9 凭据不匹配导入尝试时拒绝收尾", error);
            writeFileAt(markerPath, markerBytes);
            const QString metaPath = AppPaths::versionMetaPath("completion-test");
            check(QDir().mkpath(metaPath), "ZG10 目录占住元数据发布位置");
            check(!finish() && QFileInfo::exists(markerPath) &&
                      QFileInfo::exists(target + "/mods/manual.jar"),
                  "ZG10 无原包收尾不能写 meta 时保留文件及启动门禁", error);
            check(QDir().rmdir(metaPath), "ZG10 清除空元数据目录夹具");
            const QString reportPath = target + QStringLiteral("/wtfml.import-report.json");
            check(QFile::rename(reportPath, reportPath + ".held") && QDir().mkpath(reportPath),
                  "ZG10 目录占住报告发布位置");
            check(!finish() && QFileInfo::exists(markerPath) && InstanceFiles::isUnfinishedImport("completion-test"),
                  "ZG10 meta 已发布而报告失败时仍不能启动", error);
            check(QDir().rmdir(reportPath) && QFile::rename(reportPath + ".held", reportPath),
                  "ZG10 恢复原报告，不丢缺项信息");
            const QString proofPath = target + QStringLiteral("/wtfml.import-ready.json");
            check(QFile::rename(proofPath, proofPath + ".held"), "ZG10 移开安装凭据");
            check(!finish() && QFileInfo::exists(markerPath), "ZG10 没有凭据不使用空/完成报告放行", error);
            check(QDir().mkpath(proofPath), "ZG10 目录占住凭据发布位置");
            check(!ModpackCompletion::capture(target, root, pack, fingerprint, {}, &error, {}) &&
                      QFileInfo::exists(markerPath), "ZG10 无法发布凭据时保持未完成", error);
            check(QDir().rmdir(proofPath) && QFile::rename(proofPath + ".held", proofPath),
                  "ZG10 恢复原安装凭据夹具");
            // 模拟提交报告/meta 后、摘最后标记前进程中断；完成报告本身不解除门禁。
            writeFileAt(AppPaths::versionMetaPath("completion-test"), R"({"jvmArgs":["-Dkeep=user-setting"]})");
            check(ModpackInstallReport::write(target, pack, {}, true, &error) &&
                      InstanceFiles::isUnfinishedImport("completion-test"),
                  "ZG9 提交中断现场：即使 meta/报告都存在，最后标记仍阻止启动", error);
            check(!ModpackInstallReport::installedOrigin(target).isPack(),
                  "ZG9 尚有导入标记时不把实例当成已安装整合包");
            check(QFile::rename(archive, archive + ".away"), "ZG9 移开原包以验证无原包路径");
            // 上一段故意留下 complete=true 的中断现场；不能把旧报告误当作本次发布。
            // 先回到未完成，再由 stop 回调观察本次 finish 真正发布完成报告的边界。
            check(ModpackInstallReport::write(target, pack, pack.fileIssues, false, &error),
                  "ZG9 取消夹具先清除上一段的完成报告，避免校验阶段提前触发", error);
            // 在完成报告发布后才取消，不能仅依赖写报告之前的取消检查。
            bool cancelledAtPublication = false;
            const bool cancelledResult = finish([&] {
                QFile published(target + "/wtfml.import-report.json");
                if (!published.open(QIODevice::ReadOnly)) return false;
                const bool complete = QJsonDocument::fromJson(published.readAll()).object()
                                          .value("complete").toBool();
                cancelledAtPublication |= complete;
                return complete;
            });
            check(cancelledAtPublication && !cancelledResult && QFileInfo::exists(markerPath) &&
                      InstanceFiles::isUnfinishedImport("completion-test"),
                  "ZG9 完成报告发布后取消仍保留启动门禁", error);
            {
                QFile cancelledReport(target + "/wtfml.import-report.json");
                check(cancelledReport.open(QIODevice::ReadOnly) &&
                          !QJsonDocument::fromJson(cancelledReport.readAll()).object().value("complete").toBool(),
                      "ZG9 发布边界取消将报告恢复为未完成");
            }
#ifdef Q_OS_WIN
            // 允许读取凭据绑定，但拒绝删除：模拟杀毒软件占住最后发布标记。
            const HANDLE heldMarker = CreateFileW(reinterpret_cast<LPCWSTR>(markerPath.utf16()),
                GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                FILE_ATTRIBUTE_NORMAL, nullptr);
            check(heldMarker != INVALID_HANDLE_VALUE, "ZG9 创建禁止删除的标记占用句柄");
            if (heldMarker != INVALID_HANDLE_VALUE) {
                const bool finishedWhileHeld = finish();
                CloseHandle(heldMarker);
                check(!finishedWhileHeld && error.contains(QStringLiteral("无法移除")) &&
                          QFileInfo::exists(markerPath) && InstanceFiles::isUnfinishedImport("completion-test"),
                      "ZG9 最后删除失败不放行启动且提示可重试", error);
                QFile blockedReport(target + "/wtfml.import-report.json");
                check(blockedReport.open(QIODevice::ReadOnly) &&
                          !QJsonDocument::fromJson(blockedReport.readAll()).object().value("complete").toBool(),
                      "ZG9 最后删除失败将持久报告恢复为未完成");
                check(QFileInfo::exists(target + "/mods/manual.jar") &&
                          QFileInfo::exists(target + "/wtfml.import-ready.json"),
                      "ZG9 标记占用不删除已安装文件与重试凭据");
            }
#endif
            check(finish() && !InstanceFiles::isUnfinishedImport("completion-test") &&
                      !QFileInfo::exists(markerPath), "ZG9 无原包校验后提交元数据并清除门禁", error);
            const auto restored = ModpackInstallReport::installedOrigin(target);
            check(restored.hasProject() && restored.projectId == pack.origin.projectId &&
                      restored.releaseId == pack.origin.releaseId && restored.version == pack.origin.version &&
                      restored.versionsUrl() == pack.origin.versionsUrl(),
                  "ZG9 无原包补齐仍保留整合包的项目、发行文件和版本");
            check(ModpackImport::readRecommendedMemoryMb(target) == pack.recommendedMemoryMb,
                  "ZG9 无原包补齐后仍保留作者建议的内存");
            QFile recoveredMeta(AppPaths::versionMetaPath("completion-test"));
            check(recoveredMeta.open(QIODevice::ReadOnly) &&
                      QJsonDocument::fromJson(recoveredMeta.readAll()).object().value("jvmArgs").toArray().contains(QStringLiteral("-Dkeep=user-setting")),
                  "ZG9 中断恢复合并元数据，保留已有用户启动参数");
            recoveredMeta.close();
            check(!finish(), "ZG9 已提交凭据不能重复提交");
            check(InstanceMetaFile::mergeWrite(metaPath, {{"instanceId", "partial-import-fixture"}}, &error),
                  "ZG9 记录已按缺件状态发布的实例身份", error);
            auto otherIssues = pack.fileIssues;
            otherIssues.first().ref.fileId++;
            check(ModpackInstallReport::write(target, pack, otherIssues, false, &error) && !finish(),
                  "ZG9 缺件实例的报告与凭据编号不同，拒绝完成", error);
            check(ModpackInstallReport::write(target, pack, pack.fileIssues, false, &error) &&
                      !finish([] { return true; }) && finish() && !QFileInfo::exists(markerPath),
                  "ZG9 已按缺件状态发布的实例可以取消并重新校验收尾", error);
            check(!finish(), "ZG9 缺件实例收尾也只提交一次");
            check(QFile::rename(archive + ".away", archive), "ZG9 恢复原包夹具");
        }
        if (attempt == 1) {
            check(QFileInfo::exists(InstanceFiles::importMarkerPath("completion-test")) &&
                      InstanceFiles::isUnfinishedImport("completion-test"),
                  "ZG8 重新导入失败仍保留标记，即使旧 meta 存在也阻止启动");
            check(InstanceFiles::checkImportTargetName("completion-test", &error, fingerprint) ==
                      InstanceFiles::ImportNameVerdict::OkResume,
                  "ZG8 同一包与同一实例名可继续导入", error);
        } else {
            check(!QFileInfo::exists(InstanceFiles::importMarkerPath("completion-test")) &&
                      QFileInfo::exists(AppPaths::versionMetaPath("completion-test")),
                  "ZG8 真正补齐后才写成功 meta 并清除未完成标记");
            QFile metaFile(AppPaths::versionMetaPath("completion-test"));
            const bool metaOk = metaFile.open(QIODevice::ReadOnly);
            const QJsonObject metaObj = metaOk ? QJsonDocument::fromJson(metaFile.readAll()).object()
                                               : QJsonObject();
            metaFile.close();
            check(metaObj.value(QStringLiteral("name")).toString() == QStringLiteral("completion-test") &&
                      (attempt != 2 || !metaObj.value(QStringLiteral("instanceId")).toString().isEmpty()),
                  "ZG8 导入提交后在 wtfml.meta 中写入自定义实例名 name 和 instanceId");
        }
    }
    {
        const QString id = QStringLiteral("completion-meta-failure");
        const QString dir = AppPaths::versionDir(id);
        writeFileAt(dir + "/mods/manual.jar", modBytes);
        // 目录占住 meta 文件名，确定性模拟最后写入失败，不碰机器 ACL。
        QDir().mkpath(AppPaths::versionMetaPath(id));
        VersionManager manager;
        manager.setUseMirror(false);
        manager.setVersionManifestUrlOverride(QUrl::fromLocalFile(root + "/index.json").toString());
        QEventLoop loop;
        bool done = false, success = true;
        QString message;
        QObject::connect(&manager, &VersionManager::versionDownloadFinished, &loop,
            [&](const QString &finished, bool ok, const QString &text) {
                if (finished != id) return;
                done = true; success = ok; message = text; loop.quit();
            });
        QTimer::singleShot(15000, &loop, &QEventLoop::quit);
        QTimer::singleShot(0, &manager, [&] { manager.importModpack(archive, id, pack, {}, fingerprint); });
        loop.exec();
        check(done && !success && message.contains(QStringLiteral("元数据")) &&
                  QFileInfo::exists(InstanceFiles::importMarkerPath(id)) &&
                  InstanceFiles::isUnfinishedImport(id),
              "ZG8 文件全齐但 meta 写入失败时，不报成功且仍拦截启动", message);
        QFile report(dir + "/wtfml.import-report.json");
        check(report.open(QIODevice::ReadOnly) &&
                  !QJsonDocument::fromJson(report.readAll()).object().value("complete").toBool(),
              "ZG8 元数据提交失败时持久报告也保留未完成");
        check(QFileInfo::exists(dir + "/mods/manual.jar") && QFileInfo::exists(dir + "/config/test.txt"),
              "ZG8 提交失败不删除已补齐文件和覆盖内容");
    }
    {
        FakeIconServer server;
        server.status = 404;
        server.body = modBytes;
        server.headers = QByteArrayLiteral("Connection: close\r\n");
        FakeIconServer largerFile;
        largerFile.body = modBytes + modBytes;
        largerFile.headers = server.headers;
        FakeIconServer alternate;
        alternate.status = 404;
        alternate.headers = server.headers;
        const bool listening = server.start() && largerFile.start() && alternate.start();
        check(listening, "ZG11 模拟整合包文件下载服务");
        if (listening) {
            const QString id = QStringLiteral("retry-in-place");
            const QString instancePath = AppPaths::versionDir(id);
            ModpackImport::Pack retryPack = pack;
            retryPack.filesNotDistributable = 0;
            retryPack.fileIssues.clear();
            const QString url = QStringLiteral("http://127.0.0.1:%1/file").arg(server.server.serverPort());
            const QString largeUrl = QStringLiteral("http://127.0.0.1:%1/large").arg(largerFile.server.serverPort());
            const QString alternateUrl = QStringLiteral("http://127.0.0.1:%1/alternate").arg(alternate.server.serverPort());
            retryPack.files = {{QStringLiteral("mods/retry-file.bin"), {url, alternateUrl}, hash(modBytes), modBytes.size()},
                               {QStringLiteral("mods/large.bin"), {largeUrl}, hash(largerFile.body), largerFile.body.size()}};
            VersionManager manager;
            manager.setUseMirror(false);
            manager.setDownloadConcurrency(1);
            manager.setVersionManifestUrlOverride(QUrl::fromLocalFile(root + "/index.json").toString());
            QStringList completedFiles;
            QObject::connect(manager.downloads(), &DownloadManager::downloadFinished, &manager,
                [&](const QString &file, bool, const QString &) {
                    if (file == QLatin1String("large.bin") || file == QLatin1String("retry-file.bin")) {
                        completedFiles.append(file);
                    }
                });
            QJsonObject manifestContinuation;
            QObject::connect(manager.downloads(), &DownloadManager::batchStarted, &manager, [&] {
                const QJsonObject intent = manager.downloadContinuation();
                if (intent.contains("importMarker")) manifestContinuation = intent;
            });
            QString resultText;
            const auto waitForImport = [&](const std::function<void()> &start, bool expected) {
                QEventLoop loop;
                int terminals = 0;
                bool success = false;
                QObject::connect(&manager, &VersionManager::versionDownloadFinished, &loop,
                    [&](const QString &finished, bool ok, const QString &message) {
                        if (finished != id) return;
                        ++terminals;
                        success = ok;
                        resultText = message;
                        loop.quit();
                    });
                QTimer::singleShot(10000, &loop, &QEventLoop::quit);
                QTimer::singleShot(0, &loop, start);
                loop.exec();
                return terminals == 1 && success == expected;
            };
            check(waitForImport([&] { manager.importModpack(archive, id, retryPack, {}, fingerprint); }, false) &&
                      manager.canRetryDownload() && manager.retryModpackInstance() == id &&
                      InstanceFiles::isUnfinishedImport(id) && !QFileInfo::exists(instancePath + "/config/test.txt"),
                  "ZG11 清单下载失败保留原安装，且尚未解压覆盖文件");
            check(completedFiles == QStringList({QStringLiteral("large.bin"), QStringLiteral("retry-file.bin")}),
                  "ZG11 文件较大的作业先占用下载连接", completedFiles.join(QLatin1Char(',')));
            const auto failedFiles = manager.downloads()->failedJobs();
            check(failedFiles.size() == 1 && !failedFiles.first().reason.isEmpty() &&
                      resultText.contains(failedFiles.first().reason),
                  "ZG11 整合包失败详情包含文件请求的错误原因", resultText);
            check(manifestContinuation.value("kind") == "modpack" &&
                      manifestContinuation.value("instance") == id && manifestContinuation.value("root") == root &&
                      manifestContinuation.value("archive") == archive &&
                      manifestContinuation.value("modpack").toObject().value("releaseId") == pack.origin.releaseId &&
                      manifestContinuation.value("importMarker").toObject().value("exists").toBool(),
                  "ZG11 下载恢复记录关联原整合包、实例、游戏目录及未完成标记");
            AppPaths::setMinecraftDir(root + QStringLiteral("/other-game-root"));
            check(!manager.canRetryDownload() && !manager.retryDownload(), "ZG11 切换游戏目录后拒绝继续旧安装");
            AppPaths::setMinecraftDir(root);
            server.status = 200;
            bool started = false;
            const bool complete = waitForImport([&] { started = manager.retryDownload(&error); }, true);
            check(complete && started && server.requests == 2 && largerFile.requests == 1 &&
                      alternate.requests == 1 &&
                      !manager.canRetryDownload() && !InstanceFiles::isUnfinishedImport(id) &&
                      QFileInfo::exists(instancePath + "/mods/retry-file.bin") &&
                      QFileInfo::exists(instancePath + "/config/test.txt"),
                  "ZG11 只重试失败文件，随后在同一实例解压并提交完整安装",
                  QStringLiteral("requests=%1; %2 %3").arg(server.requests).arg(resultText, error));
        }
    }
    {
        // 预设已有原版目录与无关目录时，整合包单目录导入绝不删除或改动已有目录。
        const QString preserveRoot = sandbox + QStringLiteral("/completion-preserve");
        QDir().mkpath(preserveRoot);
        const QString existingVanilla = preserveRoot + QStringLiteral("/versions/1.99.76");
        const QString unrelatedDir = preserveRoot + QStringLiteral("/versions/user-old-pack");
        writeFileAt(existingVanilla + QStringLiteral("/sentinel.txt"), QByteArrayLiteral("keep-vanilla"));
        writeFileAt(unrelatedDir + QStringLiteral("/keep.txt"), QByteArrayLiteral("keep-unrelated"));
        AppPaths::setMinecraftDir(preserveRoot);
        ModpackImport::Pack cleanPack = pack;
        cleanPack.origin = {};
        cleanPack.filesNotDistributable = 0;
        cleanPack.fileIssues.clear();
        // CurseForge 包 files 为空会在入口被「取不到下载地址」拦下；给一条本地文件源，全程离线。
        writeFileAt(root + QStringLiteral("/clean-mod.bin"), modBytes);
        cleanPack.files = {{QStringLiteral("mods/clean.jar"),
                            {QUrl::fromLocalFile(root + QStringLiteral("/clean-mod.bin")).toString()},
                            hash(modBytes), modBytes.size()}};
        VersionManager manager;
        manager.setUseMirror(false);
        manager.setVersionManifestUrlOverride(QUrl::fromLocalFile(root + QStringLiteral("/index.json")).toString());
        QEventLoop loop;
        bool done = false, ok = false;
        QString msg;
        QObject::connect(&manager, &VersionManager::versionDownloadFinished, &loop,
            [&](const QString &finished, bool succeeded, const QString &text) {
                if (finished != QStringLiteral("fresh-pack")) return;
                done = true; ok = succeeded; msg = text; loop.quit();
            });
        QTimer::singleShot(15000, &loop, &QEventLoop::quit);
        QTimer::singleShot(0, &manager, [&] {
            manager.importModpack(archive, QStringLiteral("fresh-pack"), cleanPack, {}, fingerprint);
        });
        loop.exec();
        check(done && ok, "ZG12 存在已有原版/无关目录时整合包仍单目录导入成功", msg);
        const auto local = ModpackInstallReport::installedOrigin(preserveRoot + QStringLiteral("/versions/fresh-pack"));
        check(local.isPack() && !local.hasProject() && local.name == cleanPack.name &&
                  local.version == cleanPack.version && local.versionsUrl().isEmpty(),
              "ZG12 本地包显示归档名称和版本，不推断来源项目");
        check(readBytesAt(existingVanilla + QStringLiteral("/sentinel.txt")) == QByteArrayLiteral("keep-vanilla") &&
                  readBytesAt(unrelatedDir + QStringLiteral("/keep.txt")) == QByteArrayLiteral("keep-unrelated"),
              "ZG12 整合包导入绝不删除或修改已有 versions/<mc>/ 与无关目录");
        check(QFileInfo::exists(preserveRoot + QStringLiteral("/versions/fresh-pack/fresh-pack.jar")) &&
                  QFileInfo::exists(preserveRoot + QStringLiteral("/versions/fresh-pack/fresh-pack.json")),
              "ZG12 新整合包在独立单目录中产出完整客户端 JAR 与扁平 JSON");
    }
    section("ZG13. 同名游戏目录整合包保留新版资源索引和版本清单（#197）");
    {
        // 镜像索引 404 后从官方地址取得新版索引。包内实例与导入目标同名，
        // 它的旧清单记录了相同的索引号，但大小和 SHA-1 不同。
        const QString indexedRoot = sandbox + QStringLiteral("/index-import");
        QDir().mkpath(indexedRoot);
        const QByteArray clientBytes("client-fixture-indexed");
        const QByteArray objectBytes("asset-object-bytes");
        const QString objectHash = hash(objectBytes);
        // 这一行不能写成 QJsonDocument(QJsonObject{...})：那条会被读成函数声明
        // （最令人烦恼的解析，见 DownloadManager.cpp 里那段 NOTE），所以先落到具名对象上。
        const QJsonObject indexDocument{{"objects", QJsonObject{
            {QStringLiteral("minecraft/sounds/example.ogg"),
             QJsonObject{{"hash", objectHash}, {"size", objectBytes.size()}}}}}};
        const QByteArray indexBytes = QJsonDocument(indexDocument).toJson();
        writeFileAt(indexedRoot + "/client.bin", clientBytes);
        // 资源对象预先放好：ExistsOnly 会跳过它，这一节不发任何资源对象请求。
        const QString objectPath =
            indexedRoot + "/assets/objects/" + objectHash.left(2) + QLatin1Char('/') + objectHash;
        QDir().mkpath(QFileInfo(objectPath).absolutePath());
        writeFileAt(objectPath, objectBytes);

        const QJsonObject indexedClient{
            {"url", QUrl::fromLocalFile(indexedRoot + "/client.bin").toString()},
            {"sha1", hash(clientBytes)}, {"size", clientBytes.size()}};
        const QJsonObject indexedBase{{"id", "1.99.81"}, {"type", "release"},
            {"mainClass", "net.minecraft.client.main.Main"}, {"libraries", QJsonArray{}},
            {"downloads", QJsonObject{{"client", indexedClient}}}};
        // 填在假镜像起来之后：assetIndex.url 里要带那个端口，镜像那条 /version/<id>/json
        // 也必须回**同一份**（带 assetIndex 的）json，否则下载器会认为这个版本没有资源索引。
        QByteArray indexedBaseBytes;

        // 假镜像：/indexes/<id>.json 一律 404，其余按 200 答（版本 json、客户端 jar），
        // /official/17.json 是「官方」那条资源索引地址。
        QTcpServer mirrorServer;
        int indexHits = 0;
        int officialHits = 0;
        QString mirrorBase;
        if (mirrorServer.listen(QHostAddress::LocalHost, 0)) {
            mirrorBase = QStringLiteral("http://127.0.0.1:%1").arg(mirrorServer.serverPort());
        }
        check(!mirrorBase.isEmpty(), "ZG13 本地假镜像起得来");
        QObject::connect(&mirrorServer, &QTcpServer::newConnection, &mirrorServer, [&]() {
            while (QTcpSocket *socket = mirrorServer.nextPendingConnection()) {
                socket->setParent(&mirrorServer);
                QObject::connect(socket, &QTcpSocket::readyRead, socket, [&, socket]() {
                    const QByteArray buffer =
                        socket->property("buffer").toByteArray() + socket->readAll();
                    const int headerEnd = buffer.indexOf("\r\n\r\n");
                    if (headerEnd < 0) {
                        socket->setProperty("buffer", buffer);
                        return;
                    }
                    socket->setProperty("buffer", QByteArray());
                    const QByteArray requestLine = buffer.left(buffer.indexOf("\r\n"));
                    const QByteArray target = requestLine.split(' ').value(1);
                    QByteArray status = QByteArrayLiteral("404 Not Found");
                    QByteArray body;
                    if (target.startsWith("/indexes/")) {
                        ++indexHits;  // 镜像的资源索引路由：当下就是 404
                        body = QByteArrayLiteral("Not Found");
                    } else if (target == "/official/17.json") {
                        ++officialHits;
                        status = QByteArrayLiteral("200 OK");
                        body = indexBytes;
                    } else if (target.startsWith("/version/1.99.81/json")) {
                        status = QByteArrayLiteral("200 OK");
                        body = indexedBaseBytes;
                    } else if (target.startsWith("/version/1.99.81/client")) {
                        status = QByteArrayLiteral("200 OK");
                        body = clientBytes;
                    }
                    socket->write("HTTP/1.1 " + status + "\r\nContent-Length: " +
                                  QByteArray::number(body.size()) +
                                  "\r\nConnection: close\r\n\r\n" + body);
                    socket->flush();
                    socket->disconnectFromHost();
                });
            }
        });
        QJsonObject indexedJson = indexedBase;
        indexedJson.insert(QStringLiteral("assetIndex"), QJsonObject{
            {"id", "17"}, {"sha1", hash(indexBytes)}, {"size", indexBytes.size()},
            {"url", mirrorBase + QStringLiteral("/official/17.json")}});
        indexedBaseBytes = QJsonDocument(indexedJson).toJson();
        writeFileAt(indexedRoot + "/base.json", QJsonDocument(indexedJson).toJson());
        writeFileAt(indexedRoot + "/index.json", QJsonDocument(QJsonObject{{"versions", QJsonArray{
            QJsonObject{{"id", "1.99.81"}, {"type", "release"},
                        {"url", QUrl::fromLocalFile(indexedRoot + "/base.json").toString()}}}}}).toJson());
        const QString indexedInstance = QStringLiteral("Index fallback [test]");
        const QString archiveRoot = QStringLiteral(".minecraft/versions/") + indexedInstance + '/';
        QJsonObject bundledJson = indexedJson;
        bundledJson.insert(QStringLiteral("id"), indexedInstance);
        bundledJson.insert(QStringLiteral("clientVersion"), QStringLiteral("1.99.81"));
        QJsonObject bundledIndex = indexedJson.value("assetIndex").toObject();
        const QByteArray oldIndexBytes = QJsonDocument(indexDocument).toJson(QJsonDocument::Compact);
        bundledIndex.insert(QStringLiteral("size"), oldIndexBytes.size());
        bundledIndex.insert(QStringLiteral("sha1"), hash(oldIndexBytes));
        bundledJson.insert(QStringLiteral("assetIndex"), bundledIndex);
        const QByteArray bundledBytes = QJsonDocument(bundledJson).toJson();
        const QString bundledPath = indexedRoot + QStringLiteral("/bundled.json");
        writeFileAt(bundledPath, bundledBytes);
        const QString bundledClient = indexedRoot + QStringLiteral("/bundled-client.bin");
        writeFileAt(bundledClient, "old-client");

        const QString indexedArchive = indexedRoot + "/pack.zip";
        const QList<ZipUtil::ZipSource> entries{
            {archiveRoot + indexedInstance + ".json", bundledPath},
            {archiveRoot + indexedInstance + ".jar", bundledClient},
            {archiveRoot + indexedInstance + ".json.backup", root + "/config.txt"},
            {archiveRoot + "config/test.txt", root + "/config.txt"}};
        check(ZipUtil::createZip(indexedArchive, entries, &error), "ZG13 准备游戏目录测试包", error);
        QStringList names;
        for (const auto &entry : entries) names.append(entry.entryName);
        const auto layout = ModpackImport::detectArchiveLayout(names);
        const auto parsed = ModpackImport::parseGameFolderInstance(
            names, bundledBytes, layout.rootPrefix, indexedInstance);
        check(layout.format == ModpackImport::Format::GameFolder && parsed.ok,
              "ZG13 识别包内实例目录及其 Minecraft 版本", parsed.problem);
        AppPaths::setMinecraftDir(indexedRoot);
        {
            VersionManager manager;
            manager.setUseMirror(true);
            manager.downloads()->setMirrorBaseOverride(mirrorBase);
            manager.setVersionManifestUrlOverride(
                QUrl::fromLocalFile(indexedRoot + "/index.json").toString());
            QEventLoop loop;
            bool done = false, succeeded = false;
            QString text;
            QObject::connect(&manager, &VersionManager::modpackImportStageChanged, &loop,
                [&](VersionManager::ModpackStage stage, const QString &) {
                    if (stage == VersionManager::ModpackStage::ExtractingOverrides)
                        manager.clearVersionJsonCache();
                });
            QObject::connect(&manager, &VersionManager::versionDownloadFinished, &loop,
                [&](const QString &finished, bool ok, const QString &message) {
                    if (finished != indexedInstance) return;
                    done = true; succeeded = ok; text = message; loop.quit();
                });
            QTimer::singleShot(30000, &loop, &QEventLoop::quit);
            QTimer::singleShot(0, &manager, [&] {
                manager.importModpack(indexedArchive, indexedInstance, parsed.pack, {}, fingerprint);
            });
            loop.exec();
            check(done && succeeded, "ZG13 镜像索引 404 退回官方后整合包导入成功", text);
            check(indexHits >= 1 && officialHits >= 1,
                  QStringLiteral("ZG13 镜像的索引地址被请求 %1 次、官方地址 %2 次")
                      .arg(indexHits).arg(officialHits));
            // 索引按内容落盘：product 把 version.json 记的 sha1 拼进文件名（AssetNames::storedIndexId），
            // 「17」只是联网用的官方编号，不再是本地文件名。
            const QString landed = AppPaths::assetsDir() + QStringLiteral("/indexes/wtfml-sha1-") +
                                   hash(indexBytes) + QStringLiteral(".json");
            check(QFileInfo(landed).isFile() && QFileInfo(landed).size() == indexBytes.size() &&
                      DownloadManager::calculateFileSha1(landed) == hash(indexBytes),
                  "ZG13 退回官方取回的索引按 version.json 记的 sha1/size 落盘",
                  QString::number(QFileInfo(landed).size()));
            const QDir target(AppPaths::versionDir(indexedInstance));
            const QJsonObject installed = QJsonDocument::fromJson(
                readBytesAt(target.filePath(indexedInstance + ".json"))).object();
            check(installed.value("assetIndex") == indexedJson.value("assetIndex"),
                  "ZG13 解压后安装的版本清单仍引用新版索引");
            check(readBytesAt(target.filePath(indexedInstance + ".jar")) == clientBytes,
                  "ZG13 解压后仍保留已校验的客户端 JAR");
            check(QFileInfo::exists(target.filePath("config/test.txt")) &&
                      QFileInfo::exists(target.filePath(indexedInstance + ".json.backup")),
                  "ZG13 普通配置和名称相近的文件照常解压");
        }
        DownloadManager::setMirrorBaseOverride(QString());
    }
    section("ZG14. 数据根的 assets 是目录联接时，核心校验不能把索引判成失败（#197）");
    {
        // 真机上 assets 常被用户用 `mklink /J` 挪到别的盘（省 C 盘）。那种目录对读写完全
        // 透明，下载和游戏都正常，只有收尾的 safe() 会拒绝穿过联接 —— 于是导入在
        // 「资源索引」这一项报「核心文件校验失败」，而同一个文件在体检里是「完好」的。
        const QString linkRoot = sandbox + QStringLiteral("/link-root");
        const QString sharedRoot = sandbox + QStringLiteral("/link-shared");
        QDir().mkpath(linkRoot);
        QDir().mkpath(sharedRoot + "/objects");
        const QByteArray linkClient("client-fixture-linked");
        const QByteArray linkObject("linked-object-bytes");
        const QString linkObjectHash = hash(linkObject);
        const QJsonObject linkIndexDocument{{"objects", QJsonObject{
            {QStringLiteral("minecraft/sounds/linked.ogg"),
             QJsonObject{{"hash", linkObjectHash}, {"size", linkObject.size()}}}}}};
        const QByteArray linkIndexBytes = QJsonDocument(linkIndexDocument).toJson();
        writeFileAt(linkRoot + "/client.bin", linkClient);
        writeFileAt(sharedRoot + "/17-source.json", linkIndexBytes);
        writeFileAt(sharedRoot + "/objects/" + linkObjectHash.left(2) + QLatin1Char('/') + linkObjectHash,
                    linkObject);
        const QJsonObject linkClientJson{
            {"url", QUrl::fromLocalFile(linkRoot + "/client.bin").toString()},
            {"sha1", hash(linkClient)}, {"size", linkClient.size()}};
        QJsonObject linkBase{{"id", "1.99.82"}, {"type", "release"},
            {"mainClass", "net.minecraft.client.main.Main"}, {"libraries", QJsonArray{}},
            {"downloads", QJsonObject{{"client", linkClientJson}}},
            {"assetIndex", QJsonObject{{"id", "17"}, {"sha1", hash(linkIndexBytes)},
                                       {"size", linkIndexBytes.size()},
                                       {"url", QUrl::fromLocalFile(sharedRoot + "/17-source.json").toString()}}}};
        writeFileAt(linkRoot + "/base.json", QJsonDocument(linkBase).toJson());
        writeFileAt(linkRoot + "/index.json", QJsonDocument(QJsonObject{{"versions", QJsonArray{
            QJsonObject{{"id", "1.99.82"}, {"type", "release"},
                        {"url", QUrl::fromLocalFile(linkRoot + "/base.json").toString()}}}}}).toJson());
        // 造联接：`mklink /J` 不需要管理员权限。
        QDir().mkpath(sharedRoot + "/indexes");
        QProcess mklink;
        mklink.start(QStringLiteral("cmd"),
                     {QStringLiteral("/c"), QStringLiteral("mklink"), QStringLiteral("/J"),
                      QDir::toNativeSeparators(linkRoot + "/assets"),
                      QDir::toNativeSeparators(sharedRoot)});
        mklink.waitForFinished(15000);
        const QFileInfo assetsLink(linkRoot + "/assets");
        check(assetsLink.isJunction() || assetsLink.isSymLink(), "ZG14 造出 assets 目录联接");
        const QString linkArchive = linkRoot + "/pack.zip";
        check(ZipUtil::createZip(linkArchive,
                                 {{"overrides/config/test.txt", root + "/config.txt"}}, &error),
              "ZG14 准备覆盖内容测试包", error);
        ModpackImport::Pack linkPack;
        linkPack.format = ModpackImport::Format::Modrinth;
        linkPack.gameVersion = QStringLiteral("1.99.82");
        linkPack.name = QStringLiteral("assets 落在别处的包");
        linkPack.overridesDir = QStringLiteral("overrides");
        AppPaths::setMinecraftDir(linkRoot);
        {
            VersionManager manager;
            manager.setUseMirror(false);
            manager.setVersionManifestUrlOverride(
                QUrl::fromLocalFile(linkRoot + "/index.json").toString());
            QEventLoop loop;
            bool done = false, succeeded = false;
            QString text;
            QObject::connect(&manager, &VersionManager::versionDownloadFinished, &loop,
                [&](const QString &finished, bool ok, const QString &message) {
                    if (finished != QStringLiteral("link-assets")) return;
                    done = true; succeeded = ok; text = message; loop.quit();
                });
            QTimer::singleShot(30000, &loop, &QEventLoop::quit);
            QTimer::singleShot(0, &manager, [&] {
                manager.importModpack(linkArchive, QStringLiteral("link-assets"), linkPack, {},
                                      fingerprint);
            });
            loop.exec();
            check(done && succeeded, "ZG14 assets 是目录联接时整合包导入成功", text);
            const QString landedIndex = AppPaths::assetsDir() + QStringLiteral("/indexes/wtfml-sha1-") +
                                        hash(linkIndexBytes) + QStringLiteral(".json");
            check(QFileInfo(landedIndex).isFile() &&
                      DownloadManager::calculateFileSha1(landedIndex) == hash(linkIndexBytes),
                  "ZG14 索引经联接落在共享目录里，内容与 version.json 记的一致");
        }
    }
    section("ZG15. 数据根 assets 是目录联接时「完成安装」重验也放行（#197）");
    {
        // 与 ZG14 同一条现场，只是这次包里带一项缺项：导入先停在未完成，用户补齐缺项
        // 后在补齐窗口点「完成安装」，ModpackCompletion::finish() 重验凭据里那几条
        // data 条目（资源索引/资源对象）时不能再被 assets 的目录联接拦住。
        const QString partRoot = sandbox + QStringLiteral("/link-partial");
        const QString partShared = sandbox + QStringLiteral("/link-partial-shared");
        QDir().mkpath(partRoot);
        QDir().mkpath(partShared + QStringLiteral("/objects"));
        const QByteArray partClient("client-fixture-link-partial");
        const QByteArray partObject("link-partial-object");
        const QString partObjectHash = hash(partObject);
        const QJsonObject partIndexDocument{{"objects", QJsonObject{
            {QStringLiteral("minecraft/sounds/partial.ogg"),
             QJsonObject{{"hash", partObjectHash}, {"size", partObject.size()}}}}}};
        const QByteArray partIndexBytes = QJsonDocument(partIndexDocument).toJson();
        writeFileAt(partRoot + "/client.bin", partClient);
        writeFileAt(partShared + "/17-source.json", partIndexBytes);
        writeFileAt(partShared + "/objects/" + partObjectHash.left(2) + QLatin1Char('/') + partObjectHash,
                    partObject);
        const QJsonObject partClientJson{
            {"url", QUrl::fromLocalFile(partRoot + "/client.bin").toString()},
            {"sha1", hash(partClient)}, {"size", partClient.size()}};
        QJsonObject partBase{{"id", "1.99.83"}, {"type", "release"},
            {"mainClass", "net.minecraft.client.main.Main"}, {"libraries", QJsonArray{}},
            {"downloads", QJsonObject{{"client", partClientJson}}}};
        partBase.insert(QStringLiteral("assetIndex"), QJsonObject{
            {"id", "17"}, {"sha1", hash(partIndexBytes)}, {"size", partIndexBytes.size()},
            {"url", QUrl::fromLocalFile(partShared + "/17-source.json").toString()}});
        writeFileAt(partRoot + "/base.json", QJsonDocument(partBase).toJson());
        writeFileAt(partRoot + "/index.json", QJsonDocument(QJsonObject{{"versions", QJsonArray{
            QJsonObject{{"id", "1.99.83"}, {"type", "release"},
                        {"url", QUrl::fromLocalFile(partRoot + "/base.json").toString()}}}}}).toJson());
        QProcess partLink;
        partLink.start(QStringLiteral("cmd"),
                       {QStringLiteral("/c"), QStringLiteral("mklink"), QStringLiteral("/J"),
                        QDir::toNativeSeparators(partRoot + "/assets"),
                        QDir::toNativeSeparators(partShared)});
        partLink.waitForFinished(15000);
        const QFileInfo partAssets(partRoot + "/assets");
        check(partAssets.isJunction() || partAssets.isSymLink(), "ZG15 造出 assets 目录联接");
        const QString partArchive = partRoot + "/pack.zip";
        check(ZipUtil::createZip(partArchive,
                                 {{"overrides/config/test.txt", root + "/config.txt"}}, &error),
              "ZG15 准备覆盖内容测试包", error);
        ModpackImport::Pack partPack;
        partPack.format = ModpackImport::Format::CurseForge;
        partPack.gameVersion = QStringLiteral("1.99.83");
        partPack.name = QStringLiteral("联接且缺项的包");
        partPack.overridesDir = QStringLiteral("overrides");
        partPack.declaredFileCount = 1;
        partPack.filesNotDistributable = 1;
        partPack.fileIssues.append({{123, 456}, QStringLiteral("manual.jar"),
            QStringLiteral("mods/manual.jar"), hash(modBytes), modBytes.size(),
            QStringLiteral("平台标记不可用")});
        AppPaths::setMinecraftDir(partRoot);
        {
            VersionManager manager;
            manager.setUseMirror(false);
            manager.setVersionManifestUrlOverride(
                QUrl::fromLocalFile(partRoot + "/index.json").toString());
            QEventLoop loop;
            bool done = false, succeeded = true;
            QString text;
            QObject::connect(&manager, &VersionManager::versionDownloadFinished, &loop,
                [&](const QString &finished, bool ok, const QString &message) {
                    if (finished != QStringLiteral("link-partial")) return;
                    done = true; succeeded = ok; text = message; loop.quit();
                });
            QTimer::singleShot(30000, &loop, &QEventLoop::quit);
            QTimer::singleShot(0, &manager, [&] {
                manager.importModpack(partArchive, QStringLiteral("link-partial"), partPack, {},
                                      fingerprint);
            });
            loop.exec();
            const QString partTarget = AppPaths::versionDir(QStringLiteral("link-partial"));
            check(done && !succeeded && QFileInfo::exists(partTarget + "/wtfml.importing"),
                  "ZG15 缺一项时导入停成未完成并保留 importing 标记", text);
            writeFileAt(partRoot + "/manual-source.bin", modBytes);
            QString partError;
            check(ModpackInstallReport::supply(partTarget, partPack.fileIssues.first(),
                                               partRoot + "/manual-source.bin", &partError),
                  "ZG15 手动补齐缺项", partError);
            check(ModpackCompletion::finish(partTarget, &partError, {}),
                  "ZG15 assets 是目录联接时「完成安装」重验成功", partError);
            const QJsonArray partProofFiles =
                QJsonDocument::fromJson(readBytesAt(partTarget + "/wtfml.import-ready.json"))
                    .object().value("files").toArray();
            int assetsEntries = 0, strictEntries = 0;
            bool assetsTagged = true, strictUntagged = true;
            for (const auto &value : partProofFiles) {
                const auto entry = value.toObject();
                const auto path = entry.value("path").toString();
                if (path.startsWith(QStringLiteral("assets/"))) {
                    ++assetsEntries;
                    assetsTagged &= entry.value("links").toBool();
                } else if (path.endsWith(QStringLiteral("link-partial.jar")) ||
                           path.endsWith(QStringLiteral("link-partial.json"))) {
                    ++strictEntries;
                    strictUntagged &= !entry.contains(QStringLiteral("links"));
                }
            }
            check(assetsEntries > 0 && assetsTagged,
                  "ZG15 凭据里 assets 下的条目标了 links，finish 才按条目放行链接");
            check(strictEntries == 2 && strictUntagged,
                  "ZG15 客户端 JAR 与版本 JSON 的条目不带 links，重验照旧严格",
                  QStringLiteral("entries=%1").arg(strictEntries));
            check(!QFileInfo::exists(partTarget + "/wtfml.importing") &&
                      !InstanceFiles::isUnfinishedImport("link-partial"),
                  "ZG15 完成安装后 importing 标记被移除");
        }
    }
    AppPaths::setMinecraftDir(previousRoot);
}
