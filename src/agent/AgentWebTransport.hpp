/**
 * @file AgentWebTransport.hpp
 * @brief 联网工具用的解析与 HTTP 收发接口（可替换，测试用假实现）。
 *
 * 两条路：直连**已校验的 IP**（`hostHeader` / `peerVerifyName` 带原 host），或按域名走启动器的
 * 代理设置（`followProxy`）。都不跟随重定向，由调用方逐跳重查。
 *
 * 回调只在主线程触发；解析用异步 `QHostInfo`，不在 UI 线程上阻塞等 DNS。
 */

#pragma once

#include "AgentWebPolicy.hpp"

#include <QByteArray>
#include <QHostAddress>
#include <QList>
#include <QPair>
#include <QString>
#include <QUrl>

#include <functional>

struct AgentHttpRequest {
    QUrl url;                ///< 直连时 host 是校验过的 IP；走代理或访问搜索服务时是原域名
    QString hostHeader;      ///< 只在连 IP 时填：原 host（带非默认端口时含 :port）
    QString peerVerifyName;  ///< 只在连 IP 时填：原 host，用于 TLS SNI / 证书主机名
    bool followProxy = false;  ///< 走启动器的「代理」设置；假 = 直连
    int timeoutMs = AgentWebPolicy::kTimeoutMs;  ///< 从发出到收完的总时限
    QByteArray method = QByteArrayLiteral("GET");
    QList<QPair<QByteArray, QByteArray>> headers;
    QByteArray body;
};

struct AgentHttpResponse {
    bool ok = false;
    int status = 0;
    QByteArray body;
    QString contentType;
    QString location;    ///< 3xx 的 Location（原始值）
    QString error;
    bool truncated = false;
};

class AgentWebTransport {
public:
    using ResolveCallback =
        std::function<void(bool ok, const QList<QHostAddress> &addresses, const QString &error)>;
    using ResponseCallback = std::function<void(const AgentHttpResponse &response)>;

    virtual ~AgentWebTransport() = default;

    /// 解析目标 host 的**全部** A/AAAA。
    virtual void resolve(const QString &host, ResolveCallback done) = 0;
    /// 按启动器的「代理」设置，访问这个网址是否经过代理。
    virtual bool usesProxy(const QUrl &url) = 0;
    /// 发一次请求（不跟重定向）。
    virtual void send(const AgentHttpRequest &request, ResponseCallback done) = 0;
    /// 掐断全部在途请求。
    virtual void abortAll() = 0;
};

/// Host 头的值：host + 非默认端口。
QString hostHeaderFor(const QUrl &url);
