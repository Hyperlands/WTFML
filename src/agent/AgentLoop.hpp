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
        /// 已核实内置声明（`AgentProviderCatalog`）给出的单次输出硬上限（token）；0 = 未知。
        /// 用户手调、保存过接口上限或内置声明未知时，硬上限取 `profile.maxOutput`。
        int declaredMaxOutput = 0;
        /// #389：附件 → 请求里那一份（图片 = data URL，文本 = 正文）。空 = 不支持附件。
        /// 读不到（文件被删、解密失败）就留空，请求构造时降级成一句占位文本，这一轮照发。
        std::function<bool(const Agent::Attachment &, QString *payload, QString *problem)>
            resolveAttachment;
    };

    explicit AgentLoop(AgentModelClient *client, QObject *parent = nullptr);

    void setClient(AgentModelClient *client);
    void setToolEngine(AgentToolEngine *engine);
    AgentToolEngine *toolEngine() const { return m_toolEngine; }
    AgentModelClient *client() const { return m_client; }

    void setConfig(const Config &config);
    Config config() const { return m_config; }

    /// 用完整历史起一轮。通常从 user 开始，校准拒绝后的重试也可以从已有 tool 结果继续。
    void setHistory(const QList<Agent::Message> &history);
    /// 上一次压缩的摘要（会话里持久化的那份）。重启后由控制器灌回来，不重复压缩。
    void setCompaction(const AgentContextCompactor::State &state) { m_compaction = state; }
    AgentContextCompactor::State compaction() const { return m_compaction; }
    /// 压缩时刻的程序状态块（#300）：控制器从会话锁、事务、计划、写入流水与封口签名现算一份。
    /// 压缩那一刻取一次、存进摘要状态，之后两次压缩之间不再变（保住前缀缓存）。
    /// 形参是给这份状态块的 token 上限（0 = 不限）。
    using StateBlockProvider = std::function<QString(int maxTokens)>;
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
    /// 连续整轮全部调用失败达到此次数时触发收尾轮并停止重试。
    static constexpr int kMaxConsecutiveFailedRounds = 4;
    /// 连续多轮未获得任何一条新的有效（Ok 且非复用）工具结果时触发收尾轮。
    static constexpr int kMaxNoProgressRounds = 4;
    /// 同一工具连续真实失败达到此次数（期间未成功）时触发收尾轮。
    static constexpr int kMaxSameToolFailures = 4;

    /// 同一批里最多同时发几发只读调用（#499 第 2 项）：同一轮发出多个互不依赖的联网查询时，
    /// 总耗时不再是各次 RTT 之和。4 够盖住常见的三四发，超出就等前面回来。
    static constexpr int kMaxConcurrentReads = 4;

    /// 在线校准记最近几次「服务端实际输入 token / 本机估算」的比值。
    static constexpr int kEstimateRatioWindow = 5;

    /// 校准采样的最短原始估算：低于它的请求受固定开销（系统提示 + 工具 schema）支配，
    /// 比值会虚高，不记入校准窗口。
    static constexpr int kMinCalibrationSampleTokens = 2048;

    /// 已落 artifact 的「调用 + 稳定 payload」指纹 → artifactId 的有界复用窗口（条数）。
    static constexpr int kArtifactReuseWindow = 64;

    /// 单个工具结果的估算 token 上限：输入预算的 1/8，夹在 2000~12000 之间且不超过输入预算。
    /// 支持回读时，超限结果整份写入 artifact，上下文保留摘要与引用。
    /// @param calibration 在线校准系数（≥1）：本机估算偏低时按它收紧上限。
    static int toolResultTokenCap(int contextWindow, int maxOutput, double calibration = 1.0);

    /// 同一份上限换算成 `artifact.read` 的 `length` 单位（UTF-16 字符）：token 上限直接当字符数用，
    /// 英文 / JSON 每页缩水 2.5–3 倍，翻页轮次跟着翻倍（#502-5）。按本机估算口径（ASCII 0.3
    /// token / 字符）取 3 倍，并夹在存储层单次读取上限内。
    static int toolResultCharCap(int contextWindow, int maxOutput, double calibration = 1.0);

    /// 工具结果超限时把整份内容存成模型可读 artifact，返回 artifactId（空 = 没存成）。
    using ResultArtifactSink = std::function<QString(const QString &toolName, const QString &content)>;
    void setResultArtifactSink(ResultArtifactSink sink);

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
    /// 同一批里被上一张合并卡盖住的只读调用（审计逐条看得到放行来源）。
    void batchApprovalApplied(const Agent::ToolCall &call, const QString &approvalId);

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
    /// #389：把 @p context 里各条消息的附件解析成请求里那一份（图片 = data URL，文本 = 正文）。
    /// `context` 已是副本，不改 `m_history`；读不到的留空，请求构造时降级成占位文本。
    void resolveAttachments(QList<Agent::Message> *context) const;
    /// 给这一条 assistant 里还没回结果的 `tool_calls` 逐条补一条 tool 消息。
    ///
    /// 为什么一定要补：OpenAI 兼容端点要求 `tool_calls` 的每个 id 都有对应的 tool 消息，
    /// 否则**整轮请求**被拒（`The following tool_call_ids did not have response messages`）。
    /// 失败收尾时如果只丢掉 `toolCalls`，历史里就留下一个“拿不到结果的调用”，
    /// 下一次发消息直接撞到服务端的校验上。
    void closePendingToolCalls(const QString &reason, const QString &interruptedId = {});
    /// 终止条件命中时先发一次**不带工具表**的收尾请求：要模型用现有证据给出结论与待办，
    /// 拿到答复才结束；收尾请求自己失败（或已经收过一次尾）才 `deliverFailure()`。
    void startClosingRound(const Agent::Error &error);
    void finishClosingRound(const Agent::ModelReply &reply);
    /// 这一发能不能并进「本批只读调用一张卡」：只读/联网读、不是底线清单、所在档位不禁止批量。
    static bool batchMergeableCall(const Agent::ToolCall &call);
    /// 本批里除 @p currentSlot 之外还能并进同一张卡的那几条（卡面上列出来，按槽位升序去重）。
    /// 覆盖尚未派发的槽位、已排队等审批的并发结果、以及仍在飞的并发只读调用。
    QJsonArray batchMergeablePeers(int currentSlot) const;
    /// 工具结果要一张审批卡时的统一出口：同步派发（`processToolCalls()`）、异步回来
    /// （`onAsyncToolDone()`）与队列补弹（`showNextQueuedApproval()`）走同一套 ——
    /// 本批已批准就直接放行，否则挂起并弹卡。
    /// @return true = 这一发已经收尾（结果已记账或重新入在飞表）；false = 挂起等审批。
    bool handleApprovalRequired(int slot, const Agent::ToolCall &call,
                                const AgentToolResult &result);
    void processToolCalls();
    /// 这一发能不能和还在跑的那几发并发派发：只读/联网读、引擎按 call.id 记账、没超上限、
    /// 且与在飞/待写回的那几发不同参。写一类工具一律 false —— 那就是写操作前的串行屏障。
    bool canDispatchConcurrently(const Agent::ToolCall &call) const;
    /// 结果按槽位记账：前面还有槽位没回来时先存着，不直接写回历史。
    void deliverSlotResult(int slot, const AgentToolResult &result, bool recordForReuse = true);
    /// 处理排队的审批卡：前一张并卡批准时自动放行队列里所有可合并只读调用。
    /// @return true = 已弹出一张新审批卡并停在 AwaitingApproval；false = 队列已清空，可继续推进。
    bool showNextQueuedApproval();
    /// 按槽位顺序把已经回来的结果写回历史（端点要求 tool 消息与调用同序）。
    void flushSlots();
    /// 整批收尾：清队列、算终止条件、起下一轮请求。
    void finishToolRound();
    void handleToolOutcome(const Agent::ToolCall &call, const AgentToolResult &result,
                           bool recordForReuse = true);
    /// 上面那次工具调用的签名（工具名 + 规范化参数）在最近几次里有没有成功过；有就把结果
    /// 抄一份回来，summary 标一句「重复调用，已复用上次结果」。
    bool reuseRepeatedResult(const Agent::ToolCall &call, AgentToolResult *reused);
    /// 同一批里（同一个 assistant 消息）同参的调用已经执行过：直接复用它的结果，成功失败都算。
    bool reuseBatchResult(const Agent::ToolCall &call, AgentToolResult *reused);
    static bool canReuseResult(const Agent::ToolCall &call);
    static QString callSignature(const Agent::ToolCall &call);
    void invalidateRequest();
    /// 估算校正系数：最近几次比值里最大的那个（只放大不缩小，上限 4）。
    double estimateCalibration() const;
    /// 输出硬上限：可信声明（`declaredMaxOutput` > 0 且非手调）优先，否则 `profile.maxOutput`。
    int outputHardCap() const;
    /// 工具结果超限落 artifact 前，本批实际会下发的 tools 里有没有 `artifact.read`。
    static bool toolsIncludeArtifactRead(const QJsonArray &tools);
    bool tryLengthResend(Agent::ModelRequest request, int rawEstimate, qint64 promptTokens);
    void sendChatRequest(const Agent::ModelRequest &request, int rawEstimate);
    void finishTruncatedReply();
    /// 记一条「签名 → artifactId」的有界复用（FIFO 淘汰）。
    void rememberArtifact(const QString &fingerprint, const QJsonObject &pointer);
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
    /// 本次压缩定下的前缀预算（token）：随摘要状态一起存，两次压缩之间不再变（#502-4）。
    int m_pendingPrefixBudget = 0;
    qsizetype m_compactionStart = 0;
    int m_overflowCompactions = 0;
    QMap<QStringList, QStringList> m_toolInventories;
    Agent::Message m_assistant;
    Agent::Error m_lastError;
    QString m_requestId;
    /// 在线校准：最近几次「实际输入 token / 本机估算」的比值，换端点或模型时清空。
    QList<double> m_estimateRatios;
    /// 实际发出的聊天投影及原始估算，供截断重发和校准使用。
    Agent::ModelRequest m_sentRequest;
    int m_lastRawEstimate = 0;
    bool m_lengthResent = false;
    /// 校准单因拒绝后，下一次显式发送先清掉校准窗口。
    bool m_calibrationRejected = false;
    /// 重发失败或再次截断时恢复第一份完整消息。
    Agent::Message m_firstTruncatedReply;
    /// 本批 tools 里是否含 artifact.read（wire 名 `artifact_read`），决定超限结果要不要落盘。
    bool m_hasArtifactRead = false;
    /// 已落 artifact 的只读结果签名 → artifactId（有界会话内复用，写操作/换会话清空）。
    QHash<QString, QJsonObject> m_artifactPointers;
    QStringList m_artifactOrder;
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
    int m_consecutiveFailedRounds = 0;
    int m_noProgressRounds = 0;
    bool m_hadOkThisRound = false;
    bool m_hadFreshOkThisRound = false;
    QHash<QString, int> m_toolFailureStreak;
    QString m_trippedFailureTool;
    int m_nextToolCall = 0;
    QList<Agent::ToolCall> m_toolQueue;
    /// 已派发、结果还没回来的异步调用：call.id → 槽位（队列下标）。
    QHash<QString, int> m_inFlight;
    /// 已经回来、等前面槽位写完的结果：槽位 → 结果与它的复用记账开关。
    struct SlotResult {
        AgentToolResult result;
        bool recordForReuse = true;
    };
    QHash<int, SlotResult> m_slotResults;
    /// 下一个要写回历史的槽位（<= m_nextToolCall）。
    int m_commitIndex = 0;
    QString m_approvalId;
    Agent::ToolCall m_pendingCall;
    /// 挂起审批的那一发的槽位（-1 = 没有）。
    int m_pendingSlot = -1;
    /// 已经在飞、结果回来时又要审批的那几发：卡一次只弹一张，别的先排队。
    struct QueuedApproval {
        int slot = -1;
        Agent::ToolCall call;
        AgentToolResult result;
    };
    QList<QueuedApproval> m_queuedApprovals;
    /// 本批已经有一张卡盖住后续只读调用（用户批准后本批不再逐条弹卡）。
    bool m_batchApproved = false;
    /// 当前挂着的这张卡是不是本批只读调用的合并卡（批准后本批放行）。
    bool m_batchCardCovers = false;
    /// 收尾轮（不带工具的那一次请求）正在跑；它的原错误留给 `deliverFailure()` 兜底。
    bool m_closingRound = false;
    Agent::Error m_closingError;
    bool m_cancelled = false;
    bool m_assistantAppended = false;
};
