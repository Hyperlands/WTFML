// T45. 共享下载器排队与「暂停后让位」（#355）的真窗口验证。
//
// 整段只用本机夹具：版本清单、版本 json、库与客户端 jar、资源文件、整合包里的模组都由
// `QueueFixtureServer` 回；`/hold/...` 那几个路径在 `stall` 为真时只回头部和一个字节、
// 连接挂着不放，批次就停在半路上，可以从任务中心那条路暂停。
//
// 让位的几条（资源批次、命名安装、本地导入整合包、一键安装整合包、启动前补全；加载器的文件
// 阶段与让位后重启恢复在 DownloadBatchChecks 里）都断言同一组事：让位时一个框都不弹、不记成
// 「已由用户取消」、那一行保持「已暂停」、排在后面的任务跑完、下载器随后不忙；继续后重新排队
// 跑完、不再问一次，已经下好的文件不再请求。
#include "Support.hpp"
#include "controllers/AgentLauncherHostImpl.hpp"
#include "controllers/DownloadBatchController.hpp"
#include "controllers/DownloadQueueController.hpp"
#include "controllers/ImportController.hpp"
#include "controllers/InstallPageController.hpp"
#include "controllers/ResourcePageController.hpp"
#include "OverlayHost.hpp"
#include "controllers/ResourceInstallController.hpp"
#include "auth/AccountStore.hpp"
#include "ListRowDelegate.hpp"

#include <QCryptographicHash>

namespace {

QString sha1Of(const QByteArray &bytes) {
    return QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha1).toHex());
}

QByteArray readAllOf(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

/// 那几个控制器没有 Q_OBJECT（findChild 的静态断言过不去），按现有写法走 dynamic_cast 找。
template <typename T> T *childOf(QObject &root) {
    for (QObject *child : root.findChildren<QObject *>())
        if (auto *typed = dynamic_cast<T *>(child)) return typed;
    return nullptr;
}

/// 本机夹具。按路径数请求次数（「继续时已下好的文件跳过」就看它）。
class QueueFixtureServer {
public:
    bool start() {
        QObject::connect(&m_server, &QTcpServer::newConnection, &m_server, [this] { acceptPending(); });
        return m_server.listen(QHostAddress::LocalHost, 0);
    }
    QString url(const QString &path) const {
        return QStringLiteral("http://127.0.0.1:%1%2").arg(m_server.serverPort()).arg(path);
    }
    void setBody(const QString &path, const QByteArray &body) { m_bodies.insert(path, body); }
    int hits(const QString &path) const { return m_hits.value(path); }
    void setStall(bool stall) { m_stall = stall; }
    void delayReply(const QString &path) { m_delayedPath = path; }

private:
    void acceptPending() {
        while (QTcpSocket *socket = m_server.nextPendingConnection()) {
            QObject::connect(socket, &QTcpSocket::readyRead, socket, [this, socket] { respond(socket); });
            QObject::connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
        }
    }
    void respond(QTcpSocket *socket) {
        const QByteArray input = socket->property("input").toByteArray() + socket->readAll();
        socket->setProperty("input", input);
        if (!input.contains("\r\n\r\n") || socket->property("sent").toBool()) return;
        socket->setProperty("sent", true);
        const QString path =
            QString::fromLatin1(input.split(' ').value(1)).section(QLatin1Char('?'), 0, 0);
        m_hits[path] += 1;
        const QByteArray body = m_bodies.value(path);
        const QByteArray head = QByteArrayLiteral("HTTP/1.1 200 OK\r\nContent-Length: ") +
                                QByteArray::number(body.size());
        if (m_stall && path.startsWith(QStringLiteral("/hold/"))) {
            socket->write(head + QByteArrayLiteral("\r\n\r\n") + body.left(1));
            return;
        }
        const auto reply = [socket, head, body] {
            socket->write(head + QByteArrayLiteral("\r\nConnection: close\r\n\r\n") + body);
            socket->disconnectFromHost();
        };
        if (path == m_delayedPath) QTimer::singleShot(700, socket, reply);
        else reply();
    }

    QTcpServer m_server;
    QHash<QString, QByteArray> m_bodies;
    QHash<QString, int> m_hits;
    QString m_delayedPath;
    bool m_stall = true;
};

/// 一直开着的答题器：确认类（命名、开始导入）点第一颗，其余（完成 / 失败的报信）不选直接
/// 收掉。每一条都记下来：「让位时有没有冒出框」就数它。
class QueuePromptWatcher {
public:
    QueuePromptWatcher(QObject *context, QStringList accept) : m_accept(std::move(accept)) {
        QObject::connect(&m_timer, &QTimer::timeout, context, [this] {
            InlineMessageBox *box = currentPrompt();
            if (box == nullptr) return;
            recordPrompt(box);
            const QString title = g_modalTitle;
            m_shown.append(title);
            clickPromptButton(m_accept.contains(title) ? 0 : 99);
        });
        m_timer.start(20);
    }
    qsizetype count() const { return m_shown.size(); }
    QStringList since(qsizetype from) const { return m_shown.mid(from); }

private:
    QStringList m_accept;
    QStringList m_shown;
    QTimer m_timer;
};

}  // namespace

void runDownloadQueueTests() {
    const QString originalDir = AppPaths::minecraftDir();
    QTemporaryDir sandboxRoot;
    check(sandboxRoot.isValid(), "T45.0 临时数据根目录建出来了");
    if (!sandboxRoot.isValid()) return;
    const QString root = sandboxRoot.path();

    QSettings sandbox;
    const QVariant foldersBefore = sandbox.value(QStringLiteral("Launcher/Folders"));
    const QVariant currentBefore = sandbox.value(QStringLiteral("Launcher/CurrentFolder"));
    const QVariant sourceBefore = sandbox.value(QStringLiteral("Download/Source"));
    sandbox.setValue(QStringLiteral("Launcher/Folders"), QStringList({root}));
    sandbox.setValue(QStringLiteral("Launcher/CurrentFolder"), root);
    sandbox.setValue(QStringLiteral("Download/Source"),
                     LauncherSettings::downloadSourceKey(DownloadSource::Official));
    sandbox.sync();
    AppPaths::setMinecraftDir(root);
    QDir().mkpath(AppPaths::versionsDir());

    {
        MainWindow window;
        window.show();
        QApplication::processEvents();
        auto *activity = window.findChild<ActivityCenterController *>();
        auto *queue = childOf<DownloadQueueController>(window);
        auto *batches = childOf<DownloadBatchController>(window);
        auto *versions = window.findChild<VersionManager *>();
        auto *installPage = childOf<InstallPageController>(window);
        auto *installer = childOf<ResourceInstallController>(window);
        QListWidget *folders = window.ui()->getFolderList();
        const bool wired = activity != nullptr && queue != nullptr && batches != nullptr && versions != nullptr &&
                           installPage != nullptr && installer != nullptr && folders != nullptr;
        check(wired, "T45.0 任务中心、下载队列、恢复控制器、数据层、安装页、资源安装、游戏文件夹列表都找得到");
        QueueFixtureServer server;
        const bool serving = wired && server.start();
        check(serving, "T45.0 本机夹具起来了");
        if (serving) {
            Tasks::TaskManager *tasks = activity->tasks();
            DownloadManager *downloads = versions->downloads();
            downloads->setSegmentedDownloadEnabled(false);
            versions->setUseMirror(false);
            const QString lane = DownloadQueueController::lane();
            // 「已开始 / 已排队」那条轻提示此刻写着的句子（没亮着 = 空串）。
            const auto noticeText = [&window] {
                const auto *toast = window.findChild<QWidget *>(QStringLiteral("startNoticeToast"));
                return toast != nullptr && !toast->isHidden() ? toast->accessibleName() : QString();
            };
            const auto installPageIndex = [&window] { return window.ui()->getGameStack()->currentIndex(); };
            QueuePromptWatcher answerer(&window, {QStringLiteral("导入整合包"), QStringLiteral("开始导入")});
            const auto stateOf = [tasks](Tasks::TaskId id) { return tasks->snapshot(id).state; };
            const auto rowOf = [&window](Tasks::TaskId id) {
                for (const TaskCenter::Item &item : window.taskCenterItemsForTest()) {
                    if (item.key == QString::number(id)) return item;
                }
                return TaskCenter::Item{};
            };
            const auto taskWhere = [tasks](const std::function<bool(const Tasks::TaskSnapshot &)> &match) {
                for (const Tasks::TaskSnapshot &task : tasks->active()) {
                    if (match(task)) return task.id;
                }
                return Tasks::invalidTaskId();
            };
            const auto taskTargeting = [&taskWhere](const QString &target) {
                return taskWhere([&target](const Tasks::TaskSnapshot &task) { return task.targetId == target; });
            };
            const auto taskTitled = [&taskWhere](const QString &title) {
                return taskWhere([&title](const Tasks::TaskSnapshot &task) { return task.title == title; });
            };

            // ---- 夹具内容：两个本机版本，一份资源，一份整合包要的模组 ----
            const QByteArray bodyA(64 * 1024, 'a'), bodyB(64 * 1024, 'b'), bodyC(64 * 1024, 'c'),
                bodyD(64 * 1024, 'd'), bodyE(16 * 1024, 'e'), libBody(48 * 1024, 'l'),
                namedClient(96 * 1024, 'n'), packClient(32 * 1024, 'p'), modA(40 * 1024, 'x'),
                modB(80 * 1024, 'y');
            server.setBody(QStringLiteral("/file/res-a"), bodyA);
            server.setBody(QStringLiteral("/hold/res-b"), bodyB);
            server.setBody(QStringLiteral("/file/res-c"), bodyC);
            server.setBody(QStringLiteral("/file/res-d"), bodyD);
            server.setBody(QStringLiteral("/file/res-e"), bodyE);
            server.setBody(QStringLiteral("/file/lib-named"), libBody);
            server.setBody(QStringLiteral("/hold/client-named"), namedClient);
            server.setBody(QStringLiteral("/file/client-pack"), packClient);
            server.setBody(QStringLiteral("/file/mod-a"), modA);
            server.setBody(QStringLiteral("/hold/mod-b"), modB);
            const auto artifact = [&server](const QString &path, const QByteArray &body) {
                return QJsonObject{{QStringLiteral("url"), server.url(path)},
                                   {QStringLiteral("sha1"), sha1Of(body)},
                                   {QStringLiteral("size"), qint64(body.size())}};
            };
            const auto versionJson = [&artifact](const QString &id, const QJsonArray &libraries,
                                                 const QString &clientPath, const QByteArray &client) {
                return QJsonDocument(QJsonObject{
                                         {QStringLiteral("id"), id},
                                         {QStringLiteral("type"), QStringLiteral("release")},
                                         {QStringLiteral("mainClass"), QStringLiteral("test.Main")},
                                         {QStringLiteral("libraries"), libraries},
                                         {QStringLiteral("downloads"),
                                          QJsonObject{{QStringLiteral("client"), artifact(clientPath, client)}}}})
                    .toJson();
            };
            QJsonObject libraryArtifact = artifact(QStringLiteral("/file/lib-named"), libBody);
            libraryArtifact.insert(QStringLiteral("path"), QStringLiteral("q/lib/1/lib-1.jar"));
            const QJsonArray namedLibraries{QJsonObject{
                {QStringLiteral("name"), QStringLiteral("q:lib:1")},
                {QStringLiteral("downloads"), QJsonObject{{QStringLiteral("artifact"), libraryArtifact}}}}};
            const QString namedVersion = QStringLiteral("9.0.355-named");
            const QString packVersion = QStringLiteral("9.0.355-pack");
            server.setBody(QStringLiteral("/meta/named"),
                           versionJson(namedVersion, namedLibraries, QStringLiteral("/hold/client-named"), namedClient));
            server.setBody(QStringLiteral("/meta/pack"),
                           versionJson(packVersion, QJsonArray{}, QStringLiteral("/file/client-pack"), packClient));
            const auto manifestEntry = [&server](const QString &id, const QString &metaPath) {
                return QJsonObject{{QStringLiteral("id"), id},
                                   {QStringLiteral("type"), QStringLiteral("release")},
                                   {QStringLiteral("url"), server.url(metaPath)}};
            };
            server.setBody(QStringLiteral("/manifest"),
                           QJsonDocument(QJsonObject{{QStringLiteral("versions"),
                                                      QJsonArray{manifestEntry(namedVersion, QStringLiteral("/meta/named")),
                                                                 manifestEntry(packVersion, QStringLiteral("/meta/pack"))}}})
                               .toJson());
            // 窗口启动时自己拉一趟清单（主用例里打在假外网上）：等它先落地，免得晚到的那份
            // 盖掉下面换上的本机清单。拉不到也只是多等这几秒。
            pumpUntil([downloads] { return !downloads->getAvailableVersions().isEmpty(); }, 3000);
            bool manifestReady = false;
            const auto manifestConnection = QObject::connect(
                versions, &VersionManager::versionsFetched, &window, [&manifestReady, &namedVersion](const QStringList &ids) {
                    if (ids.contains(namedVersion)) manifestReady = true;
                });
            versions->setVersionManifestUrlOverride(server.url(QStringLiteral("/manifest")));
            versions->fetchAvailableVersions();
            check(pumpUntil([&] { return manifestReady; }, 5000), "T45.0 本机版本清单已载入");
            QObject::disconnect(manifestConnection);

            // ---- T45.1 共享下载器忙时入队：不弹框、行停在「排队中」，空出来自动开始 ----
            {
                const qsizetype shownBefore = answerer.count();
                window.seedDownloadInFlightForTest(true);
                int startedRuns = 0;
                DownloadQueueController::Job job;
                job.title = QStringLiteral("排队验证 A");
                job.reservedName = QStringLiteral("q-reserved");
                job.start = [&startedRuns, activity](Tasks::TaskId id) {
                    ++startedRuns;
                    activity->finish(id, true, QString(), false);
                };
                QString problem;
                const Tasks::TaskId first = queue->enqueue(std::move(job), &problem);
                QApplication::processEvents();
                check(first != Tasks::invalidTaskId() && stateOf(first) == Tasks::TaskState::Queued &&
                          startedRuns == 0 && answerer.count() == shownBefore,
                      "★ T45.1 共享下载器忙时入队：没有弹框，行停在「排队中」", problem);
                check(!queue->reservationProblem(QStringLiteral("q-reserved")).isEmpty(),
                      "T45.1 排队中的任务将新建的实例名算作占用");
                DownloadQueueController::Job duplicate;
                duplicate.title = QStringLiteral("排队验证 A2");
                duplicate.reservedName = QStringLiteral("q-reserved");
                duplicate.start = [](Tasks::TaskId) {};
                QString duplicateProblem;
                check(queue->enqueue(std::move(duplicate), &duplicateProblem) == Tasks::invalidTaskId() &&
                          !duplicateProblem.isEmpty(),
                      "★ T45.1 同名再入队当场被拒（两个同名的安装或整合包不会都排进去）", duplicateProblem);
                check(!folders->isEnabled() &&
                          folders->toolTip() == QStringLiteral("下载队列中还有任务，完成或取消后才能更换游戏目录。"),
                      "★ T45.1 队列里还有任务时不能换游戏文件夹，悬停说明原因", folders->toolTip());
                const TaskCenter::Item row = rowOf(first);
                check(row.queueGroup == lane && row.state == TaskCenter::State::Queued,
                      "T45.1 任务中心那一行属于共享下载器队列（可拖动调序）", row.queueGroup);
                window.seedDownloadInFlightForTest(false);
                activity->startReady();
                check(pumpUntil([&] { return startedRuns == 1; }, 3000) &&
                          stateOf(first) == Tasks::TaskState::Succeeded,
                      "★ T45.1 下载器空出来后自动开始");
                check(queue->reservationProblem(QStringLiteral("q-reserved")).isEmpty(),
                      "T45.1 收尾即放出实例名，可以再用同名入队");
                check(folders->isEnabled() && folders->toolTip().isEmpty(), "T45.1 队列清空后又能换游戏文件夹",
                      folders->toolTip());
            }

            // ---- T45.2 调序、取消排队中的任务、关闭启动器 ----
            {
                window.seedDownloadInFlightForTest(true);
                int droppedRuns = 0;
                const auto enqueueTitled = [&](const QString &title) {
                    DownloadQueueController::Job job;
                    job.title = title;
                    job.start = [activity](Tasks::TaskId id) { activity->finish(id, true, QString(), false); };
                    job.dropped = [&droppedRuns] { ++droppedRuns; };
                    QString problem;
                    return queue->enqueue(std::move(job), &problem);
                };
                const Tasks::TaskId a = enqueueTitled(QStringLiteral("排队验证 B1"));
                const Tasks::TaskId b = enqueueTitled(QStringLiteral("排队验证 B2"));
                const Tasks::TaskId c = enqueueTitled(QStringLiteral("排队验证 B3"));
                check(activity->moveQueued(c, -1) && rowOf(c).queueOrder < rowOf(b).queueOrder,
                      "T45.2 共享下载器队列里的等待行可以调序");
                check(queue->cancelQueued(a) && stateOf(a) == Tasks::TaskState::Cancelled && droppedRuns == 1,
                      "★ T45.2 取消排队中的任务：记为已取消，点击时备好的临时文件随之清掉");
                check(queue->queuedCount() == 2, "T45.2 关闭确认里报的是还没开始的那几项",
                      QString::number(queue->queuedCount()));
                check(queue->cancelQueuedOnClose() == 2 && stateOf(b) == Tasks::TaskState::Cancelled &&
                          stateOf(c) == Tasks::TaskState::Cancelled &&
                          tasks->snapshot(b).detail == QStringLiteral("启动器关闭时尚未开始，已取消。") &&
                          droppedRuns == 3,
                      "★ T45.2 关闭启动器：尚未开始的排队任务一律记为已取消", tasks->snapshot(b).detail);
                window.seedDownloadInFlightForTest(false);
            }

            // ---- T45.3 安装页：忙时点安装是入队；开始时名称已被占用 ⇒ 静默记失败，整个过程不弹框 ----
            {
                const QString name = QStringLiteral("q-collide");
                window.seedDownloadInFlightForTest(true);
                installPage->openPage(namedVersion);
                window.ui()->getInstallNameEdit()->setText(name);
                g_modalTitle.clear();
                const qsizetype shownBefore = answerer.count();
                installPage->installClicked();
                QApplication::processEvents();
                const Tasks::TaskId id = taskTargeting(name);
                check(id != Tasks::invalidTaskId() && stateOf(id) == Tasks::TaskState::Queued &&
                          answerer.count() == shownBefore,
                      "★ T45.3 下载忙时点安装：排进任务队列，没有弹框");
                check(installPageIndex() == MainWindowUI::downloadGameTreeIndex() &&
                          noticeText() == QStringLiteral("「q-collide」已加入队列，轮到后开始安装。"),
                      "★ T45.3 排队时收起安装页并给出排队提示（#168）", noticeText());
                if (auto *toast = window.findChild<QWidget *>(QStringLiteral("startNoticeToast"))) {
                    const QSize before = window.size();
                    window.resize(before.width() + 120, before.height());
                    const QWidget *content = window.ui()->getTabWidget();
                    check(pumpUntil([toast, content] {
                              const QRect area = content->geometry();
                              return qAbs(toast->geometry().center().x() - area.center().x()) <= 1 &&
                                     toast->y() + toast->height() ==
                                         area.y() + area.height() - MainWindowUI::pageMargin();
                          }, 2000),
                          "★ T45.3 提示亮着时改窗口尺寸，仍在内容区底部居中（#168）",
                          QStringLiteral("%1,%2").arg(toast->x()).arg(toast->y()));
                    window.resize(before);
                    QApplication::processEvents();
                }
                writeFileAt(AppPaths::versionJsonPath(name), QByteArrayLiteral("{\"id\":\"q-collide\"}"));
                window.seedDownloadInFlightForTest(false);
                activity->startReady();
                check(id != Tasks::invalidTaskId() &&
                          pumpUntil([&] { return stateOf(id) == Tasks::TaskState::Failed; }, 3000) &&
                          tasks->snapshot(id).errorSummary.contains(QStringLiteral("排队期间已出现同名实例")),
                      "★ T45.3 开始时名称已被占用：记为失败并写明原因", tasks->snapshot(id).errorSummary);
                check(g_modalTitle.isEmpty() && answerer.count() == shownBefore,
                      "★ T45.3 从入队到失败一个框都没有弹", g_modalTitle);
                QDir(AppPaths::versionDir(name)).removeRecursively();
            }

            // ---- T45.10 安装页：同名提示里取消 ⇒ 不收页、不提示（#168） ----
            {
                const QString name = QStringLiteral("q-exists");
                writeFileAt(AppPaths::versionJsonPath(name), QByteArrayLiteral("{\"id\":\"q-exists\"}"));
                if (auto *toast = window.findChild<QWidget *>(QStringLiteral("startNoticeToast"))) toast->hide();
                installPage->openPage(namedVersion);
                window.ui()->getInstallNameEdit()->setText(name);
                const qsizetype shownBefore = answerer.count();
                installPage->installClicked();
                QApplication::processEvents();
                check(answerer.since(shownBefore) == QStringList{QStringLiteral("实例已存在")} &&
                          taskTargeting(name) == Tasks::invalidTaskId() &&
                          installPageIndex() == MainWindowUI::downloadGameInstallIndex() && noticeText().isEmpty(),
                      "★ T45.10 同名提示里取消：留在安装页，不入队也不提示",
                      answerer.since(shownBefore).join(QStringLiteral(" / ")) + noticeText());
                QDir(AppPaths::versionDir(name)).removeRecursively();
            }

            // ---- T45.9 服务端安装：忙时入队，不再提示「请等待当前安装完成」 ----
            //
            // 走行尾「修复」那一格（未安装的服务端点它就是安装）。只验排队这一段：排进去后在
            // 开始前取消，安装一步都不跑、不联网。
            {
                const QString serverId = QStringLiteral("q-server");
                ServerModel::Info info;
                info.name = serverId;
                info.flavor = ServerInstall::Flavor::Vanilla;
                info.flavorKnown = true;
                info.gameVersion = namedVersion;
                QString createProblem;
                check(ServerRegistry::createServer(serverId, info, &createProblem),
                      "T45.9 前提：盘上摆一个未安装的服务端", createProblem);
                auto *serverChip = byObjectName<QPushButton>(
                    &window, MainWindowUI::instanceModeButtonName(MainWindowUI::InstanceMode::Server));
                auto *clientChip = byObjectName<QPushButton>(
                    &window, MainWindowUI::instanceModeButtonName(MainWindowUI::InstanceMode::Client));
                auto *serverTree = byObjectName<QTreeWidget>(&window, MainWindowUI::serverListName());
                if (serverChip != nullptr) serverChip->click();
                QApplication::processEvents();
                // 每次 emit 前现取：安装会重建服务端列表，旧 index 指着已删除的行。
                const auto serverIndex = [serverTree, &serverId] {
                    for (int i = 0; serverTree != nullptr && i < serverTree->topLevelItemCount(); ++i) {
                        if (serverTree->topLevelItem(i)->data(0, Qt::UserRole).toString() == serverId) {
                            return serverTree->model()->index(i, 0);
                        }
                    }
                    return QModelIndex();
                };
                const QModelIndex rowIndex = serverIndex();
                auto *rowDelegate =
                    serverTree != nullptr ? qobject_cast<ListRowDelegate *>(serverTree->itemDelegate()) : nullptr;
                check(rowIndex.isValid() && rowDelegate != nullptr, "T45.9 前提：服务端列表里有这一行");
                if (rowIndex.isValid() && rowDelegate != nullptr) {
                    window.seedDownloadInFlightForTest(true);
                    g_modalTitle.clear();
                    const qsizetype shownBefore = answerer.count();
                    emit rowDelegate->actionTriggered(rowIndex, ListRowDelegate::Action::Launch);
                    QApplication::processEvents();
                    const Tasks::TaskId id = taskTitled(QStringLiteral("安装服务端 %1").arg(serverId));
                    check(id != Tasks::invalidTaskId() && stateOf(id) == Tasks::TaskState::Queued &&
                              g_modalTitle.isEmpty() && answerer.count() == shownBefore,
                          "★ T45.9 下载忙时安装服务端：排进任务队列，没有「请等待当前安装完成」",
                          g_modalTitle + QStringLiteral(" / ") + answerer.since(shownBefore).join(QStringLiteral(" / ")));
                    check(noticeText() == QStringLiteral("服务端「q-server」已加入队列，轮到后开始安装。"),
                          "★ T45.9 服务端安装给出排队提示（#168）", noticeText());
                    check(id != Tasks::invalidTaskId() && rowOf(id).queueGroup == lane,
                          "T45.9 这一行属于共享下载器队列");
                    check(id != Tasks::invalidTaskId() && queue->cancelQueued(id) &&
                              stateOf(id) == Tasks::TaskState::Cancelled,
                          "T45.9 排队中的服务端安装可以取消（取消后没有开始）");
                    window.seedDownloadInFlightForTest(false);

                    // 空闲时：提示在点击当下就写好；任务下一拍才派发，这里先取消，不联网。
                    const QModelIndex rebuiltIndex = serverIndex();
                    check(rebuiltIndex.isValid(), "T45.9 前提：列表重建后仍有这一行");
                    emit rowDelegate->actionTriggered(rebuiltIndex, ListRowDelegate::Action::Launch);
                    check(noticeText() == QStringLiteral("已开始安装服务端「q-server」，可在任务中心查看进度。"),
                          "★ T45.9 服务端安装当场开始时给出提示（#168）", noticeText());
                    const Tasks::TaskId started = taskTitled(QStringLiteral("安装服务端 %1").arg(serverId));
                    check(started != Tasks::invalidTaskId() && queue->cancelQueued(started),
                          "T45.9 派发之前取消掉这一趟");
                    QApplication::processEvents();
                }
                if (clientChip != nullptr) clientChip->click();
                QApplication::processEvents();
            }

            // ---- 让位那三条共用的几步 ----
            const auto resourceFile = [&server](const QString &path, const QString &fileName, const QByteArray &body) {
                VersionManager::ResourceFile entry;
                entry.url = server.url(path);
                entry.filename = fileName;
                entry.sha1 = sha1Of(body);
                entry.size = body.size();
                return entry;
            };
            const QString resourceDir = QDir(root).filePath(QStringLiteral("q-resources"));
            QDir().mkpath(resourceDir);
            const auto fileReady = [](const QString &path, const QByteArray &body) {
                return QFileInfo(path).size() == body.size();
            };
            // 等 @p halfway 成立（下好一部分、另一部分挂在半路上）后从任务中心那条路暂停。
            const auto pauseHalfway = [&](const std::function<Tasks::TaskId()> &find,
                                          const std::function<bool()> &halfway, Tasks::TaskId *out) {
                const bool reached = pumpUntil([&] {
                    *out = find();
                    return *out != Tasks::invalidTaskId() && halfway() && downloads->canPauseBatch();
                }, 20000);
                return reached && batches->owns(*out) && batches->pause(*out) &&
                       pumpUntil([&] { return stateOf(*out) == Tasks::TaskState::Paused; }, 5000);
            };
            // 暂停那一件之后排进一批资源：断言让位、不弹框、后面那批跑完、下载器随后不忙。
            const auto yieldTo = [&](Tasks::TaskId paused, const QString &label, const QString &path,
                                     const QByteArray &body, const QString &tag) {
                const qsizetype shownAtPause = answerer.count();
                const int cancelLogsBefore = countOccurrences(messagesSnapshot(), QStringLiteral("已由用户取消"));
                const QString target = QDir(resourceDir).filePath(label + QStringLiteral(".bin"));
                const bool queued = installer->enqueueFilesForTest(
                    resourceDir, label, {resourceFile(path, label + QStringLiteral(".bin"), body)});
                check(noticeText() == QStringLiteral("%1 已加入队列，轮到后开始下载。").arg(label),
                      QStringLiteral("★ %1 资源下载排在后面时给出排队提示（#168）").arg(tag), noticeText());
                check(queued && pumpUntil([&] { return queue->isParked(paused); }, 5000),
                      QStringLiteral("★ %1 暂停后有人排队：让出下载队列").arg(tag));
                // 本机夹具很快，等到「已让位」时后面那批可能已经下完、报了它自己的「下载完成」
                // （让位的那一件没下完，报不出这一句）：只放过这一条，别的任何框都算让位弹的。
                QStringList atYield = answerer.since(shownAtPause);
                atYield.removeOne(QStringLiteral("下载完成"));
                check(atYield.isEmpty(), QStringLiteral("★ %1 让位时一个框都没有弹").arg(tag),
                      atYield.join(QStringLiteral(" / ")));
                check(stateOf(paused) == Tasks::TaskState::Paused,
                      QStringLiteral("★ %1 让位后那一行仍是「已暂停」").arg(tag), tasks->snapshot(paused).detail);
                check(pumpUntil([&] { return fileReady(target, body); }, 10000) &&
                          pumpUntil([&] { return taskTitled(label) == Tasks::invalidTaskId(); }, 5000),
                      QStringLiteral("★ %1 排在后面的那批接着跑完").arg(tag));
                check(stateOf(paused) == Tasks::TaskState::Paused && !downloads->isBusy() && !versions->isDownloading(),
                      QStringLiteral("★ %1 之后它仍暂停、下载器不忙（不会自己续上）").arg(tag));
                check(countOccurrences(messagesSnapshot(), QStringLiteral("已由用户取消")) == cancelLogsBefore,
                      QStringLiteral("★ %1 让位不记成用户取消（日志里没有「已由用户取消」）").arg(tag));
            };
            // 继续后只该有收尾的报信：确认、命名、续装这类问题在入队前已经问过。
            const QStringList questions{QStringLiteral("导入整合包"), QStringLiteral("开始导入"),
                                        QStringLiteral("安装整合包"), QStringLiteral("更换名称"),
                                        QStringLiteral("继续未完成的安装")};
            const auto resumeAndFinish = [&](Tasks::TaskId id, const QString &tag) {
                server.setStall(false);
                const qsizetype shownAtResume = answerer.count();
                const bool requeued = queue->resumeParked(id);
                const bool done =
                    requeued && pumpUntil([&] { return stateOf(id) == Tasks::TaskState::Succeeded; }, 20000);
                check(done, QStringLiteral("★ %1 继续：重新排队并跑完").arg(tag),
                      tasks->snapshot(id).errorSummary + QStringLiteral(" / ") + tasks->snapshot(id).detail);
                QApplication::processEvents();
                bool asked = false;
                for (const QString &title : answerer.since(shownAtResume)) asked = asked || questions.contains(title);
                check(!asked, QStringLiteral("★ %1 继续后没有再问一次").arg(tag),
                      answerer.since(shownAtResume).join(QStringLiteral(" / ")));
                server.setStall(true);
                return done;
            };

            // ---- T45.4 资源批次让位 ----
            {
                const QString label = QStringLiteral("q-res-first");
                const QString aPath = QDir(resourceDir).filePath(QStringLiteral("a.bin"));
                check(installer->enqueueFilesForTest(
                          resourceDir, label,
                          {resourceFile(QStringLiteral("/file/res-a"), QStringLiteral("a.bin"), bodyA),
                           resourceFile(QStringLiteral("/hold/res-b"), QStringLiteral("b.bin"), bodyB)}),
                      "T45.4 第一批资源入队");
                check(noticeText() == QStringLiteral("已开始下载 q-res-first，可在任务中心查看进度。"),
                      "★ T45.4 资源下载当场开始时给出提示（#168）", noticeText());
                Tasks::TaskId id = Tasks::invalidTaskId();
                const bool paused = pauseHalfway([&] { return taskTitled(label); },
                                                 [&] { return fileReady(aPath, bodyA) &&
                                                              server.hits(QStringLiteral("/hold/res-b")) >= 1; },
                                                 &id);
                check(paused, "T45.4 第一批下到一半（a 下好、b 挂在半路），从任务中心暂停");
                if (paused) {
                    yieldTo(id, QStringLiteral("q-res-c"), QStringLiteral("/file/res-c"), bodyC, QStringLiteral("T45.4"));
                    if (resumeAndFinish(id, QStringLiteral("T45.4"))) {
                        check(server.hits(QStringLiteral("/file/res-a")) == 1 &&
                                  readAllOf(QDir(resourceDir).filePath(QStringLiteral("b.bin"))) == bodyB,
                              "★ T45.4 继续时已下好的文件跳过，只补没下完的那个",
                              QString::number(server.hits(QStringLiteral("/file/res-a"))));
                    }
                }
            }

            // ---- T45.5 命名安装让位（安装页那条路） ----
            {
                const QString name = QStringLiteral("q-named");
                const QString libPath = QDir(root).filePath(QStringLiteral("libraries/q/lib/1/lib-1.jar"));
                installPage->openPage(namedVersion);
                window.ui()->getInstallNameEdit()->setText(name);
                installPage->installClicked();
                check(installPageIndex() == MainWindowUI::downloadGameTreeIndex() &&
                          noticeText() == QStringLiteral("已开始安装「q-named」，可在任务中心查看进度。"),
                      "★ T45.5 当场开始时收起安装页并提示已开始（#168）", noticeText());
                Tasks::TaskId id = Tasks::invalidTaskId();
                const bool paused = pauseHalfway([&] { return taskTargeting(name); },
                                                 [&] { return fileReady(libPath, libBody) &&
                                                              server.hits(QStringLiteral("/hold/client-named")) >= 1; },
                                                 &id);
                check(paused, "T45.5 命名安装下到一半（库已下好、客户端挂在半路），暂停");
                if (paused) {
                    yieldTo(id, QStringLiteral("q-res-d"), QStringLiteral("/file/res-d"), bodyD, QStringLiteral("T45.5"));
                    check(!versions->isNamedInstanceInstalling(), "T45.5 让位后数据层的命名安装已收起（不占着状态机）");
                    if (resumeAndFinish(id, QStringLiteral("T45.5"))) {
                        check(server.hits(QStringLiteral("/file/lib-named")) == 1 &&
                                  readAllOf(QDir(AppPaths::versionDir(name)).filePath(name + QStringLiteral(".jar"))) ==
                                      namedClient,
                              "★ T45.5 继续时库文件跳过，客户端补齐",
                              QString::number(server.hits(QStringLiteral("/file/lib-named"))));
                    }
                }
            }

            // ---- T45.11 前置模组补全的开始提示（#168） ----
            {
                ModDependencies::Resolved extra;
                extra.file.url = server.url(QStringLiteral("/file/res-c"));
                extra.file.filename = QStringLiteral("q-dependency.jar");
                extra.file.sha1 = sha1Of(bodyC);
                extra.file.size = bodyC.size();
                const bool queued = installer->installDependenciesForTest(QStringLiteral("q-named"), {extra});
                check(queued && noticeText().startsWith(QStringLiteral("已开始下载「")) &&
                          noticeText().endsWith(QStringLiteral("」的前置模组，可在任务中心查看进度。")),
                      "★ T45.11 前置模组补全给出开始提示", noticeText());
                check(pumpUntil([queue] { return queue->pendingCount() == 0; }, 10000),
                      "T45.11 这一趟跑完，队列清空");
                pumpUntil([] { return currentPrompt() == nullptr; }, 2000);  // 收尾的「下载完成」
            }

            // ---- T45.6 整合包让位（本地导入那条路） ----
            {
                QTemporaryDir packDir;
                const QString manifestPath = packDir.filePath(QStringLiteral("modrinth.index.json"));
                const QString packPath = packDir.filePath(QStringLiteral("queue-pack.mrpack"));
                const auto packFile = [&server](const QString &target, const QString &path, const QByteArray &body) {
                    return QJsonObject{{QStringLiteral("path"), target},
                                       {QStringLiteral("hashes"), QJsonObject{{QStringLiteral("sha1"), sha1Of(body)}}},
                                       {QStringLiteral("downloads"), QJsonArray{server.url(path)}},
                                       {QStringLiteral("fileSize"), qint64(body.size())}};
                };
                writeFileAt(manifestPath,
                            QJsonDocument(QJsonObject{
                                              {QStringLiteral("formatVersion"), 1},
                                              {QStringLiteral("game"), QStringLiteral("minecraft")},
                                              {QStringLiteral("versionId"), QStringLiteral("1")},
                                              {QStringLiteral("name"), QStringLiteral("Queue pack")},
                                              {QStringLiteral("dependencies"),
                                               QJsonObject{{QStringLiteral("minecraft"), packVersion}}},
                                              {QStringLiteral("files"),
                                               QJsonArray{packFile(QStringLiteral("mods/a.jar"), QStringLiteral("/file/mod-a"), modA),
                                                          packFile(QStringLiteral("mods/b.jar"), QStringLiteral("/hold/mod-b"), modB)}}})
                                .toJson());
                QString zipError;
                const bool zipped =
                    ZipUtil::createZip(packPath, {{QStringLiteral("modrinth.index.json"), manifestPath}}, &zipError);
                check(zipped, "T45.6 前提：测试用 .mrpack 打出来了", zipError);
                const QString name = QStringLiteral("q-pack");
                const QString modAPath = QDir(AppPaths::versionDir(name)).filePath(QStringLiteral("mods/a.jar"));
                const bool invoked = zipped && QMetaObject::invokeMethod(&window, "importModpackFromFile",
                                                                         Qt::DirectConnection, Q_ARG(QString, packPath),
                                                                         Q_ARG(QString, name));
                check(noticeText() == QStringLiteral("已开始导入「q-pack」，可在任务中心查看进度。"),
                      "★ T45.6 本地导入整合包给出开始提示（#168）", noticeText());
                Tasks::TaskId id = Tasks::invalidTaskId();
                const bool paused = invoked &&
                                    pauseHalfway([&] { return taskTargeting(name); },
                                                 [&] { return fileReady(modAPath, modA) &&
                                                              server.hits(QStringLiteral("/hold/mod-b")) >= 1; },
                                                 &id);
                check(paused, "T45.6 整合包模组下到一半（a 下好、b 挂在半路），暂停");
                if (paused) {
                    yieldTo(id, QStringLiteral("q-res-e"), QStringLiteral("/file/res-e"), bodyE, QStringLiteral("T45.6"));
                    check(!versions->isModpackImporting(), "T45.6 让位后数据层的整合包导入已收起");
                    if (resumeAndFinish(id, QStringLiteral("T45.6"))) {
                        check(server.hits(QStringLiteral("/file/mod-a")) == 1 &&
                                  readAllOf(QDir(AppPaths::versionDir(name)).filePath(QStringLiteral("mods/b.jar"))) == modB,
                              "★ T45.6 继续时已下好的模组跳过，没下完的补齐",
                              QString::number(server.hits(QStringLiteral("/file/mod-a"))));
                    }
                }
            }

            const QString deferredPackPath = QDir(root).filePath(QStringLiteral("deferred.mrpack"));
            // ---- T45.7 整合包一键安装让位（资源页那条路：先下 .mrpack，再导入） ----
            //
            // 让位那一发终态不能消费「一键安装」标记：继续后跑完，收尾照样选中新实例，只弹
            // 一次「整合包已安装」，和没让位过一样。
            {
                const QByteArray modC(40 * 1024, 'u'), modD(80 * 1024, 'v');
                server.setBody(QStringLiteral("/file/mod-c"), modC);
                server.setBody(QStringLiteral("/hold/mod-d"), modD);
                QTemporaryDir packDir;
                const QString manifestPath = packDir.filePath(QStringLiteral("modrinth.index.json"));
                const QString zipPath = packDir.filePath(QStringLiteral("oneclick.mrpack"));
                const auto packFile = [&server](const QString &target, const QString &path, const QByteArray &body) {
                    return QJsonObject{{QStringLiteral("path"), target},
                                       {QStringLiteral("hashes"), QJsonObject{{QStringLiteral("sha1"), sha1Of(body)}}},
                                       {QStringLiteral("downloads"), QJsonArray{server.url(path)}},
                                       {QStringLiteral("fileSize"), qint64(body.size())}};
                };
                writeFileAt(manifestPath,
                            QJsonDocument(QJsonObject{
                                              {QStringLiteral("formatVersion"), 1},
                                              {QStringLiteral("game"), QStringLiteral("minecraft")},
                                              {QStringLiteral("versionId"), QStringLiteral("1")},
                                              {QStringLiteral("name"), QStringLiteral("One click pack")},
                                              {QStringLiteral("dependencies"),
                                               QJsonObject{{QStringLiteral("minecraft"), packVersion}}},
                                              {QStringLiteral("files"),
                                               QJsonArray{packFile(QStringLiteral("mods/c.jar"), QStringLiteral("/file/mod-c"), modC),
                                                          packFile(QStringLiteral("mods/d.jar"), QStringLiteral("/hold/mod-d"), modD)}}})
                                .toJson());
                QString zipError;
                const bool zipped =
                    ZipUtil::createZip(zipPath, {{QStringLiteral("modrinth.index.json"), manifestPath}}, &zipError);
                check(zipped, "T45.7 前提：测试用 .mrpack 打出来了", zipError);
                const QByteArray packBytes = readAllOf(zipPath);
                writeFileAt(deferredPackPath, packBytes);
                server.setBody(QStringLiteral("/file/oneclick-pack"), packBytes);
                const QString name = QStringLiteral("q-oneclick");
                const QString label = QStringLiteral("q-oneclick 1.0");
                const QString cacheDir = QDir(root).filePath(QStringLiteral("q-modpack-cache"));
                QDir().mkpath(cacheDir);
                const QString modCPath = QDir(AppPaths::versionDir(name)).filePath(QStringLiteral("mods/c.jar"));
                // 详情页的替身：入队那一步只看「详情页开着没有」，开着就收掉覆盖层上这一页。
                auto *resourcePage = childOf<ResourcePageController>(window);
                OverlayHost *overlay = window.ui()->overlay();
                auto *detail = new QDialog(&window);
                const bool shown = resourcePage != nullptr && overlay->showPage(detail, QStringLiteral("详情"));
                if (shown) resourcePage->state().open = true;
                check(shown && overlay->pageOpen(), "T45.7 前提：资源详情页开着");
                const bool queued = zipped && installer->enqueueFilesForTest(
                    cacheDir, label, {resourceFile(QStringLiteral("/file/oneclick-pack"), QStringLiteral("q-oneclick.mrpack"), packBytes)},
                    name);
                check(noticeText() == QStringLiteral("已开始安装「q-oneclick」，可在任务中心查看进度。"),
                      "★ T45.7 资源页装整合包给出开始提示（#168）", noticeText());
                check(pumpUntil([overlay] { return !overlay->pageOpen(); }, 2000),
                      "★ T45.7 装整合包后资源详情页收起（#168）");
                if (resourcePage != nullptr) resourcePage->state().open = false;
                Tasks::TaskId id = Tasks::invalidTaskId();
                const bool paused = queued &&
                                    pauseHalfway([&] { return taskTargeting(name); },
                                                 [&] { return fileReady(modCPath, modC) &&
                                                              server.hits(QStringLiteral("/hold/mod-d")) >= 1; },
                                                 &id);
                check(paused, "T45.7 一键安装下完 .mrpack、导入到一半（c 下好、d 挂在半路），暂停");
                if (paused) {
                    yieldTo(id, QStringLiteral("q-res-f"), QStringLiteral("/file/res-c"), bodyC, QStringLiteral("T45.7"));
                    check(!versions->isModpackImporting(), "T45.7 让位后数据层的整合包导入已收起");
                    // 收尾时「一键安装」会选中新实例；先选上别的，看它是不是仍按一键那一单收。
                    QComboBox *combo = window.ui()->getInstalledVersionCombo();
                    const int otherIndex = combo != nullptr ? combo->findData(QStringLiteral("q-named")) : -1;
                    if (otherIndex >= 0) combo->setCurrentIndex(otherIndex);
                    // 排在后面那批的「下载完成」先收掉，再开始数继续之后的框。
                    pumpUntil([] { return currentPrompt() == nullptr; }, 2000);
                    const qsizetype shownAtResume = answerer.count();
                    if (resumeAndFinish(id, QStringLiteral("T45.7"))) {
                        pumpUntil([&] { return answerer.since(shownAtResume).contains(QStringLiteral("整合包已安装")); }, 5000);
                        check(answerer.since(shownAtResume) == QStringList{QStringLiteral("整合包已安装")},
                              "★ T45.7 继续后收尾只弹一次「整合包已安装」，和没让位过一样",
                              answerer.since(shownAtResume).join(QStringLiteral(" / ")));
                        check(otherIndex >= 0 && combo->currentData().toString() == name,
                              "★ T45.7 一键安装标记没被让位吃掉：收尾照样选中新实例",
                              combo != nullptr ? combo->currentData().toString() : QString());
                        check(server.hits(QStringLiteral("/file/oneclick-pack")) == 1 &&
                                  server.hits(QStringLiteral("/file/mod-c")) == 1 &&
                                  readAllOf(QDir(AppPaths::versionDir(name)).filePath(QStringLiteral("mods/d.jar"))) == modD,
                              "★ T45.7 继续时 .mrpack 与已下好的模组都不再请求，没下完的补齐",
                              QString::number(server.hits(QStringLiteral("/file/oneclick-pack"))) + QStringLiteral(" / ") +
                                  QString::number(server.hits(QStringLiteral("/file/mod-c"))));
                    }
                }
            }

            // ---- T45.8 启动前补全让位（LaunchController::verifyStartupFiles） ----
            //
            // 一批资源暂停着占住下载器时点「启动」：缺了库的实例要先补全。暂停的那批让位，补全
            // 照常跑完，不再说「已有下载或安装任务正在进行」；那一批之后继续照样跑完。
            // 启动本身停在 Java 那一步（实例钉了一个不存在的 Java），不起进程、不联网。
            {
                const QString name = QStringLiteral("q-named");
                const QString libPath = QDir(root).filePath(QStringLiteral("libraries/q/lib/1/lib-1.jar"));
                const QByteArray bodyG(64 * 1024, 'g'), bodyH(64 * 1024, 'h');
                server.setBody(QStringLiteral("/file/res-g"), bodyG);
                server.setBody(QStringLiteral("/hold/res-h"), bodyH);
                const QString label = QStringLiteral("q-res-launch");
                const QString gPath = QDir(resourceDir).filePath(QStringLiteral("g.bin"));
                check(installer->enqueueFilesForTest(
                          resourceDir, label,
                          {resourceFile(QStringLiteral("/file/res-g"), QStringLiteral("g.bin"), bodyG),
                           resourceFile(QStringLiteral("/hold/res-h"), QStringLiteral("h.bin"), bodyH)}),
                      "T45.8 一批资源入队");
                Tasks::TaskId id = Tasks::invalidTaskId();
                const bool paused = pauseHalfway([&] { return taskTitled(label); },
                                                 [&] { return fileReady(gPath, bodyG) &&
                                                              server.hits(QStringLiteral("/hold/res-h")) >= 1; },
                                                 &id);
                check(paused, "T45.8 这一批下到一半，暂停（占着下载器）");
                QString offlineError;
                const bool offline = AccountStore::addOffline(QStringLiteral("mwcheck"), &offlineError);
                check(offline, "T45.8 前提：当前身份是离线账号（启动那条路不要凭据）", offlineError);
                const QString metaPath = QDir(AppPaths::versionDir(name)).filePath(QStringLiteral("wtfml.meta"));
                QJsonObject meta = QJsonDocument::fromJson(readAllOf(metaPath)).object();
                meta.insert(QStringLiteral("javaPath"), QStringLiteral("C:/没有这个目录/java.exe"));
                writeFileAt(metaPath, QJsonDocument(meta).toJson());
                QComboBox *combo = window.ui()->getInstalledVersionCombo();
                const int index = combo != nullptr ? combo->findData(name) : -1;
                if (index >= 0) combo->setCurrentIndex(index);
                const bool removed = QFile::remove(libPath);
                check(index >= 0 && removed, "T45.8 前提：选中 q-named，并删掉它的一个库文件");
                if (paused && offline && index >= 0 && removed) {
                    const int libHitsBefore = server.hits(QStringLiteral("/file/lib-named"));
                    const QStringList logBefore = messagesSnapshot();
                    const int busyBefore = countOccurrences(logBefore, QStringLiteral("已有下载或安装任务正在进行"));
                    const int cancelBefore = countOccurrences(logBefore, QStringLiteral("已由用户取消"));
                    const qsizetype shownBefore = answerer.count();
                    QMetaObject::invokeMethod(&window, "onStartButtonClicked", Qt::DirectConnection);
                    QApplication::processEvents();
                    const QStringList logAfter = messagesSnapshot();
                    const QStringList shown = answerer.since(shownBefore);
                    check(queue->isParked(id) && stateOf(id) == Tasks::TaskState::Paused,
                          "★ T45.8 启动前补全时暂停的那一批让出下载队列，行仍是「已暂停」",
                          tasks->snapshot(id).detail);
                    check(fileReady(libPath, libBody) &&
                              server.hits(QStringLiteral("/file/lib-named")) == libHitsBefore + 1,
                          "★ T45.8 补全照常跑完：缺的库补回来了", shown.join(QStringLiteral(" / ")));
                    check(countOccurrences(logAfter, QStringLiteral("已有下载或安装任务正在进行")) == busyBefore &&
                              !g_modalText.contains(QStringLiteral("已有下载或安装任务正在进行")),
                          "★ T45.8 没有因为暂停的那一批而拒绝补全", shown.join(QStringLiteral(" / ")));
                    check(countOccurrences(logAfter, QStringLiteral("已由用户取消")) == cancelBefore,
                          "★ T45.8 让位不记成用户取消");
                    resumeAndFinish(id, QStringLiteral("T45.8"));
                    check(readAllOf(QDir(resourceDir).filePath(QStringLiteral("h.bin"))) == bodyH &&
                              server.hits(QStringLiteral("/file/res-g")) == 1,
                          "★ T45.8 继续后那一批跑完，已下好的文件不再请求",
                          QString::number(server.hits(QStringLiteral("/file/res-g"))));
                }
            }

            // T45.12 关闭占位提示的时机落在启动前补全请求等待期间，复现 #190 的抢占。
            {
                OverlayHost *overlay = window.ui()->overlay();
                pumpUntil([overlay] { return !overlay->promptOpen(); }, 3000);
                const QString launchId = QStringLiteral("q-named");
                const QString importId = QStringLiteral("q-deferred-import");
                const QString libPath = QDir(root).filePath(QStringLiteral("libraries/q/lib/1/lib-1.jar"));
                const QString libUrlPath = QStringLiteral("/file/lib-named");
                QComboBox *combo = window.ui()->getInstalledVersionCombo();
                const int launchIndex = combo ? combo->findData(launchId) : -1;
                auto *imports = window.findChild<ImportController *>();
                const qint64 packSize = QFileInfo(deferredPackPath).size();
                const bool libRemoved = QFile::remove(libPath);
                QWidget *prompt = overlay->openPrompt();
                const bool ready = imports && launchIndex >= 0 && packSize > 0 && libRemoved && prompt != nullptr;
                check(ready, "T45.12 前提：整合包已下载，启动实例缺少库，并有一个可见提示",
                      QStringLiteral("imports=%1 launchIndex=%2 pack=%3 libRemoved=%4 prompt=%5")
                          .arg(imports != nullptr)
                          .arg(launchIndex)
                          .arg(packSize)
                          .arg(libRemoved)
                          .arg(prompt != nullptr));
                if (ready) {
                    combo->setCurrentIndex(launchIndex);
                    const Tasks::TaskId task = activity->begin(Tasks::TaskKind::Import, importId, importId);
                    imports->importModpackOneClick(deferredPackPath, importId, task);
                    const bool waiting = imports->importFlowActive() && stateOf(task) == Tasks::TaskState::WaitingUser;
                    check(waiting, "T45.12 一键导入等原提示关闭");

                    const int libHits = server.hits(libUrlPath);
                    server.delayReply(libUrlPath);
                    QTimer closeDuringRepair;
                    QObject::connect(&closeDuringRepair, &QTimer::timeout, overlay, [&] {
                        if (server.hits(libUrlPath) > libHits) {
                            closeDuringRepair.stop();
                            overlay->closeOverlay();
                        }
                    });
                    closeDuringRepair.start(10);
                    QMetaObject::invokeMethod(&window, "onStartButtonClicked", Qt::DirectConnection);
                    closeDuringRepair.stop();
                    server.delayReply({});
                    const QString expected = QStringLiteral("整合包正在导入，请待其完成后再试。");
                    const auto launchTasks = tasks->finished();
                    const bool refused = std::any_of(launchTasks.cbegin(), launchTasks.cend(), [&](const auto &item) {
                        return item.kind == Tasks::TaskKind::Launch && item.state == Tasks::TaskState::Failed &&
                               item.targetId == launchId && item.errorSummary.startsWith(expected);
                    });
                    check(refused && server.hits(libUrlPath) == libHits && stateOf(task) == Tasks::TaskState::WaitingUser,
                          "T45.12 启动前补全因导入等待被拒，未请求库文件，导入仍在等待",
                          tasks->snapshot(task).detail);
                    if (stateOf(task) == Tasks::TaskState::WaitingUser) {
                        AgentLauncherHostImpl host(&window);
                        QString problem;
                        check(!host.repairCoreFiles(launchId, {libPath}, {}, &problem) && problem == expected,
                              "T45.12 智能体修复也保留导入的下载器占用", problem);
                    }
                    server.setStall(false);
                    overlay->closeOverlay();
                    check(pumpUntil([&] { return Tasks::isTerminalState(stateOf(task)); }, 15000) &&
                              stateOf(task) == Tasks::TaskState::Succeeded &&
                              QFileInfo::exists(QDir(AppPaths::versionDir(importId)).filePath(importId + QStringLiteral(".json"))),
                          "T45.12 原提示关闭后，同一任务继续导入并写入实例", tasks->snapshot(task).errorSummary);
                }
            }

            versions->setVersionManifestUrlOverride(QString());
            if (window.ui()->overlay()->isOpen()) window.ui()->overlay()->closeOverlay();
            QApplication::processEvents();
        }
    }

    sandbox.setValue(QStringLiteral("Launcher/Folders"), foldersBefore);
    sandbox.setValue(QStringLiteral("Launcher/CurrentFolder"), currentBefore);
    sandbox.setValue(QStringLiteral("Download/Source"), sourceBefore);
    sandbox.sync();
    AppPaths::setMinecraftDir(originalDir);
    check(AppPaths::minecraftDir() == originalDir, "T45 收尾：数据根目录换回来了");
}
