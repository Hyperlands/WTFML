/**
 * @file AgentPage.hpp
 * @brief 智能体页：全宽聊天区 + 左缘玻璃会话抽屉（#136 消除常驻双滚动条）。
 *
 * 顶行（拖动区下沿再空 12px）：「会话列表」抽屉钮 · 「新建会话」钮 · 会话标题（点击改名）·
 * API 未配置警示胶囊 · 「实例」下拉胶囊 · ⋯ 菜单（重命名 / 固定 / 加密存储 / 导出 / 删除会话）·
 * ⚙ API 设置。点「会话列表」从页面左缘滑出玻璃抽屉（宽 236，窗口窄于 1024 时 216），
 * 盖在对话区上不推开内容，内含「会话」标题、搜索框和按「固定 / 今天 / 更早」分组的会话列表。
 * 下面是对话流（最宽 760，系统提示以居中淡色一行 + 两侧细线插在流里）、空状态，最底是磨砂输入岛。
 *
 * 纯 QWidget：只认值、信号和槽；不 include `src/`，不读盘、不联网。
 */

#pragma once

#include "AgentViewTypes.hpp"
#include "ThemeBackground.hpp"

#include <QHash>
#include <QJsonObject>
#include <QList>
#include <QPointer>
#include <QStringList>

#include <functional>

class QListWidgetItem;
class QPoint;
class QHBoxLayout;
class QHideEvent;
class QVariantAnimation;

class QCheckBox;
class QFrame;
class QLabel;
class QLineEdit;
class QListWidget;
class QPushButton;
class QScrollArea;
class QVBoxLayout;
class AgentApprovalCard;
class AgentAttachmentStrip;
class AgentAutoExecutedCard;
class AgentComposer;
class AgentMessageView;
class AgentToolCard;
namespace Popups { class ChevronRotator; }

class AgentPage : public ThemeBackground {
    Q_OBJECT

public:
    explicit AgentPage(QWidget *parent = nullptr);
    ~AgentPage() override;

    static int sidebarWidth();
    static int sidebarNarrowWidth();
    static QString relativeTime(const QDateTime &when, const QDateTime &now);
    /// 智能体页没配 API 时输入框的占位文字。
    static QString unconfiguredPlaceholder();

    bool isSessionDrawerOpen() const { return m_drawerOpen; }
    void openSessionDrawer();
    void closeSessionDrawer(bool restoreFocus = true);
    void toggleSessionDrawer();

    void setSessions(const QList<AgentView::SessionMeta> &sessions);
    void setCurrentSession(const QString &sessionId);
    QString currentSessionId() const { return m_currentSessionId; }

    void setTitle(const QString &title);
    void setMessages(const QList<AgentView::Message> &messages);
    void upsertMessage(const AgentView::Message &message);
    /// 同上，但先攒到下一轮事件循环再改：一段正文只排一次字。
    /// 流式增量走这一道，收尾（Status != Streaming）与别的调用仍走 `upsertMessage()` 即时生效，
    /// 所以调用方拿到的保证不变：调完之后再取状态，看到的总是最新那一份。
    void upsertMessageBatched(const AgentView::Message &message);
    /// 把攒着的改动立刻落到界面（切会话、清空、停止、取图前）。
    void flushBatchedMessages();
    void removeMessage(const QString &messageId);
    void clearMessages();
    void setToolCards(const QList<AgentView::ToolCard> &cards);
    void upsertToolCard(const AgentView::ToolCard &card);
    void clearToolCards();
    void setAutoExecutedCards(const QList<AgentView::AutoExecutedCard> &cards);
    void upsertAutoExecutedCard(const AgentView::AutoExecutedCard &card);
    void clearAutoExecutedCards();
    void showApproval(const QJsonObject &request);
    void hideApproval();

    void setStreaming(bool streaming);
    /// @param statusText 未配置时进警示胶囊的悬停提示，已配置时进 ⚙ 的悬停提示。
    void setConfigured(bool configured, const QString &statusText = QString());
    /// 当前模型（「配置名 · 模型 ID」），写进 ⚙ 的悬停提示。
    void setModelLabel(const QString &label);
    /// 工作流的阶段/计划进度那一行（空串收起）。
    void setWorkflowStatus(const QString &text);
    /// 输入框底栏的「思考」胶囊：只有一档 = 当前模型不支持（整颗收起来）。
    /// @param levels 可选的档位（值, 显示名），第一项是"不发送"那一档。
    void setReasoningLevels(const QList<QPair<QString, QString>> &levels, const QString &current);
    QString reasoningLevel() const;
    /// 输入框工具条里的权限档选择器（#317 E5）：ask / auto / full，缺省 auto。
    void setPermissionMode(const QString &modeKey);
    QString permissionMode() const { return m_permissionMode; }
    QString permissionModeText() const;
    /// 严格外发开着时在权限档旁亮一颗警示胶囊（点了发 strictEgressDisableRequested）。
    /// 它与权限档正交：自动审批 / 完全访问下仍把读取与平台查询锁成逐次确认，页面上必须看得见。
    void setStrictEgressHint(bool strict);
    /// 「实例」胶囊右半边的值：已关联的实例名，未关联时是主页当前实例或「无」。
    void setInstanceChip(const QString &text, bool locked);
    /// 弹出实例下拉：第一行「跟随主页」，下面每个实例一行；@p lockedId 为空表示跟随主页。
    void showInstanceMenu(const QList<AgentView::InstanceOption> &instances, const QString &lockedId);
    void setEncryptionChecked(bool checked);
    /// 系统提示：对话流末尾居中一行淡字 + 两侧细线；空串收起。
    /// @param actionText 非空时右侧多一颗按钮（「新建会话」），点了发 newSessionRequested。
    void showNotice(const QString &text, const QString &actionText = QString());
    /// 现在提示条上那句话（空 = 没露出来）。调用方据此判断「该不该盖掉 / 收掉」。
    QString noticeText() const;
    /// 输入框上方「对话已较长」的提示条（本会话压缩过或上一次请求达到预算的 70%）。
    void setLongConversationHint(bool visible);
    void showEmptyState(bool empty);

    AgentComposer *composer() const { return m_composer; }
    QListWidget *sessionList() const { return m_sessionList; }
    AgentApprovalCard *approvalCard() const { return m_approvalCard; }
    /// 输入框上方那条待发附件（#389）。空表时整条收着。
    AgentAttachmentStrip *attachmentStrip() const { return m_strip; }
    /// 现在摆在附件条里的那几份（发送时连同正文一起交给控制器）。
    const QList<AgentView::PendingAttachment> &pendingAttachments() const { return m_pending; }
    /// 往附件条里加几份（粘贴 / 拖入 / 选文件都走这一条）。
    void addPendingAttachments(const QList<AgentView::PendingAttachment> &attachments);
    /// 发送成功后由控制器调；被预检拦下时不清。
    void clearPendingAttachments();
    /// ⋯ 菜单、实例下拉、权限档与思考档菜单（测试和验收图用；没弹过时下拉为空）。
    QWidget *moreMenu() const { return m_moreMenu; }
    QWidget *instanceMenu() const { return m_instanceMenu; }
    QWidget *permissionMenu() const { return m_permissionMenu; }
    QWidget *reasoningMenu() const { return m_reasoningMenu; }
    void openMoreMenu();
    void openPermissionMenu();
    void openReasoningMenu();

protected:
    void resizeEvent(QResizeEvent *event) override;
    void hideEvent(QHideEvent *event) override;
    bool eventFilter(QObject *watched, QEvent *event) override;

signals:
    void newSessionRequested();
    void sessionSelected(const QString &sessionId);
    void sessionRenameRequested(const QString &sessionId, const QString &title);
    void sessionPinRequested(const QString &sessionId, bool pinned);
    void sessionDeleteRequested(const QString &sessionId);
    void sessionExportRequested(const QString &sessionId);
    void sendRequested(const QString &text, const QList<AgentView::PendingAttachment> &attachments);
    void stopRequested();
    void settingsRequested();
    void retryRequested(const QString &messageId);
    /// 流中断后点「继续」：控制器保留已收到的正文再发一轮，模型从断点接着写。
    void continueRequested(const QString &messageId);
    void encryptToggled(bool encrypted);
    void storageHistoryRequested();
    /// 点了「实例」胶囊：控制器回一句 showInstanceMenu()。
    void instanceChipRequested();
    void instanceSummaryRequested();
    /// 在实例下拉里选了一项；空串 = 跟随主页。
    void instanceChosen(const QString &instanceId);
    void approvalAllowed(const QString &approvalId);
    void approvalDenied(const QString &approvalId);
    void approvalSessionAllowed(const QString &approvalId);
    /// 在输入框权限档下拉里选了一项（ask / auto / full）。
    void permissionModeChosen(const QString &modeKey);
    /// 点了权限档旁那颗「严格外发已开」胶囊：请求关掉严格外发模式。
    void strictEgressDisableRequested();
    /// 点了「已自动执行」卡上的还原按钮。
    void autoExecutedUndoRequested(const QString &recordId);
    /// 在思考档菜单里选了一项（空串 = 不发送）。
    void reasoningLevelChosen(const QString &level);
    /// 点了输入框底栏的「添加图片」：请求控制器弹文件选择。
    void attachmentsPickRequested();
    /// 拖进来（或粘贴进来）的本地文件路径：控制器走文件选择同一段。
    void attachmentFilesProvided(const QStringList &paths);

private:
    /// 强制回到底部并恢复"跟随最新"（切会话、发消息、Ctrl+End）。
    void scrollToLatest();
    /// 只在用户本来就贴着底时才跟随（流式正文/工具卡/提示的自动更新走这一条）。
    void scrollToLatestIfSticky();
    void scheduleScrollToBottom();
    void jumpScrollToBottom();
    bool atBottom() const;
    void rebuildSessionRow(QListWidgetItem *item, const AgentView::SessionMeta &meta);
    void updateSendEnabled();
    void updateEmptyState();
    void updateComposerHint();
    void insertStreamWidget(QWidget *widget);
    int anchoredInsertIndex(const QString &afterMessageId) const;
    AgentMessageView *viewFor(const QString &messageId);
    /// 长会话窗口：只渲染末尾一段，前面的用「显示更早的消息」按需补。
    int messageIndex(const QString &messageId) const;
    int streamStartIndex() const;
    void renderMessage(const AgentView::Message &message, int layoutIndex);
    void trimVisibleWindow();
    void updateLoadEarlier();
    void loadEarlier();
    void showSessionMenu(const QPoint &position);
    /// 「重命名」：当前会话就地改顶行标题，别的会话就地改列表里那一行。
    void promptRename(const QString &sessionId);
    void beginTitleRename();
    void beginListRename(QListWidgetItem *item);
    void placeSessionDrawer();
    // 构造分段（AgentPageBuild.cpp）：构造函数只按顺序调用这六个，其余文件按职责分到
    // AgentPageParts.cpp（内部小部件）、AgentPageStream.cpp、AgentPageSessions.cpp。
    void buildHeader(QWidget *chat, QVBoxLayout *chatLayout);
    void buildStream(QWidget *chat, QVBoxLayout *chatLayout);
    void buildWorkflowStatus(QWidget *chat, QVBoxLayout *chatLayout);
    void buildComposer(QWidget *chat, QVBoxLayout *chatLayout);
    void buildDrawer();
    void wire();
    /// 底栏胶囊（权限档、思考档）的下拉：再点一次收起，选中项打勾。
    struct MenuOption {
        QString key;
        QString title;
        QString description;
    };
    void openCapsuleMenu(QFrame *&slot, QPushButton *anchor, Popups::ChevronRotator *chevron,
                         const QString &name, const QString &rowPrefix, int width,
                         const QList<MenuOption> &options, const QString &current,
                         const std::function<void(const QString &)> &pick);

    QWidget *m_sidebar = nullptr;
    QWidget *m_header = nullptr;
    QPushButton *m_sessionsButton = nullptr;
    QLineEdit *m_search = nullptr;
    QListWidget *m_sessionList = nullptr;
    QLabel *m_title = nullptr;
    QPushButton *m_newSession = nullptr;
    QPointer<QVariantAnimation> m_drawerAnim;
    bool m_drawerOpen = false;
    QPushButton *m_apiWarn = nullptr;
    QPushButton *m_settingsButton = nullptr;
    QPushButton *m_instanceChip = nullptr;
    QLabel *m_instanceValue = nullptr;
    QPushButton *m_moreButton = nullptr;
    QFrame *m_moreMenu = nullptr;
    QFrame *m_instanceMenu = nullptr;
    QFrame *m_permissionMenu = nullptr;
    QPushButton *m_renameAction = nullptr;
    QPushButton *m_pinAction = nullptr;
    QPushButton *m_exportAction = nullptr;
    QPushButton *m_deleteAction = nullptr;
    QCheckBox *m_encryptCheck = nullptr;
    QScrollArea *m_scroll = nullptr;
    QWidget *m_messageHost = nullptr;
    QVBoxLayout *m_messageLayout = nullptr;
    QWidget *m_emptyState = nullptr;
    QLabel *m_emptyTitle = nullptr;
    QLabel *m_emptyText = nullptr;
    QPushButton *m_configure = nullptr;
    QWidget *m_notice = nullptr;
    QLabel *m_noticeText = nullptr;
    QPushButton *m_noticeAction = nullptr;
    QWidget *m_longHint = nullptr;
    QLabel *m_workflowStatus = nullptr;
    QPushButton *m_reasoningChip = nullptr;
    QLabel *m_reasoningValue = nullptr;
    Popups::ChevronRotator *m_reasoningChevron = nullptr;
    QFrame *m_reasoningMenu = nullptr;
    QHBoxLayout *m_composerBar = nullptr;
    QList<QPair<QString, QString>> m_reasoningLevels;
    int m_reasoningIndex = 0;
    QWidget *m_composerRow = nullptr;
    QPushButton *m_permissionButton = nullptr;
    QLabel *m_permissionValue = nullptr;
    Popups::ChevronRotator *m_permissionChevron = nullptr;
    QPushButton *m_strictChip = nullptr;
    bool m_strictEgress = false;
    QString m_permissionMode = QStringLiteral("auto");
    AgentComposer *m_composer = nullptr;
    QPushButton *m_attach = nullptr;
    AgentAttachmentStrip *m_strip = nullptr;
    QList<AgentView::PendingAttachment> m_pending;
    QLabel *m_keyHint = nullptr;
    QPushButton *m_send = nullptr;
    QPushButton *m_stop = nullptr;
    QPushButton *m_loadEarlier = nullptr;
    /// 会话里的全部消息；`m_views` 只是 `m_allMessages[m_visibleFrom..]` 那一段的视图。
    QList<AgentView::Message> m_allMessages;
    int m_visibleFrom = 0;
    QHash<QString, AgentMessageView *> m_views;
    QHash<QString, AgentToolCard *> m_toolCards;
    QHash<QString, AgentAutoExecutedCard *> m_autoExecutedCards;
    AgentApprovalCard *m_approvalCard = nullptr;
    QHash<QString, AgentView::SessionMeta> m_metaById;
    /// 攒着等下一轮事件循环再落的正文（流式增量，一段正文只排一次字）。
    QHash<QString, AgentView::Message> m_pendingMessages;
    bool m_messageFlushQueued = false;
    QString m_currentSessionId;
    QString m_modelLabel;
    QString m_statusText;
    bool m_streaming = false;
    bool m_configured = false;
    /// 用户是不是贴着底：贴底时新内容跟随，上翻后不抢位置（Ctrl+End 或滚回底部恢复）。
    bool m_stickyBottom = true;
    int m_lastScrollValue = 0;
    bool m_programmaticScroll = false;
    bool m_scrollToLatestQueued = false;
};
