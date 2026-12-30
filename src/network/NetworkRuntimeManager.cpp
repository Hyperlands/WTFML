/**
 * @file NetworkRuntimeManager.cpp
 * @brief 运行时版本管理实现：下载落隔离目录、校验、原子发布、回滚。
 */

#include "NetworkRuntimeManager.hpp"

#include "util/ZipUtil.hpp"
#include "util/SecretProtector.hpp"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <algorithm>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QRegularExpression>
#include <utility>
#include <QStandardPaths>
#include <QUuid>

namespace Network {
namespace {

const QStringList &trustedHosts() {
    static const QStringList hosts = {
        QStringLiteral("github.com"),
        QStringLiteral("objects.githubusercontent.com"),
        QStringLiteral("release-assets.githubusercontent.com"),
        QStringLiteral("easytier.cn"),
        QStringLiteral("www.easytier.cn"),
    };
    return hosts;
}

QString hexSha256OfFile(const QString &path) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return {};
    QCryptographicHash hash(QCryptographicHash::Sha256);
    while (!file.atEnd()) {
        const QByteArray chunk = file.read(1024 * 1024);
        if (chunk.isEmpty()) return {};
        hash.addData(chunk);
    }
    if (file.error() != QFileDevice::NoError || file.size() <= 0) return {};
    return QString::fromLatin1(hash.result().toHex());
}

bool versionLooksSafe(const QString &version) {
    static const QRegularExpression pattern(QStringLiteral("^[A-Za-z0-9][A-Za-z0-9._-]{0,63}$"));
    return pattern.match(version).hasMatch();
}

bool runtimeFileNameLooksSafe(const QString &name) {
    if (name.isEmpty() || name != QFileInfo(name).fileName() || name == QStringLiteral(".") ||
        name == QStringLiteral("..") || name.contains(QLatin1Char('/')) || name.contains(QLatin1Char('\\')) ||
        name.contains(QChar::Null)) return false;
    return true;
}

/// 版本号按段比较：数字段按数值，其他段按字典序。够用，不引第三方位。
int compareVersions(const QString &left, const QString &right) {
    const QStringList a = left.split(QRegularExpression(QStringLiteral("[._-]")));
    const QStringList b = right.split(QRegularExpression(QStringLiteral("[._-]")));
    const int count = qMax(a.size(), b.size());
    for (int i = 0; i < count; ++i) {
        const QString x = i < a.size() ? a.at(i) : QString();
        const QString y = i < b.size() ? b.at(i) : QString();
        bool xOk = false;
        bool yOk = false;
        const int xn = x.toInt(&xOk);
        const int yn = y.toInt(&yOk);
        if (xOk && yOk) {
            if (xn != yn) return xn < yn ? -1 : 1;
            continue;
        }
        const int cmp = QString::compare(x, y, Qt::CaseInsensitive);
        if (cmp != 0) return cmp < 0 ? -1 : 1;
    }
    return 0;
}

QString readCurrentVersion(const QString &root) {
    QFile file(QDir(root).filePath(QStringLiteral("current.txt")));
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) return {};
    return QString::fromUtf8(file.readAll()).trimmed();
}

const QByteArray kRuntimeMagic = QByteArrayLiteral("WTFML-EASYTIER-1\n");

QByteArray runtimeRecord(const QString &version, const QString &archive, const QString &core,
                         const QString &cli) {
    return QByteArrayLiteral("easytier:") + version.toUtf8() + ':' + archive.toLatin1() + ':' +
           core.toLatin1() + ':' + cli.toLatin1();
}

InstalledRuntime runtimeFromDir(const QString &dir, bool verifyFiles = true) {
    InstalledRuntime runtime;
    QFile file(QDir(dir).filePath(QStringLiteral("runtime.json")));
    if (!file.open(QIODevice::ReadOnly) || file.size() > 16384 || QFileInfo(file).isSymLink()) return {};
    const QJsonObject root = QJsonDocument::fromJson(file.read(16384)).object();
    runtime.version = root.value(QStringLiteral("version")).toString();
    runtime.archiveSha256 = root.value(QStringLiteral("archive_sha256")).toString();
    runtime.installedAt = QDateTime::fromString(root.value(QStringLiteral("installed_at")).toString(),
                                                Qt::ISODate);
    runtime.rootDir = dir;
    const QString coreName = root.value(QStringLiteral("core")).toString();
    const QString cliName = root.value(QStringLiteral("cli")).toString();
    if (!runtimeFileNameLooksSafe(coreName)) return runtime;
    if (!cliName.isEmpty() && !runtimeFileNameLooksSafe(cliName)) return runtime;
    const QFileInfo rootInfo(dir);
    if (rootInfo.isSymLink() || rootInfo.isJunction() || rootInfo.fileName() != runtime.version ||
        coreName != NetworkRuntimeManager::coreBinaryName() ||
        cliName != NetworkRuntimeManager::cliBinaryName()) return {};
    runtime.coreBinary = QDir(dir).filePath(coreName);
    if (!cliName.isEmpty()) runtime.cliBinary = QDir(dir).filePath(cliName);
    const QFileInfo coreInfo(runtime.coreBinary);
    const QFileInfo cliInfo(runtime.cliBinary);
    const QString coreHash = root.value(QStringLiteral("core_sha256")).toString();
    const QString cliHash = root.value(QStringLiteral("cli_sha256")).toString();
    const QByteArray receipt = QByteArray::fromBase64(root.value(QStringLiteral("receipt")).toString().toLatin1());
    if (!versionLooksSafe(runtime.version) || runtime.archiveSha256.size() != 64 ||
        !coreInfo.isFile() || coreInfo.isSymLink() || !cliInfo.isFile() || cliInfo.isSymLink() ||
        coreHash.size() != 64 || cliHash.size() != 64 ||
        SecretProtector::unprotect(receipt, kRuntimeMagic) !=
            runtimeRecord(runtime.version, runtime.archiveSha256, coreHash, cliHash)) return {};
    if (verifyFiles && (!NetworkRuntimeManager::verifySha256(runtime.coreBinary, coreHash) ||
                        !NetworkRuntimeManager::verifySha256(runtime.cliBinary, cliHash))) return {};
    runtime.valid = true;
    return runtime;
}

}  // namespace

NetworkRuntimeManager::NetworkRuntimeManager(QString installRoot)
    : m_root(QDir::cleanPath(std::move(installRoot))) {}

QString NetworkRuntimeManager::coreBinaryName() {
#ifdef Q_OS_WIN
    return QStringLiteral("easytier-core.exe");
#else
    return QStringLiteral("easytier-core");
#endif
}

QString NetworkRuntimeManager::cliBinaryName() {
#ifdef Q_OS_WIN
    return QStringLiteral("easytier-cli.exe");
#else
    return QStringLiteral("easytier-cli");
#endif
}

QString NetworkRuntimeManager::versionDir(const QString &version) const {
    return QDir(m_root).filePath(version);
}

bool NetworkRuntimeManager::isInstalled(const QString &version) const {
    return byVersion(version).valid;
}

QList<InstalledRuntime> NetworkRuntimeManager::installed() const {
    QList<InstalledRuntime> runtimes;
    QDir root(m_root);
    if (!root.exists()) return runtimes;
    const QStringList dirs = root.entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);
    for (const QString &name : dirs) {
        if (name.startsWith(QLatin1Char('.'))) continue;  // 暂存、下载与回收目录
        InstalledRuntime runtime = runtimeFromDir(root.filePath(name));
        if (runtime.valid) runtimes.append(runtime);
    }
    std::sort(runtimes.begin(), runtimes.end(), [](const InstalledRuntime &left, const InstalledRuntime &right) {
        return compareVersions(left.version, right.version) < 0;
    });
    return runtimes;
}

QStringList NetworkRuntimeManager::versions() const {
    QStringList list;
    for (const InstalledRuntime &runtime : installed()) list << runtime.version;
    return list;
}

InstalledRuntime NetworkRuntimeManager::byVersion(const QString &version, QString *problem) const {
    if (problem) problem->clear();
    if (!versionLooksSafe(version)) {
        if (problem) *problem = QCoreApplication::translate("Network", "版本号不合法");
        return {};
    }
    InstalledRuntime runtime = runtimeFromDir(versionDir(version));
    if (!runtime.valid && problem) *problem = QCoreApplication::translate("Network", "该版本没有安装，或校验信息缺失");
    return runtime;
}

InstalledRuntime NetworkRuntimeManager::current(QString *problem) const {
    if (problem) problem->clear();
    const QString wanted = readCurrentVersion(m_root);
    if (versionLooksSafe(wanted)) {
        const auto selected = byVersion(wanted);
        if (selected.valid) return selected;
    }
    const QList<InstalledRuntime> all = installed();
    if (all.isEmpty()) {
        if (problem) *problem = QCoreApplication::translate("Network", "联机组件未安装");
        return {};
    }
    // current.txt 丢了或指向已删除的版本：退回最新一份，不让调用方停在没有运行时上。
    return all.last();
}

QString NetworkRuntimeManager::displayVersion() const {
    const QString wanted = readCurrentVersion(m_root);
    if (versionLooksSafe(wanted) && runtimeFromDir(versionDir(wanted), false).valid) return wanted;
    return current().version;
}

RuntimePackage NetworkRuntimeManager::defaultPackage() {
    // EasyTier 2.6.4 的压缩包 SHA-256 和大小取自对应平台的官方发布附件。
    RuntimePackage package;
    package.version = QStringLiteral("v2.6.4");
#ifdef Q_OS_LINUX
    package.archiveUrl = QUrl(QStringLiteral(
        "https://github.com/EasyTier/EasyTier/releases/download/v2.6.4/"
        "easytier-linux-x86_64-v2.6.4.zip"));
    package.sha256 = QStringLiteral(
        "61b659eaedba658fa66fe47d17e1426cdd77e5d02fa15fed447bb4357c09dfd6");
    package.sizeBytes = 25506523;
#else
    package.archiveUrl = QUrl(QStringLiteral(
        "https://github.com/EasyTier/EasyTier/releases/download/v2.6.4/"
        "easytier-windows-x86_64-v2.6.4.zip"));
    package.sha256 = QStringLiteral(
        "27af91e270e554709b048bd32327fefd2dfce5062ae1e8701af7550c6f525f84");
    package.sizeBytes = 32657720;
#endif
    return package;
}

bool NetworkRuntimeManager::packageLooksTrusted(const RuntimePackage &package, QString *problem) {
    if (!versionLooksSafe(package.version)) {
        if (problem) *problem = QCoreApplication::translate("Network", "版本号不合法");
        return false;
    }
    if (package.sha256.size() != 64 ||
        !QRegularExpression(QStringLiteral("^[0-9a-fA-F]{64}$")).match(package.sha256).hasMatch()) {
        if (problem) *problem = QCoreApplication::translate("Network", "校验值不是 64 位十六进制");
        return false;
    }
    if (!package.archiveUrl.isEmpty()) {
        if (package.archiveUrl.scheme() != QLatin1String("https")) {
            if (problem) *problem = QCoreApplication::translate("Network", "只接受 https 下载地址");
            return false;
        }
        if (!package.archiveUrl.userInfo().isEmpty()) {
            if (problem) *problem = QCoreApplication::translate("Network", "下载地址不能带用户名");
            return false;
        }
        if (!trustedHosts().contains(package.archiveUrl.host().toLower())) {
            if (problem) *problem = QCoreApplication::translate("Network", "下载地址不在可信主机列表");
            return false;
        }
    }
    return true;
}

bool NetworkRuntimeManager::verifySha256(const QString &filePath, const QString &expectedHex) {
    if (expectedHex.size() != 64) return false;
    const QString actual = hexSha256OfFile(filePath);
    return !actual.isEmpty() && actual.compare(expectedHex, Qt::CaseInsensitive) == 0;
}

bool NetworkRuntimeManager::installFromArchive(const QString &archivePath, const RuntimePackage &package,
                                               QString *problem) {
    if (problem) problem->clear();
    if (!packageLooksTrusted(package, problem)) return false;
    if (!QFileInfo(archivePath).isFile()) {
        if (problem) *problem = QCoreApplication::translate("Network", "下载的联机组件包不存在：%1").arg(archivePath);
        return false;
    }
    if (!verifySha256(archivePath, package.sha256)) {
        if (problem) *problem = QCoreApplication::translate("Network", "联机组件包校验失败，已丢弃");
        return false;
    }
    if (!QDir().mkpath(m_root)) {
        if (problem) *problem = QCoreApplication::translate("Network", "联机组件目录不可用：%1").arg(m_root);
        return false;
    }

    const QString tag = QUuid::createUuid().toString(QUuid::WithoutBraces);
    const QString staging = QDir(m_root).filePath(QStringLiteral(".staging-") + tag);
    if (!QDir().mkpath(staging)) {
        if (problem) *problem = QCoreApplication::translate("Network", "无法创建暂存目录");
        return false;
    }
    const auto cleanup = [&staging] { QDir(staging).removeRecursively(); };

    QString extractError;
    if (!ZipUtil::extractArchives({archivePath}, staging, {}, &extractError)) {
        cleanup();
        if (problem) *problem = QCoreApplication::translate("Network", "联机组件包解压失败：%1").arg(extractError);
        return false;
    }

    // 官方压缩包外面套了一层 easytier-windows-x86_64/，引擎在里面；没有这一层的包也认。
    QString content = staging;
    const QStringList folders = QDir(staging).entryList(QDir::Dirs | QDir::NoDotAndDotDot);
    if (!QFileInfo(QDir(staging).filePath(coreBinaryName())).isFile() && folders.size() == 1) {
        content = QDir(staging).filePath(folders.first());
    }
    for (const QString &name : {coreBinaryName(), cliBinaryName()}) {
        const QFileInfo binary(QDir(content).filePath(name));
        if (!binary.isFile() || binary.isSymLink()) {
            cleanup();
            if (problem) *problem = QCoreApplication::translate("Network", "联机组件包内缺少 %1").arg(name);
            return false;
        }
    }
    const QString core = QDir(content).filePath(coreBinaryName());
    const QString cli = QDir(content).filePath(cliBinaryName());
    const auto executablePermissions = QFileDevice::ReadOwner | QFileDevice::WriteOwner |
                                       QFileDevice::ExeOwner | QFileDevice::ReadGroup |
                                       QFileDevice::ExeGroup | QFileDevice::ReadOther |
                                       QFileDevice::ExeOther;
    if (!QFile::setPermissions(core, executablePermissions) ||
        !QFile::setPermissions(cli, executablePermissions)) {
        cleanup();
        if (problem) *problem = QCoreApplication::translate("Network", "无法设置联机组件的执行权限");
        return false;
    }

    const QString coreHash = hexSha256OfFile(core);
    const QString cliHash = hexSha256OfFile(cli);
    const QByteArray receipt = SecretProtector::protect(
        runtimeRecord(package.version, package.sha256.toLower(), coreHash, cliHash), kRuntimeMagic);
    if (coreHash.isEmpty() || cliHash.isEmpty() || receipt.isEmpty()) {
        cleanup();
        if (problem) *problem = QCoreApplication::translate("Network", "无法写入联机组件校验记录");
        return false;
    }
    QJsonObject record;
    record.insert(QStringLiteral("version"), package.version);
    record.insert(QStringLiteral("archive_sha256"), package.sha256.toLower());
    record.insert(QStringLiteral("installed_at"), QDateTime::currentDateTimeUtc().toString(Qt::ISODate));
    record.insert(QStringLiteral("core"), coreBinaryName());
    record.insert(QStringLiteral("cli"), cliBinaryName());
    record.insert(QStringLiteral("core_sha256"), coreHash);
    record.insert(QStringLiteral("cli_sha256"), cliHash);
    record.insert(QStringLiteral("receipt"), QString::fromLatin1(receipt.toBase64()));
    const QByteArray data = QJsonDocument(record).toJson(QJsonDocument::Indented);
    // 失败时先让 QSaveFile 关闭临时文件，Windows 才能删掉它所在的暂存目录。
    const auto writeManifest = [&] {
        QSaveFile manifest(QDir(content).filePath(QStringLiteral("runtime.json")));
        return manifest.open(QIODevice::WriteOnly) && manifest.write(data) == data.size() && manifest.commit();
    };
    if (!writeManifest()) {
        cleanup();
        if (problem) *problem = QCoreApplication::translate("Network", "无法写入联机组件校验记录");
        return false;
    }

    const bool published = publish(content, package, problem);
    cleanup();
    return published;
}

bool NetworkRuntimeManager::publish(const QString &stagingDir, const RuntimePackage &package,
                                    QString *problem) {
    const QString target = versionDir(package.version);
    const QString backup = target + QStringLiteral(".old-") +
                           QUuid::createUuid().toString(QUuid::WithoutBraces).left(8);
    const bool hadExisting = QFileInfo::exists(target);
    if (hadExisting && !QDir().rename(target, backup)) {
        if (problem) *problem = QCoreApplication::translate("Network", "无法替换已有的联机组件版本");
        return false;
    }
    if (!QDir().rename(stagingDir, target)) {
        if (hadExisting) QDir().rename(backup, target);
        if (problem) *problem = QCoreApplication::translate("Network", "联机组件安装失败");
        return false;
    }
    if (!writeCurrent(package.version, problem)) {
        QDir(target).removeRecursively();
        if (hadExisting) QDir().rename(backup, target);
        return false;
    }
    if (hadExisting) QDir(backup).removeRecursively();
    return true;
}

bool NetworkRuntimeManager::writeCurrent(const QString &version, QString *problem) {
    QSaveFile file(QDir(m_root).filePath(QStringLiteral("current.txt")));
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        if (problem) *problem = QCoreApplication::translate("Network", "无法写入当前版本指针");
        return false;
    }
    const QByteArray bytes = version.toUtf8();
    return file.write(bytes) == bytes.size() && file.commit();
}

bool NetworkRuntimeManager::rollback(QString *problem) {
    if (problem) problem->clear();
    const QList<InstalledRuntime> all = installed();
    if (all.size() < 2) {
        if (problem) *problem = QCoreApplication::translate("Network", "没有可以回滚的旧版本");
        return false;
    }
    const InstalledRuntime now = current();
    int index = -1;
    for (int i = 0; i < all.size(); ++i) {
        if (all.at(i).version == now.version) {
            index = i;
            break;
        }
    }
    if (index <= 0) {
        if (problem) *problem = QCoreApplication::translate("Network", "当前已经是最旧版本，没有可回滚的目标");
        return false;
    }
    return writeCurrent(all.at(index - 1).version, problem);
}

}  // namespace Network
