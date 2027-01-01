/**
 * @file InstanceSettingsFilePages.cpp
 * @brief 「实例设置」右栏文件那八页（服务器列表 + 七份同一个 `InstanceFilesPage`）。
 *
 * 类是同一个类（`InstanceSettingsDialog`），这一摊按"一页一摊"分 TU，理由见
 * `InstanceSettingsDialogInternals.hpp` 文件头。
 */

#include "InstanceSettingsDialog.hpp"
#include "ItemViewContextMenu.hpp"
#include <QCoreApplication>
#include "ResourcePackPage.hpp"
#include "WheelSafeComboBox.hpp"

#include "Animations.hpp"
#include "Theme.hpp"   // 浮层的底色（Theme::Part::Panel）

#include <QAbstractItemView>
#include <QApplication>
#include <QStyle>
#include <QStyleOptionViewItem>  // eventFilter()：那两件导航控件共同的兜底（focusInEvent 替人挑第一条）
#include <QCheckBox>
#include <QComboBox>
#include <QCompleter>
#include <QDir>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QFileDialog>
#include <QFileInfo>
#include <QFont>
#include <QFontMetrics>   // 左栏那一列的宽度（见 navListWidth()）
#include <QGuiApplication>
#include <QMimeData>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QIcon>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMouseEvent>
#include <QPainter>
#include <QPixmap>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScreen>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QSize>
#include <QUrl>
#include <QDesktopServices>
#include <QSpinBox>
#include <QStackedWidget>
#include <QStandardPaths>
#include <QTimer>
#include <QToolButton>
#include <QTreeWidget>
#include <QTreeWidgetItem>
#include <QTreeWidgetItemIterator>
#include <QDirIterator>
#include <QSet>
#include <QImageReader>
#include <QVBoxLayout>
#include <utility>
#include <algorithm>
#include <functional>

#include "ConfigFileEditorPage.hpp"
#include "InstanceFilesPage.hpp"
#include "MainWindowUI.hpp"
#include "MemorySlider.hpp"
#include "VersionIcons.hpp"
#include <QMenu>
// 第 1 格那个世界设置。头文件那边已经 include 了它（进参是个嵌套类型），
// 这一句是给"这一份 .cpp 自己用得上它的完整定义"留的。
#include "WorldSettingsPage.hpp"
#include "DesignDefaults.hpp"
#include "VersionTreeDelegate.hpp"

/// 「文件管理」里哪几页有「启用 / 禁用」。
///
/// 文件改名开关仅用于模组；资源包通过专用页面修改 options.txt。
/// 另外三页给
/// 了也没用 —— 数据包要自己搬进存档，原理图要 Litematica 主动去读，存档干脆不是一个文件；
/// 给它们一颗"禁用"只会让用户以为改名就等于不生效了。
bool fileKeyCanToggle(const QString &key) {
    // 只有模组靠改名 `.disabled` 表达启停。资源包走「启用与顺序」，数据包不归这个开关管；
    // 光影包一次只能启用一个，行尾再挂一颗启用/禁用会误导成可以同时开好几份。
    return key == QStringLiteral("mod");
}

#include "InstanceSettingsDialogInternals.hpp"

using namespace InstanceSettingsDialogInternals;

namespace {
/// 服务器列表「地址」那一列的代理：放不下时省略中间、保留开头和端口（见 elidedServerAddress()）。
/// 表开着 wordWrap（状态那一列要两行），这一列关掉换行，自己省略。
class ServerAddressDelegate final : public DesignDefaults::RowDelegate {
public:
    using DesignDefaults::RowDelegate::RowDelegate;

protected:
    void initStyleOption(QStyleOptionViewItem *option, const QModelIndex &index) const override {
        RowDelegate::initStyleOption(option, index);
        option->features &= ~QStyleOptionViewItem::WrapText;
        if (option->rect.width() <= 0) {
            return;  // sizeHint 那一路没有格子宽度
        }
        const int margin = 2 * (QApplication::style()->pixelMetric(QStyle::PM_FocusFrameHMargin, nullptr, option->widget) + 1);
        option->text = InstanceSettingsDialog::elidedServerAddress(
            option->text, option->fontMetrics, option->rect.width() - 2 * DesignDefaults::cellTextInset() - margin);
    }
};
}  // namespace

void InstanceSettingsDialog::popUpServerMenu(QTreeWidgetItem *item, const QPoint &globalPos) {
    if (item == nullptr || m_serverTree == nullptr || m_serverEdit == nullptr || m_serverJoin == nullptr) {
        return;
    }
    // 右键先选中那一行（只选它一行）：「加入」「编辑」按的是列表下方那两颗，它们认选中行。
    m_serverTree->clearSelection();
    m_serverTree->setCurrentItem(item);
    item->setSelected(true);
    // 上一次那块还没收走就换掉，免得两个同名浮层并存。
    if (auto *old = findChild<QWidget *>(serverMenuName())) {
        old->hide();
        old->setObjectName(QString());
        old->deleteLater();
    }
    const QString address = item->data(1, MainWindowUI::serverAddressRole()).toString();
    auto *menu = new MenuPopup(this);
    menu->setObjectName(serverMenuName());
    menu->setAttribute(Qt::WA_DeleteOnClose);
    auto *box = new QVBoxLayout(menu);
    box->setContentsMargins(kMenuPadding, kMenuPadding, kMenuPadding, kMenuPadding);
    box->setSpacing(kMenuRowSpacing);
    const auto addEntry = [&](const QString &name, const QString &text, bool enabled, std::function<void()> action) {
        auto *button = new QPushButton(text, menu);
        button->setObjectName(name);
        button->setStyleSheet(menuEntryStyle(menu->palette()));
        button->setEnabled(enabled);
        connect(button, &QPushButton::clicked, this, [menu, action = std::move(action)] {
            menu->close();
            action();
        });
        box->addWidget(button);
    };
    // 「加入」收着时（版本没有快速加入参数）灰掉，和下方那颗的可见性一致。
    addEntry(serverMenuJoinName(), serverMenuJoinText(), !m_serverJoin->isHidden() && m_serverJoin->isEnabled(),
             [this] { m_serverJoin->click(); });
    addEntry(serverMenuEditName(), serverEditText(), m_serverEdit->isEnabled(), [this] { m_serverEdit->click(); });
    addEntry(serverMenuCopyName(), serverMenuCopyText(), !address.isEmpty(),
             [this, address] { emit copyServerAddressRequested(address); });
    menu->popUpAt(globalPos);
}

/// 「文件管理」那八页（服务器列表 + 七份同一个 `InstanceFilesPage`）里**的一页**。
///
/// 目录一律由调用方算好递进来（见这一摊开头那段），这里只搭壳。**第一次切过去才跑**
/// （见 `InstanceSettingsDialog::ensurePage()`）—— 打开对话框那一刻只建概览。
void InstanceSettingsDialog::buildFilePage(const QString &key) {
    if (key == serverPageKey()) {
        buildServerPage();
        return;
    }
    // ---------- 文件那几页（见 .hpp 里 filePageKeys() 那一段）----------
    //
    // 这八页说的是**这个实例自己的目录**：`--gameDir` 就是 `versions/<实例名>/`，所以
    // `mods/ resourcepacks/ shaderpacks/ datapacks/ saves/` 都在里头 —— 实例之间天然隔离，
    // 在这一页里动什么都不会碰到别的实例。
    //
    // 八页分两种形状：服务器列表读一份递进来的解析结果（③），其余七页是同一个
    // InstanceFilesPage（②）。**目录一律由调用方算好递进来**（setInstanceDir / setFileDirs）
    // —— 那几个目录名是 MC 的约定，src/download/ResourceCatalog::folderForKind() 是唯一
    // 出处，这一层不抄第二份。
    //
    // NOTE: 页面标题（那行粗体）**故意没有** —— 左栏那一列一直亮着，写在这里是把同一句话
    // 挨着说两遍。每一页正文底下那行小字才是这一页**特有**的那句。
    {
        // ② 中间那七页：同一个控件，喂不同的目录与三条开关。
            QWidget *page = addViewportPage(key);
            auto *layout = page != nullptr ? qobject_cast<QVBoxLayout *>(page->layout()) : nullptr;
            if (layout == nullptr) {
                return;
            }

            // 「配置文件」那一页是**两格子**（见 .hpp 里 configFilePage() 上面那一段：
            // 开不出第二个整页覆盖层）。第 0 格是这一张列表（连「上一级」和底下那行小字
            // 一起），第 1 格是编辑器。别的几页只有一格 —— 所以下面这些"摆进这一页"的
            // 动作全部改摆进 `target`，而不是一律摆进 `layout`。
            const bool isConfig = key == QStringLiteral("config");
            // 存档那一页（见下面 setCanEdit / setImportText / setBatchText
            // 那三处 —— 支笔、导入世界、批量编辑都只在这一页上）。
            const bool isSave = key == QStringLiteral("save");
            const bool isResourcePack = key == QStringLiteral("resourcepack");
            QStackedWidget *resourceStack = nullptr;
            QPushButton *resourceMode = nullptr;
            if (isResourcePack) {
                resourceStack = new QStackedWidget(page);
                auto *switchMode = new QPushButton(tr("启用与顺序"), page);
                resourceMode = switchMode;
                switchMode->setObjectName(QStringLiteral("resourcePackMode"));
                switchMode->setCheckable(true);
                Theme::markButton(switchMode, Theme::ButtonKind::Neutral);
                Theme::addScrollGutterAligned(layout, switchMode, Qt::AlignLeft);
                switchMode->hide();
                connect(switchMode, &QPushButton::toggled, this, [this, resourceStack, switchMode](bool on) {
                    resourceStack->setCurrentIndex(on ? 1 : 0);
                    switchMode->setText(on ? tr("返回文件管理") : tr("启用与顺序"));
                    switchMode->setVisible(on);
                    if (on) emit resourcePackPageEntered();
                });
            }
            QWidget *listHost = page;
            QVBoxLayout *target = layout;
            if (isConfig || isSave || isResourcePack) {
                auto *stack = isResourcePack ? resourceStack : new QStackedWidget(page);
                if (isConfig) {
                    m_configStack = stack;
                } else if (isSave) {
                    m_worldStack = stack;
                }
                listHost = new QWidget(stack);
                auto *listLayout = new QVBoxLayout(listHost);
                // 第 0 格自己不留白：它四周的留白本来就是外面那一页给的，这一格和那一页
                // 是同一块地方（切过来切过去不该看见内容整体缩一下）。
                listLayout->setContentsMargins(0, 0, 0, 0);
                listLayout->setSpacing(layout->spacing());
                stack->addWidget(listHost);
                target = listLayout;
            }

            m_filePageBuilders.insert(key, [this, key, page, layout, listHost, target, resourceStack,
                                            resourceMode, isConfig, isSave, isResourcePack]() {
            auto *files = new InstanceFilesPage(listHost);
            files->setObjectName(filesPageName(key));
            const bool lifecycle = isLifecycleFilesKey(key);
            const bool batch = filesNameOpensResource(key);
            // 常用行最前那几颗本页专属动作（资源包「启用与顺序」、存档「世界备份」、配置文件「上一级」）。
            QList<QPushButton *> leading;
            if (resourceMode) {
                auto *mode = new QPushButton(tr("启用与顺序"), files);
                mode->setObjectName(QStringLiteral("resourcePackFileMode"));
                Theme::markButton(mode, Theme::ButtonKind::Neutral);
                connect(mode, &QPushButton::clicked, resourceMode, [resourceMode] { resourceMode->setChecked(true); });
                leading.append(mode);
            }
            if (isSave) {
                auto *backups = new QPushButton(tr("世界备份"), files);
                backups->setObjectName(QStringLiteral("instanceSaveBackups"));
                Theme::markButton(backups, Theme::ButtonKind::Neutral);
                connect(backups, &QPushButton::clicked, this,
                        [this]() { showPage(QStringLiteral("worldbackup")); });
                leading.append(backups);
            }
            if (isConfig) {
                m_configUp = new QPushButton(configUpText(), files);
                m_configUp->setObjectName(configUpButtonName());
                Theme::markButton(m_configUp, Theme::ButtonKind::Neutral);
                connect(m_configUp, &QPushButton::clicked, this,
                        &InstanceSettingsDialog::leaveConfigDir);
                leading.append(m_configUp);
            }
            files->setActionPanelEnabled(true, leading);
            files->setSummaryText(filesCountText(key));
            if (key == QStringLiteral("mod")) {
                if (auto *notice = makeModpackNotice(listHost, key)) target->addWidget(notice);
                files->setModMenu(true);
                files->setModNamingScope(m_instanceDir);
                for (auto it = m_pendingModNames.cbegin(); it != m_pendingModNames.cend(); ++it)
                    files->setModDisplayName(it.key(), it.value());
                connect(files, &InstanceFilesPage::checkUpdatesRequested,
                        this, &InstanceSettingsDialog::checkUpdatesRequested);
                connect(files, &InstanceFilesPage::transferSelectionRequested,
                        this, &InstanceSettingsDialog::modTransferRequested);
                connect(files, &InstanceFilesPage::checkSelectedUpdatesRequested,
                        this, &InstanceSettingsDialog::modCheckSelectedUpdatesRequested);
                connect(files, &InstanceFilesPage::updateChangelogRequested, this,
                        [](const QString &url) { QDesktopServices::openUrl(QUrl(url)); });
                connect(files, &InstanceFilesPage::inspectDependenciesRequested,
                        this, &InstanceSettingsDialog::modInspectDependenciesRequested);
            }
            files->setMode(key == QStringLiteral("save")   ? InstanceFilesPage::Mode::DirsOnly
                           : key == QStringLiteral("mod") ? InstanceFilesPage::Mode::FilesOnly
                                                          : InstanceFilesPage::Mode::FilesAndDirs);
            files->setCanToggle(fileKeyCanToggle(key));
            files->setCanDelete(batch);
            files->setCanEdit(isSave);
            files->setEmptyText(filesEmptyText(key));
            files->setDownloadText(filesDownloadText(key), filesDownloadTip(key));
            files->setCanFilterUpdates(key == QStringLiteral("mod"));
            files->setBatchMode(batch);
            if (isSave) {
                files->setImportText(importWorldText(), importWorldTip());
                files->setWorldLayout();
            }
            // 存档、原理图和截图等几页：批量行里「复制到… / 移动到… / 删除」都走同一条
            // lifecycleBatchRequested（存档没有「移动到…」）。
            if (lifecycle || isSave || key == QStringLiteral("schematic")) {
                files->setTransferActions(true, !isSave);
                files->setBatchDelete(true);
                connect(files, &InstanceFilesPage::transferSelectionRequested, this,
                        [this, key](const QStringList &paths, bool move) {
                            requestLifecycleBatch(key, paths, move ? LifecycleBatchAction::Move
                                                                   : LifecycleBatchAction::Copy);
                        });
                connect(files, &InstanceFilesPage::batchDeleteRequested, this,
                        [this, key](const QStringList &paths) {
                            requestLifecycleBatch(key, paths, LifecycleBatchAction::Remove);
                        });
            }
            // 回放、结构、日志和原理图：行尾「详情」打开这一条的信息（原来页底那一格的内容）。
            if (key == QStringLiteral("replay") || key == QStringLiteral("structure")
                || key == QStringLiteral("logs") || key == QStringLiteral("schematic")) {
                files->setDetailAction(true);
                connect(files, &InstanceFilesPage::detailRequested, this,
                        [this, key](const QString &path) { emit lifecycleFileInfoRequested(key, path); });
            }
            if (lifecycle) {
                setupLifecycleFiles(key, files);
            } else if (key == QStringLiteral("datapack")) {
                files->setFileLister([this] {
                    return InstanceFilesPage::listDataPacks(
                        m_fileDirs.value(QStringLiteral("datapack")), m_fileDirs.value(QStringLiteral("save")));
                }, [this] {
                    const QString saves = m_fileDirs.value(QStringLiteral("save"));
                    if (saves.isEmpty()) return QStringList{};
                    QStringList paths{saves};
                    const QDir savesDir(saves);
                    for (const QFileInfo &world : savesDir.entryInfoList(
                             QDir::Dirs | QDir::NoDotAndDotDot | QDir::NoSymLinks)) {
                        if (!world.isJunction()) {
                            paths.append(QDir(world.absoluteFilePath()).filePath(QStringLiteral("datapacks")));
                        }
                    }
                    return paths;
                });
            }
            connect(files, &InstanceFilesPage::downloadRequested, this, [this, key] {
                const QString category = filesDownloadCategoryKey(key);
                if (!category.isEmpty()) {
                    emit browseDownloadsRequested(category);
                }
            });
            if (batch) {
                connect(files, &InstanceFilesPage::detailRequested, this,
                        [this, key](const QString &path) { emit fileResourceRequested(key, path); });
                connect(files, &InstanceFilesPage::projectWebsiteRequested, this,
                        [this, key](const QString &path) { emit fileProjectWebsiteRequested(key, path); });
                if (key == QStringLiteral("mod")) {
                    connect(files, &InstanceFilesPage::ignoreUpdateRequested, this, &InstanceSettingsDialog::ignoreUpdateRequested);
                    connect(files, &InstanceFilesPage::pinUpdateRequested, this, &InstanceSettingsDialog::pinUpdateRequested);
                    connect(files, &InstanceFilesPage::batchUpdateRequested, this,
                            [this, key](const QStringList &paths) {
                                emit fileBatchUpdateRequested(key, paths);
                            });
                }
                connect(files, &InstanceFilesPage::batchToggleRequested, this,
                        [this, key](const QStringList &paths, bool disable) {
                            emit fileBatchToggleRequested(key, paths, disable);
                        });
                connect(files, &InstanceFilesPage::batchDeleteRequested, this,
                        [this, key](const QStringList &paths) {
                            emit fileBatchDeleteRequested(key, paths);
                        });
            }
            if (isConfig) {
                updateConfigUpButton();
                connect(files, &InstanceFilesPage::activateRequested, this,
                        &InstanceSettingsDialog::onConfigEntryActivated);
            }
            if (key == QStringLiteral("logs")) {
                // 「打开文件夹」跟着筛选片走：看崩溃报告时打开崩溃报告那个目录。
                connect(files, &InstanceFilesPage::openFolderRequested, this, [this, files](const QString &dir) {
                    emit openInstanceFolderRequested(files->sourceFilter() == 1
                                                         ? m_fileDirs.value(QStringLiteral("crash")) : dir);
                });
            } else {
                connect(files, &InstanceFilesPage::openFolderRequested, this,
                        &InstanceSettingsDialog::openInstanceFolderRequested);
            }
            connect(files, &InstanceFilesPage::toggleRequested, this,
                    &InstanceSettingsDialog::toggleInstanceFileRequested);
            connect(files, &InstanceFilesPage::deleteRequested, this,
                    &InstanceSettingsDialog::deleteInstanceFileRequested);
            // 存档那一页那三样（那支笔 / 导入世界 / 加入世界）**故意不在这儿接线**：
            // 由 MainWindow 直接连到 `filesPage("save")` 上（那一页就是它）。
            // 页可能是 setPageUsable() 之后才建出来的：把当前的"用不上"状态补上，
            // 否则这一页会显示成普通空目录。
            if (m_pageAvailable.contains(key) && !m_pageAvailable.value(key))
                files->setUnavailable(pageUnavailableText(key));
            m_filesPages.insert(key, files);
            target->addWidget(files, 1);
            // 带真信息的说明退成列表的悬停提示（纯操作提示不写）。
            if (key == QStringLiteral("structure")) {
                files->setToolTip(filesHint(key));
            }
            if (isConfig) {
                m_configEditor = new ConfigFileEditorPage(m_configStack);
                m_configStack->addWidget(m_configEditor);
                layout->addWidget(m_configStack, 1);
            }
            // 存档那一页的第 1 格：世界设置，做法和理由同上（见 .hpp 里
            // openWorldSettings() 上面那一段）。
            if (isSave) {
                m_worldSettings = new WorldSettingsPage(m_worldStack);
                m_worldStack->addWidget(m_worldSettings);
                layout->addWidget(m_worldStack, 1);
            }
            if (isResourcePack) {
                m_resourcePackPage = new ResourcePackPage(resourceStack);
                resourceStack->addWidget(m_resourcePackPage);
                layout->addWidget(resourceStack, 1);
                connect(m_resourcePackPage, &ResourcePackPage::refreshRequested,
                        this, &InstanceSettingsDialog::resourcePackPageEntered);
            }
            if (!m_fileDirs.value(filesDirKey(key)).isEmpty()) files->setDirectory(m_fileDirs.value(filesDirKey(key)));
            for (auto it = m_pendingFileIcons.constBegin(); it != m_pendingFileIcons.constEnd(); ++it)
                files->setIconForPath(it.key(), it.value());
            for (auto it = m_pendingFileResources.constBegin(); it != m_pendingFileResources.constEnd(); ++it)
                files->setResourceForPath(it.key(), it.value());
            if (m_hasPendingUpdates)
                files->setUpdateResult(m_pendingOutdatedPaths, m_pendingUpdatesChecked, m_pendingUpdateInfo);
            });
    }
}

void InstanceSettingsDialog::buildServerPage() {
    // ③ 服务器列表：读 servers.dat 的结果由调用方递进来（这一层不 include src/）。
    {
            QWidget *page = addViewportPage(QStringLiteral("server"));
            auto *layout = qobject_cast<QVBoxLayout *>(page->layout());
            if (layout != nullptr) {
                m_serverRefresh = new QPushButton(serverRefreshText(), page);
                m_serverRefresh->setObjectName(serverRefreshButtonName());
                Theme::markRefreshButton(m_serverRefresh);  // F5 认它
                Theme::markButton(m_serverRefresh, Theme::ButtonKind::Neutral);
                // 重读要碰 NBT 解析（在 src/ 里），所以这一发只能交给 MainWindow。
                connect(m_serverRefresh, &QPushButton::clicked, this,
                        &InstanceSettingsDialog::refreshServerListRequested);
                m_serverEdit = new QPushButton(serverEditText(), page);
                m_serverEdit->setObjectName(serverEditButtonName());
                m_serverEdit->setToolTip(serverEditTip());
                Theme::markButton(m_serverEdit, Theme::ButtonKind::Neutral);
                connect(m_serverEdit, &QPushButton::clicked, this, [this] {
                    QTreeWidgetItem *item = selectedServerItem();
                    if (item == nullptr) {
                        return;  // 没选中（这颗本来就是灰的；这是第二道闸）。
                    }
                    emit editServerRequested(item->data(0, MainWindowUI::serverNameRole()).toString(),
                                             item->data(1, MainWindowUI::serverAddressRole())
                                                 .toString());
                });
                // 「添加」和「删除」：编辑要能改名字改地址、也要能删，服务器那一页里还得
                // 有一颗添加服务器的按钮。和「编辑」同一档：这一层不碰盘、也不问话，
                // 只发一条，落盘和问话都在 MainWindow。
                // 两颗的**可点性不一样**，这是它们和「编辑」唯一的区别：
                // - 「添加」不依赖选中行（要加的那一台还没出现在表里），所以**常亮**；
                // - 「删除」动的是选中那一行，跟着选中走（见 updateServerSelectionActions）。
                // 档位：「添加」是普通动作（Neutral）；「删除」是这一页上唯一一颗真会
                // 从盘上拿掉东西的键 —— 照「删除实例」那一颗（`ButtonKind::Danger`，
                // 见 ui/Theme.hpp 那句"不可撤销"）。
                m_serverAdd = new QPushButton(serverAddText(), page);
                m_serverAdd->setObjectName(serverAddButtonName());
                m_serverAdd->setToolTip(serverAddTip());
                Theme::markButton(m_serverAdd, Theme::ButtonKind::Neutral);
                connect(m_serverAdd, &QPushButton::clicked, this,
                        &InstanceSettingsDialog::addServerRequested);

                m_serverDelete = new QPushButton(serverDeleteText(), page);
                m_serverDelete->setObjectName(serverDeleteButtonName());
                m_serverDelete->setToolTip(serverDeleteTip());
                Theme::markButton(m_serverDelete, Theme::ButtonKind::Danger);
                connect(m_serverDelete, &QPushButton::clicked, this, [this] {
                    const auto items = selectedServerItems();
                    if (items.isEmpty()) {
                        return;  // 同上：这一颗本来就是灰的。
                    }
                    const auto entry = [](const QTreeWidgetItem *item) {
                        return qMakePair(item->data(0, MainWindowUI::serverNameRole()).toString(),
                                         item->data(1, MainWindowUI::serverAddressRole()).toString());
                    };
                    if (items.size() == 1) {
                        const auto one = entry(items.first());
                        emit deleteServerRequested(one.first, one.second);
                        return;
                    }
                    QList<QPair<QString, QString>> entries;
                    for (const auto *item : items) entries.append(entry(item));
                    emit deleteServersRequested(entries);
                });
                // 「加入服务器」：用游戏自己的 `--quickPlayMultiplayer` 直接连进去。
                // 世界和服务器都做一个临时占位（加入选中的世界，仅限有这个参数的版本 /
                // 加入服务器），先看看能不能生效。
                // 默认**收着**（文字一开始是空的，见 setServerJoinText()）：一个没有
                // 那个启动参数的版本上露着它就是"按下去游戏直接报错退出"（jopt-simple
                // 认不出那个选项）。露不露由调用方读了版本 json 之后说了算。
                m_serverJoin = new QPushButton(QString(), page);
                m_serverJoin->setObjectName(serverJoinButtonName());
                m_serverJoin->setVisible(false);
                // 「加入」是这一页上唯一一颗"真的要开游戏"的键（和概览页那颗启动同一档）。
                Theme::markButton(m_serverJoin, Theme::ButtonKind::Accent);
                connect(m_serverJoin, &QPushButton::clicked, this, [this] {
                    QTreeWidgetItem *item = selectedServerItem();
                    if (item == nullptr) {
                        return;  // 同上。
                    }
                    emit joinServerRequested(item->data(0, MainWindowUI::serverNameRole()).toString(),
                                             item->data(1, MainWindowUI::serverAddressRole())
                                                 .toString());
                });
                // 和文件列表页同一套骨架：筛选片 → 常用行 / 批量行（选中一台起原地换）→ 表。
                // 「刷新」收进常用行的「更多」（按钮本身留着、不露：F5 认它，测速时的字也在它身上）。
                m_serverRefresh->hide();
                auto *filters = new QWidget(page);
                filters->setObjectName(QStringLiteral("serverFilterRow"));
                auto *filterRow = new QHBoxLayout(filters);
                filterRow->setContentsMargins(0, 0, 0, 0);
                filterRow->setSpacing(8);
                for (const bool favorites : {false, true}) {
                    auto *chip = new QPushButton(favorites ? tr("收藏", "server filter chip") : tr("全部"), filters);
                    chip->setObjectName(favorites ? QStringLiteral("serverFilterFavorites") : QStringLiteral("serverFilterAll"));
                    chip->setProperty("sourceLabel", chip->text());
                    chip->setCheckable(true);
                    chip->setAutoExclusive(true);
                    chip->setChecked(!favorites);
                    Theme::markChipButton(chip);
                    connect(chip, &QPushButton::clicked, this, &InstanceSettingsDialog::refreshServerFavorites);
                    filterRow->addWidget(chip);
                    (favorites ? m_serverFilterFavorites : m_serverFilterAll) = chip;
                }
                filterRow->addStretch(1);
                Theme::addScrollGutterAligned(layout, filters);

                m_serverActionStack = new QStackedWidget(page);
                m_serverActionStack->setObjectName(QStringLiteral("serverActionStack"));
                m_serverActionStack->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
                auto *idle = new QWidget(m_serverActionStack);
                idle->setObjectName(QStringLiteral("serverIdleActions"));
                auto *idleRow = new QHBoxLayout(idle);
                idleRow->setContentsMargins(0, 0, 0, 0);
                idleRow->setSpacing(8);
                idleRow->addWidget(m_serverAdd);
                auto *more = new QPushButton(tr("更多"), idle);
                more->setObjectName(QStringLiteral("serverMore"));
                Theme::markButton(more, Theme::ButtonKind::Neutral);
                connect(more, &QPushButton::clicked, this, [this, more] {
                    QMenu menu(this);
                    Popups::suppressAnchorReplay(&menu, more);
                    // 测速中按钮上写着「刷新中…」并按不动：菜单这一项跟着它。
                    auto *refresh = menu.addAction(VersionIcons::actionIcon(VersionIcons::Action::Refresh),
                                                   m_serverRefresh->isEnabled() ? tr("刷新状态") : m_serverRefresh->text(),
                                                   m_serverRefresh, &QPushButton::click);
                    refresh->setEnabled(m_serverRefresh->isEnabled());
                    menu.exec(more->mapToGlobal(QPoint(0, more->height())));
                });
                idleRow->addWidget(more);
                idleRow->addStretch(1);
                m_serverSummary = new QLabel(idle);
                m_serverSummary->setObjectName(QStringLiteral("serverSummary"));
                idleRow->addWidget(m_serverSummary);

                auto *batch = new QWidget(m_serverActionStack);
                batch->setObjectName(QStringLiteral("serverSelectionActions"));
                auto *batchRow = new QHBoxLayout(batch);
                batchRow->setContentsMargins(0, 0, 0, 0);
                batchRow->setSpacing(8);
                m_serverSelectionCount = new QLabel(batch);
                m_serverSelectionCount->setObjectName(QStringLiteral("serverSelectionCount"));
                batchRow->addWidget(m_serverSelectionCount);
                m_serverFavorite = new QPushButton(tr("收藏"), batch);
                m_serverFavorite->setObjectName(QStringLiteral("serverFavorite"));
                connect(m_serverFavorite, &QPushButton::clicked, this, [this] {
                    // 选中的都收藏了 ⇒ 这一下是取消；否则把没收藏的补上。
                    const auto items = selectedServerItems();
                    bool all = !items.isEmpty();
                    for (const auto *item : items)
                        all = all && m_serverFavorites.contains(item->data(1, MainWindowUI::serverAddressRole()).toString());
                    for (const auto *item : items) {
                        const auto address = item->data(1, MainWindowUI::serverAddressRole()).toString();
                        if (m_serverFavorites.contains(address) == all) emit serverFavoriteRequested(address, !all);
                    }
                    // The host acknowledges persistence through setServerFavorites.
                    updateServerSelectionActions();
                });
                // 和文件页批量行同一套按钮（InstanceFilesPage::markSelectionAction）：图标 + 字，
                // 排不下时只留图标（见 fitServerSelectionActions）。
                using Icon = InstanceFilesPage::SelectionIcon;
                for (const auto &[button, icon] : {std::pair{m_serverJoin, Icon::Join}, std::pair{m_serverEdit, Icon::Edit},
                                                   std::pair{m_serverFavorite, Icon::Favorite},
                                                   std::pair{m_serverDelete, Icon::Delete}}) {
                    const bool visible = button != m_serverJoin || !button->isHidden();
                    button->setParent(batch);
                    InstanceFilesPage::markSelectionAction(button, icon);
                    batchRow->addWidget(button);
                    button->setVisible(visible);
                }
                auto *batchMore = new QPushButton(tr("更多"), batch);
                batchMore->setObjectName(QStringLiteral("serverBatchMore"));
                batchMore->setToolTip(batchMore->text());
                InstanceFilesPage::markSelectionAction(batchMore, Icon::More);
                connect(batchMore, &QPushButton::clicked, this, [this, batchMore] {
                    const auto items = selectedServerItems();
                    QMenu menu(this);
                    Popups::suppressAnchorReplay(&menu, batchMore);
                    auto *copy = menu.addAction(serverMenuCopyText());
                    copy->setObjectName(QStringLiteral("serverBatchCopyAddress"));
                    copy->setEnabled(items.size() == 1);
                    connect(copy, &QAction::triggered, this, [this, items] {
                        emit copyServerAddressRequested(items.first()->data(1, MainWindowUI::serverAddressRole()).toString());
                    });
                    menu.exec(batchMore->mapToGlobal(QPoint(0, batchMore->height())));
                });
                batchRow->addWidget(batchMore);
                batchRow->addStretch(1);
                auto *clear = new QPushButton(tr("清除选择"), batch);
                clear->setObjectName(QStringLiteral("serverClearSelection"));
                clear->setToolTip(clear->text());
                InstanceFilesPage::markSelectionAction(clear, Icon::ClearSelection);
                connect(clear, &QPushButton::clicked, this, [this] { m_serverTree->clearSelection(); });
                batchRow->addWidget(clear);
                m_serverActionStack->addWidget(idle);
                m_serverActionStack->addWidget(batch);
                m_serverActionStack->setFixedHeight(actionButtonHeight());
                m_serverActionStack->installEventFilter(this);  // 宽度一变重排批量行（fitServerSelectionActions）
                Theme::addScrollGutterAligned(layout, m_serverActionStack);

                m_serverNotice = new QLabel(page);
                m_serverNotice->setObjectName(serverNoticeName());
                m_serverNotice->setWordWrap(true);
                m_serverNotice->setAlignment(Qt::AlignCenter);
                // 空状态居中占满表的位置。直接进页布局（不套一层对齐行）：藏起来时才不分走伸展空间。
                m_serverNotice->setContentsMargins(0, 0, Theme::scrollBarGutterInset(), 0);
                layout->addWidget(m_serverNotice, 1);

                m_serverTree = new QTreeWidget(page);
                m_serverTree->setObjectName(serverTreeName());
                m_serverTree->setHeaderLabels({serverNameColumnText(), serverAddressColumnText(),
                                               serverStatusColumnText()});
                // 「一行一个服务器」是平表不是树：不要每行前面那个展开三角。
                m_serverTree->setRootIsDecorated(false);
                m_serverTree->setUniformRowHeights(true);
                m_serverTree->setSelectionMode(QAbstractItemView::ExtendedSelection);
                m_serverTree->setEditTriggers(QAbstractItemView::NoEditTriggers);
                // 状态那一格是两行（`42 ms` / `7/20 人`，见 setServerStatuses）：
                // 这一句是那个换行**真的会换行**的前提 —— 条目代理只在开了 wordWrap 时
                // 才把正文按 QTextLayout 摆，否则那一格里会是"42 ms / 7/20 人"一行
                // （`\n` 被当成一个看不见的字符）。第 0 列不受影响：那两行是代理自己画的。
                m_serverTree->setWordWrap(true);

                // ---------- 三栏的宽度怎么分 ----------
                //
                // 默认是"最后一列吃掉多出来的宽度"，那样一来左边两行 MOTD 会被状态那一栏
                // 挤掉一大截，动不动就出省略号（MOTD 要能显示全）。
                // 这里让**第 0 列把剩下的全吃掉**，另外两列各占自己需要的那点地方 ——
                // · 地址那一栏按原文显示，放不下时省略中间（ServerAddressDelegate）；
                // · 状态那一栏按内容定宽（两行里更宽的那一行），文字**靠右**，所以整栏
                // 贴着右边停住、不跟着窗口一起长。
                QHeaderView *header = m_serverTree->header();
                if (header != nullptr) {
                    header->setStretchLastSection(false);
                    header->setSectionResizeMode(0, QHeaderView::Stretch);
                    header->setSectionResizeMode(1, QHeaderView::Interactive);
                    header->setSectionResizeMode(2, QHeaderView::Interactive);
                    m_serverTree->setColumnWidth(1, 240);
                    m_serverTree->setColumnWidth(2, 144);
                }
                // 表头那一格也跟着靠右，不然「状态」两个字会和它底下的数字错开一个身位。
                m_serverTree->headerItem()->setTextAlignment(2, Qt::AlignRight | Qt::AlignVCenter);
                // 名字那一格画成**两行式的行**：前面一枚服务器图标、名字一行、底下小字一行
                // （那就是 MOTD）。和版本树/下载页那几张表是同一个代理 —— 一份实现多处用。
                // 只有第 0 列挂它（另外两列是普通的地址和状态）。
                m_serverTree->setItemDelegateForColumn(
                    0, new VersionTreeDelegate(m_serverTree, /*leafArrow=*/false,
                                               MainWindowUI::serverIconSize()));
                m_serverTree->setItemDelegateForColumn(1, new ServerAddressDelegate(m_serverTree));
                // 图标从表头字那条竖线起（代理自己只让 versionTreeRowPadding()，表头让 cellTextInset()）。
                m_serverTree->setProperty("wtfmlRowLeftPad",
                    DesignDefaults::cellTextInset() - MainWindowUI::versionTreeRowPadding());
                // 选中 / 悬停底和文件列表行同一块：整行一块圆角，不按列断开。
                m_serverTree->setProperty(DesignDefaults::fileRowBlockProperty(), true);
                // 悬停底色由代理画（`Theme::rowHoverFill()`），但那一位 `State_MouseOver` 是**视图**填的。
                // 少了这一句，代理里那段一个字都不会生效 —— 不报错、断言也不一定先红，屏幕上就是"悬停没反应"。
                m_serverTree->setMouseTracking(true);
                // 行高**不是**那个常数：这一列逐条 `setSizeHint` 成 `serverRowHeight()`
                // （= versionTreeRowHeight() + 18 = 64，见下面「46 px 装不下」那一句），
                // 这一句是按同一档告诉控件"图标那一格有多大" —— 下载页那几张表也是这么配的
                // （见 MainWindowUI 里 resourceTreeIconSize() 那两行），不配的话条目自带的
                // 图标会被另算一遍尺寸。
                m_serverTree->setIconSize(
                    QSize(MainWindowUI::serverIconSize(), MainWindowUI::serverIconSize()));
                // 右键整行弹出「加入 / 编辑 / 复制地址」（popUpServerMenu()）。走
                // `Qt::CustomContextMenu` 拿"在哪儿按的"这个坐标。
                //
                // NOTE: 不用 QMenu（更别说 QMenu::exec()）：仓库里那几块浮层一律是
                // Qt::Popup 手搭的，理由写在 MainWindowUI.hpp 里 folderMenuName()
                // 那段（offscreen 上的验证工程驱动不了 exec()）。
                m_serverTree->setContextMenuPolicy(Qt::CustomContextMenu);
                ItemViewContextMenu::install(m_serverTree);  // 菜单键 / Shift+F10：弹在当前行
                connect(m_serverTree, &QTreeWidget::customContextMenuRequested, this,
                        [this](const QPoint &pos) {
                            // pos 是 viewport 坐标（条目视图自己就是这么发的）。
                            if (m_serverTree != nullptr) {
                                popUpServerMenu(m_serverTree->itemAt(pos), m_serverTree->viewport()->mapToGlobal(pos));
                            }
                        });
                // 「编辑」和「加入」靠"选中了哪一行"活着：选一下重算一次
                // 那两颗的灰/亮。别的什么都不做 —— 这一发只跟那两颗按钮有关。
                connect(m_serverTree, &QTreeWidget::itemSelectionChanged, this,
                        &InstanceSettingsDialog::updateServerSelectionActions);
                // 初值：现在一条都没有 ⇒ 那两颗是灰的。setServerList() 每次换表还会再喊一遍。
                updateServerSelectionActions();
                Theme::applyViewportScrollGutter(m_serverTree);
                layout->addWidget(m_serverTree, 1);
                // 展开/折叠动画（规则见 ui/Animations.hpp）。
                Anim::animateExpansion(m_serverTree);

                m_serverTree->setToolTip(filesHint(QStringLiteral("server")));
            }
            // 页可能是**先收到列表、后建出来**的（调用方开页那一刻就调 setServerList()）：
            // 把存着的那一份摆上去；一次都没收到过就是"还没读到" —— 露出一张空表格比
            // 说一句话更像坏了（验证工程里那些只验结构的构造点走的就是这一支）。
            replayServerPage();
        }
}

