/**
 * @file AgentApprovalTests.cpp
 * @brief 审批矩阵与会话放行边界。
 */

#include "Support.hpp"

#include "agent/AgentApprovalPolicy.hpp"

using AgentApprovalPolicy::Decision;

void runAgentApprovalTests() {
    check(AgentApprovalPolicy::decide(QStringLiteral("fs.read"), AgentRisk::ReadOnly, false) ==
              Decision::Auto,
          "审批：自动白名单只读自动");
    check(AgentApprovalPolicy::decide(QStringLiteral("fs.read"), AgentRisk::ReadOnly, true) ==
              Decision::PerAction,
          "审批：需要外发确认时逐次");
    check(AgentApprovalPolicy::decide(QStringLiteral("fs.listNames"), AgentRisk::ReadOnly, false) ==
              Decision::PerAction,
          "审批：完整文件名清单逐次");
    check(AgentApprovalPolicy::decide(QStringLiteral("fs.write"), AgentRisk::Write, false) ==
              Decision::PerAction,
          "审批：写操作逐次");
    check(!AgentApprovalPolicy::allowsSessionApproval(QStringLiteral("fs.write")),
          "审批：文件写不提供会话级放行");
    check(!AgentApprovalPolicy::allowsSessionApproval(QStringLiteral("fs.read")),
          "审批：文件读也不提供会话级放行");
    check(AgentApprovalPolicy::allowsSessionApproval(QStringLiteral("web.search")),
          "审批：只有 web.search/fetch 允许会话级放行（Stage 3）");
    check(AgentApprovalPolicy::allowsSessionApproval(QStringLiteral("web.fetch")),
          "审批：web.fetch 允许会话级放行");
    const QJsonObject request = AgentApprovalPolicy::request(
        QStringLiteral("fs.write"), QStringLiteral("写入文本配置"),
        QStringLiteral("config/a.toml"), QStringLiteral("写入"), QStringLiteral("preview"),
        QStringLiteral("diff"), QStringLiteral("backup"),
        QJsonObject{{QStringLiteral("kind"), QStringLiteral("config-file")}});
    check(!request.contains(QStringLiteral("approved")),
          "审批：持久化请求不存“已批准”布尔");
    check(!request.value(QStringLiteral("sessionAllowAvailable")).toBool(true),
          "审批：写操作的会话放行不可用");
    check(AgentApprovalPolicy::approvalRequestLooksPersisted(request),
          "审批：请求结构可持久化");

    // #221 第 5 项：「本会话允许」只给 web.search / web.fetch。
    const QJsonObject egress{{QStringLiteral("kind"), QStringLiteral("web")}};
    const QJsonObject webRequest = AgentApprovalPolicy::request(
        QStringLiteral("web.fetch"), QStringLiteral("抓取网页"), QStringLiteral("example.com"),
        QStringLiteral("抓一次"), QStringLiteral("https://example.com"), QString(), QString(),
        egress);
    check(webRequest.value(QStringLiteral("approvalTier")).toString() ==
                  QStringLiteral("web_source") &&
              webRequest.value(QStringLiteral("sessionAllowAvailable")).toBool(),
          "审批：联网那一档给「本会话允许此来源」");
    const QJsonObject strictWeb = AgentApprovalPolicy::request(
        QStringLiteral("web.fetch"), QStringLiteral("抓取网页"), QStringLiteral("example.com"),
        QStringLiteral("抓一次"), QStringLiteral("https://example.com"), QString(), QString(),
        egress, true);
    check(!strictWeb.value(QStringLiteral("sessionAllowAvailable")).toBool(),
          "审批：严格外发模式下不给会话放行（D11）");
    // 平台查询（mods.*）在非严格外发下可以「本会话允许」：只发 SHA-1 / 项目号这类标识。
    check(AgentApprovalPolicy::allowsSessionApproval(QStringLiteral("mods.listVersions")),
          "审批：平台查询在非严格外发下给会话放行");
    check(!AgentApprovalPolicy::infoFor(AgentApprovalPolicy::Tier::PlatformQuery, true).sessionScoped,
          "审批：严格外发下平台查询不给会话放行（D11）");
    const QJsonObject platformRequest = AgentApprovalPolicy::request(
        QStringLiteral("mods.listVersions"), QStringLiteral("查询模组版本"), QStringLiteral("proj"),
        QStringLiteral("列版本"), QString(), QString(), QString(), QJsonObject());
    check(platformRequest.value(QStringLiteral("sessionAllowAvailable")).toBool() &&
              platformRequest.value(QStringLiteral("batchMergeable")).toBool() &&
              platformRequest.value(QStringLiteral("platformNote")).toString().contains(
                  QStringLiteral("SHA-1")),
          "审批：平台查询卡写明只发标识、可并卡、可会话放行");
    const QJsonObject strictPlatform = AgentApprovalPolicy::request(
        QStringLiteral("mods.listVersions"), QStringLiteral("查询模组版本"), QStringLiteral("proj"),
        QStringLiteral("列版本"), QString(), QString(), QString(), QJsonObject(), true);
    check(!strictPlatform.value(QStringLiteral("sessionAllowAvailable")).toBool() &&
              !strictPlatform.value(QStringLiteral("batchMergeable")).toBool() &&
              !strictPlatform.contains(QStringLiteral("platformNote")),
          "审批：严格外发下平台查询卡不给会话放行也不并卡");
    check(AgentApprovalPolicy::tierOf(QStringLiteral("mods.listVersions"),
                                      AgentRisk::NetworkRead) ==
              AgentApprovalPolicy::Tier::PlatformQuery,
          "审批：mods.* 平台查询仍是 platform_query 档");
    check(AgentApprovalPolicy::tierOf(QStringLiteral("mcp__demo__read"),
                                      AgentRisk::ExternalMcp) ==
              AgentApprovalPolicy::Tier::ExternalMcp,
          "审批：外部 MCP 单独一档");
    check(!AgentApprovalPolicy::allowsSessionApproval(QStringLiteral("mcp__demo__read")),
          "审批：外部 MCP 永远逐次");
    const QJsonObject mcpRequest = AgentApprovalPolicy::requestForTool(
        QStringLiteral("mcp__demo__read"), QString(), QStringLiteral("读文件"),
        QStringLiteral("demo"), QStringLiteral("读一次"), QString(), QString(), QString(),
        QJsonObject());
    check(mcpRequest.value(QStringLiteral("approvalTier")).toString() ==
                  QStringLiteral("external_mcp") &&
              !mcpRequest.value(QStringLiteral("sessionAllowAvailable")).toBool() &&
              mcpRequest.value(QStringLiteral("batchForbidden")).toBool(),
          "审批：外部 MCP 的卡上没有「本会话允许」");
    // 工作区写那一档也没有会话放行的实现，卡上不再出现按钮。
    check(!AgentApprovalPolicy::allowsSessionApproval(QStringLiteral("fs.write"),
                                                      QStringLiteral("ws-1")),
          "审批：工作区写不提供会话放行");
    check(!AgentApprovalPolicy::allowsSessionApproval(QStringLiteral("loader.install")),
          "审批：真实 versions/ 写入不提供会话放行");
}
