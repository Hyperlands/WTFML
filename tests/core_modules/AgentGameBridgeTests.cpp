/**
 * @file AgentGameBridgeTests.cpp
 * @brief 游戏内提问（#204）的通信服务：握手、令牌、按键/提问/动作信号、查询回包与超时。
 *
 * 这一节真的开一个本机回环的监听（`GameBridge`），再用一个真的 QTcpSocket 当模组连上来 ——
 * 协议的另一头只有真连一次才验得出来（端口、令牌、按行收发、断开）。
 */

#include "Support.hpp"

#include "agent/GameBridge.hpp"

#include <QElapsedTimer>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QTcpSocket>

#include <functional>

namespace {

/// 等一个条件成立（最多 @p timeoutMs 毫秒）。TCP 的收发都在下一轮事件里，只能等。
bool waitFor(const std::function<bool()> &predicate, int timeoutMs = 3000) {
    QElapsedTimer timer;
    timer.start();
    while (!predicate()) {
        if (timer.elapsed() > timeoutMs) return false;
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
    }
    return true;
}

/// 模组那一侧：连上桥、按行发 JSON、把收到的行攒起来。
struct FakeMod {
    QTcpSocket socket;
    QByteArray buffer;
    QList<QJsonObject> received;

    bool connectTo(quint16 port) {
        QObject::connect(&socket, &QTcpSocket::readyRead, &socket, [this] { collect(); });
        socket.connectToHost(QHostAddress::LocalHost, port);
        return waitFor([this] { return socket.state() == QAbstractSocket::ConnectedState; });
    }

    void collect() {
        buffer.append(socket.readAll());
        for (;;) {
            const int newline = int(buffer.indexOf('\n'));
            if (newline < 0) break;
            const QByteArray line = buffer.left(newline).trimmed();
            buffer.remove(0, newline + 1);
            if (line.isEmpty()) continue;
            received.append(QJsonDocument::fromJson(line).object());
        }
    }

    void send(const QJsonObject &object) {
        socket.write(QJsonDocument(object).toJson(QJsonDocument::Compact) + '\n');
        socket.flush();
    }

    void sendRaw(const QByteArray &bytes) {
        socket.write(bytes);
        socket.flush();
    }

    /// 收到的某一类回话里最后一份（没有就回空对象）。
    QJsonObject lastOfType(const QString &type) const {
        for (int i = int(received.size()) - 1; i >= 0; --i) {
            if (received.at(i).value(QStringLiteral("type")).toString() == type) return received.at(i);
        }
        return {};
    }

    bool sawType(const QString &type) const { return !lastOfType(type).isEmpty(); }
};

QJsonObject helloFor(const QString &token, const QJsonObject &extra = {}) {
    QJsonObject object{{QStringLiteral("type"), QStringLiteral("hello")},
                       {QStringLiteral("protocol"), 1},
                       {QStringLiteral("token"), token},
                       {QStringLiteral("mod"), QStringLiteral("0.1.0")},
                       {QStringLiteral("minecraft"), QStringLiteral("26.2")},
                       {QStringLiteral("loader"), QStringLiteral("fabric")},
                       {QStringLiteral("loaderVersion"), QStringLiteral("0.19.5")}};
    for (auto it = extra.constBegin(); it != extra.constEnd(); ++it) object.insert(it.key(), it.value());
    return object;
}

}  // namespace

void runAgentGameBridgeTests() {
    section("game bridge: 握手、令牌、按键/提问/动作、查询回包与超时");
    {
        GameBridge bridge;
        check(bridge.port() > 0, "桥：构造就监听本机回环的随机端口",
              QString::number(bridge.port()));
        check(!bridge.isConnected(QStringLiteral("7")) && bridge.activeSessionId().isEmpty(),
              "桥：还没连上时没有连着、也没有活动会话");

        const GameBridge::LaunchEnvironment environment = bridge.beginLaunch();
        const QString token = environment.value(QStringLiteral("WTFML_BRIDGE_TOKEN"));
        const quint16 port =
            quint16(environment.value(QStringLiteral("WTFML_BRIDGE_PORT")).toUShort());
        check(environment.size() == 2 && port == bridge.port() && port > 0,
              "桥：beginLaunch 给出端口与令牌两条环境变量", environment.keys().join(QLatin1Char(',')));
        check(token.size() == 64 &&
                  QRegularExpression(QStringLiteral("^[0-9a-f]{64}$")).match(token).hasMatch(),
              "桥：令牌是 32 字节的十六进制（64 个字符）", QString::number(token.size()));

        // 令牌先开出来、会话号后绑上（startGame() 才分得出来）。
        check(bridge.query(QStringLiteral("7"), QStringLiteral("context"), {},
                           [](bool, const QJsonObject &, const QString &) {})
                  == false,
              "桥：这个会话还没绑上时 query 发不出去");

        bridge.bindSession(GameBridge::sessionKey(7));
        check(!bridge.isConnected(QStringLiteral("7")),
              "桥：绑上会话但模组还没握手时不算连着");

        QStringList connectedSessions;
        QStringList disconnectedSessions;
        QList<QJsonObject> asks;
        QStringList askedSessions;
        QStringList actions;
        int keysChanged = 0;
        QObject::connect(&bridge, &GameBridge::connected,
                         [&](const QString &id) { connectedSessions.append(id); });
        QObject::connect(&bridge, &GameBridge::disconnected,
                         [&](const QString &id) { disconnectedSessions.append(id); });
        QObject::connect(&bridge, &GameBridge::asked,
                         [&](const QString &id, const QString &text, const QJsonObject &context) {
                             askedSessions.append(id);
                             asks.append(QJsonObject{{QStringLiteral("text"), text},
                                                     {QStringLiteral("context"), context}});
                         });
        QObject::connect(&bridge, &GameBridge::actionTriggered,
                         [&](const QString &, const QString &action) { actions.append(action); });
        QObject::connect(&bridge, &GameBridge::keysChanged, [&] { ++keysChanged; });

        // ---- 正常握手 ----
        FakeMod mod;
        check(mod.connectTo(port), "桥：模组连得上回环端口");
        mod.send(helloFor(token, QJsonObject{{QStringLiteral("keys"),
                                             QJsonObject{{QStringLiteral("ask"), QStringLiteral("`")}}}}));
        check(waitFor([&] { return mod.sawType(QStringLiteral("welcome")); }),
              "桥：握手之后回一份 welcome");
        check(mod.lastOfType(QStringLiteral("welcome")).value(QStringLiteral("protocol")).toInt() == 1,
              "桥：welcome 说协议 1");
        check(waitFor([&] { return bridge.isConnected(QStringLiteral("7")); }),
              "桥：握手之后这个会话算连上了");
        check(connectedSessions == QStringList{QStringLiteral("7")},
              "桥：connected 信号带这个会话的键", connectedSessions.join(QLatin1Char(',')));
        check(bridge.activeSessionId() == QStringLiteral("7"),
              "桥：活动会话就是连上的这个", bridge.activeSessionId());
        check(keysChanged == 1, "桥：hello 里的按键也发一次 keysChanged",
              QString::number(keysChanged));

        // ---- 令牌不对被断开 ----
        FakeMod intruder;
        check(intruder.connectTo(port), "桥：再来一条不带令牌的连接");
        intruder.send(helloFor(QStringLiteral("不是令牌")));
        check(waitFor([&] { return intruder.socket.state() == QAbstractSocket::UnconnectedState; }),
              "桥：令牌不对的连接被断开");
        check(connectedSessions.size() == 1 && disconnectedSessions.isEmpty(),
              "桥：令牌不对那条不发 connected / disconnected",
              QString::number(connectedSessions.size()) + QLatin1Char('/') +
                  QString::number(disconnectedSessions.size()));

        // 首条不是 hello 的连接也断开。
        FakeMod silent;
        check(silent.connectTo(port), "桥：再来一条先说别的话的连接");
        silent.send(QJsonObject{{QStringLiteral("type"), QStringLiteral("ask")},
                                {QStringLiteral("text"), QStringLiteral("先问再说")}});
        check(waitFor([&] { return silent.socket.state() == QAbstractSocket::UnconnectedState; }),
              "桥：首条不是 hello 的连接被断开");

        // ---- ask / action / keys ----
        mod.send(QJsonObject{{QStringLiteral("type"), QStringLiteral("keys")},
                             {QStringLiteral("keys"),
                              QJsonObject{{QStringLiteral("next"), QStringLiteral("Alt+E")}}}});
        mod.send(QJsonObject{
            {QStringLiteral("type"), QStringLiteral("ask")},
            {QStringLiteral("text"), QStringLiteral("信标怎么做")},
            {QStringLiteral("context"),
             QJsonObject{{QStringLiteral("dimension"), QStringLiteral("minecraft:overworld")},
                         {QStringLiteral("heldItem"),
                          QJsonObject{{QStringLiteral("id"), QStringLiteral("minecraft:stone")},
                                      {QStringLiteral("name"), QStringLiteral("石头")},
                                      {QStringLiteral("count"), 3}}}}}});
        mod.send(QJsonObject{{QStringLiteral("type"), QStringLiteral("action")},
                             {QStringLiteral("action"), QStringLiteral("prev")}});
        // 不认识的 type、不认识的 action、坏行：都忽略，连接照旧。
        mod.send(QJsonObject{{QStringLiteral("type"), QStringLiteral("wat")}});
        mod.send(QJsonObject{{QStringLiteral("type"), QStringLiteral("action")},
                             {QStringLiteral("action"), QStringLiteral("spin")}});
        mod.sendRaw(QByteArrayLiteral("this line is not json\n"));
        mod.send(QJsonObject{{QStringLiteral("type"), QStringLiteral("action")},
                             {QStringLiteral("action"), QStringLiteral("next")}});
        check(waitFor([&] { return actions.size() >= 2; }),
              "桥：坏行与不认识的 type 之后连接照旧、后面的 action 还到得了");
        check(asks.size() == 1 && askedSessions == QStringList{QStringLiteral("7")},
              "桥：ask 带会话键发出去", QString::number(asks.size()));
        if (asks.size() == 1) {
            const QJsonObject context = asks.at(0).value(QStringLiteral("context")).toObject();
            check(asks.at(0).value(QStringLiteral("text")).toString() == QStringLiteral("信标怎么做"),
                  "桥：ask 的正文原样带上来");
            check(context.value(QStringLiteral("dimension")).toString() ==
                          QStringLiteral("minecraft:overworld") &&
                      context.value(QStringLiteral("heldItem")).toObject().value(QStringLiteral("id")).toString() ==
                          QStringLiteral("minecraft:stone"),
                  "桥：ask 的现场（维度、手持物品）原样带上来");
            // 版本与加载器在 hello 里：合成的现场要让 sendFromGame() 一次写全。
            check(context.value(QStringLiteral("minecraft")).toString() == QStringLiteral("26.2") &&
                      context.value(QStringLiteral("loader")).toString() == QStringLiteral("fabric") &&
                      context.value(QStringLiteral("loaderVersion")).toString() ==
                          QStringLiteral("0.19.5"),
                  "桥：hello 里的版本与加载器并进 ask 的现场",
                  QString::fromUtf8(QJsonDocument(context).toJson(QJsonDocument::Compact)));
        }
        check(actions == QStringList({QStringLiteral("prev"), QStringLiteral("next")}),
              "桥：action 只认 next/prev，不认识的忽略", actions.join(QLatin1Char(',')));
        check(keysChanged == 2, "桥：改键也发 keysChanged", QString::number(keysChanged));

        // ---- 单行上限 1 MiB：超了整行丢掉，连接与后面的行都不受影响 ----
        mod.sendRaw(QByteArray(GameBridge::kMaxLineBytes + 1024, 'x') + '\n');
        mod.send(QJsonObject{{QStringLiteral("type"), QStringLiteral("action")},
                             {QStringLiteral("action"), QStringLiteral("prev")}});
        check(waitFor([&] { return actions.size() >= 3; }),
              "桥：超了一行的 1 MiB 上限后连接照旧，后面的行还到得了");
        check(mod.socket.state() == QAbstractSocket::ConnectedState,
              "桥：超长行不会把连接断掉");

        // ---- 查询回包 ----
        bool answered = false;
        bool answerOk = false;
        QJsonObject answerData;
        QString answerError;
        const auto finish = [&](bool ok, const QJsonObject &data, const QString &error) {
            answered = true;
            answerOk = ok;
            answerData = data;
            answerError = error;
        };
        check(bridge.query(QStringLiteral("7"), QStringLiteral("items"),
                           QJsonObject{{QStringLiteral("text"), QStringLiteral("信标")},
                                       {QStringLiteral("limit"), 20}},
                           finish),
              "桥：连着的会话问得出去了");
        check(waitFor([&] {
                  return mod.lastOfType(QStringLiteral("query")).value(QStringLiteral("name")).toString() ==
                         QStringLiteral("items");
              }),
              "桥：查询以 query 一行发给模组，带名字");
        const QJsonObject query = mod.lastOfType(QStringLiteral("query"));
        check(query.value(QStringLiteral("name")).toString() == QStringLiteral("items") &&
                  query.value(QStringLiteral("args")).toObject().value(QStringLiteral("text")).toString() ==
                      QStringLiteral("信标") &&
                  query.value(QStringLiteral("id")).toInt() > 0,
              "桥：query 带名字、参数与编号",
              QString::fromUtf8(QJsonDocument(query).toJson(QJsonDocument::Compact)));
        mod.send(QJsonObject{{QStringLiteral("type"), QStringLiteral("result")},
                             {QStringLiteral("id"), query.value(QStringLiteral("id")).toInt()},
                             {QStringLiteral("ok"), true},
                             {QStringLiteral("data"),
                              QJsonObject{{QStringLiteral("items"),
                                           QJsonArray{QJsonObject{
                                               {QStringLiteral("id"), QStringLiteral("minecraft:beacon")},
                                               {QStringLiteral("name"), QStringLiteral("信标")}}}}}}});
        check(waitFor([&] { return answered; }), "桥：result 回包把这一次查询收尾");
        check(answerOk && answerError.isEmpty() &&
                  answerData.value(QStringLiteral("items")).toArray().size() == 1,
              "桥：回包的结果原样交给回调", answerError);

        // 失败的回包。
        answered = false;
        answerOk = true;
        answerError.clear();
        check(bridge.query(QStringLiteral("7"), QStringLiteral("recipes"),
                           QJsonObject{{QStringLiteral("item"), QStringLiteral("minecraft:beacon")}},
                           finish),
              "桥：再问一次配方");
        check(waitFor([&] {
                  return mod.lastOfType(QStringLiteral("query")).value(QStringLiteral("name")).toString() ==
                         QStringLiteral("recipes");
              }),
              "桥：配方那一发也发出去了");
        const QJsonObject recipeQuery = mod.lastOfType(QStringLiteral("query"));
        mod.send(QJsonObject{{QStringLiteral("type"), QStringLiteral("result")},
                             {QStringLiteral("id"), recipeQuery.value(QStringLiteral("id")).toInt()},
                             {QStringLiteral("ok"), false},
                             {QStringLiteral("error"), QStringLiteral("没有这个物品")}});
        check(waitFor([&] { return answered; }) && !answerOk &&
                  answerError == QStringLiteral("没有这个物品"),
              "桥：失败的回包把模组给的原因交回回调", answerError);

        // ---- 5 秒没回包算超时 ----
        answered = false;
        answerOk = true;
        QElapsedTimer waited;
        waited.start();
        check(bridge.query(QStringLiteral("7"), QStringLiteral("context"), {}, finish),
              "桥：问一个模组不会答的问题");
        check(waitFor([&] { return answered; }, 9000), "桥：没回包的那一发按时收尾");
        check(!answerOk && !answerError.isEmpty() && waited.elapsed() >= 4000,
              "桥：5 秒没回包按超时收尾",
              QStringLiteral("%1 ms：%2").arg(waited.elapsed()).arg(answerError));

        // ---- 会话结束：令牌作废、连接断开、挂着的查询收尾 ----
        answered = false;
        answerOk = true;
        bridge.query(QStringLiteral("7"), QStringLiteral("context"), {}, finish);
        bridge.endSession(QStringLiteral("7"));
        check(waitFor([&] { return mod.socket.state() == QAbstractSocket::UnconnectedState; }),
              "桥：会话结束后模组的连接断了");
        check(!bridge.isConnected(QStringLiteral("7")) && bridge.activeSessionId().isEmpty(),
              "桥：会话结束后不再算连着");
        check(waitFor([&] { return disconnectedSessions == QStringList{QStringLiteral("7")}; }),
              "桥：disconnected 信号带这个会话的键");
        check(answered && !answerOk,
              "桥：会话结束时挂着的查询也收掉了（回调不会永远没人调）");
        check(!bridge.query(QStringLiteral("7"), QStringLiteral("context"), {},
                            [](bool, const QJsonObject &, const QString &) {}),
              "桥：会话结束后 query 发不出去");

        // 令牌作废：拿旧令牌再连一次不认。
        FakeMod again;
        check(again.connectTo(port), "桥：会话结束后还能连上来");
        again.send(helloFor(token));
        check(waitFor([&] { return again.socket.state() == QAbstractSocket::UnconnectedState; }),
              "桥：会话结束后旧令牌作废（连上来也被断开）");

        // ---- 没起来的那一趟：cancelLaunch 之后令牌也不认 ----
        const GameBridge::LaunchEnvironment second = bridge.beginLaunch();
        const QString secondToken = second.value(QStringLiteral("WTFML_BRIDGE_TOKEN"));
        check(secondToken.size() == 64 && secondToken != token,
              "桥：每次启动一个新令牌");
        bridge.cancelLaunch();
        FakeMod cancelled;
        check(cancelled.connectTo(port), "桥：取消之后还能连上来");
        cancelled.send(helloFor(secondToken));
        check(waitFor([&] { return cancelled.socket.state() == QAbstractSocket::UnconnectedState; }),
              "桥：cancelLaunch 之后那个令牌也不认");
    }

    // ---- 删掉排在待绑定前面的会话：待绑定的下标跟着前移，令牌仍绑得上新会话 ----
    {
        GameBridge bridge;
        check(!bridge.beginLaunch().isEmpty(), "桥：先开一趟");
        bridge.bindSession(GameBridge::sessionKey(1));
        const GameBridge::LaunchEnvironment pending = bridge.beginLaunch();
        const QString pendingToken = pending.value(QStringLiteral("WTFML_BRIDGE_TOKEN"));
        // 删掉下标 0 的会话：待绑定的那一项从 1 前移到 0。
        bridge.endSession(GameBridge::sessionKey(1));
        bridge.bindSession(GameBridge::sessionKey(2));
        QStringList connected;
        QObject::connect(&bridge, &GameBridge::connected,
                         [&](const QString &id) { connected.append(id); });
        FakeMod mod;
        check(mod.connectTo(quint16(pending.value(QStringLiteral("WTFML_BRIDGE_PORT")).toUShort())),
              "桥：前移之后模组还连得上");
        mod.send(helloFor(pendingToken));
        check(waitFor([&] { return connected == QStringList{QStringLiteral("2")}; }) &&
                  bridge.isConnected(GameBridge::sessionKey(2)),
              "桥：删掉前面的会话后，待绑定的令牌仍绑到新会话上", connected.join(QLatin1Char(',')));
    }

    // ---- 重开启动器后接回：按当初那个端口与令牌恢复（见 restoreSession） ----
    {
        // 第一趟启动：拿到那一趟交出去的端口与令牌，然后桥随启动器一起没了。
        GameBridge::LaunchEnvironment environment;
        quint16 oldPort = 0;
        QString oldToken;
        {
            GameBridge first;
            environment = first.beginLaunch();
            oldPort = first.port();
            oldToken = environment.value(QStringLiteral("WTFML_BRIDGE_TOKEN"));
        }
        check(oldPort > 0 && oldToken.size() == 64, "桥恢复 前提：第一趟交出去过一份端口与令牌",
              QStringLiteral("%1 / %2").arg(oldPort).arg(oldToken.size()));

        // 重开启动器：新桥自己先听了一个随机端口。
        GameBridge bridge;
        const QString key = GameBridge::sessionKey(21);
        QStringList connected;
        QObject::connect(&bridge, &GameBridge::connected, [&](const QString &id) { connected.append(id); });
        check(bridge.restoreSession(key, environment), "桥恢复：接回来的那一局按账上的端口与令牌恢复出来");
        check(bridge.port() == oldPort && bridge.hasSession(key),
              "桥恢复：改听当初那个端口，槽位已经绑到这一局上",
              QStringLiteral("端口 %1（原来 %2）").arg(bridge.port()).arg(oldPort));

        // 模组下一次重连（它拿的还是那一趟的环境变量）就握得上手。
        FakeMod mod;
        check(mod.connectTo(bridge.port()), "桥恢复：模组下一次重连连得上");
        mod.send(helloFor(oldToken, QJsonObject{{QStringLiteral("keys"),
                                                 QJsonObject{{QStringLiteral("ask"), QStringLiteral("`")}}}}));
        check(waitFor([&] { return mod.sawType(QStringLiteral("welcome")); }),
              "桥恢复：拿原令牌握手成功，回一份 welcome");
        check(waitFor([&] { return connected == QStringList{key}; }) && bridge.isConnected(key),
              "桥恢复：connected 带这一局的会话键", connected.join(QLatin1Char(',')));
        check(bridge.keys(key).value(QStringLiteral("ask")).toString() == QStringLiteral("`"),
              "桥恢复：hello 里的按键也收下了");

        // 令牌不对的连接照样被断开。
        FakeMod intruder;
        check(intruder.connectTo(bridge.port()), "桥恢复：再来一条令牌不对的连接");
        intruder.send(helloFor(QStringLiteral("不是令牌")));
        check(waitFor([&] { return intruder.socket.state() == QAbstractSocket::UnconnectedState; }),
              "桥恢复：令牌不对仍被断开");
        check(connected == QStringList{key}, "桥恢复：令牌不对那条不发 connected");

        // 同一个会话再恢复一遍：不多出槽位、也不动已经连上的那一条。
        check(!bridge.restoreSession(key, environment), "桥恢复：同一份会话重复恢复是无操作");
        check(bridge.isConnected(key) && connected.size() == 1,
              "桥恢复：重复恢复不打断连接、不重发 connected", QString::number(connected.size()));

        // 恢复之后新启动的游戏也用这一个端口，两局的令牌各认各的。
        const GameBridge::LaunchEnvironment second = bridge.beginLaunch();
        check(!second.isEmpty() && second.value(QStringLiteral("WTFML_BRIDGE_PORT")).toUShort() == oldPort,
              "桥恢复：恢复之后再启动的游戏用的是同一个端口");
        bridge.bindSession(GameBridge::sessionKey(22));
        FakeMod another;
        check(another.connectTo(oldPort), "桥恢复：第二个模组连的还是这一个端口");
        another.send(helloFor(second.value(QStringLiteral("WTFML_BRIDGE_TOKEN"))));
        check(waitFor([&] { return bridge.isConnected(GameBridge::sessionKey(22)); }) && bridge.isConnected(key),
              "桥恢复：两局各拿各的令牌，都算连着");

        // 那一局结束：槽位收掉、端口继续听着（下一次启动不用换端口）。
        bridge.endSession(key);
        check(!bridge.hasSession(key) && bridge.port() == oldPort,
              "桥恢复：接回来的那一局结束后槽位收掉、端口照旧", QString::number(bridge.port()));
        bridge.endSession(GameBridge::sessionKey(22));
    }

    // ---- 表不完整 / 端口被占：回假，桥照常能开新的启动 ----
    {
        QTcpServer occupier;
        check(occupier.listen(QHostAddress::LocalHost, 0), "桥恢复 前提：先让别的程序占住一个端口");
        const quint16 takenPort = occupier.serverPort();
        GameBridge bridge;
        const QString key = GameBridge::sessionKey(31);
        const QString madeUpToken(64, QLatin1Char('a'));
        const auto table = [](const QString &port, const QString &token) {
            GameBridge::LaunchEnvironment environment;
            if (!port.isNull()) environment.insert(QStringLiteral("WTFML_BRIDGE_PORT"), port);
            if (!token.isNull()) environment.insert(QStringLiteral("WTFML_BRIDGE_TOKEN"), token);
            return environment;
        };
        check(!bridge.restoreSession(key, GameBridge::LaunchEnvironment{}) && !bridge.hasSession(key),
              "桥恢复：空表回假");
        check(!bridge.restoreSession(key, table(QString::number(takenPort), QString())) &&
                  !bridge.restoreSession(key, table(QString(), madeUpToken)),
              "桥恢复：表里缺端口或缺令牌回假");
        check(!bridge.restoreSession(key, table(QStringLiteral("不是端口"), madeUpToken)),
              "桥恢复：端口不是数字回假");
        check(!bridge.restoreSession(key, table(QStringLiteral("0"), madeUpToken)),
              "桥恢复：端口 0 回假");
        check(!bridge.restoreSession(key, table(QString::number(takenPort), madeUpToken)),
              "桥恢复：那个端口被别的程序占着就回假（不硬抢）");
        check(bridge.port() > 0 && bridge.port() != takenPort && !bridge.hasSession(key),
              "桥恢复：占不到就退回随机端口，这一局没有槽位", QString::number(bridge.port()));
        // 失败之后桥照常能开新的启动。
        const GameBridge::LaunchEnvironment fresh = bridge.beginLaunch();
        check(fresh.size() == 2 &&
                  fresh.value(QStringLiteral("WTFML_BRIDGE_PORT")).toUShort() == bridge.port(),
              "桥恢复：恢复失败之后桥照常能开新的启动");
        FakeMod mod;
        check(mod.connectTo(bridge.port()), "桥恢复：恢复失败之后新启动的模组连得上");
        mod.send(helloFor(fresh.value(QStringLiteral("WTFML_BRIDGE_TOKEN"))));
        check(waitFor([&] { return mod.sawType(QStringLiteral("welcome")); }),
              "桥恢复：恢复失败之后新启动照常握手");
        bridge.cancelLaunch();
    }

    // ---- 端口取舍：相同就加槽位，不同而已经有槽位就不换端口 ----
    {
        GameBridge bridge;
        const quint16 currentPort = bridge.port();
        const GameBridge::LaunchEnvironment pending = bridge.beginLaunch();  // 一份还没绑上的槽位
        const QString pendingToken = pending.value(QStringLiteral("WTFML_BRIDGE_TOKEN"));
        // 端口相同：直接加一个已绑定的槽位，别的槽位不动。
        const QString sameKey = GameBridge::sessionKey(41);
        const QString sameToken(64, QLatin1Char('c'));
        GameBridge::LaunchEnvironment sameTable;
        sameTable.insert(QStringLiteral("WTFML_BRIDGE_PORT"), QString::number(currentPort));
        sameTable.insert(QStringLiteral("WTFML_BRIDGE_TOKEN"), sameToken);
        check(bridge.restoreSession(sameKey, sameTable), "桥恢复：端口与现在听的一样就直接加一个槽位");
        check(bridge.port() == currentPort && bridge.hasSession(sameKey),
              "桥恢复：端口没动，新槽位已经绑上");
        // 端口不同而已经有槽位：不动现有的、不换端口。
        const quint16 otherPort = currentPort == 65535 ? quint16(currentPort - 1) : quint16(currentPort + 1);
        GameBridge::LaunchEnvironment otherTable;
        otherTable.insert(QStringLiteral("WTFML_BRIDGE_PORT"), QString::number(otherPort));
        otherTable.insert(QStringLiteral("WTFML_BRIDGE_TOKEN"), QString(64, QLatin1Char('b')));
        const QString otherKey = GameBridge::sessionKey(43);
        check(!bridge.restoreSession(otherKey, otherTable), "桥恢复：已经有别的槽位时不换端口、回假");
        check(bridge.port() == currentPort && !bridge.hasSession(otherKey),
              "桥恢复：端口没变，也没有多出槽位", QString::number(bridge.port()));
        // 原先那一趟待绑定的启动照旧绑得上、照旧握得上手。
        bridge.bindSession(GameBridge::sessionKey(42));
        FakeMod mod;
        check(mod.connectTo(currentPort), "桥恢复：原有的端口照旧连得上");
        mod.send(helloFor(pendingToken));
        check(waitFor([&] { return bridge.isConnected(GameBridge::sessionKey(42)); }),
              "桥恢复：原有那一趟的模组照常握手");
        bridge.endSession(sameKey);
        bridge.endSession(GameBridge::sessionKey(42));
    }
}
