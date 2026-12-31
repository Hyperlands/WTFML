#pragma once
// 服务端表单的异步版本选择接线；页面只接收列表，不负责联网。
#include "NewServerPage.hpp"
#include "ServerSettingsPage.hpp"
#include <QCoreApplication>
#include <QRegularExpression>
#include "net/ControlGet.hpp"
#include "manage/VersionManager.hpp"
#include "download/ServerInstall.hpp"
#include "download/FabricApi.hpp"
#include "download/ResourceStore.hpp"
#include "MainWindowUI.hpp"
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QJsonDocument>
#include <QJsonArray>
#include <QMap>
#include <QHash>
#include <utility>
#include <QPointer>
#include <QTimer>

class ServerVersionPicker final : public QObject {
    Q_DECLARE_TR_FUNCTIONS(ServerVersionPicker)
public:
    /// 「Fabric API」那一行（#167）的列表状态，和安装页那一行同四档。
    enum class FabricApiState { Fetching, Failed, Empty, Ready };

    ServerVersionPicker(NewServerPage *page, VersionManager *versions, ResourceStore *store = nullptr)
        : QObject(page), m_page(page), m_versions(versions), m_store(store) {
        m_network = new QNetworkAccessManager(this);
        connect(page, &NewServerPage::fieldsChanged, this, [this] { schedule(); });
        connect(page, &NewServerPage::versionsRetryRequested, this, [this] {
            m_cache.remove(m_page->flavorToken()); m_key.clear(); m_apiGame.clear(); schedule();
        });
        if (m_store != nullptr) {
            connect(m_store, &ResourceStore::versionsFinished, this,
                    [this](const QString &key, const QList<ResourceCatalog::VersionEntry> &list, const QString &problem) {
                // 安装页、资源页那几把钥匙和换了游戏版本之后才回来的旧回复一律不认。
                if (m_apiGame.isEmpty() || key != FabricApi::serverRequestKey(m_apiGame)) return;
                // 点「刷新」时旧那一趟已经被换掉（`fetchVersions` 同一个键只认最后一发），但它
                // 的答复可能**抢在新那一发前面**落下来（拒掉 / 超时）。不把那一份算数 ——
                // 否则新请求还没回，这一行就先闪一下「获取失败」或把旧列表摆回来。
                if (m_apiEpoch != m_apiRequestEpoch.value(m_apiGame, 0)) return;
                m_apiVersions = problem.isEmpty() ? list : QList<ResourceCatalog::VersionEntry>();
                m_apiState = !problem.isEmpty() ? FabricApiState::Failed
                             : list.isEmpty()   ? FabricApiState::Empty
                                                : FabricApiState::Ready;
                pushFabricApi();
            });
        }
        connectLoaderVersions();
        schedule();
    }

    ServerVersionPicker(ServerSettingsPage *page, VersionManager *versions)
        : QObject(page), m_upgradePage(page), m_versions(versions),
          m_network(new QNetworkAccessManager(this)) {
        m_editDebounce.setSingleShot(true);
        m_editDebounce.setInterval(250);
        connect(&m_editDebounce, &QTimer::timeout, this, [this] { refresh(); });
        connect(page, &ServerSettingsPage::upgradeVersionEdited, this, [this] {
            const QString version = game();
            if (version != m_previousGame) {
                m_key.clear();
                m_upgradePage->setUpgradeChoices(Field::Loader, {}, m_upgradeFlavor == "quilt", false, false);
                m_upgradePage->setUpgradeChoices(Field::Build, {}, true, false, false);
                m_previousGame = version;
            }
            m_editDebounce.start();
        });
        connect(page, &ServerSettingsPage::upgradeSectionOpened, this, [this] { schedule(); });
        connect(page, &ServerSettingsPage::upgradeSnapshotVisibilityChanged, this, [this] {
            if (!m_upgradeGameChoices.isEmpty()) pushGameChoices();
        });
        connect(page, &ServerSettingsPage::upgradeChoicesRetryRequested, this, [this] {
            m_cache.remove(m_upgradeFlavor);
            m_key.clear();
            m_gameCatalogRequested = false;
            delete m_gameRequest.data();
            schedule();
        });
        connect(versions, &VersionManager::versionsFetched, this, [this](const QStringList &) {
            if (!m_gameCatalogRequested) return;
            if (!hasBuilds()) {
                const auto candidates = m_versions->availableVersions();
                if (!candidates.isEmpty()) m_upgradeGameChoices = candidates;
            }
            if (!m_upgradeGameChoices.isEmpty()) pushGameChoices();
        });
        connectLoaderVersions();
    }

    void resetUpgrade(const QString &token, const QString &sourceGame) {
        m_editDebounce.stop();
        m_upgradeFlavor = token;
        m_previousGame = sourceGame;
        m_key.clear();
        m_gameCatalogRequested = false;
        m_upgradeGameChoices.clear();
        delete m_request.data();
        delete m_gameRequest.data();
        delete m_buildRequest.data();
        m_status.clear();
        m_upgradePage->setUpgradeChoiceStatus({});
        m_upgradePage->setUpgradeGamePlaceholder(MainWindowUI::loaderVersionFetchingText());
        m_upgradePage->setUpgradeFieldsVisible(needsLoader(token), needsInstaller(token), hasBuilds());
    }

    FabricApiState fabricApiState() const { return m_apiState; }
    /// 页面上那一行选中的那一版；不装（藏着 / 「不安装」/ 列表没到）回 nullptr。
    const ResourceCatalog::VersionEntry *fabricApiChoice() const {
        const int index = m_apiState == FabricApiState::Ready ? m_page->fabricApiIndex() : -1;
        return index >= 0 && index < m_apiVersions.size() ? &m_apiVersions.at(index) : nullptr;
    }
    /// 每次重新开建服务端页时调一次：页面那边把档位静默摆回原版（`setFlavors()` 带
    /// `QSignalBlocker`，`refresh()` 一次都不跑），这里却还记得上一趟问过哪一档 ——
    /// 用户再切到 Fabric 时 `refresh()` 的判重把它挡回去，那一行留着上一趟选的
    /// 「不安装」。这里就地把那一行按已有列表重摆一遍（回到默认那一版）。
    void resetFabricApiForPageOpen() { pushFabricApi(); }
    /// 测试截图用：不联网，直接按给的列表摆那一行（@p state 不是 Ready 时 @p list 不看）。
    void setFabricApiForTest(const QString &game, FabricApiState state,
                             const QList<ResourceCatalog::VersionEntry> &list) {
        m_apiGame = game;
        m_apiState = state;
        m_apiVersions = state == FabricApiState::Ready ? list : QList<ResourceCatalog::VersionEntry>();
        pushFabricApi();
    }
private:
    using Field = ServerSettingsPage::UpgradeField;

    QString flavor() const { return m_page ? m_page->flavorToken() : m_upgradeFlavor; }
    QString game() const { return m_page ? m_page->gameVersion() : m_upgradePage->upgradeVersion(); }

    void connectLoaderVersions() {
        connect(m_versions, &VersionManager::loaderVersionsFetched, this,
                [this](const QString &version, VersionManager::LoaderKind kind, bool ok,
                       const LoaderMeta::LoaderVersionList &list, const QString &) {
            const QString token = flavor();
            if (version != game() || kind != loaderKind(token) || !needsLoader(token)) return;
            setChoices(false, ok ? ordered(list) : QStringList(),
                       ok ? tr("暂无可用版本") : tr("获取失败，请刷新重试"));
        });
    }

    void setStatus(Field field, const QString &text) {
        m_status.insert(field, text);
        QStringList messages;
        for (const auto &value : std::as_const(m_status)) {
            if (!value.isEmpty() && !messages.contains(value)) messages.append(value);
        }
        m_upgradePage->setUpgradeChoiceStatus(messages.join(QStringLiteral(" · ")));
    }

    void setChoices(bool installer, const QStringList &list, const QString &status = {}) {
        if (m_page) {
            m_page->setVersionChoices(installer, list, status);
            return;
        }
        const auto field = installer ? Field::Installer : Field::Loader;
        const bool automatic = !installer && m_upgradeFlavor == QLatin1String("quilt");
        m_upgradePage->setUpgradeChoices(field, list, automatic, !automatic);
        setStatus(field, list.isEmpty() ? status : QString());
    }

    void setLoading(bool installer) {
        if (m_page) {
            m_page->setVersionsLoading(installer);
        } else {
            setStatus(installer ? Field::Installer : Field::Loader, MainWindowUI::loaderVersionFetchingText());
        }
    }

    bool hasBuilds() const { return m_upgradeFlavor == "paper" || m_upgradeFlavor == "purpur"; }
    void pushGameChoices() {
        const auto list = m_versions->upgradeGameVersions(m_upgradeGameChoices, m_upgradePage->showsUpgradeSnapshots());
        if (!m_upgradeGameChoices.isEmpty())
            m_upgradePage->setUpgradeGamePlaceholder(ServerSettingsPage::upgradeGamePromptText());
        m_upgradePage->setUpgradeGameVersions(list);
        setStatus(Field::Game, list.isEmpty() ? MainWindowUI::loaderVersionUnavailableText() : QString());
    }

    using MetadataReady = std::function<void(const QByteArray &)>;
    RequestBudget::ControlGet *requestMetadata(const QString &url, MetadataReady ready) {
        QNetworkRequest request{QUrl(url)};
        request.setTransferTimeout(15000);
        request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);
        request.setHeader(QNetworkRequest::UserAgentHeader, QStringLiteral("WTFML (https://github.com/Hyperlands/WTFML)"));
        return RequestBudget::ControlGet::start(this, m_network, request, 15000,
            [ready = std::move(ready)](QNetworkReply *reply, const QString &) {
                const QByteArray body = reply && reply->error() == QNetworkReply::NoError && reply->isOpen()
                                            ? reply->readAll() : QByteArray();
                if (reply) reply->deleteLater();
                ready(body);
            });
    }

    void requestGameChoices() {
        if (m_gameCatalogRequested) return;
        m_gameCatalogRequested = true;
        if (m_upgradePage != nullptr)
            m_upgradePage->setUpgradeGamePlaceholder(MainWindowUI::loaderVersionFetchingText());
        if (!hasBuilds()) {
            const auto candidates = m_versions->availableVersions();
            if (!candidates.isEmpty()) {
                m_upgradeGameChoices = candidates;
                pushGameChoices();
            } else {
                setStatus(Field::Game, MainWindowUI::loaderVersionFetchingText());
                m_versions->fetchAvailableVersions();
            }
            return;
        }
        setStatus(Field::Game, MainWindowUI::loaderVersionFetchingText());
        const QString token = m_upgradeFlavor;
        m_gameRequest = requestMetadata(token == "paper" ? ServerInstall::paperProjectUrl() : ServerInstall::purpurVersionsUrl(),
            [this, token](const QByteArray &body) {
                m_gameRequest = nullptr;
                const auto project = QJsonDocument::fromJson(body).object();
                const auto choices = token == "paper" ? ServerInstall::paperVersionsFromJson(project)
                                                      : ServerInstall::purpurVersionsFromJson(project);
                if (choices.isEmpty()) {
                    setStatus(Field::Game, MainWindowUI::loaderVersionFailedText());
                } else {
                    m_upgradeGameChoices = choices;
                    pushGameChoices();
                }
            });
    }

    void requestBuildChoices(const QString &version) {
        const QString token = m_upgradeFlavor;
        setStatus(Field::Build, MainWindowUI::loaderVersionFetchingText());
        m_buildRequest = requestMetadata(token == "paper" ? ServerInstall::paperBuildsUrl(version)
                                                            : ServerInstall::purpurBuildsUrl(version),
            [this, token, version](const QByteArray &body) {
                m_buildRequest = nullptr;
                if (game() != version) return;
                const QJsonDocument doc = QJsonDocument::fromJson(body);
                QStringList builds;
                if (token == "paper") {
                    for (const auto &build : ServerInstall::paperBuildsFromJson(doc.array())) {
                        if (build.number > 0) builds.append(QString::number(build.number));
                    }
                } else {
                    builds = ServerInstall::purpurBuildChoices(doc.object());
                }
                m_upgradePage->setUpgradeChoices(Field::Build, builds, true);
                setStatus(Field::Build, builds.isEmpty() ? MainWindowUI::loaderVersionUnavailableText() : QString());
            });
    }

    void pushFabricApi() {
        QStringList labels;
        for (const ResourceCatalog::VersionEntry &entry : m_apiVersions) {
            const QString shown = FabricApi::displayVersion(entry.versionNumber);
            labels.append(entry.versionType == QStringLiteral("release")
                              ? shown
                              : QStringLiteral("%1 %2").arg(shown, MainWindowUI::loaderVersionBetaSubText()));
        }
        const QString status = m_apiState == FabricApiState::Fetching ? MainWindowUI::loaderVersionFetchingText()
                               : m_apiState == FabricApiState::Failed ? MainWindowUI::loaderVersionFailedText()
                               : m_apiState == FabricApiState::Empty  ? MainWindowUI::loaderVersionUnavailableText()
                                                                      : QString();
        m_page->setFabricApiChoices(labels, FabricApi::defaultVersionIndex(m_apiVersions), status);
    }
    /// 换了游戏版本（或按了「刷新」）才重问；同一个版本来回换档不重问，选过的那一项也留着。
    void requestFabricApi(const QString &game) {
        // 同一版本再切到 Fabric（页面复用、每次开页先停在原版）：用已取回的那份重摆、回到默认，
        // 不留上一个服务端选的「不安装」。
        if (game == m_apiGame) { pushFabricApi(); return; }
        m_apiGame = game;
        m_apiVersions.clear();
        m_apiState = game.isEmpty() || m_store == nullptr ? FabricApiState::Empty : FabricApiState::Fetching;
        pushFabricApi();
        if (m_apiState != FabricApiState::Fetching) return;
        m_apiEpoch += 1;
        m_apiRequestEpoch.insert(game, m_apiEpoch);
        // 和安装页同一条路：官方失败自动改走 MCIM（见 ResourceStore::startResourceGet）。
        m_store->fetchVersions(FabricApi::serverRequestKey(game), FabricApi::modrinthProjectId(),
                               ResourceCatalog::Source::Modrinth, game, QStringLiteral("fabric"));
    }

    static VersionManager::LoaderKind loaderKind(const QString &token) {
        if (token == "forge") return VersionManager::LoaderKind::Forge;
        if (token == "neoforge") return VersionManager::LoaderKind::NeoForge;
        if (token == "quilt") return VersionManager::LoaderKind::Quilt;
        return VersionManager::LoaderKind::Fabric;
    }
    static bool needsLoader(const QString &token) {
        return token == "fabric" || token == "forge" || token == "neoforge" || token == "quilt";
    }
    static bool needsInstaller(const QString &token) { return token == "fabric" || token == "quilt"; }
    static QStringList ordered(const LoaderMeta::LoaderVersionList &list) {
        QStringList result;
        for (bool stable : {true, false}) for (const auto &item : list)
            if (item.stable == stable && !result.contains(item.version)) result.append(item.version);
        return result;
    }
    void schedule() {
        if (m_scheduled) return;
        m_scheduled = true;
        QTimer::singleShot(0, this, [this] { m_scheduled = false; refresh(); });
    }
    void refresh() {
        const QString token = flavor();
        if (m_upgradePage) {
            if (token.isEmpty() || m_upgradePage->section() != ServerSettingsPage::Section::Upgrade) return;
            requestGameChoices();
        }
        const QString version = game();
        const QString key = token + "/" + version;
        if (key == m_key) return;
        m_key = key;
        delete m_request.data();
        delete m_buildRequest.data();

        static const QRegularExpression safeVersion(QStringLiteral("\\A[A-Za-z0-9][A-Za-z0-9._+-]{0,127}\\z"));
        const bool lookupGame = !m_upgradePage || safeVersion.match(version).hasMatch();
        if (m_upgradePage) {
            setStatus(Field::Loader, {});
            setStatus(Field::Build, {});
            if (hasBuilds() && lookupGame) requestBuildChoices(version);
        }
        if (m_page && token == "fabric") requestFabricApi(version);
        if (needsLoader(token) && lookupGame && (m_upgradePage || token != "quilt")) {
            setLoading(false);
            m_versions->requestLoaderVersions(version, loaderKind(token));
        }
        if (!needsInstaller(token)) return;
        if (m_cache.contains(token)) { setChoices(true, m_cache.value(token)); return; }
        setLoading(true);
        m_request = requestMetadata(token == "fabric" ? ServerInstall::fabricInstallerListUrl()
                                                        : ServerInstall::quiltInstallerMetadataUrl(),
            [this, token](const QByteArray &body) {
                m_request = nullptr;
                const QStringList list = ordered(token == "fabric"
                    ? ServerInstall::listFabricInstallerVersions(QJsonDocument::fromJson(body).array())
                    : ServerInstall::listQuiltInstallerVersions(body));
                if (!list.isEmpty()) m_cache.insert(token, list);
                setChoices(true, list, tr("获取失败或无可用版本，请刷新重试"));
            });
    }
    NewServerPage *m_page = nullptr;
    ServerSettingsPage *m_upgradePage = nullptr;
    VersionManager *m_versions;
    ResourceStore *m_store = nullptr;
    QString m_upgradeFlavor;
    QString m_previousGame;
    QPointer<RequestBudget::ControlGet> m_gameRequest;
    QPointer<RequestBudget::ControlGet> m_buildRequest;
    QMap<Field, QString> m_status;
    QTimer m_editDebounce;
    bool m_gameCatalogRequested = false;
    QStringList m_upgradeGameChoices;
    FabricApiState m_apiState = FabricApiState::Empty;
    QList<ResourceCatalog::VersionEntry> m_apiVersions;
    /// 那一行现在这份列表是哪个游戏版本的（空 = 还没问过）。
    QString m_apiGame;
    /// Fabric API 列表请求的代数：每发一次新请求 +1，按游戏版本记；`versionsFinished`
    /// 只认和当前代数一样的答复（同一键的旧请求被换掉之后那一发不算数）。
    int m_apiEpoch = 0;
    QHash<QString, int> m_apiRequestEpoch;
    QNetworkAccessManager *m_network;
    QPointer<RequestBudget::ControlGet> m_request;
    QHash<QString, QStringList> m_cache;
    QString m_key;
    bool m_scheduled = false;
};
