/**
 * @file AgentGameAskTests.cpp
 * @brief 游戏内提问（#204）的发送入口：现场行、`in-game` 手册自动附上。
 *
 * `AgentController::sendFromGame()` 要一个真页面才建得出来（在 mw_check 那边验），这一节钉它
 * 依赖的三块：现场行怎么写、`in-game` 手册的正文是什么、手册附到用户消息上去了没有。
 */

#include "Support.hpp"

#include "agent/AgentGameAsk.hpp"
#include "agent/AgentRepairState.hpp"
#include "agent/AgentSkillLibrary.hpp"
#include "agent/AgentTypes.hpp"

#include <QJsonObject>
#include <QStringList>

void runAgentGameAskTests() {
    section("game ask: 现场行、in-game 手册");
    {
        // ---- 现场行：版本、加载器、维度、手持物品 ----
        check(AgentGameAsk::contextLine(QJsonObject()).isEmpty(),
              "现场行：没有现场时不给这一行");
        const QJsonObject context{
            {QStringLiteral("minecraft"), QStringLiteral("26.2")},
            {QStringLiteral("loader"), QStringLiteral("fabric")},
            {QStringLiteral("loaderVersion"), QStringLiteral("0.19.5")},
            {QStringLiteral("dimension"), QStringLiteral("minecraft:overworld")},
            {QStringLiteral("heldItem"),
             QJsonObject{{QStringLiteral("id"), QStringLiteral("minecraft:stone")},
                         {QStringLiteral("name"), QStringLiteral("石头")},
                         {QStringLiteral("count"), 3}}},
            {QStringLiteral("multiplayer"), true},
        };
        const QString line = AgentGameAsk::contextLine(context);
        check(line.contains(QStringLiteral("minecraft=26.2")) &&
                  line.contains(QStringLiteral("loader=fabric 0.19.5")) &&
                  line.contains(QStringLiteral("dimension=minecraft:overworld")) &&
                  line.contains(QStringLiteral("held=minecraft:stone (\u77f3\u5934) x3")) &&
                  line.contains(QStringLiteral("multiplayer=true")),
              "现场行：版本、加载器、维度、手持物品、是否多人都在", line);
        check(!line.contains(QStringLiteral("\n")), "现场行：只占 modelContext 里的一行", line);

        // 只有一部分字段：没有的那几条不写（别写出 `minecraft=unknown` 这种）。
        const QString sparse =
            AgentGameAsk::contextLine(QJsonObject{{QStringLiteral("dimension"),
                                                   QStringLiteral("minecraft:the_nether")}});
        check(sparse.contains(QStringLiteral("dimension=minecraft:the_nether")) &&
                  !sparse.contains(QStringLiteral("minecraft=")) &&
                  !sparse.contains(QStringLiteral("held=")) &&
                  !sparse.contains(QStringLiteral("loader=")),
              "现场行：没有的字段不写", sparse);
        // 手上那件只有一个时不写 `x1`。
        const QString one = AgentGameAsk::contextLine(QJsonObject{
            {QStringLiteral("heldItem"),
             QJsonObject{{QStringLiteral("id"), QStringLiteral("minecraft:dirt")}}}});
        check(one.contains(QStringLiteral("held=minecraft:dirt")) &&
                  !one.contains(QStringLiteral("x1")),
              "现场行：只有一件时不写数量", one);

        // ---- 正在看卡片的哪一步 ----
        QJsonObject reading = context;
        reading.insert(QStringLiteral("viewingStep"), QJsonObject{{QStringLiteral("number"), 2},
                                                                  {QStringLiteral("title"), QStringLiteral("合成信标")}});
        check(AgentGameAsk::contextLine(reading).contains(QStringLiteral("viewing step 2: 合成信标")),
              "现场行：正在看的那一步", AgentGameAsk::contextLine(reading));
        check(!line.contains(QStringLiteral("viewing step")), "现场行：没有摊开的卡片就不写", line);

        // ---- in-game 手册：登记、正文、自动附上 ----
        const QStringList registered = AgentSkillLibrary::registeredIds();
        check(registered.contains(QStringLiteral("in-game")),
              "in-game 手册：进注册表（索引里有一行）", registered.join(QLatin1Char(',')));
        QString problem;
        const AgentSkillDoc doc = AgentSkillLibrary::load(QStringLiteral("in-game"), &problem);
        check(doc.ok() && doc.version == 7 && !doc.when.isEmpty(),
              "in-game 手册：能加载、文件头合法", problem);
        if (doc.ok()) {
            check(doc.text.contains(QStringLiteral("do not install, remove, or change anything")) &&
                      doc.text.contains(QStringLiteral("quit the game")),
                  "in-game 手册：游戏内只答不改，要改就退出游戏后再说");
            check(doc.text.contains(QStringLiteral("`game.context`")) &&
                      doc.text.contains(QStringLiteral("`game.items`")) &&
                      doc.text.contains(QStringLiteral("`game.recipes`")) &&
                      doc.text.contains(QStringLiteral("never guess")),
                  "in-game 手册：先用 game.* 查游戏里的真实数据，查不到就直说");
            check(doc.text.contains(QStringLiteral("first line")) &&
                      doc.text.contains(QStringLiteral("### Title")) &&
                      doc.text.contains(QStringLiteral("[[recipe:")) &&
                      doc.text.contains(QStringLiteral("\u6765\u6e90\uff1a")) &&
                      doc.text.contains(QStringLiteral("do not split into steps")),
                  "in-game 手册：输出格式（结论、### 分步、聚合表标记、来源行、一句话不分步）");
            check(doc.text.contains(QStringLiteral("did not understand")) &&
                      doc.text.contains(QStringLiteral("do not repeat the other steps")) &&
                      doc.text.contains(QStringLiteral("viewing step 2: title")),
                  "in-game 手册：哪一步没懂只讲那一步，「这步」指玩家正在看的那步");
            check(doc.text.contains(QStringLiteral("In-game context")),
                  "in-game 手册：写明只适用于带 In-game context 那一行的消息（退出游戏后不受限制）");
            check(doc.text.contains(QStringLiteral("complete")) &&
                      doc.text.contains(QStringLiteral("did not provide every recipe")),
                  "in-game 手册：complete 为假时要说明服务器未提供全部配方");
            check(doc.text.contains(QStringLiteral("`source: \"default\"`")) &&
                      doc.text.contains(QStringLiteral("the server may have changed it")),
                  "in-game 手册：默认配方要说明服务器可能改过");
            check(doc.text.contains(QStringLiteral("minecraft:nether_wart")) &&
                      doc.text.contains(QStringLiteral("look up with `web.search`")) &&
                      doc.text.contains(QStringLiteral("来源：原版常识，未与游戏核对")),
                  "in-game 手册：游戏里查不到先联网，再查不到才按常识答，来源行写明未核对");
            check(doc.text.contains(QStringLiteral("Send independent lookups in the same round")) &&
                      doc.text.contains(QStringLiteral("never describe slots or arrangement")) &&
                      doc.text.contains(QStringLiteral("never write \"as shown below\"")),
                  "in-game 手册：原版物品的 ID 确定就直接查配方，正文自己写全材料与数量");
            // 结论与标题按纯文字画（`AgentAnswerSteps` 会去掉行内记号与括号里的编号），
            // 手册要求写物品名、编号只留在合成表标记里。
            check(doc.text.contains(QStringLiteral("never write its id in the text")) &&
                      doc.text.contains(QStringLiteral("only inside `[[recipe:…]]`")),
                  "in-game 手册：写物品名不写编号，编号只留在 `[[recipe:…]]` 里");
        }

        // 附到用户消息上：`modelContext` 里出现 `Attached skill: in-game (v7)`，正文跟着来。
        Agent::Message message;
        message.role = Agent::Role::User;
        message.content = QStringLiteral("信标怎么做");
        message.modelContext = AgentGameAsk::contextLine(context);
        AgentRepairState::State state;
        const QStringList attached =
            AgentSkillLibrary::attachSkillsToUserMessage(&message, {QStringLiteral("in-game")}, &state);
        check(attached == QStringList{QStringLiteral("in-game")},
              "in-game 手册：附上了", attached.join(QLatin1Char(',')));
        check(message.modelContext.contains(QStringLiteral("Attached skill: in-game (v7)")) &&
                  message.modelContext.contains(QStringLiteral("[[recipe:")),
              "in-game 手册：正文进了这条用户消息的 modelContext",
              message.modelContext.left(120));
        check(message.modelContext.contains(QStringLiteral("dimension=minecraft:overworld")),
              "in-game 手册：现场行与手册在同一份 modelContext 里");
        check(message.content == QStringLiteral("信标怎么做"),
              "in-game 手册：用户气泡里还是玩家问的那句话（手册不进正文）", message.content);
        // 同一条会话里第二次不再附（去重靠 loadedSkills）。
        const QStringList again =
            AgentSkillLibrary::attachSkillsToUserMessage(&message, {QStringLiteral("in-game")}, &state);
        check(again.isEmpty(), "in-game 手册：同一个会话里附过一次就不再附",
              again.join(QLatin1Char(',')));
    }
}
