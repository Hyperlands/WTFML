/**
 * @file AgentPage.cpp
 * @brief 双栏聊天页的布局与交互（见 .hpp）。构造分段在 AgentPageBuild.cpp，对话流在
 *        AgentPageStream.cpp，会话抽屉与改名在 AgentPageSessions.cpp，内部小部件在
 *        AgentPageParts.cpp。
 */

#include "AgentPage.hpp"
#include "AgentPageParts.hpp"
#include <QCoreApplication>

#include "AgentComposer.hpp"
#include "AgentAttachmentStrip.hpp"
#include "MainWindowPageLayout.hpp"
#include "Popups.hpp"
#include "Theme.hpp"

#include <QApplication>
#include <QCheckBox>
#include <QFontMetrics>
#include <QHBoxLayout>
#include <QHideEvent>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMouseEvent>
#include <QPair>
#include <QPushButton>
#include <QResizeEvent>
#include <QScrollArea>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QSizePolicy>
#include <QStringList>
#include <QVBoxLayout>
#include <QWheelEvent>
#include <algorithm>

using namespace AgentPageParts;

AgentPage::AgentPage(QWidget *parent)
    : ThemeBackground(Theme::Part::PageBackground, parent) {
    setObjectName(QStringLiteral("agentPage"));
    setMinimumWidth(0);
    setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Ignored);
    auto *root = new QHBoxLayout(this);
    root->setContentsMargins(0, 0, 0, 0);
    root->setSpacing(0);

    // ---------- 聊天区（占满整页宽，不再放常驻左侧栏；#136）----------
    auto *chat = new QWidget(this);
    chat->setObjectName(QStringLiteral("agentChatArea"));
    // 窄窗口要能真的缩下去：标题 / 胶囊都有长文字，允许被压缩，文字由省略 / 提示补。
    chat->setMinimumWidth(0);
    chat->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    auto *chatLayout = new QVBoxLayout(chat);
    // 第 3 档（#136）：对话滑条外缘离窗口右缘 pageInsetRight()；页眉 / 技能行 / 输入岛让出滑条列，
    // 和对话列在同一条通道里居中限宽 kColumnMax，右缘对齐。
    chatLayout->setContentsMargins(Theme::pageInsetLeft(), 12, Theme::pageInsetRight(), 20);
    chatLayout->setSpacing(0);

    buildHeader(chat, chatLayout);
    buildStream(chat, chatLayout);
    buildWorkflowStatus(chat, chatLayout);
    buildComposer(chat, chatLayout);
    root->addWidget(chat, 1);

    buildDrawer();
    wire();
}

AgentPage::~AgentPage() {
    if (qApp != nullptr) qApp->removeEventFilter(this);
}

void AgentPage::setStreaming(bool streaming) {
    m_streaming = streaming;
    m_stop->setVisible(streaming);
    m_stop->setEnabled(streaming);
    updateSendEnabled();
}

void AgentPage::setConfigured(bool configured, const QString &statusText) {
    m_configured = configured;
    if (!statusText.isEmpty()) m_statusText = statusText;
    // 未配置：顶上一颗警示胶囊（点了开 API 设置），空状态换成「请先配置 API」；输入岛照摆、只读，发送位换成「配置 API」。
    m_apiWarn->setVisible(!configured);
    m_apiWarn->setText(m_statusText.startsWith(QCoreApplication::translate("AgentPage", "配置无效")) ? QCoreApplication::translate("AgentPage", "API 配置无效")
                                                                        : QCoreApplication::translate("AgentPage", "API 未配置"));
    m_apiWarn->setToolTip(m_statusText);
    m_composer->setReadOnly(!configured);
    setModelLabel(m_modelLabel);
    updateEmptyState();
    updateComposerHint();
    updateSendEnabled();
}

void AgentPage::setModelLabel(const QString &label) {
    m_modelLabel = label;
    QStringList tip{QCoreApplication::translate("AgentPage", "API 设置")};
    if (m_configured && !label.isEmpty()) tip << label;
    m_settingsButton->setToolTip(tip.join(QStringLiteral(" · ")));
}

void AgentPage::setInstanceChip(const QString &text, bool locked) {
    m_instanceValue->setText(text);
    QString tip = QCoreApplication::translate("AgentPage", "选择本会话关联的实例");
    if (QFontMetrics(m_instanceValue->font()).horizontalAdvance(text) > kInstanceChipValueMax)
        tip += QLatin1Char('\n') + text;
    m_instanceChip->setToolTip(tip);
    // QPushButton 的 sizeHint 只量自己的字（这里是空的），宽度按里面两颗字的布局给。
    m_instanceChip->setMinimumWidth(qMin(260, m_instanceChip->layout()->sizeHint().width()));
    m_instanceChip->setProperty("locked", locked);
}

void AgentPage::showInstanceMenu(const QList<AgentView::InstanceOption> &instances, const QString &lockedId) {
    if (m_drawerOpen) closeSessionDrawer(false);
    if (m_instanceMenu != nullptr) m_instanceMenu->deleteLater();
    auto *menu = new PopMenu(this, QStringLiteral("agentInstanceMenu"), 260);
    m_instanceMenu = menu;
    menu->setAttribute(Qt::WA_DeleteOnClose);
    connect(menu, &QObject::destroyed, this, [this, menu] {
        if (m_instanceMenu != menu) return;
        m_instanceMenu = nullptr;
        markOpen(m_instanceChip, false);
    });
    const auto pick = [this, menu](const QString &id) {
        return [this, menu, id] {
            menu->close();
            emit instanceChosen(id);
        };
    };
    QPushButton *follow = menu->addRow(QStringLiteral("agentInstanceFollowHome"), QStringLiteral("home"),
                                       QCoreApplication::translate("AgentPage", "跟随主页"), lockedId.isEmpty());
    connect(follow, &QPushButton::clicked, this, pick(QString()));
    if (m_strictEgress && lockedId.startsWith(QLatin1String("client:"))) {
        auto *preview = menu->addRow(QStringLiteral("agentInstanceSummary"), QStringLiteral("edit"),
                                     QCoreApplication::translate("AgentPage", "预览实例概况…"));
        connect(preview, &QPushButton::clicked, this, [this, menu] {
            menu->close();
            emit instanceSummaryRequested();
        });
    }
    auto *search = MainWindowPageLayout::makeSearchEdit(menu, QStringLiteral("agentInstanceSearch"),
        QCoreApplication::translate("AgentPage", "搜索客户端或服务端"));
    menu->layout()->addWidget(search);
    const int rowHeight = Theme::actionHeight();
    const int maxRows = qBound(1, (window()->height() - 168) / rowHeight, 8);
    auto *scroll = menu->addScrollableRows(rowHeight * maxRows);
    QList<QPair<QPushButton *, QString>> rows;
    for (int i = 0; i < instances.size(); ++i) {
        const auto &option = instances.at(i);
        const QString label = option.server
            ? QCoreApplication::translate("AgentPage", "%1（服务端）").arg(option.name) : option.name;
        const QString text = QFontMetrics(menu->font()).elidedText(label, Qt::ElideRight, menu->width() - 70);
        auto *row = menu->addRow(QStringLiteral("agentInstanceOption%1").arg(i), QString(), text, option.id == lockedId);
        row->setAccessibleName(label);
        row->setToolTip(label);
        rows.append({row, label + QLatin1Char(' ') + option.searchText});
        connect(row, &QPushButton::clicked, this, pick(option.id));
    }
    auto *empty = new QLabel(QCoreApplication::translate("AgentPage", "没有匹配的实例"), menu);
    empty->setAlignment(Qt::AlignCenter);
    empty->setFixedHeight(rowHeight);
    menu->layout()->addWidget(empty);
    const auto filter = [rows, scroll, empty, maxRows, rowHeight](const QString &text) {
        const auto terms = text.simplified().split(QLatin1Char(' '), Qt::SkipEmptyParts);
        int matches = 0;
        for (const auto &[row, searchable] : rows) {
            const bool show = std::all_of(terms.cbegin(), terms.cend(), [&](const auto &term) {
                return searchable.contains(term, Qt::CaseInsensitive);
            });
            row->setVisible(show);
            if (show) ++matches;
        }
        scroll->setVisible(matches > 0);
        scroll->setFixedHeight(rowHeight * qMin(maxRows, matches));
        empty->setVisible(matches == 0);
        empty->window()->adjustSize();
    };
    connect(search, &QLineEdit::textChanged, menu, filter);
    connect(search, &QLineEdit::returnPressed, menu, [menu, rows] {
        for (const auto &[row, text] : rows) {
            if (row->isVisibleTo(menu)) {
                row->click();
                return;
            }
        }
    });
    filter(QString());
    markOpen(m_instanceChip, true);
    menu->popBelow(m_instanceChip);
    search->setFocus(Qt::PopupFocusReason);
}

void AgentPage::openMoreMenu() {
    if (m_drawerOpen) closeSessionDrawer(false);
    if (m_moreMenu != nullptr && m_moreMenu->isVisible()) {
        m_moreMenu->close();
        return;
    }
    const bool has = !m_currentSessionId.isEmpty();
    for (QPushButton *b : {m_renameAction, m_pinAction, m_exportAction, m_deleteAction}) b->setEnabled(has);
    m_encryptCheck->parentWidget()->setEnabled(has);
    m_pinAction->setText(m_metaById.value(m_currentSessionId).pinned ? QCoreApplication::translate("AgentPage", "取消固定")
                                                                     : QCoreApplication::translate("AgentPage", "固定"));
    markOpen(m_moreButton, true);
    static_cast<PopMenu *>(m_moreMenu)->popBelow(m_moreButton);
}

namespace {

struct PermissionOption {
    const char *key;
    QString title;
    QString description;
};

QList<PermissionOption> permissionOptions() {
    return {
        {"ask", QCoreApplication::translate("AgentPage", "逐项确认"),
         QCoreApplication::translate("AgentPage", "除只读查询和已批准的计划外，每项操作都先询问。")},
        {"auto", QCoreApplication::translate("AgentPage", "自动审批"),
         QCoreApplication::translate("AgentPage",
                                     "在隔离副本中修改、测试和查询平台时自动执行，改动原实例前询问。")},
        {"full", QCoreApplication::translate("AgentPage", "完全访问"),
         QCoreApplication::translate(
             "AgentPage", "提交修改、安装资源、新建实例也自动执行；执行前自动备份，可随时还原。")},
    };
}

QString normalizePermissionKey(const QString &modeKey) {
    const QString key = modeKey.trimmed().toLower();
    if (key == QLatin1String("ask") || key == QLatin1String("full")) return key;
    return QStringLiteral("auto");
}

}  // namespace

void AgentPage::setPermissionMode(const QString &modeKey) {
    m_permissionMode = normalizePermissionKey(modeKey);
    if (m_permissionButton == nullptr || m_permissionValue == nullptr) return;
    QString title;
    QString description;
    for (const PermissionOption &opt : permissionOptions()) {
        if (m_permissionMode == QLatin1String(opt.key)) {
            title = opt.title;
            description = opt.description;
            break;
        }
    }
    m_permissionValue->setText(title);
    m_permissionButton->setAccessibleName(
        QCoreApplication::translate("AgentPage", "权限档：%1").arg(title));
    QString tip = title + QLatin1Char('\n') + description;
    if (m_strictEgress) {
        tip += QLatin1Char('\n') +
               QCoreApplication::translate("AgentPage",
                                           "严格外发模式开着：读取与平台查询仍逐次确认。");
    }
    m_permissionButton->setToolTip(tip);
    m_permissionButton->setMinimumWidth(m_permissionButton->layout()->sizeHint().width());
}

void AgentPage::setStrictEgressHint(bool strict) {
    m_strictEgress = strict;
    if (m_strictChip != nullptr) m_strictChip->setVisible(strict);
    // 权限档胶囊的悬停说明里也带一句：切档时就知道还有这一层。
    setPermissionMode(m_permissionMode);
}

QString AgentPage::permissionModeText() const {
    return m_permissionValue != nullptr ? m_permissionValue->text() : QString();
}

void AgentPage::openPermissionMenu() {
    if (m_permissionButton == nullptr) return;
    const QList<PermissionOption> options = permissionOptions();
    const QFontMetrics titleFm(pxFont(font(), 13.5, QFont::DemiBold));
    const QFontMetrics descFm(pxFont(font(), 12));
    int maxTextW = 0;
    for (const PermissionOption &opt : options) {
        maxTextW = qMax(maxTextW, titleFm.horizontalAdvance(opt.title));
        maxTextW = qMax(maxTextW, descFm.horizontalAdvance(opt.description));
    }
    // 按最长说明行算宽（外边距 12 + 行边距 24 + 勾选与间距 28 + 字体渲染余量 10），上限取输入框宽度。
    const int idealWidth = maxTextW + 74;
    const int composerW =
        (m_composerRow != nullptr && m_composerRow->width() > 0) ? m_composerRow->width() : kColumnMax;
    const int winW =
        (window() != nullptr && window()->width() > 32) ? window()->width() - 16 : kColumnMax;
    const int maxWidth = qMax(260, qMin(composerW, winW));
    const int menuWidth = qBound(260, idealWidth, maxWidth);
    QList<MenuOption> rows;
    for (const PermissionOption &opt : options)
        rows.append({QString::fromLatin1(opt.key), opt.title, opt.description});
    openCapsuleMenu(m_permissionMenu, m_permissionButton, m_permissionChevron,
                    QStringLiteral("agentPermissionMenu"), QStringLiteral("agentPermissionOption_"),
                    menuWidth, rows, m_permissionMode, [this](const QString &key) {
                        setPermissionMode(key);
                        emit permissionModeChosen(key);
                    });
}

void AgentPage::openReasoningMenu() {
    QList<MenuOption> rows;
    for (const auto &[value, name] : std::as_const(m_reasoningLevels))
        rows.append({value, name, QString()});
    openCapsuleMenu(m_reasoningMenu, m_reasoningChip, m_reasoningChevron,
                    QStringLiteral("agentReasoningMenu"), QStringLiteral("agentReasoningOption_"), 180,
                    rows, reasoningLevel(), [this](const QString &level) {
                        setReasoningLevels(m_reasoningLevels, level);
                        emit reasoningLevelChosen(level);
                    });
}

void AgentPage::openCapsuleMenu(QFrame *&slot, QPushButton *anchor, Popups::ChevronRotator *chevron,
                                const QString &name, const QString &rowPrefix, int width,
                                const QList<MenuOption> &options, const QString &current,
                                const std::function<void(const QString &)> &pick) {
    if (m_drawerOpen) closeSessionDrawer(false);
    if (slot != nullptr && slot->isVisible()) {
        slot->close();
        return;
    }
    if (slot != nullptr) slot->deleteLater();
    auto *menu = new PopMenu(this, name, width);
    slot = menu;
    menu->setAttribute(Qt::WA_DeleteOnClose);
    if (chevron != nullptr) chevron->watchPopup(menu);
    connect(menu, &QObject::destroyed, this, [owner = &slot, anchor, menu] {
        if (*owner == menu) *owner = nullptr;
        markOpen(anchor, false);
    });
    QPushButton *selectedRow = nullptr;
    for (const MenuOption &option : options) {
        const bool selected = option.key == current;
        QPushButton *row = menu->addOptionRow(rowPrefix + option.key, option.title, option.description, selected);
        if (selected) selectedRow = row;
        connect(row, &QPushButton::clicked, this, [menu, anchor, pick, key = option.key] {
            menu->close();
            pick(key);
            anchor->setFocus(Qt::PopupFocusReason);
        });
    }
    markOpen(anchor, true);
    menu->popAbove(anchor, m_composerRow);
    menu->focusRow(selectedRow);
}

void AgentPage::setReasoningLevels(const QList<QPair<QString, QString>> &levels,
                                   const QString &current) {
    if (m_reasoningChip == nullptr) return;
    m_reasoningLevels = levels;
    m_reasoningIndex = 0;
    for (int i = 0; i < levels.size(); ++i) {
        if (levels.at(i).first == current) {
            m_reasoningIndex = i;
            break;
        }
    }
    const bool available = levels.size() > 1;
    if (available) {
        const QString text = QCoreApplication::translate("AgentPage", "思考：%1")
                                 .arg(levels.at(m_reasoningIndex).second);
        m_reasoningValue->setText(text);
        m_reasoningChip->setAccessibleName(text);
        m_reasoningChip->setMinimumWidth(m_reasoningChip->layout()->sizeHint().width());
    }
    m_reasoningChip->setVisible(available);
    m_composerBar->itemAt(m_composerBar->indexOf(m_reasoningChip) + 1)
        ->spacerItem()
        ->changeSize(available ? 4 : 0, 0, QSizePolicy::Fixed);
    m_composerBar->invalidate();
}

QString AgentPage::reasoningLevel() const {
    if (m_reasoningLevels.isEmpty()) return {};
    return m_reasoningLevels.at(qBound(0, m_reasoningIndex, m_reasoningLevels.size() - 1)).first;
}

void AgentPage::setWorkflowStatus(const QString &text) {
    if (m_workflowStatus == nullptr) return;
    m_workflowStatus->setText(text);
    m_workflowStatus->setVisible(!text.isEmpty());
}

void AgentPage::setEncryptionChecked(bool checked) {
    QSignalBlocker blocker(m_encryptCheck);
    m_encryptCheck->setChecked(checked);
}

void AgentPage::showNotice(const QString &text, const QString &actionText) {
    m_noticeText->setText(text);
    // 折行 QLabel 的 sizeHint 偏窄：短句按一行的宽给，长句（导出路径）到上限再折。
    m_noticeText->setMinimumWidth(qMin(m_noticeText->fontMetrics().horizontalAdvance(text) + 4,
                                       m_noticeText->maximumWidth()));
    m_noticeAction->setText(actionText);
    m_noticeAction->setVisible(!actionText.isEmpty());
    m_notice->setVisible(!text.isEmpty());
    if (!text.isEmpty()) scrollToLatestIfSticky();
}

QString AgentPage::noticeText() const {
    return m_noticeText != nullptr ? m_noticeText->text() : QString();
}

void AgentPage::setLongConversationHint(bool visible) {
    if (m_longHint == nullptr) return;
    m_longHint->setVisible(visible);
}

void AgentPage::showEmptyState(bool empty) { m_emptyState->setVisible(empty); }

void AgentPage::updateEmptyState() {
    const bool empty = m_views.isEmpty() && m_toolCards.isEmpty() &&
                       m_autoExecutedCards.isEmpty() && m_approvalCard == nullptr;
    m_emptyState->setVisible(empty);
    m_emptyTitle->setText(m_configured ? QCoreApplication::translate("AgentPage", "开始对话") : QCoreApplication::translate("AgentPage", "请先配置 API"));
    m_emptyText->setText(
        m_configured
            ? QCoreApplication::translate("AgentPage",
                                          "可诊断关联实例、查找原因并修复；修改前会征得确认，并自动备份原文件。"
                                          "\n不同的问题请分别新建会话。")
            : QCoreApplication::translate("AgentPage", "填写服务地址和密钥后即可开始对话。"));
    if (!m_configured) m_composer->setPlaceholderText(unconfiguredPlaceholder());
    else m_composer->setPlaceholderText(empty ? QCoreApplication::translate("AgentPage", "描述遇到的问题…") : QCoreApplication::translate("AgentPage", "继续追问…"));
}

void AgentPage::updateComposerHint() {
    // 「Enter 发送」只在输入框空着时露出来（样张 .composer），未配置时也收起；
    // 底栏放不下时先收它，权限档与思考档两颗胶囊不压缩。
    int needed = m_keyHint->sizeHint().width();
    for (int i = 0; i < m_composerBar->count(); ++i) {
        QLayoutItem *item = m_composerBar->itemAt(i);
        if (item->widget() == m_keyHint) continue;
        if (item->spacerItem() != nullptr) needed += item->sizeHint().width();
        else if (!item->isEmpty()) needed += item->sizeHint().width() + m_composerBar->spacing();
    }
    const QMargins margins = m_composerRow->layout()->contentsMargins();
    m_keyHint->setVisible(m_configured && m_composer->toPlainText().isEmpty() &&
                          needed <= m_composerRow->width() - margins.left() - margins.right());
}

void AgentPage::updateSendEnabled() {
    const bool hasText = !m_composer->toPlainText().trimmed().isEmpty();
    m_send->setEnabled(m_configured && (hasText || !m_pending.isEmpty()) && !m_streaming);
    // 生成中只露停止；否则配好了是发送、没配好是「配置 API」。
    m_send->setVisible(m_configured && !m_streaming);
    m_configure->setVisible(!m_configured && !m_streaming);
}

void AgentPage::addPendingAttachments(const QList<AgentView::PendingAttachment> &attachments) {
    if (attachments.isEmpty()) return;
    m_pending.append(attachments);
    if (m_strip != nullptr) m_strip->setAttachments(m_pending);
    updateSendEnabled();
}

void AgentPage::clearPendingAttachments() {
    m_pending.clear();
    if (m_strip != nullptr) m_strip->setAttachments(m_pending);
    updateSendEnabled();
}

void AgentPage::resizeEvent(QResizeEvent *event) {
    ThemeBackground::resizeEvent(event);
    if (auto *chatLayout = qobject_cast<QVBoxLayout *>(m_scroll->parentWidget()->layout())) {
        QMargins margins = chatLayout->contentsMargins();
        margins.setBottom(event->size().width() < 700 ? 16 : 20);
        chatLayout->setContentsMargins(margins);
    }
    placeSessionDrawer();
}

void AgentPage::hideEvent(QHideEvent *event) {
    ThemeBackground::hideEvent(event);
    if (m_drawerOpen) closeSessionDrawer(false);
}

bool AgentPage::eventFilter(QObject *watched, QEvent *event) {
    if (m_drawerOpen && m_sidebar != nullptr && m_sidebar->isVisible()) {
        if (event->type() == QEvent::MouseButtonPress) {
            auto *widget = qobject_cast<QWidget *>(watched);
            if (widget != nullptr && widget->window() == window() &&
                widget != m_sidebar && !m_sidebar->isAncestorOf(widget) &&
                widget != m_sessionsButton && !m_sessionsButton->isAncestorOf(widget)) {
                closeSessionDrawer();
                return false;
            }
        } else if (event->type() == QEvent::KeyPress &&
                   static_cast<QKeyEvent *>(event)->key() == Qt::Key_Escape) {
            auto *widget = qobject_cast<QWidget *>(watched);
            if (widget != nullptr && widget->window() == window() &&
                dynamic_cast<InlineRenameEdit *>(widget) == nullptr) {
                closeSessionDrawer();
                return true;
            }
        }
    }
    if (watched == m_title && !m_currentSessionId.isEmpty() &&
        (event->type() == QEvent::MouseMove || event->type() == QEvent::MouseButtonRelease)) {
        const auto *mouse = static_cast<QMouseEvent *>(event);
        // 标题格子一直撑到右边的胶囊：只有指在字上才算点标题。
        const bool onText =
            mouse->position().x() <= m_title->fontMetrics().horizontalAdvance(m_title->text()) + 8;
        if (event->type() == QEvent::MouseMove) {
            m_title->setCursor(onText ? Qt::IBeamCursor : Qt::ArrowCursor);
        } else if (mouse->button() == Qt::LeftButton && onText) {
            beginTitleRename();
            return true;
        }
    }
    if (m_scroll != nullptr &&
        (watched == m_scroll->viewport() || watched == m_scroll->verticalScrollBar()) &&
        event->type() == QEvent::Wheel) {
        const auto *wheel = static_cast<QWheelEvent *>(event);
        if (wheel->modifiers() == Qt::NoModifier) {
            QScrollBar *bar = m_scroll->verticalScrollBar();
            const int dy = !wheel->pixelDelta().isNull() ? wheel->pixelDelta().y()
                                                         : wheel->angleDelta().y();
            if (bar != nullptr && bar->maximum() > bar->minimum()) {
                if (dy > 0) {
                    m_stickyBottom = false;
                } else if (dy < 0 && bar->value() >= bar->maximum() - 8) {
                    m_stickyBottom = true;
                }
            }
        }
    }
    if (m_scroll != nullptr && (watched == m_scroll || watched == m_scroll->viewport()) &&
        event->type() == QEvent::KeyPress) {
        auto *key = static_cast<QKeyEvent *>(event);
        if (key->key() == Qt::Key_End && (key->modifiers() & Qt::ControlModifier) != 0) {
            scrollToLatest();
            return true;
        }
    }
    if ((watched == m_permissionButton || watched == m_reasoningChip) && event->type() == QEvent::KeyPress) {
        const int key = static_cast<QKeyEvent *>(event)->key();
        if (key == Qt::Key_Return || key == Qt::Key_Enter || key == Qt::Key_Space ||
            key == Qt::Key_Down || key == Qt::Key_Up) {
            if (watched == m_permissionButton) openPermissionMenu();
            else openReasoningMenu();
            return true;
        }
    }
    if (watched == m_composerRow &&
        (event->type() == QEvent::Resize || event->type() == QEvent::LayoutRequest)) {
        updateComposerHint();
    }
    if (watched == m_moreMenu && event->type() == QEvent::Hide) markOpen(m_moreButton, false);
    return ThemeBackground::eventFilter(watched, event);
}
