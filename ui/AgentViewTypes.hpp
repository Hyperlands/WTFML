/**
 * @file AgentViewTypes.hpp
 * @brief 智能体界面自己的**值类型**（DTO）：ui/Agent* 只认这些，不 include src/。
 *
 * `AgentController` 是唯一把核心层 `Agent::Message` / `AgentSessionMeta` /
 * `AgentProviderProfile` 翻译成这里的形状的地方。字段只保留界面要画/要收集的那几位，
 * 不把业务对象、网络客户端或存储路径带进 ui/。
 */

#pragma once

#include <QDateTime>
#include <QImage>
#include <QList>
#include <QString>

#include <optional>

namespace AgentView {

enum class MessageStatus { Complete, Streaming, Interrupted, Error, ToolPending, AwaitingApproval };

/// 输入框里还没发的附件（#389）。`image` 与 `text` 只有一个有值。
struct PendingAttachment {
    QString name;
    QImage image;
    QString text;
    /// 来自磁盘时才有：预检按它判凭据形态与数据目录内路径；落盘副本不留这个路径。
    QString sourcePath;

    bool isText() const { return !text.isEmpty() || image.isNull(); }
};

/// 消息气泡下的附件小卡。文本附件没有缩略图。
struct AttachmentChip {
    QString name;
    QImage thumb;
    QString detail;
};

struct Message {
    QString id;
    bool user = false;
    /// 本地说明行（压缩提示这类），居中淡字显示，不发给模型。
    bool system = false;
    QString content;
    QString reasoning;
    MessageStatus status = MessageStatus::Complete;
    QString errorText;
    QList<AttachmentChip> attachments;
};

struct SessionMeta {
    QString id;
    QString title;
    QDateTime updatedAt;
    bool pinned = false;
    bool encrypted = false;
    bool corrupt = false;
    /// 还有没提交也没回滚的修复事务：列表里标「未收尾」。
    bool unfinished = false;

    bool isValid() const { return !id.isEmpty(); }
};

/// 一家搜索服务最近一次失败的类别；之后成功过或改过密钥就回到 None。
enum class WebSearchFailure { None, BadKey, Limited, Unavailable };

/// 「搜索服务」页的一家，由控制器按目录顺序给出。
struct WebSearchService {
    QString id;
    QString name;           ///< 品牌名不翻译
    QString keyUrl;         ///< 申请密钥的网址；空 = 填地址、没有密钥（SearXNG）
    bool required = false;  ///< 不填密钥（SearXNG 是地址）就不能用
    bool ready = false;     ///< 已存过密钥；SearXNG 是地址有效。密钥本身不回显
    QString endpoint;       ///< 只有 SearXNG 有
    WebSearchFailure failure = WebSearchFailure::None;
};

/// MCP 服务器列表一行（阶段 2A）。
struct McpServerRow {
    QString id;
    QString name;
    QString command;
    QString identityShort;   ///< SHA-256 前 12 位；没确认过时为空
    QString state;           ///< idle / starting / handshaking / listing / ready / failed
    QString detail;
    bool enabled = false;
    int toolCount = 0;
};

/// MCP 编辑对话框收集的字段。
struct McpServerDraft {
    QString id;                 ///< 空 = 新建
    QString name;
    QString command;
    QString arguments;          ///< 一行一个参数
    QString workingDirectory;
    QString environmentNames;   ///< 逗号或空白分隔，只记名字
    bool enabled = false;
};

/// 实例下拉里的一行。
struct InstanceOption {
    QString id;
    QString name;
    QString searchText = {};
    bool server = false;
};

/// `GET /models` 拉到的模型列表里的一条：服务端给的 id 与它声明的能力与上限（0 = 没给）。
struct ModelInfo {
    QString id;
    /// 上下文上限（token，输入与输出合计）；0 = 服务端没给。
    int contextWindow = 0;
    /// 单次输出上限（token）；0 = 服务端没给。
    int maxOutput = 0;
    /// 服务端给的显示名；空 = 直接用 id。
    QString name;
    /// 服务端自己声明的「收不收图片」；`nullopt` = 没声明，发送前要去实测。
    std::optional<bool> supportsImages;
};

/// 设置页收集的 provider 字段（非密）。密钥永远单独走 AgentSecretEdit。
struct ProviderDraft {
    QString id;
    QString name;
    QString baseUrl;
    QString model;
    int contextWindow = 32768;
    int maxOutput = 4096;
    bool modelLimitsManual = false;
    bool modelLimitsFromInterface = false;
    double temperature = 0.7;
    int timeoutSec = 120;
    /// 内置厂商目录里的 id（空 = 自定义）。
    QString providerId;
    /// 思考强度：off / low / medium / high；空 = 不发。
    QString reasoningEffort;
    QString authMode = QStringLiteral("bearer");
    bool stream = true;
    QString maxTokensField = QStringLiteral("max_tokens");
    QString systemRole = QStringLiteral("system");
    QString reasoningEcho = QStringLiteral("display-only");
    bool sendTemperature = true;
    bool sendToolChoice = true;
    /// 图片输入：auto / yes / no（#389）。
    QString imageInput = QStringLiteral("auto");
};

/// Cancelled：用户在确认卡上点了「取消」，没执行、不算失败。
enum class ToolCardStatus { Pending, Running, Done, Error, Cancelled };

/// 联网卡展开后的一行：一个搜索词，或一个网页。
struct WebStep {
    bool search = false;
    QString text;  ///< 搜索词；网页是「站点 · 标题」
    QString url;   ///< 点开用，只会是 http/https；空 = 不可点
    QString note;  ///< 没搜到、没读到的原因；空 = 正常
};

struct ToolCard {
    QString id;
    QString title;
    QString summary;
    /// 给人看的摘要（`AgentToolDetailText::format`）。
    QString detail;
    /// 原始 JSON：界面那一层要展开看全时用。
    QString rawDetail;
    ToolCardStatus status = ToolCardStatus::Pending;
    /// 一轮里的联网调用合成一张卡：非空时按这几行画明细，`title` 是「搜索 3 次，读取 6 个网页」那一句。
    QList<WebStep> web = {};
    /// 该工具风险是否可能改动状态（不是 ReadOnly / NetworkRead，含 ExternalMcp）。
    bool mutating = false;
    /// 重绘会话时插在哪条可见消息之后；空 = 追加到流末尾（兼容旧数据）。
    QString afterMessageId;
};

/// 完全访问档自动执行后的只读通知卡（#317 E5）：工具显示名、摘要、可选还原按钮与状态。
struct AutoExecutedCard {
    QString id;
    QString toolName;
    QString displayName;
    QString summary;
    /// 还原按钮文案（「还原」/「撤销安装」/「删除此实例」）；不可还原时为空。
    QString undoLabel;
    bool canUndo = false;
    bool undone = false;
    /// 还原失败时显示在卡片上的原因；空则隐藏。
    QString errorText;
    /// 重绘会话时插在哪条可见消息之后（若有同 id 工具卡则优先紧跟该工具卡后）。
    QString afterMessageId;
};

}  // namespace AgentView
