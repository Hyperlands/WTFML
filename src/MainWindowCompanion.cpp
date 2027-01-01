/**
 * @file MainWindowCompanion.cpp
 * @brief 客户端与服务端的配套副本。预览只读，安装沿用下载队列，完成后按任务号交付。
 */

#include "MainWindow.hpp"
#include "CompanionDialogForm.hpp"
#include "InlineMessage.hpp"
#include "OverlayHost.hpp"
#include "Theme.hpp"
#include "controllers/ActivityCenterController.hpp"
#include "controllers/DownloadQueueController.hpp"
#include "controllers/InstallPageController.hpp"
#include "controllers/ServerRunController.hpp"
#include "controllers/ServerWorkspaceController.hpp"
#include "download/ServerInstall.hpp"
#include "manage/InstanceFiles.hpp"
#include "manage/VersionManager.hpp"
#include "net/ControlGet.hpp"
#include "operations/CompanionCopy.hpp"
#include "server/ServerInstallController.hpp"
#include "server/ServerProcess.hpp"
#include "server/ServerRegistry.hpp"
#include "settings/LauncherSettings.hpp"
#include "util/AppPaths.hpp"
#include "util/WriteDirectoryGuard.hpp"

#include <QCheckBox>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QDir>
#include <QFileInfo>
#include <QFormLayout>
#include <QFutureWatcher>
#include <QHeaderView>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLabel>
#include <QLineEdit>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QPushButton>
#include <QRegularExpression>
#include <QTreeWidget>
#include <QVBoxLayout>
#include <QtConcurrent/QtConcurrentRun>
#include <utility>

namespace {
using Flavor = ServerInstall::Flavor;
using Kind = VersionManager::LoaderKind;

bool validVersion(const QString &version) {
    static const QRegularExpression token(QStringLiteral("\\A[A-Za-z0-9][A-Za-z0-9_.+-]{0,127}\\z"));
    return token.match(version).hasMatch();
}

int loaderIndex(Flavor flavor) {
    switch (flavor) {
    case Flavor::Vanilla: return MainWindowUI::modLoaderNoneIndex();
    case Flavor::Fabric: return VersionManager::loaderIndexForKind(Kind::Fabric);
    case Flavor::Forge: return VersionManager::loaderIndexForKind(Kind::Forge);
    case Flavor::NeoForge: return VersionManager::loaderIndexForKind(Kind::NeoForge);
    case Flavor::Quilt: return VersionManager::loaderIndexForKind(Kind::Quilt);
    default: return -1;
    }
}

bool describeInstance(VersionManager *versions, const QString &id, bool server, ServerInstall::Request &out,
                      bool justInstalled = false) {
    if (server) {
        const auto entry = ServerRegistry::describe(id);
        if (!entry.installed || !entry.flavorKnown) return false;
        if (justInstalled && QDir(entry.dirPath) != QDir(AppPaths::serverDir(id))) return false;
        out.gameVersion = entry.gameVersion;
        out.flavor = entry.flavor;
        out.loaderVersion = entry.loaderVersion;
    } else {
        const QFileInfo json(AppPaths::versionJsonPath(id));
        const QFileInfo metaFile(AppPaths::versionMetaPath(id));
        if (!json.isFile() || json.isSymLink() || metaFile.isSymLink()) return false;
        // 命名安装完成后，直接核对 finishNamedInstance 写入的三项。按目录名反推会把
        // 「neoforge-21.1.123 客户端」的后缀误算进版本号，也会截断带连字符的加载器版本。
        const auto meta = versions->versionMeta(id);
        const auto name = meta.value(QStringLiteral("loaderName")).toString().trimmed();
        const auto version = meta.value(QStringLiteral("loaderVersion")).toString().trimmed();
        out.gameVersion = justInstalled ? meta.value(QStringLiteral("realVersion")).toString().trimmed()
                                        : versions->instanceGameVersion(id);
        if (justInstalled || (!name.isEmpty() && !version.isEmpty())) {
            if (name.isEmpty()) out.flavor = Flavor::Vanilla;
            else if (!ServerInstall::flavorFromToken(name.toLower(), &out.flavor)) return false;
            out.loaderVersion = version;
        } else {
            QString key;
            if (!versions->instanceLoaderInfo(id, &key, &out.loaderVersion).isEmpty()) return false;
            if (key == ModpackImport::fabricLoaderKey()) out.flavor = Flavor::Fabric;
            else if (key == ModpackImport::quiltLoaderKey()) out.flavor = Flavor::Quilt;
            else if (key == ModpackImport::forgeLoaderKey()) out.flavor = Flavor::Forge;
            else if (key == ModpackImport::neoforgeLoaderKey()) out.flavor = Flavor::NeoForge;
            else if (key.isEmpty()) out.flavor = Flavor::Vanilla;
            else return false;
        }
    }
    return loaderIndex(out.flavor) >= 0 && validVersion(out.gameVersion) &&
           (out.flavor == Flavor::Vanilla || validVersion(out.loaderVersion));
}

bool sameVersion(const ServerInstall::Request &left, const ServerInstall::Request &right) {
    return left.flavor == right.flavor && left.gameVersion == right.gameVersion &&
           left.loaderVersion == right.loaderVersion;
}

QString targetPath(bool server, const QString &name) {
    return server ? AppPaths::serverDir(name) : AppPaths::versionDir(name);
}

class CompanionDialog final : public CompanionDialogForm {
    Q_DECLARE_TR_FUNCTIONS(CompanionDialog)
public:
    CompanionDialog(QWidget *parent, const QString &id, const QString &source, bool server,
                    ServerInstall::Request request, const InstanceIconLookup::Options &options)
        : CompanionDialogForm(parent, server, id, request.gameVersion,
                              ServerInstall::flavorName(request.flavor), request.loaderVersion),
          targetServer(server), install(std::move(request)) {
        const auto suffix = server ? tr(" 服务端") : tr(" 客户端");
        const auto stem = id.left(InstanceFiles::kMaxDirNameLength - suffix.size() - 6).trimmed() + suffix;
        QString suggestion = stem;
        for (int n = 2; n < 10000 && QFileInfo::exists(targetPath(server, suggestion)); ++n)
            suggestion = stem + QStringLiteral(" %1").arg(n);
        name->setText(suggestion);
        name->setMaxLength(InstanceFiles::kMaxDirNameLength);
        connect(start, &QPushButton::clicked, this, &CompanionDialog::prepare);
        connect(name, &QLineEdit::textChanged, this, &CompanionDialog::refresh);

        const auto loader = ServerInstall::flavorToken(install.flavor);
        if (server && (install.flavor == Flavor::Fabric || install.flavor == Flavor::Quilt))
            requestInstaller();
        auto *scan = new QFutureWatcher<CompanionCopy::Preview>(this);
        connect(scan, &QFutureWatcher<CompanionCopy::Preview>::finished, this, [this, scan] {
            preview = scan->result();
            scan->deleteLater();
            scanned = true;
            config->setEnabled(preview.hasConfig);
            world->addItems(preview.worlds);
            world->setEnabled(!preview.worlds.isEmpty());
            for (const auto &entry : std::as_const(preview.mods)) {
                const bool excluded = !preview.checksums.contains(entry.fileName);
                const bool manual = !excluded && entry.decision == CompanionMods::Decision::Review;
                const auto suggestion = excluded ? tr("跳过") : manual ? tr("待确认") : tr("复制");
                auto *item = new QTreeWidgetItem(tree, {entry.fileName, suggestion, entry.reason});
                item->setToolTip(0, entry.fileName);
                item->setToolTip(2, entry.reason);
                item->setCheckState(0, excluded || manual ? Qt::Unchecked : Qt::Checked);
                item->setData(0, Qt::UserRole, manual);
                if (excluded) item->setDisabled(true);
                if (manual) ++pending;
            }
            review->setEnabled(pending > 0);
            connect(tree, &QTreeWidget::itemChanged, this, &CompanionDialog::updateCount);
            updateCount();
            refresh();
        });
        scan->setFuture(QtConcurrent::run([source, loader, server, options, stop = cancelled] {
            return CompanionCopy::inspect(source, loader, server, *stop, options);
        }));
        refresh();
    }

    ~CompanionDialog() override { cancelled->store(true); }
    QString newId() const { return name->text().trimmed(); }
    const bool targetServer;
    const QString gameRoot = AppPaths::minecraftDir();
    ServerInstall::Request install;
    CompanionCopy::Prepared files;

private:
    void requestInstaller() {
        installerPending = true;
        const bool fabric = install.flavor == Flavor::Fabric;
        QNetworkRequest request{QUrl(fabric ? ServerInstall::fabricInstallerListUrl()
                                           : ServerInstall::quiltInstallerMetadataUrl())};
        request.setTransferTimeout(15000);
        request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);
        RequestBudget::ControlGet::start(this, new QNetworkAccessManager(this), request, 15000,
            [this, fabric](QNetworkReply *reply, const QString &) {
                const auto bytes = reply && reply->error() == QNetworkReply::NoError && reply->isOpen()
                    ? reply->readAll() : QByteArray();
                if (reply) reply->deleteLater();
                const auto list = fabric ? ServerInstall::listFabricInstallerVersions(QJsonDocument::fromJson(bytes).array())
                                         : ServerInstall::listQuiltInstallerVersions(bytes);
                for (const auto &entry : list) {
                    if (!validVersion(entry.version)) continue;
                    if (install.installerVersion.isEmpty() || entry.stable) install.installerVersion = entry.version;
                    if (entry.stable) break;
                }
                installerPending = false;
                if (install.installerVersion.isEmpty()) problem = tr("无法获取安装器版本，请检查网络后重试。");
                refresh();
            });
    }

    void updateCount() {
        int selected = 0;
        for (int i = 0; i < tree->topLevelItemCount(); ++i)
            if (tree->topLevelItem(i)->checkState(0) == Qt::Checked) ++selected;
        count->setText(tr("共 %1 个模组，已选 %2 个，待确认 %3 个").arg(tree->topLevelItemCount()).arg(selected).arg(pending));
    }

    void refresh() {
        QString reason = problem;
        if (reason.isEmpty()) reason = preview.problem;
        if (reason.isEmpty() && installerPending) reason = tr("正在获取安装器版本…");
        if (reason.isEmpty()) reason = InstanceFiles::validateDirName(newId());
        if (reason.isEmpty() && QFileInfo::exists(targetPath(targetServer, newId())))
            reason = tr("已有同名目录，请更换副本名称。");
        status->setText(reason);
        start->setEnabled(scanned && reason.isEmpty());
    }

    void prepare() {
        if (QDir(gameRoot) != QDir(AppPaths::minecraftDir())) {
            problem = tr("游戏目录已切换，请重新打开此窗口。");
            refresh();
            return;
        }
        CompanionCopy::Selection selection;
        for (int i = 0; i < tree->topLevelItemCount(); ++i) {
            auto *item = tree->topLevelItem(i);
            if (item->checkState(0) == Qt::Checked) selection.mods.insert(item->text(0));
        }
        if (world->currentIndex() > 0) selection.world = world->currentText();
        selection.config = config->isChecked();
        start->setEnabled(false);
        name->setEnabled(false);
        world->setEnabled(false);
        config->setEnabled(false);
        tree->setEnabled(false);
        status->setText(tr("正在复制并校验所选文件…"));
        auto *worker = new QFutureWatcher<CompanionCopy::Prepared>(this);
        connect(worker, &QFutureWatcher<CompanionCopy::Prepared>::finished, this, [this, worker] {
            files = worker->result();
            worker->deleteLater();
            if (files.problem.isEmpty()) accept();
            else {
                problem = files.problem;
                refresh();
            }
        });
        worker->setFuture(QtConcurrent::run([plan = preview, selection, root = gameRoot, stop = cancelled] {
            return CompanionCopy::prepare(plan, selection, root, *stop);
        }));
    }

    bool scanned = false;
    bool installerPending = false;
    int pending = 0;
    QString problem;
    CompanionCopy::Preview preview;
    const std::shared_ptr<std::atomic_bool> cancelled = std::make_shared<std::atomic_bool>(false);
};
} // namespace

void MainWindow::createCompanion(QString sourceId, bool targetIsServer) {
    const auto title = targetIsServer ? tr("生成配套服务端") : tr("生成配套客户端");
    const auto warn = [this, title](const QString &message) {
        InlineMessage::warning(m_ui->overlay(), title, message);
    };
    const auto busy = [this, sourceId, targetIsServer] {
        if (m_downloadQueue->hasPending(Tasks::TaskKind::Install, sourceId)) return true;
        if (targetIsServer)
            return runningVersionIds().contains(sourceId) || installingVersionIds().contains(sourceId);
        const auto *process = m_serverWorkspace->process(sourceId);
        return m_serverRun->fileBusy(sourceId) || m_serverRun->isStarting(sourceId) ||
               m_serverRun->restartPending(sourceId) || (process && process->isRunning());
    };
    if (!InstanceFiles::validatePathSegment(sourceId).isEmpty() || busy()) {
        warn(tr("请先关闭游戏或服务端，等待安装、备份等任务完成。"));
        return;
    }
    ServerInstall::Request request;
    if (!describeInstance(m_versionManager, sourceId, !targetIsServer, request)) {
        warn(tr("需要已安装且版本明确的原版、Fabric、Forge、NeoForge 或 Quilt 实例。"));
        return;
    }
    const auto source = targetIsServer ? AppPaths::versionDir(sourceId) : ServerRegistry::workingDirectory(sourceId);
    if (!InstanceFiles::pathIsSameOrInside(AppPaths::minecraftDir(), source) ||
        InstanceFiles::pathHasLinkComponent(AppPaths::minecraftDir(), QDir(AppPaths::minecraftDir()).relativeFilePath(source))) {
        warn(tr("原实例目录不可用或指向链接。"));
        return;
    }
    QString problem;
    if (!WriteDirectoryGuard::acquire(source, &problem)) {
        warn(problem);
        return;
    }
    InstanceIconLookup::Options options;
    options.curseForgeApiKey = m_settings->curseForgeApiKey();
    options.modrinthApiBaseOverride = m_settings->modrinthApiBaseOverride();
    options.curseForgeApiBaseOverride = m_settings->curseForgeApiBaseOverride();
    options.cacheDir = AppPaths::instanceIconCacheDir();
    options.cacheKey = targetIsServer ? sourceId : QStringLiteral("server:") + sourceId;
    if (targetIsServer) markFileOperationBusy(sourceId);
    else m_serverRun->setFileBusy(sourceId, true);
    CompanionDialog dialog(this, sourceId, source, targetIsServer, request, options);
    const bool accepted = dialog.exec() == QDialog::Accepted;
    if (targetIsServer) releaseFileOperationBusy(sourceId);
    else m_serverRun->setFileBusy(sourceId, false);
    if (!accepted || !dialog.files.stage) return;

    const QString id = dialog.newId();
    const QString root = dialog.gameRoot;
    const auto install = dialog.install;
    QString java;
    if (targetIsServer) {
        const auto plan = ServerInstall::planFor(install);
        if (!plan.ok) {
            warn(plan.problem);
            return;
        }
        if (!pickServerInstallerJava(install, &java)) return;
    } else if (!m_installPage->pickInstallerJava(install.gameVersion, loaderIndex(install.flavor), &java)) {
        return;
    }
    ServerInstall::Request current;
    if (QDir(root) != QDir(AppPaths::minecraftDir()) || busy() ||
        !describeInstance(m_versionManager, sourceId, !targetIsServer, current) || !sameVersion(install, current)) {
        warn(tr("原实例或游戏目录已变化，请重新生成副本。"));
        return;
    }
    const auto destination = targetPath(targetIsServer, id);
    if (!WriteDirectoryGuard::acquire(destination, &problem)) {
        warn(problem);
        return;
    }
    CompanionCopy::Reservation reservation;
    problem = reservation.reserve(destination);
    if (!problem.isEmpty()) {
        warn(problem);
        return;
    }
    if (targetIsServer) {
        ServerModel::Info info;
        info.name = id;
        info.followGlobalMemory = true;
        info.flavor = install.flavor;
        info.flavorKnown = true;
        info.gameVersion = install.gameVersion;
        info.loaderVersion = install.loaderVersion;
        info.installerVersion = install.installerVersion;
        if (!reservation.pristine() || !ServerRegistry::createServer(id, info, &problem) ||
            !reservation.rememberServerMeta()) {
            reservation.release();
            warn(problem.isEmpty() ? tr("目标目录已变化，已取消安装。") : problem);
            return;
        }
    }
    const auto reserved = [reservation, root, targetIsServer, id] {
        return QDir(root) == QDir(AppPaths::minecraftDir()) && reservation.ownsTarget() &&
               QFileInfo(targetPath(targetIsServer, id)).canonicalFilePath() == reservation.target;
    };
    // 首次派发时必须仍是空目录或刚写好的服务端记录，暂停让位后允许本次安装自己的文件。
    const auto started = std::make_shared<bool>(false);
    const auto mayStart = [reservation, reserved, started] {
        if (!reserved() || (!*started && !reservation.pristine())) return false;
        *started = true;
        return true;
    };
    Tasks::TaskId task = Tasks::invalidTaskId();
    if (targetIsServer) {
        task = installServer(id, install, {}, &java, mayStart);
    } else {
        InstallPageController::InstallRequest client;
        client.name = id;
        client.gameVersion = install.gameVersion;
        client.loaderIndex = loaderIndex(install.flavor);
        client.pinnedLoaderVersion = install.loaderVersion;
        client.installerJava = java;
        client.targetStillReserved = mayStart;
        task = m_installPage->enqueueInstall(client, &problem);
    }
    if (task == Tasks::invalidTaskId()) {
        reservation.release();
        if (!problem.isEmpty()) warn(problem);
        return;
    }
    if (targetIsServer) m_serverRun->setFileBusy(id, true);
    else showStartNotice(tr("配套客户端「%1」已加入安装队列。").arg(id));

    // 只接本次任务。目录名相同的后续修复、其它实例的成功通知都不能接收这份内容。
    auto *delivery = new QObject(this);
    connect(delivery, &QObject::destroyed, [reservation] { reservation.release(); });
    auto *tasks = m_activityCenter->tasks();
    connect(tasks, &Tasks::TaskManager::taskFinished, delivery,
            [this, delivery, task, tasks, id, targetIsServer, install, reserved, reservation,
             files = dialog.files](Tasks::TaskId finished, bool success) {
        if (task != finished) return;
        delivery->deleteLater();
        if (targetIsServer) m_serverRun->setFileBusy(id, false);
        if (!success) {
            reservation.release();
            if (targetIsServer && m_instanceMode == MainWindowUI::InstanceMode::Server) refreshServerList();
            return;
        }
        ServerInstall::Request actual;
        QString error;
        if (tasks->snapshot(finished).targetId != id || !reserved() ||
            !describeInstance(m_versionManager, id, targetIsServer, actual, true) || !sameVersion(actual, install)) {
            error = tr("安装目标或版本已变化，未写入所选内容。");
        } else {
            error = reservation.publish(files);
        }
        reservation.release();
        const auto publishTask = beginTask(Tasks::TaskKind::Other, tr("生成配套副本「%1」").arg(id), id);
        finishTask(publishTask, error.isEmpty(), error);
        if (error.isEmpty()) {
            auto summary = tr("已生成配套副本「%1」。").arg(id);
            if (files.skippedConfigs > 0)
                summary += tr("已跳过 %1 份可能含凭据或格式不支持的配置。").arg(files.skippedConfigs);
            showStartNotice(summary);
            appendLog(summary);
        } else {
            InlineMessage::warning(m_ui->overlay(), tr("未能完成配套副本"), error);
        }
    });
}
