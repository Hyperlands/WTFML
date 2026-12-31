/**
 * @file HudConversation.hpp
 * @brief HUD 下方浮层里的对话（#447，方案 §4.2、§6.2、§6.3，布局以 §12.2 为准）。
 *
 * 从上到下：进度条（安装 / 启动，紧挨输入条）→ 对话（用户那句 + 助手 Markdown 的纯文本渲染）
 * → 指示器（一个小动画，不写字，工具名放悬停提示，不画工具卡）→ 确认卡（`AgentApprovalCard`）
 * → 收尾行（Failed 的原因 +「打开完整界面」、Cancelled 的「已取消安装。」）。
 * 进度条以下是一块滚动区：内容超出可用高度就滚，新内容到了滚到底。
 *
 * 状态（`HudAgentState`）由这里按收到的东西推进；HudWindow 只负责摆放、▷ / 停止、Esc 收起。
 * 只是视图：不 include `src/`，数据和事件都由 HudWindow 的槽转进来。
 */

#pragma once

#include "AgentViewTypes.hpp"
#include "HudAgentState.hpp"

#include <QElapsedTimer>
#include <QHash>
#include <QJsonObject>
#include <QWidget>

#include <optional>

class ElidedLabel;

class AgentApprovalCard;
class QLabel;
class QHBoxLayout;
class QPushButton;
class QScrollArea;
class QTimer;
class QVBoxLayout;
class TaskProgressBar;

class HudConversation : public QWidget {
    Q_OBJECT

public:
    explicit HudConversation(QWidget *parent = nullptr);

    HudAgentState state() const { return m_state; }
    /// 有没有东西可显示（没有就不占浮层）。
    bool hasContent() const;
    bool isStreaming() const { return m_streaming; }
    /// 这一段（自上次 beginTurn / 清段以来）跑过至少一次会改状态的工具（风险不是 ReadOnly / NetworkRead，含 ExternalMcp）。
    bool usedTool() const { return m_toolUsed; }
    /// 装好待登录那一行正在显示。
    bool needsLogin() const { return m_loginRow != nullptr && !m_loginRow->isHidden(); }
    /// 这一段以启动成功收尾（区别于同样进 Done 的待登录）。
    bool launchSucceeded() const { return m_launchSucceeded; }

    /// 用户提交了一句：这一段已走完（Idle / Done / Failed / Cancelled）就清空另起一段；进入 Thinking。
    void beginTurn();
    /// 智能体页切换会话或新建对话时清空浮层并回到 Idle，不回放旧消息（#317 E6）。
    void reset();
    void upsertMessage(const AgentView::Message &message);
    /// 指示器的提示：工具运行时把 @p displayName（去掉末尾的「…」）放进悬停提示；空串 = 工具跑完，提示清空。
    /// @p mutating 为真表示该工具可能改动状态（风险不是 ReadOnly / NetworkRead，含 ExternalMcp），用于决定结束后是否自动收起。
    /// 回车当下指示器就出现；每句至少停 statusHoldMs() 毫秒，期间来了多句只留最新的；
    /// 出字、确认卡、进度、收尾行、收流来了立刻收起（收起优先于停留）。
    /// @p spelledOut 为真（联网：正在搜索「…」、正在读取 …）时，这句另外写在指示器右边，太长省略。
    void setToolStatus(const QString &displayName, bool mutating = false, bool spelledOut = false);
    /// 每句状态至少停多久（毫秒）；产品里是 800，测试可注入小一点的值。
    void setStatusHoldMs(int ms);
    int statusHoldMs() const { return m_statusHoldMs; }
    void showApproval(const QJsonObject &request);
    void hideApproval();
    void setStreaming(bool streaming);
    /// 安装进度：@p waiting 时第一行写「排队中」。进度条一律不确定态（流光），@p percent 不用、也不显示数字。
    void setInstallProgress(const QString &instanceName, const QString &step, int percent, bool waiting);
    void setLaunchProgress(const QString &instanceName, const QString &step, int percent);
    /// 启动有结果了：成功 → Done；失败 → Failed（一行原因）。
    void setLaunchResult(bool started, const QString &reason);
    /// 安装失败、模型出错等：Failed，一行原因 +「打开完整界面」。
    void setFailed(const QString &reason);
    /// 任务中心里取消了安装：Cancelled，「已取消安装。」。
    void setInstallCancelled();
    /// 装好了但没登录、不会自动启动：收起进度，滚动区里加一行「{name} 已装好，登录后自动启动」和「登录」按钮。
    /// 这一行跨段保留（用户再说话也不清），登录成功后由 clearLaunchNeedsLogin() 清掉。
    void setLaunchNeedsLogin(const QString &name);
    void clearLaunchNeedsLogin();
    /// 控制器给的一行提示（停止后「已停止生成，已保留收到的部分。」）：和「已取消安装。」同款淡字，不改状态。
    void showNotice(const QString &text);
    /// 回答确认卡（卡上的按钮、Confirming 时的 Esc / 停止都走这里）。@p session 为真时是「本会话允许」。
    void answerApproval(bool approved, bool session = false);
    /// ▷ 位的「停止」被点了：模型这一轮停下后算 Cancelled。
    void markStopRequested();

    /// 尺寸和字号按 @p scale 换算（`HudScale`）。
    void setScale(qreal scale);

    /// 按 @p width 排版，整块（进度条 + 滚动区）不超过 @p maxHeight；返回整块的高。
    int fitHeight(int width, int maxHeight);

    QScrollArea *scrollArea() const { return m_scroll; }
    AgentApprovalCard *approvalCard() const { return m_card; }
    QWidget *progressBlock() const { return m_progress; }
    TaskProgressBar *progressBar() const { return m_bar; }
    /// 「模型在忙」的小指示器；工具名在它的悬停提示里。
    QWidget *statusIndicator() const { return m_status; }
    ElidedLabel *statusLine() const { return m_statusLine; }
    QLabel *endLine() const { return m_endText; }
    QWidget *loginRow() const { return m_loginRow; }
    QLabel *loginText() const { return m_loginText; }
    QPushButton *loginButton() const { return m_loginButton; }

signals:
    void approvalAnswered(bool approved);
    /// 卡上点了「本会话允许」（联网工具才有这颗按钮）。
    void approvalSessionAllowed();
    void stateChanged(HudAgentState state);
    /// 有新内容了（HUD 据此重摆浮层、收起过的再展开）。
    void contentChanged();
    /// 收尾行的「打开完整界面」。
    void expandRequested();
    /// 「登录后自动启动」那一行的「登录」。
    void loginRequested();

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    enum class Progress { None, Install, Launch };
    void setState(HudAgentState state);
    void clearSegment();
    void showEnd(const QString &text, bool failure);
    void touched();
    void restyle();
    void showStatus(const QString &tool);
    void applyStatus(const QString &tool);
    void hideStatus();
    void showProgressStep(const QString &step);
    void jumpScrollToBottom();

    QWidget *m_progress = nullptr;
    QLabel *m_progressTitle = nullptr;
    QLabel *m_progressStep = nullptr;
    TaskProgressBar *m_bar = nullptr;
    QScrollArea *m_scroll = nullptr;
    QWidget *m_flow = nullptr;
    QVBoxLayout *m_flowLayout = nullptr;
    QWidget *m_messages = nullptr;
    QVBoxLayout *m_messagesLayout = nullptr;
    QHash<QString, QLabel *> m_bubbles;
    qreal m_scale = 1.0;
    QWidget *m_status = nullptr;  ///< 指示器（文件内的 ThinkingIndicator）
    ElidedLabel *m_statusLine = nullptr;
    QHBoxLayout *m_statusRow = nullptr;
    QString m_spelledOut;  ///< 最近一句要写出来的状态；屏上轮到它时才显示
    QTimer *m_statusHold = nullptr;
    QElapsedTimer m_statusClock;   ///< 当前这句上屏多久了
    std::optional<QString> m_statusPending;  ///< 停留期内等着换上的那句（空串也算一句）
    int m_statusHoldMs = 800;
    AgentApprovalCard *m_card = nullptr;
    QWidget *m_endRow = nullptr;
    QLabel *m_endText = nullptr;
    QPushButton *m_endExpand = nullptr;
    QWidget *m_loginRow = nullptr;
    QLabel *m_loginText = nullptr;
    QPushButton *m_loginButton = nullptr;

    HudAgentState m_state = HudAgentState::Idle;
    Progress m_progressKind = Progress::None;
    QString m_progressName;
    bool m_streaming = false;
    bool m_stopRequested = false;
    bool m_toolUsed = false;
    bool m_launchSucceeded = false;
    bool m_stickToBottom = true;  ///< 停在底部（差 8 px 以内）才跟着新内容滚
    int m_lastScrollValue = 0;
    bool m_programmaticScroll = false;
    QString m_modelError;
};
