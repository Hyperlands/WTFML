/**
 * @file AgentWebTools.hpp
 * @brief 联网工具：`web.search`（多个搜索词并行）与 `web.fetch`（多个网页并行）。
 *
 * 各家搜索服务的请求与解析在 `AgentWebSearch`；这里管选哪家、换家、审批、裁长度和取消。
 * 读网页先交给搜索服务的读取接口，读不到再由本机直抓，直抓按 `AgentWebPolicy` 逐跳查地址。
 * 结果是不可信内容：遮凭据、截断、标 `untrusted` 后进上下文。
 */

#pragma once

#include "AgentTool.hpp"
#include "AgentWebPolicy.hpp"
#include "AgentWebSearch.hpp"
#include "AgentWebTransport.hpp"

#include <QDateTime>
#include <QHash>
#include <QJsonObject>
#include <QMap>
#include <QObject>
#include <QSet>
#include <QString>
#include <QUrl>

#include <functional>

class AgentWebPictures;

class AgentWebTools : public QObject, public AgentToolEngine {
    Q_OBJECT

public:
    using ContextProvider = std::function<AgentToolContext(QString *problem)>;
    using HistoryProvider = std::function<QList<Agent::Message>()>;

    explicit AgentWebTools(AgentWebTransport *transport, ContextProvider provider = {},
                           QObject *parent = nullptr, AgentWebPictures *pictures = nullptr);

    void setTransport(AgentWebTransport *transport);
    /// 挑图与取 HTML；不接时 `web.fetch` 的 `images` 参数当作没写。
    void setPictures(AgentWebPictures *pictures) { m_pictures = pictures; }
    /// 会话记录：判断网址是否出现过时现查。不接 = 一律当没出现过。
    void setHistoryProvider(HistoryProvider provider) { m_history = std::move(provider); }
    static QList<AgentToolSpec> specs();
    static bool isWebTool(const QString &internalName);

    /**
     * 这个网址在会话里出现过没有：原样出现在玩家的消息里，或出现在成功的 `web.*` 结果里。
     * 自己不带查询串的，与见过的网址去掉查询串后相同也算。模型自己的话、工具参数、失败的结果都不算 ——
     * 它防的是网页里的文字骗模型把信息拼进网址带出去。
     */
    static bool urlSeen(const QUrl &url, const QList<Agent::Message> &history);

    QJsonArray schemas() const override;
    AgentToolResult invoke(const Agent::ToolCall &call) override;
    AgentToolResult resolveApproval(const QString &approvalId, bool approved) override;
    /// 本会话放行：这一次照常执行，同一个 sessionId 下后续联网不再弹审批（没出现过的网址除外）。
    AgentToolResult resolveSessionApproval(const QString &approvalId) override;
    void cancelPending() override;
    bool handles(const QString &internalName) const override;
    bool allowsConcurrentRead(const Agent::ToolCall &) const override { return true; }
    void setCompletionSink(AgentToolSink sink) override { m_sink = std::move(sink); }

    int running() const { return m_running.size(); }

    /// 这家最近一次失败的类别；没失败过或之后又成功过 = `Ok`。只在内存里。
    AgentWebSearch::Status lastFailure(const QString &service) const {
        return m_lastFailure.value(service, AgentWebSearch::Status::Ok);
    }
    /// 玩家改了这家的密钥或地址：清掉冷却和失败记录，下次照原顺序试。
    void forgetFailures(const QString &service);
    /// 冷却按这个钟算；只给测试换。
    void setClock(std::function<QDateTime()> clock) { m_clock = std::move(clock); }

private:
    /// 一次工具调用从参数到收尾的全部状态。
    struct Flight {
        Agent::ToolCall call;
        AgentToolContext context;
        bool search = false;
        bool sessionScoped = false; ///< 审批卡给了「本会话允许」
        QString goal;
        QStringList inputs;         ///< 搜索词（已遮凭据）或网址
        QList<int> todo;            ///< 还没拿到结果的 `inputs` 下标
        QStringList services;       ///< 还没试过的搜索服务，按先后
        int tried = 0;              ///< 试过几家搜索服务
        int outstanding = 0;        ///< 这一轮还在途的请求数
        QMap<int, AgentToolResult> problems;  ///< 下标 → 最近一次失败
        QSet<int> answered;         ///< 有服务正常答过的搜索词，没查到也算
        QList<QList<AgentWebSearch::Hit>> hits;
        QMap<int, AgentWebSearch::Page> pages;
        bool images = false;         ///< 这次调用要列出图片（未接挑图时恒为假）
        int picturesPending = 0;     ///< 还没出结果（HTML + 试取）的网页数
        bool textDone = false;       ///< 正文这一边已经结束
        QMap<int, QStringList> pictures;  ///< 下标 → 给模型看的 `编号 | 说明`
    };

    AgentToolResult start(const Flight &flight);
    /// 把没拿到结果的部分交给下一家；没有下一家时，搜索收尾、读网页转本机直抓。
    void nextService(const QString &requestId);
    /// @p key 是发请求时用的那把：等回复的时候玩家可能在设置里改了密钥。
    void onServiceReply(const QString &requestId, const QString &service, const QString &key,
                        const QList<int> &batch, const AgentHttpResponse &response);
    void fetchDirect(const QString &requestId, int index, const QUrl &url);
    /// 为这一页取 HTML、挑图、试取第一张；结果交给 pictureReady()。
    void fetchPicture(const QString &requestId, int index);
    void pictureReady(const QString &requestId, int index, const QStringList &ids);
    /// 直抓的一页有了结果（成功时 @p problem 为空）；全部到齐就收尾。
    void directDone(const QString &requestId, int index, const AgentWebSearch::Page &page,
                    const AgentToolResult &problem = {});
    /// 正文这一边结束；等图片这一边也到齐才 finish。
    void textSideDone(const QString &requestId);
    void maybeFinish(const QString &requestId);
    void finish(const QString &requestId);
    AgentToolResult searchResult(const Flight &flight) const;
    AgentToolResult fetchResult(const Flight &flight) const;
    /// 已启用、现在能用的服务，按玩家排的顺序；冷却中的排到最后。
    QStringList serviceChain(bool search) const;
    bool coolingDown(const QString &service, bool search) const;

    AgentWebTransport *m_transport = nullptr;
    AgentWebPictures *m_pictures = nullptr;
    ContextProvider m_provider;
    HistoryProvider m_history;
    AgentToolSink m_sink;
    QHash<QString, Flight> m_approvals;
    /// 点过「本会话允许」的会话 id（只在内存里，重启即失效）。
    QSet<QString> m_sessions;
    QHash<QString, Flight> m_running;
    /// 失败过的服务 → 失败时刻；十分钟内排到最后。搜索与读取分开记。
    QHash<QString, QDateTime> m_failedAt;
    QHash<QString, AgentWebSearch::Status> m_lastFailure;
    std::function<QDateTime()> m_clock = [] { return QDateTime::currentDateTimeUtc(); };
    int m_counter = 1;
};
