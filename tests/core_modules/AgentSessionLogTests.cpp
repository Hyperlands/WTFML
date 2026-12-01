/**
 * @file AgentSessionLogTests.cpp
 * @brief 会话日志：文件名 = 会话 id、一行一条、凭据被遮挡、超阈值轮转。
 */

#include "Support.hpp"

#include "agent/AgentPaths.hpp"
#include "agent/AgentSessionLog.hpp"
#include "agent/AgentTypes.hpp"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>

namespace {

QString readAll(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? QString::fromUtf8(file.readAll()) : QString();
}

}  // namespace

void runAgentSessionLogTests() {
    const QString sessionId = QStringLiteral("11111111-2222-3333-4444-555555555555");

    // 路径：`agent/logs/<sessionId>.log`，和 `sessions/<sessionId>.json` 同名。
    const QString path = AgentSessionLog::pathFor(sessionId);
    check(path == AgentPaths::logsDir() + QLatin1Char('/') + sessionId + QStringLiteral(".log"),
          "会话日志：路径是 logs/<会话 id>.log", path);
    // 不安全 id 直接不写（它同时是文件名）。
    check(AgentSessionLog::pathFor(QStringLiteral("../evil")).isEmpty(),
          "会话日志：非法 id 不给路径");

    QFile::remove(path);
    QFile::remove(path + QStringLiteral(".1"));

    AgentSessionLog::begin(sessionId, QStringLiteral("crash-rescue"), QStringLiteral("m"));
    QString text = readAll(path);
    check(text.contains(QStringLiteral("start id=")) &&
              text.contains(sessionId) && text.contains(QStringLiteral("crash-rescue")),
          "会话日志：begin 写了带会话 id 的头", text.left(120));

    // 多行压成一行，保证"一行一条"。
    AgentSessionLog::append(sessionId, QStringLiteral("tool"),
                            QStringLiteral("第一行\n第二行\r\n第三行"));
    text = readAll(path);
    const QStringList lines = text.split(QLatin1Char('\n'), Qt::SkipEmptyParts);
    bool sawFlattened = false;
    for (const QString &line : lines) {
        if (line.contains(QStringLiteral("第一行")) && line.contains(QStringLiteral("第三行")) &&
            line.contains(QStringLiteral("⏎"))) {
            sawFlattened = true;
        }
    }
    check(sawFlattened, "会话日志：多行压成一行（带 ⏎ 标记）");

    // 凭据遮挡：token 不进日志。
    AgentSessionLog::append(sessionId, QStringLiteral("api"),
                            QStringLiteral("Authorization: Bearer sk-abcdefghijklmnopqrstuvwxyz012345"));
    text = readAll(path);
    check(!text.contains(QStringLiteral("sk-abcdefghijklmnopqrstuvwxyz012345")),
          "会话日志：凭据被遮挡", text.right(160));

    const Agent::RequestUsage request{QStringLiteral("r1"),
        QStringLiteral("model\nAuthorization: Bearer sk-abcdefghijklmnopqrstuvwxyz012345"),
        QStringLiteral("compaction"),
        QStringLiteral("system-hash"), QStringLiteral("schema-hash"), QStringLiteral("order-hash"),
        3, Agent::Usage{-1, 0, false, 0, -1}, 20};
    AgentSessionLog::appendRequestUsage(sessionId, request);
    const auto records = readAll(path).split(QLatin1Char('\n'), Qt::SkipEmptyParts);
    const QString usageLine = records.constLast();
    const QString marker = QStringLiteral(" request-usage ");
    const auto usage = QJsonDocument::fromJson(usageLine.section(marker, 1).toUtf8()).object();
    check(usage.value(QStringLiteral("schema")).toInt() == 1 &&
              usage.value(QStringLiteral("requestId")).toString() == request.requestId &&
              usage.value(QStringLiteral("systemPromptHash")).toString() == request.systemPromptHash &&
              usage.value(QStringLiteral("toolsSchemaHash")).toString() == request.toolsSchemaHash &&
              usage.value(QStringLiteral("toolsOrderHash")).toString() == request.toolsOrderHash &&
              usage.value(QStringLiteral("messageCount")).toInt() == 3 &&
              usage.value(QStringLiteral("promptTokens")).toInt() == -1 &&
              usage.value(QStringLiteral("completionTokens")).toInt(-1) == 0 &&
              usage.value(QStringLiteral("cacheHitTokens")).toInt(-1) == 0 &&
              usage.value(QStringLiteral("cacheMissTokens")).toInt() == -1 &&
              usage.value(QStringLiteral("durationMs")).toInt() == 20 &&
              usage.value(QStringLiteral("purpose")).toString() == QStringLiteral("compaction") &&
              !usageLine.contains(QStringLiteral("sk-abcdefghijklmnopqrstuvwxyz012345")),
          "会话用量：一行 JSON 区分零值和未知，保留哈希并遮挡凭据");
    auto withUrl = request;
    withUrl.model = QStringLiteral("https://account:fixture-password@gateway.example/model");
    AgentSessionLog::appendRequestUsage(sessionId, withUrl);
    const QString urlLine = readAll(path).split(QLatin1Char('\n'), Qt::SkipEmptyParts).constLast();
    const QJsonObject urlUsage = QJsonDocument::fromJson(urlLine.section(marker, 1).toUtf8()).object();
    check(urlUsage.contains(QStringLiteral("model")) &&
              urlUsage.value(QStringLiteral("model")).toString().isEmpty(),
          "会话用量：误填为地址的模型 ID 不写入日志");
    // 加密会话：工具参数和结果摘要只留指纹，不写原文。
    {
        const QString secret = QStringLiteral(
            R"({"path":"C:/Users/alice/秘密/存档.zip","query":"private search"})");
        const QString masked = AgentSessionLog::protectSensitiveText(secret, true);
        check(masked.startsWith(QStringLiteral("sha256:")) && !masked.contains(secret) &&
                  !masked.contains(QStringLiteral("alice")) &&
                  !masked.contains(QStringLiteral("秘密")),
              "会话日志：加密会话的工具文本只落 sha256 指纹", masked);
        check(AgentSessionLog::protectSensitiveText(secret, false) == secret,
              "会话日志：未加密会话仍保留原文");
    }

    // 超阈值轮转：造一个超过阈值的文件，再写一条。
    {
        QFile big(path);
        check(big.open(QIODevice::WriteOnly | QIODevice::Truncate), "会话日志：夹具打开大文件");
        QByteArray filler(int(AgentSessionLog::rotateBytes()) + 64, 'x');
        big.write(filler);
        big.close();
    }
    AgentSessionLog::append(sessionId, QStringLiteral("session"), QStringLiteral("滚动之后"));
    check(QFileInfo::exists(path + QStringLiteral(".1")),
          "会话日志：超过阈值后旧档改名成 .1");
    check(readAll(path).contains(QStringLiteral("滚动之后")),
          "会话日志：轮转后新内容写进新文件");

    QFile::remove(path);
    QFile::remove(path + QStringLiteral(".1"));
}
