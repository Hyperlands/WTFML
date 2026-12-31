/**
 * @file UpdateInstall.hpp
 * @brief 更新的落盘部分：记录文件、自检、退出时替换、新版没起来时换回。
 *
 * 全部状态都在 `<启动器目录>/update/state.json`，只由主线程读写。
 */
#pragma once

#include <QString>
#include <QStringList>

#include <functional>
#include <memory>

class QLockFile;

namespace Update {

struct Paths {
    QString exe;  ///< 玩家现在用的那个程序，替换后仍叫这个名字
    QString dir;  ///< `<启动器目录>/update`

    QString staged() const { return dir + QStringLiteral("/staged.exe"); }
    QString state() const { return dir + QStringLiteral("/state.json"); }
    QString lock() const { return dir + QStringLiteral("/update.lock"); }
    QString previous() const { return exe + QStringLiteral(".old"); }  ///< 换下来的旧版
    QString broken() const { return exe + QStringLiteral(".bad"); }    ///< 换回时挪开的新版

    /// 本进程自己的那一份。要求 QCoreApplication 已建好。
    static Paths current();
};

struct State {
    // 已下好并通过自检、等退出时替换的那一版。
    QString stagedVersion;
    QString stagedTag;
    QString stagedSha256;
    // 已经换上、还没确认能起来的那一版，以及它已经启动过几次。
    QString pendingVersion;
    int attempts = 0;
    // 上一次换回的版本，提示过一次就清掉。
    QString rolledBack;
    // 自检没过或起不来的版本，不再自动安装。
    QStringList badVersions;
    // `.old` / `.bad` 还没删掉。只有这一位为真才去删，免得误删玩家自己放的同名文件。
    bool cleanup = false;
};

State loadState(const Paths &paths);
bool saveState(const Paths &paths, const State &state);

/// 小写十六进制；读不了回空串。
QString fileSha256(const QString &path, const std::function<bool()> &cancelled = {});

enum class SelfCheckResult { Passed, Failed, Cancelled };
inline constexpr char kSelfCheckArgument[] = "--update-self-check";
/// 后台跑一次 @p exe 的自检：30 秒内退出 0 且打印的版本等于 @p version 才算过。
SelfCheckResult runSelfCheck(const QString &exe, const QString &version, const std::function<bool()> &cancelled,
                             int timeoutMs = 30000);

/// 把暂存的新版换到 paths.exe，旧的留作 `.old`，并记下待确认。任何一步失败都恢复原样、回假。
bool applyStaged(const Paths &paths, const QString &currentVersion);

/// 退出时要做什么。LauncherUpdater 写，main() 在主窗口析构之后读。
struct ExitPlan {
    bool install = false;
    bool restart = false;
};
ExitPlan &exitPlan();

/**
 * 启动时核对上一次更新。
 *
 * 正常从 main() 返回时析构会撤销这一次计数，所以只有崩溃、被强行结束才算「没起来」。
 * 待确认期间握着 update.lock：玩家连点两下启动时，后一份不会把前一份误判成没起来。
 */
class StartupCheck {
public:
    StartupCheck(Paths paths, QString currentVersion);
    ~StartupCheck();
    StartupCheck(const StartupCheck &) = delete;
    StartupCheck &operator=(const StartupCheck &) = delete;

    /// 真 = 已换回旧版，调用方应当启动 paths.exe 并退出。
    bool rollBackIfNeeded();
    /// 主窗口已经正常显示一段时间：清掉待确认标记，删除旧版。
    void confirm();

private:
    void removeLeftovers(State *state);

    Paths m_paths;
    QString m_currentVersion;
    std::unique_ptr<QLockFile> m_lock;
    bool m_pending = false;
};

}  // namespace Update
