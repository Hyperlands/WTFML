/**
 * @file AccountStore.hpp
 * @brief 多账号：盘上存着好几个账户各自的登录凭据，其中一个是"当前账号"。
 * @note **活动槽**和**列表**是两回事，这是这个文件全部设计的出发点：
 * - 活动槽 = `MicrosoftTokenData` / `MinecraftTokenData` 那两个键。**登录链、
 * 启动游戏、换皮肤披风读的都是它**，一个字都没改（AuthManager 照旧）。
 * - 列表 = `SavedAccounts` 这个键，装的是"每个账号各自那一份凭据副本"。
 *
 * "当前账号"于是**不是**一份额外状态：谁的两个键躺在活动槽里，谁就是当前账号
 * （`CurrentAccountUuid` 只是把这个事实记下来给界面看，读的时候以活动槽为准）。
 * 这样启动路径上没有任何新东西要读 —— 换账号不会给"能不能启动"这件事引入新的失败点。
 *
 * Linux 的离线账号另外保存在本地设置。选择离线账号时暂停使用活动槽，
 * 切回微软账号或完成新的微软登录后恢复使用活动槽。
 *
 * 【为什么副本必须用 TokenStore 那套格式】
 *
 * 换账号 = 把那两个键换成另一个账号的那份字节。所以列表里的副本和活动槽里那份**本来就是
 * 同一种东西**，编解码只有 TokenStore 一处（见那边的文件头）。列表整份也是同一层保护：
 * DPAPI、绑定当前 Windows 用户。
 *
 * 【退出登录，和"删除账号"是两件事】
 *
 * - `logout()`（界面上是底栏账号面板那一行当前账号的「登出」按钮）：
 * **只**清活动槽（连同 `CurrentAccountUuid`），列表里那一项留着。之后就是**没登录**，
 * 界面自己会退回未登录那一档；点那一行的「选择」/「登录」就回来了。
 * - `remove()`：连列表项一起删。删掉的如果正好是当前账号，活动槽**也**一起清空 ——
 * 留着会让"当前账号不在列表里"变成一种说得通但没人想要的状态。
 *
 * 涉及当前账号时，列表和活动槽同批写入，写入失败后尝试整组回滚。
 */

#pragma once

#include <QJsonObject>

#include <QList>
#include <QString>

/// 列表里的一项。**只有显示用的字段**（uuid / 名字 / 收进来的时间），凭据字节不往外出。
struct SavedAccount {
    /// 不带横线的 32 位十六进制，和 AuthManager 内部存的那个形式一致（档案里给的就是它）。
    QString uuid;
    QString name;
    /// 最后一次把这份凭据收进列表的时刻（ISO）。给界面显示"什么时候存的"。
    QString savedAt;
    /// 盘上活动槽现在是不是这个人。由 AccountStore 按活动槽现算，**不是**存下来的字段。
    bool isCurrent = false;
    /// 这是一条**离线账号**：只有一个名字，盘上没有它的任何凭据。
    ///
    /// NOTE: 它的 uuid 不是微软给的，是按游戏自己那套离线规则从名字推出来的
    /// （见 offlineUuidFor()）—— 于是"uuid 即身份"这条约定对它照样成立，只是
    /// 身份的来源不一样：同一个名字在哪台机器上推出来都是同一个 uuid，重装启动器、
    /// 换台电脑，切过去还是同一个人。
    bool offline = false;
    /// 这是一条**第三方认证账号**（Yggdrasil / authlib-injector）：凭据属于那台认证服务器，
    /// 不是微软的。行里来源写服务器名，不写「微软账号」。
    bool authlib = false;
    /// 第三方认证服务器的显示名（serverName）。微软 / 离线账号为空。
    QString serverName;
    /// 刷新令牌是否已失效、必须重新登录（如微软返回 invalid_grant）。离线账号恒为 false。
    bool needsRelogin = false;
};

class AccountStore {
public:
    /// 列表里所有账号（按收进来的先后）。读不到/解不开一律当空列表，不抛。
    static QList<SavedAccount> accounts();

    /// 随加密的 Minecraft 凭据保存，只由微软登录链上的 Java 版权益查询写入。
    static constexpr QLatin1StringView javaEntitlementField{"java_entitlement_verified"};

    /// 为空时可使用离线账号。每次按本机保留的账号重新判断，断网也可用。
    static QString offlineRestriction();

    /// 有没有这个账号。
    static bool contains(const QString &uuid);

    /// 列表里这个账号的名字（没有就空串）。
    static QString nameOf(const QString &uuid);

    /// 当前账号是谁：**先看活动槽**（那份凭据属于谁）；活动槽是空的再看
    /// `CurrentAccountUuid` —— 而且只认它指向的那一项**是离线账号**的时候。
    ///
    /// NOTE: 为什么要分这两档：在线账号的"当前"是「凭据正躺在活动槽里」这个事实，
    /// 凭据没了就是没登录，不能凭一个记录键就说"当前是某某"；离线账号压根没有凭据，
    /// 它的"当前"只能靠那个记录键。两档都卡死之后，`CurrentAccountUuid` 就不可能
    /// 让一个已经退出登录的在线账号重新变成"当前"。
    static QString activeUuid();

    /// 在凭据落盘前检查 UUID 是否与已保存的身份冲突，空 apiRoot 表示微软账号。
    static bool acceptsIdentity(const QString &uuid, const QString &apiRoot, QString *errorOut);

    /**
     * @brief 把活动槽里那份凭据收进列表（登录成功之后调）。
     * @param errorOut 可选。写盘失败的原因。
     * @return 盘上确实有凭据、也确实写进列表了才返回 true。
     *
     * NOTE: uuid 和名字都**从凭据自己身上读**（Minecraft 那份里就有），不接受调用方传进来
     * —— 传进来的值和盘上的值一旦不一致，列表里就会出现一项点了切不过去的账号。
     * 同 UUID 仅在账号类型与认证服务器均匹配时就地更新。
     */
    static bool captureActive(QString *errorOut = nullptr);

    /**
     * @brief 切换当前账号：把列表里那个人的凭据写回活动槽（离线账号则是清空活动槽）。
     * @param errorOut 可选。失败的原因（那一项不在列表里、或者副本已经解不开了）。
     * @return 成功返回 true。成功后**调用方要记得**让 AuthManager 重新读一遍盘
     * （AuthManager::reloadStoredAccount()），否则内存里还是上一个人的名字。
     *
     * NOTE: 副本可能比活动槽旧（在这个账号里登录之后，令牌在别处又刷新过）—— 这里**不**
     * 判断新旧，直接把副本写回去。判据是"最后收进列表的那一份"，那是用户看得见的
     * 事实（列表上写着存于什么时候）；自己去比时间戳反而会出现"我明明切了、它却说
     * 没有更新的"这种说不清的状态。令牌过期了启动时会照常刷新（AuthManager 那条路）。
     *
     * NOTE: 目标是**离线账号**时相反 —— 它没有副本可写，切过去 = 清空活动槽 + 把"当前"
     * 记成它。旧账号的完整凭据须能保存到列表，写盘失败则取消切换。
     */
    static bool activate(const QString &uuid, QString *errorOut = nullptr);

    /**
     * @brief 从列表里删掉一个账号。
     * @param errorOut 可选。列表或凭据读写失败的原因。
     * @return 列表里本来有它、并且写盘成功才返回 true。
     *
     * NOTE: 删的正好是当前账号时**连同活动槽一起清空**（等于退出登录），理由见文件头。
     */
    static bool remove(const QString &uuid, QString *errorOut = nullptr);

    /**
     * @brief 退出登录：清掉盘上的登录状态，**账号本身留在列表里**。
     * @return 本来就有登录态、而且清干净了才返回 true（本来就没登录返回 false）。
     *
     * NOTE: 登出时保留列表里的账号。因此登出之后点那一行的
     * 「选择」/「登录」还能回来（清单里存着这个账号唯一的一份凭据副本，见 activate()）。
     * 想彻底不要这个账号走「删除所选」（那一条会连带把列表项删掉）。
     *
     * NOTE: 清活动槽之前**先把里面那份凭据收进列表**：
     * 登出这一下会把活动槽里那份 refresh_token 从盘上抹掉，而它可能比列表里那份**新**
     * （这个账号这一趟用着的时候刷新过令牌）。
     *
     * R8：收不进去**分两种**。活动槽里本来就没有完整凭据（没登录 / 缺了微软那半边）→
     * 清一遍是空操作，照常登出；可要是凭据齐着、只是列表读不出来 / 写盘失败 → 这次
     * **不登出、返回 false**（一个字节都不动）。清掉的话盘上再没有第二份 refresh_token，
     * 用户以为"账号还留在列表里点一下就能回来"，实际只能重新登录。
     *
     * R13：三个键**都真的清掉了**才返回 true。`TokenStore::writeAccountState()` 会报失败
     * （拿不到目录锁 / QSettings 写不进去）—— 那种情况下界面不能报"已退出登录"。
     *
     * NOTE: 三个键一起清（微软 / Minecraft / CurrentAccountUuid）。最后一个**必须**清：
     * activeUuid() 第二档只看 `CurrentAccountUuid` 是不是指向一个**离线**账号，登出的是
     * 离线账号时不清它，盘上就还是"当前是某某"。
     */
    static bool logout();

    /// 列表里那一项。找不到返回 false，*out 不动。
    static bool find(const QString &uuid, SavedAccount *out);

    /// 查询该正版账号是否已被标记为「需要重新登录」（刷新令牌失效）。离线账号或未找到返回 false。
    static bool needsRelogin(const QString &uuid);

    /// 更新列表里该正版账号的「需要重新登录」标记。找不到或离线账号时返回 false。
    static bool setNeedsRelogin(const QString &uuid, bool required, QString *errorOut = nullptr);

    /// 从名字推出来的离线 uuid（32 位小写十六进制，不带横线）。
    ///
    /// NOTE: 规则是 md5("OfflinePlayer:" + 名字)，再把版本位/变体位摆成 RFC 4122 的 v3
    /// —— 和游戏自己在离线模式下算的是**同一个值**。这里不另发明一套：两套算法
    /// 意味着同一个名字在启动器里和游戏里是两个身份，皮肤、存档、服务器白名单
    /// 会各认各的。
    static QString offlineUuidFor(const QString &name);

    /**
     * @brief 往列表里加一条离线账号，并**切到它**。
     * @param errorOut 可选。名字不合格时写原因（空的 / 有空白 / 太长）。
     * @return 名字合格、而且写盘成功才返回 true。
     *
     * NOTE: 加完顺手切过去 —— 这是"添加账号"这个动作在另一条路上的样子：走微软那套登录
     * 时，成功之后凭据就躺在活动槽里了，等于当场成了当前账号。离线账号要是只加不切，
     * 用户点完"添加"看到的唯一变化是多了一行，还得再点一次"切换到所选" —— 同一个
     * 按钮两种结果，那才是真的费解。
     * 切过去 = 清空活动槽（离开在线身份）+ 记下当前是它，和 activate() 那条路完全
     * 一样。当前那个在线账号**不会丢**：凭据还在列表里，点一下就回来了。
     */
    static bool addOffline(const QString &name, QString *errorOut = nullptr);

    /// 这一项是不是离线账号。不在列表里也返回 false。
    static bool isOffline(const QString &uuid);

#ifdef Q_OS_LINUX
    /// 账号页被动检测是否有需要打开的旧账号。
    static bool hasAccountsToUnlock();
    /// 用户主动恢复时请求系统解锁。后台执行，不改设置。
    static QString unlockSavedOnlineAccounts();
    /// 密钥环解锁后合并可恢复的账号，保留其余密文。
    static QString restoreSavedOnlineAccounts();
    /// 授权和游戏档案均成功后，一起保存新凭据和原密文备份。
    static bool saveMicrosoftLogin(const QJsonObject &microsoft, const QJsonObject &minecraft,
                                   QString *errorOut);
    /// 离线账号选中或退出后，活动槽里的微软凭据保留到下次主动切换。
    static bool onlineSlotSelected();
    static bool selectOnlineSlot(const QString &uuid, QString *errorOut = nullptr);
    static bool preserveParkedAccount(QString *errorOut);
#endif
    /// 这一项是不是第三方认证账号。不在列表里也返回 false。
    static bool isAuthlib(const QString &uuid);

    /**
     * @brief 把一份第三方认证凭据写进活动槽，并收进列表（登录成功之后调）。
     * @param payload 见 AuthlibClient::payload()：`kind` = authlib，带 api_root / server_name。
     * @param errorOut 可选。写盘失败的原因。
     * @return 活动槽和列表都写成功才返回 true。
     *
     * NOTE: 活动槽的**微软键会被清掉** —— 第三方账号没有那一半，留着上一个账号的
     * refresh_token 就是"换了人又没换到底"（和 activate() 切到第三方账号同一句理由）。
     * 清不掉或收不进列表时，活动槽恢复成调用前那份，不留在"登录了但列表里没有"的状态。
     */
    static bool addAuthlib(const QJsonObject &payload, QString *errorOut = nullptr);
};
