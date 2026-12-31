/**
 * @file AgentTypes.hpp
 * @brief 智能体核心层共用的**值类型**：消息、用量、错误、工具调用。
 *
 * 只放可以在 `verify_agent` 里单独构造、序列化、比较的结构，不碰 QWidget、
 * 不碰网络、不碰业务管理器。UI 与 `AgentController` 只读这些字段。
 */

#pragma once

#include <QDateTime>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QList>
#include <QMetaType>
#include <QString>
#include <QStringList>

namespace Agent {

enum class Role { System, User, Assistant, Tool };
enum class MessageStatus { Complete, Streaming, Interrupted, Error, ToolPending, AwaitingApproval };

enum class ErrorKind {
    None,
    NoConfiguration,
    Unauthorized,
    RateLimited,
    Quota,
    Network,
    Protocol,
    ContextOverflow,
    ToolError,
    EgressApprovalRequired,
    EgressBlocked,
    ApprovalDenied,
    Cancelled,
    Internal,
};

QString roleKey(Role role);
Role roleFromKey(const QString &key);
QString statusKey(MessageStatus status);
MessageStatus statusFromKey(const QString &key);
QString errorKey(ErrorKind kind);
ErrorKind errorFromKey(const QString &key);

struct ToolCall {
    QString id;
    QString name;
    QJsonObject arguments;
    /// 模型返回的参数 JSON 解析失败时的原因（空 = 正常）；原始文本截断保存在 `rawArguments`。
    QString argumentsError{};
    QString rawArguments{};

    QJsonObject toJson() const {
        return QJsonObject{{QStringLiteral("id"), id},
                           {QStringLiteral("name"), name},
                           {QStringLiteral("arguments"), arguments}};
    }
    static ToolCall fromJson(const QJsonObject &object) {
        ToolCall call;
        call.id = object.value(QStringLiteral("id")).toString();
        call.name = object.value(QStringLiteral("name")).toString();
        const QJsonValue args = object.value(QStringLiteral("arguments"));
        if (args.isObject()) {
            call.arguments = args.toObject();
        } else if (args.isString()) {
            // 兼容 OpenAI 的“arguments 是一段 JSON 字符串”。
            const QJsonDocument document = QJsonDocument::fromJson(args.toString().toUtf8());
            if (document.isObject()) {
                call.arguments = document.object();
            }
        }
        return call;
    }
};

/**
 * 一条已落盘的附件。只描述元数据；内容按需从 `AgentAttachmentStore` 读。
 *
 * 元数据每条约 200 B，一条消息最多 8 个，顶不到会话正文 8 MB 的上限。
 */
struct Attachment {
    QString id;        ///< 存储 id（uuid，去花括号）
    QString fileName;  ///< 原文件名，只有 name 部分
    QString mimeType;  ///< image/png | image/jpeg | text/plain
    qint64 bytes = 0;  ///< 落盘副本字节数（重编码或脱敏后）
    int width = 0;     ///< 图片才有
    int height = 0;
    QString sha256;    ///< 落盘副本明文的 SHA-256（缓存键）

    bool isText() const { return mimeType == QLatin1String("text/plain"); }

    QJsonObject toJson() const {
        QJsonObject object{{QStringLiteral("id"), id},
                           {QStringLiteral("fileName"), fileName},
                           {QStringLiteral("mimeType"), mimeType},
                           {QStringLiteral("bytes"), bytes}};
        if (width > 0) object.insert(QStringLiteral("width"), width);
        if (height > 0) object.insert(QStringLiteral("height"), height);
        if (!sha256.isEmpty()) object.insert(QStringLiteral("sha256"), sha256);
        return object;
    }

    static Attachment fromJson(const QJsonObject &object) {
        Attachment attachment;
        attachment.id = object.value(QStringLiteral("id")).toString();
        attachment.fileName = object.value(QStringLiteral("fileName")).toString();
        attachment.mimeType = object.value(QStringLiteral("mimeType")).toString();
        attachment.bytes = object.value(QStringLiteral("bytes")).toInteger(0);
        attachment.width = object.value(QStringLiteral("width")).toInt(0);
        attachment.height = object.value(QStringLiteral("height")).toInt(0);
        attachment.sha256 = object.value(QStringLiteral("sha256")).toString();
        return attachment;
    }
};

struct Message {
    QString id;
    Role role = Role::User;
    QString content;
    QString reasoning;
    QList<ToolCall> toolCalls;
    QString toolCallId;
    QString toolName;
    MessageStatus status = MessageStatus::Complete;
    QDateTime createdAt;
    /// 错误卡片上的用户可读说明；成功消息为空。
    QString errorText;
    ErrorKind errorKind = ErrorKind::None;
    /// 发给模型的本轮快照。随用户消息保存，后续发送沿用同一份前缀。
    QString modelContext;
    /// 用户显式附加的图片与文本（#389）。只有 user 消息带；元数据进会话文件。
    QList<Attachment> attachments;
    /// 仅在一次请求的生命周期内存在：与 `attachments` 一一对应，图片是 data URL，文本是正文。
    /// 不进 `toJson()`、不进会话文件、不进日志、不进导出。
    QStringList inlinePayloads;

    bool empty() const { return id.isEmpty(); }

    QJsonObject toJson() const {
        QJsonObject object{{QStringLiteral("id"), id},
                           {QStringLiteral("role"), roleKey(role)},
                           {QStringLiteral("content"), content},
                           {QStringLiteral("status"), statusKey(status)},
                           {QStringLiteral("createdAt"),
                            createdAt.isValid() ? createdAt.toUTC().toString(Qt::ISODateWithMs)
                                                : QString()}};
        if (!reasoning.isEmpty()) {
            object.insert(QStringLiteral("reasoning"), reasoning);
        }
        if (!modelContext.isEmpty()) {
            object.insert(QStringLiteral("modelContext"), modelContext);
        }
        if (!toolCalls.isEmpty()) {
            QJsonArray calls;
            for (const ToolCall &call : toolCalls) {
                calls.append(call.toJson());
            }
            object.insert(QStringLiteral("toolCalls"), calls);
        }
        if (!toolCallId.isEmpty()) {
            object.insert(QStringLiteral("toolCallId"), toolCallId);
        }
        if (!toolName.isEmpty()) {
            object.insert(QStringLiteral("name"), toolName);
        }
        if (!errorText.isEmpty()) {
            object.insert(QStringLiteral("errorText"), errorText);
            object.insert(QStringLiteral("errorKind"), errorKey(errorKind));
        }
        if (!attachments.isEmpty()) {
            QJsonArray items;
            for (const Attachment &attachment : attachments) {
                items.append(attachment.toJson());
            }
            object.insert(QStringLiteral("attachments"), items);
        }
        return object;
    }

    static Message fromJson(const QJsonObject &object) {
        Message message;
        message.id = object.value(QStringLiteral("id")).toString();
        message.role = roleFromKey(object.value(QStringLiteral("role")).toString());
        message.content = object.value(QStringLiteral("content")).toString();
        message.reasoning = object.value(QStringLiteral("reasoning")).toString();
        message.modelContext = object.value(QStringLiteral("modelContext")).toString();
        message.status = statusFromKey(object.value(QStringLiteral("status")).toString());
        message.createdAt =
            QDateTime::fromString(object.value(QStringLiteral("createdAt")).toString(),
                                  Qt::ISODateWithMs);
        for (const QJsonValue &value : object.value(QStringLiteral("toolCalls")).toArray()) {
            message.toolCalls.append(ToolCall::fromJson(value.toObject()));
        }
        message.toolCallId = object.value(QStringLiteral("toolCallId")).toString();
        message.toolName = object.value(QStringLiteral("name")).toString();
        message.errorText = object.value(QStringLiteral("errorText")).toString();
        message.errorKind = errorFromKey(object.value(QStringLiteral("errorKind")).toString());
        // 旧会话没有这个字段：缺了按空处理，不加版本号。
        for (const QJsonValue &value : object.value(QStringLiteral("attachments")).toArray()) {
            message.attachments.append(Attachment::fromJson(value.toObject()));
        }
        return message;
    }
};

struct Usage {
    qint64 promptTokens = -1;
    qint64 completionTokens = -1;
    bool estimated = false;
    qint64 cachedPromptTokens = -1;
    qint64 cacheMissTokens = -1;

    bool isValid() const {
        return promptTokens >= 0 || completionTokens >= 0 ||
               cachedPromptTokens >= 0 || cacheMissTokens >= 0;
    }

    QJsonObject toJson() const {
        return QJsonObject{{QStringLiteral("promptTokens"), promptTokens},
                           {QStringLiteral("completionTokens"), completionTokens},
                           {QStringLiteral("estimated"), estimated},
                           {QStringLiteral("cachedPromptTokens"), cachedPromptTokens},
                           {QStringLiteral("cacheMissTokens"), cacheMissTokens}};
    }
    static Usage fromJson(const QJsonObject &object) {
        Usage usage;
        usage.promptTokens = object.value(QStringLiteral("promptTokens")).toInteger(-1);
        usage.completionTokens = object.value(QStringLiteral("completionTokens")).toInteger(-1);
        usage.estimated = object.value(QStringLiteral("estimated")).toBool();
        usage.cachedPromptTokens = object.value(QStringLiteral("cachedPromptTokens")).toInteger(-1);
        usage.cacheMissTokens = object.value(QStringLiteral("cacheMissTokens")).toInteger(-1);
        return usage;
    }
};

/// 一次实际模型 HTTP 请求的用量与请求结构摘要。
struct RequestUsage {
    QString requestId;
    QString model;
    /// `chat`（普通对话）或 `compaction`（摘要压缩请求）。
    QString purpose = QStringLiteral("chat");
    QString systemPromptHash;
    QString toolsSchemaHash;
    QString toolsOrderHash;
    qint64 messageCount = -1;
    Usage usage;
    qint64 durationMs = -1;
    /// 服务端响应顶层 JSON 里的 `model`：实际服务这次请求的模型（网关可能改写）。
    /// 可选；响应没带这个字段时为空，读取方按"未返回"处理。落盘字段名固定为 `responseModel`。
    /// 放在末尾：这个结构有聚合初始化调用点，加在中间会让既有初始化悄悄错位。
    QString responseModel;
    /// 从发出请求到第一段正文的毫秒数；整轮没有正文（例如这一轮只调工具）记 -1。
    /// 落盘字段名固定为 `firstTextMs`，和 `durationMs` 一起看就知道字是不是逐段到的。
    qint64 firstTextMs = -1;
    /// 这一轮收到几段流式正文。非流式响应一次给整段，记 0。落盘字段名固定为 `textDeltas`。
    int textDeltas = 0;
};

struct Error {
    ErrorKind kind = ErrorKind::None;
    QString message;
    int httpStatus = 0;
    int retryAfterSec = -1;
    bool retryable = false;

    bool isEmpty() const { return kind == ErrorKind::None; }

    QJsonObject toJson() const {
        return QJsonObject{{QStringLiteral("kind"), errorKey(kind)},
                           {QStringLiteral("message"), message},
                           {QStringLiteral("httpStatus"), httpStatus},
                           {QStringLiteral("retryAfterSec"), retryAfterSec},
                           {QStringLiteral("retryable"), retryable}};
    }
};

/// 模型客户端的最小输入：谁、哪套协议、要发什么。
struct ModelRequest {
    QString requestId;
    QString baseUrl;
    QString model;
    QString apiKey;
    QList<Message> messages;
    QJsonArray tools;
    QString systemPrompt;
    int contextWindow = 32768;
    int maxOutput = 4096;
    double temperature = 0.7;
    int timeoutSec = 120;
    QString authMode = QStringLiteral("bearer");
    bool stream = true;
    QString maxTokensField = QStringLiteral("max_tokens");
    QString systemRole = QStringLiteral("system");
    QString reasoningEcho = QStringLiteral("display-only");
    /// 思考强度（`low` / `medium` / `high`；空或 `off` = 不发 `reasoning_effort`）。
    /// 摘要压缩请求不带：交接摘要只是机械转写，不值得按用户的思考档位再花一遍。
    QString reasoningEffort;
    bool sendTemperature = true;
    bool sendToolChoice = true;
    QString profileId;
    QString sessionId;
    /// 这个配置上的端点已知拒绝 `stream_options`（见 `AgentProviderProfile`）：
    /// 有它就不再发这个选项，省掉每次启动撞一次 400。
    bool streamUsageUnsupported = false;
    /// 系统提示 + 技能提示在消息数组里的字符长度（前缀诊断按区块切分用）。
    qsizetype commonPromptLength = 0;
    /// 请求用途：`chat`（默认）或 `compaction`。用量记录按它标注。
    QString purpose = QStringLiteral("chat");
};

struct ModelReply {
    Message message;
    Usage usage;
    QString finishReason;
    bool streamed = false;
};

}  // namespace Agent

Q_DECLARE_METATYPE(Agent::Message)
Q_DECLARE_METATYPE(Agent::Usage)
Q_DECLARE_METATYPE(Agent::RequestUsage)
Q_DECLARE_METATYPE(Agent::Error)
Q_DECLARE_METATYPE(Agent::ModelReply)
