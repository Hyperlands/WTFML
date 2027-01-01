/**
 * @file ServerSettingsPageController.cpp
 * @brief 「服务端设置」那一页的四页内容怎么摆、那几颗按钮按下去之后干什么（见 .hpp 那段）。
 *
 * 这一页上摆着四样东西，每一样背后都有一层判据：
 *
 * ① 常用设置 `ServerPropertiesForm`（那十几个旋钮的表与值域）
 * ② 原始文本 页面上那份**原文**（`ServerModel::parseProperties` 解它）
 * ③ 世界备份 `BackupFiles`（它那一套引擎 / 任务账本，和世界页**共用同一条路**）
 * ④ 体检 `ServerCheck`（纯值进、结论出）+ `ServerPortCheck`（真占一次端口）
 *
 * 配置与存档编辑直接保存到所选服务端。世界导入和升级分别在暂存目录准备副本。
 */

#include "controllers/ServerSettingsPageController.hpp"
#include <QCoreApplication>

#include "InlineMessage.hpp"
#include "VersionIcons.hpp"
#include "MainWindow.hpp"
#include "MainWindowUI.hpp"
#include "OverlayHost.hpp"
#include "ServerSettingsPage.hpp"
#include "InstanceFilesPage.hpp"
#include "controllers/InstanceUpdateCheckController.hpp"
#include "server/ServerContent.hpp"
#include "tools/FileHash.hpp"
#include "controllers/InstanceEditorController.hpp"
#include "controllers/ServerManagementActions.hpp"
#include "controllers/ServerSettingsController.hpp"
#include "controllers/ServerVersionPicker.hpp"
#include "controllers/ServerWorkspaceController.hpp"
#include "controllers/ServerRunController.hpp"
#include "controllers/UpgradeAssessment.hpp"
#include "download/FabricApi.hpp"
#include "download/ResourceStore.hpp"
#include "controllers/BackupController.hpp"
#include "controllers/ActivityCenterController.hpp"
#include "manage/BackupFiles.hpp"
#include "manage/FolderManager.hpp"
#include "manage/InstanceIconLookup.hpp"
#include "presets/PresetModInstaller.hpp"
#include "settings/LauncherSettings.hpp"
#include "settings/GlobalJavaSettings.hpp"
#include "manage/WorldFiles.hpp"
#include "server/ServerModel.hpp"
#include "server/ServerPropertiesForm.hpp"
#include "server/ServerInstallController.hpp"
#include "server/ServerInstallRun.hpp"
#include "server/ServerRegistry.hpp"
#include "server/ServerRun.hpp"

#include <QDir>
#include <QDesktopServices>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QImage>
#include <QRegularExpression>
#include <QSaveFile>
#include <QTemporaryDir>
#include <QTabWidget>
#include <QUrl>
#include <QtConcurrent/QtConcurrentRun>
#include "server/ServerWriteGuard.hpp"
#include "util/AppPaths.hpp"
#include "util/DiagnosticRedaction.hpp"
#include "util/LogFileReader.hpp"
#include "util/SystemMemory.hpp"

#include <utility>
#include <memory>

namespace {
// 文件选择和确认期间，外部服务端可能刚刚启动，写入前再核对当前世界锁。
bool warnIfWorldLocked(OverlayHost *overlay, const QString &id) {
    if (!ServerRegistry::worldLockedExternally(id)) return false;
    InlineMessage::warning(overlay, MainWindow::tr("外部运行"),
                           MainWindow::tr("此服务端由外部程序运行，请先在原控制台停服。"));
    return true;
}

QPixmap serverHeaderIcon(const QString &serverId, const QString &iconPath) {
    // 和实例页眉同一层：页眉画的是“这个对象自己的封面”，不是加载器小标。
    // 服务端列表 CoverRole 用的也是这一张（`serverRowMark` 那套只给类型列）。
    QPixmap custom(iconPath);
    return custom.isNull() ? VersionIcons::isoBlock(VersionIcons::isoBlockKindFor(serverId), 48)
                           : custom;
}
}  // namespace

ServerSettingsPageController::ServerSettingsPageController(MainWindow *owner)
    : QObject(owner), m_owner(*owner) {}

void ServerSettingsPageController::open(const QString &serverId) {
    OverlayHost *overlay = m_owner.m_ui == nullptr ? nullptr : m_owner.m_ui->overlay();
    if (overlay == nullptr || serverId.isEmpty()) {
        return;
    }
    if (m_page == nullptr) {
        // 父对象是主窗口、不是这一层：这一页在覆盖层里的生命周期和别的那几页一样，
        // 归主窗口管（这一层只是拿着一个不拥有的指针）。
        m_page = new ServerSettingsPage(&m_owner);
        m_page->setLaunchMemoryCapMb(MainWindowUI::memoryCapForTotalMb(SystemMemory::read().totalMb));
        // NOTE: 这一批只接一次（页面复用）。**认人认 `m_serverId`，不认"列表上现在
        // 选中谁"** —— 同控制台那一页那条理由。
        connect(m_page, &ServerSettingsPage::sectionChanged, this,
                [this](int section) {
                    mergeEdits(static_cast<int>(m_page->section()), section);
                });
        connect(m_page, &ServerSettingsPage::sectionOpened, this,
                [this](int section) {
                    if (m_serverId.isEmpty()) return;
                    using Section = ServerSettingsPage::Section;
                    if (section == static_cast<int>(Section::Check)) runCheck();
                    if (section == static_cast<int>(Section::Launch)) {
                        const QString root = AppPaths::javaDir();
                        using Scan = QFutureWatcher<QMap<int, QStringList>>;
                        auto *scan = new Scan(this);
                        connect(scan, &Scan::finished, this, [this, scan, root, id = m_serverId] {
                            scan->deleteLater();
                            if (m_page && id == m_serverId && root == AppPaths::javaDir())
                                m_page->setJavaRuntimeChoices(scan->result());
                        });
                        scan->setFuture(QtConcurrent::run([root] {
                            return GlobalJavaSettings::scanAvailableJavaPaths(root);
                        }));
                    }
                    if (section == static_cast<int>(Section::Backups)) {
                        refreshWorlds();
                        refreshWorldEditor();
                    }
                    if (section == static_cast<int>(Section::Players)) m_owner.refreshServerPlayers();
                    if (section == static_cast<int>(Section::Logs)) refreshLogs();
                });
        connect(m_page, &ServerSettingsPage::edited, this, [this] { updateSaveState(); });
        connect(m_page, &ServerSettingsPage::closeWithChangesRequested, this, [this] {
            const QString id = m_serverId;
            if (id.isEmpty()) return;
            const int action = InlineMessage::ask(m_owner.m_ui->overlay(), MessageKind::Question,
                MainWindow::tr("尚有未保存的修改"),
                MainWindow::tr("关闭前是否保存此服务端的设置和存档修改？"),
                {MainWindow::tr("保存并关闭"), MainWindow::tr("放弃修改"), MainWindow::tr("继续编辑")}, 2, 1);
            if (id != m_serverId) return;
            if (action == 0) {
                if (!m_editable) {
                    InlineMessage::warning(m_owner.m_ui->overlay(), MainWindow::tr("当前无法保存"),
                                           MainWindowUI::serverSettingsRunningNote());
                    return;
                }
                if (m_page->worldEditor()->isDirty()) saveWorldEditor();
                if (m_page->worldEditor()->isDirty()) return;
                save();
                if (m_page->hasPendingChanges()) return;
            } else if (action != 1) {
                return;
            }
            m_page->done(QDialog::Rejected);
        });
        // 名称与图标立即落盘，只刷新身份栏。整页刷新会把其它页的编辑基线重置为磁盘值。
        const auto refreshIdentity = [this] {
            const auto entry = ServerRegistry::describe(m_serverId);
            m_page->updateIdentity(entry.name.isEmpty() ? m_serverId : entry.name,
                                   serverHeaderIcon(m_serverId, entry.iconPath));
        };
        connect(m_page, &ServerSettingsPage::serverNameChanged, this, [this, refreshIdentity](const QString &name) {
            if (!m_editable || m_serverId.isEmpty() || name.trimmed().isEmpty()) return;
            QString problem;
            const auto info = ServerRegistry::readMeta(m_serverId, &problem);
            if (!problem.isEmpty()) {
                InlineMessage::information(m_owner.m_ui->overlay(), MainWindow::tr("服务端名称"),
                                           MainWindow::tr("无法读取服务端记录：%1").arg(problem));
                refreshIdentity();
                return;
            }
            if (info.name == name.trimmed()) return;
            if (warnIfWorldLocked(m_owner.m_ui->overlay(), m_serverId)) {
                refreshIdentity();
                return;
            }
            auto updated = info;
            updated.name = name.trimmed();
            if (!ServerRegistry::writeMeta(m_serverId, updated, &problem)) {
                InlineMessage::information(m_owner.m_ui->overlay(), MainWindow::tr("服务端名称"),
                                           MainWindow::tr("无法保存服务端名称：%1").arg(problem));
                refreshIdentity();
                return;
            }
            m_owner.refreshServerList();
            refreshIdentity();
        });
        connect(m_page, &ServerSettingsPage::serverIconChangeRequested, this, [this, refreshIdentity] {
            if (!m_editable || m_serverId.isEmpty()) return;
            const QString id = m_serverId;
            const QString root = ServerRegistry::workingDirectory(id);
            const QString source = QFileDialog::getOpenFileName(
                m_page, MainWindow::tr("更改服务端图标"), QString(),
                MainWindow::tr("图片 (*.png *.jpg *.jpeg *.webp)"));
            if (source.isEmpty() || !m_editable || id != m_serverId ||
                QDir(root) != QDir(ServerRegistry::workingDirectory(id)) ||
                warnIfWorldLocked(m_owner.m_ui->overlay(), id)) return;
            QImage image(source);
            if (image.isNull()) {
                InlineMessage::information(m_owner.m_ui->overlay(), MainWindow::tr("更改服务端图标"),
                                           MainWindow::tr("无法读取这张图片。"));
                return;
            }
            if (image.width() > 512 || image.height() > 512)
                image = image.scaled(512, 512, Qt::KeepAspectRatio, Qt::SmoothTransformation);
            QString problem;
            if (!ServerWriteGuard::acquireFileInDirectory(id, root, QStringLiteral("icon.png"), &problem)) {
                InlineMessage::warning(m_owner.m_ui->overlay(), MainWindow::tr("更改服务端图标"), problem);
                return;
            }
            const QString target = QDir(root).filePath(QStringLiteral("icon.png"));
            QSaveFile file(target);
            if (!file.open(QIODevice::WriteOnly) || !image.save(&file, "PNG") || !file.commit()) {
                InlineMessage::information(m_owner.m_ui->overlay(), MainWindow::tr("更改服务端图标"),
                                           MainWindow::tr("无法写入图标文件。"));
                return;
            }
            m_owner.refreshServerList();
            refreshIdentity();
        });
        connect(m_page, &ServerSettingsPage::saveRequested, this, [this] { save(); });
        connect(m_page, &ServerSettingsPage::startRequested, this, [this] {
            if (!m_page || !m_editable || m_serverId.isEmpty() || m_page->launchSettingsChanged() || m_page->rawEdited() ||
                !m_page->changedOnly().isEmpty()) return;
            if (m_page->worldEditor()->isDirty()) {
                InlineMessage::information(m_owner.m_ui->overlay(), m_page->windowTitle(),
                                           MainWindow::tr("请先保存或放弃存档修改。"));
                return;
            }
            m_owner.activateServerRow(m_serverId);
        });
        connect(m_page, &ServerSettingsPage::stopRequested, this, [this] { m_owner.m_serverRun->stop(m_serverId); });
        connect(m_page, &ServerSettingsPage::companionClientRequested, this, [this] {
            m_owner.createCompanion(m_serverId, false);
        });
        connect(m_page, &ServerSettingsPage::openDirectoryRequested, this, [this] {
            if (!m_serverId.isEmpty())
                QDesktopServices::openUrl(QUrl::fromLocalFile(ServerRegistry::describe(m_serverId).dirPath));
        });
        connect(m_page, &ServerSettingsPage::consoleRequested, this, [this] {
            if (!m_serverId.isEmpty()) m_owner.openServerConsole(m_serverId);
        });
        auto *worldEditor = m_page->worldEditor();
        connect(m_page, &ServerSettingsPage::worldChanged, this, [this, worldEditor] {
            const QString previous = QFileInfo(m_worldEditorDir).fileName();
            if (!m_editable || (worldEditor->isDirty() && selectedWorld() != previous &&
                !InlineMessage::question(m_owner.m_ui->overlay(), MainWindow::tr("放弃存档修改？"),
                    MainWindow::tr("切换世界会放弃当前存档中未保存的修改。"),
                    MainWindowUI::serverSettingsRevertText(), MainWindow::tr("取消"), false, true))) {
                m_page->selectWorld(previous);
                return;
            }
            refreshWorlds();
            refreshWorldEditor();
        });
        connect(worldEditor, &WorldSettingsPage::saveRequested, this, [this] { saveWorldEditor(); });
        connect(worldEditor, &WorldSettingsPage::openFolderRequested, this, [this] {
            if (!m_worldEditorDir.isEmpty() && QFileInfo(m_worldEditorDir).isDir())
                QDesktopServices::openUrl(QUrl::fromLocalFile(m_worldEditorDir));
        });
        connect(worldEditor, &WorldSettingsPage::fileEditingRequested, this, [this, worldEditor](bool open) {
            if (open && (!m_editable || !InlineMessage::question(m_owner.m_ui->overlay(),
                    MainWindow::tr("修改存档文件"),
                    MainWindow::tr("保存前会备份 level.dat。服务端启动后会按服务端配置应用相应的规则。"),
                    MainWindow::tr("继续"), MainWindow::tr("取消"), false))) {
                worldEditor->setFileEditingOpen(false);
            }
        });
        connect(m_page, &ServerSettingsPage::activateWorldRequested, this, [this] {
            if (!m_editable || selectedWorld().isEmpty()) return;
            m_page->setFieldValue(QStringLiteral("level-name"), selectedWorld());
            refreshWorlds();
        });
        connect(m_page, &ServerSettingsPage::refreshLogRequested, this, [this] { refreshLogs(); });
        connect(m_page, &ServerSettingsPage::exportLogRequested, this, &ServerSettingsPageController::exportLog);
        connect(m_page, &ServerSettingsPage::migrationRequested, this, [this] { exportMigration(); });
        connect(m_page, &ServerSettingsPage::migrationImportRequested, this, [this] { importMigration(); });
        connect(m_page, &ServerSettingsPage::addWorldRequested, this, &ServerSettingsPageController::addWorld);
        connect(m_page, &ServerSettingsPage::upgradeRequested, this, [this] { createUpgradeCopy(); });
        connect(m_page, &ServerSettingsPage::revertRequested, this, [this] { revert(); });
        connect(m_page, &ServerSettingsPage::backupNowRequested, this, [this] {
            if (m_owner.m_serverSettingsController->hasSplitDimensions(m_serverId, selectedWorld())) {
                exportMigration();
            } else m_owner.backupServerWorld(m_serverId);
        });
        connect(m_page, &ServerSettingsPage::restoreBackupRequested, this,
                [this](const QString &zipPath) {
                    m_owner.restoreServerWorldBackup(m_serverId, zipPath);
                });
        connect(m_page, &ServerSettingsPage::deleteBackupRequested, this,
                [this](const QString &zipPath) { m_owner.deleteServerBackup(zipPath); });
        connect(m_page, &ServerSettingsPage::openBackupFolderRequested, this,
                [this] { m_owner.openBackupFolder(BackupFiles::Kind::World); });
        connect(m_page, &ServerSettingsPage::recheckRequested, this, [this] { runCheck(); });
        connect(m_page, &ServerSettingsPage::actionRequested, this,
                [this](const QString &token) { m_owner.runServerCheckAction(token); });
        // 玩家名单：换一份名单就地重摆；加 / 移除由主窗口那一层问话、写盘。
        connect(m_page, &ServerSettingsPage::playerListChanged, this,
                [this](int) { m_owner.refreshServerPlayers(); });
        connect(m_page, &ServerSettingsPage::playerAddRequested, this,
                [this] { m_owner.addServerPlayer(); });
        connect(m_page, &ServerSettingsPage::playerRemoveRequested, this,
                [this](const QString &identity) { m_owner.removeServerPlayer(identity); });
        // 资源包那一颗：选本地 zip、算 SHA-1。
        connect(m_page, &ServerSettingsPage::resourcePackPickRequested, this,
                [this] { m_owner.pickServerResourcePack(); });
        // 内容那一页：换类就地重摆；加 / 启用禁用 / 打开文件夹 / 刷新由主窗口那一层做。
        connect(m_page, &ServerSettingsPage::contentKindChanged, this,
                [this](int) { m_owner.refreshServerContent(); });
        connect(m_page, &ServerSettingsPage::contentAddRequested, this,
                [this] { m_owner.addServerContent(); });
        connect(m_page, &ServerSettingsPage::contentFilesDropped, this,
                [this](const QStringList &paths) { ServerManagementActions::addServerContentFiles(&m_owner, paths); });
        connect(m_page, &ServerSettingsPage::contentOpenFolderRequested, this,
                [this] { m_owner.openServerContentFolder(); });
        connect(m_page, &ServerSettingsPage::contentFileToggleRequested, this,
                [this](const QString &path) { m_owner.toggleServerContentFile(path); });
        connect(m_page, &ServerSettingsPage::contentFileDeleteRequested, this,
                [this](const QString &path) { m_owner.deleteServerContentFile(path); });
        if (auto *files = m_page->contentFilesPage()) {
            connect(files, &InstanceFilesPage::batchToggleRequested, this,
                    [this](const QStringList &paths, bool disable) {
                        m_owner.changeServerContentFiles(paths, disable
                            ? MainWindow::ServerFileAction::Disable : MainWindow::ServerFileAction::Enable);
                    });
            connect(files, &InstanceFilesPage::batchDeleteRequested, this, [this](const QStringList &paths) {
                m_owner.changeServerContentFiles(paths, MainWindow::ServerFileAction::Trash);
            });
            connect(files, &InstanceFilesPage::batchUpdateRequested, this, [this](const QStringList &paths) {
                const QString id = m_serverId;
                const QString folder = m_owner.serverContentFolder();
                const auto canUpdate = [&] {
                    return !id.isEmpty() && isShowing(id) && m_editable && !folder.isEmpty()
                        && folder == m_owner.serverContentFolder()
                        && m_page->contentKind() == int(ServerContent::Kind::Mods)
                        && !m_owner.m_serverRun->fileBusy(id) && !m_owner.m_serverRun->isStarting(id)
                        && !warnIfWorldLocked(m_owner.m_ui->overlay(), id);
                };
                if (!canUpdate()) return;
                const QString key = QStringLiteral("server:") + id;
                const auto targets = m_owner.m_instanceUpdateTargets.value(key);
                QStringList selected, lines;
                QHash<QString, FileHash::Stamp> stamps;
                for (const auto &path : paths) {
                    const QFileInfo info(path);
                    const auto version = targets.value(path);
                    const auto *file = version.primaryFile();
                    if (!file || !info.isFile() || info.isSymLink() || info.isJunction()
                        || info.absolutePath() != QDir(folder).absolutePath()
                        || !ServerContent::isContentFileName(ServerContent::Kind::Mods, info.fileName())
                        || ServerContent::isDisabledName(info.fileName()) || selected.contains(path)) continue;
                    stamps.insert(path, FileHash::stampOf(path));
                    selected.append(path);
                    lines.append(QStringLiteral("%1 → %2").arg(info.fileName(), version.versionNumber));
                }
                if (selected.isEmpty()) {
                    m_owner.checkServerModUpdates(id);
                    return;
                }
                if (!InlineMessage::question(m_owner.m_ui->overlay(), MainWindow::tr("更新服务端模组"),
                        MainWindow::tr("更新「%1」的 %2 个模组？请确认新版本所需的前置已安装。\n\n%3")
                            .arg(id).arg(selected.size()).arg(lines.join(QLatin1Char('\n'))),
                        MainWindow::tr("更新"), MainWindow::tr("取消"), false) || !canUpdate()) return;
                const auto current = m_owner.m_instanceUpdateTargets.value(key);
                for (const auto &path : selected) {
                    const auto now = current.value(path);
                    const auto before = targets.value(path);
                    if (now.id != before.id || !now.primaryFile()
                        || now.primaryFile()->sha1 != before.primaryFile()->sha1
                        || now.primaryFile()->size != before.primaryFile()->size
                        || !FileHash::sameStamp(stamps.value(path), FileHash::stampOf(path))) {
                        InlineMessage::warning(m_owner.m_ui->overlay(), MainWindow::tr("更新清单已变化"),
                            MainWindow::tr("检测结果或本地文件在确认期间发生变化，请重新查看清单。"));
                        return;
                    }
                }
                m_owner.updateInstanceFiles(key, QStringLiteral("mod"), selected, false);
            });
        }
        connect(m_page, &ServerSettingsPage::contentFileActivateRequested, this,
                [this](const QString &path) { m_owner.showServerContentFileInfo(path); });
        // 「踢出…」：送一条 kick 命令进正在跑的服务端（必须走控制台、回显结果）。
        connect(m_page, &ServerSettingsPage::playerKickRequested, this,
                [this](const QString &name) { m_owner.kickServerPlayer(name); });
        // 收页钩子（见 `OverlayHost::pageClosed()`）：这一页收掉之后"说的是谁"就没意义了
        // （同控制台那一页）；以前靠 `execPage()` 返回之后那一句清，现在开页不等它了。
        connect(overlay, &OverlayHost::pageClosed, this, [this](QWidget *page) {
            if (page == m_page) {
                ++m_checkGeneration;
                ++m_logGeneration;
                m_page->setLogChoices({}, {});
                m_page->setLogText({});
                m_serverId.clear();
                if (m_upgradePicker) m_upgradePicker->resetUpgrade({}, {});
            }
        });
    }
    m_serverId = serverId;
    m_worldEditorDir.clear();
    m_worldSourceHash.clear();
    m_page->worldEditor()->setUnreadable({}, {});
    m_page->setSection(ServerSettingsPage::Section::Overview);
    m_page->setWorlds({}, {}, {});
    m_page->setCheckRows({});
    m_page->setCheckSummary({});
    refresh();
    const auto info = ServerRegistry::readMeta(serverId);
    // 头部和体检用的是 `ServerRegistry::describe()` 扫出来的事实（目录里能认出来的类型 /
    // 版本也算）；升级页原来只读原始 meta，迁移进来、没有 meta 的服务端因此拿不到加载器
    // token，版本列表永远停在空白。这里统一用扫盘后的那一份，meta 只补 Java/内存等设置。
    const ServerRegistry::Entry entry = ServerRegistry::describe(serverId);
    const QString upgradeGame = entry.gameVersion.isEmpty() ? info.gameVersion : entry.gameVersion;
    const QString upgradeLoader = entry.loaderVersion.isEmpty() ? info.loaderVersion : entry.loaderVersion;
    const QString upgradeBuild = entry.buildId.isEmpty() ? info.buildId : entry.buildId;
    m_page->setJavaRuntimeChoices({});
    const auto plan = ServerWorkspaceController::launchPlan(serverId);
    const auto usage = SystemMemory::read();
    const int autoMb = GlobalJavaSettings::suggestXmxMb(usage.totalMb,
        usage.totalMb > 0 ? usage.availableMb : -1, m_owner.countServerMods(entry.dirPath));
    m_page->setLaunchDefaults(int(plan.maximumHeapBytes >> 20), m_owner.m_javaSettings->xmx(),
        m_owner.m_javaSettings->autoMemory(),
        m_owner.m_settings->serverConsoleStyle() == ServerConsoleStyle::SystemNative, autoMb);
    m_page->setGlobalJava(m_owner.m_javaSettings->javaPath(), m_owner.m_javaSettings->autoSelectJava());
    m_page->setLaunchSettings({info.javaPath, info.memoryMb, info.jvmArguments, info.nativeConsole, info.autoJava,
                               info.autoMemory, info.builtinConsole});
    m_page->setPlayerList(0);
    if (!m_upgradePicker) m_upgradePicker = new ServerVersionPicker(m_page, m_owner.m_versionManager);
    const auto defaultTargets = m_owner.m_versionManager->upgradeGameVersions({upgradeGame}, false);
    const QString defaultTarget = defaultTargets.value(0);
    m_upgradePicker->resetUpgrade(ServerInstall::flavorToken(entry.flavor), defaultTarget);
    m_page->setUpgradeFields(defaultTarget, defaultTarget.isEmpty() ? QString() : upgradeLoader,
                             info.installerVersion, defaultTarget.isEmpty() ? QString() : upgradeBuild,
                             entry.installed && !upgradeGame.isEmpty());

    // 开页要说清 `ownerTab`、并且**先切过去**（见 `OverlayHost::showPage` 那段）：这一页
    // 是从服务端列表上开出来的，那一位就是"实例"这一颗。
    const int instancesTab = MainWindowUI::instancesTabIndex();
    if (QTabWidget *tabs = m_owner.m_ui->getTabWidget()) {
        if (instancesTab >= 0 && instancesTab < tabs->count()) {
            tabs->setCurrentIndex(instancesTab);
        }
    }
    // 非阻塞开页（见 `OverlayHost::showPage()`）：这一页后面没有一行代码要等它收掉，
    // 收尾（清 `m_serverId`）在上面那条钩子上。
    if (!overlay->showPage(m_page, ServerSettingsPage::windowTitle(), instancesTab)) {
        // 摆不上（这一层刚被别人占上）：这一页说的服务端当场作废，留一句日志。
        m_serverId.clear();
        m_owner.appendLog(MainWindow::tr("无法打开服务器设置页：界面已被另一页占用。"));
    }
}

void ServerSettingsPageController::refreshIfShowing(const QString &serverId) {
    if (isShowing(serverId)) {
        applyRunState(m_page, serverId);
        refreshWorlds();
        if (m_page->section() == ServerSettingsPage::Section::Backups && !m_page->worldEditor()->isDirty())
            refreshWorldEditor(true);
    }
}

void ServerSettingsPageController::refreshRunStateIfShowing(const QString &serverId) {
    if (!isShowing(serverId)) {
        return;
    }
    const bool wasEditable = m_editable;
    applyRunState(m_page, serverId);
    if (!wasEditable && m_editable && m_page->section() == ServerSettingsPage::Section::Backups &&
        !m_page->worldEditor()->isDirty()) refreshWorldEditor(true);
    using Section = ServerSettingsPage::Section;
    if (m_page->section() == Section::Check) runCheck();
    if (m_page->section() == Section::Players) m_owner.refreshServerPlayers();
    if (m_page->section() == Section::Content) m_owner.refreshServerContent();
    updateSaveState();
}

void ServerSettingsPageController::applyRunState(ServerSettingsPage *page,
                                                 const QString &serverId) {
    const ServerRun::ServerProcess *process = m_owner.m_serverWorkspace->process(serverId);
    const bool running = process != nullptr && process->isRunning();
    if (!running && m_owner.m_serverWorkspace->isExternalRunning(serverId)) {
        const QString status = MainWindow::tr("外部运行");
        const QString reason = MainWindow::tr("此服务端由外部程序运行，请先在原控制台停服。");
        m_editable = false;
        page->setStatusText(status);
        page->setRunButtons(false, false, status, reason, true);
        page->setEditable(false, reason);
        return;
    }
    const bool stopping = process && process->status() == ServerModel::Status::Stopping;
    const bool starting = !stopping && (m_owner.m_serverRun->isStarting(serverId) ||
        (process && process->status() == ServerModel::Status::Starting));
    m_editable = !starting && !running && !m_owner.m_serverRun->fileBusy(serverId);
    // 顶上只写状态本身（"运行中"）；"为什么改不了"由下面那行只读说明讲，不再重复一遍。
    const auto status = starting && !running ? ServerModel::Status::Starting
        : process ? process->status() : ServerModel::Status::Stopped;
    page->setStatusText(ServerModel::statusName(status));
    QString idleAction;
    QString idleToolTip;
    if (starting) {
        idleAction = ServerModel::statusName(ServerModel::Status::Starting);
    } else if (!running) {
        const auto entry = ServerRegistry::describe(serverId);
        if (!entry.launchJarProblem.isEmpty()) {
            idleAction = MainWindow::tr("查看详情");
            idleToolTip = entry.launchJarProblem;
        } else if (!entry.installed) {
            idleAction = MainWindowUI::serverRepairText();
            idleToolTip = entry.note;
        }
    }
    page->setRunButtons(running && !starting, status == ServerModel::Status::Stopping, idleAction, idleToolTip);
    page->setEditable(m_editable, starting || running ? MainWindowUI::serverSettingsRunningNote()
        : !m_editable ? MainWindow::tr("正在处理服务端文件。") : QString());
}

void ServerSettingsPageController::refresh() {
    ServerSettingsPage *page = m_page;
    const QString serverId = m_serverId;
    if (page == nullptr || serverId.isEmpty()) {
        return;
    }
    const ServerRegistry::Entry entry = ServerRegistry::describe(serverId);
    QString identity = ServerInstall::flavorName(entry.flavor);
    if (!entry.gameVersion.isEmpty()) identity += QStringLiteral(" · Minecraft ") + entry.gameVersion;
    if (!entry.loaderVersion.isEmpty()) identity += QStringLiteral(" · ") + entry.loaderVersion;
    page->setServerIdentity(entry.name.isEmpty() ? serverId : entry.name,
                            serverHeaderIcon(serverId, entry.iconPath), identity);
    using Flavor = ServerInstall::Flavor;
    page->setContentCapabilities(entry.flavor == Flavor::Fabric || entry.flavor == Flavor::Forge ||
        entry.flavor == Flavor::NeoForge || entry.flavor == Flavor::Quilt,
        entry.flavor == Flavor::Paper || entry.flavor == Flavor::Purpur || entry.flavor == Flavor::Spigot);

    // 在跑的时候整页只读（见 .hpp 里那段：它退出时会把自己内存里那份写回盘上）。
    applyRunState(page, serverId);

    // ---------- ① 常用设置 + ② 原始文本 ----------
    //
    // 两样**一起**摆：表单里那几格是叠在原文上的补丁，所以"原文"和"基线"必须是同一份
    // 盘上读出来的东西（`setValues()` 自己就把基线重设到刚摆进去的那一份）。
    const QString raw = m_owner.m_serverSettingsController->readRaw(serverId);
    const ServerModel::Properties properties = ServerModel::parseProperties(raw);
    auto property = [&properties](const QString &key) {
        const auto *field = ServerPropertiesForm::fieldFor(key);
        return field ? ServerPropertiesForm::valueOf(properties, *field) : properties.value(key);
    };
    const QString startup = m_owner.serverWorldName(serverId);
    QList<QPair<QString, QString>> facts{
        {MainWindow::tr("服务端类型"), ServerInstall::flavorName(entry.flavor)},
        {MainWindow::tr("启动世界"), startup},
        {MainWindow::tr("最大玩家数"), property(QStringLiteral("max-players"))},
        {MainWindow::tr("服务端目录"), QDir::toNativeSeparators(entry.dirPath)}
    };
    if (!entry.launchJar.isEmpty()) facts.append({MainWindow::tr("启动 JAR"), entry.launchJar});
    if (!entry.startScript.isEmpty()) {
        facts.append({MainWindow::tr("启动脚本"), entry.startScript});
        if (!entry.startScriptArgs.java.isEmpty()) {
            facts.append({MainWindow::tr("脚本中的 Java 路径（仅供参考）"),
                          QDir::toNativeSeparators(entry.startScriptArgs.java)});
        }
    } else if (!entry.startScriptProblem.isEmpty()) {
        facts.append({MainWindow::tr("启动脚本"), entry.startScriptProblem});
    }
    page->setOverview(facts);
    m_propertiesGameVersion = entry.gameVersion;
    refreshForm(properties);
    page->setRawText(raw);
    // 尚未浏览世界时，数据包页仍需知道默认目标。进入世界页才列目录、查备份和读 level.dat。
    if (page->section() == ServerSettingsPage::Section::Backups || !m_worldEditorDir.isEmpty())
        refreshWorlds();
    else
        page->setWorlds(startup.isEmpty() ? QStringList{} : QStringList{startup}, startup, startup);
    if (page->section() == ServerSettingsPage::Section::Check) runCheck();
    updateSaveState();
}

void ServerSettingsPageController::refreshForm(const ServerModel::Properties &properties) {
    QList<ServerSettingsPage::FieldView> views;
    const auto fields = ServerPropertiesForm::fieldsFor(properties, m_propertiesGameVersion);
    auto values = ServerPropertiesForm::valuesOf(properties, fields);
    for (const ServerPropertiesForm::Field &field : fields) {
        ServerSettingsPage::FieldView view;
        view.key = field.key;
        view.label = field.label;
        view.hint = field.hint;
        switch (field.kind) {
        case ServerPropertiesForm::Kind::Text:
            view.kind = ServerSettingsPage::Kind::Text;
            break;
        case ServerPropertiesForm::Kind::Number:
            view.kind = ServerSettingsPage::Kind::Number;
            break;
        case ServerPropertiesForm::Kind::Switch:
            view.kind = ServerSettingsPage::Kind::Switch;
            break;
        case ServerPropertiesForm::Kind::Choice:
            view.kind = ServerSettingsPage::Kind::Choice;
            break;
        }
        view.min = field.min;
        view.max = field.max;
        // 哪一行要挂"游戏里长什么样"的预览、哪一行旁边摆「选择本地 zip…」，都由字段表
        // 说了算（目前分别是 `motd` 与 `resource-pack-sha1`）。
        view.preview = field.preview;
        view.zipPick = field.zipPick;
        for (const ServerPropertiesForm::Choice &choice : field.choices) {
            view.choiceTokens.append(choice.token);
            view.choiceNames.append(choice.name);
        }
        views.append(view);
    }
    for (const QString &key : ServerPropertiesForm::extraKeys(properties)) {
        const QString value = properties.value(key);
        ServerSettingsPage::FieldView field;
        field.key = key;
        field.label = key;
        field.extra = true;
        field.secret = key.contains(QStringLiteral("password"), Qt::CaseInsensitive) ||
            key.contains(QStringLiteral("secret"), Qt::CaseInsensitive) ||
            key.contains(QStringLiteral("token"), Qt::CaseInsensitive) ||
            key.compare(QStringLiteral("text-filtering-config"), Qt::CaseInsensitive) == 0;
        if (const auto *known = ServerPropertiesForm::extraFieldFor(key)) {
            field.label = known->label;
            field.hint = known->hint;
            if (known->isSwitch && (value.compare(QStringLiteral("true"), Qt::CaseInsensitive) == 0 ||
                                    value.compare(QStringLiteral("false"), Qt::CaseInsensitive) == 0))
                field.kind = ServerSettingsPage::Kind::Switch;
        }
        if (!field.secret && (value.contains(QLatin1Char('\n')) || value.contains(QLatin1Char('\r')) || value.size() > 1000))
            field.kind = ServerSettingsPage::Kind::Multiline;
        views.append(field);
        values.append({key, value});
    }
    m_page->setFields(views);
    m_page->setValues(values);
}

QString ServerSettingsPageController::selectedWorld() const {
    return m_page && !m_serverId.isEmpty() ? m_page->selectedWorld() : QString();
}

void ServerSettingsPageController::refreshWorldEditor(bool force) {
    if (!m_page || m_serverId.isEmpty()) return;
    auto *editor = m_page->worldEditor();
    const QString world = selectedWorld();
    const QString root = ServerRegistry::workingDirectory(m_serverId);
    const QString path = world.isEmpty() ? QString() : QDir(root).filePath(world);
    if (!force && !path.isEmpty() && path == m_worldEditorDir) return;
    m_worldEditorDir = path;
    m_worldSourceHash.clear();
    if (path.isEmpty() || !RestoreJournal::ordinaryPath(root, WorldFiles::levelDataPath(path))) {
        editor->setUnreadable(world, MainWindow::tr("请选择可访问的世界存档。"));
        return;
    }
    WorldFiles::LevelData data;
    QString problem;
    if (!WorldFiles::readLevelData(path, &data, &problem)) {
        editor->setUnreadable(world, problem);
        editor->setBackupAvailable(!m_page->selectedBackup().isEmpty());
        return;
    }
    m_worldSourceHash = data.sourceSha256;
    editor->setWorld(InstanceEditorController::worldViewOf(path, data));
    editor->setBackupAvailable(!m_owner.latestWorldBackup(path).isEmpty());
}

void ServerSettingsPageController::saveWorldEditor() {
    if (!m_page || !m_editable || m_serverId.isEmpty() || m_worldSourceHash.isEmpty()) return;
    const QString root = ServerRegistry::workingDirectory(m_serverId);
    const QString path = m_worldEditorDir;
    if (selectedWorld().isEmpty() || QDir(root).filePath(selectedWorld()) != path) return;
    auto *editor = m_page->worldEditor();
    if (!editor->isDirty()) return;
    QString problem;
    const auto fail = [this, &problem] {
        InlineMessage::warning(m_owner.m_ui->overlay(), MainWindow::tr("无法保存存档"), problem);
    };
    const auto *process = m_owner.m_serverWorkspace->process(m_serverId);
    if (m_owner.m_serverRun->isStarting(m_serverId) || (process && process->isRunning()))
        return;
    if (warnIfWorldLocked(m_owner.m_ui->overlay(), m_serverId)) return;
    if (!ServerWriteGuard::acquire(m_serverId, &problem) ||
        !RestoreJournal::ordinaryPath(root, WorldFiles::levelDataPath(path))) {
        if (problem.isEmpty()) problem = MainWindow::tr("存档路径已变更，请重新打开存档。");
        fail();
        return;
    }
    WorldFiles::LevelData data;
    if (!WorldFiles::readLevelData(path, &data, &problem)) { fail(); return; }
    if (data.sourceSha256 != m_worldSourceHash) {
        problem = MainWindow::tr("level.dat 在打开后已被修改。请重新打开存档后再编辑。");
        fail();
        return;
    }
    if (!InstanceEditorController::applyWorldEdits(data, editor->deltaFromOpened(), &problem) ||
        !m_owner.backupWorldLevelData(path, &problem) || !WorldFiles::writeLevelData(path, data, &problem)) {
        fail();
        return;
    }
    editor->markSaved();
    editor->setBackupAvailable(true);
    WorldFiles::LevelData saved;
    m_worldSourceHash = WorldFiles::readLevelData(path, &saved) ? saved.sourceSha256 : QByteArray();
}

void ServerSettingsPageController::addWorld() {
    const QString id = m_serverId;
    if (id.isEmpty() || !m_page || !m_editable) return;
    auto *overlay = m_owner.m_ui->overlay();
    const QString title = MainWindow::tr("添加世界");
    if (m_page->worldEditor()->isDirty() || m_page->rawEdited()) {
        InlineMessage::information(overlay, title, MainWindow::tr("请先保存或放弃修改。"));
        return;
    }
    const auto server = ServerRegistry::describe(id);
    const QString root = server.dirPath;
    const int choice = InlineMessage::ask(
        overlay, MessageKind::Information, title,
        MainWindow::tr("导入本地存档，或在下次启动服务端时生成新世界。"),
        {MainWindow::tr("导入本地存档"), MainWindow::tr("新建世界"), MainWindow::tr("取消")});
    if (choice < 0 || choice > 1) return;
    const bool importing = choice == 0;
    const QString source = importing
        ? QFileDialog::getExistingDirectory(&m_owner, MainWindow::tr("选择世界存档目录"))
        : QString();
    QByteArray confirmedLevel;
    if (importing && (source.isEmpty() || !confirmWorldImport(source, server.gameVersion, &confirmedLevel)))
        return;
    bool accepted = false;
    const QString name = InlineMessage::getText(
        overlay, title, MainWindow::tr("世界目录名"),
        importing ? QFileInfo(source).fileName() : QString(), &accepted).trimmed();
    if (!accepted || !isShowing(id) || !m_editable || m_owner.m_serverRun->fileBusy(id) ||
        root != ServerRegistry::describe(id).dirPath ||
        server.gameVersion != ServerRegistry::describe(id).gameVersion) return;
    auto *settings = m_owner.m_serverSettingsController;
    QString problem = settings->worldDestinationProblem(id, name);
    if (!problem.isEmpty()) {
        InlineMessage::warning(overlay, title, problem);
        return;
    }
    if (!importing) {
        if (settings->createWorld(id, name, &problem)) showAddedWorld(name, true);
        else InlineMessage::warning(overlay, title, problem);
        return;
    }

    const auto task = m_owner.beginTask(Tasks::TaskKind::Other, MainWindow::tr("导入本地存档"), id, {});
    m_owner.m_serverRun->setFileBusy(id, true);
    refreshRunStateIfShowing(id);
    auto *watcher = new QFutureWatcher<QString>(this);
    connect(watcher, &QFutureWatcher<QString>::finished, this, [this, watcher, task, id, root, name] {
        const QString problem = watcher->result();
        watcher->deleteLater();
        m_owner.m_serverRun->setFileBusy(id, false);
        refreshRunStateIfShowing(id);
        m_owner.finishTask(task, problem.isEmpty(), problem);
        if (!isShowing(id) || root != ServerRegistry::describe(id).dirPath) return;
        if (problem.isEmpty()) showAddedWorld(name, false);
        else InlineMessage::warning(m_owner.m_ui->overlay(), MainWindow::tr("添加世界"), problem);
    });
    watcher->setFuture(QtConcurrent::run([root, source, name, confirmedLevel] {
        QTemporaryDir stage(QDir(root).filePath(QStringLiteral(".wtfml-world-import-XXXXXX")));
        if (!stage.isValid()) return stage.errorString();
        WorldFiles::ImportOptions options;
        options.stagingDir = stage.path();
        options.expectedLevelSha256 = confirmedLevel;
        const auto result = WorldFiles::importWorld(source, root, name, options);
        return result.ok ? QString() : result.problem;
    }));
}

bool ServerSettingsPageController::confirmWorldImport(const QString &source,
                                                       const QString &targetVersion,
                                                       QByteArray *confirmedLevel) {
    auto *overlay = m_owner.m_ui->overlay();
    const QString title = MainWindow::tr("导入本地存档");
    WorldFiles::LevelData data;
    QString problem;
    if (!RestoreJournal::ordinaryPath(source, WorldFiles::levelDataPath(source)) ||
        !WorldFiles::readLevelData(source, &data, &problem)) {
        InlineMessage::warning(overlay, title,
            problem.isEmpty() ? MainWindow::tr("无法读取此世界的 level.dat。") : problem);
        return false;
    }
    *confirmedLevel = data.sourceSha256;
    using Relation = WorldFiles::VersionRelation;
    const auto relation = WorldFiles::compareGameVersions(
        data.info.versionName, targetVersion, m_owner.m_versionManager->availableVersions());
    if (relation == Relation::Same) return true;

    const QString unknown = MainWindow::tr("未知");
    const QString from = !data.info.versionName.isEmpty() ? data.info.versionName
        : data.info.hasDataVersion ? MainWindow::tr("存档格式 %1").arg(data.info.dataVersion) : unknown;
    const QString versions = MainWindow::tr("存档版本：%1。服务端版本：%2。")
        .arg(from, targetVersion.isEmpty() ? unknown : targetVersion);
    const QString detail = relation == Relation::Downgrade
        ? MainWindow::tr("用较旧版本打开存档可能造成区块、实体或物品丢失，甚至损坏存档。仅导入副本。")
        : relation == Relation::Upgrade
            ? MainWindow::tr("新版服务端首次启动此世界时会升级副本，升级后可能无法用旧版打开。")
            : MainWindow::tr("无法确认版本兼容性。若目标版本较低，启动时可能损坏存档副本。");
    return InlineMessage::ask(
        overlay, relation == Relation::Upgrade ? MessageKind::Information : MessageKind::Warning,
        title, versions + QLatin1Char('\n') + detail,
        {MainWindow::tr("导入副本"), MainWindow::tr("取消")}, 1) == 0;
}

void ServerSettingsPageController::showAddedWorld(const QString &name, bool setStartup) {
    if (setStartup) m_page->setFieldValue(QStringLiteral("level-name"), name);
    refreshWorlds();
    m_page->selectWorld(name);
    refreshWorlds();
    refreshWorldEditor(true);
    updateSaveState();
}

void ServerSettingsPageController::refreshWorlds() {
    if (!m_page || m_serverId.isEmpty()) return;
    auto *page = m_page;
    const QString serverId = m_serverId;
    const QDir dir(ServerRegistry::describe(serverId).dirPath);
    QString startup;
    for (const auto &entry : page->values()) {
        if (entry.first == QStringLiteral("level-name")) { startup = entry.second; break; }
    }
    QStringList worlds = m_owner.m_serverSettingsController->worlds(serverId);
    const QString saved = m_owner.serverWorldName(serverId);
    if (!saved.isEmpty() && !worlds.contains(saved)) worlds.prepend(saved);
    page->setWorlds(worlds, page->selectedWorld(), saved, startup == saved ? QString() : startup);
    const QString worldName = page->selectedWorld();
    const QString worldDir = worldName.isEmpty() ? QString() : dir.filePath(worldName);
    const QString backupDir = BackupFiles::backupDir(BackupFiles::Kind::World);
    QList<ServerSettingsPage::BackupRow> rows;
    if (!worldName.isEmpty()) {
        const QString prefix = BackupFiles::backupFilePrefix(serverId + QLatin1Char('-') + worldName);
        const QFileInfoList entries = QDir(backupDir).entryInfoList(
            QStringList{QStringLiteral("*.zip")}, QDir::Files, QDir::Name | QDir::Reversed);
        QStringList matching;
        for (const QFileInfo &info : entries) {
            if (BackupFiles::matchesBackupPrefix(info.fileName(), prefix)) {
                matching.append(info.absoluteFilePath());
            }
        }
        // 不能直接按整名字典序倒排（`QDir::Name | QDir::Reversed`）：自动留的
        // 安全快照名字里多一段记号（`before-restore-`），按整名字典序会把它们排到最新的常规
        // 备份前面，这一列"最新在上面"就不成立了。和挑备份那一段同一个出处。
        matching = BackupFiles::sortBackupsNewestFirst(matching, prefix);
        for (const QString &path : std::as_const(matching)) {
            const QFileInfo info(path);
            ServerSettingsPage::BackupRow row;
            row.path = info.absoluteFilePath();
            row.when = info.lastModified().toString(QStringLiteral("yyyy-MM-dd HH:mm"));
            row.size = BackupFiles::sizeText(info.size());
            row.safety = BackupFiles::nameIsSafety(info.fileName(), prefix);
            row.scope = row.safety ? MainWindow::tr("还原前的自动快照")
                                   : MainWindow::tr("此世界的整个文件夹");
            rows.append(row);
        }
    }
    page->setBackupRows(rows);
    page->setBackupNote(
        worldDir.isEmpty()
            ? MainWindow::tr("没有可选的世界存档。")
            : MainWindow::tr("世界目录：%1\n备份目录：%2")
                  .arg(QDir::toNativeSeparators(worldDir),
                       QDir::toNativeSeparators(backupDir)));
    page->setSplitWorldBackup(m_owner.m_serverSettingsController->hasSplitDimensions(serverId, worldName));

}

void ServerSettingsPageController::updateSaveState() {
    ServerSettingsPage *page = m_page;
    if (page == nullptr) {
        return;
    }
    if (!m_editable) {
        // 在跑的时候那句话由 `setEditable()` 那一句管（`refreshSaveBar()` 会拿它盖住）。
        page->setSaveState(false, MainWindowUI::serverSettingsRunningNote());
        return;
    }
    const int changed = page->changedOnly().size();
    const bool raw = page->rawEdited();
    if (changed > 0 && raw) {
        page->setSaveState(true, MainWindowUI::serverSettingsDirtyBothNote(changed));
    } else if (changed > 0) {
        page->setSaveState(true, MainWindowUI::serverSettingsDirtyFieldsNote(changed));
    } else if (raw) {
        page->setSaveState(true, MainWindowUI::serverSettingsDirtyRawNote());
    } else {
        page->setSaveState(false, MainWindowUI::serverSettingsCleanNote());
    }
}

void ServerSettingsPageController::mergeEdits(int fromSection, int toSection) {
    ServerSettingsPage *page = m_page;
    if (page == nullptr || m_serverId.isEmpty()) {
        return;
    }
    const int rawSection = static_cast<int>(ServerSettingsPage::Section::RawText);
    if (fromSection == toSection) return;
    if (toSection == static_cast<int>(ServerSettingsPage::Section::RawText)) {
        // **离开表单、去看原文**：把表单里改过的那几项先合进文本框 —— 用户马上要看的正是
        // "我改完之后这份文件长什么样"，这时候还摆着旧的那一份就是骗人（而且他很可能顺手
        // 就在这一页上接着改，两边不一致会丢改动）。
        //
        // 合的方式是"解析 → 叠补丁 → 吐回文本"——**和保存走的是同一条路**
        // （`save()` 前一半），所以"他在文本框里看到的那一份"和"按保存会写下去的那一份"
        // 是同一份，一个字节都不差。
        const ServerSettingsPage::Values edits = page->changedOnly();
        if (!edits.isEmpty()) {
            page->setRawText(
                m_owner.m_serverSettingsController->mergeIntoRaw(page->rawText(), edits, m_propertiesGameVersion));
            // 改动已并入原文，保存时不能把旧表单补丁再次覆盖到用户手写的配置上。
            page->markRawEdited();
            page->clearChanged();
        }
        return;
    }
    if (fromSection == rawSection) {
        // **回到表单**：按文本框里**现在**那一份重摆表单，并把基线重设到它 —— 用户在文本框
        // 里删了一行、改了一个值，切回来时就该看得见。
        //
        // NOTE: 这一步**只动表单和基线，不写盘**（保存还是那唯一一条写盘的路）。
        refreshForm(ServerModel::parseProperties(page->rawText()));
        updateSaveState();
    }
    // 「世界备份」「诊断」两页和这两样都不搭界，切过去什么都不用做。
}

void ServerSettingsPageController::save() {
    ServerSettingsPage *page = m_page;
    const QString serverId = m_serverId;
    if (page == nullptr || serverId.isEmpty() || !m_editable) {
        return;
    }
    // 启动参数与 server.properties 分别提交，各自成功后才重设基线，另一份失败可继续编辑。
    if (page->launchSettingsChanged()) {
        saveLaunchSettings();
        if (page->launchSettingsChanged()) return;
    }
    if (!page->rawEdited() && page->changedOnly().isEmpty()) {
        page->setSaveState(false, MainWindowUI::serverSettingsSavedNote());
        return;
    }
    const ServerSettingsController::SaveResult result = m_owner.m_serverSettingsController->save(
        serverId, page->rawText(), page->changedOnly());
    if (!result.rejected.isEmpty()) {
        // **整份都不写**（而不是"能写的那几项先写下去"）：写盘是一发原子的 `QSaveFile`，
        // 写一半再报错，用户看着的是"保存了"而盘上是半份 —— 宁可让他把那一格改对再来。
        InlineMessage::warning(
            m_owner.m_ui->overlay(), MainWindow::tr("部分设置项无法修改"),
            MainWindow::tr("以下设置值无效，未保存：\n%1\n\n请在表单或「原始文本」中更正后重新保存。")
                .arg(result.rejected.join(QStringLiteral("\n"))));
        return;
    }
    if (!result.ok) {
        InlineMessage::critical(m_owner.m_ui->overlay(), MainWindow::tr("无法保存"), result.problem);
        return;
    }
    m_owner.appendLog(MainWindow::tr("服务端 %1 的 server.properties 已保存（已修改 %2 项）。")
                          .arg(result.serverName)
                          .arg(result.changed));
    // 存完之后把这一页整个按**盘上那份新文件**重摆一遍（原文、表单基线、备份那一列、
    // 体检单都跟着换）—— 然后在那行小字上说明"刚刚存过"。
    refresh();
    page->setSaveState(false, MainWindowUI::serverSettingsSavedNote());
}

void ServerSettingsPageController::revert() {
    ServerSettingsPage *page = m_page;
    if (page == nullptr || m_serverId.isEmpty() || !m_editable) {
        return;
    }
    page->revertLaunchSettings();
    // 放弃改动 = 把这一页按盘上那一份重新摆一遍（原文、表单基线、保存带全回到开页那一刻）。
    // NOTE: 这一路**不碰盘**，所以什么都不用问。
    refresh();
    page->setSaveState(false, MainWindowUI::serverSettingsCleanNote());
}

void ServerSettingsPageController::refreshLogs() {
    if (!m_page || m_serverId.isEmpty()) return;
    const QString id = m_serverId;
    const auto entry = ServerRegistry::describe(id);
    const auto *process = m_owner.m_serverWorkspace->process(id);
    const QStringList console = process ? process->logLines() : QStringList{};
    const QString selected = m_page->selectedLog();
    const auto generation = ++m_logGeneration;
    m_page->setLogText(MainWindow::tr("正在读取日志…"));
    struct Preview {
        QStringList choices;
        QString selected;
        QString text;
        bool exportable = false;
    };
    auto *watcher = new QFutureWatcher<Preview>(this);
    connect(watcher, &QFutureWatcher<Preview>::finished, this, [this, watcher, id, generation] {
        watcher->deleteLater();
        if (!isShowing(id) || generation != m_logGeneration) return;
        const auto preview = watcher->result();
        m_page->setLogChoices(preview.choices, preview.selected);
        m_page->setLogText(preview.text.isEmpty() ? MainWindow::tr("暂无服务端日志。") : preview.text,
                           preview.exportable);
    });
    watcher->setFuture(QtConcurrent::run([id, root = entry.dirPath, name = entry.name, selected, console] {
        Preview preview;
        if (root.isEmpty()) return preview;
        const auto list = [&](const QString &subdir, const QStringList &filters) {
            const QDir dir(QDir(root).filePath(subdir));
            if (!RestoreJournal::ordinaryPath(root, dir.absolutePath())) return;
            const auto files = dir.entryInfoList(filters, QDir::Files | QDir::NoSymLinks, QDir::Time);
            for (const auto &file : files) {
                if (file.isFile() && !file.isJunction())
                    preview.choices.append(subdir + QLatin1Char('/') + file.fileName());
            }
        };
        list(QStringLiteral("logs"), {QStringLiteral("*.log"), QStringLiteral("*.log.gz"), QStringLiteral("*.txt")});
        list(QStringLiteral("crash-reports"), {QStringLiteral("*.txt")});
        const QString latest = QStringLiteral("logs/latest.log");
        const QString live = MainWindow::tr("最近的控制台输出");
        if (!console.isEmpty()) preview.choices.prepend(live);
        if (preview.choices.removeOne(latest)) preview.choices.prepend(latest);
        preview.selected = preview.choices.contains(selected) ? selected : preview.choices.value(0);
        if (preview.selected.isEmpty()) return preview;
        constexpr qint64 limit = 512 * 1024;
        QString text;
        if (preview.selected == live) {
            qsizetype first = console.size();
            qint64 bytes = 0;
            while (first > 0 && (bytes += console.at(first - 1).toUtf8().size() + 1) <= limit) --first;
            text = console.mid(first).join(QLatin1Char('\n'));
        } else {
            const QString path = QDir(root).filePath(preview.selected);
            if (!RestoreJournal::ordinaryPath(root, path)) return preview;
            const auto loaded = LogFileReader::load(path, limit, 64LL * 1024 * 1024);
            if (!loaded.ok) {
                preview.text = MainWindow::tr("无法读取此日志。请检查文件完整性及解压后大小是否超过 64 MiB。");
                return preview;
            }
            text = loaded.lines.join(QLatin1Char('\n'));
        }
        preview.text = DiagnosticRedaction::text(text, {id, name});
        preview.exportable = !preview.text.isEmpty();
        return preview;
    }));
}

void ServerSettingsPageController::exportLog(const QString &text) {
    if (m_serverId.isEmpty() || text.isEmpty()) return;
    const auto root = ServerRegistry::describe(m_serverId).dirPath;
    const auto path = QFileDialog::getSaveFileName(&m_owner, MainWindow::tr("导出服务端日志"),
        QStringLiteral("server-log.txt"), MainWindow::tr("文本文件 (*.txt *.log)"));
    if (path.isEmpty()) return;
    // 日志页只写出当前已脱敏的快照，不能覆盖正在记录的服务端文件。
    if (QFileInfo::exists(path) && InstanceFiles::pathIsSameOrInside(root, QFileInfo(path).canonicalFilePath())) {
        InlineMessage::warning(m_owner.m_ui->overlay(), MainWindow::tr("无法导出"),
                               MainWindow::tr("请另选文件，保留服务端目录中的原文件。"));
        return;
    }
    const auto bytes = text.toUtf8();
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size() || !file.commit())
        InlineMessage::warning(m_owner.m_ui->overlay(), MainWindow::tr("无法导出"), file.errorString());
}

void ServerSettingsPageController::saveLaunchSettings() {
    if (!m_page || !m_editable || m_serverId.isEmpty() || m_owner.m_serverRun->fileBusy(m_serverId)) return;
    if (warnIfWorldLocked(m_owner.m_ui->overlay(), m_serverId)) return;
    QString problem;
    auto info = ServerRegistry::readMeta(m_serverId, &problem);
    const auto settings = m_page->launchSettings();
    if (problem.isEmpty() && !settings.javaPath.isEmpty() && !QFileInfo(settings.javaPath).isExecutable()) {
        problem = MainWindow::tr("请选择有效的 Java 可执行文件。");
    }
    if (problem.isEmpty()) {
        info.javaPath = settings.javaPath;
        info.autoJava = settings.autoJava;
        info.nativeConsole = settings.nativeConsole;
        info.builtinConsole = settings.builtinConsole;
        info.autoMemory = settings.autoMemory;
        info.memoryMb = settings.memoryMb;
        info.jvmArguments = settings.jvmArguments;
        if (ServerRegistry::writeMeta(m_serverId, info, &problem)) {
            m_page->setLaunchSettings(settings);
            return;
        }
    }
    InlineMessage::warning(m_owner.m_ui->overlay(), MainWindow::tr("无法保存启动设置"), problem);
}

void ServerSettingsPageController::exportMigration() {
    const QString id = m_serverId;
    if (id.isEmpty() || !m_editable || m_owner.m_backupController->busy() || m_owner.m_serverRun->fileBusy(id)) return;
    const auto entry = ServerRegistry::describe(id);
    const QString root = ServerRegistry::rootDir();
    const QString path = QFileDialog::getSaveFileName(&m_owner, MainWindow::tr("导出服务端迁移包"),
        id + QStringLiteral(".zip"), MainWindow::tr("ZIP 归档 (*.zip)"), nullptr, QFileDialog::DontConfirmOverwrite);
    if (path.isEmpty()) return;
    QString problem;
    const QString output = QFileInfo(path).absoluteFilePath();
    const QString sourcePrefix = QDir(entry.dirPath).absolutePath() + QLatin1Char('/');
    if (warnIfWorldLocked(m_owner.m_ui->overlay(), id)) return;
    if (QFileInfo::exists(output) || output.startsWith(sourcePrefix, Qt::CaseInsensitive) ||
        root != ServerRegistry::rootDir() || !isShowing(id) || !m_editable || m_owner.m_backupController->busy() ||
        !ServerWriteGuard::acquire(id, &problem)) {
        InlineMessage::warning(m_owner.m_ui->overlay(), MainWindow::tr("无法导出迁移包"),
            problem.isEmpty() ? MainWindow::tr("请选择服务端目录之外的新文件。") : problem);
        return;
    }
    BackupFiles::Manifest manifest;
    manifest.kind = BackupFiles::Kind::Instance;
    manifest.complete = true;
    manifest.root = id;
    manifest.label = id;
    manifest.sourceInstanceId = QStringLiteral("server:") + id;
    manifest.sourceInstanceName = entry.name;
    manifest.gameVersion = entry.gameVersion;
    manifest.createdAt = QDateTime::currentDateTime();
    m_owner.m_backupController->startWrite(manifest, entry.dirPath, output,
        MainWindow::tr("导出服务端迁移包"), entry.dirPath, MainWindow::tr("迁移包已导出"), id,
        MainWindow::tr("迁移包导出失败"));
}

void ServerSettingsPageController::importMigration() {
    if (!m_editable || m_owner.m_backupController->busy()) return;
    const QString root = ServerRegistry::rootDir();
    const QString path = QFileDialog::getOpenFileName(&m_owner, MainWindow::tr("导入服务端迁移包"),
        {}, MainWindow::tr("ZIP 归档 (*.zip)"));
    if (path.isEmpty() || root != ServerRegistry::rootDir() || m_owner.m_backupController->busy()) return;
    QString problem;
    bool readable = false;
    const auto manifest = BackupFiles::readManifest(path, &readable, &problem);
    if (!readable || manifest.kind != BackupFiles::Kind::Instance || !manifest.complete ||
        manifest.sourceInstanceId != QStringLiteral("server:") + manifest.root) {
        InlineMessage::warning(m_owner.m_ui->overlay(), MainWindow::tr("无法导入迁移包"),
            readable ? MainWindow::tr("请选择由服务端设置导出的迁移包。") : problem);
        return;
    }
    if (!ServerWriteGuard::acquire(manifest.root, &problem) || !ServerRegistry::ensureRoot(&problem)) {
        InlineMessage::warning(m_owner.m_ui->overlay(), MainWindow::tr("无法导入迁移包"), problem);
        return;
    }
    m_owner.m_backupController->startRestore(path, root, MainWindow::tr("导入服务端迁移包"),
        QDir(root).filePath(manifest.root), MainWindow::tr("迁移包已导入"), manifest.root,
        MainWindow::tr("迁移包导入失败"), true);
}

void ServerSettingsPageController::createUpgradeCopy() {
    const QString id = m_serverId;
    if (!m_page || id.isEmpty() || !m_editable || m_copyingUpgrade ||
        m_owner.m_serverInstall->isRunning() || m_owner.m_serverRun->fileBusy(id)) return;
    if (warnIfWorldLocked(m_owner.m_ui->overlay(), id)) return;
    if (m_page->rawEdited() || !m_page->changedOnly().isEmpty() || m_page->launchSettingsChanged()) {
        InlineMessage::information(m_owner.m_ui->overlay(), m_page->windowTitle(),
                                   MainWindow::tr("请先保存或放弃修改。"));
        return;
    }
    const auto entry = ServerRegistry::describe(id);
    QString problem;
    auto info = ServerRegistry::readMeta(id, &problem);
    if (!problem.isEmpty() || !entry.installed) {
        if (problem.isEmpty()) problem = entry.note;
        InlineMessage::warning(m_owner.m_ui->overlay(), MainWindow::tr("无法创建升级副本"), problem);
        return;
    }
    if (!ServerWriteGuard::acquire(id, &problem)) {
        InlineMessage::warning(m_owner.m_ui->overlay(), MainWindow::tr("无法创建升级副本"), problem);
        return;
    }
    // 用户这次升级就是按当前能认出来的类型建的副本；把类型写实，不把"猜的"带进新服务端。
    info.flavor = entry.flavor;
    info.flavorKnown = true;
    ServerInstall::Request request;
    request.flavor = entry.flavor;
    request.gameVersion = m_page->upgradeVersion();
    request.loaderVersion = m_page->upgradeLoader();
    request.installerVersion = m_page->upgradeInstaller();
    request.buildId = m_page->upgradeBuild();
    const QRegularExpression versionToken(QStringLiteral("^[A-Za-z0-9][A-Za-z0-9_.+-]{0,127}$"));
    for (const QString &value : {request.gameVersion, request.loaderVersion, request.installerVersion, request.buildId}) {
        if (!value.isEmpty() && !versionToken.match(value).hasMatch()) {
            InlineMessage::warning(m_owner.m_ui->overlay(), MainWindow::tr("无法创建升级副本"),
                                   MainWindow::tr("版本号或构建号含有无效字符。"));
            return;
        }
    }
    const auto plan = ServerInstall::planFor(request);
    if (!plan.ok || !ServerInstallRun::flavorSupported(request.flavor)) {
        InlineMessage::warning(m_owner.m_ui->overlay(), MainWindow::tr("无法创建升级副本"),
            plan.ok ? ServerInstallRun::unsupportedReason(request.flavor) : plan.problem);
        return;
    }
    QString java;
    if (!m_owner.pickServerInstallerJava(request, &java)) return;
    const QString root = ServerRegistry::rootDir();
    const QString loader = ServerInstall::flavorToken(request.flavor);
    using Flavor = ServerInstall::Flavor;
    const bool checksMods = request.flavor == Flavor::Fabric || request.flavor == Flavor::Forge ||
                            request.flavor == Flavor::NeoForge || request.flavor == Flavor::Quilt;
    UpgradeAssessment::ServerModSelection selection;
    if (checksMods) {
        InstanceIconLookup::Options identity;
        identity.curseForgeApiKey = m_owner.m_settings->curseForgeApiKey();
        identity.modrinthApiBaseOverride = m_owner.m_settings->modrinthApiBaseOverride();
        identity.curseForgeApiBaseOverride = m_owner.m_settings->curseForgeApiBaseOverride();
        identity.cacheDir = AppPaths::instanceIconCacheDir();
        ResourceStore reviewStore;
        reviewStore.setCurseForgeApiKey(identity.curseForgeApiKey);
        reviewStore.setModrinthApiBaseOverride(identity.modrinthApiBaseOverride);
        reviewStore.setCurseForgeApiBaseOverride(identity.curseForgeApiBaseOverride);
        m_copyingUpgrade = true;
        selection = UpgradeAssessment::reviewServerMods(
            m_owner.m_ui->overlay(), &reviewStore, entry.dirPath, id, request.gameVersion,
            loader, request.loaderVersion, info.javaPath.isEmpty() ? java : info.javaPath, identity);
        m_copyingUpgrade = false;
        if (!selection.accepted || !isShowing(id) || !m_editable || root != ServerRegistry::rootDir() ||
            m_owner.m_serverInstall->isRunning() || m_owner.m_serverRun->fileBusy(id) ||
            warnIfWorldLocked(m_owner.m_ui->overlay(), id)) return;
        if (!ServerWriteGuard::acquire(id, &problem)) {
            InlineMessage::warning(m_owner.m_ui->overlay(), MainWindow::tr("无法创建升级副本"), problem);
            return;
        }
    }
    QString badFile;
    const auto references = UpgradeAssessment::replacementReferences(
        selection.replace, selection.replacements, nullptr, &badFile);
    if (!badFile.isEmpty()) {
        InlineMessage::warning(m_owner.m_ui->overlay(), MainWindow::tr("无法创建升级副本"),
                               MainWindow::tr("模组 %1 的替换信息不完整。").arg(badFile));
        return;
    }
    auto staging = std::make_shared<QTemporaryDir>(QDir(root).absoluteFilePath(QStringLiteral("../.wtfml-server-upgrade-XXXXXX")));
    if (!staging->isValid()) {
        InlineMessage::warning(m_owner.m_ui->overlay(), MainWindow::tr("无法创建升级副本"),
                               staging->errorString());
        return;
    }
    const QString candidate = QDir(staging->path()).filePath(QStringLiteral("server"));
    const QStringList worlds = m_owner.m_serverSettingsController->worlds(id);
    info.serverId.clear();
    info.name = MainWindow::tr("%1（%2 升级副本）").arg(entry.name, request.gameVersion);
    info.gameVersion = request.gameVersion;
    info.loaderVersion = request.loaderVersion;
    info.installerVersion = request.installerVersion;
    info.buildId = request.buildId;
    QList<VersionManager::ResourceFile> instanceFiles;
    for (const QString &key : selection.replace) {
        const auto replacement = selection.replacements.value(key).toMap();
        if (replacement.value(QStringLiteral("projectId")).toString() == FabricApi::modrinthProjectId()) {
            instanceFiles.append(VersionManager::ResourceFile{
                replacement.value(QStringLiteral("url")).toString(),
                replacement.value(QStringLiteral("fileName")).toString(),
                replacement.value(QStringLiteral("sha1")).toString(),
                replacement.value(QStringLiteral("size")).toLongLong(),
                QString(), FabricApi::title()});
        }
    }
    info.instanceFiles = VersionManager::instanceFilesToJson(instanceFiles);
    const QString copyId = ServerRegistry::uniqueServerId(ServerRegistry::sanitizeId(info.name));
    info.serverId = copyId;
    const auto task = m_owner.beginTask(Tasks::TaskKind::Other, MainWindow::tr("准备服务端升级副本"), id, {});
    m_copyingUpgrade = true;
    m_owner.m_serverRun->setFileBusy(id, true);
    refreshRunStateIfShowing(id);
    const auto publish = [this, staging, candidate, root, id, copyId, request, task](
                             QString error, bool cancelled = false) {
        m_owner.clearUpdateFlowCancel(task);
        m_copyingUpgrade = false;
        const bool sameRoot = root == ServerRegistry::rootDir();
        m_owner.m_serverRun->setFileBusy(id, false);
        refreshRunStateIfShowing(id);
        if (error.isEmpty() && !sameRoot) error = MainWindow::tr("游戏目录已切换，未发布升级副本。");
        if (error.isEmpty()) {
            const QString target = QDir(root).filePath(copyId);
            if (!ServerWriteGuard::acquire(copyId, &error) || !QDir().rename(candidate, target)) {
                if (error.isEmpty()) error = MainWindow::tr("无法发布升级副本。");
            }
        }
        if (cancelled) {
            m_owner.m_activityCenter->tasks()->cancel(task);
            return;
        }
        m_owner.finishTask(task, error.isEmpty(), error);
        if (!error.isEmpty()) return;
        m_owner.refreshServerList();
        m_owner.installServer(copyId, request);
    };
    auto *watcher = new QFutureWatcher<QString>(this);
    connect(watcher, &QFutureWatcher<QString>::finished, this,
            [this, watcher, publish, candidate, root, request, loader, references, task,
             disabled = selection.disabledProjectKeys] {
        const QString error = watcher->result();
        watcher->deleteLater();
        if (!error.isEmpty() || references.isEmpty()) {
            publish(error);
            return;
        }
        if (root != ServerRegistry::rootDir()) {
            publish(MainWindow::tr("游戏目录已切换，未发布升级副本。"));
            return;
        }
        auto *store = new ResourceStore(this);
        store->setModrinthApiBaseOverride(m_owner.m_settings->modrinthApiBaseOverride());
        store->setCurseForgeApiBaseOverride(m_owner.m_settings->curseForgeApiBaseOverride());
        auto *installer = new Presets::PresetModInstaller(this, store);
        store->setParent(installer);
        const auto conflict = std::make_shared<QString>();
        installer->setReviewHandler([disabled, conflict](const Presets::ModInstallPlan &plan,
                   std::function<void(Presets::PresetModInstaller::ReviewDecision)> reply) {
            for (const auto &row : plan.rows) {
                if (row.required && disabled.contains(row.key)) {
                    *conflict = MainWindow::tr("已禁用的模组 %1 是所选替换项的必要前置。").arg(row.title);
                    break;
                }
            }
            reply({conflict->isEmpty(), {}});
        });
        Tasks::TaskCapabilities caps;
        caps.canCancel = true;
        m_owner.m_activityCenter->tasks()->setCapabilities(task, caps);
        m_owner.setUpdateFlowCancel(task, [installer] {
            installer->cancel();
            return true;
        }, [] { return true; });
        m_owner.m_activityCenter->tasks()->setDetail(task,
            MainWindow::tr("正在为升级副本下载并校验模组及前置…"));
        installer->start(references, candidate, request.gameVersion, loader,
            m_owner.m_settings->curseForgeApiKey(),
            [root] { return root != ServerRegistry::rootDir(); },
            [installer, publish, conflict](Presets::PresetModInstaller::Result result) {
                installer->deleteLater();
                const QString error = !conflict->isEmpty() ? *conflict : result.ok ? QString()
                    : result.lines.isEmpty() ? MainWindow::tr("未能准备升级副本的模组文件。")
                                             : result.lines.join(QLatin1Char('\n'));
                publish(error, conflict->isEmpty() && result.cancelled);
            });
    });
    watcher->setFuture(QtConcurrent::run(
        [staging, candidate, source = entry.dirPath, worlds, info, selection]() -> QString {
        if (!selection.sourceSnapshot.isEmpty() &&
            selection.sourceSnapshot != UpgradeAssessment::serverModSnapshot(source))
            return MainWindow::tr("模组清单已变化，请关闭并重新检查。");
        if (!QDir().mkpath(candidate)) return MainWindow::tr("无法创建服务端暂存目录。");
        QStringList keep = worlds;
        for (const QString &world : worlds) {
            keep << world + QStringLiteral("_nether") << world + QStringLiteral("_the_end");
        }
        keep << QStringLiteral("mods") << QStringLiteral("plugins") << QStringLiteral("config")
             << QStringLiteral("defaultconfigs") << QStringLiteral("server.properties")
             << QStringLiteral("whitelist.json") << QStringLiteral("ops.json")
             << QStringLiteral("banned-players.json") << QStringLiteral("banned-ips.json")
             << QStringLiteral("bukkit.yml") << QStringLiteral("spigot.yml");
        keep.removeDuplicates();
        for (const QString &name : keep) {
            const QFileInfo file(QDir(source).filePath(name));
            if (file.isSymLink() || file.isJunction())
                return MainWindow::tr("升级副本的来源包含链接：%1。").arg(name);
            if (!file.exists()) continue;
            const QString target = QDir(candidate).filePath(name);
            QString error;
            const bool copied = file.isDir()
                ? copyTreeWithoutFollowingLinks(file.absoluteFilePath(), target, {}, &error)
                : file.isFile() && QFile::copy(file.absoluteFilePath(), target);
            if (!copied) return error.isEmpty() ? MainWindow::tr("无法复制 %1。").arg(name) : error;
        }
        if (!selection.sourceSnapshot.isEmpty() &&
            selection.sourceSnapshot != UpgradeAssessment::serverModSnapshot(source))
            return MainWindow::tr("模组清单已变化，请关闭并重新检查。");
        const QDir mods(QDir(candidate).filePath(QStringLiteral("mods")));
        for (const QString &file : selection.disable) {
            if (!QFile::rename(mods.filePath(file), mods.filePath(file + QStringLiteral(".disabled"))))
                return MainWindow::tr("无法在升级副本中禁用 %1。").arg(file);
        }
        const QDir retired(staging->path());
        if (!selection.replace.isEmpty() && !retired.mkdir(QStringLiteral("old-mods")))
            return MainWindow::tr("无法创建服务端暂存目录。");
        for (const QString &key : selection.replace) {
            const QString file = selection.replacements.value(key).toMap()
                                     .value(QStringLiteral("oldFile")).toString();
            if (!file.isEmpty() && !QFile::rename(mods.filePath(file),
                retired.filePath(QStringLiteral("old-mods/") + file))) {
                return MainWindow::tr("无法在升级副本中替换 %1。").arg(file);
            }
        }
        QSaveFile metadata(QDir(candidate).filePath(AppPaths::serverMetaFileName()));
        const QByteArray raw = ServerModel::toJson(info);
        if (!metadata.open(QIODevice::WriteOnly) || metadata.write(raw) != raw.size() || !metadata.commit())
            return MainWindow::tr("无法保存升级副本的安装记录。");
        return {};
    }));
}

void ServerSettingsPageController::runCheck() {
    ServerSettingsPage *page = m_page;
    if (page == nullptr || m_serverId.isEmpty()) {
        return;
    }
    const auto generation = ++m_checkGeneration;
    page->setCheckRows({});
    page->setCheckSummary(MainWindow::tr("正在检查服务端…"));
    // 连续刷新时只在当前扫描结束后重查一次，后台线程只接触路径。
    if (m_checkRunning) return;
    const ServerModel::Properties properties = ServerRegistry::readProperties(m_serverId);
    const int port = ServerModel::serverPortOf(properties);
    const auto portState = port > 0 ? ServerPortCheck::stateOf(port, nullptr) : ServerPortCheck::State::Unknown;
    QString worldDir;
    const auto facts = m_owner.m_serverSettingsController->checkFacts(m_serverId, portState, &worldDir);
    if (worldDir.isEmpty()) {
        showCheck(facts);
        return;
    }
    m_checkRunning = true;
    auto *watcher = new QFutureWatcher<qint64>(this);
    connect(watcher, &QFutureWatcherBase::finished, this, [this, watcher, generation, facts, id = m_serverId] {
        watcher->deleteLater();
        m_checkRunning = false;
        if (m_serverId.isEmpty() || m_page->section() != ServerSettingsPage::Section::Check) return;
        if (generation != m_checkGeneration || id != m_serverId) {
            runCheck();
            return;
        }
        auto measured = facts;
        measured.worldBytes = watcher->result();
        showCheck(measured);
    });
    watcher->setFuture(QtConcurrent::run([worldDir] { return ServerSettingsController::directoryBytes(worldDir); }));
}

void ServerSettingsPageController::showCheck(const ServerCheck::Facts &facts) {
    auto *page = m_page;
    const QList<ServerCheck::Finding> findings = ServerCheck::inspect(facts);
    QList<ServerSettingsPage::CheckRow> rows;
    rows.reserve(findings.size());
    for (const ServerCheck::Finding &finding : findings) {
        ServerSettingsPage::CheckRow row;
        // 两边的档位是按下标对齐的（0 要处理 / 1 提醒 / 2 说明）。
        row.severity = static_cast<int>(finding.severity);
        row.title = finding.title;
        row.detail = finding.detail;
        row.actionToken = ServerCheck::actionToken(finding.action);
        rows.append(row);
    }
    page->setCheckRows(rows);
    page->setCheckSummary(ServerCheck::summaryText(findings));
}
