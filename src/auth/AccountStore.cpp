/**
 * @file AccountStore.cpp
 * @brief 多账号列表的实现（见 .hpp 里那三段说明）。
 */

#include "AccountStore.hpp"
#include <QCoreApplication>

#include "AuthlibClient.hpp"
#include "TokenStore.hpp"
#include "util/DirectorySessionLock.hpp"
#include "util/SecretProtector.hpp"
#include "util/SettingsSyncRetry.hpp"
#include "util/RegionPolicy.hpp"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDebug>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QSettings>
#include <utility>

namespace {
constexpr const char kAccountsField[] = "accounts";
constexpr const char kUuidField[] = "uuid";
constexpr const char kNameField[] = "name";
constexpr const char kSavedAtField[] = "saved_at";
// 那个账号两份凭据的**副本**（各是一份完整的 payload，格式和活动槽里那份一样）。
constexpr const char kMicrosoftField[] = "microsoft";
constexpr const char kMinecraftField[] = "minecraft";
// 离线账号的标志位。**只有它为 true 的项可以没有上面那两份副本** —— 见 addOffline()。
constexpr const char kOfflineField[] = "offline";
// 刷新令牌失效标记（例如微软返回 invalid_grant）。
constexpr const char kNeedsReloginField[] = "needs_relogin";

bool verifiedJavaAccount(const QJsonObject &item) {
    if (item.value(QLatin1String(kOfflineField)).toBool()) return false;
    const auto mc = item.value(QLatin1String(kMinecraftField)).toObject();
    const auto ms = item.value(QLatin1String(kMicrosoftField)).toObject();
    const QString uuid = item.value(QLatin1String(kUuidField)).toString();
    return !uuid.isEmpty() && mc.value(QLatin1String(kUuidField)).toString() == uuid &&
           !AuthlibClient::isAuthlibPayload(mc) &&
           !ms.value(QStringLiteral("refresh_token")).toString().isEmpty() &&
           !mc.value(QStringLiteral("access_token")).toString().isEmpty() &&
           mc.value(AccountStore::javaEntitlementField).toBool();
}

// 第三方角色的 UUID 由认证服务器提供，离线 UUID 由名字生成，两者都不能替换已验证的微软凭据。
bool conflictsWithVerifiedAccount(const QJsonObject &existing, QString *errorOut) {
    if (!RegionPolicy::restricted() || !verifiedJavaAccount(existing)) return false;
    if (errorOut != nullptr) {
        *errorOut = QCoreApplication::translate(
            "AccountStore", "此角色的 UUID 与已验证的微软账号相同。原账号已保留，请选择其他角色。");
    }
    return true;
}

bool offlineAllowed(const QJsonArray &accounts) {
    if (!RegionPolicy::restricted()) return true;
    for (const auto &entry : accounts) {
        if (verifiedJavaAccount(entry.toObject())) return true;
    }
    return false;
}

QString offlineReason() {
    return QCoreApplication::translate("AccountStore", "请先登录拥有 Minecraft Java 版的微软账号，完成验证后将该账号保留在本机，即可使用离线账号。");
}

/// 读列表（整份 JSON）。
///
/// NOTE: **两种"读不到"必须分开**（所以有 @p readableOut）：盘上就没有这一格（真的还没有
/// 任何账号 —— 这是空列表）和那一格在、但解不开（DPAPI 换了 Windows 账户或换机器
/// 之后解不出来，或者值被写坏了）。不分开的话，captureActive() /
/// addOffline() 这两个"读-改-写"的写方会拿空数组当底子把整份列表覆盖成一项 ——
/// 列表里其它账号那两份 refresh_token 副本一起没了（那些副本是**唯一**能切回去的
/// 东西，抹掉就只剩重新登录一条路）。两个"读-改-写"的写方（captureActive /
/// addOffline）先看 readableOut，假就不写；remove() 走的是裸 readAccounts()，
/// 读不出来时**静默**返回 false（既不动盘、也不给用户那句话）。
/// 只当"列表里有没有这个人"用的读者（find/contains/nameOf/accounts/entryFor/activate）
/// 继续忽略它 —— 解不开的时候它们本来就查不到人。
QJsonArray readAccounts(bool *readableOut = nullptr, bool allowUnlock = false) {
    bool readable = false;
    const QJsonObject root = TokenStore::readJsonChecked(TokenStore::accountsKey(), &readable, allowUnlock);
    if (readable && !root.value(QLatin1String(kAccountsField)).isArray() &&
        TokenStore::hasValue(TokenStore::accountsKey())) readable = false;
    if (readableOut != nullptr) {
        *readableOut = readable;
    }
    if (!readable) {
        return QJsonArray();
    }
    return root.value(QLatin1String(kAccountsField)).toArray();
}

/// 列表读不出来时给用户看的那句话。captureActive / addOffline 两个写方共用一份，
/// 免得一处改了另一处还是旧话术。（remove() 用不上它，见上面 readAccounts() 那段。）
QString unreadableListMessage() {
#ifdef Q_OS_LINUX
    return QCoreApplication::translate("AccountStore", "无法解密已保存的微软账号。请在原设备上解锁系统密钥环后重试。");
#else
    return QCoreApplication::translate("AccountStore", "无法解密已保存的账号列表。为保留原有账号，本次未写入。请在原设备上使用保存列表时的 Windows 账户重试。");
#endif
}

bool writeAccounts(const QJsonArray &accounts, QString *errorOut) {
    QJsonObject root;
    root.insert(QLatin1String(kAccountsField), accounts);
    return TokenStore::writeJson(TokenStore::accountsKey(), root, errorOut);
}

/// 盘上活动槽里 Minecraft 那份 payload —— 只有它知道"当前账号是谁"。
/// 空对象 = 没登录（或者在的这份凭据不完整）。
QJsonObject activeMinecraftPayload(bool allowUnlock = false) {
    const QJsonObject payload = TokenStore::readJsonChecked(TokenStore::minecraftKey(), nullptr, allowUnlock);
    if (payload.value(QLatin1String(kUuidField)).toString().isEmpty()) {
        return QJsonObject();
    }
    return payload;
}

/// 活动槽里那份凭据现在**清掉就再也找不回来**了没有（R8）。
///
/// `captureActive()` 失败有两种，调用方必须分开对待：
/// · 活动槽里本来就没有一份完整的凭据（没登录 / 缺了微软那半边）→ 清一遍是空操作；
/// · 凭据是完整的，只是**收不进列表**（列表那一格解不开，或者写盘失败）→ 这时候清掉
///   活动槽，就是把这台机器上唯一那份 refresh_token 删了：盘上再没有第二份，用户只能
///   重新走一遍微软登录（这是 R8 描述的那个症状）。
///
/// 判据就是"两边都齐"：齐了还收不进去，问题在列表 / 盘，不在凭据本身。
bool activeCredentialWouldBeLost() {
    const auto minecraft = activeMinecraftPayload();
    if (minecraft.isEmpty()) return false;
    if (AuthlibClient::isAuthlibPayload(minecraft)) return true;
    const QJsonObject microsoft = TokenStore::readJson(TokenStore::microsoftKey());
    return !microsoft.value(QStringLiteral("refresh_token")).toString().isEmpty();
}

QJsonObject entryFor(const QJsonArray &array, const QString &uuid) {
    if (uuid.isEmpty()) return {};
    for (const QJsonValue &value : array) {
        const QJsonObject item = value.toObject();
        if (item.value(QLatin1String(kUuidField)).toString() == uuid) return item;
    }
    return {};
}

QJsonArray withAccount(QJsonArray array, const QJsonObject &entry) {
    const QJsonValue uuid = entry.value(QLatin1String(kUuidField));
    for (qsizetype i = 0; i < array.size(); ++i) {
        if (array.at(i).toObject().value(QLatin1String(kUuidField)) == uuid) {
            array.replace(i, entry);
            return array;
        }
    }
    array.append(entry);
    return array;
}

#ifdef Q_OS_LINUX
constexpr auto kOfflineSettings = "OfflineAccounts";
constexpr auto kMicrosoftRecovery = "MicrosoftAccountRecovery";
constexpr auto kOfflineCurrent = "current";
constexpr auto kLegacyImported = "legacy_imported";
constexpr auto kLegacyRemoved = "legacy_removed";

QJsonObject readOfflineState(const QSettings &settings = QSettings()) {
    return QJsonDocument::fromJson(settings.value(QLatin1String(kOfflineSettings)).toByteArray()).object();
}

QJsonArray offlineEntries(const QJsonObject &state) {
    return state.value(QLatin1String(kAccountsField)).toArray();
}

void setOfflineState(QVariantMap &settings, const QJsonObject &state) {
    settings.insert(QLatin1String(kOfflineSettings), QJsonDocument(state).toJson(QJsonDocument::Compact));
}

void makeOnlineCurrent(QVariantMap &settings, const QString &uuid) {
    QJsonObject state = readOfflineState();
    if (state.contains(QLatin1String(kOfflineCurrent))) {
        state.remove(QLatin1String(kOfflineCurrent));
        setOfflineState(settings, state);
    }
    settings.insert(TokenStore::currentUuidKey(), uuid);
}

QJsonObject onlineRecord(const QJsonObject &microsoft, const QJsonObject &minecraft) {
    const QString uuid = minecraft.value(QLatin1String(kUuidField)).toString();
    const QString name = minecraft.value(QLatin1String(kNameField)).toString();
    const bool authlib = AuthlibClient::isAuthlibPayload(minecraft);
    if (uuid.isEmpty() || name.isEmpty() ||
        minecraft.value(QStringLiteral("access_token")).toString().isEmpty() ||
        (authlib ? !microsoft.isEmpty() || !AuthlibClient::serverFromPayload(minecraft, nullptr)
                 : microsoft.value(QStringLiteral("refresh_token")).toString().isEmpty())) return {};
    QJsonObject entry{{QLatin1String(kUuidField), uuid}, {QLatin1String(kNameField), name},
                      {QLatin1String(kSavedAtField), QDateTime::currentDateTimeUtc().toString(Qt::ISODate)},
                      {QLatin1String(kMinecraftField), minecraft}};
    if (!authlib) entry.insert(QLatin1String(kMicrosoftField), microsoft);
    return entry;
}

QJsonObject onlineRecord(const QByteArray &microsoft, const QByteArray &minecraft) {
    bool readable = false;
    const auto ms = TokenStore::decodeJson(microsoft, &readable, false);
    if (!readable) return {};
    return onlineRecord(ms, TokenStore::decodeJson(minecraft, nullptr, false));
}

bool currentOnlineStorageReadable() {
    const QString keys[] = {TokenStore::accountsKey(), TokenStore::microsoftKey(), TokenStore::minecraftKey()};
    for (const QString &key : keys) {
        bool readable = false;
        TokenStore::readJsonChecked(key, &readable, false);
        if (!readable) return false;
    }
    return true;
}

bool writeOfflineState(const QJsonObject &state, QString *errorOut = nullptr) {
    QVariantMap next;
    setOfflineState(next, state);
    if (state.contains(QLatin1String(kOfflineCurrent))) next.insert(TokenStore::currentUuidKey(), QVariant());
    return TokenStore::writeAccountSettings(next, errorOut);
}

QJsonObject offlineRecord(const QString &uuid, const QString &name, const QString &savedAt) {
    return {{QLatin1String(kUuidField), uuid}, {QLatin1String(kNameField), name},
            {QLatin1String(kSavedAtField), savedAt}, {QLatin1String(kOfflineField), true}};
}

QJsonObject importLegacyOffline(QJsonObject state, const QJsonArray &legacy) {
    if (state.value(QLatin1String(kLegacyImported)).toBool()) return state;
    QJsonArray local = offlineEntries(state);
    const QJsonArray removed = state.value(QLatin1String(kLegacyRemoved)).toArray();
    bool foundLegacy = false;
    for (const QJsonValue &value : legacy) {
        const QJsonObject item = value.toObject();
        if (!item.value(QLatin1String(kOfflineField)).toBool()) continue;
        const QString name = item.value(QLatin1String(kNameField)).toString();
        const QString uuid = item.value(QLatin1String(kUuidField)).toString();
        if (name.isEmpty() || AccountStore::offlineUuidFor(name) != uuid) continue;
        foundLegacy = true;
        if (!removed.contains(uuid) && entryFor(local, uuid).isEmpty()) {
            const auto savedAt = QDateTime::fromString(item.value(QLatin1String(kSavedAtField)).toString(),
                                                       Qt::ISODate);
            local.append(offlineRecord(uuid, name, savedAt.toString(Qt::ISODate)));
        }
    }
    if (foundLegacy) {
        state.insert(QLatin1String(kAccountsField), local);
        state.insert(QLatin1String(kLegacyImported), true);
        state.remove(QLatin1String(kLegacyRemoved));
        writeOfflineState(state);
    }
    return state;
}
#endif

QJsonArray visibleAccounts() {
#ifdef Q_OS_LINUX
    const QJsonArray protectedList = readAccounts(nullptr, false);
    QJsonArray visible = offlineEntries(importLegacyOffline(readOfflineState(), protectedList));
    for (const QJsonValue &value : protectedList) {
        if (!value.toObject().value(QLatin1String(kOfflineField)).toBool()) visible.append(value);
    }
    if (!AccountStore::onlineSlotSelected()) {
        const QJsonObject parked = activeMinecraftPayload(false);
        const QString uuid = parked.value(QLatin1String(kUuidField)).toString();
        if (!uuid.isEmpty() && entryFor(visible, uuid).isEmpty()) {
            visible.append(QJsonObject{{QLatin1String(kUuidField), uuid},
                                       {QLatin1String(kNameField), parked.value(QLatin1String(kNameField))}});
        }
    }
    return visible;
#else
    return readAccounts();
#endif
}

QJsonObject entryFor(const QString &uuid) {
    if (uuid.isEmpty()) return {};
#ifdef Q_OS_LINUX
    const QJsonObject local = entryFor(offlineEntries(readOfflineState()), uuid);
    if (!local.isEmpty()) return local;
#endif
    return entryFor(visibleAccounts(), uuid);
}

// 旧列表以 UUID 为键。只有认证类型和服务器都相同才允许更新原记录。
bool compatibleIdentity(QJsonArray accounts, const QString &uuid, bool offline,
                        const QString &apiRoot, QString *errorOut) {
#ifdef Q_OS_LINUX
    // 离线记录独立于密钥环，身份冲突检查仍要覆盖两份列表。
    for (const auto &item : offlineEntries(readOfflineState())) accounts.append(item);
#endif
    const QString root = apiRoot.isEmpty() ? QString() : AuthlibClient::normalizeApiRoot(apiRoot);
    const QString compact = QString(uuid).remove(QLatin1Char('-'));
    for (const auto &value : std::as_const(accounts)) {
        const QJsonObject entry = value.toObject();
        const QString saved = entry.value(QLatin1String(kUuidField)).toString();
        if (QString(saved).remove(QLatin1Char('-')).compare(compact, Qt::CaseInsensitive) != 0) continue;
        if ((offline || !apiRoot.isEmpty()) && conflictsWithVerifiedAccount(entry, errorOut)) return false;
        const QJsonObject mc = entry.value(QLatin1String(kMinecraftField)).toObject();
        const bool thirdParty = AuthlibClient::isAuthlibPayload(mc);
        if (saved == uuid && entry.value(QLatin1String(kOfflineField)).toBool() == offline &&
            thirdParty == !apiRoot.isEmpty() &&
            (!thirdParty || (!root.isEmpty() &&
                root == AuthlibClient::normalizeApiRoot(mc.value(QStringLiteral("api_root")).toString())))) {
            continue;
        }
        if (errorOut) *errorOut = QCoreApplication::translate("AccountStore",
            "此角色 UUID 已用于其他类型的账号或其他认证服务器。请核对账号后重试。");
        return false;
    }
    return true;
}

bool stageOnlineAccount(QJsonArray &accounts, const QJsonObject &minecraft,
                        const QJsonObject &microsoft, QString *errorOut) {
    const QString uuid = minecraft.value(QLatin1String(kUuidField)).toString();
    const bool authlib = AuthlibClient::isAuthlibPayload(minecraft);
    AuthlibServer server;
    if (authlib && !AuthlibClient::serverFromPayload(minecraft, &server)) {
        if (errorOut) *errorOut = QCoreApplication::translate("AccountStore", "此账号的登录凭据不完整，请重新登录。");
        return false;
    }
    if (!compatibleIdentity(accounts, uuid, false, server.apiRoot.toString(), errorOut)) return false;

    QJsonObject entry;
    entry.insert(QLatin1String(kUuidField), uuid);
    entry.insert(QLatin1String(kNameField), minecraft.value(QLatin1String(kNameField)));
    entry.insert(QLatin1String(kSavedAtField), QDateTime::currentDateTimeUtc().toString(Qt::ISODate));
    if (!authlib) entry.insert(QLatin1String(kMicrosoftField), microsoft);
    entry.insert(QLatin1String(kMinecraftField), minecraft);
    for (int i = 0; i < accounts.size(); ++i) {
        const auto existing = accounts.at(i).toObject();
        if (existing.value(QLatin1String(kUuidField)).toString() != uuid) continue;
        if (existing.value(QLatin1String(kNeedsReloginField)).toBool()) {
            entry.insert(QLatin1String(kNeedsReloginField), true);
        }
        // 只有同一微软账号本次未查询权益时，才沿用上次的肯定结果。
        if (!authlib && !minecraft.contains(AccountStore::javaEntitlementField) && verifiedJavaAccount(existing)) {
            auto verified = minecraft;
            verified.insert(AccountStore::javaEntitlementField, true);
            entry.insert(QLatin1String(kMinecraftField), verified);
        }
        accounts.replace(i, entry);
        return true;
    }
    accounts.append(entry);
    return true;
}

// 先把旧账号的最新令牌合并到内存中的列表。校验和加密都成功后再一起写盘。
bool prepareSwitch(QJsonArray &accounts, QString *errorOut) {
    bool readable = false;
    accounts = readAccounts(&readable);
    if (!readable) {
        if (errorOut) *errorOut = unreadableListMessage();
        return false;
    }
#ifdef Q_OS_LINUX
    // 任何无法解密的活动槽都不能在普通切换中丢弃，只有显式登录能先备份后替换。
    bool mcReadable = false;
    const auto mc = TokenStore::readJsonChecked(TokenStore::minecraftKey(), &mcReadable, false);
    const auto ms = TokenStore::readJsonChecked(TokenStore::microsoftKey(), &readable, false);
    if (!readable || !mcReadable) {
        if (errorOut) *errorOut = unreadableListMessage();
        return false;
    }
    if (mc.value(QLatin1String(kUuidField)).toString().isEmpty() ||
        (!AuthlibClient::isAuthlibPayload(mc) && ms.value(QStringLiteral("refresh_token")).toString().isEmpty()))
        return true;
    return stageOnlineAccount(accounts, mc, ms, errorOut);
#else
    if (!activeCredentialWouldBeLost()) return true;
    return stageOnlineAccount(accounts, activeMinecraftPayload(),
                              TokenStore::readJson(TokenStore::microsoftKey()), errorOut);
#endif
}

QJsonObject accountList(const QJsonArray &accounts) {
    return QJsonObject{{QLatin1String(kAccountsField), accounts}};
}
}  // namespace

QString AccountStore::offlineRestriction() {
    if (!RegionPolicy::restricted() || offlineAllowed(readAccounts())) return {};
    return offlineReason();
}

QList<SavedAccount> AccountStore::accounts() {
    const QString current = activeUuid();
    const QJsonArray array = visibleAccounts();

    QList<SavedAccount> result;
    result.reserve(array.size());
    for (const QJsonValue &value : array) {
        const QJsonObject item = value.toObject();
        SavedAccount account;
        account.uuid = item.value(QLatin1String(kUuidField)).toString();
        if (account.uuid.isEmpty()) {
            // 一项连 uuid 都没有（写坏了的旧值）就当它不存在 —— 列表里摆一个点不动的账号
            // 比少一项更难查。
            continue;
        }
        account.name = item.value(QLatin1String(kNameField)).toString();
        account.savedAt = item.value(QLatin1String(kSavedAtField)).toString();
        account.offline = item.value(QLatin1String(kOfflineField)).toBool();
        const QJsonObject payload = item.value(QLatin1String(kMinecraftField)).toObject();
        account.authlib = !account.offline && AuthlibClient::isAuthlibPayload(payload);
        if (account.authlib) {
            account.serverName = payload.value(QStringLiteral("server_name")).toString();
        }
        account.needsRelogin = !account.offline && item.value(QLatin1String(kNeedsReloginField)).toBool();
        account.isCurrent = !current.isEmpty() && account.uuid == current;
        result.append(account);
    }
    return result;
}

bool AccountStore::contains(const QString &uuid) {
    SavedAccount account;
    return find(uuid, &account);
}

QString AccountStore::nameOf(const QString &uuid) {
    SavedAccount account;
    return find(uuid, &account) ? account.name : QString();
}

bool AccountStore::find(const QString &uuid, SavedAccount *out) {
    if (uuid.isEmpty()) return false;
    // entryFor() 在 Linux 上还会看单独的离线账号记录（不在密钥环列表里）。
    const QJsonObject item = entryFor(uuid);
    if (item.isEmpty()) return false;
    if (out != nullptr) {
        const QString current = activeUuid();
        out->uuid = uuid;
        out->name = item.value(QLatin1String(kNameField)).toString();
        out->savedAt = item.value(QLatin1String(kSavedAtField)).toString();
        out->offline = item.value(QLatin1String(kOfflineField)).toBool();
        const QJsonObject payload = item.value(QLatin1String(kMinecraftField)).toObject();
        out->authlib = !out->offline && AuthlibClient::isAuthlibPayload(payload);
        out->serverName = out->authlib
                              ? payload.value(QStringLiteral("server_name")).toString()
                              : QString();
        out->needsRelogin = !out->offline && item.value(QLatin1String(kNeedsReloginField)).toBool();
        out->isCurrent = !current.isEmpty() && uuid == current;
    }
    return true;
}

bool AccountStore::needsRelogin(const QString &uuid) {
    if (uuid.isEmpty()) {
        return false;
    }
    const QJsonObject item = entryFor(uuid);
    if (item.isEmpty() || item.value(QLatin1String(kOfflineField)).toBool()) {
        return false;
    }
    return item.value(QLatin1String(kNeedsReloginField)).toBool();
}

bool AccountStore::setNeedsRelogin(const QString &uuid, bool required, QString *errorOut) {
    if (uuid.isEmpty()) {
        return false;
    }
    bool readable = false;
    QJsonArray array = readAccounts(&readable);
    if (!readable) {
        if (errorOut != nullptr) {
            *errorOut = unreadableListMessage();
        }
        return false;
    }
    for (int i = 0; i < array.size(); ++i) {
        QJsonObject item = array.at(i).toObject();
        if (item.value(QLatin1String(kUuidField)).toString() != uuid) {
            continue;
        }
        if (item.value(QLatin1String(kOfflineField)).toBool()) {
            return false;
        }
        const bool currentFlag = item.value(QLatin1String(kNeedsReloginField)).toBool();
        if (currentFlag == required) {
            return true;
        }
        if (required) {
            item.insert(QLatin1String(kNeedsReloginField), true);
        } else {
            item.remove(QLatin1String(kNeedsReloginField));
        }
        array.replace(i, item);
        return writeAccounts(array, errorOut);
    }
    return false;
}

QString AccountStore::activeUuid() {
#ifdef Q_OS_LINUX
    const QSettings settings;
    const QJsonObject state = readOfflineState(settings);
    if (state.contains(QLatin1String(kOfflineCurrent))) {
        const QString uuid = state.value(QLatin1String(kOfflineCurrent)).toString();
        if (entryFor(offlineEntries(state), uuid).isEmpty() || !offlineRestriction().isEmpty()) return {};
        return uuid;
    }
    const QString fromSlot = activeMinecraftPayload(false).value(QLatin1String(kUuidField)).toString();
    if (!fromSlot.isEmpty() || TokenStore::hasValue(TokenStore::minecraftKey())) return fromSlot;
    const QString recorded = settings.value(TokenStore::currentUuidKey()).toString();
    return isOffline(recorded) && offlineRestriction().isEmpty() ? recorded : QString();
#else
    // 第一档：活动槽里有凭据 —— 那份凭据是谁的，当前账号就是谁。在线账号只走这一档。
    const QString fromSlot = activeMinecraftPayload().value(QLatin1String(kUuidField)).toString();
    if (!fromSlot.isEmpty()) {
        return fromSlot;
    }
    // 第二档：活动槽是空的。这时候**只有离线账号**可能还是"当前"（它本来就没有凭据，
    // 清空活动槽正是"切到它"的一部分）。两个条件都要满足才认：
    // ① `CurrentAccountUuid` 确实指向列表里的一项（不然那是个孤儿键 —— 列表都删空了
    // 它还留着）；② 那一项是离线的。
    // ② 是这里的关键：在线账号在活动槽空着的时候**必须**算"没登录"，不能因为记录键上
    // 还写着它就说"当前是某某" —— 那正好是 remove() 清空活动槽之后要避免的那个状态。
    QSettings settings;
    const QString recorded = settings.value(TokenStore::currentUuidKey()).toString();
    const QJsonObject entry = entryFor(recorded);
    if (entry.isEmpty() || !entry.value(QLatin1String(kOfflineField)).toBool()) {
        return QString();
    }
    // 地区转换或删除最后一个已验证账号后，不恢复旧的离线选择。离线条目仍可管理。
    return offlineRestriction().isEmpty() ? recorded : QString();
#endif
}

bool AccountStore::acceptsIdentity(const QString &uuid, const QString &apiRoot, QString *errorOut) {
    bool readable = false;
    const QJsonArray accounts = readAccounts(&readable);
    if (!readable) {
        if (errorOut) *errorOut = unreadableListMessage();
        return false;
    }
    return compatibleIdentity(accounts, uuid, false, apiRoot, errorOut);
}

#ifdef Q_OS_LINUX
bool AccountStore::hasAccountsToUnlock() {
    return !QSettings().value(QLatin1String(kMicrosoftRecovery)).toList().isEmpty() ||
           !currentOnlineStorageReadable();
}

QString AccountStore::unlockSavedOnlineAccounts() {
    if (!hasAccountsToUnlock()) return {};
    return SecretProtector::prepareKeyring(false);
}

QString AccountStore::restoreSavedOnlineAccounts() {
    QSettings settings;
    const QVariantList recovery = settings.value(QLatin1String(kMicrosoftRecovery)).toList();
    bool listReadable = false;
    QJsonArray accounts = readAccounts(&listReadable, false);
    if (!listReadable) return unreadableListMessage();
    QVariantList remaining;
    const auto restoreEntry = [&](const QJsonObject &item) {
        const auto uuid = item.value(QLatin1String(kUuidField)).toString();
        const auto mc = item.value(QLatin1String(kMinecraftField)).toObject();
        AuthlibServer server;
        if (uuid.isEmpty() ||
            (AuthlibClient::isAuthlibPayload(mc) && !AuthlibClient::serverFromPayload(mc, &server)) ||
            !compatibleIdentity(accounts, uuid, item.value(QLatin1String(kOfflineField)).toBool(),
                                server.apiRoot.toString(), nullptr)) return false;
        if (entryFor(accounts, uuid).isEmpty()) accounts.append(item);
        return true;
    };
    for (const QVariant &value : recovery) {
        QVariantMap data = value.toMap();
        bool readable = false;
        const QJsonObject recovered = TokenStore::decodeJson(
            data.value(TokenStore::accountsKey()).toByteArray(), &readable, false);
        if (readable && recovered.value(QLatin1String(kAccountsField)).isArray()) {
            bool complete = true;
            for (const QJsonValue &entry : recovered.value(QLatin1String(kAccountsField)).toArray()) {
                if (!restoreEntry(entry.toObject())) complete = false;
            }
            if (complete) data.remove(TokenStore::accountsKey());
        }
        const QJsonObject previous = onlineRecord(data.value(TokenStore::microsoftKey()).toByteArray(),
                                                  data.value(TokenStore::minecraftKey()).toByteArray());
        if (!previous.isEmpty() && restoreEntry(previous)) {
            data.remove(TokenStore::microsoftKey());
            data.remove(TokenStore::minecraftKey());
        }
        if (!data.isEmpty()) remaining.append(data);
    }
    if (remaining != recovery) {
        QString problem;
        if (!DirectorySessionLock::acquire(AppPaths::defaultMinecraftDir(), &problem)) return problem;
        const auto stored = TokenStore::encodeJson({{QLatin1String(kAccountsField), accounts}});
        const QVariantMap next{{TokenStore::accountsKey(), stored},
                               {QLatin1String(kMicrosoftRecovery), remaining.isEmpty() ? QVariant() : QVariant(remaining)}};
        if (stored.isEmpty() || !TokenStore::writeAccountSettings(next, &problem)) {
            return QCoreApplication::translate("AccountStore", "无法保存恢复的账号，原有备份已保留。");
        }
    }
    if (hasAccountsToUnlock()) {
        return QCoreApplication::translate("AccountStore",
            "仍有已保存的微软账号无法解密。请使用保存这些账号时的系统用户和密钥环。");
    }
    return {};
}

bool AccountStore::saveMicrosoftLogin(const QJsonObject &microsoft, const QJsonObject &minecraft,
                                     QString *errorOut) {
    const QString storageError = SecretProtector::prepareKeyring(true);
    if (!storageError.isEmpty()) {
        if (errorOut) *errorOut = storageError;
        return false;
    }
    if (!DirectorySessionLock::acquire(AppPaths::defaultMinecraftDir(), errorOut)) return false;

    QSettings settings;
    const auto listBytes = settings.value(TokenStore::accountsKey()).toByteArray();
    const auto microsoftBytes = settings.value(TokenStore::microsoftKey()).toByteArray();
    const auto minecraftBytes = settings.value(TokenStore::minecraftKey()).toByteArray();
    bool readable = false;
    const auto list = TokenStore::decodeJson(listBytes, &readable, false).value(QLatin1String(kAccountsField));
    QJsonArray accounts = list.toArray();
    QVariantMap preserved;
    if (!listBytes.isEmpty() && (!readable || !list.isArray())) preserved.insert(TokenStore::accountsKey(), listBytes);
    const QJsonObject previous = onlineRecord(microsoftBytes, minecraftBytes);
    if (previous.isEmpty() ||
        !stageOnlineAccount(accounts, previous.value(QLatin1String(kMinecraftField)).toObject(),
                            previous.value(QLatin1String(kMicrosoftField)).toObject(), nullptr)) {
        if (!microsoftBytes.isEmpty()) preserved.insert(TokenStore::microsoftKey(), microsoftBytes);
        if (!minecraftBytes.isEmpty()) preserved.insert(TokenStore::minecraftKey(), minecraftBytes);
    }
    if (AuthlibClient::isAuthlibPayload(minecraft) || onlineRecord(microsoft, minecraft).isEmpty()) {
        if (errorOut) *errorOut = QCoreApplication::translate("AccountStore", "微软登录凭据不完整，无法保存该账号。");
        return false;
    }
    if (!stageOnlineAccount(accounts, minecraft, microsoft, errorOut)) return false;
    const QString uuid = minecraft.value(QLatin1String(kUuidField)).toString();
    auto current = entryFor(accounts, uuid);
    current.remove(QLatin1String(kNeedsReloginField));
    const auto newList = TokenStore::encodeJson(accountList(withAccount(accounts, current)));
    const auto newMicrosoft = TokenStore::encodeJson(microsoft);
    const auto newMinecraft = TokenStore::encodeJson(current.value(QLatin1String(kMinecraftField)).toObject());
    if (newList.isEmpty() || newMicrosoft.isEmpty() || newMinecraft.isEmpty()) {
        if (errorOut) *errorOut = QCoreApplication::translate(
            "AccountStore", "无法保护本次微软登录凭据，原有账号已保留。");
        return false;
    }

    // 同一次配置提交安装新凭据并保留旧密文。网络链或用户授权失败时不进入这一步。
    QVariantMap next{{TokenStore::accountsKey(), newList}, {TokenStore::microsoftKey(), newMicrosoft},
                     {TokenStore::minecraftKey(), newMinecraft}};
    if (!preserved.isEmpty()) {
        auto recovery = settings.value(QLatin1String(kMicrosoftRecovery)).toList();
        if (!recovery.contains(preserved)) recovery.append(preserved);
        next.insert(QLatin1String(kMicrosoftRecovery), recovery);
    }
    makeOnlineCurrent(next, uuid);
    return TokenStore::writeAccountSettings(next, errorOut);
}

bool AccountStore::onlineSlotSelected() {
    return !readOfflineState().contains(QLatin1String(kOfflineCurrent));
}

bool AccountStore::selectOnlineSlot(const QString &uuid, QString *errorOut) {
    QVariantMap next;
    makeOnlineCurrent(next, uuid);
    return TokenStore::writeAccountSettings(next, errorOut);
}

bool AccountStore::preserveParkedAccount(QString *errorOut) {
    if (onlineSlotSelected() || !TokenStore::hasValue(TokenStore::minecraftKey()) ||
        !TokenStore::hasValue(TokenStore::microsoftKey())) return true;
    bool minecraftReadable = false;
    bool microsoftReadable = false;
    const QJsonObject minecraft = TokenStore::readJsonChecked(TokenStore::minecraftKey(), &minecraftReadable, false);
    const QJsonObject microsoft = TokenStore::readJsonChecked(TokenStore::microsoftKey(), &microsoftReadable, false);
    if (!minecraftReadable || !microsoftReadable) {
        if (errorOut) *errorOut = unreadableListMessage();
        return false;
    }

    const QString uuid = minecraft.value(QLatin1String(kUuidField)).toString();
    if (uuid.isEmpty() || microsoft.value(QStringLiteral("refresh_token")).toString().isEmpty()) {
        return true;
    }
    bool listReadable = false;
    const QJsonObject existing = entryFor(readAccounts(&listReadable), uuid);
    if (!listReadable) {
        if (errorOut) *errorOut = unreadableListMessage();
        return false;
    }
    if (existing.value(QLatin1String(kMicrosoftField)).toObject() == microsoft &&
        existing.value(QLatin1String(kMinecraftField)).toObject() == minecraft) {
        return true;
    }
    return captureActive(errorOut);
}
#endif

bool AccountStore::captureActive(QString *errorOut) {
    const QJsonObject minecraft = activeMinecraftPayload();
    if (minecraft.isEmpty()) {
        if (errorOut != nullptr) {
            *errorOut = QCoreApplication::translate("AccountStore", "未找到可保存的登录凭据。");
        }
        return false;
    }
    const QJsonObject microsoft = TokenStore::readJson(TokenStore::microsoftKey());
    // 第三方认证账号没有微软那一半：它的「下次还能不能换出令牌」靠的是 `client_token`
    // 和那台认证服务器，所以这里不要求 refresh_token，也不往列表里存那一份空的。
    const bool authlib = AuthlibClient::isAuthlibPayload(minecraft);
    if (!authlib && microsoft.value(QStringLiteral("refresh_token")).toString().isEmpty()) {
        // 微软那份才是"下次还能不能换出新令牌"的关键。只有一半的账号收进列表，将来切过去
        // 必然换不出令牌 —— 不如当场不收，让调用方看见这句。
        if (errorOut != nullptr) {
            *errorOut = QCoreApplication::translate("AccountStore", "微软登录凭据不完整，无法保存该账号。");
        }
        return false;
    }

    const QString uuid = minecraft.value(QLatin1String(kUuidField)).toString();
    bool readable = false;
    QJsonArray array = readAccounts(&readable);
    if (!readable) {
        if (errorOut) *errorOut = unreadableListMessage();
        return false;
    }
    if (!stageOnlineAccount(array, minecraft, microsoft, errorOut)) return false;

    if (!writeAccounts(array, errorOut)) {
        return false;
    }
#ifdef Q_OS_LINUX
    if (!onlineSlotSelected()) return true;
#endif
    // 记下当前账号（`CurrentAccountUuid`）。NOTE: 它**读的时候不参与判断**（见 activeUuid()），
    // 只是留着让"上次用的是谁"在活动槽被清掉之后还查得到。
    QString fileName;
    if (!SettingsSyncRetry::write([&](QSettings &s) { s.setValue(TokenStore::currentUuidKey(), uuid); },
                                  &fileName)) {
        // 在线账号的"当前"是从活动槽里那份凭据推出来的，这一格坏了不影响它 —— 只留一行日志。
        qWarning() << QCoreApplication::translate("AccountStore", "保存当前账号设置失败：") << fileName;
    }
    return true;
}

bool AccountStore::activate(const QString &uuid, QString *errorOut) {
#ifdef Q_OS_LINUX
    if (uuid.isEmpty()) return false;
    QJsonObject state = readOfflineState();
    if (entryFor(offlineEntries(state), uuid).isEmpty()) {
        state = importLegacyOffline(state, readAccounts(nullptr, false));
    }
    if (!entryFor(offlineEntries(state), uuid).isEmpty()) {
        const QJsonArray online = readAccounts(nullptr, false);
        if (!offlineAllowed(online)) {
            if (errorOut) *errorOut = offlineReason();
            return false;
        }
        if (!compatibleIdentity(online, uuid, true, {}, errorOut)) return false;
        state.insert(QLatin1String(kOfflineCurrent), uuid);
        return writeOfflineState(state, errorOut);
    }
#endif
    QJsonArray accounts;
    if (!prepareSwitch(accounts, errorOut)) return false;
    if (!uuid.isEmpty()) {
        for (const QJsonValue &value : std::as_const(accounts)) {
            const auto entry = value.toObject();
            if (entry.value(QLatin1String(kUuidField)).toString() != uuid) continue;
            if (entry.value(QLatin1String(kOfflineField)).toBool()) {
#ifdef Q_OS_LINUX
                // 已迁移后又删除的旧离线记录不能从加密列表重新选中。
                continue;
#else
                if (!offlineAllowed(accounts)) {
                    if (errorOut) *errorOut = offlineReason();
                    return false;
                }
                return TokenStore::writeAccountState({}, {}, uuid, errorOut, accountList(accounts));
#endif
            }
            const auto mc = entry.value(QLatin1String(kMinecraftField)).toObject();
            const auto ms = entry.value(QLatin1String(kMicrosoftField)).toObject();
            const bool authlib = AuthlibClient::isAuthlibPayload(mc);
            if (mc.value(QLatin1String(kUuidField)).toString() != uuid || (!authlib && ms.isEmpty()) ||
                (authlib && !AuthlibClient::serverFromPayload(mc, nullptr))) {
                if (errorOut) *errorOut = QCoreApplication::translate("AccountStore", "此账号的登录凭据不完整，请重新登录。");
                return false;
            }
            if (!compatibleIdentity(accounts, uuid, false,
                                    authlib ? mc.value(QStringLiteral("api_root")).toString() : QString(),
                                    errorOut)) return false;
            return TokenStore::writeAccountState(authlib ? QJsonObject{} : ms, mc, uuid, errorOut,
                                                 accountList(accounts));
        }
    }
    if (errorOut) *errorOut = QCoreApplication::translate("AccountStore", "此账号不在已保存的账号列表中。");
    return false;
}

bool AccountStore::remove(const QString &uuid, QString *errorOut) {
    if (uuid.isEmpty()) return false;
#ifdef Q_OS_LINUX
    QJsonObject state = readOfflineState();
    if (entryFor(offlineEntries(state), uuid).isEmpty()) {
        state = importLegacyOffline(state, readAccounts(nullptr, false));
    }
    const QJsonArray local = offlineEntries(state);
    if (!entryFor(local, uuid).isEmpty()) {
        QJsonArray kept;
        for (const QJsonValue &value : local) {
            if (value.toObject().value(QLatin1String(kUuidField)).toString() != uuid) kept.append(value);
        }
        state.insert(QLatin1String(kAccountsField), kept);
        if (!state.value(QLatin1String(kLegacyImported)).toBool() &&
            TokenStore::hasValue(TokenStore::accountsKey())) {
            QJsonArray removed = state.value(QLatin1String(kLegacyRemoved)).toArray();
            if (!removed.contains(uuid)) removed.append(uuid);
            state.insert(QLatin1String(kLegacyRemoved), removed);
        }
        if (activeUuid() == uuid) state.insert(QLatin1String(kOfflineCurrent), QString());
        return writeOfflineState(state, errorOut);
    }
#endif
    // **先**问清"它是不是当前账号"，再动列表。顺序反过来的话，删离线账号那一条会漏掉
    // 收尾：离线账号的"当前"是靠列表里那一项证实的（见 activeUuid() 第二档），列表一改
    // 就问不出来了 —— 于是活动槽（本来就空的）和 `CurrentAccountUuid` 都不会被清，
    // 盘上留下一个指向不存在账号的孤儿键。
    const QString current = activeUuid();
    const bool wasCurrent = current == uuid;
#ifdef Q_OS_LINUX
    const bool wasParked = !onlineSlotSelected() &&
        activeMinecraftPayload(false).value(QLatin1String(kUuidField)).toString() == uuid;
#else
    const bool wasParked = false;
#endif
    bool readable = false;
    const QJsonArray array = readAccounts(&readable);
    if (!readable) {
        if (errorOut) *errorOut = unreadableListMessage();
        return false;
    }
    QJsonArray kept;
    bool found = false;
    for (const QJsonValue &value : array) {
        const QJsonObject item = value.toObject();
        if (item.value(QLatin1String(kUuidField)).toString() == uuid) {
            found = true;
            continue;
        }
        kept.append(item);
    }
    if (!found && !wasParked) return false;
#ifdef Q_OS_LINUX
    if ((wasCurrent || wasParked) && !currentOnlineStorageReadable()) {
        if (errorOut) *errorOut = unreadableListMessage();
        return false;
    }
#endif
    const bool dropOfflineSelection = !wasCurrent && !current.isEmpty() &&
                                      !offlineAllowed(kept) && isOffline(current);
    if (!wasCurrent && !wasParked && !dropOfflineSelection) return writeAccounts(kept, errorOut);
#ifdef Q_OS_LINUX
    if (dropOfflineSelection) {
        // 移除最后一个已验证账号，清空离线选择，同时保留无关的暂存凭据。
        const auto stored = TokenStore::encodeJson(accountList(kept));
        if (stored.isEmpty()) {
            if (errorOut) *errorOut = unreadableListMessage();
            return false;
        }
        QVariantMap next{{TokenStore::accountsKey(), stored}, {TokenStore::currentUuidKey(), QVariant()}};
        state.insert(QLatin1String(kOfflineCurrent), QString());
        setOfflineState(next, state);
        if (wasParked) {
            next.insert(TokenStore::microsoftKey(), QVariant());
            next.insert(TokenStore::minecraftKey(), QVariant());
        }
        return TokenStore::writeAccountSettings(next, errorOut);
    }
#endif
    if (!TokenStore::writeAccountState({}, {}, {}, errorOut, accountList(kept))) return false;
    if (dropOfflineSelection || wasParked) return true;
    qInfo().noquote() << QCoreApplication::translate("AccountStore", "已移除当前账号并清除其登录信息。");
    return true;
}

bool AccountStore::logout() {
#ifdef Q_OS_LINUX
    QJsonObject state = readOfflineState();
    if (state.contains(QLatin1String(kOfflineCurrent)) || isOffline(activeUuid())) {
        if (activeUuid().isEmpty()) return false;
        state = readOfflineState();
        state.insert(QLatin1String(kOfflineCurrent), QString());
        return writeOfflineState(state);
    }
    if (!currentOnlineStorageReadable()) return false;
#endif
    // 本来就没登录：别去动盘上那三个键（清一遍是空操作，但返回 true 会让界面说一句
    // "已退出登录"，而用户看到的界面本来就是未登录 —— 那句话是假的）。
    if (activeUuid().isEmpty()) {
        return false;
    }
    // 先在内存中保留最新在线凭据。离线账号或不完整凭据无需改写列表。
    QJsonObject updated;
    QString clearError;
    if (activeCredentialWouldBeLost()) {
        QJsonArray accounts;
        if (!prepareSwitch(accounts, &clearError)) {
            qWarning().noquote() << QCoreApplication::translate("AccountStore", "退出登录前，保存当前账号失败：") << clearError;
            return false;
        }
        updated = accountList(accounts);
    }
    if (!TokenStore::writeAccountState({}, {}, {}, &clearError, updated)) {
        qWarning().noquote() << QCoreApplication::translate("AccountStore", "退出登录时清除登录信息失败：") << clearError;
        return false;
    }
    qInfo().noquote() << QCoreApplication::translate("AccountStore", "已退出登录，账号仍保存在列表中。");
    return true;
}

// ============================ 离线账号 ============================
//
// 一条离线账号 = 列表里的一项 + 一个名字，盘上没有它的任何凭据。"身份"就是那个 uuid，
// 而 uuid 是从名字按游戏自己那套规则推出来的（见 offlineUuidFor()）。

QString AccountStore::offlineUuidFor(const QString &name) {
    // md5("OfflinePlayer:" + 名字) → 把版本位/变体位摆成 RFC 4122 v3。
    // 摆位这一句不能省：游戏在离线模式下给玩家算 uuid 时做的就是这件事，少了它推出来的
    // 是另一个值 —— 而那个值不会报错，只会让"启动器里的身份"和"游戏里的身份"悄悄错开。
    QByteArray digest = QCryptographicHash::hash(
        QByteArrayLiteral("OfflinePlayer:") + name.toUtf8(), QCryptographicHash::Md5);
    digest[6] = char((digest.at(6) & 0x0F) | 0x30);
    digest[8] = char((digest.at(8) & 0x3F) | 0x80);
    return QString::fromLatin1(digest.toHex());
}

bool AccountStore::addOffline(const QString &name, QString *errorOut) {
    const QString trimmed = name.trimmed();
    static const QRegularExpression profileName(QStringLiteral("\\A[A-Za-z0-9_]{3,16}\\z"));
    if (!profileName.match(trimmed).hasMatch()) {
        if (errorOut != nullptr) {
            *errorOut = QCoreApplication::translate("AccountStore", "离线账号名称须为 3 至 16 个字符，只能使用英文字母、数字和下划线。");
        }
        return false;
    }

    const QString uuid = offlineUuidFor(trimmed);
#ifdef Q_OS_LINUX
    const QJsonArray online = readAccounts(nullptr, false);
    if (!offlineAllowed(online)) {
        if (errorOut) *errorOut = offlineReason();
        return false;
    }
    if (!compatibleIdentity(online, uuid, true, {}, errorOut)) return false;
    const auto active = activeMinecraftPayload(false);
    if (!active.isEmpty() && !compatibleIdentity(QJsonArray{active}, uuid, true, {}, errorOut)) return false;
    QJsonObject state = readOfflineState();
    const auto entry = offlineRecord(uuid, trimmed, QDateTime::currentDateTimeUtc().toString(Qt::ISODate));
    state.insert(QLatin1String(kAccountsField), withAccount(offlineEntries(state), entry));
    state.insert(QLatin1String(kOfflineCurrent), uuid);
    return writeOfflineState(state, errorOut);
#else
    QJsonObject entry;
    entry.insert(QLatin1String(kUuidField), uuid);
    entry.insert(QLatin1String(kNameField), trimmed);
    entry.insert(QLatin1String(kSavedAtField), QDateTime::currentDateTimeUtc().toString(Qt::ISODate));
    entry.insert(QLatin1String(kOfflineField), true);

    // 同名 = 同一个 uuid = 同一个人，就地更新，否则追加。
    //
    // NOTE: 名字是**逐字节**比的，不是"改个大小写也算同一个"：offlineUuidFor() 是
    // md5("OfflinePlayer:" + name)，大小写不同就是
    // 不同的字节、不同的 uuid —— `Steve` 和 `steve` 在这份列表里是两条，点它们进的是
    // 两个不同的离线身份；按"大小写不敏感"写测试会写出一个跟代码相反的期望值。
    QJsonArray array;
    if (!prepareSwitch(array, errorOut) || !compatibleIdentity(array, uuid, true, {}, errorOut)) {
        return false;
    }
    if (!offlineAllowed(array)) {
        if (errorOut != nullptr) *errorOut = offlineReason();
        return false;
    }
    bool replaced = false;
    for (int i = 0; i < array.size(); ++i) {
        const QJsonObject existing = array.at(i).toObject();
        if (existing.value(QLatin1String(kUuidField)).toString() == uuid) {
            array.replace(i, entry);
            replaced = true;
            break;
        }
    }
    if (!replaced) {
        array.append(entry);
    }
    return TokenStore::writeAccountState({}, {}, uuid, errorOut, accountList(array));
#endif
}

bool AccountStore::isOffline(const QString &uuid) {
    return entryFor(uuid).value(QLatin1String(kOfflineField)).toBool();
}

// ============================ 第三方认证账号 ============================
//
// 一条第三方账号 = 列表里的一项 + 活动槽里那份 payload（`kind` = authlib）。
// 它没有微软那一半：换令牌用的是 payload 里的 `client_token` 和 `api_root`，
// 调的是那台认证服务器（见 AuthlibClient）。

bool AccountStore::isAuthlib(const QString &uuid) {
    const QJsonObject entry = entryFor(uuid);
    if (entry.value(QLatin1String(kOfflineField)).toBool()) {
        return false;
    }
    return AuthlibClient::isAuthlibPayload(entry.value(QLatin1String(kMinecraftField)).toObject());
}

bool AccountStore::addAuthlib(const QJsonObject &payload, QString *errorOut) {
    if (!AuthlibClient::isAuthlibPayload(payload)) {
        if (errorOut != nullptr) {
            *errorOut = QCoreApplication::translate("AccountStore", "这不是一份第三方认证凭据。");
        }
        return false;
    }
    const QString uuid = payload.value(QLatin1String(kUuidField)).toString();
    if (uuid.isEmpty()) {
        if (errorOut != nullptr) {
            *errorOut = QCoreApplication::translate("AccountStore", "第三方认证凭据缺少角色 UUID。");
        }
        return false;
    }

    QJsonArray accounts;
    if (!prepareSwitch(accounts, errorOut) ||
        !stageOnlineAccount(accounts, payload, {}, errorOut)) return false;
    return TokenStore::writeAccountState({}, payload, uuid, errorOut, accountList(accounts));
}
