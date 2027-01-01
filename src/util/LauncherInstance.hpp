#pragma once

/**
 * @file LauncherInstance.hpp
 * @brief 启动器实例之间的本地通道：第二份进程被目录锁挡住时，请持有锁的那一份把界面摆出来。
 *
 * 【为什么要有它】
 *
 * 目录锁（`util/DirectorySessionLock.hpp`）保证同一个数据目录只跑一份启动器，锁持有到进程退出。
 * 主窗口关掉、只剩游戏日志窗时进程**不退出**（日志窗还要接着收游戏的输出），锁也就一直握着；
 * 这时用户再双击启动器，新进程取不到锁，只能停在「启动器已在运行或目录不可用」那一屏 ——
 * 而那一屏给的两条出路在这个状态下都走不通（托盘被收起来了；Windows 上活进程握着的锁文件
 * 删不掉）。这条通道让新进程**把那一扇已经关掉的界面叫回来**，然后自己退出。
 *
 * 【通道长什么样】
 *
 * 一把锁一个端点：`wtfml-launcher-v1-<keyFor(root)>`（和服务端后台会话那条 `wtfml-server-v1-…`
 * 同一个拼法、同样只给当前用户连）。持锁的那一份在每把锁上各起一个 `QLocalServer`；
 * 被挡住的那一份按**挡住它的那把锁**去连。
 *
 * 线上只认一个动作：`{"action":"show"}`（可带 `file`，把关联文件转交给那一扇窗口）。
 * 应答一行 `{"type":"shown"}`。**没有**第二个动作 —— 通道对面是本机另一个进程，
 * 任何"替我改点什么"的命令都不该从这条线进来。
 *
 * 【连不上就照旧拒开】
 *
 * 对方没起通道（旧版本）、主线程卡死（连得上但不答话）、或者锁是上次崩溃留下的：
 * `requestShow()` 回 false，调用方照旧摆拒开提示。锁本身一个字节都不放松。
 */

#include <QString>
#include <QStringList>

#include <functional>

namespace LauncherInstance {

/// 某个数据目录那把锁现在是谁在拿。**只读**（读临时目录里那一份锁文件，不取锁）。
struct Owner {
    /// 锁文件里记着的进程号。读不到 = 0。
    qint64 pid = 0;
    /// 锁文件读得到、里面确实写着进程号。
    bool known = false;
    /// 那个进程现在还在吗（`known` 为假时没有意义）。判据和 Qt 自己那道一样：进程号还在、
    /// 且进程名和锁文件里记着的对得上（进程号被别的程序复用算陈旧锁）。打不开那个进程
    /// （权限不够）或读不到名字时按"还在"算 —— 宁可多拒开一次，也不让人去删一个可能还活着的
    /// 进程的锁。
    bool alive = false;
};

/// @p root 那把锁的持有者（见 `Owner`）。
Owner lockOwner(const QString &root);

/// @p root 那把锁对应的端点名（同一个数据目录 = 同一条通道）。
QString endpointFor(const QString &root);

/// 在本进程里为 @p roots 各起一条通道。收到「把窗口摆出来」时调 @p onShow
/// （参数是对方转过来的关联文件路径，可为空串）。
///
/// 至少起成功一条回 true。端点被别的进程占着（理论上不会：那条锁就在我们手里）时只记一句
/// 警告、跳过那一条。监听对象挂在 `QCoreApplication` 上，随进程退出。
///
/// **同一个端点只起一次**：本进程里已经起过的那一条直接跳过并算成功。启动时对三把锁各起
/// 一条；之后切换游戏文件夹会再握上一把新锁，那一趟要再调一次（见
/// `ConnectionsController` 里 `currentFolderChanged` 那一段）。**只在握着那把锁的进程里起**
/// —— 没握锁却应答转交，等于替别人的锁做了主。
bool listen(const QStringList &roots, std::function<void(const QString &file)> onShow);

/// 真正退出前停止应答。目录锁仍然持有到收尾工作全部完成。
void stopListening();

/// 请持有 @p root 那把锁的那一份把界面摆出来。
///
/// @param file 要转交给对方的关联文件（没有就传空串）。
/// @param ownerPid Windows 上要获得前台权限的持锁进程；0 表示不转交。
/// @param timeoutMs 每趟尝试中连接、写入与应答共用的等待时间。
/// @param attempts 连不上或没应答时重试几趟（对方可能正卡在启动半路，通道还没起来）。
/// @return 对方答上来了（真的会把窗口摆出来）回 true；连不上、答不上都回 false。
bool requestShow(const QString &root, const QString &file, qint64 ownerPid = 0,
                 int timeoutMs = 400, int attempts = 3);

} // namespace LauncherInstance
