/**
 * @file AgentSessionLog.hpp
 * @brief 按会话落盘的智能体日志：`agent/logs/<sessionId>.log`，文件名与会话文件同名。
 *
 * 【为什么按会话分文件】
 *
 * 诊断一次对话时手上只有 `sessions/<uuid>.json`，而 `agent/logs/` 过去是空的：出了
 * "工具卡住""Auto-safe 没生效""tool_call_id 对不上"这类问题时，只能看会话正文里剩下的
 * 结果，看不到**过程中的决定**（哪次审批被谁点掉、Auto-safe 判了 allow 还是 require、
 * 工具发出去多久回来、服务端报了哪条错）。
 *
 * 文件名直接取会话 id，所以 `sessions/4942bb99-….json` ↔ `logs/4942bb99-….log` 一对，
 * 不用再猜。
 *
 * 【写什么】
 *
 * 一行一条：`时间 类别 内容`。类别是固定几个词（session / send / tool / approval /
 * autosafe / plan / transaction / api / error），方便 grep。内容过 `AgentRedaction`，
 * 不写凭据；不写本机绝对路径以外的东西（路径本身就是诊断需要的，保留）。
 *
 * 加密会话例外：用户消息、会话标题（取自首条消息）、工具参数与结果摘要只写
 * `sha256:` 指纹，原文一个字节都不落（见 `protectSensitiveText`）。类别、工具名、
 * 计数、审批 id、耗时这些诊断骨架照旧是明文 —— 它们不是用户写的正文。
 *
 * 【上限】
 *
 * 单个会话日志超过 8 MB 就整体轮转成 `<sessionId>.log.1`（只留一份旧档，再超就覆盖）。
 * 这样长会话也不会把盘写满。
 */

#pragma once

#include <QString>

namespace Agent { struct RequestUsage; }

namespace AgentSessionLog {

/// 这个会话的日志路径。
QString pathFor(const QString &sessionId);
/// 只删除指定目录中本会话的当前日志和上一份轮转日志，与追加写共用锁。
bool clearFiles(const QString &directory, const QString &sessionId);

/// 追加一条。@p category 用固定几个词（session/send/tool/approval/autosafe/plan/
/// transaction/api/error）；@p text 里的换行会被压成 ` ⏎ `，保证"一行一条"。
void append(const QString &sessionId, const QString &category, const QString &text);

/// 追加 `request-usage` 类别的一行 JSON。入盘字段仅含模型 ID、哈希、计数和耗时。
void appendRequestUsage(const QString &sessionId, const Agent::RequestUsage &record);

/// 会话第一次写日志时打一行头（id / skill / 模型 / 运行时版本）。重复调用无副作用
/// （只在文件为空时写）。
void begin(const QString &sessionId, const QString &skillId, const QString &model);

/// 加密会话的日志只留文本指纹，不落工具参数/结果原文。
///
/// 未加密会话原样返回（保持现有诊断信息）；加密会话返回 `sha256:<前 16 字节>`。
QString protectSensitiveText(const QString &text, bool encrypted);

/// 单个文件的轮转阈值（字节）。验证工程读它，别在测试里写死。
qint64 rotateBytes();

}  // namespace AgentSessionLog
