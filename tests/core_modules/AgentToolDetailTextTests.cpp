/**
 * @file AgentToolDetailTextTests.cpp
 * @brief #14：工具卡详情是给人读的摘要，不是原始 JSON。
 */

#include "Support.hpp"

#include "agent/AgentApprovalPolicy.hpp"
#include "agent/AgentToolDetailText.hpp"

#include <QJsonArray>
#include <QJsonObject>
#include <QRegularExpression>

void runAgentToolDetailTextTests() {
    // 版本清单：字节数换 MB、日期取到天、没有 JSON 的括号和字段名。
    {
        const QJsonObject data{
            {QStringLiteral("versions"),
             QJsonArray{QJsonObject{
                 {QStringLiteral("versionId"), QStringLiteral("v1")},
                 {QStringLiteral("name"), QStringLiteral("All the Mods 10-8.6")},
                 {QStringLiteral("versionNumber"), QStringLiteral("8.6")},
                 {QStringLiteral("fileSize"), 205884168},
                 {QStringLiteral("datePublished"), QStringLiteral("2026-11-14T09:31:00Z")}}}},
            {QStringLiteral("truncated"), false}};
        const QString text =
            AgentToolDetailText::format(QStringLiteral("play.modpackVersions"), data);
        check(text.contains(QStringLiteral("196.3 MB")), "详情：字节数换成 MB", text);
        check(text.contains(QStringLiteral("2026-11-14")), "详情：发布日期取到天", text);
        check(!text.contains(QStringLiteral("{")), "详情：不出现 JSON 花括号", text);
        check(!text.contains(QStringLiteral("fileSize")), "详情：不出现字段名", text);
        check(text.contains(QStringLiteral("共 1 个版本")), "详情：末尾写共几个版本", text);
    }
    // 结果带 total（截断前的总数）：写总数，不数截断后的数组；详情把工具给的条目全列出来。
    {
        QJsonArray versions;
        for (int i = 0; i < 20; ++i) {
            versions.append(QJsonObject{{QStringLiteral("versionNumber"), QStringLiteral("8.%1").arg(i)},
                                        {QStringLiteral("name"), QStringLiteral("ATM10 8.%1").arg(i)}});
        }
        const QJsonObject data{{QStringLiteral("versions"), versions},
                               {QStringLiteral("total"), 49},
                               {QStringLiteral("truncated"), true}};
        const QString text =
            AgentToolDetailText::format(QStringLiteral("play.modpackVersions"), data);
        check(text.contains(QStringLiteral("共 49 个版本")),
              "★ 详情：整合包版本按 total 写总数", text);
        check(!text.contains(QStringLiteral("共 20")), "详情：不把截断后的条数当总数", text);
        // 工具一次最多给 20 条版本，详情就写 20 行，再一行「共 49 个版本」。
        check(text.count(QChar('\n')) == 20 && text.contains(QStringLiteral("8.19")),
              "★ 详情：把工具返回的 20 条版本全列出来（N2）", text);
    }
    // play.gameVersions 也一样：返回的版本号全列，末尾的总数读 total。
    {
        QJsonArray versions;
        for (int i = 0; i < 10; ++i) {
            versions.append(QJsonObject{{QStringLiteral("id"), QStringLiteral("1.21.%1").arg(i)}});
        }
        const QString text = AgentToolDetailText::format(
            QStringLiteral("play.gameVersions"),
            QJsonObject{{QStringLiteral("versions"), versions},
                        {QStringLiteral("total"), 812},
                        {QStringLiteral("truncated"), true}});
        check(text.endsWith(QStringLiteral("共 812 个")), "★ 详情：游戏版本按 total 写总数", text);
    }
    // 旧会话里的结果没有 total：退回数组长度（上面两条 play.modpackVersions / play.gameVersions
    // 的老形状已经断言过），截断标记也不该让总数变成 0。
    {
        QJsonArray versions;
        for (int i = 0; i < 3; ++i) {
            versions.append(QJsonObject{{QStringLiteral("id"), QStringLiteral("1.20.%1").arg(i)}});
        }
        const QString text = AgentToolDetailText::format(
            QStringLiteral("play.loaderVersions"),
            QJsonObject{{QStringLiteral("versions"), versions},
                        {QStringLiteral("truncated"), true}});
        check(text.endsWith(QStringLiteral("共 3 个")), "★ 详情：没有 total 时数数组", text);
    }
    // 不认识的工具走兜底：常见键给中文标签，内部字段一个都不列。
    {
        const QJsonObject data{
            {QStringLiteral("truncated"), true},
            {QStringLiteral("count"), 3},
            {QStringLiteral("egress"),
             QJsonObject{{QStringLiteral("kind"), QStringLiteral("instance-metadata")}}},
            {QStringLiteral("autoReadNotice"), true},
            {QStringLiteral("approvalId"), QStringLiteral("approval-1")}};
        const QString text = AgentToolDetailText::format(QStringLiteral("some.unknownTool"), data);
        check(text.contains(QStringLiteral("数量：3")), "详情：兜底给常见键中文标签", text);
        check(text.contains(QStringLiteral("只列出了一部分")), "详情：截断时写一句", text);
        check(!text.contains(QStringLiteral("egress")), "详情：兜底不列内部字段 egress", text);
        check(!text.contains(QStringLiteral("autoReadNotice")) &&
                  !text.contains(QStringLiteral("approvalId")),
              "详情：兜底不列 autoReadNotice 与 approvalId", text);
    }
    // 实例清单：一行一个实例，名称 · 游戏版本 · 加载器。
    {
        const QJsonObject data{
            {QStringLiteral("count"), 1},
            {QStringLiteral("instances"),
             QJsonArray{QJsonObject{{QStringLiteral("id"), QStringLiteral("atm10")},
                                    {QStringLiteral("name"), QStringLiteral("ATM10")},
                                    {QStringLiteral("minecraftVersion"), QStringLiteral("1.21.1")},
                                    {QStringLiteral("loader"),
                                     QJsonObject{{QStringLiteral("type"), QStringLiteral("NeoForge")},
                                                 {QStringLiteral("version"),
                                                  QStringLiteral("21.1.80")}}}}}}};
        const QString text = AgentToolDetailText::format(QStringLiteral("play.instances"), data);
        check(text == QStringLiteral("ATM10 · 1.21.1 · NeoForge 21.1.80"),
              "详情：实例一行写完名称、版本与加载器", text);
        check(!text.contains(QStringLiteral("count")), "详情：专门的摘要不列 count", text);
    }
    // 版本号一串：返回的版本号全用顿号连起来，再写共几个。
    {
        QJsonArray versions;
        for (int i = 0; i < 12; ++i) {
            versions.append(QJsonObject{{QStringLiteral("id"), QStringLiteral("1.21.%1").arg(i)},
                                        {QStringLiteral("type"), QStringLiteral("release")}});
        }
        const QString text = AgentToolDetailText::format(
            QStringLiteral("play.gameVersions"), QJsonObject{{QStringLiteral("versions"), versions}});
        check(text.startsWith(QStringLiteral("1.21.0、1.21.1、")) &&
                  text.endsWith(QStringLiteral("共 12 个")),
              "详情：版本号串开头与末尾照旧", text);
        check(text.contains(QStringLiteral("1.21.11")) && text.count(QStringLiteral("、")) == 11,
              "★ 详情：12 个版本号全列出来，不截断到 10 个（N2）", text);
    }
    // 还在跑的那张卡：数据是参数不是结果，兜底照旧给「键：值」，不会拼出半句摘要。
    {
        const QString text = AgentToolDetailText::format(
            QStringLiteral("play.install"),
            QJsonObject{{QStringLiteral("source"), QStringLiteral("curseforge")},
                        {QStringLiteral("projectId"), QStringLiteral("atm10")}});
        check(text.contains(QStringLiteral("来源：curseforge")) &&
                  !text.contains(QStringLiteral("任务已排队")),
              "详情：参数形态走兜底，不冒充结果摘要", text);
    }
    // 安装/启动的结果：一行说完。
    check(AgentToolDetailText::format(QStringLiteral("play.install"),
                                      QJsonObject{{QStringLiteral("instanceName"),
                                                   QStringLiteral("ATM10")}}) ==
              QStringLiteral("ATM10 · 任务已排队"),
          "详情：安装结果一行写完");
    check(AgentToolDetailText::format(QStringLiteral("play.launch"),
                                      QJsonObject{{QStringLiteral("instanceId"),
                                                   QStringLiteral("atm10")}}) ==
              QStringLiteral("atm10 · 已开始启动"),
          "详情：启动结果一行写完");
    // #563 N8：用户点「取消」的卡写「已取消」，不当失败，卡上不出现分类字段名。
    {
        const QJsonObject annotated{{QStringLiteral("denied"), true},
                                    {QStringLiteral("errorCode"), QStringLiteral("permission_denied")},
                                    {QStringLiteral("retryable"), false},
                                    {QStringLiteral("maxRetries"), 0},
                                    {QStringLiteral("needsEvidence"), false},
                                    {QStringLiteral("needsApproval"), true},
                                    {QStringLiteral("terminal"), false}};
        const AgentToolDetailText::CardText cancelled = AgentToolDetailText::cardText(
            QStringLiteral("play.install"), false, Agent::ErrorKind::ApprovalDenied,
            QStringLiteral("用户拒绝了本次安装。"), annotated);
        check(cancelled.outcome == AgentToolDetailText::Outcome::Cancelled,
              "★ 取消：用户点「取消」判成已取消，不是失败（N8）");
        check(cancelled.summary == QStringLiteral("未做任何改动。"),
              "★ 取消：摘要固定一句，不用工具自己的「用户拒绝了…」", cancelled.summary);
        const QString shown = cancelled.summary + cancelled.detail;
        check(cancelled.detail.isEmpty() && !shown.contains(QStringLiteral("denied")) &&
                  !shown.contains(QStringLiteral("errorCode")) && !shown.contains(QStringLiteral("permission_denied")),
              "★ 取消：摘要和详情里没有 denied / errorCode / permission_denied", shown);
        // 规则拒绝（不是用户点的）：仍是失败，摘要是工具给的那句，详情不罗列分类字段。
        QJsonObject ruled = annotated;
        ruled.remove(QStringLiteral("denied"));
        const AgentToolDetailText::CardText blocked = AgentToolDetailText::cardText(
            QStringLiteral("settings.set"), false, Agent::ErrorKind::ToolError,
            QStringLiteral("修复事务进行中，不能直接修改原实例。请带 workspaceId 调用。"), ruled);
        check(blocked.outcome == AgentToolDetailText::Outcome::Failed &&
                  blocked.summary == QStringLiteral("修复事务进行中，不能直接修改原实例。请带 workspaceId 调用。"),
              "★ 规则拒绝：仍是失败，摘要是可读的一句话", blocked.summary);
        for (const char *field : {"errorCode", "permission_denied", "needsApproval", "maxRetries", "retryable",
                                  "needsEvidence", "terminal", "denied"}) {
            check(!blocked.detail.contains(QString::fromLatin1(field)),
                  QString::fromLatin1("★ 规则拒绝：详情里没有字段名 ") + QString::fromLatin1(field), blocked.detail);
        }
        // 成功的结果不受影响。
        const AgentToolDetailText::CardText ok = AgentToolDetailText::cardText(
            QStringLiteral("play.install"), true, Agent::ErrorKind::None, QStringLiteral("已排队"),
            QJsonObject{{QStringLiteral("instanceName"), QStringLiteral("ATM10")}});
        check(ok.outcome == AgentToolDetailText::Outcome::Done && ok.summary == QStringLiteral("已排队") &&
                  ok.detail == QStringLiteral("ATM10 · 任务已排队"),
              "取消：成功的结果照旧");
    }
    // R1：规则拒绝的卡片摘要是写给玩家的话，不带参数名；给模型的原句留在结果里不动。
    {
        const auto hasAsciiIdentifier = [](const QString &text) {
            // camelCase（workspaceId）、带点的工具名（repair.begin）、下划线名（permission_denied）。
            static const QRegularExpression identifier(
                QStringLiteral("[A-Za-z]+[A-Z][A-Za-z]*|[A-Za-z]+\\.[A-Za-z]+|[A-Za-z]+_[A-Za-z_]+"));
            return identifier.match(text).hasMatch();
        };
        // 事务进行中直接改原实例：模型那句带 workspaceId，卡上不能有。
        AgentApprovalPolicy::Context context;
        context.hasActiveTransaction = true;
        context.checkPreconditions = true;
        int blocked = 0;
        int modelSentenceWithIdentifier = 0;
        for (const char *tool : {"fs.write", "mods.setEnabled", "settings.set", "backup.restore",
                                 "instance.repairCore", "mods.installFix"}) {
            Agent::ToolCall call;
            call.name = QString::fromLatin1(tool);
            const AgentApprovalPolicy::Verdict verdict = AgentApprovalPolicy::decide(call, context);
            if (verdict.action != AgentApprovalPolicy::Action::Block) continue;
            ++blocked;
            if (hasAsciiIdentifier(verdict.reason)) ++modelSentenceWithIdentifier;
            QJsonObject data{{QStringLiteral("errorCode"), QStringLiteral("permission_denied")}};
            const QString shownHint = AgentApprovalPolicy::playerReason(verdict.reason);
            if (!shownHint.isEmpty()) data.insert(QStringLiteral("cardReason"), shownHint);
            const AgentToolDetailText::CardText text = AgentToolDetailText::cardText(
                QString::fromLatin1(tool), false, Agent::ErrorKind::ToolError, verdict.reason, data);
            check(!verdict.playerReason.isEmpty() && verdict.playerReason == shownHint,
                  QStringLiteral("★ 规则拒绝：%1 的玩家文案登记在策略里，一处说了算").arg(QString::fromLatin1(tool)),
                  verdict.playerReason);
            check(text.outcome == AgentToolDetailText::Outcome::Failed && text.summary == verdict.playerReason &&
                      !hasAsciiIdentifier(text.summary),
                  QStringLiteral("★ 规则拒绝：%1 的卡片摘要没有参数名等英文标识").arg(QString::fromLatin1(tool)),
                  text.summary);
            check(verdict.reason != verdict.playerReason && !verdict.reason.isEmpty(),
                  QStringLiteral("规则拒绝：%1 给模型的原句不动").arg(QString::fromLatin1(tool)), verdict.reason);
        }
        check(blocked >= 5 && modelSentenceWithIdentifier >= 3,
              "★ 规则拒绝：事务中直接改原实例的几个工具都被拒，且模型句里确有参数名（断言有对象）",
              QStringLiteral("blocked=%1 withIdentifier=%2").arg(blocked).arg(modelSentenceWithIdentifier));
        // 工作流前置：确有活动事务时缺 workspaceId（#500：没有事务也没有获批计划时不再硬拦）。
        AgentApprovalPolicy::Context wf;
        wf.workflowActive = true;
        wf.hasActiveTransaction = true;
        Agent::ToolCall write;
        write.name = QStringLiteral("fs.write");
        const AgentApprovalPolicy::Verdict missing = AgentApprovalPolicy::decide(write, wf);
        check(missing.action == AgentApprovalPolicy::Action::Block && missing.reason.contains(QStringLiteral("workspaceId")) &&
                  !hasAsciiIdentifier(missing.playerReason),
              "★ 规则拒绝：缺工作区的拒绝，模型句带参数名、玩家句没有", missing.playerReason);
        // R2：带系统错误原文的句子，卡片摘要只留冒号前的中文，完整原句仍给模型。
        {
            const QString system = QStringLiteral("Access is denied. (os error 5)");
            const QString message = QStringLiteral("无法创建临时文件：") + system;
            check(AgentApprovalPolicy::rememberSystemTextReason(message) == message,
                  "★ 系统原文：完整原句原样返回给模型");
            QJsonObject data{{QStringLiteral("errorCode"), QStringLiteral("permission_denied")}};
            data.insert(QStringLiteral("cardReason"), AgentApprovalPolicy::playerReason(message));
            const AgentToolDetailText::CardText text = AgentToolDetailText::cardText(
                QStringLiteral("fs.write"), false, Agent::ErrorKind::ToolError, message, data);
            check(text.summary == QStringLiteral("无法创建临时文件。") && !text.summary.contains(system) &&
                      !text.summary.contains(QStringLiteral("denied")) && !text.detail.contains(system),
                  "★ 系统原文：卡片摘要里不出现系统错误原文，只留「无法创建临时文件。」", text.summary);
            check(AgentApprovalPolicy::playerReason(QStringLiteral("写入失败，没有冒号的句子")).isEmpty(),
                  "系统原文：没有冒号的句子不登记");
            // 英文界面：系统句子没有全角冒号，按第一个半角冒号加空格截断，句末补半角句号。
            const QString english = QStringLiteral("Couldn't create the temp file: ") + system;
            check(AgentApprovalPolicy::rememberSystemTextReason(english) == english,
                  "★ 系统原文：英文句子同样把完整原句原样返回给模型");
            check(AgentApprovalPolicy::playerReason(english) ==
                      QStringLiteral("Couldn't create the temp file."),
                  "★ 系统原文：英文句子按第一个半角冒号截断，句末补半角句号",
                  AgentApprovalPolicy::playerReason(english));
        }
        // #294-6：未知工具的详情里不许露出 `rejectedBy：executionController` 这类记账字段。
        {
            const AgentToolDetailText::CardText unknown = AgentToolDetailText::cardText(
                QStringLiteral("command.run"), false, Agent::ErrorKind::ToolError,
                QStringLiteral("未知工具：command.run。"),
                QJsonObject{{QStringLiteral("rejectedBy"), QStringLiteral("executionController")},
                            {QStringLiteral("hint"), QStringLiteral("换一条路。")},
                            {QStringLiteral("hardFailure"), false},
                            {QStringLiteral("errorCode"), QStringLiteral("unsupported_operation")},
                            {QStringLiteral("cardReason"), QStringLiteral("当前会话没有该工具，已跳过。")}});
            check(unknown.summary == QStringLiteral("当前会话没有该工具，已跳过。") &&
                      !unknown.detail.contains(QStringLiteral("executionController")) &&
                      !unknown.detail.contains(QStringLiteral("rejectedBy")) &&
                      !unknown.detail.contains(QStringLiteral("换一条路")),
                  "#294-6 未知工具：卡上不露 rejectedBy / hint 这些给模型的字段",
                  unknown.summary + QLatin1Char('/') + unknown.detail);
        }
        // 没带 cardReason 的失败仍用工具的摘要（兼容旧会话）。
        const AgentToolDetailText::CardText legacy = AgentToolDetailText::cardText(
            QStringLiteral("fs.write"), false, Agent::ErrorKind::ToolError, QStringLiteral("无法读取文件。"),
            QJsonObject{});
        check(legacy.summary == QStringLiteral("无法读取文件。"), "规则拒绝：没有 cardReason 时沿用工具摘要");
    }
}
