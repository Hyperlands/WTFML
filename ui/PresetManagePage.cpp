/**
 * @file PresetManagePage.cpp
 * @brief 实现 PresetManagePage.hpp。
 *
 * 两页一个形状，都照着这一栏里已有的样子：
 *   第 0 页（列表）沿用客户端和服务端的布局，左边是类别筛选，右边是搜索框。
 *     预设按类别分组，每行显示封面、名称和类别，顶部提供新建操作。
 *   第 1 页（详情）沿用实例设置的面包屑与身份页眉，主要操作在页眉右侧，正文按左栏切换。
 */

#include "PresetManagePage.hpp"
#include <QCoreApplication>
#include "InputSizing.hpp"
#include "GlassPopover.hpp"
#include "ElidedLabel.hpp"
#include "InstanceSettingsDialog.hpp"
#include "LoadingState.hpp"
#include "TextMarks.hpp"
#include "Animations.hpp"
#include "InstanceGroupDelegate.hpp"
#include "MainWindowPageLayout.hpp"
#include "MainWindowUI.hpp"
#include "OverlayHost.hpp"
#include "PresetEditorPage.hpp"
#include "AutoHeight.hpp"
#include "RowActivation.hpp"
#include "Theme.hpp"
#include "VersionIcons.hpp"
#include "util/SearchText.hpp"

#include <QApplication>
#include <QCheckBox>
#include <QIcon>
#include <QInputMethodEvent>
#include <QKeyEvent>
#include <QListView>
#include <QMouseEvent>
#include <QSortFilterProxyModel>
#include <QComboBox>
#include <QFont>
#include <QFrame>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLayoutItem>
#include <QLineEdit>
#include <QListWidget>
#include <QListWidgetItem>
#include <QPalette>
#include <QPixmap>
#include <QPushButton>
#include <QScrollArea>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QStackedWidget>
#include <algorithm>
#include <functional>
#include <QTimer>
#include <QTreeWidget>
#include <QTreeWidgetItem>
#include <QTreeWidgetItemIterator>
#include <QVBoxLayout>

using namespace MainWindowPageLayout;

namespace {

/// 单独开出来时的大小（内嵌到覆盖层里时由那一层给整个内容区，见 OverlayHost）。
constexpr int kDialogWidth = 980;
constexpr int kDialogHeight = 640;
constexpr int kCategoryChipSpacing = 4;
/// 段表 / 计划表的最小高度（给空态和加载态留位置）；内容更多就撑高，由右侧分页滚动。
constexpr int kSectionListHeight = 118;
constexpr int kPlanListHeight = 132;
constexpr int kDetailPageRole = Qt::UserRole;
constexpr int kEditorSectionRole = Qt::UserRole + 1;

// 实例选择弹层的过滤：显示名或搜索材料（目录名 / 自定义名 / 实际游戏版本 /
// 加载器名与版本）命中任意一个即可。分词规则与实例页、主页切换弹层同一套
// （`SearchText::matchesAll()`），所以「1.20 forge」这种两个词的打法也认。
class InstanceSearchProxy final : public QSortFilterProxyModel {
public:
    explicit InstanceSearchProxy(QObject *parent = nullptr) : QSortFilterProxyModel(parent) {
        setFilterCaseSensitivity(Qt::CaseInsensitive);
    }

    void setQuery(const QString &text) {
        beginFilterChange();
        m_tokens = text.simplified().split(QLatin1Char(' '), Qt::SkipEmptyParts);
        endFilterChange(Direction::Rows);
    }

protected:
    bool filterAcceptsRow(int sourceRow, const QModelIndex &sourceParent) const override {
        if (m_tokens.isEmpty()) {
            return true;
        }
        const QModelIndex index = sourceModel()->index(sourceRow, 0, sourceParent);
        const QStringList fields{
            index.data(PresetManagePage::instanceSearchRole()).toString(),
            index.data(Qt::DisplayRole).toString(),
        };
        return SearchText::matchesAll(fields, m_tokens);
    }

private:
    QStringList m_tokens;
};

// 搜索框留在活动窗口内，Windows 输入法可以把预编辑和候选提交交给它。
class InstanceChoicePopover final : public GlassPopover {
public:
    explicit InstanceChoicePopover(QComboBox *combo)
        : GlassPopover(combo), m_combo(combo),
          m_search(makeSearchEdit(this, QStringLiteral("presetInstanceChoiceSearch"),
                                  QCoreApplication::translate("PresetManagePage", "搜索实例"))),
          m_list(new QListView(this)), m_matches(new InstanceSearchProxy(this)) {
        setObjectName(QStringLiteral("presetInstanceChoicePopover"));
        auto *layout = new QVBoxLayout(this);
        layout->setContentsMargins(10, 10, 10, 10);
        layout->setSpacing(6);
        m_search->setAccessibleName(m_search->placeholderText());
        layout->addWidget(m_search);

        m_matches->setSourceModel(combo->model());
        m_list->setObjectName(QStringLiteral("presetInstanceChoiceList"));
        m_list->setModel(m_matches);
        m_list->setModelColumn(combo->modelColumn());
        m_list->setEditTriggers(QAbstractItemView::NoEditTriggers);
        m_list->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        layout->addWidget(m_list, 1);
        m_list->setCurrentIndex(m_matches->mapFromSource(
            combo->model()->index(combo->currentIndex(), combo->modelColumn())));
        setFocusProxy(m_search);

        connect(m_search, &QLineEdit::textChanged, this, [this](const QString &text) {
            m_matches->setQuery(text);
            m_list->setCurrentIndex(m_matches->index(0, m_list->modelColumn()));
        });
        connect(m_list, &QListView::clicked, this, [this](const QModelIndex &index) { choose(index); });
        connect(m_list, &QListView::activated, this, [this](const QModelIndex &index) { choose(index); });
        connect(combo, &QObject::destroyed, this, &QWidget::close);
    }

protected:
    void place() override {
        if (!m_combo) return;
        const QPoint start = m_combo->mapTo(window(), QPoint());
        const int margin = 8;
        const int width = qMin(qMax(280, m_combo->width()), qMax(1, window()->width() - 2 * margin));
        const int below = window()->height() - start.y() - m_combo->height() - 2 * margin;
        const int above = start.y() - 2 * margin;
        const int ideal = m_search->sizeHint().height() + qMin(8, m_combo->count()) * 34 + 26;
        const bool flip = below < ideal && above > below;
        const int height = qMin(ideal, qMax(m_search->sizeHint().height() + 60, flip ? above : below));
        const int top = flip ? start.y() - margin - height : start.y() + m_combo->height() + margin;
        setGeometry(qBound(margin, start.x(), qMax(margin, window()->width() - width - margin)),
                    qMax(margin, top), width, height);
    }

    bool eventFilter(QObject *watched, QEvent *event) override {
        if (isVisible() && watched == m_search && event->type() == QEvent::InputMethod) {
            m_composing = !static_cast<QInputMethodEvent *>(event)->preeditString().isEmpty();
        }
        if (isVisible() && watched == m_search && event->type() == QEvent::KeyPress) {
            const int key = static_cast<QKeyEvent *>(event)->key();
            // 候选期间保留输入法的确认、取消和翻页键。
            if (m_composing) return false;
            if (key == Qt::Key_Return || key == Qt::Key_Enter) {
                choose(m_list->currentIndex());
                return true;
            }
            if (key == Qt::Key_Up || key == Qt::Key_Down) {
                const int row = m_list->currentIndex().row();
                const int next = row < 0 ? 0 : qBound(0, row + (key == Qt::Key_Up ? -1 : 1),
                                                       qMax(0, m_matches->rowCount() - 1));
                m_list->setCurrentIndex(m_matches->index(next, m_list->modelColumn()));
                return true;
            }
        }
        return GlassPopover::eventFilter(watched, event);
    }

private:
    void choose(const QModelIndex &index) {
        const QModelIndex source = m_matches->mapToSource(index);
        if (!isVisible() || !m_combo || !source.isValid() || !source.flags().testFlag(Qt::ItemIsEnabled)) return;
        const auto combo = m_combo;
        const int row = source.row();
        close();
        combo->setFocus(Qt::PopupFocusReason);
        combo->setCurrentIndex(row);
        if (combo) emit combo->activated(row);
    }

    QPointer<QComboBox> m_combo;
    QLineEdit *m_search;
    QListView *m_list;
    InstanceSearchProxy *m_matches;
    bool m_composing = false;
};

class InstanceChoiceCombo final : public QComboBox {
public:
    using QComboBox::QComboBox;

    void showPopup() override {
        if (m_popover && m_popover->isVisible()) {
            hidePopup();
            setFocus(Qt::PopupFocusReason);
        } else if (count() > 0) {
            m_popover = new InstanceChoicePopover(this);
            m_popover->popUp();
        }
    }

    void hidePopup() override {
        if (m_popover) m_popover->close();
    }

protected:
    void mousePressEvent(QMouseEvent *event) override {
        if (event->button() == Qt::LeftButton) {
            event->accept();
            return;
        }
        QComboBox::mousePressEvent(event);
    }

    void mouseReleaseEvent(QMouseEvent *event) override {
        if (event->button() == Qt::LeftButton) {
            // 等点击结束再交出焦点，避开 QComboBox 的原生弹出逻辑。
            event->accept();
            if (rect().contains(event->position().toPoint())) showPopup();
            return;
        }
        QComboBox::mouseReleaseEvent(event);
    }

    void hideEvent(QHideEvent *event) override {
        hidePopup();
        QComboBox::hideEvent(event);
    }

private:
    QPointer<InstanceChoicePopover> m_popover;
};

int detailNavRowHeight(const QFont &font);

QTreeWidgetItem *detailNavItem(const QString &text, bool topLevel = false) {
    auto *item = new QTreeWidgetItem({text});
    item->setToolTip(0, text);
    item->setSizeHint(0, QSize(0, detailNavRowHeight(item->font(0))));
    if (topLevel) {
        QFont font = Theme::textFont(item->font(0), Theme::TextRole::Body);
        font.setBold(true);
        item->setFont(0, font);
    }
    return item;
}
/// 预设行上那三个数据槽（外面喂进来的值，页面里只用不翻）。
///
/// ★ 号码从 `Qt::UserRole + 20` 起，别往 +1 / +2 上挪：`MainWindowUI::groupIdRole()`
/// 是 `Qt::UserRole + 1`、资源那几张表还有 `+3`，撞上去的症状是"每一行都被当成组头"
/// （选中不生效、右边那一栏永远空着）。`rowBrokenRole()` 必须和这里那一个逐字一致。
constexpr int kRoleId = Qt::UserRole;
constexpr int kRoleBroken = Qt::UserRole + 21;
constexpr int kRoleDefault = Qt::UserRole + 22;
/// 搜索用的一份"名字 + 说明"（原先那个代理模型上的过滤串，现在直接挂在这一格上）。
constexpr int kRoleSearchText = Qt::UserRole + 23;
/// 详情左栏行高：跟着字体走，九项在默认窗口一屏装下。
int detailNavRowHeight(const QFont &font) { return QFontMetrics(font).height() + 11; }
static_assert(kRoleBroken == PresetManagePage::rowBrokenRole(),
              "rowBrokenRole() 是给外面认行用的那把钥匙，两边不许各写各的");  // i18n-ignore

QPixmap presetCover(const QString &id, const QString &iconPath, int size) {
    const QPixmap custom = VersionIcons::fileMark(iconPath, size);
    return custom.isNull() ? VersionIcons::isoBlock(VersionIcons::isoBlockKindFor(id), size) : custom;
}

/// 「读不回来」那一组的钥匙。它不是预设类别（类别钥匙由外面给），才用一个不可能撞上的串。
QString brokenGroupKey() {
    return QStringLiteral("!broken");
}

bool itemIsBroken(const QTreeWidgetItem *item) {
    return item != nullptr && item->data(0, kRoleBroken).toBool();
}

bool itemIsGroup(const QTreeWidgetItem *item) {
    return item != nullptr && item->data(0, MainWindowUI::groupIdRole()).isValid();
}

/// 小一号 + PlaceholderText 那档墨色。和 JavaManageDialog / MainWindowUI 里那几个
/// 匿名 namespace 里的同名帮手是同一套形状（跨不过来，只能各留一份）。
void applyHintStyle(QLabel *hint) {
    hint->setWordWrap(true);
    QFont hintFont = hint->font();
    hintFont = Theme::textFont(hintFont, Theme::TextRole::Caption);
    hint->setFont(hintFont);
    QPalette hintPalette = hint->palette();
    hintPalette.setColor(QPalette::WindowText, hintPalette.color(QPalette::PlaceholderText));
    hint->setPalette(hintPalette);
}

}  // namespace


PresetManagePage::PresetManagePage(QWidget *parent, QPushButton *createButton)
    : QDialog(parent), m_newButton(createButton) {
    setWindowTitle(titleText());
    resize(kDialogWidth, kDialogHeight);
    buildUi();
    refreshActions();
    refreshCaptureEnabled();
}

QString PresetManagePage::titleText() const {
    return QCoreApplication::translate("PresetManagePage", "实例预设");
}

void PresetManagePage::buildUi() {
    auto *outer = new QVBoxLayout(this);
    outer->setContentsMargins(0, 0, 0, 0);
    outer->setSpacing(kFilterRowSpacing);

    // 这一页和同一栏里的「客户端实例」「服务端」是**同一个形状**：一层列表 + 一层细节。
    //   第 0 层 = 搜索框 + 类别 chip + 一棵按类别分组的树（和实例列表逐字同形）；
    //   第 1 层 = 选中那一份的内容 / 从实例提取 / 应用到实例（和下载页那张安装页
    //            同一个形状：顶上一行「← 返回」，中间是可滚动的卡片，底下那颗主动作
    //            浮在正中间）。
    // 两层之间只靠"点一行"和「← 返回」走 —— 和实例页点一行进实例设置是同一条路。
    m_layers = new QStackedWidget(this);
    m_layers->setObjectName(QStringLiteral("presetLayers"));
    outer->addWidget(m_layers, 1);

    buildListLayer();
    buildDetailLayer();

    // 状态那一行在两层**下面**：读盘失败、提取结果都不该被翻来翻去的图层挡住。
    m_statusLabel = new QLabel(this);
    m_statusLabel->setObjectName(statusLabelName());
    m_statusLabel->setWordWrap(true);
    m_statusLabel->setTextInteractionFlags(Qt::TextSelectableByMouse);
    m_statusLabel->hide();
    m_statusLabel->setContentsMargins(0, 0, Theme::scrollBarGutterInset(), 0);
    outer->addWidget(m_statusLabel);
}

/// 第 0 层：搜索 + 类别 + 一棵按类别分组的树。
///
/// 类别筛选和搜索共用一行，窄窗时可横向滚动左侧类别。
void PresetManagePage::buildListLayer() {
    m_listLayer = new QWidget(m_layers);
    m_listLayer->setObjectName(QStringLiteral("presetListPage"));
    auto *layout = new QVBoxLayout(m_listLayer);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(kFilterRowSpacing);

    if (!m_newButton) {
        m_newButton = new QPushButton(m_listLayer);
        Theme::addScrollGutterAligned(layout, m_newButton, Qt::AlignRight);
    }
    m_newButton->setText(tr("新建预设…"));
    m_newButton->setObjectName(newButtonName());
    m_newButton->setAutoDefault(false);
    m_newButton->setToolTip(tr("创建空预设；创建后可在编辑页填写内容。"));
    Theme::markButton(m_newButton, Theme::ButtonKind::Accent);
    connect(m_newButton.data(), &QPushButton::clicked, this, &PresetManagePage::createRequested);

    auto *filterBox = new QWidget(m_listLayer);
    filterBox->setObjectName(QStringLiteral("presetFilterRow"));
    auto *filterLayout = new QHBoxLayout(filterBox);
    filterLayout->setContentsMargins(0, 0, Theme::scrollBarGutterInset(), 0);
    filterLayout->setSpacing(kFilterRowSpacing);

    auto *chipScroll = new QScrollArea(filterBox);
    chipScroll->setFrameShape(QFrame::NoFrame);
    chipScroll->setFocusPolicy(Qt::NoFocus);
    chipScroll->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    // 滚动区和右边的搜索框一样高（inputHeight），筛选片上下各让 1px 竖直居中：两者看得见的底才齐平。
    constexpr int chipInset = (Theme::inputHeight() - Theme::actionHeight()) / 2;
    chipScroll->setFixedHeight(Theme::inputHeight());
    auto *chipRow = new QWidget;
    m_chipRow = new QHBoxLayout(chipRow);
    m_chipRow->setContentsMargins(0, chipInset, 0, chipInset);
    m_chipRow->setSpacing(kCategoryChipSpacing);
    m_chipRow->setSizeConstraint(QLayout::SetFixedSize);
    chipScroll->setWidget(chipRow);
    // 分类胶囊条只能横向滚动：悬停时竖滚轮转为平滑横滚，滚到尽头交回外层页面继续竖滚。
    Anim::installSmoothHorizontalWheel(chipScroll);
    filterLayout->addWidget(chipScroll, 1);

    // 横向有溢出时才给滚动条留高度，分类按钮和搜索框仍在同一水平线上。
    auto *chipBar = chipScroll->horizontalScrollBar();
    connect(chipBar, &QScrollBar::rangeChanged, chipScroll, [chipScroll, chipBar](int min, int max) {
        chipScroll->setFixedHeight(Theme::inputHeight() + (max > min ? chipBar->sizeHint().height() : 0));
    });

    m_searchEdit = makeSearchEdit(filterBox, QStringLiteral("presetSearchEdit"), tr("搜索名称或说明"));
    m_searchEdit->setFixedWidth(kListFilterSearchWidth);
    fitSearchWidth(m_searchEdit, 0, m_searchEdit->maximumWidth());
    filterLayout->addWidget(m_searchEdit, 0, Qt::AlignTop);
    layout->addWidget(filterBox);
    connect(m_searchEdit, &QLineEdit::textChanged, this,
            [this] { rebuildPresetList(QString(), true); });

    // 「没有符合筛选条件的预设」那一行：位置和实例页那一句一样（筛选行下面、树上面）——
    // 筛空了的时候那句话直接跟着筛选行读下来才对得上"是上面那些条件把它滤没的"。
    m_noMatchLabel = new QLabel(m_listLayer);
    m_noMatchLabel->setObjectName(QStringLiteral("presetNoMatchLabel"));
    markTextRole(m_noMatchLabel, Theme::secondaryTextRoleValue());
    m_noMatchLabel->setAlignment(Qt::AlignCenter);
    m_noMatchLabel->setWordWrap(true);
    // 纯说明**不许**参与横向度量（折行 QLabel 报出来的 sizeHint 是"整句排成一行"的宽度）。
    m_noMatchLabel->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    m_noMatchLabel->setVisible(false);
    m_noMatchLabel->setContentsMargins(0, 0, Theme::scrollBarGutterInset(), 0);
    layout->addWidget(m_noMatchLabel);

    // 一张**按类别分组**的列表：组头是类别名（粗体 + 右端箭头，和实例页 / 服务端页
    // 那两张表同一个代理），组里一行一份预设。窗格本身和实例树同一条规矩：不画外框、
    // 左边不画展开三角（展开/收起画在行尾那个箭头上），组头和预设行采用各自的行高。
    m_presetList = new QTreeWidget(m_listLayer);
    m_presetList->setObjectName(presetListName());
    m_presetList->setHeaderHidden(true);
    m_presetList->setFrameShape(QFrame::NoFrame);
    m_presetList->setRootIsDecorated(false);
    m_presetList->setUniformRowHeights(false);
    m_presetList->setIndentation(0);
    m_presetList->setSelectionMode(QAbstractItemView::SingleSelection);
    m_presetList->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_presetList->setAlternatingRowColors(false);
    m_presetList->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    // 悬停底色要它（代理里那个 `&& hovered` 是另一半）：视图不填 `State_MouseOver`
    // 就一次都不会出现，而且不报错。
    m_presetList->setMouseTracking(true);
    auto *listDelegate = new InstanceGroupDelegate(m_presetList);
    // 预设行的操作在详情页内。
    listDelegate->setInlineRowActions(false);
    m_presetList->setItemDelegate(listDelegate);
    Anim::animateExpansion(m_presetList);
    reserveTreeScrollGap(m_presetList);
    layout->addWidget(m_presetList, 1);
    connect(m_presetList, &QTreeWidget::currentItemChanged, this,
            &PresetManagePage::onCurrentPresetChanged);
    // 组头点一下 = 展开 / 收起（它不可选中，所以不会抢走"现在看的是哪一份"）；
    // 点中一份预设 = 进细节那一层（和实例页点一行进实例设置同一步）。
    m_presetList->setExpandsOnDoubleClick(false);
    connect(m_presetList, &QTreeWidget::itemClicked, this,
            [this](QTreeWidgetItem *item, int) {
                if (itemIsGroup(item)) {
                    item->setExpanded(!item->isExpanded());
                    return;
                }
                if (item != nullptr && !itemIsBroken(item)) {
                    // 用户亲手点了这一份 ⇒ 概览可以再自动开编辑器（见 removeEmbeddedEditor）。
                    m_overviewEditorSuppressed = false;
                    showDetailLayer(true);
                }
            });

    // 底下那颗新建：和「服务端」那一页底下那颗「新建服务端…」同一个位置、同一档样式
    // （造一个新东西出来 = 这一页的主操作，走主题色）。

    m_layers->addWidget(m_listLayer);
}

/// 第 1 层：选中那一份的细节（内容 / 从实例提取 / 应用到实例）。
///
/// 和实例设置共用面包屑与身份页眉，下方是左导航和右栏正文。
void PresetManagePage::buildDetailLayer() {
    m_detailLayer = new QWidget(m_layers);
    m_detailLayer->setObjectName(QStringLiteral("presetDetailPage"));
    auto *layout = new QVBoxLayout(m_detailLayer);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);

    const auto breadcrumb = OverlayHost::makePageBreadcrumb(m_detailLayer);
    breadcrumb.title->setText(tr("预设详情"));
    m_backButton = breadcrumb.back;
    m_backButton->setObjectName(QStringLiteral("presetBackButton"));
    Theme::addScrollGutterAligned(layout, breadcrumb.widget);

    auto *body = new QVBoxLayout;
    body->setContentsMargins(0, 16, 0, 0);
    body->setSpacing(10);
    layout->addLayout(body, 1);
    const auto identity = makeDetailHeader(m_detailLayer);
    identity.widget->setObjectName(QStringLiteral("presetDetailHeader"));
    m_identityIcon = identity.icon;
    m_identityIcon->setObjectName(QStringLiteral("presetDetailIcon"));
    m_detailTitle = identity.title;
    m_detailTitle->setObjectName(QStringLiteral("presetDetailTitle"));
    m_presetMeta = identity.meta;
    m_presetMeta->setObjectName(QStringLiteral("presetMetaLabel"));
    Theme::addScrollGutterAligned(body, identity.widget);

    // 单独打开时保存名称和说明。内嵌到实例管理时由详情左栏提供编辑入口。
    m_saveDetailsButton = new QPushButton(QCoreApplication::translate("PresetManagePage", "保存"), identity.widget);
    m_saveDetailsButton->setObjectName(saveDetailsButtonName());
    m_saveDetailsButton->setAutoDefault(false);
    Theme::markButton(m_saveDetailsButton, Theme::ButtonKind::Neutral);
    identity.line->addWidget(m_saveDetailsButton);
    connect(m_backButton, &QPushButton::clicked, this, [this] {
        if (m_embeddedEditor) {
            // 编辑页收起后要回到预设列表；只关编辑器会把详情层留在屏幕上，
            // 而它右侧可能已经随着编辑器一起被收空了。
            m_embeddedEditor->reject();
            if (m_embeddedEditor == nullptr) showDetailLayer(false);
            return;
        }
        showDetailLayer(false);
    });
    connect(m_saveDetailsButton, &QPushButton::clicked, this, [this] {
        const QString id = currentPresetId();
        if (id.isEmpty()) return;
        emit detailsEdited(id, m_nameEdit->text(), m_descriptionEdit->text());
    });

    auto *columns = new QHBoxLayout;
    columns->setContentsMargins(0, 0, 0, 0);
    columns->setSpacing(kColumnSpacing);
    body->addLayout(columns, 1);

    m_detailNav = new QTreeWidget(m_detailLayer);
    m_detailNav->setObjectName(QStringLiteral("presetDetailNav"));
    m_detailNav->setHeaderHidden(true);
    m_detailNav->setIndentation(16);
    m_detailNav->setFrameShape(QFrame::NoFrame);
    m_detailNav->setStyleSheet(QStringLiteral("QTreeWidget { background: transparent; }"));
    m_detailNav->viewport()->setAutoFillBackground(false);
    m_detailNav->setMouseTracking(true);
    m_detailNav->setFont(Theme::textFont(m_detailNav->font(), Theme::TextRole::Body));
    m_detailNav->setSelectionMode(QAbstractItemView::SingleSelection);
    m_detailNav->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    auto *overview = detailNavItem(QCoreApplication::translate("PresetManagePage", "概览"), true);
    overview->setData(0, kDetailPageRole, 0);
    m_detailNav->addTopLevelItem(overview);
    auto *transfer = detailNavItem(tr("实例操作"), true);
    transfer->setFlags(Qt::ItemIsEnabled);
    m_detailNav->addTopLevelItem(transfer);
    auto *extract = detailNavItem(QCoreApplication::translate("PresetManagePage", "从实例提取"));
    auto *apply = detailNavItem(QCoreApplication::translate("PresetManagePage", "应用到实例"));
    extract->setData(0, kDetailPageRole, 1);
    apply->setData(0, kDetailPageRole, 2);
    transfer->addChildren({extract, apply});
    transfer->setExpanded(true);
    m_detailNav->setCurrentItem(overview);
    m_detailNav->setFixedWidth(InstanceSettingsDialog::fittedNavigationTreeWidth(m_detailNav));
    columns->addWidget(m_detailNav);
    // 右边：三页叠着一个栈（和实例设置页右栏那一个用法相同）。
    m_detailPages = new QStackedWidget(m_detailLayer);
    m_detailPages->setObjectName(QStringLiteral("presetDetailPages"));
    const auto makePage = [this](const std::function<void(QVBoxLayout *)> &fill) {
        auto *scroll = new Theme::GutterScrollArea(m_detailPages);
        scroll->setWidgetResizable(true);
        scroll->setFrameShape(QFrame::NoFrame);
        scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        auto *body = new QWidget(scroll);
        auto *bodyLayout = new QVBoxLayout(body);
        bodyLayout->setContentsMargins(0, 0, Theme::contentToScrollBarGap(), 18);
        bodyLayout->setSpacing(18);
        fill(bodyLayout);
        scroll->setWidget(body);
        return scroll;
    };
    m_detailPages->addWidget(makePage([this](QVBoxLayout *body) {
        m_detailOverviewLayout = body;
        body->addWidget(buildDetailsFields(body->parentWidget()));
        m_presetContentSection = buildPresetContentSection(body->parentWidget());
        body->addWidget(m_presetContentSection);
        body->addStretch(1);
    }));
    m_detailPages->addWidget(makePage([this](QVBoxLayout *body) {
        body->addWidget(buildCaptureSection(body->parentWidget()));
        body->addStretch(1);
    }));
    auto *applyPage = makePage([this](QVBoxLayout *body) {
        body->addWidget(buildApplySection(body->parentWidget()));
        body->addStretch(1);
    });
    m_detailPages->addWidget(applyPage);
    connect(m_detailPages, &QStackedWidget::currentChanged, this, [this, applyPage] {
        if (m_detailPages->currentWidget() != applyPage) showApplyStatus({});
    });
    columns->addWidget(m_detailPages, 1);
    connect(m_detailNav, &QTreeWidget::currentItemChanged, this,
            [this](QTreeWidgetItem *item, QTreeWidgetItem *previous) {
        if (!item) return;
        const QVariant section = item->data(0, kEditorSectionRole);
        const QVariant page = item->data(0, kDetailPageRole);
        if (section.isValid()) {
            if (m_embeddedEditor) m_embeddedEditor->selectSection(section.toInt());
            else emit editSectionRequested(currentPresetId(), section.toInt());
            if (m_embeddedEditor) return;
        } else if (page.isValid()) {
            if (m_embeddedEditor) m_embeddedEditor->reject();
            if (!m_embeddedEditor) {
                m_detailPages->setCurrentIndex(page.toInt());
                m_applyButton->setVisible(page.toInt() == 2);
                return;
            }
        }
        // 读取失败或用户取消离开时，左栏回到右侧仍在显示的标签。
        // ★ 这一下发**必须晚一拍**。`currentItemChanged` 是在树自己把"当前行"换过去
        // 的那条栈上发出来的，同一栈里再 `setCurrentItem(previous)` 是一次"改回原值"，
        // 而树那一刻记着的**还是旧值** —— 于是这一句等于空操作，用户的点击留在原地。
        // 症状就是 #332 报的那三条"点了没反应 / 退不出去"：取消离开之后左栏停在被点的
        // 那一行，再点同一行连信号都不发了（当前项没变）。
        // 排到下一轮事件循环再做，届时树记的已经是新值。
        //
        // NOTE: 收尾还要再核一次"用户没在这之间又点了别的行" —— 那样这一发就该作废，
        // 由新那一条自己的恢复逻辑接手。
        // NOTE: 记的是**行号**不是指针。这一拍之间左栏可能被整棵重建（`enableEditorTabs()`
        // 插进来那几组、`removeEmbeddedEditor()` 换回详情页），那时拿旧指针比
        // `currentItem()` 比的是已经释放过的内存。
        const auto rowOf = [](QTreeWidgetItem *target) {
            QTreeWidgetItem *parent = target != nullptr ? target->parent() : nullptr;
            QWidget *tree = parent != nullptr ? parent->treeWidget() : (target != nullptr ? target->treeWidget() : nullptr);
            if (target == nullptr || tree == nullptr) {
                return QPair<int, int>{-1, -1};
            }
            if (parent == nullptr) {
                return QPair<int, int>{-1, static_cast<QTreeWidget *>(tree)->indexOfTopLevelItem(target)};
            }
            return QPair<int, int>{static_cast<QTreeWidget *>(tree)->indexOfTopLevelItem(parent),
                                   parent->indexOfChild(target)};
        };
        const QPair<int, int> restoreRow = rowOf(previous);
        const QPair<int, int> rejectedRow = rowOf(item);
        // 先**当场**摆回去：绝大多数路上这一下就成（用户的点击之前，树记着的还是原值）。
        {
            const QSignalBlocker blocker(m_detailNav);
            m_detailNav->setCurrentItem(previous);
            if (m_detailNav->currentItem() == previous) {
                if (!m_embeddedEditor) {
                    const QVariant page = previous != nullptr ? previous->data(0, kDetailPageRole)
                                                              : QVariant();
                    m_detailPages->setCurrentIndex(page.isValid() ? page.toInt() : 0);
                }
                return;
            }
        }
        // 当场没摆回去（离开检查里有嵌套事件循环，那一圈把树的当前行落定了）⇒ 下一拍再做。
        const QPointer<PresetManagePage> guard(this);
        QTimer::singleShot(0, this, [guard, restoreRow, rejectedRow] {
            if (!guard || restoreRow.second < 0 || guard->m_detailNav == nullptr) {
                return;
            }
            const auto itemAt = [guard](const QPair<int, int> &row) -> QTreeWidgetItem * {
                if (row.second < 0) {
                    return nullptr;
                }
                QTreeWidgetItem *parent = row.first >= 0 ? guard->m_detailNav->topLevelItem(row.first)
                                                         : nullptr;
                if (row.first >= 0 && parent == nullptr) {
                    return nullptr;
                }
                return parent != nullptr ? parent->child(row.second)
                                        : guard->m_detailNav->topLevelItem(row.second);
            };
            QTreeWidgetItem *const restoreTo = itemAt(restoreRow);
            if (restoreTo == nullptr || guard->m_detailNav->currentItem() != itemAt(rejectedRow)) {
                return;
            }
            const QSignalBlocker blocker(guard->m_detailNav);
            guard->m_detailNav->setCurrentItem(restoreTo);
            // ★ 右栏**只在没有编辑器的时候**才跟着左栏走。编辑器还开着的时候右栏当前页
            // 就是编辑器本身（概览也摆在它里面），这里再 `setCurrentIndex(0)` 会把右栏
            // 从编辑器换回「详情概览」那一张普通页 —— 用户看到的是"左栏写着概览、右边
            // 忽然变回只读的预设内容"，而编辑器还在内存里挂着（下一次点左栏就是往一个
            // 不显示的栈里翻页，看着像点了没反应）。
            if (!guard->m_embeddedEditor) {
                const QVariant page = restoreTo->data(0, kDetailPageRole);
                guard->m_detailPages->setCurrentIndex(page.isValid() ? page.toInt() : 0);
            }
        });
    });
    connectRowActivation(m_detailNav, [](QTreeWidgetItem *item) {
        item->setExpanded(!item->isExpanded());
    }, [](const QTreeWidgetItem *item) { return item && item->childCount() > 0; });
    // 「概览」那一行再点一下 = 我要编辑这一份。`currentItemChanged` 在"已经停在概览上"
    // 时**不发**，而离开编辑器之后左栏正好就停在概览 —— 少了这一条，那一行点了没反应，
    // 用户只能先点别的节再点回来。
    connect(m_detailNav, &QTreeWidget::itemClicked, this,
            [this](QTreeWidgetItem *item, int) {
        if (item == nullptr || m_embeddedEditor != nullptr || m_detailNav->topLevelItemCount() == 0 ||
            item != m_detailNav->topLevelItem(0)) {
            return;
        }
        if (!item->data(0, kEditorSectionRole).isValid() || currentPresetId().isEmpty()) {
            return;
        }
        m_overviewEditorSuppressed = false;
        emit editSectionRequested(currentPresetId(), 0);
    });
    connect(m_applyButton, &QPushButton::clicked, this, [this] { requestApply(false); });
    m_layers->addWidget(m_detailLayer);
}

void PresetManagePage::enableEditorTabs() {
    m_saveDetailsButton->hide();
    m_nameEdit->hide();
    m_nameEdit->parentWidget()->hide();
    const auto titles = PresetEditorPage::sectionTitles();
    // 概览就是原来的「预设设置」页：名称、图标、启用部分和预设内容放在同一页，
    // 不再单列一条「预设设置」。
    if (auto *overview = m_detailNav->topLevelItem(0)) {
        overview->setData(0, kEditorSectionRole, 0);
        overview->setData(0, kDetailPageRole, QVariant());
    }
    auto *game = detailNavItem(tr("游戏设置"), true);
    auto *resources = detailNavItem(tr("内容管理"), true);
    game->setFlags(Qt::ItemIsEnabled);
    resources->setFlags(Qt::ItemIsEnabled);
    m_detailNav->insertTopLevelItems(1, {game, resources});
    for (int section = 1; section < titles.size(); ++section) {
        auto *item = detailNavItem(titles.at(section));
        item->setData(0, kEditorSectionRole, section);
        (section < 3 ? game : resources)->addChild(item);
    }
    game->setExpanded(true);
    resources->setExpanded(true);
    m_detailNav->setFixedWidth(InstanceSettingsDialog::fittedNavigationTreeWidth(m_detailNav));
    refreshActions();
}

void PresetManagePage::embedEditor(PresetEditorPage *editor) {
    m_embeddedEditor = editor;
    if (m_presetContentSection != nullptr) {
        m_sectionHeading->hide();
        m_sectionList->hide();
        editor->setOverviewExtra(m_presetContentSection);
    }
    m_detailPages->addWidget(editor);
    m_detailPages->setCurrentWidget(editor);
    m_applyButton->hide();
    editor->overviewRequested = [this] {
        m_detailNav->setCurrentItem(m_detailNav->topLevelItem(0));
    };
}

void PresetManagePage::removeEmbeddedEditor() {
    auto *editor = m_embeddedEditor;
    m_embeddedEditor = nullptr;
    // 这一位管的是"刚离开编辑器，别当场又开一份"（见 requestOverviewEditor()）。
    // 用户再点一行预设 / 点左栏某一节时会把它清掉。
    m_overviewEditorSuppressed = editor != nullptr;
    if (editor) {
        editor->overviewRequested = {};
        // ★ 先把编辑器手里那格**摘掉**，再挪回详情页。顺序反了就是一条野指针：
        // `setOverviewExtra(nullptr)` 是唯一的"我不再拥有它"的声明，而编辑器收尾前
        // 任何一次 `setDocument()`（保存回调、图标回来、`showProblem`）都会走
        // `rebuildPages()`，那里第一句就是"外面那格先收回来"——
        // 于是这一格又被挂回**正在被 deleteLater 的编辑器**上，编辑器一删它跟着没，
        // 而 `m_detailOverviewLayout` 还记着它。下一次刷详情就是往一块已经释放的
        // 控件上 addWidget（用户看到的是点一下「返回」就闪退）。
        editor->releaseOverviewExtra();
    }
    if (m_presetContentSection != nullptr && editor != nullptr &&
        editor->isAncestorOf(m_presetContentSection)) {
        m_presetContentSection->setParent(m_detailPages->widget(0));
    }
    if (m_presetContentSection != nullptr && editor != nullptr &&
        m_detailOverviewLayout != nullptr &&
        m_presetContentSection->parentWidget() == m_detailPages->widget(0)) {
        m_detailOverviewLayout->addWidget(m_presetContentSection);
        m_presetContentSection->show();
        m_sectionHeading->show();
        m_sectionList->show();
    }
    m_detailPages->removeWidget(editor);
    const QSignalBlocker blocker(m_detailNav);
    auto *active = m_detailNav->currentItem();
    if (!active || !active->data(0, kDetailPageRole).isValid()) {
        m_detailNav->setCurrentItem(m_detailNav->topLevelItem(0));
        active = m_detailNav->currentItem();
    }
    m_detailPages->setCurrentIndex(active->data(0, kDetailPageRole).toInt());
    m_applyButton->setVisible(m_detailPages->currentIndex() == 2);
}

/// 顶上那块"图标 + 名字 + 说明 + 一行小字"，和实例设置页那一排同一个位置、同一个配方：
/// 左边一格大图标，右边一整条名字框；小字（类别 / 段数）在框下面，平着写。
QWidget *PresetManagePage::buildDetailsFields(QWidget *parent) {
    auto *block = new QWidget(parent);
    auto *fields = new QVBoxLayout(block);
    fields->setContentsMargins(0, 0, 0, 0);
    fields->setSpacing(8);
    m_nameEdit = new QLineEdit(block);
    m_nameEdit->setObjectName(nameEditName());
    m_nameEdit->setPlaceholderText(QCoreApplication::translate("PresetManagePage", "预设名称"));
    InputSizing::shortValue(m_nameEdit, InputSizing::kNameChars, InputSizing::Script::Han);
    fields->addWidget(m_nameEdit);
    m_descriptionEdit = new QLineEdit(block);
    m_descriptionEdit->setObjectName(descriptionEditName());
    m_descriptionEdit->setPlaceholderText(QCoreApplication::translate("PresetManagePage", "说明（可选）"));
    InputSizing::longValue(m_descriptionEdit, QStringLiteral("预设说明：一两句话，长度不定"));  // i18n-ignore
    fields->addWidget(m_descriptionEdit);

    // Enter 也算「保存」（名字框里打完字顺手回车是最常见的动作）。
    connect(m_nameEdit, &QLineEdit::returnPressed, m_saveDetailsButton, &QPushButton::click);
    connect(m_descriptionEdit, &QLineEdit::returnPressed, m_saveDetailsButton,
            &QPushButton::click);
    return block;
}

/// 「预设内容」那一小节：段表 + 这一份的增删改（名字 / 说明在上面那块身份区里）。
QWidget *PresetManagePage::buildPresetContentSection(QWidget *parent) {
    QVBoxLayout *card = nullptr;
    auto *section = makePageSection(tr("预设内容"), parent, &card);
    m_sectionHeading = card->itemAt(0)->widget();

    m_sectionList = new QListWidget(section);
    m_sectionList->setObjectName(sectionListName());
    m_sectionList->setSelectionMode(QAbstractItemView::NoSelection);
    m_sectionList->setFocusPolicy(Qt::NoFocus);
    // 不套第二个白框、也不带自己的外框：这一份的段就摊在页面底色上
    // （实例设置页那一页的勾选组也没有白底）。
    m_sectionList->setFrameShape(QFrame::NoFrame);
    m_sectionList->setStyleSheet(QStringLiteral("QListWidget{background:transparent;border:none;}"));
    AutoHeight::install(m_sectionList, kSectionListHeight);  // 随段数撑开，由右侧分页那一条滚动
    card->addWidget(m_sectionList);

    // 这一份的增删改：**对选中那一份做什么**，所以长在这一份的页上（不是列表底下
    // 那一排 —— 列表那一层只有"新建"这一件对整份清单的事）。
    auto *actions = new QHBoxLayout;
    actions->setContentsMargins(0, 0, 0, 0);
    actions->setSpacing(8);
    m_duplicateButton = new QPushButton(QCoreApplication::translate("PresetManagePage", "复制"), section);
    m_duplicateButton->setObjectName(duplicateButtonName());
    m_duplicateButton->setAutoDefault(false);
    m_duplicateButton->setToolTip(QCoreApplication::translate("PresetManagePage", "复制预设及其文件。"));
    m_defaultButton = new QPushButton(QCoreApplication::translate("PresetManagePage", "设为默认"), section);
    m_defaultButton->setObjectName(defaultButtonName());
    m_defaultButton->setAutoDefault(false);
    m_defaultButton->setToolTip(QCoreApplication::translate("PresetManagePage", "安装实例时优先选择此项。"));
    m_deleteButton = new QPushButton(QCoreApplication::translate("PresetManagePage", "删除"), section);
    m_deleteButton->setObjectName(deleteButtonName());
    m_deleteButton->setAutoDefault(false);
    Theme::markButton(m_deleteButton, Theme::ButtonKind::Danger);
    m_deleteButton->setToolTip(
        QCoreApplication::translate("PresetManagePage", "同时删除此预设的目录；删除的内容将移至回收站，可从回收站还原。"));
    m_moveUpButton = new QPushButton(QCoreApplication::translate("PresetManagePage", "上移"), section);
    m_moveUpButton->setObjectName(moveUpButtonName());
    m_moveUpButton->setAutoDefault(false);
    m_moveDownButton = new QPushButton(QCoreApplication::translate("PresetManagePage", "下移"), section);
    m_moveDownButton->setObjectName(moveDownButtonName());
    m_moveDownButton->setAutoDefault(false);
    // 五颗平分这一行：实例设置页那几排按钮是平铺开的，不是挤在左边。
    for (QPushButton *button : {m_duplicateButton, m_defaultButton, m_moveUpButton,
                                m_moveDownButton, m_deleteButton}) {
        button->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
        actions->addWidget(button);
    }
    card->addLayout(actions);

    connect(m_duplicateButton, &QPushButton::clicked, this, [this] {
        const QString id = currentPresetId();
        if (!id.isEmpty()) emit duplicateRequested(id);
    });
    connect(m_deleteButton, &QPushButton::clicked, this, [this] {
        const QString id = currentPresetId();
        if (id.isEmpty()) return;
        if (!m_deleteArmed) {
            armDelete();
            return;
        }
        disarmDelete();
        emit deleteRequested(id);
    });
    connect(m_defaultButton, &QPushButton::clicked, this, [this] {
        const QString id = currentPresetId();
        if (id.isEmpty()) return;
        const auto *item = m_presetList->currentItem();
        const bool nowDefault = item != nullptr && item->data(0, kRoleDefault).toBool();
        emit defaultRequested(id, !nowDefault);
    });
    connect(m_moveUpButton, &QPushButton::clicked, this, [this] {
        const QString id = currentPresetId();
        if (!id.isEmpty()) emit moveRequested(id, -1);
    });
    connect(m_moveDownButton, &QPushButton::clicked, this, [this] {
        const QString id = currentPresetId();
        if (!id.isEmpty()) emit moveRequested(id, 1);
    });

    auto *editMods = new QPushButton(tr("编辑模组清单"), section);
    editMods->setObjectName(QStringLiteral("presetEditModsButton"));
    Theme::markButton(editMods, Theme::ButtonKind::Neutral);
    editMods->setVisible(false);
    card->addWidget(editMods, 0, Qt::AlignLeft);
    connect(editMods, &QPushButton::clicked, this, [this] {
        if (!currentPresetId().isEmpty()) emit editModsRequested(currentPresetId());
    });
    auto *editOptions = new QPushButton(tr("编辑游戏设置与按键"), section);
    editOptions->setObjectName(QStringLiteral("presetEditOptionsButton"));
    Theme::markButton(editOptions, Theme::ButtonKind::Neutral);
    editOptions->setVisible(false);
    card->addWidget(editOptions, 0, Qt::AlignLeft);
    connect(editOptions, &QPushButton::clicked, this, [this] {
        if (!currentPresetId().isEmpty()) emit editOptionsRequested(currentPresetId());
    });
    return section;
}

/// 「从实例提取」更新已选预设的勾选项。
QWidget *PresetManagePage::buildCaptureSection(QWidget *parent) {
    m_capturePanel = new PresetCapturePanel(false, parent);
    connect(m_capturePanel, &PresetCapturePanel::captureRequested, this,
            [this](const QString &instanceId, const CaptureChoice &choice) {
                const auto presetId = currentPresetId();
                if (!presetId.isEmpty() && !m_busy) emit captureRequested(presetId, instanceId, choice);
            });
    return m_capturePanel;
}

PresetCapturePanel::PresetCapturePanel(bool creating, QWidget *parent) : QWidget(parent) {
    using Bits = PresetManagePage;
    using Choice = PresetManagePage::CaptureChoice;

    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    QVBoxLayout *card = nullptr;
    auto *section = makePageSection(QCoreApplication::translate("PresetManagePage", "从实例提取"), this, &card);
    layout->addWidget(section);
    layout->addStretch(1);
    m_body = new QWidget(section);
    m_body->setObjectName(QStringLiteral("presetCaptureBody"));
    auto *captureLayout = new QVBoxLayout(m_body);
    captureLayout->setContentsMargins(0, 0, 0, 0);
    card->addWidget(m_body);

    m_grid = new QGridLayout;
    m_grid->setObjectName(QStringLiteral("presetCaptureGrid"));
    m_grid->setContentsMargins(0, 0, 0, 0);
    m_grid->setHorizontalSpacing(12);
    m_grid->setVerticalSpacing(6);
    auto addCheck = [this, section](int row, int column, const QString &text,
                                               const QString &tooltip, bool checked,
                                               bool Choice::*field, quint32 bit) {
        auto *box = new QCheckBox(text, section);
        box->setChecked(checked);
        box->setToolTip(tooltip);
        m_grid->addWidget(box, row, column);
        m_options.append({bit, box, field});
        connect(box, &QCheckBox::toggled, this, &PresetCapturePanel::refreshAction);
        return box;
    };
    m_grid->addWidget(new QLabel(QCoreApplication::translate("PresetManagePage", "游戏设置"), section), 0, 0);
    addCheck(0, 1, QCoreApplication::translate("PresetManagePage", "基础设置"),
             QCoreApplication::translate("PresetManagePage", "FOV、界面缩放、语言、音量、渲染距离等。"),
             true, &Choice::vanillaOptions, Bits::CaptureVanillaOptions);
    addCheck(0, 2, QCoreApplication::translate("PresetManagePage", "标准按键"),
             QCoreApplication::translate("PresetManagePage", "options.txt 中的 key_*。"),
             true, &Choice::vanillaKeys, Bits::CaptureVanillaKeys);
    m_grid->addWidget(new QLabel(QCoreApplication::translate("PresetManagePage", "服务器"), section), 1, 0);
    addCheck(1, 1, QCoreApplication::translate("PresetManagePage", "服务器列表"),
             QCoreApplication::translate("PresetManagePage", "servers.dat；追加到目标实例，已有地址不重复。"),
             true, &Choice::servers, Bits::CaptureServers);
    m_grid->addWidget(new QLabel(QCoreApplication::translate("PresetManagePage", "配置文件"), section), 2, 0);
    addCheck(2, 1, QStringLiteral("config/"),
             QCoreApplication::translate("PresetManagePage", "按「仅在缺失时复制」部署，不覆盖目标已有同名项。"),
             true, &Choice::config, Bits::CaptureConfig);
    addCheck(2, 2, QStringLiteral("defaultconfigs/"),
             QCoreApplication::translate("PresetManagePage", "新实例首次启动时，模组会据此生成配置。"), false,
             &Choice::defaultConfigs, Bits::CaptureDefaultConfigs);
    m_grid->addWidget(new QLabel(QCoreApplication::translate("PresetManagePage", "资源包 / 光影"), section), 3, 0);
    addCheck(3, 1, QCoreApplication::translate("PresetManagePage", "资源包"),
             QCoreApplication::translate("PresetManagePage", "resourcepacks/。文件通常较大，默认排除。"), false,
             &Choice::resourcePacks, Bits::CaptureResourcePacks);
    addCheck(3, 2, QCoreApplication::translate("PresetManagePage", "光影包"),
             QCoreApplication::translate("PresetManagePage", "shaderpacks/。文件通常较大，默认排除。"), false, &Choice::shaderPacks, Bits::CaptureShaderPacks);
    m_grid->addWidget(new QLabel(QStringLiteral("MaLiLib"), section), 4, 0);
    addCheck(4, 1, QCoreApplication::translate("PresetManagePage", "热键"),
             QCoreApplication::translate("PresetManagePage", "按结构识别此类配置，每个模组一段；默认仅收集已绑定的热键。"),
             true, &Choice::malilib, Bits::CaptureMalilib);
    addCheck(4, 2, QCoreApplication::translate("PresetManagePage", "同时收集值"),
             QCoreApplication::translate("PresetManagePage", "包含开关和其他设置。"),
             false, &Choice::malilibValues, Bits::CaptureMalilibValues);
    m_grid->addWidget(new QLabel(QCoreApplication::translate("PresetManagePage", "数据包"), section), 5, 0);
    addCheck(5, 1, QCoreApplication::translate("PresetManagePage", "存档数据包"),
             QCoreApplication::translate("PresetManagePage", "saves/<世界>/datapacks/；目标实例无该存档时先记为「待应用」。"),
             false, &Choice::dataPacks, Bits::CaptureDataPacks);
    addCheck(6, 1, QCoreApplication::translate("PresetManagePage", "模组"),
             QCoreApplication::translate("PresetManagePage", "识别实例中已启用模组的下载来源。"),
             creating, &Choice::mods, Bits::CaptureMods);
    m_grid->setColumnStretch(3, 1);
    captureLayout->addLayout(m_grid);

    auto *row = new QHBoxLayout;
    row->setSpacing(8);
    row->addWidget(new QLabel(QCoreApplication::translate("PresetManagePage", "来源实例"), section));
    m_instances = new InstanceChoiceCombo(section);
    m_instances->setObjectName(Bits::captureInstanceComboName());
    m_instances->setMinimumWidth(220);
    row->addWidget(m_instances, 1);
    captureLayout->addLayout(row);

    m_submit = new QPushButton(creating
        ? QCoreApplication::translate("PresetController", "提取为新预设")
        : QCoreApplication::translate("PresetManagePage", "更新当前预设"), section);
    m_submit->setObjectName(Bits::captureButtonName());
    m_submit->setAutoDefault(false);
    if (!creating)
        m_submit->setToolTip(QCoreApplication::translate("PresetManagePage", "提取的内容会替换现有预设中的同名部分，其他部分保留。"));
    Theme::markButton(m_submit, Theme::ButtonKind::Accent);
    captureLayout->addWidget(m_submit, 0, Qt::AlignLeft);

    connect(m_instances, &QComboBox::currentIndexChanged, this, &PresetCapturePanel::refreshAction);
    connect(m_submit, &QPushButton::clicked, this, [this] {
        if (m_submit->isEnabled()) emit captureRequested(instanceId(), choice());
    });
    refreshAction();
}

void PresetCapturePanel::setInstances(const QList<PresetManagePage::InstanceItem> &instances, const QString &selectId) {
    PresetManagePage::fillInstances(m_instances, instances, selectId);
    refreshAction();
}

QString PresetCapturePanel::instanceId() const {
    return PresetManagePage::comboInstanceId(m_instances);
}

void PresetCapturePanel::setAvailability(quint32 mask) {
    for (const auto &option : m_options) {
        const bool allowed = (mask & option.bit) != 0;
        option.box->setVisible(allowed);
        if (!allowed) option.box->setChecked(false);
    }
    for (int row = 0; row < m_grid->rowCount(); ++row) {
        if (auto *label = m_grid->itemAtPosition(row, 0); label && label->widget()) {
            const auto visible = [this, row](int col) {
                const auto *item = m_grid->itemAtPosition(row, col);
                return item && item->widget() && !item->widget()->isHidden();
            };
            label->widget()->setVisible(visible(1) || visible(2));
        }
    }
    m_body->setVisible(mask != 0);
    refreshAction();
}

PresetManagePage::CaptureChoice PresetCapturePanel::choice() const {
    PresetManagePage::CaptureChoice result;
    for (const auto &option : m_options) result.*(option.field) = option.box->isChecked();
    result.malilibValues = result.malilib && result.malilibValues;
    return result;
}

void PresetCapturePanel::refreshAction() {
    if (!m_submit) return;
    const auto selected = choice();
    for (const auto &option : m_options) {
        if (option.field == &PresetManagePage::CaptureChoice::malilibValues)
            option.box->setEnabled(selected.malilib);
    }
    m_submit->setEnabled(!instanceId().isEmpty() && !selected.isEmpty());
}

/// 「应用到实例」那一小节：先选目标实例、再看一眼计划、最后按底下那颗「应用」。
QWidget *PresetManagePage::buildApplySection(QWidget *parent) {
    QVBoxLayout *card = nullptr;
    auto *section = makePageSection(tr("应用到实例"), parent, &card);

    auto *applyRow = new QHBoxLayout;
    applyRow->setContentsMargins(0, 0, 0, 0);
    applyRow->setSpacing(8);
    applyRow->addWidget(new QLabel(QCoreApplication::translate("PresetManagePage", "目标实例"), section));
    m_applyInstanceCombo = new InstanceChoiceCombo(section);
    m_applyInstanceCombo->setObjectName(applyInstanceComboName());
    m_applyInstanceCombo->setMinimumWidth(220);
    applyRow->addWidget(m_applyInstanceCombo, 1);
    m_previewButton = new QPushButton(QCoreApplication::translate("PresetManagePage", "预览计划"), section);
    m_previewButton->setObjectName(previewButtonName());
    m_previewButton->setAutoDefault(false);
    m_previewButton->setToolTip(
        QCoreApplication::translate("PresetManagePage", "查看更改和冲突，不写入实例。"));
    Theme::markButton(m_previewButton, Theme::ButtonKind::Neutral);
    applyRow->addWidget(m_previewButton);
    auto *reportButton = new QPushButton(tr("执行报告"), section);
    reportButton->setObjectName(QStringLiteral("presetExecutionReportButton"));
    Theme::markButton(reportButton, Theme::ButtonKind::Neutral);
    applyRow->addWidget(reportButton);
    m_resumeButton = new QPushButton(tr("继续未完成"), section);
    m_resumeButton->setObjectName(QStringLiteral("presetResumeButton"));
    Theme::markButton(m_resumeButton, Theme::ButtonKind::Neutral);
    m_resumeButton->setAutoDefault(false);
    applyRow->addWidget(m_resumeButton);
    applyRow->addStretch(1);
    m_applyButton = new QPushButton(QCoreApplication::translate("PresetManagePage", "应用"), section);
    m_applyButton->setObjectName(applyButtonName());
    m_applyButton->setAutoDefault(false);
    Theme::markButton(m_applyButton, Theme::ButtonKind::Primary);
    m_applyButton->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    m_applyButton->hide();
    applyRow->addWidget(m_applyButton);
    card->addLayout(applyRow);
    m_applySections = new QWidget(section);
    m_applySections->setObjectName(QStringLiteral("presetApplySections"));
    auto *scopeLayout = new QVBoxLayout(m_applySections);
    scopeLayout->setContentsMargins(0, 0, 0, 0);
    scopeLayout->addWidget(new QLabel(tr("本次应用内容"), m_applySections));
    m_applySectionChoices = new QGridLayout;
    scopeLayout->addLayout(m_applySectionChoices);
    m_applyModKeys = new QCheckBox(tr("尝试应用模组按键"), m_applySections);
    m_applyModKeys->setObjectName(QStringLiteral("presetApplyModKeys"));
    m_applyModKeys->setToolTip(tr("将模组按键写入目标实例。对应模组支持这些键位时才会生效。"));
    m_applyModKeys->hide();
    scopeLayout->addWidget(m_applyModKeys);
    connect(m_applyModKeys, &QCheckBox::toggled, this, [this] {
        clearPlan();
        emit applySectionsChanged();
    });
    card->addWidget(m_applySections);
    m_applySections->hide();
    m_applyStatus = new QLabel(section);
    m_applyStatus->setObjectName(QStringLiteral("presetApplyStatus"));
    m_applyStatus->setTextFormat(Qt::PlainText);
    m_applyStatus->setTextInteractionFlags(Qt::TextSelectableByMouse);
    applyHintStyle(m_applyStatus);
    m_applyStatus->hide();
    card->addWidget(m_applyStatus);
    m_applyBlocker = new QLabel(section);
    m_applyBlocker->setObjectName(QStringLiteral("presetApplyBlocker"));
    applyHintStyle(m_applyBlocker);
    card->addWidget(m_applyBlocker);
    connect(m_previewButton, &QPushButton::clicked, this, [this] {
        if (m_planLoading) {
            emit previewCancelRequested();
            return;
        }
        const QString presetId = currentPresetId();
        const QString instanceId = comboInstanceId(m_applyInstanceCombo);
        if (presetId.isEmpty() || instanceId.isEmpty()) return;
        clearPlan();
        emit planRequested(presetId, instanceId);
    });
    // 换实例 / 换预设都会让上一份计划作废（计划是"对着那个实例那一刻"算出来的）。
    connect(m_applyInstanceCombo, &QComboBox::currentIndexChanged, this, [this] {
        clearPlan();
        emit applyTargetChanged(comboInstanceId(m_applyInstanceCombo));
        refreshActions();
    });
    connect(reportButton, &QPushButton::clicked, this, [this] {
        if (!m_busy) emit executionReportRequested(currentPresetId(), comboInstanceId(m_applyInstanceCombo));
    });
    connect(m_resumeButton, &QPushButton::clicked, this, [this] { requestApply(true); });
    m_planList = new QListWidget(section);
    m_planList->setObjectName(planListName());
    m_planList->setSelectionMode(QAbstractItemView::NoSelection);
    m_planList->setFocusPolicy(Qt::NoFocus);
    AutoHeight::install(m_planList, kPlanListHeight);  // 下限给加载态留位置
    card->addWidget(m_planList);

    m_planHint = new QLabel(section);
    applyHintStyle(m_planHint);
    card->addWidget(m_planHint);
    return section;
}

/// 在两层之间翻。`detail` 真 = 进"这一份预设"那一层（列表收起来），假 = 回列表。
/// 没有选中一份可动手的预设时**进不去**（组头、读不回来的、空列表都按回列表处理）。
void PresetManagePage::showDetailLayer(bool detail) {
    if (m_layers == nullptr || m_detailLayer == nullptr || m_listLayer == nullptr) {
        return;
    }
    if (detail && !selectionValid()) {
        detail = false;
    }
    if (detail && m_detailTitle != nullptr) {
        // 标题要的是**那份预设自己的名字**（行文字尾巴上可能挂着「（默认）」）。
        QString name;
        const QString id = currentPresetId();
        QString iconPath;
        for (const PresetItem &preset : m_presets) {
            if (preset.id == id) {
                name = preset.name;
                iconPath = preset.iconPath;
                break;
            }
        }
        if (name.isEmpty()) {
            const auto *item = m_presetList->currentItem();
            name = item != nullptr ? item->text(0) : QString();
        }
        m_detailTitle->setText(name);
        if (m_identityIcon != nullptr) {
            m_identityIcon->setPixmap(presetCover(id, iconPath, m_identityIcon->width()));
        }
    }
    auto *next = detail ? m_detailLayer : m_listLayer;
    if (next == m_layers->currentWidget()) return;
    if (!detail) showApplyStatus({});
    // 回列表 = 用户明确离开了这一份 ⇒ 下次再进来该照常开概览编辑器。
    if (!detail) m_overviewEditorSuppressed = false;
    emit detailVisibilityChanged(detail);
    m_layers->setCurrentWidget(next);
    if (detail) requestOverviewEditor();
}

void PresetManagePage::requestOverviewEditor() {
    // 刚离开编辑器 ⇒ 这一下**不自动再开一份**。
    //
    // 没有这一条的症状就是 #332 报的那个"退不出去"：离开编辑器之后控制器会刷一次列表，
    // 刷完那条 `presetSelected` 一路走到 `showPreset()`，而它结尾就是这一句 —— 于是
    // 用户按「返回 / 不保存」的同一瞬间又开了一份新的概览编辑器，看起来像"按了没反应"，
    // 再按一次又开一份。想继续编辑的用户点一下那一行预设（或左栏「概览」）就能再打开，
    // 那两个入口会把这个标志清掉。
    if (m_overviewEditorSuppressed) {
        return;
    }
    const QString id = m_currentId;
    const auto ready = [this, id] {
        if (m_layers->currentWidget() != m_detailLayer || m_embeddedEditor ||
            !m_detailsAvailable || id.isEmpty() || id != m_currentId || id != currentPresetId()) {
            return false;
        }
        const auto *current = m_detailNav->currentItem();
        return current && current == m_detailNav->topLevelItem(0) &&
               current->data(0, kEditorSectionRole).isValid();
    };
    if (!ready()) return;
    // 等详情页先排版，再建概览编辑器。列表预读时仍允许切换选中的预设。
    QTimer::singleShot(0, this, [this, id, ready] {
        if (ready()) emit editSectionRequested(id, 0);
    });
}

// ---------------------------------------------------------------------------
// 外面灌进来的值
// ---------------------------------------------------------------------------

void PresetManagePage::setPresets(const QList<PresetItem> &presets,
                                  const QList<BrokenItem> &broken, const QString &selectId) {
    m_presets = presets;
    m_broken = broken;
    rebuildPresetList(selectId, false);
    m_currentId = currentPresetId();
}

void PresetManagePage::rebuildPresetList(const QString &selectId, bool emitSelection) {
    const QString previousId = m_currentId;
    const QString keep = selectId.isEmpty() ? m_currentId : selectId;
    const QString query = m_searchEdit->text().trimmed();
    m_fillingList = true;
    m_presetList->clear();

    // 先按类别分桶。桶与桶之间按 `setCategories()` 给的那个次序摆（和外面那四类
    // + 旧版 / 综合 / 草稿的固定次序一致），不认识的钥匙排在后面、按第一次出现的次序
    // —— 页面不认识钥匙背后的意思，它只负责"同一类的摆在一起"。
    QHash<QString, QList<const PresetItem *>> buckets;
    QStringList keys;
    for (const PresetItem &preset : m_presets) {
        if (!buckets.contains(preset.categoryKey)) {
            buckets.insert(preset.categoryKey, {});
            keys.append(preset.categoryKey);
        }
        buckets[preset.categoryKey].append(&preset);
    }
    QStringList ordered;
    for (const QString &key : m_groupOrder) {
        if (buckets.contains(key)) ordered.append(key);
    }
    for (const QString &key : keys) {
        if (!ordered.contains(key)) ordered.append(key);
    }

    auto makeGroup = [this](const QString &key, const QString &text) {
        auto *group = new QTreeWidgetItem(m_presetList);
        group->setText(0, text);
        // 筛选与默认项按类别键查找，组名可以随界面语言变化。
        group->setData(0, MainWindowUI::groupIdRole(), key);
        group->setFlags(Qt::ItemIsEnabled);
        group->setFirstColumnSpanned(true);
        return group;
    };

    for (const QString &key : ordered) {
        QString text = m_groupText.value(key);
        if (text.isEmpty() && !buckets.value(key).isEmpty()) {
            text = buckets.value(key).first()->categoryText;
        }
        if (text.isEmpty()) text = key;
        auto *group = makeGroup(key, text);
        for (const PresetItem *preset : buckets.value(key)) {
            auto *item = new QTreeWidgetItem(group);
            QString label = preset->name;
            if (preset->isDefault) {
                label = QCoreApplication::translate("PresetManagePage", "%1（默认）").arg(label);
            }
            item->setText(0, label);
            item->setData(0, kRoleId, preset->id);
            item->setData(0, kRoleBroken, false);
            item->setData(0, kRoleDefault, preset->isDefault);
            item->setData(0, kRoleSearchText,
                          preset->name + QLatin1Char(' ') + preset->description);
            item->setData(0, ListRowDelegate::CoverRole, QIcon(presetCover(preset->id, preset->iconPath, 48)));
            item->setData(0, ListRowDelegate::MetaRole, preset->categoryText.isEmpty() ? text : preset->categoryText);
            QString tip = preset->description;
            if (!preset->categoryText.isEmpty()) {
                if (!tip.isEmpty()) tip += QLatin1Char('\n');
                tip += QCoreApplication::translate("PresetManagePage", "类别：%1").arg(preset->categoryText);
            }
            if (!preset->updatedText.isEmpty()) {
                if (!tip.isEmpty()) tip += QLatin1Char('\n');
                tip += preset->updatedText;
            }
            tip += QCoreApplication::translate("PresetManagePage", "\n%1 段").arg(preset->sectionCount);
            item->setToolTip(0, tip);
        }
    }

    // 读不回来的那几份：它们没写类别，硬塞进某一类里等于替它们猜一个身份 —— 所以单开
    // 一组摆在最后。照样列出来但不可选：用户至少知道"它还在，只是读不动"。
    // 这一组**不跟着搜索走**（它们没有可信的名字可比），和原先"在全部那一档里一直露着"
    // 是同一条规矩。
    if (!m_broken.isEmpty()) {
        auto *group = makeGroup(brokenGroupKey(), tr("无法读取"));
        for (const BrokenItem &one : m_broken) {
            auto *item = new QTreeWidgetItem(group);
            QString name = one.id;
            if (name.size() > 12) name = name.left(12) + QStringLiteral("…");
            item->setText(0, TextMarks::warning(QCoreApplication::translate("PresetManagePage", "读取失败：%1").arg(name)));
            item->setData(0, kRoleId, one.id);
            item->setData(0, kRoleBroken, true);
            item->setFlags(Qt::NoItemFlags);
            item->setToolTip(0, one.reason);
        }
    }

    // 筛选：只藏行，不重新建行（一遍一遍重建会把滚动位置和展开状态一起丢掉）。
    // 两道条件是**且**的关系：搜索词管行、类别 chip 管组（实例页那边也是这个分工）。
    const QString categoryKey = m_categoryFilterKey;
    for (int g = 0; g < m_presetList->topLevelItemCount(); ++g) {
        auto *group = m_presetList->topLevelItem(g);
        if (group->data(0, MainWindowUI::groupIdRole()).toString() == brokenGroupKey()) {
            // 这一组不跟着搜索走（它们没有可信的名字可比）；但点了某一类之后它也不该
            // 再露着 —— 它没有类别，谈不上"属于这一类"。
            group->setHidden(!categoryKey.isEmpty());
            continue;
        }
        const bool groupMatches = categoryKey.isEmpty() ||
                                  group->data(0, MainWindowUI::groupIdRole()).toString() == categoryKey;
        int visible = 0;
        for (int i = 0; i < group->childCount(); ++i) {
            auto *child = group->child(i);
            const bool match = groupMatches &&
                               (query.isEmpty() ||
                                child->data(0, kRoleSearchText)
                                    .toString()
                                    .contains(query, Qt::CaseInsensitive));
            child->setHidden(!match);
            if (match) ++visible;
        }
        group->setHidden(visible == 0);
    }

    // 选中的那一份不在列表里（或者被搜索藏掉了）就退回第一条看得见的。
    QTreeWidgetItem *target = nullptr;
    QTreeWidgetItem *first = nullptr;
    for (int g = 0; g < m_presetList->topLevelItemCount() && target == nullptr; ++g) {
        auto *group = m_presetList->topLevelItem(g);
        if (group->isHidden()) continue;
        group->setExpanded(true);
        for (int i = 0; i < group->childCount(); ++i) {
            auto *child = group->child(i);
            if (child->isHidden() || itemIsBroken(child)) continue;
            if (first == nullptr) first = child;
            if (child->data(0, kRoleId).toString() == keep) {
                target = child;
                break;
            }
        }
    }
    m_presetList->setCurrentItem(target != nullptr ? target : first);
    m_fillingList = false;

    // 「没有符合筛选条件的预设」那一句：筛空了才露（和实例页那一句同一个位置和说法）。
    if (m_noMatchLabel != nullptr) {
        int visibleRows = 0;
        for (int g = 0; g < m_presetList->topLevelItemCount(); ++g) {
            const auto *group = m_presetList->topLevelItem(g);
            if (group->isHidden()) continue;
            for (int i = 0; i < group->childCount(); ++i) {
                if (!group->child(i)->isHidden()) ++visibleRows;
            }
        }
        m_noMatchLabel->setText(m_presets.isEmpty() ? tr("暂无预设")
                                                    : tr("无符合筛选条件的预设"));
        m_noMatchLabel->setVisible(visibleRows == 0);
    }

    if (currentPresetId().isEmpty()) {
        m_currentId.clear();
        m_nameEdit->clear();
        m_descriptionEdit->clear();
        m_presetMeta->clear();
        m_sectionList->clear();
        m_presetMeta->setText(m_presets.isEmpty()
            ? tr("尚无预设")
            : tr("未找到匹配的预设"));
    }
    refreshActions();

    // 正停在细节那一层时被外面刷新了一下（删掉一份 / 改了名）：选中的那一份没了就退回
    // 列表，还在就把标题换成它的新名字。
    if (m_layers != nullptr && m_layers->currentWidget() == m_detailLayer) {
        showDetailLayer(true);
    }

    // 用户自己换了搜索词：新选中的那一份要跟着刷新右栏（外面靠这个信号知道"现在看的是谁"）。
    const QString nowId = currentPresetId();
    if (emitSelection && nowId != previousId) {
        m_currentId = nowId;
        clearPlan();
        emit presetSelected(nowId);
    }
}

void PresetManagePage::setCategories(const QList<CategoryOption> &categories) {
    m_categoryOptions = categories;
    // 分组次序与组名：空钥匙 = 「全部」那一项，它不是一组。
    m_groupOrder.clear();
    m_groupText.clear();
    for (const CategoryOption &option : categories) {
        if (option.key.isEmpty()) continue;
        m_groupOrder.append(option.key);
        m_groupText.insert(option.key, option.text);
    }

    // 类别 chip 摆在搜索框左边。空钥匙对应「全部」。
    rebuildCategoryChips();

    // 组名换了（或者第一次来）⇒ 组头跟着换一遍。没数据时什么都不用建。
    if (!m_presets.isEmpty() || !m_broken.isEmpty()) {
        rebuildPresetList(m_currentId, false);
    }
}

/// 类别 chip 按 `setCategories()` 的次序重摆一遍。每颗一个 `clicked` → 换成"只亮这一颗"。
/// 摆之前记住现在亮着哪一颗：外面重复调 `setCategories()` 时不该把用户的筛选重置掉。
void PresetManagePage::rebuildCategoryChips() {
    if (m_chipRow == nullptr) {
        return;
    }
    // 先看一遍外面给的那张表里有没有**空钥匙**那一项（「全部」）：没有就补一颗，
    // 否则点了某一类之后就没有路回"看全部"了。
    QStringList keys;
    QStringList texts;
    bool hasAll = false;
    for (const CategoryOption &option : m_categoryOptions) {
        if (option.key.isEmpty()) hasAll = true;
        keys.append(option.key);
        texts.append(option.text);
    }
    if (!hasAll) {
        keys.prepend(QString());
        texts.prepend(tr("全部"));
    }

    for (auto *chip : m_categoryChips) {
        m_chipRow->removeWidget(chip);
        delete chip;
    }
    m_categoryChips.clear();
    m_categoryChipKeys.clear();

    if (!keys.contains(m_categoryFilterKey)) {
        m_categoryFilterKey.clear();
    }
    // 亮着哪一颗由 `syncCategoryChips()` 一处说了算（摆的时候、点的时候都走它）。
    for (int i = 0; i < keys.size(); ++i) {
        auto *chip = new QPushButton(texts.at(i), m_chipRow->parentWidget());
        chip->setObjectName(categoryChipName(keys.at(i)));
        chip->setCheckable(true);
        chip->setAutoDefault(false);
        // chip 那一档（24 px 高、圆角、勾上是实底主题色）—— 和实例页那一排
        // **同一个出处** `Theme::markChipButton()`，两页的筛子长得一样靠的就是它。
        Theme::markChipButton(chip);
        m_chipRow->addWidget(chip);
        m_categoryChips.append(chip);
        m_categoryChipKeys.append(keys.at(i));
        const int index = i;
        connect(chip, &QPushButton::clicked, this, [this, index] {
            if (index >= m_categoryChipKeys.size()) {
                return;
            }
            const QString key = m_categoryChipKeys.at(index);
            // 一颗一颗都是开关（和实例页那四颗同一种手感）：
            //   点没亮的某类 = 只看这一类（别类自动灭）；
            //   再点亮的这一类 = 摘掉这一类，回到「全部」；
            //   点「全部」= 直接清掉筛选。
            if (key.isEmpty() || key == m_categoryFilterKey) {
                m_categoryFilterKey.clear();
            } else {
                m_categoryFilterKey = key;
            }
            syncCategoryChips();
            rebuildPresetList(QString(), true);
        });
    }
    syncCategoryChips();
}

/// 亮不亮只看 `m_categoryFilterKey` 一处：「全部」那一颗在筛选钥匙为空时亮，
/// 别的恰好在钥匙对上时亮。
void PresetManagePage::syncCategoryChips() {
    for (int i = 0; i < m_categoryChips.size(); ++i) {
        const QString key = m_categoryChipKeys.at(i);
        m_categoryChips.at(i)->setChecked(key.isEmpty() ? m_categoryFilterKey.isEmpty()
                                                        : key == m_categoryFilterKey);
    }
}

void PresetManagePage::setCaptureAvailability(quint32 mask) {
    m_capturePanel->setAvailability(mask);
}

void PresetManagePage::showPreset(const QString &id, const QString &name,
                                  const QString &description, const QString &categoryText,
                                  const QList<SectionItem> &sections) {
    m_detailsAvailable = true;
    if (m_currentId != id) {
        // 换了另一份：抑制作废（用户看的是新的一份，该照常开概览）。
        m_overviewEditorSuppressed = false;
    }
    m_currentId = id;
    LoadingState::finish(m_sectionList);
    m_nameEdit->setText(name);
    m_nameEdit->setCursorPosition(0);
    m_descriptionEdit->setText(description);
    m_descriptionEdit->setCursorPosition(0);
    m_nameEdit->parentWidget()->setVisible(!m_nameEdit->isHidden() || !description.isEmpty());
    // 细节那一层顶上的标题就是这一份的名字（外面改了名之后这一发跟着换）。
    if (m_detailTitle != nullptr) {
        m_detailTitle->setText(name);
    }

    QStringList parts;
    if (!categoryText.isEmpty()) {
        parts.append(QCoreApplication::translate("PresetManagePage", "类别：%1").arg(categoryText));
    }
    parts.append(QCoreApplication::translate("PresetManagePage", "%1 段").arg(sections.size()));
    m_presetMeta->setText(parts.join(QStringLiteral(" / ")));

    m_sectionList->clear();
    const auto previousScope = selectedApplySections();
    const bool keepScope = m_applySectionsPreset == id;
    QSet<QString> oldScopeIds;
    while (auto *entry = m_applySectionChoices->takeAt(0)) {
        oldScopeIds.insert(entry->widget()->property("sectionId").toString());
        delete entry->widget();
        delete entry;
    }
    m_applySectionsPreset = id;
    m_modKeySections.clear();
    if (sections.isEmpty()) {
        auto *item = new QListWidgetItem(tr("暂无内容"),
                                         m_sectionList);
        item->setFlags(Qt::NoItemFlags);
    } else {
        for (const SectionItem &section : sections) {
            const QString title = section.title.isEmpty() ? section.kindText : section.title;
            QString text = QCoreApplication::translate("PresetManagePage", "%1 / %2 / %3 项")
                               .arg(title, section.modeText)
                               .arg(section.itemCount);
            if (!section.summary.isEmpty()) {
                text = QCoreApplication::translate("PresetManagePage", "%1（%2）").arg(text, section.summary);
            }
            auto *item = new QListWidgetItem(text, m_sectionList);
            item->setToolTip(QCoreApplication::translate("PresetManagePage", "%1（%2）").arg(title, section.kindText));
            if (!section.applicable || section.id.isEmpty()) continue;
            if (section.hasModKeyBindings) m_modKeySections.append(section.id);
            auto *check = new QCheckBox(title, m_applySections);
            check->setToolTip(text);
            check->setProperty("sectionId", section.id);
            check->setChecked(!keepScope || !oldScopeIds.contains(section.id) || previousScope.contains(section.id));
            const int index = m_applySectionChoices->count();
            m_applySectionChoices->addWidget(check, index / 3, index % 3);
            connect(check, &QCheckBox::toggled, this, [this] {
                clearPlan();
                emit applySectionsChanged();
            });
        }
    }
    if (!keepScope || m_modKeySections.isEmpty()) {
        const QSignalBlocker blocker(m_applyModKeys);
        m_applyModKeys->setChecked(false);
    }
    m_applyModKeys->setVisible(!m_modKeySections.isEmpty());
    m_applySections->setVisible(m_applySectionChoices->count() > 0);
    clearPlan();
    refreshActions();
    requestOverviewEditor();
}

void PresetManagePage::fillInstances(QComboBox *combo, const QList<InstanceItem> &instances,
                                     const QString &selectId) {
    const QString keep = selectId.isEmpty() ? comboInstanceId(combo) : selectId;
    const QSignalBlocker blocker(combo);
    combo->clear();
    int selectRow = -1;
    for (const InstanceItem &instance : instances) {
        QString text = instance.name;
        if (instance.running) {
            text = QCoreApplication::translate("PresetManagePage", "%1（正在运行）").arg(text);
        }
        combo->addItem(text, instance.id);
        combo->setItemData(combo->count() - 1, instance.searchText,
                           PresetManagePage::instanceSearchRole());
        if (instance.id == keep) {
            selectRow = combo->count() - 1;
        }
    }
    if (selectRow < 0 && combo->count() > 0) {
        selectRow = 0;
    }
    if (selectRow >= 0) {
        combo->setCurrentIndex(selectRow);
    }
}

QString PresetManagePage::captureInstanceId() const {
    return m_capturePanel->instanceId();
}

void PresetManagePage::setInstances(const QList<InstanceItem> &instances,
                                    const QString &selectId) {
    m_capturePanel->setInstances(instances, selectId);
    fillInstances(m_applyInstanceCombo, instances, selectId);
    // The same instance id may now refer to another game root or run state.
    clearPlan();
    emit applyTargetChanged(selectedApplyInstanceId());
    refreshCaptureEnabled();
    refreshActions();
}

void PresetManagePage::setPlanLoading(bool loading) {
    if (m_planLoading == loading) return;
    m_planLoading = loading;
    clearPlan();
    m_previewButton->setText(loading ? tr("取消预览") : tr("预览计划"));
    m_previewButton->setToolTip(loading ? tr("取消本次预览，不会修改实例。")
        : tr("预览将改动的段落与条目；此步骤不写入文件。"));
    // 计划那一格还空着：整格盖加载态（和上面预设详情同一个组件），底下那行提示不再写状态字。
    if (loading) LoadingState::begin(m_planList, tr("正在读取实例并生成计划…"));
    else LoadingState::finish(m_planList);
    refreshActions();
}

void PresetManagePage::showPlan(const PlanView &plan) {
    showApplyStatus({});
    setPlanLoading(false);
    m_planList->clear();
    m_planCanApply = plan.canApply;
    m_planNeedsConfirm = plan.needsConfirm;
    m_planReplaceConfirmed = plan.replaceConfirmed;
    disarmApply();

    if (!plan.ok) {
        auto *item = new QListWidgetItem(
            plan.problem.isEmpty() ? QCoreApplication::translate("PresetManagePage", "无法计算本次要执行的步骤。") : plan.problem,
            m_planList);
        item->setFlags(Qt::NoItemFlags);
        m_planHint->setText(QString());
        m_applyButton->setText(QCoreApplication::translate("PresetManagePage", "应用"));
        refreshActions();
        return;
    }

    for (const PlanLine &line : plan.rows) {
        auto *item = new QListWidgetItem(line.risky ? TextMarks::warning(line.text) : line.text,
                                         m_planList);
        item->setFlags(Qt::NoItemFlags);
    }
    for (const QString &conflict : plan.keyConflicts) {
        auto *item = new QListWidgetItem(TextMarks::warning(QCoreApplication::translate("PresetManagePage", "键位冲突：%1").arg(conflict)),
                                         m_planList);
        item->setFlags(Qt::NoItemFlags);
    }

    QString hint = plan.summary;
    if (!plan.blockedReason.isEmpty()) {
        hint = plan.blockedReason;
    } else if (plan.needsConfirm) {
        hint = QCoreApplication::translate("PresetManagePage", "预设包含覆盖操作。选择「应用」后需要再次确认。");
    } else if (!plan.canApply) {
        hint = QCoreApplication::translate("PresetManagePage", "本次无可应用的内容。");
    }
    m_planHint->setText(hint);
    m_applyButton->setText(QCoreApplication::translate("PresetManagePage", "应用"));
    refreshActions();
}

void PresetManagePage::showApplyResult(const ApplyView &result) {
    showApplyStatus({});
    m_planList->clear();
    m_planCanApply = false;
    m_planNeedsConfirm = false;
    m_planReplaceConfirmed = false;
    disarmApply();

    if (result.needsConfirm) {
        auto *item = new QListWidgetItem(QCoreApplication::translate("PresetManagePage", "尚未确认覆盖。再次选择「应用」将执行覆盖。"),
                                         m_planList);
        item->setFlags(Qt::NoItemFlags);
        m_planHint->setText(QCoreApplication::translate("PresetManagePage", "选择「应用」确认覆盖。覆盖前会创建备份。"));
        m_planCanApply = true;
        m_planNeedsConfirm = true;
        m_applyButton->setText(QCoreApplication::translate("PresetManagePage", "应用"));
        refreshActions();
        return;
    }

    if (!result.problem.isEmpty()) {
        const QString head = result.lines.isEmpty()
                                 ? result.problem
                                 : QCoreApplication::translate("PresetManagePage", "%1：%2").arg(result.problem,
                                                                result.lines.first());
        auto *item = new QListWidgetItem(head, m_planList);
        item->setFlags(Qt::NoItemFlags);
    }
    for (const QString &line : result.lines) {
        auto *item = new QListWidgetItem(line, m_planList);
        item->setFlags(Qt::NoItemFlags);
    }
    if (!result.backupDir.isEmpty()) {
        auto *item = new QListWidgetItem(QCoreApplication::translate("PresetManagePage", "备份：%1").arg(result.backupDir),
                                         m_planList);
        item->setFlags(Qt::NoItemFlags);
        item->setToolTip(QCoreApplication::translate("PresetManagePage", "还原时将此预设中的文件按原路径复制回实例目录。"));
    }
    m_planHint->setText(result.ok ? QCoreApplication::translate("PresetManagePage", "应用完成。")
                                  : QCoreApplication::translate("PresetManagePage", "应用未全部完成，请查看上方未完成的段。"));
    m_applyButton->setText(QCoreApplication::translate("PresetManagePage", "应用"));
    refreshActions();
}

void PresetManagePage::showStatus(const QString &text) {
    m_statusLabel->setStyleSheet({});
    m_statusLabel->setText(text);
    m_statusLabel->setVisible(!text.isEmpty());
}

void PresetManagePage::showApplyStatus(const QString &text, bool error) {
    m_applyStatus->setStyleSheet(error
        ? QStringLiteral("color: %1; font-weight: 600;").arg(Theme::errorTextColor(palette()).name())
        : QString());
    m_applyStatus->setText(text);
    m_applyStatus->setVisible(!text.isEmpty());
}

void PresetManagePage::showError(const QString &text) {
    showStatus(text);
    m_statusLabel->setStyleSheet(QStringLiteral("color: %1; font-weight: 600;")
                                     .arg(Theme::errorTextColor(palette()).name()));
}

void PresetManagePage::showNameError(const QString &text) {
    showError(text);
    m_nameEdit->setFocus(Qt::OtherFocusReason);
}

void PresetManagePage::clearPlan() {
    showApplyStatus({});
    m_planList->clear();
    m_planHint->clear();
    m_planCanApply = false;
    m_planNeedsConfirm = false;
    m_planReplaceConfirmed = false;
    disarmApply();
    m_applyButton->setText(QCoreApplication::translate("PresetManagePage", "应用"));
    refreshActions();
}

// ---------------------------------------------------------------------------
// 状态
// ---------------------------------------------------------------------------

void PresetManagePage::showPresetLoading(const QString &id) {
    m_detailsAvailable = false;
    m_currentId = id;
    m_nameEdit->clear();
    m_descriptionEdit->clear();
    if (m_nameEdit->isHidden()) m_nameEdit->parentWidget()->hide();
    m_sectionList->clear();
    m_presetMeta->clear();  // 读取中只看正中那一个加载态，这行不再重复一遍
    LoadingState::begin(m_sectionList, tr("正在读取预设…"));
    clearPlan();
    for (const auto &name : {QStringLiteral("presetEditModsButton"), QStringLiteral("presetEditOptionsButton")})
        if (auto *button = findChild<QPushButton *>(name)) button->hide();
    refreshActions();
}

void PresetManagePage::showPresetReadError(const QString &reason) {
    m_detailsAvailable = false;
    m_presetMeta->setText(tr("无法读取预设内容"));
    // 原因和「重试」就摆在内容那一格上（重试 = 原样再选一次这一份，控制器重新读盘）。
    LoadingState::fail(m_sectionList, tr("无法读取此预设：%1").arg(reason),
                       [this] { emit presetSelected(m_currentId); });
    refreshActions();
}

void PresetManagePage::setBusy(bool busy) {
    m_busy = busy;
    refreshActions();
    refreshCaptureEnabled();
}

QString PresetManagePage::currentPresetId() const {
    const auto *item = m_presetList->currentItem();
    if (item == nullptr || itemIsBroken(item) || itemIsGroup(item)) {
        return QString();
    }
    return item->data(0, kRoleId).toString();
}

QString PresetManagePage::selectedApplyInstanceId() const {
    return comboInstanceId(m_applyInstanceCombo);
}

QStringList PresetManagePage::selectedApplySections() const {
    QStringList result;
    for (int i = 0; i < m_applySectionChoices->count(); ++i) {
        const auto *check = static_cast<QCheckBox *>(m_applySectionChoices->itemAt(i)->widget());
        if (check->isChecked()) result.append(check->property("sectionId").toString());
    }
    return result;
}

bool PresetManagePage::applyModKeyBindings() const {
    return !m_applyModKeys->isHidden() && m_applyModKeys->isChecked();
}

PresetManagePage::CaptureChoice PresetManagePage::captureChoice() const {
    return m_capturePanel->choice();
}

void PresetManagePage::refreshActions() {
    const bool valid = selectionValid();
    const bool editable = valid && !m_busy && m_detailsAvailable;
    const bool draft = currentPresetId().startsWith(QStringLiteral("draft:"));
    for (const auto &name : {QStringLiteral("presetEditModsButton"), QStringLiteral("presetEditOptionsButton")})
        if (auto *button = findChild<QPushButton *>(name)) button->setEnabled(editable);

    if (m_newButton) m_newButton->setEnabled(!m_busy);
    m_duplicateButton->setEnabled(editable && !draft);
    m_deleteButton->setEnabled(editable);
    // 「设为默认」只对**四类**有意义（默认项现在每类各一个）。综合预设（好几类拼的）、
    // 旧版混合预设、草稿都没有"这一类"可言 —— 按钮灰着并说明原因，别让它看起来像能用。
    // 判据不用在这儿认识那四个名字：`setCategories()` 灌进来时 `filterOnly = false` 的
    // 那几项就是四类（「全部 / 旧版 / 综合预设 / 草稿」都标着 filterOnly）。
    m_defaultButton->setEnabled(editable && !draft && defaultAppliesToSelection());
    m_defaultButton->setToolTip(defaultAppliesToSelection() || !valid
                                    ? QString()
                                    : QCoreApplication::translate("PresetManagePage", "综合预设和旧版混合预设不设默认：默认只对四类预设生效。"));
    m_saveDetailsButton->setEnabled(editable && !m_saveDetailsButton->isHidden());
    for (QTreeWidgetItemIterator it(m_detailNav); *it; ++it) {
        auto *item = *it;
        if (item->data(0, kEditorSectionRole).isValid()) {
            item->setFlags(editable ? Qt::ItemIsEnabled | Qt::ItemIsSelectable : Qt::NoItemFlags);
        }
    }
    m_nameEdit->setEnabled(editable);
    m_descriptionEdit->setEnabled(editable);

    m_presetList->setEnabled(true);

    // 上移 / 下移：能挪的判据是"同一个组里还有前一份 / 后一份"。跨组挪没有意义 ——
    // 列表按类别分组，挪到别组去屏幕上什么都不会变。
    m_moveUpButton->setEnabled(editable && !draft && siblingPreset(-1) != nullptr);
    m_moveDownButton->setEnabled(editable && !draft && siblingPreset(1) != nullptr);

    const auto *item = m_presetList->currentItem();
    const bool isDefault = item != nullptr && item->data(0, kRoleDefault).toBool();
    m_defaultButton->setText(isDefault ? QCoreApplication::translate("PresetManagePage", "取消默认")
                                       : QCoreApplication::translate("PresetManagePage", "设为默认"));

    if (!m_deleteArmed) {
        m_deleteButton->setText(QCoreApplication::translate("PresetManagePage", "删除"));
    }

    const auto scope = selectedApplySections();
    const bool hasApplyScope = !scope.isEmpty();
    m_applySections->setEnabled(editable);
    m_applyModKeys->setEnabled(std::any_of(m_modKeySections.cbegin(), m_modKeySections.cend(),
                                         [&scope](const QString &id) { return scope.contains(id); }));
    m_previewButton->setEnabled(!draft && (m_planLoading || (editable && hasApplyScope && !selectedApplyInstanceId().isEmpty())));
    m_applyButton->setEnabled(editable && !draft && hasApplyScope && !m_planLoading &&
                              m_planCanApply && !selectedApplyInstanceId().isEmpty());
    m_resumeButton->setEnabled(m_applyButton->isEnabled());
    if (!m_applyButton->isEnabled() && m_armedApplyButton) disarmApply();
    QString blocker;
    if (!m_applyButton->isEnabled()) {
        blocker = m_busy ? tr("正在处理，暂时不能应用。")
                 : !m_detailsAvailable ? tr("请选择一个预设。")
                 : !hasApplyScope && m_applySectionChoices->count() > 0 ? tr("请选择本次要应用的内容。")
                 : !m_planCanApply ? tr("请先预览计划，并确认没有阻塞项。")
                 : tr("当前预设不可应用。");
    }
    m_applyButton->setToolTip(blocker);
    m_resumeButton->setToolTip(blocker);
    m_applyBlocker->setText(blocker);
    m_applyBlocker->setVisible(!blocker.isEmpty());
    if (!m_armedApplyButton) {
        m_applyButton->setText(QCoreApplication::translate("PresetManagePage", "应用"));
    }

    refreshCaptureEnabled();
}

void PresetManagePage::refreshCaptureEnabled() {
    if (m_capturePanel) m_capturePanel->setEnabled(!m_busy && m_detailsAvailable &&
                                                   !currentPresetId().isEmpty());
}

void PresetManagePage::armDelete() {
    m_deleteArmed = true;
    m_deleteButton->setText(QCoreApplication::translate("PresetManagePage", "再次选择以确认删除"));
    const int token = ++m_deleteToken;
    QTimer::singleShot(4000, this, [this, token] {
        if (token == m_deleteToken && m_deleteArmed) {
            disarmDelete();
        }
    });
}

void PresetManagePage::disarmDelete() {
    m_deleteArmed = false;
    m_deleteToken++;
    m_deleteButton->setText(QCoreApplication::translate("PresetManagePage", "删除"));
}

void PresetManagePage::requestApply(bool resume) {
    auto *button = resume ? m_resumeButton : m_applyButton;
    if (!button->isEnabled()) return;
    const QString presetId = currentPresetId();
    const QString instanceId = selectedApplyInstanceId();
    if (presetId.isEmpty() || instanceId.isEmpty()) return;

    if ((resume || m_planNeedsConfirm) && m_armedApplyButton != button) {
        armApply(button);
        return;
    }
    const bool confirmed = m_planNeedsConfirm || m_planReplaceConfirmed;
    disarmApply();
    if (resume) emit resumeRequested(presetId, instanceId, confirmed);
    else emit applyRequested(presetId, instanceId, confirmed);
}

void PresetManagePage::armApply(QPushButton *button) {
    disarmApply();
    m_armedApplyButton = button;
    button->setText(button == m_resumeButton ? tr("再次选择以继续未完成的操作") : tr("再次选择以确认覆盖"));
    const int token = m_applyToken;
    QTimer::singleShot(4000, this, [this, token] {
        if (token == m_applyToken) disarmApply();
    });
}

void PresetManagePage::disarmApply() {
    m_armedApplyButton = nullptr;
    ++m_applyToken;
    m_applyButton->setText(tr("应用"));
    m_resumeButton->setText(tr("继续未完成"));
}

// ---------------------------------------------------------------------------
// 列表
// ---------------------------------------------------------------------------

void PresetManagePage::onCurrentPresetChanged(QTreeWidgetItem *current,
                                              QTreeWidgetItem *previous) {
    Q_UNUSED(previous);
    if (m_fillingList) {
        return;
    }
    refreshActions();
    // 组头不可选中（见 buildUi），所以走到这儿的一定是组里那一行；真为空 / 读不回来 /
    // 组头时按"什么都没选"处理 —— 右边那一栏跟着清空，不给拿组头当代替品的机会。
    if (current == nullptr || itemIsBroken(current) || itemIsGroup(current)) {
        m_currentId.clear();
        m_nameEdit->clear();
        m_descriptionEdit->clear();
        m_sectionList->clear();
        m_presetMeta->setText(tr("未选择预设"));
        clearPlan();
        refreshActions();
        // 细节那一层是"某一份的页"：没有可动手的那一份就退回列表（不留一张空页）。
        showDetailLayer(false);
        emit presetSelected(QString());
        return;
    }
    const QString id = current->data(0, kRoleId).toString();
    m_currentId = id;
    clearPlan();
    emit presetSelected(id);
}

bool PresetManagePage::selectionValid() const {
    const auto *item = m_presetList->currentItem();
    return item != nullptr && !itemIsBroken(item) && !itemIsGroup(item);
}

bool PresetManagePage::defaultAppliesToSelection() const {
    const auto *item = m_presetList->currentItem();
    if (item == nullptr || item->parent() == nullptr || itemIsBroken(item) || itemIsGroup(item)) {
        return false;
    }
    const QString groupKey = item->parent()->data(0, MainWindowUI::groupIdRole()).toString();
    for (const CategoryOption &option : m_categoryOptions) {
        if (option.filterOnly || option.key.isEmpty()) {
            continue;
        }
        if (option.key == groupKey) {
            return true;
        }
    }
    return false;
}

QTreeWidgetItem *PresetManagePage::siblingPreset(int delta) const {
    const auto *item = m_presetList->currentItem();
    if (item == nullptr || item->parent() == nullptr) return nullptr;
    auto *parent = item->parent();
    for (int i = parent->indexOfChild(const_cast<QTreeWidgetItem *>(item)) + delta;
         i >= 0 && i < parent->childCount(); i += delta) {
        auto *candidate = parent->child(i);
        if (!candidate->isHidden() && !itemIsBroken(candidate)) return candidate;
    }
    return nullptr;
}

QString PresetManagePage::comboInstanceId(const QComboBox *combo) {
    if (combo == nullptr || combo->currentIndex() < 0) {
        return QString();
    }
    return combo->currentData().toString();
}
