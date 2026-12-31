/**
 * @file GameAskDeckTests.cpp
 * @brief 游戏内提问（#204）的分步卡片：什么时候能显示、两头收起与重开、前面的答案留着。
 */

#include "Support.hpp"

#include "agent/GameAskDeck.hpp"

namespace {

AgentAnswer answer(const char *markdown, bool finished) {
    return AgentAnswerSteps::split(QString::fromUtf8(markdown), finished);
}

}  // namespace

void runGameAskDeckTests() {
    section("game ask deck: 第 1 步写完就显示、两头收起、前面的答案留着");
    const char *three = "信标要先做。\n\n### 甲\n做甲。\n[[recipe:minecraft:beacon]]\n\n### 乙\n做乙。\n\n### 丙\n做丙。\n\n来源：配方";

    GameAskDeck deck;
    check(!deck.ready(), "没有答案时没得显示");
    deck.begin();
    deck.setAnswer(answer("信标要先做。\n\n### 甲\n做", false), false);
    check(!deck.ready(), "第 1 步没写完不显示");
    deck.setAnswer(answer("信标要先做。\n\n### 甲\n做甲。\n\n### 乙\n做", false), false);
    check(deck.ready() && deck.summary() == QStringLiteral("信标要先做。"), "第 2 步一开头，第 1 步就能显示，带结论");
    deck.next();
    check(deck.index() == 1 && !deck.current().complete && deck.summary().isEmpty(),
          "下一步没写完也翻得过去，结论只在第 1 步");
    deck.next();
    check(deck.index() == 1 && !deck.collapsed(), "后面还在写：停在最后一步，不收起");

    deck.setAnswer(answer(three, true), true);
    check(deck.count() == 3 && deck.index() == 1 && deck.source().isEmpty(), "写完后停在原来那一步，来源只在最后一步");
    deck.next();
    check(deck.source() == QStringLiteral("配方"), "最后一步带来源", deck.source());
    deck.next();
    check(deck.collapsed() && deck.index() == 2, "最后一步再往后：收起");
    deck.prev();
    check(!deck.collapsed() && deck.index() == 2, "收着时按任一个都原地打开");
    deck.prev();
    deck.prev();
    deck.prev();
    check(deck.collapsed() && deck.index() == 0, "第 1 步再往前：收起");
    deck.next();
    check(!deck.collapsed() && deck.index() == 0, "再按打开第 1 步");

    // ---- 再问一次：前面的答案留着 ----
    deck.next();
    check(deck.index() == 1 && !deck.collapsed(), "停在第 2 步再问");
    deck.begin();
    check(!deck.ready(), "新的一问还没写出来");
    deck.next();
    check(!deck.ready(), "没写出来时往后没有动静");
    deck.prev();
    check(deck.ready() && deck.current().title == QStringLiteral("乙"), "没写出来时往前：回去看离开时的那一步");
    deck.setAnswer(answer("能。\n\n### 丁\n做", false), false);
    check(deck.current().title == QStringLiteral("乙"), "新答案第 1 步没写完：不打断正在看的");
    deck.setAnswer(answer("能。\n\n### 丁\n做丁。\n\n### 戊\n做戊。", true), true);
    check(deck.current().title == QStringLiteral("丁") && deck.count() == 2, "新答案第 1 步写完就翻过去", deck.current().title);
    deck.prev();
    check(deck.current().title == QStringLiteral("乙") && deck.hasNewer() && !deck.collapsed(),
          "新答案的第 1 步再往前：上一份答案离开时的那一步");
    deck.next();
    check(deck.current().title == QStringLiteral("丙") && deck.source() == QStringLiteral("配方"), "接着看原来的第 3 步");
    deck.next();
    check(deck.current().title == QStringLiteral("丁") && !deck.collapsed(), "旧答案的最后一步再往后：下一份答案，不收起");
    deck.next();
    deck.next();
    check(deck.collapsed() && deck.current().title == QStringLiteral("戊"), "最新那份的最后一步再往后才收起");
    deck.next();
    for (int i = 0; i < 4; ++i) deck.prev();
    check(deck.current().title == QStringLiteral("甲") && !deck.collapsed(), "一路往前翻到最早那份的第 1 步", deck.current().title);
    deck.prev();
    check(deck.collapsed(), "最早那份的第 1 步再往前才收起");

    // ---- 没答上来 ----
    deck.next();
    deck.begin();
    deck.drop();
    check(deck.ready() && deck.current().title == QStringLiteral("甲") && deck.hasNewer(), "没答上来：去掉那一份，回到提问时正在看的那一步",
          deck.current().title);
    GameAskDeck empty;
    empty.begin();
    empty.drop();
    empty.prev();
    empty.next();
    check(!empty.ready() && !empty.collapsed(), "第一问就没答上来：什么都没有，翻页没有动静");

    deck.begin();
    deck.setAnswer(answer("一句话就够。", true), true);
    check(deck.ready() && deck.summary().isEmpty() && deck.count() == 1, "没有分步：整段一张，不重复给结论");

    // ---- imageIds：当前这份答案所有步骤的图片编号（还没翻到的也算，重复的只留一个） ----
    GameAskDeck pictures;
    pictures.begin();
    pictures.setAnswer(answer("搭刷铁机。\n\n### 甲\n做甲。\n[[image:aaaaaa]]\n\n"
                              "### 乙\n做乙。\n[[image:bbbbbb]]\n[[image:cccccc]]\n\n"
                              "### 丙\n做丙。\n[[image:aaaaaa]]\n\n### 丁\n做丁。", true),
                       true);
    check(pictures.imageIds() == QStringList({QStringLiteral("aaaaaa"), QStringLiteral("bbbbbb")}),
          "图片编号：当前这份答案每一步的编号都在（只认第一张、重复的只留一个）",
          pictures.imageIds().join(QLatin1Char(',')));
    pictures.prev();
    check(pictures.imageIds().size() == 2, "图片编号：没翻到那一步也先给出来");
    pictures.begin();
    check(pictures.imageIds().isEmpty(), "图片编号：新的一问还没写出答案时是空表");
}
