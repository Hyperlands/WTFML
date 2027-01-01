/**
 * @file DependencyPreview.hpp
 * @brief 更新差异和前置报告共用的只读明细。标题不参与判断，加载器只认对应项目和精确发行版的声明。
 */
#pragma once

#include "download/ModDependencies.hpp"
#include "download/ModNameIndex.hpp"
#include "download/ResourceStore.hpp"
#include <QCoreApplication>
#include <QLabel>
#include <QPlainTextEdit>
#include <QPointer>
#include <QRegularExpression>
#include <QScrollBar>
#include <QTimer>
#include <QUuid>
#include <QVBoxLayout>
#include <functional>
#include <utility>

class DependencyPreview final : public QWidget {
    using Source = ResourceCatalog::Source;
    using Version = ResourceCatalog::VersionEntry;
    struct Request {
        Source source;
        QStringList projects;
        QString version;
        bool scope = false;
    };
public:
    explicit DependencyPreview(ResourceStore *store, const QString &objectName)
        : m_store(store) {
        auto *layout = new QVBoxLayout(this);
        layout->setContentsMargins(0, 0, 0, 0);
        status = new QLabel(this);
        status->setObjectName(QStringLiteral("modDependencyStatus"));
        status->setWordWrap(true);
        status->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
        status->setTextFormat(Qt::PlainText);
        auto statusFont = status->font();
        statusFont.setBold(true);
        status->setFont(statusFont);
        status->setTextInteractionFlags(Qt::TextSelectableByMouse);
        status->hide();
        layout->addWidget(status);
        text = new QPlainTextEdit(this);
        text->setObjectName(objectName);
        text->setReadOnly(true);
        text->setLineWrapMode(QPlainTextEdit::WidgetWidth);
        text->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        text->setMinimumHeight(120);
        layout->addWidget(text, 1);
        m_lookup = new QLabel(QCoreApplication::translate("DependencyPreview", "正在补充项目名称和版本号…"), this);
        m_lookup->setObjectName(QStringLiteral("modDependencyLookupStatus"));
        m_lookup->setTextFormat(Qt::PlainText);
        m_lookup->hide();
        layout->addWidget(m_lookup);
        if (!store) return;
        m_redraw.setSingleShot(true);
        connect(&m_redraw, &QTimer::timeout, this, [this] {
            const auto refresh = m_refresh;
            if (refresh) refresh();
        });
        connect(store, &QObject::destroyed, this, [this] {
            m_store.clear();
            cancelLookups();
        });
        connect(store, &ResourceStore::projectsFinished, this,
                [this](const QString &key, const QList<ResourceCatalog::Hit> &hits, const QString &error) {
            if (!m_active.contains(key) || !m_active.value(key).version.isEmpty()) return;
            const auto request = m_active.take(key);
            if (error.isEmpty()) {
                for (const auto &hit : hits) {
                    if (hit.source != request.source || !request.projects.contains(hit.projectId)) continue;
                    rememberLoaders(hit.source, hit.projectId, {}, hit.explicitLoaders);
                    auto &labels = names[hit.source];
                    if (!labels.projects.contains(hit.projectId)) labels.remember(hit.projectId, {}, hit.title);
                    remember(hit.source, hit.projectId, {}, labels.projects.value(hit.projectId));
                }
            }
            if (request.scope) finishScopeRequest();
            pump();
        });
        const auto receive = [this](const QString &key, const QString &project, const Version &version,
                                    const QString &error) {
            if (!m_active.contains(key) || m_active.value(key).version.isEmpty()) return;
            const auto request = m_active.take(key);
            if (error.isEmpty() && version.id == request.version && request.projects.contains(project)) {
                rememberLoaders(request.source, project, version.id, version.loaders);
                names[request.source].remember(project, version);
                remember(request.source, project, version.id, names[request.source].releases.value(project).value(version.id));
            }
            if (request.scope) finishScopeRequest();
            pump();
        };
        connect(store, &ResourceStore::modrinthVersionFinished, this, receive);
        connect(store, &ResourceStore::curseForgeVersionFinished, this, receive);
    }

    ~DependencyPreview() override { cancelLookups(); }

    void cancelLookups() {
        ++m_generation;
        m_redraw.stop();
        m_refresh = {};
        m_queue.clear();
        m_pendingScope = 0;
        m_lookup->hide();
        const auto keys = m_active.keys();
        m_active.clear();
        if (m_store) for (const auto &key : keys) m_store->cancelVersions(key);
    }

    void observe(Source source, const ResourceCatalog::Dependency &dep) {
        if (dep.projectId.isEmpty()) return;
        auto &pins = m_needed[source][dep.projectId];
        if (!dep.versionId.isEmpty()) pins.insert(dep.versionId);
    }

    void observe(Source source, const Version &version) {
        for (const auto &dep : version.dependencies) observe(source, dep);
    }

    void observeCurrent(Source source, const QString &project, const Version &version) {
        if (!project.isEmpty() && !version.id.isEmpty() &&
            (version.projectId.isEmpty() || version.projectId == project))
            m_needed[source][project].insert(version.id);
    }

    // 指定的版本和当前计划使用的版本都可能只带编号，两个都要能补名。
    void observeInstalled(Source source, const QString &project, const Version &version) {
        if (m_needed.value(source).contains(project)) observeCurrent(source, project, version);
    }

    // 只为缺少且未锁版的前置确认加载器。旧缓存即使已有名称，也可能缺父发行版的加载器。
    void observeScope(const ModDependencies::InstalledItem &item, const QSet<QString> &missing) {
        const auto &version = item.currentVersion;
        if (version.id.isEmpty() || version.loaders.size() == 1 ||
            item.path.endsWith(QStringLiteral(".disabled"), Qt::CaseInsensitive)) return;
        for (const auto &dep : version.dependencies) {
            if (!dep.required() || !dep.versionId.isEmpty() || !missing.contains(dep.projectId)) continue;
            if (valid(item.source, dep.projectId)) m_scopeProjects[item.source].insert(dep.projectId);
            if (version.loaders.isEmpty() && valid(item.source, item.projectId) && valid(item.source, version.id))
                m_scopeVersions[item.source][item.projectId].insert(version.id);
        }
    }

    bool checkingScope() const { return m_pendingScope > 0; }

    ModDependencies::LoaderScopedDependencies scopeFor(Source source, const Version &version,
                                                         const QString &loader) const {
        return ModDependencies::scopeDependenciesForLoader(version, loader, source,
            [loaders = m_projects.value(source)](const QString &id) { return loaders.value(id); });
    }

    void applyScope(QList<ModDependencies::InstalledItem> &items,
                    QHash<Source, ModDependencies::Target> &targets) const {
        for (auto &item : items) {
            if (item.currentVersion.loaders.isEmpty())
                item.currentVersion.loaders = m_versions.value(item.source).value(item.projectId).value(item.currentVersion.id);
        }
        for (auto it = targets.begin(); it != targets.end(); ++it) {
            it->projectLoaders = [loaders = m_projects.value(it.key())](const QString &id) { return loaders.value(id); };
        }
    }

    // 优先取本次会话已看过的项目和版本。不同平台的同号项目、同一项目的不同发行版不能混用。
    void prepare(const QHash<QString, ResourceCatalog::Hit> &hits,
                 const QHash<QString, QList<Version>> &versions, std::function<void()> refresh,
                 const QHash<QString, QString> &projectTitles = {}) {
        cancelLookups();
        if (m_needed.isEmpty()) return;
        for (auto it = versions.cbegin(); it != versions.cend(); ++it) {
            const auto parts = it.key().split(QLatin1Char('|'));
            Source source;
            if (parts.size() != 5 || parts.first() != QStringLiteral("versions") ||
                !ResourceCatalog::sourceFromKey(parts.at(1), &source)) continue;
            const auto &id = parts.at(2);
            const auto pins = m_needed.value(source).value(id);
            if (pins.isEmpty()) continue;
            for (const auto &entry : it.value()) {
                if (!pins.contains(entry.id) || (!entry.projectId.isEmpty() && entry.projectId != id)) continue;
                names[source].remember(id, entry);
                if (!entry.loaders.isEmpty()) m_versions[source][id].insert(entry.id, entry.loaders);
            }
        }
        // 先保留核验所需的查询名额，避免被可选前置的版本名占完。每个平台仍只发一批项目查询。
        if (m_store) {
            for (const auto source : ResourceCatalog::allSources()) {
                const auto parents = m_scopeVersions.value(source);
                for (auto it = parents.cbegin(); it != parents.cend(); ++it) {
                    for (const auto &pin : it.value()) {
                        auto &loaders = m_versions[source][it.key()][pin];
                        if (loaders.isEmpty()) loaders = m_store->dependencyLoaders(source, it.key(), pin);
                        if (!loaders.isEmpty() || m_queue.size() >= 12) continue;
                        m_queue.append(Request{source, {it.key()}, pin, true});
                        ++m_pendingScope;
                    }
                }
            }
        }
        bool needsIndex = false;
        QHash<Source, QStringList> scopeIds;
        for (const auto source : ResourceCatalog::allSources()) {
            const auto projects = m_needed.value(source);
            auto &labels = names[source];
            for (auto it = projects.cbegin(); it != projects.cend(); ++it) {
                const auto id = it.key();
                ResourceCatalog::Hit identity;
                identity.source = source;
                identity.projectId = id;
                const QString key = identity.iconCacheId();
                const auto hit = hits.constFind(key);
                if (hit != hits.cend() && hit->source == source && hit->projectId == id) {
                    if (!labels.projects.contains(id)) labels.remember(id, {}, hit->title);
                }
                // 搜索分类可能不完整。优先用已核实的项目详情，不根据分类排除必需项。
                auto loaders = m_store ? m_store->dependencyLoaders(source, id) : QStringList();
                if (loaders.isEmpty() && hit != hits.cend() && hit->source == source && hit->projectId == id)
                    loaders = hit->explicitLoaders;
                if (!loaders.isEmpty()) m_projects[source].insert(id, loaders);
                else if (m_store && m_scopeProjects.value(source).contains(id) && scopeIds[source].size() < 50)
                    scopeIds[source].append(id);
                if (!labels.projects.contains(id)) labels.remember(id, {}, projectTitles.value(key));
                if (!valid(source, id)) continue;
                if (!labels.projects.contains(id) && m_store)
                    labels.remember(id, {}, m_store->dependencyLabel(source, id, {}));
                if (!labels.projects.contains(id)) needsIndex = true;
                for (const auto &pin : it.value()) {
                    if (!m_store || labels.releases.value(id).contains(pin) || !valid(source, pin)) continue;
                    const auto cached = m_store->dependencyLabel(source, id, pin);
                    if (!cached.isEmpty()) {
                        labels.releases[id].insert(pin, cached);
                        continue;
                    }
                    if (m_queue.size() >= 12 || m_scopeVersions.value(source).value(id).contains(pin)) continue;
                    m_queue.append(Request{source, {id}, pin});
                }
            }
        }
        m_pendingScope += scopeIds.size();
        if (!m_store || (!needsIndex && m_queue.isEmpty() && scopeIds.isEmpty())) return;
        m_refresh = std::move(refresh);
        updateLookupText();
        m_lookup->show();
        // 先绘制已知项目。弹窗关闭或被重新准备后，已排队的旧回调不再发请求。
        QTimer::singleShot(0, this, [this, needsIndex, scopeIds, generation = m_generation] {
            if (!m_store || generation != m_generation) return;
            if (!needsIndex) {
                for (auto it = scopeIds.cbegin(); it != scopeIds.cend(); ++it)
                    m_queue.prepend(Request{it.key(), it.value(), {}, true});
                pump();
                return;
            }
            ModNameIndex::whenLocalReady(this, [this, generation, scopeIds](const ModNameIndex &index) {
                if (!m_store || generation != m_generation) return;
                const auto mode = ModNameIndex::displayMode();
                for (const auto source : ResourceCatalog::allSources()) {
                    const auto projects = m_needed.value(source);
                    auto &labels = names[source];
                    QStringList ids = scopeIds.value(source);
                    for (auto it = projects.cbegin(); it != projects.cend(); ++it) {
                        const auto &id = it.key();
                        if (!valid(source, id) || labels.projects.contains(id)) continue;
                        const auto match = index.match(source, id, {}, {});
                        if (match.projectIdentity && match.entry) {
                            const auto name = ModNameIndex::displayName(match.entry->original, match.entry, mode);
                            labels.remember(id, {}, name.isEmpty() ? match.entry->chinese : name);
                            if (labels.projects.contains(id)) {
                                scheduleRefresh();
                                continue;
                            }
                        }
                        if (ids.size() < 50 && !ids.contains(id)) ids.append(id);
                    }
                    if (!ids.isEmpty()) m_queue.prepend(Request{source, ids, {}, scopeIds.contains(source)});
                }
                pump();
            });
        });
    }

    void showStatus(const QString &message) {
        status->setVisible(!message.isEmpty());
        // 公共平台的标题可能很长，常驻栏为明细保留空间。原文仍在滚动区和悬停提示里。
        const auto lines = message.split(QLatin1Char('\n'));
        QStringList compact;
        for (const auto &line : lines)
            compact.append(status->fontMetrics().elidedText(line, Qt::ElideRight, 880));
        status->setText(compact.join(QLatin1Char('\n')));
        status->setToolTip(message.toHtmlEscaped());
    }

    void showReport(const QString &details) {
        const int offset = text->verticalScrollBar()->value();
        text->setPlainText(details);
        text->verticalScrollBar()->setValue(offset);
    }

    ModDependencies::NamesBySource names;

private:
    void updateLookupText() {
        m_lookup->setText(checkingScope()
            ? QCoreApplication::translate("DependencyPreview", "正在核对前置适用的加载器…")
            : QCoreApplication::translate("DependencyPreview", "正在补充项目名称和版本号…"));
    }

    void finishScopeRequest() {
        --m_pendingScope;
        updateLookupText();
        scheduleRefresh();
    }

    void rememberLoaders(Source source, const QString &id, const QString &pin, const QStringList &loaders) {
        if (loaders.isEmpty() || !m_store) return;
        if (pin.isEmpty()) m_projects[source].insert(id, loaders);
        else m_versions[source][id].insert(pin, loaders);
        m_store->rememberDependencyLoaders(source, id, pin, loaders);
    }

    void scheduleRefresh() {
        if (!m_redraw.isActive()) m_redraw.start(80);
    }

    void remember(Source source, const QString &project, const QString &version, const QString &label) {
        if (label.isEmpty() || !m_store) return;
        m_store->rememberDependencyLabel(source, project, version, label);
        scheduleRefresh();
    }

    static bool valid(Source source, const QString &id) {
        static const QRegularExpression mr(QStringLiteral("\\A[A-Za-z0-9]{1,64}\\z"));
        static const QRegularExpression cf(QStringLiteral("\\A[1-9][0-9]{0,14}\\z"));
        return (source == Source::Modrinth ? mr : cf).match(id).hasMatch();
    }

    void pump() {
        while (m_store && m_active.size() < 3 && !m_queue.isEmpty()) {
            const auto request = m_queue.takeFirst();
            const auto key = QUuid::createUuid().toString(QUuid::WithoutBraces);
            m_active.insert(key, request);
            if (request.version.isEmpty()) m_store->fetchProjects(key, request.projects, request.source);
            else if (request.source == Source::Modrinth) m_store->fetchModrinthVersion(key, request.version);
            else m_store->fetchCurseForgeVersion(key, request.version);
        }
        if (m_active.isEmpty() && m_queue.isEmpty()) {
            m_lookup->hide();
            auto refresh = std::move(m_refresh);
            if (m_redraw.isActive()) {
                m_redraw.stop();
                if (refresh) refresh();
            }
        }
    }

    QLabel *status;
    QPlainTextEdit *text;
    QPointer<ResourceStore> m_store;
    QLabel *m_lookup;
    QTimer m_redraw;
    quint64 m_generation = 0;
    QHash<Source, QHash<QString, QSet<QString>>> m_needed;
    QHash<Source, QSet<QString>> m_scopeProjects;
    QHash<Source, QHash<QString, QSet<QString>>> m_scopeVersions;
    QHash<Source, QHash<QString, QStringList>> m_projects;
    QHash<Source, QHash<QString, QHash<QString, QStringList>>> m_versions;
    qsizetype m_pendingScope = 0;
    QList<Request> m_queue;
    QHash<QString, Request> m_active;
    std::function<void()> m_refresh;
};
