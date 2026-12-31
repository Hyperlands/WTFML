/**
 * @file QtAgentWebTransport.hpp
 * @brief `AgentWebTransport` 的 Qt 实现：直连已校验 IP 与走启动器代理两条路（见 AgentWebTransport.hpp）。
 */

#pragma once

#include "AgentWebTransport.hpp"

#include <QObject>

class QNetworkAccessManager;

class QtAgentWebTransport : public QObject, public AgentWebTransport {
    Q_OBJECT

public:
    explicit QtAgentWebTransport(QObject *parent = nullptr);

    void resolve(const QString &host, ResolveCallback done) override;
    bool usesProxy(const QUrl &url) override;
    void send(const AgentHttpRequest &request, ResponseCallback done) override;
    void abortAll() override;

private:
    QNetworkAccessManager *m_direct = nullptr;   ///< 永远直连
    QNetworkAccessManager *m_proxied = nullptr;  ///< 走进程级代理（设置里的「代理」）
};
