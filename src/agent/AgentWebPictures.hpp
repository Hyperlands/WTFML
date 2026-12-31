/**
 * @file AgentWebPictures.hpp
 * @brief 游戏内图片：从网页挑图、编号、下载与解码。
 *
 * 挑图先整段去掉注释和 script/style/noscript/template/nav/header/footer/aside，
 * 再按 data-src、data-original、data-lazy-src、src 的先后取 <img> 地址；丢弃非 http/https、
 * .svg、宽度小于 200 或高度小于 120、路径含图标/广告词以及重复的图，每页最多 16 张。
 * 说明取图旁最近一段至少 4 个字的文字：整页三分之二以上偏向同一边时给那一边 80 字，
 * 判不出时给前 50 字、▣、后 40 字；alt 放最前最多 80 字，与网页标题相同或只是第 N 张的不放。
 * 不引入 HTML 解析库。编号是图片网址 SHA-1 的前 6 位十六进制，模型只认编号、拿不到网址。
 * 图片只放内存，不落盘；编号对照表留到启动器退出。
 */

#pragma once

#include "AgentWebTransport.hpp"

#include <QHash>
#include <QImage>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QUrl>

#include <functional>
#include <memory>

class AgentWebPictures : public QObject {
public:
    /// 挑出来的一张图。@c words 是给模型看的说明（`alt | 图旁文字`，已经按第一节规则接好）。
    struct Found {
        QUrl url;
        QString words;
    };

    explicit AgentWebPictures(AgentWebTransport *transport, QObject *parent = nullptr);
    ~AgentWebPictures() override;

    /// 从网页里挑图（纯函数，第一节的规则）。@p page 是跳转后的最终网址。
    static QList<Found> find(const QString &html, const QUrl &page);

    /// 登记并返回给模型看的 "编号 | 说明"，最多 @p limit 条。
    QStringList list(const QString &html, const QUrl &page, int limit);

    /// 下载并解码。编号不认识、被拦、解不开时给空图；@p done 一定调用一次。
    void load(const QString &id, std::function<void(const QImage &image, const QString &site)> done);

    /**
     * 取网页 HTML（和下载图片共用这条独立的传输）。
     * @param timeoutMs 总时限（含重定向）；失败时给空串。取消后不再发下一跳。
     */
    void fetchHtml(const QUrl &url, int timeoutMs, std::function<bool()> wanted,
                   std::function<void(const QString &html, const QUrl &finalUrl)> done);

    /// 试取一张图：只判能不能下到、解得出，不要求尺寸、不缩图、不留着。@p done 一定调用一次。
    void probe(const QString &id, int timeoutMs, std::function<bool()> wanted,
               std::function<void(bool ok)> done);

private:
    struct Entry {
        QUrl url;
        QString site;
    };

    void download(const QString &id, int timeoutMs, std::function<bool()> wanted,
                  bool requireMinSize, bool keepImage,
                  std::function<void(bool ok, const QImage &image, const QString &site)> done);

    QHash<QString, Entry> m_known;
    AgentWebTransport *m_transport = nullptr;
    /// 对象析构后置假：在途回调不再往调用方送结果。
    std::shared_ptr<bool> m_alive;
};
