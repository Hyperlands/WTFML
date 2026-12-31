/**
 * @file AgentGameAnswerStepsTests.cpp
 * @brief 游戏内提问（#204）的答案切分：流式半截、无标题、代码块、合成表标记、来源行。
 */

#include "Support.hpp"

#include "agent/AgentAnswerSteps.hpp"

namespace {

/// 一屏里那几步的标题，方便断言失败时看是哪一步。
QString titlesOf(const AgentAnswer &answer) {
    QStringList titles;
    for (const AgentAnswerStep &step : answer.steps) titles.append(step.title);
    return titles.join(QLatin1Char('|'));
}

}  // namespace

void runAgentGameAnswerStepsTests() {
    section("game answer steps: 流式半截、无标题、代码块、合成表、来源行");
    {
        // ---- 流式半截：后面的 `###` 出现了，前一步才算写完 ----
        const QString streaming =
            QStringLiteral("信标放在水下就能给周围加状态。\n\n"
                           "### 先做三个信标玻璃\n"
                           "挖三个玻璃，摆成一行放在水里。\n");
        const AgentAnswer partial = AgentAnswerSteps::split(streaming, /*finished=*/false);
        check(partial.summary == QStringLiteral("信标放在水下就能给周围加状态。"),
              "切分：结论是第一行", partial.summary);
        check(partial.steps.size() == 1 && partial.steps.at(0).title == QStringLiteral("先做三个信标玻璃"),
              "切分：一个 `###` 就是一步", titlesOf(partial));
        check(!partial.steps.at(0).complete, "切分：还在流式写这一步时 complete 是假");
        check(partial.steps.at(0).body == QStringLiteral("挖三个玻璃，摆成一行放在水里。"),
              "切分：一步的正文不含标题行", partial.steps.at(0).body);

        const QString twoSteps = streaming + QStringLiteral(
                                    "\n### 再摆成 T 形\n把玻璃按 T 形摆好。\n");
        const AgentAnswer halfway = AgentAnswerSteps::split(twoSteps, /*finished=*/false);
        check(halfway.steps.size() == 2 && halfway.steps.at(0).complete &&
                  !halfway.steps.at(1).complete,
              "切分：第 2 个标题一出现，第 1 步就算写完（第 1 步能先显示）",
              titlesOf(halfway));

        const AgentAnswer done = AgentAnswerSteps::split(twoSteps, /*finished=*/true);
        check(done.steps.size() == 2 && done.steps.at(1).complete,
              "切分：流结束时最后一步才 complete");

        // ---- 没有 `###`：整段作一步 ----
        const AgentAnswer single =
            AgentAnswerSteps::split(QStringLiteral("信标要放在水里才发光。\n"), /*finished=*/true);
        check(single.steps.size() == 1 && single.steps.at(0).title.isEmpty() &&
                  single.steps.at(0).complete,
              "切分：没有 `###` 时整段作一步", titlesOf(single));
        check(single.summary == QStringLiteral("信标要放在水里才发光。") &&
                  single.steps.at(0).body == QStringLiteral("信标要放在水里才发光。"),
              "切分：一句话答完时结论取第一行、正文就是整段", single.steps.at(0).body);
        const AgentAnswer unfinishedSingle =
            AgentAnswerSteps::split(QStringLiteral("信标要放在水里才发光。\n"), /*finished=*/false);
        check(!unfinishedSingle.steps.at(0).complete, "切分：整段那一步也跟着流结束才 complete");

        // ---- 代码块里的 `###` 不算标题 ----
        const QString fenced = QStringLiteral(
            "做法如下。\n\n"
            "### 一条命令\n"
            "复制这一段：\n"
            "```\n"
            "### 这不是标题\n"
            "say hi\n"
            "```\n"
            "### 第二条\n"
            "再试一次。\n");
        const AgentAnswer fencedAnswer = AgentAnswerSteps::split(fenced, /*finished=*/true);
        check(fencedAnswer.steps.size() == 2 &&
                  fencedAnswer.steps.at(0).title == QStringLiteral("一条命令") &&
                  fencedAnswer.steps.at(1).title == QStringLiteral("第二条"),
              "切分：围栏代码块里的 `###` 不算标题", titlesOf(fencedAnswer));
        check(fencedAnswer.steps.at(0).body.contains(QStringLiteral("### 这不是标题")) &&
                  fencedAnswer.steps.at(0).body.contains(QStringLiteral("say hi")),
              "切分：代码块原样留在这一段的正文里", fencedAnswer.steps.at(0).body);

        // ---- 合成表标记：单独一行，正文里去掉 ----
        const QString withRecipe = QStringLiteral(
            "做法是这样。\n\n"
            "### 摆三格玻璃\n"
            "玻璃横着摆。\n"
            "[[recipe:minecraft:beacon]]\n"
            "中间放星。\n"
            "### 最后\n"
            "看合成表。\n"
            "[[recipe:minecraft:glass]]\n"
            "[[recipe:minecraft:nether_star]]\n");
        const AgentAnswer recipeAnswer = AgentAnswerSteps::split(withRecipe, /*finished=*/true);
        check(recipeAnswer.steps.size() == 2, "切分：带合成表的两步", titlesOf(recipeAnswer));
        if (recipeAnswer.steps.size() == 2) {
            const AgentAnswerStep &first = recipeAnswer.steps.at(0);
            check(first.recipeIds == QStringList{QStringLiteral("minecraft:beacon")},
                  "切分：合成表标记进 recipeIds（ID 里的冒号保留）",
                  first.recipeIds.join(QLatin1Char(',')));
            check(!first.body.contains(QStringLiteral("[[recipe:")) &&
                      first.body.contains(QStringLiteral("中间放星。")),
                  "切分：合成表标记那一行不进正文", first.body);
            check(recipeAnswer.steps.at(1).recipeIds ==
                      QStringList({QStringLiteral("minecraft:glass"),
                                   QStringLiteral("minecraft:nether_star")}),
                  "切分：一步里的多个标记按出现顺序",
                  recipeAnswer.steps.at(1).recipeIds.join(QLatin1Char(',')));
        }
        // 第一个 `###` 之前出现的合成表标记并进第一步，不丢。
        const AgentAnswer introRecipe = AgentAnswerSteps::split(
            QStringLiteral("看合成表：\n[[recipe:minecraft:beacon]]\n\n"
                           "### 第一步\n摆玻璃。\n[[recipe:minecraft:glass]]\n"),
            /*finished=*/true);
        check(introRecipe.steps.size() == 1 &&
                  introRecipe.steps.at(0).recipeIds ==
                      QStringList({QStringLiteral("minecraft:beacon"),
                                   QStringLiteral("minecraft:glass")}),
              "切分：第一个 `###` 之前的合成表标记并进第一步",
              introRecipe.steps.isEmpty() ? QString()
                                          : introRecipe.steps.at(0).recipeIds.join(QLatin1Char(',')));

        // 代码块里的标记也不算。
        const AgentAnswer fencedRecipe = AgentAnswerSteps::split(
            QStringLiteral("看这里：\n```\n[[recipe:minecraft:beacon]]\n```\n"), /*finished=*/true);
        check(fencedRecipe.steps.size() == 1 && fencedRecipe.steps.at(0).recipeIds.isEmpty() &&
                  fencedRecipe.steps.at(0).body.contains(QStringLiteral("[[recipe:")),
              "切分：代码块里的合成表标记不算标记");

        // ---- 图片标记：单独一行，正文里去掉；一步只认第一张，和合成表标记同一步时两个都在 ----
        {
            const QString withImage = QStringLiteral(
                "做法是这样。\n\n"
                "### 摆三格玻璃\n"
                "玻璃横着摆。\n"
                "[[image:a3f9c2]]\n"
                "中间放星。\n"
                "[[recipe:minecraft:beacon]]\n"
                "### 最后\n"
                "看这里。\n"
                "[[image:77d01e]]\n"
                "[[image:ffff00]]\n");
            const AgentAnswer imageAnswer = AgentAnswerSteps::split(withImage, /*finished=*/true);
            check(imageAnswer.steps.size() == 2, "切分：带图片的两步", titlesOf(imageAnswer));
            if (imageAnswer.steps.size() == 2) {
                const AgentAnswerStep &first = imageAnswer.steps.at(0);
                check(first.imageId == QStringLiteral("a3f9c2"),
                      "切分：单独一行的 [[image:编号]] 进 imageId", first.imageId);
                check(!first.body.contains(QStringLiteral("[[image:")) &&
                          first.body.contains(QStringLiteral("中间放星。")),
                      "切分：图片标记那一行不进正文", first.body);
                check(first.recipeIds == QStringList{QStringLiteral("minecraft:beacon")} &&
                          first.imageId == QStringLiteral("a3f9c2"),
                      "切分：同一步里的合成表标记与图片标记两个都在",
                      first.recipeIds.join(QLatin1Char(',')) + QLatin1Char('|') + first.imageId);
                const AgentAnswerStep &second = imageAnswer.steps.at(1);
                check(second.imageId == QStringLiteral("77d01e"),
                      "切分：一步写了两张只留第一张", second.imageId);
                check(!second.body.contains(QStringLiteral("[[image:")) &&
                          second.body == QStringLiteral("看这里。"),
                      "切分：多写的那张图片标记行也不进正文", second.body);
            }

            // 写在行内不算，那一行留作正文。
            const AgentAnswer inlineImage = AgentAnswerSteps::split(
                QStringLiteral("做法。\n\n### 一步\n图在这里 [[image:a3f9c2]] 不算。\n"),
                /*finished=*/true);
            check(inlineImage.steps.size() == 1 && inlineImage.steps.at(0).imageId.isEmpty() &&
                      inlineImage.steps.at(0).body.contains(QStringLiteral("[[image:a3f9c2]]")),
                  "切分：写在行内的图片标记不算，原样留在正文里",
                  inlineImage.steps.isEmpty() ? QString() : inlineImage.steps.at(0).body);

            // 代码块里的不算。
            const AgentAnswer fencedImage = AgentAnswerSteps::split(
                QStringLiteral("看这里：\n```\n[[image:a3f9c2]]\n```\n"), /*finished=*/true);
            check(fencedImage.steps.size() == 1 && fencedImage.steps.at(0).imageId.isEmpty() &&
                      fencedImage.steps.at(0).body.contains(QStringLiteral("[[image:")),
                  "切分：代码块里的图片标记不算");

            // 流式写到半截（还没写出闭合的 ]]）：这一帧不算，图片不闪出来。
            const AgentAnswer halfImage = AgentAnswerSteps::split(
                QStringLiteral("做法。\n\n### 一步\n做。\n[[image:a3f9"), /*finished=*/false);
            check(halfImage.steps.size() == 1 && halfImage.steps.at(0).imageId.isEmpty() &&
                      halfImage.steps.at(0).body.contains(QStringLiteral("[[image:a3f9")),
                  "切分：流式半截的图片标记不算，不会闪出图片",
                  halfImage.steps.isEmpty() ? QString() : halfImage.steps.at(0).imageId);

            // 编号必须正好 6 位十六进制，别的都不认。
            const AgentAnswer badId = AgentAnswerSteps::split(
                QStringLiteral("做法。\n\n### 一步\n做。\n[[image:abc12]]\n[[image:zzzzzz]]\n"),
                /*finished=*/true);
            check(badId.steps.size() == 1 && badId.steps.at(0).imageId.isEmpty() &&
                      badId.steps.at(0).body.contains(QStringLiteral("[[image:abc12]]")) &&
                      badId.steps.at(0).body.contains(QStringLiteral("[[image:zzzzzz]]")),
                  "切分：不是 6 位十六进制的编号不认，那一行留在正文里",
                  badId.steps.isEmpty() ? QString() : badId.steps.at(0).imageId);

            // 大写按小写存。
            const AgentAnswer upperImage = AgentAnswerSteps::split(
                QStringLiteral("做法。\n\n### 一步\n做。\n[[image:A3F9C2]]\n"), /*finished=*/true);
            check(upperImage.steps.size() == 1 &&
                      upperImage.steps.at(0).imageId == QStringLiteral("a3f9c2"),
                  "切分：编号大写也认，存成小写",
                  upperImage.steps.isEmpty() ? QString() : upperImage.steps.at(0).imageId);

            // 第一个 `###` 之前出现的并进第 1 步（文档里更靠前，算第一张）。
            const AgentAnswer introImage = AgentAnswerSteps::split(
                QStringLiteral("看图片：\n[[image:aaaaaa]]\n\n"
                               "### 第一步\n摆玻璃。\n[[image:bbbbbb]]\n"),
                /*finished=*/true);
            check(introImage.steps.size() == 1 &&
                      introImage.steps.at(0).imageId == QStringLiteral("aaaaaa") &&
                      introImage.steps.at(0).body == QStringLiteral("摆玻璃。"),
                  "切分：第一个 `###` 之前的图片标记并进第一步（只认第一张）",
                  introImage.steps.isEmpty() ? QString() : introImage.steps.at(0).imageId);

            // 没有 `###` 的一句话答案也能带图，标记行从正文去掉。
            const AgentAnswer singleImage = AgentAnswerSteps::split(
                QStringLiteral("一句话。\n[[image:a3f9c2]]\n"), /*finished=*/true);
            check(singleImage.steps.size() == 1 &&
                      singleImage.steps.at(0).imageId == QStringLiteral("a3f9c2") &&
                      singleImage.steps.at(0).body == QStringLiteral("一句话。") &&
                      singleImage.summary == QStringLiteral("一句话。"),
                  "切分：没有标题的一步也认图片标记，正文里去掉那一行",
                  singleImage.steps.isEmpty() ? QString() : singleImage.steps.at(0).body);

            // 只有图片标记的一步照样算一步，不能整步丢掉。
            const AgentAnswer imageOnly = AgentAnswerSteps::split(
                QStringLiteral("做法。\n\n### 只看图\n[[image:a3f9c2]]\n"), /*finished=*/true);
            check(imageOnly.steps.size() == 1 &&
                      imageOnly.steps.at(0).imageId == QStringLiteral("a3f9c2") &&
                      imageOnly.steps.at(0).body.isEmpty(),
                  "切分：只有图片标记的一步也有",
                  imageOnly.steps.isEmpty() ? QString() : imageOnly.steps.at(0).imageId);
        }

        // ---- 来源行：最后一行，正文里去掉 ----
        const QString withSource = QStringLiteral(
            "信标要放在水里。\n\n"
            "### 怎么做\n"
            "三格玻璃加一个下界之星。\n\n"
            "来源：游戏内数据（game.recipes）\n");
        const AgentAnswer sourced = AgentAnswerSteps::split(withSource, /*finished=*/true);
        check(sourced.source == QStringLiteral("游戏内数据（game.recipes）"),
              "切分：最后一行 `来源：…` 进 source", sourced.source);
        check(sourced.steps.size() == 1 &&
                  !sourced.steps.at(0).body.contains(QStringLiteral("来源：")) &&
                  sourced.steps.at(0).body == QStringLiteral("三格玻璃加一个下界之星。"),
              "切分：来源行不进正文", sourced.steps.at(0).body);
        check(sourced.summary == QStringLiteral("信标要放在水里。"), "切分：来源行不动结论",
              sourced.summary);

        const AgentAnswer english = AgentAnswerSteps::split(
            QStringLiteral("Beacons need water.\n\n### Make it\nGlass and a star.\n\nSource: the game\n"),
            /*finished=*/true);
        check(english.source == QStringLiteral("the game") && english.steps.size() == 1 &&
                  !english.steps.at(0).body.contains(QStringLiteral("Source:")),
              "切分：英文答案的 `Source: …` 同样认", english.source);

        // 最后一行不是来源行：没有 source，那一行就当正文。
        const AgentAnswer noSource = AgentAnswerSteps::split(
            QStringLiteral("信标要放在水里。\n\n### 怎么做\n来源要写全。\n"), /*finished=*/true);
        check(noSource.source.isEmpty() &&
                  noSource.steps.at(0).body.contains(QStringLiteral("来源要写全。")),
              "切分：最后一行不是来源行时不认来源", noSource.source);

        // ---- 来源行下面另起几行链接（模型常这么写）：那些行也算来源，不进正文 ----
        {
            // 标签后面已经有名字，后面跟着两行裸网址：网址行丢掉，来源就是那个名字。
            const AgentAnswer bareList = AgentAnswerSteps::split(
                QStringLiteral("信标要放在水里。\n\n### 怎么做\n三格玻璃。\n\n"
                               "来源：游戏内数据\n"
                               "https://minecraft.wiki/w/Beacon\n"
                               "https://zh.minecraft.wiki/w/信标\n"),
                /*finished=*/true);
            check(bareList.source == QStringLiteral("游戏内数据"),
                  "切分：标签行后面跟几行裸网址时，来源还是标签后面那个名字",
                  bareList.source);
            check(bareList.steps.size() == 1 &&
                      bareList.steps.at(0).body == QStringLiteral("三格玻璃。"),
                  "切分：标签行与它后面那几行网址都不进正文", bareList.steps.at(0).body);

            // 标签后面是空的、下面列着链接：来源用各条链接的文字拼（中文标签用「、」）。
            const AgentAnswer linkList = AgentAnswerSteps::split(
                QStringLiteral("信标要放在水里。\n\n### 怎么做\n三格玻璃。\n\n"
                               "来源：\n"
                               "- [MC百科](https://mcmod.cn/x)\n"
                               "- [Minecraft Wiki](https://minecraft.wiki/w/Beacon)\n"),
                /*finished=*/true);
            check(linkList.source == QStringLiteral("MC百科、Minecraft Wiki"),
                  "切分：标签是空的时用各条链接的文字拼来源（中文标签用「、」）", linkList.source);
            check(linkList.steps.size() == 1 &&
                      linkList.steps.at(0).body == QStringLiteral("三格玻璃。"),
                  "切分：那几行链接不进正文", linkList.steps.at(0).body);

            // 英文标签：分隔符是 `, `。
            const AgentAnswer englishList = AgentAnswerSteps::split(
                QStringLiteral("Beacons need water.\n\n### Make it\nGlass and a star.\n\n"
                               "Sources:\n"
                               "- [Minecraft Wiki](https://minecraft.wiki/w/Beacon)\n"
                               "- [MC百科](https://mcmod.cn/x)\n"),
                /*finished=*/true);
            check(englishList.source == QStringLiteral("Minecraft Wiki, MC百科"),
                  "切分：英文标签的链接文字用 `, ` 拼", englishList.source);

            // 标签是空的、下面只有裸网址：一条文字都没有 ⇒ 没有来源行（标签行照样不进正文）。
            const AgentAnswer emptyLabel = AgentAnswerSteps::split(
                QStringLiteral("信标要放在水里。\n\n### 怎么做\n三格玻璃。\n\n"
                               "来源：\n"
                               "https://minecraft.wiki/w/Beacon\n"),
                /*finished=*/true);
            check(emptyLabel.source.isEmpty(),
                  "★ 切分：标签是空的、又没有能当名字的链接 ⇒ 没有来源行", emptyLabel.source);
            check(emptyLabel.steps.size() == 1 &&
                      emptyLabel.steps.at(0).body == QStringLiteral("三格玻璃。"),
                  "切分：标签行与那行裸网址都不进正文", emptyLabel.steps.at(0).body);

            // 来源行里带链接：只留名字，网址（连它空出来的括号）都去掉。
            const AgentAnswer sourceWithLinks = AgentAnswerSteps::split(
                QStringLiteral("信标要放在水里。\n\n### 怎么做\n三格玻璃。\n\n"
                               "来源：[MC百科](https://mcmod.cn/x)、"
                               "Minecraft Wiki（https://minecraft.wiki/w/Beacon）\n"),
                /*finished=*/true);
            check(sourceWithLinks.source == QStringLiteral("MC百科、Minecraft Wiki"),
                  "★ 切分：来源行里的链接只留文字、裸网址去掉", sourceWithLinks.source);
            const AgentAnswer sourceWithBareTail = AgentAnswerSteps::split(
                QStringLiteral("信标要放在水里。\n\n### 怎么做\n三格玻璃。\n\n"
                               "来源：MC百科、https://mcmod.cn/x\n"),
                /*finished=*/true);
            check(sourceWithBareTail.source == QStringLiteral("MC百科"),
                  "切分：网址删掉后剩下的顿号也收拾掉", sourceWithBareTail.source);

            // 正文末尾有链接、但没有标签行：一行都不丢，照旧当正文。
            const AgentAnswer linkInBody = AgentAnswerSteps::split(
                QStringLiteral("信标要放在水里。\n\n### 怎么做\n三格玻璃。\n"
                               "https://minecraft.wiki/w/Beacon\n"),
                /*finished=*/true);
            check(linkInBody.source.isEmpty(),
                  "切分：末尾只有链接、没有标签行 ⇒ 不认来源", linkInBody.source);
            check(linkInBody.steps.size() == 1 &&
                      linkInBody.steps.at(0).body.contains(
                          QStringLiteral("https://minecraft.wiki/w/Beacon")),
                  "★ 切分：没有标签行时末尾那些链接行留在正文里（一行都不丢）",
                  linkInBody.steps.at(0).body);

            // 流式写到一半：链接列表还没写完，这一帧不认来源、半截那行照旧在正文里。
            const AgentAnswer halfSource = AgentAnswerSteps::split(
                QStringLiteral("信标要放在水里。\n\n### 怎么做\n三格玻璃。\n\n"
                               "来源：\n"
                               "- [MC百科](https://mcmod.cn/x)\n"
                               "- [Minecr"),
                /*finished=*/false);
            check(halfSource.source.isEmpty() && halfSource.steps.size() == 1 &&
                      !halfSource.steps.at(0).complete &&
                      halfSource.steps.at(0).body.contains(QStringLiteral("- [Minecr")),
                  "切分：流式写到一半时链接列表还没写完，这一帧不认来源",
                  halfSource.steps.at(0).body);
            const AgentAnswer finishedSource = AgentAnswerSteps::split(
                QStringLiteral("信标要放在水里。\n\n### 怎么做\n三格玻璃。\n\n"
                               "来源：\n"
                               "- [MC百科](https://mcmod.cn/x)\n"
                               "- [Minecraft Wiki](https://minecraft.wiki/w/Beacon)\n"),
                /*finished=*/false);
            check(finishedSource.source == QStringLiteral("MC百科、Minecraft Wiki") &&
                      finishedSource.steps.size() == 1 && !finishedSource.steps.at(0).complete,
                  "切分：流式期间链接列表写全了，来源照样认得出来",
                  finishedSource.source);
        }

        // ---- 结论与标题按纯文字画：行内记号、括号里的物品编号去掉，正文照旧（B1）----
        {
            const QString marked =
                QStringLiteral("**沉重核心**（`minecraft:heavy_core`）不会自然生成，"
                               "见[MC百科](https://mcmod.cn/x)。\n\n"
                               "### **先找**（`minecraft:heavy_core`）\n"
                               "正文里的 `minecraft:heavy_core` 与 **加粗** 照旧。\n");
            const AgentAnswer answer = AgentAnswerSteps::split(marked, /*finished=*/true);
            check(answer.summary == QStringLiteral("沉重核心不会自然生成，见MC百科。"),
                  "★ 结论：反引号、加粗与链接都去掉，括号里只有物品编号时连括号一起去掉",
                  answer.summary);
            check(answer.steps.size() == 1 && answer.steps.at(0).title == QStringLiteral("先找"),
                  "★ 标题：同一套去掉记号的规则", titlesOf(answer));
            check(answer.steps.size() == 1 &&
                      answer.steps.at(0).body ==
                          QStringLiteral("正文里的 `minecraft:heavy_core` 与 **加粗** 照旧。"),
                  "★ 正文不动（反引号与加粗留在正文里，界面那边按 Markdown 画）",
                  answer.steps.size() == 1 ? answer.steps.at(0).body : QString());

            // 半角括号与不带括号的编号；全角括号里的编号同样去掉。
            check(AgentAnswerSteps::split(QStringLiteral("末地城的(minecraft:heavy_core)箱子里有。\n"),
                                          /*finished=*/true)
                          .summary == QStringLiteral("末地城的箱子里有。"),
                  "结论：半角括号里只有物品编号时连括号一起去掉");
            check(AgentAnswerSteps::split(QStringLiteral("`minecraft:heavy_core` 只在末地城。\n"),
                                          /*finished=*/true)
                          .summary == QStringLiteral("minecraft:heavy_core 只在末地城。"),
                  "结论：不在括号里的编号只去反引号、编号本身留着");
            check(AgentAnswerSteps::split(QStringLiteral("玻璃（minecraft:glass）和信标"
                                                         "（minecraft:beacon）都要。\n"),
                                          /*finished=*/true)
                          .summary == QStringLiteral("玻璃和信标都要。"),
                  "结论：一行里两个编号括号一起去掉");

            // 正常的中文 / 英文括号不许误删（括号里没有物品编号）。
            const AgentAnswer beacon = AgentAnswerSteps::split(
                QStringLiteral("信标（Beacon）要放在水下。\n### 三格玻璃(Glass)\n摆成一排。\n"),
                /*finished=*/true);
            check(beacon.summary == QStringLiteral("信标（Beacon）要放在水下。"),
                  "★ 结论：括号里不是物品编号时原样留着", beacon.summary);
            check(beacon.steps.size() == 1 && beacon.steps.at(0).title == QStringLiteral("三格玻璃(Glass)"),
                  "★ 标题：半角括号里没有编号时原样留着", titlesOf(beacon));
            check(AgentAnswerSteps::split(QStringLiteral("来源见游戏内数据（game.recipes）。\n"),
                                          /*finished=*/true)
                          .summary == QStringLiteral("来源见游戏内数据（game.recipes）。"),
                  "结论：没有冒号的括号不当物品编号（`game.recipes` 那类括号留着）");

            // 斜体与链接只留文字。
            const AgentAnswer italic = AgentAnswerSteps::split(
                QStringLiteral("*别* 用[下界之星](https://minecraft.wiki/w/Nether_Star)合成信标。\n"),
                /*finished=*/true);
            check(italic.summary == QStringLiteral("别 用下界之星合成信标。"),
                  "结论：斜体与链接都只留文字", italic.summary);

            // 长得像编号但不是：比例与时刻必须原样留着（下界坐标就是这么写的）。
            const auto summaryOf = [](const QString &line) {
                return AgentAnswerSteps::split(line + QStringLiteral("\n"), /*finished=*/true).summary;
            };
            check(summaryOf(QStringLiteral("按坐标比例（1:8）换算主世界和下界。")) ==
                      QStringLiteral("按坐标比例（1:8）换算主世界和下界。"),
                  "★ 结论：（1:8）是坐标比例，不是物品编号 —— 原样留着",
                  summaryOf(QStringLiteral("按坐标比例（1:8）换算主世界和下界。")));
            check(summaryOf(QStringLiteral("每天(12:30)服务器重启一次。")) ==
                      QStringLiteral("每天(12:30)服务器重启一次。"),
                  "★ 结论：(12:30) 是时刻，不是物品编号 —— 原样留着",
                  summaryOf(QStringLiteral("每天(12:30)服务器重启一次。")));
            check(summaryOf(QStringLiteral("惩罚（xp:3）那种写法也不删。")) ==
                      QStringLiteral("惩罚（xp:3）那种写法也不删。"),
                  "★ 结论：（xp:3）的路径没有字母，不当物品编号（后边不是字母）",
                  summaryOf(QStringLiteral("惩罚（xp:3）那种写法也不删。")));

            // 括号里是网址：路径以 `/` 开头，不当物品编号删掉。
            const QString urlInParens = QStringLiteral("照着教程（https://example.com/a）做。");
            check(summaryOf(urlInParens) == urlInParens,
                  "★ 结论：括号里是网址时原样留着（路径不以 `/` 开头才算物品编号）",
                  summaryOf(urlInParens));
            const QString urlInHalfParens = QStringLiteral("See the guide (https://mcmod.cn/x) first.");
            check(summaryOf(urlInHalfParens) == urlInHalfParens,
                  "★ 结论：半角括号里的网址也不当物品编号", summaryOf(urlInHalfParens));

            // 命名空间小写字母开头就行、路径数字开头但里面有字母也要认（`ae2:16k_crafting_storage`）。
            check(summaryOf(QStringLiteral("AE2 的 16K 元件（ae2:16k_crafting_storage）存东西。")) ==
                      QStringLiteral("AE2 的 16K 元件存东西。"),
                  "★ 结论：ae2:16k_crafting_storage 这种数字开头的路径照旧算编号",
                  summaryOf(QStringLiteral("AE2 的 16K 元件（ae2:16k_crafting_storage）存东西。")));

            // 英文句子：括号前面的那个空格一起去掉，句中不留两个空格、句尾不留一个。
            check(summaryOf(QStringLiteral("A Heavy Core (minecraft:heavy_core) recipe needs iron.")) ==
                      QStringLiteral("A Heavy Core recipe needs iron."),
                  "★ 结论：英文句中的编号括号连前面那一段空白一起去掉（不留两个空格）",
                  summaryOf(QStringLiteral("A Heavy Core (minecraft:heavy_core) recipe needs iron.")));
            check(summaryOf(QStringLiteral("You need a Heavy Core (minecraft:heavy_core)")) ==
                      QStringLiteral("You need a Heavy Core"),
                  "★ 结论：英文句尾的编号括号去掉之后不留多余空格",
                  summaryOf(QStringLiteral("You need a Heavy Core (minecraft:heavy_core)")));

            // 数字两边的 `*` 是乘法，不当记号（`3*3 的平台` 不许写成 `33 的平台`）。
            check(summaryOf(QStringLiteral("先摆 3*3 的平台和 5*5 的坑，再放信标。")) ==
                      QStringLiteral("先摆 3*3 的平台和 5*5 的坑，再放信标。"),
                  "★★ 结论：3*3 与 5*5 原样留着（数字两边的 * 不是斜体记号）",
                  summaryOf(QStringLiteral("先摆 3*3 的平台和 5*5 的坑，再放信标。")));
            check(summaryOf(QStringLiteral("**3*3** 的坑要挖三格深。")) ==
                      QStringLiteral("3*3 的坑要挖三格深。"),
                  "★ 结论：加粗里的 3*3 照同一条规则（粗体去掉、内层的 * 留着）",
                  summaryOf(QStringLiteral("**3*3** 的坑要挖三格深。")));
            check(summaryOf(QStringLiteral("*别* 用 3*3 的坑。")) ==
                      QStringLiteral("别 用 3*3 的坑。"),
                  "★ 结论：真斜体照旧，旁边的乘法不受影响",
                  summaryOf(QStringLiteral("*别* 用 3*3 的坑。")));

            // 标题开头的步骤序号去掉；不是序号的、去掉后没字的都不动。
            {
                const auto titleOf = [](const QString &line) {
                    const AgentAnswer answer =
                        AgentAnswerSteps::split(QStringLiteral("开头一句。\n\n### ") + line + QStringLiteral("\n做这一步。\n"),
                                                /*finished=*/true);
                    return answer.steps.isEmpty() ? QString() : answer.steps.constFirst().title;
                };
                check(titleOf(QStringLiteral("第 1 步：备好村民")) == QStringLiteral("备好村民"),
                      "标题序号：去掉「第 1 步：」", titleOf(QStringLiteral("第 1 步：备好村民")));
                check(titleOf(QStringLiteral("第一步、备好村民")) == QStringLiteral("备好村民"),
                      "标题序号：去掉「第一步、」", titleOf(QStringLiteral("第一步、备好村民")));
                check(titleOf(QStringLiteral("步骤 1：备好村民")) == QStringLiteral("备好村民"),
                      "标题序号：去掉「步骤 1：」", titleOf(QStringLiteral("步骤 1：备好村民")));
                check(titleOf(QStringLiteral("Step 1: Get villagers")) == QStringLiteral("Get villagers"),
                      "标题序号：去掉「Step 1:」", titleOf(QStringLiteral("Step 1: Get villagers")));
                check(titleOf(QStringLiteral("Step 1 - Get villagers")) == QStringLiteral("Get villagers"),
                      "标题序号：去掉「Step 1 -」", titleOf(QStringLiteral("Step 1 - Get villagers")));
                check(titleOf(QStringLiteral("第一步 备好村民")) == QStringLiteral("备好村民"),
                      "标题序号：序号后面是空格也去掉", titleOf(QStringLiteral("第一步 备好村民")));
                check(titleOf(QStringLiteral("**第 2 步：**搭好门框")) == QStringLiteral("搭好门框"),
                      "标题序号：加了粗体的序号也认", titleOf(QStringLiteral("**第 2 步：**搭好门框")));

                check(titleOf(QStringLiteral("第一次点火")) == QStringLiteral("第一次点火"),
                      "★ 标题序号：「第一次点火」不许误伤", titleOf(QStringLiteral("第一次点火")));
                check(titleOf(QStringLiteral("Step stone")) == QStringLiteral("Step stone"),
                      "★ 标题序号：「Step stone」不许误伤", titleOf(QStringLiteral("Step stone")));
                check(titleOf(QStringLiteral("第 1 步走上去")) == QStringLiteral("第 1 步走上去"),
                      "标题序号：序号后面没有分隔符或空格时不动", titleOf(QStringLiteral("第 1 步走上去")));
                check(titleOf(QStringLiteral("第 1 步：")) == QStringLiteral("第 1 步："),
                      "★ 标题序号：去掉后没字了保留原样", titleOf(QStringLiteral("第 1 步：")));
                check(titleOf(QStringLiteral("Step 2:")) == QStringLiteral("Step 2:"),
                      "★ 标题序号：英文序号去掉后没字也保留原样", titleOf(QStringLiteral("Step 2:")));

                // 结论那一行不跟着去序号（只管标题）。
                const AgentAnswer summaryKept = AgentAnswerSteps::split(
                    QStringLiteral("第 1 步：先备好村民。\n\n### 第 1 步：备好村民\n做这一步。\n"),
                    /*finished=*/true);
                check(summaryKept.summary == QStringLiteral("第 1 步：先备好村民。") &&
                          summaryKept.steps.size() == 1 &&
                          summaryKept.steps.constFirst().title == QStringLiteral("备好村民"),
                      "标题序号：只动标题，不动结论", summaryKept.summary);
            }

            // 流式写到一半：这一帧的结论照样是纯文字（不等到写完整份才去记号）。
            const AgentAnswer halfway = AgentAnswerSteps::split(marked, /*finished=*/false);
            check(halfway.summary == QStringLiteral("沉重核心不会自然生成，见MC百科。"),
                  "★ 流式写到一半时结论也去掉记号", halfway.summary);
            const AgentAnswer halfHeadingOnly =
                AgentAnswerSteps::split(QStringLiteral("沉重核心（`minecraft:heavy_core`）不会自然生成。\n"),
                                        /*finished=*/false);
            check(halfHeadingOnly.summary == QStringLiteral("沉重核心不会自然生成。") &&
                      halfway.steps.size() == 1 && !halfway.steps.at(0).complete,
                  "流式半截：一句话答完那一帧的结论同样去掉编号括号",
                  halfHeadingOnly.summary);
            // 正文里的记号在流式期间同样不动。
            check(AgentAnswerSteps::split(marked, /*finished=*/false).steps.size() == 1 &&
                      AgentAnswerSteps::split(marked, /*finished=*/false).steps.at(0).body.contains(
                          QStringLiteral("`minecraft:heavy_core`")),
                  "流式半截：正文里的反引号照旧留着");
        }

        // 没有内容的输入与只有空白的输入都不炸。
        const AgentAnswer empty = AgentAnswerSteps::split(QString(), /*finished=*/true);
        const AgentAnswer blank = AgentAnswerSteps::split(QStringLiteral("  \n\n"), /*finished=*/true);
        check(empty.summary.isEmpty() && empty.steps.isEmpty() && empty.source.isEmpty() &&
                  blank.steps.isEmpty(),
              "切分：空输入回一份空答案");

        // ---- 流式里只写了一半的 `###`：还不能算标题 ----
        const AgentAnswer halfHeading =
            AgentAnswerSteps::split(QStringLiteral("信标要放在水里。\n###"), /*finished=*/false);
        check(halfHeading.steps.size() == 1 && halfHeading.steps.at(0).title.isEmpty() &&
                  !halfHeading.steps.at(0).complete,
              "切分：光有 `###` 没有标题文字时不当成一步", titlesOf(halfHeading));
    }
}
