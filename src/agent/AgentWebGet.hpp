/**
 * @file AgentWebGet.hpp
 * @brief 逐跳校验地址后取一个公网网址：直抓正文、取 HTML、下图片三处共用。
 *
 * 每一跳重定向都重新校验地址、重新解析、只连已校验的 IP；没有代理时域名由代理解析。
 * 正文能否解析（Content-Type）由调用方按用途自己判，这里只管把某一跳的响应取回来。
 */

#pragma once

#include "AgentTool.hpp"
#include "AgentWebTransport.hpp"

#include <QByteArray>
#include <QUrl>

#include <functional>

namespace AgentWebGet {

/// Minecraft Wiki 的正文等授权，授权后删掉这一条。
bool isWithheldSite(const QUrl &url);

/// 这个网址能不能读。每一跳重定向都要重新过一遍。
AgentToolResult pageProblem(const QUrl &url);

}  // namespace AgentWebGet

/**
 * 取一个公网网址。
 *
 * @param transport 传输层（不为空）。
 * @param url 起始网址。
 * @param accept 请求头 `Accept` 的值。
 * @param timeoutMs 这一次调用（含全部重定向跳）的总时限。
 * @param wanted 每次要发下一跳前先问一句；为假时不再发请求，按已取消回调。
 * @param done 有结果时调用一次：@p problem 为空表示拿到了 2xx 响应，此时 @p finalUrl 是
 *             跳转后的最终网址、@p response 是最后一跳的响应；失败时 @p problem 是原因。
 */
void agentWebGet(AgentWebTransport *transport, const QUrl &url, const QByteArray &accept,
                 int timeoutMs, std::function<bool()> wanted,
                 std::function<void(const AgentToolResult &problem, const QUrl &finalUrl,
                                    const AgentHttpResponse &response)> done);
