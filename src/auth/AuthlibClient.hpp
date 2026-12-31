/**
 * @file AuthlibClient.hpp
 * @brief 第三方认证（Yggdrasil / authlib-injector）的客户端：服务器校验、登录、续期、
 * 以及启动游戏时那个 `-javaagent:` 参数。
 * @note 这一层的边界：
 * - 认证服务器必须提供签名公钥。声明 `feature.enable_mojang_anti_features: true` 时，
 *   Mojang 的服务器黑名单、多人游戏与 Realms 权限检查仍由 Mojang 自己的接口答复；
 *   没有声明的服务器会在登录确认页提示 authlib-injector 可能接管这部分查询。
 * - 第三方令牌只对这台认证服务器有效，**不能**拿去调 api.minecraftservices.com
 *   （皮肤、披风那几条路按账号类型分流，见 AuthManager::accountKind()）。
 * - 请求全是同步的（`net/HttpClient`），调用方是界面上的登录按钮或一次启动，本来就等结果。
 *
 * 盘上那份凭据的形状（`kind` 那一格是它和微软账号的分界）见 payload()。
 */

#pragma once

#include <QByteArray>
#include <QCoreApplication>
#include <QJsonObject>
#include <QString>
#include <QStringList>
#include <QUrl>

class QNetworkAccessManager;

/// 一台通过校验的认证服务器。
struct AuthlibServer {
    QUrl apiRoot;
    QString serverName;
    QStringList skinDomains;
    /// 认证服务器是否声明由 Mojang 自己处理反特性检查。老一些的皮肤站（例如 MUA）
    /// 没有这项声明，登录时必须明确提示用户。
    bool antiFeaturesEnabled = false;

    bool isValid() const { return apiRoot.isValid() && !serverName.isEmpty(); }
};

/// 一次登录换到的令牌与角色。
struct AuthlibSession {
    QString accessToken;
    QString clientToken;
    /// 角色名（`selectedProfile.name`），也是游戏里的 `--username`。
    QString name;
    /// 角色 UUID，32 位十六进制、不带横线（游戏命令行那边再补横线）。
    QString uuid;
    /// 登录时确认的地址，随会话保存，续期和撤销时都得匹配。
    QUrl apiRoot;
};

class AuthlibClient {
    Q_DECLARE_TR_FUNCTIONS(AuthlibClient)

public:
    /// 失败分类。和 AuthManager::RefreshFailureKind 的判据一一对应：
    /// 网络问题允许重试，凭据失效必须重新登录。
    enum class Failure {
        None,
        Network,           ///< 连不上、超时、429、5xx
        Rejected,          ///< 服务器明确拒绝（密码错、参数错）
        ReloginRequired,   ///< 令牌失效，必须重新登录
        Other,             ///< 认不出来的答复
    };

    /// 元数据正文的读取上限（一台认证服务器的 `/api/yggdrasil` 不过几 KB）。
    static constexpr int kMaxMetadataBytes = 512 * 1024;
    enum class Resolution { Discover, Confirmed };

    // ---------- 地址与服务器 ----------

    /**
     * @brief 把用户填的地址规范成 HTTPS 的 API 根。
     * @return 规范化后的地址；不合格返回空串并写原因。
     *
     * 规则：缺协议按 https 补；只收 https；拒绝 userinfo、query、fragment；去掉末尾的 `/`。
     */
    static QString normalizeApiRoot(const QString &input, QString *error = nullptr);

    /**
     * @brief 解析出最终 API 根并校验它的元数据。
     *
     * 先 GET 用户给的地址，按 `X-Authlib-Injector-API-Location` 逐跳跟（最多 3 跳，每一跳都
     * 重新按上面那套规则校验）；然后读最终地址的元数据，交给 parseServerMetadata() 判。
     * @param input 用户填的地址（`littleskin.cn` 这种也收）。
     * @param mode 仅首次发现允许变更地址，确认后必须沿用原地址。
     */
    static bool resolveServer(QNetworkAccessManager *manager, const QString &input,
                              AuthlibServer *out, QString *error = nullptr,
                              Failure *failure = nullptr, Resolution mode = Resolution::Discover);

    /**
     * @brief 校验一份 `/api/yggdrasil` 元数据（纯函数，验证工程直接喂字节）。
     *
     * 必须有 PEM 签名公钥。标准字段在 `meta` 对象中，兼容早期根级字段。
     */
    static bool parseServerMetadata(const QUrl &apiRoot, const QByteArray &raw,
                                    AuthlibServer *out, QString *error = nullptr);

    // ---------- 登录与会话 ----------

    /// POST `/authserver/authenticate`。密码只活在这一发请求的内存里，不落盘、不写日志。
    static bool login(QNetworkAccessManager *manager, const AuthlibServer &server,
                      const QString &username, const QString &password, AuthlibSession *out,
                      QString *error = nullptr, Failure *failure = nullptr);

    /// POST `/authserver/refresh`。`clientToken` 必须和登录时那份相同，否则服务器会拒绝。
    static bool refresh(QNetworkAccessManager *manager, const AuthlibServer &server,
                        const AuthlibSession &session, AuthlibSession *out,
                        QString *error = nullptr, Failure *failure = nullptr);

    /// POST `/authserver/validate`：204 = 还能用，403 = 失效。
    static bool validate(QNetworkAccessManager *manager, const AuthlibServer &server,
                         const AuthlibSession &session, bool *valid,
                         QString *error = nullptr, Failure *failure = nullptr);

    /// POST `/authserver/invalidate`：尽力而为（登录成功但凭据没能落盘时调），失败只记日志。
    static void invalidate(QNetworkAccessManager *manager, const AuthlibServer &server,
                           const AuthlibSession &session);

    // ---------- 盘上那份凭据的形状 ----------

    /// 活动槽 / 账号列表里这一份是不是第三方认证账号。
    static bool isAuthlibPayload(const QJsonObject &payload);

    /// 会话 + 服务器 → 要落盘的那份 JSON（`kind` 是分界，见 .cpp）。
    static QJsonObject payload(const AuthlibServer &server, const AuthlibSession &session);

    /// 从落盘那份 JSON 里读回会话与服务器；缺字段返回 false。
    static bool sessionFromPayload(const QJsonObject &payload, AuthlibSession *out);
    static bool serverFromPayload(const QJsonObject &payload, AuthlibServer *out);

    // ---------- 启动游戏的 Java Agent ----------

    /// authlib-injector 的固定版本（升版本时三处一起改：版本号、SHA-256、下载地址）。
    static QString agentVersion();
    /// 上面那个版本的 SHA-256（小写十六进制）。下载之后逐字节核对，不符就不落盘。
    static QString agentSha256();
    /// 这个版本的落点：`<本地数据根>/authlib-injector/authlib-injector-<版本>.jar`。
    static QString agentJarPath();

    /**
     * @brief 盘上那份 agent JAR 哈希对不对得上（**不联网**）。
     * @return JAR 的绝对路径；没有 / 改过 / 下了一半都返回空串。
     *
     * NOTE: 刷新失败时用它把 agent 参数装回来（见 AuthManager::refreshAuthlibSession()）——
     * 那条路不许再发请求。
     */
    static QString localAgentJar();

    /**
     * @brief 拿到可用的 agent JAR：盘上那份哈希对就直接用，否则从上游固定版本下载。
     * @return JAR 的绝对路径；失败返回空串并写原因。
     * @param failure 失败分类：下载不下来（连不上、超时、HTTP 非 200）算 Network，
     * 校验和 / 写盘这类算 Other。
     */
    static QString ensureAgentJar(QNetworkAccessManager *manager, QString *error = nullptr,
                                  Failure *failure = nullptr);

    /// 拼 `-javaagent:<jar>=<apiRoot>`。`-Dauthlibinjector.yggdrasil.prefetched` 不用：
    /// 那需要把整份元数据塞进命令行，而 agent 自己会按这个地址取，少一处会过期的副本。
    static QString agentArgument(const QString &jarPath, const QUrl &apiRoot);

    /// HTTP 失败 → 一句能直接给用户看的中文（Yggdrasil 的 `errorMessage` 会带出来）。
    static QString errorText(int status, const QByteArray &raw, Failure *failure = nullptr);

private:
    static bool matchesSession(const AuthlibServer &server, const AuthlibSession &session,
                               QString *error, Failure *failure);
};
