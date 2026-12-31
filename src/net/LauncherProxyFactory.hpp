#pragma once

#include "download/DownloadProxy.hpp"

#include <QDeadlineTimer>
#include <QList>
#include <QMutex>
#include <QNetworkProxyFactory>
#include <QUrl>

#include <functional>
#include <memory>
#include <optional>

class QThreadPool;

/**
 * 进程级代理的唯一规则（设置 → 下载 →「代理」）。
 *
 * 只有网页请求跟随代理。Qt 的进程级代理本来对所有套接字生效：端口占用检查的 `listen()`、测
 * 服务器延迟的 `connectToHost()`、游戏桥都会被带进去，所以在这里统一放行为直连，各处不用自己写。
 * 本机与局域网的主机（本地模型、自建搜索）同样直连。
 */
class LauncherProxyFactory : public QNetworkProxyFactory {
public:
    using Lookup = std::function<QList<QNetworkProxy>(const QUrl &)>;

    /// 手动地址认不出来（多半还没填）时按「跟随系统」：宁可走系统那条能通的路，也不把网络掐死。
    LauncherProxyFactory(DownloadProxy::Mode mode, const QString &manualText, Lookup system = {});

    QList<QNetworkProxy> queryProxy(const QNetworkProxyQuery &query = QNetworkProxyQuery()) override;

private:
    QNetworkProxy m_fixed{QNetworkProxy::NoProxy};
    Lookup m_system;  ///< 只有「跟随系统」有值
};

namespace SystemProxy {

/// 解析 Windows 的固定代理设置（`host:port` 或 `http=…;https=…;socks=…`）和例外名单。空 = 直连。
QList<QNetworkProxy> fromText(const QString &servers, const QString &bypass, const QUrl &url);

/**
 * 把可能很慢的查询放进常驻线程，最多等 @p waitMs。
 *
 * Qt 第一次查系统代理时会做「自动检测设置」（WPAD），网络里没有应答就卡上几秒；它又持着进程级
 * 代理的锁，谁来问都得等。线程必须一直活着：Qt 靠 `RegNotifyChangeKeyValue` 盯设置变化，登记
 * 的线程一退出就算「变了」，下一次又从头检测。
 */
class BoundedLookup {
public:
    BoundedLookup(LauncherProxyFactory::Lookup slow, int waitMs);
    /// 时限内没查完就回空；没查完的那一次在后台接着跑，期间再问也只等到它的时限为止。
    std::optional<QList<QNetworkProxy>> operator()(const QUrl &url);
    /// 只开始查，不等。
    void warmUp(const QUrl &url);

private:
    struct Job;
    void start(const QUrl &url);
    /// 上一次查完了没有（没查过也算），最多等 @p maxWaitMs。
    bool finished(qint64 maxWaitMs) const;

    LauncherProxyFactory::Lookup m_slow;
    int m_waitMs;
    QThreadPool *m_thread;
    QMutex m_mutex;
    std::shared_ptr<Job> m_job;
    QDeadlineTimer m_deadline;
};

}  // namespace SystemProxy
