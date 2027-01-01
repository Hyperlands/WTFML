// Maintenance/creation pages, file inspection and transfer/upgrade presentation.
#include "InstanceSettingsDialog.hpp"
#include "MainWindowPageLayout.hpp"
#include "ItemViewContextMenu.hpp"
#include <QCoreApplication>
#include "ResourcePackPage.hpp"
#include "WheelSafeComboBox.hpp"
#include "MainWindowUI.hpp"

#include "Animations.hpp"
#include "Theme.hpp"   // 浮层的底色（Theme::Part::Panel）

#include <QAbstractItemView>  // eventFilter()：那两件导航控件共同的兜底（focusInEvent 替人挑第一条）
#include <QCheckBox>
#include <QButtonGroup>
#include <QComboBox>
#include <QCompleter>
#include <QDir>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QFileDialog>
#include <QFileInfo>
#include <QFont>
#include <QFutureWatcher>
#include <QImage>
#include <QImageReader>
#include <QtConcurrent/QtConcurrentRun>
#include <QFontMetrics>   // 左栏那一列的宽度（见 navListWidth()）
#include <QGuiApplication>
#include <QMimeData>
#include <QHBoxLayout>
#include "FlowLayout.hpp"
#include <QHeaderView>
#include <QIcon>
#include <QItemSelectionModel>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QElapsedTimer>
#include <QMouseEvent>
#include <QPainter>
#include <QPixmap>
#include <QPlainTextEdit>
#include <QPointer>
#include <QPushButton>
#include <QScreen>
#include <QScrollArea>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QSize>
#include <QUrl>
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
#include <QAbstractTextDocumentLayout>
#include <QResizeEvent>
#include <QShowEvent>
#include <QTextBlock>
#include <QTextLayout>
#include <QWheelEvent>
#include <QtMath>
#include <memory>
#include <utility>
#include <algorithm>
#include <functional>

#include "ConfigFileEditorPage.hpp"
#include "InstanceFilesPage.hpp"
#include "MainWindowUI.hpp"
#include "MemorySlider.hpp"
#include "VersionIcons.hpp"
// 第 1 格那个世界设置。头文件那边已经 include 了它（进参是个嵌套类型），
// 这一句是给"这一份 .cpp 自己用得上它的完整定义"留的。
#include "WorldSettingsPage.hpp"
#include "InstanceSettingsDialogInternals.hpp"
#include "VersionTreeDelegate.hpp"


namespace {
QStringList lifecycleBatchSuffixes(const QString &key) {
    if (key == QStringLiteral("screenshots"))
        return {QStringLiteral("png"), QStringLiteral("jpg"), QStringLiteral("jpeg")};
    if (key == QStringLiteral("replay")) return {QStringLiteral("mcpr")};
    if (key == QStringLiteral("structure")) return {QStringLiteral("nbt")};
    if (key == QStringLiteral("schematic"))
        return {QStringLiteral("litematic"), QStringLiteral("schematic"),
                QStringLiteral("schem"), QStringLiteral("nbt")};
    return {};
}

/// 日志、崩溃报告不按后缀判断：目录里的任何文件都能批量操作（旧日志的后缀五花八门）。
bool lifecycleBatchAnyFile(const QString &key) {
    return key == QStringLiteral("logs") || key == QStringLiteral("crash");
}

// 默认给历史详情留六行。列表吸收剩余高度，小窗口仍可压缩详情并在框内滚动。
class HistoryDetails final : public QPlainTextEdit {
public:
    using QPlainTextEdit::QPlainTextEdit;

    QSize sizeHint() const override {
        auto size = QPlainTextEdit::sizeHint();
        const auto margins = contentsMargins();
        const int frame = margins.top() + margins.bottom();
        // 按正文的中西文混排和行距量一次，避免逐行舍入。Qt 还会从可见高度扣去 1 像素。
        QTextLayout sample(QStringLiteral("历史 Ag"), document()->defaultFont(), viewport()); // i18n-ignore
        sample.beginLayout();
        auto line = sample.createLine();
        line.setLeadingIncluded(true);
        line.setNumColumns(sample.text().size());
        sample.endLayout();
        size.setHeight(qCeil(6 * line.height() + 2 * document()->documentMargin()) + frame + 1);
        return size;
    }
};

/// 随文本内容自动撑高、关掉内部竖滑条的只读文本框（实例迁移计划用，避免与外层表单双滑条）。
class AutoHeightPlainTextEdit final : public QPlainTextEdit {
public:
    explicit AutoHeightPlainTextEdit(QWidget *parent = nullptr) : QPlainTextEdit(parent) {
        setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
        connect(this, &QPlainTextEdit::textChanged, this, [this] { syncHeight(); });
        if (auto *docLayout = document() ? document()->documentLayout() : nullptr) {
            connect(docLayout, &QAbstractTextDocumentLayout::documentSizeChanged, this,
                    [this](const QSizeF &) { syncHeight(); });
        }
        syncHeight();
    }

    void syncHeight() {
        QTextDocument *doc = document();
        qreal textHeight = 0.0;
        if (doc != nullptr) {
            for (QTextBlock block = doc->begin(); block.isValid(); block = block.next()) {
                const QRectF geom = blockBoundingGeometry(block);
                textHeight += geom.height() > 0.0 ? geom.height()
                                                  : qreal(qMax(1, fontMetrics().lineSpacing()));
            }
        }
        if (textHeight <= 0.0) {
            textHeight = qreal(qMax(1, fontMetrics().lineSpacing()));
        }
        const int docMargin = doc != nullptr ? qCeil(doc->documentMargin() * 2.0) : 0;
        const QMargins margins = contentsMargins();
        const int chrome = qMax(margins.top() + margins.bottom(),
                                rect().height() - contentsRect().height());
        const int target = qCeil(textHeight) + docMargin + chrome;
        if (minimumHeight() != target || maximumHeight() != target) {
            setFixedHeight(target);
            updateGeometry();
        }
    }

protected:
    void resizeEvent(QResizeEvent *event) override {
        QPlainTextEdit::resizeEvent(event);
        syncHeight();
    }

    void showEvent(QShowEvent *event) override {
        QPlainTextEdit::showEvent(event);
        syncHeight();
    }

    void wheelEvent(QWheelEvent *event) override {
        event->ignore();
    }
};

/// 随条目数自动撑高、关掉内部竖滑条的列表（实例迁移勾选项用，避免与外层表单双滑条）。
class AutoHeightListWidget final : public QListWidget {
public:
    explicit AutoHeightListWidget(QWidget *parent = nullptr) : QListWidget(parent) {
        setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
        syncHeight();
    }

    void syncHeight() {
        int rowsHeight = 0;
        const int fallbackRow = fontMetrics().height() + 10;
        for (int i = 0; i < count(); ++i) {
            const int h = sizeHintForRow(i);
            rowsHeight += h > 0 ? h : fallbackRow;
        }
        const QMargins margins = contentsMargins();
        const int target = rowsHeight + 2 * frameWidth() + margins.top() + margins.bottom()
                           + (count() > 0 ? 4 : 0);
        if (minimumHeight() != target || maximumHeight() != target) {
            setFixedHeight(target);
            updateGeometry();
        }
    }

protected:
    void showEvent(QShowEvent *event) override {
        QListWidget::showEvent(event);
        syncHeight();
    }

    void wheelEvent(QWheelEvent *event) override {
        event->ignore();
    }
};

}  // namespace

bool InstanceSettingsDialog::isLifecycleBatchFile(const QString &key, const QString &path) {
    if (lifecycleBatchAnyFile(key)) return !path.isEmpty();
    return lifecycleBatchSuffixes(key).contains(QFileInfo(path).suffix(), Qt::CaseInsensitive);
}

void InstanceSettingsDialog::requestLifecycleBatch(const QString &key, const QStringList &paths,
                                                   LifecycleBatchAction action) {
    // 确认框（`InlineMessage::question`）、落盘和重列全在 `lifecycleBatchRequested` 那一发的
    // **嵌套事件循环**里：期间再按一次不重发同一批。选择**不在这里清** —— 用户在确认框上点
    // 「取消」时原来的选择得还在（issue #26）。
    if (m_lifecycleBatchPending) return;
    QStringList eligible;
    for (const QString &path : paths) {
        const QFileInfo info(path);
        if (key == QStringLiteral("save") ? info.isDir() : (!info.isDir() && isLifecycleBatchFile(key, path)))
            eligible.append(path);
    }
    if (eligible.isEmpty()) return;
    const QPointer<InstanceSettingsDialog> alive(this);
    m_lifecycleBatchPending = true;
    emit lifecycleBatchRequested(key, eligible, action);
    if (alive) m_lifecycleBatchPending = false;
}

void InstanceSettingsDialog::setupLifecycleFiles(const QString &key, InstanceFilesPage *files) {
    const auto byTime = [](QList<InstanceFilesPage::ListedFile> &listed) {
        std::sort(listed.begin(), listed.end(), [](const auto &a, const auto &b) {
            return a.info.lastModified() > b.info.lastModified();
        });
    };
    const auto filesIn = [](const QString &dir, const QStringList &suffixes) {
        QStringList filters;
        for (const QString &suffix : suffixes) filters.append(QStringLiteral("*.") + suffix);
        return dir.isEmpty() ? QFileInfoList() : QDir(dir).entryInfoList(filters, QDir::Files);
    };
    if (key == QStringLiteral("screenshots")) {
        // 截图的图标位按 16:9 放宽（行高不变），缩略图在后台线程解。
        files->setIconSlot(QSize(57, 32));
        files->setFileLister([this, filesIn, byTime] {
            ++m_lifecycleThumbGeneration;
            QList<InstanceFilesPage::ListedFile> listed;
            for (const QFileInfo &info : filesIn(m_fileDirs.value(QStringLiteral("screenshots")),
                                                 lifecycleBatchSuffixes(QStringLiteral("screenshots")))) {
                const QSize pixels = QImageReader(info.absoluteFilePath()).size();
                listed.append({info, pixels.isValid() ? QStringLiteral("%1×%2").arg(pixels.width()).arg(pixels.height())
                                                      : QString(), 0});
                requestLifecycleThumb(info.absoluteFilePath());
            }
            byTime(listed);
            return listed;
        });
    } else if (key == QStringLiteral("replay")) {
        files->setFileLister([this, filesIn, byTime] {
            QList<InstanceFilesPage::ListedFile> listed;
            for (const QFileInfo &info : filesIn(m_fileDirs.value(QStringLiteral("replay")),
                                                 lifecycleBatchSuffixes(QStringLiteral("replay"))))
                listed.append({info, QString(), 0});
            byTime(listed);
            return listed;
        });
    } else if (key == QStringLiteral("structure")) {
        // 各个世界的 generated/**/structures/*.nbt；说明那一位写它属于哪个世界。
        files->setFileLister([this, byTime] {
            QList<InstanceFilesPage::ListedFile> listed;
            const QString root = m_fileDirs.value(QStringLiteral("save"));
            if (root.isEmpty()) return listed;
            for (const QFileInfo &world : QDir(root).entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot)) {
                const QString generated = world.absoluteFilePath() + QStringLiteral("/generated");
                QDirIterator it(generated, {QStringLiteral("*.nbt")}, QDir::Files, QDirIterator::Subdirectories);
                while (it.hasNext()) {
                    it.next();
                    if (QDir(generated).relativeFilePath(it.filePath()).contains(QStringLiteral("/structures/")))
                        listed.append({it.fileInfo(), world.fileName(), 0});
                }
            }
            byTime(listed);
            return listed;
        });
    } else if (key == QStringLiteral("logs")) {
        // 游戏日志和崩溃报告合成一页，两颗带条数的筛选片分开看。
        files->setSourceFilters({tr("游戏日志"), tr("崩溃报告")}, {tr("暂无游戏日志"), tr("暂无崩溃报告")},
                                {tr("共 %1 个日志文件"), tr("共 %1 个崩溃报告")});
        files->setFileLister([this, byTime] {
            QList<InstanceFilesPage::ListedFile> listed;
            const QStringList dirs{m_fileDirs.value(QStringLiteral("logs")), m_fileDirs.value(QStringLiteral("crash"))};
            for (int source = 0; source < dirs.size(); ++source) {
                if (dirs.at(source).isEmpty()) continue;
                for (const QFileInfo &info : QDir(dirs.at(source)).entryInfoList(QDir::Files))
                    listed.append({info, QString(), source});
            }
            byTime(listed);
            return listed;
        });
    }
    // 双击 / 回车：日志在启动器内的查看器里开（认 gzip），其余交给系统默认程序。
    connect(files, &InstanceFilesPage::activateRequested, this, [this, key](const QString &path, bool isDir) {
        if (isDir || path.isEmpty()) return;
        if (key == QStringLiteral("logs")) emit openLogFileRequested(path);
        else emit openInstanceFileRequested(path);
    });
}

void InstanceSettingsDialog::refreshLifecycleBatchFiles(const QString &key) {
    if (key == QStringLiteral("worldbackup")) {
        refreshLifecycleFiles(key);
    } else if (auto *files = m_filesPages.value(key == QStringLiteral("crash") ? QStringLiteral("logs") : key)) {
        files->refresh();
    }
}

/// 「创作工具 / 维护」那几页里**的一页**。第一次切过去才跑（见 ensurePage()）。
void InstanceSettingsDialog::buildLifecyclePage(const QString &key) {
    // 截图 / 回放 / 结构 / 日志的列表和模组页同一套（InstanceFilesPage）。
    if (isLifecycleFilesKey(key)) {
        buildFilePage(key);
        return;
    }
    // 有两页是**从别的页里搬按钮**过来的（见下面那几处 `buttonRow({findChild…})`）：
    // 那几颗按钮得先在原来那一页里建出来 —— 页是懒建的，没建就是 nullptr，搬过来的是个洞。
    if (key == QStringLiteral("diagnosis")) {
        ensurePage(launchCategoryKey());    // 「补全版本文件」在「启动」那一页上
        ensurePage(overviewCategoryKey());  // 「检查并修复」在概览上
    } else if (key == QStringLiteral("operationsmenu")) {
        ensurePage(overviewCategoryKey());  // 快照 / 复制 / 导出 / 删除那四颗都在概览上
    }
    {
        const bool scrollFormPage = key == QStringLiteral("operationsmenu")
                                    || key == QStringLiteral("migration")
                                    || key == QStringLiteral("upgrade");
        QWidget *page = scrollFormPage ? addPage(key) : addViewportPage(key);
        auto *layout = page != nullptr ? qobject_cast<QVBoxLayout *>(page->layout()) : nullptr;
        if (layout == nullptr) {
            return;
        }
        // Old page keys remain valid for saved navigation and external callers;
        // showPage() redirects them to the consolidated maintenance pages.
        if (key == QStringLiteral("integrity") || key == QStringLiteral("repair") ||
            key == QStringLiteral("export") || key == QStringLiteral("diagnosticsmenu") ||
            key == QStringLiteral("integritymenu") || key == QStringLiteral("snapshots")) {
            // 这几页的内容已经并进去了（见上面那句），只留一个空壳占位。
            return;
        }
        const auto addStaticWidget = [layout, scrollFormPage](QWidget *widget,
                                                              Qt::Alignment alignment = Qt::Alignment()) {
            if (scrollFormPage) layout->addWidget(widget, 0, alignment);
            else Theme::addScrollGutterAligned(layout, widget, alignment);
        };
        const auto hint = [addStaticWidget, page](const QString &text) {
            auto *label = new QLabel(text, page);
            label->setWordWrap(true);
            addStaticWidget(label);
        };
        const auto action = [addStaticWidget, page, this](const QString &text, const std::function<void()> &callback) {
            auto *button = new QPushButton(text, page);
            Theme::markButton(button, Theme::ButtonKind::Neutral);
            connect(button, &QPushButton::clicked, this, callback);
            addStaticWidget(button, Qt::AlignLeft);
            return button;
        };
        int commandWidth = 160;
        for (const QString &name : {createSnapshotButtonName(), restoreSnapshotButtonName(),
                 QStringLiteral("inspectRecoveryButton"), QStringLiteral("instanceOpenSnapshotFolderButton"),
                 copyButtonName(), exportButtonName(),
                 deleteButtonName(), integrityCheckButtonName(), repairFilesButtonName()}) {
            // 34 = 次要 / 危险按钮左右各 16 的内边距加 1px 边。
            if (auto *button = findChild<QPushButton *>(name))
                commandWidth = qMax(commandWidth, button->fontMetrics().horizontalAdvance(button->text()) + 34);
        }
        const auto buttonRow = [page, addStaticWidget, commandWidth](const QList<QPushButton *> &buttons,
                                                                     bool singleLine = false) {
            auto *rowHost = new QWidget(page);
            rowHost->setObjectName(QStringLiteral("instanceMaintenanceActionRow"));
            int rowWidth = commandWidth;
            for (auto *button : buttons)
                if (button) rowWidth = qMax(rowWidth, button->fontMetrics().horizontalAdvance(button->text()) + 34);
            auto *line = singleLine ? new QHBoxLayout : nullptr;
            if (line) {
                line->setContentsMargins(0, 0, 0, 0);
                line->setSpacing(8);
                // 强制单行的四颗放不下左右 16：字短（中文）用 11（字到边 12）；英文在 960 宽下连 11
                // 也放不下，保持 6。530 是最小窗口宽下这一列放得下的宽度。
                int need = 3 * 8 + 4 * 24;
                for (auto *button : buttons)
                    if (button) need += button->fontMetrics().horizontalAdvance(button->text());
                rowHost->setStyleSheet(QStringLiteral("QPushButton { padding-left: %1px; padding-right: %1px; }")
                                           .arg(need <= 530 ? 11 : 6));
            }
            QLayout *row = line ? static_cast<QLayout *>(line) : new FlowLayout(8, 8);
            rowHost->setLayout(row);
            addStaticWidget(rowHost);
            for (auto *button : buttons) {
                if (!button) continue;
                if (auto *previous = button->parentWidget(); previous && previous != page && previous != rowHost)
                    previous->hide();
                button->setParent(rowHost);
                if (button->objectName() == createSnapshotButtonName())
                    button->setToolTip(createSnapshotTooltip() + QLatin1Char('\n') + createSnapshotHint());
                if (button->objectName() == restoreSnapshotButtonName())
                    button->setToolTip(restoreSnapshotTooltip() + QLatin1Char('\n') + restoreSnapshotHint());
                if (button->property("wtfmlButtonKind").toString().isEmpty())
                    Theme::markButton(button, Theme::ButtonKind::Neutral);
                if (line) {
                    button->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
                    button->setMinimumWidth(button->fontMetrics().horizontalAdvance(button->text()) + 20);
                    button->setMaximumWidth(rowWidth);
                    button->setFixedHeight(actionButtonHeight());
                } else {
                    button->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
                    button->setFixedSize(rowWidth, actionButtonHeight());
                }
                row->addWidget(button);
                button->show();
            }
            if (line) line->addStretch(1);
        };
        if (key == QStringLiteral("timeline")) {
            layout->setContentsMargins(0, 0, 0, 14);
            auto *filters = new QWidget(page);
            auto *row = new QHBoxLayout(filters);
            row->setContentsMargins(0, 0, 0, 0);
            auto *search = new QLineEdit(filters);
            search->setObjectName(QStringLiteral("instanceHistorySearch"));
            search->setPlaceholderText(tr("搜索本实例的任务和错误"));
            search->setClearButtonEnabled(true);
            auto *problems = new QCheckBox(tr("仅异常"), filters);
            problems->setObjectName(QStringLiteral("instanceHistoryProblems"));
            Theme::markSwitch(problems);
            row->addWidget(search, 1);
            auto *problemLabel = new QLabel(problems->text(), filters);
            problemLabel->setBuddy(problems);
            row->addWidget(problemLabel);
            row->addWidget(problems);
            addStaticWidget(filters);
            auto *empty = new QLabel(tr("暂无匹配记录。这里只显示任务中心仍保留、可确认属于本实例的任务。"), page);
            empty->setObjectName(QStringLiteral("instanceHistoryEmpty"));
            empty->setWordWrap(true);
            empty->setAlignment(Qt::AlignCenter);
            layout->addWidget(empty, 1);
            auto *list = new QListWidget(page);
            list->setObjectName(QStringLiteral("instanceHistoryList"));
            m_lifecycleLists.insert(key, list);
            list->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
            list->setTextElideMode(Qt::ElideRight);
            Theme::applyViewportScrollGutter(list);
            layout->addWidget(list, 2);
            auto *detail = new HistoryDetails(page);
            detail->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
            detail->setReadOnly(true);
            detail->setObjectName(QStringLiteral("instanceHistoryDetail"));
            connect(list, &QListWidget::currentItemChanged, detail, [detail](QListWidgetItem *item) {
                detail->setPlainText(item ? item->data(Qt::UserRole + 1).toString() : QString());
            });
            connect(search, &QLineEdit::textChanged, this, &InstanceSettingsDialog::filterInstanceHistory);
            connect(problems, &QCheckBox::toggled, this, &InstanceSettingsDialog::filterInstanceHistory);
            auto *undo = new QPushButton(tr("撤销上一次更新…"), page);
            undo->setObjectName(undoUpdateButtonName());
            connect(undo, &QPushButton::clicked, this, [this] {
                if (!leaveBlockedByUnsavedEdits()) emit undoUpdateRequested();
            });
            auto *logs = new QPushButton(tr("查看日志"), page);
            auto *diagnose = new QPushButton(tr("检查与诊断"), page);
            connect(logs, &QPushButton::clicked, this, [this] { showPage(QStringLiteral("logs")); });
            connect(diagnose, &QPushButton::clicked, this, [this] { showPage(QStringLiteral("diagnosis")); });
            // 历史页只有三项短操作。换行布局的 heightForWidth 会把列表与详情的
            // 首选高度一起传到外层滚动区，导致小窗口连实例标题都被滚走。
            buttonRow({logs, diagnose, undo}, true);
            layout->addWidget(detail);
            undo->hide();
            filterInstanceHistory();
            return;
        }
        if (key == QStringLiteral("operationsmenu")) {
            bool firstSection = true;
            const auto section = [page, layout, &firstSection](const QString &text) {
                layout->addWidget(InstanceSettingsDialogInternals::overviewSection(text, page, firstSection));
                firstSection = false;
            };
            section(tr("备份与恢复"));
            buttonRow({findChild<QPushButton *>(createSnapshotButtonName()),
                       findChild<QPushButton *>(restoreSnapshotButtonName()),
                       findChild<QPushButton *>(QStringLiteral("inspectRecoveryButton"))});
            // 「打开快照文件夹」单独一行（#519）：`MainWindow::openBackupFolder()` 早就有
            // `Kind::Instance` 那一档，只是没有入口。它只开目录、不碰盘。
            auto *openSnapshots = new QPushButton(tr("打开快照文件夹"), page);
            openSnapshots->setObjectName(QStringLiteral("instanceOpenSnapshotFolderButton"));
            openSnapshots->setToolTip(tr("打开这个实例快照所在的备份目录。"));
            connect(openSnapshots, &QPushButton::clicked, this,
                    &InstanceSettingsDialog::openSnapshotFolderRequested);
            buttonRow({openSnapshots});
            section(tr("复制与导出"));
            buttonRow({findChild<QPushButton *>(copyButtonName()), findChild<QPushButton *>(exportButtonName())});
            section(tr("自定义键位与选项"));
            const auto defaultButton = [this, page](const QString &text, const QString &name, GameDefaultsAction operation) {
                auto *button = new QPushButton(text, page);
                button->setObjectName(name);
                connect(button, &QPushButton::clicked, this, [this, operation] { emit gameDefaultsRequested(operation); });
                return button;
            };
            buttonRow({defaultButton(tr("存为自定义键位"), QStringLiteral("instanceSaveDefaultKeys"), GameDefaultsAction::SaveKeys),
                       defaultButton(tr("使用自定义键位"), QStringLiteral("instanceUseDefaultKeys"), GameDefaultsAction::UseKeys),
                       defaultButton(tr("存为自定义选项"), QStringLiteral("instanceSaveDefaultOptions"), GameDefaultsAction::SaveOptions),
                       defaultButton(tr("使用自定义选项"), QStringLiteral("instanceUseDefaultOptions"), GameDefaultsAction::UseOptions)},
                      /*singleLine=*/true);
            section(tr("删除实例"));
            hint(deleteHint());
            buttonRow({findChild<QPushButton *>(deleteButtonName())});
            layout->addStretch(1);
            return;
        }
        if (key == QStringLiteral("worldbackup")) {
            action(tr("返回存档"), [this]() { showPage(QStringLiteral("save")); })
                ->setObjectName(QStringLiteral("instanceWorldBackupBack"));
            hint(tr("仅备份所选世界。"));
            auto *list = new QListWidget(page);
            list->setObjectName(QStringLiteral("instanceWorldBackupList"));
            m_lifecycleLists.insert(key, list);
            Theme::applyViewportScrollGutter(list);
            layout->addWidget(list, 1);
            action(tr("刷新世界列表"), [this, key]() { refreshLifecycleFiles(key); });
            action(tr("创建世界备份"), [this, list]() {
                if (auto *item = list->currentItem()) {
                    const QString path = item->data(Qt::UserRole).toString();
                    if (!path.isEmpty()) emit backupSelectedWorldRequested(path);
                }
            });
            action(tr("恢复世界备份…"), [this, list]() {
                if (auto *item = list->currentItem()) {
                    const QString path = item->data(Qt::UserRole).toString();
                    if (!path.isEmpty()) emit restoreSelectedWorldRequested(path);
                }
            });
        } else if (key == QStringLiteral("diagnosis")) {
            auto *refresh = new QPushButton(tr("重新诊断"), page);
            refresh->setObjectName(diagnosisRefreshButtonName());
            connect(refresh, &QPushButton::clicked, this, [this] { emit diagnosisRequested(); });
            auto *repair = findChild<QPushButton *>(repairFilesButtonName());
            buttonRow({refresh, findChild<QPushButton *>(integrityCheckButtonName()), repair});
            m_diagnosisReport = new QPlainTextEdit(page);
            m_diagnosisReport->setObjectName(diagnosisReportName());
            m_diagnosisReport->setReadOnly(true);
            m_diagnosisReport->setPlainText(diagnosisPendingText());
            m_diagnosisReport->setLineWrapMode(QPlainTextEdit::WidgetWidth);
            Theme::applyViewportScrollGutter(m_diagnosisReport);
            layout->addWidget(m_diagnosisReport, 1);
        } else if (key == QStringLiteral("migration") || key == QStringLiteral("upgrade")) {
            // 「迁移」和「升级」共用一套控件：目标 → 计划正文 → 可勾选的范围表 → 动手那一颗。
            // 计划怎么算、勾什么、兼容性怎么说全在 `TransferPlanner`；这一层只摆字。
            //
            // NOTE: 「升级」**不下载任何东西** —— 目标版本必须是这个游戏文件夹里已经
            // 装好的那一份。要装新版本走下载页（这里只说清这一条，不假装能装）。
            const bool upgrade = key == QStringLiteral("upgrade");
            if (upgrade) {
                auto *context = new QLabel(page);
                context->setObjectName(QStringLiteral("instanceUpgradeContext"));
                context->setWordWrap(true);
                context->setTextInteractionFlags(Qt::TextSelectableByMouse);
                layout->addWidget(context);
                hint(tr("原地更新将先创建完整快照，确认后开始。"));
            } else {
                hint(tr("仅增量复制文件，不覆盖同名项；请确保双方游戏均已退出。"));
            }
            auto *targetLine = new QHBoxLayout();
            auto *targetLabel = new QLabel(upgrade ? tr("目标版本") : tr("目标实例"), page);
            auto *combo = new QComboBox(page);
            combo->setObjectName(transferTargetComboName(key));
            combo->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
            if (upgrade) {
                combo->setEditable(true);
                combo->setInsertPolicy(QComboBox::NoInsert);
                combo->lineEdit()->setPlaceholderText(tr("搜索目标版本或加载器"));
                combo->completer()->setFilterMode(Qt::MatchContains);
                combo->completer()->setCompletionMode(QCompleter::PopupCompletion);
            }
            targetLine->addWidget(targetLabel);
            targetLine->addWidget(combo, 1);
            layout->addLayout(targetLine);
            m_transferTargets.insert(key, combo);
            if (upgrade) {
                auto *prepare = new QPushButton(tr("准备此版本的核心与加载器…"), page);
                prepare->setObjectName(QStringLiteral("instanceUpgradePrepareTarget"));
                prepare->setAutoDefault(false);
                Theme::markButton(prepare, Theme::ButtonKind::Primary);
                layout->addWidget(prepare, 0, Qt::AlignLeft);
                prepare->hide();
                connect(prepare, &QPushButton::clicked, this, [this] {
                    const QString selected = transferTarget(QStringLiteral("upgrade"));
                    if (selected.startsWith(QStringLiteral("@download:"))) emit prepareUpgradeTargetRequested(selected.mid(10));
                });
            }

            // 计划正文：只读、可选中复制（用户想把这份范围说明贴到别处就用得上）。
            // 迁移页走随内容撑高、无内部滑条的文本框，由外层 instanceSettingsScroll-migration 统一滚动。
            QPlainTextEdit *plan = upgrade ? new QPlainTextEdit(page)
                                           : static_cast<QPlainTextEdit *>(new AutoHeightPlainTextEdit(page));
            plan->setObjectName(transferPlanTextName(key));
            plan->setReadOnly(true);
            plan->setPlainText(tr("正在准备计划…"));
            plan->setLineWrapMode(QPlainTextEdit::WidgetWidth);
            layout->addWidget(plan, upgrade ? 2 : 0);
            m_transferPlans.insert(key, plan);

            // 可勾选的范围表。**只让勾选框可用、不让整行被选中**：点行 = 勾/取消勾，
            // 不会出现"选中了一条但没勾上"那种两套状态。
            QListWidget *items = upgrade ? new QListWidget(page)
                                         : static_cast<QListWidget *>(new AutoHeightListWidget(page));
            items->setObjectName(transferItemsListName(key));
            items->setSelectionMode(QAbstractItemView::NoSelection);
            items->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);  // 窄栏里长项省略号收尾，不出横向滚动条
            layout->addWidget(items, upgrade ? 3 : 0);
            m_transferItems.insert(key, items);
            if (upgrade) {
                layout->removeWidget(plan); layout->removeWidget(items);
                auto *columns = new QHBoxLayout;
                auto *assessment = new QWidget(page);
                auto *assessmentLayout = new QVBoxLayout(assessment);
                assessmentLayout->setContentsMargins(0, 0, 0, 0);
                assessmentLayout->addWidget(new QLabel(tr("版本与迁移评估"), assessment));
                const int lineHeight = plan->fontMetrics().lineSpacing();
                plan->setMinimumHeight(lineHeight * 4 + 16);
                plan->setMaximumHeight(lineHeight * 10 + 16);
                assessmentLayout->addWidget(plan);
                auto *summary = new QLabel(tr("模组声明：正在读取…"), assessment);
                summary->setObjectName(QStringLiteral("instanceUpgradeModSummary"));
                summary->setWordWrap(true);
                auto *checkRow = new QHBoxLayout;
                checkRow->addWidget(summary, 1);
                auto *refreshCheck = new QPushButton(tr("重新检查"), assessment);
                refreshCheck->setObjectName(QStringLiteral("instanceUpgradeRecheck"));
                refreshCheck->setAutoDefault(false);
                Theme::markButton(refreshCheck, Theme::ButtonKind::Neutral);
                // 点击转成对话框自己的一发信号：接的人在**这一页建出来之前**就 attach 了，
                // 拿不到这颗按钮（见 .hpp 里 upgradeRecheckRequested()）。
                connect(refreshCheck, &QPushButton::clicked, this,
                        &InstanceSettingsDialog::upgradeRecheckRequested);
                checkRow->addWidget(refreshCheck);
                assessmentLayout->addLayout(checkRow);
                auto *mods = new QTreeWidget(assessment);
                mods->setObjectName(QStringLiteral("instanceUpgradeModChecks"));
                mods->setHeaderLabels({tr("当前模组"), tr("状态"), tr("依据")});
                mods->setRootIsDecorated(false);
                mods->setAlternatingRowColors(false);
                mods->setMinimumHeight(80);
                mods->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);  // 表格不出横向滚动条
                items->setMinimumHeight(80);
                // 模组名列也按内容宽，剩下的都给依据列：英文依据句子长，两列平分时被省略。
                mods->header()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
                // 状态列按内容宽：钉 240 时窄窗下第一列只剩几十像素，表头「当前模组」都被截掉。
                mods->header()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
                mods->header()->setSectionResizeMode(2, QHeaderView::Stretch);
                assessmentLayout->addWidget(mods, 1);
                auto *scope = new QWidget(page);
                scope->setMaximumWidth(290);
                auto *scopeLayout = new QVBoxLayout(scope);
                scopeLayout->setContentsMargins(0, 0, 0, 0);
                auto *scopeHint = new QLabel(tr("副本保留内容\n原地更新保留全部用户文件。"), scope);
                scopeHint->setWordWrap(true);
                scopeLayout->addWidget(scopeHint);
                scopeLayout->addWidget(items, 1);
                columns->addWidget(assessment, 3); columns->addWidget(scope, 1);
                layout->addLayout(columns, 1);
            }
            connect(items, &QListWidget::itemChanged, this,
                    [this, key] { updateTransferApplyState(key); });

            auto *apply = action(upgrade ? tr("创建升级副本…") : tr("迁移…"), [this, key]() {
                emit transferApplyRequested(key, transferTarget(key), transferSelectedKeys(key));
            });
            apply->setObjectName(transferApplyButtonName(key));
            if (upgrade) {
                auto *inPlace = action(tr("完整快照并原地升级…"), [this, key] {
                    emit upgradeInPlaceRequested(transferTarget(key));
                });
                inPlace->setObjectName(QStringLiteral("instanceUpgradeInPlaceButton"));
                auto *rollback = action(tr("回滚最近一次更新…"), [this] { emit rollbackUpgradeRequested(); });
                rollback->setObjectName(QStringLiteral("instanceUpgradeRollbackButton"));
                layout->removeWidget(apply); layout->removeWidget(inPlace); layout->removeWidget(rollback);
                auto *actions = new FlowLayout(6, 6);
                Theme::markButton(apply, Theme::ButtonKind::Primary);
                Theme::markButton(inPlace, Theme::ButtonKind::Danger);
                actions->addWidget(apply); actions->addWidget(inPlace); actions->addStretch(); actions->addWidget(rollback);
                layout->addLayout(actions);
            }

            // 换目标 ⇒ 只发"选的是谁"，计划由接的人算好再递回来（和选一行读元数据同一套）。
            connect(combo, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
                    [this, key, combo] {
                        const QString id = combo->currentData().toString();
                        emit transferTargetChosen(key, id);
                    });
            if (upgrade) connect(combo, &QComboBox::editTextChanged, this, [this, key] {
                updateTransferApplyState(key);
                emit transferTargetChosen(key, transferTarget(key));
            });
            updateTransferApplyState(key);
        }
        if (key != QStringLiteral("upgrade") && key != QStringLiteral("diagnosis")
            && key != QStringLiteral("worldbackup")) {
            layout->addStretch(1);
        }
        // 调用方（controller）**开页那一刻**就把这些灌进来了，而这一页是第一次切过去才建
        // 的 —— 存的那些在这儿摆上去（见 replayTransferPage() / setDiagnosisText()）。
        if (key == QStringLiteral("migration") || key == QStringLiteral("upgrade")) {
            replayTransferPage(key);
        }
        if (key == QStringLiteral("diagnosis") && !m_diagnosisText.isEmpty()) {
            setDiagnosisText(m_diagnosisText);
        }
    }
}

void InstanceSettingsDialog::setInstanceHistory(const QList<HistoryEntry> &entries, bool canUndoUpdate) {
    m_historyEntries = entries;
    std::stable_sort(m_historyEntries.begin(), m_historyEntries.end(),
                     [](const HistoryEntry &a, const HistoryEntry &b) { return a.time > b.time; });
    if (auto *undo = findChild<QPushButton *>(undoUpdateButtonName()))
        undo->setVisible(canUndoUpdate);
    filterInstanceHistory();
}

void InstanceSettingsDialog::filterInstanceHistory() {
    auto *list = m_lifecycleLists.value(QStringLiteral("timeline"));
    if (!list) return;
    const QString needle = findChild<QLineEdit *>(QStringLiteral("instanceHistorySearch"))->text().trimmed();
    const bool problems = findChild<QCheckBox *>(QStringLiteral("instanceHistoryProblems"))->isChecked();
    const QString previous = list->currentItem() ? list->currentItem()->data(Qt::UserRole).toString() : QString();
    list->clear();
    for (const HistoryEntry &entry : std::as_const(m_historyEntries)) {
        if (problems && !entry.problem) continue;
        if (!needle.isEmpty() && !entry.title.contains(needle, Qt::CaseInsensitive)
            && !entry.detail.contains(needle, Qt::CaseInsensitive)) continue;
        const QString time = entry.time.toLocalTime().toString(QStringLiteral("yyyy-MM-dd HH:mm"));
        auto *item = new QListWidgetItem(time + QStringLiteral("   ·   ") + entry.title, list);
        item->setData(Qt::UserRole, entry.key);
        item->setData(Qt::UserRole + 1, entry.detail);
        if (entry.key == previous) list->setCurrentItem(item);
    }
    if (!list->currentItem() && list->count()) list->setCurrentRow(0);
    const bool any = list->count() > 0;
    list->setVisible(any);
    findChild<QPlainTextEdit *>(QStringLiteral("instanceHistoryDetail"))->setVisible(any);
    findChild<QLabel *>(QStringLiteral("instanceHistoryEmpty"))->setVisible(!any);
}

void InstanceSettingsDialog::refreshLifecycleFiles(const QString &key) {
    // 只剩「世界备份」那张世界列表（其余几页是 InstanceFilesPage，自己列）。
    auto *list = m_lifecycleLists.value(key);
    if (list == nullptr || key != QStringLiteral("worldbackup")) return;
    const QString current = list->currentItem() != nullptr ? list->currentItem()->data(Qt::UserRole).toString()
                                                           : QString();
    list->clear();
    const QString root = m_fileDirs.value(QStringLiteral("save"));
    if (root.isEmpty() || !QDir(root).exists()) return;
    for (const QFileInfo &world : QDir(root).entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Time)) {
        auto *item = new QListWidgetItem(
            world.fileName() + QLatin1Char('\n') + world.lastModified().toString(QStringLiteral("yyyy-MM-dd HH:mm"))
                + QStringLiteral(" / ") + InstanceFilesPage::formatSize(world.size()),
            list);
        item->setData(Qt::UserRole, world.absoluteFilePath());
        item->setToolTip(world.absoluteFilePath());
        if (world.absoluteFilePath() == current) list->setCurrentItem(item);
    }
}

void InstanceSettingsDialog::setDiagnosisText(const QString &text) {
    // 页可能是后建的（见 ensurePage()）：先存着，buildLifecyclePage() 里再摆上去。
    m_diagnosisText = text;
    if (m_diagnosisReport == nullptr) return;
    m_diagnosisReport->setPlainText(text.isEmpty() ? diagnosisPendingText() : text);
}

// ---------- 「迁移」/「升级」那两页 ----------
//
// 两页的控件是 buildLifecyclePage() 建好的；这一组只负责"把接的人递来的东西摆上去"和
// "把用户勾了什么读回来"。**不读盘、不算兼容性、也不写盘**。

void InstanceSettingsDialog::setTransferTargets(const QString &key,
                                                const QList<QPair<QString, QString>> &targets) {
    m_transferTargetRows.insert(key, targets);
    auto *combo = m_transferTargets.value(key);
    if (combo == nullptr) {
        // 页还没建：把"现在选的是哪一项"算出来存着 —— controller 紧接着会读
        // transferTarget()（见那边 setTransferTargets 之后的那一句）。
        const QString previous = m_transferTargetId.value(key);
        QString kept;
        for (const QPair<QString, QString> &target : targets) {
            if (target.second == previous) kept = previous;
        }
        // 认不出来（或者本来就没选过）就落在下拉框的第 0 项上：升级那一页的第 0 项是
        // 「请选择目标版本」（空 data），迁移那一页的第 0 项就是第一个目标。
        if (kept.isEmpty() && key != QStringLiteral("upgrade") && !targets.isEmpty()) {
            kept = targets.first().second;
        }
        m_transferTargetId.insert(key, kept);
        return;
    }
    // 这一发**不出声**：灌列表是 controller 在开页时做的，它紧接着会自己算第一份计划；
    // 这里要是发 currentIndexChanged，controller 会在同一次调用里再算一遍（白扫一次盘）。
    const QSignalBlocker blocker(combo);
    const QString previous = transferTarget(key);
    combo->clear();
    if (key == QStringLiteral("upgrade")) combo->addItem(tr("请选择目标版本"), QString());
    for (const QPair<QString, QString> &target : targets) {
        combo->addItem(target.first, target.second);
    }
    const int keep = combo->findData(previous);
    if (keep >= 0) combo->setCurrentIndex(keep);
    m_transferTargetId.insert(key, transferTarget(key));
    updateTransferApplyState(key);
}

void InstanceSettingsDialog::setTransferPlan(const QString &key, const QString &text) {
    m_transferPlanText.insert(key, text);
    auto *plan = m_transferPlans.value(key);
    if (plan == nullptr) return;
    plan->setPlainText(text);
}

void InstanceSettingsDialog::setUpgradeContext(const QString &text) {
    m_upgradeContextText = text;
    if (auto *label = findChild<QLabel *>(QStringLiteral("instanceUpgradeContext"))) label->setText(text);
}

void InstanceSettingsDialog::setUpgradeModChecks(const QList<QStringList> &rows, const QString &summary) {
    // 页可能是后建的（见 ensurePage()）：先存着，那一页建出来时 replayTransferPage() 再摆。
    setProperty("upgradeRowsRevision", property("upgradeRowsRevision").toULongLong() + 1);
    m_upgradeModRows = rows;
    m_upgradeModSummary = summary;
    if (auto *tree = findChild<QTreeWidget *>(QStringLiteral("instanceUpgradeModChecks"))) {
        const int scroll = tree->verticalScrollBar()->value();
        const QString selected = tree->currentItem() ? tree->currentItem()->text(0) : QString();
        bool expanded = false;
        for (int i = 0; i < tree->topLevelItemCount(); ++i)
            if (tree->topLevelItem(i)->data(0, Qt::UserRole + 1).toBool()) expanded = tree->topLevelItem(i)->isExpanded();
        tree->setUpdatesEnabled(false);
        tree->clear();
        // 「模组数」不算新增的那一行（第 9 格 "add"，#167 Fabric API）：它不是实例里已有的模组。
        int modRows = 0;
        for (const auto &row : rows) if (row.value(8) != QStringLiteral("add")) ++modRows;
        tree->setProperty("upgradeModCount", modRows);
        // 报告直接读这份原始行（含评估分类），不再从界面文字反推。
        setProperty("upgradeModRows", QVariant::fromValue(rows));
        QTreeWidgetItem *compatible = nullptr;
        QList<QStringList> ordered;
        if (property("modernUpgradeWizard").toBool()) {
            for (const auto &row : rows) if (row.value(5) != QStringLiteral("compatible")) ordered.append(row);
            for (const auto &row : rows) if (row.value(5) == QStringLiteral("compatible")) ordered.append(row);
        } else ordered = rows;
        for (const auto &row : ordered) {
            QTreeWidgetItem *item = nullptr;
            if (property("modernUpgradeWizard").toBool() && row.value(5) == QStringLiteral("compatible")) {
                if (!compatible) {
                    compatible = new QTreeWidgetItem(tree);
                    compatible->setData(0, Qt::UserRole + 1, true);
                    compatible->setFlags(Qt::ItemIsEnabled);
                }
                item = new QTreeWidgetItem(compatible, row.mid(0, 3));
            } else item = new QTreeWidgetItem(tree, row.mid(0, 3));
            if (!row.value(7).isEmpty()) {
                item->setData(0, Qt::UserRole + 2, row.value(7));
            }
            if (property("modernUpgradeFlow").toBool() && !row.value(3).isEmpty()) {
                item->setData(0, Qt::UserRole, row.value(3));
                auto *choice = new WheelSafeComboBox(tree);
                const QVariantMap overrides = property("upgradeModOverrides").toMap();
                const QVariant previous = overrides.value(row.value(3));
                int index = 0;
                if (row.value(8) == QStringLiteral("add")) {
                    // 实例里本来没有、要新增的那一项（#167 Fabric API）：只有「安装」/「不安装」，
                    // 一定有默认值 ⇒「未确认项全部保留 / 全部禁用」那两颗不会改到它。
                    // 列表没到 / 取不到 / 为空（第 7 格空）时只剩「不安装」。
                    if (!row.value(6).isEmpty()) choice->addItem(tr("安装"), QStringLiteral("replace"));
                    choice->addItem(MainWindowUI::fabricApiDeclinedText(), QStringLiteral("skip"));
                    choice->setItemData(choice->count() - 1, MainWindowUI::fabricApiDeclinedToolTip(),
                                        Qt::ToolTipRole);
                    const QString wanted = previous.isValid() ? previous.toString() : row.value(4);
                    index = wanted == QStringLiteral("replace") && choice->count() > 1 ? 0 : choice->count() - 1;
                } else {
                    choice->addItem(tr("请选择处理方式"), QVariant());
                    choice->addItem(tr("禁用，保留文件"), false);
                    choice->addItem(tr("保留启用"), true);
                    const bool canReplace = !row.value(6).isEmpty();
                    if (canReplace) {
                        choice->addItem(tr("替换为平台适配版 %1").arg(row.value(6)),
                                        QStringLiteral("replace"));
                    }
                    if (previous.isValid()) {
                        if (previous.typeId() == QMetaType::QString
                            && previous.toString() == QStringLiteral("replace")) {
                            index = canReplace ? 3 : 0;
                        } else {
                            index = previous.toBool() ? 2 : 1;
                        }
                    } else if (row.value(4) == QStringLiteral("replace") && canReplace) {
                        index = 3;
                    } else if (row.value(4) == QStringLiteral("keep")) {
                        index = 2;
                    } else if (row.value(4) == QStringLiteral("disable")) {
                        index = 1;
                    }
                }
                choice->setCurrentIndex(index);
                choice->setProperty("upgradeModFile", row.value(3));
                connect(choice, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this, choice] {
                    auto overrides = property("upgradeModOverrides").toMap();
                    const QString file = choice->property("upgradeModFile").toString();
                    if (choice->currentData().isValid()) overrides.insert(file, choice->currentData());
                    else overrides.remove(file);
                    setProperty("upgradeModOverrides", overrides);
                    emit upgradeModChoiceChanged(file);
                });
                tree->setItemWidget(item, 3, choice);
            }
            for (int column = 0; column < qMin(3, row.size()); ++column) item->setToolTip(column, row.at(column));
            if (!selected.isEmpty() && row.value(0) == selected) tree->setCurrentItem(item);
        }
        if (compatible) {
            compatible->setText(0, tr("正常兼容（%1）").arg(compatible->childCount()));
            compatible->setExpanded(expanded);
        }
        tree->setRootIsDecorated(compatible != nullptr);
        tree->doItemsLayout();
        tree->verticalScrollBar()->setValue(scroll);
        tree->setUpdatesEnabled(true);
    }
    if (auto *label = findChild<QLabel *>(QStringLiteral("instanceUpgradeModSummary"))) label->setText(summary);
    updateTransferApplyState(QStringLiteral("upgrade"));
}

QStringList InstanceSettingsDialog::upgradeKeptMods() const {
    QStringList files;
    if (auto *tree = findChild<QTreeWidget *>(QStringLiteral("instanceUpgradeModChecks"))) {
        for (QTreeWidgetItemIterator it(tree); *it; ++it) {
            auto *item = *it;
            if (item->data(0, Qt::UserRole + 1).toBool()) continue;
            auto *choice = qobject_cast<QComboBox *>(tree->itemWidget(item, 3));
            if (choice && choice->currentData().typeId() == QMetaType::Bool
                && choice->currentData().toBool()) {
                files.append(item->data(0, Qt::UserRole).toString());
            }
        }
    }
    return files;
}

QStringList InstanceSettingsDialog::upgradeReplaceMods() const {
    QStringList files;
    if (auto *tree = findChild<QTreeWidget *>(QStringLiteral("instanceUpgradeModChecks"))) {
        for (QTreeWidgetItemIterator it(tree); *it; ++it) {
            auto *item = *it;
            if (item->data(0, Qt::UserRole + 1).toBool()) continue;
            auto *choice = qobject_cast<QComboBox *>(tree->itemWidget(item, 3));
            if (choice && choice->currentData().typeId() == QMetaType::QString
                && choice->currentData().toString() == QStringLiteral("replace")) {
                files.append(item->data(0, Qt::UserRole).toString());
            }
        }
    }
    return files;
}

QVariantMap InstanceSettingsDialog::upgradeModReplacements() const {
    return property("upgradeModReplacements").toMap();
}

int InstanceSettingsDialog::upgradePendingModCount() const {
    int pending = 0;
    if (auto *tree = findChild<QTreeWidget *>(QStringLiteral("instanceUpgradeModChecks"))) {
        for (QTreeWidgetItemIterator it(tree); *it; ++it) {
            if ((*it)->data(0, Qt::UserRole + 1).toBool()) continue;
            auto *choice = qobject_cast<QComboBox *>(tree->itemWidget(*it, 3));
            if (!choice || !choice->currentData().isValid()) ++pending;
        }
    }
    return pending;
}

void InstanceSettingsDialog::setTransferItems(const QString &key,
                                              const QList<QPair<QString, QString>> &items,
                                              const QStringList &defaultKeys) {
    m_transferItemRows.insert(key, items);
    m_transferItemDefaults.insert(key, defaultKeys);
    auto *list = m_transferItems.value(key);
    if (list == nullptr) return;
    // 清空 / 添加都会经 itemChanged，而这里正是一批**程序摆上去的**默认勾选 —— 挡掉这
    // 一批只是别让它把"按钮状态"重算三遍；算三遍也没有副作用，但更吵。
    const QSignalBlocker blocker(list);
    list->clear();
    if (key == QStringLiteral("upgrade") && list->parentWidget() != nullptr) {
        // 升级页右栏最长一项放得下（勾选框 + 留白约 56 px），上限仍是那一栏的 290。
        int widest = 0;
        for (const QPair<QString, QString> &entry : items)
            widest = qMax(widest, list->fontMetrics().horizontalAdvance(entry.first));
        list->parentWidget()->setMinimumWidth(qMin(290, widest + 56));
    }
    for (const QPair<QString, QString> &entry : items) {
        auto *item = new QListWidgetItem(entry.first, list);
        item->setData(Qt::UserRole, entry.second);
        item->setFlags(item->flags() | Qt::ItemIsUserCheckable);
        item->setCheckState(defaultKeys.contains(entry.second) ? Qt::Checked : Qt::Unchecked);
    }
    if (auto *autoList = dynamic_cast<AutoHeightListWidget *>(list)) {
        autoList->syncHeight();
    }
    updateTransferApplyState(key);
}

QString InstanceSettingsDialog::transferTarget(const QString &key) const {
    auto *combo = m_transferTargets.value(key);
    if (combo == nullptr) {
        // 页还没建（第一次切过去才建）：读存着的那一位，见 setTransferTargets()。
        return m_transferTargetId.value(key);
    }
    if (combo->isEditable() && combo->currentText() != combo->itemText(combo->currentIndex())) return {};
    return combo->currentData().toString();
}

void InstanceSettingsDialog::replayTransferPage(const QString &key) {
    // 页刚建出来：把 controller 开页那一刻灌进来的那一份摆上去（顺序照着它当时的先后）。
    if (m_transferTargetRows.contains(key)) {
        const QString kept = m_transferTargetId.value(key);
        setTransferTargets(key, m_transferTargetRows.value(key));
        auto *combo = m_transferTargets.value(key);
        if (combo != nullptr) {
            const int index = combo->findData(kept);
            if (index >= 0) {
                // 这一下是**还原**，不是用户换的目标（换目标要发 transferTargetChosen）。
                const QSignalBlocker blocker(combo);
                combo->setCurrentIndex(index);
            }
            m_transferTargetId.insert(key, transferTarget(key));
        }
    }
    if (m_transferPlanText.contains(key)) {
        setTransferPlan(key, m_transferPlanText.value(key));
    }
    if (m_transferItemRows.contains(key)) {
        setTransferItems(key, m_transferItemRows.value(key), m_transferItemDefaults.value(key));
    }
    if (key == QStringLiteral("upgrade")) {
        if (!m_upgradeContextText.isEmpty()) setUpgradeContext(m_upgradeContextText);
        if (!m_upgradeModRows.isEmpty() || !m_upgradeModSummary.isEmpty()) {
            setUpgradeModChecks(m_upgradeModRows, m_upgradeModSummary);
        }
    }
    updateTransferApplyState(key);
}

QStringList InstanceSettingsDialog::transferSelectedKeys(const QString &key) const {
    QStringList keys;
    auto *list = m_transferItems.value(key);
    if (list == nullptr) return keys;
    for (int i = 0; i < list->count(); ++i) {
        const QListWidgetItem *item = list->item(i);
        if (item != nullptr && item->checkState() == Qt::Checked) {
            keys << item->data(Qt::UserRole).toString();
        }
    }
    return keys;
}

void InstanceSettingsDialog::updateTransferApplyState(const QString &key) {
    auto *apply = findChild<QPushButton *>(transferApplyButtonName(key));
    if (apply == nullptr) return;
    // 两样都得有：选了目标、而且至少勾了一项。少了哪一样，按下去都只会弹一句错话。
    const QString selected = transferTarget(key);
    const bool needsDownload = selected.startsWith(QStringLiteral("@download:"));
    const bool hasTarget = !selected.isEmpty() && !needsDownload &&
        (key != QStringLiteral("upgrade") || !property("upgradeAssessmentReading").toBool());
    const bool hasSelection = !transferSelectedKeys(key).isEmpty();
    apply->setEnabled(hasTarget && hasSelection);
    if (key == QStringLiteral("upgrade")) {
        if (auto *prepare = findChild<QPushButton *>(QStringLiteral("instanceUpgradePrepareTarget"))) prepare->setVisible(needsDownload && !property("modernUpgradeFlow").toBool());
        if (auto *inPlace = findChild<QPushButton *>(QStringLiteral("instanceUpgradeInPlaceButton")))
            inPlace->setEnabled(hasTarget);
    }
}
void InstanceSettingsDialog::requestLifecycleThumb(const QString &path) {
    if (path.isEmpty()) return;
    const QFileInfo info(path);
    // `路径|大小|修改时间`：同一个路径换了另一张图时后两位会变。
    const QString key = path + QLatin1Char('|') + QString::number(info.size()) +
                        QLatin1Char('|') + QString::number(info.lastModified().toMSecsSinceEpoch());
    // 图标位是 57×32（16:9），按两倍像素解，高分屏上不糊。
    constexpr qreal kThumbDpr = 2.0;
    // 空图 = 读不出来：照样回一声，那一行从占位块退回文件图标。
    const auto apply = [this, path](const QImage &image) {
        QPixmap pixmap = QPixmap::fromImage(image);
        if (!pixmap.isNull()) pixmap.setDevicePixelRatio(kThumbDpr);
        if (auto *files = m_filesPages.value(QStringLiteral("screenshots"))) files->setIconForPath(path, pixmap);
    };
    if (const auto hit = m_lifecycleThumbCache.constFind(key); hit != m_lifecycleThumbCache.constEnd()) {
        // 列表正在重列（lister 里）：等这一趟摆完再上图。
        QTimer::singleShot(0, this, [apply, image = *hit] { apply(image); });
        return;
    }
    const quint64 generation = m_lifecycleThumbGeneration;
    auto *watcher = new QFutureWatcher<QImage>(this);
    connect(watcher, &QFutureWatcher<QImage>::finished, this,
            [this, watcher, key, apply = std::move(apply), generation] {
        const QImage image = watcher->result();
        watcher->deleteLater();
        if (!image.isNull()) {
            // 缓存按张数封顶：一页几十张缩略图很小，但换实例换文件夹会一直攒。
            if (m_lifecycleThumbCache.size() >= 512) m_lifecycleThumbCache.clear();
            m_lifecycleThumbCache.insert(key, image);
        }
        // 这一页已经重列过 / 换过页：图照样进缓存，只是不再往现在这份列表里塞。
        if (generation != m_lifecycleThumbGeneration) return;
        apply(image);
    });
    watcher->setFuture(QtConcurrent::run([path] {
        // 截图也是**盘上的文件**（实例 / 存档跟着分享走的时候能带进来）：头里写得荒唐
        // 就不解 —— 8K 截图是 33 MP，这里留到 64 MP。解不开就给空图，那一行留着占位图标。
        constexpr int kMaxSide = 16384;
        constexpr qint64 kMaxPixels = 64LL * 1024 * 1024;
        QImageReader reader(path);
        reader.setAutoTransform(true);
        const QSize pixels = reader.size();
        if (pixels.isValid() && pixels.width() > 0 && pixels.height() > 0) {
            if (pixels.width() > kMaxSide || pixels.height() > kMaxSide ||
                qint64(pixels.width()) * pixels.height() > kMaxPixels) {
                return QImage();
            }
            reader.setScaledSize(pixels.scaled(QSize(114, 64), Qt::KeepAspectRatio));
        }
        return reader.read();
    }));
}
