/**
 * NOTE: 两条令牌链是两回事，这里存两份：
 * - 微软那份（`MicrosoftTokenData`）：只有 refresh_token 是长期有用的，用来在
 * Minecraft 令牌过期之后重新换一遍。它换不出能启动游戏的令牌。
 * - Minecraft 那份（`MinecraftTokenData`）：启动游戏时 `--accessToken` 要的就是它，
 * 有效期约 24 小时，**换不出来就得从微软那头整条链重走**。
 */
#pragma once

#include <QByteArray>
#include <QDateTime>
#include <QJsonObject>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QUrl>

#include <optional>

#include "AuthlibClient.hpp"

class QTimer;
class QNetworkAccessManager;
class QNetworkReply;

class AuthManager : public QObject {
    Q_OBJECT

public:
    /// 令牌刷新失败分类：区分「网络/服务器暂不可用（可重试或离线游玩）」与「刷新令牌失效（必须重新登录）」。
    enum class RefreshFailureKind {
        None,             ///< 未失败（或尚未触发刷新）
        Network,          ///< 网络不通、超时或服务端暂不可用 / 限流
        ReloginRequired,  ///< 刷新令牌失效或缺失，必须重新登录
        Other,            ///< 其它配置或账号受限错误（如未配置客户端 ID、XSTS 拦截、无档案等）
    };

    /// 测试用端点覆盖（与 SkinApi::setBaseUrlOverride 同形）：空串表示使用官方地址。
    struct EndpointOverrides {
        QString oauthTokenUrl;
        QString oauthDeviceCodeUrl;
        QString xboxLiveAuthUrl;
        QString xstsAuthUrl;
        QString minecraftLoginUrl;
        QString minecraftProfileUrl;
        QString clientId;
        /// 测试用：设备代码的轮询基准间隔（毫秒）。<= 0 表示按服务端给的 `interval` 秒算。
        ///
        /// NOTE: 真的按 5 秒轮询的话，一轮"等代码 → 成功"的用例要跑好几秒；这里压到毫秒
        /// 只是给验证工程开口子，产品路径永远读服务端那个值。
        int deviceCodePollIntervalMs = -1;
        /// 测试用：`slow_down` 之后间隔加多少毫秒。<= 0 表示按 RFC 8628 的 5 秒。
        int deviceCodeSlowDownStepMs = -1;
    };

    /**
     * @brief 构建验证管理器。
     * @param parent Parent QObject.
     */
    explicit AuthManager(QObject *parent = nullptr);

    /**
     * @brief 启动微软登录：向设备代码端点申请一组用户代码，发出 deviceCodeReady()，
     * 随后按 RFC 8628 的节奏轮询令牌端点。
     * @return 代码拿到、流程开了头返回 true。配置缺失、申请代码失败、或者调用方在
     * deviceCodeReady() 里当场取消（浏览器打不开就是那条路）都返回 false ——
     * 那几条路都会先发一次 loginFailed()（调用方自己取消那一条由调用方说）。
     *
     * NOTE: 登录进行中再调一次会**先把旧的一轮停掉**：旧 device_code 当场作废，它的轮询
     * 一个请求都不会再发出去，也不发任何信号；然后按新的一轮走。
     * NOTE: 令牌已经到手、正在走 Xbox/Minecraft 那条同步链时返回 false 且**不发信号** ——
     * 那一段是同步的，两趟叠在一起会让"谁最后写的盘"说不清。
     */
    bool loginMicrosoft();

    /**
     * @brief 取消正在走的那一轮登录：停掉轮询、丢掉 device_code。
     * 之后不再发任何请求，也不再发 loginSucceeded() / loginFailed()。
     *
     * NOTE: 重复调用、没在登录时调用都安全。
     * NOTE: 如果此刻令牌已经到手、正在走 Xbox/Minecraft 那条**同步**链，链上已经发出去的
     * 请求收不回来；那一趟不对外发任何信号，盘上退回"没登录"（两个槽都清，账号列表里
     * 那份不动，切回来一键的事）。
     */
    void cancelLogin();

    /// 空串表示已配置；缺少配置时按本机离线资格提示，不连接网络、不打开浏览器。
    static QString loginConfigurationError();

    /// 当前账号是哪一种。
    ///
    /// NOTE: 判据只有一个 —— 盘上那份 Minecraft 凭据里有没有 `kind: authlib`，以及是不是
    /// 离线账号（离线那份本来就没有凭据）。界面拿它分流：披风 / 皮肤那些只属于微软的接口、
    /// 以及启动时要追加的 `-javaagent:`，都按它分。
    enum class AccountKind {
        None,       ///< 没登录
        Microsoft,  ///< 微软正版账号
        Offline,    ///< 离线账号（只有名字）
        Authlib,    ///< 第三方认证账号（Yggdrasil / authlib-injector）
    };
    AccountKind accountKind() const { return m_accountKind; }

    /// 第三方账号的认证服务器显示名 / API 根。不是第三方账号时为空。
    QString authlibServerName() const { return m_authlibServerName; }
    QString authlibServerUrl() const { return m_authlibServerUrl; }

    ///
    /// 启动游戏要追加的 JVM 参数（第三方账号那一条 `-javaagent:`）。
    ///
    /// NOTE: 由 loadSavedToken() / refreshAuthlibSession() 在拿令牌那一步准备好（那时候已经
    /// 有一发同步请求了，顺拿 agent 不多一次等待）；不是第三方账号时为空。
    QStringList authlibAgentArguments() const { return m_authlibAgentArgs; }

    /**
     * @brief 第三方认证登录（同步）。
     * @param serverInput 用户填的地址（`littleskin.cn` 这种也收，见 AuthlibClient）。
     * @param username 用户名或邮箱。@param password 密码（只活在这次请求的内存里）。
     * @param errorMessage 失败时的原因（已经是可以直接给用户看的中文）。
     * @return 登录、落盘、收进列表都成功才返回 true（当前账号切到它）。
     */
    bool loginAuthlib(const QString &serverInput, const QString &username,
                      const QString &password, QString *errorMessage);

    /// 把用户填的地址解析成一台通过校验的认证服务器（不登录、不存任何东西）。
    /// 界面拿它做"最终地址确认"那一步；错误文案和 loginAuthlib() 那份逐字一致。
    bool resolveAuthlibServer(const QString &serverInput, AuthlibServer *out,
                              QString *errorMessage,
                              AuthlibClient::Failure *failure = nullptr);

    /**
     * @brief 登录流程是不是正在走（点了按钮、用户代码还没换成令牌）。
     * @return 是则 true.
     *
     * NOTE: 界面拿它决定登录按钮的样子（灰掉 +「正在登录…」），**不自己再存一个副本** ——
     * 两边各存一个就会出现"按钮说在登录、实际早就不等了"这种状态。
     * 它由设备代码自己的有效期兜底：代码过期（或用户拒绝、账号被拦）时这一趟会发一次
     * loginFailed()，按钮不会永远灰着。
     */
    bool loginInFlight() const;

    /**
     * @brief 拿一个能启动游戏的 Minecraft access_token；剩余不足 6 小时（或已过期）时重新刷新。
     * @param errorMessage 可选。失败时写进一句**能直接给用户看**的失败原因（"没登录过"
     * 和"登录过期了换不出来"是两回事，对应的话也不一样 —— 光返回空串的话，
     * 调用方只能笼统说一句"请先登录"，用户照做也还是登不上）。
     * @return Minecraft 令牌；没登录过、解不出来、或者刷新失败时返回空串。
     *
     * NOTE: 盘上 Minecraft 令牌剩余有效期 >= tokenRefreshWindowSecs（6 小时）时**不碰网络**，
     * 直接用它；不足 6 小时才去用盘上微软那份的 refresh_token 重新换（见 refreshMinecraftToken()）。
     */
    QString loadSavedToken(QString *errorMessage = nullptr);

    /// 返回当前已加载到内存中的 Minecraft access_token（不触发网络刷新；给断网离线游玩兜底用）。
    QString savedAccessToken() const { return m_accessToken; }

    /// 最近一次刷新失败的分类（成功或跳过刷新时为 None）。
    RefreshFailureKind lastRefreshFailureKind() const { return m_lastRefreshFailureKind; }

    /**
     * @brief 最近一次 loadSavedToken() 是不是**沿用了盘上那份会话**（刷新失败但没降级）。
     *
     * NOTE: 只在网络类失败、盘上那份还够用时为 true（见 canReuseStoredSession()）。
     * 调用方拿它补一句提示：令牌没换成新的，但游戏照常能进。
     */
    bool usedExistingToken() const { return m_usedExistingToken; }

    /// 当前账号是否因刷新令牌失效而被标记为「需要重新登录」。
    bool needsRelogin() const { return m_needsRelogin; }

    /// 根据 HTTP 状态码、网络错误与 OAuth error 字段对刷新失败进行分类（纯函数）。
    static RefreshFailureKind classifyRefreshFailure(int status, const QString &networkError,
                                                     const QString &oauthError = QString());

    /// 测试专用：把登录链、设备代码与令牌端点指到本机模拟服务端（默认全部为空 = 官方配置）。
    static void setEndpointOverridesForTest(const EndpointOverrides &overrides);

    /// 盘上那张 Minecraft 令牌**离到期还有多少秒**。
    ///
    /// NOTE: `-1` = 没有令牌、或者认不出到期时刻（凭据缺字段、从没登录过）—— 调用方把它
    /// 当成"该换一张了"处理就行：真换不出来的原因由 loadSavedToken() /
    /// refreshMinecraftToken() 说得更具体（从没登录过 / 凭据不完整 / 被 XSTS 挡了）。
    ///
    /// NOTE: 比的是**去掉那 30 秒余量之后**的时刻（见 applyMinecraftTokenData()）——
    /// 这里给出的"还剩多少"因此已经把那 30 秒算进去了，调用方不用再减。
    int tokenSecondsLeft() const;

    /// 剩余有效期**不到这个数**就该换一张了（6 小时）。
    ///
    /// 为什么不是"等它真的过期"：一张 Minecraft 令牌能用 24 小时，而"能不能启动游戏"问的是
    /// **点启动那一刻**。启动器很可能开着不关（用户挂着它过夜、第二天点启动），那时候按
    /// "还没过期"放过去的就是一张只剩几分钟的令牌 —— 用户要的是"这趟走得顺"，不是
    /// "这一毫秒还没过期"。6 小时是刷新窗口：过期时间小于 6 小时就刷新。
    static constexpr int tokenRefreshWindowSecs = 6 * 60 * 60;

    /**
     * @brief 用盘上的微软 refresh_token 把整条链重走一遍，拿一份新的 Minecraft 令牌。
     * @param errorMessage 可选。失败时写进一句能直接给用户看的原因。
     * @return 成功返回 true（新令牌已经落盘、也在成员里）。
     *
     * NOTE: 刷新用的 refresh_token 是**从盘上重新读的**，没有任何成员缓存它 ——
     * 多一份内存副本就是多一份会和盘上失配的东西。
     */
    bool refreshMinecraftToken(QString *errorMessage = nullptr);

    /**
     * @brief 盘上的凭据被换掉了（多账号切换），重新读一遍。
     *
     * NOTE: 只读盘，**不碰网络**（走 applyMinecraftTokenData()）—— 换账号那一刻能立刻
     * 显示出新账号的名字就够了，令牌过没过期是启动那一刻刷新才知道的事
     * （那时失败会有弹窗说清原因）。切完之后盘上那份的 uuid/名字是**新账号**的，
     * 所以这里读得进来；读不进来（副本坏了）就退回未登录，不保留上一个人的状态。
     */
    void reloadStoredAccount();

    /**
     * @brief 把当前玩家设成一个**离线名字**（切到离线账号时用）。
     * @param name 离线账号的名字。空串退回占位值 "Player"。
     *
     * NOTE: 顺手把 uuid 和令牌一起清掉 —— 离线身份没有在线那一半。不清的话底栏会说
     * "离线登录"、而 --uuid 里还发着上一个人的 uuid，游戏里那套身份就是两个人的
     * 拼盘。清完 loggedIn() 变成 false，这是对的：盘上**确实**没有可用的账户。
     */
    void setOfflinePlayer(const QString &name);

    /**
     * @brief 启动游戏时写进 --username 的那个名字。
     * @return 登录过就是 Minecraft 档案里的真名（登录那一刻和每次开窗时从盘上读回来的
     * 那份都算）；没登录过就是占位值 "Player"。
     * 同一个值也是底栏左下的用户名和头像首字母（MainWindow::updateBottomBar）。
     */
    QString playerName() const;

    /**
     * @brief 现在是不是有一个登录好的账户（盘上有 Minecraft 令牌，或本次会话刚登过）。
     * @return 是则 true.
     *
     * NOTE: 判据是"有没有档案"而不是"令牌还有没有过期" —— 令牌过期后重走一遍链就能续上，
     * 账户还在。界面拿它决定按钮写「微软登录」还是「重新登录」。
     */
    bool loggedIn() const;

    /**
     * @brief 启动游戏时写进 --uuid 的那个账户 UUID（带横线的标准写法）。
     * @return 登录过就是档案里的 UUID；没登录过是空串（调用方自己兜底）。
     *
     * NOTE: 档案里给的是**不带横线**的 32 位十六进制（profile.id），游戏命令行要的是
     * 带横线的那种，转换在 dashedUuid() 里。
     */
    QString playerUuid() const;

    /**
     * @brief 把不带横线的 UUID 补成标准写法（8-4-4-4-12）。
     * @param raw 32 位十六进制，带不带横线都收。
     * @return 标准写法；长度不对时返回空串 —— 宁可不给，也不拼一个"看起来像"的假 UUID
     * （一个错的 UUID 到了正版服上比没有更难查）。
     *
     * NOTE: 做成静态纯函数是为了能在验证工程里钉住（真机上要登录一次才看得到档案里的值）。
     */
    static QString dashedUuid(const QString &raw);

    /**
     * @brief XSTS 拒绝授权时的 XErr 码翻成一句能直接给用户看的中文。
     * @param xerr 响应里的 XErr；0 或认不出来的码走最后那条兜底说法。
     * @return 中文说明（**含**该怎么办）。
     *
     * NOTE: 参数是 qint64 不是 int —— 这些码比 INT_MAX 还大（2148916233），收成 int 就是
     * 负数、认不出来，一律走兜底。
     * 这几个码是这条链上最可能真的挡住人的地方（国内用微软账户的玩家大多折在这里，
     * 因为它的判据是"有没有注册过 Xbox 账户"，而这跟有没有买 Minecraft 无关）。
     * 做成静态纯函数是为了能在验证工程里逐条钉住，不用真去连一次微软。
     */
    static QString xstsErrorMessage(qint64 xerr);

    /**
     * @brief login_with_xbox 回 403 时，判断正文里那句 errorMessage 是不是"这个 Azure
     * 应用没被 Mojang 批准"。
     * @param bodyMessage 响应正文里的 errorMessage 字段（没有就传空串）。
     * @return 一句能照着做的中文说明；**不是**这种情况返回空串，调用方走通用的那套说法。
     *
     * NOTE: 这是 真机上真正卡住登录的那一步 —— 前面整条链（微软 OAuth →
     * Xbox Live → XSTS）全过，只有 login_with_xbox 回 403 + "Invalid app
     * registration, see https://aka.ms/AppRegInfo"。它不是令牌坏了、也不是账号有问题，
     * 而是这个 Azure 应用**不在 Mojang 的名单上**：要拿 App ID 去
     * https://aka.ms/mce-reviewappid 申请批准（要等）。通用那套只报得出"HTTP 403"，
     * 用户对着一个状态码猜不出该做什么。
     * 做成静态纯函数是为了能在验证工程里钉住 —— 真机上要先有一个没被批准的应用。
     */
    static QString appRegistrationHint(const QString &bodyMessage);

    /**
     * @brief OAuth 令牌端点（/oauth20_token.shtml）失败时，把响应里那两个字段翻成一句
     * 能直接给用户看的中文。
     * @param code 响应里的 error 字段（如 invalid_grant）；没有就传空串。
     * @param description 响应里的 error_description 字段。
     * @param what 这一步在做什么（"刷新微软令牌失败"这种），拼在这句话最前头。
     * @return 一句中文说明；**两个字段都是空的**时给空串，调用方走通用那套说法。
     */
    static QString oauthErrorText(const QString &code, const QString &description,
                                  const QString &what);

signals:
    // NOTE: 这几条在 MainWindow 里都接上了：登录失败不能只写进日志，启动器界面上也得有反应。
    // loginFailed 的正文是**给用户看的**，接收方要拿它弹窗（产品约定：挡住操作的
    // 错误必须弹窗，不能只写日志）。
    void loginStarted();
    /// 用户代码拿到了。接收方要把它摆给用户（复制到剪贴板）并打开 verificationUri 那个
    /// 验证页。@param expiresInSecs 这组代码还能用多少秒。
    void deviceCodeReady(const QString &userCode, const QUrl &verificationUri, int expiresInSecs);
    void loginSucceeded(const QString &playerName);
    void loginFailed(const QString &errorMessage);
    /// 登录或续期拿到玩家档案后发出：@param uuid 档案里的账户 UUID（不带横线），
    /// @param profileBody 档案响应原样字节（含 `capes[]`）。主窗口把它交给披风列表缓存落盘。
    /// NOTE: 认证层不反过来依赖 `SkinApi` 的实例，也不解析披风；解析和缓存归皮肤那一层。
    void playerProfileFetched(const QString &uuid, const QByteArray &profileBody);
    /// 某个账号的「需要重新登录」标记变了（打上或清掉）。账号页据此刷新列表。
    void needsReloginChanged();

private:
    /// 改账号列表里的「需要重新登录」标记；标记真的变了才发 needsReloginChanged()。
    void persistNeedsRelogin(const QString &uuid, bool required);

    /// 把一轮登录的临时状态收干净：停轮询、丢掉 device_code、复位忙态。
    /// **不发任何信号** —— 成功和失败两条收尾各自决定说什么。
    void resetLoginAttempt();

    /// 停掉轮询定时器，并放弃手里那一发还没回来的轮询请求。
    void stopPolling();

    /// 安排下一次轮询（单次定时器，不阻塞线程）。
    void schedulePoll(int delayMs);

    /// 往令牌端点发一发设备代码轮询。
    void pollDeviceToken();

    /// 轮询答复回来之后的全部判断：pending / slow_down / 拒绝 / 过期 / 成功 / 网络错误。
    void handlePollReply(QNetworkReply *reply, quint64 generation);

    /// 网络错误或认不出来的答复：连续 3 次以内退避重试，超过就把 reason 拼进定稿那句话。
    void retryDeviceCodePoll(const QString &reason);

    /// 轮询拿到了令牌：落盘，然后走 Xbox → XSTS → Minecraft 那条链，最后发结果。
    void finishLoginWithToken(const QJsonObject &tokenData, quint64 generation);

    /// 这一趟登录的失败收尾（清换人留下的微软槽、把内存退回与盘一致、发 loginFailed()）。
    void finishLoginFailure(const QString &failureMessage);

#ifndef Q_OS_LINUX
    /// 微软令牌响应 → 落盘。成功时把 access_token 交给 *accessToken。
    ///
    /// 设备代码这一版和原来回调那一版**这一段是同一个做法**：覆盖微软槽之前先把当前账号
    /// 收进列表（凭据留一份），再把 minecraft 槽清掉（两个槽不再可能错配），然后写微软槽。
    bool adoptMicrosoftToken(const QJsonObject &tokenData, QString *accessToken,
                             QString *errorMessage);
#endif

    /// 微软令牌过期时用 refresh_token 换一份新的。写回盘上时保住旧的 refresh_token
    /// （响应里没带新的那种情况）。**不会**顺手把 Minecraft 那条链也走一遍。
    bool requestMicrosoftTokenRefresh(const QString &refreshToken, QString *accessToken,
                                      QString *errorMessage,
                                      const QString &expectedActiveUuid = QString(),
                                      RefreshFailureKind *failureKind = nullptr);

    // Linux 新登录等凭据保存成功再分发档案，原始档案不写进令牌。
    struct PendingLogin {
        QJsonObject minecraft;
        QByteArray profileBody;
    };

    /// 微软 access_token → Xbox Live → XSTS → Minecraft 令牌 → 玩家档案。整条链走通才
    /// 返回 true：中途任何一步失败，**Minecraft 那份令牌和玩家名一个都不写**
    /// （半截的登录状态比没登录更难查）。
    ///
    /// NOTE: 这条链**不清**微软那份令牌：refresh_token / access_token 在链之前就已经落盘
    /// （见 adoptMicrosoftToken()，同文件实现里那段 NOTE 也记着）。它单独用不了
    /// （是"下次续期用的凭据"、不是"已登录"），但盘上确实有它。
    bool runMinecraftChain(const QString &microsoftAccessToken, QString *errorMessage,
                           const QString &expectedActiveUuid = QString(),
                           RefreshFailureKind *failureKind = nullptr, PendingLogin *fetched = nullptr);
    bool requestXboxLiveToken(const QString &microsoftAccessToken, QString *xblToken,
                              QString *userHash, QString *errorMessage,
                              RefreshFailureKind *failureKind = nullptr);
    bool requestXstsToken(const QString &xblToken, QString *xstsToken, QString *userHash,
                          QString *errorMessage, RefreshFailureKind *failureKind = nullptr);
    bool requestMinecraftToken(const QString &userHash, const QString &xstsToken,
                               QString *mcToken, int *expiresIn, QString *errorMessage,
                               RefreshFailureKind *failureKind = nullptr);
    bool fetchPlayerProfile(const QString &mcToken, QString *name, QString *uuid,
                            QString *errorMessage, RefreshFailureKind *failureKind = nullptr,
                            QByteArray *profileBody = nullptr);

    bool storeMicrosoftTokenData(const QJsonObject &tokenData);

    /// 第三方账号的启动前检查：重验服务器元数据 → validate → 必要时
    /// refresh → 准备 agent。
    bool refreshAuthlibSession(QString *errorMessage);

    /// 刷新失败时能不能沿用盘上那份会话（只认网络类失败，见 .cpp）。
    bool canReuseStoredSession() const;

    /// 下载（或者按哈希复用）authlib-injector，并把 `-javaagent:` 那一发参数准备好。
    bool prepareAuthlibAgent(const AuthlibServer &server, QString *errorMessage,
                             AuthlibClient::Failure *failure = nullptr);
    bool storeMinecraftTokenData(const QString &mcToken, int expiresIn, const QString &name,
                                 const QString &uuid, std::optional<bool> ownsJava);
    QJsonObject loadMicrosoftTokenData() const;
    QJsonObject loadMinecraftTokenData() const;
    /// 把盘上那份 Minecraft 令牌应用到成员上（含档案名）。**不碰网络** ——
    /// 所以开窗时调它是安全的（构造函数里就调了一次，用来把上次登录的名字显示出来）。
    bool applyMinecraftTokenData(const QJsonObject &tokenData);

    QString m_playerName;   // 登录过是真名，没登录是 "Player"，见 playerName()
    QString m_uuid;         // 档案里的账户 UUID（不带横线）；空 = 没登录。见 loggedIn()
    QString m_accessToken;  // 最近一次拿到/应用到成员上的 **Minecraft** access_token
    /// 当前账号的种类，以及第三方账号那两格。见 accountKind() / authlibAgentArguments()。
    AccountKind m_accountKind = AccountKind::None;
    QString m_authlibServerName;
    QString m_authlibServerUrl;
    QStringList m_authlibAgentArgs;
    // NOTE: refresh_token **不在这里存一份** —— 刷新时直接用 loadMicrosoftTokenData() 从盘上
    // 读（见 refreshMinecraftToken()），多一个成员就是多一份会和盘上失配的副本。
    QDateTime m_tokenExpiry;  // 比 expires_in 提前 30 秒到期，见 applyMinecraftTokenData()
    QNetworkAccessManager *m_networkManager;
    // 设备代码流程的三个成员：手里那组代码、它的到期时刻、当前轮询间隔（毫秒）。
    // NOTE: device_code 是**密钥材料**（拿着它就能把令牌换走），只在内存里活着、
    // 取消或收尾时立刻清掉，也不进日志（登记进 SecretRedactor）。
    QString m_deviceCode;
    qint64 m_deviceCodeDeadlineMs = 0;
    int m_pollIntervalMs = 0;
    /// 连续多少次轮询没拿到有用的答复（网络错误或认不出来的错误）。见 retryDeviceCodePoll()。
    int m_consecutivePollFailures = 0;
    // 登录流程在走：从 loginMicrosoft() 起，到拿到令牌走完那条链、或失败、或取消为止。
    // 见 loginInFlight()。
    bool m_loginInFlight = false;
    // 令牌已经到手、正在走那条同步链。这一位挡的是"链走到一半又从外面开一轮登录"：
    // 旧代码靠回调处理函数的同一个判据挡重入，回调没了之后这条链是唯一的阻塞段。
    bool m_finishingLogin = false;
    // 只有 adoptMicrosoftToken() 会把它点起来（不是 requestMicrosoftTokenRefresh() ——
    // 那条路刷新的是**同一个**账号的令牌，覆盖了也是它自己的，清掉等于把好好的凭据扔了）。
    // 用它把两种失败分开：**换了别人**的那种失败收尾时得把微软槽一起清掉，否则下一次启动
    // 会拿这份"没头没尾"的凭据把登录悄悄补完，人不知鬼不觉地换成新账号（见
    // finishLoginFailure() 里失败那一支的 NOTE）。登录开始时复位。
    bool m_microsoftTokenOverwritten = false;
    // 轮询的单次定时器（懒创建）。不阻塞线程：等用户去别处输代码的那段时间里，
    // 事件循环照常转。
    QTimer *m_pollTimer = nullptr;
    // 还在路上的那一发轮询。取消时要能把它丢掉（见 stopPolling()）。
    QNetworkReply *m_pollReply = nullptr;
    // 第几轮登录。取消或重开都会 +1：答复回来时对不上号就直接丢掉，一句话都不说
    // （abort 之后 still 可能已经排进事件队列，这是最后一道闸）。
    quint64 m_loginGeneration = 0;
    RefreshFailureKind m_lastRefreshFailureKind = RefreshFailureKind::None;
    bool m_needsRelogin = false;
    /// 最近一次 loadSavedToken() 沿用了盘上那份会话（见 usedExistingToken()）。
    bool m_usedExistingToken = false;
};
