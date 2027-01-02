#include "update/LauncherUpdater.hpp"

#include "download/ResumableDownload.hpp"
#include "net/ControlGet.hpp"
#include "update/UpdatePatch.hpp"
#include "update/UpdateRegionProbe.hpp"
#include "util/AppPaths.hpp"
#include "util/RegionPolicy.hpp"
#include "util/ZipUtil.hpp"

#include <QCoreApplication>
#include <QDebug>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QLibraryInfo>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QSaveFile>
#include <QStorageInfo>
#include <QTemporaryFile>
#include <QtConcurrent/QtConcurrentRun>

#include <algorithm>

// 只供本机端到端测试，见 CMakeLists.txt。空 = 用正式的线路和公钥。
#ifndef WTFML_UPDATE_BASE_URL
#define WTFML_UPDATE_BASE_URL ""
#endif
#ifndef WTFML_UPDATE_PUBLIC_KEY
#define WTFML_UPDATE_PUBLIC_KEY ""
#endif

namespace {

constexpr int kManifestTimeoutMs = 30 * 1000;
constexpr int kManifestMaxBytes = 256 * 1024;
constexpr qint64 kSpareDiskBytes = 32LL * 1024 * 1024;

bool canWriteInto(const QString &directory) {
    QTemporaryFile probe(directory + QStringLiteral("/wtfml-update-XXXXXX.tmp"));
    return probe.open();
}

bool diskFull(const QString &directory, qint64 needed) {
    const QStorageInfo storage(directory);
    return storage.isValid() && storage.bytesAvailable() >= 0 && storage.bytesAvailable() < needed;
}

}  // namespace

LauncherUpdaterConfig LauncherUpdaterConfig::production() {
    LauncherUpdaterConfig config;
    config.supported = LauncherUpdater::supported();
    config.currentVersion = QCoreApplication::applicationVersion();
    config.paths = Update::Paths::current();
    const QString base = QStringLiteral(WTFML_UPDATE_BASE_URL);
    if (base.isEmpty()) {
        config.sources = Update::updateSources();
        config.sources.removeIf([](const Update::Source &source) {
            return !source.manifestBase.startsWith(QLatin1String("https://")) ||
                   !source.filesBase.startsWith(QLatin1String("https://"));
        });
        // 本机端到端构建只有那一条本机线路，不去问外面的地区探测地址。
        config.regionProbeEndpoints = Update::regionProbeEndpoints();
        config.regionProbeFallbackChina = !RegionPolicy::restricted();
    } else {
        config.sources = {Update::Source::mirror(base)};
    }
    const QByteArray key = QByteArrayLiteral(WTFML_UPDATE_PUBLIC_KEY);
    config.publicKey = QByteArray::fromHex(key.isEmpty() ? QByteArray(Update::kPublicKeyHex) : key);
    return config;
}

bool LauncherUpdater::supported() {
#ifdef Q_OS_WIN
    // 首次使用测试与启动验收借用本机的程序，不该把它换掉；端到端测试的专用构建除外。
    const bool isolated = !AppPaths::launcherDataRootOverride().isEmpty();
    return !QLibraryInfo::isSharedBuild() && (!isolated || sizeof(WTFML_UPDATE_BASE_URL) > 1);
#else
    return false;
#endif
}

LauncherUpdater::LauncherUpdater(QObject *parent, LauncherUpdaterConfig config)
    : QObject(parent), m_config(std::move(config)) {
    if (!m_config.selfCheck) {
        m_config.selfCheck = [](const QString &exe, const QString &version, const std::function<bool()> &cancelled) {
            return Update::runSelfCheck(exe, version, cancelled);
        };
    }
    Update::exitPlan() = {};
    m_timer.setSingleShot(true);
    connect(&m_timer, &QTimer::timeout, this, [this] {
        m_timer.start(m_config.intervalMs);
        startCheck(false);
    });
    connect(&m_hash, &QFutureWatcherBase::finished, this, [this] { buildAttempts(m_hash.result()); });
    connect(&m_prepare, &QFutureWatcherBase::finished, this, [this] { prepared(m_prepare.result()); });
    // 等事件循环起来（主窗口已显示、信号已接好）再说上一次更新的结果。
    if (m_config.supported) QTimer::singleShot(0, this, &LauncherUpdater::announceLastUpdate);
}

LauncherUpdater::~LauncherUpdater() {
    // 后台那一趟按值拿走了全部输入，只等它看见收手旗子，不留线程写到一半。
    m_abort->store(true);
    m_hash.disconnect(this);
    m_prepare.disconnect(this);
    m_hash.waitForFinished();
    m_prepare.waitForFinished();
    if (m_downloading) QFile::remove(m_config.paths.staged());  // 还没登记的半成品
}

void LauncherUpdater::setStatus(UpdateState state, UpdateProblem problem) {
    m_status.state = state;
    m_status.problem = problem;
    if (state != UpdateState::Downloading) m_status.received = m_status.total = 0;
    // 「已就绪」就是「退出时会替换」，两处说的必须是同一件事。
    Update::exitPlan().install = state == UpdateState::Ready;
    emit statusChanged();
}

void LauncherUpdater::announceLastUpdate() {
    Update::State state = Update::loadState(m_config.paths);
    if (!state.rolledBack.isEmpty()) {
        const QString version = std::exchange(state.rolledBack, {});
        Update::saveState(m_config.paths, state);
        emit updateRolledBack(version);
    } else if (!state.pendingVersion.isEmpty() && state.pendingVersion == m_config.currentVersion) {
        emit updateApplied(state.pendingVersion);
    }
}

bool LauncherUpdater::stagedMatches(const QString &version) const {
    const Update::State state = Update::loadState(m_config.paths);
    return !version.isEmpty() && state.stagedVersion == version && !state.badVersions.contains(version) &&
           (!m_manifest || state.stagedSha256 == m_manifest->exeSha256) && QFileInfo::exists(m_config.paths.staged());
}

void LauncherUpdater::dropStaged() {
    Update::State state = Update::loadState(m_config.paths);
    if (state.stagedVersion.isEmpty()) return;
    state.stagedVersion.clear();
    state.stagedSha256.clear();
    Update::saveState(m_config.paths, state);
    QFile::remove(m_config.paths.staged());
}

void LauncherUpdater::setMode(LauncherUpdateMode mode) {
    m_mode = mode;
    if (!m_config.supported) return;
    if (mode == LauncherUpdateMode::Off) {
        m_timer.stop();
        // 自动下好的那一份不再替换；文件留着，玩家点「下载更新」时直接用。
        if (m_status.state == UpdateState::Ready && m_automatic) setStatus(UpdateState::Available);
        return;
    }
    // 上次已经下好、但没有正常退出过（关机、被结束）：不必重下。
    const Update::State state = Update::loadState(m_config.paths);
    const QString staged = state.stagedVersion;
    if (m_status.state == UpdateState::Idle && stagedMatches(staged) &&
        Update::compareVersions(staged, m_config.currentVersion).value_or(0) > 0) {
        m_status.version = staged;
        m_status.tag = state.stagedTag;
        m_automatic = true;
        setStatus(UpdateState::Ready);
    }
    m_timer.start(m_config.firstCheckMs);
}

void LauncherUpdater::setRestartAfterExit(bool on) { Update::exitPlan().restart = on; }

void LauncherUpdater::check() { startCheck(true); }

void LauncherUpdater::startCheck(bool manual) {
    if (!m_config.supported || m_downloading) return;
    if (m_checking && (m_manual || !manual)) return;
    if (!m_checking) m_beforeCheck = m_status;
    m_manual = manual;
    if (manual) setStatus(UpdateState::Checking);
    if (m_checking) return;  // 后台那一次正查着，把它转成手动的就行
    m_checking = true;
    m_problem = UpdateProblem::Network;
    orderSourcesThenCheck();
}

void LauncherUpdater::orderSourcesThenCheck() {
    if (m_config.regionProbeEndpoints.isEmpty()) {
        fetchManifest(0);
        return;
    }
    if (!m_network) m_network = new QNetworkAccessManager(this);
    if (!m_probe) {
        Update::RegionProbeConfig probe;
        probe.endpoints = m_config.regionProbeEndpoints;
        probe.timeoutMs = m_config.regionProbeTimeoutMs;
        probe.userAgent = QStringLiteral("WTFML/") + m_config.currentVersion;
        probe.fallbackChina = m_config.regionProbeFallbackChina;
        m_probe = new Update::RegionProbe(this, m_network, probe);
    }
    // 探测结果只决定顺序：清单验签、包核对校验值，哪条线路都不会装上不对的东西。
    m_probe->start([this](bool china) {
        m_config.sources = Update::orderSources(m_config.sources, china);
        fetchManifest(0);
    });
}

void LauncherUpdater::get(const QUrl &url, std::function<void(QNetworkReply *)> done) {
    if (!m_network) m_network = new QNetworkAccessManager(this);
    QNetworkRequest request(url);
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);
    request.setAttribute(QNetworkRequest::CacheLoadControlAttribute, QNetworkRequest::AlwaysNetwork);
    request.setRawHeader("User-Agent", QByteArrayLiteral("WTFML/") + m_config.currentVersion.toLatin1());
    RequestBudget::ControlGet::start(
        this, m_network, request, kManifestTimeoutMs,
        [done = std::move(done)](QNetworkReply *reply, const QString &) { done(reply); }, kManifestMaxBytes);
}

void LauncherUpdater::fetchManifest(int source) {
    if (source >= m_config.sources.size()) {
        m_checking = false;
        m_downloadAfterCheck = false;
        if (!m_manual) return;
        if (m_beforeCheck.state == UpdateState::Ready) {
            m_status = m_beforeCheck;
            setStatus(UpdateState::Ready);
        } else {
            // 版本号非空的「失败」表示确有新版：上次查到的若不比当前新，就不能留着。
            if (Update::compareVersions(m_config.currentVersion, m_status.version).value_or(0) >= 0) {
                m_status.version.clear();
                m_status.tag.clear();
            }
            setStatus(UpdateState::Failed, m_problem);
        }
        return;
    }
    // 一次请求的结果：正文，或者为什么没有。
    const auto body = [](QNetworkReply *reply, QByteArray *out) {
        const int http = reply ? reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() : 0;
        if (http == 404) return UpdateProblem::NotPublished;
        if (!reply || reply->error() != QNetworkReply::NoError || http != 200) return UpdateProblem::Network;
        *out = reply->readAll();
        return UpdateProblem::None;
    };
    const Update::Source line = m_config.sources.at(source);
    get(line.manifestUrl(), [this, source, line, body](QNetworkReply *reply) {
        QByteArray json;
        if (const auto problem = body(reply, &json); problem != UpdateProblem::None) {
            sourceFailed(source, problem);
            return;
        }
        get(line.signatureUrl(), [this, source, body, json](QNetworkReply *signatureReply) {
            QByteArray signature;
            if (const auto problem = body(signatureReply, &signature); problem != UpdateProblem::None) {
                sourceFailed(source, problem);
                return;
            }
            // 先验签再解析：没签过名的内容一个字段都不看。
            const auto manifest = Update::verifySignature(json, signature, m_config.publicKey)
                                      ? Update::parseManifest(json)
                                      : std::nullopt;
            if (manifest && Update::compareVersions(m_config.currentVersion, manifest->version)) {
                manifestReady(source, *manifest);
            } else {
                sourceFailed(source, UpdateProblem::Invalid);
            }
        });
    });
}

void LauncherUpdater::sourceFailed(int source, UpdateProblem problem) {
    qInfo().noquote() << "[update] 线路不可用" << m_config.sources.at(source).manifestBase  // i18n-ignore
                      << "原因" << int(problem);                                            // i18n-ignore
    m_problem = problem;
    fetchManifest(source + 1);
}

void LauncherUpdater::manifestReady(int source, const Update::Manifest &manifest) {
    m_checking = false;
    const bool wantDownload = std::exchange(m_downloadAfterCheck, false);
    m_manifest = manifest;
    m_source = source;
    m_status.version = manifest.version;
    m_status.tag = manifest.tag;
    const int order = Update::compareVersions(m_config.currentVersion, manifest.version).value_or(0);
    qInfo().noquote() << "[update] 最新正式版" << manifest.version;  // i18n-ignore
    if (order >= 0) {
        dropStaged();  // 下好的那一版已经撤回
        setStatus(order > 0 ? UpdateState::Newer : UpdateState::UpToDate);
        return;
    }
    if (Update::loadState(m_config.paths).badVersions.contains(manifest.version)) {
        setStatus(UpdateState::Failed, UpdateProblem::SelfCheck);
        return;
    }
    if (m_mode == LauncherUpdateMode::Automatic || wantDownload) {
        startDownload(!wantDownload);
    } else if (m_beforeCheck.state == UpdateState::Ready && stagedMatches(manifest.version)) {
        setStatus(UpdateState::Ready);
    } else {
        setStatus(UpdateState::Available);
    }
}

void LauncherUpdater::download() {
    if (!m_config.supported || m_downloading) return;
    if (m_checking || !m_manifest) {
        m_downloadAfterCheck = true;
        startCheck(true);
        return;
    }
    startDownload(false);
}

void LauncherUpdater::startDownload(bool automatic) {
    if (Update::compareVersions(m_config.currentVersion, m_manifest->version).value_or(0) >= 0) return;
    m_automatic = automatic;
    if (Update::loadState(m_config.paths).badVersions.contains(m_manifest->version)) {
        setStatus(UpdateState::Failed, UpdateProblem::SelfCheck);
        return;
    }
    if (stagedMatches(m_manifest->version)) {
        setStatus(UpdateState::Ready);
        return;
    }
    if (!canWriteInto(QFileInfo(m_config.paths.exe).absolutePath()) || !QDir().mkpath(m_config.paths.dir) ||
        !canWriteInto(m_config.paths.dir)) {
        setStatus(UpdateState::Failed, UpdateProblem::NotWritable);
        return;
    }
    dropStaged();
    m_downloading = true;
    m_problem = UpdateProblem::Network;
    setStatus(UpdateState::Downloading);
    m_hash.setFuture(QtConcurrent::run([exe = m_config.paths.exe, abort = m_abort] {
        return Update::fileSha256(exe, [abort] { return abort->load(); });
    }));
}

void LauncherUpdater::buildAttempts(const QString &localSha256) {
    m_attempts.clear();
    const auto route = Update::patchRoute(*m_manifest, localSha256);
    // 清单已经验过签，其余线路只要文件校验得上就能用；先从给出清单的那一条开始。
    for (int offset = 0; offset < m_config.sources.size(); ++offset) {
        const int source = int((m_source + offset) % m_config.sources.size());
        if (!route.isEmpty()) m_attempts.append({source, route});
        for (const auto &package : m_manifest->packages) {
            if (!package.patch) m_attempts.append({source, {package}});
        }
    }
    nextAttempt();
}

void LauncherUpdater::attemptFailed(UpdateProblem problem) {
    qWarning().noquote() << "[update] 没下成" << m_step.name << "原因" << int(problem);  // i18n-ignore
    m_problem = problem;
    QFile::remove(m_config.paths.staged());  // 接力停在半路时，里面是中间版本
    // 补丁本身有问题，换条线路还是同一份：只留整包。
    if (problem == UpdateProblem::Invalid && m_step.patch) {
        m_attempts.removeIf([](const Attempt &attempt) { return attempt.steps.first().patch; });
    }
    nextAttempt();
}

void LauncherUpdater::nextAttempt() {
    if (m_attempts.isEmpty()) {
        m_downloading = false;
        setStatus(UpdateState::Failed, m_problem);
        return;
    }
    m_current = m_attempts.takeFirst();
    qint64 total = 0, largestExe = 0;
    for (const auto &step : m_current.steps) {
        total += step.size;
        largestExe = std::max(largestExe, step.toSize);
    }
    // 接力时前一段的程序要留到后一段写完，最多同时有两份。
    const int exes = m_current.steps.size() > 1 ? 2 : 1;
    m_step = m_current.steps.takeFirst();
    m_relaying = false;
    m_finishedBytes = 0;
    // 分段缓存和拼好的文件各占一份，另加解出来的程序。
    if (diskFull(m_config.paths.dir, 2 * total + exes * largestExe + kSpareDiskBytes)) {
        attemptFailed(UpdateProblem::DiskFull);
        return;
    }
    m_status.received = 0;
    m_status.total = total;
    setStatus(UpdateState::Downloading);
    fetchStep();
}

void LauncherUpdater::fetchStep() {
    QFile::remove(packagePath());
    if (!m_download) {
        m_download = new ResumableDownload(this);
        connect(m_download, &ResumableDownload::progress, this, [this](qint64 done, qint64) {
            const qint64 total = m_status.total;
            const auto percent = [total](qint64 bytes) { return total > 0 ? bytes * 100 / total : 0; };
            const qint64 received = m_finishedBytes + done;
            const bool visible = percent(received) != percent(m_status.received);
            m_status.received = received;
            if (visible) emit statusChanged();
        });
        connect(m_download, &ResumableDownload::finished, this, [this](bool success, const QString &error) {
            if (success) {
                prepare();
                return;
            }
            qInfo().noquote() << "[update]" << error;
            attemptFailed(diskFull(m_config.paths.dir, kSpareDiskBytes) ? UpdateProblem::DiskFull
                                                                       : UpdateProblem::Network);
        }, Qt::QueuedConnection);
    }
    m_download->start(m_config.sources.at(m_current.source).fileUrl(m_step.tag, m_step.name), packagePath(), {},
                      m_step.size, true, m_config.paths.dir + QStringLiteral("/parts"));
}

void LauncherUpdater::prepare() {
    const QString base = m_relaying ? m_config.paths.staged() : m_config.paths.exe;
    m_prepare.setFuture(QtConcurrent::run([paths = m_config.paths, base, package = m_step,
                                           last = m_current.steps.isEmpty(), version = m_manifest->version,
                                           selfCheck = m_config.selfCheck, abort = m_abort] {
        const auto cancelled = [abort] { return abort->load(); };
        Prepared result = runPrepare(paths, base, package, cancelled);
        if (result == Prepared::Ready && last) {
            switch (selfCheck(paths.staged(), version, cancelled)) {
            case Update::SelfCheckResult::Passed: break;
            case Update::SelfCheckResult::Failed: result = Prepared::SelfCheckFailed; break;
            case Update::SelfCheckResult::Cancelled: result = Prepared::Cancelled; break;
            }
        }
        QFile::remove(paths.dir + QStringLiteral("/package.bin"));
        if (result != Prepared::Ready) QFile::remove(paths.staged());
        return result;
    }));
}

LauncherUpdater::Prepared LauncherUpdater::runPrepare(const Update::Paths &paths, const QString &base,
                                                      const Update::Package &package,
                                                      const std::function<bool()> &cancelled) {
    const QString packageFile = paths.dir + QStringLiteral("/package.bin");
    const QString staged = paths.staged();
    if (QFileInfo(packageFile).size() != package.size ||
        Update::fileSha256(packageFile, cancelled) != package.sha256) {
        return cancelled() ? Prepared::Cancelled : Prepared::BadPackage;
    }
    if (package.patch) {
        QFile oldExe(base);
        QFile patch(packageFile);
        if (!oldExe.open(QIODevice::ReadOnly) || !patch.open(QIODevice::ReadOnly)) return Prepared::BadPackage;
        const auto payload = Update::decompressLzms(patch.readAll(), 2 * Update::kMaxFileBytes);
        if (!payload || cancelled()) return cancelled() ? Prepared::Cancelled : Prepared::BadPackage;
        const auto bytes = Update::applyPatch(oldExe.readAll(), *payload, package.toSize);
        if (!bytes) return Prepared::BadPackage;
        oldExe.close();  // 接力时它就是下面要换掉的文件
        QSaveFile output(staged);
        if (!output.open(QIODevice::WriteOnly) || output.write(*bytes) != bytes->size() || !output.commit()) {
            return diskFull(paths.dir, package.toSize) ? Prepared::DiskFull : Prepared::BadPackage;
        }
    } else {
        QFile::remove(staged);
        const QString folder = paths.dir + QStringLiteral("/unpacked");
        QDir(folder).removeRecursively();
        ZipUtil::ExtractOptions options;
        options.cancelled = cancelled;
        ZipUtil::ExtractFailure failure = ZipUtil::ExtractFailure::None;
        QString problem;
        bool moved = false;
        if (ZipUtil::extractArchivesWithOptions({packageFile}, folder, options, &problem, &failure)) {
            // 包里还有说明文件；程序认大小，不认名字。
            QDirIterator files(folder, {QStringLiteral("*.exe")}, QDir::Files, QDirIterator::Subdirectories);
            while (!moved && files.hasNext()) {
                const QFileInfo info = files.nextFileInfo();
                moved = info.size() == package.toSize && QFile::rename(info.absoluteFilePath(), staged);
            }
        } else {
            qWarning().noquote() << "[update]" << problem;
        }
        QDir(folder).removeRecursively();
        if (cancelled()) return Prepared::Cancelled;
        if (!moved) return failure == ZipUtil::ExtractFailure::NoSpace ? Prepared::DiskFull : Prepared::BadPackage;
    }
    if (QFileInfo(staged).size() != package.toSize || Update::fileSha256(staged, cancelled) != package.to) {
        return cancelled() ? Prepared::Cancelled : Prepared::BadPackage;
    }
    return Prepared::Ready;
}

void LauncherUpdater::prepared(Prepared result) {
    switch (result) {
    case Prepared::Cancelled: return;
    case Prepared::BadPackage: attemptFailed(UpdateProblem::Invalid); return;
    case Prepared::DiskFull: attemptFailed(UpdateProblem::DiskFull); return;
    case Prepared::Ready:
    case Prepared::SelfCheckFailed: break;
    }
    if (result == Prepared::Ready && !m_current.steps.isEmpty()) {
        m_finishedBytes += m_step.size;
        m_step = m_current.steps.takeFirst();
        m_relaying = true;
        fetchStep();
        return;
    }
    m_downloading = false;
    Update::State state = Update::loadState(m_config.paths);
    if (result == Prepared::SelfCheckFailed) {
        state.badVersions.append(m_manifest->version);
        Update::saveState(m_config.paths, state);
        setStatus(UpdateState::Failed, UpdateProblem::SelfCheck);
        return;
    }
    state.stagedVersion = m_manifest->version;
    state.stagedTag = m_manifest->tag;
    state.stagedSha256 = m_manifest->exeSha256;
    if (!Update::saveState(m_config.paths, state)) {
        setStatus(UpdateState::Failed, UpdateProblem::NotWritable);
        return;
    }
    QDir(m_config.paths.dir + QStringLiteral("/parts")).removeRecursively();  // 连同以前没下完的几版
    qInfo().noquote() << "[update] 新版已就绪" << state.stagedVersion << m_step.name;  // i18n-ignore
    // 下载途中玩家关掉了自动更新：东西留着，但退出时不换。
    setStatus(m_automatic && m_mode == LauncherUpdateMode::Off ? UpdateState::Available : UpdateState::Ready);
}
