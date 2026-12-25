/**
 * @file MultiplayerController.hpp
 * @brief 把「联机」页接到联机会话、当前实例、本地服务端、启动和退出流程上。
 *
 * 整个启动器只有这一个控制器、一个会话，和主窗口同寿命：切页、换主题、改窗口大小都不影响会话。
 * 会话数据完全按 `MultiplayerSessionController` 的信号推给页面；后端不知道的两件事记在这里：
 * 共享的是哪台本地服务端，以及房间是不是因为它停止而关闭的。
 */
#pragma once

#include "MultiplayerPage.hpp"
#include "network/MultiplayerConfig.hpp"
#include "network/MultiplayerSessionController.hpp"

#include <QObject>
#include <QPointer>
#include <QSet>

#include <functional>

class MainWindow;
class MultiplayerNetworkDetail;
class MultiplayerSettingsPage;
class TitleBarButton;

class MultiplayerController final : public QObject {
    Q_OBJECT

public:
    explicit MultiplayerController(MainWindow *owner);

    Network::MultiplayerSessionController *session() const { return m_session; }

    /// 房间开着（退出启动器会断开别人或自己）。
    bool roomOpen() const;
    /// 房间开着时问一句要不要退出：0 = 退出，其余 = 不退出，-1 = 没问成（返回值同 InlineMessage::ask）。
    int askQuit();
    /// 关窗确定之后收尾：关闭或离开房间。窗口可能为了日志窗多活一会儿，不能只靠析构。
    void shutdown();

    /// 主窗口的启动状态变了（启动中 / 可启动）。
    void syncLaunching();

    /// 剪贴板提示规则：@p text 是不是一条该提示的邀请码；不该提示返回空串。
    static QString clipboardOffer(const QString &text, bool inputEmpty, const QSet<QString> &seen);

    // ---- 只给测试用 ----
    /// 换成测试注入的会话；原来的会话删掉。
    void useSession(Network::MultiplayerSessionController *session);
    void setClipboardReader(std::function<QString()> reader) { m_readClipboard = std::move(reader); }
    void openSettings();
    void openDetail();

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    void connectPage();
    void connectSession();
    void onStateChanged(Network::SessionState state);
    void onPageShown();
    void checkClipboard();
    void refreshIdle();
    void syncInstance();
    void syncServers();
    void syncOfflineAccount();
    void syncNavDot();
    void syncVersionNotice();
    void syncSettingsCore(const QString &progress = QString());
    void syncDetail();

    void create(const MultiplayerPage::HostChoice &choice);
    void leave();
    void switchInstance();
    void askPort();
    void pickServer();
    void changeSource();
    void share(const QString &serverId, quint16 port);
    void setSharedServer(const QString &serverId);
    void onServerExited(const QString &serverId);
    void exportLogs();
    void importCore();
    void installCore();
    void probe();
    void applyConfig(const Network::MultiplayerConfig &config);

    void warn(const QString &title, const QString &text);
    bool confirm(const QString &title, const QString &text, const QString &yes);
    QString currentInstance() const;
    Network::GameInfo gameInfo() const;
    int otherMembers() const;
    QList<MultiplayerPage::Server> servers() const;

    MainWindow &m_owner;
    MultiplayerPage *m_page = nullptr;
    Network::MultiplayerSessionController *m_session = nullptr;
    QPointer<MultiplayerSettingsPage> m_settingsPage;
    QPointer<MultiplayerNetworkDetail> m_detail;
    Network::RoomInfo m_room;
    QList<Network::MemberInfo> m_members;
    Network::SessionState m_state = Network::SessionState::Idle;
    QString m_serverId;           ///< 正在共享的本地服务端；来源不是服务端时为空
    bool m_serverStopped = false; ///< 房间是因为服务端停止才关的
    bool m_probed = false;
    QSet<QString> m_seenCodes;    ///< 本次运行里填入、忽略过或自己发出的邀请码（归一化后）
    std::function<QString()> m_readClipboard;
};
