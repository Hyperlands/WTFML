/**
 * @file AgentPageBuild.cpp
 * @brief 智能体页的构造分段：页头、对话流、工作流状态行、输入岛、会话抽屉与接线（见 AgentPage.hpp）。
 *
 * 构造函数只按顺序调用这几个 build 函数；每段的父子关系、间距和先后与拆开前一致。
 */

#include "AgentPage.hpp"
#include "MainWindowPageLayout.hpp"
#include "AgentPageParts.hpp"

#include "AgentComposer.hpp"
#include "AgentAttachmentStrip.hpp"
#include "Animations.hpp"
#include "ElidedLabel.hpp"
#include "Popups.hpp"
#include "Theme.hpp"
#include "VersionIcons.hpp"

#include <QAction>
#include <QApplication>
#include <QCheckBox>
#include <QCoreApplication>
#include <QFont>
#include <QFrame>
#include <QHBoxLayout>
#include <QIcon>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QPushButton>
#include <QScrollArea>
#include <QScrollBar>
#include <QVBoxLayout>

using namespace AgentPageParts;

namespace {

/// 输入框底栏的下拉胶囊（权限档、思考档同一套）：当前值 + 随菜单翻面的箭头，整块是一颗按钮。
QPushButton *composerCapsule(QWidget *parent, const QString &name, const QString &valueName,
                             QLabel *&value, Popups::ChevronRotator *&rotator) {
    auto *button = new QPushButton(parent);
    button->setObjectName(name);
    button->setFocusPolicy(Qt::StrongFocus);
    button->setAutoDefault(false);
    button->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    styleCapsule(
        button, 30, [] { return Theme::tokens().hover; },
        [] { return Theme::tokens().subtle; }, [] { return Theme::tokens().text; });
    auto *row = new QHBoxLayout(button);
    row->setContentsMargins(12, 0, 10, 0);
    row->setSpacing(6);
    value = new QLabel(button);
    value->setObjectName(valueName);
    value->setAttribute(Qt::WA_TransparentForMouseEvents);
    value->setFont(pxFont(value->font(), 13, QFont::Medium));
    auto *chevron = new QLabel(button);
    chevron->setAttribute(Qt::WA_TransparentForMouseEvents);
    chevron->setFixedSize(12, 12);
    chevron->setAlignment(Qt::AlignCenter);
    const auto paintChevron = [chevron](qreal angle) {
        chevron->setPixmap(VersionIcons::chevronRotated(angle, 11, Theme::tokens().secondary));
    };
    rotator = new Popups::ChevronRotator(button, paintChevron, button);
    const auto tint = [value, chevron, rotator, paintChevron] {
        const Theme::Tokens t = Theme::tokens();
        value->setStyleSheet(
            QStringLiteral("background: transparent; color: %1;").arg(t.text.name(QColor::HexArgb)));
        chevron->setStyleSheet(QStringLiteral("background: transparent;"));
        paintChevron(rotator->angle());
    };
    tint();
    Theme::follow(button, tint);
    row->addWidget(value);
    row->addWidget(chevron);
    return button;
}

}  // namespace

void AgentPage::buildHeader(QWidget *chat, QVBoxLayout *chatLayout) {
    // 顶上一行：会话列表 · 新建会话 · 标题 · 警示胶囊 · 实例 · ⋯ · ⚙（高 36）
    auto *header = new QWidget(chat);
    m_header = header;
    header->setObjectName(QStringLiteral("agentChatHeader"));
    header->setFixedHeight(36);
    header->setMaximumWidth(kColumnMax);
    header->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    auto *headerLayout = new QHBoxLayout(header);
    headerLayout->setContentsMargins(0, 0, 0, 0);
    headerLayout->setSpacing(6);
    m_sessionsButton = iconButton(header, QStringLiteral("agentSessionsButton"), QStringLiteral("list"),
                                  QCoreApplication::translate("AgentPage", "会话列表"), 36, 18);
    headerLayout->addWidget(m_sessionsButton);
    m_newSession = iconButton(header, QStringLiteral("agentNewSessionButton"), QStringLiteral("plus"),
                              QCoreApplication::translate("AgentPage", "新建会话"), 36, 18);
    headerLayout->addWidget(m_newSession);
    headerLayout->addSpacing(4);
    // 长标题装不下时收省略号，不让「实例」胶囊压住半个字。
    m_title = new ElidedLabel(header);
    m_title->setText(QCoreApplication::translate("AgentPage", "新对话"));
    m_title->setObjectName(QStringLiteral("agentSessionTitle"));
    m_title->setFont(pxFont(m_title->font(), 16, QFont::DemiBold));
    m_title->setMinimumWidth(0);
    m_title->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    m_title->setToolTip(QCoreApplication::translate("AgentPage", "点击重命名"));
    m_title->setMouseTracking(true);  // 指针只在字上变成 I 形，点字才进编辑
    m_title->installEventFilter(this);
    headerLayout->addWidget(m_title, 1);

    m_apiWarn = new QPushButton(QCoreApplication::translate("AgentPage", "API 未配置"), header);
    m_apiWarn->setObjectName(QStringLiteral("agentApiWarnChip"));
    m_apiWarn->setFont(pxFont(m_apiWarn->font(), 13, QFont::Medium));
    styleCapsule(
        m_apiWarn, 28, [] { return Theme::tokens().warnSoft; },
        [] {
            QColor c = Theme::tokens().warnSoft;
            c.setAlphaF(qMin(1.0, c.alphaF() * 1.6));
            return c;
        },
        [] { return Theme::textTone(Theme::tokens().warnInk, Theme::tokens().warn); });
    {
        const auto tint = [b = m_apiWarn] {
            b->setIcon(VersionIcons::line(QStringLiteral("warn"), 15,
                                          Theme::textTone(Theme::tokens().warnInk, Theme::tokens().warn), 1.8));
            b->setIconSize(QSize(15, 15));
        };
        tint();
        Theme::follow(m_apiWarn, tint);
    }
    headerLayout->addWidget(m_apiWarn);

    // 「实例」下拉胶囊：左半「实例」淡字，右半当前值；整块是一颗按钮（两颗字不接鼠标）。
    m_instanceChip = new QPushButton(header);
    m_instanceChip->setObjectName(QStringLiteral("agentInstanceLockChip"));
    m_instanceChip->setAccessibleName(QCoreApplication::translate("AgentPage", "实例"));
    m_instanceChip->setToolTip(QCoreApplication::translate("AgentPage", "选择本会话关联的实例"));
    styleCapsule(
        m_instanceChip, 32, [] { return Theme::tokens().hover; }, [] { return Theme::tokens().subtle; },
        [] { return Theme::tokens().text; });
    {
        auto *row = new QHBoxLayout(m_instanceChip);
        row->setContentsMargins(12, 0, 12, 0);
        row->setSpacing(8);
        auto *lbl = new QLabel(QCoreApplication::translate("AgentPage", "实例"), m_instanceChip);
        lbl->setAttribute(Qt::WA_TransparentForMouseEvents);
        lbl->setFont(pxFont(lbl->font(), 13.5));
        auto *value = new ElidedLabel(m_instanceChip);  // 实例名太长时省略号收尾，完整名放胶囊悬停提示
        value->setText(QCoreApplication::translate("AgentPage", "无"));
        value->setMinimumWidth(1);
        value->setMaximumWidth(kInstanceChipValueMax);
        m_instanceValue = value;
        m_instanceValue->setObjectName(QStringLiteral("agentInstanceValue"));
        m_instanceValue->setAttribute(Qt::WA_TransparentForMouseEvents);
        m_instanceValue->setFont(pxFont(m_instanceValue->font(), 13.5, QFont::Medium));
        // 父按钮挂了样式表，子 QLabel 的调色板会被样式表那套盖掉：字色也走样式表。
        const auto tint = [lbl, value = m_instanceValue] {
            lbl->setStyleSheet(QStringLiteral("color: %1;").arg(Theme::tokens().secondary.name(QColor::HexArgb)));
            value->setStyleSheet(QStringLiteral("color: %1;").arg(Theme::tokens().text.name(QColor::HexArgb)));
        };
        tint();
        Theme::follow(m_instanceChip, tint);
        row->addWidget(lbl);
        row->addWidget(m_instanceValue);
    }
    headerLayout->addWidget(m_instanceChip);
    // 控制器第一次 setInstanceChip 之前也得按两颗字给宽，不然「实例」被裁成「实」。
    setInstanceChip(m_instanceValue->text(), false);

    m_moreButton = iconButton(header, QStringLiteral("agentMoreButton"), QStringLiteral("more"),
                              QCoreApplication::translate("AgentPage", "更多"), 36, 20);
    headerLayout->addWidget(m_moreButton);
    m_settingsButton = iconButton(header, QStringLiteral("agentApiSettingsButton"), QStringLiteral("gear"),
                                  QCoreApplication::translate("AgentPage", "API 设置"), 36, 19);
    headerLayout->addWidget(m_settingsButton);
    Theme::addScrollGutterAligned(chatLayout, header);

    // ⋯ 菜单（建一次、反复弹：加密开关这颗要常在，测试也按 objectName 找它）。
    {
        auto *menu = new PopMenu(this, QStringLiteral("agentMoreMenu"), 248);
        m_moreMenu = menu;
        m_renameAction = menu->addRow(QStringLiteral("agentRenameAction"), QStringLiteral("edit"), QCoreApplication::translate("AgentPage", "重命名"));
        m_pinAction = menu->addRow(QStringLiteral("agentPinAction"), QStringLiteral("star"), QCoreApplication::translate("AgentPage", "固定"));
        // 加密存储：一行（图标 + 字 + 开关）+ 下面一行小字说副作用。整行点哪儿都是拨开关。
        auto *encryptRow = menu->addRow(QStringLiteral("agentEncryptRow"), QStringLiteral("lock"), QCoreApplication::translate("AgentPage", "加密存储"));
        m_encryptCheck = new QCheckBox(QCoreApplication::translate("AgentPage", "加密存储"), encryptRow);
        m_encryptCheck->setObjectName(QStringLiteral("agentEncryptSessionCheck"));
        m_encryptCheck->setAccessibleName(QCoreApplication::translate("AgentPage", "加密存储"));
        Theme::markSwitch(m_encryptCheck);
        {
            auto *h = new QHBoxLayout(encryptRow);
            h->setContentsMargins(0, 0, 10, 0);
            h->addStretch(1);
            h->addWidget(m_encryptCheck);
        }
        connect(encryptRow, &QPushButton::clicked, m_encryptCheck, &QCheckBox::toggle);
        auto *encryptNote = new QLabel(QCoreApplication::translate("AgentPage",
            "开关控制当前正文和新附件。标题和时间仍为明文，历史附件、快照和日志保持原样。"), menu);
        encryptNote->setWordWrap(true);
        encryptNote->setObjectName(QStringLiteral("agentEncryptNote"));
        encryptNote->setFont(pxFont(encryptNote->font(), 12.5));
        // 和上面那行的字左缘对齐：行内边距 12 + 图标 18 + Qt 图标与字之间的 4。
        encryptNote->setContentsMargins(12 + 18 + 4, 0, 12, 6);
        setInk(encryptNote, Theme::tokens().secondary);
        Theme::follow(encryptNote, [encryptNote] { setInk(encryptNote, Theme::tokens().secondary); });
        menu->layout()->addWidget(encryptNote);
        auto *storage = menu->addRow(QStringLiteral("agentStorageHistory"), QStringLiteral("lock"),
                                     QCoreApplication::translate("AgentPage", "存储范围与迁移…"));
        m_exportAction = menu->addRow(QStringLiteral("agentExportAction"), QStringLiteral("export"), QCoreApplication::translate("AgentPage", "导出…"));
        menu->addDivider();
        m_deleteAction = menu->addRow(QStringLiteral("agentDeleteAction"), QStringLiteral("trash"),
                                      QCoreApplication::translate("AgentPage", "删除会话"), false, true);
        menu->installEventFilter(this);
        const auto closeThen = [this](std::function<void()> fn) {
            return [this, fn] {
                m_moreMenu->close();
                if (!m_currentSessionId.isEmpty()) fn();
            };
        };
        connect(m_renameAction, &QPushButton::clicked, this, closeThen([this] { promptRename(m_currentSessionId); }));
        connect(m_pinAction, &QPushButton::clicked, this, closeThen([this] {
                    emit sessionPinRequested(m_currentSessionId, !m_metaById.value(m_currentSessionId).pinned);
                }));
        connect(storage, &QPushButton::clicked, this,
                closeThen([this] { emit storageHistoryRequested(); }));
        connect(m_exportAction, &QPushButton::clicked, this,
                closeThen([this] { emit sessionExportRequested(m_currentSessionId); }));
        connect(m_deleteAction, &QPushButton::clicked, this,
                closeThen([this] { emit sessionDeleteRequested(m_currentSessionId); }));
    }
}

void AgentPage::buildStream(QWidget *chat, QVBoxLayout *chatLayout) {
    // ---------- 对话流 ----------
    m_scroll = new Theme::GutterScrollArea(chat);  // 滑条常驻，对话列不因它出没而左右跳
    m_scroll->setObjectName(QStringLiteral("agentMessageScroll"));
    m_scroll->setWidgetResizable(true);
    m_scroll->setFrameShape(QFrame::NoFrame);
    m_scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    auto *host = new QWidget(m_scroll);
    host->setObjectName(QStringLiteral("agentStreamHost"));
    auto *hostRow = new QHBoxLayout(host);
    hostRow->setContentsMargins(0, 18, Theme::contentToScrollBarGap(), 18);
    m_messageHost = new QWidget(host);
    m_messageHost->setObjectName(QStringLiteral("agentMessageHost"));
    m_messageHost->setMaximumWidth(kColumnMax);
    hostRow->addWidget(m_messageHost);
    m_messageLayout = new QVBoxLayout(m_messageHost);
    m_messageLayout->setContentsMargins(0, 0, 0, 0);
    m_messageLayout->setSpacing(18);

    // 空状态：居中一行大字（手写体）+ 一行小字；未配置 API 时多一颗主按钮。
    m_emptyState = new QWidget(m_messageHost);
    m_emptyState->setObjectName(QStringLiteral("agentEmptyState"));
    {
        auto *v = new QVBoxLayout(m_emptyState);
        v->setContentsMargins(0, 0, 0, 0);
        v->setSpacing(0);
        v->addStretch(1);
        m_emptyTitle = new QLabel(m_emptyState);
        m_emptyTitle->setObjectName(QStringLiteral("agentEmptyTitle"));
        m_emptyTitle->setAlignment(Qt::AlignCenter);
        Theme::markDisplay(m_emptyTitle, Theme::textFont(m_emptyTitle->font(), Theme::TextRole::Empty));
        v->addWidget(m_emptyTitle);
        v->addSpacing(8);
        m_emptyText = new QLabel(m_emptyState);
        m_emptyText->setObjectName(QStringLiteral("agentEmptyText"));
        m_emptyText->setAlignment(Qt::AlignCenter);
        m_emptyText->setWordWrap(true);
        m_emptyText->setFont(pxFont(m_emptyText->font(), 13));
        m_emptyText->setForegroundRole(QPalette::PlaceholderText);
        v->addWidget(m_emptyText);
        v->addStretch(1);
    }
    m_messageLayout->addWidget(m_emptyState, 1);

    // 长会话窗口：只画末尾一段消息，更早的点这个按钮再补一页（2000 条一次全摆约 3.8 s）。
    m_loadEarlier = new QPushButton(QCoreApplication::translate("AgentPage", "显示更早的消息"), m_messageHost);
    m_loadEarlier->setObjectName(QStringLiteral("agentLoadEarlier"));
    m_loadEarlier->hide();
    Theme::markButton(m_loadEarlier, Theme::ButtonKind::Accent);
    connect(m_loadEarlier, &QPushButton::clicked, this, &AgentPage::loadEarlier);
    m_messageLayout->addWidget(m_loadEarlier, 0, Qt::AlignHCenter);

    // 系统提示（「已改回明文」「已停止生成」这类）：不是消息，居中一行淡字 + 两侧细线，跟在流的末尾。
    m_notice = new QWidget(m_messageHost);
    m_notice->setObjectName(QStringLiteral("agentNotice"));
    {
        auto *h = new QHBoxLayout(m_notice);
        h->setContentsMargins(0, 0, 0, 0);
        h->setSpacing(12);
        h->addStretch(1);
        h->addWidget(new HairLine(m_notice), 1, Qt::AlignVCenter);
        m_noticeText = new QLabel(m_notice);
        m_noticeText->setObjectName(QStringLiteral("agentNoticeText"));
        m_noticeText->setWordWrap(true);
        m_noticeText->setAlignment(Qt::AlignCenter);
        m_noticeText->setFont(pxFont(m_noticeText->font(), 12.5));
        m_noticeText->setForegroundRole(QPalette::PlaceholderText);
        m_noticeText->setTextInteractionFlags(Qt::TextSelectableByMouse);
        m_noticeText->setMaximumWidth(kColumnMax - 2 * 72);
        h->addWidget(m_noticeText);
        m_noticeAction = new QPushButton(m_notice);
        m_noticeAction->setObjectName(QStringLiteral("agentNoticeAction"));
        Theme::markButton(m_noticeAction, Theme::ButtonKind::Ghost);
        m_noticeAction->hide();
        connect(m_noticeAction, &QPushButton::clicked, this, &AgentPage::newSessionRequested);
        h->addWidget(m_noticeAction);
        h->addWidget(new HairLine(m_notice), 1, Qt::AlignVCenter);
        h->addStretch(1);
    }
    m_notice->hide();
    m_messageLayout->addWidget(m_notice);
    // 弹簧系数 0：空状态（系数 1）在时整块高度归它、内容上下居中；不在时这根 Expanding 弹簧把消息顶到上面。
    m_messageLayout->addStretch(0);
    m_scroll->setWidget(host);
    m_scroll->setFocusPolicy(Qt::StrongFocus);
    m_scroll->viewport()->setFocusPolicy(Qt::StrongFocus);
    m_scroll->setAccessibleDescription(
        QCoreApplication::translate("AgentPage", "Ctrl+End 回到最新消息"));
    {
        // 先装滚轮缓动、再挂本页过滤器：Qt 按后装先调执行，确保用户向上拨轮时先解除贴底，
        // 避免流式更新在缓动起步或 8 px 容差内把滚动条拽回底部并中止缓动。
        Anim::installSmoothWheel(m_scroll);
        QScrollBar *bar = m_scroll->verticalScrollBar();
        m_scroll->installEventFilter(this);
        m_scroll->viewport()->installEventFilter(this);
        bar->installEventFilter(this);
        m_lastScrollValue = bar->value();
        // 向上离开底部立刻脱粘（不因 8 px 容差留在贴底态）；只有向下滚到底部附近或内容未溢出时才恢复贴底。
        connect(bar, &QScrollBar::valueChanged, this, [this](int value) {
            if (m_scroll == nullptr) return;
            QScrollBar *scrollBar = m_scroll->verticalScrollBar();
            const int prev = m_lastScrollValue;
            m_lastScrollValue = value;
            if (m_programmaticScroll) return;
            const int max = scrollBar->maximum();
            if (max <= 0) {
                m_stickyBottom = true;
            } else if (value < prev) {
                if (value < max) m_stickyBottom = false;
            } else if (value > prev) {
                if (value >= max - 8) m_stickyBottom = true;
            }
        });
        // 内容变高（流式正文、展开/折叠思考）时，只有本来就贴底且未按住滑块才跟到新的底部。
        connect(bar, &QScrollBar::rangeChanged, this, [this](int, int) {
            if (m_stickyBottom) jumpScrollToBottom();
        });
    }
    chatLayout->addWidget(m_scroll, 1);
}

void AgentPage::buildWorkflowStatus(QWidget *chat, QVBoxLayout *chatLayout) {
    // ---------- 工作流状态行 ----------
    m_workflowStatus = new QLabel(chat);
    m_workflowStatus->setObjectName(QStringLiteral("agentWorkflowStatus"));
    m_workflowStatus->setFont(pxFont(m_workflowStatus->font(), 12));
    m_workflowStatus->setForegroundRole(QPalette::PlaceholderText);
    m_workflowStatus->setAlignment(Qt::AlignHCenter);
    m_workflowStatus->setMaximumWidth(kColumnMax);
    m_workflowStatus->hide();
    auto *statusLine = new QHBoxLayout;
    statusLine->setContentsMargins(0, 0, Theme::scrollBarGutterInset(), 0);
    statusLine->addWidget(m_workflowStatus);
    chatLayout->addLayout(statusLine);
}

void AgentPage::buildComposer(QWidget *chat, QVBoxLayout *chatLayout) {
    // ---------- 输入框上方的「对话已较长」提示 ----------
    m_longHint = new HintBox(chat);
    m_longHint->setObjectName(QStringLiteral("agentLongHint"));
    m_longHint->setMaximumWidth(kColumnMax);
    {
        auto *h = new QHBoxLayout(m_longHint);
        h->setContentsMargins(14, 8, 10, 8);
        h->setSpacing(8);
        auto *label = new QLabel(
            QCoreApplication::translate("AgentPage",
                                        "对话已较长，可能影响模型的判断。建议新建会话；不同的问题请分别新建会话。"),
            m_longHint);
        label->setObjectName(QStringLiteral("agentLongHintText"));
        label->setWordWrap(true);
        label->setFont(pxFont(label->font(), 12.5));
        label->setForegroundRole(QPalette::PlaceholderText);
        h->addWidget(label, 1);
        auto *button = new QPushButton(QCoreApplication::translate("AgentPage", "新建会话"), m_longHint);
        button->setObjectName(QStringLiteral("agentLongHintAction"));
        Theme::markButton(button, Theme::ButtonKind::Ghost);
        connect(button, &QPushButton::clicked, this, &AgentPage::newSessionRequested);
        h->addWidget(button);
    }
    m_longHint->hide();
    auto *hintLine = new QHBoxLayout;
    hintLine->setContentsMargins(0, 0, Theme::scrollBarGutterInset(), 4);
    hintLine->addWidget(m_longHint);
    chatLayout->addLayout(hintLine);

    // ---------- 输入岛 ----------
    auto *composerRow = new ComposerBox(chat);
    m_composerRow = composerRow;
    composerRow->setObjectName(QStringLiteral("agentComposerRow"));
    composerRow->setMaximumWidth(kColumnMax);
    auto *composerLayout = new QVBoxLayout(composerRow);
    composerLayout->setContentsMargins(18, 12, 10, 10);
    composerLayout->setSpacing(4);

    m_composer = new AgentComposer(composerRow);
    m_composer->setMinimumHeight(44);
    // 输入框默认 sizeHint 有 190 来高：压到约三行，长文自己滚。
    m_composer->setMaximumHeight(m_composer->fontMetrics().lineSpacing() * 3 + 14);
    m_composer->setFrameShape(QFrame::NoFrame);
    m_composer->setStyleSheet(QStringLiteral("QPlainTextEdit { background: transparent; border: none; padding: 0; }"));
    m_composer->viewport()->setAutoFillBackground(false);

    // #389：待发附件条摆在输入框上面（空表时整条收着）。
    m_strip = new AgentAttachmentStrip(composerRow);
    composerLayout->addWidget(m_strip);
    composerLayout->addWidget(m_composer, 1);

    auto *composerBar = new QHBoxLayout;
    m_composerBar = composerBar;
    composerBar->setContentsMargins(0, 0, 0, 0);
    composerBar->setSpacing(6);

    // 「添加图片」（#389）：输入框底栏左侧、权限档按钮之前。
    m_attach = new QPushButton(composerRow);
    m_attach->setObjectName(QStringLiteral("agentAttachButton"));
    m_attach->setFocusPolicy(Qt::StrongFocus);
    m_attach->setAutoDefault(false);
    m_attach->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    markRoundButton(m_attach, QStringLiteral("upload"),
                    QCoreApplication::translate("AgentPage", "添加图片"), Theme::ButtonKind::Ghost);
    composerBar->addWidget(m_attach);
    composerBar->addSpacing(4);

    // 权限档选择器（#317 E5）：输入框底栏左侧，与页头胶囊同一套尺寸和圆角。
    m_permissionButton = composerCapsule(composerRow, QStringLiteral("agentPermissionButton"),
                                         QStringLiteral("agentPermissionValue"), m_permissionValue,
                                         m_permissionChevron);
    m_permissionButton->installEventFilter(this);
    setPermissionMode(QStringLiteral("auto"));
    composerBar->addWidget(m_permissionButton);
    composerBar->addSpacing(4);

    // 思考档：紧挨权限档；模型不支持推理时整颗不显示（setReasoningLevels）。
    m_reasoningChip = composerCapsule(composerRow, QStringLiteral("agentReasoningChip"),
                                      QStringLiteral("agentReasoningValue"), m_reasoningValue,
                                      m_reasoningChevron);
    m_reasoningChip->installEventFilter(this);
    m_reasoningChip->hide();
    composerBar->addWidget(m_reasoningChip);
    composerBar->addSpacing(0);  // 胶囊后的间距跟着胶囊一起出现（setReasoningLevels）

    // 严格外发开着时的一颗胶囊：它与权限档正交，自动审批 / 完全访问下仍把读取与平台查询
    // 锁成逐次确认。不亮出来的话，用户只会以为档位没生效（连切五次「完全访问」仍弹卡）。
    m_strictChip = new QPushButton(composerRow);
    m_strictChip->setObjectName(QStringLiteral("agentStrictEgressChip"));
    m_strictChip->setFocusPolicy(Qt::StrongFocus);
    m_strictChip->setAutoDefault(false);
    m_strictChip->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    Theme::markButton(m_strictChip, Theme::ButtonKind::Ghost);
    m_strictChip->setText(QCoreApplication::translate("AgentPage", "严格外发已开"));
    m_strictChip->setAccessibleName(
        QCoreApplication::translate("AgentPage", "严格外发模式已开启，点此关闭"));
    m_strictChip->setToolTip(QCoreApplication::translate(
        "AgentPage", "严格外发模式开着：读取与平台查询仍逐次确认。点此关闭。"));
    connect(m_strictChip, &QPushButton::clicked, this, &AgentPage::strictEgressDisableRequested);
    m_strictChip->hide();
    composerBar->addWidget(m_strictChip);
    composerBar->addSpacing(4);

    m_keyHint = new QLabel(QCoreApplication::translate("AgentPage", "Enter 发送 · Shift+Enter 换行"), composerRow);
    m_keyHint->setObjectName(QStringLiteral("agentComposerHint"));
    m_keyHint->setFont(pxFont(m_keyHint->font(), 12.5));
    m_keyHint->setForegroundRole(QPalette::PlaceholderText);
    composerBar->addWidget(m_keyHint);
    composerBar->addStretch(1);
    m_send = new QPushButton(composerRow);
    m_send->setObjectName(QStringLiteral("agentSendButton"));
    m_send->setDefault(true);
    m_send->setEnabled(false);
    markRoundButton(m_send, QStringLiteral("send"), QCoreApplication::translate("AgentPage", "发送"), Theme::ButtonKind::Primary);
    m_stop = new QPushButton(composerRow);
    m_stop->setObjectName(QStringLiteral("agentStopButton"));
    markRoundButton(m_stop, QStringLiteral("stop"), QCoreApplication::translate("AgentPage", "停止"), Theme::ButtonKind::Neutral);
    m_stop->setEnabled(false);
    m_stop->hide();
    // 427：未配置时发送位换成这颗「配置 API」，有没有历史对话都在同一处。
    m_configure = new QPushButton(QCoreApplication::translate("AgentPage", "配置 API"), composerRow);
    m_configure->setObjectName(QStringLiteral("agentConfigureButton"));
    Theme::markButton(m_configure, Theme::ButtonKind::Primary);
    composerBar->addWidget(m_configure);
    composerBar->addWidget(m_send);
    composerBar->addWidget(m_stop);
    composerLayout->addLayout(composerBar);
    composerRow->installEventFilter(this);  // 宽度或底栏内容变了，重算按键提示放不放得下
    // 和消息列同一个摆法：横向一行里只放它，超过 760 时由横排居中（带对齐的格子只按 sizeHint 给宽）。
    auto *composerLine = new QHBoxLayout;
    composerLine->setContentsMargins(0, 0, Theme::scrollBarGutterInset(), 0);
    composerLine->addWidget(composerRow);
    chatLayout->addLayout(composerLine);
    // 岛宽跟对话列一起走：不到 760 时撑满，超过时居中定宽。
    composerRow->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
}

void AgentPage::buildDrawer() {
    // ---------- 左缘玻璃会话抽屉（盖在对话区上，默认收起；#136）----------
    m_sidebar = new SessionDrawer(this);
    m_sidebar->setFixedWidth(sidebarWidth());
    auto *sideLayout = new QVBoxLayout(m_sidebar);
    sideLayout->setContentsMargins(12, 12, 10, 12);
    sideLayout->setSpacing(0);

    auto *sideHead = new QHBoxLayout;
    sideHead->setContentsMargins(10, 0, 2, 0);
    auto *sideTitle = new QLabel(QCoreApplication::translate("AgentPage", "会话"), m_sidebar);
    sideTitle->setObjectName(QStringLiteral("agentSidebarTitle"));
    sideTitle->setFont(pxFont(sideTitle->font(), 16, QFont::DemiBold));
    sideHead->addWidget(sideTitle, 1);
    auto *sideHeadBox = new QWidget(m_sidebar);
    sideHeadBox->setFixedHeight(32);
    sideHeadBox->setLayout(sideHead);
    sideLayout->addWidget(sideHeadBox);
    sideLayout->addSpacing(8);

    m_search = MainWindowPageLayout::makeSearchEdit(m_sidebar, QStringLiteral("agentSessionSearch"),
                                                    QCoreApplication::translate("AgentPage", "搜索会话"));
    Theme::addScrollGutterAligned(sideLayout, m_search);
    sideLayout->addSpacing(4);

    m_sessionList = new QListWidget(m_sidebar);
    m_sessionList->setObjectName(QStringLiteral("agentSessionList"));
    m_sessionList->setFrameShape(QFrame::NoFrame);
    m_sessionList->setContextMenuPolicy(Qt::CustomContextMenu);
    m_sessionList->setSelectionMode(QAbstractItemView::SingleSelection);
    m_sessionList->setMouseTracking(true);
    m_sessionList->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_sessionList->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
    m_sessionList->setItemDelegate(new SessionDelegate(m_sessionList));
    m_sessionList->setStyleSheet(QStringLiteral("QListWidget { background: transparent; border: none; outline: none; }"));
    m_sessionList->viewport()->setAutoFillBackground(false);
    Theme::applyViewportScrollGutter(m_sessionList);
    sideLayout->addWidget(m_sessionList, 1);
    m_sidebar->hide();
    if (qApp != nullptr) qApp->installEventFilter(this);
}

void AgentPage::wire() {
    // ---------- 接线 ----------
    connect(m_sessionsButton, &QPushButton::clicked, this, &AgentPage::toggleSessionDrawer);
    connect(m_newSession, &QPushButton::clicked, this, [this] {
        if (m_drawerOpen) closeSessionDrawer(false);
        emit newSessionRequested();
        // 新建了、或者当前已是空会话没再建（64），都把光标交给输入框：点完「+」直接打字。
        if (m_configured) m_composer->setFocus(Qt::OtherFocusReason);
    });
    connect(m_settingsButton, &QPushButton::clicked, this, [this] {
        if (m_drawerOpen) closeSessionDrawer(false);
        emit settingsRequested();
    });
    connect(m_apiWarn, &QPushButton::clicked, this, [this] {
        if (m_drawerOpen) closeSessionDrawer(false);
        emit settingsRequested();
    });
    connect(m_configure, &QPushButton::clicked, this, [this] {
        if (m_drawerOpen) closeSessionDrawer(false);
        emit settingsRequested();
    });
    connect(m_instanceChip, &QPushButton::clicked, this, [this] {
        if (m_drawerOpen) closeSessionDrawer(false);
        if (m_instanceMenu != nullptr && m_instanceMenu->isVisible()) {
            m_instanceMenu->close();
            return;
        }
        emit instanceChipRequested();
    });
    connect(m_moreButton, &QPushButton::clicked, this, &AgentPage::openMoreMenu);
    connect(m_permissionButton, &QPushButton::clicked, this, &AgentPage::openPermissionMenu);
    connect(m_reasoningChip, &QPushButton::clicked, this, &AgentPage::openReasoningMenu);
    connect(m_send, &QPushButton::clicked, this, [this] {
        if (!m_configured) return;
        scrollToLatest();
        emit sendRequested(m_composer->toPlainText(), m_pending);
    });
    connect(m_stop, &QPushButton::clicked, this, &AgentPage::stopRequested);
    connect(m_composer, &AgentComposer::sendRequested, this, [this] {
        if (!m_configured || m_streaming) return;
        scrollToLatest();
        emit sendRequested(m_composer->toPlainText(), m_pending);
    });
    connect(m_composer, &AgentComposer::attachmentsProvided, this,
            &AgentPage::addPendingAttachments);
    connect(m_composer, &AgentComposer::filesProvided, this, &AgentPage::attachmentFilesProvided);
    // 剪贴板里的图读不到（网页上的远程图）：输入框只管说原因，提示条由页面摆。
    connect(m_composer, &AgentComposer::noticeRequested, this,
            [this](const QString &text) { showNotice(text); });
    connect(m_attach, &QPushButton::clicked, this, &AgentPage::attachmentsPickRequested);
    connect(m_strip, &AgentAttachmentStrip::removeRequested, this, [this](int index) {
        if (index < 0 || index >= m_pending.size()) return;
        m_pending.removeAt(index);
        m_strip->setAttachments(m_pending);
        updateSendEnabled();
    });
    connect(m_composer, &QPlainTextEdit::textChanged, this, [this] {
        updateSendEnabled();
        updateComposerHint();
    });
    connect(m_sessionList, &QListWidget::itemClicked, this, [this](QListWidgetItem *item) {
        if (item != nullptr && !item->data(kGroupHeaderRole).toBool()) {
            closeSessionDrawer();
            emit sessionSelected(item->data(Qt::UserRole).toString());
        }
    });
    connect(m_sessionList, &QListWidget::itemDoubleClicked, this, &AgentPage::beginListRename);
    connect(m_sessionList, &QListWidget::customContextMenuRequested, this,
            &AgentPage::showSessionMenu);
    connect(m_search, &QLineEdit::textChanged, this, [this](const QString &text) {
        const QString needle = text.trimmed();
        // 倒着走：先定每条会话藏不藏，走到小标题时就知道它那一组还剩没剩。
        bool groupHasVisible = false;
        for (int i = m_sessionList->count() - 1; i >= 0; --i) {
            QListWidgetItem *item = m_sessionList->item(i);
            if (item->data(kGroupHeaderRole).toBool()) {
                item->setHidden(!groupHasVisible);
                groupHasVisible = false;
                continue;
            }
            const bool hidden = !needle.isEmpty() && !item->text().contains(needle, Qt::CaseInsensitive);
            item->setHidden(hidden);
            groupHasVisible = groupHasVisible || !hidden;
        }
    });
    connect(m_encryptCheck, &QCheckBox::toggled, this, &AgentPage::encryptToggled);
    setConfigured(false, QCoreApplication::translate("AgentPage", "API 未配置"));
}
