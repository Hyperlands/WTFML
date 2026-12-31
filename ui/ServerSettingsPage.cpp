/**
 * @file ServerSettingsPage.cpp
 * @brief 「服务端设置」那一整页的实现（形状与取舍见头文件）。
 */

#include "ServerSettingsPage.hpp"
#include "InstanceFilesPage.hpp"
#include "JavaRuntimeCombo.hpp"
#include "InputSizing.hpp"
#include "WheelSafeComboBox.hpp"

#include <QComboBox>
#include <QCheckBox>
#include <QFileDialog>
#include <QFormLayout>
#include <QFont>
#include <QFontDatabase>
#include <QFontMetrics>
#include <QFrame>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QStackedWidget>
#include <QTextCursor>
#include <QTreeWidget>
#include <QTreeWidgetItem>
#include <QVBoxLayout>

#include "DesignDefaults.hpp"
#include "MainWindowUI.hpp"
#include "MemorySlider.hpp"
#include "InstanceSettingsDialog.hpp"
#include "RowActivation.hpp"
// MOTD 那块预览：`§` 码那套解析在 `MotdText` 里（ui 层自己的东西，反过来 include src
// 才是犯规）。这里只做"段 → 富文本"的最后一步。
#include "MotdText.hpp"
#include "Theme.hpp"
#include "ToggleSwitch.hpp"
#include "VersionTreeDelegate.hpp"
#include "WorldSettingsPage.hpp"

namespace {

/// 表单那一行里，行首那个名字占多宽。比 `NewServerPage` 的 96 宽一档：这一页的名字里
/// 「允许飞行」「生成怪物」这种四字词不少，96 会把右边那行小字顶到半截上。
constexpr int kFieldLabelWidth = 132;
/// 表单那一行的**控件**占多宽（开关那档除外，它按 `ToggleSwitch::sizeHint()`）。
/// 钉死是为了让右边那列小字**对成一竖** —— 每行控件的宽度不一样的话，小字的起点会一行一个样。
constexpr int kFieldEditorWidth = 200;
/// 覆盖层下页眉顶部留白与两栏间距（与实例设置共用第 3 档参数）。
constexpr int kOuterTopMargin = 4;
constexpr int kColumnSpacing = 20;

/// 一行小字（说明 / 状态）。全仓"比正文浅一档"的取法只有这一种（从自己的调色板算，
/// 不写死颜色）—— 和 `NewServerPage.cpp` / `ServerConsolePage.cpp` 那两个是同一套做法。
QLabel *makeMutedLabel(QWidget *parent, const QString &objectName) {
    auto *label = new QLabel(parent);
    label->setObjectName(objectName);
    QPalette palette = label->palette();
    QColor muted = palette.color(QPalette::WindowText);
    muted.setAlpha(150);
    palette.setColor(QPalette::WindowText, muted);
    label->setPalette(palette);
    return label;
}

/// 表单行右边那行小字（**没有 objectName**：一页里有十几条，名字只会是噪音；要认得它们
/// 就走它左边那一格的 `serverSettingsFieldName()`）。
QLabel *makeHintLabel(QWidget *parent, const QString &text) {
    auto *label = new QLabel(text, parent);
    QPalette palette = label->palette();
    QColor muted = palette.color(QPalette::WindowText);
    muted.setAlpha(140);
    palette.setColor(QPalette::WindowText, muted);
    label->setPalette(palette);
    label->setWordWrap(true);
    label->setToolTip(text);
    return label;
}

/// 一行小字（正文那档，不是"浅一档"）。备份 / 体检两页顶上那句说明用它。
QLabel *makeNoteLabel(QWidget *parent, const QString &text) {
    auto *label = new QLabel(text, parent);
    label->setWordWrap(true);
    label->setTextInteractionFlags(Qt::TextSelectableByMouse);
    // 折行 QLabel 的 sizeHint 是"整句排成一行"的宽度 —— 纯说明不许参与横向度量（同一条规矩）。
    label->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    return label;
}

/**
 * @brief 把一串 MOTD（带 `§` 码）变成 QLabel 吃的那份富文本。
 *
 * `MotdText::parse()` 已经把"哪一段是什么颜色 / 什么字形"拆好了（见那个文件头：色号、
 * `§l/m/n/o`、`§r` 复位、`§x` 十六进制都认）。这一步只剩三件事：
 *
 * - **按行拼 `<br>`**（游戏那边 MOTD 就是两行，`parse(..., 2)` 第 3 行起就丢了）；
 * - **颜色照游戏那 16 个色号**（`pieceColor()`），不按我们的主题走 —— 这一块画的是
 * "别的玩家在服务器列表里看到的样子"，改成我们的主题色就不像了；
 * - **空格换成 `&nbsp;`**：HTML 会把行首空格和连续空格吃掉，而 MOTD 里那几种空格正是
 * 服务器拿来对齐的。
 */
QString motdPreviewHtml(const QString &raw) {
    const QVector<MotdPiece> pieces = MotdText::parse(raw, 2);
    if (pieces.isEmpty()) {
        return QStringLiteral("<span style=\"color:#9a9a9a;\">%1</span>")
            .arg(MainWindowUI::serverSettingsMotdEmptyText().toHtmlEscaped());
    }
    QString html;
    int line = 0;
    for (const MotdPiece &piece : pieces) {
        while (line < piece.line) {
            html += QStringLiteral("<br>");
            ++line;
        }
        QString text = piece.text.toHtmlEscaped();
        text.replace(QLatin1Char(' '), QStringLiteral("&nbsp;"));
        QStringList styles;
        styles << QStringLiteral("color:%1").arg(MotdText::pieceColor(piece).name());
        if (piece.bold) styles << QStringLiteral("font-weight:bold");
        if (piece.italic) styles << QStringLiteral("font-style:italic");
        QStringList decorations;
        if (piece.underline) decorations << QStringLiteral("underline");
        if (piece.strike) decorations << QStringLiteral("line-through");
        if (!decorations.isEmpty()) {
            styles << QStringLiteral("text-decoration:%1").arg(decorations.join(QLatin1Char(' ')));
        }
        html += QStringLiteral("<span style=\"%1\">%2</span>").arg(styles.join(QLatin1Char(';')),
                                                                    text);
    }
    return html;
}

/// 往右栏那一叠里加一页表单页（套一层 GutterScrollArea，供概览/启动/常用/迁移/升级滚动）。
QVBoxLayout *addSectionPage(QStackedWidget *stack, const QString &objectName) {
    auto *scroll = new Theme::GutterScrollArea(stack);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setWidgetResizable(true);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    auto *page = new QWidget(scroll);
    if (!objectName.isEmpty()) {
        page->setObjectName(objectName);
    }
    auto *layout = new QVBoxLayout(page);
    layout->setContentsMargins(0, 0, Theme::contentToScrollBarGap(), 0);
    layout->setSpacing(10);
    scroll->setWidget(page);
    stack->addWidget(scroll);
    return layout;
}

/// 往右栏那一叠里加一页视口型页面（不套外层 GutterScrollArea，供列表/树/编辑器/日志独占滚动条）。
QVBoxLayout *addViewportSectionPage(QStackedWidget *stack, const QString &objectName) {
    auto *page = new QWidget(stack);
    if (!objectName.isEmpty()) {
        page->setObjectName(objectName);
    }
    auto *layout = new QVBoxLayout(page);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(10);
    stack->addWidget(page);
    return layout;
}

}  // namespace

ServerSettingsPage::ServerSettingsPage(QWidget *parent) : QDialog(parent) {
    setProperty("wtfmlSelfScrollingPage", true);
    setObjectName(MainWindowUI::serverSettingsPageName());
    setWindowTitle(windowTitle());
    // 只影响"单独拿出来用"（验证工程那几处）：嵌进覆盖层时这一页拿的是内容区的整幅宽。
    resize(880, 620);

    auto *box = new QVBoxLayout(this);
    box->setContentsMargins(0, kOuterTopMargin, 0, 12);
    box->setSpacing(10);

    // ---------- 顶上：哪一个服务端 + 它现在什么状态 ----------
    {
        // 和实例设置同一套页眉：图标 + 名称 + 一行元信息，右侧状态与动作。
        auto *row = new QWidget(this);
        auto *layout = new QHBoxLayout(row);
        layout->setContentsMargins(0, 0, Theme::scrollBarGutterInset(), 0);
        layout->setSpacing(10);
        m_headerIcon = new QLabel(row);
        m_headerIcon->setObjectName(QStringLiteral("serverHeaderIcon"));
        m_headerIcon->setFixedSize(48, 48);
        m_headerIcon->setAlignment(Qt::AlignCenter);
        m_headerIcon->setScaledContents(true);
        layout->addWidget(m_headerIcon, 0, Qt::AlignVCenter);
        auto *titleColumn = new QVBoxLayout;
        titleColumn->setContentsMargins(0, 0, 0, 0);
        titleColumn->setSpacing(2);
        m_titleLabel = new QLabel(row);
        m_titleLabel->setObjectName(MainWindowUI::serverSettingsTitleName());
        QFont titleFont = m_titleLabel->font();
        titleFont.setBold(true);
        titleFont = Theme::textFont(titleFont, Theme::TextRole::Heading);
        m_titleLabel->setFont(titleFont);
        // 名字可能很长（用户起的）：不许它把状态那半截挤出去。
        m_titleLabel->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
        titleColumn->addWidget(m_titleLabel);
        m_headerMeta = makeMutedLabel(row, QStringLiteral("serverHeaderMeta"));
        m_headerMeta->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
        m_headerMeta->hide();
        titleColumn->addWidget(m_headerMeta);
        layout->addLayout(titleColumn, 1);
        m_statusLabel = makeMutedLabel(row, MainWindowUI::serverSettingsStatusName());
        layout->addWidget(m_statusLabel);
        auto addAction = [&](const QString &label, Theme::ButtonKind kind, auto signal) {
            auto *button = new QPushButton(label, row);
            Theme::markButton(button, kind);
            connect(button, &QPushButton::clicked, this, signal);
            layout->addWidget(button);
            return button;
        };
        addAction(tr("打开目录"), Theme::ButtonKind::Neutral, &ServerSettingsPage::openDirectoryRequested);
        m_consoleButton = addAction(tr("控制台"), Theme::ButtonKind::Neutral, &ServerSettingsPage::consoleRequested);
        m_startButton = addAction(tr("启动服务端"), Theme::ButtonKind::Primary, [this] {
            if (m_running) emit stopRequested();
            else emit startRequested();
        });
        m_startButton->setObjectName(QStringLiteral("serverSettingsStart"));
        box->addWidget(row);
    }

    // ---------- 两栏：左栏四页 + 右栏一个堆叠页 ----------
    auto *columns = new QHBoxLayout;
    columns->setSpacing(kColumnSpacing);

    m_sectionList = new QTreeWidget(this);
    m_sectionList->setObjectName(MainWindowUI::serverSettingsSectionListName());
    m_sectionList->setHeaderHidden(true);
    m_sectionList->setUniformRowHeights(false);
    m_sectionList->setIndentation(16);
    m_sectionList->setExpandsOnDoubleClick(false);
    m_sectionList->setFrameShape(QFrame::NoFrame);
    m_sectionList->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_sectionList->setFixedWidth(InstanceSettingsDialog::navigationTreeWidth());
    // 悬停底色那一套由代理画（`Theme::rowHoverFill()`），但它要的 `State_MouseOver` 是
    // **视图**填的 —— 少了下一句，代理里那一段一个字都不会生效（同实例设置那一列）。
    m_sectionList->setMouseTracking(true);
    // 与实例设置的树导航共用标准行样式，避免下载列表代理再绘制一枚右侧箭头。
    QFont navFont = m_sectionList->font();
    navFont = Theme::textFont(navFont, Theme::TextRole::Body);
    m_sectionList->setFont(navFont);
    const int navRowHeight = qMax(30, QFontMetrics(navFont).height() + 10);
    m_sectionList->setProperty("wtfmlMinRowHeight", navRowHeight);
    auto addEntry = [&](QTreeWidgetItem *parentItem, const QString &title, Section section, int kind = -1) {
        auto *item = parentItem ? new QTreeWidgetItem(parentItem, {title})
                                : new QTreeWidgetItem(m_sectionList, {title});
        item->setData(0, Qt::UserRole, static_cast<int>(section));
        item->setSizeHint(0, QSize(0, navRowHeight));
        QFont font = navFont;
        font.setBold(parentItem == nullptr);
        item->setFont(0, font);
        if (section == Section::Count) item->setFlags(Qt::ItemIsEnabled);
        else if (kind >= 0) {
            item->setData(0, Qt::UserRole + 1, kind);
            m_contentSections.insert(kind, item);
        } else m_sections.insert(static_cast<int>(section), item);
        return item;
    };
    addEntry(nullptr, tr("概览"), Section::Overview);
    addEntry(nullptr, tr("启动设置"), Section::Launch);
    addEntry(nullptr, tr("常用设置"), Section::Common);
    auto *worlds = addEntry(nullptr, tr("世界与玩家"), Section::Count);
    addEntry(worlds, tr("世界"), Section::Backups);
    addEntry(worlds, tr("玩家"), Section::Players);
    auto *content = addEntry(nullptr, tr("内容管理"), Section::Count);
    for (const int index : {1, 2, 0}) {
        addEntry(content, MainWindowUI::serverSettingsContentKindTitle(index), Section::Content, index);
    }
    auto *maintenance = addEntry(nullptr, tr("维护"), Section::Count);
    addEntry(maintenance, tr("诊断与补全"), Section::Check);
    addEntry(maintenance, tr("日志"), Section::Logs);
    addEntry(maintenance, tr("原始文本"), Section::RawText);
    addEntry(maintenance, tr("迁移"), Section::Migration);
    addEntry(maintenance, tr("升级"), Section::Upgrade);
    worlds->setExpanded(true);
    content->setExpanded(true);
    maintenance->setExpanded(false);
    const int navWidth = InstanceSettingsDialog::fittedNavigationTreeWidth(m_sectionList);
    m_sectionList->setFixedWidth(navWidth);
    {
        auto *column = new QWidget(this);
        auto *layout = new QVBoxLayout(column);
        layout->setContentsMargins(0, 0, 0, 0);
        layout->setSpacing(0);
        layout->addWidget(m_sectionList);
        column->setFixedWidth(navWidth);
        columns->addWidget(column);
    }

    m_stack = new QStackedWidget(this);
    m_stack->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Ignored);
    m_stack->setObjectName(MainWindowUI::serverSettingsStackName());
    columns->addWidget(m_stack, 1);
    // 换页动效不用接：`QStackedWidget` 换页默认就有 `pageAppear()`（`ui/DesignDefaults.hpp`）。
    box->addLayout(columns, 1);

    // ---------- ① 常用设置（表单）----------
    {
        m_formLayout = addSectionPage(m_stack, MainWindowUI::serverSettingsFormName());
        m_formBody = m_formLayout->parentWidget();
        // 弹簧**摆在收尾**：新加的行一律插在它前面（`addFieldRow()` 那一下）。摆中间的话，
        // 重摆表单时得先把它认出来、再想好插哪儿（同实例设置那条规矩）。
        m_formLayout->addStretch(1);
    }

    // ---------- ② 原始文本 ----------
    {
        auto *layout = addViewportSectionPage(m_stack, QString());
        m_rawNote = makeNoteLabel(nullptr, MainWindowUI::serverSettingsRawNoteText());
        m_rawNote->setObjectName(MainWindowUI::serverSettingsRawNoteName());
        Theme::addScrollGutterAligned(layout, m_rawNote);

        m_rawEdit = new QPlainTextEdit();
        m_rawEdit->setObjectName(MainWindowUI::serverSettingsRawEditName());
        // 等宽字体：这一份文件是对着列的（`key=value` + 一大段 `#` 注释），比例字体一读就歪。
        // 问 `QFontDatabase` 要系统那一个，不写死字体名 —— 写死的话换台机器就退回去了。
        m_rawEdit->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
        // 不折行：折了之后一行配置占两行、"这是第几行"就对不上了（横向滚就是了）。
        m_rawEdit->setLineWrapMode(QPlainTextEdit::NoWrap);
        m_rawEdit->setTabStopDistance(
            4.0 * QFontMetricsF(m_rawEdit->font()).horizontalAdvance(QLatin1Char(' ')));
        connect(m_rawEdit, &QPlainTextEdit::textChanged, this, [this] {
            // 程序摆进来的那一份不算"用户动过"（`setRawText()` 那一段）。
            if (m_settingRaw) {
                return;
            }
            m_rawEdited = true;
            refreshSaveBar();
            emit edited();
        });
        Theme::applyViewportScrollGutter(m_rawEdit);
        layout->addWidget(m_rawEdit, 1);
    }

    // ---------- ③ 内容（模组 / 数据包）----------
    //
    // 两类内容通过左栏子项选择，中间显示文件列表（名字 / 大小 / 状态），底下
    // 四颗按钮（加 / 启用禁用 / 打开文件夹 / 刷新）。**这一页不碰盘**：列目录、改名、拷
    // 文件全在 `MainWindow`（`ui/` 不许 include `src/`，判据在 `ServerContent` 那一层）。
    {
        auto *layout = addViewportSectionPage(m_stack, QString());
        m_contentNote = makeNoteLabel(nullptr, QString());
        m_contentNote->setObjectName(MainWindowUI::serverSettingsContentNoteName());
        Theme::addScrollGutterAligned(layout, m_contentNote);

        m_contentTree = new QTreeWidget();
        m_contentTree->setObjectName(MainWindowUI::serverSettingsContentTreeName());
        m_contentTree->setColumnCount(MainWindowUI::serverSettingsContentColumns().size());
        m_contentTree->setHeaderLabels(MainWindowUI::serverSettingsContentColumns());
        m_contentTree->setRootIsDecorated(false);
        m_contentTree->setUniformRowHeights(true);
        m_contentTree->setAllColumnsShowFocus(true);
        m_contentTree->setSelectionMode(QAbstractItemView::SingleSelection);
        m_contentTree->setEditTriggers(QAbstractItemView::NoEditTriggers);
        // 和客户端文件列表同一套选中行：整行一块内缩圆角淡底（不是按列断开的矩形）。
        m_contentTree->setItemDelegate(new DesignDefaults::RowDelegate(m_contentTree));
        m_contentTree->setProperty(DesignDefaults::fileRowBlockProperty(), true);
        m_contentTree->setMouseTracking(true);
        m_contentTree->header()->setSectionResizeMode(0, QHeaderView::Stretch);
        m_contentTree->header()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
        m_contentTree->header()->setSectionResizeMode(2, QHeaderView::ResizeToContents);
        connect(m_contentTree, &QTreeWidget::currentItemChanged, this,
                [this](QTreeWidgetItem *, QTreeWidgetItem *) { refreshContentActions(); });
        Theme::applyViewportScrollGutter(m_contentTree);
        layout->addWidget(m_contentTree, 1);

        // 模组那一类换成**和客户端文件管理同一套框架**的页（FilesOnly：一个 jar 就是一条）。
        // 数据包仍然是上面那张表（它们按世界目录分，和这一套的行语义不同）。这一页不碰盘：
        // 列目录 / 改名 / 删除都由 MainWindow 那一层做，页面只发路径。
        m_contentFiles = new InstanceFilesPage();
        m_contentFiles->setObjectName(QStringLiteral("serverContentFiles"));
        m_contentFiles->setMode(InstanceFilesPage::Mode::FilesOnly);
        m_contentFiles->setBatchMode(false);
        m_contentFiles->setCanToggle(true);
        m_contentFiles->setCanDelete(true);
        m_contentFiles->setCanEdit(false);
        m_contentFiles->setDetailAction(false);
        m_contentFiles->setModMenu(false);
        m_contentFiles->setCanFilterUpdates(false);
        m_contentFiles->setRowIconsVisible(true);
        m_contentFiles->setEmptyText(tr("这个文件夹里还没有文件。"));
        m_contentFiles->hide();
        layout->addWidget(m_contentFiles, 1);
        connect(m_contentFiles, &InstanceFilesPage::toggleRequested, this,
                &ServerSettingsPage::contentFileToggleRequested);
        connect(m_contentFiles, &InstanceFilesPage::deleteRequested, this,
                &ServerSettingsPage::contentFileDeleteRequested);
        connect(m_contentFiles, &InstanceFilesPage::openFolderRequested, this,
                [this](const QString &) { emit contentOpenFolderRequested(); });
        connect(m_contentFiles, &InstanceFilesPage::activateRequested, this,
                [this](const QString &path, bool) { emit contentFileActivateRequested(path); });

        {
            auto *row = new QWidget();
            auto *rowLayout = new QHBoxLayout(row);
            rowLayout->setContentsMargins(0, 0, 0, 0);
            rowLayout->setSpacing(8);
            m_contentAddButton = new QPushButton(MainWindowUI::serverSettingsContentAddText(), row);
            m_contentAddButton->setObjectName(MainWindowUI::serverSettingsContentAddButtonName());
            Theme::markButton(m_contentAddButton, Theme::ButtonKind::Accent);
            connect(m_contentAddButton, &QPushButton::clicked, this,
                    &ServerSettingsPage::contentAddRequested);
            rowLayout->addWidget(m_contentAddButton);
            rowLayout->addStretch(1);
            m_contentToggleButton =
                new QPushButton(MainWindowUI::serverSettingsContentDisableText(), row);
            m_contentToggleButton->setObjectName(
                MainWindowUI::serverSettingsContentToggleButtonName());
            // 改名而已，不做危险动作那一档（文件一个字节都不动，随时能改回来）。
            Theme::markButton(m_contentToggleButton, Theme::ButtonKind::Neutral);
            connect(m_contentToggleButton, &QPushButton::clicked, this, [this] {
                const QString name = selectedContentName();
                if (name.isEmpty()) {
                    return;
                }
                // 禁用着的按下去就是"启用"，反之是"禁用"。
                emit contentToggleRequested(name, selectedContentDisabled());
            });
            rowLayout->addWidget(m_contentToggleButton);
            m_contentOpenFolderButton =
                new QPushButton(MainWindowUI::serverSettingsContentOpenFolderText(), row);
            m_contentOpenFolderButton->setObjectName(
                MainWindowUI::serverSettingsContentOpenFolderButtonName());
            // 看一眼而已 ⇒ 一般性那一档；服务端在跑的时候照样能按。
            Theme::markButton(m_contentOpenFolderButton, Theme::ButtonKind::Ghost);
            connect(m_contentOpenFolderButton, &QPushButton::clicked, this,
                    &ServerSettingsPage::contentOpenFolderRequested);
            rowLayout->addWidget(m_contentOpenFolderButton);
            m_contentRefreshButton =
                new QPushButton(MainWindowUI::serverSettingsContentRefreshText(), row);
            m_contentRefreshButton->setObjectName(
                MainWindowUI::serverSettingsContentRefreshButtonName());
            Theme::markButton(m_contentRefreshButton, Theme::ButtonKind::Ghost);
            connect(m_contentRefreshButton, &QPushButton::clicked, this,
                    &ServerSettingsPage::contentRefreshRequested);
            rowLayout->addWidget(m_contentRefreshButton);
            Theme::addScrollGutterAligned(layout, row);
        }
    }

    // ---------- ④ 世界备份 ----------
    {
        auto *layout = addViewportSectionPage(m_stack, QString());
        auto *tools = new QHBoxLayout;
        tools->addStretch();
        m_worldSelector = new QComboBox;
        m_worldSelector->setObjectName(QStringLiteral("serverSettingsWorldSelector"));
        m_worldSelector->setAccessibleName(tr("世界"));
        tools->addWidget(m_worldSelector);
        m_activateWorld = new QPushButton(tr("设为启动世界"));
        m_activateWorld->setObjectName(QStringLiteral("serverSettingsActivateWorld"));
        Theme::markButton(m_activateWorld, Theme::ButtonKind::Accent);
        tools->addWidget(m_activateWorld);
        m_addWorld = new QPushButton(tr("添加世界"));
        m_addWorld->setObjectName(QStringLiteral("serverSettingsAddWorld"));
        Theme::markButton(m_addWorld, Theme::ButtonKind::Accent);
        tools->addWidget(m_addWorld);
        connect(m_addWorld, &QPushButton::clicked, this, &ServerSettingsPage::addWorldRequested);
        connect(m_worldSelector, &QComboBox::currentIndexChanged, this, [this] {
            refreshSectionActions();
            emit worldChanged();
        });
        connect(m_activateWorld, &QPushButton::clicked, this, &ServerSettingsPage::activateWorldRequested);
        Theme::addScrollGutterAligned(layout, tools);
        auto *segments = new QWidget;
        auto *segmentLayout = new QHBoxLayout(segments);
        segmentLayout->setContentsMargins(3, 3, 3, 3);
        segmentLayout->setSpacing(2);
        auto *editTab = new QPushButton(tr("编辑存档"), segments);
        auto *backupTab = new QPushButton(tr("备份"), segments);
        editTab->setObjectName(QStringLiteral("serverWorldEditTab"));
        backupTab->setObjectName(QStringLiteral("serverWorldBackupTab"));
        segmentLayout->addWidget(editTab);
        segmentLayout->addWidget(backupTab);
        Theme::markSegmented(segments, {editTab, backupTab});
        editTab->setChecked(true);
        layout->addWidget(segments, 0, Qt::AlignLeft);
        auto *tabs = new QStackedWidget;
        tabs->setObjectName(QStringLiteral("serverWorldPanels"));
        m_worldEditor = new WorldSettingsPage;
        m_worldEditor->renameButton()->hide();
        m_worldEditor->deleteButton()->hide();
        tabs->addWidget(m_worldEditor);
        auto *backupPage = new QWidget;
        auto *backupLayout = new QVBoxLayout(backupPage);
        backupLayout->setContentsMargins(0, 8, 0, 0);
        tabs->addWidget(backupPage);
        connect(editTab, &QPushButton::clicked, tabs, [tabs] { tabs->setCurrentIndex(0); });
        connect(backupTab, &QPushButton::clicked, tabs, [tabs] { tabs->setCurrentIndex(1); });
        connect(tabs, &QStackedWidget::currentChanged, segments, [editTab, backupTab](int index) {
            (index == 0 ? editTab : backupTab)->setChecked(true);
        });
        layout->addWidget(tabs, 1);
        connect(m_worldEditor, &WorldSettingsPage::fullBackupRequested, this, &ServerSettingsPage::backupNowRequested);
        connect(m_worldEditor, &WorldSettingsPage::openBackupFolderRequested, this,
                &ServerSettingsPage::openBackupFolderRequested);
        connect(m_worldEditor, &WorldSettingsPage::restoreBackupRequested, tabs, [tabs] { tabs->setCurrentIndex(1); });
        m_backupNote = makeNoteLabel(nullptr, QString());
        m_backupNote->setObjectName(MainWindowUI::serverSettingsBackupNoteName());
        Theme::addScrollGutterAligned(backupLayout, m_backupNote);

        m_backupList = new QTreeWidget();
        m_backupList->setObjectName(MainWindowUI::serverSettingsBackupListName());
        m_backupList->setColumnCount(MainWindowUI::serverSettingsBackupColumns().size());
        m_backupList->setHeaderLabels(MainWindowUI::serverSettingsBackupColumns());
        m_backupList->setRootIsDecorated(false);
        m_backupList->setUniformRowHeights(true);
        m_backupList->setAllColumnsShowFocus(true);
        m_backupList->setSelectionMode(QAbstractItemView::SingleSelection);
        m_backupList->setEditTriggers(QAbstractItemView::NoEditTriggers);
        m_backupList->header()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
        m_backupList->header()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
        m_backupList->header()->setSectionResizeMode(2, QHeaderView::Stretch);
        connect(m_backupList, &QTreeWidget::currentItemChanged, this,
                [this](QTreeWidgetItem *, QTreeWidgetItem *) { refreshBackupActions(); });
        connect(m_backupList, &QTreeWidget::itemDoubleClicked, this,
                [this](QTreeWidgetItem *item, int) {
                    if (m_editable && !m_splitWorldBackup && item != nullptr) {
                        emit restoreBackupRequested(item->data(0, Qt::UserRole).toString());
                    }
                });
        Theme::applyViewportScrollGutter(m_backupList);
        backupLayout->addWidget(m_backupList, 1);

        auto *row = new QWidget();
        auto *rowLayout = new QHBoxLayout(row);
        rowLayout->setContentsMargins(0, 0, 0, 0);
        rowLayout->setSpacing(8);
        m_backupNowButton = new QPushButton(MainWindowUI::serverSettingsBackupNowText(), row);
        m_backupNowButton->setObjectName(MainWindowUI::serverSettingsBackupNowButtonName());
        // 做一份备份 = 这一页的确认性动作，走主题色那一档。
        Theme::markButton(m_backupNowButton, Theme::ButtonKind::Accent);
        connect(m_backupNowButton, &QPushButton::clicked, this,
                &ServerSettingsPage::backupNowRequested);
        rowLayout->addWidget(m_backupNowButton);
        m_openBackupFolderButton =
            new QPushButton(MainWindowUI::serverSettingsOpenBackupFolderText(), row);
        m_openBackupFolderButton->setObjectName(
            MainWindowUI::serverSettingsOpenBackupFolderButtonName());
        // 看一眼而已 ⇒ 一般性那一档；服务端在跑的时候它照样能按（开个文件夹不碰盘上那些
        // 正被写着的文件）。
        Theme::markButton(m_openBackupFolderButton, Theme::ButtonKind::Ghost);
        connect(m_openBackupFolderButton, &QPushButton::clicked, this,
                &ServerSettingsPage::openBackupFolderRequested);
        rowLayout->addWidget(m_openBackupFolderButton);
        rowLayout->addStretch(1);
        m_deleteBackupButton = new QPushButton(MainWindowUI::serverSettingsDeleteBackupText(), row);
        m_deleteBackupButton->setObjectName(MainWindowUI::serverSettingsDeleteBackupButtonName());
        // 删了就拿不回来 ⇒ 危险那一档的红。
        Theme::markButton(m_deleteBackupButton, Theme::ButtonKind::Danger);
        connect(m_deleteBackupButton, &QPushButton::clicked, this, [this] {
            const QString path = selectedBackup();
            if (!path.isEmpty()) {
                emit deleteBackupRequested(path);
            }
        });
        rowLayout->addWidget(m_deleteBackupButton);
        m_restoreButton = new QPushButton(MainWindowUI::serverSettingsRestoreText(), row);
        m_restoreButton->setObjectName(MainWindowUI::serverSettingsRestoreButtonName());
        // 把世界换回旧那一份 —— 现在这一份会被先存成一张安全快照（`BackupFiles::restoreBackup`
        // 那五步），所以它不是"删了拿不回来"那一档。
        Theme::markButton(m_restoreButton, Theme::ButtonKind::Accent);
        connect(m_restoreButton, &QPushButton::clicked, this, [this] {
            const QString path = selectedBackup();
            if (!path.isEmpty()) {
                emit restoreBackupRequested(path);
            }
        });
        rowLayout->addWidget(m_restoreButton);
        Theme::addScrollGutterAligned(backupLayout, row);
    }

    // ---------- ⑤ 玩家名单 ----------
    //
    // 四份文件（`whitelist.json` / `ops.json` / 两份封禁）在盘上的形状都是 JSON 数组，
    // 左栏子项选择名单，右侧显示记录与操作。**这一页不认
    // JSON**（`ui/` 不许 include `src/`）—— 解析、UUID、写盘全在 `MainWindow` 那一边，
    // 这里只把 `PlayerRow` 摆出来、把"用户点了加/移除"报出去。
    {
        auto *layout = addViewportSectionPage(m_stack, QString());
        auto *tools = new QHBoxLayout;
        tools->addStretch();
        m_playerSelector = new QComboBox;
        m_playerSelector->setObjectName(QStringLiteral("serverSettingsPlayerSelector"));
        m_playerSelector->setAccessibleName(tr("玩家名单"));
        for (int index = 0; index < MainWindowUI::serverSettingsPlayerListCount(); ++index) {
            m_playerSelector->addItem(MainWindowUI::serverSettingsPlayerListTitle(index));
        }
        tools->addWidget(m_playerSelector);
        Theme::addScrollGutterAligned(layout, tools);
        connect(m_playerSelector, &QComboBox::currentIndexChanged, this, [this](int index) {
            setPlayerList(index);
            emit playerListChanged(index);
        });
        m_playerNote = makeNoteLabel(nullptr, QString());
        m_playerNote->setObjectName(MainWindowUI::serverSettingsPlayerNoteName());
        Theme::addScrollGutterAligned(layout, m_playerNote);

        m_playerTree = new QTreeWidget();
        m_playerTree->setObjectName(MainWindowUI::serverSettingsPlayerTreeName());
        m_playerTree->setColumnCount(MainWindowUI::serverSettingsPlayerColumns().size());
        m_playerTree->setHeaderLabels(MainWindowUI::serverSettingsPlayerColumns());
        m_playerTree->setRootIsDecorated(false);
        m_playerTree->setUniformRowHeights(true);
        m_playerTree->setAllColumnsShowFocus(true);
        m_playerTree->setSelectionMode(QAbstractItemView::SingleSelection);
        m_playerTree->setEditTriggers(QAbstractItemView::NoEditTriggers);
        m_playerTree->header()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
        // 身份那一列要装下整条 UUID：不给它拉伸份额，免得英文界面里被截成「…」。
        m_playerTree->header()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
        m_playerTree->header()->setSectionResizeMode(2, QHeaderView::Stretch);
        connect(m_playerTree, &QTreeWidget::currentItemChanged, this,
                [this](QTreeWidgetItem *, QTreeWidgetItem *) { refreshPlayerActions(); });
        Theme::applyViewportScrollGutter(m_playerTree);
        layout->addWidget(m_playerTree, 1);

        {
            auto *row = new QWidget();
            auto *rowLayout = new QHBoxLayout(row);
            rowLayout->setContentsMargins(0, 0, 0, 0);
            rowLayout->setSpacing(8);
            m_playerAddButton = new QPushButton(
                MainWindowUI::serverSettingsPlayerAddText(m_playerListIndex), row);
            m_playerAddButton->setObjectName(MainWindowUI::serverSettingsPlayerAddButtonName());
            Theme::markButton(m_playerAddButton, Theme::ButtonKind::Accent);
            connect(m_playerAddButton, &QPushButton::clicked, this,
                    &ServerSettingsPage::playerAddRequested);
            rowLayout->addWidget(m_playerAddButton);
            rowLayout->addStretch(1);
            m_playerRemoveButton =
                new QPushButton(MainWindowUI::serverSettingsPlayerRemoveText(), row);
            m_playerRemoveButton->setObjectName(
                MainWindowUI::serverSettingsPlayerRemoveButtonName());
            // 从名单上拿掉一个人 = 他会进不来 / 不再是管理员 —— 危险那一档。
            Theme::markButton(m_playerRemoveButton, Theme::ButtonKind::Danger);
            connect(m_playerRemoveButton, &QPushButton::clicked, this, [this] {
                const QString identity = selectedPlayerIdentity();
                if (!identity.isEmpty()) emit playerRemoveRequested(identity);
            });
            rowLayout->addWidget(m_playerRemoveButton);
            // 「踢出…」：**只在服务端跑着的时候才有意义**（把一条 kick 命令送进它 stdin，
            // 结果回显在控制台里）。所以它和上面两颗正好相反：不是跟着
            // "能不能改文件"走，而是跟着"进程在不在"走（见 `setPlayerKickAvailable()`）。
            m_playerKickButton = new QPushButton(MainWindowUI::serverSettingsPlayerKickText(), row);
            m_playerKickButton->setObjectName(
                MainWindowUI::serverSettingsPlayerKickButtonName());
            Theme::markButton(m_playerKickButton, Theme::ButtonKind::Neutral);
            connect(m_playerKickButton, &QPushButton::clicked, this, [this] {
                const QString name = selectedPlayerName();
                if (!name.isEmpty()) emit playerKickRequested(name);
            });
            rowLayout->addWidget(m_playerKickButton);
            Theme::addScrollGutterAligned(layout, row);
        }
    }

    // ---------- ⑥ 体检 ----------
    {
        auto *layout = addViewportSectionPage(m_stack, QString());
        m_checkSummary = makeNoteLabel(nullptr, QString());
        m_checkSummary->setObjectName(MainWindowUI::serverSettingsCheckSummaryName());
        {
            QFont font = m_checkSummary->font();
            font.setBold(true);
            m_checkSummary->setFont(font);
        }
        Theme::addScrollGutterAligned(layout, m_checkSummary);

        m_checkList = new QTreeWidget();
        m_checkList->setObjectName(MainWindowUI::serverSettingsCheckListName());
        m_checkList->setColumnCount(MainWindowUI::serverSettingsCheckColumns().size());
        m_checkList->setHeaderLabels(MainWindowUI::serverSettingsCheckColumns());
        m_checkList->setRootIsDecorated(false);
        m_checkList->setAllColumnsShowFocus(true);
        m_checkList->setSelectionMode(QAbstractItemView::NoSelection);
        m_checkList->setEditTriggers(QAbstractItemView::NoEditTriggers);
        m_checkList->header()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
        m_checkList->header()->setSectionResizeMode(1, QHeaderView::Stretch);
        Theme::applyViewportScrollGutter(m_checkList);
        layout->addWidget(m_checkList, 1);

        auto *row = new QWidget();
        auto *rowLayout = new QHBoxLayout(row);
        rowLayout->setContentsMargins(0, 0, 0, 0);
        rowLayout->setSpacing(8);
        // 出路按钮活在这一格里面（`refreshCheckActions()` 按记号重摆）。
        m_checkActions = new QWidget(row);
        m_checkActions->setObjectName(MainWindowUI::serverSettingsCheckActionsName());
        auto *actionsLayout = new QHBoxLayout(m_checkActions);
        actionsLayout->setContentsMargins(0, 0, 0, 0);
        actionsLayout->setSpacing(8);
        rowLayout->addWidget(m_checkActions, 1);
        m_recheckButton = new QPushButton(MainWindowUI::serverSettingsRecheckText(), row);
        m_recheckButton->setObjectName(MainWindowUI::serverSettingsRecheckButtonName());
        // 重查一遍 = 一般性那一档；在跑的时候也留着（它只读、不改任何东西）。
        Theme::markButton(m_recheckButton, Theme::ButtonKind::Ghost);
        connect(m_recheckButton, &QPushButton::clicked, this, &ServerSettingsPage::recheckRequested);
        rowLayout->addWidget(m_recheckButton, 0);
        Theme::addScrollGutterAligned(layout, row);
    }

    {
        auto *layout = addSectionPage(m_stack, QStringLiteral("serverSettingsOverview"));
        // 和实例设置的概览头两排同构：左标题、右控件。
        auto *nameRow = new QHBoxLayout;
        nameRow->addWidget(new QLabel(tr("名称")));
        nameRow->addStretch(1);
        m_overviewNameEdit = new QLineEdit;
        m_overviewNameEdit->setObjectName(QStringLiteral("serverOverviewName"));
        m_overviewNameEdit->setFixedWidth(260);
        nameRow->addWidget(m_overviewNameEdit);
        layout->addLayout(nameRow);
        auto *iconRow = new QHBoxLayout;
        iconRow->addWidget(new QLabel(tr("图标")));
        iconRow->addStretch(1);
        m_overviewIcon = new QLabel;
        m_overviewIcon->setObjectName(QStringLiteral("serverOverviewIcon"));
        m_overviewIcon->setFixedSize(40, 40);
        m_overviewIcon->setAlignment(Qt::AlignCenter);
        m_overviewIcon->setScaledContents(true);
        iconRow->addWidget(m_overviewIcon, 0, Qt::AlignVCenter);
        m_overviewIconButton = new QPushButton(tr("更改图标"));
        m_overviewIconButton->setObjectName(QStringLiteral("serverOverviewChangeIcon"));
        Theme::markButton(m_overviewIconButton, Theme::ButtonKind::Neutral);
        connect(m_overviewIconButton, &QPushButton::clicked, this,
                &ServerSettingsPage::serverIconChangeRequested);
        iconRow->addWidget(m_overviewIconButton, 0, Qt::AlignVCenter);
        layout->addLayout(iconRow);
        connect(m_overviewNameEdit, &QLineEdit::editingFinished, this, [this] {
            if (m_overviewNameEdit != nullptr && !m_overviewNameEdit->text().trimmed().isEmpty())
                emit serverNameChanged(m_overviewNameEdit->text().trimmed());
        });
        m_overviewFacts = new QFormLayout;
        m_overviewFacts->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
        m_overviewFacts->setVerticalSpacing(12);
        m_overviewFacts->setHorizontalSpacing(24);
        layout->addLayout(m_overviewFacts);
        layout->addStretch();
    }
    {
        auto *layout = addSectionPage(m_stack, QStringLiteral("serverSettingsLaunch"));
        auto *java = new QHBoxLayout;
        m_launchJavaCombo = new WheelSafeComboBox(this);
        m_launchJavaCombo->setObjectName(QStringLiteral("serverSettingsJavaCombo"));
        m_launchJavaCombo->setAccessibleName(tr("选择本机 Java"));
        m_launchJava = new QLineEdit(this);
        m_launchJava->setObjectName(QStringLiteral("serverSettingsJava"));
        m_launchJava->setAccessibleName(tr("Java 路径"));
        InputSizing::longValue(m_launchJava, "java.exe 路径：深度不定");  // i18n-ignore
        setJavaRuntimeChoices({});
        setGlobalJava({}, false);
        m_launchBrowse = new QPushButton(tr("浏览…"));
        Theme::markButton(m_launchBrowse, Theme::ButtonKind::Accent);
        java->addWidget(new QLabel(tr("Java 路径")));
        java->addWidget(m_launchJavaCombo);
        java->addWidget(m_launchJava, 1);
        java->addWidget(m_launchBrowse);
        connect(m_launchJavaCombo, &QComboBox::currentIndexChanged, this, [this] {
            JavaRuntimeCombo::applyChoice(m_launchJavaCombo, m_launchJava, m_globalJavaHint);
            refreshSectionActions();
        });
        connect(m_launchJava, &QLineEdit::textEdited, this, [this](const QString &text) {
            JavaRuntimeCombo::select(m_launchJavaCombo, text.trimmed(), false);
            m_launchJava->setPlaceholderText(m_globalJavaHint);
        });
        connect(m_launchBrowse, &QPushButton::clicked, this, [this] {
            const QString path = QFileDialog::getOpenFileName(this, tr("选择 Java 可执行文件"), m_launchJava->text());
            if (path.isEmpty()) return;
            JavaRuntimeCombo::select(m_launchJavaCombo, path, false);
            m_launchJava->setText(path);
            m_launchJava->setCursorPosition(0);
        });
        layout->addLayout(java);
        auto *memory = new QHBoxLayout;
        m_launchMemoryCapMb = MainWindowUI::memoryLimitMaxMb();
        m_launchMemorySlider = new MemorySlider(this);
        m_launchMemorySlider->setObjectName(QStringLiteral("serverSettingsMemorySlider"));
        m_launchMemorySlider->setAccessibleName(tr("最大内存"));
        m_launchMemorySlider->setRangeMb(0, m_launchMemoryCapMb);
        WheelGuard::install(m_launchMemorySlider);
        m_launchMemory = new QSpinBox;
        m_launchMemory->setObjectName(QStringLiteral("serverSettingsMemory"));
        m_launchMemory->setRange(0, 1048576);
        m_launchMemory->setSuffix(QStringLiteral(" MB"));
        m_launchMemory->setSpecialValueText(tr("跟随全局设置"));
        m_launchMemory->setSingleStep(MainWindowUI::memoryStepMb());
        WheelGuard::install(m_launchMemory);
        memory->addWidget(new QLabel(tr("最大内存")));
        memory->addWidget(m_launchMemorySlider, 1);
        memory->addWidget(m_launchMemory);
        layout->addLayout(memory);
        m_launchJvm = new QLineEdit;
        m_launchJvm->setObjectName(QStringLiteral("serverSettingsJvm"));
        m_launchJvm->setAccessibleName(tr("JVM 参数"));
        m_launchJvm->setPlaceholderText(QStringLiteral("-XX:+UseG1GC -Dfile.encoding=UTF-8"));
        layout->addWidget(new QLabel(tr("JVM 参数")));
        layout->addWidget(m_launchJvm);
        m_launchNativeConsole = new QCheckBox(tr("使用原生命令行窗口"));
        m_launchNativeConsole->setObjectName(QStringLiteral("serverSettingsNativeConsole"));
        m_launchNativeConsole->setToolTip(tr("启动后在 Windows 命令行窗口查看输出、输入命令和停止服务端。"));
        Theme::markSwitch(m_launchNativeConsole);
        auto *console = new QHBoxLayout;
        console->addWidget(new QLabel(m_launchNativeConsole->text()));
        console->addStretch(1);
        console->addWidget(m_launchNativeConsole);
        layout->addLayout(console);
        connect(m_launchNativeConsole, &QCheckBox::toggled, this, &ServerSettingsPage::refreshSectionActions);
        m_launchSave = new QPushButton(tr("保存启动设置"));
        m_launchSave->setObjectName(QStringLiteral("serverSettingsSaveLaunch"));
        Theme::markButton(m_launchSave, Theme::ButtonKind::Accent);
        layout->addWidget(m_launchSave, 0, Qt::AlignRight);
        layout->addStretch();
        connect(m_launchSave, &QPushButton::clicked, this, &ServerSettingsPage::launchSaveRequested);
        for (auto *edit : {m_launchJava, m_launchJvm}) {
            connect(edit, &QLineEdit::textChanged, this, &ServerSettingsPage::refreshSectionActions);
        }
        connect(m_launchMemory, &QSpinBox::valueChanged, this, [this] {
            setLaunchMemoryCapMb(m_launchMemoryCapMb);
            refreshSectionActions();
        });
        connect(m_launchMemorySlider, &QSlider::valueChanged, this, [this] {
            const QSignalBlocker block(m_launchMemory);
            m_launchMemory->setValue(m_launchMemorySlider->valueMb());
            refreshSectionActions();
        });
    }
    {
        auto *layout = addViewportSectionPage(m_stack, QStringLiteral("serverSettingsLogs"));
        auto *refresh = new QPushButton(tr("刷新日志"));
        Theme::markButton(refresh, Theme::ButtonKind::Accent);
        Theme::addScrollGutterAligned(layout, refresh, Qt::AlignRight);
        connect(refresh, &QPushButton::clicked, this, &ServerSettingsPage::refreshLogRequested);
        m_log = new QPlainTextEdit;
        m_log->setReadOnly(true);
        m_log->setLineWrapMode(QPlainTextEdit::NoWrap);
        Theme::applyViewportScrollGutter(m_log);
        layout->addWidget(m_log, 1);
    }
    {
        auto *layout = addSectionPage(m_stack, QStringLiteral("serverSettingsMigration"));
        layout->addWidget(makeNoteLabel(nullptr, tr("将服务端目录打包，包括世界、名单和配置。请先停止服务端。")));
        m_migration = new QPushButton(tr("导出迁移包…"));
        m_migrationImport = new QPushButton(tr("导入迁移包…"));
        Theme::markButton(m_migration, Theme::ButtonKind::Accent);
        Theme::markButton(m_migrationImport, Theme::ButtonKind::Accent);
        auto *actions = new QHBoxLayout;
        actions->addWidget(m_migration);
        actions->addWidget(m_migrationImport);
        actions->addStretch();
        layout->addLayout(actions);
        connect(m_migration, &QPushButton::clicked, this, &ServerSettingsPage::migrationRequested);
        connect(m_migrationImport, &QPushButton::clicked, this, &ServerSettingsPage::migrationImportRequested);
        layout->addStretch();
    }
    {
        auto *layout = addSectionPage(m_stack, QStringLiteral("serverSettingsUpgrade"));
        layout->addWidget(makeNoteLabel(nullptr, tr("安装新版本到独立的服务端副本。原服务端及存档会保留。模组服务端可逐项选择保留、禁用或替换模组。")));
        auto addInput = [&](const QString &title, const QString &name, QWidget *option = nullptr) {
            auto *row = new QWidget;
            auto *rowLayout = new QVBoxLayout(row);
            rowLayout->setContentsMargins(0, 0, 0, 0);
            auto *combo = new QComboBox(row);
            combo->setObjectName(name);
            combo->setAccessibleName(title);
            combo->setInsertPolicy(QComboBox::NoInsert);
            combo->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
            rowLayout->addWidget(new QLabel(title));
            if (option) {
                auto *inputRow = new QHBoxLayout;
                inputRow->addWidget(combo, 1);
                inputRow->addWidget(option);
                rowLayout->addLayout(inputRow);
            } else {
                rowLayout->addWidget(combo);
            }
            layout->addWidget(row);
            return combo;
        };
        m_upgradeShowSnapshots = new QCheckBox(tr("显示快照版"));
        m_upgradeShowSnapshots->setObjectName(QStringLiteral("serverUpgradeShowSnapshots"));
        connect(m_upgradeShowSnapshots, &QCheckBox::toggled, this, &ServerSettingsPage::upgradeSnapshotVisibilityChanged);
        m_upgradeVersion = addInput(tr("目标游戏版本"), QStringLiteral("serverUpgradeGame"), m_upgradeShowSnapshots);
        m_upgradeVersion->setPlaceholderText(MainWindowUI::loaderVersionFetchingText());
        m_upgradeLoader = addInput(tr("目标加载器版本"), QStringLiteral("serverUpgradeLoader"));
        m_upgradeInstaller = addInput(tr("目标安装器版本"), QStringLiteral("serverUpgradeInstaller"));
        m_upgradeBuild = addInput(tr("目标构建号（可留空）"), QStringLiteral("serverUpgradeBuild"));
        auto *statusRow = new QHBoxLayout;
        m_upgradeChoiceStatus = makeNoteLabel(nullptr, QString());
        statusRow->addWidget(m_upgradeChoiceStatus, 1);
        auto *retry = new QPushButton(tr("刷新版本列表"));
        retry->setAutoDefault(false);
        Theme::markButton(retry, Theme::ButtonKind::Accent);
        statusRow->addWidget(retry);
        layout->addLayout(statusRow);
        connect(retry, &QPushButton::clicked, this, &ServerSettingsPage::upgradeChoicesRetryRequested);
        m_upgrade = new QPushButton(tr("创建升级副本"));
        Theme::markButton(m_upgrade, Theme::ButtonKind::Accent);
        layout->addWidget(m_upgrade, 0, Qt::AlignLeft);
        connect(m_upgrade, &QPushButton::clicked, this, &ServerSettingsPage::upgradeRequested);
        connect(m_upgradeVersion, &QComboBox::currentTextChanged, this, [this] {
            refreshSectionActions();
            emit upgradeVersionEdited();
        });
        layout->addStretch();
    }

    // ---------- 配置保存带 ----------
    {
        auto *row = new QWidget(this);
        auto *layout = new QHBoxLayout(row);
        layout->setContentsMargins(0, 0, Theme::scrollBarGutterInset(), 0);
        layout->setSpacing(8);
        m_saveNote = makeMutedLabel(row, MainWindowUI::serverSettingsSaveNoteName());
        m_saveNote->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
        layout->addWidget(m_saveNote, 1);
        m_revertButton = new QPushButton(MainWindowUI::serverSettingsRevertText(), row);
        m_revertButton->setObjectName(MainWindowUI::serverSettingsRevertButtonName());
        Theme::markButton(m_revertButton, Theme::ButtonKind::Neutral);
        connect(m_revertButton, &QPushButton::clicked, this, &ServerSettingsPage::revertRequested);
        m_saveButton = new QPushButton(MainWindowUI::serverSettingsSaveText(), row);
        m_saveButton->setObjectName(MainWindowUI::serverSettingsSaveButtonName());
        Theme::markButton(m_saveButton, Theme::ButtonKind::Neutral);
        connect(m_saveButton, &QPushButton::clicked, this, &ServerSettingsPage::saveRequested);
        layout->addWidget(m_revertButton);
        layout->addWidget(m_saveButton);
        box->addWidget(row);
    }

    // 起手那一档：没改过什么（`MainWindow` 开页时会立刻喂一遍真状态）。
    m_saveNoteText = MainWindowUI::serverSettingsCleanNote();
    refreshSaveBar();
    refreshBackupActions();
    refreshCheckActions();
    refreshContentActions();
    refreshPlayerActions();

    connect(m_stack, &QStackedWidget::currentChanged, this, [this](int index) {
        if (index == int(Section::Upgrade)) emit upgradeSectionOpened();
    });
    connect(m_sectionList, &QTreeWidget::currentItemChanged, this, [this](QTreeWidgetItem *item) {
        if (m_settingSection || item == nullptr) {
            return;
        }
        const int row = item->data(0, Qt::UserRole).toInt();
        if (row == static_cast<int>(Section::Count)) return;
        if (row == static_cast<int>(Section::Content)) {
            const int index = item->data(0, Qt::UserRole + 1).toInt();
            setContentKind(index);
            emit contentKindChanged(index);
        }
        // **切页之前**发：`MainWindow` 要借这一下把"表单补丁"和"原始文本"合起来
        // （见 .hpp 文件头那段），合完再让右栏翻过去。
        emit sectionChanged(row);
        m_stack->setCurrentIndex(row);
        refreshSaveBar();
    });
    connectRowActivation(m_sectionList, [](QTreeWidgetItem *item) {
        if (item->childCount() > 0) item->setExpanded(!item->isExpanded());
    }, [](const QTreeWidgetItem *item) { return item && item->childCount() > 0; });
    setSection(Section::Overview);
}

// ---------------------------------------------------------------------------
// 顶上那两行
// ---------------------------------------------------------------------------

void ServerSettingsPage::setServerName(const QString &name) {
    if (m_titleLabel != nullptr) {
        m_titleLabel->setText(name);
    }
    setWindowTitle(name.isEmpty() ? windowTitle() : name);
}

void ServerSettingsPage::setServerIdentity(const QString &name, const QPixmap &icon,
                                           const QString &meta) {
    setServerName(name);
    if (m_headerIcon != nullptr) {
        m_headerIcon->setPixmap(icon);
        m_headerIcon->setVisible(!icon.isNull());
    }
    if (m_headerMeta != nullptr) {
        m_headerMeta->setText(meta);
        m_headerMeta->setVisible(!meta.isEmpty());
    }
    if (m_overviewIcon != nullptr) {
        m_overviewIcon->setPixmap(icon);
        m_overviewIcon->setVisible(!icon.isNull());
    }
    if (m_overviewNameEdit != nullptr) {
        const QSignalBlocker blocker(m_overviewNameEdit);
        m_overviewNameEdit->setText(name);
    }
}

void ServerSettingsPage::setOverview(const QList<QPair<QString, QString>> &facts) {
    while (m_overviewFacts->rowCount() != 0) m_overviewFacts->removeRow(0);
    for (const auto &[name, value] : facts) {
        auto *label = makeNoteLabel(nullptr, {});
        label->setTextFormat(Qt::PlainText);
        label->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
        label->setText(value);
        m_overviewFacts->addRow(name, label);
    }
}

void ServerSettingsPage::setRunButtons(bool running, bool stopping, const QString &idleAction,
                                      const QString &idleToolTip) {
    m_running = running;
    m_stopping = stopping;
    m_idleRunAction = idleAction;
    m_idleRunToolTip = idleToolTip;
    refreshSaveBar();
}

void ServerSettingsPage::setJavaRuntimeChoices(const QMap<int, QStringList> &choices) {
    JavaRuntimeCombo::fill(m_launchJavaCombo, m_launchJava, choices, tr("跟随全局"), tr("自动选择"), tr("自定义"));
}

void ServerSettingsPage::setGlobalJava(const QString &path, bool automatic) {
    m_globalJavaHint = automatic ? tr("自动选择") : path.isEmpty() ? tr("跟随全局 Java 设置") : path;
    if (m_launchJavaCombo->currentIndex() != JavaRuntimeCombo::Automatic)
        m_launchJava->setPlaceholderText(m_globalJavaHint);
}

void ServerSettingsPage::setLaunchSettings(const LaunchSettings &settings) {
    m_savedLaunch = settings;
    JavaRuntimeCombo::select(m_launchJavaCombo, settings.javaPath, settings.autoJava);
    m_launchJava->setPlaceholderText(settings.autoJava ? tr("自动选择") : m_globalJavaHint);
    m_launchJava->setText(settings.javaPath);
    m_launchJava->setCursorPosition(0);
    m_launchMemory->setValue(settings.memoryMb);
    m_launchJvm->setText(settings.jvmArguments);
    m_launchJvm->setCursorPosition(0);
    m_launchNativeConsole->setChecked(settings.nativeConsole);
    refreshSectionActions();
}

void ServerSettingsPage::setLaunchDefaultMemoryMb(int mb) {
    m_launchMemory->setSpecialValueText(mb > 0 ? tr("%1 MB（服务端自带）").arg(mb) : tr("跟随全局设置"));
}

void ServerSettingsPage::setLaunchMemoryCapMb(int capMb) {
    m_launchMemoryCapMb = capMb;
    const int mb = m_launchMemory->value();
    const int sliderMax = qMax(capMb, mb);
    const QSignalBlocker block(m_launchMemorySlider);
    if (m_launchMemorySlider->maximumMb() != sliderMax) {
        m_launchMemorySlider->setRangeMb(0, sliderMax);
    }
    m_launchMemorySlider->setValueMb(mb);
}

ServerSettingsPage::LaunchSettings ServerSettingsPage::launchSettings() const {
    return {m_launchJava->text().trimmed(), m_launchMemory->value(), m_launchJvm->text().trimmed(),
            m_launchNativeConsole->isChecked(), m_launchJavaCombo->currentIndex() == JavaRuntimeCombo::Automatic};
}

void ServerSettingsPage::setWorlds(const QStringList &worlds, const QString &selected, const QString &startup,
                                  const QString &pending) {
    const QSignalBlocker blocker(m_worldSelector);
    m_startupWorld = pending.isEmpty() ? startup : pending;
    m_worldSelector->clear();
    for (const QString &name : worlds) {
        const QString label = name == startup ? tr("%1（启动世界）").arg(name)
            : name == pending ? tr("%1（待保存）").arg(name) : name;
        m_worldSelector->addItem(label, name);
    }
    int index = m_worldSelector->findData(selected);
    if (index < 0) index = m_worldSelector->findData(startup);
    if (index >= 0) m_worldSelector->setCurrentIndex(index);
    refreshSectionActions();
}

QString ServerSettingsPage::selectedWorld() const {
    return m_worldSelector->currentData().toString();
}

void ServerSettingsPage::selectWorld(const QString &name) {
    const QSignalBlocker blocker(m_worldSelector);
    m_worldSelector->setCurrentIndex(m_worldSelector->findData(name));
    refreshSectionActions();
}

void ServerSettingsPage::setSplitWorldBackup(bool split) {
    m_splitWorldBackup = split;
    m_backupNowButton->setText(split ? tr("备份完整服务端…") : MainWindowUI::serverSettingsBackupNowText());
    m_worldEditor->fullBackupButton()->setText(m_backupNowButton->text());
    if (split) m_backupNote->setText(m_backupNote->text() + QLatin1Char('\n') +
        tr("该世界的下界或末地在独立目录中。请用完整服务端备份同时保留这些维度。"));
    refreshBackupActions();
}

void ServerSettingsPage::setContentCapabilities(bool mods, bool plugins) {
    m_contentSections.value(0)->setHidden(!mods);
    m_contentSections.value(2)->setHidden(!plugins);
    if (m_contentSections.value(m_contentKindIndex)->isHidden()) setContentKind(1);
}

void ServerSettingsPage::setLogText(const QString &text) {
    m_log->setPlainText(text);
    m_log->moveCursor(QTextCursor::End);
}

QString ServerSettingsPage::upgradeVersion() const { return m_upgradeVersion->currentText().trimmed(); }
bool ServerSettingsPage::showsUpgradeSnapshots() const { return m_upgradeShowSnapshots->isChecked(); }
QString ServerSettingsPage::upgradeLoader() const {
    if (m_upgradeLoader->parentWidget()->isHidden()) return {};
    const QString value = m_upgradeLoader->currentText().trimmed();
    return value == tr("自动选择") ? QString() : value;
}
QString ServerSettingsPage::upgradeInstaller() const {
    return m_upgradeInstaller->parentWidget()->isHidden() ? QString() : m_upgradeInstaller->currentText().trimmed();
}
QString ServerSettingsPage::upgradeBuild() const {
    if (m_upgradeBuild->parentWidget()->isHidden()) return {};
    const QString value = m_upgradeBuild->currentText().trimmed();
    return value == tr("自动选择") ? QString() : value;
}

void ServerSettingsPage::setUpgradeFieldsVisible(bool loader, bool installer, bool build) {
    m_upgradeLoader->parentWidget()->setVisible(loader);
    m_upgradeInstaller->parentWidget()->setVisible(installer);
    m_upgradeBuild->parentWidget()->setVisible(build);
}

void ServerSettingsPage::setUpgradeGameVersions(const QStringList &values) {
    const QString previous = upgradeVersion();
    setUpgradeChoices(UpgradeField::Game, values);
    if (!values.isEmpty()) setUpgradeGamePlaceholder(upgradeGamePromptText());
    if (upgradeVersion() != previous) emit upgradeVersionEdited();
}

void ServerSettingsPage::setUpgradeGamePlaceholder(const QString &text) {
    if (m_upgradeVersion != nullptr) m_upgradeVersion->setPlaceholderText(text);
}

QString ServerSettingsPage::upgradeGamePromptText() {
    return QCoreApplication::translate("ServerSettingsPage", "请选择版本");
}

void ServerSettingsPage::setUpgradeChoices(UpgradeField field, const QStringList &values,
                                            bool automatic, bool selectFirst, bool keepValue) {
    QComboBox *combo = m_upgradeVersion;
    switch (field) {
    case UpgradeField::Game: break;
    case UpgradeField::Loader: combo = m_upgradeLoader; break;
    case UpgradeField::Installer: combo = m_upgradeInstaller; break;
    case UpgradeField::Build: combo = m_upgradeBuild; break;
    }
    const QString current = keepValue ? combo->currentText() : QString();
    const QSignalBlocker blocked(combo);
    combo->clear();
    if (automatic) combo->addItem(tr("自动选择"));
    combo->addItems(values);
    if (field != UpgradeField::Game && !current.isEmpty() && combo->findText(current) < 0)
        combo->addItem(current);
    const int selected = current.isEmpty() ? -1 : combo->findText(current);
    if (selected >= 0) {
        combo->setCurrentIndex(selected);
    } else if (!automatic && !selectFirst) {
        combo->setCurrentIndex(-1);
    }
    refreshSectionActions();
}

void ServerSettingsPage::setUpgradeChoiceStatus(const QString &status) {
    m_upgradeChoiceStatus->setText(status);
}

void ServerSettingsPage::setUpgradeFields(const QString &version, const QString &loader,
                                          const QString &installer, const QString &build, bool available) {
    const QSignalBlocker blocked(m_upgradeVersion);
    const QSignalBlocker blockedSnapshots(m_upgradeShowSnapshots);
    m_upgradeShowSnapshots->setChecked(false);
    setUpgradeChoices(UpgradeField::Game, {}, false, false, false);
    setUpgradeChoices(UpgradeField::Loader, {}, false, false, false);
    setUpgradeChoices(UpgradeField::Installer, {}, false, false, false);
    setUpgradeChoices(UpgradeField::Build, {}, false, false, false);
    for (const auto &[combo, value] : {std::pair{m_upgradeVersion, version}, std::pair{m_upgradeLoader, loader},
                                      std::pair{m_upgradeInstaller, installer}, std::pair{m_upgradeBuild, build}}) {
        if (!value.isEmpty()) {
            combo->addItem(value);
            combo->setCurrentIndex(0);
        }
    }
    m_upgradeAvailable = available;
    refreshSectionActions();
}

void ServerSettingsPage::setStatusText(const QString &text) {
    if (m_statusLabel != nullptr) {
        m_statusLabel->setText(text);
    }
}

// ---------------------------------------------------------------------------
// ① 常用设置
// ---------------------------------------------------------------------------

void ServerSettingsPage::setFields(const QList<FieldView> &fields) {
    if (m_formLayout == nullptr) {
        return;
    }
    // 清掉上一次那几行（弹簧留着：它永远在收尾）。
    // 这里用 `delete` 而不是仓库里常见的那一发 `deleteLater()`：行里的控件名字是
    // **按 key 拼的**（`serverSettingsFieldName()`），`deleteLater()` 会让新旧两批同名
    // 控件同时活在树上，谁先被 `findChild()` 找着就看运气了（验证工程会当场踩到）。
    while (m_formLayout->count() > 1) {
        QLayoutItem *item = m_formLayout->takeAt(0);
        QWidget *row = item->widget();
        delete item;
        delete row;
    }
    m_editors.clear();
    m_baseline.clear();
    // 预览那两块跟着行一起被 `delete` 掉了 —— 手边这两个指针必须同时作废，不然它们是
    // 悬空的（`refreshSaveBar()` 那一路上还会用到 "有没有预览" 这个判断）。
    m_motdPreview = nullptr;
    m_motdPreviewNote = nullptr;
    m_zipPickButton = nullptr;
    m_fields = fields;
    // 名字列按最长的名字实测取宽：132 作下限、220 作上限（中文仍是 132，英文长名不再被硬切）。
    int labelWidth = kFieldLabelWidth;
    for (const FieldView &field : fields) {
        labelWidth = qMax(labelWidth, m_formBody->fontMetrics().horizontalAdvance(field.label) + 4);
    }
    m_fieldLabelWidth = qMin(labelWidth, 220);
    bool showedExtras = false;
    for (const FieldView &field : fields) {
        if (field.extra && !showedExtras) {
            auto *heading = new QLabel(tr("其他属性"), m_formBody);
            heading->setFont(Theme::textFont(heading->font(), Theme::TextRole::Heading));
            m_formLayout->insertWidget(m_formLayout->count() - 1, heading);
            showedExtras = true;
        }
        addFieldRow(field);
    }
    refreshSaveBar();
}

void ServerSettingsPage::setValues(const Values &values) {
    QHash<QString, QString> given;
    for (const QPair<QString, QString> &pair : values) {
        given.insert(pair.first, pair.second);
    }
    m_settingValues = true;
    // 按键找回每一格（**认键不认次序**：喂进来的那一份和表里的次序不必一样）。
    for (const FieldView &field : m_fields) {
        if (given.contains(field.key)) {
            setEditorValue(field, given.value(field.key));
        }
    }
    m_settingValues = false;
    // 摆进来的这一份就是**新的基线**（"改过没有"是拿它比的）—— `setValues()` 自己
    // 就带着 `clearChanged()` 的语义，别指望调用方记得再喊一次。
    clearChanged();
}

void ServerSettingsPage::setFieldValue(const QString &key, const QString &value) {
    for (const FieldView &field : m_fields) {
        if (field.key != key) {
            continue;
        }
        // **不**进 `m_settingValues` 那一段：这一发是"用户选了东西之后的产物"，要按
        // 改动算（保存带上那句"改过 1 项"、保存时会写回盘上）。控件自己的 `textChanged`
        // 会把 `edited()` 发出去 —— 那正是这里要的（`setValues()` 那一趟才是基线）。
        setEditorValue(field, value);
        refreshSaveBar();
        return;
    }
}

ServerSettingsPage::Values ServerSettingsPage::values() const {
    Values out;
    for (const FieldView &field : m_fields) {
        out.append(qMakePair(field.key, editorValue(field)));
    }
    return out;
}

ServerSettingsPage::Values ServerSettingsPage::changedOnly() const { return dirtyValues(); }

void ServerSettingsPage::clearChanged() {
    m_baseline.clear();
    for (const FieldView &field : m_fields) {
        m_baseline.insert(field.key, editorValue(field));
    }
    refreshSaveBar();
}

void ServerSettingsPage::setEditable(bool editable, const QString &reason) {
    m_editable = editable;
    m_notEditableReason = reason;
    for (QWidget *editor : m_editors) {
        if (editor != nullptr) {
            editor->setEnabled(editable);
        }
    }
    if (m_rawEdit != nullptr) {
        // 只读而不是禁用：禁用的文本框连"选中复制"都不给了，而"服务端在跑"的时候
        // 用户多半正是要来抄一行配置出去。
        m_rawEdit->setReadOnly(!editable);
    }
    if (m_overviewNameEdit != nullptr) m_overviewNameEdit->setEnabled(editable);
    if (m_overviewIconButton != nullptr) m_overviewIconButton->setEnabled(editable);
    if (m_backupNowButton != nullptr) {
        m_backupNowButton->setEnabled(editable);
    }
    // 「选择本地 zip…」只为填那一格服务 —— 那一格不能改的时候它也不该能按。
    if (m_zipPickButton != nullptr) {
        m_zipPickButton->setEnabled(editable);
    }
    // 「打开备份文件夹」「重新检查」**留着能按**：它们只读、不改任何东西。
    refreshBackupActions();
    refreshCheckActions();
    refreshContentActions();
    refreshPlayerActions();
    refreshSectionActions();
    refreshSaveBar();
}

// ---------------------------------------------------------------------------
// ② 原始文本
// ---------------------------------------------------------------------------

void ServerSettingsPage::setRawText(const QString &text) {
    if (m_rawEdit == nullptr) {
        return;
    }
    // 行尾记在手边：文本框只认 `\n`（见 `m_rawCrlf` 那段），盘上那份是 CRLF ——
    // 回来的时候要按它自己的规矩补回去，不然"只改了一个端口"会把整份文件的行尾翻掉。
    m_rawCrlf = text.contains(QStringLiteral("\r\n"));
    QString body = text;
    if (m_rawCrlf) {
        body.replace(QStringLiteral("\r\n"), QStringLiteral("\n"));
    }
    m_settingRaw = true;
    m_rawEdit->setPlainText(body);
    m_settingRaw = false;
    // 程序摆进来的这一份不算"用户动过"（这也正是"开页 / 放弃改动"要的语义）。
    m_rawEdited = false;
    refreshSaveBar();
}

QString ServerSettingsPage::rawText() const {
    if (m_rawEdit == nullptr) {
        return QString();
    }
    QString body = m_rawEdit->toPlainText();
    if (m_rawCrlf) {
        body.replace(QStringLiteral("\n"), QStringLiteral("\r\n"));
    }
    return body;
}

bool ServerSettingsPage::rawEdited() const { return m_rawEdited; }

void ServerSettingsPage::markRawEdited() {
    // 摆进来的那份**内容**是外面合好的（表单补丁已经并进去了），所以这里只动记号 ——
    // 顺带把保存带重刷一遍（那句话要跟着变），但**不发 `edited()`**：调用方（`MainWindow`）
    // 自己就知道这一下该重算，再发一次只会让它多算一遍。
    m_rawEdited = true;
    refreshSaveBar();
}

// ---------------------------------------------------------------------------
// ③ 内容（模组 / 数据包）
// ---------------------------------------------------------------------------

int ServerSettingsPage::contentKind() const {
    return m_contentKindIndex;
}

void ServerSettingsPage::setContentKind(int kindIndex) {
    if (kindIndex < 0 || kindIndex >= MainWindowUI::serverSettingsContentKindCount()) return;
    // 程序摆的那一下**不算用户换类**（`MainWindow` 会紧接着自己刷一遍行）。
    m_contentKindIndex = kindIndex;
    if (m_stack && m_stack->currentIndex() == static_cast<int>(Section::Content)) {
        const QSignalBlocker blocker(m_sectionList);
        auto *item = m_contentSections.value(kindIndex);
        item->parent()->setExpanded(true);
        m_sectionList->setCurrentItem(item);
    }
    // 模组：客户端同款文件页；数据包：原来那张按世界分组的表。
    const bool filesKind = kindIndex == 0;
    if (m_contentFiles != nullptr) m_contentFiles->setVisible(filesKind);
    if (m_contentTree != nullptr) m_contentTree->setVisible(!filesKind);
    // 模组页的行自己带开关，底下那颗「启用 / 禁用」只对数据包那张表还有用。
    if (m_contentToggleButton != nullptr) m_contentToggleButton->setVisible(!filesKind);
    refreshContentActions();
}

void ServerSettingsPage::setContentRows(const QList<ContentRow> &rows) {
    if (m_contentTree == nullptr) return;
    const QSignalBlocker blocker(m_contentTree);
    m_contentTree->clear();
    const QColor muted = [this] {
        QColor color = m_contentTree->palette().color(QPalette::Text);
        color.setAlpha(150);
        return color;
    }();
    for (const ContentRow &row : rows) {
        auto *item = new QTreeWidgetItem(m_contentTree);
        item->setText(0, row.name);
        item->setText(1, row.size);
        item->setText(2, MainWindowUI::serverSettingsContentStateText(row.disabled));
        // 认人认文件名（带不带 `.disabled` 都照原样），不认这行字。
        item->setData(0, Qt::UserRole, row.name);
        // 禁用着没有 —— 摆进来那一份说了算（**不在这里反推文件名尾巴**：`.disabled` 那条
        // 规矩的出处是 `src/server/ServerContent`，这一层不该抄一份）。
        item->setData(0, Qt::UserRole + 1, row.disabled);
        item->setToolTip(0, row.name);
        if (row.disabled) {
            // 禁用着的那一行整行画灰 + 斜体：它还在文件夹里，但服务端不会加载它。
            for (int column = 0; column < 3; ++column) {
                QFont font = item->font(column);
                font.setItalic(true);
                item->setFont(column, font);
                item->setForeground(column, muted);
            }
        }
    }
    refreshContentActions();
}

void ServerSettingsPage::setContentNote(const QString &text) {
    if (m_contentNote != nullptr) m_contentNote->setText(text);
}

QString ServerSettingsPage::selectedContentName() const {
    if (m_contentTree == nullptr) return QString();
    const QTreeWidgetItem *item = m_contentTree->currentItem();
    return item != nullptr ? item->data(0, Qt::UserRole).toString() : QString();
}

bool ServerSettingsPage::selectedContentDisabled() const {
    if (m_contentTree == nullptr) return false;
    const QTreeWidgetItem *item = m_contentTree->currentItem();
    return item != nullptr && item->data(0, Qt::UserRole + 1).toBool();
}

// ---------------------------------------------------------------------------
// ④ 世界备份
// ---------------------------------------------------------------------------

void ServerSettingsPage::setBackupRows(const QList<BackupRow> &rows) {
    if (m_backupList == nullptr) {
        return;
    }
    const QSignalBlocker blocker(m_backupList);  // 重灌这一列不算"换了一份"
    m_backupList->clear();
    const QColor muted = [this] {
        QColor color = m_backupList->palette().color(QPalette::Text);
        color.setAlpha(150);
        return color;
    }();
    for (const BackupRow &row : rows) {
        auto *item = new QTreeWidgetItem(m_backupList);
        item->setText(0, row.when);
        item->setText(1, row.size);
        item->setText(2, row.scope);
        // 身份进 userData（**认路径，不认这行字**：时间是会随文案/格式改的）。
        item->setData(0, Qt::UserRole, row.path);
        if (row.safety) {
            // "还原之前自动做的那一份"：斜体 + 浅一档 —— 不另编一句话，`scope` 那格由
            // 翻译点说清它是什么（见 BackupRow::safety）。
            for (int column = 0; column < 3; ++column) {
                QFont font = item->font(column);
                font.setItalic(true);
                item->setFont(column, font);
                item->setForeground(column, muted);
            }
        }
        item->setToolTip(0, row.path);
    }
    refreshBackupActions();
}

QString ServerSettingsPage::selectedBackup() const {
    if (m_backupList == nullptr) {
        return QString();
    }
    const QTreeWidgetItem *item = backupItemAt(m_backupList->currentIndex().row());
    return item != nullptr ? item->data(0, Qt::UserRole).toString() : QString();
}

void ServerSettingsPage::setBackupNote(const QString &text) {
    if (m_backupNote != nullptr) {
        m_backupNote->setText(text);
    }
}

// ---------------------------------------------------------------------------
// ④ 玩家名单
// ---------------------------------------------------------------------------

int ServerSettingsPage::playerList() const {
    return m_playerListIndex;
}

void ServerSettingsPage::setPlayerList(int listIndex) {
    if (listIndex < 0 || listIndex >= MainWindowUI::serverSettingsPlayerListCount()) return;
    // 程序摆的那一下**不算用户换页**（`MainWindow` 会紧接着自己刷一遍行）。
    m_playerListIndex = listIndex;
    const QSignalBlocker blocker(m_playerSelector);
    m_playerSelector->setCurrentIndex(listIndex);
    if (m_playerAddButton != nullptr) {
        m_playerAddButton->setText(MainWindowUI::serverSettingsPlayerAddText(listIndex));
    }
    refreshPlayerActions();
}

void ServerSettingsPage::setPlayerRows(const QList<PlayerRow> &rows) {
    if (m_playerTree == nullptr) return;
    const QSignalBlocker blocker(m_playerTree);
    m_playerTree->clear();
    const QColor muted = [this] {
        QColor color = m_playerTree->palette().color(QPalette::Text);
        color.setAlpha(150);
        return color;
    }();
    for (const PlayerRow &row : rows) {
        auto *item = new QTreeWidgetItem(m_playerTree);
        item->setText(0, row.name);
        item->setText(1, row.detail);
        item->setText(2, row.note);
        // 认人认身份键（uuid / ip），不认这行字。
        item->setData(0, Qt::UserRole, row.identity);
        // 「踢出」用的是玩家名（控制台 `kick <名字>`），不是 uuid。
        item->setData(0, Qt::UserRole + 1, row.kickName);
        item->setToolTip(1, row.detail);
        if (row.expired) {
            // 已经过期的那条：整行画灰 + 斜体 —— 服务端下次启动会自己清掉它。
            for (int column = 0; column < 3; ++column) {
                QFont font = item->font(column);
                font.setItalic(true);
                item->setFont(column, font);
                item->setForeground(column, muted);
            }
        }
    }
    refreshPlayerActions();
}

void ServerSettingsPage::setPlayerNote(const QString &text) {
    if (m_playerNote != nullptr) m_playerNote->setText(text);
}

QString ServerSettingsPage::selectedPlayerIdentity() const {
    if (m_playerTree == nullptr) return QString();
    const QTreeWidgetItem *item = m_playerTree->currentItem();
    return item != nullptr ? item->data(0, Qt::UserRole).toString() : QString();
}

QString ServerSettingsPage::selectedPlayerName() const {
    if (m_playerTree == nullptr) return QString();
    const QTreeWidgetItem *item = m_playerTree->currentItem();
    return item != nullptr ? item->data(0, Qt::UserRole + 1).toString() : QString();
}

void ServerSettingsPage::setPlayerKickAvailable(bool available) {
    m_playerKickAllowed = available;
    refreshPlayerActions();
}

// ---------------------------------------------------------------------------
// ⑤ 体检
// ---------------------------------------------------------------------------

void ServerSettingsPage::setCheckRows(const QList<CheckRow> &rows) {
    if (m_checkList == nullptr) {
        return;
    }
    m_checkRows = rows;
    m_checkList->clear();
    const QPalette palette = m_checkList->palette();
    for (const CheckRow &row : rows) {
        auto *item = new QTreeWidgetItem(m_checkList);
        item->setText(0, row.title);
        item->setText(1, row.detail);
        item->setToolTip(0, row.title);
        item->setToolTip(1, row.detail);
        // 颜色由 severity 决定（`ServerCheck.hpp` 文件头那段：次序已经把它排好，颜色是
        // 唯一那个"这一条多要紧"的记号）。
        QColor ink;
        QFont font = item->font(0);
        switch (row.severity) {
        case 0:  // 要处理
            ink = Theme::dangerColor(palette);
            font.setBold(true);
            break;
        case 1:  // 提醒
            ink = Theme::warningColor(palette);
            break;
        default: {  // 说明
            ink = palette.color(QPalette::Text);
            ink.setAlpha(150);
            break;
        }
        }
        item->setForeground(0, ink);
        item->setFont(0, font);
    }
    refreshCheckActions();
}

void ServerSettingsPage::setCheckSummary(const QString &text) {
    if (m_checkSummary != nullptr) {
        m_checkSummary->setText(text);
    }
}

// ---------------------------------------------------------------------------
// 底下那条保存带
// ---------------------------------------------------------------------------

void ServerSettingsPage::setSaveState(bool enabled, const QString &note) {
    m_saveAllowed = enabled;
    m_saveNoteText = note;
    refreshSaveBar();
}

void ServerSettingsPage::setSection(Section section) {
    if (m_stack == nullptr || m_sectionList == nullptr) {
        return;
    }
    const int index = static_cast<int>(section);
    if (index < 0 || index >= m_stack->count()) {
        return;
    }
    // **不发 `sectionChanged`**：这是程序摆的（"开页时摆到某一页"/"从体检的出路按钮跳
    // 过去"），不是用户点的那一发 —— 发出去的话 `MainWindow` 会再合一次两边的编辑。
    m_settingSection = true;
    auto *item = section == Section::Content ? m_contentSections.value(m_contentKindIndex) : m_sections.value(index);
    if (item && item->parent()) item->parent()->setExpanded(true);
    m_sectionList->setCurrentItem(item);
    m_settingSection = false;
    m_stack->setCurrentIndex(index);
    refreshSaveBar();
}

ServerSettingsPage::Section ServerSettingsPage::section() const {
    const int index = m_stack == nullptr ? 0 : m_stack->currentIndex();
    return static_cast<Section>(qMax(0, index));
}

// ---------------------------------------------------------------------------
// 里边那几件小事
// ---------------------------------------------------------------------------

void ServerSettingsPage::addFieldRow(const FieldView &field) {
    if (m_formLayout == nullptr || m_formBody == nullptr) {
        return;
    }
    // 用户在**这一行**里动了东西 ⇒ 重刷保存带 + 报给翻译点（那几句话是产品措辞，
    // 不在这一层；见 `edited()` 那段）。程序摆值那一路（`m_settingValues`）要丢掉。
    const auto changed = [this] {
        if (m_settingValues) {
            return;
        }
        refreshSaveBar();
        emit edited();
    };

    auto *row = new QWidget(m_formBody);
    auto *layout = new QHBoxLayout(row);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(12);

    auto *label = new QLabel(field.label, row);
    label->setWordWrap(field.extra);
    label->setFixedWidth(field.extra ? kFieldEditorWidth : m_fieldLabelWidth);
    layout->addWidget(label);

    QWidget *editor = nullptr;
    switch (field.kind) {
    case Kind::Text: {
        auto *edit = new QLineEdit(row);
        if (!field.preview && !field.extra) edit->setFixedWidth(kFieldEditorWidth);
        if (field.secret) edit->setEchoMode(QLineEdit::PasswordEchoOnEdit);
        // 接在**摆默认值之后**：`addItem` / `setRange` 这一类也会发信号，接早了会在
        // 搭界面这一路就把 `edited()` 发出去（那时页面还没搭完）。
        connect(edit, &QLineEdit::textChanged, this, [changed](const QString &) { changed(); });
        editor = edit;
        break;
    }
    case Kind::Multiline: {
        auto *edit = new QPlainTextEdit(row);
        edit->setFixedHeight(82);
        connect(edit, &QPlainTextEdit::textChanged, this, changed);
        editor = edit;
        break;
    }
    case Kind::Number: {
        auto *spin = new QSpinBox(row);
        spin->setRange(field.min, field.max);
        spin->setFixedWidth(kFieldEditorWidth);
        connect(spin, &QSpinBox::valueChanged, this, [changed](int) { changed(); });
        editor = spin;
        break;
    }
    case Kind::Switch: {
        auto *toggle = new ToggleSwitch(row);
        connect(toggle, &ToggleSwitch::toggled, this, [changed](bool) { changed(); });
        editor = toggle;
        break;
    }
    case Kind::Choice: {
        auto *combo = new QComboBox(row);
        combo->setFixedWidth(kFieldEditorWidth);
        for (int i = 0; i < field.choiceTokens.size(); ++i) {
            combo->addItem(field.choiceNames.value(i), field.choiceTokens.at(i));
        }
        connect(combo, &QComboBox::currentIndexChanged, this, [changed](int) { changed(); });
        editor = combo;
        break;
    }
    }
    // 认人走这个名字（前缀 + `server.properties` 里那个键），不认行号、也不认那一行的字。
    editor->setObjectName(MainWindowUI::serverSettingsFieldName(field.key));
    editor->setEnabled(m_editable);
    // 挂着预览的那一格：**敲一个字画一次**（预览就是给人边改边看的）。程序摆值那一趟
    // （`setEditorValue()` 走 `setText()`）也走这里 —— 那也是"这一格现在写着什么"。
    if (field.preview) {
        if (auto *edit = qobject_cast<QLineEdit *>(editor)) {
            connect(edit, &QLineEdit::textChanged, this, [this](const QString &text) {
                if (m_motdPreview != nullptr) {
                    m_motdPreview->setText(motdPreviewHtml(text));
                }
            });
        }
    }
    if (field.kind == Kind::Switch) {
        layout->addWidget(editor, 0, Qt::AlignLeft);
    } else {
        layout->addWidget(editor, field.preview || field.extra ? 1 : 0);
    }

    // 「选择本地 zip…」：只为那一格服务。选文件、验 zip、算 SHA-1 全在 `MainWindow`
    // （`ui/` 不 include `src/`，那条线见文件头）。
    if (field.zipPick) {
        auto *pick = new QPushButton(MainWindowUI::serverSettingsPickZipText(), row);
        pick->setObjectName(MainWindowUI::serverSettingsPickZipButtonName());
        Theme::markButton(pick, Theme::ButtonKind::Accent);
        pick->setEnabled(m_editable);
        connect(pick, &QPushButton::clicked, this,
                [this] { emit resourcePackPickRequested(); });
        layout->addWidget(pick, 0);
        m_zipPickButton = pick;
    }

    if (!field.hint.isEmpty() && !field.preview) {
        auto *hint = makeHintLabel(row, field.hint);
        // 折行的小字**不许**参与横向度量：它一长，整行就被抻宽，右栏就出横向滚动条了。
        hint->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
        layout->addWidget(hint, 1);
    } else if (!field.preview && !field.extra) {
        layout->addStretch(1);
    }

    m_editors.insert(field.key, editor);
    // 弹簧在收尾 ⇒ 新行插在它**前面**。
    m_formLayout->insertWidget(m_formLayout->count() - 1, row);

    // ---------- 这一行下面那块"游戏里长什么样"（MOTD 提供格式化预览）----------
    //
    // 只有 `FieldView::preview` 为真的那一行才有（目前是 `motd`）。它**紧跟在那一行后面**
    // 插进同一竖排，左边留出和编辑栏同一个起点 —— 看起来是"这一格的注释"，而不是另一项设置。
    if (field.preview) {
        auto *holder = new QWidget(m_formBody);
        auto *holderLayout = new QVBoxLayout(holder);
        holderLayout->setContentsMargins(m_fieldLabelWidth + 12, 0, 0, 0);
        holderLayout->setSpacing(4);
        if (!field.hint.isEmpty()) holderLayout->addWidget(makeHintLabel(holder, field.hint));

        auto *plate = new QLabel(holder);
        plate->setObjectName(MainWindowUI::serverSettingsMotdPreviewName());
        plate->setTextFormat(Qt::RichText);
        plate->setWordWrap(true);
        plate->setTextInteractionFlags(Qt::TextSelectableByMouse);
        // 这一块画的是**游戏那一边**的样子（深底 + 游戏那 16 色），不跟我们的主题走 ——
        // 一行固定的深色就够了，别去动调色板（`setStyleSheet()` 只作用在它自己身上）。
        plate->setStyleSheet(QStringLiteral("QLabel { background-color: #202020;"
                                            " border: none; border-radius: 4px;"
                                            " padding: 6px 10px; }"));
        plate->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
        holderLayout->addWidget(plate);

        QLabel *note = makeMutedLabel(holder, MainWindowUI::serverSettingsMotdNoteName());
        note->setText(MainWindowUI::serverSettingsMotdNote());
        note->setWordWrap(true);
        note->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
        holderLayout->addWidget(note);

        m_motdPreview = plate;
        m_motdPreviewNote = note;
        // 摆进来的那一份也要画出来（开页时它是盘上那份 MOTD，不是空的）。
        if (const auto *edit = qobject_cast<const QLineEdit *>(editor)) {
            plate->setText(motdPreviewHtml(edit->text()));
        }
        m_formLayout->insertWidget(m_formLayout->count() - 1, holder);
    }
}

QString ServerSettingsPage::editorValue(const FieldView &field) const {
    const QWidget *editor = fieldEditor(field.key);
    if (editor == nullptr) {
        return QString();
    }
    switch (field.kind) {
    case Kind::Text: {
        const auto *edit = qobject_cast<const QLineEdit *>(editor);
        return edit != nullptr ? edit->text() : QString();
    }
    case Kind::Multiline: {
        const auto *edit = qobject_cast<const QPlainTextEdit *>(editor);
        return edit != nullptr ? edit->toPlainText() : QString();
    }
    case Kind::Number: {
        const auto *spin = qobject_cast<const QSpinBox *>(editor);
        return spin != nullptr ? QString::number(spin->value()) : QString();
    }
    case Kind::Switch: {
        const auto *toggle = qobject_cast<const ToggleSwitch *>(editor);
        return toggle != nullptr && toggle->isChecked() ? QStringLiteral("true")
                                                        : QStringLiteral("false");
    }
    case Kind::Choice: {
        const auto *combo = qobject_cast<const QComboBox *>(editor);
        if (combo == nullptr || combo->currentIndex() < 0) {
            return QString();
        }
        return combo->currentData().toString();
    }
    }
    return QString();
}

void ServerSettingsPage::setEditorValue(const FieldView &field, const QString &value) {
    QWidget *editor = fieldEditor(field.key);
    if (editor == nullptr) {
        // 表里没有这一格的控件（`setFields()` 还没喂过 / 这一项不在表里）—— 什么都不做，
        // 别为它现造一个（"摆值"和"摆表"是两件事，次序由调用方负责）。
        return;
    }
    switch (field.kind) {
    case Kind::Text: {
        if (auto *edit = qobject_cast<QLineEdit *>(editor)) {
            edit->setText(value);
            edit->setCursorPosition(0);  // 长值（MOTD、路径）显示开头，不停在末尾
        }
        break;
    }
    case Kind::Multiline: {
        if (auto *edit = qobject_cast<QPlainTextEdit *>(editor)) edit->setPlainText(value);
        break;
    }
    case Kind::Number: {
        if (auto *spin = qobject_cast<QSpinBox *>(editor)) {
            // 读不动的值（`1e3` / `10.0` / `0x10` / 空串）**不帮它圆**，一律落到框的下限，
            // 而且**这一格紧接着会被当成基线**（见 `clearChanged()`）—— 于是它不会被写回
            // 盘上（"没改过"）。文件里那个不合法的值原样留着，由体检那一页报出来、
            // 由用户决定怎么办（同 `ServerPropertiesForm::accepts()` 那条规矩）。
            bool ok = false;
            const int parsed = value.toInt(&ok);
            spin->setValue(ok ? parsed : spin->minimum());
        }
        break;
    }
    case Kind::Switch: {
        if (auto *toggle = qobject_cast<ToggleSwitch *>(editor)) {
            // 认不出来的值（比如手写了个 `yes`）按"开"算 —— `setChecked` 那一发不会把值
            // 写回去（见上面 Number 那一段的同一条理由）。
            const QString lowered = value.trimmed().toLower();
            const bool on = !(lowered == QStringLiteral("false") || lowered == QStringLiteral("0")
                              || lowered == QStringLiteral("no") || lowered == QStringLiteral("off")
                              || lowered.isEmpty());
            toggle->setChecked(on);
        }
        break;
    }
    case Kind::Choice: {
        auto *combo = qobject_cast<QComboBox *>(editor);
        if (combo == nullptr) {
            break;
        }
        int index = combo->findData(value);
        if (index < 0) {
            // 文件里这一项是个我们表上没有的词：**临时**给它一格（值原样带着），于是它
            // 原样显示、原样算作"没改过"（体检那一页会报"这一项的值不对"，出路是让用户
            // 自己挑一个）。挑完就换回正经的那几格 —— 别把它留在表里。
            combo->addItem(value, value);
            index = combo->count() - 1;
        }
        combo->setCurrentIndex(index);
        break;
    }
    }
}

ServerSettingsPage::Values ServerSettingsPage::dirtyValues() const {
    Values out;
    for (const FieldView &field : m_fields) {
        const QString now = editorValue(field);
        if (m_baseline.value(field.key) != now) {
            out.append(qMakePair(field.key, now));
        }
    }
    return out;
}

void ServerSettingsPage::refreshSaveBar() {
    if (m_saveNote == nullptr) {
        return;
    }
    if (!m_editable) {
        // 在跑的时候那句原因盖过一切（用户现在最该知道的是"为什么按不动"）。
        m_saveNote->setText(m_notEditableReason);
    } else {
        m_saveNote->setText(m_saveNoteText);
    }
    // 「保存」的灰亮由这一层**再兜一道**：`MainWindow` 那一边说"允许"之外，还得真的
    // 改过点什么 —— 没改过就按下去是白按（而且会把"保存"这两个字的份量花掉）。
    // 在跑的时候一律点不动。
    const bool dirty = !dirtyValues().isEmpty() || m_rawEdited;
    m_saveNote->parentWidget()->setVisible(section() == Section::Common ||
        section() == Section::RawText || section() == Section::Backups || dirty);
    if (m_saveButton != nullptr) {
        m_saveButton->setEnabled(m_editable && m_saveAllowed && dirty);
    }
    if (m_startButton != nullptr) {
        const QString idleText = m_idleRunAction.isEmpty() ? tr("启动服务端") : m_idleRunAction;
        m_startButton->setText(m_running ? tr("停止服务端") : idleText);
        const bool pending = dirty || (m_launchJava && launchSettingsChanged());
        m_startButton->setEnabled(m_running ? !m_stopping : m_editable && !pending);
        m_startButton->setToolTip(m_running ? QString()
            : pending ? tr("请先保存或放弃修改") : m_idleRunToolTip);
    }
    if (m_revertButton != nullptr) {
        m_revertButton->setEnabled(m_editable && dirty);
    }
}

void ServerSettingsPage::refreshSectionActions() {
    m_launchJavaCombo->setEnabled(m_editable);
    m_launchJava->setReadOnly(!m_editable);
    m_launchBrowse->setEnabled(m_editable);
    m_launchMemory->setEnabled(m_editable);
    m_launchMemorySlider->setEnabled(m_editable);
    m_launchJvm->setReadOnly(!m_editable);
    m_launchNativeConsole->setEnabled(m_editable);
    m_launchSave->setEnabled(m_editable && launchSettingsChanged());
    m_worldSelector->setEnabled(m_editable && m_worldSelector->count() > 0);
    m_addWorld->setEnabled(m_editable);
    m_worldEditor->setEnabled(m_editable);
    m_activateWorld->setEnabled(m_editable && !selectedWorld().isEmpty() && selectedWorld() != m_startupWorld);
    m_migration->setEnabled(m_editable);
    m_migrationImport->setEnabled(m_editable);
    m_upgrade->setEnabled(m_editable && m_upgradeAvailable && !upgradeVersion().isEmpty());
    refreshSaveBar();
}

void ServerSettingsPage::refreshBackupActions() {
    const bool picked = !selectedBackup().isEmpty();
    // 恢复 / 删除都是"动盘上那些文件"的事 ⇒ 服务端在跑的时候一并点不动（它正开着世界里的
    // 文件在写）。
    if (m_restoreButton != nullptr) {
        m_restoreButton->setEnabled(m_editable && picked && !m_splitWorldBackup);
    }
    if (m_deleteBackupButton != nullptr) {
        m_deleteBackupButton->setEnabled(m_editable && picked);
    }
}

void ServerSettingsPage::refreshCheckActions() {
    if (m_checkActions == nullptr) {
        return;
    }
    auto *layout = qobject_cast<QHBoxLayout *>(m_checkActions->layout());
    if (layout == nullptr) {
        return;
    }
    while (QLayoutItem *item = layout->takeAt(0)) {
        QWidget *button = item->widget();
        delete item;
        delete button;
    }
    // 按记号**去重**、顺序按第一次出现 —— 一页上最多就是那五种出路，一条一个按钮。
    QStringList seen;
    for (const CheckRow &row : m_checkRows) {
        if (row.actionToken.isEmpty() || seen.contains(row.actionToken)) {
            continue;
        }
        seen.append(row.actionToken);
        const QString text = MainWindowUI::serverCheckActionText(row.actionToken);
        if (text.isEmpty()) {
            // 认不出来的记号：这一条照旧摆出来，只是不配按钮（比编一个"按一下就好了"
            // 出来强 —— 见 `serverCheckActionText()` 那段）。
            continue;
        }
        auto *button = new QPushButton(text, m_checkActions);
        // 看一眼 / 挪个地方那两颗（"去「常用设置」""去「世界备份」"）服务端在跑的时候也
        // 留着能按 —— 只翻页、不改任何东西；其余三颗（重装 / 同意 EULA / 改回缺省值）
        // 都要动盘，跟表单一起被锁上。
        const bool viewOnly = row.actionToken == QStringLiteral("open-settings")
                              || row.actionToken == QStringLiteral("open-backups");
        Theme::markButton(button, viewOnly ? Theme::ButtonKind::Neutral
                                           : Theme::ButtonKind::Accent);
        button->setEnabled(m_editable || viewOnly);
        const QString token = row.actionToken;
        connect(button, &QPushButton::clicked, this,
                [this, token] { emit actionRequested(token); });
        layout->addWidget(button);
    }
    layout->addStretch(1);
}

void ServerSettingsPage::refreshContentActions() {
    // 「添加…」只往文件夹里拷文件 ⇒ 服务端在跑的时候也先不给按（它下次启动才加载，
    // 现在拷进去只会让人以为"已经生效了"；等它停下来）。
    if (m_contentAddButton != nullptr) {
        m_contentAddButton->setEnabled(m_editable);
    }
    const bool picked = !selectedContentName().isEmpty();
    if (m_contentToggleButton != nullptr) {
        m_contentToggleButton->setEnabled(m_editable && picked);
        // 那颗按钮上的字跟着选中那一行翻：禁用着的写「启用」，反过来写「禁用」。
        m_contentToggleButton->setText(
            picked && selectedContentDisabled() ? MainWindowUI::serverSettingsContentEnableText()
                                                 : MainWindowUI::serverSettingsContentDisableText());
    }
    // 「打开文件夹」「刷新」一直能按（只读，不改任何东西）。
}

void ServerSettingsPage::refreshPlayerActions() {
    // 「加」那一颗：只读时点不动（服务端退出时会把它内存里那份名单写回来，见 `setEditable`）。
    if (m_playerAddButton != nullptr) {
        m_playerAddButton->setEnabled(m_editable);
    }
    // 「移除」还要选中一行才有意义。
    if (m_playerRemoveButton != nullptr) {
        m_playerRemoveButton->setEnabled(
            m_editable && m_playerTree != nullptr && m_playerTree->currentItem() != nullptr);
    }
    // 「踢出」跟着**进程在不在**走（和上面两颗相反 —— 见 `setPlayerKickAvailable()`），
    // 再有就是得选中一行、而且那一行得有名字（封禁 IP 那一档没有玩家名可踢）。
    if (m_playerKickButton != nullptr) {
        m_playerKickButton->setEnabled(
            m_playerKickAllowed && m_playerTree != nullptr
            && m_playerTree->currentItem() != nullptr
            && !selectedPlayerName().isEmpty());
    }
}

QWidget *ServerSettingsPage::fieldEditor(const QString &key) const {
    return m_editors.value(key, nullptr);
}

QTreeWidgetItem *ServerSettingsPage::backupItemAt(int row) const {
    if (m_backupList == nullptr || row < 0 || row >= m_backupList->topLevelItemCount()) {
        return nullptr;
    }
    return m_backupList->topLevelItem(row);
}
