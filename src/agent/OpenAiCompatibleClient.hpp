/**
 * @file OpenAiCompatibleClient.hpp
 * @brief OpenAI-compatible `/chat/completions` 的真实网络实现（流式 / 非流式）。
 *
 * 网络边界（docs/features/AGENT.md §5.3）：
 * - URL 先在 ProviderAdapters 里校验；这里不跟随重定向；
 * - 不忽略 TLS 错误；key 只进认证头，不进 URL/日志/错误正文；
 * - 响应总额 16 MB、SSE 单行 1 MB；
 * - 只记录方法/host/状态码/耗时/错误分类，不记 Authorization。
 */

#pragma once

#include "AgentModelClient.hpp"
#include "AgentProviderAdapters.hpp"

#include <QByteArray>
#include <QElapsedTimer>
#include <QHash>
#include <QNetworkRequest>
#include <QObject>
#include <QSet>
#include <QString>
#include <QUrl>

#include <memory>

class QNetworkAccessManager;
class QNetworkReply;
class AgentSseParser;

class OpenAiCompatibleClient : public AgentModelClient {
    Q_OBJECT

public:
    explicit OpenAiCompatibleClient(QObject *parent = nullptr);
    ~OpenAiCompatibleClient() override;

    void start(const Agent::ModelRequest &request) override;
    void cancel(const QString &requestId) override;
    void testConnection(const Agent::ModelRequest &request) override;
    void listModels(const Agent::ModelRequest &request) override;
    void probeImageSupport(const Agent::ModelRequest &request) override;

    /// 测试专用：注入自己的 QNetworkAccessManager（本地假服务器）。
    void setNetworkAccessManagerForTest(QNetworkAccessManager *manager);

    static int maxResponseBytes();
    static int maxSseLineBytes();

private:
    struct ActiveRequest {
        QNetworkReply *reply = nullptr;
        QNetworkRequest networkRequest;
        QString sessionId;
        QString profileId;
        QJsonObject payload;
        Agent::RequestUsage record;
        QJsonObject reportedUsage;
        QByteArray buffer;
        QString text;
        QString reasoning;
        QHash<int, Agent::ToolCall> toolCalls;
        int lastToolCallIndex = -1;
        QString finishReason;
        std::unique_ptr<AgentSseParser> parser;
        bool isConnectionTest = false;
        bool streamDone = false;
        /// 流式尝试已看过首个非空分片（#502-3）：只在开头嗅探一次是不是 JSON 体，
        /// 避免 SSE 被拆在 `data: ` 与 `{...}` 之间时在流中途误切到非流式路径。
        bool streamSniffed = false;
        /// 这次请求去掉 `stream_options` 重试过一次（重试成功才把「不支持」记住）。
        bool retriedWithoutStreamUsage = false;
        /// 重试时待确认的拒绝范围：空 = 端点级，非空 = 仅这个模型。
        QString pendingStreamUsageModel;
        /// 已经记过「不支持」，避免同一次请求重复发信号。
        bool pendingStreamUsageModelLocked = false;
        QElapsedTimer timer;
        qint64 totalBytes = 0;
    };

    void begin(const Agent::ModelRequest &request, bool connectionTest);
    void beginModelList(const Agent::ModelRequest &request);
    void sendAttempt(const QString &requestId, ActiveRequest &request);
    void feedReply(const QString &requestId, QNetworkReply *reply);
    /// 记下响应顶层 JSON 的 `model`：网关可能把请求的模型改写成实际服务的那个。
    void collectResponseModel(ActiveRequest *active, const QJsonObject &response) const;
    void processStreamJson(const QString &requestId, ActiveRequest *active, const QByteArray &data);
    void processNonStreamBody(const QString &requestId, ActiveRequest *active, const QByteArray &body);
    void finishReply(const QString &requestId, QNetworkReply *reply);
    void failRequest(QString requestId, const Agent::Error &error);
    Agent::Error classifyNetworkError(QNetworkReply *reply) const;
    Agent::Error classifyHttpStatus(int status, const QByteArray &body) const;
    /// HTTP 200 里那个错误体的分类（流式分片里的 `error` 对象、JSON 错误响应）。
    Agent::Error classifyErrorBody(const QByteArray &body) const;
    void retireAttempt(ActiveRequest &request);
    bool cleanup(const QString &requestId);
    Agent::ModelReply replyFromActive(const ActiveRequest &active) const;

    QNetworkAccessManager *m_manager = nullptr;
    bool m_ownsManager = false;
    bool m_shuttingDown = false;
    QHash<QString, std::shared_ptr<ActiveRequest>> m_active;
    QSet<QString> m_finishing;
    // 模型 ID 为空表示该配置的端点拒绝此选项。
    QHash<QPair<QString, QUrl>, QSet<QString>> m_streamUsageRejections;
    QStringList m_prefixKey;
    AgentProviderAdapters::PrefixSnapshot m_lastPrefix;
};
