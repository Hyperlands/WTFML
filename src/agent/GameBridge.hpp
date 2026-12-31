/**
 * @file GameBridge.hpp
 * @brief 「游戏内提问」（#204）的通信服务：游戏里的模组连上来问问题、取游戏数据，启动器这边作答。
 *
 * 做法与通信约定 v1 见 `.tongxi/任务书/HUD第三期-游戏内提问.md` 的「做法」「通信约定 v1」：
 *
 * - 只监听本机回环的**随机端口**（`QHostAddress::LocalHost`，端口 0 让系统挑）；游戏启动前
 *   发一条 32 字节十六进制令牌，模组用环境变量 `WTFML_BRIDGE_PORT` / `WTFML_BRIDGE_TOKEN`
 *   拿到它们，主动来连。令牌跟**这一次启动的会话**绑定，会话结束就作废并断开连接。
 * - 一行一条 UTF-8 JSON，单行上限 1 MiB（`kMaxLineBytes`）；坏行、不认识的 `type` 与字段一律忽略。
 * - 模组 → 启动器：`hello`（首条，令牌不对就断开）、`keys`、`ask`、`action`、`result`。
 *   启动器 → 模组：`welcome`、`query`、`message`。
 * - 启动器要游戏里的数据时发 `query`，等 `result` 回包，5 秒（`kQueryTimeoutMs`）没回包算超时。
 *
 * 会话号的类型是 `QString`：桥这一层不认 `LauncherManager` 的整数会话号，调用方用
 * `sessionKey()` 把那个号转过来即可。两种身份分开记：`beginLaunch()` 先给出令牌（那时还没有
 * 会话号 —— 会话号是 `LauncherManager::startGame()` 内部才分出来的），`bindSession()` 把它
 * 绑到会话上；启动失败就 `cancelLaunch()` 作废。模组在这中间就握上了手也认，只是 `connected`
 * 要等绑定之后才发。
 *
 * **重开启动器之后接回来的游戏**走另一条入口 `restoreSession()`：模组那一头只认启动时拿到的
 * 端口与令牌（`Link` 每 5 秒重连一次，端口写死在环境变量里），所以那一局的槽位要按**当初那一趟**
 * 的端口与令牌原样恢复，其余一概不变。端口对不上时（新起的进程监听的是另一个随机端口）桥退回
 * 去听记录的那个端口 —— 一个实例只监听一个端口，接回来后新启动的游戏也用同一个端口。
 */

#pragma once

#include <QByteArray>
#include <QHash>
#include <QJsonObject>
#include <QList>
#include <QMap>
#include <QObject>
#include <QString>

#include <functional>

class QTcpServer;
class QTcpSocket;
class QTimer;

class GameBridge : public QObject {
    Q_OBJECT

public:
    /// 这一次启动要加进游戏进程环境变量的两条键值（`WTFML_BRIDGE_PORT`、`WTFML_BRIDGE_TOKEN`）。
    /// 开关关着、或者监听没起起来时是空表：调用方空表就不往环境里加一个字。
    using LaunchEnvironment = QMap<QString, QString>;
    /// 一次 `query` 的答复：`ok` 为假时 `error` 写原因（超时 / 游戏回失败 / 连接断了），
    /// 此时 `data` 无意义。
    using QueryCompletion = std::function<void(bool ok, const QJsonObject &data, const QString &error)>;

    static constexpr int kProtocolVersion = 1;
    static constexpr int kQueryTimeoutMs = 5000;
    static constexpr int kMaxLineBytes = 1024 * 1024;
    static constexpr char kPortVariable[] = "WTFML_BRIDGE_PORT";
    static constexpr char kTokenVariable[] = "WTFML_BRIDGE_TOKEN";

    explicit GameBridge(QObject *parent = nullptr);
    ~GameBridge() override;

    /// `LauncherManager::startGame()` 的会话号 → 这一层用的会话键。
    static QString sessionKey(int launcherSessionId);

    /// 开一次启动：生成新令牌（32 字节十六进制），把它的两条环境变量交回去。
    /// 监听在构造时就起好了（`port()` 给的就是那个端口）；起不来时这里回空表，调用方按
    /// 「这一趟不带桥」处理。
    LaunchEnvironment beginLaunch();
    /// 把最近一次 `beginLaunch()` 那个令牌绑到游戏启动会话 @p sessionId 上。
    /// 模组已经握过手的连接跟着绑上去，`connected` 信号就此发出。
    void bindSession(const QString &sessionId);
    /// 最近一次 `beginLaunch()` 没起来：令牌作废，模组那条连接（真有的话）一并断开。
    void cancelLaunch();
    /**
     * @brief 把一局**接回来**的游戏（重开启动器之后）的桥接状态恢复出来。
     * @param sessionId 会话键（`sessionKey()`）。
     * @param environment 当初启动那一趟交给游戏的那张表（`WTFML_BRIDGE_PORT` /
     *        `WTFML_BRIDGE_TOKEN`）：从会话账上解出来，见 `LauncherManager::adoptedEnvironment()`。
     * @return 真 = 这一局现在有一个已绑定的 Slot，模组下一次重连就握得上手；
     *         假 = 没有恢复（表里缺项或值不合法、这个端口被别的程序占着、已经有别的 Slot 在用、
     *         或者这个会话已经恢复过了）。上层据此什么都不做，行为与恢复之前一样。
     *
     * 端口取舍：当前听的端口与记录相同 ⇒ 直接加一个已绑定的 Slot；不同且一个 Slot 都没有 ⇒
     * 关掉当前监听改听记录的那个端口（只听 `QHostAddress::LocalHost`），听不上就退回随机端口；
     * 不同而已经有别的 Slot ⇒ 不动现有的，回假。同一个会话恢复两遍不会多出一个 Slot。
     *
     * NOTE: 失败只写一行不带令牌的日志（`environment` 里有令牌，不许进日志与报错）。
     */
    bool restoreSession(const QString &sessionId, const QMap<QString, QString> &environment);
    /// 会话结束：令牌作废、断开这个会话的连接、它挂着的查询按「连接断了」收尾。
    void endSession(const QString &sessionId);

    /// 这一趟启动带没带模组（有这个会话的令牌；模组不一定已经连上）。
    bool hasSession(const QString &sessionId) const;
    /// 这个会话现在有没有模组连着。
    bool isConnected(const QString &sessionId) const;
    /// 这个会话的模组报来的键名（`ask` / `prev` / `next`）；没连上是空的。
    QJsonObject keys(const QString &sessionId) const;
    /// 现在连着的启动会话（多份都在时取最后连上的那个）；一个都没有回空串。
    QString activeSessionId() const;
    /// 同时开着几个游戏时，接下来的 `game.*` 查询问哪一个（刚提问的那个）。没连上就不变。
    void activate(const QString &sessionId);
    /// 这一层在听的端口；没在听是 0。测试与日志用。
    quint16 port() const;

    /// 向这个会话的游戏问一件事（`context` / `items` / `recipes`）。
    /// @return 假 = 没发出去（会话没连上、或者没有这个会话），`problem` 写一句给调用方的原因；
    ///         真 = 发出去了，答复（或超时）由 @p done 收，保证只调一次。
    bool query(const QString &sessionId, const QString &name, const QJsonObject &args,
               QueryCompletion done, QString *problem = nullptr);
    /// 给游戏弹一行本地提示（模组在聊天栏显示）。没连上就什么都不做。
    bool message(const QString &sessionId, const QString &text);

signals:
    /// 模组握上手了（令牌对、`welcome` 已发出）。
    void connected(const QString &sessionId);
    /// 这个会话的连接断了（模组退出、游戏关了、或者令牌作废）。
    void disconnected(const QString &sessionId);
    /// 玩家在游戏里问了一句；@p context 是模组报的现场（维度、手持物品，加上 `hello` 里那份
    /// 版本与加载器，见 `handleAsk()`）。
    void asked(const QString &sessionId, const QString &text, const QJsonObject &context);
    /// 玩家按了翻页键：`next` / `prev`。
    void actionTriggered(const QString &sessionId, const QString &action);
    /// 按键映射换了（`hello` 里那份或之后改键）。
    void keysChanged();

private:
    /// 一份令牌：`sessionId` 空 = 还没绑到会话上（`beginLaunch()` 之后、`bindSession()` 之前）。
    struct Slot {
        QString sessionId;
        QByteArray token;
        QTcpSocket *socket = nullptr;
        QJsonObject keys;
        QJsonObject handshake;  ///< `hello` 里的版本与加载器（`ask` 的现场要带上它们）
    };

    /// 一条连接上还没换行的字节与解析状态。
    struct Connection {
        QByteArray buffer;
        bool discarding = false;  ///< 上一行超了 1 MiB，丢到下一个换行为止
        bool helloDone = false;
        QString sessionId;      ///< 握上手之后填：会话键（没绑上时是空串）
        QByteArray token;       ///< 握上手之后填：这次启动的令牌
    };

    struct PendingQuery {
        QString sessionId;
        QueryCompletion done;
        QTimer *timer = nullptr;
    };

    bool ensureListening();
    void onNewConnection();
    void onReadyRead(QTcpSocket *socket);
    void onDisconnected(QTcpSocket *socket);
    void handleLine(QTcpSocket *socket, const QByteArray &line);
    void handleHello(QTcpSocket *socket, const QJsonObject &object);
    void handleKeys(const QByteArray &token, const QJsonObject &object);
    void handleAsk(const QByteArray &token, const QJsonObject &object);
    void handleAction(const QByteArray &token, const QJsonObject &object);
    void handleResult(const QByteArray &token, const QJsonObject &object);
    void send(QTcpSocket *socket, const QJsonObject &object);
    void dropConnection(QTcpSocket *socket);
    /// 收掉一个查询：停表、移出待办、调一次回调（`ok` 为假时 `error` 是给调用方的那句话）。
    void finishQuery(int id, bool ok, const QJsonObject &data, const QString &error);
    /// 这个会话挂着的查询按「连接断了」收尾（`endSession()` 与掉线都走它）。
    void failQueries(const QString &sessionId, const QString &error);
    int slotForSession(const QString &sessionId) const;
    int slotForToken(const QByteArray &token) const;
    /// 握过手但那时还没绑会话的连接，在 `bindSession()` 之后补发 `connected`。
    void announceConnection(int slotIndex);
    void refreshActiveSession();

    QTcpServer *m_server = nullptr;
    QList<Slot> m_slots;
    QHash<QTcpSocket *, Connection> m_connections;
    QHash<int, PendingQuery> m_queries;
    int m_nextQueryId = 1;
    int m_pendingSlot = -1;  ///< 最近一次 `beginLaunch()` 开出来、还没绑上的那个令牌
    QString m_activeSessionId;
};
