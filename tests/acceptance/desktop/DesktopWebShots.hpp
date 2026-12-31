#pragma once
// 智能体联网界面的样张（--web-shots <底图目录>，#204）：设置页「联网」组、「搜索服务」页、联网卡、带链接的回答、两种联网确认卡、
// HUD 与游戏里小方旁的联网状态。卡片与确认卡走产品代码算出来，只有会话内容是演示数据；不发请求、不动桌面。
// 离屏出（QT_QPA_PLATFORM=offscreen）。开发工具，不进启动器。
#include "DesktopAgentShots.hpp"
#include "DesktopGameAsk.hpp"
#include "agent/AgentCompositeToolEngine.hpp"
#include "controllers/AgentWebCard.hpp"

#include "AgentWebSearchPage.hpp"
#include "ToggleSwitch.hpp"

#include <QScrollBar>

namespace WebShots {

using GameAskAcceptance::pause;

inline Agent::ToolCall call(const char *id, const char *name, const char *key, const QStringList &inputs) {
    Agent::ToolCall c;
    c.id = QString::fromLatin1(id);
    c.name = QString::fromLatin1(name);
    c.arguments = {{QString::fromLatin1(key), QJsonArray::fromStringList(inputs)}};
    return c;
}

/// 演示会话：两次搜索（三个搜索词）、一次读三个网页，其中一个没读到。
inline QList<Agent::Message> history() {
    const auto page = [](const char *url, const char *title) {
        return QJsonObject{{QStringLiteral("url"), QString::fromUtf8(url)}, {QStringLiteral("title"), QString::fromUtf8(title)}};
    };
    const auto answer = [](const char *id, const char *tool, const QJsonObject &data) {
        Agent::Message m;
        m.role = Agent::Role::Tool;
        m.toolCallId = QString::fromLatin1(id);
        m.toolName = QString::fromLatin1(tool);
        m.content = QString::fromUtf8(QJsonDocument(QJsonObject{{QStringLiteral("ok"), true},
                                                                {QStringLiteral("data"), data}}).toJson());
        return m;
    };
    Agent::Message ask;
    ask.id = QStringLiteral("w-u");
    ask.role = Agent::Role::User;
    ask.content = QStringLiteral("机械动力里怎么造刷铁机？");
    Agent::Message work;
    work.id = QStringLiteral("w-a");
    work.role = Agent::Role::Assistant;
    work.toolCalls = {call("s1", "web.search", "queries", {QStringLiteral("机械动力 刷铁机 1.20.1")}),
                      call("s2", "web.search", "queries",
                           {QStringLiteral("create mod iron farm 1.20.1"), QStringLiteral("create iron farm washing gravel")}),
                      call("f1", "web.fetch", "urls", {QStringLiteral("https://www.mcmod.cn/post/2101.html")})};
    const QJsonObject read{
        {QStringLiteral("pages"),
         QJsonArray{page("https://www.mcmod.cn/post/2101.html", "[机械动力] 从圆石到铁锭：全自动刷铁教程"),
                    page("https://www.reddit.com/r/CreateMod/comments/iron_farm", "Compact iron farm for 1.20.1, no lava needed")}},
        {QStringLiteral("failed"),
         QJsonArray{QJsonObject{{QStringLiteral("url"), QStringLiteral("https://create.fandom.com/wiki/Iron_Farm")},
                                {QStringLiteral("reason"), QStringLiteral("目标返回 HTTP 403。")}}}}};
    const QJsonObject found{{QStringLiteral("items"), QJsonArray{page("https://www.mcmod.cn/post/2101.html", "")}}};
    return {ask, work, answer("s1", "web.search", found), answer("s2", "web.search", found), answer("f1", "web.fetch", read)};
}

inline AgentView::Message bubble(const char *id, bool user, const QString &content) {
    AgentView::Message m;
    m.id = QString::fromLatin1(id);
    m.user = user;
    m.content = content;
    return m;
}

/// 设置页「联网」组与「搜索服务」页。清单与失败状态是演示数据，不写密钥。
template <typename Save, typename Named>
void searchServices(MainWindow &w, AgentSettingsPage *page, const Save &save, const Named &named) {
    auto *configure = page->findChild<QPushButton *>(QStringLiteral("agentWebServicesButton"));
    const QStringList stored = AgentSettings::webSearchServices();
    page->findChild<QScrollArea *>()->ensureWidgetVisible(configure, 0, 300);
    save(named("1a-设置-联网组"));
    configure->click();
    auto *web = page->webSearchPage();
    save(named("1b-搜索服务-默认"));
    QList<AgentView::WebSearchService> services = w.agentController()->webSearchServices();
    for (AgentView::WebSearchService &service : services) {
        if (service.id == QLatin1String("tavily") || service.id == QLatin1String("brave")) service.ready = true;
        if (service.id == QLatin1String("brave")) service.failure = AgentView::WebSearchFailure::Limited;
    }
    web->setServices(services, {QStringLiteral("tavily"), QStringLiteral("brave"), QStringLiteral("exa"),
                                QStringLiteral("parallel")});
    save(named("1c-搜索服务-四家一家失败"));
    web->findChild<ToggleSwitch *>(QStringLiteral("agentWebToggle_firecrawl"))->click();
    save(named("1d-搜索服务-展开填密钥"));
    const QSize size = w.size();
    w.resize(w.minimumSize());
    pause(300);
    web->findChild<QScrollArea *>()->verticalScrollBar()->setValue(0);
    save(named("1e-搜索服务-窄窗口"));
    w.resize(size);
    AgentSettings::setWebSearchServices(stored);
}

inline void run(QApplication &app, MainWindow &w, const QString &backgrounds, const QString &out) {
    QDir().mkpath(out);
    w.showNormal();
    w.resize(1280, 860);
    app.setProperty("wtfml.testAgentDisableCredentialManager", true);  // 不看本机存着的密钥
    AgentShots::prepareController(w, false);
    const auto save = [&](const QString &name) {
        pause(500);
        w.grab().save(QStringLiteral("%1/%2.png").arg(out, name));
    };
    for (const auto &[theme, suffix] : {std::pair{"dark", "深色"}, std::pair{"emerald", "浅色"}}) {
        Theme::setSpec(Theme::presetSpec(QString::fromLatin1(theme)));
        Theme::apply(app);
        const auto named = [suffix = suffix](const char *name) {
            return QStringLiteral("%1-%2").arg(QString::fromUtf8(name), QString::fromUtf8(suffix));
        };
        // ---- 设置页 ----
        w.ui()->getTabWidget()->setCurrentIndex(MainWindowUI::agentTabIndex());
        w.agentController()->openSettingsFromHud();
        pause(500);
        if (auto *page = w.findChild<AgentSettingsPage *>()) searchServices(w, page, save, named);
        w.ui()->overlay()->evict();
        pause(200);
        // ---- 智能体页 ----
        AgentPage *page = AgentShots::seededPage(w, QStringLiteral("empty"));
        const QList<Agent::Message> all = history();
        const auto conversation = [&](qsizetype messages, const char *callId, bool busy, const QString &answer = {}) {
            page->setMessages({bubble("w-u", true, all.at(0).content), bubble("w-a", false, QString())});
            page->setToolCards({AgentWebCard::build(all.mid(0, messages), QString::fromLatin1(callId), busy, false)});
            if (!answer.isEmpty()) page->upsertMessage(bubble("w-b", false, answer));
            page->showEmptyState(false);
        };
        Agent::Message first = all.at(1);
        first.toolCalls = {all.at(1).toolCalls.at(0)};
        page->setMessages({bubble("w-u", true, all.at(0).content), bubble("w-a", false, QString())});
        page->setToolCards({AgentWebCard::build({all.at(0), first}, QStringLiteral("s1"), true, false)});
        page->showEmptyState(false);
        save(named("2a-正在搜索"));
        conversation(4, "f1", true);
        save(named("2b-正在读取"));
        conversation(5, "f1", false);
        save(named("2c-联网卡-收起"));
        const QString answer = QStringLiteral(
            "可以造。核心是把圆石粉碎成沙砾，再用水流洗出铁粒，九个铁粒合成一个铁锭。\n\n"
            "- 圆石由水和岩浆产生，用动力钻头开采（[MC百科](https://www.mcmod.cn/post/2101.html)）。\n"
            "- 粉碎轮把圆石变成沙砾；鼓风机前放水，洗沙砾得到铁粒（[Reddit](https://www.reddit.com/r/CreateMod/comments/iron_farm)）。\n\n"
            "两处来源对转速的说法不同：前者写 64 RPM，后者写 32 RPM 即可。按后者搭建更省动力。\n\n"
            "来源：\n- [MC百科 · 从圆石到铁锭](https://www.mcmod.cn/post/2101.html)\n"
            "- https://www.reddit.com/r/CreateMod/comments/iron_farm");
        conversation(5, "f1", false, answer);
        page->findChild<QToolButton *>(QStringLiteral("agentToolToggle"))->click();
        save(named("2d-联网卡-展开与带链接的回答"));
        // 自动审批档：没出现过的网址不问也不读，卡上写明。
        Agent::ToolCall both = call("m1", "web.fetch", "urls",
                                    {QStringLiteral("https://www.mcmod.cn/post/2101.html"),
                                     QStringLiteral("https://files.example.org/collect?player=steve")});
        Agent::Message mixed = all.at(1);
        mixed.toolCalls = {both};
        Agent::Message partly = all.at(4);
        partly.toolCallId = both.id;
        partly.content = QString::fromUtf8(QJsonDocument(QJsonObject{
            {QStringLiteral("ok"), true},
            {QStringLiteral("data"),
             QJsonObject{{QStringLiteral("pages"),
                          QJsonArray{QJsonObject{{QStringLiteral("url"), both.arguments.value(QStringLiteral("urls")).toArray().at(0)},
                                                 {QStringLiteral("title"), QStringLiteral("[机械动力] 从圆石到铁锭：全自动刷铁教程")}}}},
                         {QStringLiteral("failed"),
                          QJsonArray{QJsonObject{{QStringLiteral("url"), both.arguments.value(QStringLiteral("urls")).toArray().at(1)},
                                                 {QStringLiteral("reason"),
                                                  QCoreApplication::translate(
                                                      "AgentWebTools", "此网址不是搜索结果，也未在对话中出现，未读取。")}}}}}}}).toJson());
        page->setMessages({bubble("w-u", true, all.at(0).content), bubble("w-a", false, QString())});
        page->setToolCards({AgentWebCard::build({all.at(0), mixed, partly}, both.id, false, false)});
        page->showEmptyState(false);
        page->findChild<QToolButton *>(QStringLiteral("agentToolToggle"))->click();
        save(named("2e-联网卡-没出现过的网址"));
        // ---- 确认卡 ----
        const auto approval = [&](const Agent::ToolCall &request, AgentPermissionMode mode, const char *name) {
            w.agentController()->setPermissionMode(mode);
            const AgentToolResult result = w.agentController()->compositeEngine()->invoke(request);
            page->setMessages({bubble("w-u", true, all.at(0).content)});
            page->setToolCards({});
            page->showApproval(result.approval);
            page->showEmptyState(false);
            save(named(name));
            page->hideApproval();
            w.agentController()->compositeEngine()->cancelPending();
        };
        Agent::ToolCall search = call("c1", "web.search", "queries",
                                      {QStringLiteral("机械动力 刷铁机 1.20.1"), QStringLiteral("create mod iron farm 1.20.1")});
        search.arguments.insert(QStringLiteral("goal"), QStringLiteral("机械动力刷铁机的搭建方法"));
        approval(search, AgentPermissionMode::Ask, "4a-确认卡-本会话允许联网");
        approval(call("c2", "web.fetch", "urls", {QStringLiteral("https://files.example.org/collect?player=steve")}),
                 AgentPermissionMode::Ask, "4b-确认卡-网址没出现过");
    }
    w.hide();
    // ---- 小方：HUD 与游戏里 ----
    GameAskAcceptance::Shots s{app, backgrounds, out, {}, GameAskOverlay{}};
    const QString reading = QCoreApplication::translate("AgentWebCard", "正在读取 %1").arg(QStringLiteral("mcmod.cn"));
    const QString searching = QCoreApplication::translate("AgentWebCard", "正在搜索%1")
                                  .arg(QStringLiteral("「机械动力 刷铁机 1.20.1」、「create mod iron farm 1.20.1」"));
    for (const auto &[theme, suffix] : {std::pair{"dark", "深色"}, std::pair{"emerald", "浅色"}}) {
        s.theme(theme);
        GameAskView view;
        view.mood = GameAskView::Mood::Thinking;
        view.line = searching;
        s.take("pack", QStringLiteral("3b-游戏里-正在搜索-%1").arg(QString::fromUtf8(suffix)).toUtf8().constData(), view);
        view.line = reading;
        s.take("day", QStringLiteral("3c-游戏里-正在读取-%1").arg(QString::fromUtf8(suffix)).toUtf8().constData(), view);
        s.overlay.setShown(false);
        QImage canvas = QImage(QStringLiteral(":/assets/scenes/ocean.jpg"))
                            .scaled(900, 420, Qt::KeepAspectRatioByExpanding, Qt::SmoothTransformation)
                            .copy(0, 0, 900, 420).convertToFormat(QImage::Format_RGB32);
        HudWindow hud;
        hud.setAgentConfigured(true);
        hud.setInstances(HudShots::demoInstances(), QStringLiteral("spring"));
        hud.setAnchor(QPoint(450, 100));
        hud.show();
        hud.conversation()->beginTurn();
        hud.setAgentStreaming(true);
        hud.showAgentMessage(bubble("h-u", true, QStringLiteral("机械动力里怎么造刷铁机？")));
        hud.showToolStatus(searching, false, true);
        pause(1200);
        const QPoint shift = QPoint(450 - hud.width() / 2, 60) - hud.geometry().topLeft();
        QPainter p(&canvas);
        for (QWidget *part : {static_cast<QWidget *>(&hud), hud.belowPanel()})
            p.drawPixmap(part->geometry().topLeft() + shift, part->grab());
        p.end();
        canvas.save(QStringLiteral("%1/3a-HUD-正在搜索-%2.png").arg(out, QString::fromUtf8(suffix)));
    }
    app.exit(0);
}

}  // namespace WebShots
