/**
 * @file AgentPageSessions.cpp
 * @brief 智能体页的会话抽屉、会话列表与就地改名（见 AgentPage.hpp）。
 */

#include "AgentPage.hpp"
#include "AgentPageParts.hpp"

#include "Animations.hpp"
#include "Theme.hpp"
#include "VersionIcons.hpp"

#include <QAction>
#include <QCoreApplication>
#include <QDate>
#include <QDateTime>
#include <QEasingCurve>
#include <QFrame>
#include <QHBoxLayout>
#include <QIcon>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QListWidgetItem>
#include <QMenu>
#include <QPoint>
#include <QPushButton>
#include <QVBoxLayout>
#include <QVariantAnimation>

#include <utility>

using namespace AgentPageParts;

QString AgentPage::unconfiguredPlaceholder() { return QCoreApplication::translate("AgentPage", "配置 API 后可输入"); }

int AgentPage::sidebarWidth() { return 236; }
int AgentPage::sidebarNarrowWidth() { return 216; }

void AgentPage::placeSessionDrawer() {
    if (m_sidebar == nullptr) return;
    const int width = window()->width() < 1024 ? sidebarNarrowWidth() : sidebarWidth();
    if (m_sidebar->width() != width) m_sidebar->setFixedWidth(width);
    const int left = 12;
    const int top = m_header != nullptr ? m_header->mapTo(this, QPoint(0, m_header->height())).y() + 6 : 54;
    const int bottomMargin = 12;
    const int drawerHeight = qMax(120, height() - top - bottomMargin);
    m_sidebar->setGeometry(left, top, width, drawerHeight);
}

void AgentPage::openSessionDrawer() {
    if (m_sidebar == nullptr) return;
    if (m_drawerAnim != nullptr) {
        m_drawerAnim->stop();
        m_drawerAnim->deleteLater();
        m_drawerAnim = nullptr;
    }
    m_drawerOpen = true;
    markOpen(m_sessionsButton, true);
    placeSessionDrawer();
    const QPoint target = m_sidebar->pos();
    auto *drawer = static_cast<SessionDrawer *>(m_sidebar);
    m_sidebar->show();
    m_sidebar->raise();
    if (m_search != nullptr) {
        m_search->setFocus(Qt::PopupFocusReason);
        m_search->selectAll();
    }
    // 仅测试与验收截图 Anim::setEnabled(false) 跳到终态；产品里动效强制开启。
    if (!Anim::enabled()) {
        drawer->move(target);
        drawer->setFade(1.0);
        return;
    }
    const int slide = Anim::panelSlideDistance();
    drawer->move(target.x() - slide, target.y());
    drawer->setFade(0.0);
    auto *anim = new QVariantAnimation(this);
    m_drawerAnim = anim;
    anim->setStartValue(0.0);
    anim->setEndValue(1.0);
    anim->setDuration(Anim::panelMs());
    anim->setEasingCurve(QEasingCurve::OutCubic);
    connect(anim, &QVariantAnimation::valueChanged, this, [this, drawer, target, slide](const QVariant &value) {
        if (!m_drawerOpen) return;
        const qreal t = value.toReal();
        drawer->move(target.x() - qRound(slide * (1.0 - t)), target.y());
        drawer->setFade(t);
    });
    connect(anim, &QVariantAnimation::finished, this, [this, drawer, target, anim] {
        if (m_drawerAnim == anim) m_drawerAnim = nullptr;
        if (m_drawerOpen) {
            drawer->move(target);
            drawer->setFade(1.0);
        }
    });
    anim->start(QAbstractAnimation::DeleteWhenStopped);
}

void AgentPage::closeSessionDrawer(bool restoreFocus) {
    if (m_sidebar == nullptr) return;
    if (!m_drawerOpen && !m_sidebar->isVisible()) return;
    if (m_drawerAnim != nullptr) {
        m_drawerAnim->stop();
        m_drawerAnim->deleteLater();
        m_drawerAnim = nullptr;
    }
    m_drawerOpen = false;
    markOpen(m_sessionsButton, false);
    if (restoreFocus && m_sessionsButton != nullptr) {
        m_sessionsButton->setFocus(Qt::OtherFocusReason);
    }
    auto *drawer = static_cast<SessionDrawer *>(m_sidebar);
    if (!Anim::enabled() || !m_sidebar->isVisible()) {
        m_sidebar->hide();
        drawer->setFade(1.0);
        return;
    }
    const int slide = Anim::panelSlideDistance();
    const QPoint openPos(12, m_sidebar->y());
    const qreal startFade = drawer->fade();
    auto *anim = new QVariantAnimation(this);
    m_drawerAnim = anim;
    anim->setStartValue(startFade);
    anim->setEndValue(0.0);
    anim->setDuration(Anim::exitMs());
    anim->setEasingCurve(QEasingCurve::OutCubic);
    connect(anim, &QVariantAnimation::valueChanged, this, [this, drawer, openPos, slide](const QVariant &value) {
        if (m_drawerOpen) return;
        const qreal t = value.toReal();
        drawer->move(openPos.x() - qRound(slide * (1.0 - t)), openPos.y());
        drawer->setFade(t);
    });
    connect(anim, &QVariantAnimation::finished, this, [this, drawer, openPos, anim] {
        if (m_drawerAnim == anim) m_drawerAnim = nullptr;
        if (!m_drawerOpen) {
            drawer->hide();
            drawer->move(openPos);
            drawer->setFade(1.0);
        }
    });
    anim->start(QAbstractAnimation::DeleteWhenStopped);
}

void AgentPage::toggleSessionDrawer() {
    if (m_drawerOpen) closeSessionDrawer();
    else openSessionDrawer();
}

QString AgentPage::relativeTime(const QDateTime &when, const QDateTime &now) {
    if (!when.isValid()) return QString();
    const qint64 seconds = when.secsTo(now);
    if (seconds < 60) return QCoreApplication::translate("AgentPage", "刚刚");
    if (seconds < 3600) return QCoreApplication::translate("AgentPage", "%1 分钟前").arg(seconds / 60);
    if (seconds < 86400) return QCoreApplication::translate("AgentPage", "%1 小时前").arg(seconds / 3600);
    if (seconds < 7 * 86400) return QCoreApplication::translate("AgentPage", "%1 天前").arg(seconds / 86400);
    return when.toLocalTime().toString(QStringLiteral("yyyy-MM-dd"));
}

void AgentPage::rebuildSessionRow(QListWidgetItem *item, const AgentView::SessionMeta &meta) {
    if (item == nullptr) return;
    const QString title = meta.title.isEmpty() ? QCoreApplication::translate("AgentPage", "新对话") : meta.title;
    item->setText(title);
    item->setData(kTimeRole, relativeTime(meta.updatedAt, QDateTime::currentDateTimeUtc()));
    item->setData(kUnfinishedRole, meta.unfinished);
    item->setData(Qt::UserRole, meta.id);
    item->setData(Qt::UserRole + 1, meta.pinned);
    const QString unfinishedNote = QCoreApplication::translate("AgentPage", "还有没提交或回滚的修复事务");
    const QString label = meta.unfinished
                              ? QCoreApplication::translate("AgentPage", "%1（%2）").arg(title, unfinishedNote)
                              : title;
    item->setToolTip(label);
    item->setData(Qt::AccessibleTextRole, label);
}

void AgentPage::setSessions(const QList<AgentView::SessionMeta> &sessions) {
    m_metaById.clear();
    m_sessionList->clear();
    // 分三组：固定 / 今天 / 更早。组内保持传进来的先后；空组不出小标题。
    const QDate today = QDate::currentDate();
    QList<AgentView::SessionMeta> groups[3];
    for (const AgentView::SessionMeta &meta : sessions) {
        const int g = meta.pinned ? 0 : (meta.updatedAt.toLocalTime().date() == today ? 1 : 2);
        groups[g].append(meta);
    }
    const QString titles[3] = {QCoreApplication::translate("AgentPage", "固定"), QCoreApplication::translate("AgentPage", "今天"), QCoreApplication::translate("AgentPage", "更早")};
    for (int g = 0; g < 3; ++g) {
        if (groups[g].isEmpty()) continue;
        auto *header = new QListWidgetItem(titles[g]);
        header->setFlags(Qt::NoItemFlags);
        header->setData(kGroupHeaderRole, true);
        m_sessionList->addItem(header);
        for (const AgentView::SessionMeta &meta : std::as_const(groups[g])) {
            m_metaById.insert(meta.id, meta);
            auto *item = new QListWidgetItem;
            rebuildSessionRow(item, meta);
            m_sessionList->addItem(item);
        }
    }
    if (!m_currentSessionId.isEmpty()) {
        for (int i = 0; i < m_sessionList->count(); ++i) {
            if (m_sessionList->item(i)->data(Qt::UserRole).toString() == m_currentSessionId) {
                m_sessionList->setCurrentRow(i);
                break;
            }
        }
        const AgentView::SessionMeta meta = m_metaById.value(m_currentSessionId);
        if (meta.isValid()) {
            setEncryptionChecked(meta.encrypted);
            m_title->setText(meta.title);
        }
    }
    if (!m_search->text().isEmpty()) emit m_search->textChanged(m_search->text());
}

void AgentPage::setCurrentSession(const QString &sessionId) {
    m_currentSessionId = sessionId;
    clearMessages();
    for (int i = 0; i < m_sessionList->count(); ++i) {
        if (m_sessionList->item(i)->data(Qt::UserRole).toString() == sessionId) {
            m_sessionList->setCurrentRow(i);
            break;
        }
    }
    const AgentView::SessionMeta meta = m_metaById.value(sessionId);
    m_title->setText(meta.isValid() ? meta.title : QCoreApplication::translate("AgentPage", "新对话"));
    setEncryptionChecked(meta.isValid() && meta.encrypted);
    showNotice(QString());
}

void AgentPage::setTitle(const QString &title) {
    m_title->setText(title.isEmpty() ? QCoreApplication::translate("AgentPage", "新对话") : title);
}

void AgentPage::promptRename(const QString &sessionId) {
    // ⋯ 菜单 / 右键菜单的「重命名」也走就地编辑：当前会话改顶行标题，别的会话改列表里那一行。
    if (sessionId == m_currentSessionId) {
        beginTitleRename();
        return;
    }
    for (int i = 0; i < m_sessionList->count(); ++i) {
        if (m_sessionList->item(i)->data(Qt::UserRole).toString() == sessionId) {
            beginListRename(m_sessionList->item(i));
            return;
        }
    }
}

void AgentPage::beginTitleRename() {
    if (m_currentSessionId.isEmpty() || !m_title->isVisible()) return;
    auto *headerLayout = m_title->parentWidget()->layout();
    const QString id = m_currentSessionId;
    // 标题那格一直撑到胶囊：输入框放进同样会缩的一格里、最宽 420 靠左，不拉成一整条。
    auto *slot = new QWidget(m_title->parentWidget());
    slot->setMinimumWidth(0);
    slot->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    auto *slotRow = new QHBoxLayout(slot);
    slotRow->setContentsMargins(0, 0, 0, 0);
    auto *edit = new InlineRenameEdit(
        slot, m_title->text(), [this, id](const QString &name) { emit sessionRenameRequested(id, name); },
        [this, headerLayout, slot]() {
            headerLayout->replaceWidget(slot, m_title);
            m_title->show();
            slot->deleteLater();
        });
    edit->setObjectName(QStringLiteral("agentTitleRenameEdit"));
    edit->setAccessibleName(QCoreApplication::translate("AgentPage", "会话标题"));
    edit->setFont(m_title->font());
    edit->setMinimumWidth(0);
    edit->setMaximumWidth(420);
    edit->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    slotRow->addWidget(edit);
    slotRow->addStretch(0);
    headerLayout->replaceWidget(m_title, slot);
    m_title->hide();
    slot->show();
    edit->show();
    edit->setFocus(Qt::OtherFocusReason);
}

void AgentPage::beginListRename(QListWidgetItem *item) {
    if (item == nullptr || item->data(kGroupHeaderRole).toBool()) return;
    const QString id = item->data(Qt::UserRole).toString();
    if (!m_metaById.contains(id)) return;
    m_sessionList->scrollToItem(item);
    // 盖在那一行上：左右各收 2、上下各收 4，正好落在行底色的圆角里（行底色右缘已让出滑条间距）。
    const QRect cell = m_sessionList->visualItemRect(item).adjusted(2, 4, -2 - Theme::contentToScrollBarGap(), -4);
    // 输入框底色是半透明的：编辑时这一行的标题和时间先不画，免得字从框底下透上来。
    item->setData(kEditingRole, true);
    auto *edit = new InlineRenameEdit(
        m_sessionList->viewport(), item->text(), [this, id](const QString &name) { emit sessionRenameRequested(id, name); },
        [this, id]() {
            for (int i = 0; i < m_sessionList->count(); ++i) {
                QListWidgetItem *row = m_sessionList->item(i);
                if (row->data(Qt::UserRole).toString() == id) row->setData(kEditingRole, false);
            }
        });
    edit->setObjectName(QStringLiteral("agentSessionRenameEdit"));
    edit->setAccessibleName(QCoreApplication::translate("AgentPage", "会话标题"));
    edit->setFont(pxFont(m_sessionList->font(), 14));
    edit->setGeometry(cell);
    edit->show();
    edit->setFocus(Qt::OtherFocusReason);
}

void AgentPage::showSessionMenu(const QPoint &position) {
    QListWidgetItem *item = m_sessionList->itemAt(position);
    if (item == nullptr) return;
    const QString id = item->data(Qt::UserRole).toString();
    const AgentView::SessionMeta meta = m_metaById.value(id);
    if (!meta.isValid()) return;
    QMenu menu(this);
    menu.setObjectName(QStringLiteral("agentSessionMenu"));
    QAction *rename = menu.addAction(QCoreApplication::translate("AgentPage", "重命名"));
    QAction *pin = menu.addAction(meta.pinned ? QCoreApplication::translate("AgentPage", "取消固定") : QCoreApplication::translate("AgentPage", "固定"));
    QAction *exportAction = menu.addAction(QCoreApplication::translate("AgentPage", "导出…"));
    menu.addSeparator();
    QAction *remove = menu.addAction(QCoreApplication::translate("AgentPage", "删除"));
    QAction *chosen = menu.exec(m_sessionList->viewport()->mapToGlobal(position));
    // 右键按下就把那一行选上了，可打开的仍是原会话：菜单收起后把选中放回当前会话那一行
    // （切换会话只认左键单击 itemClicked，这里改选中不会触发切换）。
    m_sessionList->clearSelection();
    for (int i = 0; i < m_sessionList->count(); ++i) {
        if (m_sessionList->item(i)->data(Qt::UserRole).toString() == m_currentSessionId) {
            m_sessionList->setCurrentRow(i);
            break;
        }
    }
    if (chosen == rename) {
        promptRename(id);
    } else if (chosen == pin) {
        emit sessionPinRequested(id, !meta.pinned);
    } else if (chosen == exportAction) {
        emit sessionExportRequested(id);
    } else if (chosen == remove) {
        emit sessionDeleteRequested(id);
    }
}
