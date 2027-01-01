/**
 * @file InstanceUpdateFlow.cpp
 * @brief 将目标核心安装与当前实例更新串联；只使用现有下载器和快照事务。
 */
#include "InstanceUpdateFlow.hpp"
#include "InputSizing.hpp"
#include "TextMarks.hpp"
#include "MainWindow.hpp"
#include "InstanceSettingsDialog.hpp"
#include "InstanceUpdateWizard.hpp"
#include "WheelSafeComboBox.hpp"
#include "InstanceUpgradePage.hpp"
#include "UpgradeReportDialog.hpp"
#include "UpgradeHistoryDialog.hpp"
#include "MainWindowUI.hpp"
#include "InlineMessage.hpp"
#include "LoadingState.hpp"
#include "Theme.hpp"
#include "controllers/DownloadQueueController.hpp"
#include "controllers/ImportController.hpp"
#include "controllers/InstanceTransferController.hpp"
#include "controllers/InstancePagesController.hpp"
#include "controllers/DownloadCompletionController.hpp"
#include "controllers/ActivityCenterController.hpp"
#include "controllers/InstallPageController.hpp"
#include "controllers/DownloadTaskLedgerController.hpp"
#include "controllers/AgentController.hpp"
#include "agent/AgentDiagnosticProjection.hpp"
#include "agent/AgentRedaction.hpp"
#include "download/ModNameIndex.hpp"
#include "download/ResourceStore.hpp"
#include "manage/VersionManager.hpp"
#include "operations/InstanceUpgrade.hpp"
#include "operations/UpgradePageState.hpp"
#include "operations/TransferPlanner.hpp"
#include "operations/UpgradeReport.hpp"
#include "operations/UpgradeHistory.hpp"
#include "operations/UpgradeModPreflight.hpp"
#include "operations/UpgradeAttemptMemory.hpp"
#include "operations/OperationReport.hpp"
#include "presets/PresetModInstaller.hpp"
#include "controllers/UpgradeAssessment.hpp"
#include "manage/FolderManager.hpp"
#include "manage/InstanceFiles.hpp"
#include "manage/BackupFiles.hpp"
#include "launcher/LauncherManager.hpp"
#include "settings/GlobalJavaSettings.hpp"
#include "settings/EffectiveJavaSettings.hpp"
#include <QStorageInfo>
#include <QCryptographicHash>
#include "settings/LauncherSettings.hpp"
#include "util/AppPaths.hpp"
#include <QComboBox>
#include <QCompleter>
#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFutureWatcher>
#include <QtConcurrent/QtConcurrentRun>
#include <QFileInfo>
#include <QFrame>
#include <QHeaderView>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QLockFile>
#include <QPlainTextEdit>
#include <QPointer>
#include <QScrollArea>
#include <QScrollBar>
#include <QPainter>
#include <QStyledItemDelegate>
#include <QStyle>
#include <QTextLayout>
#include <QTextOption>
#include <QtMath>
#include <QPushButton>
#include <QSignalBlocker>
#include <QTimer>
#include <QTemporaryDir>
#include <QTreeWidget>
#include <QTreeWidgetItemIterator>
#include <QUuid>
#include <QVBoxLayout>
#include <memory>

namespace {

/// 交给智能体的失败明细：遮凭据，再把本机路径、账户与硬件痕迹换成占位符（与日志工具同一套）。
/// 这段正文会原样进模型上下文，不能带着盘符与用户名。
QString handoffFailureText(const OperationReport::Report &report) {
    return AgentDiagnosticProjection::scrubLogText(
               AgentRedaction::redact(report.failureText()).text)
        .left(2000);
}

/// 报告条目的路径只接受「相对、`/` 分隔、没有 `..`」的形状（`OperationReport::fromJson` 的判据）。
/// 平台给的文件名 / 项目键先过这一遍，认不出来的字符换成 `_`，整段认不出就回空串。
QString modEntrySegment(QString text) {
    text = QFileInfo(text).fileName();
    QString out;
    out.reserve(text.size());
    for (const QChar ch : text) {
        // 空格是合法路径字符，照留；换行 / 制表符这类控制字符会打乱原因报告的排版，换掉。
        out.append(ch == u'\\' || ch == u'/' || ch == u':'
                           || ch.category() == QChar::Other_Control
                       ? QChar(QLatin1Char('_'))
                       : ch);
    }
    while (out.startsWith(QLatin1Char('.'))) out.remove(0, 1);
    return out.size() > 200 ? out.left(200) : out;
}

/// 条目路径：有文件名就 `mods/<文件名>`，没有（没选中发行版）就用项目键。
QString modEntryPath(const QString &filename, const QString &projectKey) {
    const QString file = modEntrySegment(filename);
    if (!file.isEmpty()) return QStringLiteral("mods/") + file;
    QString key = projectKey;
    key.replace(QLatin1Char(':'), QLatin1Char('-'));
    const QString segment = modEntrySegment(key);
    return segment.isEmpty() ? QStringLiteral("unknown") : segment;
}

/// 一条失败项 → 报告条目：哪个模组、哪一版、缺哪个前置、这个前置支持哪些加载器。
/// 人读的那几行在 `reason`，机器读的那几格在 `detail`（`operations.report` 原样带给智能体）。
OperationReport::Entry modFailureEntry(const Presets::PresetModInstaller::FailureItem &item) {
    OperationReport::Entry entry;
    entry.path = modEntryPath(item.filename, item.projectKey);
    entry.state = OperationReport::EntryState::Failed;
    QStringList lines;
    lines.append(item.projectKey.isEmpty()
                     ? QObject::tr("%1：%2").arg(item.title, item.problem)
                     : QObject::tr("%1（%2）：%3").arg(item.title, item.projectKey, item.problem));
    QStringList facts;
    if (!item.versionId.isEmpty()) {
        facts.append(item.versionNumber.isEmpty()
                         ? QObject::tr("发行版 %1").arg(item.versionId)
                         : QObject::tr("发行版 %1（版本号 %2）").arg(item.versionId, item.versionNumber));
    }
    if (!item.filename.isEmpty()) facts.append(QObject::tr("文件 %1").arg(item.filename));
    if (!item.loaders.isEmpty()) {
        facts.append(QObject::tr("支持加载器 %1").arg(item.loaders.join(QObject::tr("、"))));
    }
    if (!facts.isEmpty()) lines.append(facts.join(QObject::tr("；")));
    QJsonArray dependencies;
    for (const auto &dependency : item.dependencies) {
        lines.append(QObject::tr("前置 %1（%2）：%3；支持加载器：%4")
                         .arg(dependency.title, dependency.projectKey,
                              dependency.resolved ? QObject::tr("已解决") : QObject::tr("未解决"),
                              dependency.loaders.isEmpty()
                                  ? QObject::tr("平台未返回发行版")
                                  : dependency.loaders.join(QObject::tr("、"))));
        dependencies.append(QJsonObject{{QStringLiteral("project"), dependency.projectKey},
                                        {QStringLiteral("title"), dependency.title},
                                        {QStringLiteral("loaders"),
                                         QJsonArray::fromStringList(dependency.loaders)},
                                        {QStringLiteral("resolved"), dependency.resolved}});
    }
    lines.append(item.details);
    entry.reason = lines.join(QLatin1Char('\n'));
    entry.detail = QJsonObject{{QStringLiteral("project"), item.projectKey},
                               {QStringLiteral("title"), item.title},
                               {QStringLiteral("filename"), item.filename},
                               {QStringLiteral("versionId"), item.versionId},
                               {QStringLiteral("versionNumber"), item.versionNumber},
                               {QStringLiteral("status"), item.statusText},
                               {QStringLiteral("fromDependency"), item.fromDependency},
                               {QStringLiteral("loaders"), QJsonArray::fromStringList(item.loaders)},
                               {QStringLiteral("dependencies"), dependencies}};
    return entry;
}

/// 只知道项目键的那两条路（预览与下载不一致、平台上没拿到文件）。
OperationReport::Entry modProjectEntry(const QString &projectKey, const QString &problem) {
    OperationReport::Entry entry;
    entry.path = modEntryPath(QString(), projectKey);
    entry.state = OperationReport::EntryState::Failed;
    entry.reason = projectKey.isEmpty() ? problem : QObject::tr("%1：%2").arg(projectKey, problem);
    entry.detail = QJsonObject{{QStringLiteral("project"), projectKey}};
    return entry;
}

/// 计划里这一行被精确前置锁（父发行版声明了 `version_id`）定到哪一版、是谁锁的；没被锁回空串。
/// 失败原因里带上它，才说得清「为什么这一行不是平台最新版」。
QString pinNoteSuffix(const Presets::ModInstallPlan &plan, const QString &projectKey) {
    for (const Presets::ModInstallRow &row : plan.rows) {
        if (row.key != projectKey || row.pinSources.isEmpty()) continue;
        return QLatin1Char('\n')
               + QObject::tr("计划里这一行按「%1」的精确前置要求锁在发行版 %2。")
                     .arg(row.pinSources.join(QObject::tr("、")), row.pinnedVersionId);
    }
    return {};
}

class ExecutionStepDelegate final : public QStyledItemDelegate {
public:
    explicit ExecutionStepDelegate(QObject *parent = nullptr) : QStyledItemDelegate(parent) {}

    /// 列表算行高时 `option.rect` 可能还没有宽度（0 / -1）。那时改用控件自身宽度，
    /// 否则会按 1 px 换行，算出一行一个字、行高几层楼。
    static int textWidthFor(const QStyleOptionViewItem &option) {
        int width = option.rect.width();
        if (width <= 0 && option.widget != nullptr) width = option.widget->width();
        return qMax(1, width - 36);
    }

    QSize sizeHint(const QStyleOptionViewItem &option,
                   const QModelIndex &index) const override {
        QStyleOptionViewItem item(option);
        initStyleOption(&item, index);
        const int textWidth = textWidthFor(option);
        QTextLayout layout(index.data(Qt::DisplayRole).toString(), item.font);
        QTextOption textOption;
        textOption.setWrapMode(QTextOption::WrapAtWordBoundaryOrAnywhere);
        layout.setTextOption(textOption);
        qreal height = 0;
        layout.beginLayout();
        while (true) {
            QTextLine line = layout.createLine();
            if (!line.isValid()) break;
            line.setLineWidth(textWidth);
            height += line.height();
        }
        layout.endLayout();
        return QSize(option.rect.width(), qMax(30, qCeil(height) + 10));
    }

    void paint(QPainter *painter, const QStyleOptionViewItem &option,
               const QModelIndex &index) const override {
        QStyleOptionViewItem item(option);
        initStyleOption(&item, index);
        const QString text = index.data(Qt::DisplayRole).toString();
        item.text.clear();
        if (option.widget != nullptr) {
            option.widget->style()->drawControl(QStyle::CE_ItemViewItem, &item, painter, option.widget);
        } else {
            painter->fillRect(option.rect, option.palette.base());
        }

        const int state = index.data(Qt::UserRole).toInt();
        if (state < 0) return;
        const QRect box(option.rect.left() + 8, option.rect.center().y() - 8, 16, 16);
        const QColor primary = Theme::tokens().primary;
        const QColor muted = Theme::tokens().text;
        const QColor danger = Theme::tokens().danger;
        painter->save();
        painter->setRenderHint(QPainter::Antialiasing);
        painter->setPen(Qt::NoPen);
        if (state == int(Tasks::TaskStepState::Done)) {
            painter->setBrush(primary);
            painter->drawEllipse(box);
            QPen pen(Qt::white, 1.8, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
            painter->setPen(pen);
            painter->drawLine(box.left() + 4, box.center().y(), box.left() + 7, box.bottom() - 4);
            painter->drawLine(box.left() + 7, box.bottom() - 4, box.right() - 3, box.top() + 4);
        } else if (state == int(Tasks::TaskStepState::Failed)) {
            painter->setPen(QPen(danger, 2.0, Qt::SolidLine, Qt::RoundCap));
            painter->drawLine(box.left() + 4, box.top() + 4, box.right() - 4, box.bottom() - 4);
            painter->drawLine(box.right() - 4, box.top() + 4, box.left() + 4, box.bottom() - 4);
        } else if (state == int(Tasks::TaskStepState::Running)) {
            painter->setPen(QPen(primary, 2.0, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
            painter->drawLine(box.left() + 3, box.center().y(), box.right() - 4, box.center().y());
            painter->drawLine(box.right() - 4, box.center().y(), box.right() - 8, box.top() + 4);
            painter->drawLine(box.right() - 4, box.center().y(), box.right() - 8, box.bottom() - 4);
        } else {
            painter->setBrush(muted);
            painter->drawEllipse(QRect(box.left() + 5, box.top() + 5, 6, 6));
        }
        painter->setPen(item.palette.color(QPalette::Text));
        QTextLayout layout(text, item.font);
        QTextOption textOption;
        textOption.setWrapMode(QTextOption::WrapAtWordBoundaryOrAnywhere);
        layout.setTextOption(textOption);
        const int textWidth = textWidthFor(option);
        qreal textHeight = 0;
        QList<QTextLine> lines;
        layout.beginLayout();
        while (true) {
            QTextLine line = layout.createLine();
            if (!line.isValid()) break;
            line.setLineWidth(textWidth);
            textHeight += line.height();
            lines.append(line);
        }
        layout.endLayout();
        qreal y = option.rect.top() + qMax<qreal>(5, (option.rect.height() - textHeight) / 2.0);
        for (const QTextLine &line : lines) {
            line.draw(painter, QPointF(option.rect.left() + 28, y));
            y += line.height();
        }
        painter->restore();
    }
};

// 每个向导绑定一份实例。目录遍历只在切到原地升级时进入工作线程。
struct InPlaceSpaceCache {
    QFuture<InstanceUpgrade::SpaceEstimate> future;
    qint64 requestedAt = 0;

    InstanceUpgrade::SpaceEstimate get(const QString &gameDir, const QString &id, bool refresh = false) {
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        if (!requestedAt || (refresh && future.isFinished() && now - requestedAt > 30000)) {
            requestedAt = now;
            future = QtConcurrent::run([gameDir, id] {
                return InstanceUpgrade::estimateInPlaceSpace(gameDir, id);
            });
        }
        return future.isFinished() ? future.result() : InstanceUpgrade::SpaceEstimate{};
    }
};

// 仅传递本次勾选且与预览文件相同的候选。缺少依赖声明时安装器仍会查询平台。
QHash<QString, ResourceCatalog::VersionEntry> previewVersions(
    const QHash<QString, QVariantMap> &selectedByProject) {
    QHash<QString, ResourceCatalog::VersionEntry> result;
    for (auto it = selectedByProject.cbegin(); it != selectedByProject.cend(); ++it) {
        const auto &info = it.value();
        const auto version = info.value(QStringLiteral("previewVersion")).value<ResourceCatalog::VersionEntry>();
        const auto *file = version.primaryFile();
        if (!file || version.projectId.isEmpty() || version.projectId != info.value(QStringLiteral("projectId")).toString()
            || version.id != info.value(QStringLiteral("versionId")).toString()
            || file->filename != info.value(QStringLiteral("fileName")).toString()
            || file->sha1.compare(info.value(QStringLiteral("sha1")).toString(), Qt::CaseInsensitive) != 0
            || file->size != info.value(QStringLiteral("size")).toLongLong()) continue;
        result.insert(it.key(), version);
    }
    return result;
}

struct ReviewedMods {
    qulonglong revision = 0;
    bool include = false;
    QStringList keep, replace;
    QVariantMap info;
    int pending = 0;
    QString preview;
};

struct Selection {
    QString root, source, game, loader, loaderVersion, core, coreDir, coreBaseRoot, coreLockPath, problem;
    std::unique_ptr<QLockFile> coreLock;
    bool preparing = false;
    bool executing = false;
    bool finished = false;
    bool requiresReload = false;
    bool evaluated = false;
    Tasks::TaskId firstTask = 0;
    /// 这一趟「更新实例」的父任务：准备核心 / 复制 / 快照 / 发布都只是它的步骤。
    /// 任务中心只露这一行（子任务由 `TaskManager::beginChild()` 收在它底下）。
    Tasks::TaskId parent = 0;
    /// 准备阶段用户按了取消（与"失败"分开收尾）。
    bool prepCancelled = false;
    /// 正在下载平台适配模组（这一段可取消，取消后整趟回滚）。
    bool downloading = false;
    QPointer<Presets::PresetModInstaller> modInstaller;
    QString modStageDir;
    /// 替换阶段的报告编号与实际文件清单：引擎在**应用阶段**失败时也要写同一种原因报告。
    QString replacementReportId;
    QStringList replacementPreview;
    bool engineCancelled = false;
    /// 只读依赖预检（#469）：方案指纹、结论与正在跑的那一趟。
    /// 指纹相同 ⇒ 结论仍然成立；换了目标或改了任何一行选择 ⇒ 指纹变、结论作废。
    QString preflightKey;
    bool preflighting = false;
    int preflightChecked = 0;
    int resolvedCount = 0;
    int discoveredCount = 0;
    QHash<QString, ResourceCatalog::VersionEntry> checkedVersions;
    UpgradeModPreflight::VersionConflict conflict;
    ResourceCatalog::VersionEntry suggested;
    QString suggestionKey;
    bool findingSuggestion = false;
    UpgradeModPreflight::Verdict preflight;
    QPointer<Presets::PresetModInstaller> preflightInstaller;
    /// 预检用的空根：和真正下载时同一套判据（目标里什么都没有 ⇒ 前置全部要能解）。
    std::unique_ptr<QTemporaryDir> preflightRoot;
    /// 这一趟执行开始时的方案指纹：失败结论按它记住，成功后按它清掉。
    QString attemptKey;

    void clearStagedCore() {
        const QString dir = coreDir;
        const QString base = coreBaseRoot;
        const QString lockPath = coreLockPath;
        core.clear();
        coreDir.clear();
        coreBaseRoot.clear();
        coreLockPath.clear();
        if (!dir.isEmpty() && !base.isEmpty()) {
            removeWorkDirSafely(base, dir);
        }
        if (coreLock) {
            coreLock->unlock();
            coreLock.reset();
        }
        if (!lockPath.isEmpty()) {
            QFile::remove(lockPath);
        }
    }

    ~Selection() {
        clearStagedCore();
    }
};
VersionManager::LoaderKind loaderKind(const QString &id) {
    if (id == QStringLiteral("forge")) return VersionManager::LoaderKind::Forge;
    if (id == QStringLiteral("neoforge")) return VersionManager::LoaderKind::NeoForge;
    if (id == QStringLiteral("optifine")) return VersionManager::LoaderKind::OptiFine;
    if (id == QStringLiteral("quilt")) return VersionManager::LoaderKind::Quilt;
    return VersionManager::LoaderKind::Fabric;
}
}

void InstanceUpdateFlow::attach(MainWindow *owner, InstanceSettingsDialog *dialog, const QString &sourceId) {
    dialog->setProperty("modernUpgradeFlow", true);
    auto *legacy = dialog->findChild<QComboBox *>(InstanceSettingsDialog::transferTargetComboName("upgrade"));
    auto *tree = dialog->findChild<QTreeWidget *>("instanceUpgradeModChecks");
    auto *plan = dialog->findChild<QPlainTextEdit *>(InstanceSettingsDialog::transferPlanTextName("upgrade"));
    auto *scopes = dialog->findChild<QListWidget *>(InstanceSettingsDialog::transferItemsListName("upgrade"));
    if (!legacy || !tree || !plan || !scopes) {
        // 「升级」那一页是**第一次切过去才建**的（见 InstanceSettingsDialog::ensurePage()），
        // 开页这一刻这一页还不存在 —— 这一趟先什么都不接，等它真的建出来再接一遍。
        // 连接挂在一个自毁的小对象上：接上一次就断（同一个对话框只该接一遍）；页一直没建
        // 就跟着对话框一起没。
        auto *once = new QObject(dialog);
        QObject::connect(dialog, &InstanceSettingsDialog::pageBuilt, once,
                         [owner, dialog, sourceId, once](const QString &key) {
                             if (key != QStringLiteral("upgrade")) {
                                 return;
                             }
                             once->deleteLater();
                             InstanceUpdateFlow::attach(owner, dialog, sourceId);
                         });
        return;
    }
    auto *page = legacy->parentWidget();
    auto *layout = qobject_cast<QVBoxLayout *>(page->layout());
    if (!layout) return;
    // Legacy transfer controls remain available to migration and compatibility tests,
    // but are not presented as a second update workflow.
    for (int i = 0; i < layout->count(); ++i) {
        if (auto *row = layout->itemAt(i)->layout()) {
            bool targetRow = false;
            for (int j = 0; j < row->count(); ++j) if (row->itemAt(j)->widget() == legacy) targetRow = true;
            if (targetRow) for (int j = 0; j < row->count(); ++j) if (auto *widget = row->itemAt(j)->widget()) widget->hide();
        }
    }
    scopes->parentWidget()->hide();
    for (const auto &name : {InstanceSettingsDialog::transferApplyButtonName("upgrade"),
            QStringLiteral("instanceUpgradeInPlaceButton"), QStringLiteral("instanceUpgradePrepareTarget"),
            QStringLiteral("instanceUpgradeRollbackButton")})
        if (auto *button = dialog->findChild<QPushButton *>(name)) button->hide();
    tree->setHeaderLabels({QObject::tr("当前模组"), QObject::tr("兼容检查"), QObject::tr("依据"), QObject::tr("更新时处理")});
    tree->header()->setSectionResizeMode(3, QHeaderView::ResizeToContents);
    tree->setColumnWidth(1, 220);
    plan->setFixedHeight(74);

    auto state = std::make_shared<Selection>();
    const auto spaceCache = std::make_shared<InPlaceSpaceCache>();
    state->root = AppPaths::minecraftDir(); state->source = sourceId;
    // 目标 Java 主版本只问一次：模组的 Java 要求要和**真正会跑游戏的这份 Java** 比，
    // 而不是和"这个版本最低要哪一版"比。拿不到时记 0，评估层会把它写成"未确认"。
    // 探 Java 要起 java.exe（没有 release 的运行时尤其慢）；打开设置时只记路径，
    // 等真的做升级评估时再探（UpgradeAssessment 里）。
    const auto java = javaOverrideFromJson(owner->m_versionManager->versionMeta(sourceId));
    const QString runtime = java.usesAutomaticJava(owner->m_javaSettings->autoSelectJava())
        ? QString() : java.javaPath.value_or(owner->m_javaSettings->javaPath());
    dialog->setProperty("upgradeRuntimeJavaPath", runtime);
    dialog->setProperty("upgradeRuntimeJavaMajor", 0);
    const auto source = owner->m_versionManager->displayParts(sourceId);
    // 来源实例的加载器名 / 版本走 `InstancePagesController::loaderName()`，**不读
    // `source.loaderName`**：那一格只有我们自己的安装器会写，PCL / HMCL 合并出来的实例
    // （加载器只写在版本 json 的 `libraries` 里）在那儿是空的 —— 于是这一页说「纯原版」、
    // 默认选中「纯原版」、计划按原版评估模组兼容。
    QString sourceLoaderVersion;
    const QString sourceLoader = InstancePagesController::loaderName(
        source, owner->m_versionManager, &sourceLoaderVersion);
    for (const auto &task : owner->m_activityCenter->tasks()->all()) state->firstTask = qMax(state->firstTask, task.id);
    auto *selectors = new QWidget(page);
    selectors->setObjectName("instanceUpdateSelectors");
    auto *selectorLayout = new QVBoxLayout(selectors);
    selectorLayout->setContentsMargins(16, 12, 16, 12);
    auto *sourceContext = new QLabel(QObject::tr("当前实例：%1\nMinecraft %2 / %3\n\n请选择更新后的游戏与加载器版本。下一步检查现有模组，确认前不会修改实例。")
        .arg(sourceId, source.realVersion, sourceLoader.isEmpty() ? QObject::tr("纯原版") : sourceLoader), selectors);
    sourceContext->setWordWrap(true); selectorLayout->addWidget(sourceContext);
    selectorLayout->addSpacing(16);
    auto *row = new QHBoxLayout;
    auto *game = new QComboBox(selectors); game->setObjectName("instanceUpdateGame");
    game->setEditable(true); game->setInsertPolicy(QComboBox::NoInsert);
    game->completer()->setFilterMode(Qt::MatchContains);
    game->completer()->setCompletionMode(QCompleter::PopupCompletion);
    game->lineEdit()->setPlaceholderText(QObject::tr("搜索 Minecraft 版本"));
    auto *loader = new QComboBox(selectors); loader->setObjectName("instanceUpdateLoader");
    for (const auto &id : {QString(), QStringLiteral("fabric"), QStringLiteral("forge"),
                           QStringLiteral("neoforge"), QStringLiteral("optifine"),
                           QStringLiteral("quilt")})
        loader->addItem(id.isEmpty() ? QObject::tr("纯原版") : id, id);
    loader->setCurrentIndex(qMax(0, loader->findData(sourceLoader.toLower())));
    auto *loaderVersion = new QComboBox(selectors); loaderVersion->setObjectName("instanceUpdateLoaderVersion");
    row->addWidget(new QLabel(QObject::tr("1. 更新到"), selectors)); row->addWidget(game, 2);
    row->addWidget(loader, 1); row->addWidget(loaderVersion, 1);
    auto *retry = new QPushButton(QObject::tr("刷新"), selectors); retry->setObjectName("instanceUpdateRefresh");
    Theme::markButton(retry, Theme::ButtonKind::Neutral); row->addWidget(retry);
    selectorLayout->addLayout(row);
    selectorLayout->addStretch();
    auto *modeRow = new QHBoxLayout;
    auto *mode = new QComboBox(selectors); mode->setObjectName("instanceUpdateMode");
    mode->addItem(QObject::tr("创建更新副本（保留原实例）"), false);
    mode->addItem(QObject::tr("更新当前实例（先完整快照）"), true);
    auto *copyName = new QLineEdit(sourceId + QObject::tr("-更新副本"), selectors);
    copyName->setObjectName("instanceUpdateCopyName"); copyName->setPlaceholderText(QObject::tr("更新副本名称"));
    InputSizing::shortValue(copyName, InputSizing::kNameChars, InputSizing::Script::Han);
    modeRow->addWidget(new QLabel(QObject::tr("2. 更新方式"), selectors)); modeRow->addWidget(mode, 1); modeRow->addWidget(copyName, 1);
    modeRow->setContentsMargins(0, 0, 0, 0);
    auto *modePanel = new QWidget(page); modePanel->setLayout(modeRow);
    auto *note = new QLabel(QObject::tr("本地文件不支持目标版本时，可改用平台适配版。请确认待处理项，下一步将核对所选模组的必要前置。"), page);
    note->setWordWrap(true);
    auto *status = new QLabel(page); status->setObjectName("instanceUpdateStatus"); status->setWordWrap(true);
    auto *start = new QPushButton(QObject::tr("开始更新"), page); start->setObjectName("instanceUpdateStart");
    Theme::markButton(start, Theme::ButtonKind::Primary); start->setAutoDefault(false);
    auto *rollback = new QPushButton(QObject::tr("回滚上次更新…"), page);
    Theme::markButton(rollback, Theme::ButtonKind::Neutral); rollback->setAutoDefault(false);
    QObject::connect(rollback, &QPushButton::clicked, dialog, [dialog] { emit dialog->rollbackUpgradeRequested(); });

    // Move the real controls into a native wizard. The wizard stays in the backing
    // dialog's QObject tree so assessment updates still find the same widgets.
    auto *review = new QWidget;
    auto *reviewLayout = new QVBoxLayout(review); reviewLayout->setContentsMargins(0, 0, 0, 0);
    reviewLayout->addWidget(note);
    auto *batchRow = new QHBoxLayout;
    QList<QPushButton *> bulkButtons;
    for (const bool keep : {true, false}) {
        auto *button = new QPushButton(keep ? QObject::tr("未确认项全部保留") : QObject::tr("未确认项全部禁用"), review);
        button->setObjectName(keep ? QStringLiteral("instanceUpdateKeepUnresolved")
                                   : QStringLiteral("instanceUpdateDisableUnresolved"));
        Theme::markButton(button, Theme::ButtonKind::Neutral); batchRow->addWidget(button);
        bulkButtons.append(button);
        QObject::connect(button, &QPushButton::clicked, dialog, [tree, keep] {
            for (QTreeWidgetItemIterator it(tree); *it; ++it) {
                auto *choice = qobject_cast<QComboBox *>(tree->itemWidget(*it, 3));
                if (!choice || choice->currentData().isValid()) continue;
                const int index = choice->findData(keep);
                if (index >= 0) choice->setCurrentIndex(index);
            }
        });
    }
    auto *stopQuery = new QPushButton(QObject::tr("停止平台查询，使用已有结果"), review);
    Theme::markButton(stopQuery, Theme::ButtonKind::Ghost); batchRow->addStretch(); batchRow->addWidget(stopQuery);
    QObject::connect(stopQuery, &QPushButton::clicked, dialog, [dialog] { emit dialog->stopUpgradeQueryRequested(); });
    reviewLayout->addLayout(batchRow);
    plan->hide();
    reviewLayout->addWidget(tree->parentWidget(), 1);
    auto *confirmation = new QWidget;
    auto *confirmLayout = new QVBoxLayout(confirmation);
    confirmLayout->setSpacing(8);
    confirmLayout->addWidget(modePanel);
    // 只读依赖预检（#469）：把「必要前置在目标版本上解不开」的模组在确认页点名出来，
    // 就地改选后这一页才能继续。结论与改选都只读盘，不下载任何东西。
    auto *preflightBox = new QWidget(confirmation);
    preflightBox->setObjectName("instanceUpdatePreflight");
    preflightBox->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Maximum);
    auto *preflightLayout = new QVBoxLayout(preflightBox);
    preflightLayout->setContentsMargins(0, 0, 0, 0);
    auto *preflightNote = new QLabel(preflightBox);
    preflightNote->setObjectName("instanceUpdatePreflightNote");
    preflightNote->setTextFormat(Qt::PlainText);
    preflightNote->setWordWrap(true);
    auto *preflightHeader = new QHBoxLayout;
    preflightHeader->addWidget(preflightNote, 1);
    auto *applySuggestion = new QPushButton(QObject::tr("采用建议版本"), preflightBox);
    applySuggestion->setObjectName("instanceUpdateApplySuggestedVersion");
    applySuggestion->setAutoDefault(false);
    applySuggestion->hide();
    Theme::markButton(applySuggestion, Theme::ButtonKind::Primary);
    preflightHeader->addWidget(applySuggestion);
    auto *retryPreflight = new QPushButton(QObject::tr("重新检查"), preflightBox);
    retryPreflight->setObjectName("instanceUpdateRetryPreflight");
    retryPreflight->setAutoDefault(false);
    Theme::markButton(retryPreflight, Theme::ButtonKind::Neutral);
    retryPreflight->hide();
    preflightHeader->addWidget(retryPreflight);
    preflightLayout->addLayout(preflightHeader);
    auto *preflightRows = new QTreeWidget(preflightBox);
    preflightRows->setObjectName("instanceUpdatePreflightRows");
    preflightRows->setRootIsDecorated(false);
    preflightRows->setHeaderLabels({QObject::tr("模组"), QObject::tr("必要前置解不开的原因"), QObject::tr("改选")});
    preflightRows->header()->setStretchLastSection(false);
    preflightRows->header()->setSectionResizeMode(1, QHeaderView::Stretch);
    preflightRows->header()->setSectionResizeMode(2, QHeaderView::ResizeToContents);
    preflightRows->hide();
    preflightLayout->addWidget(preflightRows, 1);
    confirmLayout->addWidget(preflightBox, 2);
    preflightBox->hide();
    // 预检结论始终在详情上方。摘要和清单共用剩余高度，各自滚动，避免窄窗时固定高度挤住提示。
    auto *details = new QHBoxLayout;
    details->setSpacing(16);
    auto *summaryColumn = new QVBoxLayout;
    summaryColumn->addWidget(new QLabel(QObject::tr("方案摘要"), confirmation));
    auto *summary = new QLabel;
    summary->setObjectName("instanceUpdateConfirmation");
    summary->setTextFormat(Qt::PlainText);
    summary->setAlignment(Qt::AlignLeft | Qt::AlignTop);
    summary->setWordWrap(true);
    auto *summaryScroll = new QScrollArea(confirmation);
    summaryScroll->setObjectName("instanceUpdateConfirmationScroll");
    summaryScroll->setFrameShape(QFrame::NoFrame);
    summaryScroll->setWidgetResizable(true);
    summaryScroll->setWidget(summary);
    summaryColumn->addWidget(summaryScroll, 1);
    details->addLayout(summaryColumn, 2);
    auto *changesColumn = new QVBoxLayout;
    changesColumn->addWidget(new QLabel(QObject::tr("文件变更"), confirmation));
    auto *changes = new QPlainTextEdit(confirmation);
    changes->setObjectName("instanceUpdateChanges");
    changes->setReadOnly(true);
    changes->setWordWrapMode(QTextOption::WrapAtWordBoundaryOrAnywhere);
    changesColumn->addWidget(changes, 1);
    details->addLayout(changesColumn, 3);
    confirmLayout->addLayout(details, 3);
    auto *progress = new QWidget;
    auto *progressLayout = new QVBoxLayout(progress); progressLayout->addWidget(status);
    auto *steps = new QListWidget(progress); steps->setObjectName("instanceUpdateExecutionSteps");
    steps->setSelectionMode(QAbstractItemView::NoSelection); progressLayout->addWidget(steps, 1);
    steps->setWordWrap(true);
    steps->setTextElideMode(Qt::ElideNone);
    steps->setItemDelegate(new ExecutionStepDelegate(steps));
    // 进度列表 / 变更清单：无硬描边的淡色圆角面板（颜色跟着主题走）。
    for (QWidget *panel : {static_cast<QWidget *>(steps), static_cast<QWidget *>(changes)}) {
        const auto paintPanel = [panel] {
            panel->setStyleSheet(QStringLiteral("#%1 { border: none; border-radius: 10px; background: %2; padding: 6px; }")
                                     .arg(panel->objectName(), Theme::tokens().hover.name(QColor::HexArgb)));
        };
        paintPanel();
        Theme::follow(panel, paintPanel);
    }
    // 空的时候在面板正中写一句灰字，不留一块空框。
    auto *stepsEmpty = new QLabel(QObject::tr("点击「开始更新」后在此处显示进度"), steps->viewport());
    stepsEmpty->setObjectName("instanceUpdateExecutionStepsEmpty");
    stepsEmpty->setForegroundRole(QPalette::PlaceholderText);
    stepsEmpty->setAlignment(Qt::AlignCenter);
    (new QVBoxLayout(steps->viewport()))->addWidget(stepsEmpty);
    const auto syncStepsEmpty = [steps, stepsEmpty] { stepsEmpty->setVisible(steps->count() == 0); };
    QObject::connect(steps->model(), &QAbstractItemModel::rowsInserted, stepsEmpty, syncStepsEmpty);
    QObject::connect(steps->model(), &QAbstractItemModel::rowsRemoved, stepsEmpty, syncStepsEmpty);
    QObject::connect(steps->model(), &QAbstractItemModel::modelReset, stepsEmpty, syncStepsEmpty);
    auto *retryFlow = new QPushButton(QObject::tr("关闭并重新检查"), progress);
    Theme::markButton(retryFlow, Theme::ButtonKind::Neutral); progressLayout->addWidget(retryFlow); retryFlow->hide();
    // 目标版本已经在维护页的新版界面选择。向导只负责模组检查、方案确认和执行结果，
    // 不再把同一组目标选择控件重复摆一遍。
    auto *wizard = new InstanceUpdateWizard(selectors, review, confirmation, progress, dialog, false);
    auto *askAgent = new QPushButton(MainWindowUI::taskDetailAskAgentText(), progress);
    askAgent->setObjectName(QStringLiteral("instanceUpgradeAskAgent"));
    Theme::markButton(askAgent, Theme::ButtonKind::Neutral);
    progressLayout->addWidget(askAgent);
    askAgent->hide();
    dialog->setProperty("modernUpgradeWizard", true);
    start->setParent(wizard); start->hide();
    const auto hideLayout = [](QLayout *root, const auto &self) -> void {
        for (int i = 0; i < root->count(); ++i) {
            if (auto *widget = root->itemAt(i)->widget()) widget->hide();
            if (auto *child = root->itemAt(i)->layout()) self(child, self);
        }
    };
    hideLayout(layout, hideLayout);
    auto *entry = new QLabel(QObject::tr("在独立向导中选择目标、检查模组并确认更新。更新当前实例前会创建完整快照。"), page);
    entry->setWordWrap(true); layout->addWidget(entry);
    auto *open = new QPushButton(QObject::tr("打开实例更新向导…"), page); open->setObjectName("instanceUpdateOpenWizard");
    Theme::markButton(open, Theme::ButtonKind::Primary); layout->addWidget(open, 0, Qt::AlignLeft);
    // 新页面已经是入口：旧的"打开实例更新向导…"不再露出来（向导只在兜底分支里出现）。
    entry->hide();
    open->hide();
    rollback->show(); layout->addWidget(rollback, 0, Qt::AlignLeft); layout->addStretch();
    const auto showWizard = [wizard, dialog, state] {
        if (state->requiresReload) return;
        if (!wizard->isVisible()) { state->parent = 0; wizard->restart(); wizard->show(); }
        wizard->raise(); wizard->activateWindow();
        Q_UNUSED(dialog);
    };
    QObject::connect(open, &QPushButton::clicked, dialog, showWizard);
    QObject::connect(dialog, &InstanceSettingsDialog::updateWizardRequested, dialog, [dialog, showWizard] {
        QTimer::singleShot(0, dialog, showWizard);
    });
    auto *suggestionStore = new ResourceStore(dialog);
    suggestionStore->setCurseForgeApiKey(owner->m_settings->curseForgeApiKey());
    suggestionStore->setModrinthApiBaseOverride(owner->m_settings->modrinthApiBaseOverride());
    suggestionStore->setCurseForgeApiBaseOverride(owner->m_settings->curseForgeApiBaseOverride());
    const auto suggestionReady = [state](const QString &key, const QString &project,
                                         const ResourceCatalog::VersionEntry &version, const QString &problem) {
        if (!state->findingSuggestion || key != state->suggestionKey) return;
        state->findingSuggestion = false;
        if (problem.isEmpty() && version.id == state->conflict.versionId &&
            version.projectId == project && project == state->conflict.projectKey.section(':', 1) &&
            version.dependencyMetadataKnown && UpgradeModPreflight::matchesRelease(version, state->game, state->loader))
            state->suggested = version;
    };
    QObject::connect(suggestionStore, &ResourceStore::modrinthVersionFinished, dialog, suggestionReady);
    QObject::connect(suggestionStore, &ResourceStore::curseForgeVersionFinished, dialog, suggestionReady);
    const auto cancelPreflight = [state] {
        if (state->findingSuggestion) {
            state->findingSuggestion = false;
            state->suggestionKey.clear();
        }
        if (!state->preflightInstaller) return;
        state->preflightKey.clear();
        state->preflightInstaller->cancel();
    };
    QObject::connect(wizard, &QDialog::finished, dialog, [dialog, state, cancelPreflight] {
        cancelPreflight();
        if (state->requiresReload) dialog->reject();
    });
    QObject::connect(dialog, &QObject::destroyed, owner, cancelPreflight);
    wizard->cancelRequested = [owner, state, status] {
        if (state->preparing) {
            owner->m_downloadTaskLedger->setUserCancelInFlight(true);
            const bool requested = owner->m_versionManager->cancelActiveDownload();
            if (!requested) owner->m_downloadTaskLedger->setUserCancelInFlight(false);
            else state->prepCancelled = true;
            status->setText(requested ? QObject::tr("已请求取消核心准备，原实例未改变。")
                : QObject::tr("当前安装阶段暂时无法取消，请待该阶段结束。")); return false;
        }
        if (state->downloading) {
            if (state->modInstaller) state->modInstaller->cancel();
            status->setText(QObject::tr("已请求取消下载适配模组；下载停止后更新流程将不再执行。"));
            return false;
        }
        if (state->executing) { status->setText(QObject::tr("正在提交文件，请等待完成。")); return false; }
        return true;
    };
    QObject::connect(retryFlow, &QPushButton::clicked, wizard, [wizard, state, retryFlow, dialog] {
        // 目标选择在维护页上，向导里已经没有那一步：关掉向导并让维护页重跑检查，
        // 比把向导 restart 到「模组检查」更符合按钮上这句话。
        state->finished = false; state->problem.clear(); state->parent = 0;
        retryFlow->hide();
        static_cast<QDialog *>(wizard)->reject();
        emit dialog->upgradeRecheckRequested();
    });
    QObject::connect(askAgent, &QPushButton::clicked, wizard,
                     [owner, wizard, state] {
                         wizard->hide();
                         if (owner->m_agentController == nullptr || owner->m_ui->getTabWidget() == nullptr)
                             return;
                         owner->m_ui->getTabWidget()->setCurrentIndex(MainWindowUI::agentTabIndex());
                         owner->m_agentController->askAboutUpgradeFailure(state->problem, state->source);
                     });
    QObject::connect(wizard, &QWizard::currentIdChanged, wizard, [wizard, start, state](int id) {
        if (id == wizard->progressStepIndex() && !state->preparing && !state->executing && !state->finished)
            QTimer::singleShot(0, wizard, [wizard, start, state] {
                if (!wizard->isVisible() || wizard->currentId() != wizard->progressStepIndex()) return;
                start->click();
                if (!state->preparing && !state->executing && !state->finished) {
                    state->finished = true;
                    state->problem = QObject::tr("尚未开始更新。可以返回目标选择，重新检查并确认。");
                }
            });
    });

    // ---------- 新版紧凑页（过渡期）----------
    //
    // 此页选择升级目标及迁移内容，向导负责处理模组、确认和执行。
    auto *upgradePage = new InstanceUpgradePage(page);
    layout->insertWidget(0, upgradePage);
    if (auto *notice = dialog->makeModpackNotice(page, QStringLiteral("upgrade")))
        layout->insertWidget(0, notice);
    auto pageState = std::make_shared<UpgradePageState::State>();
    pageState->sourceId = sourceId;
    pageState->sourceGameVersion = source.realVersion;
    pageState->sourceLoaderKey = sourceLoader.toLower();
    pageState->sourceLoaderVersion = sourceLoaderVersion;
    pageState->target.instanceName = copyName->text();
    // 来源实例此刻在跑、或被别的作业压着：页面上提前说，不等点确认才报错。
    if (owner->m_launcherManager->isVersionRunning(sourceId)
        || owner->m_versionManager->busyVersionId() == sourceId) {
        pageState->instanceBusy = true;
    }
    // 默认勾选按规范：截图 / 原理图不勾，其余默认勾（盘上没有的那些执行时会自动跳过）。
    for (const UpgradeSelection::Category &category : UpgradeSelection::categories()) {
        if (category.defaultSelected) {
            pageState->selection.state.set(category.key, true);
        }
    }
    upgradePage->setLoaderOptions({{QString(), QObject::tr("纯原版")},
                                   {QStringLiteral("fabric"), QStringLiteral("Fabric")},
                                   {QStringLiteral("forge"), QStringLiteral("Forge")},
                                   {QStringLiteral("neoforge"), QStringLiteral("NeoForge")},
                                   {QStringLiteral("quilt"), QStringLiteral("Quilt")},
                                   {QStringLiteral("optifine"), QStringLiteral("OptiFine")}}, {});
    upgradePage->setSelectionVisible(true);
    upgradePage->setHistoryVisible(true);
    upgradePage->setState(*pageState);
    dialog->setProperty("upgradeCopyRoots", UpgradeSelection::selectedRoots(pageState->selection));
    // 只读计划扫一遍来源（只算体积/文件数，不改盘）：九类每一行显示"多少个 / 多大"。
    {
        TransferPlanner::Inputs inputs;
        inputs.sourceDir = AppPaths::versionDir(sourceId);
        inputs.sourceGameVersion = source.realVersion;
        inputs.sourceLoaderName = sourceLoader;
        inputs.sourceLoaderVersion = sourceLoaderVersion;
        struct CategoryStats {
            bool ok = false;
            int worldCount = 0;
            QHash<QString, QPair<int, qint64>> amounts;
            QHash<QString, int> links;
        };
        // 打开设置只挂接控件；磁盘遍历放到后台，且不捕获页面或控制器。
        auto *watcher = new QFutureWatcher<CategoryStats>(dialog);
        QObject::connect(watcher, &QFutureWatcher<CategoryStats>::finished, dialog,
                         [watcher, upgradePage] {
            const auto stats = watcher->result();
            if (stats.ok) {
                upgradePage->setCategoryAmounts(stats.amounts, stats.worldCount);
                upgradePage->setCategoryLinks(stats.links);
            }
            watcher->deleteLater();
        });
        watcher->setFuture(QtConcurrent::run([inputs] {
            CategoryStats stats;
            const auto scanned = TransferPlanner::plan(inputs);
            stats.ok = scanned.ok;
            if (!stats.ok) return stats;
            for (const auto &item : scanned.items) stats.worldCount += item.worldCount;
            for (const auto &category : UpgradeSelection::categories()) {
                const auto one = UpgradeSelection::amounts(scanned.items, {category.key});
                stats.amounts.insert(category.key, {one.files, one.bytes});
            }
            // 链接统计：一次走完整棵目录，按分类根前缀计数（原来九类各扫一遍=走九趟）。
            QHash<QString, QStringList> rootsByCategory;
            for (const auto &category : UpgradeSelection::categories())
                rootsByCategory.insert(category.key, UpgradeSelection::rootsFor(category.key));
            QDirIterator linkIt(inputs.sourceDir,
                                QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System,
                                QDirIterator::Subdirectories);
            while (linkIt.hasNext()) {
                linkIt.next();
                const QFileInfo info = linkIt.fileInfo();
                if (!info.isSymLink() && info.junctionTarget().isEmpty()) continue;
                const QString relative = QDir(inputs.sourceDir).relativeFilePath(info.absoluteFilePath());
                for (auto it = rootsByCategory.constBegin(); it != rootsByCategory.constEnd(); ++it) {
                    for (const QString &root : it.value()) {
                        const QString prefix = root.endsWith(QLatin1Char('/')) ? root : root + QLatin1Char('/');
                        if (relative == root || relative.startsWith(prefix)) {
                            ++stats.links[it.key()];
                            break;
                        }
                    }
                }
            }
            return stats;
        }));
    }

    QObject::connect(upgradePage, &InstanceUpgradePage::targetVersionChanged, dialog,
                     [game](const QString &version) {
                         const int index = game->findData(version);
                         if (index >= 0) game->setCurrentIndex(index);
                     });
    QObject::connect(upgradePage, &InstanceUpgradePage::targetLoaderChanged, dialog,
                     [loader, loaderVersion](const QString &key, const QString &version) {
                         const int index = loader->findData(key);
                         if (index < 0) return;
                         if (loader->currentIndex() != index) {
                             loader->setCurrentIndex(index);
                         } else {
                             const int versionIndex = loaderVersion->findData(version);
                             if (versionIndex >= 0) loaderVersion->setCurrentIndex(versionIndex);
                         }
                     });
    QObject::connect(upgradePage, &InstanceUpgradePage::instanceNameEdited, dialog,
                     [upgradePage, pageState, copyName](const QString &name) {
                         UpgradePageState::setInstanceName(*pageState, name, pageState->sourceId, {});
                         copyName->setText(name);
                         upgradePage->setState(*pageState);
                     });
    QObject::connect(upgradePage, &InstanceUpgradePage::categoryToggled, dialog,
                     [upgradePage, pageState, dialog](const QString &key, bool on) {
                         pageState->selection.state.set(key, on);
                         dialog->setProperty(
                             "upgradeCopyRoots",
                             UpgradeSelection::selectedRoots(pageState->selection));
                         upgradePage->setState(*pageState);
                     });
    // 仅复制存档等内容时停止平台查询。若切到原地升级，按当前目标重新评估。
    const auto syncModScope = [dialog, mode] {
        const bool skip = !mode->currentData().toBool()
            && !dialog->property("upgradeCopyRoots").toStringList().contains(QStringLiteral("mods"));
        if (dialog->property("upgradeSkipMods").toBool() == skip) return;
        dialog->setProperty("upgradeSkipMods", skip);
        emit dialog->transferTargetChosen(QStringLiteral("upgrade"), dialog->transferTarget(QStringLiteral("upgrade")));
    };
    QObject::connect(upgradePage, &InstanceUpgradePage::categoryToggled, dialog, syncModScope);
    QObject::connect(mode, &QComboBox::currentIndexChanged, dialog, syncModScope);
    QObject::connect(upgradePage, &InstanceUpgradePage::reportRequested, dialog,
                     [dialog] {
                         if (UpgradeAssessment::checkPending(dialog)) return;
                         const auto raw = dialog->property("upgradeModRows").value<QList<QStringList>>();
                         QList<UpgradeReport::Row> rows = UpgradeReport::fromAssessmentRows(raw);
                         if (rows.isEmpty()) {
                             UpgradeReport::Row pending;
                             pending.name = QObject::tr("暂无检查结果");
                             pending.detail = QObject::tr("选择目标版本后自动检查；此页仅显示已检查的项目。");
                             pending.bucket = UpgradeReport::Bucket::Unknown;
                             pending.required = false;
                             rows.append(pending);
                         }
                         UpgradeReportDialog report(dialog);
                         report.setRows(rows);
                         report.exec();
                     });
    QObject::connect(upgradePage, &InstanceUpgradePage::historyRequested, dialog,
                     [dialog, sourceId, owner] {
                         UpgradeHistoryDialog history(dialog);
                         QString problem;
                         auto entries = UpgradeHistory::read(AppPaths::versionDir(sourceId), &problem);
                         const auto available = InstanceUpgrade::recoverableTransactions(
                             AppPaths::minecraftDir(), sourceId);
                         for (auto &entry : entries) {
                             entry.rollbackAvailable = !available.isEmpty() && entry.targetId == sourceId
                                                       && entry.transactionId == available.first();
                         }
                         history.setEntries(entries);
                         bool wantsRollback = false;
                         QObject::connect(&history, &UpgradeHistoryDialog::rollbackRequested,
                                          &history, [&history, &wantsRollback] {
                                              wantsRollback = true;
                                              history.accept();
                                          });
                         history.exec();
                         if (wantsRollback) {
                             owner->m_instanceTransferController->rollbackUpgrade(sourceId,
                                  [guard = QPointer<InstanceSettingsDialog>(dialog)](bool reload, const QString &) {
                                      if (guard && reload) guard->reject();
                                  });
                         }
                     });
    QObject::connect(upgradePage, &InstanceUpgradePage::previewRequested, dialog,
                     [pageState, showWizard, owner, sourceId] {
                         // 特殊整合包（改成自定义主类/JVM 参数，例如 lwjgl3ify）：升级后启动配置
                         // 可能对不上，先提醒一次。
                         bool customLaunch = false;
                         {
                             QFile versionJson(InstanceFiles::jsonPath(sourceId));
                             if (versionJson.open(QIODevice::ReadOnly)) {
                                 const QString mainClass = QJsonDocument::fromJson(versionJson.readAll())
                                     .object().value(QStringLiteral("mainClass")).toString();
                                 static const QSet<QString> standard{
                                     QStringLiteral("net.minecraft.client.main.Main"),
                                     QStringLiteral("net.minecraft.launchwrapper.Launch"),
                                     QStringLiteral("cpw.mods.bootstraplauncher.BootstrapLauncher"),
                                     QStringLiteral("net.fabricmc.loader.impl.launch.knot.KnotClient")};
                                 customLaunch = !mainClass.isEmpty() && !standard.contains(mainClass);
                             }
                         }
                         if (customLaunch
                             && !InlineMessage::question(
                                 owner->m_ui->overlay(),
                                 QObject::tr("此整合包含自定义启动配置"),
                                 QObject::tr("升级后，主类、JVM 参数或专用库可能与新版本不兼容，导致实例无法启动。\n\n建议先备份实例。确认继续？"),
                                 QObject::tr("仍要继续"), QObject::tr("取消"), false)) {
                             return;
                         }
                         // 页面负责目标选择和闸门校验，向导负责模组检查、方案确认和执行结果。
                         if (UpgradePageState::firstBlocker(*pageState)
                             != UpgradePageState::Blocker::None) return;
                         showWizard();
                     });

    // 页面重绘或用户改选时才读表。预检、摘要和最终下载共用相同的选择。
    const auto reviewed = std::make_shared<ReviewedMods>();
    QObject::connect(dialog, &InstanceSettingsDialog::upgradeModChoiceChanged, dialog,
                     [reviewed](const QString &) { reviewed->revision = 0; });
    const auto selection = [dialog, mode, reviewed]() -> const ReviewedMods & {
        const auto roots = dialog->property("upgradeCopyRoots").toStringList();
        const bool include = mode->currentData().toBool() || roots.contains(QStringLiteral("mods"));
        const auto revision = dialog->property("upgradeRowsRevision").toULongLong() + 1;
        if (reviewed->revision == revision && reviewed->include == include) return *reviewed;
        *reviewed = {};
        reviewed->include = include;
        reviewed->revision = revision;
        if (!include) {
            reviewed->preview = QObject::tr("本次未选择模组，副本不会复制或下载模组。");
            return *reviewed;
        }
        reviewed->keep = dialog->upgradeKeptMods();
        reviewed->replace = dialog->upgradeReplaceMods();
        reviewed->info = dialog->upgradeModReplacements();
        reviewed->pending = dialog->upgradePendingModCount();
        QStringList lines;
        const auto rows = dialog->property("upgradeModRows").value<QList<QStringList>>();
        const QSet<QString> keep(reviewed->keep.cbegin(), reviewed->keep.cend());
        const QSet<QString> replace(reviewed->replace.cbegin(), reviewed->replace.cend());
        for (const auto &row : rows) {
            const auto file = row.value(3);
            const bool added = file == UpgradeAssessment::fabricApiRowKey();
            if (replace.contains(file)) {
                lines.append(QObject::tr("%1 → %2").arg(added ? row.value(0) : file, row.value(6)));
            } else if (!added) {
                lines.append((keep.contains(file) ? QObject::tr("保留启用：%1")
                                                  : QObject::tr("禁用并保留文件：%1")).arg(file));
            }
        }
        if (!replace.isEmpty())
            lines.append(QObject::tr("必要前置会在下载阶段自动补齐，并在替换前再次列出实际文件。"));
        reviewed->preview = lines.join(QLatin1Char('\n'));
        return *reviewed;
    };
    const auto planFingerprint = [selection, state, dialog, mode] {
        const auto &mods = selection();
        const auto key = UpgradeModPreflight::fingerprint(state->source, state->game, state->loader,
                                                         state->loaderVersion, mods.replace, mods.keep, mods.info);
        if (mode->currentData().toBool()) return key;
        auto roots = dialog->property("upgradeCopyRoots").toStringList();
        roots.sort();
        return QString::fromLatin1(QCryptographicHash::hash(
            key.toLatin1() + QByteArrayLiteral("/copy/") + roots.join(QLatin1Char('/')).toUtf8(),
            QCryptographicHash::Sha1).toHex());
    };
    // 只读预检：把依赖闭包算出来（不下载、不落盘），@p then 拿「这份方案解得开吗」。
    // 真正下载时用的是空暂存根，这里也用一个空临时根，两边判据一致。
    // 安装器挂在 MainWindow 上、回调可能晚于对话框销毁：写回预览那一段走 QPointer。
    const auto runPreflight = [owner, dialog, state, status, planFingerprint, selection,
                               dialogGuard = QPointer<InstanceSettingsDialog>(dialog)](
                                  const std::function<void(bool)> &then) {
        if (state->preflighting) return;
        const QStringList files = selection().replace;
        const QVariantMap info = selection().info;
        state->preflightKey = planFingerprint();
        state->preflight = {};
        state->checkedVersions.clear();
        state->conflict = {};
        state->suggested = {};
        state->suggestionKey.clear();
        state->findingSuggestion = false;
        state->preflightChecked = files.size();
        state->resolvedCount = 0;
        state->discoveredCount = int(files.size());
        if (files.isEmpty()) {
            state->preflight.ok = true;
            then(true);
            return;
        }
        QHash<QString, QVariantMap> selectedByProject;
        QString badFile;
        const auto references =
            UpgradeAssessment::replacementReferences(files, info, &selectedByProject, &badFile,
                                                     /*honorPlanLocks=*/false);
        if (!badFile.isEmpty()) {
            state->preflight.ok = false;
            state->preflight.problem =
                QObject::tr("「%1」的适配信息不完整，无法预检模组前置。").arg(badFile);
            then(false);
            return;
        }
        state->preflightRoot = std::make_unique<QTemporaryDir>();
        if (!state->preflightRoot->isValid()) {
            state->preflightRoot.reset();
            state->preflight.ok = false;
            state->preflight.problem =
                QObject::tr("无法创建预检用的临时目录，未能校验模组前置。");
            then(false);
            return;
        }
        state->preflighting = true;
        auto *store = new ResourceStore;
        store->setModrinthApiBaseOverride(owner->m_settings->modrinthApiBaseOverride());
        store->setCurseForgeApiBaseOverride(owner->m_settings->curseForgeApiBaseOverride());
        auto *installer = new Presets::PresetModInstaller(owner, store);
        store->setParent(installer);
        installer->setPlanOnly(true);
        installer->setPreviewVersions(previewVersions(selectedByProject), /*allowUnlockedPreview=*/true);
        installer->setPlanProgress([state](int resolved, int total) {
            state->resolvedCount = resolved;
            state->discoveredCount = total;
        });
        state->preflightInstaller = installer;
        if (status) status->setText(QObject::tr("正在预检模组前置（只读，不下载）…"));
        installer->start(references, state->preflightRoot->path(), state->game,
                         state->loader.isEmpty() ? QStringLiteral("vanilla") : state->loader,
                         owner->m_settings->curseForgeApiKey(), [] { return false; },
                         [state, files, info, then, dialogGuard, planFingerprint](Presets::PresetModInstaller::Result result) {
                             state->preflighting = false;
                             state->preflightInstaller = nullptr;
                             state->preflightRoot.reset();
                             if (!dialogGuard || state->preflightKey.isEmpty() ||
                                 state->preflightKey != planFingerprint()) {
                                 state->preflightKey.clear();
                                 then(false);
                                 return;
                             }
                             state->preflight = UpgradeModPreflight::judge(result.plan, files, info);
                             if (result.cancelled) {
                                 state->preflight = {};
                                 state->preflight.ok = false;
                                 state->preflight.problem = QObject::tr("前置检查已取消或超时。请重试。");
                             } else if (!result.planOnly || (!result.ok && state->preflight.ok)) {
                                 state->preflight.ok = false;
                                 state->preflight.problem = result.problem.isEmpty()
                                     ? QObject::tr("预检没有按只读方式完成，未采用这份结论。") : result.problem;
                             } else if (result.plan.rows.isEmpty() && !result.problem.isEmpty()) {
                                 state->preflight.problem = result.problem;
                             } else if (state->preflight.ok) {
                                 for (const auto &row : result.plan.rows)
                                     if (row.isDownload()) state->checkedVersions.insert(row.key, row.version);
                             } else {
                                 // 每次只建议一项，用户确认后重新解析全部依赖，避免连锁改选。
                                 state->conflict = UpgradeModPreflight::versionConflicts(result.plan, files, info).value(0);
                             }
                             // 预览按终态计划回写并锁定发行版（含精确前置锁改选的那几行）：
                             // 下载阶段不再自己挑，也就不会再出现「预览与下载不一致」整趟回滚。
                             // 方案解不开时不写回，并把上一趟写回的锁定清掉 —— 免得用户改选后
                             // 新的前置锁撞上旧锁，把一行卡在「版本列表中没有指定的发行版」。
                             UpgradeAssessment::applyResolvedVersions(
                                 dialogGuard.data(),
                                 state->preflight.ok
                                     ? state->preflight.resolved
                                     : QList<UpgradeModPreflight::ResolvedMod>());
                             // 自动锁定可能改变文件与版本，下一次确认复用刚校验完的同一方案。
                             if (dialogGuard && state->preflight.ok) state->preflightKey = planFingerprint();
                             then(state->preflight.ok);
                         });
    };
    const auto refreshEnabled = [owner, dialog, state, wizard, start, game, copyName, mode, status, summary, steps, stopQuery, bulkButtons, retryFlow, askAgent, tree, changes, upgradePage, pageState, planFingerprint, runPreflight, cancelPreflight, retryPreflight, preflightBox, preflightNote, preflightRows, spaceCache, selection, suggestionStore, applySuggestion, summaryScroll, note, normalNote = note->text()] {
        const bool selectedGame = game->currentIndex() > 0 && game->currentText() == game->itemText(game->currentIndex());
        const bool ready = selectedGame && !pageState->targetOlder &&
                           (state->loader.isEmpty() || !state->loaderVersion.isEmpty());
        const bool named = mode->currentData().toBool() || !copyName->text().trimmed().isEmpty();
        const auto &mods = selection();
        const bool checking = mods.include && UpgradeAssessment::checkPending(dialog);
        const int pending = mods.pending;
        tree->parentWidget()->setVisible(mods.include);
        note->setText(mods.include ? normalNote : mods.preview);
        stopQuery->setVisible(mods.include);
        for (auto *button : bulkButtons) button->setVisible(mods.include);
        const bool checksReady = !checking && pending == 0;
        upgradePage->setCheckPending(checking);
        const bool correctRoot = AppPaths::minecraftDir() == state->root;
        start->setEnabled(ready && named && checksReady && correctRoot && !state->preparing && !state->executing);
        // 依赖闭包先于核心准备：方案解不开时确认页不放行，也就不去下载目标核心（#469）。
        const auto &replaceFiles = mods.replace;
        const QString planKey = planFingerprint();
        if (state->preflighting && state->preflightKey != planKey) cancelPreflight();
        const bool onConfirmation = wizard->currentId() == wizard->confirmationStepIndex();
        if (onConfirmation && checksReady && !state->preparing && !state->executing && !state->finished
            && !replaceFiles.isEmpty() && !state->preflighting && state->preflightKey != planKey) {
            runPreflight([](bool) {});
        }
        const bool preflightCurrent = !state->preflighting && state->preflightKey == planKey;
        const bool preflightOk = replaceFiles.isEmpty() || (preflightCurrent && state->preflight.ok);
        const QString name = copyName->text().trimmed();
        const bool copyValid = mode->currentData().toBool() || (!dialog->property("upgradeCopyRoots").toStringList().isEmpty()
            && InstanceFiles::validateDirName(name).isEmpty() && name.compare(state->game, Qt::CaseInsensitive) != 0
            && name.compare(pageState->sourceGameVersion, Qt::CaseInsensitive) != 0
            && !QFileInfo::exists(AppPaths::versionDir(name)));
        wizard->setStepReady(wizard->reviewStepIndex(), ready && checksReady && correctRoot);
        wizard->setStepReady(wizard->confirmationStepIndex(),
                             ready && checksReady && correctRoot && named && copyValid && preflightOk);
        // 预检面板：结论没变时不重建（300 ms 的轮询会把下拉里选的那一档抹掉）。
        QString preflightText;
        if (checking) {
            preflightText = QObject::tr("正在检查模组兼容性…");
        } else if (state->preflighting) {
            preflightText = QObject::tr("正在核对所选模组及前置（%1/%2），完成后即可确认。")
                .arg(state->resolvedCount).arg(state->discoveredCount);
        } else if (replaceFiles.isEmpty()) {
            preflightText = QObject::tr("本次不替换模组文件，无需预检前置。");
        } else if (!preflightCurrent) {
            preflightText = QObject::tr("方案已变化，正在重新预检模组前置…");
        } else if (state->preflight.ok) {
            preflightText = QObject::tr("前置预检通过：所选 %1 个模组的必要前置都能在目标版本上解出来。")
                                .arg(state->preflightChecked);
            // 哪几行按精确前置锁改了发行版：预览已经跟着改了，这里说一声。
            for (const QString &note : state->preflight.notes) {
                preflightText += QLatin1Char('\n') + note;
            }
        } else if (!state->preflight.blocked.isEmpty()) {
            preflightText = QObject::tr("有 %1 个模组需要处理，请在下表改选或重新检查。")
                                .arg(state->preflight.blocked.size());
        } else {
            preflightText = QObject::tr("前置检查未通过，请查看方案摘要。");
        }
        const bool failed = !checking && preflightCurrent && !preflightOk;
        QString suggestionDetail;
        const auto &conflict = state->conflict;
        if (failed && onConfirmation && !conflict.versionId.isEmpty()) {
            if (state->suggestionKey.isEmpty()) {
                state->suggestionKey = QUuid::createUuid().toString(QUuid::WithoutBraces);
                state->findingSuggestion = true;
                if (conflict.projectKey.startsWith(QStringLiteral("curseforge:")))
                    suggestionStore->fetchCurseForgeVersion(state->suggestionKey, conflict.versionId);
                else
                    suggestionStore->fetchModrinthVersion(state->suggestionKey, conflict.versionId);
            }
            const auto item = mods.info.value(conflict.rowKey).toMap();
            const auto &release = state->suggested;
            if (state->findingSuggestion)
                preflightText = QObject::tr("前置版本冲突，正在查询可用版本…");
            else if (!release.id.isEmpty()) {
                preflightText = QObject::tr("发现版本冲突。请核对下方建议，采用后会重新检查。");
                suggestionDetail = QObject::tr("%1 需要更换 %2 的版本。\n原计划：%3\n建议改用：%4")
                    .arg(conflict.requiredBy.join(QStringLiteral(", ")), item.value(QStringLiteral("title")).toString(),
                         item.value(QStringLiteral("versionNumber")).toString(),
                         release.versionNumber.isEmpty() ? release.id : release.versionNumber);
            } else {
                preflightText = QObject::tr("无法确认所需版本，请重新检查或在下表改选。");
            }
        }
        applySuggestion->setVisible(!suggestionDetail.isEmpty());
        applySuggestion->setToolTip(suggestionDetail.toHtmlEscaped());
        retryPreflight->setVisible(failed);
        if (preflightNote->text() != preflightText) preflightNote->setText(preflightText);
        QStringList blockedSignature;
        for (const auto &mod : state->preflight.blocked) {
            blockedSignature.append(mod.rowKey + QLatin1Char('\x1f') + mod.title
                                    + QLatin1Char('\x1f') + mod.problem);
        }
        const QString blockedKey = blockedSignature.join(QLatin1Char('\x1e'));
        if (preflightRows->property("signature").toString() != blockedKey) {
            preflightRows->setProperty("signature", blockedKey);
            preflightRows->clear();
            for (const auto &mod : state->preflight.blocked) {
                auto *item = new QTreeWidgetItem(preflightRows);
                item->setText(0, mod.title.isEmpty() ? mod.rowKey : mod.title);
                item->setText(1, mod.problem);
                item->setToolTip(1, mod.details.isEmpty()
                                         ? mod.problem
                                         : mod.problem + QLatin1Char('\n')
                                               + mod.details.join(QLatin1Char('\n')));
                auto *choice = new WheelSafeComboBox(preflightRows);
                choice->setProperty("upgradeModFile", mod.rowKey);
                // 第一档永远是占位：下拉框一建出来就是选中态，不能拿它当“用户已经选过了”。
                choice->addItem(QObject::tr("请选择处理方式"), QVariant());
                if (mod.added) {
                    choice->addItem(QObject::tr("不安装"), QStringLiteral("skip"));
                } else {
                    choice->addItem(QObject::tr("禁用，保留文件"), false);
                    choice->addItem(QObject::tr("保留启用"), true);
                }
                // 改选写回模组表那一行（同一份 `upgradeModOverrides`），两边永远是同一个选择。
                QObject::connect(choice, QOverload<int>::of(&QComboBox::currentIndexChanged), dialog,
                                 [tree, choice] {
                                     const QString file = choice->property("upgradeModFile").toString();
                                     const QVariant wanted = choice->currentData();
                                     if (file.isEmpty() || !wanted.isValid()) return;
                                     for (QTreeWidgetItemIterator it(tree); *it; ++it) {
                                         if ((*it)->data(0, Qt::UserRole).toString() != file) continue;
                                         auto *target = qobject_cast<QComboBox *>(tree->itemWidget(*it, 3));
                                         if (target == nullptr) break;
                                         const int index = target->findData(wanted);
                                         if (index >= 0 && target->currentIndex() != index) {
                                             target->setCurrentIndex(index);
                                         }
                                         break;
                                     }
                                 });
                preflightRows->setItemWidget(item, 2, choice);
            }
        }
        preflightRows->setVisible(failed && !state->preflight.blocked.isEmpty());
        preflightBox->setVisible(onConfirmation);
        wizard->setStepReady(wizard->progressStepIndex(), state->finished);
        wizard->setRunning(state->preparing || state->executing);
        stopQuery->setEnabled(dialog->property("upgradeAssessmentQuerying").toBool());
        for (auto *button : bulkButtons) button->setEnabled(!checking && pending > 0);
        const int kept = mods.keep.size();
        // 新增的那一行（#167 Fabric API）不是「替换」，也不在「模组数」里（见 setUpgradeModChecks）。
        const auto &replacing = mods.replace;
        const int replaced =
            int(replacing.size()) - (replacing.contains(UpgradeAssessment::fabricApiRowKey()) ? 1 : 0);
        QString summaryText = QObject::tr("当前实例：%1\n目标：Minecraft %2 / %3 %4\n\n保留启用：%5 · 替换适配版：%6 · 禁用但保留文件：%7 · 待确认：%8\n\n%9%10")
            .arg(state->source, state->game, state->loader.isEmpty() ? QObject::tr("纯原版") : state->loader, state->loaderVersion)
            .arg(kept).arg(replaced)
            .arg(mods.include ? qMax(0, tree->property("upgradeModCount").toInt() - kept - pending - replaced) : 0)
            .arg(pending)
            .arg(mode->currentData().toBool() ? QObject::tr("更新当前实例：完整快照并校验后替换，保留回滚。")
                : QObject::tr("创建更新副本：%1，原实例保持不变。").arg(name))
            .arg(!copyValid ? QObject::tr("\n副本名称无效或已存在，请修改。")
                            : !correctRoot ? QObject::tr("\n游戏目录已改变，请关闭向导后重新进入。") : QString());
        if (replaced > 0) {
            summaryText += QObject::tr("\n\n将下载并替换 %1 个模组，失败时自动回滚。")
                               .arg(replaced);
        }
        if (mode->currentData().toBool()) {
            const auto space = spaceCache->get(state->root, state->source);
            if (!spaceCache->future.isFinished()) {
                summaryText += QObject::tr("\n正在计算原地升级所需空间…");
                wizard->setStepReady(wizard->confirmationStepIndex(), false);
                start->setEnabled(false);
            } else if (space.known) {
                summaryText += space.availableBytes >= 0
                    ? QObject::tr("\n\n磁盘需求：候选目录、完整快照和解压校验约需 %1（实例大小 %2，另留 32 MiB），当前可用 %3。")
                          .arg(BackupFiles::sizeText(space.neededBytes),
                               BackupFiles::sizeText(space.instanceBytes),
                               BackupFiles::sizeText(space.availableBytes))
                    : QObject::tr("\n\n磁盘需求：候选目录、完整快照和解压校验约需 %1（实例大小 %2，另留 32 MiB）。")
                          .arg(BackupFiles::sizeText(space.neededBytes),
                               BackupFiles::sizeText(space.instanceBytes));
            }
        }
        if (failed && !state->preflight.problem.isEmpty())
            summaryText.prepend(state->preflight.problem + QStringLiteral("\n\n"));
        if (!suggestionDetail.isEmpty()) summaryText.prepend(suggestionDetail + QStringLiteral("\n\n"));
        if (summary->text() != summaryText) {
            summary->setText(summaryText);
            if (!suggestionDetail.isEmpty()) summaryScroll->verticalScrollBar()->setValue(0);
        }
        const QString changeText = mods.preview;
        if (changes->toPlainText() != changeText) changes->setPlainText(changeText);
        if (state->preparing || state->executing || state->finished) {
            QList<QPair<QString, int>> rows;
            const auto appendSteps = [&rows](const QList<Tasks::TaskStep> &steps) {
                for (const auto &step : steps) {
                    rows.append({step.name + (step.note.isEmpty() ? QString() : QStringLiteral(" — ") + step.note),
                                 int(step.state)});
                }
            };
            for (const auto &task : owner->m_activityCenter->tasks()->all()) {
                if (task.id <= state->firstTask) continue;
                if (task.targetId != state->source && task.targetId != state->core && task.targetId != name) continue;
                rows.append({task.title, -1});
                appendSteps(task.steps);
                // 子任务（准备核心 / 复制 / 快照的执行细节）不进任务中心，但向导这一页
                // 要让人看见它们走到了哪一步。
                for (const auto &child : owner->m_activityCenter->tasks()->childrenOf(task.id)) {
                    appendSteps(child.steps);
                }
                // 任务的 detail 里有失败阶段、原因和报告路径；原来这一页会列出来。
                if (!task.detail.isEmpty()) rows.append({task.detail, -1});
            }
            // 快照必须带上状态：一步从「执行中」变成「完成/失败」时文字通常不变，
            // 只比文字的话列表不会重建，图标会一直停在第一次画的那一档。
            QStringList snapshotLines;
            for (const auto &row : rows)
                snapshotLines.append(row.first + QLatin1Char('\x1f') + QString::number(row.second));
            const QString joined = snapshotLines.join('\n');
            if (steps->property("snapshot").toString() != joined) {
                steps->setProperty("snapshot", joined);
                steps->clear();
                for (const auto &row : rows) {
                    auto *item = new QListWidgetItem(row.first, steps);
                    item->setData(Qt::UserRole, row.second);
                }
            }
        }
        retryFlow->setVisible(state->finished && !state->requiresReload);
        askAgent->setVisible(state->finished && !state->problem.isEmpty()
                             && !state->engineCancelled && !state->prepCancelled);
        if (state->finished && !state->problem.isEmpty()) status->setText(state->problem);
        if (!state->preparing && !state->executing && !state->finished)
            status->setText(!state->problem.isEmpty() ? state->problem : ready ? QObject::tr("准备就绪") : QObject::tr("请选择目标 Minecraft 和加载器版本。"));
    };
    QObject::connect(applySuggestion, &QPushButton::clicked, dialog, [state, dialog, planFingerprint, refreshEnabled] {
        if (state->preflighting || state->preparing || state->executing || state->finished ||
            state->suggested.id.isEmpty() || state->preflightKey != planFingerprint() ||
            UpgradeAssessment::checkPending(dialog)) return;
        emit dialog->upgradeReleaseChosen(state->conflict.rowKey, state->conflict.projectKey,
                                         QVariant::fromValue(state->suggested));
        refreshEnabled();
    });
    QObject::connect(retryPreflight, &QPushButton::clicked, dialog, [state, refreshEnabled] {
        if (state->preflighting || state->preparing || state->executing) return;
        state->preflightKey.clear();
        refreshEnabled();
    });
    auto *poll = new QTimer(dialog); poll->setInterval(300);
    QObject::connect(poll, &QTimer::timeout, dialog, [wizard, refreshEnabled, upgradePage, selection, dialog] {
        if (wizard->isVisible()) refreshEnabled();
        else if (upgradePage->isVisible())
            upgradePage->setCheckPending(selection().include && UpgradeAssessment::checkPending(dialog));
    });
    QObject::connect(wizard, &QWizard::currentIdChanged, dialog, [refreshEnabled](int) { refreshEnabled(); });
    poll->start();
    const auto evaluate = [owner, dialog, state, game, loader, loaderVersion, plan, refreshEnabled, upgradePage, pageState] {
        if (state->preparing || state->executing) return;
        const QString selectedGame = game->currentIndex() > 0 && game->currentText() == game->itemText(game->currentIndex()) ? game->currentData().toString() : QString();
        const bool targetOlder = UpgradePageState::isOlderVersion(
            pageState->sourceGameVersion, selectedGame, owner->m_versionManager->availableVersions());
        const bool changedCompatibility = selectedGame != state->game || loader->currentData().toString() != state->loader
            || targetOlder != pageState->targetOlder;
        if (state->evaluated && !changedCompatibility && loaderVersion->currentData().toString() == state->loaderVersion) {
            refreshEnabled(); return;
        }
        state->evaluated = true; state->game = selectedGame;
        state->loader = loader->currentData().toString(); state->loaderVersion = loaderVersion->currentData().toString();
        pageState->targetOlder = targetOlder;
        UpgradePageState::setTargetVersion(*pageState, state->game);
        UpgradePageState::setTargetLoader(*pageState, state->loader, state->loaderVersion);
        upgradePage->setState(*pageState);
        state->clearStagedCore();
        state->problem.clear();
        dialog->setProperty("upgradeTargetLoader", state->loader);
        dialog->setProperty("upgradeTargetLoaderVersion", state->loaderVersion);
        if (changedCompatibility) dialog->setProperty("upgradeModOverrides", QVariantMap());
        const QString target = state->game.isEmpty() || targetOlder ? QString() : QStringLiteral("@download:") + state->game;
        dialog->setTransferTargets("upgrade", {{state->game, target}});
        if (!target.isEmpty()) {
            // 那一格**可能不在**（页懒建之后它随页走）：找不到就什么都不做 —— 这一发只是
            // 让旧转移控件跟上新目标，`transferTargetChosen` 那一发才是真正的驱动。
            if (auto *hidden = dialog->findChild<QComboBox *>(
                    InstanceSettingsDialog::transferTargetComboName("upgrade"))) {
                const QSignalBlocker block(hidden);
                hidden->setCurrentIndex(1);
            }
        }
        emit dialog->transferTargetChosen("upgrade", target);
        plan->setPlainText(targetOlder ? UpgradePageState::blockerText(UpgradePageState::Blocker::TargetOlder)
            : state->game.isEmpty() ? QObject::tr("选择目标后会检查当前实例的模组。")
            : QObject::tr("Minecraft %1 / %2 %3\n创建副本保留全部用户文件；更新当前实例会先创建并校验完整快照。\n平台发行版与本地声明分别显示，旧模组按下方选择保留或禁用。")
                .arg(state->game, state->loader.isEmpty() ? QObject::tr("纯原版") : state->loader, state->loaderVersion));
        if (auto *old = dialog->findChild<QPushButton *>("instanceUpgradePrepareTarget")) old->hide();
        refreshEnabled();
    };
    const auto requestLoaders = [owner, state, game, loader, loaderVersion, evaluate, upgradePage, pageState] {
        if (state->preparing || state->executing) return;
        const QSignalBlocker block(loaderVersion);
        loaderVersion->clear();
        loaderVersion->setToolTip({});
        LoadingState::finish(loaderVersion);
        const QString key = loader->currentData().toString();
        const bool hasGame = game->currentIndex() > 0 && game->currentText() == game->itemText(game->currentIndex());
        if (key.isEmpty()) loaderVersion->addItem(QObject::tr("无需加载器"), QString());
        evaluate();
        if (key.isEmpty() || !hasGame || pageState->targetOlder) {
            upgradePage->setLoaderVersions({}, {}, key.isEmpty() || pageState->targetOlder ? QString() : game->itemText(0));
            return;
        }
        LoadingState::begin(loaderVersion, QObject::tr("正在获取版本…"));
        upgradePage->showLoaderVersionLoading();
        owner->m_versionManager->requestLoaderVersions(game->currentData().toString(), loaderKind(key));
    };
    QObject::connect(owner->m_versionManager, &VersionManager::loaderVersionsFetched, dialog,
        [state, game, loader, loaderVersion, evaluate, requestLoaders, upgradePage, pageState](const QString &version, VersionManager::LoaderKind kind, bool ok,
            const LoaderMeta::LoaderVersionList &entries, const QString &problem) {
            if (state->preparing || state->executing || pageState->targetOlder) return;
            const QString key = loader->currentData().toString();
            if (version != game->currentData().toString() || game->currentText() != game->itemText(game->currentIndex())
                || key.isEmpty() || kind != loaderKind(key)) return;
            const QSignalBlocker block(loaderVersion);
            loaderVersion->clear();
            loaderVersion->setToolTip(problem);
            if (!ok) {
                LoadingState::fail(loaderVersion, MainWindowUI::loaderVersionFailedText(), requestLoaders);
                upgradePage->showLoaderVersionError(problem, requestLoaders);
                evaluate();
                return;
            }
            LoadingState::finish(loaderVersion);
            if (entries.isEmpty()) {
                const auto unavailable = MainWindowUI::loaderVersionUnavailableText();
                loaderVersion->addItem(unavailable, QString());
                upgradePage->setLoaderVersions({}, {}, unavailable);
                evaluate();
                return;
            }
            const auto placeholder = QObject::tr("请选择加载器版本");
            loaderVersion->addItem(placeholder, QString());
            int recommended = -1;
            QList<QPair<QString, QString>> pageVersions;
            for (const auto &entry : entries) {
                const auto label = entry.version + (entry.stable ? QString() : QObject::tr("（测试版）"));
                loaderVersion->addItem(label, entry.version);
                pageVersions.append({entry.version, label});
                if (recommended < 0 && entry.stable) recommended = loaderVersion->count() - 1;
            }
            if (recommended > 0) loaderVersion->setCurrentIndex(recommended);
            upgradePage->setLoaderVersions(pageVersions, loaderVersion->currentData().toString(), placeholder);
            evaluate();
        });
    const auto populate = [owner, state, game, source, requestLoaders, upgradePage](bool refreshLoaders = true) {
        if (state->preparing || state->executing) return;
        const QString previous = game->currentData().toString();
        const QString placeholder = QObject::tr("请选择 Minecraft 版本");
        const QSignalBlocker block(game);
        game->clear();
        game->addItem(placeholder, QString());
        QStringList versions = owner->m_versionManager->availableVersions();
        if (!source.realVersion.isEmpty() && !versions.contains(source.realVersion)) versions.append(source.realVersion);
        versions.removeDuplicates();
        versions = owner->m_versionManager->upgradeGameVersions(std::move(versions), upgradePage->showsSnapshots());
        for (const auto &version : versions) game->addItem(version, version);
        const int index = game->findData(previous);
        game->setCurrentIndex(index >= 0 ? index : 0);
        upgradePage->setVersionOptions(versions, placeholder);
        if (refreshLoaders || (index < 0 && !previous.isEmpty())) requestLoaders();
    };
    QObject::connect(upgradePage, &InstanceUpgradePage::snapshotVisibilityChanged, dialog,
                     [populate] { populate(false); });
    QObject::connect(owner->m_versionManager, &VersionManager::versionsFetched, dialog, [populate](const QStringList &) { populate(); });
    QObject::connect(game, QOverload<int>::of(&QComboBox::currentIndexChanged), dialog, requestLoaders);
    QObject::connect(game, &QComboBox::editTextChanged, dialog, evaluate);
    QObject::connect(loader, QOverload<int>::of(&QComboBox::currentIndexChanged), dialog, requestLoaders);
    QObject::connect(loaderVersion, QOverload<int>::of(&QComboBox::currentIndexChanged), dialog, evaluate);
    QObject::connect(retry, &QPushButton::clicked, dialog, [owner, populate] { populate(); owner->m_versionManager->fetchAvailableVersions(); });
    QObject::connect(mode, QOverload<int>::of(&QComboBox::currentIndexChanged), dialog, [mode, copyName, refreshEnabled, state, spaceCache] {
        if (mode->currentData().toBool()) spaceCache->get(state->root, state->source, true);
        copyName->setVisible(!mode->currentData().toBool()); refreshEnabled();
    });
    QObject::connect(copyName, &QLineEdit::textChanged, dialog, refreshEnabled);
    // 一次「更新实例」= 一个父任务。准备核心、复制、校验、发布都挂在它底下，
    // 任务中心只出现这一行；子任务的失败/取消只改父任务那一步的记号，终态由这里收。
    const auto beginParentTask = [owner, state, mode, copyName]() -> Tasks::TaskId {
        if (state->parent != 0) return state->parent;
        const bool inPlace = mode->currentData().toBool();
        QList<Tasks::TaskStep> steps{
            {QObject::tr("准备目标核心与加载器"), Tasks::TaskStepState::Running, {}},
            {QObject::tr("下载并校验平台适配模组"), Tasks::TaskStepState::Pending, {}},
            {inPlace ? QObject::tr("准备并校验用户文件副本")
                     : QObject::tr("复制并校验更新副本"),
             Tasks::TaskStepState::Pending, {}},
            {QObject::tr("替换核心、应用模组并发布"), Tasks::TaskStepState::Pending, {}},
            {QObject::tr("完成"), Tasks::TaskStepState::Pending, {}}};
        const QString title = inPlace
            ? QObject::tr("更新实例 %1 → Minecraft %2 / %3")
                  .arg(owner->instanceDisplayName(state->source), state->game,
                       state->loader.isEmpty() ? QObject::tr("纯原版") : state->loader)
            : QObject::tr("创建更新副本 %1 → %2")
                  .arg(owner->instanceDisplayName(state->source), copyName->text().trimmed());
        state->parent = owner->m_activityCenter->begin(
            Tasks::TaskKind::Install, title, state->source, steps);
        Tasks::TaskCapabilities caps;
        caps.canCancel = true;
        caps.canOpenLog = true;
        caps.canOpenTarget = true;
        owner->m_activityCenter->tasks()->setCapabilities(state->parent, caps);
        return state->parent;
    };
    const auto execute = [owner, dialog = QPointer<InstanceSettingsDialog>(dialog), state, mode, copyName, refreshEnabled, status, planFingerprint, selection] {
        if (!dialog || AppPaths::minecraftDir() != state->root) return;
        state->executing = true; state->finished = false;
        // 这一趟的方案指纹：失败结论按它记住（#469），成了按它清掉。
        state->attemptKey = planFingerprint();
        const QStringList keep = selection().keep;
        const QStringList replaceFiles = selection().replace;
        const QVariantMap replaceInfo = selection().info;
        const auto roots = dialog->property("upgradeCopyRoots").toStringList();
        const bool inPlace = mode->currentData().toBool();
        const QString name = copyName->text().trimmed();
        // 同一实例 + 同一目标 + 同一模组选择的失败结论：下一次进页时先弹原因与报告编号。
        const auto rememberFailure = [state](const QString &problem, const QString &reportId) {
            if (state->attemptKey.isEmpty() || problem.isEmpty()) return;
            UpgradeAttemptMemory::Entry entry;
            entry.fingerprint = state->attemptKey;
            entry.instanceId = state->source;
            entry.game = state->game;
            entry.loader = state->loader;
            entry.loaderVersion = state->loaderVersion;
            entry.problem = problem;
            entry.reportId = reportId;
            entry.at = QDateTime::currentDateTimeUtc().toString(Qt::ISODate);
            QString memoryProblem;
            UpgradeAttemptMemory::remember(AppPaths::launcherGameDataDir(), entry, &memoryProblem);
        };
        const auto completed = [owner, state, refreshEnabled, status, rememberFailure](bool changed, const QString &problem) {
            // 引擎的取消标记在下面会被收掉：先把它留在这一趟里，失败结论不该把取消算进去。
            const bool userCancelled = state->engineCancelled;
            // 引擎一收尾就把下载暂存和核心暂存收掉：成功时已发布进目标实例，失败时更不该再占空间。
            if (!state->modStageDir.isEmpty()) {
                removeTreeWithoutFollowingLinks(state->modStageDir);
                state->modStageDir.clear();
            }
            state->clearStagedCore();
            // 替换已经在候选目录里试过了，但事务在发布前失败：也写一份统一原因报告，
            // 说明是哪一步、哪个文件失败（引擎的 problem 已点名）。
            QString applyFailurePath;
            QString applyFailureReportId;
            QString applyFailureHead;
            if (!changed && !problem.isEmpty() && !state->replacementReportId.isEmpty()
                && !state->engineCancelled) {
                OperationReport::Report report;
                report.id = state->replacementReportId;
                report.kind = OperationReport::Kind::ModReplacement;
                report.title = QObject::tr("模组适配替换：%1")
                                   .arg(owner->instanceDisplayName(state->source));
                report.instanceId = state->source;
                report.sourceRoot = AppPaths::versionDir(state->source);
                report.totalFiles = qMax(1, int(state->replacementPreview.size()));
                report.failedFiles = report.totalFiles;
                report.complete = false;
                report.failureReason = problem;
                report.startedAt = QDateTime::currentDateTime();
                report.updatedAt = report.startedAt;
                report.context = QJsonObject{
                    {QStringLiteral("dataRoot"), AppPaths::launcherGameDataDir()},
                    {QStringLiteral("instanceId"), state->source}};
                int index = 0;
                for (const QString &line : state->replacementPreview.isEmpty()
                                               ? QStringList{problem}
                                               : state->replacementPreview) {
                    report.entries.append(OperationReport::Entry{
                        QObject::tr("替换文件 %1").arg(++index), 0,
                        OperationReport::EntryState::Failed, problem + QStringLiteral("\n") + line});
                }
                const QString reportPath = OperationReport::reportPath(
                    AppPaths::launcherGameDataDir(), report.id);
                QString saveProblem;
                if (OperationReport::saveReport(reportPath, report, &saveProblem)) {
                    applyFailurePath = OperationReport::writeFailureText(reportPath, report);
                    applyFailureReportId = report.id;
                    applyFailureHead = handoffFailureText(report);
                }
            }
            state->replacementReportId.clear();
            state->replacementPreview.clear();
            state->engineCancelled = false;
            state->modInstaller = nullptr;
            state->downloading = false;
            state->executing = false;
            state->finished = true; state->requiresReload = changed;
            state->problem = !problem.isEmpty() ? problem : changed ? QObject::tr("更新已完成。点击完成返回；实例设置将重新读取新版本。")
                : QObject::tr("本次更新未执行或已取消，未向原实例发布新核心。");
            if (!applyFailureReportId.isEmpty()) {
                // 交接给智能体的是报告 id + 已脱敏的明细开头，不是绝对路径：`fs.read` 只收
                // 实例内相对路径，模型拿到路径只会去撞那一面墙（完整明细走 `operations.report`）。
                state->problem += QObject::tr("\n\n替换失败原因报告 reportId=%1（完整明细用 operations.report 读）：\n%2")
                                      .arg(applyFailureReportId, applyFailureHead);
                owner->appendLog(QObject::tr("替换失败原因报告：%1")
                                     .arg(QDir::toNativeSeparators(applyFailurePath)));
                owner->appendLog(state->problem);
            }
            if (state->parent != 0) {
                if (changed && problem.isEmpty()) {
                    owner->m_activityCenter->tasks()->setStepState(
                        state->parent, 4, Tasks::TaskStepState::Done);
                    owner->m_activityCenter->finish(state->parent, true, {}, false);
                } else {
                    owner->m_activityCenter->finish(state->parent, false, state->problem, false);
                }
            }
            // 成了：这份方案上次失败的结论作废；真失败（非用户取消）：按指纹记住。
            QString memoryProblem;
            if (changed && problem.isEmpty()) {
                UpgradeAttemptMemory::forget(AppPaths::launcherGameDataDir(), state->attemptKey,
                                             &memoryProblem);
            } else if (!problem.isEmpty() && !userCancelled && !state->prepCancelled) {
                rememberFailure(state->problem, applyFailureReportId);
            }
            if (status) status->setText(state->problem);
            // 这一趟的父任务到此为止；下一次「开始更新」要重新开一行（复用旧的终态号会
            // 让新的子任务挂不上去，也会把旧步骤画到新一趟上）。
            state->parent = 0;
            refreshEnabled();
        };
        // 引擎的精确结局（成功 / 用户取消 / 失败）：`completed` 只拿到"要不要重新读设置"，
        // 拿不到"这是取消还是失败" —— 而取消不该亮红点、失败不该被说成成功。
        const auto settled = [owner, state](bool ok, bool cancelled) {
            if (cancelled) state->engineCancelled = true;
            if (state->parent == 0) return;
            if (ok) return;  // 成功由 `completed(true, …)` 那一支收尾。
            if (cancelled) owner->m_activityCenter->tasks()->cancel(state->parent);
        };
        // 父任务的粗粒度步骤 ⇒ 引擎阶段。原地升级与副本模式各自一套。
        const QHash<int, int> parentSteps = inPlace
            ? QHash<int, int>{{int(InstanceUpgrade::Stage::Checking), 2},
                              {int(InstanceUpgrade::Stage::Snapshot), 2},
                              {int(InstanceUpgrade::Stage::VerifySnapshot), 2},
                              {int(InstanceUpgrade::Stage::RetainOriginal), 3},
                              {int(InstanceUpgrade::Stage::Publish), 3},
                              {int(InstanceUpgrade::Stage::Verify), 3}}
            : QHash<int, int>{{int(InstanceUpgrade::Stage::Checking), 2},
                              {int(InstanceUpgrade::Stage::Copy), 2},
                              {int(InstanceUpgrade::Stage::VerifyCopy), 2},
                              {int(InstanceUpgrade::Stage::Publish), 3},
                              {int(InstanceUpgrade::Stage::Verify), 3}};
        const auto runUpgrade = [owner, state, completed, settled, parentSteps, inPlace, name, roots](
                                    const QList<InstanceUpgrade::ModReplacement> &replacements,
                                    const QStringList &keep) {
            // 文件事务这一段停不得：把父任务的「取消」关掉并写清原因。
            if (state->parent != 0) {
                Tasks::TaskCapabilities caps;
                caps.canCancel = false;
                caps.cancelBlockedReason = QObject::tr(
                    "文件事务已开始：复制、校验和发布须保证副本或原目录完整，中途停止会留下不完整的目录；"
                    "此阶段不支持取消。");
                owner->m_activityCenter->tasks()->setCapabilities(state->parent, caps);
                owner->m_activityCenter->tasks()->setDetail(state->parent,
                    QObject::tr("正在执行文件事务…"));
            }
            if (inPlace) {
                owner->m_instanceTransferController->upgradeInPlace(
                    state->source, state->core, completed, keep, true, state->parent, parentSteps,
                    settled, replacements, state->coreDir);
            } else {
                owner->m_instanceTransferController->upgradeToCopy(
                    state->source, name, state->core, completed, keep, true, state->parent,
                    parentSteps, settled, replacements,
                    roots, state->coreDir);
            }
        };
        // 没有勾选任何适配替换：直接进文件事务。
        if (replaceFiles.isEmpty()) {
            if (state->parent != 0) {
                owner->m_activityCenter->tasks()->setStepState(
                    state->parent, 1, Tasks::TaskStepState::Done,
                    QObject::tr("本次未勾选替换，按保留/禁用处理。"));
            }
            status->setText(inPlace ? QObject::tr("正在执行完整快照更新，请等待事务结果…")
                                    : QObject::tr("正在复制更新副本并校验，请等待事务结果…"));
            runUpgrade({}, keep);
            return;
        }

        // ---------- 2.1.3 下载并校验平台适配模组 ----------
        // 这一段的产物只落在 `versions/.wtfml/cache/operation-staging/<uuid>`：替换失败/前置失败时
        // 整趟回滚，源实例、原目录和候选目录都还没有被改过。
        const QString reportId = QUuid::createUuid().toString(QUuid::WithoutBraces);
        const QString stageDir = OperationReport::stagingDirectory(AppPaths::launcherGameDataDir(), reportId);
        state->modStageDir = stageDir;
        // `stagingDirectory()` only returns a path.  Create it before handing it to
        // PresetModInstaller, which deliberately rejects a missing or redirected root.
        const QString stagingRoot = OperationReport::stagingRoot(AppPaths::launcherGameDataDir());
        const QFileInfo stagingRootInfo(stagingRoot);
        if ((stagingRootInfo.exists()
             && (stagingRootInfo.isSymLink() || stagingRootInfo.isJunction()))
            || !QDir().mkpath(stageDir)) {
            completed(false, QObject::tr("无法创建模组适配暂存目录，未开始替换。"));
            return;
        }
        // 新增的那一行（#167 Fabric API）排第一、锁定预览时那一版（见 replacementReferences）。
        QHash<QString, QVariantMap> selectedByProject;
        QString badFile;
        const QList<Presets::ModReference> references = UpgradeAssessment::replacementReferences(
            replaceFiles, replaceInfo, &selectedByProject, &badFile);
        if (!badFile.isEmpty()) {
            completed(false, QObject::tr("「%1」的适配信息不完整，未开始替换。").arg(badFile));
            return;
        }
        if (state->parent != 0) {
            state->downloading = true;
            owner->m_activityCenter->tasks()->setStepState(
                state->parent, 1, Tasks::TaskStepState::Running);
            Tasks::TaskCapabilities caps;
            caps.canCancel = true;
            caps.canOpenLog = true;
            caps.canOpenTarget = true;
            owner->m_activityCenter->tasks()->setCapabilities(state->parent, caps);
            owner->m_activityCenter->tasks()->setDetail(
                state->parent, QObject::tr("正在下载并校验平台适配模组…"));
        }
        status->setText(QObject::tr("正在下载并校验 %1 个平台适配模组（必要前置会自动补齐）…")
                            .arg(replaceFiles.size()));
        auto *installer = new Presets::PresetModInstaller(owner, owner->m_resourceStore);
        installer->setPreviewVersions(state->checkedVersions);
        state->modInstaller = installer;
        if (state->parent != 0) {
            owner->setUpdateFlowCancel(state->parent, [installer] {
                installer->cancel();
                return true;
            }, [] { return true; });
        }
        QObject::connect(installer, &QObject::destroyed, owner, [state] {
            if (state->modInstaller == nullptr) return;
        });
        installer->start(references, stageDir, state->game,
                         state->loader.isEmpty() ? QStringLiteral("vanilla") : state->loader,
                         owner->m_settings->curseForgeApiKey(),
                         [owner, state] {
                             return state->prepCancelled
                                    || (owner->m_launcherManager != nullptr
                                        && owner->m_launcherManager->isVersionRunning(state->source));
                         },
                         [owner, state, dialog, stageDir, reportId, references, selectedByProject,
                          keep, runUpgrade, completed, status, refreshEnabled, inPlace,
                          replaceFiles, replaceInfo, rememberFailure](Presets::PresetModInstaller::Result result) {
                             state->downloading = false;
                             state->modInstaller = nullptr;
                             if (state->parent != 0) owner->clearUpdateFlowCancel(state->parent);
                             // 失败（含取消、必要前置失败、下载/校验失败）：写统一报告 +
                             // 原因报告，整趟回滚（此时盘上还没有任何实例改动）。
                             //
                             // 条目只放**真正的失败项**（`entries`），总括句与备注留在
                             // `failureReason`；三个计数按同一条口径（实际失败行）写，
                             // 不再出现「失败 3、未完成 31」这种对不上的两句。
                             const auto failReplacement = [&](const QString &why,
                                                              const QList<OperationReport::Entry> &entries,
                                                              const QStringList &notes,
                                                              bool cancelled = false) {
                                 if (!state->modStageDir.isEmpty()) {
                                     removeTreeWithoutFollowingLinks(state->modStageDir);
                                     state->modStageDir.clear();
                                 }
                                 OperationReport::Report report;
                                 report.id = reportId;
                                 report.kind = OperationReport::Kind::ModReplacement;
                                 report.title = QObject::tr("模组适配替换：%1")
                                                    .arg(owner->instanceDisplayName(state->source));
                                 report.instanceId = state->source;
                                 report.targetRoot = stageDir;
                                 report.sourceRoot = AppPaths::versionDir(state->source);
                                 report.stagingDir.clear();
                                 report.conflictPolicy = OperationReport::ConflictPolicy::SkipExisting;
                                 report.totalFiles = static_cast<int>(entries.size());
                                 report.failedFiles = static_cast<int>(entries.size());
                                 report.complete = false;
                                 report.failureReason = notes.isEmpty()
                                     ? why
                                     : (QStringList{why} + notes).join(QLatin1Char('\n'));
                                 report.startedAt = QDateTime::currentDateTime();
                                 report.updatedAt = report.startedAt;
                                 report.context = QJsonObject{
                                     {QStringLiteral("dataRoot"), AppPaths::launcherGameDataDir()},
                                     {QStringLiteral("instanceId"), state->source}};
                                 report.entries = entries;
                                 // 下一步点名到模组（#469）：计划里哪几行解不开，就写那几行。
                                 const QString nextStep = UpgradeModPreflight::nextStepText(
                                     UpgradeModPreflight::judge(result.plan, replaceFiles, replaceInfo).blocked);
                                 report.nextStep = nextStep;
                                 const QString path = OperationReport::reportPath(
                                     AppPaths::launcherGameDataDir(), report.id);
                                 QString saveProblem;
                                 QString failurePath;
                                 if (OperationReport::saveReport(path, report, &saveProblem)) {
                                     failurePath = OperationReport::writeFailureText(path, report);
                                 }
                                 QString text = report.failureReason;
                                 if (!entries.isEmpty()) {
                                     text += QObject::tr("\n\n目标：Minecraft %1 / %2 %3")
                                                 .arg(state->game, state->loader, state->loaderVersion);
                                     constexpr qsizetype detailLimit = 8;
                                     QStringList bullets;
                                     for (const OperationReport::Entry &entry : entries) {
                                         bullets.append(entry.reason.section(QLatin1Char('\n'), 0, 0));
                                     }
                                     text += QStringLiteral("\n• ") + bullets.mid(0, detailLimit).join(QStringLiteral("\n• "));
                                     if (bullets.size() > detailLimit)
                                         text += QObject::tr("\n…（还有 %1 项）")
                                                     .arg(bullets.size() - detailLimit);
                                 }
                                 if (!nextStep.isEmpty()) text += QLatin1Char('\n') + nextStep;
                                 if (!failurePath.isEmpty()) {
                                     // 交接给智能体的是报告 id + 已脱敏的明细开头，不是绝对路径
                                     // （完整明细走 `operations.report`）；盘上那份路径只进启动器日志。
                                     text += QObject::tr("\n\n原因报告 reportId=%1（完整明细用 operations.report 读）：\n%2")
                                                 .arg(report.id, handoffFailureText(report));
                                     owner->appendLog(QObject::tr("原因报告：%1")
                                                          .arg(QDir::toNativeSeparators(failurePath)));
                                 }
                                 state->executing = false;
                                 state->finished = true;
                                 state->requiresReload = false;
                                 state->engineCancelled = cancelled;
                                 state->problem = text;
                                 // 用户取消不是“方案失败”：不记进失败结论。
                                 if (!cancelled) rememberFailure(text, report.id);
                                 if (state->parent != 0) {
                                     if (cancelled) {
                                         owner->m_activityCenter->tasks()->cancel(state->parent);
                                     } else {
                                         owner->m_activityCenter->tasks()->setStepState(
                                             state->parent, 1, Tasks::TaskStepState::Failed, why);
                                         owner->m_activityCenter->finish(
                                             state->parent, false, text, false);
                                     }
                                     state->parent = 0;
                                 }
                                 if (status) status->setText(text);
                                 owner->appendLog(text);
                                 if (dialog) refreshEnabled();
                             };
                             if (result.cancelled) {
                                 failReplacement(QObject::tr("已取消下载适配模组；整个更新流程未执行，"
                                                             "源实例未作任何改动。"),
                                                 {}, {}, true);
                                 return;
                             }
                             if (!result.ok) {
                                 QList<OperationReport::Entry> entries;
                                 for (const auto &item : result.failures) {
                                     entries.append(modFailureEntry(item));
                                 }
                                 QStringList notes;
                                 if (!entries.isEmpty()) {
                                     notes.append(QObject::tr("本次计划替换 %1 个模组；未解决 %2 项（逐条见下），其余未执行。")
                                                      .arg(references.size())
                                                      .arg(entries.size()));
                                 }
                                 notes += result.notes;
                                 failReplacement(QObject::tr("模组适配下载或必要前置失败；"
                                                             "整个更新流程已回滚，源实例未作任何改动。"),
                                                 entries, notes);
                                 return;
                             }
                             // 成功路径也留痕：被按目标加载器筛掉的前置（哪一条、为什么筛）
                             // 和其它提示原样进启动器日志，不随成功静默消失。
                             for (const QString &line : result.lines) owner->appendLog(line);
                             // 读回安装器留下的审计表：里面是**真正下好并校验过**的文件。
                             QFile audit(QDir(stageDir).filePath(
                                 QStringLiteral("wtfml.preset-mod-install.json")));
                             if (!audit.open(QIODevice::ReadOnly) || audit.size() > 8 * 1024 * 1024) {
                                 failReplacement(QObject::tr("无法读取适配模组的下载清单，"
                                                             "整个更新流程未执行。"),
                                                 {}, {});
                                 return;
                             }
                             const auto auditObject = QJsonDocument::fromJson(audit.readAll()).object();
                             audit.close();
                             QList<InstanceUpgrade::ModReplacement> replacements;
                             QStringList actualChanges;
                             QSet<QString> seenProjects;
                             for (const QJsonValue &value : auditObject.value(
                                      QStringLiteral("plannedFiles")).toArray()) {
                                 const QJsonObject entry = value.toObject();
                                 const QString project = entry.value(QStringLiteral("project")).toString();
                                 const QString versionId = entry.value(QStringLiteral("versionId")).toString();
                                 const QString filename = entry.value(QStringLiteral("filename")).toString();
                                 const QString sha1 = entry.value(QStringLiteral("sha1")).toString();
                                 // 这张审计表是**从盘上读回来的**（安装器写的，可谁都能改），
                                 // 里面的 `filename` 就当数据看：先过文件名那一套规矩
                                 // （`..` / 冒号 / 保留设备名 / 太长），再拼 `mods/<它>`。
                                 if (!filename.endsWith(QStringLiteral(".jar"), Qt::CaseInsensitive)
                                     || sha1.size() != 40
                                     || !InstanceFiles::validateFileName(filename).isEmpty()) {
                                     continue;
                                 }
                                 const QString staged = QDir(stageDir).filePath(
                                     QStringLiteral("mods/") + filename);
                                 if (!QFileInfo(staged).isFile()) continue;
                                 InstanceUpgrade::ModReplacement one;
                                 one.stagedPath = staged;
                                 one.fileName = filename;
                                 one.sha1 = sha1;
                                 one.size = QFileInfo(staged).size();
                                 one.projectKey = project;
                                 one.versionId = versionId;
                                 const auto selected = selectedByProject.constFind(project);
                                 if (selected != selectedByProject.cend()) {
                                     const QVariantMap info = selected.value();
                                     const auto expectedSize = info.value(QStringLiteral("size")).toLongLong();
                                     const auto expectedHash = info.value(QStringLiteral("sha1")).toString();
                                     if (versionId != info.value(QStringLiteral("versionId")).toString()
                                         || (!expectedHash.isEmpty() && sha1.compare(expectedHash, Qt::CaseInsensitive) != 0)
                                         || (expectedSize > 0 && expectedSize != one.size)) {
                                         failReplacement(
                                             QObject::tr("确认时锁定的发行版与实际下载到的不同（确认 %1，实际 %2）；"
                                                         "更新已完整回滚，源实例未作任何改动。"
                                                         "请重新打开升级向导重新预检后再执行。")
                                                 .arg(info.value(QStringLiteral("versionId")).toString(),
                                                      versionId)
                                                 + pinNoteSuffix(result.plan, project),
                                             {modProjectEntry(project,
                                                              QObject::tr("确认的发行版与下载到的不一致"))},
                                             {});
                                         return;
                                     }
                                     seenProjects.insert(project);
                                     one.replaces = info.value(QStringLiteral("oldFile")).toString();
                                     one.title = info.value(QStringLiteral("title")).toString();
                                     one.fromVersion = info.value(QStringLiteral("fromVersion")).toString();
                                     one.toVersion = info.value(QStringLiteral("versionNumber")).toString();
                                     one.fromDependency = false;
                                     // 升级替换本质上也是一次下载：落盘名按**同一套设置**（原始名 / 中文名 / 方括号…）
                                     // 走，不然同一个模组从下载页装是 `[钠] sodium.jar`、从升级进来却成了 `sodium.jar`。
                                     // 认不出中文名、或与候选目录里别的文件撞名时保平台名 —— 绝不因为改名把整趟更新弄失败。
                                     {
                                         const qsizetype colon = project.indexOf(QLatin1Char(':'));
                                         ResourceCatalog::Source renameSource = ResourceCatalog::Source::Modrinth;
                                         const QString renameProject =
                                             colon > 0 && ResourceCatalog::sourceFromKey(project.left(colon), &renameSource)
                                                 ? project.mid(colon + 1)
                                                 : project;
                                         const QString preferred = ModNameIndex::downloadFileName(
                                             one.fileName, renameSource, renameProject,
                                             ResourceCatalog::projectPageUrl(renameSource, ResourceCatalog::Kind::Mod, QString()),
                                             info.value(QStringLiteral("title")).toString());
                                         if (!preferred.isEmpty() && preferred != one.fileName &&
                                             InstanceFiles::validateFileName(preferred).isEmpty()) {
                                             // 候选目录里所有替换文件都还在**平台名**上；按同一个目录判撞名即可，
                                             // 真正落盘时 copyReplacementIntoCandidate() 还会按最终名字再遇一次。
                                             const QString renameDir = QDir(stageDir).filePath(QStringLiteral("mods"));
                                             const QString preferredPath = QDir(renameDir).filePath(preferred);
                                             const bool conflicts = QFileInfo::exists(preferredPath) &&
                                                                    QFileInfo(preferredPath).fileName() != one.replaces;
                                             if (!conflicts) one.fileName = preferred;
                                         }
                                     }
                                     actualChanges.append(
                                         one.replaces.isEmpty()
                                             ? QObject::tr("新增：%1（%2 %3）")
                                                   .arg(filename, one.title, one.toVersion)
                                             : QObject::tr("替换：%1 → %2（%3 %4 → %5）")
                                                   .arg(one.replaces, filename, one.title,
                                                        one.fromVersion, one.toVersion));
                                 } else {
                                     one.replaces.clear();
                                     one.title = project;
                                     one.fromDependency = true;
                                     actualChanges.append(
                                         QObject::tr("新增必要前置：%1（%2）").arg(filename, project));
                                 }
                                 replacements.append(one);
                             }
                             for (auto it = selectedByProject.cbegin(); it != selectedByProject.cend(); ++it) {
                                 if (!seenProjects.contains(it.key())) {
                                     failReplacement(
                                         QObject::tr("未从平台获取到「%1」的适配文件；整个更新流程已回滚。")
                                             .arg(it.value().value(QStringLiteral("title")).toString()),
                                         {modProjectEntry(it.key(), QObject::tr("无可下载的适配文件"))}, {});
                                     return;
                                 }
                             }
                             if (replacements.isEmpty()) {
                                 failReplacement(QObject::tr("适配下载已完成，但无可用文件；"
                                                             "整个更新流程未执行。"),
                                                 {}, {});
                                 return;
                             }
                             state->replacementReportId = reportId;
                             state->replacementPreview = actualChanges;
                             if (state->parent != 0) {
                                 owner->m_activityCenter->tasks()->setStepState(
                                     state->parent, 1, Tasks::TaskStepState::Done,
                                     QObject::tr("已下载并校验 %1 个文件。").arg(replacements.size()));
                                 owner->m_activityCenter->tasks()->setStepState(
                                     state->parent, 2, Tasks::TaskStepState::Running);
                             }
                             status->setText(inPlace
                                 ? QObject::tr("正在执行完整快照更新，请等待事务结果…")
                                 : QObject::tr("正在复制更新副本并校验，请等待事务结果…"));
                             runUpgrade(replacements, keep);
                         });
    };
    QObject::connect(start, &QPushButton::clicked, dialog,
        [owner, dialog, state, mode, copyName, status, selectors, start, refreshEnabled, execute,
         beginParentTask, pageState, planFingerprint, runPreflight, spaceCache, selection] {
            if (pageState->targetOlder) return;
            if (state->preparing || state->executing || (selection().include && UpgradeAssessment::checkPending(dialog))
                || selection().pending != 0) return;
            if (!mode->currentData().toBool() && dialog->property("upgradeCopyRoots").toStringList().isEmpty()) return;
            state->finished = false; state->problem.clear();
            // 依赖闭包先于核心准备（#469）：先确认模组方案解得开，再去下载目标核心。
            {
                const QString planKey = planFingerprint();
                if (!selection().replace.isEmpty()) {
                    if (state->preflighting) return;
                    if (state->preflightKey != planKey) {
                        status->setText(QObject::tr("正在预检模组前置（只读，不下载）…"));
                        const QPointer<QPushButton> startGuard(start);
                        runPreflight([startGuard](bool ok) {
                            if (!ok || !startGuard) return;
                            // 预检通过后重新走一遍（期间改了选择会再预检一次）。
                            QTimer::singleShot(0, startGuard.data(),
                                               [startGuard] { if (startGuard) startGuard->click(); });
                        });
                        return;
                    }
                    if (!state->preflight.ok) {
                        const QString next = UpgradeModPreflight::nextStepText(state->preflight.blocked);
                        InlineMessage::warning(owner->m_ui->overlay(), QObject::tr("模组前置解不开"),
                            QObject::tr("所选方案里有模组的必要前置在目标版本上解不开，未开始准备目标核心。\n\n%1")
                                .arg(next.isEmpty() ? state->preflight.problem : next));
                        return;
                    }
                }
                // 上次同一方案失败过：先把原因与报告编号摆出来，别让用户重复踩。
                UpgradeAttemptMemory::Entry last;
                QString memoryProblem;
                if (UpgradeAttemptMemory::find(AppPaths::launcherGameDataDir(), planKey, &last,
                                               &memoryProblem)
                    && !last.problem.isEmpty()) {
                    const bool retry = InlineMessage::question(
                        owner->m_ui->overlay(), QObject::tr("这个方案上次已经失败过"),
                        QObject::tr("同一实例、同一目标、同一模组选择上次失败：\n\n%1\n\n按同一方案再试一次吗？")
                            .arg(last.problem.left(800)),
                        QObject::tr("仍要重试"), QObject::tr("返回调整方案"), false);
                    if (!retry) return;
                }
            }
            const auto notifyImportBlock = [owner] {
                const QString reason = owner->m_importController->downloadBlockReason();
                if (reason.isEmpty()) return false;
                InlineMessage::warning(owner->m_ui->overlay(), QObject::tr("暂时无法更新"), reason);
                return true;
            };
            if (notifyImportBlock()) return;
            // 向导的确认页已经确认过方案，这里只做运行前检查并开始执行，避免重复弹窗。
            // 暂停着的下载任务先让位（#355），不该因为它挡住更新；正在下的照旧拒绝。
            if (owner->m_downloadQueue != nullptr) owner->m_downloadQueue->yieldPaused();
            if (AppPaths::minecraftDir() != state->root || owner->m_downloadInFlight || !owner->sharedDownloaderIdle()
                || owner->m_instanceTransferController->copying()
                || owner->installingVersionIds().contains(state->source)
                || owner->m_launcherManager->isVersionRunning(state->source)) {
                InlineMessage::warning(owner->m_ui->overlay(), QObject::tr("暂时无法更新"), QObject::tr("游戏目录已改变，或当前实例/下载/文件操作正在运行。请完成后重试。")); return;
            }
            if (!mode->currentData().toBool()) {
                const QString name = copyName->text().trimmed();
                const QString error = InstanceFiles::validateDirName(name);
                if (!error.isEmpty() || QFileInfo::exists(AppPaths::versionDir(name))) {
                    InlineMessage::warning(owner->m_ui->overlay(), QObject::tr("副本名称不可用"), error.isEmpty() ? QObject::tr("实例名称已存在，请更换名称。") : error); return;
                }
            }
            if (mode->currentData().toBool()
                && state->source.compare(owner->m_versionManager->instanceGameVersion(state->source), Qt::CaseInsensitive) == 0) {
                InlineMessage::warning(owner->m_ui->overlay(), QObject::tr("请创建更新副本"),
                    QObject::tr("当前实例是共享的原版核心，不能直接替换。选择创建更新副本即可保留原版和用户文件。")); return;
            }
            if (mode->currentData().toBool()) {
                // 空间不够就现在说，别等核心准备完、事务跑到一半才被拦下（#468）。
                auto space = spaceCache->get(state->root, state->source);
                if (!spaceCache->future.isFinished()) return;
                space.availableBytes = QStorageInfo(state->root).bytesAvailable();
                if (space.known && space.availableBytes >= 0 && space.availableBytes < space.neededBytes) {
                    InlineMessage::warning(owner->m_ui->overlay(), QObject::tr("磁盘空间不足"),
                        QObject::tr("原地升级需要约 %1（候选目录、完整快照和解压校验，实例大小 %2，另留 32 MiB），当前可用 %3。请先释放空间再试。")
                            .arg(BackupFiles::sizeText(space.neededBytes),
                                 BackupFiles::sizeText(space.instanceBytes),
                                 BackupFiles::sizeText(space.availableBytes)));
                    return;
                }
            }
            if (!state->core.isEmpty() && !state->coreDir.isEmpty() &&
                QFileInfo::exists(state->coreDir + QLatin1Char('/') + state->core + QStringLiteral(".json"))) {
                beginParentTask();
                owner->m_activityCenter->tasks()->setStepState(state->parent, 0,
                    Tasks::TaskStepState::Done);
                owner->m_activityCenter->tasks()->setStepState(state->parent, 1,
                    Tasks::TaskStepState::Running);
                execute(); return;
            }
            {
                const QStringList unknown = dialog->property("upgradeUnknownMods").toStringList();
                if (!unknown.isEmpty()) {
                    owner->appendLog(QObject::tr("实例更新声明检查：%1 项未知/需确认（必须逐项选择）\n%2")
                                         .arg(unknown.size())
                                         .arg(unknown.join(QLatin1Char('\n'))));
                }
            }
            QString installerJava = owner->m_javaSettings->javaPath();
            const QPointer<InstanceSettingsDialog> settingsGuard(dialog);
            const QString targetGame = state->game;
            const QString targetLoader = state->loader;
            const QString targetLoaderVersion = state->loaderVersion;
            const auto targetStillCurrent = [&] {
                return settingsGuard && settingsGuard->isVisible() && state->game == targetGame &&
                       state->loader == targetLoader && state->loaderVersion == targetLoaderVersion;
            };
            if (!state->loader.isEmpty() && !owner->m_installPage->pickInstallerJava(state->game,
                VersionManager::loaderIndexForKind(loaderKind(state->loader)), &installerJava)) return;
            if (!targetStillCurrent()) return;
            if (notifyImportBlock()) return;
            if (owner->m_downloadQueue != nullptr) owner->m_downloadQueue->yieldPaused();
            if (AppPaths::minecraftDir() != state->root || owner->m_downloadInFlight || !owner->sharedDownloaderIdle()
                || owner->m_instanceTransferController->copying() || owner->installingVersionIds().contains(state->source)
                || owner->m_launcherManager->isVersionRunning(state->source)) return;
            state->clearStagedCore();
            const QString coreBaseRoot = AppPaths::upgradeCoreStagingRootDir();
            const QFileInfo coreBaseInfo(coreBaseRoot);
            if (coreBaseInfo.isSymLink() || coreBaseInfo.isJunction() || !QDir().mkpath(coreBaseRoot)) {
                InlineMessage::warning(owner->m_ui->overlay(), QObject::tr("暂时无法更新"),
                    QObject::tr("无法创建升级核心暂存目录：%1").arg(QDir::toNativeSeparators(coreBaseRoot)));
                return;
            }
            const QString stageUuid = QUuid::createUuid().toString(QUuid::WithoutBraces);
            const QString stageDir = coreBaseRoot + QLatin1Char('/') + stageUuid;
            const QString lockPath = coreBaseRoot + QLatin1Char('/') + stageUuid + QStringLiteral(".lock");
            auto stageLock = std::make_unique<QLockFile>(lockPath);
            stageLock->setStaleLockTime(0);
            if (!stageLock->tryLock() || !QDir().mkpath(stageDir)) {
                stageLock->unlock();
                InlineMessage::warning(owner->m_ui->overlay(), QObject::tr("暂时无法更新"),
                    QObject::tr("无法初始化升级核心暂存目录：%1").arg(QDir::toNativeSeparators(stageDir)));
                return;
            }
            state->core = stageUuid;
            state->coreDir = stageDir;
            state->coreBaseRoot = coreBaseRoot;
            state->coreLockPath = lockPath;
            state->coreLock = std::move(stageLock);
            state->prepCancelled = false;
            // 父任务必须在 `setDownloadUiBusy(true)` **之前**建好：那一下会调
            // `DownloadTaskLedgerController::begin()`，它按父任务决定核心准备是挂在这一步底下
            // 还是另起一行。
            beginParentTask();
            owner->m_downloadTaskLedger->setParent(state->parent, 0);
            owner->setUpdateFlowCancel(state->parent, [owner, state] {
                owner->m_downloadTaskLedger->setUserCancelInFlight(true);
                const bool requested = owner->m_versionManager->cancelActiveDownload();
                if (!requested) {
                    owner->m_downloadTaskLedger->setUserCancelInFlight(false);
                    return false;
                }
                state->prepCancelled = true;
                return true;
            }, [owner] {
                return owner->m_versionManager != nullptr
                       && owner->m_versionManager->canCancelDownload();
            });
            state->preparing = true; selectors->setEnabled(false); start->setEnabled(false);
            status->setText(QObject::tr("正在准备目标核心与加载器，完成后自动继续…"));
            auto *vm = owner->m_versionManager;
            vm->setProperty("instanceUpdatePreparedId", state->core);
            owner->m_installOccupancy.setBatch(InstallOccupancy::Batch::Install, state->core);
            owner->m_downloadCompletion->clear();
            owner->markFileOperationBusy(state->source);
            owner->setDownloadUiBusy(true); owner->m_downloadTaskLedger->begin();
            const auto core = state->core;
            QObject::connect(vm, &VersionManager::versionDownloadFinished, owner,
                [owner, guard = QPointer<InstanceSettingsDialog>(dialog), state, core, selectors = QPointer<QWidget>(selectors), status = QPointer<QLabel>(status), refreshEnabled, execute, selection, planFingerprint,
                 approvedPlan = planFingerprint()]
                (const QString &id, bool ok, const QString &problem) {
                    if (!state->preparing || id != core) return;
                    state->preparing = false; owner->releaseFileOperationBusy(state->source);
                    owner->m_versionManager->setProperty("instanceUpdatePreparedId", QVariant());
                    const Tasks::TaskId parent = state->parent;
                    state->parent = 0;
                    // 准备这一段的取消入口到此为止：后面是文件事务，由 `execute()` 另摆能力位。
                    owner->clearUpdateFlowCancel(parent);
                    const bool cancelled = state->prepCancelled && !ok;
                    state->prepCancelled = false;
                    const auto failParent = [owner, parent](bool cancel, const QString &detail) {
                        if (parent == 0) return;
                        if (cancel) {
                            owner->m_activityCenter->tasks()->cancel(parent);
                        } else {
                            owner->m_activityCenter->tasks()->setStepState(
                                parent, 0, Tasks::TaskStepState::Failed, detail);
                            owner->m_activityCenter->finish(parent, false, detail, false);
                        }
                    };
                    if (!guard) {
                        state->clearStagedCore();
                        failParent(cancelled, problem);
                        return;
                    }
                    if (selectors) selectors->setEnabled(true);
                    if (!ok || AppPaths::minecraftDir() != state->root) {
                        state->clearStagedCore();
                        state->finished = true;
                        state->problem = ok ? QObject::tr("游戏目录已改变，未继续更新。")
                            : cancelled ? QObject::tr("已取消准备核心，原实例没有改变。")
                                        : problem;
                        failParent(cancelled, state->problem);
                        if (status) status->setText(state->problem);
                        refreshEnabled(); return;
                    }
                    state->parent = parent;  // 准备成功：后面的文件事务还挂在同一行上。
                    owner->m_versionManager->clearVersionJsonCache();
                    if (state->parent != 0) {
                        owner->m_activityCenter->tasks()->setStepState(
                            state->parent, 0, Tasks::TaskStepState::Done);
                        owner->m_activityCenter->tasks()->setStepState(
                            state->parent, 1, Tasks::TaskStepState::Running);
                    }
                    if (planFingerprint() != approvedPlan ||
                        (selection().include && (UpgradeAssessment::checkPending(guard) || selection().pending != 0))) {
                        state->finished = true;
                        state->problem = QObject::tr("核心已准备。请重新确认当前迁移方案。");
                        failParent(true, state->problem);
                        state->parent = 0;
                        refreshEnabled(); return;
                    }
                    QTimer::singleShot(0, guard, execute);
                });
            QTimer::singleShot(900000, vm, [vm, core] {
                if (vm->property("instanceUpdatePreparedId").toString() == core) vm->cancelActiveDownload();
            });
            if (state->loader.isEmpty()) vm->prepareStagedVanillaCore(state->core, state->coreDir, state->game);
            else vm->prepareStagedLoaderCore(state->core, state->coreDir, state->game, loaderKind(state->loader), state->loaderVersion, installerJava);
        });
    QObject::connect(dialog, &QObject::destroyed, owner, [state] {
        if (!state->preparing && !state->executing) {
            state->clearStagedCore();
        }
    });
    populate();
}
