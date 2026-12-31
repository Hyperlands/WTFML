/**
 * @file MultiplayerController.hpp
 * @brief 把「联机」页接到联机会话、联机页自己选的实例、本地服务端、启动和退出流程上。
 *
 * 整个启动器只有这一个控制器、一个会话，和主窗口同寿命：切页、换主题、改窗口大小都不影响会话。
 * 会话数据完全按 `MultiplayerSessionController` 的信号推给页面；后端不知道的两件事记在这里：
 * 共享的是哪台本地服务端，以及房间是不是因为它停止而关闭的。
 * 实例由联机页自己选（`m_instanceId`），不跟随主页「已安装版本」下拉框：建房带的游戏信息、
 * 房客的版本提示和「启动游戏」用的都是它。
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

    /// 会话结束时要不要摆结束页。自己结束的（关房、离开、游戏退出）不摆，直接回空闲页；
    /// 别人结束的（房主关房、重置邀请码、踢出、拉黑）才摆出来说明原因。
    static bool showsEndedPage(Network::EndReason reason);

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
    void launch();
    void switchInstance();
    void selectInstance(const QString &id);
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
    /// 联机页选的实例；还没选过（或它已不在当前游戏文件夹里）时是主页选中的那个。
    QString currentInstance() const;
    QString homeInstance() const;
    QList<MultiplayerPage::Instance> instances() const;
    MultiplayerPage::Instance describeInstance(const QString &id) const;
    Network::GameInfo gameInfo() const;
    Network::GameInfo gameInfoOf(const QString &id) const;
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
    QString m_instanceId;          ///< 联机页自己选的实例；空 = 还没选过
    QString m_serverId;           ///< 正在共享的本地服务端；来源不是服务端时为空
    bool m_serverStopped = false; ///< 房间是因为服务端停止才关的
    bool m_probed = false;
    QSet<QString> m_seenCodes;    ///< 本次运行里填入、忽略过或自己发出的邀请码（归一化后）
    std::function<QString()> m_readClipboard;
};
