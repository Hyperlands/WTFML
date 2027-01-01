/**
 * @file AgentPlayHostImpl.hpp
 * @brief `AgentPlayHost` 的产品实现：play 技能（「启动游戏」）的那 7 个工具接到启动器现成的流程上。
 *
 * 依赖规则照 `AgentLauncherHostImpl`：这一层在 `src/controllers/`，可以 include `MainWindow`
 * 与业务层；`src/agent/` 只认 `AgentPlayHost` 那张纯虚表。
 *
 * 两条硬约定（方案 §5.2）：
 * - 模型传的 `instanceId` 只用来指认，宿主**每次都对照当前游戏目录的已安装实例现查**；
 *   路径只经 `AppPaths::versionDir(id)` 取，不存在 / 正在装 / 正在导入 / 没导完一律回
 *   `InstanceUnavailable`；
 * - 整合包那一版完整的 `VersionEntry`（含下载地址）只留在本对象的会话缓存里，按
 *   `(source, projectId, versionId)` 存，不进任何返回给模型的 JSON。
 *
 * 约束：一律异步回调（`QTimer::singleShot` 排到下一轮或等信号），不开嵌套事件循环、不弹框。
 */

#pragma once

#include "agent/AgentPlayHost.hpp"

#include "download/FabricApi.hpp"
#include "download/ResourceCatalog.hpp"
#include "manage/VersionManager.hpp"

#include <QHash>
#include <QJsonObject>
#include <QList>
#include <QString>
#include <QStringList>

#include <functional>
#include <optional>

class MainWindow;
class PlayAfterInstall;

class AgentPlayHostImpl final : public AgentPlayHost {
public:
    explicit AgentPlayHostImpl(MainWindow *owner);
    ~AgentPlayHostImpl() override = default;

    /// 「装完就启动」那一条链（只放内存，方案 §6.1/§6.3）。
    void setAfterInstall(PlayAfterInstall *afterInstall) { m_afterInstall = afterInstall; }

    bool instances(QList<AgentPlayInstanceRow> *items, QString *problem) override;
    bool launch(const QString &instanceId, const LaunchCompletion &done,
                QString *problem) override;
    bool gameVersions(const QString &query, const QString &type,
                      const GameVersionsCompletion &done, QString *problem) override;
    bool loaderVersions(const QString &minecraftVersion, const QString &loader,
                        const LoaderVersionsCompletion &done, QString *problem) override;
    bool searchModpacks(const QString &query, const QString &minecraftVersion,
                        const QString &loader, const QString &source, int limit,
                        const HitsCompletion &done, QString *problem) override;
    bool modpackVersions(const QString &source, const QString &projectId,
                         const QString &minecraftVersion, const VersionListCompletion &done,
                         QString *problem) override;
    bool validateInstall(const QJsonObject &args, const InstallValidationCompletion &done,
                         QString *problem) override;
    bool install(const QJsonObject &args, const QString &iconId, const InstallCompletion &done,
                 QString *problem) override;

private:
    /// 一次 `play.install` 摊平之后的样子（审批卡与执行走同一份判据）。
    struct InstallPlan {
        QString kind;  ///< vanilla / loader / modpack
        QString name;
        QString gameVersion;
        VersionManager::LoaderKind loaderKind = VersionManager::LoaderKind::Fabric;
        bool withLoader = false;
        QString loaderVersion;  ///< 原样保留 `<loader> latest/stable` 的空档处理
        QString loaderType;
        ResourceCatalog::Source source = ResourceCatalog::Source::Modrinth;
        QString modpackTitle;
        ResourceCatalog::Hit modpackProject;
        ResourceCatalog::VersionEntry modpack;  ///< 含下载地址，只在本层用
        /// 搜索时记下的那条 hit 的图标身份（实例图标用它，方案 §1 #13）；空 = 没有。
        QString iconId;
        /// 跟这一趟一起下的 Fabric API 默认版（安装页那颗「安装」的默认一致，见 #167）。
        /// 有值 = 审批卡多一行、`InstallRequest::fabricApi` 填它；查不到 / 列表为空时留空。
        std::optional<ResourceCatalog::VersionEntry> fabricApi;
        qint64 downloadSize = 0;  ///< 整合包主文件字节数；0 = 不知道
    };

    /// 实例还在不在、能不能用（现查；判据只认已安装清单与占用）。
    bool instanceAvailable(const QString &instanceId, QString *problem) const;
    /// 把 `play.install` 的参数核成一份计划；`rows` 要么是审批卡的行，要么是 `{error}`。
    bool planInstall(const QJsonObject &args, InstallPlan *plan, QJsonObject *rows) const;
    QList<AgentPlayGameVersion> gameVersionList(const QString &filter, const QString &query) const;
    /// 异步交付：一律排到下一轮，别在工具调用栈里回调。
    void deliverLater(const InstallCompletion &done, const QJsonObject &result);
    void deliverValidation(const InstallValidationCompletion &done, bool ok, const QJsonObject &rows);
    using FabricApiVersionsCompletion =
        std::function<void(const QList<ResourceCatalog::VersionEntry> &versions)>;
    /// 卡片数据的异步补行（Java 那一行要现读版本信息）。
    using InstallRowsCompletion = std::function<void(const QJsonObject &rows)>;
    /// 查一次某个游戏版本的 Fabric API 版本列表（与安装页同一个请求、同一个来源）。
    /// 缓存里有就直接回；没有就发一发 `ResourceStore::fetchVersions()`，结果走 `done`
    /// （失败或空表都给空表 —— 与安装页「列表没回来就不带」一致）。
    void requestFabricApiVersions(const QString &gameVersion, const FabricApiVersionsCompletion &done);
    /// 卡片上那一行「Java」：本机没有够新的 Java 时写「将自动下载 Java N」，否则不写。
    /// 读版本信息超过 15 秒或失败时也不写 —— 装的时候照样会处理（方案 §1 #3）。
    void requestJavaRow(const QString &gameVersion, const QJsonObject &rows,
                        const InstallRowsCompletion &done);
    /// 卡片上那一行「账号」：没登录 / 登录过期时那一句，就绪时空串（方案 §1 #2）。
    QString accountNotice() const;

    MainWindow *m_owner = nullptr;
    PlayAfterInstall *m_afterInstall = nullptr;
    /// `(source|projectId|versionId)` → 完整那一版；标题另记一份给审批卡用。
    QHash<QString, ResourceCatalog::VersionEntry> m_modpackVersionsCache;
    QHash<QString, QString> m_modpackTitles;
    /// `(source|projectId)` → 搜到的那条 hit 整条。装整合包时实例图标取自它
    /// （`iconCacheId()`，方案 §1 #13），与下载页那条路同一个口径。
    QHash<QString, ResourceCatalog::Hit> m_modpackHits;
    /// `(minecraftVersion|loader)` → 上次 `play.loaderVersions` 的结果（`play.install` 拿它校版本号）。
    QHash<QString, QStringList> m_loaderVersionsCache;
    /// `minecraftVersion` → 查到的 Fabric API 版本列表（查过就记，空了也记：同一次会话里
    /// 不为了「列表是空的」反复发请求）。
    QHash<QString, QList<ResourceCatalog::VersionEntry>> m_fabricApiVersions;
};
