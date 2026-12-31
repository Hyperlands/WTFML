/**
 * @file AgentSettingsPage.hpp
 * @brief 智能体的“API 与模型设置”整页（OverlayHost::showPage 里开，不另开窗口）。
 *
 * 版式和设置页同一套（SettingsParts：分组淡底 + 左标签右控件、窄时上下叠放、开关用 ToggleSwitch）：
 * 模型服务 / 生成 / 联网 / 游戏中 / 隐私 / 诊断几组，上下文采样与协议适配收在默认折叠的「高级」里，
 * 删除配置单独一组放最下面；底栏是「测试连接」「MCP 服务器…」和「保存」。
 * 模型：地址与密钥齐了自动 `GET /models`（防抖），拉到的列表是主选择，手填是次要入口。
 * 本机 / 云端不单设，由接口地址主机推断。密钥：已保存时留空、占位文字说明。
 */

#pragma once

#include "AgentViewTypes.hpp"

#include <QDialog>
#include <QHash>

class QComboBox;
class QDoubleSpinBox;
class QLabel;
class QLineEdit;
class ToggleSwitch;
class QPushButton;
class QSpinBox;
class QScrollArea;
class QTimer;
class AgentSecretEdit;
class ToggleSwitch;
namespace SettingsParts {
class ExpandSection;
}

class AgentSettingsPage : public QDialog {
    Q_OBJECT

public:
    explicit AgentSettingsPage(QWidget *parent = nullptr);

    void setProfile(const AgentView::ProviderDraft &profile, bool hasStoredKey,
                    const QString &storageBackend);
    AgentView::ProviderDraft profile() const;
    QString apiKey() const;
    bool clearKeyRequested() const { return m_clearKey; }
    void setStatus(const QString &text, bool error = false);
    void setTestResult(const QString &text, bool ok);
    void setPrivacyText(const QString &text);
    void setStrictEgress(bool strict);
    bool strictEgress() const;
    /// 「搜索服务」：清单、当前选中的 id 与 SearXNG 地址。会清掉上次没保存的密钥草稿。
    void setWebSearch(const QList<AgentView::WebSearchService> &services, const QString &serviceId,
                      const QString &endpoint);
    QString webSearchService() const;
    QString webSearchEndpoint() const;
    /// 选中的服务必须有密钥，而密钥没存过、也没填（或刚点了清除）。
    bool webSearchKeyMissing() const;
    /// 这次填过、清除过密钥的服务（服务 id → 新密钥）；空串 = 清除已存的那份。每家各存一份，切换服务不丢。
    QHash<QString, QString> webSearchKeyChanges() const { return m_webKeys; }
    void setDiagnoseCommands(bool enabled);
    bool diagnoseCommands() const;
    /// P2 修复病例库开关（默认关闭）。
    void setRepairCases(bool enabled);
    bool repairCases() const;
    /// 「游戏内提问」（#204）：下次启动游戏生效。
    void setGameAsk(bool enabled);
    bool gameAsk() const;
    /// 厂商目录里拉到的模型（`GET /models` 的结果）；空 = 用内置清单。
    void setAvailableModels(const QList<AgentView::ModelInfo> &models);
    /// 列模型的状态（拉取中 / 拉到几个 / 出错），写在下拉下面；出错用危险色。
    void setModelsNote(const QString &text, bool error = false);
    /// 列模型失败：清掉拉到的列表（回落内置清单），把原因按错误显示。
    void setModelsError(const QString &reason);
    /// 当前选中的模型 id：下拉框取选中项，手填取输入框。
    QString currentModelId() const;
    /// 接口声明的「这个模型收不收图片」（`GET /models` 里带的）；查不到给 `nullopt`。
    std::optional<bool> declaredImageSupport(const QString &modelId) const;
    /// 「图片输入」那一格现在的值：auto / yes / no。
    QString imageInput() const;
    void setImageInput(const QString &value);
    /// 当前判定的那句说明（目录命中 / 查不到 / 按设置处理）。
    void setImageSupportNote(const QString &text);

signals:
    void saveRequested();
    void testRequested();
    /// 「MCP 服务器…」：打开 MCP 服务器列表（阶段 2A）。
    void mcpSettingsRequested();
    void clearKeyRequestedSignal();
    void deleteProfileRequested();
    /// 拉模型列表：让控制器拿当前填的地址与 key 去 `GET /models`（防抖后自动触发，或点「重新获取」）。
    void modelsRequested();
    /// 选中的模型换了（或刚拉到列表）：让控制器去接口实测这个模型收不收图片（#389）。
    void imageProbeRequested();

private:
    void updateUrlPreview();
    void updateKeyNote();
    void updatePrivacyText();
    AgentView::WebSearchService currentWebService() const;
    /// @p refill：换了服务或刚清除，把这一家这次填的草稿放回输入框。
    void updateWebSearchRows(bool refill = true);

    QComboBox *m_provider = nullptr;
    QComboBox *m_modelCombo = nullptr;
    QComboBox *m_reasoningEffort = nullptr;
    QComboBox *m_imageInput = nullptr;
    QLabel *m_imageSupportNote = nullptr;
    QLabel *m_modelNote = nullptr;
    QLabel *m_modelInfo = nullptr;
    QLineEdit *m_modelEdit = nullptr;
    QPushButton *m_manualToggle = nullptr;
    QTimer *m_modelsDebounce = nullptr;
    /// 图片输入实测的防抖：模型换得太快时只在停手后测一次。
    QTimer *m_probeDebounce = nullptr;
    bool m_manualModel = false;
    void setManualModel(bool manual);
    bool autoFetchReady() const;
    QLabel *m_catalogNote = nullptr;
    QPushButton *m_refreshModels = nullptr;
    QList<AgentView::ModelInfo> m_availableModels;
    bool m_applyingCatalog = false;
    /// 用户本次打开设置页后亲手改过「上下文长度」或「单次最多输出」；改过就不再被自动顶满覆盖。
    bool m_limitsTouched = false;
    bool m_limitsFromInterface = false;
    QString m_limitsModel;
    /// 正在按模型能力写那两个框：这一段的 valueChanged 不算用户手改。
    bool m_applyingLimits = false;
    /// 当前模型的上限与出处：有效窗口优先接口（`/models`），其次内置清单；输出上限取与窗口
    /// 兼容的值（接口 → 内置清单 → 保守默认 4096，窗小则小于窗口）。没有已知窗口时两个都是 0。
    struct ModelLimits {
        int contextWindow = 0;
        int maxOutput = 0;
        bool fromInterface = false;
    };
    AgentView::ModelInfo liveModel(const QString &modelId) const;
    ModelLimits limitsFor(const QString &modelId) const;
    void applyProviderDefaults(const QString &providerId, bool fillUrl);
    void applyModelDefaults(const QString &modelId);
    void refreshModelCombo();
    QLineEdit *m_name = nullptr;
    QLineEdit *m_baseUrl = nullptr;
    QSpinBox *m_contextWindow = nullptr;
    QSpinBox *m_maxOutput = nullptr;
    QDoubleSpinBox *m_temperature = nullptr;
    QSpinBox *m_timeout = nullptr;
    SettingsParts::ExpandSection *m_advanced = nullptr;
    QComboBox *m_authMode = nullptr;
    ToggleSwitch *m_stream = nullptr;
    QComboBox *m_maxTokensField = nullptr;
    QComboBox *m_systemRole = nullptr;
    QComboBox *m_reasoningEcho = nullptr;
    ToggleSwitch *m_sendTemperature = nullptr;
    ToggleSwitch *m_sendToolChoice = nullptr;
    AgentSecretEdit *m_secret = nullptr;
    QLabel *m_storage = nullptr;
    QLabel *m_urlPreview = nullptr;
    QLabel *m_status = nullptr;
    QLabel *m_testResult = nullptr;
    QLabel *m_privacy = nullptr;
    ToggleSwitch *m_strict = nullptr;
    QPushButton *m_test = nullptr;
    QPushButton *m_mcp = nullptr;
    QComboBox *m_webService = nullptr;
    AgentSecretEdit *m_webSecret = nullptr;
    QLabel *m_webKeyNote = nullptr;
    QLabel *m_webKeyLink = nullptr;
    QPushButton *m_webClearKey = nullptr;
    QWidget *m_webKeyRow = nullptr;
    QWidget *m_searxngRow = nullptr;
    QLineEdit *m_searxng = nullptr;
    QList<AgentView::WebSearchService> m_webServices;
    QHash<QString, QString> m_webKeys;
    ToggleSwitch *m_diagnoseToggle = nullptr;
    ToggleSwitch *m_repairCasesToggle = nullptr;
    ToggleSwitch *m_gameAskToggle = nullptr;
    QPushButton *m_save = nullptr;
    QPushButton *m_clearKeyButton = nullptr;
    QPushButton *m_deleteProfile = nullptr;
    QString m_privacyOverride;  ///< setPrivacyText() 给的整段说明；空 = 按严格模式开关现写
    QString m_profileId;
    bool m_clearKey = false;
};
