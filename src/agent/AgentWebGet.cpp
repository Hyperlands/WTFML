/**
 * @file AgentWebGet.cpp
 * @brief 逐跳校验地址取公网网址（见 .hpp）。
 */

#include "AgentWebGet.hpp"

#include "AgentWebPolicy.hpp"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QHostAddress>
#include <QList>
#include <QString>

#include <memory>

namespace {

AgentToolResult errorResult(Agent::ErrorKind kind, const QString &message) {
    AgentToolResult result;
    result.status = kind == Agent::ErrorKind::EgressBlocked ? AgentToolResult::Status::Blocked
                                                            : AgentToolResult::Status::Error;
    result.summary = message;
    result.error.kind = kind;
    result.error.message = message;
    return result;
}

AgentToolResult cancelledResult() {
    return errorResult(Agent::ErrorKind::Cancelled,
                       QCoreApplication::translate("AgentWebTools", "已取消本次联网请求。"));
}

AgentToolResult timeoutResult() {
    return errorResult(Agent::ErrorKind::Network,
                       QCoreApplication::translate("QtAgentWebTransport", "请求超时或已取消。"));
}

struct Getter : std::enable_shared_from_this<Getter> {
    AgentWebTransport *transport = nullptr;
    QByteArray accept;
    int timeoutMs = AgentWebPolicy::kTimeoutMs;
    std::function<bool()> wanted;
    std::function<void(const AgentToolResult &, const QUrl &, const AgentHttpResponse &)> done;
    QElapsedTimer clock;
    bool settled = false;

    bool stillWanted() const { return !wanted || wanted(); }

    void finish(const AgentToolResult &problem, const QUrl &url,
                const AgentHttpResponse &response) {
        if (settled) return;
        settled = true;
        done(problem, url, response);
    }

    void fail(Agent::ErrorKind kind, const QString &message, const QUrl &url) {
        finish(errorResult(kind, message), url, {});
    }

    void fetch(const QUrl &url, int redirects) {
        if (!stillWanted()) {
            finish(cancelledResult(), url, {});
            return;
        }
        const AgentToolResult refused = AgentWebGet::pageProblem(url);
        if (!refused.error.isEmpty()) {
            finish(refused, url, {});
            return;
        }
        const bool proxied = transport->usesProxy(url);
        auto self = shared_from_this();
        transport->resolve(
            url.host(),
            [self, url, redirects, proxied](bool ok, const QList<QHostAddress> &addresses,
                                            const QString &error) {
                if (!self->stillWanted()) {
                    self->finish(cancelledResult(), url, {});
                    return;
                }
                // 有代理时域名由代理解析，本机解析不出是常事；解析得出就照样要查。
                if (!ok && !proxied) {
                    // 传输出来的已经是一句完整的话（`找不到服务器（域名解析失败）`），不再套一层前缀。
                    self->fail(Agent::ErrorKind::Network, error, url);
                    return;
                }
                QString addressProblem;
                if (ok && !AgentWebPolicy::allAddressesAllowed(addresses, &addressProblem)) {
                    self->fail(Agent::ErrorKind::EgressBlocked, addressProblem, url);
                    return;
                }
                const qint64 remaining = qint64(self->timeoutMs) - self->clock.elapsed();
                if (remaining <= 0) {
                    self->finish(timeoutResult(), url, {});
                    return;
                }
                AgentHttpRequest request;
                request.followProxy = proxied;
                request.url = proxied ? url : AgentWebPolicy::pinnedUrl(url, addresses.constFirst());
                if (!proxied) {
                    request.hostHeader = hostHeaderFor(url);
                    request.peerVerifyName = url.host();
                }
                request.headers = {{"Accept", self->accept}};
                request.timeoutMs = int(qMin<qint64>(remaining, 24 * 60 * 60 * 1000));
                self->transport->send(request, [self, url, redirects](
                                                   const AgentHttpResponse &response) {
                    self->respond(url, redirects, response);
                });
            });
    }

    void respond(const QUrl &url, int redirects, const AgentHttpResponse &response) {
        if (!stillWanted()) {
            finish(cancelledResult(), url, {});
            return;
        }
        if (response.status >= 300 && response.status < 400 && !response.location.isEmpty()) {
            if (redirects >= AgentWebPolicy::kMaxRedirects) {
                fail(Agent::ErrorKind::Network,
                     QCoreApplication::translate("AgentWebTools", "重定向次数超过上限（%1）。")
                         .arg(AgentWebPolicy::kMaxRedirects),
                     url);
                return;
            }
            QUrl next = url.resolved(QUrl(response.location));
            next.setFragment(QString());
            // 每一跳都重新查网址、重新解析、重新校验全部地址，不复用上一跳结果。
            fetch(next, redirects + 1);
            return;
        }
        if (response.status >= 400) {
            fail(Agent::ErrorKind::Network,
                 QCoreApplication::translate("AgentWebTools", "目标返回 HTTP %1。")
                     .arg(response.status),
                 url);
            return;
        }
        if (!response.ok) {
            fail(Agent::ErrorKind::Network, response.error, url);
            return;
        }
        finish({}, url, response);
    }
};

}  // namespace

namespace AgentWebGet {

bool isWithheldSite(const QUrl &url) {
    const QString host = url.host().toLower();
    return host == QLatin1String("minecraft.wiki") || host.endsWith(QLatin1String(".minecraft.wiki"));
}

AgentToolResult pageProblem(const QUrl &url) {
    if (isWithheldSite(url)) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate(
                               "AgentWebTools", "该站暂不读取正文，请使用搜索结果中的摘要。"));
    }
    const AgentWebPolicy::UrlCheck check = AgentWebPolicy::validatePublicUrl(url);
    if (!check.ok) return errorResult(Agent::ErrorKind::EgressBlocked, check.problem);
    return {};
}

}  // namespace AgentWebGet

void agentWebGet(AgentWebTransport *transport, const QUrl &url, const QByteArray &accept,
                 int timeoutMs, std::function<bool()> wanted,
                 std::function<void(const AgentToolResult &problem, const QUrl &finalUrl,
                                    const AgentHttpResponse &response)> done) {
    if (transport == nullptr) {
        AgentToolResult result = errorResult(
            Agent::ErrorKind::ToolError,
            QCoreApplication::translate("AgentWebTools", "联网组件未接入。"));
        if (done) done(result, url, {});
        return;
    }
    auto getter = std::make_shared<Getter>();
    getter->transport = transport;
    getter->accept = accept;
    getter->timeoutMs = timeoutMs;
    getter->wanted = std::move(wanted);
    getter->done = std::move(done);
    getter->clock.start();
    getter->fetch(url, 0);
}
