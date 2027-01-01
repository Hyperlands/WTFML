#include "modules/Support.hpp"
#include "controllers/DownloadBatchController.hpp"
#include "controllers/ActivityCenterController.hpp"
#include "download/DownloadCheckpoint.hpp"
#include "download/DownloadManager.hpp"
#include "controllers/DirectDownloadController.hpp"
#include "manage/VersionManager.hpp"
#include "manage/VersionDisplay.hpp"
#include "presets/PresetTargetSnapshot.hpp"
#include "server/ServerInstallController.hpp"
#include "server/ServerRegistry.hpp"
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QScopeGuard>
#include <QThread>
#include <cstring>

// #193 只模拟发布方的摘要响应。下载器仍须用它验证本地安装器，不能请求公网。
class LoaderChecksumFixture final : public QNetworkAccessManager {
public:
    LoaderChecksumFixture(VersionManager &manager, QUrl checksumUrl, const QByteArray &jar)
        : QNetworkAccessManager(&manager), m_url(std::move(checksumUrl)),
          m_digest(QCryptographicHash::hash(jar, QCryptographicHash::Sha1).toHex()) {
        Q_ASSERT(!manager.loaderNetwork);
        manager.loaderNetwork = this;
    }
    QList<QUrl> requests;
    bool verifiedOnce() const { return requests == QList<QUrl>{m_url}; }

private:
    class Reply final : public QNetworkReply {
    public:
        Reply(QObject *owner, const QNetworkRequest &request, QByteArray digest)
            : QNetworkReply(owner), m_body(std::move(digest)) {
            setRequest(request);
            setUrl(request.url());
            setOperation(QNetworkAccessManager::GetOperation);
            setAttribute(QNetworkRequest::HttpStatusCodeAttribute, 200);
            open(QIODevice::ReadOnly);
            QTimer::singleShot(0, this, [this] {
                if (isFinished()) return;
                setFinished(true);
                emit readyRead();
                emit finished();
            });
        }
        void abort() override {
            if (isFinished()) return;
            setError(OperationCanceledError, QStringLiteral("cancelled"));
            setFinished(true);
            emit finished();
        }
        qint64 bytesAvailable() const override { return m_body.size() + QNetworkReply::bytesAvailable(); }
        qint64 readData(char *data, qint64 size) override {
            if (m_body.isEmpty()) return -1;
            const auto n = qMin<qint64>(size, m_body.size());
            std::memcpy(data, m_body.constData(), size_t(n));
            m_body.remove(0, n);
            return n;
        }
    private:
        QByteArray m_body;
    };
    QNetworkReply *createRequest(Operation op, const QNetworkRequest &request, QIODevice *) override {
        requests.append(op == GetOperation ? request.url() : QUrl());
        return new Reply(this, request, m_digest);
    }
    QUrl m_url;
    QByteArray m_digest;
};

int runDownloadBatchChecks(QApplication &app) {
    const auto childAt = app.arguments().indexOf("--batch-resume-root");
    if (childAt >= 0) {
        const auto root = app.arguments().value(childAt + 1);
        if (!QDir::isAbsolutePath(root) || !QFileInfo(root + "/download-batches").isDir()) return 2;
        ActivityCenterController activity; activity.tasks()->setHistoryPath(root + "/tasks.json"); activity.loadHistory();
        const auto names = QDir(root + "/download-batches").entryList({"*.receipt"}, QDir::Files);
        if (names.size() != 1) return 7;
        DownloadCheckpoint original;
        if (!original.load(root + "/download-batches/" + names.first())) return 7;
        const auto originalId = original.context.value("task").toString().toULongLong(); original.lock.reset();
        DownloadManager downloader;
        DownloadBatchController controller(&activity, &downloader, [] { return Tasks::invalidTaskId(); });
        int continued = 0;
        controller.setContinuation({}, [&](Tasks::TaskId task, const QJsonObject &intent) {
            if (intent.value("kind") != "explicit-test") return false;
            ++continued; activity.finish(task, true, {}, false); return true;
        });
        controller.load();
        for (const auto &task : activity.tasks()->all()) if (controller.owns(task.id)) {
            if (task.id != originalId) return 7;
            if (!controller.resume(task.id)) return 3;
            QElapsedTimer clock; clock.start();
            while (Tasks::isActiveState(activity.tasks()->snapshot(task.id).state) && activity.tasks()->snapshot(task.id).state != Tasks::TaskState::Paused && clock.elapsed() < 10000)
                QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
            if (activity.tasks()->snapshot(task.id).state == Tasks::TaskState::Paused) {
                if (continued != 0 || !controller.resume(task.id)) return 6;
                QElapsedTimer verifyClock; verifyClock.start();
                while (controller.isRestoring() && verifyClock.elapsed() < 10000)
                    QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
                if (continued != 1) return 6;
            }
            return activity.tasks()->snapshot(task.id).state == Tasks::TaskState::Succeeded ? 0 : 4;
        }
        return 5;
    }
    int failures = 0;
    const auto expect = [&](bool ok, const char *message) { printf("%s batch: %s\n", ok ? "PASS" : "FAIL", message); fflush(stdout); if (!ok) ++failures; };
    QTemporaryDir fixture(QDir::current().filePath(QStringLiteral(".download-batch-XXXXXX")));
    if (!fixture.isValid()) return 1;
    const auto write = [](const QString &path, const QByteArray &bytes) { QFile f(path); return f.open(QIODevice::WriteOnly) && f.write(bytes) == bytes.size(); };
    const auto read = [](const QString &path) { QFile f(path); return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray(); };
    {
        const auto root = fixture.filePath("preset-target"); QDir().mkpath(root);
        const auto missing = Presets::snapshotInitializationTargets(root);
        expect(!missing.isEmpty() && write(root + "/options.txt", "fov:1"), "preset initialization records absent target settings");
        const auto original = Presets::snapshotInitializationTargets(root);
        expect(original != missing && write(root + "/options.txt", "fov:2") && Presets::snapshotInitializationTargets(root) != original,
            "external option edits invalidate saved initialization consent");
        const auto changed = Presets::snapshotInitializationTargets(root);
        expect(write(root + "/core.jar", "downloaded core") && Presets::snapshotInitializationTargets(root) == changed,
            "publishing core files does not invalidate unrelated preset target consent");
        QDir().mkpath(root + "/config");
        expect(write(root + "/config/new.json", "{}") && Presets::snapshotInitializationTargets(root) != changed,
            "new configuration files invalidate restart-time initialization consent");
        const auto beforeWorld = Presets::snapshotInitializationTargets(root);
        QDir().mkpath(root + "/saves/new-world/datapacks");
        expect(write(root + "/saves/new-world/level.dat", "world") && Presets::snapshotInitializationTargets(root) != beforeWorld,
            "new worlds invalidate deferred-data-pack initialization consent without scanning region files");
    }
    QTcpServer server; if (!server.listen(QHostAddress::LocalHost, 0)) return 1;
    const QByteArray payload(128 * 1024, 'c');
    QByteArray namedMetadata, namedManifest;
    // 加载器让位那一节的客户端 JAR 用单独一份内容（长度、首字节同 payload，末字节不同）：和
    // payload 同 sha1 的话，产品会从前面几节装出来的 versions/*/*.jar 里直接复制一份
    // （reuseLocalClientJarByCopy），客户端根本不请求，批次停不到半路上。
    QByteArray loaderClient = payload; loaderClient[loaderClient.size() - 1] = 'L';
    const QString sha1 = QString::fromLatin1(QCryptographicHash::hash(payload, QCryptographicHash::Sha1).toHex());
    int requests = 0;
    QList<QByteArray> requestPaths;  // 按路径数次数：让位后重跑时「已下好的库不再请求」看它
    std::function<void()> beforeResponse;
    bool holdSecond = true;
    // `/missing` 一开始回 404（确定失败、不会被自动重试），把这个打开之后照常回正文 ——
    // 「失败之后同一次会话里继续」那一条要用它把第二批做成成功的。
    bool serveMissing = false;
    QObject::connect(&server, &QTcpServer::newConnection, &server, [&] {
        while (server.hasPendingConnections()) {
            auto *socket = server.nextPendingConnection();
            QObject::connect(socket, &QTcpSocket::readyRead, socket, [&, socket] {
                const auto input = socket->property("input").toByteArray() + socket->readAll(); socket->setProperty("input", input);
                if (!input.contains("\r\n\r\n") || socket->property("sent").toBool()) return;
                socket->setProperty("sent", true); ++requests;
                requestPaths.append(input.split(' ').value(1).split('?').first());
                if (beforeResponse) { auto action = std::move(beforeResponse); beforeResponse = {}; action(); }
                const auto path = input.split(' ').value(1);
                if (path.startsWith("/gone") || (path.startsWith("/missing") && !serveMissing)) {
                    socket->write("HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
                    socket->disconnectFromHost(); return;
                }
                if (path.startsWith("/hold") && holdSecond) {
                    socket->write("HTTP/1.1 200 OK\r\nContent-Length: " + QByteArray::number(payload.size()) + "\r\n\r\nc"); return;
                }
                const auto body = path.startsWith("/named-meta") ? namedMetadata : path.startsWith("/named-manifest") ? namedManifest
                    : path.startsWith("/hold-loader") ? loaderClient : payload;
                socket->write("HTTP/1.1 200 OK\r\nContent-Length: " + QByteArray::number(body.size()) + "\r\nConnection: close\r\n\r\n");
                socket->write(body); socket->disconnectFromHost();
            });
            QObject::connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
        }
    });
    const QString url = QStringLiteral("http://127.0.0.1:%1/file?token=secret-proof").arg(server.serverPort());
    const auto wait = [&](const std::function<bool()> &done) {
        QElapsedTimer clock; clock.start();
        while (!done() && clock.elapsed() < 10000) QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        return done();
    };
    // The continuation gate must accept work without hashing on the UI thread,
    // reject duplicates, and never run an installer after cancel/destruction/revoked consent.
    for (const QString mode : {QString("accept"), QString("cancel"), QString("destroy"), QString("revoke"), QString("changed")}) {
        const auto root = fixture.filePath("async-" + mode);
        QDir().mkpath(root + "/download-batches");
        const auto target = root + "/large.bin";
        QFile large(target);
        bool prepared = large.open(QIODevice::WriteOnly);
        const QByteArray chunk(1024 * 1024, 'v');
        for (int part = 0; part < 32 && prepared; ++part) prepared = large.write(chunk) == chunk.size();
        large.close();
        expect(prepared, "async validation uses an owned 32 MiB original");
        if (!prepared) continue;
        ActivityCenterController activity; activity.tasks()->setHistoryPath(root + "/tasks.json");
        const auto id = activity.begin(Tasks::TaskKind::Install, QStringLiteral("后台恢复校验"));
        const auto receiptPath = root + "/download-batches/one.receipt";
        DownloadCheckpoint receipt; receipt.path = receiptPath;
        receipt.context = {{"title", QStringLiteral("后台恢复校验")}, {"task", QString::number(id)},
            {"phase", "continue-install"}, {"continuation", QJsonObject{{"kind", "test"}}}};
        const auto original = DownloadCheckpoint::fingerprint(target);
        expect(receipt.add({url, target, {}, {}, 32 * 1024 * 1024, original}) && receipt.save(),
            "async continuation retains a protected execution receipt");
        receipt.lock.reset();
        activity.finish(id, false, QStringLiteral("模拟上一进程退出"), false);
        if (mode == "changed") expect(write(target, "external-edit"), "external modification precedes validation");
        const auto expectedOriginal = DownloadCheckpoint::fingerprint(target);
        DownloadManager downloads;
        auto batches = std::make_unique<DownloadBatchController>(&activity, &downloads, [] { return Tasks::invalidTaskId(); });
        bool allowed = true; int continued = 0;
        batches->setRestoreAllowed([&] { return allowed; });
        batches->setContinuation({}, [&](Tasks::TaskId task, const QJsonObject &) {
            ++continued; activity.finish(task, true, {}, false); return true;
        });
        batches->load();
        expect(batches->owns(id), "restart fixture restores the original interrupted task identity");
        QElapsedTimer validationTimer; validationTimer.start();
        expect(batches->resume(id) && batches->isRestoring() && continued == 0,
            "resume returns before validation/installer completion and marks the operation busy");
        printf("MEASURE resume-submit mode=%s bytes=33554432 elapsed_us=%lld\n", qPrintable(mode), static_cast<long long>(validationTimer.nsecsElapsed() / 1000));
        fflush(stdout);
        const auto caps = activity.tasks()->snapshot(id).capabilities;
        expect(caps.canCancel && !caps.canPause, "task UI offers cancel rather than pause during validation");
        expect(!batches->resume(id), "duplicate continuation is rejected while validation is pending");
        if (mode == "destroy") {
            batches.reset();
            DownloadCheckpoint preserved;
            expect(preserved.load(receiptPath) && continued == 0,
                "destroying the controller releases the receipt and never runs its continuation");
            continue;
        }
        if (mode == "cancel") expect(batches->cancel(id), "pending validation is cancellable");
        if (mode == "revoke") allowed = false;
        expect(wait([&] { return !batches->isRestoring(); }), "background validation completes or cancels within the test deadline");
        if (mode == "accept") expect(continued == 1 && activity.tasks()->snapshot(id).state == Tasks::TaskState::Succeeded,
            "unchanged files continue the original intent exactly once");
        else expect(continued == 0 && activity.tasks()->snapshot(id).state == (mode == "cancel" ? Tasks::TaskState::Cancelled : Tasks::TaskState::Failed),
            "cancelled or revoked validation never invokes the installer");
        expect(DownloadCheckpoint::fingerprint(target) == expectedOriginal, "validation never modifies the original or external edit");
    }
    for (const QString mode : {QString("accept"), QString("cancel"), QString("destroy"), QString("revoke"),
                               QString("changed"), QString("added"), QString("core-changed")}) {
        const auto root = fixture.filePath("async-initialization-" + mode);
        const auto instance = root + "/versions/example";
        const auto config = instance + "/config/large.bin";
        QDir().mkpath(instance + "/config");
        QFile large(config); bool prepared = large.open(QIODevice::WriteOnly);
        const QByteArray chunk(1024 * 1024, 'i');
        for (int i = 0; i < 32 && prepared; ++i) prepared = large.write(chunk) == chunk.size();
        large.close();
        expect(prepared, "initialization recovery owns a 32 MiB configuration");
        if (!prepared) continue;
        const auto core = instance + "/core.json";
        expect(write(core, "original-core"), "initialization core identity fixture");
        const QJsonObject intent{{"kind", "named-vanilla"}, {"root", root}, {"instance", "example"},
            {"presets", QJsonArray{QJsonObject{{"id", "test"}}}},
            {"originals", QJsonObject{{core, DownloadCheckpoint::fingerprint(core)}}},
            {"presetTargets", Presets::snapshotInitializationTargets(instance)}};
        std::atomic_bool stopped{true};
        expect(Presets::snapshotInitializationTargets(instance, &stopped).isEmpty() &&
                   !Presets::unchangedInitializationContinuation(intent, &stopped),
               "configuration scanning observes cancellation without accepting a partial snapshot");
        auto malformed = intent;
        malformed.insert("originals", QJsonObject{{instance + "/config", QJsonObject()}});
        expect(!Presets::unchangedInitializationContinuation(malformed),
               "an unreadable original cannot match an empty saved fingerprint");
        if (mode == "changed") expect(write(config, "external-configuration"), "external configuration change fixture");
        if (mode == "added") expect(write(instance + "/config/new.json", "{}"), "new configuration file fixture");
        if (mode == "core-changed") expect(write(core, "external-core"), "external core change fixture");
        const auto preserved = DownloadCheckpoint::fingerprint(config);
        ActivityCenterController activity; activity.tasks()->setHistoryPath(root + "/tasks.json");
        const auto id = activity.begin(Tasks::TaskKind::Install, "resume initialization");
        DownloadCheckpoint receipt; receipt.path = root + "/download-batches/one.receipt";
        receipt.context = {{"title", "resume initialization"}, {"task", QString::number(id)},
            {"phase", "continue-install"}, {"continuation", intent}};
        expect(receipt.add({url, root + "/missing.stage", {}, {}, -1, {{"exists", false}}}) && receipt.save(),
               "initialization consent and original targets survive restart");
        receipt.lock.reset(); activity.finish(id, false, "interrupted", false);
        DownloadManager downloads;
        auto batches = std::make_unique<DownloadBatchController>(&activity, &downloads, [] { return Tasks::invalidTaskId(); });
        bool allowed = true; int continued = 0;
        batches->setRestoreAllowed([&] { return allowed; });
        batches->setContinuation({}, [&](Tasks::TaskId task, const QJsonObject &) {
            ++continued; activity.finish(task, true, {}, false); return true;
        }, Presets::unchangedInitializationContinuation);
        batches->load();
        QElapsedTimer submit; submit.start();
        expect(batches->resume(id) && batches->isRestoring() && continued == 0,
               "configuration verification starts in background before installation");
        printf("MEASURE initialization-resume mode=%s bytes=33554432 submit_us=%lld\n", qPrintable(mode), static_cast<long long>(submit.nsecsElapsed()/1000));
        expect(!batches->resume(id), "configuration verification rejects duplicate continuation");
        if (mode == "destroy") {
            batches.reset(); DownloadCheckpoint saved;
            expect(saved.load(receipt.path) && continued == 0, "destroyed configuration scan retains consent and never installs");
            continue;
        }
        if (mode == "cancel") expect(batches->cancel(id), "configuration verification accepts cancellation");
        if (mode == "revoke") allowed = false;
        expect(wait([&] { return !batches->isRestoring(); }), "configuration verification completes within its deadline");
        expect(continued == (mode == "accept" ? 1 : 0) && activity.tasks()->snapshot(id).state ==
                   (mode == "accept" ? Tasks::TaskState::Succeeded : mode == "cancel" ? Tasks::TaskState::Cancelled : Tasks::TaskState::Failed),
               "changed, cancelled or revoked initialization never runs its installer");
        expect(DownloadCheckpoint::fingerprint(config) == preserved, "configuration verification retains external and original contents");
    }
    for (const QString mode : {QString("live-update"), QString("legacy-update"), QString("staged-update"), QString("regular")}) {
        const auto root = fixture.filePath("update-guard-" + mode);
        const auto target = root + (mode == "staged-update" ? "/.wtfml-mod-update-123456" : "/mods") + "/example.jar";
        QDir().mkpath(QFileInfo(target).absolutePath());
        ActivityCenterController activity;
        activity.tasks()->setHistoryPath(root + "/tasks.json");
        const QString title = mode == "legacy-update" ? "Update 1 mods in \"test\"" : "download";
        const auto id = activity.begin(Tasks::TaskKind::Download, title, "test");
        DownloadCheckpoint receipt;
        receipt.path = root + "/download-batches/one.receipt";
        receipt.context = {{"title", title}, {"target", "test"}, {"task", QString::number(id)}};
        if (mode == "live-update") receipt.context.insert("continuation", QJsonObject{{"kind", "mod-update-live"}});
        expect(receipt.add({url, target, sha1, {}, payload.size(), {{"exists", false}}}) && receipt.save(),
               "simulate an interrupted batch with no active executor");
        receipt.lock.reset();
        activity.finish(id, false, "interrupted", false);
        DownloadManager downloads;
        DownloadBatchController batches(&activity, &downloads, [] { return Tasks::invalidTaskId(); });
        batches.load();
        expect(activity.tasks()->snapshot(id).capabilities.canRecover == (mode == "regular") &&
                   batches.owns(id) == (mode == "regular") && !QFileInfo::exists(target),
               "mod updates require a new preview after restart while ordinary downloads remain resumable");
    }
    for (const QString mode : {QString("accept"), QString("cancel"), QString("destroy"),
                               QString("revoke"), QString("changed"), QString("publish-race")}) {
        const auto root = fixture.filePath("async-files-" + mode);
        QDir().mkpath(root);
        const auto target = root + "/original.bin";
        QFile large(target);
        bool prepared = large.open(QIODevice::WriteOnly);
        const QByteArray chunk(1024 * 1024, 'q');
        for (int i = 0; i < 32 && prepared; ++i) prepared = large.write(chunk) == chunk.size();
        large.close();
        expect(prepared, "file resume owns a 32 MiB original");
        if (!prepared) continue;
        ActivityCenterController activity; activity.tasks()->setHistoryPath(root + "/tasks.json");
        const auto id = activity.begin(Tasks::TaskKind::Download, "resume files");
        DownloadCheckpoint receipt; receipt.path = root + "/download-batches/one.receipt";
        receipt.context = {{"title", "resume files"}, {"task", QString::number(id)}};
        expect(receipt.add({url, target, sha1, {}, payload.size(), DownloadCheckpoint::fingerprint(target)}) && receipt.save(),
               "file resume retains its exact original consent");
        receipt.lock.reset(); activity.finish(id, false, "interrupted", false);
        if (mode == "changed") expect(write(target, "external-edit"), "file resume external change fixture");
        const auto original = DownloadCheckpoint::fingerprint(target);
        DownloadManager downloads; downloads.setSegmentedDownloadEnabled(false);
        auto batches = std::make_unique<DownloadBatchController>(&activity, &downloads, [] { return Tasks::invalidTaskId(); });
        bool allowed = true; batches->setRestoreAllowed([&] { return allowed; }); batches->load();
        const auto before = requests;
        QElapsedTimer submit; submit.start();
        expect(batches->resume(id) && batches->isRestoring() && requests == before,
               "file resume admits background validation before network or writes");
        printf("MEASURE file-resume mode=%s bytes=33554432 submit_us=%lld\n", qPrintable(mode), static_cast<long long>(submit.nsecsElapsed()/1000));
        expect(!batches->resume(id) && !activity.tasks()->snapshot(id).capabilities.canPause,
               "file validation rejects duplicate resume and pause");
        if (mode == "destroy") {
            batches.reset();
            DownloadCheckpoint saved;
            expect(saved.load(receipt.path) && requests == before && DownloadCheckpoint::fingerprint(target) == original,
                   "destroyed file validator releases its receipt without publishing");
            continue;
        }
        if (mode == "cancel") expect(batches->cancel(id), "file validation accepts cancellation");
        if (mode == "revoke") allowed = false;
        if (mode == "publish-race") beforeResponse = [&] { expect(write(target, "external-after-validation"), "external change after validation fixture"); };
        expect(wait([&] { return !batches->isRestoring(); }), "file recovery reaches a bounded terminal outcome");
        beforeResponse = {};
        const auto state = activity.tasks()->snapshot(id).state;
        expect(state == (mode == "accept" ? Tasks::TaskState::Succeeded : mode == "cancel" ? Tasks::TaskState::Cancelled : Tasks::TaskState::Failed),
               "file recovery reports success, failure or user cancellation correctly");
        if (mode == "accept") expect(read(target) == payload, "validated file recovery publishes the expected artifact");
        else if (mode == "publish-race") expect(read(target) == "external-after-validation", "publish guard retains a post-validation external edit");
        else expect(requests == before && DownloadCheckpoint::fingerprint(target) == original, "rejected file recovery preserves original without network");
    }
    {
        // 无界面智能体安装的续传：文件补齐后直接在收尾里补记录，不第二次等待安装器。
        const auto root = fixture.filePath("resource-install-continuation");
        QDir().mkpath(root + "/download-batches");
        const auto target = root + "/mod.bin";
        expect(write(target, payload), "resource-install continuation fixture written");
        ActivityCenterController activity;
        activity.tasks()->setHistoryPath(root + "/tasks.json");
        const auto id = activity.begin(Tasks::TaskKind::Install, "resource continuation");
        const auto receiptPath = root + "/download-batches/one.receipt";
        DownloadCheckpoint receipt;
        receipt.path = receiptPath;
        receipt.context = {
            {"title", QStringLiteral("resource continuation")},
            {"task", QString::number(id)},
            {"continuation", QJsonObject{{"kind", "resource-install"},
                                         {"root", root},
                                         {"instance", "example"}}}};
        const auto original = DownloadCheckpoint::fingerprint(target);
        expect(receipt.add({url, target, sha1, {}, payload.size(), original}) && receipt.save(),
               "resource-install continuation receipt saved");
        receipt.lock.reset();
        activity.finish(id, false, QStringLiteral("模拟上一进程退出"), false);
        DownloadManager downloads;
        downloads.setSegmentedDownloadEnabled(false);
        auto batches = std::make_unique<DownloadBatchController>(
            &activity, &downloads, [] { return Tasks::invalidTaskId(); });
        int continued = 0;
        batches->setContinuation({}, [&](Tasks::TaskId task, const QJsonObject &intent) {
            if (intent.value("kind") != QLatin1String("resource-install")) return false;
            ++continued;
            return true;
        });
        batches->load();
        const bool resumed = batches->resume(id);
        expect(resumed && batches->isRestoring(), "resource-install continuation enters recovery");
        expect(wait([&] { return !batches->isRestoring(); }), "resource-install continuation finishes");
        expect(continued == 1 &&
                   activity.tasks()->snapshot(id).state == Tasks::TaskState::Succeeded &&
                   !QFileInfo::exists(receiptPath),
               "resource-install continuation invokes finalization once and clears the receipt");
    }
    {
        const auto root = fixture.filePath("cancel-live-validation"); QDir().mkpath(root);
        ActivityCenterController activity; activity.tasks()->setHistoryPath(root + "/tasks.json");
        const auto id = activity.begin(Tasks::TaskKind::Download, "cancel live validation");
        DownloadManager downloads; downloads.setSegmentedDownloadEnabled(false);
        DownloadBatchController batches(&activity, &downloads, [&] { return id; });
        downloads.beginBatch();
        downloads.downloadFile(QString(url).replace("/file?", "/hold?"), root + "/file.bin", sha1, payload.size());
        downloads.endBatch();
        expect(wait([&] { return downloads.canPauseBatch(); }) && batches.pause(id) && batches.resume(id),
               "live paused batch enters background target validation");
        expect(batches.cancel(id) && wait([&] { return !batches.isRestoring() && !downloads.isBusy(); }) &&
                   activity.tasks()->snapshot(id).state == Tasks::TaskState::Cancelled,
               "cancelling live validation also clears the paused downloader busy state");
    }
    {
        // 「盘上那份到底对不对」要整份读文件才问得出来的那一档：判据必须在后台问，
        // 记账必须等结论回来才发生（见 DownloadManager::PrecheckJob）。
        const auto root = fixture.filePath("precheck-existing"); QDir().mkpath(root);

        // 判据的"后半段"是 public static，直接对着盘上的几种状态问一遍 ——
        // 它和 fileAlreadyValid() 必须是同一个结论（前者就是后者的下半段）。
        const auto bodyFile = root + "/body.bin";
        expect(write(bodyFile, payload), "body-check fixture written");
        expect(DownloadManager::fileBodyValid(bodyFile, sha1, payload.size(), VerifyMode::SizeAndSha1),
               "body check accepts a matching size and sha1");
        expect(!DownloadManager::fileBodyValid(bodyFile, QString(40, QLatin1Char('0')), payload.size(),
                                               VerifyMode::SizeAndSha1),
               "body check rejects a mismatching sha1");
        expect(!DownloadManager::fileBodyValid(bodyFile, sha1, payload.size() + 1, VerifyMode::SizeAndSha1),
               "body check rejects a mismatching size without hashing");
        expect(DownloadManager::fileBodyValid(bodyFile, {}, payload.size(), VerifyMode::SizeAndSha1),
               "body check trusts an unknown sha1 when the size matches");
        expect(!DownloadManager::fileBodyValid(root + "/absent.bin", {}, -1, VerifyMode::SizeAndSha1),
               "body check never accepts an absent file");
        const auto notZip = root + "/installer.jar";
        expect(write(notZip, payload) && !DownloadManager::fileBodyValid(notZip, {}, -1, VerifyMode::ExistsOnly),
               "exists-only check still refuses a jar that is not a zip");
        QFile zipLike(notZip); const bool zipOpened = zipLike.open(QIODevice::WriteOnly);
        if (zipOpened) zipLike.write(QByteArray("PK\x03\x04", 4));
        zipLike.close();
        expect(DownloadManager::fileBodyValid(notZip, {}, -1, VerifyMode::ExistsOnly),
               "exists-only check accepts a real zip header");

        // 甲：盘上那份已经是对的 —— 结论必须**推迟**（调度调用当场记账还是 0），
        // 回来之后只记 skipped、一个网络请求都不发。32 MiB 让"整份哈希"有可测的时间。
        const auto big = root + "/big.bin";
        const QByteArray chunk(1024 * 1024, 'p');
        QFile bigFile(big); bool prepared = bigFile.open(QIODevice::WriteOnly);
        for (int part = 0; part < 32 && prepared; ++part) prepared = bigFile.write(chunk) == chunk.size();
        bigFile.close();
        QElapsedTimer hashClock; hashClock.start();
        const QString bigSha1 = DownloadManager::calculateFileSha1(big);
        const qint64 hashUs = hashClock.nsecsElapsed() / 1000;
        expect(prepared && bigSha1.size() == 40, "existing 32 MiB file fixture written");

        {
            const int before = requests;
            DownloadManager downloads; downloads.setSegmentedDownloadEnabled(false);
            downloads.beginBatch();
            expect(downloads.enableCheckpoint(fixture.filePath("precheck-valid.receipt"), {}),
                   "existing-file batch records its receipt");
            QElapsedTimer scheduleClock; scheduleClock.start();
            downloads.downloadFile(url, big, bigSha1, 32 * 1024 * 1024);
            const qint64 scheduleUs = scheduleClock.nsecsElapsed() / 1000;
            // 判据只有这一条：结论还没出来之前，这一份既不算跳过也不算要下。它在界面线程
            // 上整份读过的话，这一句之后 skipped 就已经是 1 了。
            expect(downloads.stats().skipped == 0 && downloads.isBusy(),
                   "existing-file decision is deferred off the UI thread");
            expect(downloads.isVerifyingFilesOnly(),
                   "existing file with no network work is reported as verification-only stage");
            downloads.endBatch();
            expect(wait([&] { return !downloads.isBusy(); }), "background verification settles the batch");
            expect(downloads.stats().skipped == 1 && downloads.stats().total == 0 && requests == before,
                   "already-valid 32 MiB file is skipped after background verification");
            expect(!downloads.isVerifyingFilesOnly(),
                   "verification-only stage ends when no background check remains");
            printf("MEASURE precheck-existing bytes=33554432 schedule_call_us=%lld full_sha1_us=%lld\n",
                   static_cast<long long>(scheduleUs), static_cast<long long>(hashUs));
        }

        // 甲2：多份已有文件一起核验（#404）。全部只进后台问盘、不进网络队列，
        // 核验期间 isVerifyingFilesOnly() 为真，结束后才落。
        {
            const int before = requests;
            DownloadManager downloads; downloads.setSegmentedDownloadEnabled(false);
            downloads.beginBatch();
            expect(downloads.enableCheckpoint(fixture.filePath("precheck-many.receipt"), {}),
                   "multi-existing batch records its receipt");
            bool wrote = true;
            for (int i = 0; i < 6; ++i)
                wrote = wrote && write(root + QStringLiteral("/many-%1.bin").arg(i), payload);
            expect(wrote, "multi-existing fixture files written");
            for (int i = 0; i < 6; ++i)
                downloads.downloadFile(url, root + QStringLiteral("/many-%1.bin").arg(i),
                                       sha1, payload.size());
            expect(downloads.stats().skipped == 0 && downloads.isVerifyingFilesOnly(),
                   "multiple existing files enter background verification-only stage");
            downloads.endBatch();
            expect(wait([&] { return !downloads.isBusy(); }), "multi-file verification settles the batch");
            expect(downloads.stats().skipped == 6 && downloads.stats().total == 0
                       && requests == before && !downloads.isVerifyingFilesOnly(),
                   "all matching existing files are skipped without network and leave verification stage");
        }

        // 乙：盘上那份存在但是坏的 —— 后台这次要**顺手把原件指纹算出来**，那份指纹
        // 必须一字不差地落进恢复记录（否则跨重启"原件还在不在"就没法判）。
        {
            const auto corrupt = root + "/corrupt.bin";
            const QByteArray wrong(payload.size(), 'x');
            expect(write(corrupt, wrong), "corrupt existing file fixture written");
            const auto receiptPath = fixture.filePath("precheck-corrupt.receipt");
            int skipped = 0, total = 0, failed = 0;
            {
                DownloadManager downloads; downloads.setSegmentedDownloadEnabled(false);
                downloads.beginBatch();
                expect(downloads.enableCheckpoint(receiptPath, {}), "corrupt-file batch records its receipt");
                downloads.downloadFile(url, corrupt, sha1, payload.size());
                expect(downloads.stats().skipped == 0, "corrupt existing file is not decided on the UI thread");
                downloads.endBatch();
                expect(wait([&] { return !downloads.isBusy(); }), "corrupt file batch settles");
                skipped = downloads.stats().skipped; total = downloads.stats().total;
                failed = downloads.stats().failed;
                expect(read(corrupt) == payload, "corrupt existing file is replaced by the declared artifact");
            }
            expect(skipped == 0 && total == 1 && failed == 0, "corrupt existing file counts as downloaded, not skipped");
            DownloadCheckpoint saved;
            expect(saved.load(receiptPath), "corrupt-file receipt readable after the batch");
            const auto *entry = saved.find(corrupt);
            expect(entry != nullptr
                       && entry->original.value("sha256").toString()
                              == QString::fromLatin1(QCryptographicHash::hash(wrong, QCryptographicHash::Sha256).toHex()),
                   "background precheck writes the exact original fingerprint into the receipt");
        }

        // 丙：取消 —— 问到一半作废，一个请求都不该发出去，忙态要能自己落下来。
        {
            const int before = requests;
            DownloadManager downloads; downloads.setSegmentedDownloadEnabled(false);
            downloads.beginBatch();
            downloads.downloadFile(url, big, bigSha1, 32 * 1024 * 1024);
            downloads.endBatch();
            expect(downloads.stats().skipped == 0, "big file is still being verified when the batch is cancelled");
            downloads.cancelBatch();
            expect(wait([&] { return !downloads.isBusy(); }) && requests == before,
                   "cancelling a batch abandons pending background verification without network");
        }

        // 丁：文件根本不在 —— 便宜那一支必须还在原地问（同步），否则一次全新安装
        // 的几千个调度会全挤进线程池。
        {
            const auto missing = root + "/missing.bin";
            DownloadManager downloads; downloads.setSegmentedDownloadEnabled(false);
            downloads.beginBatch();
            downloads.downloadFile(url, missing, sha1, payload.size());
            expect(downloads.stats().total == 1, "absent file is still decided synchronously");
            downloads.endBatch();
            expect(wait([&] { return !downloads.isBusy(); }) && read(missing) == payload,
                   "absent file downloads normally");
        }
    }
    {
        DownloadManager downloads; downloads.setSegmentedDownloadEnabled(false);
        downloads.setVersionManifestUrlOverride(QString(url).replace("/file?", "/hold?"));
        const int before = requests;
        downloads.fetchVersionManifest();
        expect(wait([&] { return requests > before; }), "independent startup manifest remains in flight");
        downloads.beginBatch();
        expect(downloads.enableCheckpoint(fixture.filePath("manifest-independent.receipt"), {}), "resource batch beside independent manifest records its intent");
        downloads.downloadFile(url, fixture.filePath("manifest-independent.bin"), sha1, payload.size()); downloads.endBatch();
        expect(downloads.canPauseBatch() && downloads.pauseBatch(), "independent startup manifest never disables file-batch pause");
        downloads.cancelBatch();
    }
    {
        const auto oldRoot = AppPaths::minecraftDir();
        const auto root = fixture.filePath("server-recovery"); QDir().mkpath(root); AppPaths::setMinecraftDir(root);
        ServerInstall::Request request; request.flavor = ServerInstall::Flavor::Vanilla; request.gameVersion = "1.20.1";
        ServerModel::Info info; info.name = "Recovery"; info.flavor = request.flavor; info.flavorKnown = true; info.gameVersion = request.gameVersion;
        QString problem; expect(ServerRegistry::createServer("Recovery", info, &problem), "isolated server created");
        QJsonObject intent;
        {
            DownloadManager downloads; downloads.setSegmentedDownloadEnabled(false);
            ServerInstallRun::ServerInstallController installer; installer.setDownloadManager(&downloads);
            installer.setLocalVersionJson([&](const QString &) { return QJsonObject{{"downloads", QJsonObject{{"server", QJsonObject{{"url", url}, {"sha1", sha1}, {"size", payload.size()}}}}}}; });
            ActivityCenterController activity; activity.tasks()->setHistoryPath(root + "/tasks.json");
            const auto task = activity.begin(Tasks::TaskKind::Install, "server fixture", "Recovery");
            DownloadBatchController batches(&activity, &downloads, [&] { return installer.ownsDownloadBatch() ? task : Tasks::invalidTaskId(); });
            batches.setContinuation([&] { return installer.downloadContinuation(); }, {});
            installer.start(request, "Recovery", {});
            intent = installer.downloadContinuation();
            expect(batches.owns(task) && batches.pause(task) && !intent.isEmpty(), "server owns receipt before batch dispatch and pauses its file stage");
            expect(installer.isRunning() && !ServerRegistry::describe("Recovery").installed, "paused server is not falsely installed");
            expect(batches.resume(task) && wait([&] { return !installer.isRunning(); }) && ServerRegistry::describe("Recovery").installed,
                "server resumes live without losing its completion wiring");
        }
        DownloadManager downloads; ServerInstallRun::ServerInstallController resumed; resumed.setDownloadManager(&downloads);
        const auto properties = AppPaths::serverDir("Recovery") + "/server.properties";
        expect(write(properties, "external=true") && !resumed.continueDownload(intent), "server continuation refuses changed settings");
        QFile::remove(properties);
        expect(resumed.continueDownload(intent) && wait([&] { return !resumed.isRunning(); }) && ServerRegistry::describe("Recovery").installed,
            "new controller explicitly continues exact resolved server files");
        // ---- FA9–FA11 服务端的附带文件（#167：新建服务端时一起装的 Fabric API）----
        {
            const bool holdBefore = holdSecond; holdSecond = true;
            const auto vanillaJson = [&](const QString &) { return QJsonObject{{"downloads", QJsonObject{{"server", QJsonObject{{"url", url}, {"sha1", sha1}, {"size", payload.size()}}}}}}; };
            const auto apiAt = [&](const QString &path, const QString &filename) {
                VersionManager::ResourceFile file;
                file.url = QString(url).replace("/file?", path + "?");
                file.filename = filename; file.sha1 = sha1; file.size = payload.size();
                file.title = QStringLiteral("Fabric API");
                return file;
            };
            const QString failText = QStringLiteral(
                "Fabric API 下载失败，服务端本身已安装完成。如需补装 Fabric API，请在菜单中选择「修复（重新安装）」。");
            const QString apiStep = QStringLiteral("下载 Fabric API");
            const QString apiJar = QStringLiteral("fabric-api-0.119.4+1.20.1.jar");
            QStringList steps; int failedCell = -1; QString error;
            const auto runServer = [&](const QString &id, const QList<VersionManager::ResourceFile> &files) {
                info.name = id; steps.clear(); failedCell = -1; error.clear();
                QString created;
                if (!ServerRegistry::createServer(id, info, &created)) return false;
                DownloadManager local; local.setSegmentedDownloadEnabled(false);
                ServerInstallRun::ServerInstallController run; run.setDownloadManager(&local);
                run.setLocalVersionJson(vanillaJson);
                int terminals = 0; bool ok = false;
                QObject::connect(&run, &ServerInstallRun::ServerInstallController::stepsChanged, &run,
                    [&](const QStringList &names, int) { steps = names; });
                QObject::connect(&run, &ServerInstallRun::ServerInstallController::stepChanged, &run,
                    [&](int index, bool stepOk, const QString &) { if (!stepOk && failedCell < 0) failedCell = index; });
                QObject::connect(&run, &ServerInstallRun::ServerInstallController::finished, &run,
                    [&](auto outcome, const QString &text) { ++terminals; ok = outcome == ServerInstallRun::Outcome::Succeeded; error = text; });
                run.start(request, id, {}, nullptr, files);
                return wait([&] { return terminals == 1; }) && ok;
            };

            // FA9：附带文件和服务端同一批下进 <服务端>/mods/。
            expect(runServer("FaServer", {apiAt("/fa-server", apiJar)}), "FA9 新建服务端带 Fabric API：整趟装完");
            expect(read(AppPaths::serverDir("FaServer") + "/mods/" + apiJar) == payload &&
                       requestPaths.count("/fa-server") == 1 && ServerRegistry::describe("FaServer").installed,
                "FA9 Fabric API 落到 <服务端>/mods/<文件名>，sha1 校验通过，只请求一次");
            expect(steps.count(apiStep) == 1, "FA9 任务中心步骤里多一格「下载 Fabric API」");

            // FA10：附带文件 404 ⇒ 这一趟失败、文案是定稿那一句、失败记在 API 那一格。
            expect(!runServer("FaServerGone", {apiAt("/gone-fa-server", apiJar)}) && error.startsWith(failText),
                "FA10 Fabric API 下载失败：安装失败，文案是服务端专用那一句（指向菜单「修复（重新安装）」）");
            expect(failedCell >= 0 && steps.value(failedCell) == apiStep,
                "FA10 失败记在「下载 Fabric API」那一格，不记到服务端 jar 那一格上");
            // 服务端 jar 本身下好了 ⇒ 列表里算装好（能起）；API 由菜单「修复」再补（修复读记录判重）。
            expect(ServerRegistry::describe("FaServerGone").installed &&
                       !QFileInfo::exists(AppPaths::serverDir("FaServerGone") + "/mods/" + apiJar),
                "FA10 服务端 jar 照常下好，坏的 Fabric API 没有落盘");

            // FA11：下到一半的续装意图带着 instanceFiles，读回一致；改坏拒绝；mods/ 已有一份就不再下。
            {
                const QString id = QStringLiteral("FaServerHold");
                info.name = id;
                expect(ServerRegistry::createServer(id, info, &problem), "FA11 前提：服务端建好");
                DownloadManager local; local.setSegmentedDownloadEnabled(false);
                ServerInstallRun::ServerInstallController run; run.setDownloadManager(&local);
                run.setLocalVersionJson(vanillaJson);
                const auto held = apiAt("/hold-fa-server", apiJar);
                run.start(request, id, {}, nullptr, {held});
                expect(wait([&] { return requestPaths.contains("/hold-fa-server") && run.ownsDownloadBatch(); }),
                    "FA11 Fabric API 挂在半路，这一批仍归服务端安装");
                const QJsonObject holdIntent = run.downloadContinuation();
                QList<VersionManager::ResourceFile> readBack;
                expect(VersionManager::instanceFilesFromJson(holdIntent.value("instanceFiles").toArray(), &readBack) &&
                           readBack.size() == 1 && readBack.first().url == held.url &&
                           readBack.first().filename == held.filename && readBack.first().sha1 == held.sha1 &&
                           readBack.first().size == held.size && readBack.first().title == held.title,
                    "FA11 续装意图带着 instanceFiles，读回来与原参数一致");
                run.cancel();
                expect(wait([&] { return !run.isRunning() && !local.isBusy(); }), "FA11 取消后收干净");
                holdSecond = false;
                QJsonObject bad = holdIntent;
                QJsonArray rows = bad.value("instanceFiles").toArray();
                QJsonObject row = rows.first().toObject(); row.insert("filename", "../evil.jar"); rows[0] = row;
                bad.insert("instanceFiles", rows);
                ServerInstallRun::ServerInstallController refused; refused.setDownloadManager(&local);
                expect(!refused.continueDownload(bad), "FA11 意图里的附带文件被改坏（文件名带路径）：整单拒绝续装");
                expect(write(AppPaths::serverDir(id) + "/mods/fabric-api-0.118.0+1.20.1.jar", "already"),
                    "FA11 前提：用户在暂停期间自己放了一份 Fabric API");
                const auto heldRequests = requestPaths.count("/hold-fa-server");
                ServerInstallRun::ServerInstallController resumedApi; resumedApi.setDownloadManager(&local);
                expect(resumedApi.continueDownload(holdIntent) && wait([&] { return !resumedApi.isRunning(); }) &&
                           ServerRegistry::describe(id).installed,
                    "FA11 续装照常装完服务端");
                expect(requestPaths.count("/hold-fa-server") == heldRequests &&
                           !QFileInfo::exists(AppPaths::serverDir(id) + "/mods/" + apiJar),
                    "FA11 mods/ 里已有 Fabric API：续装不再下第二份");
            }
            holdSecond = holdBefore;
        }
        for (const auto &mode : {QString("retry-success"), QString("failure"), QString("noisy")}) {
            const auto id = "Watchdog-" + mode;
            ServerInstall::Request forge; forge.flavor = ServerInstall::Flavor::Forge; forge.gameVersion = "1.20.1"; forge.loaderVersion = "47.2.0";
            info.name = id; info.flavor = forge.flavor; info.loaderVersion = forge.loaderVersion;
            expect(ServerRegistry::createServer(id, info, &problem), "watchdog fixture server created");
            const auto dir = AppPaths::serverDir(id);
            expect(write(dir + "/.watchdog-fixture.json", QJsonDocument(QJsonObject{{"format", "wtfml-installer-watchdog-test/1"}, {"root", dir}, {"mode", mode}}).toJson()), "watchdog private marker saved");
            auto plan = ServerInstall::planFor(forge);
            plan.downloads[0].url = url; plan.downloads[0].sha1 = sha1; plan.downloads[0].size = payload.size();
            ServerInstallRun::ServerInstallController execution; execution.setDownloadManager(&downloads);
            execution.setInstallerWatchdogLimits(350, 1400);
            int terminals = 0; bool success = false; QString error;
            QObject::connect(&execution, &ServerInstallRun::ServerInstallController::finished, &execution,
                [&](auto outcome, const QString &text) { ++terminals; success = outcome == ServerInstallRun::Outcome::Succeeded; error = text; });
            execution.start(forge, id, app.applicationFilePath(), &plan);
            expect(wait([&] { return terminals == 1; }) && success == (mode == "retry-success"), "watchdog real process reaches the expected single terminal outcome");
            expect(read(dir + "/attempts").toInt() == (mode == "noisy" ? 1 : 2), "watchdog retries silence once but total deadline ignores noisy output");
            expect(QFileInfo::exists(dir + '/' + plan.downloads.first().fileName), "watchdog failure keeps downloaded installer");
            if (mode != "retry-success") expect(!error.isEmpty() && !ServerRegistry::describe(id).installed, "failed installer is not published as installed");
            if (mode == "failure") {
                expect(write(dir + "/.watchdog-fixture.json", QJsonDocument(QJsonObject{{"format", "wtfml-installer-watchdog-test/1"}, {"root", dir}, {"mode", "retry-success"}}).toJson()), "retry fixture becomes available again");
                terminals = 0; success = false;
                execution.start(forge, id, app.applicationFilePath(), &plan);
                expect(wait([&] { return terminals == 1; }) && success && ServerRegistry::describe(id).installed,
                    "explicit reinstallation reuses retained installer and succeeds after a watchdog failure");
            }
        }
        AppPaths::setMinecraftDir(oldRoot);
    }
    {
        DownloadManager downloader; downloader.setSegmentedDownloadEnabled(false);
        const QString receipt = fixture.filePath("file.receipt"), target = fixture.filePath("existing.bin");
        expect(write(target, "original"), "existing original created");
        downloader.beginBatch(); expect(downloader.enableCheckpoint(receipt, {{"title", "resource batch"}}), "checkpoint enabled only at batch boundary");
        downloader.downloadFile(url, target, sha1, payload.size(), VerifyMode::AlwaysDownload); downloader.endBatch();
        expect(downloader.canPauseBatch() && downloader.pauseBatch() && downloader.batchPaused(), "whole file batch pauses without a failure terminal signal");
        expect(read(target) == "original" && !read(receipt).contains("secret-proof"), "pause retains original and encrypted URL receipt");
        const int before = requests;
        expect(write(target, "external edit"), "simulate external edit while paused");
        QString problem;
        expect(!downloader.resumeBatch(&problem) && problem.contains(QStringLiteral("外部")) && requests == before && read(target) == "external edit", "changed original blocks resume before any network request");
        expect(write(target, "original") && downloader.resumeBatch(&problem), "unchanged original can resume its consented replacement");
        expect(wait([&] { return !downloader.isBusy(); }) && read(target) == payload, "resumed batch verifies artifact and atomically replaces original");
        downloader.forgetCheckpoint();
        expect(!QFileInfo::exists(receipt), "acknowledged successful batch removes receipt");
    }
    {
        DownloadManager downloader; downloader.setSegmentedDownloadEnabled(false);
        const auto target = fixture.filePath("race.bin");
        downloader.beginBatch(); expect(downloader.enableCheckpoint(fixture.filePath("race.receipt"), {}), "race checkpoint created");
        downloader.downloadFile(url, target, sha1, payload.size(), VerifyMode::AlwaysDownload); downloader.endBatch();
        // Dispatch has captured the absent target, then another writer creates it before commit.
        QCoreApplication::processEvents(QEventLoop::AllEvents, 1);
        expect(write(target, "keep-other-writer"), "concurrent destination created");
        expect(wait([&] { return !downloader.isBusy(); }) && read(target) == "keep-other-writer" && downloader.stats().failed == 1,
            "commit guard preserves destination created during an overwrite-capable transfer");
        downloader.cancelBatch();
    }
    {
        DownloadManager downloader; downloader.setMaxConcurrentDownloads(1);
        const auto first = fixture.filePath("unknown-one.bin"), second = fixture.filePath("unknown-two.bin");
        const int before = requests;
        downloader.beginBatch(); expect(downloader.enableCheckpoint(fixture.filePath("unknown.receipt"), {}), "no-hash batch receipt created");
        downloader.downloadFile(url, first, {}, payload.size(), VerifyMode::AlwaysDownload);
        downloader.downloadFile(QString(url).replace("/file?", "/hold?"), second, {}, payload.size(), VerifyMode::AlwaysDownload);
        downloader.endBatch();
        expect(wait([&] { return requests - before == 2; }) && downloader.pauseBatch() && read(first) == payload && !QFileInfo::exists(second),
            "pause retains a committed no-hash file and stops its unfinished sibling");
        holdSecond = false; QString problem;
        expect(downloader.resumeBatch(&problem) && wait([&] { return !downloader.isBusy(); }) && read(second) == payload && requests - before == 3,
            "recorded output identity skips a completed no-hash file and downloads only the missing sibling");
        downloader.forgetCheckpoint();
    }
    {
        ActivityCenterController activity; activity.tasks()->setHistoryPath(fixture.filePath("tasks.json"));
        const auto id = activity.begin(Tasks::TaskKind::Download, QStringLiteral("安装测试文件"));
        auto downloader = std::make_unique<DownloadManager>(); downloader->setSegmentedDownloadEnabled(false);
        auto controller = std::make_unique<DownloadBatchController>(&activity, downloader.get(), [id] { return id; });
        const auto first = fixture.filePath("one.bin"), second = fixture.filePath("two.bin");
        downloader->beginBatch(); downloader->downloadFile(url, first, sha1, payload.size()); downloader->downloadFile(url, second, sha1, payload.size()); downloader->endBatch();
        expect(controller->owns(id) && controller->pause(id), "task centre owns a paused multi-file installation download");
        activity.tasks()->saveHistory();
        controller.reset(); downloader.reset();
        QProcess child; auto args = app.arguments().mid(1);
        args << "--batch-resume-root" << fixture.path();
        child.start(app.applicationFilePath(), args);
        expect(wait([&] { return child.state() == QProcess::NotRunning; }) && child.exitCode() == 0 && read(first) == payload && read(second) == payload,
            "fresh OS process restores both files from protected receipt without executing an installer");
        if (child.state() != QProcess::NotRunning) { child.kill(); child.waitForFinished(1000); }
        const auto folders = QDir(fixture.filePath("download-batches")).entryList({"*.receipt"}, QDir::Files);
        expect(folders.isEmpty(), "restored successful batch retires execution receipt");
    }
    {
        const auto bad = fixture.filePath("malformed.receipt"); expect(write(bad, "retain damaged receipt"), "damaged receipt fixture created");
        DownloadManager downloader; QString problem;
        expect(!downloader.restoreBatch(bad, &problem) && read(bad) == "retain damaged receipt", "unreadable receipt is preserved and never executed");
    }
    {
        const auto root = fixture.filePath("continuation"); QDir().mkpath(root);
        ActivityCenterController activity; activity.tasks()->setHistoryPath(root + "/tasks.json");
        const auto id = activity.begin(Tasks::TaskKind::Install, QStringLiteral("需要手动接续的安装"));
        auto downloader = std::make_unique<DownloadManager>(); downloader->setSegmentedDownloadEnabled(false);
        auto controller = std::make_unique<DownloadBatchController>(&activity, downloader.get(), [id] { return id; });
        controller->setContinuation([] { return QJsonObject{{"kind", "explicit-test"}}; }, [](Tasks::TaskId, const QJsonObject &) { return false; });
        downloader->beginBatch(); downloader->downloadFile(url, root + "/artifact.bin", sha1, payload.size()); downloader->endBatch();
        expect(controller->pause(id) && activity.tasks()->saveHistory(), "installation intent checkpoints alongside file receipt");
        controller.reset(); downloader.reset();
        QProcess child; auto args = app.arguments().mid(1); args << "--batch-resume-root" << root;
        child.start(app.applicationFilePath(), args);
        expect(wait([&] { return child.state() == QProcess::NotRunning; }) && child.exitCode() == 0 && read(root + "/artifact.bin") == payload,
            "fresh process must wait for a second explicit action before invoking installation continuation exactly once");
        if (child.state() != QProcess::NotRunning) { child.kill(); child.waitForFinished(1000); }
    }
    // 「首装一开始就要把目标实例的配置目录拍个快照」那一拍**不在界面线程上**：
    // 批次开门时只登记便宜的接续意图，那一棵树在后台走完再补进恢复记录。
    // 这棵树有多大、走一趟要多久，量在 `tests/core_modules/PresetSnapshotScaleTests.cpp`。
    {
        const auto root = fixture.filePath("async-preset-targets"); QDir().mkpath(root);
        const auto instance = root + "/versions/async-instance";
        QDir().mkpath(instance + "/config");
        bool fixtureOk = write(instance + "/options.txt", "fov:1") && write(instance + "/config/mod.json", "{}");
        for (int i = 0; i < 300 && fixtureOk; ++i)
            fixtureOk = write(instance + QStringLiteral("/config/pack-%1.json").arg(i, 3, 10, QChar(QLatin1Char('0'))),
                              QByteArray(1024, 'k'));
        expect(fixtureOk, "preset initialization target fixture prepared");
        const auto intent = [&] {
            return QJsonObject{{"kind", "named-vanilla"}, {"root", root}, {"instance", "async-instance"},
                               {"originals", QJsonObject()},
                               {"presets", QJsonArray{QJsonObject{{"id", "preset"}}}}};
        }();
        const auto targetTree = [](const QJsonObject &asked) {
            return Presets::snapshotInitializationTargets(
                QDir(asked.value("root").toString()).filePath("versions/" + asked.value("instance").toString()));
        };
        // 同一棵树同步走一遍的代价（对照用）：这一拍原来就在 `beginBatch()` 里面。
        QElapsedTimer syncClock; syncClock.start();
        const auto directWalk = targetTree(intent);
        const qint64 syncUs = syncClock.nsecsElapsed() / 1000;
        expect(!directWalk.isEmpty(), "preset initialization target fixture walks on this machine");
        for (const QString mode : {QString("lands"), QString("fails")}) {
            ActivityCenterController activity; activity.tasks()->setHistoryPath(root + "/tasks.json");
            const auto id = activity.begin(Tasks::TaskKind::Install, QStringLiteral("异步快照"));
            auto downloader = std::make_unique<DownloadManager>(); downloader->setSegmentedDownloadEnabled(false);
            auto controller = std::make_unique<DownloadBatchController>(&activity, downloader.get(), [id] { return id; });
            int snapshotCalls = 0; bool offThread = false;
            controller->setContinuation([intent] { return intent; },
                [](Tasks::TaskId, const QJsonObject &) { return false; }, {},
                [&](const QJsonObject &asked, const std::atomic_bool *) {
                    ++snapshotCalls;
                    offThread = QThread::currentThread() != qApp->thread();
                    return mode == "lands" ? targetTree(asked) : QJsonObject();
                });
            QElapsedTimer startClock; startClock.start();
            holdSecond = true; // 让这一份停在半路上：快照落地时这一批还得开着
            downloader->beginBatch();
            const qint64 beginUs = startClock.nsecsElapsed() / 1000;
            downloader->downloadFile(QString(url).replace("/file?", "/hold?"), root + "/stalled.bin", sha1, payload.size());
            downloader->endBatch();
            printf("MEASURE preset-targets target=begin mode=%s begin_us=%lld sync_same_tree_us=%lld\n",
                   qPrintable(mode), static_cast<long long>(beginUs), static_cast<long long>(syncUs));
            expect(controller->owns(id), "batch start registers an installation receipt");
            const auto registered = downloader->checkpointContext().value("continuation").toObject();
            expect(registered.value("kind") == "named-vanilla" && !registered.contains("presetTargets"),
                   "batch start records the intent without hashing the configuration tree");
            expect(wait([&] { return snapshotCalls > 0; }) && offThread,
                   "configuration tree snapshot runs off the interface thread");
            if (mode == "lands") {
                expect(wait([&] {
                           const auto continuation = downloader->checkpointContext().value("continuation").toObject();
                           return continuation.contains("presetTargets");
                       }),
                       "background snapshot is merged into the live receipt");
                const auto continuation = downloader->checkpointContext().value("continuation").toObject();
                expect(continuation.value("presetTargets").toObject() == targetTree(intent),
                       "merged snapshot matches a fresh walk of the same tree");
            } else {
                expect(wait([&] { return downloader->checkpointContext().value("continuation").toObject().isEmpty(); }),
                       "an unreadable configuration tree drops the whole continuation instead of keeping half of it");
            }
            holdSecond = false;
            downloader->cancelBatch();
            controller.reset(); downloader.reset();
        }
    }
    {
        const auto previousRoot = AppPaths::minecraftDir();
        const auto root = fixture.filePath("vm-root"); QDir().mkpath(root); AppPaths::setMinecraftDir(root);
        // 内容寻址缓存：`VersionManager::downloadResourceFiles()` 命中 `<cache>/objects/<sha1>` 时
        // 整批不出网，直接复制到落点并当场收尾 —— 没有可暂停 / 停放 / 取消的批次。下面三节要的正是
        // 网络那一趟，而同一份 payload 的 sha1 全程一样、上一节下完就写进了缓存，所以每节开跑前
        // 先把这一份缓存清掉（不清的话这几节在同一个 root 里第二次起就成了「秒完成」）。
        const auto dropObjectCache = [&sha1] { QFile::remove(AppPaths::downloadObjectCachePath(sha1)); };
        ActivityCenterController activity; activity.tasks()->setHistoryPath(root + "/tasks.json");
        auto id = activity.begin(Tasks::TaskKind::Download, QStringLiteral("实例资源文件"));
        VersionManager manager; manager.downloads()->setSegmentedDownloadEnabled(false);
        DownloadBatchController controller(&activity, manager.downloads(), [&] { return id; });
        int terminals = 0; bool succeeded = false;
        QObject::connect(&manager, &VersionManager::resourceDownloadFinished, &manager,
            [&](const QString &, bool success, const QString &) { ++terminals; succeeded = success; activity.finish(id, success, {}, false); });
        dropObjectCache();
        expect(manager.downloadResourceFiles(root + "/mods", "test-instance", "mods",
            {{url, "a.bin", sha1, payload.size(), {}}, {url, "b.bin", sha1, payload.size(), {}}}) && controller.pause(id),
            "real VersionManager resource executor pauses through the activity controller");
        expect(terminals == 0 && manager.isDownloading() && manager.busyVersionId() == "test-instance", "paused resource batch retains instance ownership without a spurious failure");
        const QSet<QString> targets = manager.activeResourceDownloadPaths();
        expect(targets.contains(QDir::cleanPath(root + "/mods/a.bin")) &&
                   targets.contains(QDir::cleanPath(root + "/mods/b.bin")) && targets.size() == 2,
               "resource batch exposes exactly the files it will write");
        expect(controller.resume(id) && wait([&] { return terminals == 1; }) && succeeded && read(root + "/mods/a.bin") == payload && read(root + "/mods/b.bin") == payload,
            "resource continuation preserves its original VM completion wiring and completes exactly once");
        expect(manager.activeResourceDownloadPaths().isEmpty(), "finished resource batch releases its write targets");

        const auto instance = root + "/versions/core-test"; QDir().mkpath(instance);
        const QJsonObject json{{"id", "core-test"}, {"mainClass", "test.Main"}, {"libraries", QJsonArray()},
            {"downloads", QJsonObject{{"client", QJsonObject{{"url", url}, {"sha1", sha1}, {"size", payload.size()}}}}}};
        expect(write(instance + "/core-test.json", QJsonDocument(json).toJson()), "real installation-file metadata prepared");
        id = activity.begin(Tasks::TaskKind::Install, QStringLiteral("补齐安装文件")); terminals = 0; succeeded = false;
        QObject::connect(&manager, &VersionManager::versionDownloadFinished, &manager,
            [&](const QString &, bool success, const QString &) { ++terminals; succeeded = success; activity.finish(id, success, {}, false); });
        manager.repairVersionFiles("core-test");
        expect(controller.pause(id) && terminals == 0 && manager.busyVersionId() == "core-test", "real core installation download pauses while keeping the instance locked");
        expect(controller.resume(id) && wait([&] { return terminals == 1; }) && succeeded && read(instance + "/core-test.jar") == payload,
            "real core executor continues after a pause and reports one verified completion");
        id = activity.begin(Tasks::TaskKind::Install, QStringLiteral("发布命名实例")); terminals = 0; succeeded = false;
        namedMetadata = QJsonDocument(json).toJson();
        const auto metaUrl = QString(url).replace("/file?", "/named-meta?");
        namedManifest = QJsonDocument(QJsonObject{{"versions", QJsonArray{QJsonObject{{"id", "core-test"}, {"url", metaUrl}, {"type", "release"}}}}}).toJson();
        manager.downloads()->setUseMirror(false);
        manager.downloads()->setVersionManifestUrlOverride(QString(url).replace("/file?", "/named-manifest?"));
        manager.downloads()->fetchVersionManifest();
        expect(wait([&] { return !manager.downloads()->getAvailableVersions().isEmpty(); }), "named installation metadata is provided by the local fixture only");
        manager.installNamedVanilla("named-complete", "core-test");
        expect(wait([&] { return terminals == 1; }) && succeeded && manager.installedVersions().contains("named-complete") &&
            !InstanceFiles::isUnfinishedImport("named-complete") && QFileInfo::exists(AppPaths::versionMetaPath("named-complete")),
            "completed named aliases publish their instance identity and are not mistaken for interrupted imports");
        {
            const QString namedDir = AppPaths::versionDir(QStringLiteral("named-complete"));
            const QJsonObject flatJson =
                QJsonDocument::fromJson(read(namedDir + QStringLiteral("/named-complete.json"))).object();
            const QJsonObject metaObj =
                QJsonDocument::fromJson(read(AppPaths::versionMetaPath(QStringLiteral("named-complete")))).object();
            expect(QFileInfo::exists(namedDir + QStringLiteral("/named-complete.jar")) &&
                       flatJson.value(QStringLiteral("id")).toString() == QStringLiteral("named-complete") &&
                       flatJson.value(QStringLiteral("clientVersion")).toString() == QStringLiteral("core-test") &&
                       !flatJson.contains(QStringLiteral("inheritsFrom")) &&
                       !flatJson.contains(QStringLiteral("jar")) &&
                       metaObj.value(QStringLiteral("name")).toString() == QStringLiteral("named-complete") &&
                       metaObj.value(QStringLiteral("realVersion")).toString() == QStringLiteral("core-test"),
                   "named vanilla installation produces a flat single-folder instance with client JAR and custom display name");
        }
        // #193 复用命名安装的本地版本清单，由测试子进程写出 NeoForge 安装器的版本清单。
        {
            const auto savedMetadata = namedMetadata;
            const auto savedManifest = namedManifest;
            const auto savedRoot = AppPaths::minecraftDir();
            const auto restore = qScopeGuard([&] {
                namedMetadata = savedMetadata;
                namedManifest = savedManifest;
                AppPaths::setMinecraftDir(savedRoot);
            });
            AppPaths::setMinecraftDir(fixture.filePath("nf193-root"));
            const QString installers = AppPaths::installerCacheDir();
            const QString entryPath = fixture.filePath("nf193-readme.txt");
            const QString jarPath = installers + QStringLiteral("/neoforge-26.3.0.118-installer.jar");
            // 缓存中的安装器不含任何依赖清单，避免启动下载或预取。
            QString zipError;
            const bool cached = QDir().mkpath(installers) && write(entryPath, "fixture") &&
                                ZipUtil::createZip(jarPath, {{QStringLiteral("README.txt"), entryPath}}, &zipError);
            const QJsonObject marker{{"format", "wtfml-neoforge-installer-test/1"},
                                     {"root", QDir::cleanPath(installers)}};
            const bool ready = cached && write(installers + QStringLiteral("/.watchdog-fixture.json"),
                                               QJsonDocument(marker).toJson(QJsonDocument::Compact));
            expect(ready, "#193 installer archive and subprocess fixture are cached");
            if (ready) {
                const QString game = QStringLiteral("26.3");
                const QString loader = QStringLiteral("26.3.0.118");
                const QString target = QStringLiteral("26.3-NeoForge");
                QJsonObject parent = json;
                parent.insert(QStringLiteral("id"), game);
                namedMetadata = QJsonDocument(parent).toJson();
                namedManifest = QJsonDocument(QJsonObject{{"versions", QJsonArray{QJsonObject{
                    {"id", game}, {"url", metaUrl}, {"type", "release"}}}}}).toJson();

                VersionManager named;
                auto *checksum = new LoaderChecksumFixture(named,
                    QUrl(LoaderMeta::neoforgeInstallerUrl(loader) + QStringLiteral(".sha1")), read(jarPath));
                named.downloads()->setSegmentedDownloadEnabled(false);
                named.downloads()->setUseMirror(false);
                named.downloads()->setVersionManifestUrlOverride(
                    QString(url).replace("/file?", "/named-manifest?"));
                named.downloads()->fetchVersionManifest();
                const bool manifestReady = wait([&] {
                    const auto versions = named.downloads()->getAvailableVersions();
                    return !versions.isEmpty() && versions.first().id == game;
                });
                expect(manifestReady, "#193 vanilla manifest loaded from the local fixture");
                if (manifestReady) {
                    int completions = 0;
                    bool installed = false;
                    QString message;
                    QObject::connect(&named, &VersionManager::versionDownloadFinished, &named,
                        [&](const QString &id, bool ok, const QString &result) {
                            if (id != target) return;
                            ++completions;
                            installed = ok;
                            message = result;
                        });
                    named.installNamedLoader(target, game, VersionManager::LoaderKind::NeoForge,
                                             loader, QCoreApplication::applicationFilePath());
                    const bool finished = wait([&] { return completions > 0; });
                    if (!installed) std::fprintf(stderr, "#193 install result: %s\n", qUtf8Printable(message));
                    expect(checksum->verifiedOnce(), "#193 verifies the cached installer against its official SHA-1 URL");
                    expect(finished && completions == 1 && installed && named.installedVersions().contains(target),
                           "#193 named NeoForge install publishes one successful completion");
                    expect(message == QStringLiteral("实例「26.3-NeoForge」安装完成（基于 26.3 NeoForge 26.3.0.118）。"),
                           "#193 named NeoForge reports the instance and its versions once");
                }
            }
        }
        {
            // 中途中断的命名安装：留下 wtfml.importing（kind=named）+ 已下载好的客户端 JAR。
            // 用原参数重跑 installNamedVanilla 应认出自身未完成目录、按 SHA-1 复用 JAR 且不报冲突，
            // 装完后 versions/ 下仍只有这一个目录，不产生 core-test/ 中间目录。
            const auto resumeRoot = fixture.filePath("named-resume-root");
            QDir().mkpath(resumeRoot);
            AppPaths::setMinecraftDir(resumeRoot);
            const QString resumeId = QStringLiteral("named-resume");
            const QString resumeDir = AppPaths::versionDir(resumeId);
            QDir().mkpath(resumeDir);
            expect(write(InstanceFiles::importMarkerPath(resumeId),
                         QByteArrayLiteral("{\"attempt\":\"interrupted-named\",\"kind\":\"named\","
                                           "\"startedAt\":\"2026-01-01T00:00:00Z\",\"gameVersion\":\"core-test\"}")),
                   "interrupted named install marker fixture written");
            expect(write(resumeDir + QLatin1Char('/') + resumeId + QStringLiteral(".jar"), payload),
                   "pre-downloaded client JAR fixture written for SHA-1 reuse");

            VersionManager resumeManager;
            resumeManager.downloads()->setSegmentedDownloadEnabled(false);
            resumeManager.downloads()->setUseMirror(false);
            resumeManager.downloads()->setVersionManifestUrlOverride(
                QString(url).replace("/file?", "/named-manifest?"));
            resumeManager.downloads()->fetchVersionManifest();
            expect(wait([&] { return !resumeManager.downloads()->getAvailableVersions().isEmpty(); }),
                   "named resume metadata manifest loaded");
            expect(InstanceFiles::isUnfinishedImport(resumeId) &&
                       InstanceFiles::isUnfinishedNamedInstall(resumeId) &&
                       !resumeManager.installedVersions().contains(resumeId) &&
                       InstanceFiles::checkImportTargetName(resumeId) == InstanceFiles::ImportNameVerdict::Taken,
                   "interrupted named install is hidden from installed list and rejected by modpack resume");

            int resumeTerminals = 0;
            bool resumeOk = false;
            QObject::connect(&resumeManager, &VersionManager::versionDownloadFinished, &resumeManager,
                [&](const QString &finishedId, bool ok, const QString &) {
                    if (finishedId != resumeId) return;
                    ++resumeTerminals;
                    resumeOk = ok;
                });
            const int requestsBeforeResume = requests;
            resumeManager.installNamedVanilla(resumeId, QStringLiteral("core-test"));
            expect(wait([&] { return resumeTerminals == 1; }) && resumeOk,
                   "re-running installNamedVanilla with original parameters finishes interrupted named install");
            const QStringList resumeDirs =
                QDir(AppPaths::versionsDir()).entryList(QDir::Dirs | QDir::NoDotAndDotDot);
            const QJsonObject resumedJson =
                QJsonDocument::fromJson(read(resumeDir + QLatin1Char('/') + resumeId + QStringLiteral(".json"))).object();
            expect(!InstanceFiles::isUnfinishedImport(resumeId) &&
                       !QFileInfo::exists(InstanceFiles::importMarkerPath(resumeId)) &&
                       resumeManager.installedVersions().contains(resumeId) &&
                       resumeDirs == QStringList{resumeId} &&
                       !QDir(AppPaths::versionDir(QStringLiteral("core-test"))).exists() &&
                       read(resumeDir + QLatin1Char('/') + resumeId + QStringLiteral(".jar")) == payload &&
                       resumedJson.value(QStringLiteral("clientVersion")).toString() == QStringLiteral("core-test") &&
                       !resumedJson.contains(QStringLiteral("inheritsFrom")) &&
                       requests == requestsBeforeResume + 1,
                   "resumed named install reuses existing JAR by SHA-1, clears marker, and leaves only one folder under versions/");

            // 默认名（instanceId == gameVersion）安装不写 wtfml.meta.name，避免显示名重复。
            int defaultTerminals = 0;
            bool defaultOk = false;
            QObject::connect(&resumeManager, &VersionManager::versionDownloadFinished, &resumeManager,
                [&](const QString &finishedId, bool ok, const QString &) {
                    if (finishedId != QStringLiteral("core-test")) return;
                    ++defaultTerminals;
                    defaultOk = ok;
                });
            resumeManager.installNamedVanilla(QStringLiteral("core-test"), QStringLiteral("core-test"));
            expect(wait([&] { return defaultTerminals == 1; }) && defaultOk,
                   "default-named vanilla install succeeds");
            const QJsonObject defaultMeta =
                QJsonDocument::fromJson(read(AppPaths::versionMetaPath(QStringLiteral("core-test")))).object();
            expect(!defaultMeta.contains(QStringLiteral("name")) &&
                       defaultMeta.value(QStringLiteral("realVersion")).toString() == QStringLiteral("core-test") &&
                       formatVersionName(resumeManager.displayParts(QStringLiteral("core-test"))) ==
                           QStringLiteral("core-test"),
                   "default-named instance omits wtfml.meta name field so display name does not duplicate");

            // 修复已装好的实例：下载失败也不能留下 wtfml.importing，否则实例会从启动列表里消失。
            const QString repairId = QStringLiteral("named-repair");
            const QString repairDir = AppPaths::versionDir(repairId);
            const QString repairMarker = InstanceFiles::importMarkerPath(repairId);
            const QByteArray repairJson = QByteArrayLiteral(
                R"({"id":"named-repair","clientVersion":"core-test","type":"release","mainClass":"old.Main","libraries":[]})");
            QDir().mkpath(repairDir);
            expect(write(repairDir + QStringLiteral("/named-repair.json"), repairJson) &&
                       write(repairDir + QStringLiteral("/named-repair.jar"), QByteArrayLiteral("damaged-client")) &&
                       write(AppPaths::versionMetaPath(repairId),
                             QByteArrayLiteral(R"({"name":"named-repair","realVersion":"core-test"})")),
                   "installed named instance fixture written for repair");

            int repairTerminals = 0;
            bool repairOk = false;
            bool markerSeen = false;
            QObject::connect(&resumeManager, &VersionManager::versionDownloadFinished, &resumeManager,
                [&](const QString &finishedId, bool ok, const QString &) {
                    if (finishedId != repairId) return;
                    ++repairTerminals;
                    repairOk = ok;
                });
            const QByteArray goodMetadata = namedMetadata;
            QJsonObject brokenCore = QJsonDocument::fromJson(goodMetadata).object();
            brokenCore.insert(QStringLiteral("downloads"), QJsonObject{{"client", QJsonObject{
                {"url", QString(url).replace("/file?", "/gone?")},
                {"sha1", QString(40, QLatin1Char('0'))}, {"size", payload.size()}}}});
            namedMetadata = QJsonDocument(brokenCore).toJson();
            resumeManager.installNamedVanilla(repairId, QStringLiteral("core-test"));
            expect(!QFileInfo::exists(repairMarker), "repairing an installed instance writes no unfinished marker");
            expect(wait([&] { return repairTerminals == 1; }) && !repairOk &&
                       !QFileInfo::exists(repairMarker) &&
                       read(repairDir + QStringLiteral("/named-repair.json")) == repairJson &&
                       !InstanceFiles::isUnfinishedImport(repairId) &&
                       resumeManager.installedVersions().contains(repairId),
                   "failed repair of an installed named instance keeps it launchable with its old JSON");

            namedMetadata = goodMetadata;
            repairTerminals = 0;
            // 版本 json 与客户端 JAR 两次请求到达时、以及终态时都看一眼标记。
            beforeResponse = [&] {
                markerSeen = markerSeen || QFileInfo::exists(repairMarker);
                beforeResponse = [&] { markerSeen = markerSeen || QFileInfo::exists(repairMarker); };
            };
            resumeManager.installNamedVanilla(repairId, QStringLiteral("core-test"));
            markerSeen = markerSeen || QFileInfo::exists(repairMarker);
            expect(wait([&] { return repairTerminals == 1; }) && repairOk && !markerSeen &&
                       !QFileInfo::exists(repairMarker) &&
                       read(repairDir + QStringLiteral("/named-repair.jar")) == payload,
                   "successful repair of an installed named instance never creates the unfinished marker");
            beforeResponse = {};

            AppPaths::setMinecraftDir(root);
        }
        id = activity.begin(Tasks::TaskKind::Download, QStringLiteral("取消已暂停资源"));
        dropObjectCache();
        expect(manager.downloadResourceFiles(root + "/mods", "test-instance", "cancelled",
            {{url, "cancelled.bin", sha1, payload.size(), {}}}) && controller.pause(id), "resource cancellation fixture pauses");
        expect(manager.canCancelDownload() && manager.cancelActiveDownload() && !manager.isDownloading() && !controller.owns(id) &&
            !activity.tasks()->snapshot(id).capabilities.canRecover && !QFileInfo::exists(root + "/mods/cancelled.bin"),
            "explicit cancellation retires the paused VM receipt without resurrecting a recovery action");
        // 加载器的原版文件阶段让位（#355）：主窗口的 DownloadQueueController::park() 走的就是下面这几步
        // （恢复控制器卸下批次 → 数据层静默收起）。卸下后既不在下载也不在装加载器、下载器不忙，
        // 那一行仍是「已暂停」；重跑时已下好的库不再请求，到「启动 Forge 安装器」那一步为止。
        {
            const bool holdBefore = holdSecond; holdSecond = true;
            const QString parent = QStringLiteral("loader-parent");
            const auto artifactAt = [&](const QString &path) {
                return QJsonObject{{"url", QString(url).replace("/file?", path + "?")}, {"sha1", sha1}, {"size", payload.size()}};
            };
            QJsonObject library = artifactAt("/loaderlib"); library.insert("path", "q/loaderlib/1/loaderlib-1.jar");
            QJsonObject client = artifactAt("/hold-loader");
            client.insert("sha1", QString::fromLatin1(QCryptographicHash::hash(loaderClient, QCryptographicHash::Sha1).toHex()));
            namedMetadata = QJsonDocument(QJsonObject{{"id", parent}, {"type", "release"}, {"mainClass", "test.Main"},
                {"libraries", QJsonArray{QJsonObject{{"name", "q:loaderlib:1"}, {"downloads", QJsonObject{{"artifact", library}}}}}},
                {"downloads", QJsonObject{{"client", client}}}}).toJson();
            namedManifest = QJsonDocument(QJsonObject{{"versions", QJsonArray{QJsonObject{{"id", parent},
                {"url", QString(url).replace("/file?", "/named-meta?")}, {"type", "release"}}}}}).toJson();
            manager.downloads()->fetchVersionManifest();
            expect(wait([&] { for (const auto &v : manager.downloads()->getAvailableVersions()) if (v.id == parent) return true; return false; }),
                "loader parent metadata is provided by the local fixture only");
            const auto libPath = root + "/libraries/q/loaderlib/1/loaderlib-1.jar";
            // 单目录安装（第 8 条）：原版客户端直接落进目标实例目录，versions/<原版号>/ 不建。
            const auto loaderId = parent + QStringLiteral("-forge-52.1.20");
            const auto clientPath = root + "/versions/" + loaderId + "/" + loaderId + ".jar";
            bool installerReached = false;
            const auto observe = QObject::connect(&manager, &VersionManager::loaderInstallMessage, &manager, [&](const QString &text) {
                if (!text.contains(QStringLiteral("已就绪，正在启动 Forge 安装器"))) return;
                installerReached = true;
                QTimer::singleShot(0, &manager, [&manager] { manager.cancelActiveDownload(); });
            });
            id = activity.begin(Tasks::TaskKind::Install, QStringLiteral("安装 Forge（让位）"));
            manager.installLoaderVersion(parent, VersionManager::LoaderKind::Forge, {}, QStringLiteral("52.1.20"));
            expect(wait([&] { return QFileInfo(libPath).size() == payload.size() && requestPaths.contains("/hold-loader") &&
                                     controller.owns(id) && manager.downloads()->canPauseBatch(); }) &&
                   controller.pause(id) && wait([&] { return manager.downloads()->pausedBatchQuiescent(); }) &&
                   manager.ownsPausedBatch() && controller.canPark(id),
                "loader parent-file stage pauses into a batch the shared queue can park");
            activity.tasks()->holdTerminal(id, true);
            expect(controller.park(id) && manager.suspendPausedBatch(QStringLiteral("已暂停，并让出下载队列。")) &&
                   !manager.isDownloading() && !manager.isLoaderInstalling() && !manager.downloads()->isBusy() &&
                   activity.tasks()->snapshot(id).state == Tasks::TaskState::Paused && !installerReached,
                "parked loader stage leaves the downloader idle, the loader state machine clear and the row paused");
            activity.tasks()->holdTerminal(id, false);
            holdSecond = false;
            manager.installLoaderVersion(parent, VersionManager::LoaderKind::Forge, {}, QStringLiteral("52.1.20"));
            expect(wait([&] { return installerReached; }) && requestPaths.count("/loaderlib") == 1 && read(clientPath) == loaderClient &&
                       !QFileInfo::exists(root + "/versions/" + parent),
                "re-running the yielded loader install skips the finished library and completes the parent files");
            wait([&] { return !manager.isLoaderInstalling() && !manager.isDownloading(); });
            QObject::disconnect(observe);
            holdSecond = holdBefore;
        }
        // 让位后重启（#355）：卸下的批次把恢复记录留在盘上。下次启动时恢复控制器拿这份记录交给
        // 新的下载器（restoreBatch）—— 已经下好的那个文件不再请求，只补没下完的那个。
        {
            const bool holdBefore = holdSecond; holdSecond = true;
            id = activity.begin(Tasks::TaskKind::Download, QStringLiteral("让位后重启"));
            const auto first = root + "/mods/yield-a.bin", second = root + "/mods/yield-b.bin";
            const auto holdUrl = QString(url).replace("/file?", "/hold-yield?");
            dropObjectCache();
            expect(manager.downloadResourceFiles(root + "/mods", "test-instance", "yield-restart",
                       {{url, "yield-a.bin", sha1, payload.size(), {}}, {holdUrl, "yield-b.bin", sha1, payload.size(), {}}}) &&
                   wait([&] { return QFileInfo(first).size() == payload.size() && requestPaths.contains("/hold-yield") &&
                                     controller.owns(id) && manager.downloads()->canPauseBatch(); }) &&
                   controller.pause(id) && wait([&] { return manager.downloads()->pausedBatchQuiescent(); }) &&
                   controller.canPark(id),
                "resource batch paused halfway can be parked");
            activity.tasks()->holdTerminal(id, true);
            expect(controller.park(id) && manager.suspendPausedBatch(QStringLiteral("已暂停，并让出下载队列。")) &&
                       !manager.isDownloading() && !manager.downloads()->isBusy() && controller.owns(id),
                   "parked resource batch leaves the downloader idle and keeps its recovery record");
            QString receiptPath;
            for (const auto &name : QDir(root + "/download-batches").entryList({"*.receipt"}, QDir::Files)) {
                DownloadCheckpoint saved;
                if (saved.load(root + "/download-batches/" + name) &&
                    saved.context.value("task").toString() == QString::number(id)) {
                    receiptPath = root + "/download-batches/" + name;
                }
                saved.lock.reset();
            }
            expect(!receiptPath.isEmpty(), "the parked batch's receipt stays on disk after yielding");
            holdSecond = false;
            const auto firstRequests = requestPaths.count("/file"), secondRequests = requestPaths.count("/hold-yield");
            DownloadManager restarted; restarted.setSegmentedDownloadEnabled(false);
            QString problem;
            expect(!receiptPath.isEmpty() && restarted.restoreBatch(receiptPath, &problem) &&
                       wait([&] { return !restarted.isBusy(); }) && read(second) == payload && read(first) == payload &&
                       requestPaths.count("/file") == firstRequests && requestPaths.count("/hold-yield") == secondRequests + 1,
                   "restoring the yielded receipt after a restart skips the finished file and fetches only the missing one");
            restarted.forgetCheckpoint();
            activity.tasks()->holdTerminal(id, false);
            holdSecond = holdBefore;
        }
        // ---- FA5–FA8 命名安装的附带文件（#167；Fabric API 走的就是这条路）----
        // 数据层不认识 Fabric API，只认「随实例一起下的文件」。原版和加载器两条路都在
        // startFlatVanillaFiles / startFlatCoreBatch 的同一处登记附带文件，这里用 installNamedVanilla 离线走通。
        {
            const bool holdBefore = holdSecond; holdSecond = true;
            namedMetadata = QJsonDocument(json).toJson();
            namedManifest = QJsonDocument(QJsonObject{{"versions", QJsonArray{QJsonObject{{"id", "core-test"},
                {"url", metaUrl}, {"type", "release"}}}}}).toJson();
            manager.downloads()->fetchVersionManifest();
            expect(wait([&] { for (const auto &v : manager.downloads()->getAvailableVersions()) if (v.id == "core-test") return true; return false; }),
                "FA5 前提：本机清单里重新列出 core-test");
            const auto extraAt = [&](const QString &path, const QString &filename, const QString &fileSha1 = QString()) {
                VersionManager::ResourceFile file;
                file.url = QString(url).replace("/file?", path + "?");
                file.filename = filename;
                file.sha1 = fileSha1.isEmpty() ? sha1 : fileSha1;
                file.size = payload.size();
                file.title = QStringLiteral("Fabric API");
                return file;
            };
            const auto modsOf = [](const QString &instance) { return AppPaths::versionDir(instance) + QStringLiteral("/mods/"); };
            const QString failText =
                QStringLiteral("Fabric API 下载失败。再次安装将继续未完成的部分，也可取消选择 Fabric API 后重试。");
            QString lastMessage;
            QString watchedFile;
            bool watchedOnDiskAtTerminal = false;
            const auto terminalProbe = QObject::connect(&manager, &VersionManager::versionDownloadFinished, &manager,
                [&](const QString &, bool, const QString &message) {
                    lastMessage = message;
                    watchedOnDiskAtTerminal = !watchedFile.isEmpty() && QFileInfo::exists(watchedFile);
                });
            QStringList finishedFiles;
            const auto fileProbe = QObject::connect(manager.downloads(), &DownloadManager::downloadFinished, &manager,
                [&](const QString &file, bool ok, const QString &) { if (ok) finishedFiles.append(QDir::cleanPath(file)); });

            // FA5：带一个附带文件的命名安装。
            {
                const QString name = QStringLiteral("fa-attached");
                const QString target = modsOf(name) + QStringLiteral("fabric-api-test.jar");
                id = activity.begin(Tasks::TaskKind::Install, QStringLiteral("FA5 附带文件"));
                terminals = 0; succeeded = false; finishedFiles.clear(); watchedFile = target;
                manager.installNamedVanilla(name, QStringLiteral("core-test"), {extraAt("/fa-extra", "fabric-api-test.jar")});
                expect(wait([&] { return terminals == 1; }) && succeeded, "FA5 带附带文件的命名安装成功");
                expect(read(target) == payload && requestPaths.count("/fa-extra") == 1,
                    "FA5 附带文件落到 versions/<id>/mods/<文件名>，sha1 校验通过，只请求一次");
                // 信号带的是**落盘那个文件的名字**（`DownloadManager::downloadFinished()` 的口径，
                // 见 VersionManager.hpp 那段），不是绝对路径 —— 所以比的是文件名，不是路径后缀。
                bool inBatch = false;
                for (const QString &file : finishedFiles) inBatch = inBatch || file == QStringLiteral("fabric-api-test.jar");
                expect(inBatch && watchedOnDiskAtTerminal,
                    "FA5 附带文件计入同一批次：整批结束信号发出时它已下好");
                expect(!InstanceFiles::isUnfinishedNamedInstall(name), "FA5 装完清掉未完成标记");
            }

            // FA6：附带文件 sha1 不符 / 404 ⇒ 整体失败、留未完成标记；再装一次只补这个文件。
            {
                const QString name = QStringLiteral("fa-failed");
                const QString target = modsOf(name) + QStringLiteral("fabric-api-test.jar");
                watchedFile.clear();
                id = activity.begin(Tasks::TaskKind::Install, QStringLiteral("FA6 sha1 不符"));
                terminals = 0; succeeded = true; lastMessage.clear();
                manager.installNamedVanilla(name, QStringLiteral("core-test"),
                    {extraAt("/fa-bad", "fabric-api-test.jar", QString(40, QLatin1Char('0')))});
                expect(wait([&] { return terminals == 1; }) && !succeeded && lastMessage.startsWith(failText),
                    "FA6 附带文件 sha1 不符：安装失败，文案是定稿那一句");
                expect(InstanceFiles::isUnfinishedNamedInstall(name) && !QFileInfo::exists(target),
                    "FA6 失败后实例留着未完成标记，坏文件没有落盘");
                id = activity.begin(Tasks::TaskKind::Install, QStringLiteral("FA6 404"));
                terminals = 0; succeeded = true; lastMessage.clear();
                manager.installNamedVanilla(name, QStringLiteral("core-test"), {extraAt("/gone-fa", "fabric-api-test.jar")});
                expect(wait([&] { return terminals == 1; }) && !succeeded && lastMessage.startsWith(failText) &&
                           InstanceFiles::isUnfinishedNamedInstall(name),
                    "FA6 附带文件 404：同样整体失败、留未完成标记");
                const auto clientRequests = requestPaths.count("/file");
                id = activity.begin(Tasks::TaskKind::Install, QStringLiteral("FA6 再装"));
                terminals = 0; succeeded = false;
                manager.installNamedVanilla(name, QStringLiteral("core-test"), {extraAt("/fa-retry", "fabric-api-test.jar")});
                expect(wait([&] { return terminals == 1; }) && succeeded && read(target) == payload &&
                           !InstanceFiles::isUnfinishedNamedInstall(name),
                    "FA6 再装一次：装完、清掉未完成标记");
                expect(requestPaths.count("/file") == clientRequests && requestPaths.count("/fa-retry") == 1,
                    "FA6 再装时只请求附带文件，原版文件不再请求");
            }

            // FA7：暂停后让位、再继续；FA8：暂停那一刻的续装意图往返。
            {
                const QString name = QStringLiteral("fa-yield");
                const QString done = modsOf(name) + QStringLiteral("fabric-api-test.jar");
                const QString held = modsOf(name) + QStringLiteral("companion.jar");
                watchedFile.clear();
                const QList<VersionManager::ResourceFile> extras{extraAt("/fa-done", "fabric-api-test.jar"),
                                                                 extraAt("/hold-fa", "companion.jar")};
                id = activity.begin(Tasks::TaskKind::Install, QStringLiteral("FA7 让位"));
                terminals = 0; succeeded = false;
                manager.installNamedVanilla(name, QStringLiteral("core-test"), extras);
                expect(wait([&] { return QFileInfo(done).size() == payload.size() && requestPaths.contains("/hold-fa") &&
                                         controller.owns(id) && manager.downloads()->canPauseBatch(); }) &&
                           controller.pause(id) && wait([&] { return manager.downloads()->pausedBatchQuiescent(); }) &&
                           manager.ownsPausedBatch() && controller.canPark(id),
                    "FA7 下到一半（一个附带文件已下好、另一个挂在半路），暂停");

                const QJsonObject intent = manager.downloadContinuation();
                const QJsonArray rows = intent.value("instanceFiles").toArray();
                QList<VersionManager::ResourceFile> readBack;
                const bool parsed = VersionManager::instanceFilesFromJson(rows, &readBack);
                bool same = parsed && readBack.size() == extras.size();
                for (int i = 0; same && i < extras.size(); ++i) {
                    same = readBack[i].url == extras[i].url && readBack[i].filename == extras[i].filename &&
                           readBack[i].sha1 == extras[i].sha1 && readBack[i].size == extras[i].size &&
                           readBack[i].title == extras[i].title && readBack[i].dir.isEmpty();
                }
                expect(intent.value("kind") == "named-vanilla" && rows.size() == 2 && same &&
                           !rows.first().toObject().contains("dir"),
                    "FA8 续装意图带着 instanceFiles，读回来与原参数一致（不记落盘目录，续装时按实例目录拼）");
                const auto tampered = [&](const char *key, const QJsonValue &value) {
                    QJsonArray copy = rows;
                    QJsonObject row = copy.first().toObject(); row.insert(QLatin1String(key), value); copy[0] = row;
                    QList<VersionManager::ResourceFile> untouched{extras.first()};
                    return !VersionManager::instanceFilesFromJson(copy, &untouched) && untouched.size() == 1;
                };
                expect(tampered("filename", "../evil.jar") && tampered("filename", "sub/evil.jar") &&
                           tampered("filename", "sub\\evil.jar") && tampered("sha1", "not-a-sha1") &&
                           tampered("size", "0") && tampered("size", "abc") && tampered("url", "ftp://127.0.0.1/x.jar") &&
                           tampered("title", QString(80, QLatin1Char('x'))),
                    "FA8 意图被改坏（文件名带路径、sha1 / 大小 / 地址 / 名称不合格）：整单拒绝续装");

                activity.tasks()->holdTerminal(id, true);
                expect(controller.park(id) && manager.suspendPausedBatch(QStringLiteral("已暂停，并让出下载队列。")) &&
                           !manager.isDownloading() && !manager.isNamedInstanceInstalling() && !manager.downloads()->isBusy() &&
                           activity.tasks()->snapshot(id).state == Tasks::TaskState::Paused,
                    "FA7 让位：下载器空出来、命名安装状态机收起，那一行仍是「已暂停」");
                activity.tasks()->holdTerminal(id, false);
                holdSecond = false;
                const auto doneRequests = requestPaths.count("/fa-done"), heldRequests = requestPaths.count("/hold-fa");
                terminals = 0; succeeded = false;
                // 重新排队那一趟用的就是点击时定死的那份参数（这里拿读回来的那份，顺带验续装落点一致）。
                manager.installNamedVanilla(name, QStringLiteral("core-test"), readBack);
                expect(wait([&] { return terminals == 1; }) && succeeded && read(done) == payload && read(held) == payload,
                    "FA7 继续：跑完，两个附带文件都在 versions/<id>/mods/");
                expect(requestPaths.count("/fa-done") == doneRequests && requestPaths.count("/hold-fa") == heldRequests + 1,
                    "FA7 继续时已下好的附带文件不再请求，没下好的照常补齐");
            }
            QObject::disconnect(terminalProbe);
            QObject::disconnect(fileProbe);
            holdSecond = holdBefore;
        }
        AppPaths::setMinecraftDir(previousRoot);
    }
    {
        const auto root = fixture.filePath("overwrite"); QDir().mkpath(root);
        ActivityCenterController activity; activity.tasks()->setHistoryPath(root + "/tasks.json");
        DirectDownloadController tool(&activity, nullptr);
        const auto target = root + "/original.bin";
        expect(write(target, "old-original"), "direct replacement original created");
        QString problem;
        expect(tool.start({QUrl(url), target}, true, &problem) && tool.pause(tool.taskId()), "confirmed replacement supports pause");
        const auto id = tool.taskId();
        expect(write(target, "user-edited") && !tool.resume(id) && read(target) == "user-edited", "replacement resume never renews consent for externally changed original");
        expect(write(target, "old-original") && tool.resume(id), "replacement resumes after exact original is restored");
        expect(wait([&] { return activity.tasks()->snapshot(id).state == Tasks::TaskState::Succeeded; }) && read(target) == payload,
            "resumed replacement publishes verified full body");
        tool.shutdown();
    }
    {
        // 失败收尾之后，**同一次会话**里的「继续未完成操作」要读得回恢复记录。
        // NOTE: 记录连同它的 QLockFile 原本一直挂在下载器手里，`DownloadCheckpoint::load()`
        // 因此拿不到锁 —— `resume()` 一声不响返回 false，界面上那颗按钮就成了"按了没反应"。
        const auto root = fixture.filePath("failed-then-continue"); QDir().mkpath(root);
        ActivityCenterController activity; activity.tasks()->setHistoryPath(root + "/tasks.json");
        const auto id = activity.begin(Tasks::TaskKind::Install, QStringLiteral("失败后继续"));
        DownloadManager downloads; downloads.setSegmentedDownloadEnabled(false);
        // 真实链路里执行器的终态（`versionDownloadFinished`）排在 `onAllDownloadsFinished` 的
        // 同一摞信号里，**先于**批次的收尾入账（任务先成终态、批次再记恢复入口）。
        // 这里用同一顺序搭出那个现场。
        QObject::connect(&downloads, &DownloadManager::allDownloadsFinished, &downloads,
            [&](bool ok) { if (!ok) activity.finish(id, false, QStringLiteral("模拟下载失败"), false); });
        DownloadBatchController batches(&activity, &downloads, [&] { return id; });
        int continued = 0;
        batches.setContinuation([&] { return QJsonObject{{"kind", "failed-then-continue"}}; },
            [&](Tasks::TaskId task, const QJsonObject &) {
                ++continued; activity.finish(task, true, {}, false); return true;
            });
        const auto target = root + "/file.bin";
        serveMissing = false;
        downloads.beginBatch();
        downloads.downloadFile(QString(url).replace("/file?", "/missing?"), target, {}, -1);
        downloads.endBatch();
        expect(wait([&] { return !downloads.isBusy(); })
                   && activity.tasks()->snapshot(id).state == Tasks::TaskState::Failed,
               "a failed download batch records the failure");
        expect(batches.owns(id) && activity.tasks()->snapshot(id).capabilities.canRecover,
               "the failed batch keeps its recovery entry and offers continue");
        serveMissing = true;
        QString continueProblem;
        const bool resumed = batches.resume(id, &continueProblem);
        if (!resumed) printf("batch: same-session resume refused: %s\n", qPrintable(continueProblem));
        expect(resumed, "the same session can reload the receipt a failed batch left behind");
        expect(wait([&] { return !batches.isRestoring(); }) && continued == 0 && read(target) == payload,
               "continuing a failed batch refills only the recorded files");
        expect(activity.tasks()->snapshot(id).state == Tasks::TaskState::Paused
                   && activity.tasks()->snapshot(id).capabilities.canRecover,
               "the refilled operation waits for an explicit second click before continuing");
        continueProblem.clear();
        const bool continuedAgain = batches.resume(id, &continueProblem);
        if (!continuedAgain) printf("batch: second continue refused: %s\n", qPrintable(continueProblem));
        expect(continuedAgain && wait([&] { return continued == 1; }),
               "the second click continues the original operation exactly once");
        expect(activity.tasks()->snapshot(id).state == Tasks::TaskState::Succeeded && !batches.owns(id),
               "the continued operation finishes and retires its receipt");
    }
    return failures;
}
