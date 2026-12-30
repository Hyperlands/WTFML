#include "Support.hpp"

#ifdef Q_OS_WIN
#include <thread>
#include <chrono>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
// Linux 移植：此头文件来自 Windows SDK，Linux 目标应使用独立平台实现。
#include <windows.h>  // ZAO6：拿一个 `FileShare = 0` 的句柄当「游戏还开着」

void runFolderRemovalTests() {
    section("ZAN. 删一棵目录（FolderManager）：只读文件删得掉，链接那一头一个字节都不动");

    QTemporaryDir temp;
    check(temp.isValid(), "ZAN1 前提：临时目录建出来了", temp.errorString());
    if (!temp.isValid()) {
        return;
    }

    // 已空目录的临时共享句柄不能让本次复制暂存永久遗留；持续占用仍须失败。
    {
        const QString dir = temp.filePath(QStringLiteral("brief-directory-hold"));
        QDir().mkpath(dir);
        HANDLE handle = CreateFileW(reinterpret_cast<LPCWSTR>(dir.utf16()), GENERIC_READ,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                                   FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        check(handle != INVALID_HANDLE_VALUE, "ZAN0 取得短暂阻止目录删除的共享句柄");
        if (handle != INVALID_HANDLE_VALUE) {
            std::thread release([handle] {
                std::this_thread::sleep_for(std::chrono::milliseconds(40));
                CloseHandle(handle);
            });
            const bool removed = removeTreeWithoutFollowingLinks(dir);
            release.join();
            check(removed && !QFileInfo::exists(dir), "ZAN0 短暂句柄释放后有界清理空目录");
        }
        QDir().mkpath(dir);
        handle = CreateFileW(reinterpret_cast<LPCWSTR>(dir.utf16()), GENERIC_READ,
                             FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                             FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        if (handle != INVALID_HANDLE_VALUE) {
            check(!removeTreeWithoutFollowingLinks(dir) && QFileInfo::exists(dir),
                  "ZAN0 持续占用不误报删除成功");
            CloseHandle(handle);
            check(removeTreeWithoutFollowingLinks(dir), "ZAN0 持续占用释放后仍可重试");
        }
    }

    // ---------- ZAN1. 只读的**单件文件** ----------
    {
        const QString path = temp.filePath(QStringLiteral("只读.txt"));
        const bool written = writeBytesAt(path, QByteArrayLiteral("ro"));
        const bool marked = QFile::setPermissions(
            path, QFileDevice::ReadOwner | QFileDevice::ReadUser | QFileDevice::ReadGroup |
                      QFileDevice::ReadOther);
        check(written && marked && !(QFileInfo(path).permissions() & QFileDevice::WriteUser),
              "★ ZAN1 前提：那一件真的落成了只读（没有写位）",
              QStringLiteral("写=%1 标=%2 权限=%3")
                  .arg(written)
                  .arg(marked)
                  .arg(int(QFileInfo(path).permissions())));
        check(removeTreeWithoutFollowingLinks(path) && !QFile::exists(path),
              "★★ ZAN1 只读文件**删得掉**（第一次失败后摘掉只读位再试一次）—— 这是"
              "「删不掉，多半是游戏占着」那句提示不再指错方向的根据");
    }

    // ---------- ZAN2. 一棵目录里躺着只读文件（嵌两层，走的是递归那一条路）----------
    {
        const QString root = temp.filePath(QStringLiteral("实例"));
        const QString nested = root + QStringLiteral("/mods/子目录");
        const bool made = QDir().mkpath(nested);
        const bool wroteNormal = writeBytesAt(root + QStringLiteral("/普通.txt"),
                                              QByteArrayLiteral("正常"));
        const bool wroteRo = writeBytesAt(nested + QStringLiteral("/只读.jar"),
                                          QByteArrayLiteral("只读"));
        QFile::setPermissions(nested + QStringLiteral("/只读.jar"),
                              QFileDevice::ReadOwner | QFileDevice::ReadUser);
        check(made && wroteNormal && wroteRo, "★ ZAN2 前提：那一棵树摆好了");
        // NOTE: 最后那一栏只报**路径**。`check()` 的几个实参求值次序是没保证的 —— 在这里再问
        // 一次 `QDir(root).exists()` 的话，问到的可能是"删之前"那一份，红的时候反而
        // 把人带偏。
        check(removeTreeWithoutFollowingLinks(root) && !QDir(root).exists(),
              "★★ ZAN2 整棵删干净了 —— 中间躺着一件只读文件也不该让「删实例」停在一半",
              QDir::toNativeSeparators(root));
        // 只读位**只有在第一次真的失败之后才动**：正常文件一次成功，权限一个字节都不碰。
        // 这一条只能验"删完之后没人回来把只读位留在别人的文件上"—— 那一件文件已经没了，
        // 所以真正钉住它的是上面那条"删干净了"（多一步摘位不会让结果不同，这里只为记下
        // 这条约定的位置）。
        check(!QFile::exists(nested + QStringLiteral("/只读.jar")),
              "★ ZAN2 那件只读文件本身也没了（不是只把目录拆了）");
    }

    // ---------- ZAN3. 本来就不在：算成功（删两次不会报错）----------
    {
        const QString gone = temp.filePath(QStringLiteral("压根没有/也没有.txt"));
        check(removeTreeWithoutFollowingLinks(gone),
              "★ ZAN3 删一个本来就不存在的东西回 true —— 调用方问的是「它还在不在」，"
              "不是「这一下有没有真干活」");
    }

    // ---------- ZAN4. 里面那根 junction：只摘链接，那一头一个字节都不动 ----------
    {
        const QString outside = temp.filePath(QStringLiteral("外面那一块盘"));
        const QString victim = temp.filePath(QStringLiteral("受害"));
        QDir().mkpath(outside);
        QDir().mkpath(victim);
        const bool outsideWritten =
            writeBytesAt(outside + QStringLiteral("/别人的存档.dat"), QByteArrayLiteral("别删我"));
        const bool victimWritten =
            writeBytesAt(victim + QStringLiteral("/自己的.txt"), QByteArrayLiteral("可以删"));
        const QString link = victim + QStringLiteral("/挂过来的目录");
        const bool madeLink =
            QProcess::execute(QStringLiteral("cmd"),
                              {QStringLiteral("/c"), QStringLiteral("mklink"), QStringLiteral("/J"),
                               QDir::toNativeSeparators(link),
                               QDir::toNativeSeparators(outside)}) == 0 &&
            QFileInfo(link).isJunction();
        check(outsideWritten && victimWritten && madeLink,
              "★ ZAN4 前提：真造出一根 junction（mklink /J）");
        if (madeLink) {
            check(removeTreeWithoutFollowingLinks(victim) && !QDir(victim).exists(),
                  "★★ ZAN4 这一棵删掉了（链接本身也算删掉了）");
            check(QFile::exists(outside + QStringLiteral("/别人的存档.dat")) &&
                      QDir(outside).exists(),
                  "★★ ZAN4 链接那一头**一个字节都不动** —— 删实例不许牵连挂在外面的存档/"
                  "网盘目录（`QDir::removeRecursively()` 会跟进去）");
        }
        QDir(outside).removeRecursively();
    }

    // ==================================================================
    // ZAO. 用户点「删除」走的那一条：移进回收站（不是永久删除）
    // ==================================================================
    section("ZAO. 删除走回收站（moveToRecycleBin）：过得去、找不到就失败、链接不追");

    // ---------- ZAO1. 一件普通文件 ----------
    {
        const QString path = temp.filePath(QStringLiteral("回收站-文件.txt"));
        const bool written = writeBytesAt(path, QByteArrayLiteral("recycle me"));
        QString problem = QStringLiteral("还没开始");
        const bool moved = written && moveToRecycleBin(path, &problem);
        check(moved && !QFile::exists(path),
              "★★ ZAO1 单件文件移进回收站：调用成功，盘上那一件已经不在",
              problem);
        check(problem.isEmpty(), "★ ZAO1 成功时不带错误话术", problem);
    }

    // ---------- ZAO2. 一整棵目录（中间躺着一件只读文件）----------
    {
        const QString root = temp.filePath(QStringLiteral("回收站-实例"));
        const QString nested = root + QStringLiteral("/mods/子目录");
        const bool made = QDir().mkpath(nested);
        const bool wrote = writeBytesAt(nested + QStringLiteral("/只读.jar"),
                                        QByteArrayLiteral("ro"));
        QFile::setPermissions(nested + QStringLiteral("/只读.jar"),
                              QFileDevice::ReadOwner | QFileDevice::ReadUser);
        QString problem;
        const bool moved = made && wrote && moveToRecycleBin(root, &problem);
        check(moved && !QDir(root).exists(),
              "★★ ZAO2 整棵目录（含只读文件）一起进回收站 —— 盘上那个目录不见了",
              QStringLiteral("前提=%1 错误=%2").arg(made && wrote).arg(problem));
    }

    // ---------- ZAO2b. 只读的单个文件 ----------
    {
        const QString path = temp.filePath(QStringLiteral("回收站-只读文件.txt"));
        const bool wrote = writeBytesAt(path, QByteArrayLiteral("ro-file"));
        const bool marked =
            wrote && QFile::setPermissions(path, QFileDevice::ReadOwner | QFileDevice::ReadUser);
        const DWORD attrs = GetFileAttributesW(reinterpret_cast<LPCWSTR>(path.utf16()));
        const bool isReadOnly =
            attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_READONLY) != 0;
        check(wrote && marked && isReadOnly,
              "★ ZAO2b 前提：只读单文件落盘并带 FILE_ATTRIBUTE_READONLY");
        QString problem;
        const bool moved = wrote && isReadOnly && moveToRecycleBin(path, &problem);
        check(moved && !QFileInfo::exists(path),
              "★★ ZAO2b 只读的单个文件移进回收站：调用成功，盘上已不在",
              problem);
        check(problem.isEmpty(), "★ ZAO2b 成功时不带错误话术", problem);
    }

    // ---------- ZAO2c. 只读的根目录（目录自身带 FILE_ATTRIBUTE_READONLY）----------
    {
        const QString root = temp.filePath(QStringLiteral("回收站-只读根目录"));
        const QString child = root + QStringLiteral("/里面.txt");
        const bool made = QDir().mkpath(root);
        const bool wrote = made && writeBytesAt(child, QByteArrayLiteral("inside"));
        const LPCWSTR wideRoot = reinterpret_cast<LPCWSTR>(root.utf16());
        const DWORD beforeAttrs = GetFileAttributesW(wideRoot);
        const bool marked =
            wrote && beforeAttrs != INVALID_FILE_ATTRIBUTES &&
            SetFileAttributesW(wideRoot, beforeAttrs | FILE_ATTRIBUTE_READONLY) != 0;
        const DWORD afterAttrs = GetFileAttributesW(wideRoot);
        const bool isReadOnly =
            afterAttrs != INVALID_FILE_ATTRIBUTES && (afterAttrs & FILE_ATTRIBUTE_READONLY) != 0;
        check(made && wrote && marked && isReadOnly,
              "★ ZAO2c 前提：只读根目录自身带 FILE_ATTRIBUTE_READONLY");
        QString problem;
        const bool moved = made && wrote && isReadOnly && moveToRecycleBin(root, &problem);
        check(moved && !QDir(root).exists(),
              "★★ ZAO2c 只读的根目录（含内部文件）移进回收站：调用成功，盘上已不在",
              problem);
        check(problem.isEmpty(), "★ ZAO2c 成功时不带错误话术", problem);
    }

    // ---------- ZAO3. 本来就不在：算成功（和 removeTree 同一条约定）----------
    {
        const QString gone = temp.filePath(QStringLiteral("压根没有/也没有.txt"));
        check(moveToRecycleBin(gone),
              "★ ZAO3 对一个本来就不存在的东西回 true —— 调用方问的是「它还在不在」");
    }

    // ---------- ZAO4. 树里那根 junction：先剥掉壳子，那一头一个字节都不动 ----------
    {
        const QString outside = temp.filePath(QStringLiteral("回收站-外面那一块盘"));
        const QString victim = temp.filePath(QStringLiteral("回收站-受害"));
        QDir().mkpath(outside);
        QDir().mkpath(victim);
        const bool outsideWritten =
            writeBytesAt(outside + QStringLiteral("/别人的存档.dat"), QByteArrayLiteral("别删我"));
        const bool victimWritten =
            writeBytesAt(victim + QStringLiteral("/自己的.txt"), QByteArrayLiteral("可以删"));
        const QString link = victim + QStringLiteral("/挂过来的目录");
        const bool madeLink =
            QProcess::execute(QStringLiteral("cmd"),
                              {QStringLiteral("/c"), QStringLiteral("mklink"), QStringLiteral("/J"),
                               QDir::toNativeSeparators(link),
                               QDir::toNativeSeparators(outside)}) == 0 &&
            QFileInfo(link).isJunction();
        check(outsideWritten && victimWritten && madeLink,
              "★ ZAO4 前提：真造出一根 junction（mklink /J）");
        if (madeLink) {
            QString problem;
            const bool moved = moveToRecycleBin(victim, &problem);
            check(moved && !QDir(victim).exists(),
                  "★★ ZAO4 这一棵进了回收站（盘上没了）", problem);
            check(QFile::exists(outside + QStringLiteral("/别人的存档.dat")) &&
                      QDir(outside).exists(),
                  "★★ ZAO4 链接那一头**一个字节都不动** —— 回收站那一趟不许顺着 junction "
                  "把别人那块盘上的东西搬走");
        }
        QDir(outside).removeRecursively();
    }

    // ---------- ZAO5. 一棵全是链接的壳子：只摘壳子（不进回收站也没有关系）----------
    {
        const QString outside = temp.filePath(QStringLiteral("回收站-链接目标"));
        QDir().mkpath(outside);
        const QString link = temp.filePath(QStringLiteral("回收站-链接本身"));
        const bool made = QProcess::execute(QStringLiteral("cmd"),
                                            {QStringLiteral("/c"), QStringLiteral("mklink"),
                                             QStringLiteral("/J"), QDir::toNativeSeparators(link),
                                             QDir::toNativeSeparators(outside)}) == 0
                          && QFileInfo(link).isJunction();
        check(made, "★ ZAO5 前提：真造出一根 junction");
        if (made) {
            check(moveToRecycleBin(link) && !QFileInfo(link).exists() && QDir(outside).exists(),
                  "★★ ZAO5 链接本身只摘壳子：链接没了、目标目录还在");
        }
        QDir(outside).removeRecursively();
    }

    // ---------- ZAO6. 树里有一件文件被别的进程占着（共享冲突）----------
    {
        // 这就是"游戏还开着去删世界/删实例"在本进程里的等价物（`QFile` 打不开这种锁，
        // 所以走 Win32 的 `FileShare = 0`）。要验的是：删不干净就**照实报失败**，
        // 不许回 true 让界面说"删掉了"。
        const QString victim = temp.filePath(QStringLiteral("回收站-被占用"));
        QDir().mkpath(victim);
        const bool wrote = writeBytesAt(victim + QStringLiteral("/可以删.txt"),
                                        QByteArrayLiteral("released")) &&
                           writeBytesAt(victim + QStringLiteral("/占着的.dat"),
                                        QByteArrayLiteral("held"));
        const QString heldPath = victim + QStringLiteral("/占着的.dat");
        const HANDLE held =
            wrote ? CreateFileW(reinterpret_cast<LPCWSTR>(heldPath.utf16()),
                                GENERIC_READ | GENERIC_WRITE, /*dwShareMode=*/0, nullptr,
                                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)
                  : INVALID_HANDLE_VALUE;
        check(wrote && held != INVALID_HANDLE_VALUE,
              "★ ZAO6 前提：树里那件文件被 Win32 拿住了（不共享读写删）");
        if (held != INVALID_HANDLE_VALUE) {
            QString problem;
            const bool moved = moveToRecycleBin(victim, &problem);
            check(!moved && !problem.isEmpty(),
                  "★★ ZAO6 被占着时整棵进不了回收站，而且回 false + 一句原因", problem);
            // 内容这一趟读不了（我们自己那个句柄就是不共享读的，这正是"游戏开着"的样子）：
            // 占着的时候只验"还在原处、大小没变"，等放开之后再逐字节比。
            check(QFileInfo::exists(heldPath) && QFileInfo(heldPath).size() == 4,
                  "★★★ ZAO6 被占着的那一件还在原处、大小没变",
                  QStringLiteral("目录还在=%1 条目=[%2]")
                      .arg(QDir(victim).exists())
                      .arg(QDir(victim).entryList(QDir::AllEntries | QDir::NoDotAndDotDot)
                               .join(QLatin1Char(','))));
            CloseHandle(held);
            check(readBytesAt(heldPath) == QByteArrayLiteral("held"),
                  "★★★ ZAO6 放开之后逐字节读回来还是原来那四个字节（失败那一趟没改写它）");
        }
        // 放开之后同一棵必须过得去：证明挡住它的确实是那把共享锁。
        {
            QString problem;
            const bool moved = moveToRecycleBin(victim, &problem);
            check(moved && !QDir(victim).exists(),
                  "★ ZAO6 放开之后那一棵照常进回收站", problem);
        }
    }

    // ---------- ZAO7. 那一件没有「写」权限（ACL 拒绝 WD/AD）：删除照样过得去 ----------
    {
        // 和 ZAO6 配成一对，钉住「删不掉 ≠ 权限不够」这个方向：`QFile::setPermissions()`
        // 表达不出 ACL，这里借 `icacls /deny …:(WD,AD)` 给当前用户挂一条拒绝项（拒绝项
        // 压过允许项，有没有管理员身份都绕不过去）。删除只需要 `DELETE`，不需要往那一件里写，
        // 所以这一棵**应该照常进回收站** —— 界面上那句「删不掉，多半是游戏占着」
        // 因此不该被"文件是只读的/目录不许写"带偏。
        const QString user = qEnvironmentVariable("USERNAME");
        const QString victim = temp.filePath(QStringLiteral("回收站-不许写"));
        QDir().mkpath(victim);
        const QString blocked = victim + QStringLiteral("/只读住的.dat");
        const QString sibling = victim + QStringLiteral("/旁边那件.txt");
        const bool wrote = writeBytesAt(blocked, QByteArrayLiteral("keep")) &&
                           writeBytesAt(sibling, QByteArrayLiteral("also"));
        const auto icacls = [](const QStringList &args) {
            return QProcess::execute(QStringLiteral("cmd"),
                                     QStringList{QStringLiteral("/c"), QStringLiteral("icacls")} +
                                         args) == 0;
        };
        const QString nativeBlocked = QDir::toNativeSeparators(blocked);
        const bool denied = wrote && !user.isEmpty() &&
                            icacls({nativeBlocked, QStringLiteral("/deny"),
                                    user + QStringLiteral(":(WD,AD)")});
        check(wrote && denied, "★ ZAO7 前提：给那一件挂了拒绝写的 ACL（icacls /deny WD,AD）",
              QStringLiteral("写=%1 挂上=%2 用户=%3").arg(wrote).arg(denied).arg(user));
        if (denied) {
            // 前提：这一条拒绝项真的挡住了"往它里面写"（挡不住的话下面那一条就等于没验）。
            QFile probe(blocked);
            const bool canOpenForWrite = probe.open(QIODevice::WriteOnly | QIODevice::Append);
            if (canOpenForWrite) {
                probe.close();
            }
            check(!canOpenForWrite, "★ ZAO7 前提：那一条拒绝项真的挡得住写入（打不开写句柄）");
            QString problem;
            const bool moved = moveToRecycleBin(victim, &problem);
            check(moved && !QDir(victim).exists(),
                  "★★ ZAO7 没有写权限不妨碍删除：整棵照常进回收站（删除只需要 DELETE）",
                  problem);
            // 收尾：拒绝项跟着那一件进了回收站，原路径已经不存在；万一没进去，
            // 也要把它摘掉，别把临时目录留给下一轮。
            icacls({nativeBlocked, QStringLiteral("/remove:d"), user});
        }
    }

    // ---------- ZAP. ACL 真的拒绝删除：说的是「权限」，而且动手之前就停 ----------
    {
        // ZAO7 钉住的是「没有写权限 ≠ 删不掉」；这一节钉另一头：**真没有删除权限**时
        // 必须如实报「权限不允许」，而且要在动任何东西之前停下。
        //
        // 夹具为什么要挂两条拒绝项：Windows 判一项能不能删，是「自己身上有 DELETE」**或**
        // 「所在目录有 FILE_DELETE_CHILD」二者其一。只给那一项挂 `(DE)` 挡不住 —— 父目录
        // 那条 DC 还在，实测 `Remove-Item` 照样删得掉（文件没了、只报目录那句拒绝）。
        // 所以父目录也得挂一条 `(DC)`。
        const QString user = qEnvironmentVariable("USERNAME");
        const auto icacls = [](const QStringList &args) {
            return QProcess::execute(QStringLiteral("cmd"),
                                     QStringList{QStringLiteral("/c"), QStringLiteral("icacls")} +
                                         args) == 0;
        };

        // ZAP1. 一整个目录（里面还躺着一件文件）。
        {
            const QString parent = temp.filePath(QStringLiteral("回收站-权限-父"));
            const QString victim = parent + QStringLiteral("/不许删");
            const QString child = victim + QStringLiteral("/里面那件.txt");
            const bool wrote =
                QDir().mkpath(victim) && writeBytesAt(child, QByteArrayLiteral("keep"));
            const QString nativeVictim = QDir::toNativeSeparators(victim);
            const QString nativeParent = QDir::toNativeSeparators(parent);
            const bool denied = wrote && !user.isEmpty() &&
                                icacls({nativeVictim, QStringLiteral("/deny"),
                                        user + QStringLiteral(":(DE)")}) &&
                                icacls({nativeParent, QStringLiteral("/deny"),
                                        user + QStringLiteral(":(DC)")});
            check(wrote && denied,
                  "★ ZAP1 前提：那一项挂拒绝删除、所在目录挂拒绝删子项（icacls /deny DE + DC）",
                  QStringLiteral("写=%1 挂上=%2 用户=%3").arg(wrote).arg(denied).arg(user));
            if (denied) {
                QString problem;
                const bool moved = moveToRecycleBin(victim, &problem);
                // 这一条分得出两种原因才值钱：说「权限」、不说「被占着」。
                check(!moved && problem.contains(QStringLiteral("权限")) &&
                          !problem.contains(QStringLiteral("占着")),
                      "★★ ZAP1 没有删除权限时回 false，说的是「权限」而不是「被占着」", problem);
                check(problem.contains(nativeVictim),
                      "★★ ZAP1 那句话里带着是哪一件", problem);
                // 预检的意义就在这一条：让 IFileOperation 自己撞上去的话，子树里删得动的
                // 那些会先进回收站、最后才在目录那一层失败 —— 这里要求一件都没少。
                check(QFileInfo::exists(child) && readBytesAt(child) == QByteArrayLiteral("keep"),
                      "★★★ ZAP1 一个字节都没动：里面那件还在原处、内容没变",
                      QFileInfo::exists(child) ? QString::fromLatin1(readBytesAt(child))
                                               : QStringLiteral("<里面那件不见了>"));
                // 收尾：两条拒绝项都摘掉；之后同一项必须过得去 —— 证明挡住它的确实是 ACL。
                icacls({nativeVictim, QStringLiteral("/remove:d"), user});
                icacls({nativeParent, QStringLiteral("/remove:d"), user});
                QString afterProblem;
                const bool movedAfter = moveToRecycleBin(victim, &afterProblem);
                check(movedAfter && !QFileInfo::exists(victim),
                      "★★ ZAP1 摘掉拒绝项之后同一项照常进回收站（挡住它的确实是那条 ACL）",
                      afterProblem);
            } else {
                icacls({nativeVictim, QStringLiteral("/remove:d"), user});
                icacls({nativeParent, QStringLiteral("/remove:d"), user});
            }
        }

        // ZAP2. 单件文件（父目录挂拒绝删子项、文件本身挂拒绝删除）。
        {
            const QString parent = temp.filePath(QStringLiteral("回收站-权限-文件父"));
            const QString victim = parent + QStringLiteral("/不许删.dat");
            const bool wrote =
                QDir().mkpath(parent) && writeBytesAt(victim, QByteArrayLiteral("keep"));
            const QString nativeVictim = QDir::toNativeSeparators(victim);
            const QString nativeParent = QDir::toNativeSeparators(parent);
            const bool denied = wrote && !user.isEmpty() &&
                                icacls({nativeVictim, QStringLiteral("/deny"),
                                        user + QStringLiteral(":(DE)")}) &&
                                icacls({nativeParent, QStringLiteral("/deny"),
                                        user + QStringLiteral(":(DC)")});
            check(wrote && denied, "★ ZAP2 前提：单件文件那一对拒绝项挂上了",
                  QStringLiteral("写=%1 挂上=%2 用户=%3").arg(wrote).arg(denied).arg(user));
            if (denied) {
                QString problem;
                const bool moved = moveToRecycleBin(victim, &problem);
                check(!moved && problem.contains(QStringLiteral("权限")),
                      "★★ ZAP2 单件文件没有删除权限时回 false + 说的是「权限」", problem);
                check(readBytesAt(victim) == QByteArrayLiteral("keep"),
                      "★★★ ZAP2 那一件还在原处、内容没变",
                      QString::fromLatin1(readBytesAt(victim)));
                icacls({nativeVictim, QStringLiteral("/remove:d"), user});
                icacls({nativeParent, QStringLiteral("/remove:d"), user});
                QString afterProblem;
                const bool movedAfter = moveToRecycleBin(victim, &afterProblem);
                check(movedAfter && !QFileInfo::exists(victim),
                      "★★ ZAP2 摘掉拒绝项之后同一件照常进回收站", afterProblem);
            } else {
                icacls({nativeVictim, QStringLiteral("/remove:d"), user});
                icacls({nativeParent, QStringLiteral("/remove:d"), user});
            }
        }
    }
}

#elif defined(Q_OS_LINUX)

#include <QScopeGuard>

void runFolderRemovalTests() {
    QTemporaryDir fixture;
    check(fixture.isValid(), "Linux 回收站和链接测试使用独立目录");
    if (!fixture.isValid()) return;

    const QByteArray oldDataHome = qgetenv("XDG_DATA_HOME");
    const auto restoreDataHome = qScopeGuard([&] {
        if (oldDataHome.isNull()) qunsetenv("XDG_DATA_HOME");
        else qputenv("XDG_DATA_HOME", oldDataHome);
    });
    const QString dataHome = fixture.filePath(QStringLiteral("data"));
    QDir().mkpath(dataHome);
    qputenv("XDG_DATA_HOME", QFile::encodeName(dataHome));

    const QString target = fixture.filePath(QStringLiteral("中文 模组.jar"));
    const QByteArray content("test payload");
    writeFileAt(target, content);
    QString problem;
    const bool moved = moveToRecycleBin(target, &problem);
    QFile trashed(QDir(dataHome).filePath(QStringLiteral("Trash/files/中文 模组.jar")));
    check(moved && !QFileInfo::exists(target) && trashed.open(QIODevice::ReadOnly)
              && trashed.readAll() == content,
          "Linux 将文件移入隔离回收站且内容可读", problem);

    const QString outside = fixture.filePath(QStringLiteral("outside"));
    const QString marker = outside + QStringLiteral("/keep.txt");
    writeFileAt(marker, content);
    const QString firstLink = fixture.filePath(QStringLiteral("trash-link"));
    const QString secondLink = fixture.filePath(QStringLiteral("remove-link"));
    const bool linked = QFile::link(outside, firstLink) && QFile::link(outside, secondLink);
    check(linked && moveToRecycleBin(firstLink) && removeTreeWithoutFollowingLinks(secondLink)
              && !QFileInfo(firstLink).isSymLink() && !QFileInfo(secondLink).isSymLink()
              && QFileInfo(marker).isFile(),
          "Linux 删除目录链接时保留链接目标");
}

#else

void runFolderRemovalTests() {}

#endif
