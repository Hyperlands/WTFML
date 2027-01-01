/**
 * @file UpgradeReportDialog.cpp
 * @brief 见头文件：只摆控件、只转发；分组与筛选一律走 `operations/UpgradeReport`。
 */

#include "UpgradeReportDialog.hpp"
#include "MainWindowPageLayout.hpp"

#include "RowActivation.hpp"
#include "Theme.hpp"

#include <QCheckBox>
#include <QComboBox>
#include <QFont>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QMouseEvent>
#include <QPushButton>
#include <QStyledItemDelegate>
#include <QTextLayout>
#include <QTextOption>
#include <QTreeWidget>
#include <QTreeWidgetItem>
#include <QVBoxLayout>
#include <QtMath>

#include <utility>

namespace {

class ReportTree final : public QTreeWidget {
public:
    explicit ReportTree(QWidget *parent) : QTreeWidget(parent) {
        connect(header(), &QHeaderView::sectionResized, this, [this] { scheduleDelayedItemsLayout(); });
    }

protected:
    void mousePressEvent(QMouseEvent *event) override {
        // 只让左键手势进入列表的点击处理。
        if (event->button() == Qt::LeftButton) QTreeWidget::mousePressEvent(event);
    }
};

class ReportRowDelegate final : public QStyledItemDelegate {
public:
    explicit ReportRowDelegate(QTreeWidget *tree) : QStyledItemDelegate(tree), m_tree(tree) {}

    QSize sizeHint(const QStyleOptionViewItem &option, const QModelIndex &index) const override {
        QSize size = QStyledItemDelegate::sizeHint(option, index);
        if (!index.parent().isValid()) return size;

        QStyleOptionViewItem cell(option);
        initStyleOption(&cell, index);
        const int margin = m_tree->style()->pixelMetric(QStyle::PM_FocusFrameHMargin, &cell, m_tree) + 1;
        const int indentation = index.column() == 0 ? 2 * m_tree->indentation() : 0;
        const int width = qMax(1, m_tree->columnWidth(index.column()) - indentation - 2 * margin);
        QString wrapped = cell.text;
        wrapped.replace(QLatin1String("\r\n"), QLatin1String("\n"));
        wrapped.replace(QLatin1Char('\n'), QChar::LineSeparator);
        QTextLayout layout(wrapped, cell.font);
        QTextOption textOption;
        textOption.setWrapMode(QTextOption::WrapAtWordBoundaryOrAnywhere);
        layout.setTextOption(textOption);
        const qreal leading = qMax<qreal>(0.0, QFontMetricsF(cell.font).leading());
        qreal textHeight = 0.0;
        layout.beginLayout();
        for (int lineIndex = 0;; ++lineIndex) {
            QTextLine line = layout.createLine();
            if (!line.isValid()) break;
            line.setLineWidth(width);
            if (lineIndex > 0) textHeight += leading;
            textHeight += line.height();
        }
        layout.endLayout();
        const int height = qCeil(textHeight);
        size.setHeight(qMax(size.height(), height + 2 * margin));
        return size;
    }

private:
    QTreeWidget *m_tree;
};

}  // namespace

QString UpgradeReportDialog::searchName() { return QStringLiteral("upgradeReportSearch"); }
QString UpgradeReportDialog::bucketFilterName() { return QStringLiteral("upgradeReportBucket"); }
QString UpgradeReportDialog::showCompatibleName() {
    return QStringLiteral("upgradeReportShowCompatible");
}
QString UpgradeReportDialog::treeName() { return QStringLiteral("upgradeReportTree"); }
QString UpgradeReportDialog::summaryName() { return QStringLiteral("upgradeReportSummary"); }

UpgradeReportDialog::UpgradeReportDialog(QWidget *parent) : ChromeDialog(parent, true) {
    setObjectName(QStringLiteral("upgradeReportDialog"));
    setWindowTitle(tr("兼容性报告"));
    resize(720, 520);
    auto *root = new QVBoxLayout(body());
    root->setContentsMargins(16, 14, 16, 14);
    root->setSpacing(10);

    auto *tools = new QHBoxLayout;
    m_search = MainWindowPageLayout::makeSearchEdit(this, searchName(), tr("搜索模组、版本或依据"));
    m_bucket = new QComboBox(this);
    m_bucket->setObjectName(bucketFilterName());
    m_bucket->addItem(tr("全部"), -1);
    for (const UpgradeReport::Bucket bucket : UpgradeReport::buckets()) {
        m_bucket->addItem(UpgradeReport::bucketTitle(bucket), int(bucket));
    }
    m_showCompatible = new QCheckBox(tr("显示可直接使用的项目"), this);
    m_showCompatible->setObjectName(showCompatibleName());
    m_showCompatible->setChecked(false);
    tools->addWidget(m_search, 1);
    tools->addWidget(m_bucket);
    tools->addWidget(m_showCompatible);
    root->addLayout(tools);

    m_tree = new ReportTree(this);
    m_tree->setObjectName(treeName());
    m_tree->setHeaderLabels({tr("项目"), tr("建议与依据")});
    m_tree->setRootIsDecorated(true);
    m_tree->setFrameShape(QFrame::NoFrame);  // 不描框：列表那块淡底自己就是边界
    m_tree->header()->setSectionResizeMode(QHeaderView::Stretch);
    m_tree->setWordWrap(true);
    m_tree->setTextElideMode(Qt::ElideNone);
    m_tree->setItemDelegate(new ReportRowDelegate(m_tree));
    // 报告组头即时展开，避开自绘动画在展开信号中再次切换节点的路径（#253）。
    m_tree->setAnimated(false);
    const auto isGroup = [](QTreeWidgetItem *item) {
        return item != nullptr && item->parent() == nullptr && item->childCount() > 0;
    };
    connectRowActivation(m_tree, [this, isGroup](QTreeWidgetItem *item) {
        if (isGroup(item)) {
            m_tree->setCurrentItem(item);
            item->setExpanded(!item->isExpanded());
        }
    }, isGroup);
    root->addWidget(m_tree, 1);

    m_summary = new QLabel(this);
    m_summary->setObjectName(summaryName());
    m_summary->setWordWrap(true);
    root->addWidget(m_summary);

    auto *close = new QPushButton(tr("关闭"), this);
    close->setAutoDefault(false);
    Theme::markButton(close, Theme::ButtonKind::Neutral);
    root->addWidget(close, 0, Qt::AlignRight);
    connect(close, &QPushButton::clicked, this, &QDialog::accept);

    connect(m_search, &QLineEdit::textChanged, this, [this](const QString &) { refresh(); });
    connect(m_bucket, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
            [this](int) { refresh(); });
    connect(m_showCompatible, &QCheckBox::toggled, this, [this](bool) { refresh(); });

    refresh();
}

void UpgradeReportDialog::setRows(QList<UpgradeReport::Row> rows) {
    m_rows = std::move(rows);
    refresh();
}

void UpgradeReportDialog::refresh() {
    const int only = m_bucket->currentData().toInt();
    const bool hasOnly = only >= 0;
    const UpgradeReport::Bucket bucket = hasOnly ? UpgradeReport::Bucket(only)
                                                  : UpgradeReport::Bucket::Compatible;
    const bool searching = !m_search->text().trimmed().isEmpty();
    // 主动搜索或选择分组时直接展示命中项，避免用户还得额外勾选和展开。
    m_showCompatible->setEnabled(!hasOnly && !searching);
    const QList<UpgradeReport::Row> visible = UpgradeReport::filtered(
        m_rows, m_search->text(), hasOnly, bucket, m_showCompatible->isChecked() || searching || hasOnly);
    const auto counts = UpgradeReport::counts(visible);

    m_tree->clear();
    for (const UpgradeReport::Bucket group : UpgradeReport::buckets()) {
        if (!counts.value(group)) continue;
        auto *header = new QTreeWidgetItem(m_tree);
        header->setText(0, QStringLiteral("%1 (%2)")
                              .arg(UpgradeReport::bucketTitle(group))
                              .arg(counts.value(group)));
        QFont font = header->font(0);
        font.setBold(true);
        header->setFont(0, font);
        header->setFirstColumnSpanned(true);
        header->setExpanded(hasOnly || searching || !UpgradeReport::foldedByDefault(group));
        for (const UpgradeReport::Row &row : visible) {
            if (row.bucket != group) {
                continue;
            }
            auto *item = new QTreeWidgetItem(header);
            item->setText(0, row.name);
            item->setText(1, row.detail);
            item->setToolTip(0, row.name.toHtmlEscaped());
            item->setToolTip(1, row.detail.toHtmlEscaped());
        }
    }

    const auto all = UpgradeReport::counts(m_rows);
    const int unresolved = UpgradeReport::unresolvedRequired(m_rows);
    const auto overview = tr("可直接使用 %1 项，建议替换 %2 项。")
                              .arg(all.value(UpgradeReport::Bucket::Compatible))
                              .arg(all.value(UpgradeReport::Bucket::Replaceable));
    const auto remaining = unresolved > 0 ? tr("尚有 %1 项必要内容需处理。").arg(unresolved)
                                          : tr("必要内容均已明确处理。");
    const auto summary = overview + QLatin1Char(' ') + remaining;
    m_summary->setText(visible.isEmpty() && (searching || hasOnly)
                           ? tr("没有符合筛选条件的项目。") + QLatin1Char(' ') + summary
                           : summary);
}

