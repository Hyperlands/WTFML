/**
 * @file AgentAnswerSteps.hpp
 * @brief 游戏内提问（#204）的答案切分：把模型写的 Markdown 切成「结论 + 分步 + 来源」。
 *
 * 纯函数，不碰界面、不碰网络：输入是**目前收到的** Markdown（可能还在流式输出），输出是
 * `AgentAnswer`。界面按步显示，所以第 1 步写完就该能显示：后面的 `###` 出现、或流结束了，
 * 前一步才算 `complete`；最后一步只有 `finished` 为真时才算 `complete`。
 *
 * 格式（`assets/agent/skills/in-game.md` 与任务书的「做法」一节）：
 * - 第一个 `###` 之前是结论（`summary`）；
 * - 每步一个 `### 标题` 小节，正文到下一个 `###` 为止；
 * - 单独一行的 `[[recipe:物品ID]]` 是合成表标记，正文里去掉、ID 按出现顺序进 `recipeIds`；
 * - 单独一行的 `[[image:编号]]` 是图片标记（编号 6 位十六进制），正文里去掉；一步只认第一张，
 *   多写的那几行也不显示，编号进 `imageId`；第一个 `###` 之前出现的并进第 1 步；
 * - 最后一行 `来源：…`（英文答案是 `Source: …`）进 `source`，正文里同样去掉；
 *   从末尾往前先跳过空行和只有链接的行（裸网址、`<网址>`、`[文字](网址)`），碰到标签行
 *   它们一并当来源的一部分；标签后面是空的就用各条链接的文字拼（中文标签用「、」，
 *   英文标签用 `, `），一条文字也没有就没有来源行；没碰到标签行时这些行留作正文。
 *   来源行里只留名字：`[文字](网址)` 只留文字，裸网址去掉，多出来的分隔符与括号收拾掉；
 * - 没有 `###` 时整段作一步（标题空），`summary` 取整段的第一行。
 *
 * 围栏代码块（```` ``` ```` 起头的那几行）里的 `###`、`[[recipe:…]]` 与 `[[image:…]]` 都**不算**标记。
 * 只有 `###`、标题还没写出来的那一行也不算标题（流式输出里会有一帧正好停在这里）。
 *
 * 结论（`summary`）与每一步的标题（`title`）按**纯文字**画，所以这两处去掉行内 Markdown 记号
 * （反引号、`**`、`*`，`[文字](网址)` 只留文字），括号里只有物品编号（`命名空间:路径`，全角、
 * 半角括号都算）时连括号一起去掉；不在括号里的编号只去反引号。标题开头的步骤序号
 * （`第 1 步：`、`第一步、`、`步骤 1：`、`Step 1:`、`Step 1 -` 这几类，后面要有分隔符或空格；
 * 去掉后没字了就保留原样）也去掉：卡片自己有页码。正文（`body`）原样留着，
 * 界面那边按 Markdown 渲染。
 */

#pragma once

#include <QList>
#include <QString>
#include <QStringList>

/// 一步（一张卡片）。
struct AgentAnswerStep {
    QString title;         ///< `###` 那一行去掉标记之后的内容（纯文字，见文件头）；没有标题的一步是空串
    QString body;          ///< 这一步的正文（不含标题行、合成表标记行、图片标记行与来源行）
    QStringList recipeIds; ///< 这一步里单独成行的 `[[recipe:物品ID]]`，按出现顺序
    QString imageId;       ///< 这一步里第一张 `[[image:编号]]` 的编号；没有是空串
    bool complete = false; ///< 后面还有没有内容没见过（`false` = 还在流式写这一步）
};

/// 一整份答案。
struct AgentAnswer {
    /// 结论：第一个 `###` 之前的正文（通常是「第一行一句结论」那一行）；文字里连一个 `###`
    /// 都没有时取整段的第一行（那时整段就是那一步）；没有就空串。纯文字（见文件头），
    /// 界面上不再处理 Markdown。
    QString summary;
    QList<AgentAnswerStep> steps;  ///< 按出现顺序；没有内容时是空表
    QString source;                ///< 最后一行来源（去掉 `来源：` / `Source:` 标签）；没有就空串
};

class AgentAnswerSteps {
public:
    /// 切分 @p markdown。@p finished 为真 = 模型这一轮已经写完（最后一步随之 `complete`）。
    static AgentAnswer split(const QString &markdown, bool finished);
};
