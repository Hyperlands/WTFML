/**
 * @file PresetControllerEditor.cpp
 * @brief 预设编辑工作区、实例内容选择和草稿提取。
 */

#include "PresetController.hpp"
#include "OverlayHost.hpp"
#include "PresetEditorPage.hpp"
#include "PresetInstancePicker.hpp"
#include "download/DownloadCheckpoint.hpp"
#include "download/ResourceCatalog.hpp"
#include "download/ResourceStore.hpp"
#include "manage/ModpackExport.hpp"
#include "manage/VersionManager.hpp"
#include "presets/GenericFiles.hpp"
#include "presets/InstalledModInventory.hpp"
#include "presets/PresetCapture.hpp"
#include "presets/PresetCompatibility.hpp"
#include "presets/PresetModTargets.hpp"
#include "presets/PresetWorkspace.hpp"
#include "util/AppPaths.hpp"
#include "util/ImageDecode.hpp"
#include "util/ZipUtil.hpp"
#include "util/WriteDirectoryGuard.hpp"
#include <QCryptographicHash>
#include <QCache>
#include <QDataStream>
#include <QDeadlineTimer>
#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QPromise>
#include <QJsonArray>
#include <QLayout>
#include <QMutex>
#include <QSaveFile>
#include <QSet>
#include <QTemporaryDir>
#include <QtConcurrent/QtConcurrentRun>
#include <algorithm>
#include <memory>

namespace {

QHash<QString, QImage> packIcons(const QStringList &paths) {
    QHash<QString, QImage> icons;
    QStringList archives;
    const auto storeIcon = [&icons](const QString &path, const QByteArray &data) {
        const auto image = ImageDecode::decode(data);
        if (!image.isNull())
            icons.insert(path, image.scaled(32, 32, Qt::KeepAspectRatio, Qt::SmoothTransformation));
    };
    for (const auto &path : paths) {
        if (!DownloadCheckpoint::safePath(path)) continue;
        const QFileInfo info(path);
        if (info.isFile()) {
            archives.append(path);
        } else if (info.isDir()) {
            const auto iconPath = QDir(path).filePath(QStringLiteral("pack.png"));
            QFile icon(iconPath);
            if (DownloadCheckpoint::safePath(iconPath) && icon.open(QIODevice::ReadOnly) && icon.size() <= 1024 * 1024)
                storeIcon(path, icon.read(1024 * 1024 + 1));
        }
    }
    const auto metadata = ZipUtil::readMetadataBatch(archives, {QStringLiteral("pack.png")});
    for (auto it = metadata.cbegin(); it != metadata.cend(); ++it)
        storeIcon(it.key(), it.value().entries.value(QStringLiteral("pack.png")));
    return icons;
}

bool chooseFromInstance(PresetInstancePicker &picker, QWidget *owner) {
    auto *overlay = OverlayHost::forWidget(owner);
    if (!overlay && owner) overlay = owner->window()->findChild<OverlayHost *>();
    return (overlay ? overlay->execPrompt(&picker) : picker.exec()) == QDialog::Accepted;
}

QString cachedModIcon(const QString &platform, const QString &projectId) {
    ResourceCatalog::Hit hit;
    if (projectId.isEmpty() || !ResourceCatalog::sourceFromKey(platform, &hit.source)) return {};
    hit.projectId = projectId;
    const QString path = ResourceStore::iconCachePath(hit.iconCacheId());
    return QFileInfo::exists(path) ? path : QString();
}

QString projectTitleCachePath(const PresetModEditor::ProjectKey &key) {
    const auto id = (key.first + QLatin1Char(':') + key.second).toUtf8();
    const auto hash = QCryptographicHash::hash(id, QCryptographicHash::Sha256).toHex();
    return AppPaths::iconCacheDir() + QStringLiteral("/project-") + QString::fromLatin1(hash) + QStringLiteral(".title");
}

constexpr qint64 kProjectTitleLimit = 4096;

QString cachedProjectTitle(const PresetModEditor::ProjectKey &key) {
    QFile file(projectTitleCachePath(key));
    if (!file.open(QIODevice::ReadOnly) || file.size() > kProjectTitleLimit) return {};
    return QString::fromUtf8(file.read(kProjectTitleLimit)).trimmed();
}

void cacheProjectTitle(const PresetModEditor::ProjectKey &key, const QString &title) {
    const auto bytes = title.toUtf8();
    if (bytes.isEmpty() || bytes.size() > kProjectTitleLimit || !QDir().mkpath(AppPaths::iconCacheDir())) return;
    QSaveFile file(projectTitleCachePath(key));
    if (file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size()) file.commit();
}

void connectModProjectLookup(PresetModEditor *editor, const QString &modrinthBase,
                             const QString &curseForgeBase, const QString &curseForgeKey) {
    editor->setProjectTitleReader(cachedProjectTitle);
    auto *store = new ResourceStore(editor);
    store->setModrinthApiBaseOverride(modrinthBase);
    store->setCurseForgeApiBaseOverride(curseForgeBase);
    store->setCurseForgeApiKey(curseForgeKey);
    struct Lookups {
        QHash<QString, QList<PresetModEditor::ProjectKey>> projectsByRequest;
        QHash<QString, QSet<PresetModEditor::ProjectKey>> projectsByIcon;
    };
    const auto lookups = std::make_shared<Lookups>();
    QObject::connect(store, &ResourceStore::iconReady, editor,
        [editor, lookups](const QString &iconId, const QPixmap &icon) {
            const auto keys = lookups->projectsByIcon.value(iconId);
            for (const auto &key : keys) editor->setProjectIcon(key, QIcon(icon));
        });
    QObject::connect(store, &ResourceStore::projectsFinished, editor,
        [editor, store, lookups](const QString &request, const QList<ResourceCatalog::Hit> &hits, const QString &) {
            const auto keys = lookups->projectsByRequest.take(request);
            QHash<PresetModEditor::ProjectKey, QString> titles;
            for (const auto &hit : hits) {
                const auto platform = ResourceCatalog::sourceKey(hit.source);
                const auto iconId = hit.iconCacheId();
                const QString title = hit.title.trimmed();
                bool matched = false;
                for (const auto &key : keys) {
                    if (key.first != platform || (key.second != hit.projectId &&
                        (hit.slug.isEmpty() || key.second.compare(hit.slug, Qt::CaseInsensitive) != 0))) continue;
                    titles.insert(key, title);
                    cacheProjectTitle(key, title);
                    lookups->projectsByIcon[iconId].insert(key);
                    matched = true;
                }
                if (matched) {
                    if (!titles.contains({platform, hit.projectId})) cacheProjectTitle({platform, hit.projectId}, title);
                    store->requestIcon(hit);
                }
            }
            for (const auto &key : keys) editor->setProjectTitle(key, titles.value(key));
        });
    QObject::connect(editor, &PresetModEditor::projectLookupRequested, store,
        [store, lookups](const QList<PresetModEditor::ProjectKey> &projects) {
            constexpr qsizetype batchSize = 50;
            for (const auto source : {ResourceCatalog::Source::Modrinth, ResourceCatalog::Source::CurseForge}) {
                const auto platform = ResourceCatalog::sourceKey(source);
                QList<PresetModEditor::ProjectKey> keys;
                for (const auto &key : projects)
                    if (key.first == platform) keys.append(key);
                for (qsizetype offset = 0; offset < keys.size(); offset += batchSize) {
                    const auto batch = keys.mid(offset, batchSize);
                    QStringList ids;
                    for (const auto &key : batch) ids.append(key.second);
                    const auto request = ResourceCatalog::projectsRequestKey(ids, source);
                    lookups->projectsByRequest.insert(request, batch);
                    store->fetchProjects(request, ids, source);
                }
            }
        });
}

QImage cachedModThumbnail(const QString &platform, const QString &id) {
    constexpr qint64 maxBytes = 1024 * 1024;
    QFile file(cachedModIcon(platform, id));
    if (file.fileName().isEmpty() || !file.open(QIODevice::ReadOnly) || file.size() > maxBytes) return {};
    const auto image = ImageDecode::decode(file.read(maxBytes));
    return image.isNull() ? QImage() : image.scaled(32, 32, Qt::KeepAspectRatio, Qt::SmoothTransformation);
}

void identifyModChoice(PresetInstancePicker::Item &item, const QString &platform, const QString &id) {
    item.selectable = true;
    const auto source = platform == QLatin1String("curseforge") ? QStringLiteral("CurseForge") : QStringLiteral("Modrinth");
    item.subtitle = source + QLatin1String(" / ") + id;
    item.data = QVariant::fromValue(PresetModEditor::Entry{platform, id, item.name, {}, {}, true});
}

struct CachedModChoices {
    QList<PresetInstancePicker::Item> items;
    QDeadlineTimer expiry{10 * 60 * 1000};
};

struct ModChoiceCache {
    QMutex mutex;
    QCache<QByteArray, CachedModChoices> entries{4096};
};

ModChoiceCache &modChoiceCache() {
    static ModChoiceCache cache;
    return cache;
}

void loadModChoices(QPromise<PresetInstancePicker::LoadResult> &promise,
                    const QString &root, const QString &modrinthBase,
                    const VersionManager::CurseForgeResolveSettings &curseForge, bool loadIcons) {
    const auto inventory = Presets::scanInstalledMods(root, nullptr);
    if (promise.isCanceled()) return;
    if (!inventory.problem.isEmpty()) {
        promise.addResult(PresetInstancePicker::LoadResult{{}, inventory.problem});
        return;
    }

    QByteArray inputs;
    QDataStream stream(&inputs, QIODevice::WriteOnly);
    stream << root << modrinthBase << curseForge.apiBaseOverride << !curseForge.apiKey.isEmpty();
    for (const auto &file : inventory.files) stream << file.path << file.sha1 << file.projectKey;
    const auto cacheKey = QCryptographicHash::hash(inputs, QCryptographicHash::Sha256);
    auto &cache = modChoiceCache();
    {
        const QMutexLocker lock(&cache.mutex);
        if (const auto *cached = cache.entries.object(cacheKey); cached && !cached->expiry.hasExpired()) {
            promise.addResult(PresetInstancePicker::LoadResult{cached->items, {}});
            return;
        }
    }

    QList<PresetInstancePicker::Item> items;
    QStringList paths;
    QStringList unknownHashes;
    for (const auto &file : inventory.files) {
        PresetInstancePicker::Item item;
        item.name = QFileInfo(file.path).fileName();
        const int separator = file.projectKey.indexOf(QLatin1Char(':'));
        if (separator > 0 && separator + 1 < file.projectKey.size()) {
            identifyModChoice(item, file.projectKey.left(separator), file.projectKey.mid(separator + 1));
        } else {
            item.selectable = false;
            item.subtitle = QCoreApplication::translate("PresetController", "正在识别来源…");
            unknownHashes.append(file.sha1);
        }
        paths.append(file.path);
        items.append(std::move(item));
    }
    promise.addResult(PresetInstancePicker::LoadResult{items, {}});

    // 每批先读取包内图标，候选和占位图已经可用，平台反查排在本地图标之后。
    constexpr int batchSize = 16;
    for (int offset = 0; loadIcons && offset < paths.size() && !promise.isCanceled(); offset += batchSize) {
        const auto batch = paths.mid(offset, batchSize);
        const auto icons = ZipUtil::readIconsBatch(batch, [&promise] { return promise.isCanceled(); });
        if (promise.isCanceled()) return;
        for (int i = 0; i < batch.size(); ++i) {
            auto &item = items[offset + i];
            const auto found = icons.constFind(batch.at(i));
            if (found != icons.cend()) {
                const auto image = ImageDecode::decode(*found);
                if (!image.isNull())
                    item.icon = image.scaled(32, 32, Qt::KeepAspectRatio, Qt::SmoothTransformation);
            }
            if (item.icon.isNull() && item.selectable) {
                const auto entry = item.data.value<PresetModEditor::Entry>();
                item.icon = cachedModThumbnail(entry.platform, entry.projectId);
            }
        }
        promise.addResult(PresetInstancePicker::LoadResult{items.mid(offset, batch.size()), {}, offset});
    }

    const auto cacheResult = [&] {
        if (!loadIcons || promise.isCanceled() || items.isEmpty()) return;
        const QMutexLocker lock(&cache.mutex);
        cache.entries.insert(cacheKey, new CachedModChoices{items}, items.size());
    };
    if (unknownHashes.isEmpty()) {
        cacheResult();
        return;
    }
    if (promise.isCanceled()) return;
    VersionManager worker;
    worker.setModrinthApiBaseOverride(modrinthBase);
    worker.setCurseForgeApiKey(curseForge.apiKey);
    worker.setCurseForgeApiBaseOverride(curseForge.apiBaseOverride);
    QHash<QString, ModpackExport::ModrinthHit> hits;
    const QString modrinthProblem = worker.lookupModrinthVersionFiles(unknownHashes, &hits);
    if (promise.isCanceled()) return;
    const auto applyIdentity = [](PresetInstancePicker::Item &item, const QString &platform, const QString &id) {
        identifyModChoice(item, platform, id);
        if (item.icon.isNull()) item.icon = cachedModThumbnail(platform, id);
    };
    for (qsizetype i = 0; i < items.size(); ++i) {
        auto &item = items[i];
        if (item.selectable) continue;
        const auto hit = hits.constFind(inventory.files.at(i).sha1);
        if (hit != hits.cend() && !hit->projectId.isEmpty())
            applyIdentity(item, QStringLiteral("modrinth"), hit->projectId);
    }
    if (!hits.isEmpty()) promise.addResult(PresetInstancePicker::LoadResult{items, {}, 0});

    // 已有安装记录或 Modrinth 命中的文件不重复计算指纹。核对 SHA-1，避免把扫描后换掉的文件关联进去。
    QHash<qsizetype, quint32> fingerprintsByRow;
    QList<quint32> fingerprints;
    for (qsizetype i = 0; i < items.size(); ++i) {
        if (promise.isCanceled()) return;
        if (items.at(i).selectable) continue;
        const auto &file = inventory.files.at(i);
        ModpackExport::FileHashes hashes;
        if (DownloadCheckpoint::safePath(file.path) && ModpackExport::hashFile(file.path, true, &hashes, nullptr) &&
            hashes.fingerprintOk && hashes.sha1 == file.sha1) {
            fingerprintsByRow.insert(i, hashes.fingerprint);
            fingerprints.append(hashes.fingerprint);
        }
    }
    if (promise.isCanceled()) return;
    QHash<quint32, ModpackExport::CurseForgeHit> curseForgeHits;
    const QString curseForgeProblem = worker.lookupCurseForgeFingerprints(fingerprints, &curseForgeHits);
    if (promise.isCanceled()) return;
    for (qsizetype i = 0; i < items.size(); ++i) {
        auto &item = items[i];
        if (item.selectable) continue;
        const auto fingerprint = fingerprintsByRow.constFind(i);
        const auto hit = fingerprint == fingerprintsByRow.cend() ? curseForgeHits.cend() : curseForgeHits.constFind(*fingerprint);
        if (hit != curseForgeHits.cend() && hit->projectId > 0 &&
            (hit->sha1.isEmpty() || hit->sha1.compare(inventory.files.at(i).sha1, Qt::CaseInsensitive) == 0)) {
            applyIdentity(item, QStringLiteral("curseforge"), QString::number(hit->projectId));
        } else if (fingerprint == fingerprintsByRow.cend() || !modrinthProblem.isEmpty() || !curseForgeProblem.isEmpty() || hit != curseForgeHits.cend()) {
            item.subtitle = QCoreApplication::translate("PresetController", "未能确认来源");
        } else {
            item.subtitle = QCoreApplication::translate("PresetController", "未识别来源");
        }
    }
    if (modrinthProblem.isEmpty() && curseForgeProblem.isEmpty()) cacheResult();
    const auto problem = loadIcons ? QString() : QStringList{modrinthProblem, curseForgeProblem}.join(QLatin1Char('\n')).trimmed();
    promise.addResult(PresetInstancePicker::LoadResult{std::move(items), problem, 0});
}

PresetInstancePicker::LoadResult loadPackChoices(const QString &root, const QString &part) {
    PresetInstancePicker::LoadResult result;
    if (!QFileInfo(root).isDir() || !DownloadCheckpoint::safePath(root)) return result;

    QStringList archives;
    const auto addDirectory = [&](const QString &relativeDir, const QString &world = {}) {
        const QDir dir(QDir(root).filePath(relativeDir));
        if (!DownloadCheckpoint::safePath(dir.path())) return;
        for (const auto &file : dir.entryInfoList({QStringLiteral("*.zip")}, QDir::Files | QDir::NoSymLinks)) {
            if (!DownloadCheckpoint::safePath(file.absoluteFilePath())) continue;
            PresetInstancePicker::Item item;
            item.name = file.fileName();
            item.subtitle = world.isEmpty() ? file.absolutePath() : world;
            QJsonObject payload{{"path", relativeDir + QLatin1Char('/') + file.fileName()},
                                {"_source", file.absoluteFilePath()}, {"copyOnly", true}};
            if (!world.isEmpty()) {
                payload["world"] = world;
                payload["name"] = file.fileName();
            }
            item.data = payload;
            archives.append(file.absoluteFilePath());
            result.items.append(std::move(item));
        }
    };
    if (part == QLatin1String("resourcePacks")) {
        addDirectory(QStringLiteral("resourcepacks"));
    } else if (part == QLatin1String("shaderPacks")) {
        addDirectory(QStringLiteral("shaderpacks"));
    } else if (part == QLatin1String("dataPacks")) {
        const QDir saves(QDir(root).filePath(QStringLiteral("saves")));
        if (DownloadCheckpoint::safePath(saves.path())) {
            for (const auto &world : saves.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::NoSymLinks)) {
                addDirectory(QStringLiteral("saves/%1/datapacks").arg(world.fileName()), world.fileName());
            }
        }
    }
    const auto icons = ZipUtil::readIconsBatch(archives);
    for (qsizetype i = 0; i < archives.size(); ++i) {
        const auto icon = icons.constFind(archives.at(i));
        if (icon == icons.cend()) continue;
        const auto image = QImage::fromData(*icon);
        if (!image.isNull())
            result.items[i].icon = image.scaled(32, 32, Qt::KeepAspectRatio, Qt::SmoothTransformation);
    }
    return result;
}

}  // namespace

QList<PresetInstancePicker::Instance> PresetController::editorPickerInstances(const QString &part) const {
    const auto instances = instanceItems();

    QList<PresetInstancePicker::Instance> result;
    for (const auto &instance : instances) {
        if (part == QLatin1String("mods")) {
            QString loader;
            m_versions->instanceLoaderInfo(instance.id, &loader, nullptr);
            if (!Presets::supportsModPresets(loader)) continue;
        }
        if (part == QLatin1String("dataPacks") && !m_versions->instanceSupportsDatapacks(instance.id)) continue;
        result.append({instance.id, instance.name});
    }
    return result;
}

void PresetController::openEditor(const QString &id, bool draft, int section) {
    if (m_editor && !leaveEditor())
        return;
    buildPage();
    QJsonObject state;
    if (!id.isEmpty()) {
        const bool isDraft = draft || id.startsWith("draft:");
        const auto key = id.startsWith("draft:") ? id.mid(6) : id;
        bool ok = false;
        const auto root = isDraft ? presetsRoot() + "/drafts" : presetsRoot();
        auto manifest = Presets::loadManifest(root, key, &ok);
        if (!ok) {
            m_page->showStatus(tr("无法读取预设，原文件保留。"));
            return;
        }
        state = Presets::editorDocument(manifest);
        state["_filesRoot"] = Presets::filesDir(root, key);
    } else {
        state["id"] = Presets::newPresetId();
        state["name"] = QString();
    }
    QSet<QString> editableSections;
    for (const auto &v : state.value("sections").toArray()) {
        const auto section = v.toObject();
        const auto kind = section.value("kind").toString();
        QString key;
        if (kind=="genericFiles" && !section.value("items").toArray().isEmpty()) key=kind+"/"+section.value("items").toArray().first().toObject().value("path").toString().section('/',0,0);
        if (key.isEmpty()) continue;
        if (editableSections.contains(key)) {
            m_page->showStatus(tr("此旧预设含多段同类内容，暂不能在统一编辑器中合并编辑。原内容保留，可从实例重新提取草稿。"));
            return;
        }
        editableSections.insert(key);
    }
    const bool embedded = section >= 0;
    if (!embedded && !m_host.showPage) {
        if (m_page) m_page->showStatus(tr("当前界面不能打开预设编辑器。"));
        return;
    }
    auto *editor = new PresetEditorPage(state, embedded ? m_page.data() : nullptr,
        embedded ? PresetEditorPage::Presentation::Embedded : PresetEditorPage::Presentation::FullPage,
        embedded && section == 0);
    editor->setPackIconProvider([](const QStringList &paths) { return QtConcurrent::run(packIcons, paths); });
    if (m_page) {
        editor->setInstalledModProvider([this, editor](QList<PresetModEditor::Entry> &out) {
            const QString modrinthBase = m_versions ? m_versions->modrinthApiRoot() : QString();
            const auto curseForge = m_versions ? m_versions->curseForgeResolveSettings()
                                               : VersionManager::CurseForgeResolveSettings{};
            PresetInstancePicker picker(
                editorPickerInstances(QStringLiteral("mods")),
                [this, modrinthBase, curseForge](const QString &instanceId) {
                    return QtConcurrent::run(loadModChoices, instanceRoot(instanceId), modrinthBase, curseForge, true);
                },
                tr("从实例选择模组"), tr("搜索模组名称"), m_page.data());
            if (!chooseFromInstance(picker, editor)) return false;
            for (const auto &item : picker.selectedItems())
                out.append(item.data.value<PresetModEditor::Entry>());
            return true;
        });
        editor->setPackPickerProvider([this, editor](const QString &part) {
            PresetInstancePicker picker(
                editorPickerInstances(part),
                [this, part](const QString &instanceId) {
                    return QtConcurrent::run(loadPackChoices, instanceRoot(instanceId), part);
                },
                tr("从实例添加"), tr("搜索文件"), m_page.data());
            return chooseFromInstance(picker, editor) ? picker.selectedItems()
                                                     : QList<PresetInstancePicker::Item>();
        });
        editor->setModIconProvider([](const PresetModEditor::Entry &entry) {
            return cachedModIcon(entry.platform, entry.projectId);
        });
        editor->setModProjectLookup([this](PresetModEditor *mods) {
            connectModProjectLookup(mods, m_versions ? m_versions->modrinthApiRoot() : QString(),
                m_versions ? m_versions->curseForgeResolveSettings().apiBaseOverride : QString(),
                m_presetApiKey);
        });
    }
    editor->saveRequested = [this](bool draft) { saveEditor(draft); };
    editor->backRequested = [this] { leaveEditor(); };
    editor->confirmReset = [this](const QString &text) {
        return m_editorPrompt &&
               m_editorPrompt(tr("放弃修改"), text, {tr("确认"), tr("取消")}, 0) == 0;
    };
    if (id.isEmpty() && !embedded) {
        auto *panel = new PresetCapturePanel(true, editor);
        panel->setAvailability(kSupportedEditorCapture);
        panel->setInstances(instanceItems());
        editor->addCapturePage(panel);
        connect(panel, &PresetCapturePanel::captureRequested, this,
                [this, editor](const QString &instanceId, const PresetManagePage::CaptureChoice &choice) {
                    captureForEditor(instanceId, editor, toSelection(choice), choice.mods);
                });
    }
    m_editor = editor;
    if (embedded) {
        editor->selectSection(section);
        m_page->embedEditor(editor);
        return;
    }
    const bool shown = m_host.showPage(
        editor, id.isEmpty() ? tr("新建预设") : tr("编辑预设"), -1,
        [this, editor](int) {
            // 走到这儿 = 那一页已经收掉了（用户自己走 / 存完自己走 / 这一层被别处收掉）。
            // 收尾只做一件事：把这一页还回去。列表刷新在 closeEditor() 里做过一遍了。
            if (m_editor == editor) {
                m_editor = nullptr;
                if (m_page) refreshList(m_currentId);
            }
            editor->hide();
            editor->deleteLater();
        });
    if (!shown) {
        m_editor = nullptr;
        editor->hide();
        editor->deleteLater();
        if (m_page) m_page->showStatus(tr("当前界面不能打开预设编辑器。"));
    }
}

void PresetController::closeEditor() {
    if (!m_editor)
        return;
    auto *editor = m_editor.data();
    m_editor = nullptr;
    if (m_page && m_page->hasEmbeddedEditor()) {
        m_page->removeEmbeddedEditor();
        editor->deleteLater();
        refreshList(m_currentId);
        return;
    }
    refreshList(m_currentId);
    // 收页 = accept()：覆盖层收到 finished 就拆这一层，随后 `pageClosed()` 叫到
    // openEditor() 里那条回调（reject() 已经被页面接管成"问要不要保存"，见
    // ui/PresetEditorPage 的 .hpp）。真正的 deleteLater 在那边做。
    editor->accept();
}
void PresetController::saveEditor(bool draft, const std::function<void(bool)> &done) {
    if (!m_editor || m_editorSaving || m_captureRunning) {
        if (done)
            done(false);
        return;
    }
    m_editorSaving = true;
    m_editor->setEnabled(false);
    m_editor->showProblem(tr("正在保存…"));
    const auto editor = m_editor;
    const auto document = editor->document();
    const auto root = presetsRoot();
    auto *watcher = new QFutureWatcher<Presets::EditorSaveResult>(this);
    connect(watcher, &QFutureWatcher<Presets::EditorSaveResult>::finished, this,
            [this, watcher, editor, draft, done] {
                auto result = watcher->result();
                watcher->deleteLater();
                m_editorSaving = false;
                if (editor) {
                    editor->setEnabled(true);
                    if (result.ok) {
                        if (!draft) editor->removeCapturePage();
                        editor->markSaved(result.document);
                        editor->showProblem(draft ? tr("草稿已保存") : tr("预设已保存"));
                        m_currentId = draft ? QStringLiteral("draft:")+result.manifest.id : result.manifest.id;
                        // 详情左栏正在编辑时，等离开再重读列表，保留当前标签和编辑文档。
                        if (!m_page || !m_page->hasEmbeddedEditor()) refreshList(m_currentId);
                    } else
                        editor->showSaveError(result.problem, result.missingName);
                }
                if (done)
                    done(result.ok);
            });
    watcher->setFuture(QtConcurrent::run(
        [root, document, draft] { return Presets::saveEditorDocument(root, document, draft); }));
}
bool PresetController::leaveEditor() {
    if (!m_editor)
        return true;
    if (m_editorSaving || m_editorPrompting || m_captureRunning)
        return false;
    if (!m_editor->isDirty()) {
        closeEditor();
        return true;
    }
    if (!m_editorPrompt)
        return false;
    m_editorPrompting = true;
    const int choice =
        m_editorPrompt(tr("未保存的修改"), tr("当前修改的处理方式"),
                       {tr("保存为草稿"), tr("保存为预设"), tr("不保存"), tr("取消")}, 2);
    m_editorPrompting = false;
    if (choice == 2) {
        closeEditor();
        return true;
    }
    if (choice != 0 && choice != 1)
        return false;
    QEventLoop loop;
    bool saved = false;
    saveEditor(choice == 0, [&](bool ok) {
        saved = ok;
        loop.quit();
    });
    if (m_editorSaving)
        loop.exec();
    if (!saved)
        return false;
    closeEditor();
    return true;
}

namespace {
/// 提取出来的一个模组：认出来的带着平台和项目号，认不出来的两格都空（编辑页里那行显示成
/// 「未知来源（请选择）」，等用户补）。
struct CapturedMod {
    QString platform;
    QString projectId;
    QString name;
};
struct EditorCapture {
    Presets::CaptureReport report;
    QJsonArray mods;
    /// 来源问询自己出的问题（没连上、接口回的东西读不懂）。只作提示，不影响"认出来几个"。
    QStringList lookupProblems;
    Presets::EditorSaveResult saved;
    int unresolved = 0;
};
} // namespace
QJsonArray PresetController::resolveCapturedMods(const QString &root, const QString &modrinthBase,
                                                const QString &curseForgeKey, const QString &curseForgeBase,
                                                QString *problem) {
    QPromise<PresetInstancePicker::LoadResult> promise;
    promise.start();
    loadModChoices(promise, root, modrinthBase, {curseForgeKey, curseForgeBase}, false);
    promise.finish();
    const auto future = promise.future();
    if (future.resultCount() == 0) return {};
    const auto result = future.resultAt(future.resultCount() - 1);
    if (problem) *problem = result.problem;
    QJsonArray references;
    for (const auto &item : result.items) {
        const auto mod = item.data.value<PresetModEditor::Entry>();
        references.append(QJsonObject{{"platform", mod.platform}, {"projectId", mod.projectId},
                                     {"name", QFileInfo(item.name).completeBaseName()}, {"required", true}});
    }
    return references;
}

void PresetController::captureForEditor(const QString &instanceId) {
    Presets::CaptureSelection selection;
    selection.config = false;
    selection.defaultConfigs = false;
    selection.malilib = false;
    selection.resourcePacks = true;
    selection.shaderPacks = true;
    selection.dataPacks = true;
    captureForEditor(instanceId, nullptr, selection, true);
}

void PresetController::captureForEditor(const QString &instanceId, PresetEditorPage *creationEditor,
                                        Presets::CaptureSelection selection, bool captureMods) {
    if (instanceId.isEmpty() || m_captureRunning || m_editorSaving ||
        (creationEditor && m_editor != creationEditor))
        return;
    if ((m_host.isRunning && m_host.isRunning(instanceId)) ||
        (m_host.isInstanceBusy && m_host.isInstanceBusy(instanceId))) {
        if (m_editor)
            m_editor->showProblem(tr("请先停止实例及其文件操作。"));
        else if (m_page)
            m_page->showStatus(tr("请先停止实例及其文件操作。"));
        return;
    }
    if (!creationEditor && !leaveEditor()) return;
    const QPointer<PresetEditorPage> editor(creationEditor);
    const auto previous = editor ? editor->document() : QJsonObject{};
    const auto id = editor ? previous.value("id").toString() : Presets::newPresetId();
    const auto root = presetsRoot();
    Presets::CaptureRequest request;
    request.instanceId = instanceId;
    request.instanceRoot = instanceRoot(instanceId);
    request.presetFilesRoot = Presets::filesDir(root + QStringLiteral("/drafts"), id);
    request.selection = selection;
    // 两个来源的设置在这儿就抄成值：工人里现建一台 `VersionManager`，不去碰控制器、
    // 页面和它们手上那些对象（和导出那条路同一个理由，见 ModpackExportController）。
    const QString modrinthBase = m_versions ? m_versions->modrinthApiRoot() : QString();
    const QString curseForgeKey = m_presetApiKey;
    const QString curseForgeBase =
        m_versions ? m_versions->curseForgeResolveSettings().apiBaseOverride : QString();
    auto *watcher = new QFutureWatcher<EditorCapture>(this);
    m_captureRunning = true;
    updatePageBusy();
    const auto status = captureMods ? tr("正在提取实例内容并识别模组来源…") : tr("正在提取实例内容…");
    if (editor) {
        editor->setEnabled(false);
        editor->showProblem(status);
    }
    if (m_page) {
        m_page->showStatus(status);
    }
    connect(
        watcher, &QFutureWatcher<EditorCapture>::finished, this,
        [this, watcher, editor, inCreation = creationEditor != nullptr, id, root] {
            auto capture = watcher->result();
            watcher->deleteLater();
            m_captureRunning = false;
            updatePageBusy();
            if (editor) editor->setEnabled(true);
            if (root != presetsRoot() || (inCreation && (!editor || m_editor != editor))) return;
            if (!capture.saved.ok) {
                if (editor) editor->showSaveError(capture.saved.problem, false);
                else if (m_page) m_page->showError(capture.saved.problem);
                return;
            }
            if (m_page) m_page->showStatus({});
            if (editor) {
                editor->markSaved(capture.saved.document);
                m_currentId = QStringLiteral("draft:") + id;
            } else {
                openEditor(id, true);
            }
            if (m_editor) {
                QStringList notes = capture.report.problems;
                if (capture.unresolved)
                    notes.prepend(
                        tr("Modrinth 和 CurseForge 均未识别 %1 个模组。可在模组页筛选来源未知的项目，补充或移除这些项目，也可在概览中停用模组部分。")
                            .arg(capture.unresolved));
                notes.append(capture.lookupProblems);
                m_editor->showProblem(notes.isEmpty() ? tr("草稿已保存") : notes.join('\n'));
            }
        });
    const auto readInstance = [captureMods, modrinthBase, curseForgeKey, curseForgeBase](const Presets::CaptureRequest &request) {
        EditorCapture result;
        if (!request.selection.isEmpty()) result.report = Presets::captureFromInstance(request);
        if (captureMods) {
            QString problem;
            result.mods = resolveCapturedMods(request.instanceRoot, modrinthBase, curseForgeKey, curseForgeBase, &problem);
            if (!problem.isEmpty()) result.lookupProblems.append(problem);
        }
        return result;
    };
    watcher->setFuture(QtConcurrent::run([readInstance, previous, root, id, request,
                                        instanceName = displayName(instanceId)] {
        EditorCapture result;
        const auto draftRoot = root + QStringLiteral("/drafts");
        if (!DownloadCheckpoint::safePath(draftRoot) ||
            !WriteDirectoryGuard::acquire(root, &result.saved.problem) ||
            !QDir().mkpath(draftRoot)) {
            if (result.saved.problem.isEmpty()) result.saved.problem = tr("无法保存提取的草稿。");
            return result;
        }
        QTemporaryDir staging(QDir(draftRoot).filePath(QStringLiteral(".WTFML-preset-capture-XXXXXX")));
        if (!staging.isValid()) {
            result.saved.problem = tr("提取失败：%1").arg(staging.errorString());
            return result;
        }
        auto stagedRequest = request;
        stagedRequest.presetFilesRoot = staging.path();
        result = readInstance(stagedRequest);
        if (result.report.sections.isEmpty() && result.mods.isEmpty()) {
            result.saved.problem = result.report.problem.isEmpty()
                ? tr("未收到任何内容。") : result.report.problem;
            return result;
        }

        auto document = previous;
        document["id"] = id;
        if (Presets::cleanDisplayName(document.value("name").toString()).isEmpty())
            document["name"] = instanceName;
        if (document.value("_filesRoot").toString().isEmpty())
            document["_filesRoot"] = request.presetFilesRoot;
        QList<Presets::PresetSection> sections;
        const auto priorSections = document.value("sections").toArray();
        for (const auto &section : priorSections) sections.append(Presets::sectionFromJson(section.toObject()));
        const auto hasGameSettings = [](const Presets::PresetSection &section) {
            return Presets::editorSectionPart(section) == QLatin1String("gameSettings");
        };
        if (std::none_of(sections.cbegin(), sections.cend(), hasGameSettings) &&
            std::any_of(result.report.sections.cbegin(), result.report.sections.cend(), hasGameSettings)) {
            auto enabled = document.value("enabledParts").toObject();
            enabled["gameSettings"] = true;
            document["enabledParts"] = enabled;
        }
        for (auto &section : result.report.sections) {
            QJsonArray items;
            for (const auto &value : section.items) {
                auto item = value.toObject();
                const auto path = item.value("path").toString();
                if (!path.isEmpty()) item["_source"] = staging.filePath(path);
                items.append(item);
            }
            section.items = items;
        }
        QJsonArray updatedSections;
        for (const auto &section : Presets::mergeCapturedSections(sections, result.report.sections))
            updatedSections.append(Presets::sectionToJson(section));
        document["sections"] = updatedSections;

        auto refs = document.value("modReferences").toArray();
        QSet<QString> existing;
        QSet<QString> unknown;
        for (const auto &ref : std::as_const(refs)) {
            const auto mod = Presets::modReferenceFromJson(ref.toObject());
            const auto key = mod.key();
            if (key.isEmpty()) unknown.insert(mod.name);
            else existing.insert(key);
        }
        for (const auto &value : std::as_const(result.mods)) {
            const auto mod = Presets::modReferenceFromJson(value.toObject());
            if (mod.projectId.isEmpty()) {
                if (unknown.contains(mod.name)) continue;
                unknown.insert(mod.name);
                ++result.unresolved;
            } else {
                const auto key = mod.platform + QLatin1Char(':') + mod.projectId;
                if (existing.contains(key)) continue;
                existing.insert(key);
            }
            refs.append(QJsonObject{
                {"platform", mod.platform}, {"projectId", mod.projectId},
                {"name", mod.name}, {"required", true}});
        }
        document["modReferences"] = refs;
        result.saved = Presets::saveEditorDocument(root, document, true, request.instanceId);
        return result;
    }));
}
