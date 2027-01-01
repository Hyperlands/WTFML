/**
 * @file PlayerSkinController.cpp
 * @brief 实现玩家外观的选取、取回、认领与降级。
 */
#include "controllers/PlayerSkinController.hpp"

#include <QFile>

// `SkinModel::defaultSteveSkin()` —— 载不进那张贴图时的**兜底外观**（内置的自绘默认皮肤，
// 见 assets/skins/README.md；不打包官方那张 Steve 贴图）。`ui/` 在这一层的上面两级（src/controllers/ →
// src/ → 仓库根），和 MainWindow.cpp 那边写 `..\ui\...` 是同一个意思。
#include "../../ui/SkinModel.hpp"
#include "auth/AccountStore.hpp"
#include "auth/AuthManager.hpp"
#include "auth/SkinApi.hpp"
#include "manage/DefaultSkin.hpp"
#include "manage/OfflineSkin.hpp"

namespace {
/// 会话档案的传播延迟窗口：玩家刚在启动器里换过披风后，这段时间内返回的旧地址不采纳。
constexpr int kCapePropagationGraceMs = 2 * 60 * 1000;
}  // namespace

PlayerSkinController::PlayerSkinController(AuthManager *auth, PlayerSkinStore *store,
                                           QObject *parent)
    : QObject(parent), m_auth(auth), m_store(store), m_skinApi(store ? store->skinApi() : nullptr) {
    // 数据源是主窗口那边的成员对象（它们的生命周期本来就比外观这一件事长得多），
    // 所以这里只接信号、不接管所有权 —— 认人靠的是它们自己。主窗口在构造里就把它们连上，
    // 见 MainWindow 的接线那一段。
    if (m_store != nullptr) {
        // 先由数据层校验 PNG 头和尺寸，再解码。只有头完整的残缺图片也要重新下载。
        m_store->setTextureValidator([](const QByteArray &png) {
            return !QImage::fromData(png, "PNG").isNull();
        });
        connect(m_store, &PlayerSkinStore::profileUnavailable, this, &PlayerSkinController::hintChanged);
        connect(m_store, &PlayerSkinStore::profileReady, this, &PlayerSkinController::onProfileReady);
        connect(m_store, &PlayerSkinStore::textureReady, this, &PlayerSkinController::onTextureReady);
        connect(m_store, &PlayerSkinStore::failed, this, &PlayerSkinController::onStoreFailed);
    }
}

bool PlayerSkinController::offlineIdentity() {
    // 判据只有一个：**当前账号本身**是不是一个离线账号（不是"主页上某个框勾没勾"，
    // 那个开关 已经去掉了，见 AccountStore）。离线账号的 uuid 是
    // md5("OfflinePlayer:" + 名字)，所以"同名 = 同一个身份"。
    //
    // 读的是**盘上的活动槽**（AccountStore 那几个函数都是静态的、直接读写盘），不是
    // AuthManager 里那份内存副本 —— 两者在"切账号"那一刻会短暂不一致（activate() 先写盘，
    // 紧接着才调 setOfflinePlayer() / reloadStoredAccount()），而盘上那份才是权威。
    // 没有当前账号（从没登录、或者刚把当前那个删掉）时 activeUuid() 是空串，isOffline()
    // 对空串回 false —— 那种状态是"未登录"，不是"离线"。
    //
    // NOTE: 这一位是**全仓的唯一出处**（`MainWindow::offlineIdentity()` 只是一句转手）：
    // 底栏那行身份、启动时要不要令牌、外观这条路联不联网，三处各判一次就会出现
    // "底栏说离线、启动时却去要凭据"。它是静态的，所以判它不需要一个 controller 实例。
    return AccountStore::isOffline(AccountStore::activeUuid());
}

PlayerSkinController::HintFacts PlayerSkinController::hintFacts() const {
    HintFacts facts;
    facts.offline = offlineIdentity();
    facts.loggedIn = m_auth != nullptr && m_auth->loggedIn();
    facts.thirdParty = m_auth != nullptr && m_auth->accountKind() == AuthManager::AccountKind::Authlib;
    facts.hasSkin = !m_skinPath.isEmpty();
    facts.hasCape = !m_capePath.isEmpty();
    facts.fetching = m_store && m_store->fetching(m_skinProfile.skinUrl);
    facts.offlineDefaultSkinVersionId = m_offlineDefaultSkinVersion;
    facts.offlineCustomSkin = m_offlineCustomSkin;
    return facts;
}

QStringList PlayerSkinController::offlineDefaultSkinCacheVersions(
    const QString &currentVersionId, const QString &lastLaunchedVersionId) const {
    // 猜"当初按哪个实例算的那张官方默认皮肤"，**按可能性从高到低**：
    // · 上一轮真的算过的那一个（m_offlineDefaultSkinVersion）—— 最准的一个；
    // · 现在选中的那个实例 —— 用户切到谁身上就按谁算；
    // · 上次启动过的版本 —— 换过实例、或者那会儿没选中任何版本时的兜底。
    // 三档都空就是空表（那时候这条路直接落空，退回首字母方块）。
    // NOTE: 一个账号只要**当过**当前账号，它的那张图就躺在盘上，而这三种猜测里总有一个
    // 能命中 —— 这正是"面板里三个人的脸都能画出来"的来源。
    QStringList versions;
    const auto add = [&versions](const QString &versionId) {
        if (!versionId.isEmpty() && !versions.contains(versionId)) {
            versions.append(versionId);
        }
    };
    add(m_offlineDefaultSkinVersion);
    add(currentVersionId);
    add(lastLaunchedVersionId);
    return versions;
}

void PlayerSkinController::reload(const QString &versionId) {
    const bool offline = offlineIdentity();
    const bool microsoft = !offline && m_auth->loggedIn() &&
                           m_auth->accountKind() == AuthManager::AccountKind::Microsoft;
    const QString uuid = microsoft ? PlayerSkinStore::uuidKey(m_auth->playerUuid()) : QString();
    const bool changed = m_store->selectAccount(uuid);
    m_offlineDefaultSkinVersion.clear();
    m_offlineCustomSkin = false;
    m_capeRefetchRequested = false;
    if (changed || uuid.isEmpty()) {
        m_skinProfile = {};
        m_profileOwner = uuid;
        applyPlayerSkin({}, {}, false);
    }

    // ---------- 离线账号那一档：手动挑的 → 算出来的 → 内置 Steve ----------
    //
    // 这一档必须在下面 !loggedIn() **之前**：离线账号必然同时是"没有登录态"
    // （AuthManager::setOfflinePlayer() 把 uuid 和令牌一起清了，见 AuthManager.cpp），
    // 摆在那句后面就等于永远走不到 —— 离线账号的预览永远是那张写死的
    // 内置 Steve。
    //
    // 判据是 offlineIdentity()（当前账号本身是不是离线账号），不是"有没有勾某个框"。
    // **未登录（压根没有当前账号）不走这一档**：没有身份就没有可记的地方（那张图要按
    // 账号记在盘上），也没人可挑。
    if (offline) {
        // ⓪ **用户自己挑的那张最优先**（「账号与皮肤」里那颗「更换皮肤…」，见 OfflineSkin）。
        // 这是一句明确的产品次序：手动挑过 = 用户说了算，游戏规矩算出来的那张只是"没有
        // 手动挑过时"的默认值。它不像官方默认皮肤那样跟着实例走 —— 换版本不该把用户
        // 亲自挑的那张换掉。
        const QString accountUuid = AccountStore::activeUuid();
        const QString manualPath = OfflineSkin::skinPathFor(accountUuid);
        if (!manualPath.isEmpty() && QFile::exists(manualPath)) {
            m_offlineCustomSkin = true;
            applyPlayerSkin(manualPath, QString(),
                            OfflineSkin::loadModel(accountUuid) == QStringLiteral("slim"));
            emit hintChanged();
            return;
        }

        // ① 先算"游戏会给这个名字分配哪一张官方默认皮肤"（见 DefaultSkin）：那个"随机"其实
        // 是确定的，图就在**本地那个版本的客户端 JAR** 里，一个字节都不用下。同一个
        // (账号, 版本) 算过一次之后连 JAR 都不碰（缓存命中 = 两次 QFile::exists）。
        //
        // 名字取的是**进 --username 的那一个**（m_auth->playerName()）而不是
        // AccountStore 里那份存档：游戏是拿前者算 uuid 的，差一个字符就是另一张脸。
        // 版本取的是当前选中的那个实例 —— 换版本这张脸真的会变（两套规矩算出来的不是
        // 同一张，见 DefaultSkin.hpp 文件头），所以换版本时外面会重叫一次 reload()。
        QString defaultPath;
        bool defaultSlim = false;
        QString defaultReason;
        const DefaultSkin::Result resolveResult = DefaultSkin::resolve(
            m_auth->playerName(), versionId, &defaultPath, &defaultSlim, &defaultReason);
        if (resolveResult == DefaultSkin::Result::Resolved) {
            m_offlineDefaultSkinVersion = versionId;
            // 这张图**不是一份档案**（它没有地址、离线账号也没有披风），所以 m_skinProfile
            // 保持空着：上一轮若有别人的贴图回来，地址对不上就丢掉了（见 onTextureReady）。
            applyPlayerSkin(defaultPath, QString(), defaultSlim);
            return;
        }
        // Unavailable 是**常态**：没装任何版本、或者那个目录里没有客户端 JAR（不是原版
        // 客户端，第三方安装器做的薄壳 JAR 就长那样）—— 都不值得报。Failed 才是真出错
        // （读 JAR 失败、写不出去），那种留一行日志，不然"怎么老是随机那张"无从查起。
        if (resolveResult == DefaultSkin::Result::Failed) {
            emit logMessage(tr("计算离线默认皮肤失败：%1").arg(defaultReason));
        }

        // ② 算不出来（没选实例，或加载器实例的 JAR 里没有原版贴图）就留着开头摆好的内置 Steve：
        // 游戏里是按名字分配默认皮肤的，预览不再随机抽一张，免得和游戏里不一样。
        emit hintChanged();
        return;
    }

    if (uuid.isEmpty()) return;

    // 恢复账号与贴图缓存所在的目录相互独立。即使没有本地档案，也要后台查一次。
    PlayerSkinProfile cached;
    const bool hasCache = PlayerSkinStore::loadCachedProfile(uuid, &cached);
    if (hasCache) {
        m_capePath.clear();
        m_skinProfile = cached;
        // 冷启动时先读披风，命中两张缓存只需要画一次完整的外观。
        m_store->fetchTexture(cached.capeUrl);
        m_store->fetchTexture(cached.skinUrl);
    }

    // 主页和披风列表共享两分钟内的账号档案。不能为了预览而同步刷新登录凭据。
    if (changed || !hasCache || !m_store->skinApi()->cachedCapes(uuid, /*freshOnly=*/true)) {
        const bool valid = !m_auth->needsRelogin() && m_auth->tokenSecondsLeft() > 0;
        m_store->refreshForUuid(uuid, valid ? m_auth->savedAccessToken() : QString(), /*reuseFresh=*/true);
    }
    emit hintChanged();
}

void PlayerSkinController::onProfileReady(const QString &uuid, const PlayerSkinProfile &profile) {
    // 回来的时候身份可能已经变了：用户在请求飞着的时候换了账号、删掉了那个账号，或者
    // 登出了。**不是同一个身份就整份丢掉** —— 这份档案是发请求时那个人的，照着它落盘
    // 会把 A 的脸写进 profile-<B>.json（那份文件跨重启生效：下次开窗先按它画出 A 的
    // 外观，直到下一次刷新成功才纠正），照着它画就是"切了账号，脸还是上一个人的"。
    //
    // 判据取 uuidKey()：它和 refreshForUuid() 里用的是同一个规整函数，所以"带不带横线"
    // 不会让这一比较失败。
    if (uuid.isEmpty() || !m_auth || m_auth->accountKind() != AuthManager::AccountKind::Microsoft ||
        uuid != PlayerSkinStore::uuidKey(m_auth->playerUuid())) {
        return;
    }
    m_profileOwner = uuid;
    PlayerSkinProfile resolved = profile;
    // 换披风成功时，皮肤可能还没取到。传播期间保留本地选择（包括隐藏披风）。
    if (m_hasLocalCape && m_localCapeUuid == uuid && m_localCapeChangedAt.isValid()) {
        if (m_localCapeChangedAt.elapsed() >= kCapePropagationGraceMs || profile.capeUrl == m_localCapeUrl)
            m_hasLocalCape = false;
        else
            resolved.capeUrl = m_localCapeUrl;
    }
    const bool same = resolved.sameAs(m_skinProfile);
    const bool capeChanged = resolved.capeUrl != m_skinProfile.capeUrl;
    m_skinProfile = resolved;
    reconcileCapeList(uuid, resolved.capeUrl);
    if (!same) {
        QString error;
        if (!PlayerSkinStore::saveProfile(uuid, resolved, &error)) {
            emit logMessage(tr("保存玩家外观档案失败：%1").arg(error));
        }
    }

    // 摘下披风后立即去掉旧图。档案未变时也检查两张贴图是否都已就绪。
    if (capeChanged) {
        m_capePath.clear();
        if (!m_skinPath.isEmpty()) applyPlayerSkin(m_skinPath, {}, resolved.variant == QStringLiteral("slim"));
    }
    if (!same || m_skinPath != PlayerSkinStore::cachePathForUrl(resolved.skinUrl)) {
        m_store->fetchTexture(resolved.skinUrl);
    }
    if (!resolved.capeUrl.isEmpty() && m_capePath != PlayerSkinStore::cachePathForUrl(resolved.capeUrl)) {
        m_store->fetchTexture(resolved.capeUrl);
    }
    emit hintChanged();
}

void PlayerSkinController::onTextureReady(const QString &url, const QString &path) {
    if (url.isEmpty() || m_auth->accountKind() != AuthManager::AccountKind::Microsoft ||
        m_profileOwner != PlayerSkinStore::uuidKey(m_auth->playerUuid())) return;
    const bool slim = m_skinProfile.variant == QStringLiteral("slim");
    if (url == m_skinProfile.skinUrl) {
        applyPlayerSkin(path, m_capePath, slim);
    } else if (url == m_skinProfile.capeUrl) {
        // 披风先到时先保留路径。空皮肤会触发默认外观并清空已到的披风。
        if (m_skinPath.isEmpty()) m_capePath = path;
        else applyPlayerSkin(m_skinPath, path, slim);
    }
}

void PlayerSkinController::onStoreFailed(const QString &message) {
    // 外观是**装饰**：取不到就静默退回默认外观。这是全仓唯一一处不弹窗的错误，
    // 理由（别的错误都让用户做不成他想做的事，而这个只是不好看）写在
    // PlayerSkinStore.hpp 文件头。但日志得留一行，否则真出问题无从查起。
    emit logMessage(tr("获取玩家皮肤失败：%1").arg(message));
    if (m_skinPath.isEmpty()) {
        // 已经有真皮肤在屏幕上时**不改那句话**：多数失败是**披风**那一张（皮肤早就画
        // 好了），这时候说"取不到皮肤"是错的。
        emit hintChanged();
    }
}

void PlayerSkinController::applyPlayerSkin(const QString &skinPath, const QString &capePath,
                                           bool slim) {
    QImage skin;
    if (!skinPath.isEmpty()) {
        skin = QImage(skinPath);
    }
    QImage cape;
    if (!capePath.isEmpty()) {
        cape = QImage(capePath);
    }
    if (skin.isNull()) {
        // 载不进来（文件被删了、下了一半、或者路径本来就是空的）→ 退回默认外观。
        // 这是**正常的一条路**，不是异常：这条路上 UI 什么都不用说，右栏那句话会由
        // 主窗口按"手上有没有真皮肤"重新挑一档（skinChanged 那一趟它会顺带刷）。
        skin = SkinModel::defaultSteveSkin();
        cape = QImage();
        m_skinPath.clear();
        m_capePath.clear();
    } else {
        // 只记**真的载入成功了的**路径：所以 m_skinPath 为空就等于"现在显示的是默认外观"。
        m_skinPath = skinPath;
        m_capePath = cape.isNull() ? QString() : capePath;
    }

    // 剩下的都是"把这套外观摆到那几个窗口上""图省着算一次""那句话重挑一遍"—— 三件事都
    // 只有主窗口做得到（那些控件是它的），所以这里发一张**已经画得出来的图**出去。
    // NOTE: 那张图必须是**已经载进来的**（上面退回默认外观那一步保证了这一点）—— 主窗口
    // 那边是直接把这张图交给控件的，它没有"载不进来怎么办"这一说。
    emit skinChanged(skin, cape, slim);
}

void PlayerSkinController::reconcileCapeList(const QString &uuid, const QString &capeUrl) {
    if (m_skinApi == nullptr || m_auth == nullptr) {
        return;
    }
    if (m_auth->accountKind() != AuthManager::AccountKind::Microsoft) {
        return;
    }
    bool changed = false;
    const SkinApi::CapeUrlMatch match = m_skinApi->updateActiveCapeByUrl(uuid, capeUrl, &changed);
    if (match == SkinApi::CapeUrlMatch::NoList) {
        return;
    }
    if (changed) {
        emit capesChanged(uuid);
    }
    if (match != SkinApi::CapeUrlMatch::Missing || m_capeRefetchRequested) {
        return;
    }
    // 当前穿的这件不在列表里（说明有新披风）：令牌有效就重取一次列表（每轮 reload 最多一次）。
    const QString token = m_auth->savedAccessToken();
    if (token.isEmpty() || m_auth->tokenSecondsLeft() <= 0 || m_auth->needsRelogin()) {
        return;
    }
    m_capeRefetchRequested = true;
    m_store->refreshForUuid(uuid, token);
}

void PlayerSkinController::setCapeUrl(const QString &capeUrl, bool localChoice) {
    const QString uuid = PlayerSkinStore::uuidKey(m_auth->playerUuid());
    if (uuid.isEmpty() || m_profileOwner != uuid || m_auth->accountKind() != AuthManager::AccountKind::Microsoft)
        return;
    if (localChoice) {
        m_localCapeUrl = capeUrl;
        m_localCapeUuid = uuid;
        m_hasLocalCape = true;
        m_localCapeChangedAt.start();
        m_store->cancelProfileRefresh();
        if (m_skinProfile.skinUrl.isEmpty()) m_store->refreshForUuid(uuid);
    } else if (m_hasLocalCape && m_localCapeUuid == uuid && m_localCapeChangedAt.isValid() &&
               m_localCapeChangedAt.elapsed() < kCapePropagationGraceMs && capeUrl != m_localCapeUrl) {
        return;
    }
    // 账号页重铺缓存时也会调用这里。只在用户实际写入时取消在途档案。
    if (m_skinProfile.capeUrl != capeUrl) {
        m_skinProfile.capeUrl = capeUrl;
        m_capePath.clear();
        QString error;
        if (!m_skinProfile.skinUrl.isEmpty() && !PlayerSkinStore::saveProfile(uuid, m_skinProfile, &error))
            emit logMessage(tr("保存玩家外观档案失败：%1").arg(error));
        if (!m_skinPath.isEmpty()) applyPlayerSkin(m_skinPath, {}, m_skinProfile.variant == QStringLiteral("slim"));
    }
    // 冷启动只读到了旧列表时等档案确认，再去下载该玩家实际穿戴的披风。
    if ((localChoice || !m_skinProfile.skinUrl.isEmpty()) && !capeUrl.isEmpty() &&
        m_capePath != PlayerSkinStore::cachePathForUrl(capeUrl))
        m_store->fetchTexture(capeUrl);
}
