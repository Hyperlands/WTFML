/**
 * @file PresetInstancePicker.cpp
 * @brief 预设编辑器的实例内容选择器。
 */

#include "PresetInstancePicker.hpp"
#include "MainWindowPageLayout.hpp"
#include "ListRowDelegate.hpp"
#include "Theme.hpp"
#include "VersionIcons.hpp"

#include <QComboBox>
#include <QDialogButtonBox>
#include <QFutureWatcher>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QPixmap>
#include <QPushButton>
#include <QVBoxLayout>
#include <utility>

PresetInstancePicker::PresetInstancePicker(QList<Instance> instances, Loader loader,
                                           const QString &title, const QString &searchPlaceholder,
                                           QWidget *parent)
    : QDialog(parent), m_loader(std::move(loader)) {
    setWindowTitle(title);
    resize(720, 540);
    setProperty("wtfmlPromptWidth", 560);
    auto *layout = new QVBoxLayout(this);
    auto *heading = new QLabel(title, this);
    heading->setFont(Theme::textFont(heading->font(), Theme::TextRole::Heading));
    layout->addWidget(heading);

    auto *top = new QHBoxLayout;
    m_instances = new QComboBox(this);
    for (const Instance &instance : instances) m_instances->addItem(instance.name, instance.id);
    m_instances->setMinimumWidth(220);
    top->addWidget(new QLabel(tr("实例"), this));
    top->addWidget(m_instances, 1);
    layout->addLayout(top);

    m_search = MainWindowPageLayout::makeSearchEdit(this, QString(), searchPlaceholder);
    layout->addWidget(m_search);

    m_list = new QListWidget(this);
    m_list->setFrameShape(QFrame::NoFrame);
    m_list->viewport()->setAutoFillBackground(false);
    ListRowDelegate::install(m_list)->setInlineRowActions(false);
    m_list->setSelectionMode(QAbstractItemView::MultiSelection);
    m_list->setProperty("wtfmlSelectionChecks", true);
    m_list->setIconSize(QSize(32, 32));
    m_list->setUniformItemSizes(true);
    m_list->setMinimumHeight(230);
    layout->addWidget(m_list, 1);

    m_empty = new QLabel(tr("没有可添加的内容。"), this);
    m_empty->setAlignment(Qt::AlignCenter);
    m_empty->setTextFormat(Qt::PlainText);
    m_empty->setWordWrap(true);
    layout->addWidget(m_empty);

    auto *buttons = new QDialogButtonBox(this);
    Theme::markButton(buttons->addButton(tr("取消"), QDialogButtonBox::RejectRole), Theme::ButtonKind::Accent);
    m_add = buttons->addButton(tr("添加选中"), QDialogButtonBox::AcceptRole);
    Theme::markButton(m_add, Theme::ButtonKind::Primary);
    layout->addWidget(buttons);

    connect(m_instances, &QComboBox::currentIndexChanged, this, [this] { reload(); });
    connect(m_search, &QLineEdit::textChanged, this, [this] { applyFilter(); });
    connect(m_list, &QListWidget::itemDoubleClicked, this, [this](QListWidgetItem *item) {
        if (item->flags().testFlag(Qt::ItemIsSelectable) && !selectedItems().isEmpty()) accept();
    });
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    connect(m_add, &QPushButton::clicked, this, &QDialog::accept);
    connect(m_list, &QListWidget::itemSelectionChanged, this, [this] {
        m_add->setEnabled(!selectedItems().isEmpty());
    });
    reload();
}

PresetInstancePicker::~PresetInstancePicker() {
    if (m_watcher) m_watcher->cancel();
}

void PresetInstancePicker::reload() {
    const auto generation = ++m_generation;
    if (m_watcher) m_watcher->cancel();
    m_watcher = nullptr;
    m_list->clear();
    m_list->hide();
    m_add->setEnabled(false);
    m_problem.clear();
    const QString instanceId = m_instances->currentData().toString();
    m_empty->show();
    m_loading = m_loader && !instanceId.isEmpty();
    if (!m_loading) {
        m_empty->setText(tr("没有可添加的内容。"));
        return;
    }
    m_empty->setText(tr("正在读取实例内容…"));
    auto *watcher = m_watcher = new QFutureWatcher<LoadResult>(this);
    connect(watcher, &QFutureWatcher<LoadResult>::resultsReadyAt, this,
            [this, watcher, generation](int first, int end) {
                if (generation != m_generation) return;
                for (int i = first; i < end; ++i) showItems(watcher->resultAt(i));
            });
    connect(watcher, &QFutureWatcher<LoadResult>::finished, this, [this, watcher, generation] {
        watcher->deleteLater();
        if (generation == m_generation) {
            m_watcher = nullptr;
            if (m_loading) showItems({});
        }
    });
    watcher->setFuture(m_loader(instanceId));
}

void PresetInstancePicker::showItems(const LoadResult &result) {
    m_loading = false;
    m_problem = result.problem;
    if (result.firstRow < 0) {
        m_list->clear();
        for (const Item &item : result.items) updateRow(new QListWidgetItem(m_list), item);
    } else {
        for (int i = 0; i < result.items.size(); ++i) {
            if (auto *row = m_list->item(result.firstRow + i)) updateRow(row, result.items.at(i));
        }
    }
    applyFilter();
}

void PresetInstancePicker::updateRow(QListWidgetItem *row, const Item &item) {
    row->setText(item.name);
    row->setData(Qt::UserRole, QVariant::fromValue(item));
    row->setData(ListRowDelegate::SubtitleRole, item.subtitle);
    row->setToolTip(item.subtitle.isEmpty() ? item.name : item.name + QLatin1Char('\n') + item.subtitle);
    row->setFlags(row->flags().setFlag(Qt::ItemIsSelectable, item.selectable));
    if (!item.icon.isNull()) {
        row->setIcon(QPixmap::fromImage(item.icon));
    } else if (row->icon().isNull()) {
        row->setIcon(VersionIcons::puzzleMark(24, palette().color(QPalette::PlaceholderText)));
    }
}

void PresetInstancePicker::applyFilter() {
    const QString needle = m_search->text().trimmed();
    if (m_loading) return;
    bool anyVisible = false;
    for (int row = 0; row < m_list->count(); ++row) {
        auto *item = m_list->item(row);
        const bool match = needle.isEmpty() || item->text().contains(needle, Qt::CaseInsensitive) ||
                           item->data(ListRowDelegate::SubtitleRole).toString().contains(needle, Qt::CaseInsensitive);
        item->setHidden(!match);
        if (!match) item->setSelected(false);
        anyVisible |= match;
    }
    m_list->setVisible(anyVisible);
    m_empty->setText(m_problem.isEmpty() ? tr("没有可添加的内容。") : m_problem);
    m_empty->setVisible(!anyVisible || !m_problem.isEmpty());
}

QList<PresetInstancePicker::Item> PresetInstancePicker::selectedItems() const {
    QList<Item> result;
    for (QListWidgetItem *row : m_list->selectedItems()) {
        if (!row->isHidden() && row->flags().testFlag(Qt::ItemIsSelectable))
            result.append(row->data(Qt::UserRole).value<Item>());
    }
    return result;
}
