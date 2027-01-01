/**
 * @file ModNameIndex.hpp
 * @brief 读取百科名称、项目身份及网址。只有项目身份或已核对的网址参与跨平台关联。
 */
#pragma once

#include "ResourceCatalog.hpp"
#include "../util/AppPaths.hpp"

#include <QCoreApplication>
#include <QFile>
#include <QFutureWatcher>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPointer>
#include <QRegularExpression>
#include <QSettings>
#include <QUrl>
#include <QtConcurrent/QtConcurrentRun>
#include <algorithm>
#include <functional>
#include <tuple>
#include <utility>

class ModNameIndex {
public:
    using Source = ResourceCatalog::Source;

    struct Project {
        QString id;
        QStringList urls;
    };
    struct Entry {
        qint64 id = 0;
        QString chinese;
        QString original;
        Project curseforge;
        Project modrinth;
        const Project &project(Source source) const {
            return source == Source::CurseForge ? curseforge : modrinth;
        }
        QString wikiUrl() const {
            return QStringLiteral("https://www.mcmod.cn/class/%1.html").arg(id);
        }
    };
    struct Match {
        const Entry *entry = nullptr;
        bool projectIdentity = false;
    };

    // 热门模组首次加载时并行读名称表。后台只读独立的索引，完成后在界面线程交接。
    static void preloadLocal(QObject *owner) {
        const QString root = AppPaths::localDataRoot();
        if (root == localLoadedRoot() ||
            (pendingLoad() && pendingLoad()->objectName() == root)) return;
        auto *job = new QFutureWatcher<ModNameIndex>(owner);
        job->setObjectName(root);
        pendingLoad() = job;
        QObject::connect(job, &QFutureWatcher<ModNameIndex>::finished, owner, [root, job] {
            job->deleteLater();
            if (pendingLoad() != job) return;
            pendingLoad().clear();
            if (root != AppPaths::localDataRoot() || root == localLoadedRoot()) return;
            localIndex() = job->result();
            localLoadedRoot() = root;
        });
        job->setFuture(QtConcurrent::run([root] { return readIndex(root); }));
    }

    /// 报告在拿到本地索引后才排缺项。复用进行中的读取，关闭报告只撤掉自己的回调。
    static void whenLocalReady(QObject *context, std::function<void(const ModNameIndex &)> useIndex) {
        const auto root = AppPaths::localDataRoot();
        if (root == localLoadedRoot()) {
            useIndex(localIndex());
            return;
        }
        preloadLocal(QCoreApplication::instance());
        const auto loading = pendingLoad();
        if (!loading) {
            useIndex({});
            return;
        }
        auto *watcher = new QFutureWatcher<ModNameIndex>(context);
        QObject::connect(watcher, &QFutureWatcher<ModNameIndex>::finished, context,
                         [root, loading, watcher, useIndex = std::move(useIndex)] {
            watcher->deleteLater();
            if (root == localLoadedRoot() && root == AppPaths::localDataRoot()) useIndex(localIndex());
            else if (loading && loading == pendingLoad() && loading->objectName() == root &&
                     root == AppPaths::localDataRoot())
                useIndex(watcher->result());
            else useIndex({});
        });
        watcher->setFuture(loading->future());
    }

    static const ModNameIndex &local() {
        const QString root = AppPaths::localDataRoot();
        QString &loadedRoot = localLoadedRoot();
        ModNameIndex &index = localIndex();
        if (root != loadedRoot) {
            index = readIndex(root);
            loadedRoot = root;
        }
        return index;
    }

    static void releaseLocal() {
        pendingLoad().clear();
        localIndex() = {};
        localLoadedRoot().clear();
    }

    void add(const QJsonDocument &document) {
        const QJsonObject table = document.object();
        if (table.value(QStringLiteral("format")).toInt() != 1) return;
        for (const auto &value : table.value(QStringLiteral("entries")).toArray()) {
            const auto row = value.toObject();
            const qint64 id = row.value(QStringLiteral("mcmod_id")).toInteger();
            if (id <= 0) continue;
            Entry &entry = m_entries[id];
            entry.id = id;
            const auto chinese = row.value(QStringLiteral("name_zh")).toString().simplified();
            const auto original = row.value(QStringLiteral("name_en")).toString().simplified();
            if (!chinese.isEmpty()) entry.chinese = chinese;
            if (!original.isEmpty()) entry.original = original;
            readProject(row, Source::CurseForge, entry.curseforge);
            readProject(row, Source::Modrinth, entry.modrinth);
        }
    }

    void reindex() {
        m_names.clear();
        m_chinese.clear();
        m_projects.clear();
        for (const auto &entry : std::as_const(m_entries)) {
            indexKey(m_names, nameKey(entry.original), entry.id);
            const auto chinese = nameKey(entry.chinese);
            indexKey(m_names, chinese, entry.id);
            indexKey(m_chinese, chinese, entry.id);
            for (const auto source : {Source::Modrinth, Source::CurseForge}) {
                const auto &project = entry.project(source);
                if (!project.id.isEmpty()) indexKey(m_projects, projectKey(source, project.id), entry.id);
                for (const auto &url : project.urls) indexKey(m_projects, url, entry.id);
            }
        }
    }

    Match match(Source source, const QString &id, const QString &url, const QString &title) const {
        const qint64 byId = m_projects.value(projectKey(source, id));
        const qint64 byUrl = m_projects.value(url);
        if (byId < 0 || byUrl < 0 || (byId > 0 && byUrl > 0 && byId != byUrl)) return {};
        const qint64 selected = byId > 0 ? byId : byUrl;
        if (selected > 0) return {entryFor(selected), true};
        const QString titleKey = nameKey(title);
        const qint64 exact = m_names.value(titleKey);
        if (exact > 0) return {entryFor(exact), false};
        // Platform titles often append a short alias, for example
        // "Just Enough Items (JEI)". Match a unique full name contained in
        // that title so the direct MC百科 link does not fall back to search.
        qint64 partial = 0;
        // 复用建索引时规范化过的中英文名。重名键记为 -1，同一项目的两个别名可同时命中。
        if (titleKey.size() < 3 || exact < 0) return {};
        for (auto it = m_names.cbegin(); it != m_names.cend(); ++it) {
            const auto &name = it.key();
            if (name.size() < 3 || name.size() > titleKey.size() || !titleKey.contains(name)) continue;
            if (it.value() < 0 || (partial != 0 && partial != it.value())) return {};
            partial = it.value();
        }
        return {entryFor(partial), false};
    }

    QString searchName(const QString &query) const {
        const auto *entry = entryFor(m_chinese.value(nameKey(query)));
        return entry != nullptr && !entry->original.isEmpty() ? entry->original : query;
    }

    QStringList partialSearchNames(const QString &query) const {
        const QString needle = nameKey(query);
        if (needle.size() < 2) return {};

        struct Candidate {
            QString name;
            qsizetype position;
            qsizetype length;
            qint64 id;
        };
        QList<Candidate> candidates;
        for (auto it = m_chinese.cbegin(); it != m_chinese.cend(); ++it) {
            const qsizetype position = it.key().indexOf(needle);
            if (position < 0) continue;
            const auto *entry = entryFor(it.value());
            if (entry && !entry->original.isEmpty())
                candidates.append({entry->original, position, it.key().size(), entry->id});
        }
        std::sort(candidates.begin(), candidates.end(), [](const auto &a, const auto &b) {
            return std::tie(a.position, a.length, a.id) < std::tie(b.position, b.length, b.id);
        });

        constexpr qsizetype maxSearchTerms = 3;
        QStringList names;
        for (const auto &candidate : candidates) {
            if (names.contains(candidate.name, Qt::CaseInsensitive)) continue;
            names.append(candidate.name);
            if (names.size() == maxSearchTerms) break;
        }
        return names;
    }

    static QStringList fileNameFormats() {
        return {QStringLiteral("original"), QStringLiteral("corner-brackets"), QStringLiteral("square-brackets"),
                QStringLiteral("prefix"), QStringLiteral("suffix")};
    }

    /// 平台文件名 → 按「设置 → 下载 → 下载的文件名」处理后的落盘名。
    ///
    /// 下载、更新、实例升级替换**共用这一处**：后两者本质上也是下载，文件名得跟下载
    /// 那一套（原名 / 中文名 / 方括号…）一致，不然同一个模组从下载页装是
    /// `[钠] sodium.jar`、从升级替换进来却是 `sodium.jar`。
    /// 认不出中文名时原样回平台名；调用方仍需过 `InstanceFiles::validateFileName()`。
    static QString downloadFileName(const QString &platformFilename, Source source,
                                    const QString &projectId, const QString &pageUrl = {},
                                    const QString &title = {}) {
        if (projectId.isEmpty()) return platformFilename;
        const Match match = local().match(source, projectId, pageUrl, title);
        if (!match.entry || match.entry->chinese.isEmpty()) return platformFilename;
        const QString format = QSettings().value(QStringLiteral("Resource/ModFileNameFormat")).toString();
        return formatJarName(platformFilename, match.entry->chinese, format);
    }

    static QString formatJarName(const QString &filename, QString chinese, const QString &format) {
        if (!filename.endsWith(QLatin1String(".jar"), Qt::CaseInsensitive)) return filename;
        static const QRegularExpression invalid(QStringLiteral(R"([<>:"/\\|?*\p{Cc}\p{Cf}])"));
        chinese.replace(invalid, QStringLiteral(" "));
        chinese = chinese.simplified();
        if (chinese.isEmpty()) return filename;
        if (format == QLatin1String("corner-brackets")) return QStringLiteral("【%1】 %2").arg(chinese, filename); // i18n-ignore
        if (format == QLatin1String("square-brackets")) return QStringLiteral("[%1] %2").arg(chinese, filename);
        if (format == QLatin1String("prefix")) return QStringLiteral("%1-%2").arg(chinese, filename);
        if (format == QLatin1String("suffix"))
            return QStringLiteral("%1-%2%3").arg(filename.chopped(4), chinese, filename.last(4));
        return filename;
    }

    static QString displayMode() {
        return QSettings().value(QStringLiteral("Resource/ModNameMode"), QStringLiteral("default")).toString();
    }

    static QString displayName(const QString &original, const Entry *entry, const QString &mode = displayMode()) {
        if (entry == nullptr || entry->chinese.isEmpty()) return original;
        if (mode == QLatin1String("chinese")) return entry->chinese;
        if (mode == QLatin1String("both") && !original.isEmpty() && original != entry->chinese)
            return QStringLiteral("%1 (%2)").arg(entry->chinese, original);
        return original;
    }

    static QString projectUrl(Source source, const QString &input) {
        static const QRegularExpression mr(QStringLiteral(R"(\A/mod/([A-Za-z0-9_-]{1,100})/?\z)"));
        static const QRegularExpression cf(QStringLiteral(R"(\A/minecraft/mc-mods/([A-Za-z0-9_-]{1,100})/?\z)"));
        const QUrl url(input, QUrl::StrictMode);
        const bool forge = source == Source::CurseForge;
        if (url.scheme() != QLatin1String("https") || !url.userInfo().isEmpty() || url.port() != -1) return {};
        if (forge ? url.host() != QLatin1String("www.curseforge.com")
                  : url.host() != QLatin1String("modrinth.com")) return {};
        const auto match = (forge ? cf : mr).match(url.path());
        return match.hasMatch() ? ResourceCatalog::projectPageUrl(source, ResourceCatalog::Kind::Mod, match.captured(1)) : QString();
    }

private:
    static QPointer<QFutureWatcher<ModNameIndex>> &pendingLoad() {
        static QPointer<QFutureWatcher<ModNameIndex>> job;
        return job;
    }

    static ModNameIndex readIndex(const QString &root) {
        ModNameIndex next;
        next.load(QStringLiteral(":/assets/mcmod/mod-map.json"));
        next.load(QStringLiteral(":/assets/mcmod/verified-projects.json"));
        next.load(root + QStringLiteral("/mod-map.json"));
        next.load(root + QStringLiteral("/mod-map-project-urls.json"));
        next.reindex();
        return next;
    }

    static QString &localLoadedRoot() {
        static QString root;
        return root;
    }
    static ModNameIndex &localIndex() {
        static ModNameIndex index;
        return index;
    }

    void load(const QString &path) {
        QFile file(path);
        if (file.open(QIODevice::ReadOnly) && file.size() <= 24 * 1024 * 1024)
            add(QJsonDocument::fromJson(file.readAll()));
    }

    static QString nameKey(const QString &name) {
        return name.normalized(QString::NormalizationForm_KC).simplified().toCaseFolded();
    }

    static QString projectKey(Source source, const QString &id) {
        return ResourceCatalog::sourceKey(source) + QLatin1Char(':') + id;
    }

    const Entry *entryFor(qint64 id) const {
        const auto found = m_entries.constFind(id);
        return found == m_entries.cend() ? nullptr : &found.value();
    }

    static void indexKey(QHash<QString, qint64> &index, const QString &key, qint64 id) {
        if (key.isEmpty()) return;
        auto &existing = index[key];
        existing = existing == 0 || existing == id ? id : -1;
    }

    static void readProject(const QJsonObject &row, Source source, Project &project) {
        const QString key = ResourceCatalog::sourceKey(source);
        const auto rawId = row.value(key + QStringLiteral("_id"));
        static const QRegularExpression mrId(QStringLiteral(R"(\A[A-Za-z0-9]{8}\z)"));
        const qint64 cfId = rawId.toInteger();
        const QString id = source == Source::CurseForge
            ? (cfId > 0 && cfId <= 4294967295LL ? QString::number(cfId) : QString())
            : (mrId.match(rawId.toString()).hasMatch() ? rawId.toString() : QString());
        if (!id.isEmpty()) project.id = id;
        for (const auto &link : row.value(key).toArray()) {
            const QString url = projectUrl(source, link.isString() ? link.toString()
                                                                 : link.toObject().value(QStringLiteral("url")).toString());
            if (!url.isEmpty() && !project.urls.contains(url)) project.urls.append(url);
        }
    }

    QHash<qint64, Entry> m_entries;
    QHash<QString, qint64> m_projects;
    QHash<QString, qint64> m_names;
    QHash<QString, qint64> m_chinese;
};
