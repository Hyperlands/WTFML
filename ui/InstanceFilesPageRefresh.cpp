/**
 * @file InstanceFilesPageRefresh.cpp
 * @brief 把目录列成条目：`refresh()`。这一页的"扫描"全在这里。
 *
 * 【为什么单独一个翻译单元】
 *
 * `m_entries` 是这一页的数据源（建行、筛选、统计、还有"这一条是哪个文件"的账，全从它
 * 读），而它只在 `refresh()` 里被重写。这一片于是是这个状态集合的唯一产地：
 *
 * - 路径那一格写"这一页正在列哪几个文件夹"（「结构 / 原理图」那一页不止一个）；
 * - 清表、清统计队列（**先清队列再清表**，只清表的话下一趟会拿着悬空路径白跑）；
 * - 三种模式（全部 / 只要目录 / 只要文件）、禁用后缀那一档；
 * - 列完交给 `rebuildRows()`：建行 + 过筛选 + 摆可见性 + 起统计定时器都在那一处。
 *
 * 【几条踩过的坑】
 *
 * - `m_list->clear()` **必须挡信号**：它会发一次 `itemSelectionChanged`，而那一发接的是
 *   重算 `m_selectedPaths` —— 此刻表已空，用户的选择在这一句上就被抹平，`rebuildRows()`
 *   想按路径还回去时手里那份账已经空了；
 * - 条目的 DisplayRole **故意空着**：名字在 AccessibleTextRole 里（读屏读它、代理画它），
 *   给了 DisplayRole 列表会按首字母跳行；
 * - 一个来源不见了就跳过它接着列别的 —— 不要因为一个存档被删就把整页判成空的。
 */

#include "InstanceFilesPage.hpp"

#include "ElidedLabel.hpp"
#include "InstanceFilesPageInternals.hpp"

#include <QDir>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QLabel>
#include <QListWidget>
#include <QSignalBlocker>

QList<InstanceFilesPage::ListedFile> InstanceFilesPage::listDataPacks(
    const QString &instancePacksDir, const QString &savesDir) {
    const auto ordinaryDir = [](const QFileInfo &info) {
        return info.isDir() && !info.isSymLink() && !info.isJunction();
    };
    QList<ListedFile> listed;
    const auto append = [&](const QFileInfo &folder, const QString &world) {
        if (!ordinaryDir(folder)) return;
        const auto entries = QDir(folder.absoluteFilePath()).entryInfoList(
            QDir::Files | QDir::Dirs | QDir::NoDotAndDotDot | QDir::NoSymLinks,
            QDir::DirsFirst | QDir::Name | QDir::IgnoreCase);
        for (const auto &entry : entries) {
            if (entry.isJunction()) continue;
            if (!world.isEmpty()) {
                if (entry.isDir()) {
                    const QFileInfo metadata(QDir(entry.absoluteFilePath()).filePath(QStringLiteral("pack.mcmeta")));
                    if (!metadata.isFile() || metadata.isSymLink()) continue;
                } else if (entry.suffix().compare(QStringLiteral("zip"), Qt::CaseInsensitive) != 0) {
                    continue;
                }
            }
            listed.append({entry, world});
        }
    };

    append(QFileInfo(instancePacksDir), {});
    if (!ordinaryDir(QFileInfo(savesDir))) return listed;
    const auto worlds = QDir(savesDir).entryInfoList(
        QDir::Dirs | QDir::NoDotAndDotDot | QDir::NoSymLinks, QDir::Name | QDir::IgnoreCase);
    // 实例目录中的暂存数据包和各存档实际使用的路径分别保留。
    const QString packFolderName = QFileInfo(instancePacksDir).fileName();
    if (packFolderName.isEmpty()) return listed;
    for (const auto &world : worlds) {
        if (!ordinaryDir(world)) continue;
        const QDir folder(world.absoluteFilePath());
        if (!QFileInfo(folder.filePath(QStringLiteral("level.dat"))).isFile()) continue;
        append(QFileInfo(folder.filePath(packFolderName)), world.fileName());
    }
    return listed;
}

void InstanceFilesPage::refresh() {
    QElapsedTimer refreshClock;
    refreshClock.start();
    // 这一趟真的列了 ⇒ `setDirectory()` 那一笔欠账清了（**摆在最前**：下面任何一条早退
    // 路都不该把这一位留在"还欠着"上 —— 那会让判据以为这一页没列过）。
    m_refreshPending = false;
    if (m_list == nullptr) {
        return;
    }
    updateDirectoryWatch();
    rememberScrollAnchor();
    const QStringList dirs = scanDirectories();
    // **这一发也得把信号挡着**（真机踩到）。`clear()` 会发一次
    // `itemSelectionChanged`，而那一发接的是「重算 m_selectedPaths」—— 此刻表已经空了，
    // 于是**用户的选择在这一句上就被抹平**；紧接着 rebuildRows() 想按路径把选择还回去，
    // 手里那份账却已经是空的，什么都还不上。屏幕上：点「启用」把一条改回来了，那一行
    // 却没选上、批量行也一起换回了常用行（真机 + 日志双重确认）。
    // `rebuildRows()` 自己那段 blocker 挡的是**它那一次** clear —— 挡不住这里这一发，
    // 这正是「注释说防住了、其实漏在外面」那一类。两处都得挡。
    {
        const QSignalBlocker blocker(m_list);
        m_list->clear();
    }
    // 统计那一趟跟着作废：队列里还没轮到的那几个路径指的是上一趟的条目。
    m_statQueue.clear();
    // 先当空的，下面每加一条翻过来 —— 这样"目录不存在"和"目录是空的"自然走同一条路。
    m_empty = true;
    m_entries.clear();

    // 调用方给了列文件的函数（按后缀挑、按时间排、跨多个目录）：照它给的那份摆。
    if (m_lister) {
        for (const ListedFile &file : m_lister()) {
            Entry entry;
            entry.displayName = file.info.fileName();
            entry.raw = file.info.absoluteFilePath();  // 搜索也认路径（结构所在的世界在路径里）
            entry.path = file.info.absoluteFilePath();
            entry.isDir = file.info.isDir();
            entry.disabled = m_canToggle && !entry.isDir &&
                entry.displayName.endsWith(disabledSuffix(), Qt::CaseInsensitive);
            if (entry.disabled) {
                entry.displayName.chop(disabledSuffix().size());
                entry.displayName += disabledMark();
            }
            entry.size = file.info.size();
            entry.modified = file.info.lastModified();
            entry.note = file.note;
            entry.source = file.source;
            entry.icon = file.icon;
            m_entries.append(entry);
        }
        m_empty = m_entries.isEmpty();
        if (m_empty) {
            m_filteredEmpty = false;
            m_selectedPaths.clear();
            applyState();
            return;
        }
        rebuildRows();
        return;
    }

    // 一个都不存在（或者压根没有要读的目录）⇒ 走下面这条早退路。
    bool anyExists = false;
    for (const QString &one : dirs) {
        if (QDir(one).exists()) {
            anyExists = true;
            break;
        }
    }
    if (!anyExists) {
        m_filteredEmpty = false;
        m_selectedPaths.clear();
        applyState();
        return;
    }

    // **这一层循环服务「结构/原理图」那一页**（见 scanDirectories()）。
    // 别的七页 dirs 里只有一个元素 ⇒ 走的是同一条路。一个来源不见了（用户把那个存档
    // 删了）就跳过它接着列别的 —— 不要因为一个来源不在盘上就把整页判成空的。
    for (const QString &one : dirs) {
        const QDir dir(one);
        if (!dir.exists()) {
            continue;
        }
        // 不设 QDir::Hidden：点开头的文件（.DS_Store 那一类）不该占一行。而 `.disabled` 是
        // **后缀**不是前缀，所以被禁用的那些照旧列得出来。
        const QFileInfoList entries =
            dir.entryInfoList(QDir::Files | QDir::Dirs | QDir::NoDotAndDotDot,
                              QDir::DirsFirst | QDir::Name | QDir::IgnoreCase);

        for (const QFileInfo &info : entries) {
            const bool isDir = info.isDir();
            if (m_mode == Mode::DirsOnly && !isDir) {
                // 存档那一页：saves 底下的 level.dat / session.lock 那些不是存档，一个都不列。
                continue;
            }
            if (m_mode == Mode::FilesOnly && isDir) {
                continue;
            }

            const QString raw = info.fileName();
            // 禁用：只有"游戏会自己扫的那三个目录"里的**文件**才有这一档。目录不给 —— 把一个
            // 文件夹改名成 `xxx.disabled` 会连它里面的东西一起从游戏眼里消失，那不是
            // "禁用这个包"该有的效果（而且 mods/ 下那些目录根本不是 mod，比如 mcef-libraries）。
            const bool disabled = m_canToggle && !isDir &&
                                  raw.endsWith(disabledSuffix(), Qt::CaseInsensitive);
            const QString shown = disabled ? raw.left(raw.size() - disabledSuffix().size()) : raw;
            const QString path = info.absoluteFilePath();
            // 「这一条叫什么」——**盘上的名字**去掉那个后缀，被禁用的再挂上四个字。
            // 名字由这一格自己算出来，否则那四个字会**整条从界面上
            // 消失** —— 名字后面不再有任何东西说明这一条是关着的，而灰掉的名字色在浅色
            // 主题下几乎看不出来。
            const QString displayName = disabled ? shown + disabledMark() : shown;

            Entry entry;
            entry.displayName = displayName;
            entry.raw = raw;
            entry.path = path;
            entry.isDir = isDir;
            entry.disabled = disabled;
            entry.size = info.size();
            entry.modified = info.lastModified();
            m_entries.append(entry);
            m_empty = false;
        }

    }

    // 建行 + 过筛选 + 摆可见性 + 起统计定时器，全在那一处（见 .hpp 里 rebuildRows 那段）。
    rebuildRows();
    if (refreshClock.elapsed() > 40) {
        qInfo() << "[UI timing] files page refresh" << m_directory << m_entries.size()
                << "entries," << refreshClock.elapsed() << "ms";
    }
}



