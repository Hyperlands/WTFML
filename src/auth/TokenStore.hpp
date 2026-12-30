/**
 * @file TokenStore.hpp
 * @brief 登录凭据落盘的唯一字节格式：QSettings 里那几个键的名字，加上「明文 JSON →
 * base64 → 保护」这一层。
 * @note 单独成文件、集中编解码的理由是处理多账号：盘上不止当前账号一份凭据，还有
 * `SavedAccounts` 里那些账号的副本，它们必须和活动槽是同一套字节格式 ——
 * 换账号只是把这套字节搬到别处，不必写两套编解码。
 *
 * 【盘上的键名】
 * - `MicrosoftTokenData` / `MinecraftTokenData`：**活动槽**，也就是这次启动会用的
 * 令牌（用于启动游戏、刷新、换皮肤披风）
 * - `SavedAccounts`：多账号列表（`{"accounts":[…]}`，每一项是对应账号的两份凭据副本）。
 * - `CurrentAccountUuid`：列表里哪一个是当前账号。
 * 后两个只有 AccountStore 会用到。
 *
 * 【格式】
 * 以 kTokenMagic 开头 → 后面是 DPAPI 密文
 * 其它 → 旧的 XOR 混淆（下次写盘自动升级成新格式）
 *
 * NOTE: 这一层的单元测试在 mw_check 的 R / R2 节（R = 旧格式还读得出，R2 = 新格式
 * 往返，写盘之后盘上是 kTokenMagic 开头那串）。无需在别处再写一遍解码器去验证它。
 */

#pragma once

#include <QByteArray>
#include <QJsonObject>
#include <QString>
#include <QVariantMap>

class TokenStore {
public:
    // 键名
    static QString microsoftKey() { return QStringLiteral("MicrosoftTokenData"); }
    static QString minecraftKey() { return QStringLiteral("MinecraftTokenData"); }
    static QString accountsKey() { return QStringLiteral("SavedAccounts"); }
    static QString currentUuidKey() { return QStringLiteral("CurrentAccountUuid"); }

    // ---------- 保护层 ----------
    // 落盘前：明文（base64 之后的 JSON）→ 盘上要写的字节。
    // Windows 使用 DPAPI；失败返回空并拒绝写入，保留原凭据。
    // 旧混淆仅用于兼容读取，不在 Windows 加密失败时回退。
    static QByteArray protect(const QByteArray &plain);

    /// @param stored 从盘上读回来的数据
    /// @brief 自动区分新格式和旧的混淆值。解不开返回空。
    static QByteArray unprotect(const QByteArray &stored, bool allowUnlock = true);

    /// 供账号事务预先编码凭据，或读取单独保留的旧凭据。
    static QByteArray encodeJson(const QJsonObject &json);
    static QJsonObject decodeJson(const QByteArray &stored, bool *readableOut,
                                  bool allowUnlock = true);

    /// @brief 把一份 JSON 按上面那个格式写进 QSettings 的某个键。写完 sync 一次并检查状态。
    /// @param errorOut 写失败的原因，默认空。
    static bool writeJson(const QString &key, const QJsonObject &json, QString *errorOut = nullptr);

    /// 切换账号时一起更新两个凭据槽和当前 UUID。空凭据表示清除，该次有新列表才传 accounts。
    static bool writeAccountState(const QJsonObject &microsoft, const QJsonObject &minecraft,
                                  const QString &uuid, QString *errorOut,
                                  const QJsonObject &accounts = {});

    /// 同步提交账号设置并在失败时整组恢复。凭据必须预先加密，空 QVariant 表示删除。
    static bool writeAccountSettings(const QVariantMap &values, QString *errorOut);

    /// @brief 读回一份 JSON。
    /// @return QJsonObject() 空对象表示键不存在/无法解析/解析出来不是对象。
    static QJsonObject readJson(const QString &key);

    /// @brief readJson() 的内层
    /// @param readableOut 盘上数据确实不存在而不是无法解析 → true，否则false
    /// @note 为什么非要分：AccountStore 写方拿空对象当底子写回去，
    ///     覆盖掉整格，只要没登录/没数据的 reader 继续用 readJson() 就行。
    static QJsonObject readJsonChecked(const QString &key, bool *readableOut,
                                       bool allowUnlock = true);

    /// @brief 盘上有没有这个键（空字节也算没有）。
    static bool hasValue(const QString &key);

    /**
     * @brief 把某个键从盘上删掉。
     * @return 确实删掉了才返回 true，拿不到目录锁 / 写盘失败都返回 false（R13）。
     * @param errorOut 失败的原因，默认为空。
     * @note 只有 AccountStore 删当前账号 / 登出时会用到 —— 退出登录必须
     * 真实把字节删掉，而不是写一个空值（留空值会多出一种状态）。
     */
    static bool clear(const QString &key, QString *errorOut = nullptr);

    /// @brief 盘上键的原始字节。写坏了原样放回去用（R15）。
    static QByteArray rawValue(const QString &key);

    /// @brief 把原始字节原样放回某个键（@p stored 为空 ⇒ 删掉那个键）
    /// @return 成功返回 true。
    static bool writeRaw(const QString &key, const QByteArray &stored,
                         QString *errorOut = nullptr);
};
