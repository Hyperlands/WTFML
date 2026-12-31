/**
 * @file AgentSettings.hpp
 * @brief 智能体模型服务的**非密**配置：provider profile、模型、枚举化协议适配项。
 *
 * 盘上落在 QSettings（可被测试重定向到临时 ini）。这里**绝不**存 API key ——
 * 密钥只走 `AgentSecretStore`。profileId 是内部生成的受限 slug，不直接用显示名拼
 * 凭据管理器 target，避免 target 注入。
 */

#pragma once

#include <QCoreApplication>
#include <QJsonObject>
#include <QList>
#include <QString>
#include <QStringList>

/// 智能体权限档（#317）：全局一份，存在 `Agent/PermissionMode`，缺省 Auto。
enum class AgentPermissionMode {
    Ask,   ///< 逐项确认（"ask"）
    Auto,  ///< 自动审批（"auto"，缺省）
    Full,  ///< 完全访问（"full"）
};

struct AgentProviderProfile {
    QString id = QStringLiteral("default");
    QString name = QCoreApplication::translate("AgentSettings", "默认模型服务");
    QString baseUrl;
    QString model;
    int contextWindow = 32768;
    int maxOutput = 4096;
    bool modelLimitsManual = false;
    bool modelLimitsFromInterface = false;
    double temperature = 0.7;
    int timeoutSec = 120;
    /// cloud / local。本地只影响外发说明，不改变 URL 校验。
    QString deployment = QStringLiteral("cloud");
    /// 内置厂商目录里的 id（`AgentProviderCatalog`）；空 = 用户选了「自定义」或从旧配置读上来。
    QString providerId;
    /// 思考强度：off / low / medium / high。空 = 不发送（模型不支持时也留空）。
    QString reasoningEffort;
    /// bearer / api-key-header / none。none 只用于本地服务。
    QString authMode = QStringLiteral("bearer");
    bool stream = true;
    QString maxTokensField = QStringLiteral("max_tokens");
    QString systemRole = QStringLiteral("system");
    QString reasoningEcho = QStringLiteral("display-only");
    bool sendTemperature = true;
    bool sendToolChoice = true;
    bool localHttpAllowed = false;
    /// 端点明确拒绝 `stream_options.include_usage`（曾 400/422 且去掉后重试成功）。
    /// 落盘记住：以后不再发这个选项，不是每次启动都要先撞一次 400。
    bool streamUsageUnsupported = false;
    /// 首次使用外发说明的确认记录（providerId + host + policyVersion）。
    bool egressAcknowledged = false;
    int egressPolicyVersion = 0;
    /// 图片输入：auto / yes / no。auto = 按内置目录判定，判不出来按「无法确认」处理（#389）。
    QString imageInput = QStringLiteral("auto");
    /// 云端首次发送图片的外发确认（#389）。
    bool imageEgressAcknowledged = false;
    /// credential-manager / dpapi-fallback；只用于界面显示，不代表值本身。
    QString storageBackend = QStringLiteral("credential-manager");
    /// 旧配置只按 id 存密钥。保存新配置后，即使旧凭据清理失败也不能再次迁移。
    bool endpointBoundSecret = true;

    bool isValid() const { return !id.isEmpty() && !baseUrl.isEmpty() && !model.isEmpty(); }

    QJsonObject toJson() const;
    static AgentProviderProfile fromJson(const QJsonObject &object);
    /// 只校验枚举与数值范围；URL 规则在 AgentProviderAdapters::validateBaseUrl()。
    bool validateEnumFields(QString *problem) const;
};

class AgentSettings {
public:
    /// 全部 profile（盘上没有就返回空表，由调用方决定是否建默认档）。
    static QList<AgentProviderProfile> profiles();
    static bool saveProfile(const AgentProviderProfile &profile, QString *problem = nullptr);
    static bool removeProfile(const QString &profileId, QString *problem = nullptr);
    static AgentProviderProfile profile(const QString &profileId);
    static bool strictEgress();
    static void setStrictEgress(bool strict);
    /// 全局权限档（`Agent/PermissionMode`：ask / auto / full，缺省 auto）。
    static AgentPermissionMode permissionMode();
    static void setPermissionMode(AgentPermissionMode mode);
    static QString permissionModeKey(AgentPermissionMode mode);
    static AgentPermissionMode permissionModeFromKey(const QString &key);
    static QString activeProfileId();
    static void setActiveProfileId(const QString &profileId);

    /// 已启用的搜索服务（`AgentWebSearch::providers()` 里的 id），排在前面的先用；空表 = 全部关闭。
    /// 没存过清单时由旧版的两项设置推出：指定过一家的只有那一家，只填过 SearXNG 地址的只有
    /// `searxng`，其余是 `AgentWebSearch::defaultServices()`。
    static QStringList webSearchServices();
    static void setWebSearchServices(const QStringList &serviceIds);
    /// 这家搜索服务的密钥在 `AgentSecretStore` 里的 id（和模型密钥同一套加密，按服务分开存）。
    static QString webSearchSecretId(const QString &providerId) {
        return QStringLiteral("web-search-") + providerId;
    }
    /// 自建 SearXNG 的地址，只在启用了 `searxng` 时用。
    static QString webSearchEndpoint();
    static void setWebSearchEndpoint(const QString &endpoint);
    /// Stage 3：诊断命令总开关，**默认关闭**（§9.5.1）。
    static bool diagnoseCommandsEnabled();
    static void setDiagnoseCommandsEnabled(bool enabled);
    /// P2 修复病例库，**默认关闭**：关着的时候既不落盘也不参与排序。
    static bool repairCasesEnabled();
    static void setRepairCasesEnabled(bool enabled);
    /// 游戏内提问（#204），**默认关闭**：开着时启动游戏会带上桥接的端口与令牌、下发 `game.*`
    /// 三个只读工具，并按需下载配套的模组 jar；关着时一个都不带、也不下发、也不下载。
    /// 设置页的开关由界面那一层读写这一项。
    static bool gameAskEnabled();
    static void setGameAskEnabled(bool enabled);

    static QString webSearchKey() { return QStringLiteral("Agent/WebSearchEndpoint"); }
    static QString webSearchServicesKey() { return QStringLiteral("Agent/WebSearchServices"); }
    /// 旧版「搜索服务」单选项的键，只读：`auto` 或一家的 id。
    static QString legacyWebSearchProviderKey() { return QStringLiteral("Agent/WebSearchProvider"); }
    static QString diagnoseCommandsKey() { return QStringLiteral("Agent/DiagnoseCommands"); }
    static QString repairCasesKey() { return QStringLiteral("Agent/RepairCases"); }
    static QString gameAskKey() { return QStringLiteral("Agent/GameAsk"); }

    static QString profilesKey() { return QStringLiteral("Agent/Profiles"); }
    static QString activeKey() { return QStringLiteral("Agent/ActiveProfile"); }
    static QString strictEgressKey() { return QStringLiteral("Agent/StrictEgress"); }
    static QString permissionModeSettingKey() { return QStringLiteral("Agent/PermissionMode"); }
};
