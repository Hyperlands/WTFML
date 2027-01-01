/**
 * @file GlobalJavaSettings.cpp
 * @brief 实现 Java 路径、版本选择、内存与运行时检测设置。
 * @note 持久化键和内存自动分配规则见 .hpp。
 */
#include "GlobalJavaSettings.hpp"
#include "JavaPathRules.hpp"
#include "net/DownloadRequest.hpp"
#include "util/RegionPolicy.hpp"
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QTemporaryDir>
#include <QSysInfo>
#include <QTimer>

#include <QMutex>
#include <QMutexLocker>
#include <QCryptographicHash>
#include <QDir>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QPair>
#include <QJsonObject>
#include <QJsonValue>
#include <QNetworkReply>
#include <QSaveFile>
#include <QTimer>
#include "util/PowerShell.hpp"
#include <QProcess>
#include <QRegularExpression>
#include <QRegularExpressionMatch>
#include <QSet>
#include <QSettings>
#include <QStandardPaths>
#include <QTemporaryFile>
#include <QThread>
#include <QUuid>
#include <utility>

#include "../net/ControlGet.hpp"
#include "../manage/InstanceFiles.hpp"
#include "../util/AppPaths.hpp"
#include "../util/MemoryBudget.hpp"
#include "../util/SettingsSyncRetry.hpp"
#include "../util/WriteDirectoryGuard.hpp"
#include "../util/ZipUtil.hpp"

namespace {
using JavaPathRules::javaExecutablePath;
using JavaPathRules::kJavaBin;
using JavaPathRules::kJavaExe;

static constexpr const char kAddedPaths[] = "Java/AddedPaths";

static constexpr const char kJavaPath[] = "Java/Path";
static constexpr const char kXmx[] = "Java/Xmx";
static constexpr const char kXms[] = "Java/Xms";
static constexpr const char kExtraArgs[] = "Java/ExtraArgs";
/// 设置界面「Java 版本」那一项：true = 自动（按版本要求挑），false = 手动钉死。
static constexpr const char kAutoSelect[] = "Java/AutoSelect";
/// 「内存分配」是不是自动档（按系统内存算）。老配置没有这个键，见 load() 的处理。
static constexpr const char kMemoryAuto[] = "Java/MemoryAuto";
/// 上次开启自动分配之前的那一对手动值（切回手动档时恢复它们）。
static constexpr const char kManualXmx[] = "Java/ManualXmx";
static constexpr const char kManualXms[] = "Java/ManualXms";
/// 实例指定的 Java 与版本要求不符时要不要提醒。老配置没有这个键 = 提醒（默认值）。
static constexpr const char kWarnVersionMismatch[] = "Java/WarnVersionMismatch";
/// 垃圾回收器档位；老配置没有这个键时走默认的 g1。
static constexpr const char kGcMode[] = "Java/GcMode";
/// Java 管理的下载来源；老配置没有这个键时走 Adoptium。
static constexpr const char kDownloadSource[] = "Java/DownloadSource";
/// 额外的 Java 扫描目录列表。
static constexpr const char kScanDirs[] = "Java/ScanDirs";

/// 内置默认内存（构造函数里的初值）。自动档算不出结果时的兜底值也是它，
/// load() 判断"用户自己调过没有"时还是拿它当基准 —— 一共就这一处定义。
/// NOTE: 值本身放在 `GlobalJavaSettings::defaultXmxMb()` 里，夹具与“缺省值是多少”
/// 的问答共用那一份，别再写第二个 4096。
static constexpr int kBuiltinXmxMb = GlobalJavaSettings::defaultXmxMb();
static constexpr int kBuiltinXmsMb = 1024;

/// 自动档的取值范围与步长。
///
/// 步长和界面那两个数字框**是**一份：MainWindowUI::memoryStepMb() 也是 256（数字框里的值
/// 必须是它的整数倍，否则用户会看到一个 3071）。
/// 启动器自行估算的目标最多 12 GiB。作者声明的整合包目标使用独立上限。
static constexpr int kAutoXmxMinMb = 1024;
static constexpr int kAutoXmxMaxMb = 12288;
static constexpr int kAutoXmsMinMb = 512;
static constexpr int kAutoXmsMaxMb = 8192;
static constexpr int kAutoStepMb = 256;

// 大包的默认目标来自客户端整合包样本，拟合和取整过程见 docs/dev/PERFORMANCE.md。
static constexpr int kLargePackModCount = 128;
static constexpr int kPackFitInterceptMb = 3840;
static constexpr int kPackFitMbPerMod = 10;

/// 向下取整到步长的整数倍。
int roundDownToStep(qint64 valueMb) {
    return static_cast<int>(valueMb / kAutoStepMb * kAutoStepMb);
}

/// 这个文件看起来像不像本平台能跑的可执行映像：Windows 看 PE 头，Linux 看 ELF 头。
///
/// NOTE: 上游的 PE 预检原本无条件调用，Linux 上会把每份 `bin/java` 都判成"不是映像"，
/// 于是所有运行时都验证不过。这里按平台分派，Linux 用同一眼读 ELF 魔数。
bool looksLikeExecutableImage(const QString &path) {
#ifdef Q_OS_WIN
    return GlobalJavaSettings::looksLikeWindowsExecutableImage(path);
#else
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return false;
    const QByteArray magic = file.read(5);
    // 0x7F 'E' 'L' 'F' 之后再一个 1（32 位）或 2（64 位）。
    return magic.size() == 5 && magic.at(0) == '\x7f' && magic.mid(1, 3) == QByteArrayLiteral("ELF") &&
           (magic.at(4) == '\x01' || magic.at(4) == '\x02');
#endif
}

QString normalizeJavaDownloadSource(const QString &source) {
    const QString key = source.trimmed().toLower();
    if (key == QLatin1String("zulu") || key == QLatin1String("graalvm-ce") ||
        key == QLatin1String("graalvm-ee")) {
        return key;
    }
    return QStringLiteral("adoptium");
}

bool runProcess(const QString &program, const QStringList &arguments, QString *stdOut = nullptr,
                QString *stdErr = nullptr, int timeoutMs = 5000) {
    QProcess process;
    process.start(program, arguments);
    if (!process.waitForFinished(timeoutMs)) {
        // **超时必须收尸**。这里以前直接 `return false`，于是那个 QProcess（栈对象）析构时
        // 子进程还活着 —— Qt 会打 `QProcess: Destroyed while process (...) is still running.`
        // 并把进程留在系统里：CI 上探到两个 JDK，卡住的 `java.exe` 越积越多（作业末尾还得
        // `Terminate orphan process`），下一轮 `java -version` 更慢，恶性循环。
        // 本函数只用来问"这一份 Java 是什么版本"，超时就说明它答不上来 —— 杀掉是正确语义。
        process.kill();
        process.waitForFinished(2000);
        return false;
    }

    // NOTE: 这里刻意用 fromLocal8Bit、**不改成 fromUtf8**。
    // 走这条路的两种调用（java -version、PowerShell）都不受 -Dstdout.encoding 约束
    // —— 那个属性是 JVM 的参数，PowerShell 不是 JVM、不认它。跟着改才是引入乱码。
    if (stdOut) {
        *stdOut = QString::fromLocal8Bit(process.readAllStandardOutput());
    }
    if (stdErr) {
        *stdErr = QString::fromLocal8Bit(process.readAllStandardError());
    }
    // NOTE: 退出码也要看。只看 exitStatus 的话，PowerShell 自己正常退出、但它那条命令
    // 失败（exitCode != 0，比如 Expand-Archive 解不开那个 zip）会被当成功 ——
    // 调用方接着去找 java.exe，找不到，报出来的是"找不到也下载不到 Java"，
    // 而真正的原因（解压失败）一个字都看不见。
    // `java -version` 成功时退出码是 0，另一个调用方不受影响。
    return process.exitStatus() == QProcess::NormalExit && process.exitCode() == 0;
}

/// 进程内**尝试**起过多少次 `java -version`。只增不减，跨调用累计；
/// 扫描拿差值当诊断（日志里那"起进程 N 次"），验证工程拿差值断言"读得到 release 就不起进程"。
std::atomic<qint64> g_javaVersionSpawnAttempts{0};

/// `runProcess()` 超时之后那条 `kill()` + `waitForFinished(2000)` 的时间（收尸）。
/// 它是"问一次版本"可能花掉的时间的一部分，所以下面那道 deadline 要把它算进去。
static constexpr int kProcessReapMs = 2000;

#ifdef Q_OS_WIN
// Oracle 在系统公共目录放的是转发程序，和 JDK/bin/java.exe 是不同文件。
// 只认安装器的入口，不把项目自带的同名目录当成转发程序。
bool isOracleJavaPath(const QString &path) {
    const QString exe = QDir::fromNativeSeparators(path);
    static const QRegularExpression suffix(
        QStringLiteral("/Oracle/Java/javapath(?:_target_[0-9]+)?/java\\.exe$"),
        QRegularExpression::CaseInsensitiveOption);
    const auto match = suffix.match(exe);
    if (!match.hasMatch()) return false;
    for (const char *key : {"CommonProgramFiles", "CommonProgramFiles(x86)", "CommonProgramW6432"}) {
        const QString base = qEnvironmentVariable(key);
        const QString normalized = QDir::cleanPath(QDir::fromNativeSeparators(base));
        if (!base.isEmpty() && exe.left(match.capturedStart()).compare(normalized, Qt::CaseInsensitive) == 0)
            return true;
    }
    return false;
}
#endif

// Qt 的 canonicalFilePath 在 Windows 上会留下中间目录联接。
// 仅在已经找到 java.exe 时解析，不给每个遍历过的目录增加句柄查询。
QString javaFileKey(const QString &path) {
#ifdef Q_OS_WIN
    return InstanceFiles::canonicalPath(path).toCaseFolded();
#else
    return QFileInfo(path).canonicalFilePath();
#endif
}

/// 真的起一次 `java -version`（默认的探针）。只在 runVersionProbeWithDeadline 那条线程上跑。
bool runJavaVersionProcess(const QString &exe, QString *versionOutput, int timeoutMs) {
    QString stderrOutput;
    QStringList arguments{QStringLiteral("-version")};
#ifdef Q_OS_WIN
    // 沿用版本探针和它的截止，不再额外启动一次 JVM。
    if (isOracleJavaPath(exe)) arguments.prepend(QStringLiteral("-XshowSettings:properties"));
#endif
    if (!runProcess(exe, arguments, nullptr, &stderrOutput, timeoutMs)) {
        return false;
    }
    if (versionOutput != nullptr) {
        *versionOutput = stderrOutput;
    }
    return true;
}

/**
 * @brief "起进程问版本"那一趟的载体：一条自己的 `QThread`。
 *
 * 用 `QThread` 而不是 `std::thread`：非 QThread 的线程调了 QtCore 之后，退出时 Qt 收尾
 * 收养出来的 QThreadData 会解空 TLS —— 验证工程 2026-10 在 core / verify 上就是这么崩的
 * （见 docs/dev/TESTING.md「历史崩溃复核」第一行，最小复现在
 * `build/tools/crashdump/repro-adopted-thread/`）。
 */
class VersionProbeThread : public QThread {
public:
    VersionProbeThread(const GlobalJavaSettings::JavaVersionVerify &verify, const QString &exe,
                       int timeoutMs)
        : m_verify(verify), m_exe(exe), m_timeoutMs(timeoutMs) {}

    /// `run()` 结束之后才可读：这一次它答了没有。
    bool answered = false;
    /// `run()` 结束之后才可读：它说的原话（`java -version` 写的是 stderr）。
    QString version;

protected:
    void run() override {
        try {
            answered = m_verify ? m_verify(m_exe, &version, m_timeoutMs)
                                : runJavaVersionProcess(m_exe, &version, m_timeoutMs);
        } catch (...) {
            // 探针里抛出来的东西不许把整趟扫描带走（验证工程的假探针也走这条路）。
            answered = false;
        }
    }

private:
    GlobalJavaSettings::JavaVersionVerify m_verify;
    QString m_exe;
    int m_timeoutMs;
};

/**
 * @brief 在一条**临时线程**上跑"起进程问版本"那一趟，调用线程最多等 `timeoutMs + 收尸时间`。
 *
 * 为什么要另起一条线程：`QProcess::start()` 里那条 `CreateProcess` **没有超时参数**
 * （Qt 6 的 `QProcessPrivate::start()` 直接在同一条线程上调 `CreateProcess`）。对一份坏掉的
 * 映像它的行为跟着机器走 —— 本机立刻返回 ERROR_EXE_MACHINE_TYPE_MISMATCH（0 ms，
 * `waitForFinished` 一次都没轮到），而 CI 的 Windows Server 上同一段再没出过一行输出，
 * 直到阶段的 900 s 上限把进程杀掉（2026-12-05 ci-core：`=== N. Program Files 兜底扫描 ===`
 * 之后就是最后一行）。那条路上能无限期等下去的就只有 `start()`，所以写在它**之后**的超时
 * 全都来不及，只能把整趟挪到别的线程上，自己等自己的时限。
 *
 * 等不到时**不**去打断那条线程（`CreateProcess` 没法从外面叫停），也**不删**它
 * （QThread 析构时线程还在跑会直接判死）；它随进程退出一起收，这一次的答案按"认不出来"
 * 算 —— 这与"它答不上来"在调用方是同一种结果。
 *
 * @param verify 探针（空 = 真的起一次 `java -version`）。
 * @param exe 要问的那份 java.exe。
 * @param versionOutput 非空时接它说的原话。
 * @param timeoutMs 起进程那一趟自己的超时（`QProcess::waitForFinished` 用的就是它）。
 * @return 拿到了答复返回 true。
 */
bool runVersionProbeWithDeadline(const GlobalJavaSettings::JavaVersionVerify &verify,
                                 const QString &exe, QString *versionOutput, int timeoutMs) {
    // 故意不给它 parent：它可能一辈子跑不完，不能跟着谁一起被析构。
    auto *worker = new VersionProbeThread(verify, exe, timeoutMs);
    worker->start();
    const auto deadline = static_cast<unsigned long>(qMax(0, timeoutMs) + kProcessReapMs);
    if (!worker->wait(deadline)) {
        return false;  // 挂住了：这条线程留在这儿，本次按"认不出来"算
    }
    const bool answered = worker->answered;
    if (answered && versionOutput != nullptr) {
        *versionOutput = worker->version;
    }
    delete worker;  // wait() 已经等到头，这时删不会撞上"线程还在跑"
    return answered;
}

bool verifyJavaExecutable(const QString &path, QString *versionOut = nullptr,
                          int timeoutMs = 5000,
                          const GlobalJavaSettings::JavaVersionVerify &verify = {}) {
    if (path.isEmpty()) {
        return false;
    }

    const QString execPath = javaExecutablePath(path);

    if (!QFileInfo(execPath).exists()) {
        return false;
    }

    // 先看一眼文件头，不是可执行映像就别交给系统去试：它在那种文件上的表现跟着机器走
    // （本机立刻失败、CI 上挂住），而"一份坏掉的 java"在玩家机器上同样存在。
    // 这一眼读两小段头，比让系统去试一趟便宜，也不会把界面拖住。
    if (!looksLikeExecutableImage(execPath)) {
        qWarning().noquote() << "不是有效的可执行文件，不起进程：" << execPath;  // i18n-ignore
        return false;
    }

    QString stderrOutput;
    // 计时单位是"尝试"：起不来也算一次（那种情况反映在验证耗时里，不是没花钱）。
    // 不是 PE 的那一份在上一句就返回了：它连"尝试"都没发生，不该记进这个数。
    g_javaVersionSpawnAttempts.fetch_add(1, std::memory_order_relaxed);
    const GlobalJavaSettings::JavaVersionVerify &probe = verify ? verify : runJavaVersionProcess;
    if (!runVersionProbeWithDeadline(probe, execPath, &stderrOutput, timeoutMs)) {
        return false;
    }

    if (stderrOutput.contains("version")) {
        if (versionOut) {
            *versionOut = stderrOutput;
        }
        return true;
    }
    return false;
}

/// 从**裸版本号**（"25.0.1" / "1.8.0_422"）推主版本。
/// "java -version 的输出"和"release 文件里的 JAVA_VERSION"两条路共用这一段，
/// 免得两处各判一次"1.8 该取第二段"、慢慢就判歪一个。
int majorFromVersionString(const QString &version) {
    // NOTE: 这个函数只把**裸版本号**解析成主版本，和"哪个游戏版本要多新的 Java"无关。
    // 那张对照表（1.6-1.16.5 → 8、**1.17 → 16**、1.18-1.20.4 → 17、
    // 1.20.5-1.21.11 → 21、26.1+ → 25）不在这里 —— 实际来源是 version.json 的
    // javaVersion.majorVersion，由 MainWindow 读取（另有一处兜底值）。
    const QStringList parts = version.split(QLatin1Char('.'));
    if (parts.isEmpty()) {
        return -1;
    }

    bool ok = false;
    int majorVersion = parts[0].toInt(&ok);
    if (!ok) {
        return -1;
    }

    // For Java 8 and earlier, version is "1.8.x" so major version is the second part
    if (majorVersion == 1 && parts.size() > 1) {
        majorVersion = parts[1].toInt(&ok);
        if (!ok) {
            return -1;
        }
    }

    return majorVersion;
}

int parseJavaMajorVersion(const QString &versionOutput) {
    // Java version output examples:
    // java version "1.8.0_301" -> 8
    // java version "11.0.12" -> 11
    // java version "17.0.1" -> 17
    // java version "21.0.1" -> 21

    const QRegularExpression regex(QStringLiteral("version \"([^\"]+)\""));
    const QRegularExpressionMatch match = regex.match(versionOutput);
    if (!match.hasMatch()) {
        return -1;
    }
    return majorFromVersionString(match.captured(1));
}

/**
 * @brief 判断某个 Java 可执行文件的主版本是否与需求一致。
 * @param path Java 可执行文件或包含 bin/java.exe 的运行时目录。
 * @param major 需要的 Java 主版本（如 8 / 17 / 21 / 25），传 -1 表示不限版本。
 * @return 若路径有效且版本匹配，则返回 true.
 *
 * NOTE: 环境变量、PATH、常见安装目录里找到的 Java 都必须先过这一关才能采用。
 * 否则会静默选中错误的 Java（例如用 Java 21 去启动需要 Java 25 的 26.x，
 * 最终表现为 UnsupportedClassVersionError 而不是一条能看懂的提示）。
 */
bool javaMatchesMajor(const QString &path, int major) {
    if (path.isEmpty()) {
        return false;
    }
    QString versionOutput;
    if (!verifyJavaExecutable(path, &versionOutput)) {
        return false;
    }
    return major < 0 || parseJavaMajorVersion(versionOutput) == major;
}

/**
 * @brief 在 JAVA_HOME / JDK_HOME 指向的运行时里查找 Java。
 * @param requiredMajor 需要的 Java 主版本，-1 表示不限。
 * @return 若找到匹配的 java.exe 则返回其路径，否则返回空.
 */
QString findJavaInEnvironment(int requiredMajor = -1) {
    const QStringList homeVars = {qEnvironmentVariable("JAVA_HOME"),
                                  qEnvironmentVariable("JDK_HOME")};
    for (const QString &home : homeVars) {
        if (home.isEmpty()) {
            continue;
        }
        const QString candidate = QDir(home).absoluteFilePath(QLatin1String(kJavaBin));
        if (javaMatchesMajor(candidate, requiredMajor)) {
            return candidate;
        }
    }
    return QString();
}

/**
 * @brief 生产环境那三个根目录：`$ProgramFiles`、`$ProgramFiles(x86)`、`$ProgramW6432`。
 *
 * NOTE: 三个根里 `ProgramW6432` 在 64 位进程里**恒等于** `ProgramFiles`，所以真正需要走的
 * 通常只有两棵树。去重不在这里做（这里只回答"代码认哪三个变量"，那是产品语义），
 * 而在 findJavaInRoots() 里按 canonical path 去重。
 */
QStringList commonJavaRoots() {
#ifdef Q_OS_LINUX
    return {QStringLiteral("/usr/lib/jvm"), QStringLiteral("/usr/local/lib/jvm")};
#else
    return {qEnvironmentVariable("ProgramFiles"), qEnvironmentVariable("ProgramFiles(x86)"),
            qEnvironmentVariable("ProgramW6432")};
#endif
}

/**
 * @brief 查找 PATH 上的 java。
 * @param requiredMajor 需要的 Java 主版本，-1 表示不限。
 * @return 若找到匹配的 java.exe 则返回其绝对路径，否则返回空.
 *
 * NOTE: 为什么必须解析成**绝对路径**（别"简化"回去）：裸命令过不了 verifyJavaExecutable() 第一步的
 * QFileInfo::exists()；即使侥幸通过，startGame() 也会用 QFileInfo(program).exists()
 * 判定成"Java 可执行文件未找到"。
 */
QString findJavaOnPath(int requiredMajor = -1) {
    const QString resolved = QStandardPaths::findExecutable(QStringLiteral("java"));
    if (!resolved.isEmpty() && javaMatchesMajor(resolved, requiredMajor)) {
        return resolved;
    }
    return QString();
}

/// 原版启动器下载好的一个运行时。主版本**在扫描时就认出来带着走** —— 调用方
/// （scanLocalJavaVersions）要用它给 versions 建索引，重跑一遍 java -version
/// 就是让界面白冻一倍时间。
struct VanillaRuntime {
    QString exe;
    int majorVersion = -1;
};

QStringList javaPathsInRuntimeDir(const QString &root) {
    QDir dir(root);
    QStringList paths;
    for (const QString &subdir : dir.entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
        paths.append(dir.absoluteFilePath(subdir + QLatin1Char('/') + QLatin1String(kJavaBin)));
    }
    return paths;
}

// 旧版目录来自游戏文件夹。只读取运行时随附的 release，不为识别版本执行目录中的程序。
template <typename Visitor>
void visitLegacyJava(Visitor visit) {
    constexpr qint64 limit = 256 * 1024;
    for (const auto &dir : AppPaths::legacyJavaDirs()) {
        if (!QFileInfo(dir).isDir() || !AppPaths::ordinaryMigrationPath(dir)) continue;
        for (const auto &path : javaPathsInRuntimeDir(dir)) {
            const QFileInfo java(path);
            if (!java.isFile() || !AppPaths::ordinaryMigrationPath(path)) continue;
            QDir root = java.absoluteDir();
            if (!root.cdUp()) continue;
            QFile release(root.filePath(QStringLiteral("release")));
            if (!QFileInfo(release).isFile() || !AppPaths::ordinaryMigrationPath(release.fileName()) ||
                !release.open(QIODevice::ReadOnly) || release.size() > limit) continue;
            const auto bytes = release.read(limit + 1);
            if (bytes.size() > limit || release.error() != QFile::NoError) continue;
            const int major = GlobalJavaSettings::majorVersionFromReleaseFile(QString::fromUtf8(bytes));
            if (major > 0) visit(path, major);
        }
    }
}

/// 盘上配置的额外扫描目录。直接读 QSettings：静态扫描函数不能拆一个 GlobalJavaSettings
/// 出来（那个构造函数会读整套设置，工作线程里尤其不该）。
QStringList configuredExtraScanDirs() {
    const QSettings settings;
    QStringList result;
    for (const QString &raw : settings.value(QString::fromLatin1(kScanDirs)).toStringList()) {
        const QString trimmed = raw.trimmed();
        if (!trimmed.isEmpty()) result.append(trimmed);
    }
    return result;
}

/// 目录名像不像一个 Java 安装位置（D:\\Java、Eclipse Adoptium、Zulu、.jdks 之类）。
bool looksLikeJavaInstallDirName(const QString &name) {
    static const QRegularExpression re(
        QStringLiteral("(?i)(java|jdk|jre|graal|zulu|temurin|adoptium|corretto|semeru|liberica|dragonwell|sapmachine|bellsoft|microsoft|oracle|eclipse)"));
    return re.match(name).hasMatch();
}

/// 常见安装位置：只钻名字像 Java 的顶层目录，不把整棵 Program Files 或整块磁盘扫一遍。
QStringList automaticJavaRootDirs() {
    QStringList roots;
    QSet<QString> seen;
    const auto addRoot = [&](const QString &path) {
        const QString trimmed = path.trimmed();
        if (trimmed.isEmpty()) return;
        const QFileInfo info(trimmed);
        if (!info.exists() || !info.isDir()) return;
        QString key = info.canonicalFilePath();
        if (key.isEmpty()) key = info.absoluteFilePath();
#ifdef Q_OS_WIN
        key = key.toCaseFolded();
#endif
        if (seen.contains(key)) return;
        seen.insert(key);
        roots.append(info.absoluteFilePath());
    };
    const auto addMatchedChildren = [&](const QString &parent) {
        if (parent.trimmed().isEmpty()) return;
        const QDir dir(parent);
        if (!dir.exists()) return;
        for (const QString &name : dir.entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
            if (looksLikeJavaInstallDirName(name)) addRoot(dir.absoluteFilePath(name));
        }
    };
    for (const QString &root : {qEnvironmentVariable("ProgramFiles"),
                                 qEnvironmentVariable("ProgramFiles(x86)"),
                                 qEnvironmentVariable("ProgramW6432")}) {
        addMatchedChildren(root);
    }
    const QString localAppData = qEnvironmentVariable("LOCALAPPDATA");
    if (!localAppData.isEmpty()) {
        addMatchedChildren(QDir(localAppData).absoluteFilePath(QStringLiteral("Programs")));
    }
    const QString userProfile = qEnvironmentVariable("USERPROFILE");
    if (!userProfile.isEmpty()) {
        addRoot(QDir(userProfile).absoluteFilePath(QStringLiteral(".jdks")));
        addRoot(QDir(userProfile).absoluteFilePath(QStringLiteral(".gradle/jdks")));
        addRoot(QDir(userProfile).absoluteFilePath(QStringLiteral(".sdkman/candidates/java")));
    }
    for (const QFileInfo &drive : QDir::drives()) {
        addMatchedChildren(drive.absoluteFilePath());
    }
    return roots;
}

/// 按真实路径去重后的额外扫描根，工作线程和启动路径共用。
QStringList externalJavaScanRoots() {
    QStringList roots = configuredExtraScanDirs();
    roots.append(automaticJavaRootDirs());
    return roots;
}

/**
 * @brief 扫描原版启动器已经下载好的运行时目录。
 *
 * 原版启动器会把 Mojang 的运行时解压到
 * %APPDATA%/.minecraft/runtime/<component>/，目录名与 version.json 里的
 * javaVersion.component 一一对应（jre-legacy / java-runtime-alpha / beta /
 * gamma / delta / epsilon）。直接复用这些运行时可以省掉一次完整的下载，
 * 而且它们是 Mojang 针对该游戏版本挑选过的。
 *
 * @return 组件名到该运行时（路径 + 主版本）的映射。认不出主版本的组件不入表 ——
 * 它对调用方没有意义，留着只会让调用方再过滤一遍。
 */
QMap<QString, VanillaRuntime> scanVanillaRuntimeComponents() {
    QMap<QString, VanillaRuntime> components;

    QString appData = qEnvironmentVariable("APPDATA");
    if (appData.isEmpty()) {
        appData = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation);
    }
    if (appData.isEmpty()) {
        return components;
    }

    #ifdef Q_OS_LINUX
    QDir runtimeRoot(QDir::home().absoluteFilePath(".minecraft/runtime"));
#else
    QDir runtimeRoot(QDir(appData).absoluteFilePath(".minecraft/runtime"));
#endif
    if (!runtimeRoot.exists()) {
        return components;
    }

    // 只收认得出主版本的那些：majorVersion <= 0 的运行时对调用方没有意义，
    // 留在表里还要调用方自己再过滤一遍。
    const QStringList subdirs = runtimeRoot.entryList(QDir::Dirs | QDir::NoDotAndDotDot);
    for (const QString &subdir : subdirs) {
        const QDir component(runtimeRoot.absoluteFilePath(subdir));
        QString exe = component.absoluteFilePath(QLatin1String(kJavaBin));
#ifdef Q_OS_LINUX
        if (!QFileInfo::exists(exe)) {
            exe = component.absoluteFilePath(QStringLiteral("linux/") + subdir +
                                             QLatin1Char('/') + QLatin1String(kJavaBin));
        }
#endif
        const int majorVersion = GlobalJavaSettings::probeJavaMajorVersion(exe);
        if (majorVersion > 0) components[subdir] = VanillaRuntime{exe, majorVersion};
    }
    return components;
}

// Linux 移植：以下查找与压平只用于 Windows 的 zip 运行时，Linux 走 installLinuxRuntime。
#ifndef Q_OS_LINUX
QString findExtractedJava(const QString &rootDir) {
    QDirIterator it(rootDir, QStringList() << "java.exe", QDir::Files,
                    QDirIterator::Subdirectories);
    while (it.hasNext()) {
        QString candidate = it.next();
        if (verifyJavaExecutable(candidate)) {
            return candidate;
        }
    }
    return QString();
}

/**
 * @brief 若目录下只有一个子目录且没有别的文件，则把该子目录的内容上移一层。
 * @param dir 待压平的目录。
 * @return 若发生了移动则返回 true.
 *
 * 所有 Java 运行时压缩包都自带一层以版本号命名的根目录（如 jdk-21.0.4+7-jre/），
 * 压平一层之后布局才会稳定成 <base>/<component>/bin/java.exe，
 * 与 scanLocalJavaVersions() 的目录约定一致。
 */
bool flattenSingleRootDir(const QString &dir) {
    QString lockProblem;
    if (!WriteDirectoryGuard::acquire(dir, &lockProblem)) return false;
    QDir root(dir);
    if (!root.exists()) {
        return false;
    }

    const QStringList entries = root.entryList(QDir::Dirs | QDir::Files | QDir::NoDotAndDotDot);
    if (entries.size() != 1) {
        return false;
    }

    QDir onlyChild(root.absoluteFilePath(entries.first()));
    if (!onlyChild.exists()) {
        return false;  // 唯一项是个文件，没什么可压平的
    }

    const QStringList children =
        onlyChild.entryList(QDir::Dirs | QDir::Files | QDir::NoDotAndDotDot);
    QStringList moved;
    moved.reserve(children.size());
    for (const QString &child : children) {
        const QString target = root.absoluteFilePath(child);
        if (QFileInfo::exists(target)) {
            for (auto it = moved.crbegin(); it != moved.crend(); ++it) {
                QDir().rename(root.absoluteFilePath(*it), onlyChild.absoluteFilePath(*it));
            }
            return false;
        }
        if (!QDir().rename(onlyChild.absoluteFilePath(child), target)) {
            // 移动失败时保留源目录；继续递归删除会让尚未移动的 Java 文件直接丢失。
            for (auto it = moved.crbegin(); it != moved.crend(); ++it) {
                QDir().rename(root.absoluteFilePath(*it), onlyChild.absoluteFilePath(*it));
            }
            return false;
        }
        moved.append(child);
    }
    return QDir().rmdir(onlyChild.absolutePath());
}

#endif

QString userAgent() {
    const QString version = QCoreApplication::applicationVersion();
    return QStringLiteral("WTFML/") + (version.isEmpty() ? QStringLiteral("dev") : version);
}

/// 合作式取消位读一次（空 = 不可取消）。
bool cancelRequested(const std::atomic_bool *cancel) {
    return cancel != nullptr && cancel->load(std::memory_order_relaxed);
}

bool downloadFileToLocal(const QUrl &url, const QString &destinationPath,
                         const std::function<void(qint64 done, qint64 total)> &progress = {},
                         const std::atomic_bool *cancel = nullptr) {
    if (cancelRequested(cancel) || RegionPolicy::blocksMirror(url)) {
        return false;
    }
    QString lockProblem;
    if (!WriteDirectoryGuard::acquire(QFileInfo(destinationPath).absolutePath(), &lockProblem))
        return false;
    QSaveFile file(destinationPath);
    if (!file.open(QIODevice::WriteOnly)) {
        return false;
    }

    QNetworkAccessManager manager;
    QNetworkRequest request(url);
    request.setHeader(QNetworkRequest::UserAgentHeader, userAgent());
    // NOTE: 这个超时**不能省**。这一路在事件循环里等待写盘；没有超时的话，
    // 对端连上了却不发数据时 loop.exec() 没有任何退出条件。
    // 它是"不活动超时"，一直匀速在下的不会因此被切断。
    // 取 30 秒和下载管理器那条约定一致。
    // NOTE: 这一发**不进** `RequestBudget::ControlGet`：它是几十到两百兆的运行时压缩包，
    // 属于 Bulk 那一档的量级，不是"问一句就完事"的元数据。
    request.setTransferTimeout(30000);
    if (progress) {
        progress(0, 0);
    }
    QNetworkReply *reply = DownloadRequest::send(&manager, request);
    QEventLoop loop;
    bool writeFailed = false;
    // 用户在任务中心按了「取消」：**合作式**停在下一个数据块上。这一步不会强杀线程
    // （那会留下半截文件），而是 abort 回复、让 QSaveFile::cancelWriting() 把写到一半的
    // 临时文件删掉，调用方再收拾解压目录。
    bool cancelled = false;
    QElapsedTimer progressTimer;
    progressTimer.start();
    if (progress) {
        QObject::connect(reply, &QNetworkReply::downloadProgress,
                         [&](qint64 bytesReceived, qint64 bytesTotal) {
                             if (cancelRequested(cancel)) {
                                 cancelled = true;
                                 reply->abort();
                                 return;
                             }
                             if (bytesTotal <= 0) {
                                 if (progressTimer.elapsed() >= 150) {
                                     progressTimer.restart();
                                     progress(0, 0);
                                 }
                                 return;
                             }
                             if (bytesReceived >= bytesTotal || progressTimer.elapsed() >= 150) {
                                 progressTimer.restart();
                                 progress(bytesReceived, bytesTotal);
                             }
                         });
    }
    QObject::connect(reply, &QNetworkReply::readyRead, [&] {
        if (cancelRequested(cancel)) {
            cancelled = true;
            reply->abort();
            return;
        }
        const QByteArray chunk = reply->readAll();
        if (!chunk.isEmpty() && file.write(chunk) != chunk.size()) {
            writeFailed = true;
            reply->abort();
        }
    });
    QObject::connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
    QTimer cancelCheck;
    if (cancel != nullptr) {
        QObject::connect(&cancelCheck, &QTimer::timeout, &loop, [&] {
            if (cancelRequested(cancel) && !reply->isFinished()) reply->abort();
        });
        cancelCheck.start(100);
    }
    if (!reply->isFinished()) loop.exec();

    // 取消只查一次这一位：`abort()` 之后 finished 会带着 OperationCanceledError 回来，
    // 下面那条 `reply->error() != NoError` 分不出"用户取消"和"网络断了" —— 账本那边
    // 要的正是这个区别（取消不是失败）。所以在这里先认下来。
    cancelled = cancelled || cancelRequested(cancel);

    // finished 前通常已经发过最后一次 readyRead；仍然把尾部读尽，避免依赖信号时序。
    // 已取消的那一份不再往盘上写（尾部也属于"半截文件"）。
    if (!cancelled && reply->error() == QNetworkReply::NoError) {
        const QByteArray tail = reply->readAll();
        if (!tail.isEmpty() && file.write(tail) != tail.size()) {
            writeFailed = true;
        }
    }

    if (cancelled) {
        qInfo().noquote() << "Java runtime download cancelled:" << url.toString();
        // cancelWriting() 会把 QSaveFile 那个临时文件删掉：盘上不留半截压缩包。
        file.cancelWriting();
        reply->deleteLater();
        return false;
    }

    if (reply->error() != QNetworkReply::NoError || writeFailed) {
        // 下载失败要留下**为什么**：这条链路以前只报 "Failed to download ZIP file"，
        // 分不清是超时、代理、TLS 还是 404。
        qWarning().noquote() << "Java runtime download failed:" << reply->errorString()
                             << url.toString();
        file.cancelWriting();
        reply->deleteLater();
        return false;
    }

    if (!file.commit()) {
        reply->deleteLater();
        return false;
    }
    reply->deleteLater();
    return true;
}

/**
 * @brief 按 version.json 里声明的 component 名下载对应的 Java 运行时。
 * @param destinationDir 运行时根目录（通常是 <.minecraft>/java）。
 * @param component Mojang 的运行时组件名，如 java-runtime-epsilon。
 * @param javaPathOut 解压后找到的 java.exe 路径。
 * @return 若下载、解压**并且**在解压结果里找到一个能跑的 java.exe 才返回 true。
 * 解压成功但没找到 java.exe 的会继续试下一个 URL，全都如此就返回 false。
 */
namespace {
#ifdef Q_OS_LINUX
// Linux 发行包使用 tar.gz，执行位与库链接由 tar 按归档恢复。
bool installLinuxRuntime(const QUrl &url, const QByteArray &checksum, int major, QString *javaPathOut,
                         const std::function<void(qint64, qint64)> &progress,
                         const std::atomic_bool *cancel) {
    const QString base = AppPaths::javaDir();
    const QString target = AppPaths::javaVersionDir(major);
    const QString tar = QStandardPaths::findExecutable(QStringLiteral("tar"));
    if (url.scheme() != QLatin1String("https") || checksum.size() != 32 || tar.isEmpty() ||
        cancelRequested(cancel) || !WriteDirectoryGuard::acquire(target) || !QDir().mkpath(base)) {
        return false;
    }
    const QString existingJava = QDir(target).filePath(QLatin1String(kJavaBin));
    if (javaMatchesMajor(existingJava, major)) {
        if (javaPathOut) *javaPathOut = existingJava;
        return true;
    }
    QTemporaryDir stage(QDir(base).filePath(QStringLiteral(".wtfml-java-XXXXXX")));
    if (!stage.isValid()) return false;
    const QString tarball = stage.filePath(QStringLiteral("runtime.tar.gz"));
    const QString runtime = stage.filePath(QStringLiteral("runtime"));
    if (!downloadFileToLocal(url, tarball, progress, cancel) || !QDir().mkdir(runtime)) return false;

    if (progress) progress(0, 0);
    {
        QFile input(tarball);
        if (!input.open(QIODevice::ReadOnly)) return false;
        QCryptographicHash hash(QCryptographicHash::Sha256);
        while (!input.atEnd() && !cancelRequested(cancel)) {
            const QByteArray chunk = input.read(1024 * 1024);
            if (chunk.isEmpty()) return false;
            hash.addData(chunk);
        }
        if (cancelRequested(cancel) || hash.result() != checksum) {
            if (!cancelRequested(cancel)) qWarning() << "Java runtime SHA-256 check failed";
            return false;
        }
    }
    QProcess extract;
    extract.start(tar, {QStringLiteral("-xzf"), tarball, QStringLiteral("-C"), runtime,
                        QStringLiteral("--strip-components=1"), QStringLiteral("--no-same-owner"),
                        QStringLiteral("--no-same-permissions")});
    QElapsedTimer deadline;
    deadline.start();
    while (!extract.waitForFinished(100) && extract.state() != QProcess::NotRunning) {
        if (cancelRequested(cancel) || deadline.elapsed() >= 120000) {
            extract.kill();
            extract.waitForFinished();
            return false;
        }
    }
    if (extract.error() == QProcess::FailedToStart || extract.exitStatus() != QProcess::NormalExit ||
        extract.exitCode() != 0) {
        qWarning().noquote() << "Java runtime extraction failed:" << extract.readAllStandardError().trimmed();
        return false;
    }
    const QString executable = QDir(runtime).filePath(QLatin1String(kJavaBin));
    if (cancelRequested(cancel) || !javaMatchesMajor(executable, major)) return false;

    // 已有目录可能包含用户安装的 Java；改用独立目录发布这一份。
    const QString destination = QFileInfo::exists(target) || QFileInfo(target).isSymLink()
        ? target + QLatin1Char('-') + QFileInfo(stage.path()).fileName().last(6) : target;
    if (cancelRequested(cancel) || !QDir().rename(runtime, destination)) return false;
    if (javaPathOut) *javaPathOut = QDir(destination).filePath(QLatin1String(kJavaBin));
    return true;
}
#else
QByteArray fetchSmallText(const QUrl &url);

QString checksumFromText(const QByteArray &body) {
    static const QRegularExpression hex(QStringLiteral("\\b[0-9a-fA-F]{64}\\b"));
    const auto match = hex.match(QString::fromUtf8(body));
    return match.hasMatch() ? match.captured(0).toLower() : QString();
}

QString checksumForAdoptiumFilename(const QString &filename) {
    static const QRegularExpression majorPattern(QStringLiteral("^OpenJDK(\\d+)U-"));
    const auto majorMatch = majorPattern.match(filename);
    if (!majorMatch.hasMatch()) return {};
    const QString api = QStringLiteral("https://api.adoptium.net/v3/assets/latest/%1/hotspot")
                            .arg(majorMatch.captured(1));
    const QByteArray body = fetchSmallText(QUrl(api));
    if (body.isEmpty()) return {};
    const QJsonArray assets = QJsonDocument::fromJson(body).array();
    for (const QJsonValue &asset : assets) {
        const QJsonObject package =
            asset.toObject().value(QStringLiteral("binary")).toObject()
                .value(QStringLiteral("package")).toObject();
        if (package.value(QStringLiteral("name")).toString() == filename) {
            return package.value(QStringLiteral("checksum")).toString().toLower();
        }
    }
    return {};
}

QString checksumForArchiveUrl(const QUrl &url) {
    const QString host = url.host().toLower();
    if (host == QLatin1String("mirrors.tuna.tsinghua.edu.cn")) {
        return checksumForAdoptiumFilename(QFileInfo(url.path()).fileName());
    }
    const QString encoded = url.toString(QUrl::FullyEncoded);
    if (host == QLatin1String("github.com") && url.path().contains(QStringLiteral("/adoptium/"))) {
        // Adoptium 的 .json 元数据带 sha256；sidecar 作为旧资产的后备。
        const QJsonObject metadata =
            QJsonDocument::fromJson(fetchSmallText(QUrl(encoded + QStringLiteral(".json")))).object();
        const QString fromMetadata = metadata.value(QStringLiteral("sha256")).toString().toLower();
        if (!fromMetadata.isEmpty()) return fromMetadata;
        return checksumFromText(fetchSmallText(QUrl(encoded + QStringLiteral(".sha256.txt"))));
    }
    QString suffix;
    if (host == QLatin1String("github.com") && url.path().contains(QStringLiteral("/graalvm/")))
        suffix = QStringLiteral(".sha256");
    else if (host == QLatin1String("download.oracle.com"))
        suffix = QStringLiteral(".sha256");
    else if (host == QLatin1String("aka.ms") || host.endsWith(QStringLiteral("microsoft.com")))
        suffix = QStringLiteral(".sha256sum.txt");
    if (suffix.isEmpty()) return {};
    return checksumFromText(fetchSmallText(QUrl(encoded + suffix)));
}

QString sha256OfFile(const QString &path) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return {};
    QCryptographicHash hash(QCryptographicHash::Sha256);
    while (!file.atEnd()) {
        const QByteArray chunk = file.read(1024 * 1024);
        if (chunk.isEmpty()) break;
        hash.addData(chunk);
    }
    return QString::fromLatin1(hash.result().toHex());
}

/// 从一份"整包 zip"的 JDK 装到 dir 里，解压后必须能跑且主版本对得上。
///
/// 存在的理由：Adoptium API 在很多国内网络下连不上（`Connection closed`），而同一台机器上
/// Microsoft OpenJDK 的下载链接（aka.ms）通常可用。安装布局保持和 Adoptium 那条一致：
/// `java/<major>/bin/java.exe`，扫描本地 Java 时不用为来源分叉。
bool installZipRuntime(const QUrl &url, const QString &dir, int expectMajor, QString *javaPathOut,
                       const std::function<void(qint64 done, qint64 total)> &progress = {},
                       const std::atomic_bool *cancel = nullptr,
                       const QString &explicitSha256 = QString()) {
    if (!url.isValid() || dir.isEmpty() || cancelRequested(cancel)) return false;
    {
        QString lockProblem;
        if (!WriteDirectoryGuard::acquire(dir, &lockProblem)) return false;
    }
    const QString parent = QFileInfo(dir).absolutePath();
    if (!QDir().mkpath(parent)) return false;
    const QString tag = QUuid::createUuid().toString(QUuid::WithoutBraces);
    const QString staging = QDir(parent).absoluteFilePath(QStringLiteral(".java-staging-") + tag);
    const QString tempZip = QDir(parent).absoluteFilePath(QStringLiteral(".java-runtime-") + tag + QStringLiteral(".zip"));
    const auto cleanup = [&] {
        QFile::remove(tempZip);
        QDir(staging).removeRecursively();
    };
    const QString expectedSha256 =
        explicitSha256.isEmpty() ? checksumForArchiveUrl(url) : explicitSha256.toLower();
    if (expectedSha256.isEmpty()) {
        qWarning().noquote() << "Java runtime archive has no verified checksum:" << url.toString();
        cleanup();
        return false;
    }
    if (!downloadFileToLocal(url, tempZip, progress, cancel)) {
        if (progress) progress(0, 0);
        cleanup();
        return false;
    }
    if (sha256OfFile(tempZip).compare(expectedSha256, Qt::CaseInsensitive) != 0) {
        qWarning().noquote() << "Java runtime archive checksum mismatch:" << url.toString();
        cleanup();
        return false;
    }
    if (progress) progress(0, 0);  // 解压阶段无法按条目计数，切回不确定态
    QString extractError;
    if (!QDir().mkpath(staging) ||
        !ZipUtil::extractArchives({tempZip}, staging, {}, &extractError)) {
        if (!extractError.isEmpty())
            qWarning().noquote() << "Java runtime archive extraction rejected:" << extractError;
        cleanup();
        return false;
    }
    QFile::remove(tempZip);
    if (cancelRequested(cancel)) {
        QDir(staging).removeRecursively();
        return false;
    }
    flattenSingleRootDir(staging);
    const QString extractedJava = findExtractedJava(staging);
    if (extractedJava.isEmpty()) {
        QDir(staging).removeRecursively();
        return false;
    }
    const int found = GlobalJavaSettings::probeJavaMajorVersion(extractedJava, nullptr);
    if (found != expectMajor) {
        qWarning() << "runtime major mismatch: expected" << expectMajor << "got" << found;
        QDir(staging).removeRecursively();
        return false;
    }
    const QString relativeJava = QDir(staging).relativeFilePath(extractedJava);
    const QString finalJava = QDir(dir).absoluteFilePath(relativeJava);
    const QString backup = dir + QStringLiteral(".old-") + tag;
    const bool hadExisting = QFileInfo::exists(dir);
    if (hadExisting && !QDir().rename(dir, backup)) {
        cleanup();
        return false;
    }
    if (!QDir().rename(staging, dir)) {
        if (hadExisting) QDir().rename(backup, dir);
        cleanup();
        return false;
    }
    if (hadExisting) QDir(backup).removeRecursively();
    if (javaPathOut != nullptr) *javaPathOut = finalJava;
    return true;
}

/// 拉一小段文本（目录列表那种几十 KB 的 HTML）。失败返回空。
QByteArray fetchSmallText(const QUrl &url) {
    if (RegionPolicy::blocksMirror(url)) return {};
    QNetworkAccessManager manager;
    QNetworkRequest request(url);
    request.setHeader(QNetworkRequest::UserAgentHeader, userAgent());
    request.setTransferTimeout(20000);
    QNetworkReply *reply = DownloadRequest::send(&manager, request);
    QEventLoop loop;
    QObject::connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
    loop.exec();
    const QByteArray body = reply->error() == QNetworkReply::NoError ? reply->readAll() : QByteArray();
    reply->deleteLater();
    return body.size() <= 4 * 1024 * 1024 ? body : QByteArray();
}

/// 清华 TUNA 的 Adoptium 镜像：列目录挑最新那个 `OpenJDK<major>U-jdk_x64_windows_hotspot_*.zip`。
/// 国内网络通常只有镜像能通（Adoptium API 和 GitHub release 都可能被掐）。
// Linux 移植：镜像目录与文件名筛选固定为 Windows x64 压缩包。
QUrl tunaJdkUrl(int major) {
    if (RegionPolicy::restricted()) return {};
    const QString base = QStringLiteral("https://mirrors.tuna.tsinghua.edu.cn/Adoptium/%1/jdk/x64/windows/").arg(major);
    const QByteArray html = fetchSmallText(QUrl(base));
    if (html.isEmpty()) return {};
    const QString pattern = QStringLiteral("OpenJDK%1U-jdk_x64_windows_hotspot_[0-9._]+\\.zip").arg(major);
    QRegularExpression re(pattern);
    auto matches = re.globalMatch(QString::fromUtf8(html));
    QString best;
    QList<int> bestParts;
    while (matches.hasNext()) {
        const QString name = matches.next().captured(0);
        QList<int> parts;
        for (const QString &piece : name.split(QRegularExpression(QStringLiteral("[^0-9]+")))) {
            if (!piece.isEmpty()) parts.append(piece.toInt());
        }
        if (parts.size() > bestParts.size()
            || (parts.size() == bestParts.size() && parts > bestParts)) {
            best = name;
            bestParts = parts;
        }
    }
    if (best.isEmpty()) return {};
    return QUrl(base + best);
}

// Linux 移植：这些 Microsoft OpenJDK 下载地址只提供 Windows x64 版本。
QUrl microsoftJdkUrl(int major) {
    if (major == 25) return QUrl(QStringLiteral("https://aka.ms/download-jdk/microsoft-jdk-25-windows-x64.zip"));
    if (major == 21) return QUrl(QStringLiteral("https://aka.ms/download-jdk/microsoft-jdk-21-windows-x64.zip"));
    if (major == 17) return QUrl(QStringLiteral("https://aka.ms/download-jdk/microsoft-jdk-17-windows-x64.zip"));
    if (major == 8) return QUrl(QStringLiteral("https://aka.ms/download-jdk/microsoft-jdk-8-windows-x64.zip"));
    return {};
}

bool downloadMicrosoftRuntime(int major, QString *javaPathOut,
                             const std::function<void(qint64 done, qint64 total)> &progress = {},
                             const std::atomic_bool *cancel = nullptr) {
    if (cancelRequested(cancel)) return false;
    const QUrl url = microsoftJdkUrl(major);
    if (!url.isValid()) return false;
    if (const QUrl mirror = tunaJdkUrl(major); mirror.isValid()) {
        qInfo() << "改从清华 TUNA 镜像安装 Java" << major;
        if (installZipRuntime(mirror, AppPaths::javaVersionDir(major), major, javaPathOut,
                              progress, cancel)) {
            return true;
        }
        // 用户已经取消了：别再换源重下一遍（那正是"取消之后还在写盘"）。
        if (cancelRequested(cancel)) return false;
    }
    qInfo() << "Adoptium 不可用，改从 Microsoft OpenJDK 安装 Java" << major;
    return installZipRuntime(url, AppPaths::javaVersionDir(major), major, javaPathOut, progress,
                             cancel);
}
/// Azul Zulu：Metadata API 返回最新稳定 JDK 包，挑一个不带 CRaC/JavaFX 的常规包。
QUrl zuluJdkUrl(int major, QString *sha256Out) {
    const QUrl api(QStringLiteral("https://api.azul.com/metadata/v1/zulu/packages/?java_version=%1&os=windows&arch=x64&archive_type=zip&java_package_type=jdk&javafx_bundled=false&release_status=ga&availability_types=CA&page_size=50").arg(major));
    const QByteArray body = fetchSmallText(api);
    if (body.isEmpty()) return {};
    const QJsonDocument doc = QJsonDocument::fromJson(body);
    if (!doc.isArray()) return {};
    const auto checksumFor = [](const QJsonObject &object) {
        const QString uuid = object.value(QStringLiteral("package_uuid")).toString();
        if (uuid.isEmpty()) return QString();
        const QByteArray detail = fetchSmallText(
            QUrl(QStringLiteral("https://api.azul.com/metadata/v1/zulu/packages/") + uuid));
        return QJsonDocument::fromJson(detail).object()
            .value(QStringLiteral("sha256_hash")).toString().toLower();
    };
    QUrl fallback;
    QString fallbackChecksum;
    for (const QJsonValue &value : doc.array()) {
        const QJsonObject object = value.toObject();
        const QString url = object.value(QStringLiteral("download_url")).toString();
        if (url.isEmpty()) continue;
        const QString name = object.value(QStringLiteral("name")).toString();
        if (!name.contains(QStringLiteral("-fx-")) && !name.contains(QStringLiteral("-crac-"))) {
            if (sha256Out != nullptr) *sha256Out = checksumFor(object);
            return QUrl(url);
        }
        if (!fallback.isValid()) {
            fallback = QUrl(url);
            fallbackChecksum = checksumFor(object);
        }
    }
    if (sha256Out != nullptr) *sha256Out = fallbackChecksum;
    return fallback;
}

/// GraalVM Community：GitHub releases 里按主版本找 Windows x64 JDK 包，API 不可用时退回已知版本。
QUrl graalCommunityUrl(int major, QString *sha256Out) {
    const QByteArray body = fetchSmallText(QUrl(QStringLiteral("https://api.github.com/repos/graalvm/graalvm-ce-builds/releases?per_page=100")));
    if (!body.isEmpty()) {
        const QJsonDocument doc = QJsonDocument::fromJson(body);
        if (doc.isArray()) {
            const QString prefix = QStringLiteral("graalvm-community-jdk-%1").arg(major);
            for (const QJsonValue &releaseValue : doc.array()) {
                const QJsonObject release = releaseValue.toObject();
                if (release.value(QStringLiteral("draft")).toBool() ||
                    release.value(QStringLiteral("prerelease")).toBool()) {
                    continue;
                }
                for (const QJsonValue &assetValue : release.value(QStringLiteral("assets")).toArray()) {
                    const QJsonObject asset = assetValue.toObject();
                    const QString name = asset.value(QStringLiteral("name")).toString();
                    if (name.startsWith(prefix) && name.endsWith(QStringLiteral("_windows-x64_bin.zip"))) {
                        if (sha256Out != nullptr) {
                            QString digest = asset.value(QStringLiteral("digest")).toString();
                            if (digest.startsWith(QStringLiteral("sha256:"), Qt::CaseInsensitive))
                                digest = digest.mid(7);
                            *sha256Out = digest.toLower();
                        }
                        return QUrl(asset.value(QStringLiteral("browser_download_url")).toString());
                    }
                }
            }
        }
    }
    if (major == 25) {
        return QUrl(QStringLiteral("https://github.com/graalvm/graalvm-ce-builds/releases/download/jdk-25.0.2/graalvm-community-jdk-25.0.2_windows-x64_bin.zip"));
    }
    if (major == 21) {
        return QUrl(QStringLiteral("https://github.com/graalvm/graalvm-ce-builds/releases/download/jdk-21.0.2/graalvm-community-jdk-21.0.2_windows-x64_bin.zip"));
    }
    if (major == 17) {
        return QUrl(QStringLiteral("https://github.com/graalvm/graalvm-ce-builds/releases/download/jdk-17.0.9/graalvm-community-jdk-17.0.9_windows-x64_bin.zip"));
    }
    return {};
}

/// Oracle GraalVM（EE 档）：官方 latest 归档地址按主版本拼。
QUrl graalEnterpriseUrl(int major) {
    if (major != 17 && major != 21 && major != 25) return {};
    return QUrl(QStringLiteral("https://download.oracle.com/graalvm/%1/latest/graalvm-jdk-%1_windows-x64_bin.zip").arg(major));
}
#endif  // 以上几档下载源都是 Windows x64 的 zip 包
}  // namespace
#ifndef Q_OS_LINUX
// 按 Minecraft component 选择的供应商包目前固定为 Windows 运行时。
bool downloadJavaRuntime(const QString &destinationDir, const QString &component,
                         QString *javaPathOut,
                         const std::function<void(qint64 done, qint64 total)> &progress = {},
                         const std::atomic_bool *cancel = nullptr) {
    if (cancelRequested(cancel)) return false;
    QList<QUrl> urls;
    // 每个 component 到底要哪个主版本，**以 version.json 里那份为准**（这个函数只负责
    // "按 component 名下一份**对得上**的"）：下面这几档是照着 Mojang 那张表来的 ——
    // jre-legacy → 8、alpha → 16、beta → 17、gamma → 17、delta → 21、epsilon → 25。
    // NOTE: gamma 和 delta **不是**一档：1.19~1.20.4 报的是
    // gamma 但 majorVersion 是 **17**（仓库里 1.19.json 就是 `gamma / 17`），
    // 只有 1.20.5 起的 delta 才是 21。合在一起的表现：给 1.19 下了一份 40~100 MB 的
    // Java 21，调用方拿 majorVersion 一核（17）对不上，再下一份 17 —— 白下一次。
    // 同理 1.17 的 alpha 是 **16**（不是 8）。
    if (component == "java-runtime-epsilon") {
        // Java 25 —— Minecraft 26.1 及以后要求该运行时
        urls = {QUrl("https://download.oracle.com/java/25/latest/jdk-25_windows-x64_bin.zip"),
                QUrl("https://download.bell-sw.com/java/25.0.2+12/bellsoft-jdk25.0.2+12-windows-amd64.zip")};
    } else if (component == "java-runtime-delta") {
        // Java 21 —— Minecraft 1.20.5 及以后
        urls = {
            QUrl("https://github.com/adoptium/temurin21-binaries/releases/download/jdk-21.0.4+7/OpenJDK21U-jre_x64_windows_hotspot_21.0.4_7.zip"),
            QUrl("https://download.bell-sw.com/java/21.0.4+7/bellsoft-jre21.0.4+7-win-amd64.zip")};
    } else if (component == "java-runtime-beta" || component == "java-runtime-gamma") {
        // Java 17 —— 1.18~1.20.4（beta 是 1.18，gamma 是 1.19~1.20.4）
        urls = {
            QUrl("https://github.com/adoptium/temurin17-binaries/releases/download/jdk-17.0.12+7/OpenJDK17U-jre_x64_windows_hotspot_17.0.12_7.zip"),
            QUrl(
                "https://download.bell-sw.com/java/17.0.12+7/bellsoft-jre17.0.12+7-win-amd64.zip")};
    } else if (component == "java-runtime-alpha") {
        // Java 16 —— 1.17（只有它用 16，是 Mojang 那张表里唯一一个 16 档）
        urls = {
            QUrl("https://github.com/adoptium/temurin16-binaries/releases/download/jdk-16.0.2+7/OpenJDK16U-jre_x64_windows_hotspot_16.0.2_7.zip"),
            QUrl("https://download.bell-sw.com/java/16.0.2+7/bellsoft-jre16.0.2+7-win-amd64.zip")};
    } else if (component == "jre-legacy") {
        // Java 8
        urls = {
            QUrl("https://github.com/adoptium/temurin8-binaries/releases/download/jdk8u422-b05/OpenJDK8U-jre_x64_windows_hotspot_8u422b05.zip"),
            QUrl("https://download.bell-sw.com/java/8u422+5/bellsoft-jre8u422+5-win-amd64.zip")};
    } else {
        // Default to Java 21
        urls = {
            QUrl("https://github.com/adoptium/temurin21-binaries/releases/download/jdk-21.0.4+7/OpenJDK21U-jre_x64_windows_hotspot_21.0.4_7.zip"),
            QUrl("https://download.bell-sw.com/java/21.0.4+7/bellsoft-jre21.0.4+7-win-amd64.zip")};
    }

    int major = 21;
    if (component == "java-runtime-epsilon") major = 25;
    else if (component == "java-runtime-delta") major = 21;
    else if (component == "java-runtime-beta" || component == "java-runtime-gamma") major = 17;
    else if (component == "java-runtime-alpha") major = 16;
    else if (component == "jre-legacy") major = 8;

    // 国内网络下 Adoptium API / GitHub release 常常连不上：先试清华 TUNA 镜像，
    // 它能通就直接用（镜像里是同一批 Temurin 资产，校验和会去 Adoptium API 对）。
    {
        const QUrl mirror = tunaJdkUrl(major);
        if (mirror.isValid()) urls.prepend(mirror);
    }

    // 以 component 名为子文件夹；每个来路都先校验整包 SHA-256，再用 ZipUtil 的受限解压。
    const QString subDir = QDir(destinationDir).absoluteFilePath(component);
    for (const QUrl &url : urls) {
        if (cancelRequested(cancel)) break;
        if (installZipRuntime(url, subDir, major, javaPathOut, progress, cancel)) return true;
        if (progress) progress(0, 0);
        if (cancelRequested(cancel)) break;
    }
    return false;
}
#endif
}  // namespace

/**
 * @brief 文件头到底像不像一个 PE 映像：`MZ` → `e_lfanew` → `PE\0\0` + 机器类型。
 *
 * 只读两小段（64 字节 DOS 头 + 24 字节 PE 头），不加载、不起进程。判据故意放松到"这台机器
 * 上可能跑得起来的三种机器类型"（i386 / x86_64 / ARM64）：一份 32 位 java.exe 在 64 位
 * Windows 上是能跑的（WOW64），把机器类型对不上的那份交给系统去拒绝也来得及 ——
 * 这里要挡的只是"根本不是映像"的那种文件。
 */
int GlobalJavaSettings::javaMajorForGameVersion(const QString &gameVersion) {
    // NOTE: 这是 version.json 读不到时的离线兜底，表本身来自 Mojang 版本清单里的
    // javaVersion.majorVersion（实测 1.16.5→8、1.17/1.17.1→16、1.18–1.20.4→17、
    // 1.20.5–1.21.11→21、26.1–26.4→25）。有 version.json 时永远以它为准。
    static const QRegularExpression releasePattern(
        QStringLiteral("^([0-9]+)\\.([0-9]+)(?:\\.([0-9]+))?(?:[-._].*)?$"));
    const QRegularExpressionMatch match = releasePattern.match(gameVersion.trimmed());
    if (!match.hasMatch()) return 0;
    bool ok = false;
    const int major = match.captured(1).toInt(&ok);
    const int minor = match.captured(2).toInt(&ok);
    const int patch = match.captured(3).isEmpty() ? 0 : match.captured(3).toInt(&ok);
    if (!ok) return 0;
    if (major >= 26) return 25;               // 26.x 及以后（26.1 起是 Java 25）
    if (major != 1) return 0;                 // 别的命名不在这张表里
    if (minor <= 16) return 8;                // 1.6–1.16.5
    if (minor == 17) return 16;               // 1.17 / 1.17.1
    if (minor <= 19) return 17;               // 1.18–1.19.x
    if (minor == 20) return patch <= 4 ? 17 : 21;  // 1.20–1.20.4 → 17，1.20.5+ → 21
    return 21;                                // 1.21.x
}

bool GlobalJavaSettings::looksLikeWindowsExecutableImage(const QString &path) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        return false;
    }
    const QByteArray dosHeader = file.read(64);
    if (dosHeader.size() < 64 || dosHeader.at(0) != 'M' || dosHeader.at(1) != 'Z') {
        return false;
    }
    const auto unsignedByte = [](const QByteArray &bytes, int index) {
        return static_cast<quint32>(static_cast<quint8>(bytes.at(index)));
    };
    // e_lfanew 在偏移 0x3C，小端 4 字节。
    const quint32 peOffset = unsignedByte(dosHeader, 0x3C) |
                             (unsignedByte(dosHeader, 0x3D) << 8) |
                             (unsignedByte(dosHeader, 0x3E) << 16) |
                             (unsignedByte(dosHeader, 0x3F) << 24);
    // 上限 1 MiB：再大就不像 e_lfanew 而像一段垃圾，没必要为它去 seek 一个离谱的位置。
    if (peOffset < 64 || peOffset > 1024u * 1024u) {
        return false;
    }
    if (static_cast<qint64>(peOffset) + 24 > file.size()) {
        return false;
    }
    if (!file.seek(peOffset)) {
        return false;
    }
    const QByteArray peHeader = file.read(24);
    if (peHeader.size() < 24) {
        return false;
    }
    if (peHeader.at(0) != 'P' || peHeader.at(1) != 'E' || peHeader.at(2) != '\0' ||
        peHeader.at(3) != '\0') {
        return false;
    }
    const quint32 machine = unsignedByte(peHeader, 4) | (unsignedByte(peHeader, 5) << 8);
    return machine == 0x014cu   // IMAGE_FILE_MACHINE_I386
           || machine == 0x8664u  // IMAGE_FILE_MACHINE_AMD64
           || machine == 0xAA64u;  // IMAGE_FILE_MACHINE_ARM64
}

int GlobalJavaSettings::probeJavaMajorVersion(const QString &javaExe, QString *versionOutput,
                                              int verifyTimeoutMs,
                                              const JavaVersionVerify &verify, QString *oracleHome) {
    if (oracleHome) oracleHome->clear();
    const QFileInfo exeInfo(javaExe);
    if (!exeInfo.isFile()) {
        return -1;
    }
    // 没有 release 的运行时只能起一次 java.exe 去问（冷启动几百毫秒）。按
    // “路径 + java.exe 的修改时间”缓存一次，避免每次打开设置/做升级评估都重付。
    // NOTE: 缓存键里**没有** verifyTimeoutMs：一次超时也算失败，一样写进缓存，换个超时再问
    // 也是这个结果（要那个结果就得等 java.exe 的修改时间变）。Program Files 扫描传 1.5 s
    // —— 一趟要认好几个候选；别处用默认 5 s。
    struct CachedProbe {
        qint64 stamp = 0;
        int major = -1;
        QString version;
        qint64 releaseStamp;
        QString home;
    };
    static QMutex cacheMutex;
    static QHash<QString, CachedProbe> cache;
    QDir runtimeRoot = exeInfo.absoluteDir();
    runtimeRoot.cdUp();
    const QFileInfo releaseInfo(runtimeRoot.absoluteFilePath(QStringLiteral("release")));
    const qint64 releaseStamp = releaseInfo.lastModified().toMSecsSinceEpoch();
#ifdef Q_OS_WIN
    const bool oracle = isOracleJavaPath(exeInfo.absoluteFilePath());
    const QString cacheKey = oracle ? javaFileKey(javaExe) : exeInfo.absoluteFilePath();
#else
    const QString cacheKey = exeInfo.absoluteFilePath();
#endif
    const qint64 stamp = exeInfo.lastModified().toMSecsSinceEpoch();
    {
        const QMutexLocker locker(&cacheMutex);
        const auto it = cache.constFind(cacheKey);
        if (it != cache.constEnd() && it->stamp == stamp && it->releaseStamp == releaseStamp) {
            if (versionOutput != nullptr) *versionOutput = it->version;
            if (oracleHome) *oracleHome = it->home;
            return it->major;
        }
    }

    int major = -1;
    QString version;
    QString home;
    // release 文件在 java.exe 的上一层：<运行时根>/bin/java.exe → <运行时根>/release
    QFile releaseFile(releaseInfo.absoluteFilePath());
    if (releaseFile.open(QIODevice::ReadOnly | QIODevice::Text)) {
        version = QString::fromUtf8(releaseFile.readAll());
        major = GlobalJavaSettings::majorVersionFromReleaseFile(version);
    }
    if (major <= 0) {
        // 没有 release 文件（或者里面没有能认的 JAVA_VERSION）：只能真的问它一次。
        QString probed;
        if (!verifyJavaExecutable(javaExe, &probed, verifyTimeoutMs, verify)) {
            const QMutexLocker locker(&cacheMutex);
            cache.insert(cacheKey, CachedProbe{stamp, -1, QString(), releaseStamp, {}});
            return -1;
        }
        version = probed;
#ifdef Q_OS_WIN
        if (oracle) {
            // 其他 JVM 属性可能包含用户名、工作目录和参数，不能缓存或展示。
            static const QRegularExpression homeLine(
                QStringLiteral("(?:^|\\n)[ \\t]*java\\.home[ \\t]*=[ \\t]*([^\\r\\n]+)"));
            static const QRegularExpression versionLine(
                QStringLiteral("(?:^|\\n)((?:java|openjdk) version \"[^\"\\r\\n]+\"[^\\r\\n]*)"));
            home = QDir::fromNativeSeparators(homeLine.match(probed).captured(1).trimmed());
            version = versionLine.match(probed).captured(1);
        }
#endif
        major = parseJavaMajorVersion(version);
    }
    {
        const QMutexLocker locker(&cacheMutex);
        cache.insert(cacheKey, CachedProbe{stamp, major, version, releaseStamp, home});
    }
    if (oracleHome) *oracleHome = home;
    if (versionOutput != nullptr) *versionOutput = version;
    return major;
}

qint64 GlobalJavaSettings::javaVersionProbeSpawnCount() {
    return g_javaVersionSpawnAttempts.load(std::memory_order_relaxed);
}

/**
 * @brief 在给定的一组根目录下找 Java：只枚举目录、每个目录探一次 `java.exe`、根目录去重。
 *
 * 为什么只枚举目录：文件条目是目录条目的十几倍（本机 `C:\Program Files` 64438 条里只有
 * 1517 条目录），真正要的东西只可能在一个叫 java.exe 的条目上。旧实现按文件枚举，那 20 s
 * 的预算大半花在跟 Java 毫无关系的几万个文件上。换成目录枚举后条目数降到 5.8%（6007 条），
 * 而候选集**完全不变**：每个 java.exe 都住在某个被枚举到的目录里。
 *
 * 为什么不再按关键词筛路径：旧实现那 8 个关键词（java/jdk/jre/temurin/adoptium/corretto/
 * microsoft/zulu）判的是**完整路径**，而文件名本身就是 java.exe —— 任何候选的路径里必然含
 * "java"，那 8 个条件恒为真，是一段从不生效的死代码。这里按实情处理：目录里有 java.exe
 * 就是候选。
 *
 * NOTE: 认得出版本就不再起进程。候选的版本走 probeJavaMajorVersion()：先读运行时根下的
 * release 文件（`JAVA_VERSION="21.0.5"`），读到就返回；读不到才真的跑一次 `java -version`
 * （超时 perCandidateTimeoutMs）。它自带"路径 + 修改时间"缓存（失败也缓存），所以同一次安装里
 * 反复扫、反复认同一个运行时都不再付钱 —— 原来每扫一次就要为每个候选冷启一次 JVM。
 * 代价是：release 写着某个版本、而那份 java.exe 其实已经坏了时，这里会当它可用；起不来会在
 * 启动那一步报出来，比在这条兜底路径上多冻 20 s 好。
 *
 * NOTE: 20 s 预算保留（所有根共用）。它跑在界面线程上，递归扫的是一棵我们控制不了深浅的树；
 * 只要有一处成环的重解析点、几万个条目，或者一个爬不动的目录，这个循环就会一直转下去 ——
 * 2026-11-18 ci-core 那次就卡在这儿十几分钟（`=== E. Java 运行时选择` 之后一个字都没有，
 * 直到阶段的 900 s 上限把进程杀掉）。放弃时把"目录数 / 遍历 ms / 验证 ms / 起进程次数"
 * 一起打进日志：下次再超时，一眼能看出是哪一半慢。
 *
 * NOTE: 预算管两头。①每探一个候选之前看一眼用了多久，用超了就收手；②**单个候选**的超时
 * 不超过剩下的预算（`perCandidateTimeoutMs` 与剩余取小），所以预算快用完时不会再给一个
 * 候选 1.5 s。最坏情况因此是"预算 + 一个候选"，而不是"预算 + 每个候选都满超时"。
 * 起进程那一趟本身还套着一道线程级 deadline（见 runVersionProbeWithDeadline）：`CreateProcess`
 * 在坏映像上不守 `waitForFinished` 的规矩，只有那道 deadline 拦得住。
 *
 * 限制：预算是在两个目录之间、以及每个候选之前检查的，单个 `QDirIterator::next()` 内部被卡住
 * （网络盘、挂起的重解析点）时这里看不到 —— 那种情况得把搜索挪到工作线程，靠这个循环拦不住。
 */
QString GlobalJavaSettings::findJavaInRoots(const QStringList &rootDirs, int requiredMajor,
                                            ScanStats *stats, const ScanOptions *optionsArg) {
    const ScanOptions defaults;
    const ScanOptions &options = optionsArg != nullptr ? *optionsArg : defaults;
    ScanStats localCounters;
    ScanStats &counters = stats != nullptr ? *stats : localCounters;
    counters = ScanStats{};
    const qint64 spawnsAtStart = javaVersionProbeSpawnCount();

    QElapsedTimer clock;
    clock.start();
    const auto snapshot = [&](qint64 totalMs) {
        counters.walkMs = qMax<qint64>(0, totalMs - counters.verifyMs);
        counters.processSpawns = static_cast<int>(javaVersionProbeSpawnCount() - spawnsAtStart);
    };
    const auto statsText = [&counters] {
        return QStringLiteral("目录 %1 个 / 遍历 %2 ms / 验证 %3 ms / 起进程 %4 次")  // i18n-ignore
            .arg(counters.directories)
            .arg(counters.walkMs)
            .arg(counters.verifyMs)
            .arg(counters.processSpawns);
    };

    // 三个根按真实路径去重：ProgramW6432 在 64 位进程里恒等于 ProgramFiles，
    // 不去重就是同一棵树走两遍、两遍都从这份预算里扣。
    QStringList roots;
    QSet<QString> seenRoots;
    for (const QString &raw : rootDirs) {
        if (raw.isEmpty()) {
            continue;
        }
        const QFileInfo info(raw);
        if (!info.exists() || !info.isDir()) {
            continue;
        }
        QString key = info.canonicalFilePath();
        if (key.isEmpty()) {
            key = info.absoluteFilePath();
        }
// Linux 移植：此分支只在 Windows 目标或指定的 Windows 工具链启用。
#ifdef Q_OS_WIN
        key = key.toCaseFolded();
#endif
        if (seenRoots.contains(key)) {
            continue;
        }
        seenRoots.insert(key);
        roots.append(info.absoluteFilePath());
    }

    // 认得出版本、并且（不限版本 或 主版本对得上）就采用。
    // 单个候选的超时不超过剩下的预算：预算只剩 200 ms 时不该再给一个候选 1.5 s。
    const auto candidateTimeoutMs = [&] {
        const qint64 remaining = options.budgetMs - clock.elapsed();
        const qint64 planned = qMin<qint64>(options.perCandidateTimeoutMs, remaining);
        return planned > 0 ? static_cast<int>(planned) : 1;
    };
    const auto accepts = [&](const QString &candidate) {
        const qint64 verifyStarted = clock.elapsed();
        const int major =
            probeJavaMajorVersion(candidate, nullptr, candidateTimeoutMs(), options.verify);
        counters.verifyMs += clock.elapsed() - verifyStarted;
        if (major <= 0) {
            return false;
        }
        if (requiredMajor >= 0 && major != requiredMajor) return false;
        if (!options.collect) return true;
        options.collect(candidate);
        return false;
    };
    // 预算用完：收手并说清慢在哪一半。返回空 = 这条兜底路径这次不参与。
    const auto giveUpOverBudget = [&] {
        snapshot(clock.elapsed());
        qWarning() << "扫描 Program Files 找 Java 用了"  // i18n-ignore
                   << clock.elapsed()
                   << "ms 还没扫完，放弃这条兜底路径（"  // i18n-ignore
                   << statsText() << "）";
        return QString();
    };

    QString found;
    for (const QString &root : roots) {
        if (clock.elapsed() > options.budgetMs) {
            return giveUpOverBudget();
        }
        // 根目录自己也看一眼（旧实现按文件枚举时，根下的散文件同样会被交出来）。
        const QString atRoot = QDir(root).absoluteFilePath(QLatin1String(kJavaExe));
        ++counters.directories;
        if (QFileInfo::exists(atRoot) && accepts(atRoot)) {
            found = atRoot;
            break;
        }

        // 只枚举目录：每个目录探一次 `dir\java.exe`。Java 要么直接放在运行时根下
        // （Oracle javapath 那种），要么在 `<运行时根>\bin` 下 —— 后者是在枚举到 `bin`
        // 这个目录时命中的，所以"每个目录探一次"覆盖原来的整棵文件枚举，一个候选都不漏。
        QDirIterator it(root, QDir::Dirs | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
        while (it.hasNext()) {
            // 先查预算再取值（同旧实现）：`next()` 内部被挂住时这里看不见，见上面那条限制。
            if (clock.elapsed() > options.budgetMs) {
                return giveUpOverBudget();
            }
            const QString dir = it.next();
            ++counters.directories;
            const QString candidate = QDir(dir).absoluteFilePath(QLatin1String(kJavaExe));
            if (!QFileInfo::exists(candidate)) {
                continue;
            }
            if (accepts(candidate)) {
                found = candidate;
                break;
            }
            // 一个候选认完可能就把预算用光了（它自己就等满了超时）：下一个候选之前先看这一眼，
            // 不然"预算"只管得住遍历，管不住一连串起不来的 JVM。
            if (clock.elapsed() > options.budgetMs) {
                return giveUpOverBudget();
            }
        }
        if (!found.isEmpty()) {
            break;
        }
    }

    snapshot(clock.elapsed());
    if (options.collect) return {};
    if (found.isEmpty()) {
        qDebug() << "扫描常见安装目录找 Java 结束：没找到（" << statsText() << "）";  // i18n-ignore
    } else {
        qDebug() << "扫描常见安装目录找 Java 命中：" << found << "（" << statsText() << "）";  // i18n-ignore
    }
    return found;
}

QStringList GlobalJavaSettings::javaExecutablesInRoots(const QStringList &rootDirs, int maxDepth,
                                                       qint64 budgetMs) {
    QStringList found;
    QSet<QString> seenFiles;
    QSet<QString> seenDirs;
    QList<QPair<QString, int>> pending;
    const auto dirKey = [](const QString &path) {
        QString key = QFileInfo(path).canonicalFilePath();
        if (key.isEmpty()) key = QFileInfo(path).absoluteFilePath();
#ifdef Q_OS_WIN
        key = key.toCaseFolded();
#endif
        return key;
    };
    for (const QString &raw : rootDirs) {
        const QString trimmed = raw.trimmed();
        if (trimmed.isEmpty()) continue;
        const QFileInfo info(trimmed);
        if (!info.exists() || !info.isDir()) continue;
        const QString key = dirKey(info.absoluteFilePath());
        if (seenDirs.contains(key)) continue;
        seenDirs.insert(key);
        pending.append({info.absoluteFilePath(), 0});
    }
    QElapsedTimer clock;
    clock.start();
    constexpr int kMaxCandidates = 400;
    constexpr int kMaxVisitedDirs = 5000;
    int visited = 0;
    for (int i = 0; i < pending.size() && found.size() < kMaxCandidates && visited < kMaxVisitedDirs;
         ++i) {
        if (clock.elapsed() > budgetMs) break;
        const QString dir = pending.at(i).first;
        const int depth = pending.at(i).second;
        const QDir current(dir);
        ++visited;
        const QString candidate = current.absoluteFilePath(QLatin1String(kJavaExe));
        if (QFileInfo::exists(candidate)) {
            QString key = javaFileKey(candidate);
            if (key.isEmpty()) key = QFileInfo(candidate).absoluteFilePath();
            if (!seenFiles.contains(key)) {
                seenFiles.insert(key);
                found.append(QFileInfo(candidate).absoluteFilePath());
            }
        }
        if (depth >= maxDepth) continue;
        for (const QString &name : current.entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
            if (clock.elapsed() > budgetMs) break;
            const QString child = current.absoluteFilePath(name);
            const QString key = dirKey(child);
            if (key.isEmpty() || seenDirs.contains(key)) continue;
            seenDirs.insert(key);
            pending.append({child, depth + 1});
        }
    }
    return found;
}

bool GlobalJavaSettings::addExtraJavaScanDir(const QString &dir) {
    const QString trimmed = dir.trimmed();
    if (trimmed.isEmpty()) return false;
    const QFileInfo info(trimmed);
    if (!info.exists() || !info.isDir()) return false;
    QString canonical = info.canonicalFilePath();
    if (canonical.isEmpty()) canonical = info.absoluteFilePath();
    const QString key = [&canonical] {
        QString value = canonical;
#ifdef Q_OS_WIN
        value = value.toCaseFolded();
#endif
        return value;
    }();
    for (const QString &existing : m_extraScanDirs) {
        const QFileInfo existingInfo(existing);
        QString existingKey = existingInfo.canonicalFilePath();
        if (existingKey.isEmpty()) existingKey = existingInfo.absoluteFilePath();
#ifdef Q_OS_WIN
        existingKey = existingKey.toCaseFolded();
#endif
        if (existingKey == key) return false;
    }
    m_extraScanDirs.append(canonical);
    return true;
}


GlobalJavaSettings::GlobalJavaSettings(QObject *parent)
    : QObject(parent),
      m_xmx(defaultXmxMb())  // 4GB
      ,
      m_xms(kBuiltinXmsMb)  // 1GB
{
    // load() 里读回的 Xmx/Xms 可能是盘上存的值（手动档），也可能之后被自动档重算掉
    // （第一次读设置页或第一次启动时）。构造函数这里只保证"没读过盘之前也是合法值"。
    load();
}

QString GlobalJavaSettings::javaPath() const { return m_javaPath; }

EffectiveJavaSettings GlobalJavaSettings::effective() const {
    EffectiveJavaSettings settings;
    settings.javaPath = m_javaPath;
    settings.autoJava = m_autoSelectJava;
    settings.xmx = m_xmx;
    settings.xms = m_xms;
    settings.autoMemory = m_memoryAuto;
    settings.extraJvmArgs = m_extraJvmArgs;
    settings.garbageCollector = m_gcMode;
    return settings;
}

void GlobalJavaSettings::setJavaPath(const QString &path) { m_javaPath = path; }

int GlobalJavaSettings::xmx() const { return m_xmx; }

void GlobalJavaSettings::setXmx(int mbytes) { m_xmx = qMax(256, mbytes); }

int GlobalJavaSettings::xms() const { return m_xms; }

void GlobalJavaSettings::setXms(int mbytes) { m_xms = qMax(128, mbytes); }

QString GlobalJavaSettings::extraJvmArgs() const { return m_extraJvmArgs; }

void GlobalJavaSettings::setExtraJvmArgs(const QString &args) { m_extraJvmArgs = args; }

void GlobalJavaSettings::setJavaDownloadSource(const QString &source) {
    m_javaDownloadSource = normalizeJavaDownloadSource(source);
}

void GlobalJavaSettings::load() {
    QSettings settings;
    m_javaPath = settings.value(kJavaPath).toString();
    // NOTE: 这两个数**读回来也要过一遍钳位**。盘上那份不能当成可信的（这条规矩在
    // LauncherSettings 那边写得很清楚：宽高、标题读侧写侧都钳），直接 toInt() 赋给成员
    // 就少了这一道。
    // 翻车的例子：注册表 HKCU\Software\WTFML\WTFML\Java\Xmx 被手改成 0（或者一个非数字
    // 串 —— QVariant→int 失败同样是 0）→ 界面那格被 setRange 夹出下限、那行说明文字里
    // 是 **0 MB**、真正发给 JVM 的却是 resolveJavaSettings 钳出来的 256m：**三处数字
    // 互不相同**。更糟的是启动链发现"最小值 > 最大值"之后会 save()，把这个坏值**自己
    // 写回注册表** —— 从此它就活下来了，用户改回来都难对得上账。
    // NOTE: 钳位的唯一出处是 setXmx()/setXms()（256 / 128 那两道下限写在它们里面），
    // 所以这里用 setter 而不是自己再写一遍 qMax。
    // NOTE: 认不出数字（ok == false）时**要说一声**：静默把用户的值换成下限，和"识别失败
    // 装作没事"是同一个毛病。这一行进日志文件（安装 handler 之后就有落点）。
    bool okXmx = false;
    bool okXms = false;
    const int rawXmx = settings.value(kXmx, m_xmx).toInt(&okXmx);
    const int rawXms = settings.value(kXms, m_xms).toInt(&okXms);
    if (!okXmx || !okXms) {
        qWarning() << "内存设置读出来不是数字，已按下限处理：Xmx" << rawXmx << "Xms" << rawXms;
    }
    setXmx(rawXmx);
    setXms(rawXms);
    const QString gcKey = QString::fromLatin1(kGcMode);
    const QString extraArgsKey = QString::fromLatin1(kExtraArgs);
    const bool hadGcKey = settings.contains(gcKey);
    m_gcMode = normalizeJavaGarbageCollector(settings.value(gcKey, m_gcMode).toString());
    m_extraJvmArgs = settings.value(extraArgsKey).toString();
    // 老版本把默认的 -XX:+UseG1GC 写在 ExtraArgs 里；第一次读到没有 GcMode 的配置时
    // 把其中的 GC 选择挪进档位、从额外参数里去掉，避免升级后两个回收器打架。
    if (!hadGcKey) {
        const QHash<QString, QString> flags{
            {QStringLiteral("-XX:+UseG1GC"), QStringLiteral("g1")},
            {QStringLiteral("-XX:+UseZGC"), QStringLiteral("zgc")},
            {QStringLiteral("-XX:+UseShenandoahGC"), QStringLiteral("shenandoah")},
            {QStringLiteral("-XX:+UseParallelGC"), QStringLiteral("parallel")},
            {QStringLiteral("-XX:+UseSerialGC"), QStringLiteral("serial")}};
        QStringList remaining;
        QString moved;
        for (const QString &token :
             m_extraJvmArgs.split(QRegularExpression(QStringLiteral("\\s+")), Qt::SkipEmptyParts)) {
            if (moved.isEmpty() && flags.contains(token)) {
                moved = flags.value(token);
                continue;
            }
            remaining.append(token);
        }
        if (!moved.isEmpty()) {
            m_gcMode = moved;
            m_extraJvmArgs = remaining.join(QLatin1Char(' '));
        }
    }
    m_javaDownloadSource = normalizeJavaDownloadSource(
        settings.value(QString::fromLatin1(kDownloadSource), m_javaDownloadSource).toString());
    m_extraScanDirs.clear();
    for (const QString &raw : settings.value(QString::fromLatin1(kScanDirs)).toStringList()) {
        const QFileInfo info(raw.trimmed());
        if (!info.exists() || !info.isDir()) continue;
        QString canonical = info.canonicalFilePath();
        if (canonical.isEmpty()) canonical = info.absoluteFilePath();
        bool duplicate = false;
        for (const QString &existing : m_extraScanDirs) {
#ifdef Q_OS_WIN
            if (existing.compare(canonical, Qt::CaseInsensitive) == 0) {
#else
            if (existing == canonical) {
#endif
                duplicate = true;
                break;
            }
        }
        if (!duplicate) m_extraScanDirs.append(canonical);
    }
    // 默认值取成员当前值（构造时是 true）：注册表里没这一项就落到"自动"。
    m_autoSelectJava = settings.value(kAutoSelect, m_autoSelectJava).toBool();

    // 「内存分配」自动档：没有这个键 = 手动档，读回 false。
    m_memoryAuto = settings.value(kMemoryAuto, m_memoryAuto).toBool();

    // 自动档之前的现场：没有这两个键（老配置 / 从没开过自动）就拿刚刚读回来的 Xmx/Xms
    // 当现场 —— 那是用户当前真正在用的值，切回手动时至少不会凭空改成内置默认值。
    bool okManualXmx = false;
    bool okManualXms = false;
    const int rawManualXmx = settings.value(kManualXmx, m_xmx).toInt(&okManualXmx);
    const int rawManualXms = settings.value(kManualXms, m_xms).toInt(&okManualXms);
    m_manualXmx = okManualXmx ? qMax(256, rawManualXmx) : m_xmx;
    m_manualXms = okManualXms ? qMax(128, rawManualXms) : m_xms;
    if (m_manualXms > m_manualXmx) {
        m_manualXms = m_manualXmx;
    }

    // 提醒总闸：没有这个键（老配置）就落到成员默认值 true ——
    // 这类不匹配一律提醒。
    m_warnVersionMismatch = settings.value(kWarnVersionMismatch, m_warnVersionMismatch).toBool();

    // 从这一刻起，"盘上该是什么"就是这一份。save() 只写与它不同的项 —— 全局设置
    // 是几份启动器共用的注册表，整份写回会把别人刚改的一项打回去（见 .hpp 里那条 NOTE）。
    // 放在最后：前面归一化（钳位、手改坏值的兜底）都已经落进成员了。
    m_persisted = persistedValues();
}

QVariantMap GlobalJavaSettings::persistedValues() const {
    // 键名 → 值，和以前 save() 里那张逐条 setValue 的表一一对应。
    QVariantMap values;
    values.insert(QString::fromLatin1(kJavaPath), m_javaPath);
    values.insert(QString::fromLatin1(kXmx), QVariant(m_xmx));
    values.insert(QString::fromLatin1(kXms), QVariant(m_xms));
    values.insert(QString::fromLatin1(kExtraArgs), m_extraJvmArgs);
    values.insert(QString::fromLatin1(kGcMode), m_gcMode);
    values.insert(QString::fromLatin1(kDownloadSource), m_javaDownloadSource);
    values.insert(QString::fromLatin1(kScanDirs), m_extraScanDirs);
    values.insert(QString::fromLatin1(kAutoSelect), QVariant(m_autoSelectJava));
    values.insert(QString::fromLatin1(kMemoryAuto), QVariant(m_memoryAuto));
    values.insert(QString::fromLatin1(kManualXmx), QVariant(m_manualXmx));
    values.insert(QString::fromLatin1(kManualXms), QVariant(m_manualXms));
    values.insert(QString::fromLatin1(kWarnVersionMismatch), QVariant(m_warnVersionMismatch));
    return values;
}

void GlobalJavaSettings::save() const {
    const QVariantMap now = persistedValues();
    QVariantMap changed;
    for (auto it = now.cbegin(); it != now.cend(); ++it) {
        if (m_persisted.value(it.key()) != it.value()) {
            changed.insert(it.key(), it.value());
        }
    }
    if (changed.isEmpty()) {
        return;
    }

    // 走 SettingsSyncRetry：理由和 LauncherSettings::save() 那条一样（Windows 上一次
    // AccessError 就把这一次改动丢了），重试只落在这一批改过的键上。
    QString fileName;
    int attempts = 0;
    bool wroteAnything = false;
    const bool ok = SettingsSyncRetry::write(
        [&](QSettings &settings) {
            // 自动档算出来的 Xmx/Xms 是"会自己变的"：另一扇窗可能在我们算完之后把档位
            // 切回手动，并把用户要的那一对写回盘。这时再把自动值写下去，就是拿自动值
            // 盖掉手动现场（症状：切回手动后内存显示成自动算的那个数 —— 2026-11-04
            // mw_check 那条间歇失败）。
            //
            // 判据：**本对象上一次保存时是自动档**（`m_persisted`）而**现在盘上是手动档**
            // —— 说明档位是别人改的，这两格不归我们写。刚由手动切自动的那一发 `wasAuto`
            // 还是假，不受影响（那一发要写的正是 ManualXmx / ManualXms 与 MemoryAuto）。
            // 每次尝试都重新读盘：重试发生在几十毫秒之后，那时盘上的档位可能已经变了。
            const bool staleAutoWriter =
                m_persisted.value(QString::fromLatin1(kMemoryAuto)).toBool()
                && !settings.value(QString::fromLatin1(kMemoryAuto), false).toBool();
            wroteAnything = false;
            for (auto it = changed.cbegin(); it != changed.cend(); ++it) {
                if (staleAutoWriter
                    && (it.key() == QLatin1String(kXmx) || it.key() == QLatin1String(kXms))) {
                    continue;
                }
                settings.setValue(it.key(), it.value());
                wroteAnything = true;
            }
        },
        &fileName, &attempts);
    if (!ok) {
        // 和 LauncherSettings::save() 同一条：失败时基线不推进，下一次保存会重试。
        qWarning() << "GlobalJavaSettings: 写入 Java 设置失败（已试" << attempts
                   << "次），未推进已保存基线：" << fileName;
        return;
    }
    if (!wroteAnything) {
        return;
    }
    m_persisted = now;
}

void GlobalJavaSettings::setWarnVersionMismatch(bool warn) {
    m_warnVersionMismatch = warn;
    // 立刻落盘的理由和 setAutoMemory() 一样：界面上就这么一个勾选框，没有「应用」按钮。
    save();
}

bool GlobalJavaSettings::usesDefaultMemory() const {
    if (m_memoryAuto || m_xmx != kBuiltinXmxMb || m_xms != kBuiltinXmsMb) return false;
    const QSettings settings;
    return !settings.contains(kMemoryAuto) && !settings.contains(kXmx) && !settings.contains(kXms);
}

void GlobalJavaSettings::setAutoMemory(bool autoMemory) {
    // 只有"手动 → 自动"这一下要记现场。已经在自动档上再调一次 true 不能把现场覆盖成
    // 自动算出来的那个数 —— 用户切回手动时想拿回的是**开自动之前**的值。
    if (autoMemory && !m_memoryAuto) {
        m_manualXmx = m_xmx;
        m_manualXms = m_xms;
    }
    m_memoryAuto = autoMemory;
    // 和 setLauncherBehaviour() 一样：改完立刻落盘。注意**不在这里重算** Xmx/Xms ——
    // 从手动切到自动时由 refreshSuggestedMemory() 算；切回手动走 restoreManualMemory()。
    save();
}

void GlobalJavaSettings::restoreManualMemory() {
    m_memoryAuto = false;
    setXmx(m_manualXmx);
    setXms(m_manualXms);
    if (m_xms > m_xmx) {
        m_xms = m_xmx;
    }
    save();
}

int GlobalJavaSettings::recommendedPackXmxMb(qint64 totalMb, int modCount,
                                             int packRecommendedMb, int packMinimumMb) {
    const bool largePack = modCount >= kLargePackModCount;
    if (!largePack && packRecommendedMb <= 0 && packMinimumMb <= 0) return 0;

    qint64 budget = qMax<qint64>(0, totalMb) / 4 + (modCount >= 64 ? 512 : 0);
    if (packRecommendedMb > 0) {
        budget = packRecommendedMb;
    } else if (largePack) {
        budget = qMax(budget, kPackFitInterceptMb + qint64(kPackFitMbPerMod) * modCount);
    }
    if (packRecommendedMb <= 0) budget = qMin(budget, qint64(kAutoXmxMaxMb));
    budget = qBound(qint64(MemoryBudget::minimumPackLaunchMb), qMax(budget, qint64(packMinimumMb)),
                    qint64(MemoryBudget::maximumDeclaredPackHeapMb));
    return roundDownToStep(budget + kAutoStepMb - 1);
}

int GlobalJavaSettings::suggestXmxMb(qint64 totalMb, qint64 availableMb, int modCount,
                                      int packRecommendedMb, int packMinimumMb) {
    const int packTarget = recommendedPackXmxMb(totalMb, modCount, packRecommendedMb, packMinimumMb);
    if (totalMb <= 0 && (availableMb <= 0 || packTarget <= 0)) return kBuiltinXmxMb;

    const qint64 measuredAvailable = totalMb > 0 ? qMin(totalMb, availableMb) : availableMb;
    qint64 budget = packTarget;
    if (packTarget > 0) {
        const qint64 cap = measuredAvailable >= 0 ? MemoryBudget::packHeapLimitMb(measuredAvailable)
                                                  : totalMb / 2;
        budget = qMin(budget, cap);
    } else {
        budget = qBound(qint64(kAutoXmxMinMb), totalMb / 4 + (modCount >= 64 ? 512 : 0),
                        qint64(kAutoXmxMaxMb));
        budget = qMin(budget, totalMb / 2);
        if (measuredAvailable > 0) budget = qMin(budget, measuredAvailable / 2);
    }
    // 但绝不小于 JVM 侧的下限（setXmx 会钳到 256）：返回一个会被 setter 悄悄改掉的值，
    // 就是"界面显示的和实际用的不一致"。
    return qMax(roundDownToStep(budget), 256);
}

int GlobalJavaSettings::suggestXmsMb(int xmxMb) {
    // Xms 给 Xmx 的四分之一：太小会一直扩容（常见的卡顿来源），太大等于一启动就占满。
    //
    // Xms **必须** <= Xmx，否则 JVM 直接起不来：
    // Error occurred during initialization of VM
    // Initial heap size set to a larger value than the maximum heap size
    // 所以下限和上限要一起排好序再夹：Xmx 比 512 还小的时候（setXmx 的下限是 256），
    // 下限得跟着退到 Xmx 上，直接写 qBound(512, x, xmx) 会变成 min > max，取到的值没有意义。
    const int xmx = qMax(xmxMb, 256);
    const int upper = qMin(xmx, kAutoXmsMaxMb);
    const int quarter = roundDownToStep(xmx / 4);
    return qBound(qMin(kAutoXmsMinMb, upper), quarter, upper);
}

SystemMemory::Usage GlobalJavaSettings::refreshSuggestedMemory() {
    const SystemMemory::Usage usage = SystemMemory::read();
    if (!m_memoryAuto) {
        // 手动档：读还是要读（界面拿它写说明），但一个数字都不许动。
        return usage;
    }
    setXmx(suggestXmxMb(usage.totalMb, usage.availableMb));
    setXms(suggestXmsMb(m_xmx));
    return usage;
}

int GlobalJavaSettings::majorVersionFromReleaseFile(const QString &releaseText) {
    // release 文件是 KEY="value" 一行一条，版本那条叫 JAVA_VERSION：
    // Java 9+ : JAVA_VERSION="21.0.7"
    // Java 8 : JAVA_VERSION="1.8.0_422"
    // 刻意**只认带引号的 JAVA_VERSION=** 这一种写法：同一个文件里还有
    // JAVA_VERSION_DATE、MODULES 之类的行，宽泛地找 "version" 会撞上它们。
    // 找不到就返回 -1，调用方退回真的跑一次 java -version，不猜。
    static const QRegularExpression regex(QStringLiteral("JAVA_VERSION=\"([^\"]+)\""));
    const QRegularExpressionMatch match = regex.match(releaseText);
    if (!match.hasMatch()) {
        return -1;
    }
    return majorFromVersionString(match.captured(1));
}

QMap<int, QString> GlobalJavaSettings::scanLocalJavaVersions() {
    auto versions = scanLocalJavaVersions(AppPaths::javaDir());
    visitLegacyJava([&](const QString &path, int major) {
        if (!versions.contains(major)) versions.insert(major, path);
    });
    return versions;
}

QMap<int, QString> GlobalJavaSettings::scanLocalJavaVersions(const QString &javaDir) {
    // NOTE: 定义处按 C++ 的规矩不写 static（.hpp 里那一声才作数）。它是 static 的：
    // 扫的是这台机器上有什么，不读也不写这个对象的任何状态。
    QMap<int, QString> versions;

    for (const QString &javaExe : javaPathsInRuntimeDir(javaDir)) {
        const int majorVersion = probeJavaMajorVersion(javaExe);
        if (majorVersion > 0) versions[majorVersion] = javaExe;
    }

    for (const QString &path : addedJavaPaths()) {
        const int major = probeJavaMajorVersion(path);
        if (major > 0 && !versions.contains(major)) versions.insert(major, path);
    }

    // 原版启动器已经下载好的运行时（jre-legacy / java-runtime-*）同样可以复用，
    // 省掉一次完整下载。这里用 first-wins，优先保留启动器自己下载的那一份。
    const QMap<QString, VanillaRuntime> vanillaComponents = scanVanillaRuntimeComponents();
    for (auto it = vanillaComponents.cbegin(); it != vanillaComponents.cend(); ++it) {
        const VanillaRuntime &runtime = it.value();
        if (!versions.contains(runtime.majorVersion)) {
            qDebug() << "Reusing vanilla launcher runtime" << it.key() << "for Java"
                     << runtime.majorVersion;
            versions[runtime.majorVersion] = runtime.exe;
        }
    }

    const auto addCandidate = [&](const QString &path) {
        if (path.isEmpty() || !QFileInfo::exists(path)) return;
        const int major = probeJavaMajorVersion(path);
        if (major > 0 && !versions.contains(major)) {
            versions.insert(major, QFileInfo(path).absoluteFilePath());
        }
    };
    // 用户显式添加的扫描目录和常见安装位置（另一块盘上的 D:\\Java 这类）排在环境变量之前，
    // 环境变量和 PATH 再排后面；每一档都是 first-wins，不覆盖启动器自管的那一份。
    for (const QString &candidate : javaExecutablesInRoots(externalJavaScanRoots())) {
        addCandidate(candidate);
    }
    for (const char *variable : {"JAVA_HOME", "JDK_HOME"}) {
        const QString home = qEnvironmentVariable(variable);
        if (!home.isEmpty()) addCandidate(QDir(home).absoluteFilePath(QLatin1String(kJavaBin)));
    }
    addCandidate(QStandardPaths::findExecutable(QStringLiteral("java")));
    return versions;
}

QStringList GlobalJavaSettings::addedJavaPaths() {
    return QSettings().value(QLatin1String(kAddedPaths)).toStringList();
}

bool GlobalJavaSettings::setJavaRegistered(const QString &absolutePath, bool registered) {
    const QString path = QDir::cleanPath(QDir::fromNativeSeparators(absolutePath));
    if (!QDir::isAbsolutePath(path) || QFileInfo(path).fileName().compare(
            QLatin1String(kJavaExe), JavaPathRules::sensitivity) != 0) return false;
    return SettingsSyncRetry::write([&](QSettings &settings) {
        const QString key = QLatin1String(kAddedPaths);
        QStringList paths = settings.value(key).toStringList();
        if (paths.contains(path, JavaPathRules::sensitivity) == registered) return;
        if (registered) paths.append(path);
        else paths.removeIf([&](const QString &p) { return !p.compare(path, JavaPathRules::sensitivity); });
        if (paths.isEmpty()) settings.remove(key);
        else settings.setValue(key, paths);
    });
}

QString GlobalJavaSettings::javaDetails(const QString &path) {
    QString version;
    if (probeJavaMajorVersion(path, &version) <= 0) return {};
    QStringList parts;
    for (const QString &key : {QStringLiteral("JAVA_VERSION"), QStringLiteral("IMPLEMENTOR"),
                               QStringLiteral("OS_ARCH")}) {
        const auto match = QRegularExpression(QStringLiteral("(?:^|\\n)%1=\"([^\"\\r\\n]+)\"").arg(key)).match(version);
        if (match.hasMatch()) parts.append(match.captured(1));
    }
    if (parts.isEmpty()) return version.section(QLatin1Char('\n'), 0, 0).simplified();
    return parts.join(QStringLiteral(" · "));
}

namespace {
// 仅缓存常见安装目录中的路径。每次打开仍检查文件是否存在，显式检测时重新遍历。
QStringList commonJavaPaths(bool refresh) {
    static QMutex mutex;
    static QElapsedTimer age;
    static QStringList roots, paths;
    QMutexLocker lock(&mutex);
    const auto current = commonJavaRoots();
    if (!refresh && roots == current && age.isValid() && age.elapsed() < 120000) return paths;
    roots = current;
    paths.clear();
    GlobalJavaSettings::ScanOptions options;
    options.collect = [](const QString &path) { paths.append(path); };
    GlobalJavaSettings::findJavaInRoots(roots, -1, nullptr, &options);
    age.start();
    return paths;
}
}

QMap<int, QStringList> GlobalJavaSettings::scanAvailableJavaPaths(const QString &javaDir, bool refresh,
                                                                const QString &pinned) {
    QMap<int, QStringList> versions;
    QSet<QString> files;
    QMap<int, QSet<QString>> seen;
    QStringList forwarders;
    const auto add = [&](const QString &path, int knownMajor = -1, bool explicitPath = false) {
        if (path.isEmpty()) return;
        const QFileInfo file(path);
        if (!file.isFile()) return;
#ifdef Q_OS_WIN
        // 自动发现的转发入口排最后，优先展示有 release、可查看发行商的实际安装。
        if (!explicitPath && isOracleJavaPath(file.absoluteFilePath())) {
            forwarders.append(path);
            return;
        }
#else
        Q_UNUSED(explicitPath);
#endif
        QString key = javaFileKey(path);
        if (key.isEmpty() || files.contains(key)) return;
        files.insert(key);
        QString home;
        const int major = knownMajor > 0 ? knownMajor : probeJavaMajorVersion(path, nullptr, 5000, {}, &home);
        if (major <= 0) return;
        // java.home 只和独立发现的候选做比较，不访问它给出的路径，也不拿它替换启动命令。
        if (!home.isEmpty() && QDir::isAbsolutePath(home)) {
            key = QDir::cleanPath(home + QStringLiteral("/bin/java.exe")).toCaseFolded();
        }
        if (seen[major].contains(key)) return;
        seen[major].insert(key);
        versions[major].append(file.absoluteFilePath());
    };
    add(pinned, -1, true);
    for (const QString &path : addedJavaPaths()) add(path, -1, true);
    for (const QString &path : javaPathsInRuntimeDir(javaDir)) add(path);
    if (javaDir == AppPaths::javaDir()) visitLegacyJava(add);
    const auto vanilla = scanVanillaRuntimeComponents();
    for (const VanillaRuntime &runtime : vanilla) add(runtime.exe, runtime.majorVersion);
    for (const QString &path : javaExecutablesInRoots(externalJavaScanRoots())) add(path);
    for (const char *variable : {"JAVA_HOME", "JDK_HOME"}) {
        const QString home = qEnvironmentVariable(variable);
        if (!home.isEmpty()) add(QDir(home).absoluteFilePath(QLatin1String(kJavaBin)));
    }
    add(QStandardPaths::findExecutable(QStringLiteral("java")));
    for (const QString &path : commonJavaPaths(refresh)) add(path);
    for (const QString &path : std::as_const(forwarders)) add(path, -1, true);
    return versions;
}

QString GlobalJavaSettings::pickMinimalJavaAtLeast(int requiredMajor,
                                                   const QMap<int, QString> &candidates) {
    if (requiredMajor <= 0) {
        return QString();
    }
    // QMap 是按 key 升序走的，所以**第一个**够新的就是最小的那个，直接返回。
    for (auto it = candidates.cbegin(); it != candidates.cend(); ++it) {
        if (it.key() >= requiredMajor && !it.value().isEmpty()) {
            return it.value();
        }
    }
    return QString();
}

bool GlobalJavaSettings::installerJavaFor(int requiredMajor, const QString &configuredPath,
                                          QString *javaPathOut, QString *reasonOut) {
    const int minimumMajor = qMax(1, requiredMajor);
    const QString configuredExecutable = javaExecutablePath(configuredPath);
    const int configuredMajor = probeJavaMajorVersion(configuredExecutable);
    if (configuredMajor >= minimumMajor) {
        if (javaPathOut != nullptr) *javaPathOut = configuredExecutable;
        return true;
    }

    QMap<int, QString> candidates = scanLocalJavaVersions();
    const auto addCandidate = [&candidates](const QString &path) {
        const int major = probeJavaMajorVersion(path);
        if (major > 0 && !candidates.contains(major)) {
            candidates.insert(major, path);
        }
    };
    addCandidate(QStandardPaths::findExecutable(QStringLiteral("java")));
    for (const char *var : {"JAVA_HOME", "JDK_HOME"}) {
        const QString home = qEnvironmentVariable(var);
        if (!home.isEmpty()) {
            addCandidate(QDir(home).absoluteFilePath(QLatin1String(kJavaBin)));
        }
    }

#ifdef Q_OS_LINUX
    for (const QString &root : commonJavaRoots()) {
        for (const QString &path : javaPathsInRuntimeDir(root)) addCandidate(path);
    }
#endif
    const QString picked = pickMinimalJavaAtLeast(minimumMajor, candidates);
    if (picked.isEmpty()) {
        int highest = 0;
        for (auto it = candidates.cbegin(); it != candidates.cend(); ++it) {
            highest = qMax(highest, it.key());
        }
        qWarning() << "No Java" << requiredMajor << "for the installer; configured:"
                   << configuredPath << "highest local:" << highest;
        if (reasonOut != nullptr) {
            const QString configured = configuredMajor > 0
                ? QStringLiteral("Java %1").arg(configuredMajor)
                : QCoreApplication::translate("GlobalJavaSettings", "版本未知");
            const QString highestText = highest > 0
                ? QStringLiteral("Java %1").arg(highest)
                : QCoreApplication::translate("GlobalJavaSettings", "无");
            *reasonOut = requiredMajor > 0
                ? QCoreApplication::translate("GlobalJavaSettings", "此版本需要 Java %1；当前使用：%2；检测到的最高版本：%3。\n\n请安装 Java %1，或在设置中指定 Java 路径。")
                    .arg(requiredMajor)
                    .arg(configured)
                    .arg(highestText)
                : QCoreApplication::translate("GlobalJavaSettings", "未找到可用的 Java。请安装 Java 或指定 java.exe 的路径。");
        }
        if (javaPathOut != nullptr) javaPathOut->clear();
        return false;
    }
    if (javaPathOut != nullptr) {
        *javaPathOut = picked;
    }
    return true;
}

bool GlobalJavaSettings::serverJavaFor(int requiredMajor, const QString &configuredPath, bool automatic,
                                       QString *javaPathOut, QString *reasonOut) {
    if (javaPathOut) javaPathOut->clear();
    if (reasonOut) reasonOut->clear();
    if (!automatic) {
        const QString executable = javaExecutablePath(configuredPath);
        const int major = probeJavaMajorVersion(executable);
        if (major <= 0) {
            if (reasonOut) *reasonOut = QCoreApplication::translate("GlobalJavaSettings",
                "指定的 Java 不可用。请在服务端启动设置或 Java 管理中检查路径。");
            return false;
        }
        if (major < requiredMajor) {
            if (reasonOut) *reasonOut = QCoreApplication::translate("GlobalJavaSettings",
                "此服务端需要 Java %1，指定的版本为 Java %2。请更换指定的 Java，或改为自动选择。")
                .arg(requiredMajor).arg(major);
            return false;
        }
        if (javaPathOut) *javaPathOut = executable;
        return true;
    }
    if (requiredMajor <= 0) return installerJavaFor(0, configuredPath, javaPathOut, reasonOut);

    EffectiveJavaSettings settings;
    settings.javaPath = configuredPath;
    if (!ensureJavaForVersion(settings, requiredMajor, QString(), true, nullptr, false, false)) {
        if (reasonOut) *reasonOut = QCoreApplication::translate("GlobalJavaSettings",
            "未找到 Java %1。请在「Java 管理」中下载，或在服务端启动设置中指定 Java。").arg(requiredMajor);
        return false;
    }
    if (javaPathOut) *javaPathOut = settings.javaPath;
    return true;
}

bool GlobalJavaSettings::downloadJavaFromMojang(
    int majorVersion, QString *javaPathOut,
    const std::function<void(qint64 done, qint64 total)> &progress,
    const std::atomic_bool *cancel) {
    if (cancelRequested(cancel)) return false;
#ifndef Q_OS_LINUX
    // 先试清华 TUNA 镜像：国内网络里 Adoptium API 也许能通，但 GitHub release 的下载
    // 十有八九被掐（`Connection closed`）；镜像里是同一批 Temurin 资产。
    if (const QUrl mirror = tunaJdkUrl(majorVersion); mirror.isValid()) {
        qInfo() << "改从清华 TUNA 镜像安装 Java" << majorVersion;
        if (installZipRuntime(mirror, AppPaths::javaVersionDir(majorVersion), majorVersion,
                              javaPathOut, progress, cancel)) {
            return true;
        }
        if (cancelRequested(cancel)) return false;
    }
#endif
    qDebug() << "Starting Java download from Adoptium for version:" << majorVersion;

    // Use Adoptium API to download Java
#ifdef Q_OS_LINUX
    if (QSysInfo::currentCpuArchitecture() != QLatin1String("x86_64")) return false;
    const QString apiUrl = QStringLiteral("https://api.adoptium.net/v3/assets/latest/%1/hotspot?os=linux&architecture=x64")
                               .arg(majorVersion);
#else
    const QString apiUrl =
        QString("https://api.adoptium.net/v3/assets/latest/%1/hotspot").arg(majorVersion);
#endif
    qDebug() << "Fetching from Adoptium API:" << apiUrl;

    QNetworkAccessManager manager;
    QNetworkRequest request(apiUrl);
    // 同 downloadFileToLocal()：这一路也是 UI 线程上的同步请求，没有截止的话
    // 对端连上不发数据就永远回不来（这个请求只是取一份 JSON，30 秒足够）。
    // 排队与截止交给 `RequestBudget::ControlGet`（与其它元数据请求共用 Control 名额）；
    // 30 秒现在是「排队 + 传输」的合计 —— 这一路本来就阻塞等待，收场没变。
    QByteArray body;
    QString problem;
    QEventLoop loop;
    {
        // 只为了给作业一个主人：这一路没有现成的 QObject 可以挂。
        QObject owner;
        RequestBudget::ControlGet::start(
            &owner, &manager, request, 30000,
            [&](QNetworkReply *reply, const QString &jobError) {
                if (reply == nullptr) {
                    problem = jobError;
                } else {
                    body = reply->readAll();
                    problem = reply->error() == QNetworkReply::NoError ? QString()
                                                                       : reply->errorString();
                    reply->deleteLater();
                }
                loop.quit();
            });
        QTimer cancelCheck;
        if (cancel != nullptr) {
            QObject::connect(&cancelCheck, &QTimer::timeout, &loop, [&] {
                if (cancelRequested(cancel)) loop.quit();
            });
            cancelCheck.start(100);
        }
        if (!cancelRequested(cancel)) loop.exec();
    }
    if (cancelRequested(cancel)) return false;

#ifdef Q_OS_LINUX
    if (!problem.isEmpty()) {
        qWarning().noquote() << "Adoptium metadata request failed:" << problem;
        return false;
    }
    QJsonObject jdk;
    QJsonObject jre;
    const QJsonArray assets = QJsonDocument::fromJson(body).array();
    for (const QJsonValue &item : assets) {
        const QJsonObject binary = item.toObject().value(QStringLiteral("binary")).toObject();
        if (binary.value(QStringLiteral("os")).toString() != QLatin1String("linux") ||
            binary.value(QStringLiteral("architecture")).toString() != QLatin1String("x64")) continue;
        const QJsonObject package = binary.value(QStringLiteral("package")).toObject();
        const auto kind = binary.value(QStringLiteral("image_type")).toString();
        if (kind == QLatin1String("jre") && jre.isEmpty()) jre = package;
        if (kind == QLatin1String("jdk") && jdk.isEmpty()) jdk = package;
    }
    for (const auto &package : {jre, jdk}) {
        const QUrl url(package.value(QStringLiteral("link")).toString());
        const QString checksum = package.value(QStringLiteral("checksum")).toString();
        static const QRegularExpression sha256(QStringLiteral("^[0-9A-Fa-f]{64}$"));
        if (!url.path().endsWith(QLatin1String(".tar.gz")) || !sha256.match(checksum).hasMatch()) continue;
        const QByteArray sha = QByteArray::fromHex(checksum.toLatin1());
        static const QRegularExpression archiveName(QStringLiteral("^OpenJDK[0-9]+U-(jre|jdk)_x64_linux_hotspot_[A-Za-z0-9._-]+\\.tar\\.gz$"));
        const auto name = url.fileName();
        const auto match = archiveName.match(name);
        if (match.hasMatch()) {
            const QUrl mirror(QStringLiteral("https://mirrors.tuna.tsinghua.edu.cn/Adoptium/%1/%2/x64/linux/%3")
                                  .arg(QString::number(majorVersion), match.captured(1), name));
            qInfo() << "Downloading Linux Java runtime" << majorVersion << mirror;
            if (installLinuxRuntime(mirror, sha, majorVersion, javaPathOut, progress, cancel)) return true;
        }
        if (cancelRequested(cancel)) return false;
        qInfo() << "Downloading Linux Java runtime" << majorVersion << url;
        if (installLinuxRuntime(url, sha, majorVersion, javaPathOut, progress, cancel)) return true;
        if (cancelRequested(cancel)) return false;
    }
    return false;
#else
    if (!problem.isEmpty()) {
        qDebug() << "Network error fetching from Adoptium API:" << problem;
        if (cancelRequested(cancel)) return false;
        return downloadMicrosoftRuntime(majorVersion, javaPathOut, progress, cancel);
    }

    qDebug() << "Adoptium API response received successfully";
    QJsonDocument doc = QJsonDocument::fromJson(body);

    QJsonArray assets = doc.array();
    if (assets.isEmpty()) {
        qDebug() << "No assets found in Adoptium API response";
        if (cancelRequested(cancel)) return false;
        return downloadMicrosoftRuntime(majorVersion, javaPathOut, progress, cancel);
    }

    // 在 Windows x64 的包里挑一个：优先 JRE，没有 JRE 才退到 JDK（见下面的 downloadUrl 选取）
    QString downloadUrl;
    QString downloadChecksum;
    QString jreUrl;
    QString jreChecksum;
    QString jdkUrl;
    QString jdkChecksum;
    for (const QJsonValue &asset : assets) {
        QJsonObject assetObj = asset.toObject();
        QJsonObject binary = assetObj["binary"].toObject();

        QString os = binary["os"].toString();
        QString arch = binary["architecture"].toString();
        QString imageType = binary["image_type"].toString();

        // Linux 移植：Adoptium 的二进制筛选固定为 Windows x64，平台与架构需要随宿主切换。
        if (os == "windows" && arch == "x64") {
            QJsonObject package = binary["package"].toObject();
            const QString link = package["link"].toString();
            if (link.isEmpty()) {
                continue;
            }
            const QString checksum = package["checksum"].toString();
            // Adoptium 对较新的 Java（25+）未必发布 JRE 构建，所以优先取 JRE，
            // 没有 JRE 时退回 JDK —— 两者都能跑游戏，JDK 只是体积大一些。
            if (imageType == "jre" && jreUrl.isEmpty()) {
                jreUrl = link;
                jreChecksum = checksum;
            } else if (imageType == "jdk" && jdkUrl.isEmpty()) {
                jdkUrl = link;
                jdkChecksum = checksum;
            }
        }
    }

    downloadUrl = jreUrl.isEmpty() ? jdkUrl : jreUrl;
    downloadChecksum = jreUrl.isEmpty() ? jdkChecksum : jreChecksum;
    if (downloadUrl.isEmpty()) {
        qDebug() << "No suitable Windows x64 JRE/JDK found in Adoptium API response";
        if (cancelRequested(cancel)) return false;
        return downloadMicrosoftRuntime(majorVersion, javaPathOut, progress, cancel);
    }
    qDebug() << "Chosen download URL:" << downloadUrl;

    const QString downloadDir = AppPaths::javaVersionDir(majorVersion);
    if (installZipRuntime(QUrl(downloadUrl), downloadDir, majorVersion, javaPathOut, progress,
                          cancel, downloadChecksum)) {
        return true;
    }
    if (cancelRequested(cancel)) return false;
    qDebug() << "Adoptium ZIP install failed, trying Microsoft OpenJDK";
    return downloadMicrosoftRuntime(majorVersion, javaPathOut, progress, cancel);
#endif
}

bool GlobalJavaSettings::downloadJavaRuntimeFrom(
    int majorVersion, const QString &source, QString *javaPathOut,
    const std::function<void(qint64 done, qint64 total)> &progress,
    const std::atomic_bool *cancel) {
    if (cancelRequested(cancel) || majorVersion <= 0) return false;
    const QString normalized = normalizeJavaDownloadSource(source);
    // 先验证所选来源的版本范围，避免 Linux 回退时为不支持的版本发起下载。
    if (normalized == QLatin1String("graalvm-ce") || normalized == QLatin1String("graalvm-ee")) {
        if (majorVersion != 17 && majorVersion != 21 && majorVersion != 25) {
            qWarning() << "Java" << majorVersion << "is not provided by" << normalized;
            return false;
        }
    }
    // Linux 版只从 Adoptium 取 x64 tar.gz：Zulu / GraalVM / Microsoft 那几档都是 Windows
    // 的 zip 包，`installZipRuntime()` 在 Linux 上不参与编译，这里退回 Adoptium。
#ifdef Q_OS_LINUX
    if (normalized != QLatin1String("adoptium")) {
        qWarning() << "Java download source" << normalized
                   << "is not available on Linux; falling back to Adoptium";
    }
    return downloadJavaFromMojang(majorVersion, javaPathOut, progress, cancel);
#else
    if (normalized == QLatin1String("adoptium"))
        return downloadJavaFromMojang(majorVersion, javaPathOut, progress, cancel);
    QUrl url;
    QString checksum;
    if (normalized == QLatin1String("zulu")) {
        url = zuluJdkUrl(majorVersion, &checksum);
    } else if (normalized == QLatin1String("graalvm-ce")) {
        url = graalCommunityUrl(majorVersion, &checksum);
    } else if (normalized == QLatin1String("graalvm-ee")) {
        url = graalEnterpriseUrl(majorVersion);
    }
    if (!url.isValid()) {
        qWarning() << "No download URL resolved for Java" << majorVersion << "source" << normalized;
        return false;
    }
    if (cancelRequested(cancel)) return false;
    return installZipRuntime(url, AppPaths::javaVersionDir(majorVersion), majorVersion, javaPathOut,
                             progress, cancel, checksum);
#endif
}
/**
 * @brief Ensures the correct Java version is available for the specified Minecraft version.
 *
 * 候选顺序：已配置路径 → 本地已安装运行时（含原版启动器下载的 java-runtime-*）
 * → JAVA_HOME/JDK_HOME → PATH → 常见安装目录 → 按 component 下载 → 按主版本下载。
 * 前五个来源找到的 Java **必须主版本匹配**才采用，否则会静默选中错误的 Java
 * （例如拿 Java 21 去启动需要 Java 25 的 26.x，只会得到 UnsupportedClassVersionError）。
 *
 * @param majorVersion Required Java major version (e.g., 8, 11, 17, 21, 25)
 * @param component Optional runtime component name from version.json,
 * e.g. "java-runtime-epsilon"
 * @return true if appropriate Java is available and configured, false otherwise
 */
bool GlobalJavaSettings::ensureJavaForVersion(int majorVersion, const QString &component,
                                              bool allowDownload) {
    // 这个重载 = **全局档**：挑中的路径写回本对象并落盘。除了"值从成员换成一份副本"，
    // 这一步的行为与无实例覆盖时逐字节一致。
    EffectiveJavaSettings io = effective();
    QString error;
    if (!ensureJavaForVersion(io, majorVersion, component, m_autoSelectJava, &error,
                              /*allowMismatchedPath=*/false, allowDownload)) {
        return false;
    }
    adoptJavaPath(io.javaPath);
    return true;
}

void GlobalJavaSettings::adoptJavaPath(const QString &path) {
    if (path == m_javaPath) {
        return;
    }
    m_javaPath = path;
    save();
}

bool GlobalJavaSettings::ensureJavaForVersion(
    EffectiveJavaSettings &io, int majorVersion, const QString &component, bool allowAutoSelect,
    QString *errorOut, bool allowMismatchedPath, bool allowDownload,
    const std::function<void(qint64 done, qint64 total)> &progress,
    const std::atomic_bool *cancel) {
    const auto fail = [errorOut](const QString &reason) {
        if (errorOut != nullptr) {
            *errorOut = reason;
        }
        return false;
    };
    // 进来之前就已经取消了（换令牌 / natives 那两段里按的取消）：一个字节都别下。
    if (cancelRequested(cancel)) {
        return fail(QCoreApplication::translate("GlobalJavaSettings", "已取消准备 Java 运行时。"));
    }

    qDebug() << "Ensuring Java for version:" << majorVersion << "component:" << component;

    // First, check if we already have the correct version configured
    io.javaPath = javaExecutablePath(io.javaPath);
    if (!io.javaPath.isEmpty()) {
        // 用户在「Java 版本不符」那个框里点了「仍使用此 Java 启动」：他要的就是这条路径。
        // 判在 javaMatchesMajor() **之前**是有意的 —— 那个函数总是冷启一个 JVM，而这里
        // 已经拿到过用户的明确授权，没必要再花那几十毫秒去确认一件他已经决定的事。
        if (allowMismatchedPath) {
            qDebug() << "Using the mismatched Java the user explicitly chose:" << io.javaPath;
            return true;
        }
        if (javaMatchesMajor(io.javaPath, majorVersion)) {
            qDebug() << "Using configured Java version" << majorVersion << "at:" << io.javaPath;
            return true;
        }
        qDebug() << "Configured Java does not match required version" << majorVersion << ":"
                 << io.javaPath;
    }

    // 手动档到此为止：配置的路径不匹配（或者压根没配）时**不替用户换一个**。
    // 自动挑在手动档下是帮倒忙 —— 用户钉 Java 8 就是为了跑 1.16.5，静默换成 Java 21
    // 只会得到 UnsupportedClassVersionError，而且看不出是启动器换的。报错好过猜。
    if (!allowAutoSelect) {
        const QString reason =
            io.javaPath.isEmpty()
                ? QCoreApplication::translate("GlobalJavaSettings", "当前设置为手动指定 Java，但未指定路径。未找到兼容版本时取消启动。")
                : QCoreApplication::translate("GlobalJavaSettings", "当前设置为手动指定 Java，路径「%1」的主版本不是 %2。未找到兼容版本时取消启动。")
                      .arg(io.javaPath)
                      .arg(majorVersion);
        qWarning() << reason;
        return fail(reason);
    }

    // Scan local Java versions
    QMap<int, QString> localVersions = scanLocalJavaVersions();
    if (localVersions.contains(majorVersion)) {
        const QString path = localVersions[majorVersion];
        qDebug() << "Found matching local Java version" << majorVersion << "at:" << path;
        io.javaPath = path;
        return true;
    }

    // Try to find in environment
    QString candidate = findJavaInEnvironment(majorVersion);
    if (!candidate.isEmpty()) {
        qDebug() << "Found matching Java in environment:" << candidate;
        io.javaPath = candidate;
        return true;
    }

    candidate = findJavaOnPath(majorVersion);
    if (!candidate.isEmpty()) {
        qDebug() << "Found matching Java on PATH:" << candidate;
        io.javaPath = candidate;
        return true;
    }

    candidate = findJavaInRoots(commonJavaRoots(), majorVersion);
    if (!candidate.isEmpty()) {
        qDebug() << "Found matching Java in common locations:" << candidate;
        io.javaPath = candidate;
        return true;
    }

    // 下载之前先看闸：测试（以及将来的"离线模式"）只允许在本机找，找不到就如实失败。
    // 这一道放在两个下载分支**共同的前面**，所以不存在"跳过 Mojang 又落到 Adoptium"的缺口。
    if (!allowDownload) {
        qDebug() << "Download disabled for Java" << majorVersion << "- local scan only";
        return fail(QCoreApplication::translate("GlobalJavaSettings", "本机无 Java %1，且当前不允许下载运行时。")
                        .arg(majorVersion));
    }

#ifndef Q_OS_LINUX
    // 按 version.json 声明的 component 下载对应运行时
    if (!component.isEmpty()) {
        qDebug() << "Downloading runtime component" << component << "for Java" << majorVersion;
        const QString javaBase = AppPaths::javaDir();
        QString downloaded;
        if (downloadJavaRuntime(javaBase, component, &downloaded, progress, cancel) &&
            javaMatchesMajor(downloaded, majorVersion)) {
            qDebug() << "Downloaded and verified Java" << majorVersion << "at:" << downloaded;
            io.javaPath = downloaded;
            return true;
        }
        if (cancelRequested(cancel)) {
            return fail(QCoreApplication::translate("GlobalJavaSettings", "已取消准备 Java 运行时。"));
        }
        qDebug() << "Component" << component << "did not provide a matching Java, falling back";
    }

#endif

    // Download from Adoptium as a last resort
    qDebug() << "No matching Java found, downloading version" << majorVersion << "from Adoptium...";
    QString downloaded;
    // NOTE: 这一条**不**再认一次主版本（downloadJavaFromMojang 内部
    // 已经确认解压出来的 java.exe 能跑，而 Adoptium 是照 majorVersion 要的包）。
    // 多判一次会让"本来能启动"变成"报错"。
    if (downloadJavaFromMojang(majorVersion, &downloaded, progress, cancel)) {
        qDebug() << "Downloaded Java version" << majorVersion;
        io.javaPath = downloaded;
        return true;
    }
    if (cancelRequested(cancel)) {
        return fail(QCoreApplication::translate("GlobalJavaSettings", "已取消准备 Java 运行时。"));
    }

    qDebug() << "Failed to obtain Java version" << majorVersion;
    return fail(QCoreApplication::translate("GlobalJavaSettings", "未找到 Java %1，且无法下载。").arg(majorVersion));
}








