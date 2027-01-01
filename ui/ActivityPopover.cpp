/**
 * @file ActivityPopover.cpp
 * @brief 任务中心浮动面板（见 .hpp）。
 */
#include "ActivityPopover.hpp"
#include <QCoreApplication>

#include "TaskProgressBar.hpp"
#include "TaskVisuals.hpp"
#include "Theme.hpp"
#include "VersionIcons.hpp"

#include <QApplication>
#include <QGraphicsDropShadowEffect>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPushButton>
#include <QScrollArea>
#include <QTimer>
#include <QVBoxLayout>

#include <algorithm>

namespace {

using TaskCenter::Item;
using TaskCenter::State;

constexpr int kPadding = 14;
constexpr int kGapToAnchor = 8;

bool isCurrent(State s) { return s == State::Running || s == State::WaitingUser || s == State::Paused; }
bool isFinished(State s) {
    return s == State::Succeeded || s == State::Failed || s == State::Cancelled || s == State::Interrupted;
}

QLabel *textLabel(const QString &text, QWidget *parent, Theme::TextRole role, const QColor &ink,
                  bool bold = false) {
    auto *label = new QLabel(text, parent);
    QFont f = Theme::textFont(label->font(), role);
    f.setBold(bold);
    label->setFont(f);
    QPalette p = label->palette();
    p.setColor(QPalette::WindowText, ink);
    label->setPalette(p);
    label->setTextFormat(Qt::PlainText);
    return label;
}

/// 一直在变的一行：单行（换行并成空格）、超长省略号收尾（全文进悬停提示）、行高钉死一行字、数字等宽。
/// 内容怎么换，这一行占的地方都不变 —— 面板按内容高度贴在锚点上方，行高一变整块就上下跳。
void steadyLine(QLabel *label, const QString &text, int width) {
    Theme::tabularDigits(label);
    QString one = text;
    one.replace(QLatin1Char('\n'), QLatin1Char(' '));
    const QFontMetrics fm(label->font());
    label->setText(fm.elidedText(one, Qt::ElideRight, width));
    label->setToolTip(label->text() != one ? one : QString());
    label->setFixedHeight(fm.height());
}

/// 一行标题太长时省略号收尾（面板宽度定死，不能被长名字撑开）。
QLabel *elidedTitle(const QString &text, QWidget *parent, int width) {
    const Theme::Tokens t = Theme::tokens();
    auto *label = textLabel(QString(), parent, Theme::TextRole::Body, t.text, true);
    label->setText(QFontMetrics(label->font()).elidedText(text, Qt::ElideRight, width));
    if (label->text() != text) label->setToolTip(text);
    return label;
}

QLabel *iconLabel(const QString &name, const QColor &color, QWidget *parent, int size = 18) {
    auto *label = new QLabel(parent);
    label->setFixedSize(size, size);
    label->setPixmap(VersionIcons::line(name, size, color));
    return label;
}

/// 行尾那几颗扁平小按钮（无底，悬停才淡淡一层，见全局 Ghost 样式）。
QPushButton *iconButton(const QString &icon, const QString &tip, const QString &name, QWidget *parent) {
    auto *button = new QPushButton(parent);
    button->setObjectName(name);
    Theme::markButton(button, Theme::ButtonKind::Ghost);
    Theme::markIconButton(button);
    button->setIcon(VersionIcons::line(icon, 16, Theme::tokens().secondary));
    button->setFixedSize(Theme::iconButtonSide(), Theme::iconButtonSide());
    button->setToolTip(tip);
    button->setAccessibleName(tip);
    return button;
}

QPushButton *textButton(const QString &text, const QString &name, QWidget *parent) {
    auto *button = new QPushButton(text, parent);
    button->setObjectName(name);
    Theme::markButton(button, Theme::ButtonKind::Ghost);
    return button;
}

/// 整行可点（进详情）的那一层。
class ClickRow : public QWidget {
public:
    ClickRow(std::function<void()> onClick, QWidget *parent) : QWidget(parent), m_onClick(std::move(onClick)) {
        setAttribute(Qt::WA_Hover);
    }

    /// 真正点下去：延迟到事件派发完，回调里关闭面板不会把当前行析构在半路。
    void activateNow() {
        if (!m_onClick) return;
        QTimer::singleShot(0, this, [fn = m_onClick] { fn(); });
    }

    /// 这一行摆完子控件之后调：文字 / 进度条保持自己的光标，但按下事件统一
    /// 转成整行点击；按钮（以及按钮内部的标签）保留自己的点击。
    void prepareChildren() {
        for (QWidget *child : findChildren<QWidget *>()) {
            bool insideButton = false;
            for (QWidget *p = child; p != nullptr && p != this; p = p->parentWidget()) {
                if (qobject_cast<QPushButton *>(p)) { insideButton = true; break; }
            }
            if (insideButton) continue;
            child->installEventFilter(this);
        }
    }

protected:
    void mousePressEvent(QMouseEvent *event) override {
        if (m_onClick && event->button() == Qt::LeftButton) {
            event->accept();
            // 按下就排进下一轮；回调会关掉/删掉整块浮动面板，不能在这一下事件
            // 还没派发完的时候析构自己。
            QTimer::singleShot(0, this, [fn = m_onClick] { fn(); });
            return;
        }
        QWidget::mousePressEvent(event);
    }
    void mouseReleaseEvent(QMouseEvent *event) override {
        // 点击已在 press 里排好；release 只负责把这一下收掉，避免面板被当成
        // “点在外面”而提前关闭。
        if (m_onClick && event->button() == Qt::LeftButton) {
            event->accept();
            return;
        }
        QWidget::mouseReleaseEvent(event);
    }
    bool eventFilter(QObject *watched, QEvent *event) override {
        if (event->type() == QEvent::MouseButtonPress && m_onClick &&
            !qobject_cast<QPushButton *>(watched)) {
            auto *mouse = static_cast<QMouseEvent *>(event);
            if (mouse->button() == Qt::LeftButton) {
                mouse->accept();
                QTimer::singleShot(0, this, [fn = m_onClick] { fn(); });
                return true;
            }
        }
        return QWidget::eventFilter(watched, event);
    }
    void paintEvent(QPaintEvent *) override {
        if (!m_onClick || !underMouse()) return;
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);
        p.setPen(Qt::NoPen);
        p.setBrush(Theme::tokens().hover);
        p.drawRoundedRect(rect(), 8, 8);
    }
private:
    std::function<void()> m_onClick;
};

}  // namespace

ActivityPopover::ActivityPopover(QWidget *anchor, Handlers handlers)
    : GlassPopover(anchor), m_handlers(std::move(handlers)) {
    setObjectName(objectNameValue());
    setFixedWidth(kWidth);

    auto *outer = new QVBoxLayout(this);
    outer->setContentsMargins(kPadding, 12, kPadding - 4, kPadding);
    outer->setSpacing(8);

    // ---------- 标题行：手写体标题 +「全部任务」（筛选 / 搜索 / 历史 / 详情都在整页里） ----------
    auto *header = new QHBoxLayout;
    header->setContentsMargins(2, 0, 0, 0);
    auto *title = new QLabel(QCoreApplication::translate("ActivityPopover", "任务中心"), this);
    title->setFont(Theme::textFont(title->font(), Theme::TextRole::Heading));
    header->addWidget(title);
    header->addStretch(1);
    auto *openAll = textButton(QCoreApplication::translate("ActivityPopover", "全部任务"), openAllButtonName(), this);
    openAll->setToolTip(QCoreApplication::translate("ActivityPopover", "整页查看：筛选、搜索、历史与详情"));
    connect(openAll, &QPushButton::clicked, this, [this] {
        const auto fn = m_handlers.openAll;
        close();
        if (fn) fn();
    });
    header->addWidget(openAll);
    outer->addLayout(header);

    auto *scroll = new Theme::GutterScrollArea(this);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setWidgetResizable(true);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    scroll->viewport()->setAutoFillBackground(false);
    m_body = new QWidget(scroll);
    m_body->setAutoFillBackground(false);
    m_bodyLayout = new QVBoxLayout(m_body);
    m_bodyLayout->setContentsMargins(0, 0, 4, 0);
    m_bodyLayout->setSpacing(6);
    scroll->setWidget(m_body);
    outer->addWidget(scroll, 1);

    Theme::follow(this, [this] { rebuild(); });
    rebuild();
}

ActivityPopover::~ActivityPopover() = default;

void ActivityPopover::refresh() {
    rebuild();
}

QWidget *ActivityPopover::sectionHeader(const QString &title, QWidget *trailing) {
    auto *row = new QWidget(m_body);
    auto *layout = new QHBoxLayout(row);
    layout->setContentsMargins(2, 8, 0, 0);
    layout->addWidget(textLabel(title, row, Theme::TextRole::Caption, Theme::tokens().secondary));
    layout->addStretch(1);
    if (trailing != nullptr) {
        trailing->setParent(row);
        layout->addWidget(trailing);
    }
    return row;
}

void ActivityPopover::rebuild() {
    if (m_bodyLayout == nullptr) return;
    while (QLayoutItem *item = m_bodyLayout->takeAt(0)) {
        delete item->widget();
        delete item;
    }
    const Theme::Tokens t = Theme::tokens();
    const QList<Item> items = m_handlers.items ? m_handlers.items() : QList<Item>();
    QList<Item> current, queued, finished;
    for (const Item &item : items) {
        if (isCurrent(item.state)) current.append(item);
        else if (item.state == State::Queued) queued.append(item);
        else if (isFinished(item.state)) finished.append(item);
    }
    std::stable_sort(queued.begin(), queued.end(),
                     [](const Item &a, const Item &b) { return a.queueOrder < b.queueOrder; });
    std::stable_sort(finished.begin(), finished.end(),
                     [](const Item &a, const Item &b) { return a.finishedAt > b.finishedAt; });
    const int textWidth = kWidth - 2 * kPadding - 110;
    const auto activate = [this](const QString &key) -> std::function<void()> {
        if (!m_handlers.rowActivated) return {};
        return [this, key] {
            const auto fn = m_handlers.rowActivated;
            close();
            fn(key);
        };
    };
    const auto act = [this](const QString &key, TaskCenter::RowAction action) {
        return [this, key, action] {
            if (m_handlers.rowAction) m_handlers.rowAction(key, action);
            refresh();
        };
    };

    if (items.isEmpty()) {
        auto *empty = textLabel(QCoreApplication::translate("ActivityPopover", "暂无进行中的任务"), m_body, Theme::TextRole::Body, t.secondary);
        empty->setAlignment(Qt::AlignCenter);
        empty->setMinimumHeight(64);
        m_bodyLayout->addWidget(empty);
    }

    // ---------- 当前：标题 + 百分比、一行小字、细进度条、步骤 ----------
    for (const Item &item : current) {
        auto *row = new ClickRow(activate(item.key), m_body);
        row->setObjectName(partName(QStringLiteral("Row"), item.key));
        auto *col = new QVBoxLayout(row);
        col->setContentsMargins(4, 6, 4, 6);
        col->setSpacing(4);
        auto *top = new QHBoxLayout;
        top->addWidget(elidedTitle(item.title, row, textWidth), 1);
        if (item.percent >= 0) {
            // 百分比右对齐、宽度按「100%」钉死：9% → 40% → 100% 不挪标题那一格。
            auto *percent = textLabel(QStringLiteral("%1%").arg(item.percent), row, Theme::TextRole::Body,
                                      t.primary, true);
            Theme::tabularDigits(percent);
            percent->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
            percent->setFixedWidth(QFontMetrics(percent->font()).horizontalAdvance(QStringLiteral("100%")));
            top->addWidget(percent);
        }
        col->addLayout(top);
        // 小字：按批下文件的任务（`Item::transfer`）固定两行 —— 第一行计数 / 阶段说明，第二行正在
        // 下的文件名。它的 detail 在「阶段说明」（一行）和「计数 + 换行 + 文件名」（两行）之间
        // 来回换，按内容排就是面板一伸一缩、整块上下抖；没有第二行时空着占位。
        // 别的任务从来只有一行：有字才摆那一行，不留空的第二行。
        {
            const int lineWidth = kWidth - 2 * kPadding - 12;
            if (item.transfer || !item.detail.isEmpty()) {
                auto *detail = textLabel(QString(), row, Theme::TextRole::Caption, t.secondary);
                detail->setObjectName(partName(QStringLiteral("Detail"), item.key));
                steadyLine(detail, item.transfer ? item.detail.section(QLatin1Char('\n'), 0, 0) : item.detail,
                           lineWidth);
                col->addWidget(detail);
            }
            if (item.transfer) {
                auto *more = textLabel(QString(), row, Theme::TextRole::Caption, t.secondary);
                more->setObjectName(partName(QStringLiteral("DetailMore"), item.key));
                steadyLine(more, item.detail.section(QLatin1Char('\n'), 1), lineWidth);
                col->addWidget(more);
            }
        }
        // 测不出总量时只有正在跑的那件滚不确定态；暂停 / 等待操作的不画（滚着像还在下），
        // 但位置留着（运行 ⇄ 暂停时面板不变高）。
        {
            auto *bar = new TaskProgressBar(row);
            bar->setObjectName(partName(QStringLiteral("Bar"), item.key));
            const bool shown = item.percent >= 0 || item.state == State::Running;
            bar->setRange(0, item.percent < 0 && shown ? 0 : 100);
            bar->setValue(qBound(0, item.percent, 100));
            bar->setFixedHeight(4);
            QSizePolicy keep = bar->sizePolicy();
            keep.setRetainSizeWhenHidden(true);
            bar->setSizePolicy(keep);
            bar->setVisible(shown);
            col->addWidget(bar);
        }
        for (const TaskCenter::Step &raw : item.steps) {
            const TaskCenter::Step step = TaskCenter::stepForTask(item.state, raw);
            auto *line = new QHBoxLayout;
            line->setSpacing(10);
            line->setContentsMargins(0, 2, 0, 0);
            QString icon = QStringLiteral("clock");
            QColor ink = t.secondary;
            if (step.state == TaskCenter::StepState::Done) { icon = QStringLiteral("okc"); ink = t.ok; }
            else if (step.state == TaskCenter::StepState::Running) { icon = QStringLiteral("runc"); ink = t.primary; }
            else if (step.state == TaskCenter::StepState::Failed) { icon = QStringLiteral("xc"); ink = t.danger; }
            line->addWidget(iconLabel(icon, ink, row, 16));
            auto *name = textLabel(step.name, row, Theme::TextRole::Caption,
                                   step.state == TaskCenter::StepState::Running ? t.text : t.secondary,
                                   step.state == TaskCenter::StepState::Running);
            line->addWidget(name, 1);
            if (!step.note.isEmpty()) {
                // 长注记省略号收尾：不截的话整块内容被撑得比面板宽，右边被切掉。
                auto *note = textLabel(QString(), row, Theme::TextRole::Caption, t.secondary);
                const int room = kWidth - 2 * kPadding - 52 - name->sizeHint().width();
                steadyLine(note, step.note, qMax(40, room));
                line->addWidget(note);
            }
            col->addLayout(line);
        }
        row->prepareChildren();
        m_bodyLayout->addWidget(row);
    }

    // ---------- 等待中：上移 / 下移 / 移除（拖动排序在整页里） ----------
    if (!queued.isEmpty()) {
        m_bodyLayout->addWidget(sectionHeader(QCoreApplication::translate("ActivityPopover", "等待中"), nullptr));
        for (int i = 0; i < queued.size(); ++i) {
            const Item &item = queued.at(i);
            auto *row = new ClickRow(activate(item.key), m_body);
            row->setObjectName(partName(QStringLiteral("Row"), item.key));
            auto *layout = new QHBoxLayout(row);
            layout->setContentsMargins(4, 4, 0, 4);
            layout->setSpacing(10);
            auto *col = new QVBoxLayout;
            col->setSpacing(0);
            col->addWidget(elidedTitle(item.title, row, textWidth - 40));
            col->addWidget(textLabel(QCoreApplication::translate("ActivityPopover", "第 %1 个").arg(i + 1), row, Theme::TextRole::Caption, t.secondary));
            layout->addLayout(col, 1);
            const bool movable = !item.queueGroup.isEmpty();
            if (movable) {
                auto *upButton = iconButton(QStringLiteral("up"), QCoreApplication::translate("ActivityPopover", "上移"), partName(QStringLiteral("MoveUp"), item.key), row);
                upButton->setEnabled(i > 0);
                connect(upButton, &QPushButton::clicked, this, act(item.key, TaskCenter::RowAction::MoveUp));
                layout->addWidget(upButton);
                auto *downButton = iconButton(QStringLiteral("down"), QCoreApplication::translate("ActivityPopover", "下移"), partName(QStringLiteral("MoveDown"), item.key), row);
                downButton->setEnabled(i + 1 < queued.size());
                connect(downButton, &QPushButton::clicked, this, act(item.key, TaskCenter::RowAction::MoveDown));
                layout->addWidget(downButton);
            }
            if (item.capabilities.cancel) {
                auto *remove = iconButton(QStringLiteral("close"), QCoreApplication::translate("ActivityPopover", "移出队列"), partName(QStringLiteral("Remove"), item.key), row);
                connect(remove, &QPushButton::clicked, this, act(item.key, TaskCenter::RowAction::Cancel));
                layout->addWidget(remove);
            }
            row->prepareChildren();
            m_bodyLayout->addWidget(row);
        }
    }

    // ---------- 已结束：最近几条，失败的能重试；「清除」只清记录 ----------
    QStringList unreadShown;
    if (!finished.isEmpty()) {
        QPushButton *clear = nullptr;
        if (m_handlers.clearFinished) {
            clear = textButton(QCoreApplication::translate("ActivityPopover", "清除"), clearButtonName(), m_body);
            clear->setToolTip(QCoreApplication::translate("ActivityPopover", "清除已结束记录，"
                                                                             "不影响已下载的文件"));
            connect(clear, &QPushButton::clicked, this, [this] {
                // 确认框会进入嵌套事件循环。先收起浮层，避免它拦截 Esc 或在确认期间被销毁。
                const auto confirm = m_handlers.clearFinished;
                close();
                if (confirm) confirm();
            });
        }
        m_bodyLayout->addWidget(sectionHeader(QCoreApplication::translate("ActivityPopover", "已结束"), clear));
        for (int i = 0; i < finished.size() && i < kFinishedLimit; ++i) {
            const Item &item = finished.at(i);
            if (item.unreadFailure) unreadShown.append(item.key);
            auto *row = new ClickRow(activate(item.key), m_body);
            row->setObjectName(partName(QStringLiteral("Row"), item.key));
            auto *layout = new QHBoxLayout(row);
            layout->setContentsMargins(4, 4, 0, 4);
            layout->setSpacing(10);
            const TaskVisuals::Glyph glyph = TaskVisuals::stateGlyph(item.state, palette());
            auto *stateIcon = iconLabel(glyph.name, glyph.color, row);
            stateIcon->setObjectName(partName(QStringLiteral("State"), item.key));
            layout->addWidget(stateIcon);
            auto *col = new QVBoxLayout;
            col->setSpacing(0);
            col->addWidget(elidedTitle(item.title, row, textWidth));
            QString note = item.errorSummary.isEmpty() ? TaskCenter::timeText(item.finishedAt) : item.errorSummary;
            auto *noteLabel = textLabel(note, row, Theme::TextRole::Caption, t.secondary);
            noteLabel->setText(QFontMetrics(noteLabel->font()).elidedText(note, Qt::ElideRight, textWidth));
            if (noteLabel->text() != note) noteLabel->setToolTip(note);
            col->addWidget(noteLabel);
            layout->addLayout(col, 1);
            if (item.capabilities.retry) {
                auto *retry = textButton(QCoreApplication::translate("ActivityPopover", "重试"), partName(QStringLiteral("Retry"), item.key), row);
                connect(retry, &QPushButton::clicked, this, act(item.key, TaskCenter::RowAction::Retry));
                layout->addWidget(retry);
            }
            row->prepareChildren();
            m_bodyLayout->addWidget(row);
        }
    }
    m_bodyLayout->addStretch(1);
    // 面板开着时新加进布局的行要等下一拍才 show，那之前 sizeHint 把它们当隐藏算成 0：这里直接 show。
    for (QWidget *row : m_body->findChildren<QWidget *>(QString(), Qt::FindDirectChildrenOnly)) row->show();
    place();
    // 摆出来的失败就算看过了（底栏红点跟着灭）；放到下一拍发：Seen → 账本变 → 这里重建。
    if (!unreadShown.isEmpty() && m_handlers.rowAction) {
        QTimer::singleShot(0, this, [this, unreadShown] {
            for (const QString &key : unreadShown) m_handlers.rowAction(key, TaskCenter::RowAction::Seen);
        });
    }
}

bool ActivityPopover::openAllIn(QWidget *root) {
    auto *pop = root ? root->findChild<QFrame *>(objectNameValue()) : nullptr;
    auto *all = pop ? pop->findChild<QPushButton *>(openAllButtonName()) : nullptr;
    if (all == nullptr) return false;
    all->click();
    return true;
}

void ActivityPopover::place() {
    QWidget *host = parentWidget();
    if (host == nullptr || m_anchor == nullptr) return;
    m_body->adjustSize();
    // 上下边距 + 标题行 + 间距，照布局实算（估小了就会冒出滚动条）。
    const QMargins m = layout()->contentsMargins();
    const int chrome = m.top() + m.bottom() + layout()->spacing() + layout()->itemAt(0)->sizeHint().height();
    const QPoint anchorTop = m_anchor->mapTo(host, QPoint(0, 0));
    const int bottom = anchorTop.y() - kGapToAnchor;
    const int maxHeight = qMax(160, bottom - 24);
    const int height = qMin(maxHeight, m_body->sizeHint().height() + chrome);
    const int x = qBound(8, anchorTop.x(), qMax(8, host->width() - kWidth - 8));
    setGeometry(x, bottom - height, kWidth, height);
    raise();
}
