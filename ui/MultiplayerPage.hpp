/**
 * @file MultiplayerPage.hpp
 * @brief 「联机」页：组件准备、创建与加入、等待世界、房间、报错和结束，按会话状态切换。
 *
 * 纯视图：数据由 `MultiplayerController` 推进来，用户的动作以信号发出去，不碰联机后端、剪贴板和磁盘。
 * 数据结构直接用 `network/MultiplayerSession.hpp`（只有值类型，不带后端实现）。
 */
#pragma once

#include "ThemeBackground.hpp"
#include "network/MultiplayerSession.hpp"

#include <QHash>
#include <QList>
#include <QPair>
#include <QPixmap>
#include <QString>

class ElidedLabel;
class QComboBox;
class QHBoxLayout;
class QLabel;
class QLineEdit;
class QProgressBar;
class QPushButton;
class QSpinBox;
class QStackedWidget;
class QTimer;
class QVBoxLayout;

namespace SettingsParts {
class ExpandSection;
class FoldMotion;
class SettingsGroup;
}

namespace MultiplayerParts {
class MemberRow;
class StepMark;
class ToneBadge;
}

class MultiplayerPage : public ThemeBackground {
    Q_OBJECT

public:
    /// 正文堆叠的页序。
    enum Pane { SetupPane, IdlePane, RoomPane, ConnectingPane, ErrorPane, EndedPane };
    enum class Source { LanWorld, Server, Port };
    enum class Probe { Checking, Ok, Failed };

    struct Server {
        QString id;
        QString name;
        QString meta;       ///< 如「Paper 1.21.1」
        quint16 port = 0;   ///< 读不到时为 0
        bool running = false;
        bool onlineMode = false;  ///< server.properties 的正版验证：开着时离线账号进不来
    };
    struct Instance {
        QString id;         ///< 空 = 没有选中的实例
        QString name;
        QString meta;       ///< 如「Minecraft 1.21.4 · Fabric 0.16.9」
        QPixmap icon;
    };
    struct World {
        quint16 port = 0;
        QString name;
        bool operator==(const World &) const = default;
    };
    struct HostChoice {
        Source source = Source::LanWorld;
        QString serverId;
        quint16 port = 0;
        QString roomName;
        QString accessMode;
        int maxPlayers = 0;
    };

    explicit MultiplayerPage(QWidget *parent = nullptr);

    // ---- 会话 ----
    void setState(Network::SessionState state);
    Network::SessionState state() const { return m_state; }
    void setStep(Network::ConnectStep step);
    void setRoom(const Network::RoomInfo &room);
    /// 房主共享的东西叫什么（服务端名）；世界名在 RoomInfo 里，两者都没有时显示端口。
    void setSharedServer(const QString &name);
    /// 就地更新：同一个成员沿用同一行，悬停、焦点和打开的菜单不受影响。
    void setMembers(const QList<Network::MemberInfo> &members);
    void setWorlds(const QList<World> &worlds);
    void addJoinRequest(const Network::JoinRequest &request);
    void removeJoinRequest(const QString &id);
    void clearJoinRequests();
    /// 共享的本地服务端没在运行时的提示。
    void setServerStopped(bool stopped);
    /// 房客：本机实例和房主不一致的说明；空就收起。
    void setVersionNotice(const QString &text);
    void setReconnect(int attempt, int maxAttempts, int nextRetryMs);
    void setError(const Network::SessionError &error);
    /// @p serverStopped 共享的本地服务端停了才关的房间（后端不知道这件事，由控制器记着）。
    void setEnded(Network::EndReason reason, bool serverStopped, int durationSec, int peakMembers);

    // ---- 组件与网络 ----
    void setInstallProgress(const Network::CoreInstallProgress &progress);
    /// 安装失败的原因；空就清掉。
    void setInstallProblem(const QString &text);
    void setProbe(Probe probe);

    // ---- 建房与加入 ----
    void setDefaults(const QString &accessMode, int maxPlayers);
    void setServers(const QList<Server> &servers);
    /// 联机页自己的实例列表与选中项；@p currentId 不在列表里就是没选中。不跟随主页的版本。
    void setInstances(const QList<Instance> &instances, const QString &currentId);
    void setLaunching(bool launching);
    /// 房客用的是离线账号：房间在局域网列表里时不给直连地址（游戏会拒绝离线账号直连）。
    void setOfflineAccount(bool offline);
    /// 剪贴板里的邀请码；空就收起提示行。
    void setClipboardOffer(const QString &code);
    void setJoinProblem(const QString &text);
    QString inviteInput() const;

    // ---- 测试与截图用 ----
    int currentPane() const;
    QString badgeText() const;
    HostChoice hostChoice() const;
    static QString durationText(int seconds);
    /// 报错页的标题与说明（按错误码）。
    static QPair<QString, QString> errorText(const Network::SessionError &error);

signals:
    void installRequested();
    void importRequested();
    void cancelInstallRequested();
    void createRequested(const MultiplayerPage::HostChoice &choice);
    void joinRequested(const QString &code);
    void inviteEdited(const QString &text);
    void clipboardAccepted(const QString &code);
    void clipboardDismissed(const QString &code);
    void probeRequested();
    void manageServersRequested();
    /// 页头右侧那颗：取消创建 / 取消连接 / 关闭房间 / 离开房间，按状态处理。
    void leaveRequested();
    void launchRequested();
    void switchInstanceRequested();
    /// 空闲页的实例下拉框换了选项。
    void instanceChosen(const QString &id);
    void worldChosen(quint16 port);
    void manualPortRequested();
    void pickServerRequested();
    void changeSourceRequested();
    void startServerRequested();
    void copyInviteRequested();
    void copyAddressRequested();
    void resetInviteRequested();
    void joinRequestAnswered(const QString &id, bool approve);
    void kickRequested(const QString &id);
    void banRequested(const QString &id);
    void reconnectRequested();
    void retryRequested();
    void backRequested();
    void networkDetailRequested();
    void exportLogsRequested();
    void settingsRequested();

protected:
    void showEvent(QShowEvent *event) override;
    void hideEvent(QHideEvent *event) override;

private:
    QVBoxLayout *addPane();
    void buildHeader(QVBoxLayout *root);
    void buildSetup();
    void buildIdle();
    void buildRoom();
    void buildConnecting();
    void buildError();
    void buildEnded();
    QWidget *makeInstanceLine(QWidget *parent, QPushButton *action, QLabel **icon, ElidedLabel **name,
                              ElidedLabel **meta, QPushButton *before = nullptr);
    void applyInstance(const Instance &instance);
    void showMore();
    void syncHeader();
    void syncBadge();
    void syncReconnect();
    void syncIdle();
    void syncRoom();
    void syncInvite();
    void syncFacts();
    void syncSteps();
    void copied(QPushButton *button);
    bool isHost() const { return m_room.role == Network::SessionRole::Host; }

    Network::SessionState m_state = Network::SessionState::Idle;
    Network::ConnectStep m_step = Network::ConnectStep::None;
    Network::RoomInfo m_room;
    QList<Network::MemberInfo> m_members;
    QList<Server> m_servers;
    QList<World> m_worlds;
    Instance m_instance;
    QString m_sharedServer;
    QString m_offer;
    bool m_launching = false;
    bool m_offlineAccount = false;
    bool m_codeHidden = false;
    int m_reconnectAttempt = 0;
    int m_reconnectMax = 0;
    QDateTime m_reconnectAt;  ///< 下一次重连的时刻；无效表示正在连

    // 页头
    MultiplayerParts::ToneBadge *m_badge = nullptr;
    QPushButton *m_leave = nullptr;
    QPushButton *m_more = nullptr;
    QTimer *m_clock = nullptr;
    QStackedWidget *m_stack = nullptr;

    // 组件准备
    QLabel *m_setupTitle = nullptr;
    QLabel *m_setupText = nullptr;
    bool m_installFailed = false;
    QLabel *m_setupProblem = nullptr;
    QProgressBar *m_setupBar = nullptr;
    QPushButton *m_install = nullptr;
    QPushButton *m_import = nullptr;
    QPushButton *m_cancelInstall = nullptr;

    // 空闲
    QComboBox *m_instanceCombo = nullptr;
    QList<QPushButton *> m_sources;
    QWidget *m_serverRow = nullptr;
    QWidget *m_portRow = nullptr;
    QComboBox *m_serverCombo = nullptr;
    QSpinBox *m_port = nullptr;
    QPushButton *m_options = nullptr;
    QLabel *m_optionsSummary = nullptr;
    QLabel *m_onlineModeNote = nullptr;
    SettingsParts::FoldMotion *m_optionsFold = nullptr;
    QLineEdit *m_roomName = nullptr;
    QList<QPushButton *> m_access;
    QSpinBox *m_maxPlayers = nullptr;
    QLabel *m_createIcon = nullptr;
    ElidedLabel *m_createName = nullptr;
    ElidedLabel *m_createMeta = nullptr;
    QPushButton *m_create = nullptr;
    QLineEdit *m_code = nullptr;
    QPushButton *m_join = nullptr;
    QLabel *m_joinProblem = nullptr;
    QWidget *m_offerBox = nullptr;
    ElidedLabel *m_offerText = nullptr;
    SettingsParts::FoldMotion *m_offerFold = nullptr;
    QWidget *m_probeDot = nullptr;
    QLabel *m_probeText = nullptr;
    QPushButton *m_probe = nullptr;

    // 房间
    QWidget *m_reconnectBox = nullptr;
    QLabel *m_reconnectText = nullptr;
    QWidget *m_serverNoticeBox = nullptr;
    QWidget *m_versionBox = nullptr;
    QLabel *m_versionText = nullptr;
    QWidget *m_requestBox = nullptr;
    QVBoxLayout *m_requestRows = nullptr;
    QHash<QString, QWidget *> m_requests;
    QWidget *m_waitBox = nullptr;
    QList<MultiplayerParts::StepMark *> m_hostMarks;
    QList<QLabel *> m_hostSteps;
    QWidget *m_listenRow = nullptr;
    QWidget *m_listen = nullptr;
    QWidget *m_worldBox = nullptr;
    QVBoxLayout *m_worldRows = nullptr;
    QLabel *m_waitIcon = nullptr;
    ElidedLabel *m_waitName = nullptr;
    ElidedLabel *m_waitMeta = nullptr;
    QPushButton *m_waitLaunch = nullptr;
    QWidget *m_waitActions = nullptr;
    QWidget *m_inviteRow = nullptr;
    QLabel *m_invite = nullptr;
    QWidget *m_approvalBadge = nullptr;
    QPushButton *m_reveal = nullptr;
    QPushButton *m_copyInvite = nullptr;
    QWidget *m_guestRow = nullptr;
    ElidedLabel *m_guestTitle = nullptr;
    ElidedLabel *m_guestMeta = nullptr;
    QPushButton *m_guestLaunch = nullptr;
    QWidget *m_addressRow = nullptr;
    QWidget *m_addressDot = nullptr;
    QLabel *m_addressText = nullptr;
    QLabel *m_address = nullptr;
    QLabel *m_addressHint = nullptr;
    QPushButton *m_copyAddress = nullptr;
    QWidget *m_factsRow = nullptr;
    QLabel *m_factCaption = nullptr;
    ElidedLabel *m_factValue = nullptr;
    ElidedLabel *m_factNote = nullptr;
    QLabel *m_onlineValue = nullptr;
    ElidedLabel *m_onlineNote = nullptr;
    QWidget *m_roomGroup = nullptr;
    QWidget *m_playerBox = nullptr;
    QLabel *m_playerNames = nullptr;
    QWidget *m_memberBox = nullptr;
    QLabel *m_memberCount = nullptr;
    QVBoxLayout *m_memberRows = nullptr;
    QHash<QString, MultiplayerParts::MemberRow *> m_memberById;

    // 房客连接
    QList<MultiplayerParts::StepMark *> m_guestMarks;
    QList<QLabel *> m_guestStates;

    // 报错与结束
    QLabel *m_errorTitle = nullptr;
    QLabel *m_errorText = nullptr;
    QPushButton *m_retry = nullptr;
    SettingsParts::ExpandSection *m_errorDetail = nullptr;
    QLabel *m_errorRaw = nullptr;
    bool m_errorNeedsInstall = false;
    QLabel *m_endedTitle = nullptr;
    QLabel *m_endedText = nullptr;
};
