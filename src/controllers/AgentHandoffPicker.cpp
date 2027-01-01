/**
 * @file AgentHandoffPicker.cpp
 * @brief 二级弹窗的摆法（见 .hpp）：对话列表 + 左「新建对话」右「取消」。
 *
 * 卡片本身还是 `InlineMessageBox`（和别的提示一样宽、一样收法）；列表与「新建对话」那颗
 * 按钮走 `setContent()` 那一格 —— 「新建对话」挂 `wtfmlPromptActionsLead`，由
 * `InlineMessageBox` 挪到按钮行最左，「取消」照旧靠右。
 */

#include "controllers/AgentHandoffPicker.hpp"

#include "ElidedLabel.hpp"
#include "InlineMessage.hpp"
#include "OverlayHost.hpp"
#include "Theme.hpp"

#include <QAbstractItemView>
#include <QCoreApplication>
#include <QHBoxLayout>
#include <QListWidget>
#include <QListWidgetItem>
#include <QPushButton>
#include <QSizePolicy>
#include <QVBoxLayout>

namespace AgentHandoffPicker {

namespace {

/// 一行多高。和智能体页左侧那张会话列表同一档（`AgentPageParts::SessionDelegate`）。
constexpr int kRowHeight = 40;
/// 右边那格（实例名）最多占整行宽的百分之几；剩下的都留给标题。
constexpr int kInstanceSharePercent = 45;

}  // namespace

QString listName() { return QStringLiteral("agentHandoffConversationList"); }

QString rowName(int row) { return QStringLiteral("agentHandoffConversationRow%1").arg(row); }

QString titleName(int row) { return QStringLiteral("agentHandoffConversationTitle%1").arg(row); }

QString instanceName(int row) {
    return QStringLiteral("agentHandoffConversationInstance%1").arg(row);
}

QString newConversationButtonName() {
    return QStringLiteral("agentHandoffNewConversation");
}

bool ask(OverlayHost *overlay, const QList<Conversation> &conversations, QString *sessionIdOut) {
    if (sessionIdOut != nullptr) sessionIdOut->clear();
    if (overlay == nullptr) return false;

    InlineMessageBox box(MessageKind::Question,
                         QCoreApplication::translate("AgentHandoffPicker", "使用智能体询问"),
                         QCoreApplication::translate("AgentHandoffPicker", "使用已有对话或新建对话"),
                         {QCoreApplication::translate("AgentHandoffPicker", "取消")}, -1, -1);

    auto *content = new QWidget;
    auto *layout = new QVBoxLayout(content);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);

    const int contentWidth = OverlayHost::promptContentWidth();
    const int instanceWidth = contentWidth * kInstanceSharePercent / 100;

    // 选中了就收卡：点一行 = 交给那条对话；「新建对话」= 空 id。`picked` 挡住连点两下
    // （单击 + 双击那两发都接在这儿）。
    QString chosen;
    bool picked = false;
    const auto choose = [&box, &chosen, &picked](const QString &id) {
        if (picked) return;
        picked = true;
        chosen = id;
        box.accept();
    };

    auto *list = new QListWidget(content);
    list->setObjectName(listName());
    // 不要横向滚动条：标题与实例名过长时各自省略（`ElidedLabel`），横着滚只会多出一条没人用的东西。
    list->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    list->setSelectionMode(QAbstractItemView::SingleSelection);
    list->setUniformItemSizes(true);
    for (int row = 0; row < conversations.size(); ++row) {
        const Conversation &conversation = conversations.at(row);
        auto *item = new QListWidgetItem(list);
        item->setData(Qt::UserRole, conversation.id);
        item->setSizeHint(QSize(0, kRowHeight));
        // 悬停提示挂在**这一行**上（行里的两格对鼠标透明，见下），省略之后才看得到全名。
        item->setToolTip(conversation.instanceName.isEmpty()
                             ? conversation.title
                             : conversation.title + QLatin1Char('\n') + conversation.instanceName);

        auto *line = new QWidget(list);
        line->setObjectName(rowName(row));
        // 行里的东西一律对鼠标透明：点击要落到列表自己身上（它才知道点的是第几行），
        // 不靠“子控件把鼠标事件往上扔”那一条 —— 那条路在 QLabel 上并不总是走得通。
        line->setAttribute(Qt::WA_TransparentForMouseEvents, true);
        auto *lineLayout = new QHBoxLayout(line);
        lineLayout->setContentsMargins(10, 0, 10, 0);
        lineLayout->setSpacing(12);

        // 左：对话标题。`maximumWidth` 是布局肯把它压窄的凭据（`qSmartMinSize()` 按它封顶），
        // 压窄之后 `ElidedLabel` 自己省略号收尾 —— 不写这一句的话整行会被长标题抻开。
        auto *title = new ElidedLabel(line);
        title->setObjectName(titleName(row));
        title->setText(conversation.title);
        title->setAlignment(Qt::AlignLeft | Qt::AlignVCenter);
        title->setAttribute(Qt::WA_TransparentForMouseEvents, true);
        title->setMaximumWidth(contentWidth - instanceWidth - 32);
        title->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);

        // 右：绑定的实例名（太长同样省略）。没绑实例的写明「未绑定实例」，别留一片空白。
        auto *instance = new ElidedLabel(line);
        instance->setObjectName(instanceName(row));
        instance->setText(conversation.instanceName.isEmpty()
                              ? QCoreApplication::translate("AgentHandoffPicker", "未绑定实例")
                              : conversation.instanceName);
        instance->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
        instance->setAttribute(Qt::WA_TransparentForMouseEvents, true);
        instance->setMaximumWidth(instanceWidth);

        lineLayout->addWidget(title, 1);
        lineLayout->addWidget(instance, 0);
        list->setItemWidget(item, line);
    }
    QObject::connect(list, &QListWidget::itemClicked, &box, [&choose](QListWidgetItem *item) {
        if (item != nullptr) choose(item->data(Qt::UserRole).toString());
    });
    QObject::connect(list, &QListWidget::itemActivated, &box, [&choose](QListWidgetItem *item) {
        if (item != nullptr) choose(item->data(Qt::UserRole).toString());
    });

    // 高度**不跟条数长**：最多露 `InlineMessageBox::listVisibleRows()` 行，再多就在列表内部滚。
    const int rows = qBound(1, conversations.size(), InlineMessageBox::listVisibleRows());
    list->setFixedHeight(rows * kRowHeight + 2 * list->frameWidth() + 2);
    // 一条对话都没有时不摆空列表：卡片上只剩那句话和下面两颗按钮（「新建对话」照旧是默认路径）。
    list->setVisible(!conversations.isEmpty());
    layout->addWidget(list);

    // 「新建对话」：挂 `wtfmlPromptActionsLead`，`InlineMessageBox::setContent()` 会把它挪到
    // 按钮行最左，「取消」照旧靠右 —— 一行两颗，左新右旧。
    auto *fresh = new QPushButton(QCoreApplication::translate("AgentHandoffPicker", "新建对话"),
                                  content);
    fresh->setObjectName(newConversationButtonName());
    Theme::markButton(fresh, Theme::ButtonKind::Neutral);
    fresh->setProperty("wtfmlPromptActionsLead", true);
    QObject::connect(fresh, &QPushButton::clicked, &box, [&choose] { choose(QString()); });
    layout->addWidget(fresh);

    box.setContent(content);
    overlay->execPrompt(&box, false);

    if (!picked) return false;  // 「取消」/ Esc / 这张卡摆不出来
    if (sessionIdOut != nullptr) *sessionIdOut = chosen;
    return true;
}

}  // namespace AgentHandoffPicker
