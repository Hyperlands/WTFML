/**
 * @file AgentWebSearch.hpp
 * @brief 各家搜索服务的接口表：拼请求、解析返回、合并结果。
 *
 * 这一层只有纯函数：不联网、不读设置、不依赖 QObject。请求怎么拼、返回哪些字段从哪取、
 * 失败怎么归类，全在这里；发送、密钥保存、超时、换下一家由调用方负责。
 *
 * 服务分两类：
 * - Exa、Parallel 的密钥可选：不带密钥走它们公开的 MCP 端点（`tools/call`，返回是 SSE）；
 *   带密钥走各自的 REST 接口。
 * - 其余 12 家（Firecrawl、Tavily、Brave、Serper、Jina、博查、智谱、百度千帆、阿里云 IQS、
 *   腾讯 TokenHub、火山引擎、DeepSeek）必须带密钥；自建 SearXNG 不要密钥。
 *   秘塔没有公开文档，首批不接。
 *
 * 请求里不带任何位置、语言、用户标识参数；User-Agent 由发送方设。
 * 所有网址只收 http/https；日期统一成 yyyy-MM-dd，没有或解析不了就留空。
 */

#pragma once

#include <QByteArray>
#include <QList>
#include <QPair>
#include <QString>
#include <QStringList>
#include <QUrl>

namespace AgentWebSearch {

enum class KeyMode { Required, Optional, None };  ///< None 只有 SearXNG

struct Provider {
    QString id;            ///< exa / parallel / firecrawl / tavily / brave / serper / jina / bocha / zhipu / qianfan / aliyun / tencent / volcengine / deepseek / searxng
    QString name;          ///< 界面显示名，品牌名不翻译
    KeyMode keyMode = KeyMode::Required;
    QString keyUrl;        ///< 申请密钥的网址；searxng 为空
    bool canRead = false;  ///< 有读网页接口
    bool multiQuery = false;     ///< 一次请求能带多个搜索词
    bool multiRead = false;      ///< 一次请求能读多个网址；为假时每个网址各发一次请求
    QStringList unreadableHosts; ///< 这家读不了的站（Parallel：mcmod.cn）
};

struct Request {
    QByteArray method;  ///< GET / POST
    QUrl url;
    QList<QPair<QByteArray, QByteArray>> headers;
    QByteArray body;
};

struct Hit {
    QString title;
    QString url;
    QString text;    ///< 相关段落或摘要，多段用空行隔开
    QString date;    ///< yyyy-MM-dd；没有就空，不猜
    QString site;    ///< 站点名；接口没给就用去掉 www. 的主机名
};

enum class Status { Ok, BadKey, Limited, Unavailable };  ///< Limited：429 或额度用尽；其余失败都是 Unavailable

struct SearchReply { Status status = Status::Unavailable; QString detail; QList<Hit> hits; };
struct Page { QString url; QString title; QString text; QString date; bool truncated = false; };
struct ReadReply { Status status = Status::Unavailable; QString detail; QList<Page> pages; };

QList<Provider> providers();                 ///< 界面上的先后顺序
Provider find(const QString &id);            ///< 找不到返回 id 为空的
QStringList defaultServices();               ///< 玩家没选过时启用的：{"exa", "parallel"}

/// queries：multiQuery 的可以给多个，其余只给一个。goal：想查清什么。endpoint 只给 searxng 用。
Request searchRequest(const QString &id, const QStringList &queries, const QString &goal,
                      const QString &key, const QUrl &endpoint = {});
SearchReply parseSearch(const QString &id, bool withKey, int httpStatus, const QByteArray &body);

/// goal 非空时，支持的服务只返回相关段落。
Request readRequest(const QString &id, const QStringList &urls, const QString &goal, const QString &key);
ReadReply parseRead(const QString &id, bool withKey, int httpStatus, const QByteArray &body);

struct Merged {
    struct Item { Hit hit; QString kind; QStringList alsoAt; };  ///< kind：official / project / 空；alsoAt：转载同一内容的其他网址
    QList<Item> items;
    int independentSites = 0;  ///< 合并转载后，不同注册域的个数
};
/// 每个列表是一个搜索词的结果，按原顺序。
Merged merge(const QList<QList<Hit>> &perQuery);

}  // namespace AgentWebSearch
