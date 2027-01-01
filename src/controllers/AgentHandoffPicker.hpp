/**
 * @file AgentHandoffPicker.hpp
 * @brief 「使用智能体询问」的二级弹窗：使用已有对话或新建对话。
 *
 * 崩溃卡片和任务中心详情页上那一颗「使用智能体询问」按下去之后先摆这一张：上面一句
 * 「使用已有对话或新建对话」，中间是能续接的对话（每行左对齐省略的标题、右对齐省略的
 * 绑定实例名），下面左「新建对话」右「取消」。
 *
 * - 点一行 = 把这次崩溃交给那条对话；
 * - 「新建对话」= 原来的默认路径（另起一条崩溃急救会话）；
 * - 「取消」/ Esc = 回到上一级弹窗（调用方拿到 false 自己决定怎么回去）。
 *
 * 列表由调用方给（`AgentController::handoffConversations()`），这里只管摆和收结果。
 */

#pragma once

#include <QList>
#include <QString>

class OverlayHost;

namespace AgentHandoffPicker {

/// 列表里的一行：一条能续接的对话。
struct Conversation {
    QString id;
    QString title;         ///< 对话标题（没起名的由调用方写成「新对话」）。
    QString instanceName;  ///< 绑定的实例名；空串 = 没绑实例。
};

/// 摆出这张二级弹窗并等用户选完。
/// @param sessionIdOut 选中的对话 id；空串 = 用户按了「新建对话」。
/// @return false = 用户按了「取消」、把卡关掉了、或者这张卡摆不出来 —— 调用方回到上一级弹窗。
bool ask(OverlayHost *overlay, const QList<Conversation> &conversations, QString *sessionIdOut);

// ---------- objectName（验证工程靠它们认控件、量几何） ----------

/// 中间那张对话列表。
QString listName();
/// 第 @p row 行那个行控件（标题 + 实例名两格）。
QString rowName(int row);
/// 第 @p row 行左边那格（省略的对话标题）。
QString titleName(int row);
/// 第 @p row 行右边那格（省略的绑定实例名）。
QString instanceName(int row);
/// 按钮行左边那颗「新建对话」。
QString newConversationButtonName();

}  // namespace AgentHandoffPicker
