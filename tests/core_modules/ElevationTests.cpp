/**
 * @file ElevationTests.cpp
 * @brief 写权限判据：正常目录判可写、系统盘根判没权限、还不存在的落点按最近上级判。
 *
 * UAC 弹窗本身在自动测试里造不出来（真弹一个"是/否"不能是回归夹具），这里钉的是它前面
 * 那一步：**判据得判对**。判错的两个方向都很难看 —— 把可写的当成没权限，每次修文件都要
 * 弹一次管理员；把没权限的当成可写，用户拿到的还是那句"96 个文件下载失败"。
 */

#include "Support.hpp"

#include "util/Elevation.hpp"

#include <QDir>
#include <QFileInfo>
#include <QTemporaryDir>

namespace {

#ifdef Q_OS_WIN
/// 本机确实不存在的盘符（找不到就返回空，调用方跳过那两条）。
QString missingVolumeRoot() {
    for (int letter = 'Z'; letter >= 'D'; --letter) {
        const QString root = QChar(letter) + QStringLiteral(":/");
        if (!QFileInfo::exists(root)) return root;
    }
    return {};
}
#endif

}  // namespace

void runElevationTests() {
    section("EV. 写权限判据");

    QTemporaryDir fixture;
    check(fixture.isValid(), "EV1 临时目录夹具建出来了", fixture.path());
    if (!fixture.isValid()) return;

    // 正常目录：必须判可写，而且探针不许在盘上留下东西。
    check(Elevation::probeWrite(fixture.path()) == Elevation::WriteAccess::Writable,
          "EV1 正常目录判可写");
    check(Elevation::writable(fixture.path()), "EV1 writable() 与探针同一答案");
    const QStringList leftovers =
        QDir(fixture.path())
            .entryList({QStringLiteral(".wtfml-write-probe-*")}, QDir::AllEntries | QDir::Hidden);
    check(leftovers.isEmpty(), "EV1 探针不留下临时目录", leftovers.join(','));

    // 还没建出来的落点（`versions/<新实例>` 就是这种形状）：问最近的已存在上级。
    const QString pending = fixture.filePath(QStringLiteral("versions/新实例"));
    check(Elevation::probeWrite(pending) == Elevation::WriteAccess::Writable,
          "EV2 还不存在的落点按最近上级判可写");
    check(QFileInfo(Elevation::nearestExistingDir(pending)).absoluteFilePath() ==
              QFileInfo(fixture.path()).absoluteFilePath(),
          "EV2 最近的已存在上级就是夹具根", Elevation::nearestExistingDir(pending));

#ifdef Q_OS_WIN
    // 一个普通用户肯定建不了目录的位置：`%SystemRoot%/System32`（Users 只有 RX）。
    // 不用盘根 —— `C:\` 默认给 Authenticated Users 开了「创建文件夹」，盘根反而是可写的。
    const QString systemOnly = qEnvironmentVariable("SystemRoot") + QStringLiteral("/System32");
    const Elevation::WriteAccess rootAccess = Elevation::probeWrite(systemOnly);
    if (rootAccess == Elevation::WriteAccess::Writable) {
        out() << "EV3 跳过：当前进程能在 System32 建目录（本机权限与常规不同）\n";
    } else {
        check(rootAccess == Elevation::WriteAccess::Denied,
              "EV3 System32 判没权限（不是「盘不在」，也不是「其它错误」）");
        QString detail;
        Elevation::probeWrite(systemOnly, &detail);
        check(!detail.isEmpty(), "EV3 没权限时带一句原因", detail);
    }

    // 盘不存在的路径：判「路径不在」，别混成「没权限」。
    const QString missingRoot = missingVolumeRoot();
    if (missingRoot.isEmpty()) {
        out() << "EV4 跳过：本机盘符全占满，造不出「盘不在」的路径\n";
    } else {
        check(Elevation::probeWrite(missingRoot + QStringLiteral("wtfml/放这里")) ==
                  Elevation::WriteAccess::Missing,
              "EV4 盘符不存在的路径判「路径不在」", missingRoot);
    }

    // 改 ACL 这条路只对 NTFS / ReFS 有效：临时目录在系统盘上（本程序的游戏目录也在 NTFS）。
    check(Elevation::supportsAcl(fixture.path()), "EV5 系统盘上的目录支持设置权限");
    check(!Elevation::supportsAcl(missingRoot.isEmpty() ? QStringLiteral("Z:/nope")
                                                        : missingRoot + QStringLiteral("nope")),
          "EV5 不存在的盘不可能支持设置权限");

    // 授权要用当前用户的 SID 作为受托人：取不到 SID 就等于弹了 UAC 也没法授权。
    const QString sid = Elevation::currentUserSid();
    check(sid.startsWith(QStringLiteral("S-1-")), "EV5 取到当前用户 SID", sid);
    check(Elevation::runGrantAclChild(fixture.path(), QStringLiteral("S-1-1-0")) == 14,
          "EV6 提权子进程拒绝不是当前用户的 SID");
    check(Elevation::runGrantAclChild(qEnvironmentVariable("SystemRoot") +
                                          QStringLiteral("/System32"), sid) == 15,
          "EV6 提权子进程拒绝未配置为游戏根目录的系统目录");
#else
    // Linux：根目录不是普通用户能写的（以 root 跑测试时按可写跳过）。
    const Elevation::WriteAccess rootAccess = Elevation::probeWrite(QStringLiteral("/"));
    if (rootAccess == Elevation::WriteAccess::Writable) {
        out() << "EV3 跳过：当前进程能在根目录建目录（本机权限与常规不同）\n";
    } else {
        check(rootAccess == Elevation::WriteAccess::Denied,
              "EV3 根目录判没权限（不是「其它错误」）");
        QString detail;
        Elevation::probeWrite(QStringLiteral("/"), &detail);
        check(!detail.isEmpty(), "EV3 没权限时带一句原因", detail);
    }
    out() << "EV4 跳过：Linux 的路径根总是存在，造不出「盘不在」的路径\n";

    // Linux 文件系统没有 Windows ACL：改权那一套如实报不支持。
    check(!Elevation::supportsAcl(fixture.path()), "EV5 Linux 文件系统不支持 Windows ACL");
    QString aclProblem;
    check(!Elevation::grantWriteAcl(fixture.path(), &aclProblem) &&
              aclProblem == QStringLiteral("unsupported"),
          "EV5 Linux 上不提供改权授权", aclProblem);
    check(Elevation::currentUserSid().isEmpty(), "EV5 Linux 上没有 Windows SID");
#endif
}
