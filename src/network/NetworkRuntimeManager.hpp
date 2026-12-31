/**
 * @file NetworkRuntimeManager.hpp
 * @brief 联机运行时的版本管理：固定版本、校验、隔离目录、原子发布、回滚。
 *
 * 这一层只管盘上的事：一个版本装到 `<根>/<版本>/`，`current.txt` 指向当前使用的
 * 那一份，上一版本原样留着供回滚。下载由 MultiplayerSessionController 负责，
 * 这一层不联网，校验、发布与回滚都能用本地压缩包验证。
 *
 * NOTE: 只有校验通过的版本才会被发布成可执行目录；`coreBinary()` 返回的路径一定来自
 * 已校验的 runtime.json，不执行来路不明的文件。
 */
#pragma once

#include <QDateTime>
#include <QList>
#include <QString>
#include <QStringList>
#include <QUrl>

namespace Network {

/// 一个待安装的运行时包。sha256 是压缩包的校验值，不是解压后二进制的。
struct RuntimePackage {
    QString version;     ///< 例如 v2.4.5，只允许字母数字点与连字符
    QUrl archiveUrl;     ///< 只接受 https 与白名单主机
    QString sha256;      ///< 64 位十六进制
    qint64 sizeBytes = -1;
};

/// 盘上已安装、已校验的一份运行时。
struct InstalledRuntime {
    QString version;
    QString rootDir;
    QString coreBinary;
    QString cliBinary;
    QString archiveSha256;
    QDateTime installedAt;
    bool valid = false;
};

class NetworkRuntimeManager {
public:
    explicit NetworkRuntimeManager(QString installRoot);

    QString installRoot() const { return m_root; }

    /// 已安装且校验通过的所有版本，按版本号从旧到新。
    QList<InstalledRuntime> installed() const;
    QStringList versions() const;
    bool isInstalled(const QString &version) const;
    InstalledRuntime byVersion(const QString &version, QString *problem = nullptr) const;

    /// 当前使用的版本：current.txt 指向的那份，坏了就退回最高的已安装版本。
    InstalledRuntime current(QString *problem = nullptr) const;
    /// 房间成员变化时只刷新版本文本，启动引擎仍须通过 current() 校验两个文件。
    QString displayVersion() const;

    /// 校验并发布一份本地压缩包。失败时不动现有版本。
    bool installFromArchive(const QString &archivePath, const RuntimePackage &package, QString *problem);

    /// 把 current 指回上一个已安装版本。只有一个版本时失败。
    bool rollback(QString *problem);

    // ---- 纯函数，验证工程直接调用 ----

    /// 固定版本的内置运行时包：EasyTier 2.6.4（Windows x64）。版本号、下载地址与
    /// SHA-256 写在后端里，界面不用自己拼；升级时改这一处并同步 NetworkTests 的样本。
    static RuntimePackage defaultPackage();

    /// 地址、版本号与校验值是否像一份可信的运行时包。
    static bool packageLooksTrusted(const RuntimePackage &package, QString *problem);

    /// 流式校验文件 SHA-256（大小写不敏感）。
    static bool verifySha256(const QString &filePath, const QString &expectedHex);

    /// 解压后应有的二进制名（按平台）。
    static QString coreBinaryName();
    static QString cliBinaryName();

private:
    bool publish(const QString &stagingDir, const RuntimePackage &package, QString *problem);
    bool writeCurrent(const QString &version, QString *problem);
    QString versionDir(const QString &version) const;

    QString m_root;
};

}  // namespace Network
