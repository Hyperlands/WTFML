/**
 * @file VersionManagerInternals.hpp
 * @brief `VersionManager` 那几个 .cpp 之间共用的、**只在实现层存在**的小工具。
 *
 * 【为什么单独拿一个头文件】
 *
 * `VersionManager` 按职责拆成了四个 .cpp：核心（版本发现 / 下载编排 / 批次收尾）、
 * 加载器安装、整合包导入、实例识别与导出。这些助手原来住在 `VersionManager.cpp` 顶上的
 * 匿名命名空间里 —— 匿名命名空间是**内部链接**，另外那三个 .cpp 看不见。拆文件的时候
 * 它们必须有个共同的家，于是搬到这里。
 *
 * 搬过来、而不是拆开各抄一份：`copyTreeInto()` 上面那三条规矩（只覆盖同名文件、覆盖要
 * 原子、失败如实返回）属于"两处各抄一份的话，只改一处不会报错"的那一类东西。同一个理由
 * 也写在 `copyTreeWithoutFollowingLinks()` 那段注释里。
 *
 * 【两条写法上的讲究】
 *
 * * 函数一律 `inline`：头文件里有定义，非 inline 的函数被两个 .cpp 各包含一次就是重定义
 *   （链接期报 duplicate symbol，不是编译期，报出来还指不到这里）。
 * * `const QString kInstanceIdField` 这种也带 `inline`：命名空间作用域的 `const` 默认是
 *   内部链接，每个 .cpp 各得一份倒也不犯错，但写成一个 `inline` 变量更直观；`constexpr`
 *   自带 inline，不用额外写。
 *
 * NOTE: 这里面的东西**不属于** `VersionManager` 的接口，也不许类外面用 —— 它只解决
 * "同一个类的实现分散在几个文件里"这一个问题。真要被第二处代码复用，那是往 `util/` 搬的信号。
 */

#pragma once

#include <QByteArray>
#include <QByteArrayView>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QLockFile>
#include <QObject>
#include <QRegularExpression>
#include <QSaveFile>
#include <QString>
#include <QStringList>
#include <QUuid>

#include "../download/LoaderMeta.hpp"
#include "../util/AppPaths.hpp"
#include "FolderManager.hpp"
#include "InstanceFiles.hpp"

namespace VersionManagerInternals {

/// wtfml.meta 里那个"从生到死都跟着这个实例"的 id 的字段名。
///
/// NOTE: 刻意**不叫 "id"**，理由和这个文件不叫 wtfml.json 是同一件事（见 .hpp 里
/// displayParts() 那段）：版本 JSON 里的 "id" 有特殊语义，一个文件里出现两个 id
/// 早晚会被读错，而那类错误的形态是"静默选错 Java"级别的。换个不可能撞的名字，
/// 这个错在结构上就不存在。
inline const QString kInstanceIdField = QStringLiteral("instanceId");

/// wtfml.meta 里"用户给这个实例起的显示名"的字段名。
///
/// NOTE: 文件里叫 `name`，但 VersionDisplayParts 里那个成员叫 `customName`。
/// 这里写、displayParts() 那边读，**两边必须是同一个串** —— 写错一个字不会报错，
/// 表现是"改完名界面上没反应"。改的时候两边一起改（那边在 displayParts() 的
/// readString("name")）。
inline const QString kDisplayNameField = QStringLiteral("name");

/// 一个新的稳定实例 id。只有这一处生成它，免得"生成规则"在改名的路径上被抄第二遍。
inline QString newInstanceId() { return QUuid::createUuid().toString(QUuid::WithoutBraces); }

/// Forge / NeoForge 的安装器那个 Java 进程最多跑多久。**不是**"失败得快一点"，
/// 是"别让界面永远停在忙态"（那个进程不结束，界面就一直禁着按钮）。10 分钟够一次
/// 正常安装；超时后会先切另一条下载源重试一次，再结束。
constexpr int kInstallerTimeoutMs = 10 * 60 * 1000;

/// 探 `--help` 那一次最多等多久。它本该打一段帮助就退出（实测两个安装器都在 1 秒内回来），
/// 所以给得短：探不出来就按"宁可信其有"往下走，不能为它耽误真正的安装。
constexpr int kInstallerProbeTimeoutMs = 60 * 1000;

/// 安装器跑着的时候，每隔这么多秒报一次"还在跑"。
///
/// 安装器的输出里绝大部分是 `Patching xxx 1/1` 这种**逐文件**的行，那些不该进日志
/// （进度归进度条，见产品约定）。但一声不吭地等三分钟也不像话 —— 用户会以为卡死了。
/// 折中是：一行都不逐条转，但每 20 秒报一次"还在跑 + 它最后打的那一行"。
constexpr int kInstallerHeartbeatSeconds = 20;

/// 安装器连续这么久**一个字节都没往外打**，就当它卡在一条死连接上了：先换源重试一次。
///
/// 依据：Forge 1.20.1 / 47.4.0 的安装器在 `DOWNLOAD_MOJMAPS`
/// 那一步一声不吭停了 580 秒（最后一行永远是 `Skip: false`），而同一个映射地址用 curl
/// 4.5 秒就拿完 —— Java 那边是一条既不超时也不报错的死连接（`setTransferTimeout` 那套
/// 只管我们自己的 QNetworkReply，管不到安装器内部的 HttpURLConnection）。安装器每下一次
/// 库、每跑一个 processor 都会先打一行；90 秒没有动静时先切源，而不是让界面干等三分钟。
constexpr int kInstallerStallTimeoutMs = 90 * 1000;

/// NeoForge 的依赖预取批次与每次安装器尝试各有一个截止时间。
constexpr int kNeoForgeAttemptTimeoutMs = 60 * 1000;
/// 镜像模式会先完整下载全部处理器依赖。慢网时按下载器单文件超时换源，限制整个批次总时长。
constexpr int kNeoForgeOfflinePrefetchMs = 5 * 60 * 1000;

/// 安装器输出的尾巴留多少字节。失败时要报"卡在哪一行"，但没必要把几万行都攥在内存里。
constexpr int kInstallerOutputKeepBytes = 64 * 1024;

/// 心跳和超时都靠这个定时器，间隔固定 1 秒。
constexpr int kInstallerTickMs = 1000;

/// 把安装器的输出切成行（两个通道混在一起，所以 `\r` 和 `\n` 都当分隔符 ——
/// 安装器里那些 "Patching xxx 1/1" 是靠 `\r` 原地刷的）。
inline QStringList installerOutputLines(const QByteArray &output) {
    return QString::fromLocal8Bit(output).split(
        QRegularExpression(QStringLiteral("[\r\n]+")), Qt::SkipEmptyParts);
}

/// 安装器输出的**最后几行**（失败时贴给用户看，是"卡在哪"的唯一线索）。
///
/// 上限是刻意的：装到一半失败时它可能已经打了几千行 "Patching ... 1/1"，全贴出来
/// 只会把真正的那一行淹掉。最后几行才是有信息的那几行。
inline QString installerOutputTail(const QByteArray &output, int maxLines = 12) {
    const QStringList lines = installerOutputLines(output);
    const int from = qMax(0, lines.size() - maxLines);
    QStringList tail;
    for (int i = from; i < lines.size(); ++i) {
        const QString line = lines.at(i).trimmed();
        if (!line.isEmpty()) {
            tail.append(line);
        }
    }
    return tail.join(QLatin1Char('\n'));
}

/// 直接从盘上读一份版本 json，**不**经过 versionJsons 那份内存缓存。
///
/// NOTE: 安装完之后的核对必须绕开缓存。装 Forge/NeoForge 的版本往往**本来就是一个
/// 已经存在的版本**（用户重装、或者在一个装过 Forge 的版本上换加载器版本），
/// 那这个 id 早就被读进缓存了 —— 走缓存就等于拿**安装之前**那份 json 去核对
/// 安装之后的产物，核对永远能过，白核。
inline QJsonObject readVersionJsonAt(const QString &path) {
    QFile file(path);
    if (!file.exists() || !file.open(QIODevice::ReadOnly)) {
        return QJsonObject();
    }
    QJsonParseError parseError;
    const QJsonDocument doc = QJsonDocument::fromJson(file.readAll(), &parseError);
    if (parseError.error != QJsonParseError::NoError || !doc.isObject()) {
        qWarning() << "Failed to parse" << path << ":" << parseError.errorString();
        return QJsonObject();
    }
    return doc.object();
}

/// 把 from 改名成 to。from 本来就不在时**当成功**（可选文件：json、meta 都可能没有）。
///
/// NOTE: 目标已存在时**拒绝**，不直接交给 QFile::rename。
///
/// Qt 6.10 里 `QFile::rename` → `QFileSystemEngine::renameFile()` → `::MoveFile`
/// （**不带** REPLACE_EXISTING，qfilesystemengine_win.cpp:1761-1770），目标已存在时
/// 就是失败；带 REPLACE_EXISTING 的是**另一个私有函数**
/// （`renameOverwriteFile()`，同文件 1778-1790，`QSaveFile::commit()` 走的才是它）。
/// 所以**要覆盖别人，只能自己先把它挪开/删掉，不能指望 rename。**
/// 这里的判据是显式拒绝，让"目标已存在"在这一层被说出来，而不是靠 rename 的
/// 副作用。唯一的例外是只差大小写：那种"目标已存在"其实是同一个文件（Windows 的
/// 路径比较本来就不区分大小写），而改显示大小写是合法操作。
inline bool renameOnto(const QString &from, const QString &to) {
    if (!QFile::exists(from)) {
        return true;
    }
    if (from.compare(to, Qt::CaseInsensitive) != 0 && QFile::exists(to)) {
        return false;
    }
    return QFile::rename(from, to);
}

/// 把 @p from **覆盖着**拷到 @p to：先写同目录临时文件、`commit()` 时原子改名。
///
/// 不能写成 `remove(to)` + `copy(from, to)`：两步之间进程被杀掉，用户手上这一份就
/// **没了** —— 而调用方的源目录随后会被删掉（`copyTreeInto` 是"搬回来"），没有第二次
/// 机会。QSaveFile 的 commit 走的是 `renameOverwriteFile()`（带 REPLACE_EXISTING，见
/// 上面 `renameOnto()` 那段注释），目标要么还是旧的那份、要么已经是新的整份。
inline bool copyFileReplacing(const QString &from, const QString &to) {
    QFile input(from);
    if (!input.open(QIODevice::ReadOnly)) {
        return false;
    }
    QSaveFile output(to);
    if (!output.open(QIODevice::WriteOnly)) {
        return false;
    }
    while (!input.atEnd()) {
        const QByteArray chunk = input.read(1024 * 1024);
        if (chunk.isEmpty()) {
            if (input.error() != QFile::NoError) {
                output.cancelWriting();
                return false;
            }
            continue;
        }
        if (output.write(chunk) != chunk.size()) {
            output.cancelWriting();
            return false;
        }
    }
    if (input.error() != QFile::NoError || !output.commit()) {
        return false;
    }
    // 和 `QFile::copy()` 一样把权限带过去（它自己也会拷权限）；失败不影响内容已经落好。
    QFile::setPermissions(to, QFileInfo(from).permissions());
    return true;
}

/// 把 from 这棵树**覆盖着**拷进 to（to 不存在就建目录）。任何一步失败返回 false。
///
/// 三条规矩都是为"搬进用户真实的游戏目录"这一件事定的：
///
/// * **只覆盖同名文件，绝不删 to 底下任何东西。** to 里可能有用户自己放的东西，也可能
/// 有别的版本/加载器的库 —— `<游戏目录>/libraries/` 就是全体版本共用的一份。所以这个
/// 函数里没有一个 removeRecursively，删的只能是它马上要盖掉的那一个文件。
/// * 目标已存在时**原地覆盖**（QSaveFile 的 commit 带 REPLACE_EXISTING）：重装同一个
/// 版本正是"目标已存在"的常态，而先删再拷的话，删成功、拷失败（盘满 / 被杀掉）就让
/// 用户**少了一个文件**。删不掉（被别的进程占着）同样当失败报出去，不装作拷过了。
/// * 失败如实返回 false，由调用方报"没搬回来"。半途而废的复制**会被留下**（比如版本
/// 目录搬了一半）—— 那种情况下调用方的话里要说清"再装一次能盖好"，而不是说装好了。
///
/// NOTE: 空目录不会在 to 里被建出来（不拷文件就没有 mkpath）。这里用不上：搬的两样东西
/// ——版本目录和 libraries/optifine/ —— 底下的文件一个都不少。
inline bool copyTreeInto(const QString &from, const QString &to) {
    const QFileInfo source(from);
    if (source.isFile()) {
        const QString parent = QFileInfo(to).absolutePath();
        if (!QDir().mkpath(parent)) {
            qWarning() << "Cannot create directory" << parent;
            return false;
        }
        if (!copyFileReplacing(from, to)) {
            qWarning() << "Cannot copy" << from << "to" << to;
            return false;
        }
        return true;
    }
    if (source.isDir()) {
        // 带上 QDir::Hidden：这是一条**搬回来**的路（加载器装失败之后
        // 把版本目录 / libraries/optifine 还原回去），漏掉的条目**没有第二次机会** ——
        // 源目录随后就被删了。不带这一位时，盘上凡是带**隐藏属性位**的东西都会在"还原"
        // 这一步**静默消失**：用户看到的是"装了一次加载器，我放在版本目录里的东西少了
        // 几样"。删得掉的东西，拷贝时更要一个不落。
        // NOTE: Windows 侧的 HiddenAttribute 只由 `FILE_ATTRIBUTE_HIDDEN` 置起来
        // （`qfilesystemmetadata_p.h` 的 fillFromFileAttribute）；点开头的名字在 Windows 上
        // 算不算隐藏要看那个属性位，光看名字不算。
        const QFileInfoList entries = QDir(from).entryInfoList(
            QDir::Files | QDir::Dirs | QDir::Hidden | QDir::NoDotAndDotDot);
        for (const QFileInfo &entry : entries) {
            if (!copyTreeInto(entry.absoluteFilePath(),
                              to + QLatin1Char('/') + entry.fileName())) {
                return false;
            }
        }
    }
    return true;
}

/// NOTE: `copyTreeWithoutFollowingLinks()`（"把 from 原样拷成还不存在的 to"）在
/// `src/manage/FolderManager.cpp`：复制实例和导入世界这两条路都要"造一份新的出来"，
/// 所以它是公用函数而不是本文件的局部函数（两处各抄一份的话，下面这三条规矩里任何一条
/// 只改了一处，另一处**不会报错**、只会静默地按另一套规矩做）。
///
/// 两个函数的规矩**条条相反**，因为要办的事相反：copyTreeInto 是"把东西搬回用户真实
/// 的游戏目录"（目标常态是已经有一份，要的是覆盖），那一个是"多出一份"（目标必须是
/// 一片空白，要的是**绝不**碰已有东西）：to 已存在就失败而不是合并、带
/// `QDir::Hidden | QDir::System`、空目录也建出来。改其中任何一个之前，**先去读另一个**。

/// 挑中某个加载器版本之后，日志里那句括号里的说明（"这是怎么挑出来的"）。
///
/// 为什么要分开说这三句而不是一句"挑中 X"：用户手上那一格可能是**最新档**（连 alpha/beta
/// 一起算）也可能是**稳定档**，两档挑出来的版本号不一样，日志里不写清楚就分不出"它给我挑的
/// 是哪个档"——装在盘上的东西可是不一样的（`versions/<id>/wtfml.meta` 里的 loaderVersion）。
///
/// @param stable 上游自己标着"正式版/推荐"的那一个吗（Fabric 是接口的 stable 字段、
/// Forge 是 promotions 的 recommended、NeoForge 是没有 `-beta` 后缀、OptiFine 是
/// 官方页那一行）。**稳定档也可能挑出一条 stable=false 的**：上游这份清单里一条正式版
/// 都没有时，那两档都会退回"最新的那条"（界面上那一行也是灰的，见
/// InstallPageController::fillLoaderVersionItems），这时候话要说成"退回去了"。
inline QString pickChannelDetail(LoaderMeta::LoaderChannel channel, bool stable) {
    if (channel == LoaderMeta::LoaderChannel::Newest) {
        return QObject::tr("最新版本（含测试版）");
    }
    if (stable) {
        return QObject::tr("最新稳定版");
    }
    return QObject::tr("未找到稳定版，已选择最新版本");
}

/// CurseForge 那台接口没成时的那条出路已搬到 `ModpackImport::curseForgeKeyHint()`：
/// 导入、导出、资源页和智能体查询共用同一句（以及同一份英文译文），不在这里另存一份。

/// 实例 `mods/` 下的 jar **文件名**（不含路径）。首启资源预取认消费者只看这一层：
/// 读 jar 里的 `mcmod.info` 要为一次检查解几百个包，不值得。
inline QStringList modJarNames(const QString &versionId) {
    QStringList names;
    const QDir modsDir(AppPaths::versionDir(versionId) + QStringLiteral("/mods"));
    if (!modsDir.exists()) {
        return names;
    }
    for (const QFileInfo &info : modsDir.entryInfoList(QDir::Files)) {
        if (info.suffix().compare(QStringLiteral("jar"), Qt::CaseInsensitive) == 0) {
            names.append(info.fileName());
        }
    }
    return names;
}

/// 流式计算文件的 SHA-1 小写十六进制字符串；打开或读取失败返回空串。
inline QString fileSha1Hex(const QString &path) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        return QString();
    }
    QCryptographicHash hash(QCryptographicHash::Sha1);
    QByteArray buffer(1024 * 1024, Qt::Uninitialized);
    while (true) {
        const qint64 got = file.read(buffer.data(), buffer.size());
        if (got < 0) {
            return QString();
        }
        if (got == 0) {
            break;
        }
        hash.addData(QByteArrayView(buffer.constData(), got));
    }
    return QString::fromLatin1(hash.result().toHex());
}

/// 只在入口解析一次：用户可将整个 libraries 移到另一块盘，悬空入口不能当成待建目录。
inline QString resolvedLibraryRoot(const QString &root) {
    if (root.isEmpty()) return {};
    const QFileInfo entry(root);
    const QString resolved = InstanceFiles::canonicalPath(root);
    if (entry.isSymLink() || entry.isJunction() || entry.exists()) {
        const QFileInfo target(resolved);
        if (!target.isDir() || target.isSymLink() || target.isJunction()) return {};
    } else {
        // 游戏目录本身也可能是链接。首次写入后，下一份尚未生成的库仍应使用同一条真实路径。
        const QString parent = InstanceFiles::canonicalPath(entry.absolutePath());
        if (!parent.isEmpty()) return QDir(parent).filePath(entry.fileName());
    }
    return resolved;
}

/// 文件尚未创建时规范化可能回退到字面路径，所以还要从固定根起逐段检查，包含末段。
inline bool safeLibraryDestination(const QString &root, const QString &relative) {
    return !root.isEmpty() && !relative.isEmpty() && QDir::isRelativePath(relative) &&
           !InstanceFiles::pathHasLinkComponent(root, relative) &&
           InstanceFiles::pathIsSameOrInside(root, QDir(root).filePath(relative));
}

/// 同步单个文件到共享目录：不存在则复制；已存在时比对大小与 SHA-1，不同则原子覆盖，相同跳过。
inline bool syncFileIfDifferent(const QString &from, const QString &to) {
    const QFileInfo srcInfo(from);
    if (!srcInfo.exists() || !srcInfo.isFile() || srcInfo.isSymLink() || srcInfo.isJunction()) {
        return false;
    }
    const QFileInfo dstInfo(to);
    if (dstInfo.isSymLink() || dstInfo.isJunction() || (dstInfo.exists() && !dstInfo.isFile())) {
        qWarning() << "Refusing to overwrite non-regular destination:" << to;
        return false;
    }
    if (dstInfo.exists() && srcInfo.size() == dstInfo.size()) {
        const QString srcHash = fileSha1Hex(from);
        const QString dstHash = fileSha1Hex(to);
        if (!srcHash.isEmpty() && srcHash.compare(dstHash, Qt::CaseInsensitive) == 0) {
            return true;
        }
    }
    const QString parent = QFileInfo(to).absolutePath();
    if (!QDir().mkpath(parent)) {
        qWarning() << "Cannot create directory" << parent;
        return false;
    }
    return copyFileReplacing(from, to);
}

/// 将隔离工作区中的 `libraries/` 同步回共享 `libraries/`：不同覆盖、相同跳过、永不删除。
inline bool syncLibrariesInto(const QString &fromRoot, const QString &toRoot) {
    const QFileInfo source(fromRoot);
    if (source.isSymLink() || source.isJunction()) {
        qWarning() << "Refusing to sync symlink/junction from workdir:" << fromRoot;
        return false;
    }
    if (!source.isDir()) return !source.exists();
    const QString root = resolvedLibraryRoot(toRoot);
    if (root.isEmpty()) return false;
    const auto syncDir = [&root](const auto &self, const QString &dir, const QString &prefix) -> bool {
        const QFileInfoList entries = QDir(dir).entryInfoList(
            QDir::Files | QDir::Dirs | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot);
        for (const QFileInfo &entry : entries) {
            const QString relative = prefix + entry.fileName();
            if (entry.isSymLink() || entry.isJunction() || !safeLibraryDestination(root, relative)) {
                qWarning() << "Refusing unsafe library path:" << relative;
                return false;
            }
            if (entry.isDir()) {
                if (!self(self, entry.absoluteFilePath(), relative + QLatin1Char('/'))) return false;
            } else if (!syncFileIfDifferent(entry.absoluteFilePath(), QDir(root).filePath(relative))) {
                return false;
            }
        }
        return true;
    };
    return syncDir(syncDir, fromRoot, QString());
}

/// 在当前游戏根及允许复用的游戏根的 `versions/` 中按大小与 SHA-1 查找已有客户端 JAR。
inline QString findLocalClientJarBySha1(const QString &expectedSha1, qint64 expectedSize,
                                        const QStringList &reuseRoots,
                                        const QString &excludePath = QString()) {
    if (expectedSha1.isEmpty()) {
        return QString();
    }
    const QString cleanExclude = excludePath.isEmpty() ? QString() : QDir::cleanPath(excludePath);
    QStringList versionRoots;
    versionRoots.append(QDir::cleanPath(AppPaths::versionsDir()));
    for (const QString &root : reuseRoots) {
        if (root.isEmpty()) {
            continue;
        }
        const QString candidateRoot = QDir::cleanPath(root + QStringLiteral("/versions"));
        bool seen = false;
        for (const QString &existing : versionRoots) {
            if (existing.compare(candidateRoot, Qt::CaseInsensitive) == 0) {
                seen = true;
                break;
            }
        }
        if (!seen) {
            versionRoots.append(candidateRoot);
        }
    }

    for (const QString &versionsRoot : versionRoots) {
        const QFileInfo rootInfo(versionsRoot);
        if (!rootInfo.exists() || !rootInfo.isDir() || rootInfo.isSymLink() || rootInfo.isJunction()) {
            continue;
        }
        const QDir dir(versionsRoot);
        for (const QString &sub : dir.entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
            const QString subPath = dir.filePath(sub);
            const QFileInfo subInfo(subPath);
            if (subInfo.isSymLink() || subInfo.isJunction()) {
                continue;
            }
            const QDir subDir(subPath);
            for (const QString &fileName : subDir.entryList(QStringList{QStringLiteral("*.jar")}, QDir::Files)) {
                const QString candidate = QDir::cleanPath(subDir.filePath(fileName));
                if (!cleanExclude.isEmpty() && candidate.compare(cleanExclude, Qt::CaseInsensitive) == 0) {
                    continue;
                }
                const QFileInfo jarInfo(candidate);
                if (!jarInfo.isFile() || jarInfo.isSymLink() || jarInfo.isJunction() || jarInfo.size() <= 0) {
                    continue;
                }
                if (expectedSize > 0 && jarInfo.size() != expectedSize) {
                    continue;
                }
                if (fileSha1Hex(candidate).compare(expectedSha1, Qt::CaseInsensitive) == 0) {
                    return candidate;
                }
            }
        }
    }
    return QString();
}

/// 若本机已有同 SHA-1 的客户端 JAR，则复制一份到 @p destJarPath（不使用硬链接）。
inline bool reuseLocalClientJarByCopy(const QJsonObject &vanillaJson, const QString &destJarPath,
                                      const QStringList &reuseRoots) {
    const QJsonObject client = vanillaJson.value(QStringLiteral("downloads"))
                                   .toObject()
                                   .value(QStringLiteral("client"))
                                   .toObject();
    const QString sha1 = client.value(QStringLiteral("sha1")).toString();
    const qint64 size = client.value(QStringLiteral("size")).toVariant().toLongLong();
    if (sha1.isEmpty() || destJarPath.isEmpty()) {
        return false;
    }
    const QFileInfo destInfo(destJarPath);
    if (destInfo.exists() && destInfo.isFile() && !destInfo.isSymLink() && !destInfo.isJunction()
        && (size <= 0 || destInfo.size() == size)
        && fileSha1Hex(destJarPath).compare(sha1, Qt::CaseInsensitive) == 0) {
        return true;
    }
    const QString found = findLocalClientJarBySha1(sha1, size, reuseRoots, destJarPath);
    if (found.isEmpty()) {
        return false;
    }
    const QString parent = QFileInfo(destJarPath).absolutePath();
    if (!QDir().mkpath(parent)) {
        return false;
    }
    return copyFileReplacing(found, destJarPath);
}

/// 原子写入未完成标记 `<实例目录>/wtfml.importing`（整合包导入与命名安装共用）。
inline bool writeImportMarker(const QString &versionId, const QString &kind,
                              const QString &manifestFingerprint, const QString &gameVersion,
                              const QString &loaderName, QString *errorOut) {
    const QString dir = AppPaths::versionDir(versionId);
    if (!QDir().mkpath(dir)) {
        if (errorOut != nullptr) {
            *errorOut = QObject::tr("无法创建实例目录 %1。").arg(dir);
        }
        return false;
    }
    QJsonObject markerJson;
    markerJson[QStringLiteral("attempt")] = newInstanceId();
    markerJson[QStringLiteral("kind")] = kind;
    markerJson[QStringLiteral("startedAt")] = QDateTime::currentDateTimeUtc().toString(Qt::ISODate);
    if (!manifestFingerprint.isEmpty()) {
        markerJson[QStringLiteral("manifestSha256")] = manifestFingerprint;
    }
    if (!gameVersion.isEmpty()) {
        markerJson[QStringLiteral("gameVersion")] = gameVersion;
    }
    if (!loaderName.isEmpty()) {
        markerJson[QStringLiteral("loader")] = loaderName;
    }
    const QByteArray markerBytes = QJsonDocument(markerJson).toJson(QJsonDocument::Compact);
    QSaveFile marker(dir + QStringLiteral("/wtfml.importing"));
    if (!marker.open(QIODevice::WriteOnly) || marker.write(markerBytes) != markerBytes.size() ||
        !marker.commit()) {
        if (errorOut != nullptr) {
            *errorOut = marker.errorString();
        }
        return false;
    }
    return true;
}

/// 判断实例目录名是否为安装页自动生成的默认名（与 VersionDisplay::formatInstanceListRow 同一口径）。
/// 默认名不写 `wtfml.meta` 的 `name` 字段，避免 `formatVersionName()` 拼出重复段；自定义名才写 `name`。
inline bool isDefaultInstanceDirName(const QString &id, const QString &gameVersion,
                                     const QString &loaderName, const QString &loaderVersion) {
    static const QRegularExpression separators(QStringLiteral("[ _-]+"));
    const auto normalized = [](QString text) {
        return text.simplified().replace(separators, QStringLiteral("-")).toCaseFolded();
    };
    const QString folder = normalized(id);
    const QString version = normalized(gameVersion);
    if (folder.isEmpty() || version.isEmpty()) {
        return false;
    }
    if (loaderName.isEmpty()) {
        return folder == version;
    }
    const QString loader = loaderName.simplified();
    const QString loaderVer = loaderVersion.simplified();
    const QString loaderText = loaderVer.isEmpty() ? loader : loader + QLatin1Char(' ') + loaderVer;
    const QString versionWithLoader = normalized(gameVersion + QLatin1Char('-') + loader);
    const QString versionWithLoaderBuild = normalized(gameVersion + QLatin1Char('-') + loaderText);
    const bool shortOptiFineId =
        loader.compare(QLatin1String("OptiFine"), Qt::CaseInsensitive) == 0 &&
        loaderVer.startsWith(QLatin1String("HD_U_"), Qt::CaseInsensitive) &&
        folder == normalized(gameVersion + QLatin1Char('-') + loader + QLatin1Char('-') +
                             loaderVer.mid(5));
    return folder == version || folder == versionWithLoader || folder == versionWithLoaderBuild ||
           shortOptiFineId;
}

}  // namespace VersionManagerInternals
