#include "UpgradeAssessment.hpp"
#include <QCoreApplication>
#include "InstanceSettingsDialog.hpp"
#include "InstanceUpgradePage.hpp"
#include "InlineMessage.hpp"
#include "OverlayHost.hpp"
#include "MainWindowUI.hpp"
#include "controllers/InstancePagesController.hpp"
#include "manage/VersionManager.hpp"
#include "manage/VersionDisplay.hpp"
#include "manage/InstanceIconLookup.hpp"
#include "download/ResourceStore.hpp"
#include "download/FabricApi.hpp"
#include "operations/ModDeclarations.hpp"
#include "operations/ModVersionDeclaration.hpp"
#include "operations/UpgradeModPreflight.hpp"
#include "util/ZipUtil.hpp"
#include "settings/GlobalJavaSettings.hpp"
#include <QComboBox>
#include <QCryptographicHash>
#include <QHeaderView>
#include <QTableWidget>
#include <QDir>
#include <QDateTime>
#include <QElapsedTimer>
#include <QFile>
#include <QFutureWatcher>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPointer>
#include <QPushButton>
#include <QRegularExpression>
#include <QQueue>
#include <QSet>
#include <QTimer>
#include <QTemporaryDir>
#include <QUuid>
#include <QtConcurrent/QtConcurrentRun>
#include <algorithm>
#include <atomic>
#include <memory>
#include <functional>

namespace {
std::atomic_bool g_wallClockBudgets{true};
using Declaration = ModDeclarations::Declaration;

struct NestedCheck {
    QString name;
    QList<Declaration> declarations;
    QString problem;   // 读不动 / 没有声明 / 超过检查上限
};
struct Mod {
    QString path, name, sha1;
    QList<Declaration> declarations;
    QString problem, identityProblem;
    ResourceCatalog::Hit identity;
    bool identified = false;
    QString localVersion;
    QString modId;  // 包内声明的 mod id（认 Fabric API 用）
    QStringList nested;
    QStringList jarJarEntries;  // Forge / NeoForge 实际声明的嵌套条目。
    bool nestedIncomplete = false;
    QList<NestedCheck> nestedChecks;
    bool replacementAvailable = false;
    bool replacementChosen = false;  // 已确认的建议版本优先于预检自动选版。
    enum class Lookup { Unknown, Failed, NoRelease } lookup = Lookup::Unknown;
    ResourceCatalog::VersionEntry replacement;
    // 查询失败后可能通过文件哈希切到 Modrinth。替换清单必须记录实际返回版本的平台，
    // 不能继续沿用原始身份的平台，否则会把 Modrinth 版本 ID 拼进 CurseForge 引用。
    ResourceCatalog::Source replacementSource = ResourceCatalog::Source::Modrinth;
    QString replacementProjectId;
};
struct Scan {
    QList<Mod> mods; QString note;
    bool fabricApiPresent = false;  // 来源实例里已有 Fabric API（#167，见 scan() 末尾）
};

/// 这一版是不是**只**发给目标加载器的（专用版）。
///
/// universal 发行版把两套加载器的前置合进一份清单（Zoomify ≥ 2.17.0 的 26.2 / 26.4 就是
/// 这样）：目标加载器自己有专用版时优先用专用版，前置清单才是这一侧真正要装的那一份。
bool dedicatedToLoader(const ResourceCatalog::VersionEntry &entry, const QString &loader) {
    if (loader.isEmpty() || entry.loaders.isEmpty()) return false;
    for (const QString &name : entry.loaders) {
        if (name.trimmed().compare(loader, Qt::CaseInsensitive) != 0) return false;
    }
    return true;
}

/// 把一份 JAR 的声明搬进升级评估用的 `Mod`（解析在 `ModDeclarations`）。
void readModDeclarations(Mod &mod, const ZipUtil::ArchiveMetadata &record) {
    ModDeclarations::Mod parsed;
    ModDeclarations::parse(QFileInfo(mod.path).fileName(), record.entries, record.entryProblems,
                           &parsed);
    mod.declarations = parsed.declarations;
    mod.jarJarEntries = parsed.nestedJarEntries;
    if (!parsed.name.isEmpty()) mod.name = parsed.name;
    if (!parsed.version.isEmpty()) mod.localVersion = parsed.version;
    mod.modId = parsed.modId;
}

ModVersionDeclaration::Match matchModVersion(const Declaration &declaration, const QJsonValue &rule,
                                             const QString &target) {
    const auto syntax = ModVersionDeclaration::declarationSyntax(declaration.mavenRanges,
        declaration.loader == ModDeclarations::Loader::Fabric || declaration.loader == ModDeclarations::Loader::Quilt);
    return ModVersionDeclaration::matches(rule, target, syntax);
}

/// 只读 class 文件的常量池，用来找旧 Forge 的 `@Mod` 注解。
/// 不解析整份 class（字段/方法/属性都跳过），所以坏字节只影响"能不能读出来"。
QStringList constantPoolStrings(const QByteArray &bytes, QString *problem) {
    QStringList strings;
    if (bytes.size() < 10 || static_cast<quint8>(bytes.at(0)) != 0xCA
        || static_cast<quint8>(bytes.at(1)) != 0xFE) {
        if (problem) *problem = QObject::tr("不是有效的 class 文件");
        return strings;
    }
    qsizetype pos = 8;
    const auto u1 = [&](quint8 *out) {
        if (pos + 1 > bytes.size()) return false;
        *out = static_cast<quint8>(bytes.at(pos++));
        return true;
    };
    const auto u2 = [&](quint16 *out) {
        if (pos + 2 > bytes.size()) return false;
        *out = (static_cast<quint16>(static_cast<quint8>(bytes.at(pos))) << 8)
               | static_cast<quint8>(bytes.at(pos + 1));
        pos += 2;
        return true;
    };
    quint16 count = 0;
    if (!u2(&count) || count == 0) {
        if (problem) *problem = QObject::tr("class 常量池长度不可用");
        return strings;
    }
    for (quint16 i = 1; i < count; ++i) {
        quint8 tag = 0;
        if (!u1(&tag)) {
            if (problem) *problem = QObject::tr("class 常量池被截断");
            return strings;
        }
        switch (tag) {
        case 1: {
            quint16 length = 0;
            if (!u2(&length) || pos + length > bytes.size()) {
                if (problem) *problem = QObject::tr("class 字符串常量被截断");
                return strings;
            }
            strings.append(QString::fromUtf8(bytes.mid(pos, length)));
            pos += length;
            break;
        }
        case 3: case 4: pos += 4; break;
        case 5: case 6: pos += 8; ++i; break;
        case 7: case 8: case 16: case 19: case 20: pos += 2; break;
        case 9: case 10: case 11: case 12: case 17: case 18: pos += 4; break;
        case 15: pos += 3; break;
        default:
            if (problem) *problem = QObject::tr("无法识别 Java 类文件常量池的标签 %1").arg(tag);
            return strings;
        }
        if (pos > bytes.size()) {
            if (problem) *problem = QObject::tr("class 常量池越界");
            return strings;
        }
    }
    return strings;
}

/// 旧 Forge 注解里的 `acceptedMinecraftVersions`。常量池里那个名字和值是两条相邻的
/// 字符串常量；名字后面第一条形如 `[1.12,1.13)` / `1.12.2` 的字符串就是它。
QString annotationAcceptedVersions(const QStringList &strings, bool *found, QString *problem) {
    *found = false;
    const int annotation = strings.indexOf(QStringLiteral("Lnet/minecraftforge/fml/common/Mod;"));
    if (annotation < 0) return QString();
    *found = true;
    const int name = strings.indexOf(QStringLiteral("acceptedMinecraftVersions"));
    if (name < 0) {
        if (problem) *problem = QObject::tr("旧 Forge @Mod 缺少 acceptedMinecraftVersions");
        return QString();
    }
    static const QRegularExpression range(
        QStringLiteral("^([\\[(].*[\\])]|\\d+(\\.\\d+)*)$"));
    for (int offset = 1; offset <= 8; ++offset) {
        if (name + offset >= strings.size()) break;
        const QString value = strings.at(name + offset);
        if (range.match(value).hasMatch()) return value;
    }
    for (int index = name - 1; index >= 0 && index >= name - 8; --index) {
        const QString value = strings.at(index);
        if (range.match(value).hasMatch()) return value;
    }
    if (problem) *problem = QObject::tr("无法读取旧版 Forge @Mod 的 acceptedMinecraftVersions");
    return QString();
}

Scan scan(const QString &root, const QString &sourceId, const QString &cache,
          const std::shared_ptr<std::atomic_bool> &stop,
          const InstanceIconLookup::Options *identity = nullptr) {
    Scan result;
    const QDir mods(QDir(root).filePath(QStringLiteral("mods")));
    if (QFileInfo(mods.absolutePath()).isSymLink() || QFileInfo(mods.absolutePath()).isJunction()) {
        result.note = QObject::tr("模组目录是链接，未扫描。");
        result.fabricApiPresent = true;  // 没扫过就不往链接目录里新增 Fabric API
        return result;
    }
    QStringList paths;
    for (const auto &file : mods.entryInfoList({QStringLiteral("*.jar")}, QDir::Files | QDir::NoSymLinks, QDir::Name)) {
        if (paths.size() >= 10000) { result.note = QObject::tr("模组超过 10000 个，列表已截断。"); break; }
        paths.append(file.absoluteFilePath());
    }
    auto options = identity ? *identity : InstanceIconLookup::Options{};
    options.cacheDir = cache;
    options.cacheKey = sourceId;
    options.cacheOnly = identity == nullptr;
    const auto cached = InstanceIconLookup::lookup(paths, options);
    QHash<QString, InstanceIconLookup::Found> identities;
    // 同一个文件两家都认出来时只留主身份（Modrinth，见 #353）—— 那条 CurseForge 是
    // 「检查更新」的兜底，拿它结算升级对比会换成另一个项目。
    for (const auto &entry : InstanceIconLookup::dedupeByPriority(cached.found))
        identities.insert(entry.path, entry);
    QHash<QString, QList<QJsonObject>> installedRecords;
    const QString auditPath = QDir(root).filePath(QStringLiteral("wtfml.preset-mod-install.json"));
    QFile audit(auditPath);
    if (!QFileInfo(auditPath).isSymLink() && audit.open(QIODevice::ReadOnly) && audit.size() <= 8 * 1024 * 1024) {
        const auto object = QJsonDocument::fromJson(audit.readAll()).object();
        if (object.value(QStringLiteral("format")).toString() == QStringLiteral("wtfml-preset-mod-result/1"))
            for (const auto &value : object.value(QStringLiteral("plannedFiles")).toArray()) {
                const auto record = value.toObject(); installedRecords[record.value(QStringLiteral("filename")).toString()].append(record);
            }
    }
    audit.close();
    QString batchProblem;
    const auto metadata = ZipUtil::readMetadataBatch(paths, ModDeclarations::metadataEntries(),
        &batchProblem, [stop] { return stop->load(); });
    QElapsedTimer identityClock; identityClock.start();
    for (const auto &path : paths) {
        if (stop->load()) break;
        Mod mod; mod.path = path; mod.name = QFileInfo(path).fileName();
        const auto record = metadata.value(path);
        if (!metadata.contains(path)) {
            mod.problem = batchProblem.isEmpty() ? QObject::tr("未检查：本次未返回声明结果")
                                                 : batchProblem;
        } else {
            mod.problem = record.problem;
        }
        readModDeclarations(mod, record);
        const auto identity = identities.constFind(path);
        const auto records = installedRecords.value(QFileInfo(path).fileName());
        if ((identity != identities.cend() && !identity->sha1.isEmpty()) || !records.isEmpty()) {
            QFile file(path); QCryptographicHash hash(QCryptographicHash::Sha1); bool good = file.open(QIODevice::ReadOnly);
            while (good && !file.atEnd()) {
                if (stop->load() || identityClock.elapsed() > 120000) { good = false; mod.identityProblem = QObject::tr("平台身份待校验：文件哈希检查超时"); break; }
                const auto data = file.read(1024 * 1024); if (data.isEmpty()) { good = false; break; } hash.addData(data);
            }
            const QString actualHash = QString::fromLatin1(hash.result().toHex());
            if (good) mod.sha1 = actualHash;
            if (good && identity != identities.cend() && actualHash == identity->sha1.toLower()) {
                mod.identity = identity->hit; mod.identified = !mod.identity.projectId.isEmpty();
            }
            if (good && !mod.identified) {
                QSet<QString> projects;
                for (const auto &record : records) if (record.value(QStringLiteral("sha1")).toString().toLower() == actualHash) {
                    const QString key = record.value(QStringLiteral("project")).toString();
                    if (key.startsWith(QStringLiteral("modrinth:")) || key.startsWith(QStringLiteral("curseforge:"))) projects.insert(key);
                }
                if (projects.size() == 1) {
                    const QString key = *projects.cbegin();
                    mod.identity.source = key.startsWith(QStringLiteral("curseforge:")) ? ResourceCatalog::Source::CurseForge : ResourceCatalog::Source::Modrinth;
                    mod.identity.projectId = key.mid(key.indexOf(':') + 1); mod.identified = !mod.identity.projectId.isEmpty();
                }
            }
        }
        result.mods.append(mod);
    }
    // 嵌套 JAR / 旧 Forge 注解：都只做**有界**检查（每次 check 都要起一个 PowerShell
    // 进程）。超过预算时明确写“未完整检查”，并按未知处理 —— 不假装看过了。
    QElapsedTimer nestedClock; nestedClock.start();
    int nestedBudget = 200;
    int nestedReadBudget = 32;
    int legacyBudget = 24;
    QTemporaryDir nestedTemp;
    QList<QPair<QString, QPair<int, QString>>> nestedFiles;  // temp 文件 → (mod 下标, 条目名)
    for (int modIndex = 0; modIndex < result.mods.size(); ++modIndex) {
        Mod &mod = result.mods[modIndex];
        if (stop->load()) break;
        if (nestedBudget <= 0 || (g_wallClockBudgets.load() && nestedClock.elapsed() > 10000)) {
            mod.nestedIncomplete = true;
            continue;
        }
        --nestedBudget;
        QStringList entries;
        QString nestedProblem;
        const auto status = ZipUtil::listEntries(mod.path, &entries, &nestedProblem,
                                                 QObject::tr("读取模组嵌套 JAR 列表"));
        if (status != ZipUtil::EntryStatus::Ok) {
            mod.nestedIncomplete = true;
            if (mod.declarations.isEmpty()) {
                Declaration declaration;
                declaration.loader = ModDeclarations::Loader::Forge;
                declaration.basis = QCoreApplication::translate("UpgradeAssessment", "旧 Forge 注解");
                declaration.problem = QObject::tr("无法读取模组条目表，旧 Forge 注解无法检查：%1")
                                          .arg(nestedProblem);
                mod.declarations.append(declaration);
            }
            continue;
        }
        for (const QString &entry : entries) {
            if (entry.endsWith(QStringLiteral(".jar"), Qt::CaseInsensitive)
                && mod.nested.size() < 64) {
                mod.nested.append(entry);
            }
        }
        // 旧 Forge 注解：只在没有任何现代声明时尝试；最多 3 个 class / 一个 JAR。
        if (mod.declarations.isEmpty() && legacyBudget > 0 && (!g_wallClockBudgets.load() || nestedClock.elapsed() < 8000)) {
            QStringList classes;
            for (const QString &entry : entries) {
                if (entry.endsWith(QStringLiteral(".class"), Qt::CaseInsensitive)
                    && !entry.contains(QLatin1Char('$'))) {
                    classes.append(entry);
                }
            }
            std::sort(classes.begin(), classes.end(), [](const QString &left, const QString &right) {
                const bool leftMod = left.contains(QStringLiteral("mod"), Qt::CaseInsensitive);
                const bool rightMod = right.contains(QStringLiteral("mod"), Qt::CaseInsensitive);
                if (leftMod != rightMod) return leftMod;
                return left.size() < right.size();
            });
            const int take = qMin(3, qMin(classes.size(), legacyBudget));
            legacyBudget -= take;
            QString annotationProblem;
            bool annotationFound = false;
            for (int i = 0; i < take; ++i) {
                QByteArray classBytes;
                QString readProblem;
                const auto read = ZipUtil::readEntry(
                    mod.path, classes.at(i), &classBytes, &readProblem,
                    QObject::tr("读取旧 Forge 注解"), 4 * 1024 * 1024);
                if (read != ZipUtil::EntryStatus::Ok) {
                    annotationProblem = readProblem.isEmpty()
                        ? QObject::tr("无法读取旧版 Forge 的注解类文件") : readProblem;
                    continue;
                }
                QString parseProblem;
                const QStringList strings = constantPoolStrings(classBytes, &parseProblem);
                if (!parseProblem.isEmpty()) {
                    annotationProblem = parseProblem;
                    continue;
                }
                bool found = false;
                QString rangeProblem;
                const QString accepted = annotationAcceptedVersions(strings, &found, &rangeProblem);
                if (!found) continue;
                annotationFound = true;
                Declaration declaration;
                declaration.loader = ModDeclarations::Loader::Forge;
                declaration.basis = QCoreApplication::translate("UpgradeAssessment", "旧 Forge @Mod 注解 / acceptedMinecraftVersions");
                declaration.game = accepted;
                declaration.problem = rangeProblem;
                mod.declarations.append(declaration);
                break;
            }
            if (!annotationFound) {
                Declaration declaration;
                declaration.loader = ModDeclarations::Loader::Forge;
                declaration.basis = QCoreApplication::translate("UpgradeAssessment", "旧 Forge 注解");
                declaration.problem = classes.size() > take
                    ? QObject::tr("旧 Forge 注解未完整扫描（候选 %1 个，仅检查 %2 个）")
                          .arg(classes.size()).arg(take)
                    : annotationProblem.isEmpty()
                          ? QObject::tr("未读取到旧 Forge @Mod 注解")
                          : QObject::tr("旧 Forge 注解无法解析：%1").arg(annotationProblem);
                // 只有真的像旧模组（有 class 且没有任何现代声明）时才挂这条“未知”。
                if (!classes.isEmpty()) mod.declarations.append(declaration);
            }
        }
        // 嵌套 JAR 的声明：有界地读几份出来，再用一次批量元数据读取。
        if (nestedTemp.isValid()) {
            for (const QString &entry : mod.nested) {
                if (nestedReadBudget <= 0) {
                    NestedCheck check;
                    check.name = entry;
                    check.problem = QObject::tr("嵌套 JAR 超过本次检查上限，未检查");
                    mod.nestedChecks.append(check);
                    continue;
                }
                --nestedReadBudget;
                QByteArray bytes;
                QString readProblem;
                const auto read = ZipUtil::readEntry(
                    mod.path, entry, &bytes, &readProblem,
                    QObject::tr("读取嵌套 JAR"), 8 * 1024 * 1024);
                if (read != ZipUtil::EntryStatus::Ok || bytes.isEmpty()) {
                    NestedCheck check;
                    check.name = entry;
                    check.problem = readProblem.isEmpty()
                        ? QObject::tr("无法读取嵌套 JAR") : readProblem;
                    mod.nestedChecks.append(check);
                    continue;
                }
                const QString tempPath = nestedTemp.filePath(
                    QStringLiteral("%1-%2.jar").arg(modIndex).arg(nestedFiles.size()));
                QFile file(tempPath);
                if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size()) {
                    NestedCheck check;
                    check.name = entry;
                    check.problem = QObject::tr("嵌套 JAR 暂存写入失败");
                    mod.nestedChecks.append(check);
                    continue;
                }
                file.close();
                nestedFiles.append({tempPath, {modIndex, entry}});
            }
        }
    }
    if (!nestedFiles.isEmpty()) {
        QStringList archives;
        for (const auto &nested : nestedFiles) archives.append(nested.first);
        QString nestedBatchProblem;
        const auto nestedMetadata = ZipUtil::readMetadataBatch(
            archives,
            {QStringLiteral("fabric.mod.json"), QStringLiteral("quilt.mod.json"),
             QStringLiteral("META-INF/mods.toml"), QStringLiteral("META-INF/neoforge.mods.toml")},
            &nestedBatchProblem, [stop] { return stop->load(); });
        for (const auto &nested : nestedFiles) {
            const auto record = nestedMetadata.value(nested.first);
            NestedCheck check;
            check.name = nested.second.second;
            if (!nestedMetadata.contains(nested.first) || !record.problem.isEmpty()) {
                check.problem = record.problem.isEmpty() ? nestedBatchProblem : record.problem;
            } else if (!record.entryProblems.isEmpty()) {
                check.problem = record.entryProblems.cbegin().value();
            } else {
                // 复用同一套声明解析（嵌套 JAR 的条目名和顶层不一样，只走 parseEntry）。
                for (const QString &entry : {QStringLiteral("fabric.mod.json"),
                                             QStringLiteral("quilt.mod.json"),
                                             QStringLiteral("META-INF/mods.toml"),
                                             QStringLiteral("META-INF/neoforge.mods.toml")}) {
                    if (!record.entries.contains(entry)) continue;
                    Declaration declaration;
                    ModDeclarations::parseEntry(entry, record.entries.value(entry), &declaration);
                    declaration.basis =
                        QCoreApplication::translate("UpgradeAssessment", "嵌套 %1").arg(declaration.basis);
                    check.declarations.append(declaration);
                }
                if (check.declarations.isEmpty()) {
                    check.problem = QObject::tr("嵌套 JAR 无可读取的兼容声明");
                }
            }
            const int index = nested.second.first;
            if (index >= 0 && index < result.mods.size()) {
                result.mods[index].nestedChecks.append(check);
            }
        }
    }
    result.note += QObject::tr("仅检查顶层启用 JAR；按包内声明判断 Minecraft 范围，加载器版本、Java 和前置在本次由适配替换后再核对。嵌套 JAR 只随父 JAR 替换，不单独替换。");
    // 来源实例里已有 Fabric API（#167）就不摆「新增」那一行：先按包内 id、平台识别的项目认，
    // 再用 installedIn() 兜一次（改过名的、`.jar.disabled` 也算有：用户自己禁用了就尊重）。
    for (const Mod &mod : result.mods) {
        if (mod.modId == QStringLiteral("fabric-api")
            || (mod.identified && mod.identity.projectId == FabricApi::modrinthProjectId())) {
            result.fabricApiPresent = true;
        }
    }
    // shortcut: 文件名都没命中时 installedIn() 会把启用的 JAR 再读一遍（这里在后台线程，只是慢）；
    // 模组很多的实例嫌慢再改成只查 `.jar.disabled`。
    if (!result.fabricApiPresent && !stop->load()) {
        result.fabricApiPresent = FabricApi::installedIn(mods.absolutePath());
    }
    return result;
}
struct State {
    Scan scan; bool ready = false, started = false; QString target, game, loader, loaderVersion;
    int javaMajor = -1;
    QHash<QString, QString> platform; QList<int> pending;
    QHash<QString, int> active; QHash<int, int> attempts;
    QHash<int, QString> fallbackProjects; QSet<int> fallbackTried;
    QString batchKey;
    QMultiHash<QString, int> batchMods;
    int index = 0; quint64 generation = 0;
    // 「Fabric API」那一行（#167）：目标是 Fabric、来源实例里没有时才问列表、才摆。
    enum class Api { None, Fetching, Failed, Empty, Ready } api = Api::None;
    QString apiKey, apiProblem, apiNote;  // apiNote：停止 / 超时时那一格直接写这句
    // 过了 matchesRelease 的整张列表（新的在前）。升级页那一格列它，检查表那一行
    // 写选中的那一版。apiPickedId 是升级页挑的那一版（空 = 默认最新正式版），换游戏版本或加载器才清；
    // 「安装 / 不安装」记在 upgradeModOverrides（和检查表那颗下拉同一格）。
    QList<ResourceCatalog::VersionEntry> apiVersions;
    QString apiPickedId;
    QPointer<InstanceUpgradePage> apiPage;  // 已接上 fabricApiChosen 的那一页
    // 上一趟扫描的结论：来源实例里没有 Fabric API。这是实例自己的属性，同一个对话框里重新检查
    // 不会变 ⇒ 重新检查进行中沿用它，升级页那一格不先藏再露（下面的名称框和按钮不跳）。
    bool sourceLacksApi = false;
    bool apiRowWanted() const {
        return sourceLacksApi && loader == QStringLiteral("fabric") && !game.isEmpty();
    }
    bool apiFetching() const { return api == Api::Fetching; }
    int apiPick() const {
        for (int i = 0; i < int(apiVersions.size()); ++i)
            if (apiVersions.at(i).id == apiPickedId) return i;
        return FabricApi::defaultVersionIndex(apiVersions);
    }
    void resetApi() { api = Api::None; apiKey.clear(); apiProblem.clear(); apiNote.clear(); apiVersions.clear(); }

    void stopPlatformQueries(const QString &note) {
        const auto mark = [this, &note](int i) {
            scan.mods[i].lookup = Mod::Lookup::Failed;
            platform[scan.mods.at(i).path] = note;
        };
        for (int i : active) mark(i);
        for (int i : batchMods) mark(i);
        for (; index < pending.size(); ++index) mark(pending.at(index));
        active.clear();
        batchKey.clear();
        batchMods.clear();
        pending.clear();
        index = 0;
        if (apiFetching()) {
            api = Api::Failed;
            apiNote = note;
        }
    }
};
bool apiDeclined(const QObject *dialog) {
    return dialog->property("upgradeModOverrides").toMap().value(UpgradeAssessment::fabricApiRowKey()).toString()
        == QStringLiteral("skip");
}
// 升级页目标栏那一格「Fabric API」：和检查表那一行是同一份选择，这里只照着画；页面上一改就记下来，
// 再发 upgradeModChoiceChanged 请检查表重画（attach() 里接）。
void paintApiPage(InstanceSettingsDialog *dialog, const std::shared_ptr<State> &state) {
    auto *page = dialog->findChild<InstanceUpgradePage *>();
    if (page == nullptr) return;
    const QString key = UpgradeAssessment::fabricApiRowKey();
    if (state->apiPage != page) {
        state->apiPage = page;
        QObject::connect(page, &InstanceUpgradePage::fabricApiChosen, dialog, [dialog, state, key](int index) {
            QVariantMap overrides = dialog->property("upgradeModOverrides").toMap();
            if (index >= 0 && index < int(state->apiVersions.size())) {
                state->apiPickedId = state->apiVersions.at(index).id;
                overrides.insert(key, QStringLiteral("replace"));
            } else {
                overrides.insert(key, QStringLiteral("skip"));
            }
            dialog->setProperty("upgradeModOverrides", overrides);
            emit dialog->upgradeModChoiceChanged(key);
        });
    }
    QStringList labels;
    if (state->api == State::Api::Ready) {
        for (const ResourceCatalog::VersionEntry &entry : state->apiVersions) {
            const QString shown = FabricApi::displayVersion(entry.versionNumber);
            labels.append(entry.versionType == QStringLiteral("release")
                              ? shown
                              : QStringLiteral("%1 %2").arg(shown, MainWindowUI::loaderVersionBetaSubText()));
        }
    }
    // 露着但列表还没到手（含重新检查时本地还在读、还没开始问）一律「正在获取…」。
    const QString status = state->api == State::Api::Failed ? MainWindowUI::loaderVersionFailedText()
                           : state->api == State::Api::Empty  ? MainWindowUI::loaderVersionUnavailableText()
                           : state->api == State::Api::Ready  ? QString()
                                                              : MainWindowUI::loaderVersionFetchingText();
    page->setFabricApiChoices(state->apiRowWanted(), labels,
                              apiDeclined(dialog) ? int(labels.size()) : state->apiPick(), status);
}
QString localState(const Mod &mod, const QString &game, const QString &loader,
                   const QString &loaderVersion, int javaMajor, QString *basis) {
    if (game.isEmpty()) return QObject::tr("未选择目标");
    if (!mod.problem.isEmpty()) {
        *basis = mod.problem;
        return mod.problem.startsWith(QObject::tr("未检查")) ? QObject::tr("声明尚未检查")
                                                             : QObject::tr("声明读取失败");
    }
    if (loader.isEmpty()) {
        *basis = QObject::tr("纯原版不会加载模组");
        return QObject::tr("目标不使用模组加载器");
    }
    const auto target = ModDeclarations::loaderFromKey(loader);
    const auto choose = [target](const QList<Declaration> &declarations) {
        const Declaration *fallback = nullptr;
        for (const auto &declaration : declarations) {
            if (declaration.loader == target) return &declaration;
            if (target == ModDeclarations::Loader::Quilt && declaration.loader == ModDeclarations::Loader::Fabric)
                fallback = &declaration;
        }
        return fallback;
    };
    const auto *chosen = choose(mod.declarations);
    // Quilt 能加载 Fabric 模组：没有 quilt.mod.json 时按 Fabric 声明检查，但**不拿
    // fabricloader 的范围去卡 Quilt 的加载器版本**（两者不是同一个版本序列）。
    const bool fabricFallback = chosen && chosen->loader != target;
    if (chosen == nullptr) {
        *basis = QObject::tr("未找到 %1 的兼容声明文件").arg(loader);
        return QObject::tr("缺少目标加载器声明");
    }
    if (!chosen->problem.isEmpty()) {
        *basis = chosen->problem;
        return QObject::tr("声明读取失败");
    }
    *basis = chosen->basis + QStringLiteral(": ")
             + QString::fromUtf8(QJsonDocument(QJsonArray{chosen->game})
                                     .toJson(QJsonDocument::Compact));
    if (fabricFallback) {
        *basis += QObject::tr("（按 Fabric 声明；Quilt 可加载 Fabric 模组）");
    }
    const auto matchRule = [chosen](const QJsonValue &rule, const QString &target) {
        return matchModVersion(*chosen, rule, target);
    };
    if (!chosen->breaks.isNull() && !chosen->breaks.isUndefined()) {
        const auto excluded = matchRule(chosen->breaks, game);
        *basis += QStringLiteral("; breaks.minecraft=")
                  + QString::fromUtf8(QJsonDocument(QJsonArray{chosen->breaks})
                                          .toJson(QJsonDocument::Compact));
        if (excluded == ModVersionDeclaration::Match::Yes) {
            return QObject::tr("本地明确排除此版本");
        }
        if (excluded == ModVersionDeclaration::Match::Unknown) {
            return QObject::tr("排除范围无法确定");
        }
    }
    if (chosen->game.isNull() || chosen->game.isUndefined()) {
        return QObject::tr("未声明 Minecraft 版本范围");
    }
    const auto gameMatch = matchRule(chosen->game, game);
    if (gameMatch == ModVersionDeclaration::Match::No) return QObject::tr("本地声明不支持");
    if (gameMatch == ModVersionDeclaration::Match::Unknown) {
        return QObject::tr("声明范围语法尚不支持");
    }
    // ---- 加载器具体版本 ----
    if (!fabricFallback && !chosen->loaderRange.isNull()
        && !chosen->loaderRange.isUndefined()) {
        *basis += QStringLiteral("; ") + chosen->loaderBasis + QStringLiteral("=")
                  + QString::fromUtf8(QJsonDocument(QJsonArray{chosen->loaderRange})
                                          .toJson(QJsonDocument::Compact));
        if (loaderVersion.isEmpty()) {
            return QObject::tr("未选择加载器版本，无法确认");
        }
        const auto loaderMatch = matchRule(chosen->loaderRange, loaderVersion);
        if (loaderMatch == ModVersionDeclaration::Match::No) {
            return QObject::tr("加载器版本不满足（要求 %1，当前 %2）")
                .arg(QString::fromUtf8(QJsonDocument(QJsonArray{chosen->loaderRange})
                                           .toJson(QJsonDocument::Compact)),
                     loaderVersion);
        }
        if (loaderMatch == ModVersionDeclaration::Match::Unknown) {
            return QObject::tr("加载器版本范围无法解析");
        }
    }
    // ---- Java ----
    if (!chosen->javaRange.isNull() && !chosen->javaRange.isUndefined()) {
        *basis += QStringLiteral("; ") + chosen->javaBasis + QStringLiteral("=")
                  + QString::fromUtf8(QJsonDocument(QJsonArray{chosen->javaRange})
                                          .toJson(QJsonDocument::Compact));
        if (javaMajor <= 0) {
            return QObject::tr("目标 Java 版本未确认");
        }
        const auto javaMatch = matchRule(chosen->javaRange, QString::number(javaMajor));
        if (javaMatch == ModVersionDeclaration::Match::No) {
            return QObject::tr("需要 Java %1（当前 %2）")
                .arg(QString::fromUtf8(QJsonDocument(QJsonArray{chosen->javaRange})
                                           .toJson(QJsonDocument::Compact)),
                     QString::number(javaMajor));
        }
        if (javaMatch == ModVersionDeclaration::Match::Unknown) {
            return QObject::tr("Java 范围无法解析");
        }
    }
    // ---- 嵌套 JAR 声明 ----
    if (mod.nestedIncomplete) {
        *basis += QObject::tr("；嵌套 JAR 未完整检查");
        return QObject::tr("嵌套 JAR 声明无法确认");
    }
    int nestedMatched = 0;
    for (const auto &check : mod.nestedChecks) {
        const auto *nested = choose(check.declarations);
        if (!check.problem.isEmpty() || (nested && !nested->problem.isEmpty())) {
            *basis += QObject::tr("；嵌套 %1：%2").arg(check.name, check.problem.isEmpty() ? nested->problem : check.problem);
            return QObject::tr("嵌套 JAR 声明无法解析");
        }
        // 多加载器包可能同时携带另一套加载器的专用子包。只有声明可读、
        // 且当前加载器没有引用的异端子包，才可从这一轮兼容性判断中排除。
        if (!nested && !check.declarations.isEmpty()) {
            const bool forge = target == ModDeclarations::Loader::Forge || target == ModDeclarations::Loader::NeoForge;
            const bool referenced = forge ? mod.jarJarEntries.contains(check.name)
                                          : chosen->nestedJarEntries.contains(check.name);
            if (!referenced && std::all_of(check.declarations.cbegin(), check.declarations.cend(),
                    [](const Declaration &decl) {
                        return decl.loader != ModDeclarations::Loader::Unknown && decl.problem.isEmpty();
                    })) continue;
        }
        if (!nested || nested->game.isNull() || nested->game.isUndefined()) {
            *basis += QObject::tr("；嵌套 %1：无可读取的 Minecraft 版本范围").arg(check.name);
            return QObject::tr("嵌套 JAR 声明无法确认");
        }
        const auto nestedMatch = matchModVersion(*nested, nested->game, game);
        const auto excluded = matchModVersion(*nested, nested->breaks, game);
        if (nestedMatch == ModVersionDeclaration::Match::No || excluded == ModVersionDeclaration::Match::Yes) {
            *basis += QObject::tr("；嵌套 %1：声明不支持目标版本").arg(check.name);
            return QObject::tr("嵌套 JAR 声明不支持");
        }
        if (nestedMatch == ModVersionDeclaration::Match::Unknown ||
            (!nested->breaks.isNull() && !nested->breaks.isUndefined() && excluded == ModVersionDeclaration::Match::Unknown)) {
            *basis += QObject::tr("；嵌套 %1：声明范围无法解析").arg(check.name);
            return QObject::tr("嵌套 JAR 声明无法确认");
        }
        ++nestedMatched;
    }
    if (nestedMatched > 0) {
        *basis += QObject::tr("；含 %1 个嵌套 JAR，声明均符合").arg(nestedMatched);
    }
    return QObject::tr("本地 Minecraft 声明符合");
}
}

QList<Presets::ModReference> UpgradeAssessment::replacementReferences(
    const QStringList &files, const QVariantMap &info, QHash<QString, QVariantMap> *selectedByProject,
    QString *badFile, bool honorPlanLocks) {
    QList<Presets::ModReference> references;
    for (const QString &file : files) {
        const QVariantMap one = info.value(file).toMap();
        const QString projectKey = one.value(QStringLiteral("projectKey")).toString();
        if (projectKey.isEmpty() || one.value(QStringLiteral("platform")).toString().isEmpty()
            || one.value(QStringLiteral("projectId")).toString().isEmpty()
            || one.value(QStringLiteral("versionId")).toString().isEmpty()) {
            if (badFile != nullptr) *badFile = file;
            return {};
        }
        Presets::ModReference reference;
        reference.platform = one.value(QStringLiteral("platform")).toString();
        reference.projectId = one.value(QStringLiteral("projectId")).toString();
        reference.name = one.value(QStringLiteral("title")).toString();
        reference.required = true;
        const bool lock = one.value(QStringLiteral("lockVersion")).toBool()
            && (honorPlanLocks || !one.value(QStringLiteral("planResolved")).toBool());
        if (lock) reference.versionId = one.value(QStringLiteral("versionId")).toString();
        if (one.value(QStringLiteral("oldFile")).toString().isEmpty()) references.prepend(reference);
        else references.append(reference);
        if (selectedByProject != nullptr) selectedByProject->insert(projectKey, one);
    }
    return references;
}

void UpgradeAssessment::applyResolvedVersions(InstanceSettingsDialog *dialog,
                                              const QList<UpgradeModPreflight::ResolvedMod> &resolved) {
    if (dialog == nullptr) return;
    QVariantMap byProject;
    for (const UpgradeModPreflight::ResolvedMod &one : resolved) {
        if (one.projectKey.isEmpty() || one.versionId.isEmpty() || one.fileName.isEmpty()) continue;
        byProject.insert(one.projectKey, QVariantMap{
            {QStringLiteral("versionId"), one.versionId},
            {QStringLiteral("versionNumber"), one.versionNumber},
            {QStringLiteral("fileName"), one.fileName},
            {QStringLiteral("sha1"), one.sha1},
            {QStringLiteral("size"), one.size},
            {QStringLiteral("url"), one.url},
            {QStringLiteral("pinSources"), one.pinSources},
        });
    }
    // 预检每次重跑都会走到这里：内容没变就不重画（重画会重建整张模组表）。
    if (dialog->property("upgradeResolvedVersions").toMap() == byProject) return;
    dialog->setProperty("upgradeResolvedVersions", byProject);
    // 同步更新 upgradeModReplacements，避免 QueuedConnection 重画落地前读到旧预览版本。
    QVariantMap replacements = dialog->property("upgradeModReplacements").toMap();
    bool replacementsChanged = false;
    for (auto it = replacements.begin(); it != replacements.end(); ++it) {
        QVariantMap one = it.value().toMap();
        const bool manualLock = one.value(QStringLiteral("lockVersion")).toBool()
            && !one.value(QStringLiteral("planResolved")).toBool();
        if (manualLock) continue;
        const QString projectKey = one.value(QStringLiteral("projectKey")).toString();
        if (byProject.contains(projectKey)) {
            const QVariantMap resolvedOne = byProject.value(projectKey).toMap();
            one.insert(QStringLiteral("versionId"), resolvedOne.value(QStringLiteral("versionId")));
            one.insert(QStringLiteral("versionNumber"), resolvedOne.value(QStringLiteral("versionNumber")));
            one.insert(QStringLiteral("fileName"), resolvedOne.value(QStringLiteral("fileName")));
            one.insert(QStringLiteral("sha1"), resolvedOne.value(QStringLiteral("sha1")));
            one.insert(QStringLiteral("size"), resolvedOne.value(QStringLiteral("size")));
            one.insert(QStringLiteral("url"), resolvedOne.value(QStringLiteral("url")));
            one.insert(QStringLiteral("pinSources"), resolvedOne.value(QStringLiteral("pinSources")));
            one.insert(QStringLiteral("lockVersion"), true);
            one.insert(QStringLiteral("planResolved"), true);
            if (it.value().toMap() != one) {
                it.value() = one;
                replacementsChanged = true;
            }
        } else if (one.value(QStringLiteral("planResolved")).toBool()) {
            one.remove(QStringLiteral("lockVersion"));
            one.remove(QStringLiteral("planResolved"));
            one.remove(QStringLiteral("pinSources"));
            it.value() = one;
            replacementsChanged = true;
        }
    }
    if (replacementsChanged) dialog->setProperty("upgradeModReplacements", replacements);
    // 空键 = 「不是某一行的选择变了，是整张预览要重画」（接在 attach() 里那个连接上）。
    emit dialog->upgradeModChoiceChanged(QString());
}

QByteArray UpgradeAssessment::serverModSnapshot(const QString &root) {
    const QDir mods(QDir(root).filePath(QStringLiteral("mods")));
    QJsonArray files;
    for (const auto &file : mods.entryInfoList(
             {QStringLiteral("*.jar"), QStringLiteral("*.jar.disabled")},
             QDir::Files | QDir::Hidden | QDir::System, QDir::Name)) {
        files.append(QJsonArray{file.fileName(), file.size(),
                                file.lastModified().toMSecsSinceEpoch(), file.isSymLink()});
    }
    return QCryptographicHash::hash(QJsonDocument(files).toJson(QJsonDocument::Compact),
                                    QCryptographicHash::Sha256);
}

UpgradeAssessment::ServerModSelection UpgradeAssessment::reviewServerMods(
    OverlayHost *overlay, ResourceStore *store, const QString &root, const QString &serverId,
    const QString &game, const QString &loader, const QString &loaderVersion,
    const QString &javaPath, const InstanceIconLookup::Options &identity) {
    ServerModSelection selection;
    const QFileInfo dir(QDir(root).filePath(QStringLiteral("mods")));
    if (dir.isSymLink() || dir.isJunction()) {
        InlineMessage::warning(overlay, QObject::tr("服务端模组兼容性"),
                               QObject::tr("模组目录是链接，无法创建升级副本。"));
        return selection;
    }
    if (!dir.isDir() && loader != QStringLiteral("fabric")) {
        selection.accepted = true;
        selection.sourceSnapshot = serverModSnapshot(root);
        return selection;
    }
    if (!overlay || overlay->promptOpen()) return selection;

    InlineMessageBox box(MessageKind::Question, QObject::tr("服务端模组兼容性"),
        QObject::tr("目标 Minecraft %1 · %2。所选处理方式只应用于升级副本。").arg(game, loader),
        {QObject::tr("创建升级副本"), QObject::tr("取消")}, -1, -1);
    const auto continueButton = box.buttonAt(0);
    continueButton->setEnabled(false);
    auto *table = new QTableWidget(0, 3, &box);
    table->setHorizontalHeaderLabels({QObject::tr("模组"), QObject::tr("兼容性"), QObject::tr("处理方式")});
    table->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
    table->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Stretch);
    table->horizontalHeader()->setSectionResizeMode(2, QHeaderView::ResizeToContents);
    table->verticalHeader()->hide();
    table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table->setMinimumHeight(280);
    table->hide();
    box.setContent(table, 760);
    box.setNote(QObject::tr("正在读取本地模组并识别平台项目…"));

    Scan assessment;
    int javaMajor = 0;
    QHash<QString, QString> notes;
    QQueue<int> pending;
    QHash<QString, int> active;
    QList<QComboBox *> choices;
    bool done = false;
    const auto stop = std::make_shared<std::atomic_bool>(false);
    const auto updateReady = [&] {
        continueButton->setEnabled(done && std::all_of(choices.cbegin(), choices.cend(),
            [](const QComboBox *choice) { return !choice->currentData().toString().isEmpty(); }));
    };
    const auto render = [&] {
        done = true;
        box.setNote(assessment.note);
        if (!assessment.mods.isEmpty()) table->show();
        for (const auto &mod : assessment.mods) {
            const bool adding = mod.path.isEmpty();
            const QString name = adding ? FabricApi::title() : mod.name;
            QString basis;
            const QString local = adding ? QObject::tr("未安装 Fabric API")
                : localState(mod, game, loader, loaderVersion, javaMajor, &basis);
            const bool compatible = local == QObject::tr("本地 Minecraft 声明符合");
            const QString key = adding ? fabricApiRowKey() : QFileInfo(mod.path).fileName();
            const QString status = notes.value(key, mod.identityProblem.isEmpty()
                ? QObject::tr("未识别平台项目（无有效识别记录）") : mod.identityProblem);
            const QString targetVersion = mod.replacement.versionNumber.isEmpty()
                ? mod.replacement.id : mod.replacement.versionNumber;
            const int row = table->rowCount();
            table->insertRow(row);
            auto *file = new QTableWidgetItem(name);
            file->setToolTip(adding ? name : key);
            table->setItem(row, 0, file);
            auto *report = new QTableWidgetItem(local + QLatin1Char('\n') + status);
            report->setToolTip(local + QLatin1Char('\n') + basis + QLatin1Char('\n') + status);
            table->setItem(row, 1, report);
            auto *choice = new QComboBox(table);
            choice->setAccessibleName(name);
            if (!adding && !compatible) choice->addItem(QObject::tr("请选择处理方式"), QString());
            choice->addItem(adding ? QObject::tr("不安装") : QObject::tr("保留"), QStringLiteral("keep"));
            if (!adding) choice->addItem(QObject::tr("禁用"), QStringLiteral("disable"));
            if (mod.replacementAvailable) {
                choice->addItem(adding ? QObject::tr("安装 %1").arg(targetVersion)
                                      : QObject::tr("替换为 %1").arg(targetVersion),
                                QStringLiteral("replace"));
                if (adding) choice->setCurrentIndex(choice->count() - 1);
            }
            choices.append(choice);
            table->setCellWidget(row, 2, choice);
            table->setRowHeight(row, 52);
            QObject::connect(choice, &QComboBox::currentIndexChanged, &box, updateReady);
        }
        if (assessment.mods.isEmpty()) box.setNote(QObject::tr("没有需要处理的启用模组。"));
        updateReady();
    };
    const auto queryNext = [&] {
        while (!pending.isEmpty() && active.size() < 8) {
            const int index = pending.dequeue();
            const auto &mod = assessment.mods.at(index);
            const QString requestKey = QStringLiteral("server-upgrade:%1:%2")
                .arg(quintptr(&box)).arg(index);
            active.insert(requestKey, index);
            store->fetchVersions(requestKey, mod.identity.projectId, mod.identity.source, game, loader);
        }
        if (pending.isEmpty() && active.isEmpty() && !done) render();
    };
    QObject::connect(store, &ResourceStore::versionsFinished, &box,
        [&](const QString &key, const QList<ResourceCatalog::VersionEntry> &entries,
            const QString &problem) {
            if (!active.contains(key)) return;
            auto &mod = assessment.mods[active.take(key)];
            const QString row = mod.path.isEmpty() ? fabricApiRowKey() : QFileInfo(mod.path).fileName();
            QList<ResourceCatalog::VersionEntry> usable;
            for (const auto &entry : entries) {
                if (problem.isEmpty() && UpgradeModPreflight::matchesRelease(entry, game, loader))
                    usable.append(entry);
            }
            QList<ResourceCatalog::VersionEntry> dedicated;
            for (const auto &entry : usable) {
                if (dedicatedToLoader(entry, loader)) dedicated.append(entry);
            }
            // 目标加载器有专用版时优先用专用版；一条都没有才用全部可用的（含 universal）。
            const QList<ResourceCatalog::VersionEntry> &candidates =
                dedicated.isEmpty() ? usable : dedicated;
            const int index = FabricApi::defaultVersionIndex(candidates);
            if (index >= 0) {
                mod.replacementAvailable = true;
                mod.replacement = candidates.at(index);
                notes.insert(row, QObject::tr("平台有目标发行版 %1").arg(
                    mod.replacement.versionNumber.isEmpty() ? mod.replacement.id : mod.replacement.versionNumber));
            } else {
                notes.insert(row, problem.isEmpty() ? QObject::tr("平台未找到可验证的目标发行版")
                                                    : QObject::tr("平台查询失败：%1").arg(problem));
            }
            queryNext();
        });

    selection.sourceSnapshot = serverModSnapshot(root);
    QFutureWatcher<QPair<Scan, int>> watcher;
    QObject::connect(&watcher, &QFutureWatcher<QPair<Scan, int>>::finished, &box, [&] {
        auto result = watcher.result();
        assessment = std::move(result.first);
        javaMajor = result.second;
        if (selection.sourceSnapshot != serverModSnapshot(root)) {
            box.setNote(QObject::tr("模组清单已变化，请关闭并重新检查。"));
            return;
        }
        if (loader == QStringLiteral("fabric") && !assessment.fabricApiPresent) {
            Mod api;
            api.name = FabricApi::title();
            api.modId = QStringLiteral("fabric-api");
            assessment.mods.prepend(api);
        }
        for (int i = 0; i < assessment.mods.size(); ++i) {
            auto &mod = assessment.mods[i];
            if (mod.modId == QStringLiteral("fabric-api")) {
                mod.identity.source = ResourceCatalog::Source::Modrinth;
                mod.identity.projectId = FabricApi::modrinthProjectId();
                mod.identified = true;
            }
            if (mod.identified) pending.enqueue(i);
        }
        box.setNote(QObject::tr("正在查询目标版本的模组发行版…"));
        queryNext();
        QTimer::singleShot(120000, &box, [&] {
            if (done) return;
            for (const int index : active) pending.enqueue(index);
            active.clear();
            for (const int index : pending) {
                const auto &mod = assessment.mods.at(index);
                notes.insert(mod.path.isEmpty() ? fabricApiRowKey() : QFileInfo(mod.path).fileName(),
                             QObject::tr("平台查询超时，结果未确认"));
            }
            pending.clear();
            store->abortAll();
            render();
        });
    });
    watcher.setFuture(QtConcurrent::run([root, serverId, identity, stop, javaPath] {
        const int major = javaPath.isEmpty() || stop->load()
            ? 0 : GlobalJavaSettings::probeJavaMajorVersion(javaPath);
        return qMakePair(scan(root, QStringLiteral("server-upgrade:") + serverId,
                              identity.cacheDir, stop, &identity), major);
    }));
    overlay->execPrompt(&box);
    stop->store(true);
    active.clear();
    pending.clear();
    store->abortAll();
    if (box.clickedIndex() != 0 || !done) return selection;

    for (int i = 0; i < choices.size(); ++i) {
        const auto &mod = assessment.mods.at(i);
        const QString choice = choices.at(i)->currentData().toString();
        const QString fileName = QFileInfo(mod.path).fileName();
        const QString platform = mod.identity.source == ResourceCatalog::Source::CurseForge
            ? QStringLiteral("curseforge") : QStringLiteral("modrinth");
        const QString projectKey = platform + QLatin1Char(':') + mod.identity.projectId;
        if (choice == QStringLiteral("disable")) {
            selection.disable.append(fileName);
            if (mod.identified) selection.disabledProjectKeys.append(projectKey);
        }
        if (choice != QStringLiteral("replace")) continue;
        const QString row = fileName.isEmpty() ? fabricApiRowKey() : fileName;
        const auto *file = mod.replacement.primaryFile();
        selection.replace.append(row);
        selection.replacements.insert(row, QVariantMap{
            {QStringLiteral("title"), mod.name},
            {QStringLiteral("oldFile"), fileName},
            {QStringLiteral("platform"), platform},
            {QStringLiteral("projectId"), mod.identity.projectId},
            {QStringLiteral("projectKey"), projectKey},
            {QStringLiteral("versionId"), mod.replacement.id},
            {QStringLiteral("lockVersion"), true},
            {QStringLiteral("fileName"), file->filename},
            {QStringLiteral("url"), file->url},
            {QStringLiteral("sha1"), file->sha1},
            {QStringLiteral("size"), file->size},
        });
    }
    selection.accepted = true;
    return selection;
}

void UpgradeAssessment::setWallClockBudgetsForTesting(bool enabled) { g_wallClockBudgets.store(enabled); }

bool UpgradeAssessment::checkPending(const QObject *dialog) {
    return dialog->property("upgradeAssessmentReading").toBool()
        || dialog->property("upgradeAssessmentQuerying").toBool()
        || !dialog->property("upgradeAssessmentReady").toBool();
}

QHash<QString, UpgradeAssessment::PickerMismatch> UpgradeAssessment::checkDroppedMods(
    const QStringList &paths, const QList<PickerTarget> &targets) {
    if (paths.isEmpty() || targets.isEmpty()) return {};
    const auto archives =
        ZipUtil::readMetadataBatch(paths, ModDeclarations::metadataEntries());
    QHash<QString, PickerMismatch> results;
    for (auto it = archives.cbegin(); it != archives.cend(); ++it) {
        Mod mod;
        mod.path = it.key();
        readModDeclarations(mod, it.value());
        if (mod.declarations.isEmpty()) continue;
        for (const auto &target : targets) {
            const auto supportsLoader = [&target](const Declaration &declaration) {
                const QString key = ModDeclarations::loaderKey(declaration.loader);
                return key == target.loader ||
                       (target.loader == QStringLiteral("quilt") &&
                        key == QStringLiteral("fabric"));
            };
            const bool matchingLoader = std::any_of(mod.declarations.cbegin(), mod.declarations.cend(),
                                                    supportsLoader);
            auto &mismatch = results[target.id];
            mismatch.loader |= !matchingLoader;
            if (target.gameVersion.isEmpty()) continue;
            bool checked = false;
            bool rejected = true;
            for (const auto &declaration : mod.declarations) {
                if (matchingLoader && !supportsLoader(declaration)) continue;
                checked = true;
                const bool excluded = matchModVersion(declaration, declaration.breaks, target.gameVersion)
                    == ModVersionDeclaration::Match::Yes;
                const bool unsupported = matchModVersion(declaration, declaration.game, target.gameVersion)
                    == ModVersionDeclaration::Match::No;
                rejected &= declaration.problem.isEmpty() && (excluded || unsupported);
            }
            mismatch.gameVersion |= checked && rejected;
        }
    }
    return results;
}

void UpgradeAssessment::attach(InstanceSettingsDialog *dialog, VersionManager *versions, ResourceStore *store,
                               const QString &sourceId, const QString &root, const QString &identityCache) {
    const auto state = std::make_shared<State>();
    const auto stop = std::make_shared<std::atomic_bool>(false);
    QObject::connect(dialog, &QObject::destroyed, [stop] { stop->store(true); });
    const auto render = [dialog, state] {
        dialog->setProperty("upgradeAssessmentQuerying", !state->active.isEmpty()
            || state->index < state->pending.size() || !state->batchKey.isEmpty() || state->apiFetching());
        QList<QStringList> rows;
        QVariantMap replacements;
        QStringList changes;
        QStringList unknownMods;
        // 只读预检写回来的终态发行版（按 `平台:项目号` 认；见 applyResolvedVersions）。
        const QVariantMap resolvedVersions = dialog->property("upgradeResolvedVersions").toMap();
        // 「Fabric API」那一行（#167）排第一：默认「安装」，列表没到 / 取不到 / 为空时只能
        // 选「不安装」，不挡升级。选「安装」时并进 replacements（oldFile 为空，锁定这一版）。
        if (state->ready && state->api != State::Api::None) {
            const int apiIndex = state->apiPick();
            const ResourceCatalog::VersionEntry api =
                apiIndex >= 0 ? state->apiVersions.at(apiIndex) : ResourceCatalog::VersionEntry();
            const QString version = api.versionNumber.isEmpty() ? api.id : api.versionNumber;
            const QString platform = !state->apiNote.isEmpty() ? state->apiNote
                : state->api == State::Api::Fetching ? QObject::tr("正在查询平台")
                : state->api == State::Api::Failed ? QObject::tr("平台查询失败：%1").arg(state->apiProblem)
                : state->api == State::Api::Empty ? QObject::tr("平台未找到目标发行版")
                : QObject::tr("平台有目标发行版 %1").arg(version);
            // Ready 时那一版的文件已过 matchesRelease()。
            const ResourceCatalog::FileEntry *file =
                state->api == State::Api::Ready ? api.primaryFile() : nullptr;
            if (file != nullptr) {
                replacements.insert(UpgradeAssessment::fabricApiRowKey(), QVariantMap{
                    {QStringLiteral("title"), FabricApi::title()},
                    {QStringLiteral("oldFile"), QString()},
                    {QStringLiteral("platform"), QStringLiteral("modrinth")},
                    {QStringLiteral("projectId"), FabricApi::modrinthProjectId()},
                    {QStringLiteral("projectKey"), QStringLiteral("modrinth:") + FabricApi::modrinthProjectId()},
                    {QStringLiteral("versionId"), api.id},
                    {QStringLiteral("previewVersion"), QVariant::fromValue(api)},
                    {QStringLiteral("lockVersion"), true},
                    {QStringLiteral("versionNumber"), version},
                    {QStringLiteral("fileName"), file->filename},
                    {QStringLiteral("sha1"), file->sha1},
                    {QStringLiteral("size"), file->size},
                    {QStringLiteral("url"), file->url},
                    {QStringLiteral("fromVersion"), QString()},
                    {QStringLiteral("nestedCount"), 0},
                    {QStringLiteral("nestedNames"), QStringList()},
                });
                if (!apiDeclined(dialog)) {
                    changes.append(QObject::tr("新增：mods/%1（%2 %3，SHA-1 %4…）")
                                       .arg(file->filename, FabricApi::title(), version, file->sha1.left(12)));
                }
            }
            // 第 9 格 "add" = 实例里本来没有、要新增的那一项（处理方式只有「安装 / 不安装」）。
            rows.append({FabricApi::title(), platform + QLatin1Char('\n') + QObject::tr("实例中没有 Fabric API"),
                         QString(), UpgradeAssessment::fabricApiRowKey(),
                         file != nullptr ? QStringLiteral("replace") : QStringLiteral("skip"), QString(),
                         file != nullptr ? version : QString(),
                         file != nullptr ? QStringLiteral("replaceable") : QStringLiteral("unknown"),
                         QStringLiteral("add")});
        }
        if (state->ready) for (const auto &mod : state->scan.mods) {
            QString basis;
            const QString local = localState(mod, state->game, state->loader,
                                             state->loaderVersion, state->javaMajor, &basis);
            const QString platform = state->platform.value(mod.path, mod.identified ? QObject::tr("平台项目已识别，等待查询")
                : mod.identityProblem.isEmpty() ? QObject::tr("未识别平台项目（无有效识别记录）") : mod.identityProblem);
            const QString filename = QFileInfo(mod.path).fileName();
            const QString title = mod.name == filename
                ? mod.name
                : QCoreApplication::translate("UpgradeAssessment", "%1（%2）").arg(mod.name, filename);
            QString replacementLabel;
            QString replacementDefault;
            const auto *candidate = mod.replacementAvailable ? mod.replacement.primaryFile() : nullptr;
            const bool unchanged = candidate && !mod.sha1.isEmpty()
                && mod.sha1.compare(candidate->sha1, Qt::CaseInsensitive) == 0;
            if (candidate && !unchanged) {
                const auto file = mod.replacement.primaryFile();
                const QString version = mod.replacement.versionNumber.isEmpty()
                    ? mod.replacement.id : mod.replacement.versionNumber;
                replacementLabel = version;
                replacementDefault = QStringLiteral("replace");
                if (file != nullptr) {
                    const QString platformName = mod.replacementSource == ResourceCatalog::Source::CurseForge
                        ? QStringLiteral("curseforge") : QStringLiteral("modrinth");
                    const QString projectKey = platformName + QLatin1Char(':')
                        + (mod.replacementProjectId.isEmpty() ? mod.identity.projectId
                                                               : mod.replacementProjectId);
                    QVariantMap one{
                        {QStringLiteral("title"), mod.name},
                        {QStringLiteral("oldFile"), filename},
                        {QStringLiteral("platform"), platformName},
                        {QStringLiteral("projectId"), mod.replacementProjectId.isEmpty()
                            ? mod.identity.projectId : mod.replacementProjectId},
                        {QStringLiteral("projectKey"), projectKey},
                        {QStringLiteral("versionId"), mod.replacement.id},
                        {QStringLiteral("previewVersion"), QVariant::fromValue(mod.replacement)},
                        {QStringLiteral("versionNumber"), version},
                        {QStringLiteral("fileName"), file->filename},
                        {QStringLiteral("sha1"), file->sha1},
                        {QStringLiteral("size"), file->size},
                        {QStringLiteral("url"), file->url},
                        {QStringLiteral("fromVersion"), mod.localVersion},
                        {QStringLiteral("nestedCount"), mod.nested.size()},
                        {QStringLiteral("nestedNames"), mod.nested.mid(0, 5)},
                    };
                    if (mod.replacementChosen) one.insert(QStringLiteral("lockVersion"), true);
                    QString shownFile = file->filename;
                    QString shownVersion = version;
                    QString shownSha1 = file->sha1;
                    // 只读预检的终态计划是唯一权威：它按**精确前置锁**改选过的那一版写回预览并锁定，
                    // 下载阶段不再自己挑 —— 预览与实际下载永远是同一版。
                    const QVariantMap resolved = resolvedVersions.value(projectKey).toMap();
                    if (!mod.replacementChosen && !resolved.isEmpty()) {
                        one.insert(QStringLiteral("versionId"),
                                   resolved.value(QStringLiteral("versionId")));
                        one.insert(QStringLiteral("versionNumber"),
                                   resolved.value(QStringLiteral("versionNumber")));
                        one.insert(QStringLiteral("fileName"),
                                   resolved.value(QStringLiteral("fileName")));
                        one.insert(QStringLiteral("sha1"), resolved.value(QStringLiteral("sha1")));
                        one.insert(QStringLiteral("size"), resolved.value(QStringLiteral("size")));
                        one.insert(QStringLiteral("url"), resolved.value(QStringLiteral("url")));
                        one.insert(QStringLiteral("lockVersion"), true);
                        one.insert(QStringLiteral("planResolved"), true);
                        one.insert(QStringLiteral("pinSources"),
                                   resolved.value(QStringLiteral("pinSources")));
                        shownFile = resolved.value(QStringLiteral("fileName")).toString();
                        shownVersion = resolved.value(QStringLiteral("versionNumber")).toString();
                        shownSha1 = resolved.value(QStringLiteral("sha1")).toString();
                        if (!shownVersion.isEmpty()) replacementLabel = shownVersion;
                    }
                    replacements.insert(filename, one);
                    changes.append(QObject::tr("替换：mods/%1 → %2（%3 %4，SHA-1 %5…）")
                                       .arg(filename, shownFile, mod.name, shownVersion,
                                            shownSha1.left(12)));
                }
            }
            QString nestedNote;
            if (!mod.nested.isEmpty()) {
                nestedNote = QObject::tr("\n含 %1 个嵌套 JAR（随父 JAR 替换，不单独替换）")
                                 .arg(mod.nested.size());
            } else if (mod.nestedIncomplete) {
                nestedNote = QObject::tr("\n嵌套 JAR 未完整枚举");
            }
            if (replacementLabel.isEmpty() && !unchanged && local != QObject::tr("本地 Minecraft 声明符合")
                && local != QObject::tr("本地声明不支持")
                && local != QObject::tr("本地明确排除此版本")
                && local != QObject::tr("目标不使用模组加载器")) {
                unknownMods.append(QCoreApplication::translate("UpgradeAssessment", "%1：%2（%3）").arg(filename, local, basis));
            }
            const bool knownUnsupported =
                local == QObject::tr("本地声明不支持")
                || local == QObject::tr("本地明确排除此版本")
                || local == QObject::tr("目标不使用模组加载器")
                || local.startsWith(QObject::tr("加载器版本不满足"))
                || local.startsWith(QObject::tr("需要 Java"))
                || local == QObject::tr("嵌套 JAR 声明不支持");
            const bool knownCompatible = local == QObject::tr("本地 Minecraft 声明符合")
                || (unchanged && !knownUnsupported);
            // 平台已经给出经过目标版本、加载器和文件校验的适配版时，直接使用适配版。
            // 本地声明未知只影响没有适配版时的保守处理，不能把已确认可更新的模组误填成禁用。
            const QString defaultChoice = !replacementDefault.isEmpty()
                ? replacementDefault
                : ((!knownCompatible && !knownUnsupported)
                       ? QStringLiteral("review")
                       : (knownCompatible ? QStringLiteral("keep") : QStringLiteral("disable")));
            // 「版本升级」的语义：本地声明只覆盖旧版本、但平台上有目标发行版的，
            // 属于"可替换"，不是不兼容；只有明确排除且没有替换时才算不兼容。
            QString bucketKey = QStringLiteral("unknown");
            if (!replacementLabel.isEmpty()) bucketKey = QStringLiteral("replaceable");
            else if (knownCompatible) bucketKey = QStringLiteral("compatible");
            else if (mod.lookup == Mod::Lookup::Failed) bucketKey = QStringLiteral("failed");
            else if (mod.lookup == Mod::Lookup::NoRelease) bucketKey = QStringLiteral("no-release");
            else if (knownUnsupported) bucketKey = QStringLiteral("incompatible");
            const auto result = QObject::tr("平台：%1\n当前文件：%2")
                .arg(unchanged ? QObject::tr("与当前文件相同，无需重复下载") : platform, local);
            rows.append({title, result, basis + nestedNote, filename,
                defaultChoice,
                knownCompatible && platform.startsWith(QObject::tr("平台有目标发行版"))
                    ? QStringLiteral("compatible") : QString(),
                replacementLabel, bucketKey});
        }
        dialog->setProperty("upgradeModReplacements", replacements);
        dialog->setProperty("upgradeUnknownMods", unknownMods);
        if (changes.isEmpty()) {
            changes.append(QObject::tr("本次不替换模组文件（按逐项选择保留/禁用）。"));
        } else {
            changes.append(QObject::tr("必要前置会在下载阶段自动补齐，并在替换前再次列出实际文件。"));
            changes.append(QObject::tr("替换失败或必要前置失败时整个更新流程回滚，并生成原因报告。"));
        }
        if (!unknownMods.isEmpty()) {
            changes.append(QObject::tr("声明未知/需确认 %1 项（必须逐项选择）：").arg(unknownMods.size()));
            for (int i = 0; i < unknownMods.size() && i < 10; ++i) changes.append(unknownMods.at(i));
            if (unknownMods.size() > 10) changes.append(QObject::tr("…（其余见启动器日志）"));
        }
        dialog->setProperty("upgradeFileChanges", changes);
        // 本地扫描收完、这份结果画上去了（见 checkPending()）。零模组时 rows 可能一行都没有。
        dialog->setProperty("upgradeAssessmentReady", state->ready);
        const QString assumption = state->target.startsWith(QStringLiteral("@download:"))
            ? (dialog->property("modernUpgradeFlow").toBool()
                ? QObject::tr("按所选加载器 %1 检查。 ") : QObject::tr("目标核心未准备，暂按当前加载器 %1 评估；安装时仍须确认。 "))
                .arg(state->loader.isEmpty() ? QObject::tr("原版 / 未识别") : state->loader) : QString();
        dialog->setUpgradeModChecks(rows, state->ready ? assumption + QObject::tr("%1 个启用模组。%2").arg(state->scan.mods.size()).arg(state->scan.note) : QObject::tr("正在后台读取本地声明…"));
        paintApiPage(dialog, state);
    };
    // 「Fabric API」在检查表那一行或升级页那一格改了：两边是同一份选择，重画一遍让另一边跟上
    // （平台状态写选中的那一版，文件变更清单跟着加 / 去「新增」）。排队：检查表那颗下拉正在发
    // 信号，同步重画会把它自己删掉。
    QObject::connect(dialog, &InstanceSettingsDialog::upgradeModChoiceChanged, dialog,
        [render](const QString &file) {
            // 空键 = applyResolvedVersions()：整张预览按只读预检的终态计划重画一遍。
            if (file.isEmpty() || file == UpgradeAssessment::fabricApiRowKey()) render();
        }, Qt::QueuedConnection);
    QObject::connect(dialog, &InstanceSettingsDialog::upgradeReleaseChosen, dialog,
        [dialog, state, render](const QString &rowKey, const QString &project, const QVariant &value) {
            if (UpgradeAssessment::checkPending(dialog)) return;
            const auto version = value.value<ResourceCatalog::VersionEntry>();
            const auto current = dialog->upgradeModReplacements().value(rowKey).toMap();
            if (project.isEmpty() || current.value(QStringLiteral("projectKey")).toString() != project ||
                version.projectId.isEmpty() || current.value(QStringLiteral("projectId")).toString() != version.projectId ||
                !version.dependencyMetadataKnown ||
                !UpgradeModPreflight::matchesRelease(version, state->game, state->loader)) return;
            if (rowKey == UpgradeAssessment::fabricApiRowKey()) {
                if (version.projectId != FabricApi::modrinthProjectId()) return;
                state->apiVersions.removeIf([&](const auto &v) { return v.id == version.id; });
                state->apiVersions.prepend(version);
                state->apiPickedId = version.id;
                render();
                return;
            }
            for (auto &mod : state->scan.mods) {
                if (QFileInfo(mod.path).fileName() != rowKey || mod.replacementProjectId != version.projectId) continue;
                // 采用建议版本后重新取该行默认动作。相同文件会变成保留，不能沿用旧的替换选项。
                auto overrides = dialog->property("upgradeModOverrides").toMap();
                overrides.remove(rowKey);
                dialog->setProperty("upgradeModOverrides", overrides);
                mod.replacement = version;
                mod.replacementAvailable = true;
                mod.replacementChosen = true;
                state->platform[mod.path] = QObject::tr("按前置要求选择 %1")
                    .arg(version.versionNumber.isEmpty() ? version.id : version.versionNumber);
                render();
                return;
            }
        });
    const auto advance = std::make_shared<std::function<void()>>();
    *advance = [dialog, store, state, render] {
        // Qt 网络是异步的：这里发的是**并发请求**，不是阻塞线程。原来 4 条，遇到国内
        // 直连 Modrinth/CurseForge 抖动时，几十个模组要排很久；提到 10 条并保持渲染合并，
        // 单个平台慢不再拖住整批（失败仍按原逻辑记录/重试）。
        while (state->active.size() < 10 && state->index < state->pending.size()) {
            const int index = state->pending.at(state->index++);
            const auto &mod = state->scan.mods.at(index);
            const int attempt = ++state->attempts[index];
            const QString key = QStringLiteral("upgrade-assess:%1:%2:%3:%4").arg(quintptr(dialog)).arg(state->generation).arg(index).arg(attempt);
            state->active.insert(key, index);
            state->platform[mod.path] = attempt > 1 ? QObject::tr("正在重试平台查询") : QObject::tr("正在查询平台");
            const QString fallback = state->fallbackProjects.value(index);
            state->scan.mods[index].replacementSource = fallback.isEmpty()
                ? mod.identity.source : ResourceCatalog::Source::Modrinth;
            state->scan.mods[index].replacementProjectId = fallback.isEmpty()
                ? mod.identity.projectId : fallback;
            store->fetchVersions(key, fallback.isEmpty() ? mod.identity.projectId : fallback,
                fallback.isEmpty() ? mod.identity.source : ResourceCatalog::Source::Modrinth, state->game, state->loader);
        }
        render();
    };
    QObject::connect(store, &ResourceStore::versionsFinished, dialog,
        [store, state, advance](const QString &key, const QList<ResourceCatalog::VersionEntry> &entries, const QString &problem) {
            if (!state->active.contains(key)) return;
            const int index = state->active.take(key);
            const auto &mod = state->scan.mods.at(index);
            bool incomplete = false;
            ResourceCatalog::VersionEntry selected;
            // 第一遍只认目标加载器的**专用版**；一条都没有才退回第一条可用的（含 universal）。
            for (int pass = 0; pass < 2 && selected.id.isEmpty(); ++pass) {
                for (const auto &entry : entries) {
                    if (!entry.projectId.isEmpty() && entry.projectId != mod.replacementProjectId) continue;
                    if (entry.gameVersions.isEmpty() || entry.loaders.isEmpty()) { incomplete = true; continue; }
                    if (!entry.gameVersions.contains(state->game)
                        || !entry.loaders.contains(state->loader, Qt::CaseInsensitive)) continue;
                    if (pass == 0 && !dedicatedToLoader(entry, state->loader)) continue;
                    // 只接受**能安全下载并校验**的那一条：地址、文件名、大小、SHA-1 齐了才算
                    // “有目标发行版”。否则界面只能说“元数据不完整”，不能假装可以替换。
                    if (!UpgradeModPreflight::matchesRelease(entry, state->game, state->loader)) {
                        incomplete = true;
                        continue;
                    }
                    selected = entry;
                    break;
                }
            }
            auto &mutableMod = state->scan.mods[index];
            const bool found = !selected.id.isEmpty();
            mutableMod.lookup = !problem.isEmpty() ? Mod::Lookup::Failed
                : (!found && !incomplete ? Mod::Lookup::NoRelease : Mod::Lookup::Unknown);
            // 批量那一发已经给过一条可用发行版时，逐项这一趟问不到也不把它抹掉（目标没变，
            // 那一条仍然成立）；问到了就以这一趟为准 —— 它优先挑目标加载器的专用版。
            const bool keepExisting = !found && mutableMod.replacementAvailable;
            if (!keepExisting) {
                mutableMod.replacementAvailable = found;
                if (found) mutableMod.replacement = selected;
            }
            state->platform[mod.path] = found ? QObject::tr("平台有目标发行版 %1")
                                                    .arg(selected.versionNumber.isEmpty() ? selected.id
                                                                                          : selected.versionNumber)
                : keepExisting ? QObject::tr("沿用批量查询到的目标发行版")
                : !problem.isEmpty() ? QObject::tr("平台查询失败：%1").arg(problem)
                : (incomplete ? QObject::tr("平台发行元数据不完整，无法确定")
                              : QObject::tr("平台未找到目标发行版"));
            if (problem.isEmpty() && state->fallbackProjects.contains(index)) state->platform[mod.path] += QObject::tr("（Modrinth 后备）");
            // Retry one transient failure; permanent authentication/permission errors are not retried.
            if (!problem.isEmpty()) {
                qWarning().noquote() << "[InstanceUpdate]" << mod.identity.projectId << problem;
                if (mod.identity.source == ResourceCatalog::Source::CurseForge && !mod.sha1.isEmpty() && !state->fallbackTried.contains(index)) {
                    state->fallbackTried.insert(index);
                    const QString lookupKey = key + QStringLiteral(":hash-fallback");
                    state->active.insert(lookupKey, index);
                    state->platform[mod.path] = QObject::tr("原平台查询失败，正在通过文件哈希核验 Modrinth 后备项目");
                    store->fetchModrinthFiles(lookupKey, {mod.sha1});
                    (*advance)();
                    return;
                }
                const bool permanent = problem.contains(QStringLiteral("403")) || problem.contains(QStringLiteral("401"))
                    || problem.contains(QStringLiteral("404")) || problem.contains(QStringLiteral("429"));
                if (!permanent && state->attempts.value(index) < 2) state->pending.append(index);
            }
            (*advance)();
        });
    // 「Fabric API」那一行的列表（#167）：只认这一趟的钥匙；默认最新正式版（同安装页）。
    QObject::connect(store, &ResourceStore::versionsFinished, dialog,
        [state, render](const QString &key, const QList<ResourceCatalog::VersionEntry> &entries, const QString &problem) {
            if (!state->apiFetching() || key != state->apiKey) return;
            QList<ResourceCatalog::VersionEntry> usable;
            for (const auto &entry : entries) {
                if ((entry.projectId.isEmpty() || entry.projectId == FabricApi::modrinthProjectId()) &&
                    UpgradeModPreflight::matchesRelease(entry, state->game, QStringLiteral("fabric"))) {
                    usable.append(entry);
                }
            }
            state->apiVersions = problem.isEmpty() ? usable : QList<ResourceCatalog::VersionEntry>();
            state->api = !problem.isEmpty() ? State::Api::Failed
                : state->apiVersions.isEmpty() ? State::Api::Empty : State::Api::Ready;
            state->apiProblem = problem;
            render();
        });
    QObject::connect(store, &ResourceStore::modrinthFilesFinished, dialog,
        [state, advance](const QString &key, const QHash<QString, QString> &projects,
            const QHash<QString, ResourceCatalog::VersionEntry> &, const QString &problem) {
            if (!key.endsWith(QStringLiteral(":hash-fallback")) || !state->active.contains(key)) return;
            const int index = state->active.take(key);
            const auto &mod = state->scan.mods.at(index);
            const QString project = projects.value(mod.sha1);
            if (problem.isEmpty() && !project.isEmpty()) {
                state->fallbackProjects.insert(index, project); state->attempts[index] = 0; state->pending.append(index);
            } else {
                state->platform[mod.path] = QObject::tr("原平台查询失败；Modrinth 后备身份%1，仍需确认")
                    .arg(problem.isEmpty() ? QObject::tr("未匹配") : QObject::tr("查询失败：%1").arg(problem));
                if (!problem.isEmpty()) qWarning().noquote() << "[InstanceUpdate] hash fallback:" << problem;
            }
            (*advance)();
        });
    QObject::connect(store, &ResourceStore::latestVersionsFinished, dialog,
        [state, advance](const QString &key,
            const QHash<QString, ResourceCatalog::VersionEntry> &latest, const QString &problem) {
            if (key != state->batchKey) return;
            state->batchKey.clear();
            for (auto it = state->batchMods.cbegin(); it != state->batchMods.cend(); ++it) {
                const int index = it.value();
                const ResourceCatalog::VersionEntry entry = latest.value(it.key());
                auto &mod = state->scan.mods[index];
                if (!problem.isEmpty() || entry.id.isEmpty()) {
                    state->pending.append(index);
                    state->platform[mod.path] = problem.isEmpty()
                        ? QObject::tr("正在查询平台")
                        : QObject::tr("平台查询失败：%1").arg(problem);
                    continue;
                }
                if ((!entry.projectId.isEmpty() && entry.projectId != mod.identity.projectId) ||
                    !UpgradeModPreflight::matchesRelease(entry, state->game, state->loader)) {
                    // 批量接口只给最新一条，元数据缺失或目标不匹配时仍可逐项找到旧的可用版本。
                    state->pending.append(index);
                    state->platform[mod.path] = QObject::tr("正在查询平台");
                    continue;
                }
                mod.replacementAvailable = true;
                mod.replacement = entry;
                mod.replacementSource = ResourceCatalog::Source::Modrinth;
                mod.replacementProjectId = mod.identity.projectId;
                if (!dedicatedToLoader(entry, state->loader)) {
                    // 批量接口只回“最新那一版”，universal 版把另一侧加载器的前置也合了进来：
                    // 逐项再问一次，目标加载器有专用版时优先用专用版；问不到就沿用这一条
                    // （逐项那一趟的处理器不会把已有的发行版抹掉）。
                    state->pending.append(index);
                    state->platform[mod.path] = QObject::tr("正在核对目标加载器的专用发行版");
                    continue;
                }
                state->platform[mod.path] = QObject::tr("平台有目标发行版 %1")
                    .arg(entry.versionNumber.isEmpty() ? entry.id : entry.versionNumber);
            }
            state->batchMods.clear();
            (*advance)();
        });

    const auto select = [dialog, store, state, versions, sourceId, render, advance](const QString &key, const QString &target) {
        const QString selectedLoader = dialog->property("upgradeTargetLoader").toString();
        const QString selectedLoaderVersion = dialog->property("upgradeTargetLoaderVersion").toString();
        if (key != QStringLiteral("upgrade")) return;
        if (dialog->property("upgradeSkipMods").toBool()) {
            ++state->generation;
            state->target = QStringLiteral("@skip");
            state->stopPlatformQueries(QString());
            store->abortAll();
            render();
            return;
        }
        if (target == state->target && state->ready
            && (!dialog->property("modernUpgradeFlow").toBool() || selectedLoader == state->loader)) {
            if (target.startsWith(QStringLiteral("@download:")) && selectedLoaderVersion != state->loaderVersion) {
                state->loaderVersion = selectedLoaderVersion;
                render();
            }
            return;
        }
        state->target = target; state->platform.clear(); state->pending.clear(); state->attempts.clear(); state->index = 0; state->active.clear(); state->batchKey.clear(); ++state->generation;
        state->batchMods.clear();
        state->fallbackProjects.clear(); state->fallbackTried.clear(); state->resetApi();
        // 换了目标：预检写回来的终态发行版只对上一个目标有效。
        dialog->setProperty("upgradeResolvedVersions", QVariantMap());
        store->abortAll();
        const QString previousGame = state->game, previousLoader = state->loader;
        state->game.clear(); state->loader.clear();
        state->loaderVersion = selectedLoaderVersion;
        state->javaMajor = dialog->property("upgradeRuntimeJavaMajor").toInt();
        if (target.startsWith(QStringLiteral("@download:"))) {
            state->game = target.mid(10);
            // 加载器名走 `InstancePagesController::loaderName()`，**不读
            // `displayParts().loaderName`**：那一格只有我们自己的安装器会写，PCL / HMCL 合并出来
            // 的实例（加载器只写在版本 json 的 `libraries` 里）在那儿是空的 ⇒ 这一趟会按「原版」
            // 评估模组兼容。写法与 `InstanceUpgradeController.cpp:53/157` 同一套。
            const auto sourceParts = versions->displayParts(sourceId);
            const QString sourceLoader =
                InstancePagesController::loaderName(sourceParts, versions);
            state->loader = dialog->property("modernUpgradeFlow").toBool() ? selectedLoader
                : sourceLoader.toLower();
        }
        else if (!target.isEmpty()) {
            const auto parts = versions->displayParts(target);
            state->game = parts.realVersion.isEmpty() ? parts.id : parts.realVersion;
            QString targetLoaderVersion;
            state->loader =
                InstancePagesController::loaderName(parts, versions, &targetLoaderVersion).toLower();
            if (state->loaderVersion.isEmpty()) state->loaderVersion = targetLoaderVersion;
        }
        // 升级页挑过的那一版只在同一个目标里有效（重新检查不清）。
        if (state->game != previousGame || state->loader != previousLoader) state->apiPickedId.clear();
        for (auto &mod : state->scan.mods) {
            mod.replacementAvailable = false;
            mod.replacementChosen = false;
            mod.lookup = Mod::Lookup::Unknown;
        }
        if (!state->ready || state->game.isEmpty() || state->loader.isEmpty()) {
            if (state->ready && !state->game.isEmpty() && state->loader.isEmpty()) {
                for (const auto &mod : std::as_const(state->scan.mods))
                    state->platform[mod.path] = QObject::tr("纯原版不会加载模组");
            }
            render();
            return;
        }
        // 「Fabric API」那一行：目标是 Fabric、来源实例里没有（扫描时已认过）才去问列表。
        if (state->ready && state->loader == QStringLiteral("fabric") && !state->game.isEmpty()
            && !state->scan.fabricApiPresent) {
            state->api = State::Api::Fetching;
            state->apiKey = FabricApi::upgradeRequestKey(state->game);
            store->fetchVersions(state->apiKey, FabricApi::modrinthProjectId(), ResourceCatalog::Source::Modrinth,
                                 state->game, QStringLiteral("fabric"));
        }
        // 先用**一发批量接口**把 Modrinth 身份、哈希可用的模组问一遍（100 个哈希一发），
        // 只有它没返回的那些才退回逐个查询。50 个模组从 50 发请求降到 1 发。
        // 少于 8 个时不值得多这一发往返，直接走原来的逐项查询。
        QStringList sha1s;
        for (int i = 0; i < state->scan.mods.size(); ++i) {
            const Mod &mod = state->scan.mods.at(i);
            if (!mod.identified) continue;
            if (!mod.sha1.isEmpty() && mod.identity.source == ResourceCatalog::Source::Modrinth) {
                const QString sha1 = mod.sha1.toLower();
                if (!state->batchMods.contains(sha1)) sha1s.append(sha1);
                state->batchMods.insert(sha1, i);
            } else state->pending.append(i);
        }
        if (sha1s.size() >= 8) {
            for (int i : std::as_const(state->batchMods))
                state->platform[state->scan.mods.at(i).path] = QObject::tr("正在查询平台");
            state->batchKey = QStringLiteral("upgrade-assess-batch:%1:%2")
                                  .arg(quintptr(dialog)).arg(state->generation);
            store->fetchLatestVersions(state->batchKey, sha1s, state->game, state->loader);
        } else {
            state->pending.append(state->batchMods.values());
            state->batchMods.clear();
        }
        render();
        const auto generation = state->generation;
        QTimer::singleShot(300, dialog, [state, advance, generation] { if (generation == state->generation) (*advance)(); });
        QTimer::singleShot(180000, dialog, [dialog, store, state, render, generation] {
            if (generation != state->generation || !dialog->property("upgradeAssessmentQuerying").toBool()) return;
            state->stopPlatformQueries(QObject::tr("平台查询超时，不能视为无适配版"));
            store->abortAll();
            render();
        });
    };
    QObject::connect(dialog, &InstanceSettingsDialog::stopUpgradeQueryRequested, dialog, [store, state, render] {
        ++state->generation;
        state->stopPlatformQueries(QObject::tr("平台查询已停止，结果未确认"));
        store->abortAll();
        render();
    });
    QObject::connect(dialog, &InstanceSettingsDialog::transferTargetChosen, dialog, select);
    // 「重新检查」那一颗**不在这儿 findChild**：产品的顺序是开页那一刻就 attach，而「升级」
    // 页是第一次切过去才建的（见 InstanceSettingsDialog::ensurePage()）—— 这里拿到的是
    // nullptr，`clicked → startScan` 就静默接不上（点了什么都不发生）。改成接对话框自己那一发
    // 信号（按钮在页里发，见 buildLifecyclePage()）；那一颗的可用性也**用时再找**，同一个理由。
    const auto setRefreshEnabled = [dialog](bool on) {
        if (auto *button = dialog->findChild<QPushButton *>(QStringLiteral("instanceUpgradeRecheck"))) {
            button->setEnabled(on);
        }
    };
    const auto startScan = [dialog, store, state, root, sourceId, identityCache, stop, select, render,
                            setRefreshEnabled] {
        if (state->started && !state->ready) return;
        state->started = true; state->ready = false;
        state->active.clear(); state->pending.clear(); state->batchKey.clear();
        state->index = 0;
        state->batchMods.clear();
        ++state->generation; store->abortAll();
        state->resetApi();
        // 重新检查：预检写回来的终态发行版作废，重新算。
        dialog->setProperty("upgradeResolvedVersions", QVariantMap());
        dialog->setProperty("upgradeAssessmentReading", true); render();
        setRefreshEnabled(false);
        auto *watcher = new QFutureWatcher<QPair<Scan, int>>(dialog);
        QObject::connect(watcher, &QFutureWatcher<QPair<Scan, int>>::finished, dialog,
                         [watcher, dialog, state, select, setRefreshEnabled] {
            const auto result = watcher->result();
            state->scan = result.first;
            state->sourceLacksApi = !state->scan.fabricApiPresent;
            dialog->setProperty("upgradeRuntimeJavaMajor", result.second);
            state->ready = true; state->target = QStringLiteral("@invalid");
            dialog->setProperty("upgradeAssessmentReading", false);
            setRefreshEnabled(true);
            select(QStringLiteral("upgrade"), dialog->transferTarget(QStringLiteral("upgrade"))); watcher->deleteLater();
        });
        const QString javaPath = dialog->property("upgradeRuntimeJavaPath").toString();
        const int knownJavaMajor = dialog->property("upgradeRuntimeJavaMajor").toInt();
        watcher->setFuture(QtConcurrent::run([root, sourceId, identityCache, stop, javaPath, knownJavaMajor] {
            const int major = knownJavaMajor > 0 || javaPath.isEmpty()
                ? knownJavaMajor : GlobalJavaSettings::probeJavaMajorVersion(javaPath);
            return qMakePair(scan(root, sourceId, identityCache, stop), major);
        }));
    };
    QObject::connect(dialog, &InstanceSettingsDialog::upgradeRecheckRequested, dialog, startScan);
    QObject::connect(dialog, &InstanceSettingsDialog::transferTargetChosen, dialog,
        [dialog, state, startScan](const QString &key, const QString &) {
            if (key != QStringLiteral("upgrade") || state->started || dialog->property("upgradeSkipMods").toBool()) return;
            startScan();
        });
}



