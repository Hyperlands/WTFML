#include "Support.hpp"
#include "support/SettingsIsolation.hpp"

#include "net/LauncherProxyFactory.hpp"
#include "server/ServerPortCheck.hpp"
#include "util/ServerPing.hpp"

#include <QElapsedTimer>
#include <QNetworkProxyFactory>
#include <QSemaphore>

namespace {

/// 哪些请求跟随代理：规则、系统设置的解析、慢检测不卡调用方。
void runProxyRuleTests() {
    using Mode = DownloadProxy::Mode;
    const auto text = [](const QList<QNetworkProxy> &proxies) {
        if (proxies.isEmpty()) return QStringLiteral("(空)");
        const QNetworkProxy &proxy = proxies.constFirst();
        if (proxy.type() == QNetworkProxy::NoProxy) return QStringLiteral("direct");
        return QStringLiteral("%1 %2:%3")
            .arg(proxy.type() == QNetworkProxy::Socks5Proxy ? QStringLiteral("socks5") : QStringLiteral("http"),
                 proxy.hostName())
            .arg(proxy.port());
    };
    const auto route = [&text](LauncherProxyFactory &factory, const QString &url) {
        return text(factory.queryProxy(QNetworkProxyQuery(QUrl(url))));
    };
    const LauncherProxyFactory::Lookup system = [](const QUrl &) {
        return QList<QNetworkProxy>{QNetworkProxy(QNetworkProxy::HttpProxy, QStringLiteral("system"), 1)};
    };
    const QString web = QStringLiteral("https://api.modrinth.com/v2");

    LauncherProxyFactory manual(Mode::Manual, QStringLiteral("socks5://10.0.0.1:1080"));
    LauncherProxyFactory follow(Mode::System, QString(), system);
    LauncherProxyFactory direct(Mode::Direct, QStringLiteral("10.0.0.1:1080"), system);
    LauncherProxyFactory unparsed(Mode::Manual, QStringLiteral("没填好"), system);
    LauncherProxyFactory none(Mode::System, QString(), [](const QUrl &) { return QList<QNetworkProxy>{}; });
    check(route(manual, web) == QStringLiteral("socks5 10.0.0.1:1080"), "★★ ZPG5 手动：网页请求走填的那个地址");
    check(route(follow, web) == QStringLiteral("http system:1"), "★★ ZPG5 跟随系统：网页请求走系统代理");
    check(route(direct, web) == QStringLiteral("direct"), "★★ ZPG5 直连：不走代理");
    check(route(unparsed, web) == QStringLiteral("http system:1"), "ZPG5 手动地址认不出来：退回系统代理");
    check(route(none, web) == QStringLiteral("direct"), "ZPG5 系统没配代理：直连");

    for (LauncherProxyFactory *factory : {&manual, &follow}) {
        QStringList proxied;
        for (const char *host :
             {"127.0.0.1", "127.8.8.8", "[::1]", "localhost", "LOCALHOST.", "nas", "a.local", "a.lan", "a.internal",
              "10.1.2.3", "172.16.0.1", "172.31.255.1", "192.168.1.5", "169.254.1.1", "[::ffff:192.168.1.5]"}) {
            if (route(*factory, QStringLiteral("http://%1:11434/v1").arg(QLatin1String(host))) !=
                QStringLiteral("direct")) {
                proxied.append(QLatin1String(host));
            }
        }
        check(proxied.isEmpty(), "★★ ZPG5 本机与局域网的主机一律直连", proxied.join(QStringLiteral("、")));
        check(route(*factory, QStringLiteral("http://172.32.0.1/")) != QStringLiteral("direct") &&
                  route(*factory, QStringLiteral("http://8.8.8.8/")) != QStringLiteral("direct") &&
                  route(*factory, QStringLiteral("http://notlocal.com/")) != QStringLiteral("direct"),
              "ZPG5 公网地址照样走代理");
        const QString outside = QStringLiteral("play.example.com");
        check(text(factory->queryProxy(QNetworkProxyQuery(outside, 25565))) == QStringLiteral("direct") &&
                  text(factory->queryProxy(QNetworkProxyQuery(25565))) == QStringLiteral("direct") &&
                  text(factory->queryProxy(QNetworkProxyQuery(outside, 1, QString(), QNetworkProxyQuery::UdpSocket))) ==
                      QStringLiteral("direct") &&
                  text(factory->queryProxy()) == QStringLiteral("direct"),
              "★★ ZPG5 不是网页请求的套接字（连游戏服务器、监听端口）一律直连");
    }

    // Windows 固定代理的几种写法与例外名单。
    const QUrl https(QStringLiteral("https://a.example.com/x"));
    const QUrl http(QStringLiteral("http://a.example.com/x"));
    const auto parsed = [&text](const QString &servers, const QUrl &url, const QString &bypass = QString()) {
        return text(SystemProxy::fromText(servers, bypass, url));
    };
    const QString split = QStringLiteral("http=h:1;https=s:2;socks=k:3");
    check(parsed(QStringLiteral("127.0.0.1:7890"), https) == QStringLiteral("http 127.0.0.1:7890") &&
              parsed(split, https) == QStringLiteral("http s:2") && parsed(split, http) == QStringLiteral("http h:1") &&
              parsed(QStringLiteral("socks=k:3"), https) == QStringLiteral("socks5 k:3") &&
              parsed(QStringLiteral("http=http://h:1"), http) == QStringLiteral("http h:1") &&
              parsed(QStringLiteral("proxy.corp"), https) == QStringLiteral("http proxy.corp:8080"),
          "★ ZPG6 系统代理：统一地址、分协议、SOCKS、没写端口都认得");
    check(parsed(QString(), https) == QStringLiteral("(空)") &&
              parsed(QStringLiteral("http=h:1"), https) == QStringLiteral("(空)") &&
              parsed(split, https, QStringLiteral("<local>;*.example.com")) == QStringLiteral("(空)") &&
              parsed(split, https, QStringLiteral("*.other.com")) == QStringLiteral("http s:2"),
          "★ ZPG6 系统代理：没配、别的协议、例外名单都直连");

    // 检测很慢时：调用方只等到时限，期间再问立刻回；查完之后拿得到结果。
    QSemaphore gate;
    std::atomic<int> runs = 0;
    SystemProxy::BoundedLookup slow(
        [&](const QUrl &) {
            if (runs++ == 0) gate.acquire();
            return QList<QNetworkProxy>{QNetworkProxy(QNetworkProxy::HttpProxy, QStringLiteral("late"), 1)};
        },
        100);
    QElapsedTimer clock;
    clock.start();
    const bool timedOut = !slow(https).has_value();
    const qint64 first = clock.restart();
    bool stillOut = true;
    for (int i = 0; i < 20; ++i) stillOut = stillOut && !slow(https).has_value();
    const qint64 rest = clock.elapsed();
    check(timedOut && first < 1000, "★★ ZPG7 系统代理检测卡住：调用方只等到时限", QStringLiteral("%1 ms").arg(first));
    check(stillOut && rest < 100, "★★ ZPG7 卡住期间再问 20 次都立刻返回", QStringLiteral("%1 ms").arg(rest));
    check(runs == 1, "ZPG7 卡住期间不重复开查");
    gate.release();
    std::optional<QList<QNetworkProxy>> late;
    for (int i = 0; i < 100 && !late; ++i) {
        QThread::msleep(10);
        late = slow(https);
    }
    check(late && text(*late) == QStringLiteral("http late:1"), "★ ZPG7 查完之后拿得到结果");

    // 装到进程上：端口检查与测速不受影响。代理指向没人接的本机端口。
    QNetworkProxyFactory::setApplicationProxyFactory(
        new LauncherProxyFactory(Mode::Manual, QStringLiteral("127.0.0.1:1")));
    QTcpServer holder;
    const bool bound = holder.listen(QHostAddress::Any, 0);
    const int port = holder.serverPort();
    check(bound && ServerPortCheck::stateOf(port) == ServerPortCheck::State::InUse,
          "★★ ZPG8 装了 HTTP 代理：端口检查仍查得出占用", holder.errorString());
    holder.close();
    QString problem;
    check(ServerPortCheck::stateOf(port, &problem) == ServerPortCheck::State::Free,
          "★★ ZPG8 装了 HTTP 代理：端口检查仍查得出空闲", problem);
    FakeStatusServer answer(FakeStatusServer::Answer);
    answer.json = R"({"description":"ok","version":{"name":"1.21","protocol":767},"players":{"online":1,"max":2}})";
    answer.startAndWait();
    const ServerPing::Status status = ServerPing::ping(QStringLiteral("127.0.0.1:%1").arg(answer.port));
    answer.wait(5000);
    check(status.ok, "★★ ZPG8 装了 HTTP 代理：测速仍直接连上服务器", status.error);
    QNetworkProxyFactory::setApplicationProxyFactory(new LauncherProxyFactory(Mode::Direct, QString()));
}

}  // namespace

void runDownloadProxyTests() {
    section("ZPG. 代理：三档与手动地址");

    // ---------- ZPG0. 三档 + 出厂值 + 键名 ----------
    {
        const QList<DownloadProxy::Mode> modes = DownloadProxy::modes();
        check(modes.size() == 3, "ZPG0 正好三档（不多不少）",
              QString::number(modes.size()));
        check(!modes.isEmpty() && modes.first() == DownloadProxy::Mode::System,
              "★ ZPG0 第一项是「跟随系统」—— 出厂那一档，也是加这一项之前的行为");
        check(modes.contains(DownloadProxy::kDefaultMode),
              "★ ZPG0 出厂值**必须**是那三档之一（否则下拉框一上来就指不到盘上那个值）");
        check(DownloadProxy::kDefaultMode == DownloadProxy::Mode::System,
              "ZPG0 出厂 = 跟随系统（不是直连，也不是一个空的手动地址）");
        bool roundTrip = true;
        for (DownloadProxy::Mode mode : modes) {
            if (DownloadProxy::modeFromKey(DownloadProxy::modeKey(mode)) != mode) {
                roundTrip = false;
            }
        }
        check(roundTrip, "ZPG0 三档各自存盘再读回来都还是自己");
        check(DownloadProxy::modeFromKey(QStringLiteral("system")) == DownloadProxy::Mode::System
                  && DownloadProxy::modeFromKey(QStringLiteral("direct"))
                         == DownloadProxy::Mode::Direct
                  && DownloadProxy::modeFromKey(QStringLiteral("manual"))
                         == DownloadProxy::Mode::Manual,
              "ZPG0 那三个键就是 system / direct / manual（存盘格式）");
        check(DownloadProxy::modeFromKey(QStringLiteral("DIRECT"))
                      == DownloadProxy::Mode::Direct
                  && DownloadProxy::modeFromKey(QStringLiteral("  manual  "))
                         == DownloadProxy::Mode::Manual,
              "ZPG0 键名认大小写、两头空白也认");
        check(DownloadProxy::modeFromKey(QStringLiteral("proxy.example.com:8080"))
                      == DownloadProxy::Mode::System
                  && DownloadProxy::modeFromKey(QString())
                         == DownloadProxy::Mode::System,
              "★★ ZPG0 认不出来的值一律回「跟随系统」—— 一行坏配置不许把网络掐死");
    }

    // ---------- ZPG1. 手动地址：认的写法 ----------
    {
        const auto parsed = [](const QString &raw, DownloadProxy::Endpoint *endpoint) {
            QString error;
            const bool ok = DownloadProxy::parseManual(raw, endpoint, &error);
            return ok && error.isEmpty();
        };
        DownloadProxy::Endpoint endpoint;

        check(parsed(QStringLiteral("127.0.0.1:7890"), &endpoint)
                  && endpoint.host == QStringLiteral("127.0.0.1") && endpoint.port == 7890 &&
                  !endpoint.socks5,
              "ZPG1 最普通的写法 127.0.0.1:7890 认（不带前缀 = HTTP 代理）");
        check(parsed(QStringLiteral("  proxy.example.com:8080  "), &endpoint)
                  && endpoint.host == QStringLiteral("proxy.example.com") &&
                  endpoint.port == 8080,
              "ZPG1 两头的空白会修掉（从网页上复制粘贴很容易带进来）");
        check(parsed(QStringLiteral("http://127.0.0.1:7890"), &endpoint) &&
                  endpoint.host == QStringLiteral("127.0.0.1") && !endpoint.socks5,
              "ZPG1 写了 http:// 也是 HTTP 代理");
        check(parsed(QStringLiteral("https://127.0.0.1:8443"), &endpoint) &&
                  !endpoint.socks5,
              "ZPG1 https:// 前缀按 HTTP 代理算（代理本身不跑 TLS，前缀只是习惯写法）");
        check(parsed(QStringLiteral("socks5://127.0.0.1:1080"), &endpoint) &&
                  endpoint.socks5 && endpoint.port == 1080,
              "ZPG1 socks5:// 认，而且记成 SOCKS5");
        check(parsed(QStringLiteral("socks5h://127.0.0.1:1080"), &endpoint) && endpoint.socks5,
              "ZPG1 socks5h:// 也认（h = 主机名交给代理解析，对我们这一侧没区别）");
        check(parsed(QStringLiteral("socks://127.0.0.1:1080"), &endpoint) && endpoint.socks5,
              "ZPG1 socks:// 也认");
        check(parsed(QStringLiteral("[::1]:7890"), &endpoint) &&
                  endpoint.host == QStringLiteral("::1") && endpoint.port == 7890,
              "ZPG1 IPv6 用方括号包起来认（[::1]:7890）");
        check(parsed(QStringLiteral("::1:7890"), &endpoint) &&
                  endpoint.host == QStringLiteral("::1") && endpoint.port == 7890,
              "ZPG1 不包方括号的 IPv6 也按最后一个冒号切开（主机 ::1、端口 7890）");
    }

    // ---------- ZPG2. 手动地址：不该认的写法 ----------
    {
        const auto rejected = [](const QString &raw) {
            DownloadProxy::Endpoint endpoint;
            QString error;
            const bool ok = DownloadProxy::parseManual(raw, &endpoint, &error);
            return !ok && !error.isEmpty();
        };
        check(rejected(QString()), "★ ZPG2 空串不认（而且给得出原因）");
        check(rejected(QStringLiteral("   ")), "ZPG2 全是空白也不认");
        check(rejected(QStringLiteral("127.0.0.1")), "★ ZPG2 没写端口不认");
        check(rejected(QStringLiteral(":8080")), "ZPG2 主机那截空着不认");
        check(rejected(QStringLiteral("host:0")) && rejected(QStringLiteral("host:65536")) &&
                  rejected(QStringLiteral("host:70000")),
              "★ ZPG2 端口越界（0 / 65536 / 70000）不认");
        check(rejected(QStringLiteral("host:abc")) && rejected(QStringLiteral("host:80x")),
              "ZPG2 端口不是整数不认");
        check(rejected(QStringLiteral("http://host:8080/path")),
              "★★ ZPG2 带路径不认 —— 那是把「要访问的网址」填进来了");
        check(rejected(QStringLiteral("ftp://host:21")),
              "ZPG2 不认识的前缀不认（只认 http / https / socks*）");
        check(rejected(QStringLiteral("ho st:8080")),
              "ZPG2 主机里有空白不认");
        check(rejected(QStringLiteral("user@host:8080")),
              "ZPG2 带用户名那一截不认（这一项不支持认证）");
        DownloadProxy::Endpoint endpoint;
        check(!DownloadProxy::parseManual(QStringLiteral("nope"), &endpoint, nullptr),
              "ZPG2 不传 error 指针也照样能判成败（不给 nullptr 崩）");
    }

    // ---------- ZPG3. endpointText：拼回一行，再解析还是自己 ----------
    {
        DownloadProxy::Endpoint http;
        http.host = QStringLiteral("10.0.0.5");
        http.port = 3128;
        check(DownloadProxy::endpointText(http) == QStringLiteral("10.0.0.5:3128"),
              "★ ZPG3 HTTP 代理拼出来**不带** http:// 前缀（于是存盘不会每次多一层）",
              DownloadProxy::endpointText(http));
        DownloadProxy::Endpoint socks;
        socks.host = QStringLiteral("127.0.0.1");
        socks.port = 1080;
        socks.socks5 = true;
        check(DownloadProxy::endpointText(socks) == QStringLiteral("socks5://127.0.0.1:1080"),
              "ZPG3 SOCKS5 拼出来带 socks5:// 前缀（不然读回来就变成 HTTP 代理了）",
              DownloadProxy::endpointText(socks));
        DownloadProxy::Endpoint ipv6;
        ipv6.host = QStringLiteral("::1");
        ipv6.port = 7890;
        check(DownloadProxy::endpointText(ipv6) == QStringLiteral("[::1]:7890"),
              "ZPG3 IPv6 拼回来自动补方括号",
              DownloadProxy::endpointText(ipv6));
        DownloadProxy::Endpoint back;
        const bool ok = DownloadProxy::parseManual(DownloadProxy::endpointText(ipv6), &back);
        check(ok && back == ipv6, "ZPG3 拼出来再解析还是同一份地址（往返闭合）");
        const bool ok2 = DownloadProxy::parseManual(DownloadProxy::endpointText(socks), &back);
        check(ok2 && back == socks, "ZPG3 SOCKS5 那一份往返也闭合");
    }

    // ---------- ZPG4. LauncherSettings：默认值 + 跨实例读回来 ----------
    // 和 I5 同一个做法：把 QSettings 搬进沙盒。收尾由守卫还原成**进来之前**的默认格式和
    // 路径（入口那一套），不回到原生格式 —— 那会把后面几节送回真注册表（#552）。
    {
        const SettingsScopeGuard settingsScope;
        const QString settingsDir = QDir::tempPath() + QStringLiteral("/wtfml-proxy-settings");
        QDir(settingsDir).removeRecursively();
        QDir().mkpath(settingsDir);
        QSettings::setDefaultFormat(QSettings::IniFormat);
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, settingsDir);
        {
            LauncherSettings fresh;
            check(fresh.proxyMode() == DownloadProxy::Mode::System,
                  "★ ZPG4 全新沙盒里是「跟随系统」（加这一项之前的行为）");
            check(fresh.proxyManualText().isEmpty(),
                  "ZPG4 全新沙盒里手动地址是空的");

            check(!fresh.allowDirectTextures(), "ZPG4 贴图直连回退默认关闭");
            fresh.setAllowDirectTextures(true);
            fresh.setProxyMode(DownloadProxy::Mode::Manual);
            fresh.setProxyManualText(QStringLiteral("  socks5://127.0.0.1:1080  "));
            LauncherSettings reopened;
            check(reopened.allowDirectTextures(), "ZPG4 主动打开的贴图直连回退跨窗口保存");
            check(reopened.proxyMode() == DownloadProxy::Mode::Manual,
                  "★ ZPG4 档位跨实例读得回来（读的是盘上 Download/ProxyMode）");
            check(reopened.proxyManualText() == QStringLiteral("socks5://127.0.0.1:1080"),
                  "★ ZPG4 手动地址跨实例读得回来，两头的空白已经修掉",
                  reopened.proxyManualText());

            // 手改 ini 写成不认识的值：读出来必须是 System，不是崩、也不是空档。
            {
                QSettings raw;
                raw.setValue(QStringLiteral("Download/ProxyMode"), QStringLiteral("bogus"));
                raw.setValue(QStringLiteral("Download/AllowDirectTextures"), QStringLiteral("bogus"));
                raw.sync();
            }
            LauncherSettings bogus;
            check(!bogus.allowDirectTextures(), "ZPG4 非法配置不能打开贴图直连");
            fresh.setAllowDirectTextures(false);
            check(bogus.proxyMode() == DownloadProxy::Mode::System,
                  "★★ ZPG4 手改成不认识的值 ⇒ 读出来是「跟随系统」");

            fresh.setProxyMode(DownloadProxy::Mode::System);
            fresh.setProxyManualText(QString());
        }
        QDir(settingsDir).removeRecursively();
        (void)settingsScope;  // 析构时还原成入口那一套
    }

    runProxyRuleTests();
}
