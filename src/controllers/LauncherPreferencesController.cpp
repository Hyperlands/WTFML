#include "controllers/LauncherPreferencesController.hpp"

#include "MainWindowUI.hpp"
#include "TitleBar.hpp"
#include "download/ResourceStore.hpp"
#include "manage/VersionManager.hpp"
#include "launcher/LaunchWrapper.hpp"
#include "net/ControlGet.hpp"
#include "net/HttpClient.hpp"
#include "net/LauncherProxyFactory.hpp"
#include "settings/GlobalJavaSettings.hpp"
#include "util/DownloadDiagnostics.hpp"
#include "util/UserAgreement.hpp"
#include "InlineMessage.hpp"

#include <QCheckBox>
#include <QComboBox>
#include <QLabel>
#include <QLineEdit>
#include <QJsonArray>
#include <QJsonDocument>
#include <QNetworkReply>
#include <QNetworkProxyFactory>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QVersionNumber>

#include <algorithm>
#include <utility>

namespace {
QVersionNumber releaseVersion(QString tag) {
    if (tag.startsWith(QLatin1Char('v'), Qt::CaseInsensitive)) tag.remove(0, 1);
    qsizetype end = 0;
    const auto version = QVersionNumber::fromString(tag, &end);
    if (end != tag.size() || version.segmentCount() < 2 || version.segmentCount() > 4) return {};
    return version.normalized();
}

QUrl latestReleaseApi() {
    QUrl url(MainWindowUI::aboutSourceUrl());
    url.setHost(QStringLiteral("api.github.com"));
    url.setPath(QStringLiteral("/repos") + url.path() + QStringLiteral("/releases/latest"));
    return url;
}
}  // namespace

LauncherPreferencesController::LauncherPreferencesController(
    MainWindowUI *ui, LauncherSettings *settings, GlobalJavaSettings *javaSettings,
    VersionManager *versions, ResourceStore *resources, Host host, QObject *parent)
    : QObject(parent), m_ui(ui), m_settings(settings), m_javaSettings(javaSettings),
      m_versions(versions), m_resources(resources), m_host(std::move(host)) {
    connect(m_ui->aboutCheckUpdateButton(), &QPushButton::clicked, this, [this] {
        switch (m_ui->launcherUpdateAction()) {
        case MainWindowUI::UpdateAction::Check: emit updateCheckRequested(); break;
        case MainWindowUI::UpdateAction::Download: emit updateDownloadRequested(); break;
        case MainWindowUI::UpdateAction::Restart: emit updateRestartRequested(); break;
        case MainWindowUI::UpdateAction::OpenRelease:
        case MainWindowUI::UpdateAction::None: break;
        }
    });
    QComboBox *mode = m_ui->launcherUpdateModeCombo();
    if (m_settings) mode->setCurrentIndex(mode->findData(int(m_settings->launcherUpdateMode())));
    connect(mode, &QComboBox::currentIndexChanged, this, [this, mode] {
        const auto value = LauncherUpdateMode(mode->currentData().toInt());
        if (m_settings) m_settings->setLauncherUpdateMode(value);
        emit launcherUpdateModeChanged(value);
    });
    if (m_settings) m_ui->setUpdateSeenVersion(m_settings->updateNotifiedVersion());
    connect(m_ui->titleBar(), &TitleBar::updateHintClicked, this, [this](const QString &version) {
        if (m_settings) m_settings->setUpdateNotifiedVersion(version);
        m_ui->setUpdateSeenVersion(version);
        m_ui->getTabWidget()->setCurrentIndex(MainWindowUI::settingsTabIndex());
        m_ui->showSettingsCategory(QStringLiteral("about"));
    });
    // 「关于」页的用户协议：正文是运行时资源，这一层读完交给界面（ui/ 不 include src/）。
    m_ui->setAboutUserAgreement(UserAgreement::text());
}

void LauncherPreferencesController::log(const QString &message) const {
    if (m_host.log) m_host.log(message);
}

void LauncherPreferencesController::checkLauncherUpdate() {
    const auto fail = [this](UpdateProblem problem) {
        UpdateStatus status;
        status.state = UpdateState::Failed;
        status.problem = problem;
        m_ui->setLauncherUpdateStatus(status);
    };
    const QString currentText = QCoreApplication::applicationVersion().trimmed();
    const auto current = releaseVersion(currentText);
    if (current.isNull()) {
        fail(UpdateProblem::Network);
        return;
    }
    if (!m_updateNetwork) m_updateNetwork = new QNetworkAccessManager(this);
    UpdateStatus checking;
    checking.state = UpdateState::Checking;
    m_ui->setLauncherUpdateStatus(checking);

    QNetworkRequest request(m_host.releaseApiUrl.isEmpty() ? latestReleaseApi() : m_host.releaseApiUrl);
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::SameOriginRedirectPolicy);
    request.setRawHeader("Accept", "application/vnd.github+json");
    request.setRawHeader("User-Agent", QByteArrayLiteral("WTFML/") + currentText.toLatin1());
    RequestBudget::ControlGet::start(this, m_updateNetwork, request, HttpClient::kDefaultTimeoutMs,
        [this, current, fail](QNetworkReply *reply, const QString &) {
            const int http = reply ? reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() : 0;
            if (http == 404) {
                fail(UpdateProblem::NotPublished);
                return;
            }
            if (!reply || reply->error() != QNetworkReply::NoError || http != 200) {
                fail(UpdateProblem::Network);
                return;
            }
            const auto release = QJsonDocument::fromJson(reply->readAll()).object();
            const QString tag = release.value(QStringLiteral("tag_name")).toString();
            const auto latest = releaseVersion(tag);
            if (latest.isNull() || release.value(QStringLiteral("draft")).toBool() ||
                release.value(QStringLiteral("prerelease")).toBool()) {
                fail(UpdateProblem::NotPublished);
                return;
            }
#ifdef Q_OS_LINUX
            // 正式版有时只先上传 Windows 文件，等 Linux 包就绪后再提示。
            const auto assets = release.value(QStringLiteral("assets")).toArray();
            const bool hasAppImage = std::any_of(assets.cbegin(), assets.cend(), [](const QJsonValue &asset) {
                const auto name = asset.toObject().value(QStringLiteral("name")).toString();
                return name.startsWith(QLatin1String("WTFMinecraftLauncher-"), Qt::CaseInsensitive) &&
                       name.endsWith(QLatin1String(".AppImage"), Qt::CaseInsensitive);
            });
            if (!hasAppImage) {
                fail(UpdateProblem::NotPublished);
                return;
            }
#endif
            const int order = QVersionNumber::compare(current, latest);
            UpdateStatus status;
            status.state = order < 0 ? UpdateState::ManualOnly : order > 0 ? UpdateState::Newer : UpdateState::UpToDate;
            status.tag = tag;
            status.version = tag.startsWith(QLatin1Char('v'), Qt::CaseInsensitive) ? tag.mid(1) : tag;
            m_ui->setLauncherUpdateStatus(status);
        });
}

void LauncherPreferencesController::launcherBehaviourChanged() {
    m_settings->setLauncherBehaviour(
        LauncherBehaviour(m_ui->getLauncherBehaviourCombo()->currentData().toInt()));
}

void LauncherPreferencesController::downloadSourceChanged() {
    m_settings->setDownloadSource(
        DownloadSource(m_ui->getDownloadSourceCombo()->currentData().toInt()));
    syncDownloadSource();
}

void LauncherPreferencesController::downloadConcurrencyChanged() {
    m_settings->setDownloadConcurrency(
        m_ui->getDownloadConcurrencyCombo()->currentData().toInt());
    syncDownloadConcurrency();
    log(tr("下载：同时最多下载 %1 个文件（对正在下载的队列同样生效，已在下载的文件不会被中止）。")
            .arg(m_settings->downloadConcurrency()));
}

void LauncherPreferencesController::downloadSpeedLimitChanged() {
    // itemData 存的是 int（见 MainWindow::applySettingsToUi 那段），读回来再转 qint64。
    m_settings->setDownloadSpeedLimit(
        qint64(m_ui->getDownloadSpeedLimitCombo()->currentData().toInt()));
    syncDownloadSpeedLimit();
    const qint64 limit = m_settings->downloadSpeedLimit();
    log(limit > 0
            ? tr("下载：速度上限 %1 KB/s（对正在下载的队列同样生效）。")
                  .arg(limit / 1024)
            : tr("下载：不再限制速度。"));
}

void LauncherPreferencesController::downloadProxyModeChanged() {
    const DownloadProxy::Mode mode = static_cast<DownloadProxy::Mode>(
        m_ui->getDownloadProxyCombo()->currentData().toInt());
    m_settings->setProxyMode(mode);
    // 手动地址那一格只在「手动」档露出来（收起来时连位置都不占）。
    m_ui->getDownloadProxyManualEdit()->setVisible(
        m_settings->proxyMode() == DownloadProxy::Mode::Manual);
    syncDownloadProxy();
    switch (m_settings->proxyMode()) {
    case DownloadProxy::Mode::Direct:
        log(tr("网络：不使用代理（直连）。"));
        break;
    case DownloadProxy::Mode::Manual:
        log(tr("网络：使用手动指定的代理（%1）。")
                .arg(m_settings->proxyManualText().isEmpty()
                         ? tr("未填写代理地址，当前使用系统代理。")
                         : m_settings->proxyManualText()));
        break;
    case DownloadProxy::Mode::System:
        log(tr("网络：跟随系统代理设置。"));
        break;
    }
}

void LauncherPreferencesController::downloadProxyManualChanged() {
    m_settings->setProxyManualText(m_ui->getDownloadProxyManualEdit()->text());
    const QString text = m_settings->proxyManualText();
    DownloadProxy::Endpoint endpoint;
    QString error;
    // 只在「手动」档校验（另外两档这一格收着，改了也不生效）；空着不弹 —— 用户可能
    // 正要把地址打进去。认不出来时**明确弹一句**（错误要弹窗），并退回系统代理，
    // 而不是把整条网络掐掉。
    if (m_settings->proxyMode() == DownloadProxy::Mode::Manual && !text.isEmpty() &&
        !DownloadProxy::parseManual(text, &endpoint, &error)) {
        InlineMessage::warning(m_ui->overlay(), tr("代理地址无效"), error);
        syncDownloadProxy();
        return;
    }
    syncDownloadProxy();
    if (m_settings->proxyMode() != DownloadProxy::Mode::Manual) {
        return;
    }
    if (text.isEmpty()) {
        log(tr("手动代理地址未填写，暂时使用系统代理。"));
        return;
    }
    if (DownloadProxy::parseManual(text, &endpoint)) {
        log(tr("网络：手动代理改为 %1:%2（%3）。")
                .arg(endpoint.host)
                .arg(endpoint.port)
                .arg(endpoint.socks5 ? QStringLiteral("SOCKS5") : QStringLiteral("HTTP")));
    }
}

void LauncherPreferencesController::downloadAutoIntoInstanceChanged() {
    const bool on = m_ui->getDownloadAutoIntoInstanceCheck()->isChecked();
    m_settings->setDownloadAutoIntoInstance(on);
    log(on ? tr("从实例设置下载的模组将直接保存到该实例。")
           : tr("下载：无论从何处进入，每次都询问保存位置。"));
}

void LauncherPreferencesController::warnMissingDependenciesChanged() {
    const bool on = m_ui->getWarnMissingDependenciesCheck()->isChecked();
    m_settings->setWarnMissingDependencies(on);
    log(on ? tr("下载：下载模组 / 光影包前，先检查目标实例是否缺少前置。")
           : tr("仅下载所选版本，跳过前置检查。"));
}

void LauncherPreferencesController::gameLogWindowModeChanged() {
    QComboBox *combo = m_ui->getGameLogWindowModeCombo();
    if (combo == nullptr) return;
    const auto mode = static_cast<GameLogWindowMode>(combo->currentData().toInt());
    m_settings->setGameLogWindowMode(mode);
    switch (mode) {
    case GameLogWindowMode::Hidden:
        log(tr("游戏日志：不显示日志窗口。"));
        break;
    case GameLogWindowMode::AutoCloseOnExit:
        log(tr("游戏日志：显示，游戏正常退出后自动关闭。"));
        break;
    case GameLogWindowMode::KeepOpen:
        log(tr("游戏日志：显示，保持打开。"));
        break;
    }
}

void LauncherPreferencesController::serverConsoleStyleChanged() {
    QComboBox *combo = m_ui->getServerConsoleStyleCombo();
    if (combo == nullptr) return;
    m_settings->setServerConsoleStyle(
        static_cast<ServerConsoleStyle>(combo->currentData().toInt()));
}

void LauncherPreferencesController::serverConsoleBehaviorChanged() {
    QComboBox *combo = m_ui->getServerConsoleBehaviorCombo();
    if (combo == nullptr) return;
    m_settings->setServerConsoleBehavior(
        static_cast<ServerConsoleBehavior>(combo->currentData().toInt()));
}

void LauncherPreferencesController::warnDuplicateLaunchChanged() {
    m_settings->setWarnDuplicateLaunch(m_ui->getWarnDuplicateLaunchCheck()->isChecked());
}

void LauncherPreferencesController::warnWorldLossChanged() {
    m_settings->setWarnWorldLoss(m_ui->getWarnWorldLossCheck()->isChecked());
}

void LauncherPreferencesController::processPriorityChanged() {
    m_settings->setProcessPriority(
        ProcessPriority(m_ui->getProcessPriorityCombo()->currentData().toInt()));
}

void LauncherPreferencesController::gameWindowSizeChanged() {
    m_settings->setGameWindowSize(m_ui->getGameWindowWidthSpin()->value(),
                                  m_ui->getGameWindowHeightSpin()->value());
}

void LauncherPreferencesController::gameWindowModeChanged() {
    QComboBox *combo = m_ui->getGameWindowModeCombo();
    if (combo == nullptr || combo->currentIndex() < 0) return;
    const int value = combo->currentData().toInt();
    if (value < int(GameWindowMode::Windowed) || value > int(GameWindowMode::Fullscreen)) return;
    m_settings->setGameWindowMode(static_cast<GameWindowMode>(value));
    updateGameWindowSizeEnabled();
}

void LauncherPreferencesController::updateGameWindowSizeEnabled() {
    const bool enabled = m_settings->gameWindowMode() != GameWindowMode::Maximized;
    m_ui->getGameWindowWidthSpin()->setEnabled(enabled);
    m_ui->getGameWindowHeightSpin()->setEnabled(enabled);
    m_ui->getGameWindowSizeTimesLabel()->setEnabled(enabled);
    // 「恢复默认」跟着这一行的可用性走：整行灰着（最大化）时它也灰，值已是默认时也灰。
    m_ui->syncGameWindowSizeResetButton();
}

void LauncherPreferencesController::syncDownloadSource() {
    m_versions->setUseMirror(m_settings->downloadSource() == DownloadSource::Mirror);
}

void LauncherPreferencesController::syncDownloadConcurrency() {
    m_versions->setDownloadConcurrency(m_settings->downloadConcurrency());
}

void LauncherPreferencesController::syncDownloadSpeedLimit() {
    m_versions->setDownloadSpeedLimit(m_settings->downloadSpeedLimit());
}

void LauncherPreferencesController::syncDownloadProxy() {
    // 这一项和上面几条不一样：它是**进程级**的，管的不只是下载器 —— 版本清单、皮肤、资源搜索、
    // 工具箱的网页请求全都走它。所以「改完立刻生效」在这一项上的意思是"下一次请求就走新的"，
    // 已经在飞的请求不会被掐断。哪些请求跟随代理见 `LauncherProxyFactory`。
    QNetworkProxyFactory::setApplicationProxyFactory(
        new LauncherProxyFactory(m_settings->proxyMode(), m_settings->proxyManualText()));
    DownloadDiag::logEffectiveProxy();
}

void LauncherPreferencesController::syncCatalogCredentials() {
    m_versions->setCurseForgeApiKey(m_settings->curseForgeApiKey());
    m_versions->setCurseForgeApiBaseOverride(m_settings->curseForgeApiBaseOverride());
    m_resources->setCurseForgeApiKey(m_settings->curseForgeApiKey());
    m_resources->setCurseForgeApiBaseOverride(m_settings->curseForgeApiBaseOverride());
    m_versions->setModrinthApiBaseOverride(m_settings->modrinthApiBaseOverride());
    m_resources->setModrinthApiBaseOverride(m_settings->modrinthApiBaseOverride());
}

void LauncherPreferencesController::curseForgeApiKeyEdited() {
    auto *edit = m_ui->getCurseForgeApiKeyEdit();
    if (!m_settings->setCurseForgeApiKey(edit->text())) {
        const QSignalBlocker blocker(edit);
        edit->setText(m_settings->curseForgeApiKey());
        InlineMessage::warning(m_ui->overlay(), tr("无法保存密钥"),
                               tr("无法安全保存 CurseForge 密钥，已保留原设置。"));
        return;
    }
    syncCatalogCredentials();
}

void LauncherPreferencesController::garbageCollectorChanged() {
    const QComboBox *combo = m_ui->getGarbageCollectorCombo();
    if (combo == nullptr) return;
    const QString mode = combo->currentData().toString();
    m_javaSettings->setGarbageCollector(mode);
    m_javaSettings->save();
    log(tr("已保存垃圾回收器：%1").arg(combo->currentText()));
}

void LauncherPreferencesController::applyExtraJvmArgs() {
    const QString args = m_ui->getExtraJvmArgsEdit()->toPlainText().trimmed();
    m_javaSettings->setExtraJvmArgs(args);
    m_javaSettings->save();
    log(tr("已保存全局 JVM 参数：%1").arg(args.isEmpty() ? tr("（空）") : args));
}

void LauncherPreferencesController::applyLaunchWrapper(const QString &command) {
    const QString text = command.trimmed();
    QString error;
    const LaunchWrapper::Command parsed = LaunchWrapper::parse(text, &error);
    if (error.isEmpty() && !parsed.isEmpty()) {
        // 拆得开就再问一句"能不能用"（程序空、带空格、参数带引号）。盘上那条**不查**：
        // 编辑这一格的人可能只是把路径先写下来，真要启动那一次才判（见 LaunchController）。
        LaunchWrapper::resolve(parsed, QStringLiteral("java"), {}, &error);
    }
    m_settings->setLaunchWrapper(text);
    if (!error.isEmpty()) {
        log(tr("启动包装器已保存，但这一行不能用：%1").arg(error));
        return;
    }
    log(text.isEmpty() ? tr("已清除启动包装器。") : tr("已保存启动包装器：%1").arg(text));
}
