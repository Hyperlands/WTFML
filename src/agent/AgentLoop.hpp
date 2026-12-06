/**
 * @file AgentLoop.hpp
 * @brief 对话循环：校验 → 构建上下文 → 流式请求 → 工具调用或回合结束。
 *
 * 状态机按 docs/features/AGENT.md §8.1 收紧到本阶段实际会走的那几档：
 *   Idle → Preparing → Requesting → Completed / Failed / Cancelled
 * 工具经注入的引擎执行；`m_history` 保留对应的工具调用与结果。
 *
 * 重试只发生在**首字节前**（网络/429/5xx），最多两次；流已经开始后失败保留部分文本，
 * 不自动重发。取消后旧请求的回调一律按 requestId 丢弃。
 */

#pragma once

#include "AgentContextBuilder.hpp"
#include "AgentContextCompactor.hpp"
#include "AgentModelClient.hpp"
#include "AgentSettings.hpp"
#include "AgentTool.hpp"
#include "AgentTypes.hpp"

#include <QHash>
#include <QList>
#include <QMap>
#include <QObject>
#include <QPair>
#include <QString>

#include <functional>

class QTimer;

class AgentLoop : public QObject {
    Q_OBJECT

public:
    enum class State {
        Idle,
        Preparing,
        Compacting,
        Requesting,
        AwaitingApproval,
        ExecutingTool,
        Completed,
        Failed,
        Cancelled
    };
    Q_ENUM(State)

    struct Config {
        AgentProviderProfile profile;
        QString apiKey;
        QString systemPrompt;
        int maxRetry = 2;
        /// 单个回合最多几轮工具（模型 → 工具 → 模型算一轮）。**0 = 不设上限**（默认）。
        int maxToolSteps = 0;
        /// 单个会话累计最多几次工具调用；**0 = 不设上限**（默认）。跨回合累计，切会话时由
        /// 控制器写入 —— 计数留着给审计和界面看，不再拦调用。
        int maxSessionToolCalls = 0;
        QList<int> retryDelaysMs{1000, 4000};
        QString sessionId;
        qsizetype commonPromptLength = 0;
    };

    explicit AgentLoop(AgentModelClient *client, QObject *parent = nullptr);

    void setClient(AgentModelClient *client);
    void setToolEngine(AgentToolEngine *engine);
    AgentToolEngine *toolEngine() const { return m_toolEngine; }
    AgentModelClient *client() const { return m_client; }

    void setConfig(const Config &config);
    Config config() const { return m_config; }

    /// 用完整历史起一轮。历史最后一条必须是 user；不会重复追加。
    void setHistory(const QList<Agent::Message> &history);
    /// 上一次压缩的摘要（会话里持久化的那份）。重启后由控制器灌回来，不重复压缩。
    void setCompaction(const AgentContextCompactor::State &state) { m_compaction = state; }
    AgentContextCompactor::State compaction() const { return m_compaction; }
    /// 压缩时刻的程序状态块（#300）：控制器从会话锁、事务、计划、写入流水与封口签名现算一份。
    /// 压缩那一刻取一次、存进摘要状态，之后两次压缩之间不再变（保住前缀缓存）。
    using StateBlockProvider = std::function<QString()>;
    void setStateBlockProvider(StateBlockProvider provider) {
        m_stateBlockProvider = std::move(provider);
    }
    QList<Agent::Message> history() const { return m_history; }

    void start();
    /// 用户点“重试”：丢掉最后一条失败/中断的 assistant，再发一次。
    void retry();
    void cancel();
    /// 用户对当前待审批请求作出决定；只有 AwaitingApproval 状态才生效。
    void resolveApproval(bool approved);
    /// 用户点“本会话允许”：这一次照常执行，同一个来源在本会话里不再逐次确认。
    void resolveSessionApproval();

    bool busy() const;
    State state() const { return m_state; }
    Agent::Message assistantMessage() const { return m_assistant; }

    /// 切会话时写入这个会话已经用掉的工具调用次数（只用于显示与审计，不再拦调用）。
    void setSessionToolCalls(int used);
    int sessionToolCalls() const { return m_sessionToolCalls; }

    /// 本轮内相同参数的只读工具可以复用最近的成功结果。连续整轮只复用达到此次数时停止循环。
    static constexpr int kRepeatReuseWindow = 3;

    /// 在线校准记最近几次「服务端实际输入 token / 本机估算」的比值。
    static constexpr int kEstimateRatioWindow = 5;

    /// 单个工具结果的估算 token 上限：输入预算的 1/8，夹在 2000~12000 之间。
    /// 超过就把整份结果落成模型可读 artifact，上下文里只留摘要与引用。
    static int toolResultTokenCap(int contextWindow, int maxOutput);

    /// 工具结果超限时把整份内容存成模型可读 artifact，返回 artifactId（空 = 没存成）。
    using ResultArtifactSink = std::function<QString(const QString &toolName, const QString &content)>;
    void setResultArtifactSink(ResultArtifactSink sink) { m_resultArtifactSink = std::move(sink); }

    /// 测试专用：把退避压成 0，避免单测等 1s/4s。
    void setRetryDelaysForTest(const QList<int> &delays);

    static QString stateName(State state);

signals:
    void stateChanged(AgentLoop::State state);
    void assistantUpdated(const Agent::Message &message);
    void turnFinished(const Agent::Message &message);
    void turnFailed(const Agent::Error &error);
    void requestUsageRecorded(const QString &sessionId, const Agent::RequestUsage &record);
    /// 端点拒绝 `stream_options`（去掉后重试成功）：控制器据此写进配置。
    void streamUsageUnsupported(const QString &profileId);
    /// 估算本次请求的输入预算占用，包括系统提示、工具 schema 和保留的历史。
    void contextBudgetUpdated(int usedPercent, int estimatedTokens);
    /// 发生了一次压缩：@p state 是新的摘要与覆盖点。控制器据此写进会话并在对话里插一行说明。
    void compacted(const AgentContextCompactor::State &state);
    /// 这一轮回复撞到单次输出上限（`finish_reason=length`）且没能重发：控制器据此提示。
    void replyTruncated(const Agent::Message &message);
    void messageAdded(const Agent::Message &message);
    void toolCallStarted(const Agent::ToolCall &call);
    void toolCallFinished(const Agent::ToolCall &call, const AgentToolResult &result);
    void approvalRequested(const QString &approvalId, const Agent::ToolCall &call,
                           const QJsonObject &request);

private:
    void setState(State state);
    void beginRequest(bool isRetry);
    /// 起一次「摘要压缩」请求：不带工具，把压缩边界之前的对话写成交接摘要。
    void startCompaction();
    void finishCompaction(const QString &replyText);
    /// 压缩失败或压缩后仍放不下：本轮停止，提示新建会话。
    void failContextSize();
    QJsonArray requestTools();
    void handleFinished(const QString &requestId, const Agent::ModelReply &reply);
    void handleFailed(const QString &requestId, const Agent::Error &error);
    void deliverFailure(const Agent::Error &error);
    void appendAssistantToHistory();
    /// 给这一条 assistant 里还没回结果的 `tool_calls` 逐条补一条 tool 消息。
    ///
    /// 为什么一定要补：OpenAI 兼容端点要求 `tool_calls` 的每个 id 都有对应的 tool 消息，
    /// 否则**整轮请求**被拒（`The following tool_call_ids did not have response messages`）。
    /// 失败收尾时如果只丢掉 `toolCalls`，历史里就留下一个“拿不到结果的调用”，
    /// 下一次发消息直接撞到服务端的校验上。
    void closePendingToolCalls(const QString &reason, const QString &interruptedId = {});
    void processToolCalls();
    void handleToolOutcome(const Agent::ToolCall &call, const AgentToolResult &result,
                           bool recordForReuse = true);
    /// 上面那次工具调用的签名（工具名 + 规范化参数）在最近几次里有没有成功过；有就把结果
    /// 抄一份回来，summary 标一句「重复调用，已复用上次结果」。
    bool reuseRepeatedResult(const Agent::ToolCall &call);
    /// 同一批里（同一个 assistant 消息）同参的调用已经执行过：直接复用它的结果，成功失败都算。
    bool reuseBatchResult(const Agent::ToolCall &call);
    static bool canReuseResult(const Agent::ToolCall &call);
    static QString callSignature(const Agent::ToolCall &call);
    void invalidateRequest();
    /// 估算校正系数：最近几次比值里最大的那个（只放大不缩小，上限 4）。
    double estimateCalibration() const;
    /// 异步工具（MCP）的最终结果从这里回来；generation 或状态不对就丢弃。
    void onAsyncToolDone(const Agent::ToolCall &call, const AgentToolResult &result);
    Agent::Error configurationError() const;

    AgentModelClient *m_client = nullptr;
    AgentToolEngine *m_toolEngine = nullptr;
    Config m_config;
    QList<Agent::Message> m_history;
    AgentContextCompactor::State m_compaction;
    StateBlockProvider m_stateBlockProvider;
    QString m_compactRequestId;
    /// 本次压缩定稿的状态块：压缩请求里带一份，摘要生效后拼在摘要前面。
    QString m_pendingStateBlock;
    qsizetype m_compactionStart = 0;
    int m_overflowCompactions = 0;
    QMap<QStringList, QStringList> m_toolInventories;
    Agent::Message m_assistant;
    Agent::Error m_lastError;
    QString m_requestId;
    /// 在线校准：最近几次「实际输入 token / 本机估算」的比值，换端点或模型时清空。
    QList<double> m_estimateRatios;
    /// 刚发出去那一发请求的估算（原始与校正后），`handleFinished` 拿它跟服务端回报比对。
    int m_lastRawEstimate = 0;
    int m_lastEstimate = 0;
    /// 回复被 max_tokens 截断后的重发：这一轮用翻倍后的单次输出上限，且只重发一次。
    int m_outputOverride = 0;
    int m_lengthRetries = 0;
    ResultArtifactSink m_resultArtifactSink;
    State m_state = State::Idle;
    int m_retryAttempt = 0;
    int m_generation = 0;
    int m_toolSteps = 0;
    int m_sessionToolCalls = 0;
    /// 同一批里已经执行过的只读调用（含失败的）：同参重复直接复用上一条结果，不再执行一遍。
    QHash<QString, AgentToolResult> m_batchResults;
    /// 最近几次实际执行的只读调用。写入或其他有副作用的调用会清空这份结果。
    QList<QPair<QString, AgentToolResult>> m_recentResults;
    int m_reusedToolRounds = 0;
    bool m_invokedToolThisRound = false;
    int m_nextToolCall = 0;
    QList<Agent::ToolCall> m_toolQueue;
    QString m_approvalId;
    Agent::ToolCall m_pendingCall;
    bool m_cancelled = false;
    bool m_assistantAppended = false;
    /// 正在等一个异步工具的结果：期间不能再发请求，也不能按"同步完成"推进。
    bool m_asyncPending = false;
    int m_asyncGeneration = 0;
};
